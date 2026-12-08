/*
 * ssh_test.c — unit tests for core/ssh (spec §4 ssh argv contract).
 *
 * Covers the exact shared option set (golden argv), sentinel parsing, the
 * exit-255 reconnect-once rule, a plain non-zero remote exit, timeout with
 * process-group SIGTERM, and the SIGTERM→5 s→SIGKILL escalation. Commands used
 * by exec tests are `/bin/sh` so no ssh daemon is required.
 */

#include "ssh.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, label)                                                     \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, label);   \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static void expect_argv(char **actual, const char *const *expected,
                        const char *label) {
    size_t index = 0;

    if (actual == NULL) {
        fprintf(stderr, "FAIL %s: argv is NULL\n", label);
        failures++;
        return;
    }
    while (expected[index] != NULL) {
        if (actual[index] == NULL || strcmp(actual[index], expected[index]) != 0) {
            fprintf(stderr, "FAIL %s: argv[%zu] = %s, want %s\n", label, index,
                    actual[index] != NULL ? actual[index] : "(null)",
                    expected[index]);
            failures++;
            return;
        }
        index++;
    }
    if (actual[index] != NULL) {
        fprintf(stderr, "FAIL %s: unexpected extra argv[%zu] = %s\n", label,
                index, actual[index]);
        failures++;
    }
}

static void test_golden_argv(void) {
    sshc_options opts = {
        .identity = "/home/op/.ssh/id_demo",
        .known_hosts = "/state/stackctl/demo.us-east-1/known_hosts",
        .instance_id = "i-0123456789abcdef0",
        .strict_yes = 1,
        .port = 2222,
        .user = "ec2-user",
        .server_alive_interval = 15,
        .server_alive_count_max = 3,
    };
    const char *const ssh_operands[] = {"203.0.113.9", "sudo", "true"};
    const char *const scp_operands[] = {"/tmp/bundle.tar",
                                        "203.0.113.9:/tmp/bundle.tar"};
    const char *const options[] = {
        "BatchMode=yes",
        "IdentitiesOnly=yes",
        "UpdateHostKeys=no",
        "ControlMaster=no",
        "ControlPath=none",
        "UserKnownHostsFile=/state/stackctl/demo.us-east-1/known_hosts",
        "StrictHostKeyChecking=yes",
        "HostKeyAlias=i-0123456789abcdef0",
        "ServerAliveInterval=15",
        "ServerAliveCountMax=3",
        "Port=2222",
        "User=ec2-user",
    };
    char *expected_ssh[64];
    char *expected_scp[64];
    size_t count = 0;
    char **argv = NULL;

    expected_ssh[count++] = (char *)"ssh";
    expected_ssh[count++] = (char *)"-T";
    expected_scp[0] = (char *)"scp";
    {
        size_t scp_count = 1;

        for (size_t i = 0; i < sizeof options / sizeof options[0]; i++) {
            expected_ssh[count++] = (char *)"-o";
            expected_ssh[count++] = (char *)options[i];
            if (i == 1) {
                expected_ssh[count++] = (char *)"-i";
                expected_ssh[count++] = (char *)opts.identity;
            }
            expected_scp[scp_count++] = (char *)"-o";
            expected_scp[scp_count++] = (char *)options[i];
            if (i == 1) {
                expected_scp[scp_count++] = (char *)"-i";
                expected_scp[scp_count++] = (char *)opts.identity;
            }
        }
        for (size_t i = 0; i < 3; i++) {
            expected_ssh[count++] = (char *)ssh_operands[i];
        }
        expected_ssh[count] = NULL;
        expected_scp[scp_count++] = (char *)scp_operands[0];
        expected_scp[scp_count++] = (char *)scp_operands[1];
        expected_scp[scp_count] = NULL;
    }

    CHECK(sshc_build_argv(SSHC_KIND_SSH, &opts, ssh_operands, 3, &argv) == 0,
          "ssh argv builds");
    expect_argv(argv, (const char *const *)expected_ssh, "ssh golden argv");
    sshc_argv_free(argv);
    argv = NULL;

    CHECK(sshc_build_argv(SSHC_KIND_SCP, &opts, scp_operands, 2, &argv) == 0,
          "scp argv builds");
    expect_argv(argv, (const char *const *)expected_scp, "scp golden argv");
    sshc_argv_free(argv);
    argv = NULL;

    /* TOFU fallback: that single connection uses accept-new. */
    opts.strict_yes = 0;
    CHECK(sshc_build_argv(SSHC_KIND_SSH, &opts, ssh_operands, 3, &argv) == 0,
          "accept-new argv builds");
    if (argv != NULL) {
        int found = 0;

        for (size_t i = 0; argv[i] != NULL; i++) {
            if (strcmp(argv[i], "StrictHostKeyChecking=accept-new") == 0) {
                found = 1;
            }
            CHECK(strcmp(argv[i], "StrictHostKeyChecking=yes") != 0,
                  "accept-new replaces the strict value");
        }
        CHECK(found, "StrictHostKeyChecking=accept-new emitted");
    }
    sshc_argv_free(argv);
    argv = NULL;

    CHECK(sshc_build_argv(SSHC_KIND_SSH, NULL, NULL, 0, &argv) == EINVAL,
          "NULL options rejected");
    sshc_argv_free(NULL);
}

