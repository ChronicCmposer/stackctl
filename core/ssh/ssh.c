/*
 * ssh.c — controlled ssh(1)/scp(1) invocation (spec §4).
 *
 * One argv builder shared by ssh and scp; an exec wrapper that captures stdout
 * for the `STACKCTL_RC=<n>` sentinel, applies the exit-255 reconnect-once rule,
 * enforces a wall-clock timeout, and tears the child down as a process group
 * (SIGTERM, 5 s grace, SIGKILL).
 */

#include "ssh.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SSHC_KILL_GRACE_SEC 5
#define SSHC_POLL_MS 50
/* Classification only needs the head/tail of stderr; forwarding is unlimited. */
#define SSHC_STDERR_CAPTURE_LIMIT (64u * 1024u)

static sshc_abort_fn abort_hook;
static void *abort_user;
static sshc_progress_fn progress_hook;
static void *progress_user;
static int progress_interval_sec;

void sshc_set_abort_hook(sshc_abort_fn fn, void *user) {
    abort_hook = fn;
    abort_user = user;
}

void sshc_set_progress_hook(sshc_progress_fn fn, void *user, int interval_sec) {
    progress_hook = fn;
    progress_user = user;
    progress_interval_sec = interval_sec;
}

/* Whole milliseconds between two CLOCK_MONOTONIC readings. */
static long elapsed_millis(const struct timespec *start,
                           const struct timespec *now) {
    return (now->tv_sec - start->tv_sec) * 1000L +
           (now->tv_nsec - start->tv_nsec) / 1000000L;
}

/*
 * Report progress at most once per interval. A non-positive interval is the
 * test seam: it reports on every poll. A positive interval waits for the first
 * tick before reporting so a quick session stays quiet. Runs on the waiting
 * thread, never in a signal handler.
 */
static void maybe_report_progress(const struct timespec *start, long *last_ms) {
    struct timespec now;
    long elapsed;

    if (progress_hook == NULL) {
        return;
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    elapsed = elapsed_millis(start, &now);
    if (progress_interval_sec > 0) {
        long interval_ms = (long)progress_interval_sec * 1000L;

        if (elapsed < interval_ms) {
            return;
        }
        if (*last_ms >= 0 && elapsed - *last_ms < interval_ms) {
            return;
        }
    }
    *last_ms = elapsed;
    progress_hook(progress_user, (int)(elapsed / 1000));
}

/* ------------------------------------------------------------------------- */
/* argv builder                                                              */
/* ------------------------------------------------------------------------- */

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} argv_builder;

static char *format_alloc(const char *fmt, ...) {
    va_list ap;
    va_list copy;
    int needed;
    char *out;

    va_start(ap, fmt);
    va_copy(copy, ap);
    needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) {
        va_end(ap);
        return NULL;
    }
    out = malloc((size_t)needed + 1);
    if (out != NULL) {
        vsnprintf(out, (size_t)needed + 1, fmt, ap);
    }
    va_end(ap);
    return out;
}

static int builder_push_owned(argv_builder *builder, char *owned) {
    if (owned == NULL) {
        return ENOMEM;
    }
    if (builder->count == builder->cap) {
        size_t cap = builder->cap == 0 ? 32 : builder->cap * 2;
        char **grown = realloc(builder->items, cap * sizeof *grown);

        if (grown == NULL) {
            free(owned);
            return ENOMEM;
        }
        builder->items = grown;
        builder->cap = cap;
    }
    builder->items[builder->count++] = owned;
    return 0;
}

static int builder_push(argv_builder *builder, const char *text) {
    size_t len = strlen(text);
    char *copy = malloc(len + 1);

    if (copy != NULL) {
        memcpy(copy, text, len + 1);
    }
    return builder_push_owned(builder, copy);
}

static int builder_push_option(argv_builder *builder, const char *option) {
    int rc = builder_push(builder, "-o");

    if (rc == 0) {
        rc = builder_push(builder, option);
    }
    return rc;
}

static void builder_free(argv_builder *builder) {
    for (size_t i = 0; i < builder->count; i++) {
        free(builder->items[i]);
    }
    free(builder->items);
    builder->items = NULL;
    builder->count = 0;
    builder->cap = 0;
}