static void test_sentinel(void) {
    sshc_sentinel_spec spec = {.prefix = "STACKCTL_RC="};
    int remote_rc = -1;
    char *args[] = {"/bin/sh", "-c", "echo STACKCTL_RC=7", NULL};

    CHECK(sshc_exec(args, 10, &spec, &remote_rc) == 0, "sentinel exec succeeds");
    CHECK(remote_rc == 7, "sentinel value 7 parsed");

    remote_rc = -1;
    {
        char *overrides[] = {"/bin/sh", "-c",
                             "echo STACKCTL_RC=1; echo STACKCTL_RC=0; exit 9",
                             NULL};

        CHECK(sshc_exec(overrides, 10, &spec, &remote_rc) == 0,
              "sentinel exec succeeds despite child exit 9");
        CHECK(remote_rc == 0, "final-line sentinel wins over ssh exit code");
    }

    /* No sentinel: the child's own status is the remote status. */
    remote_rc = -1;
    {
        char *args3[] = {"/bin/sh", "-c", "exit 3", NULL};

        CHECK(sshc_exec(args3, 10, &spec, &remote_rc) == 0,
              "no-sentinel exec succeeds");
        CHECK(remote_rc == 3, "child exit 3 reported");
    }

    /* No sentinel at all (spec NULL) still reports the exit code. */
    remote_rc = -1;
    {
        char *args4[] = {"/bin/sh", "-c", "exit 4", NULL};

        CHECK(sshc_exec(args4, 10, NULL, &remote_rc) == 0,
              "NULL sentinel spec accepted");
        CHECK(remote_rc == 4, "child exit 4 reported");
    }
}

static void test_reconnect(void) {
    sshc_sentinel_spec no_reconnect = {.prefix = "STACKCTL_RC="};
    sshc_sentinel_spec reconnect = {.prefix = "STACKCTL_RC=",
                                    .remote_rc_path = "/run/stackctl-setup/rc",
                                    .reconnect_argv = NULL};
    char *reader[] = {"/bin/sh", "-c", "printf '42\\n'", NULL};
    char *args255[] = {"/bin/sh", "-c", "exit 255", NULL};
    int remote_rc = -1;

    CHECK(sshc_exec(args255, 10, &no_reconnect, &remote_rc) == ENOTCONN,
          "exit 255 without sentinel is a transport failure");
    CHECK(sshc_exec(args255, 10, NULL, &remote_rc) == ENOTCONN,
          "exit 255 without spec is a transport failure");

    reconnect.reconnect_argv = reader;
    remote_rc = -1;
    CHECK(sshc_exec(args255, 10, &reconnect, &remote_rc) == 0,
          "exit 255 reconnect-once succeeds");
    CHECK(remote_rc == 42, "reconnect reads the remote rc value");
}

static void test_auth_classification(void) {
    int remote_rc = -1;
    char *auth[] = {"/bin/sh", "-c",
                    "printf 'Permission denied (publickey).\\n' >&2; exit 255",
                    NULL};
    char *bad_permissions[] =
        {"/bin/sh", "-c",
         "printf 'Load key \"/k\": bad permissions\\n' >&2; exit 255", NULL};
    char *transport[] =
        {"/bin/sh", "-c",
         "printf 'ssh: connect to host x port 22: Connection refused\\n' >&2; "
         "exit 255",
         NULL};

    CHECK(sshc_exec(auth, 10, NULL, &remote_rc) == SSHC_EAUTH,
          "Permission denied is classified as authentication failure");
    CHECK(sshc_exec(bad_permissions, 10, NULL, &remote_rc) == SSHC_EAUTH,
          "unreadable/overshared key is classified as authentication failure");
    CHECK(sshc_exec(transport, 10, NULL, &remote_rc) == ENOTCONN,
          "connection refused stays a transport failure");
}

static void test_remote_stderr_reaches_cli_stderr(void) {
    char template[] = "/tmp/stackctl-ssh-stderr-XXXXXX";
    char buffer[4096];
    int capture_fd = mkstemp(template);
    int saved_stderr;
    ssize_t got;
    int remote_rc = -1;
    char *cmd[] = {"/bin/sh", "-c",
                   "printf 'remote-setup-diagnostic\\n' >&2; exit 0", NULL};

    CHECK(capture_fd >= 0, "stderr capture file created");
    if (capture_fd < 0) {
        return;
    }
    fflush(stderr);
    saved_stderr = dup(STDERR_FILENO);
    CHECK(saved_stderr >= 0, "stderr duplicated");
    CHECK(dup2(capture_fd, STDERR_FILENO) == STDERR_FILENO,
          "stderr redirected to the capture file");
    CHECK(sshc_exec(cmd, 10, NULL, &remote_rc) == 0,
          "remote command with stderr succeeds");
    fflush(stderr);
    CHECK(dup2(saved_stderr, STDERR_FILENO) == STDERR_FILENO,
          "stderr restored");
    close(saved_stderr);
    CHECK(lseek(capture_fd, 0, SEEK_SET) == 0, "capture rewinds");
    got = read(capture_fd, buffer, sizeof buffer - 1);
    if (got < 0) {
        got = 0;
    }
    buffer[got] = '\0';
    CHECK(strstr(buffer, "remote-setup-diagnostic") != NULL,
          "remote child stderr bytes reach the CLI stderr");
    close(capture_fd);
    (void)unlink(template);
}

static void test_large_stderr_is_forwarded_and_classified(void) {
    char template[] = "/tmp/stackctl-ssh-large-stderr-XXXXXX";
    int capture_fd = mkstemp(template);
    int saved_stderr;
    int remote_rc = 0;
    char *argv[] = {
        "/bin/sh", "-c",
        "i=0; while [ $i -lt 8192 ]; do "
        "printf 'xxxxxxxxxxxxxxxx' >&2; i=$((i+1)); done; "
        "printf 'Permission denied (publickey).\\n' >&2; exit 255",
        NULL,
    };
    off_t forwarded;

    CHECK(capture_fd >= 0, "large stderr capture file created");
    if (capture_fd < 0) {
        return;
    }
    fflush(stderr);
    saved_stderr = dup(STDERR_FILENO);
    CHECK(saved_stderr >= 0, "large stderr duplicated");
    CHECK(dup2(capture_fd, STDERR_FILENO) == STDERR_FILENO,
          "large stderr redirected to the capture file");
    CHECK(sshc_exec(argv, 30, NULL, &remote_rc) == SSHC_EAUTH,
          "large stderr is still classified after bounding the copy");
    fflush(stderr);
    CHECK(dup2(saved_stderr, STDERR_FILENO) == STDERR_FILENO,
          "large stderr restored");
    close(saved_stderr);
    forwarded = lseek(capture_fd, 0, SEEK_END);
    CHECK(forwarded >= 131072,
          "all large stderr bytes are forwarded to the CLI stderr");
    close(capture_fd);
    (void)unlink(template);
}

static void test_auth_classification_forces_c_locale(void) {
    const char *old_locale = getenv("LC_ALL");
    char *saved = old_locale != NULL ? strdup(old_locale) : NULL;
    int remote_rc = -1;
    char *cmd[] = {
        "/bin/sh", "-c",
        "if [ \"$LC_ALL\" = C ]; then "
        "printf 'Permission denied (publickey).\\n' >&2; exit 255; "
        "else printf 'refusee\\n' >&2; exit 255; fi",
        NULL};

    CHECK(setenv("LC_ALL", "fr_FR.UTF-8", 1) == 0,
          "parent locale set to a non-C locale");
    CHECK(sshc_exec(cmd, 10, NULL, &remote_rc) == SSHC_EAUTH,
          "auth classification works with LC_ALL forced to C for ssh");
    if (saved != NULL) {
        (void)setenv("LC_ALL", saved, 1);
        free(saved);
    } else {
        (void)unsetenv("LC_ALL");
    }
}