static int append_option(argv_builder *builder, const char *name,
                         const char *value) {
    char *joined = format_alloc("%s=%s", name, value);
    int rc;

    if (joined == NULL) {
        return ENOMEM;
    }
    rc = builder_push_option(builder, joined);
    free(joined);
    return rc;
}

static int append_option_int(argv_builder *builder, const char *name, int value) {
    char *joined = format_alloc("%s=%d", name, value);
    int rc;

    if (joined == NULL) {
        return ENOMEM;
    }
    rc = builder_push_option(builder, joined);
    free(joined);
    return rc;
}

static int options_valid(const sshc_options *opts) {
    return opts != NULL && opts->identity != NULL && opts->identity[0] != '\0' &&
           opts->known_hosts != NULL && opts->known_hosts[0] != '\0' &&
           opts->instance_id != NULL && opts->instance_id[0] != '\0' &&
           opts->user != NULL && opts->user[0] != '\0' && opts->port > 0;
}

int sshc_build_argv(sshc_kind kind, const sshc_options *opts,
                    const char *const *operands, size_t operand_count,
                    char ***argv_out) {
    argv_builder builder = {0};
    int alive_interval;
    int alive_count;
    int rc = 0;

    if (argv_out == NULL) {
        return EINVAL;
    }
    *argv_out = NULL;
    if ((kind != SSHC_KIND_SSH && kind != SSHC_KIND_SCP) ||
        !options_valid(opts) || (operand_count > 0 && operands == NULL)) {
        return EINVAL;
    }
    alive_interval =
        opts->server_alive_interval > 0 ? opts->server_alive_interval : 15;
    alive_count =
        opts->server_alive_count_max > 0 ? opts->server_alive_count_max : 3;

    rc = builder_push(&builder, kind == SSHC_KIND_SSH ? "ssh" : "scp");
    if (rc == 0 && kind == SSHC_KIND_SSH) {
        rc = builder_push(&builder, "-T");
    }
    if (rc == 0) {
        rc = builder_push_option(&builder, "BatchMode=yes");
    }
    if (rc == 0) {
        rc = builder_push_option(&builder, "IdentitiesOnly=yes");
    }
    if (rc == 0) {
        rc = builder_push(&builder, "-i");
    }
    if (rc == 0) {
        rc = builder_push(&builder, opts->identity);
    }
    if (rc == 0) {
        rc = builder_push_option(&builder, "UpdateHostKeys=no");
    }
    if (rc == 0) {
        rc = builder_push_option(&builder, "ControlMaster=no");
    }
    if (rc == 0) {
        rc = builder_push_option(&builder, "ControlPath=none");
    }
    if (rc == 0) {
        rc = append_option(&builder, "UserKnownHostsFile", opts->known_hosts);
    }
    if (rc == 0) {
        rc = builder_push_option(&builder, opts->strict_yes
                                                 ? "StrictHostKeyChecking=yes"
                                                 : "StrictHostKeyChecking=accept-new");
    }
    if (rc == 0) {
        rc = append_option(&builder, "HostKeyAlias", opts->instance_id);
    }
    if (rc == 0) {
        rc = append_option_int(&builder, "ServerAliveInterval", alive_interval);
    }
    if (rc == 0) {
        rc = append_option_int(&builder, "ServerAliveCountMax", alive_count);
    }
    if (rc == 0) {
        rc = append_option_int(&builder, "Port", opts->port);
    }
    if (rc == 0) {
        rc = append_option(&builder, "User", opts->user);
    }
    for (size_t i = 0; rc == 0 && i < operand_count; i++) {
        if (operands[i] == NULL) {
            rc = EINVAL;
        } else {
            rc = builder_push(&builder, operands[i]);
        }
    }
    if (rc == 0) {
        char **grown = realloc(builder.items,
                               (builder.count + 1) * sizeof *builder.items);

        if (grown == NULL) {
            rc = ENOMEM;
        } else {
            builder.items = grown;
            builder.items[builder.count] = NULL;
            *argv_out = builder.items;
            builder.items = NULL;
            builder.count = 0;
        }
    }
    builder_free(&builder);
    return rc;
}

void sshc_argv_free(char **argv) {
    if (argv == NULL) {
        return;
    }
    for (size_t i = 0; argv[i] != NULL; i++) {
        free(argv[i]);
    }
    free(argv);
}

/* ------------------------------------------------------------------------- */
/* Exec                                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    size_t limit; /* 0 = unbounded; otherwise retain at most the last `limit` */
} capture;

static void capture_free(capture *cap) {
    free(cap->data);
    cap->data = NULL;
    cap->len = 0;
    cap->cap = 0;
}

static int capture_append(capture *cap, const char *data, size_t len) {
    size_t keep = len;

    if (cap->limit != 0 && keep > cap->limit) {
        /* The newest bytes matter most for classification markers. */
        data += keep - cap->limit;
        keep = cap->limit;
    }
    if (cap->len + keep + 1 > cap->cap) {
        size_t want = cap->len + keep + 1;
        size_t next = cap->cap == 0 ? 1024 : cap->cap;

        if (cap->limit != 0 && want > cap->limit + 1) {
            want = cap->limit + 1;
        }
        while (next < want) {
            if (next > ((size_t)-1) / 2) {
                return ENOMEM;
            }
            next *= 2;
        }
        char *grown = realloc(cap->data, next);

        if (grown == NULL) {
            return ENOMEM;
        }
        cap->data = grown;
        cap->cap = next;
    }
    if (cap->limit != 0 && cap->len + keep > cap->limit) {
        size_t drop = cap->len + keep - cap->limit;

        memmove(cap->data, cap->data + drop, cap->len - drop);
        cap->len -= drop;
    }
    memcpy(cap->data + cap->len, data, keep);
    cap->len += keep;
    cap->data[cap->len] = '\0';
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Sentinel parsing                                                          */
/* ------------------------------------------------------------------------- */

static int is_space_char(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* ------------------------------------------------------------------------- */
/* Stdout destination                                                        */
/* ------------------------------------------------------------------------- */

/*
 * Where run_once() sends a child's stdout. With no sink the whole stream is
 * captured in memory, keeping sshc_exec() byte-for-byte unchanged. With a sink
 * the stream is filtered and written as it is read, so a timeout or abort keeps
 * every byte already produced and the capture never grows with the stream.
 * Only the current line's prefix window and the last non-empty line (for
 * sentinel parsing) are retained.
 */
static int parse_prefixed(const capture *out, const char *prefix, int *value);

typedef enum {
    SINK_LINE_UNDECIDED = 0, /* fewer than prefix_len bytes seen on this line */
    SINK_LINE_STREAMING,     /* line is not a sentinel: forwarded as it arrives */
    SINK_LINE_SUPPRESSED     /* line starts with the sentinel prefix: withheld */
} sink_line_state;

typedef struct {
    FILE *sink;         /* NULL: capture everything in `buf` */
    const char *prefix; /* sentinel prefix when sink is non-NULL, else NULL */
    size_t prefix_len;
    capture buf;        /* full capture, sink == NULL only */
    sink_line_state state;
    char *pending; /* undecided line head; bounded by prefix_len */
    size_t pending_len;
    size_t pending_cap;
    int line_blank;    /* every byte seen on the current line is whitespace */
    capture last_line; /* sink != NULL: content of the last non-empty line */
    int err;           /* sticky append/write error */
} stdout_out;

static void stdout_out_init(stdout_out *out, FILE *sink, const char *prefix) {
    memset(out, 0, sizeof *out);
    out->sink = sink;
    out->line_blank = 1;
    if (sink == NULL) {
        return;
    }
    out->prefix = prefix;
    out->prefix_len = prefix != NULL ? strlen(prefix) : 0;
    out->state = out->prefix_len == 0 ? SINK_LINE_STREAMING
                                      : SINK_LINE_UNDECIDED;
}

static void stdout_out_free(stdout_out *out) {
    capture_free(&out->buf);
    capture_free(&out->last_line);
    free(out->pending);
    out->pending = NULL;
    out->pending_len = 0;
    out->pending_cap = 0;
}

static int stdout_write(stdout_out *out, const char *data, size_t len) {
    if (len == 0) {
        return 0;
    }
    return fwrite(data, 1, len, out->sink) == len ? 0 : EIO;
}

static int stdout_pending_append(stdout_out *out, const char *data,
                                 size_t len) {
    if (out->pending_len + len + 1 > out->pending_cap) {
        size_t want = out->pending_len + len + 1;
        size_t next = out->pending_cap == 0 ? 64 : out->pending_cap;

        while (next < want) {
            if (next > ((size_t)-1) / 2) {
                return ENOMEM;
            }
            next *= 2;
        }
        char *grown = realloc(out->pending, next);

        if (grown == NULL) {
            return ENOMEM;
        }
        out->pending = grown;
        out->pending_cap = next;
    }
    memcpy(out->pending + out->pending_len, data, len);
    out->pending_len += len;
    out->pending[out->pending_len] = '\0';
    return 0;
}

static void stdout_clear_last_line(stdout_out *out) {
    out->last_line.len = 0;
    if (out->last_line.data != NULL) {
        out->last_line.data[0] = '\0';
    }
}

static int stdout_append_last_line(stdout_out *out, const char *data,
                                   size_t len) {
    return capture_append(&out->last_line, data, len);
}

/* Finish a line shorter than the prefix (therefore never a sentinel). */
static int stdout_finish_undecided(stdout_out *out, int has_newline) {
    int rc;

    if (!out->line_blank) {
        stdout_clear_last_line(out);
    }
    rc = stdout_write(out, out->pending, out->pending_len);
    if (rc != 0) {
        return rc;
    }
    out->pending_len = 0;
    if (has_newline) {
        rc = stdout_write(out, "\n", 1);
        if (rc != 0) {
            return rc;
        }
    }
    out->line_blank = 1;
    out->state = SINK_LINE_UNDECIDED;
    return 0;
}

static int stdout_stream_feed(stdout_out *out, const char *data, size_t len) {
    size_t at = 0;

    while (at < len) {
        if (out->state == SINK_LINE_STREAMING) {
            const char *newline = memchr(data + at, '\n', len - at);
            size_t stop = newline != NULL ? (size_t)(newline - data) : len;

            if (stop > at) {
                for (size_t i = at; i < stop; i++) {
                    if (!is_space_char(data[i])) {
                        out->line_blank = 0;
                        break;
                    }
                }
                int rc = stdout_write(out, data + at, stop - at);

                if (rc != 0) {
                    return rc;
                }
            }
            if (newline == NULL) {
                return 0;
            }
            if (!out->line_blank) {
                stdout_clear_last_line(out);
            }
            int rc = stdout_write(out, "\n", 1);

            if (rc != 0) {
                return rc;
            }
            out->line_blank = 1;
            out->state = out->prefix_len == 0 ? SINK_LINE_STREAMING
                                              : SINK_LINE_UNDECIDED;
            at = stop + 1;
            continue;
        }
        if (out->state == SINK_LINE_SUPPRESSED) {
            const char *newline = memchr(data + at, '\n', len - at);
            size_t stop = newline != NULL ? (size_t)(newline - data) : len;

            if (stop > at) {
                int rc = stdout_append_last_line(out, data + at, stop - at);

                if (rc != 0) {
                    return rc;
                }
            }
            if (newline == NULL) {
                return 0;
            }
            out->line_blank = 1;
            out->state = SINK_LINE_UNDECIDED;
            at = stop + 1;
            continue;
        }
        /* Undecided: gather the line head, up to prefix_len bytes. */
        {
            char c = data[at];

            if (c == '\n') {
                int rc = stdout_finish_undecided(out, 1);

                if (rc != 0) {
                    return rc;
                }
                at++;
                continue;
            }
            if (!is_space_char(c)) {
                out->line_blank = 0;
            }
            int rc = stdout_pending_append(out, &c, 1);

            if (rc != 0) {
                return rc;
            }
            at++;
            if (out->pending_len < out->prefix_len) {
                continue;
            }
            if (memcmp(out->pending, out->prefix, out->prefix_len) == 0) {
                stdout_clear_last_line(out);
                rc = stdout_append_last_line(out, out->pending,
                                              out->pending_len);
                if (rc != 0) {
                    return rc;
                }
                out->pending_len = 0;
                out->state = SINK_LINE_SUPPRESSED;
            } else {
                rc = stdout_write(out, out->pending, out->pending_len);
                if (rc != 0) {
                    return rc;
                }
                out->pending_len = 0;
                out->state = SINK_LINE_STREAMING;
            }
        }
    }
    return 0;
}

static int stdout_out_feed(stdout_out *out, const char *data, size_t len) {
    if (out->sink == NULL) {
        return capture_append(&out->buf, data, len);
    }
    return stdout_stream_feed(out, data, len);
}

/*
 * Flush the trailing partial line and the sink. Returns 0, or the sticky stream
 * error / EIO if the sink could not be flushed.
 */
static int stdout_finish(stdout_out *out) {
    int rc;

    if (out->sink == NULL) {
        return 0;
    }
    if (out->err != 0) {
        return out->err;
    }
    if (out->state == SINK_LINE_UNDECIDED) {
        rc = stdout_finish_undecided(out, 0);
        if (rc != 0) {
            return rc;
        }
    } else if (out->state == SINK_LINE_STREAMING && !out->line_blank) {
        stdout_clear_last_line(out);
    }
    return fflush(out->sink) == 0 ? 0 : EIO;
}

static int stdout_sentinel_value(const stdout_out *out, const char *prefix,
                                 int *value) {
    const capture *source = out->sink == NULL ? &out->buf : &out->last_line;

    return parse_prefixed(source, prefix, value);
}

static int parse_prefixed(const capture *out, const char *prefix, int *value) {
    size_t end = out->len;
    size_t start;
    size_t prefix_len = strlen(prefix);
    size_t pos;
    long parsed = 0;
    int digits = 0;

    while (end > 0 && is_space_char(out->data[end - 1])) {
        end--;
    }
    start = end;
    while (start > 0 && out->data[start - 1] != '\n') {
        start--;
    }
    if (end - start < prefix_len ||
        memcmp(out->data + start, prefix, prefix_len) != 0) {
        return 0;
    }
    pos = start + prefix_len;
    while (pos < end && out->data[pos] >= '0' && out->data[pos] <= '9') {
        if (parsed > 214748363L) {
            return 0;
        }
        parsed = parsed * 10 + (out->data[pos] - '0');
        digits++;
        pos++;
    }
    if (!digits || pos != end) {
        return 0;
    }
    *value = (int)parsed;
    return 1;
}

static int parse_decimal(const capture *out, int *value) {
    size_t begin = 0;
    size_t end = out->len;
    long parsed = 0;
    int digits = 0;

    while (begin < end && is_space_char(out->data[begin])) {
        begin++;
    }
    while (end > begin && is_space_char(out->data[end - 1])) {
        end--;
    }
    if (begin == end) {
        return 0;
    }
    for (size_t i = begin; i < end; i++) {
        if (out->data[i] < '0' || out->data[i] > '9') {
            return 0;
        }
        if (parsed > 214748363L) {
            return 0;
        }
        parsed = parsed * 10 + (out->data[i] - '0');
        digits++;
    }
    if (!digits) {
        return 0;
    }
    *value = (int)parsed;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Exec core                                                                 */
/* ------------------------------------------------------------------------- */

/*
 * Drain stdout into `out`. Errors are recorded rather than dropped: an append
 * (ENOMEM) or a sink write (EIO) failure lands in `*io_error`, and the loop
 * keeps reading so the child never blocks on a full pipe.
 */
static void drain_pipe(int fd, stdout_out *out, int *io_error) {
    char chunk[4096];

    for (;;) {
        ssize_t got = read(fd, chunk, sizeof chunk);

        if (got > 0) {
            if (out->err == 0) {
                int rc = stdout_out_feed(out, chunk, (size_t)got);

                if (rc != 0) {
                    out->err = rc;
                    if (*io_error == 0) {
                        *io_error = rc;
                    }
                }
            }
            continue;
        }
        if (got == 0) {
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        }
        if (*io_error == 0) {
            *io_error = errno;
        }
        return;
    }
}

/*
 * Drain a child stderr pipe while forwarding every byte to the CLI's real
 * stderr. Classification still gets its private copy, but remote setup output,
 * systemctl errors and scp diagnostics stay visible to the operator.
 */
static void drain_pipe_tee(int fd, capture *out, int *io_error) {
    char chunk[4096];

    for (;;) {
        ssize_t got = read(fd, chunk, sizeof chunk);

        if (got > 0) {
            size_t written = 0;

            /*
             * Forwarding is independent of classification storage: an append
             * failure (including the bounded buffer refusing growth) must not
             * drop or stop the operator-visible stderr stream, but it is still
             * reported so callers never treat a truncated capture as success.
             */
            if (*io_error == 0) {
                int rc = capture_append(out, chunk, (size_t)got);

                if (rc != 0) {
                    *io_error = rc;
                }
            }
            while (written < (size_t)got) {
                ssize_t sent = write(STDERR_FILENO, chunk + written,
                                     (size_t)got - written);

                if (sent < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    break;
                }
                written += (size_t)sent;
            }
            continue;
        }
        if (got == 0) {
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        }
        if (*io_error == 0) {
            *io_error = errno;
        }
        return;
    }
}

static void terminate_group(pid_t pid, int *status) {
    struct timespec grace_start;
    int reaped = 0;

    (void)kill(-pid, SIGTERM);
    clock_gettime(CLOCK_MONOTONIC, &grace_start);
    while (!reaped) {
        pid_t waited = waitpid(pid, status, WNOHANG);
        struct timespec now;

        if (waited == pid) {
            reaped = 1;
            break;
        }
        if (waited < 0 && errno != EINTR) {
            reaped = 1;
            break;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - grace_start.tv_sec >= SSHC_KILL_GRACE_SEC) {
            (void)kill(-pid, SIGKILL);
            while (waitpid(pid, status, 0) < 0 && errno == EINTR) {
            }
            reaped = 1;
            break;
        }
        {
            struct timespec pause = {0, SSHC_POLL_MS * 1000 * 1000};

            nanosleep(&pause, NULL);
        }
    }
}

/*
 * Report a child-side exec failure to the parent. The exec-status pipe is
 * close-on-exec, so a successful exec closes it and the parent reads EOF.
 * Writing the errno before _exit(127) lets the parent distinguish "the local
 * tool could not be started" from a genuine remote command that exited 127.
 */
static void report_exec_failure(int exec_fd, int error) {
    int saved = error != 0 ? error : ENOEXEC;

    (void)!write(exec_fd, &saved, sizeof saved);
}

static int run_once(char *const argv[], int timeout_sec, stdout_out *out,
                    capture *err_out, int *status_out, int *timed_out,
                    int *exec_errno_out) {
    int pipe_fds[2];
    int err_pipe_fds[2];
    int exec_fds[2];
    pid_t child;
    struct timespec start;
    long last_progress_ms = -1;
    int status = 0;
    int finished = 0;
    int aborted = 0;
    int io_error = 0;

    *timed_out = 0;
    *status_out = 0;
    *exec_errno_out = 0;
    if (pipe(pipe_fds) != 0) {
        return errno;
    }
    if (pipe(err_pipe_fds) != 0) {
        int rc = errno;

        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return rc;
    }
    if (pipe(exec_fds) != 0) {
        int rc = errno;

        close(pipe_fds[0]);
        close(pipe_fds[1]);
        close(err_pipe_fds[0]);
        close(err_pipe_fds[1]);
        return rc;
    }
    (void)fcntl(exec_fds[1], F_SETFD, FD_CLOEXEC);
    child = fork();
    if (child < 0) {
        int rc = errno;

        close(pipe_fds[0]);
        close(pipe_fds[1]);
        close(err_pipe_fds[0]);
        close(err_pipe_fds[1]);
        close(exec_fds[0]);
        close(exec_fds[1]);
        return rc;
    }
    if (child == 0) {
        (void)setpgid(0, 0);
        close(pipe_fds[0]);
        close(err_pipe_fds[0]);
        close(exec_fds[0]);
        if (dup2(pipe_fds[1], STDOUT_FILENO) < 0 ||
            dup2(err_pipe_fds[1], STDERR_FILENO) < 0) {
            report_exec_failure(exec_fds[1], errno);
            _exit(127);
        }
        close(pipe_fds[1]);
        close(err_pipe_fds[1]);
        /* Keep OpenSSH's own diagnostics locale-stable for classification.
         * This is the client environment only; no SendEnv option is added. */
        (void)setenv("LC_ALL", "C", 1);
        execvp(argv[0], argv);
        report_exec_failure(exec_fds[1], errno);
        _exit(127);
    }
    close(pipe_fds[1]);
    close(err_pipe_fds[1]);
    close(exec_fds[1]);
    {
        int flags = fcntl(pipe_fds[0], F_GETFL, 0);

        if (flags >= 0) {
            (void)fcntl(pipe_fds[0], F_SETFL, flags | O_NONBLOCK);
        }
    }
    {
        int flags = fcntl(err_pipe_fds[0], F_GETFL, 0);

        if (flags >= 0) {
            (void)fcntl(err_pipe_fds[0], F_SETFL, flags | O_NONBLOCK);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (!finished) {
        struct pollfd pfd;
        pid_t waited;
        struct timespec now;

        drain_pipe(pipe_fds[0], out, &io_error);
        drain_pipe_tee(err_pipe_fds[0], err_out, &io_error);
        waited = waitpid(child, &status, WNOHANG);
        if (waited == child) {
            finished = 1;
            break;
        }
        maybe_report_progress(&start, &last_progress_ms);
        if (waited < 0 && errno != EINTR) {
            finished = 1;
            break;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (timeout_sec > 0 &&
            now.tv_sec - start.tv_sec >= timeout_sec) {
            terminate_group(child, &status);
            *timed_out = 1;
            finished = 1;
            break;
        }
        if (abort_hook != NULL && abort_hook(abort_user) != 0) {
            terminate_group(child, &status);
            aborted = 1;
            finished = 1;
            break;
        }
        pfd.fd = pipe_fds[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        (void)poll(&pfd, 1, SSHC_POLL_MS);
    }
    {
        /* The 4-byte errno write is atomic, but a signal can still interrupt
         * the read; accumulate exactly one int and ignore an incomplete EOF. */
        int exec_errno = 0;
        size_t have = 0;
        char *at = (char *)&exec_errno;

        while (have < sizeof exec_errno) {
            ssize_t got = read(exec_fds[0], at + have,
                               sizeof exec_errno - have);

            if (got > 0) {
                have += (size_t)got;
                continue;
            }
            if (got == 0) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (have == sizeof exec_errno) {
            *exec_errno_out = exec_errno != 0 ? exec_errno : ENOEXEC;
        }
        close(exec_fds[0]);
    }
    if (aborted) {
        /* Collect whatever the child managed to write before the teardown so
         * an aborted partial bundle still carries the bytes it produced. */
        drain_pipe(pipe_fds[0], out, &io_error);
        drain_pipe_tee(err_pipe_fds[0], err_out, &io_error);
        close(pipe_fds[0]);
        close(err_pipe_fds[0]);
        *status_out = status;
        return EINTR;
    }
    if (!*timed_out) {
        int flags;

        /* Child is gone; unblock and collect whatever remains in the pipes. */
        flags = fcntl(pipe_fds[0], F_GETFL, 0);
        if (flags >= 0) {
            (void)fcntl(pipe_fds[0], F_SETFL, flags & ~O_NONBLOCK);
        }
        flags = fcntl(err_pipe_fds[0], F_GETFL, 0);
        if (flags >= 0) {
            (void)fcntl(err_pipe_fds[0], F_SETFL, flags & ~O_NONBLOCK);
        }
    }
    /*
     * A timeout leaves the descriptors non-blocking on purpose: drain what the
     * killed child already wrote, then stop at EOF or EAGAIN.
     */
    drain_pipe(pipe_fds[0], out, &io_error);
    drain_pipe_tee(err_pipe_fds[0], err_out, &io_error);
    close(pipe_fds[0]);
    close(err_pipe_fds[0]);
    *status_out = status;
    return io_error;
}

/*
 * True when ssh's own stderr identifies an authentication/key rejection. Used
 * only to order diagnostics: a 255 with these markers is a local key problem,
 * not a network path problem.
 */
static int stderr_reports_auth(const capture *err) {
    static const char *const markers[] = {
        "Permission denied",
        "Too many authentication failures",
        "no mutual signature",
        "Load key",
        "bad permissions",
        "UNPROTECTED PRIVATE KEY",
        "invalid format",
        "not accessible",
    };

    if (err == NULL || err->data == NULL) {
        return 0;
    }
    for (size_t i = 0; i < sizeof markers / sizeof markers[0]; i++) {
        if (strstr(err->data, markers[i]) != NULL) {
            return 1;
        }
    }
    return 0;
}

int sshc_exec_capture(char *const argv[], int timeout_sec,
                      const sshc_sentinel_spec *sentinel, int *remote_rc,
                      FILE *stdout_sink) {
    stdout_out out;
    capture err = {.limit = SSHC_STDERR_CAPTURE_LIMIT};
    int status = 0;
    int timed_out = 0;
    int exec_errno = 0;
    int rc;
    int sink_rc;
    int exit_code;
    int auth_failed;
    const char *prefix = sentinel != NULL ? sentinel->prefix : NULL;

    if (argv == NULL || argv[0] == NULL || remote_rc == NULL) {
        return EINVAL;
    }
    stdout_out_init(&out, stdout_sink, prefix);
    rc = run_once(argv, timeout_sec, &out, &err, &status, &timed_out,
                  &exec_errno);
    /* Flush the trailing partial line and the sink even on timeout/abort so a
     * partial bundle is never lost. */
    sink_rc = stdout_finish(&out);
    if (rc != 0) {
        stdout_out_free(&out);
        capture_free(&err);
        return rc;
    }
    if (sink_rc != 0) {
        stdout_out_free(&out);
        capture_free(&err);
        return sink_rc;
    }
    if (exec_errno != 0) {
        stdout_out_free(&out);
        capture_free(&err);
        return exec_errno;
    }
    if (timed_out) {
        stdout_out_free(&out);
        capture_free(&err);
        return ETIMEDOUT;
    }
    if (prefix != NULL && prefix[0] != '\0') {
        int value = 0;

        if (stdout_sentinel_value(&out, prefix, &value)) {
            *remote_rc = value;
            stdout_out_free(&out);
            capture_free(&err);
            return 0;
        }
    }
    if (WIFEXITED(status)) {
        exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        exit_code = 128 + WTERMSIG(status);
    } else {
        exit_code = 1;
    }
    auth_failed = stderr_reports_auth(&err);
    if (exit_code == 255) {
        if (sentinel != NULL && sentinel->reconnect_argv != NULL &&
            sentinel->reconnect_argv[0] != NULL) {
            stdout_out reconnect;
            capture reconnect_err = {.limit = SSHC_STDERR_CAPTURE_LIMIT};
            int reconnect_status = 0;
            int reconnect_timed_out = 0;
            int reconnect_exec_errno = 0;
            int value = 0;

            stdout_out_init(&reconnect, NULL, NULL);
            rc = run_once(sentinel->reconnect_argv, timeout_sec, &reconnect,
                          &reconnect_err, &reconnect_status,
                          &reconnect_timed_out, &reconnect_exec_errno);
            if (reconnect_exec_errno != 0) {
                stdout_out_free(&reconnect);
                capture_free(&reconnect_err);
                stdout_out_free(&out);
                capture_free(&err);
                return reconnect_exec_errno;
            }
            if (rc == 0 && !reconnect_timed_out &&
                parse_decimal(&reconnect.buf, &value)) {
                *remote_rc = value;
                stdout_out_free(&reconnect);
                capture_free(&reconnect_err);
                stdout_out_free(&out);
                capture_free(&err);
                return 0;
            }
            stdout_out_free(&reconnect);
            capture_free(&reconnect_err);
            if (rc != 0) {
                stdout_out_free(&out);
                capture_free(&err);
                return rc;
            }
            stdout_out_free(&out);
            capture_free(&err);
            return auth_failed ? SSHC_EAUTH : ENOTCONN;
        }
        stdout_out_free(&out);
        capture_free(&err);
        return auth_failed ? SSHC_EAUTH : ENOTCONN;
    }
    *remote_rc = exit_code;
    stdout_out_free(&out);
    capture_free(&err);
    return 0;
}

int sshc_exec(char *const argv[], int timeout_sec,
              const sshc_sentinel_spec *sentinel, int *remote_rc) {
    return sshc_exec_capture(argv, timeout_sec, sentinel, remote_rc, NULL);
}