static void test_timeout(void) {
    sshc_sentinel_spec spec = {.prefix = "STACKCTL_RC="};
    int remote_rc = -1;
    char *slow[] = {"/bin/sh", "-c", "sleep 30", NULL};

    CHECK(sshc_exec(slow, 1, &spec, &remote_rc) == ETIMEDOUT,
          "timeout returns ETIMEDOUT");

    /* Child ignores SIGTERM: escalation to SIGKILL after the 5 s grace. */
    {
        char *stubborn[] = {"/bin/sh", "-c",
                            "trap '' TERM; while :; do sleep 1; done", NULL};

        CHECK(sshc_exec(stubborn, 1, &spec, &remote_rc) == ETIMEDOUT,
              "ignored SIGTERM still ends in ETIMEDOUT via SIGKILL");
    }
}

static int g_abort;
static int test_abort_check(void *user) {
    (void)user;
    return g_abort;
}

static void test_abort_hook(void) {
    sshc_sentinel_spec spec = {.prefix = "STACKCTL_RC="};
    int remote_rc = -1;
    char *slow[] = {"/bin/sh", "-c", "sleep 30", NULL};

    /* Unset hook: the child is allowed to finish normally. */
    g_abort = 0;
    sshc_set_abort_hook(NULL, NULL);
    {
        char *quick[] = {"/bin/sh", "-c", "printf 'STACKCTL_RC=0\\n'", NULL};

        CHECK(sshc_exec(quick, 10, &spec, &remote_rc) == 0,
              "no abort hook: exec completes");
    }

    /*
     * A set hook aborts the running child: the process group is torn down and
     * sshc_exec reports EINTR rather than the child's own status.
     */
    g_abort = 1;
    sshc_set_abort_hook(test_abort_check, NULL);
    CHECK(sshc_exec(slow, 30, &spec, &remote_rc) == EINTR,
          "abort hook returns EINTR");
    sshc_set_abort_hook(NULL, NULL);
}

static int progress_calls;
static int progress_last_elapsed;

static void count_progress(void *user, int elapsed_sec) {
    (void)user;
    progress_calls++;
    progress_last_elapsed = elapsed_sec;
}

static void test_progress_hook(void) {
    int remote_rc = -1;
    char *slow[] = {"/bin/sh", "-c", "sleep 0.3", NULL};
    char *quick[] = {"/bin/sh", "-c", "exit 0", NULL};

    /* Interval 0 is the test seam: report on every poll of a running child. */
    progress_calls = 0;
    progress_last_elapsed = -1;
    sshc_set_progress_hook(count_progress, NULL, 0);
    CHECK(sshc_exec(slow, 10, NULL, &remote_rc) == 0,
          "progress exec completes");
    CHECK(progress_calls >= 2, "a long-running child reports progress repeatedly");
    CHECK(progress_last_elapsed >= 0, "progress carries a non-negative elapsed time");

    /* Cleared hook: a short child produces no further reports. */
    sshc_set_progress_hook(NULL, NULL, 0);
    progress_calls = 0;
    CHECK(sshc_exec(quick, 10, NULL, &remote_rc) == 0,
          "exec after clearing the progress hook completes");
    CHECK(progress_calls == 0, "cleared progress hook stays silent");

    /* A positive interval suppresses the immediate report for a fast child. */
    progress_calls = 0;
    sshc_set_progress_hook(count_progress, NULL, 30);
    CHECK(sshc_exec(quick, 10, NULL, &remote_rc) == 0,
          "interval exec completes");
    CHECK(progress_calls == 0, "positive interval does not fire before it elapses");
    sshc_set_progress_hook(NULL, NULL, 0);
}

static void test_local_exec_failure_is_not_remote_127(void) {
    int remote_rc = -1;
    char *missing[] = {"/tmp/stackctl-definitely-missing-tool-xyz", NULL};

    /* A tool that cannot be exec'd must surface as a local errno, never as a
     * remote command exiting 127. */
    CHECK(sshc_exec(missing, 10, NULL, &remote_rc) == ENOENT,
          "missing executable returns ENOENT");
    CHECK(remote_rc == -1, "missing executable leaves the remote status unset");
}

static void read_tmpfile(FILE *f, char *buf, size_t cap, size_t *len_out) {
    size_t total = 0;

    rewind(f);
    while (total < cap) {
        size_t got = fread(buf + total, 1, cap - total, f);

        total += got;
        if (got == 0) {
            break;
        }
    }
    *len_out = total;
}

static void test_capture_plain_stdout(void) {
    FILE *sink = tmpfile();
    int remote_rc = -1;
    char *args[] = {"/bin/sh", "-c", "printf 'a\\nb\\nc\\n'", NULL};
    char buf[64];
    size_t len = 0;

    CHECK(sink != NULL, "tmpfile sink opens");
    if (sink == NULL) {
        return;
    }
    CHECK(sshc_exec_capture(args, 10, NULL, &remote_rc, sink) == 0,
          "capture plain exec succeeds");
    read_tmpfile(sink, buf, sizeof buf, &len);
    CHECK(len == 6 && memcmp(buf, "a\nb\nc\n", 6) == 0,
          "capture plain writes exact stdout bytes");
    fclose(sink);
}

static void test_capture_sentinel_excluded(void) {
    FILE *sink = tmpfile();
    sshc_sentinel_spec spec = {.prefix = "STACKCTL_RC="};
    int remote_rc = -1;
    char *args[] = {"/bin/sh", "-c",
                    "printf 'payload\\nSTACKCTL_RC=7\\n'", NULL};
    char buf[64];
    size_t len = 0;

    CHECK(sink != NULL, "tmpfile sink opens");
    if (sink == NULL) {
        return;
    }
    CHECK(sshc_exec_capture(args, 10, &spec, &remote_rc, sink) == 0,
          "capture sentinel exec succeeds");
    CHECK(remote_rc == 7, "capture sentinel reports remote rc 7");
    read_tmpfile(sink, buf, sizeof buf, &len);
    CHECK(len == 8 && memcmp(buf, "payload\n", 8) == 0,
          "capture excludes the sentinel line from the sink");
    fclose(sink);
}

static void test_capture_null_sink_matches_exec(void) {
    int exec_rc = -1;
    int capture_rc = -1;
    char *args[] = {"/bin/sh", "-c", "printf 'x\\n'; exit 3", NULL};

    CHECK(sshc_exec(args, 10, NULL, &exec_rc) == 0, "exec reference succeeds");
    CHECK(sshc_exec_capture(args, 10, NULL, &capture_rc, NULL) == 0,
          "capture NULL sink succeeds");
    CHECK(capture_rc == exec_rc, "capture NULL sink matches exec remote rc");
}

static void test_capture_sink_write_failure_returns_eio(void) {
    int pipe_fds[2];
    FILE *sink;
    int remote_rc = -1;
    char *args[] = {"/bin/sh", "-c", "printf 'data\\n'", NULL};

    CHECK(pipe(pipe_fds) == 0, "pipe for failing sink");
    if (pipe(pipe_fds) != 0) {
        return;
    }
    close(pipe_fds[1]);
    sink = fdopen(pipe_fds[0], "w");
    CHECK(sink != NULL, "fdopen wraps the write-failing descriptor");
    if (sink == NULL) {
        close(pipe_fds[0]);
        return;
    }
    /* Unbuffered: the write fails during the drain, so the EIO must be
     * propagated from the drain path rather than only caught by a final flush. */
    (void)setvbuf(sink, NULL, _IONBF, 0);
    CHECK(sshc_exec_capture(args, 10, NULL, &remote_rc, sink) == EIO,
          "capture returns EIO when the sink write fails");
    fclose(sink);
}

/*
 * A child that prints two lines and then blocks long past a short timeout must
 * still deliver those bytes to the sink. A partial bundle has to survive a
 * timeout: the capture path may not defer all sink writes to a completed run.
 */
static void test_capture_timeout_keeps_bytes(void) {
    FILE *sink = tmpfile();
    int remote_rc = -1;
    char *args[] = {"/bin/sh", "-c", "printf 'a\\nb\\n'; sleep 30", NULL};
    char buf[64];
    size_t len = 0;

    CHECK(sink != NULL, "timeout sink opens");
    if (sink == NULL) {
        return;
    }
    CHECK(sshc_exec_capture(args, 1, NULL, &remote_rc, sink) == ETIMEDOUT,
          "capture timeout returns ETIMEDOUT");
    read_tmpfile(sink, buf, sizeof buf, &len);
    CHECK(len == 4 && memcmp(buf, "a\nb\n", 4) == 0,
          "capture timeout still writes the bytes printed before the timeout");
    fclose(sink);
}

/* Whole milliseconds between two CLOCK_MONOTONIC readings. */
static long elapsed_test_millis(const struct timespec *start,
                                const struct timespec *now) {
    return (now->tv_sec - start->tv_sec) * 1000L +
           (now->tv_nsec - start->tv_nsec) / 1000000L;
}

typedef struct {
    struct timespec start;
    int delay_ms;
} abort_delay;

static int delayed_abort(void *user) {
    abort_delay *state = user;
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return elapsed_test_millis(&state->start, &now) >= state->delay_ms;
}

/*
 * An abort after the child has printed must not discard those bytes: the sink
 * keeps everything the child produced before the process group is torn down.
 */
static void test_capture_abort_keeps_bytes(void) {
    FILE *sink = tmpfile();
    int remote_rc = -1;
    char *args[] = {"/bin/sh", "-c", "printf 'a\\nb\\n'; sleep 30", NULL};
    abort_delay state = {.delay_ms = 200};
    char buf[64];
    size_t len = 0;

    CHECK(sink != NULL, "abort sink opens");
    if (sink == NULL) {
        return;
    }
    clock_gettime(CLOCK_MONOTONIC, &state.start);
    sshc_set_abort_hook(delayed_abort, &state);
    CHECK(sshc_exec_capture(args, 30, NULL, &remote_rc, sink) == EINTR,
          "capture abort returns EINTR");
    sshc_set_abort_hook(NULL, NULL);
    read_tmpfile(sink, buf, sizeof buf, &len);
    CHECK(len == 4 && memcmp(buf, "a\nb\n", 4) == 0,
          "capture abort still writes the bytes printed before the abort");
    fclose(sink);
}

static size_t tmpfile_size(FILE *f) {
    if (fseek(f, 0, SEEK_END) != 0) {
        return 0;
    }
    long end = ftell(f);

    return end < 0 ? 0 : (size_t)end;
}

static long max_rss_kb(void) {
    struct rusage usage;

    if (getrusage(RUSAGE_SELF, &usage) != 0) {
        return 0;
    }
    return usage.ru_maxrss;
}

/*
 * A sink-backed capture streams; it must not accumulate the whole stdout stream
 * in memory. A 32 MiB output reaches the sink in full while the process's peak
 * RSS grows by far less than the stream size.
 */
static void test_capture_streams_without_buffering_whole_stream(void) {
    FILE *sink = tmpfile();
    int remote_rc = -1;
    const size_t out_bytes = 32u * 1024u * 1024u;
    char cmd[128];
    char *args[] = {"/bin/sh", "-c", cmd, NULL};
    long before;
    long after;

    CHECK(sink != NULL, "streaming sink opens");
    if (sink == NULL) {
        return;
    }
    snprintf(cmd, sizeof cmd,
             "head -c %zu /dev/zero | tr '\\0' 'a'", out_bytes);
    before = max_rss_kb();
    CHECK(sshc_exec_capture(args, 30, NULL, &remote_rc, sink) == 0,
          "large sink-backed capture succeeds");
    after = max_rss_kb();
    CHECK(tmpfile_size(sink) == out_bytes,
          "large sink-backed capture writes every byte");
    CHECK(after - before < (long)(out_bytes / 1024u / 2u),
          "sink-backed capture does not retain the whole stream in memory");
    fclose(sink);
}

int main(void) {
    test_golden_argv();
    test_sentinel();
    test_reconnect();
    test_auth_classification();
    test_auth_classification_forces_c_locale();
    test_large_stderr_is_forwarded_and_classified();
    test_remote_stderr_reaches_cli_stderr();
    test_timeout();
    test_abort_hook();
    test_progress_hook();
    test_local_exec_failure_is_not_remote_127();
    test_capture_plain_stdout();
    test_capture_sentinel_excluded();
    test_capture_null_sink_matches_exec();
    test_capture_sink_write_failure_returns_eio();
    test_capture_timeout_keeps_bytes();
    test_capture_abort_keeps_bytes();
    test_capture_streams_without_buffering_whole_stream();

    if (failures != 0) {
        fprintf(stderr, "ssh_test: %d failure(s)\n", failures);
        return 1;
    }
    return 0;
}
