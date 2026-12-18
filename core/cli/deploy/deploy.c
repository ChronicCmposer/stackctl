/*
 * deploy.c — `stackctl deploy` (spec §4 deploy, §7 release model).
 *
 * Pipeline: provenance gate -> freshness gate (unless --skip-build/rollback) ->
 * AMI-region preflight -> release publish or immutable-tag verification ->
 * infra-stack change set with preview + confirmation -> execute/wait -> record
 * the release in state. Rollback is `deploy --tag <vX.Y.Z>` against an existing
 * verified release.
 */

#include "deploy_internal.h"
#include "stackctl_aws.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "libaws/aws.h"
#include "libaws/crypto.h"
#include "libaws/ec2.h"
#include "libaws/s3.h"
#include "libaws/ssm.h"
#include "libaws/iam.h"
#include "template_check.h"
#include "yyjson.h"

/* ------------------------------------------------------------------------- */
/* Test seam                                                                 */
/* ------------------------------------------------------------------------- */

static const deploy_ops *test_ops;
static void *test_ops_ud;

/* Production stage context: the project identity and target region. */
struct prod_context {
    const char *project;
    const char *region;
    const char *bazel;
    const char *release_config; /* BAZEL_RELEASE_CONFIG value */
    FILE *err;                  /* diagnostic stream for publish failures */
    const deploy_ops *ops; /* complete_ops, for optional in-vtable seams */
    void *ops_ud;
    /*
     * Artifacts enumerated and validated by preflight_publish, handed to the
     * immediately following publish step so it does not repeat the same local
     * `bazel cquery`. Owned by this context until taken or freed.
     */
    char *pending_publish_paths;
};

void deploy_set_ops_for_test(const deploy_ops *ops, void *ud) {
    test_ops = ops;
    test_ops_ud = ud;
}

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

typedef struct buffer {
    char *data;
    size_t len;
    size_t cap;
} buffer;

static int buffer_append(buffer *buf, const char *text, size_t len) {
    size_t need = buf->len + len + 1;

    if (need > buf->cap) {
        size_t cap = buf->cap != 0 ? buf->cap : 512;
        char *grown;

        while (cap < need) {
            cap *= 2;
        }
        grown = realloc(buf->data, cap);
        if (grown == NULL) {
            return ENOMEM;
        }
        buf->data = grown;
        buf->cap = cap;
    }
    memcpy(buf->data + buf->len, text, len);
    buf->len += len;
    buf->data[buf->len] = '\0';
    return 0;
}

static void sha256_hex(const void *data, size_t len, char out[65]) {
    uint8_t digest[32];
    static const char hex[] = "0123456789abcdef";

    libaws_crypto_sha256(data, len, digest);
    for (size_t i = 0; i < sizeof(digest); i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[64] = '\0';
}

static int run_capture(const char *command, char **out) {
    FILE *pipe = popen(command, "r");
    buffer captured = {0};
    char chunk[512];
    size_t n;
    int status;

    if (pipe == NULL) {
        return errno != 0 ? errno : EIO;
    }
    while ((n = fread(chunk, 1, sizeof(chunk), pipe)) > 0) {
        if (buffer_append(&captured, chunk, n) != 0) {
            pclose(pipe);
            free(captured.data);
            return ENOMEM;
        }
    }
    status = pclose(pipe);
    if (status == -1) {
        free(captured.data);
        return errno != 0 ? errno : EIO;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        free(captured.data);
        return EIO;
    }
    if (captured.data == NULL) {
        captured.data = strdup("");
        if (captured.data == NULL) {
            return ENOMEM;
        }
    }
    *out = captured.data;
    return 0;
}

/* Return the first whitespace-delimited token of `text`, or NULL. */
static char *first_token(char *text) {
    char *start = text;

    while (*start == ' ' || *start == '\t' || *start == '\n') {
        start++;
    }
    if (*start == '\0') {
        return NULL;
    }
    {
        char *end = start;

        while (*end != '\0' && *end != ' ' && *end != '\t' && *end != '\n') {
            end++;
        }
        *end = '\0';
    }
    return start;
}

static int tag_is_semver(const char *tag) {
    const char *p;

    if (tag == NULL || tag[0] != 'v') {
        return 0;
    }
    p = tag + 1;
    for (int part = 0; part < 3; part++) {
        const char *digits = p;

        while (*p >= '0' && *p <= '9') {
            p++;
        }
        if (p == digits) {
            return 0;
        }
        if (part < 2) {
            if (*p != '.') {
                return 0;
            }
            p++;
        }
    }
    return *p == '\0';
}

int deploy_tag_is_semver_for_test(const char *tag) {
    return tag_is_semver(tag);
}

/* A release commit is 40-64 lowercase hex characters (git SHA-1 or SHA-256). */
static int commit_is_hex(const char *commit) {
    size_t len = 0;

    if (commit == NULL) {
        return 0;
    }
    while (commit[len] != '\0') {
        char c = commit[len];

        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return 0;
        }
        len++;
    }
    return len >= 40 && len <= 64;
}

/*
 * Render the validated BAZEL_RELEASE_CONFIG value as a shell-quoted
 * `--config=<value>` token for release Bazel invocations. Returns 0, EINVAL
 * on an invalid/empty config value, or ENAMETOOLONG when `out` is too small.
 */
static int deploy_release_config_flag(const char *release_config, char *out,
                                      size_t cap) {
    char token[768];
    int rc;

    if (!config_bazel_release_config_is_valid(release_config)) {
        return EINVAL;
    }
    rc = snprintf(token, sizeof(token), "--config=%s", release_config);
    if (rc < 0 || (size_t)rc >= sizeof(token)) {
        return ENAMETOOLONG;
    }
    if (deploy_shell_quote(token, out, cap) != 0) {
        return ENAMETOOLONG;
    }
    return 0;
}

/*
 * Scan `*cursor` for the next newline-delimited semver tag. On success writes
 * the tag to `tag`, advances `*cursor` past it and returns 1; returns 0 at the
 * end of the input (and sets `*cursor` to NULL). Shared by the provenance scan
 * and the ambiguity diagnostic so the two cannot drift.
 */
static int scan_next_semver_tag(const char **cursor, char *tag, size_t cap) {
    const char *p = *cursor;

    while (p != NULL && *p != '\0') {
        const char *newline = strchr(p, '\n');
        size_t len = newline != NULL ? (size_t)(newline - p) : strlen(p);
        const char *next = newline != NULL ? newline + 1 : NULL;

        if (len > 0 && len < cap) {
            memcpy(tag, p, len);
            tag[len] = '\0';
            if (tag_is_semver(tag)) {
                *cursor = next;
                return 1;
            }
        }
        p = next;
    }
    *cursor = NULL;
    return 0;
}

/*
 * Copy `in` into `out` as a POSIX single-quoted word, replacing each embedded
 * `'` with `'\''`. Returns 0 or ENAMETOOLONG (out is never left unterminated).
 */
int deploy_shell_quote(const char *in, char *out, size_t cap) {
    size_t used = 0;

    if (in == NULL || out == NULL || cap == 0) {
        return EINVAL;
    }
    out[used++] = '\'';
    for (const char *p = in; *p != '\0'; p++) {
        if (*p == '\'') {
            static const char escaped[] = "'\\''";
            if (used + sizeof(escaped) > cap) {
                out[cap - 1] = '\0';
                return ENAMETOOLONG;
            }
            memcpy(out + used, escaped, sizeof(escaped) - 1);
            used += sizeof(escaped) - 1;
        } else {
            if (used + 2 > cap) {
                out[cap - 1] = '\0';
                return ENAMETOOLONG;
            }
            out[used++] = *p;
        }
    }
    if (used + 2 > cap) {
        out[cap - 1] = '\0';
        return ENAMETOOLONG;
    }
    out[used++] = '\'';
    out[used] = '\0';
    return 0;
}

/* Conservative Bazel label charset: enough for `//pkg:target`, config suffixes
 * and version-like names, but never a quote, paren, space, comma or shell
 * metacharacter. Keeps comma-separated input safe to splice into a shell
 * command and a Bazel query expression. */
static int deploy_label_char(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '/' || c == ':' || c == '.' ||
           c == '_' || c == '+' || c == '~' || c == '-' || c == '%';
}

/* Validate a comma-separated label list: no NULL/empty, no empty field, every
 * field non-empty and confined to deploy_label_char(). Returns 0 or EINVAL. */
static int deploy_validate_targets(const char *csv) {
    const char *p;

    if (csv == NULL || *csv == '\0') {
        return EINVAL;
    }
    p = csv;
    while (1) {
        const char *field = p;

        while (*p != ',' && *p != '\0') {
            if (!deploy_label_char(*p)) {
                return EINVAL;
            }
            p++;
        }
        if (p == field) {
            return EINVAL; /* empty field: leading, trailing or doubled comma */
        }
        if (*p == '\0') {
            break;
        }
        p++; /* skip the comma */
        if (*p == '\0') {
            return EINVAL; /* trailing comma leaves an empty field */
        }
    }
    return 0;
}

int deploy_targets_csv_to_list(const char *csv, char *out, size_t cap) {
    size_t used = 0;
    const char *p;

    if (out == NULL || cap == 0 || deploy_validate_targets(csv) != 0) {
        return EINVAL;
    }
    for (p = csv; *p != '\0'; p++) {
        char c = *p == ',' ? ' ' : *p;

        if (used + 1 >= cap) {
            out[cap - 1] = '\0';
            return ENAMETOOLONG;
        }
        out[used++] = c;
    }
    out[used] = '\0';
    return 0;
}

int deploy_cquery_expr(const char *csv, char *out, size_t cap) {
    static const char prefix[] = "set(";
    size_t used = 0;
    const char *p;

    if (out == NULL || cap == 0 || deploy_validate_targets(csv) != 0) {
        return EINVAL;
    }
    if (cap < sizeof(prefix) + 1) {
        out[cap - 1] = '\0';
        return ENAMETOOLONG;
    }
    memcpy(out, prefix, sizeof(prefix) - 1);
    used = sizeof(prefix) - 1;
    for (p = csv; *p != '\0'; p++) {
        char c = *p == ',' ? ' ' : *p;

        if (used + 2 > cap) {
            out[cap - 1] = '\0';
            return ENAMETOOLONG;
        }
        out[used++] = c;
    }
    if (used + 2 > cap) {
        out[cap - 1] = '\0';
        return ENAMETOOLONG;
    }
    out[used++] = ')';
    out[used] = '\0';
    return 0;
}

/* Append `tag` only when the whole tag (plus separator) fits; never clip a
 * tag mid-word. Returns 1 when appended, 0 when the list is full. */
static int append_tag_list(char *out, size_t cap, size_t *used,
                           const char *tag) {
    size_t separator = *used != 0 ? 2 : 0;
    size_t need = strlen(tag) + separator + 1;
    int rc;

    if (need > cap - *used) {
        return 0;
    }
    rc = snprintf(out + *used, cap - *used, "%s%s", *used != 0 ? ", " : "",
                  tag);
    if (rc < 0 || (size_t)rc >= cap - *used) {
        return 0;
    }
    *used += (size_t)rc;
    return 1;
}

size_t deploy_ambiguous_tag_error(const char *tags_output, char *out,
                                  size_t cap) {
    enum { TAG_LIST_RESERVE = 48 };
    char tags[384] = {0};
    char line[128];
    size_t tag_cap = sizeof(tags) - TAG_LIST_RESERVE;
    size_t found = 0;
    size_t emitted = 0;
    size_t used = 0;
    const char *cursor;

    if (out == NULL || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (tags_output == NULL) {
        return 0;
    }
    cursor = tags_output;
    while (scan_next_semver_tag(&cursor, line, sizeof(line))) {
        found++;
        emitted += (size_t)append_tag_list(tags, tag_cap, &used, line);
    }
    if (found > 1) {
        if (emitted < found && used < sizeof(tags)) {
            snprintf(tags + used, sizeof(tags) - used, " … (+%zu more)",
                     found - emitted);
        }
        snprintf(out, cap,
                 "stackctl: ambiguous release identity: multiple release tags "
                 "point at HEAD: %s\n"
                 "stackctl: keep one tag, or create a release commit and "
                 "delete the extra tag(s)\n",
                 tags);
    }
    return found;
}

size_t deploy_collect_release_tags(const libaws_s3_object_list *listing, char *out,
                                   size_t cap) {
    size_t found = 0;
    size_t used = 0;

    if (out == NULL || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (listing == NULL) {
        return 0;
    }
    for (size_t i = 0; i < listing->count; i++) {
        const char *key = listing->items[i].key;
        const char *tag_start;
        const char *slash;
        char tag[128];
        size_t tag_len;

        if (key == NULL || strncmp(key, "releases/", 9) != 0) {
            continue;
        }
        tag_start = key + 9;
        slash = strchr(tag_start, '/');
        if (slash == NULL || strcmp(slash + 1, "release-manifest.txt") != 0) {
            continue;
        }
        tag_len = (size_t)(slash - tag_start);
        if (tag_len == 0 || tag_len >= sizeof(tag)) {
            continue;
        }
        memcpy(tag, tag_start, tag_len);
        tag[tag_len] = '\0';
        if (!tag_is_semver(tag)) {
            continue;
        }
        append_tag_list(out, cap, &used, tag);
        found++;
    }
    return found;
}

int deploy_manifest_line(const char *sha, const char *member, char *out,
                         size_t cap) {
    int rc;

    if (sha == NULL || member == NULL || out == NULL) {
        return EINVAL;
    }
    rc = snprintf(out, cap, "%s  %s\n", sha, member);
    return rc < 0 || (size_t)rc >= cap ? ENAMETOOLONG : 0;
}

int deploy_iso8601_to_epoch(const char *iso, long long *out) {
    struct tm tm = {0};
    long long epoch;

    if (iso == NULL || out == NULL) {
        return EINVAL;
    }
    if (sscanf(iso, "%4d-%2d-%2dT%2d:%2d:%2d", &tm.tm_year, &tm.tm_mon,
               &tm.tm_mday, &tm.tm_hour, &tm.tm_min, &tm.tm_sec) != 6) {
        return EINVAL;
    }
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    epoch = (long long)timegm(&tm);
    if (epoch < 0) {
        return EINVAL;
    }
    *out = epoch;
    return 0;
}

static int is_protected_tag(const deploy_release_entry *entry,
                            const char *pinned, const char *previous,
                            const char *just_uploaded) {
    return (pinned != NULL && strcmp(entry->tag, pinned) == 0) ||
           (previous != NULL && strcmp(entry->tag, previous) == 0) ||
           (just_uploaded != NULL && strcmp(entry->tag, just_uploaded) == 0);
}

size_t deploy_prune_mark(deploy_release_entry *entries, size_t count,
                         const char *pinned, const char *previous,
                         const char *just_uploaded, long long now_epoch) {
    size_t marked = 0;
    size_t manifest_count = 0;
    size_t *order;
    const long long garbage_cutoff = 24LL * 60 * 60;

    if (entries == NULL) {
        return 0;
    }
    order = calloc(count != 0 ? count : 1, sizeof(*order));
    if (order == NULL) {
        return 0;
    }
    for (size_t i = 0; i < count; i++) {
        entries[i].delete_me = 0;
        if (entries[i].manifest_epoch > 0) {
            size_t pos = manifest_count++;
            while (pos > 0 &&
                   entries[order[pos - 1]].manifest_epoch <
                       entries[i].manifest_epoch) {
                order[pos] = order[pos - 1];
                pos--;
            }
            order[pos] = i;
        }
    }
    for (size_t rank = 0; rank < manifest_count; rank++) {
        deploy_release_entry *entry = &entries[order[rank]];
        if (rank >= 10 && !is_protected_tag(entry, pinned, previous,
                                            just_uploaded)) {
            entry->delete_me = 1;
            marked++;
        }
    }
    for (size_t i = 0; i < count; i++) {
        deploy_release_entry *entry = &entries[i];
        if (entry->delete_me != 0 || entry->manifest_epoch > 0 ||
            is_protected_tag(entry, pinned, previous, just_uploaded)) {
            continue;
        }
        if (entry->newest_epoch > 0 &&
            now_epoch - entry->newest_epoch > garbage_cutoff) {
            entry->delete_me = 1;
            marked++;
        }
    }
    free(order);
    return marked;
}

static int ssm_fetch(const char *profile, const char *region, const char *name,
                     char *out, size_t cap) {
    libaws_ctx *aws = NULL;
    libaws_ssm_client *client = NULL;
    libaws_ssm_parameter parameter = {0};
    int rc;

    rc = stackctl_aws_init(&aws, profile);
    if (rc != 0) {
        return rc;
    }
    libaws_set_abort_hook(aws, cli_abort_check, NULL);
    rc = libaws_ssm_client_init(&client, aws, region);
    if (rc == 0) {
        rc = libaws_ssm_get_parameter(client, name, 0, &parameter);
    }
    if (rc == 0) {
        snprintf(out, cap, "%s",
                 parameter.value != NULL ? parameter.value : "");
    }
    libaws_ssm_parameter_free(&parameter);
    libaws_ssm_client_free(client);
    libaws_ctx_destroy(aws);
    return rc;
}

static int s3_open(const char *profile, const char *region, libaws_ctx **aws_out,
                   libaws_s3_client **client_out) {
    libaws_ctx *aws = NULL;
    libaws_s3_client *client = NULL;
    int rc;

    rc = stackctl_aws_init(&aws, profile);
    if (rc != 0) {
        return rc;
    }
    libaws_set_abort_hook(aws, cli_abort_check, NULL);
    rc = libaws_s3_client_init(&client, aws, region);
    if (rc != 0) {
        libaws_ctx_destroy(aws);
        return rc;
    }
    *aws_out = aws;
    *client_out = client;
    return 0;
}

static void s3_close(libaws_ctx *aws, libaws_s3_client *client) {
    libaws_s3_client_free(client);
    libaws_ctx_destroy(aws);
}

static int make_camel_arch(const char *arch, char *out, size_t cap) {
    size_t used = 0;
    int rc = snprintf(out, cap, "AmiId");

    if (rc < 0 || (size_t)rc >= cap) {
        return ENAMETOOLONG;
    }
    used = (size_t)rc;
    for (size_t i = 0; arch[i] != '\0'; i++) {
        char c = arch[i];

        if (i == 0 && c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        if (used + 1 >= cap) {
            return ENAMETOOLONG;
        }
        out[used++] = c;
    }
    out[used] = '\0';
    return 0;
}

/* ------------------------------------------------------------------------- */
/* Production stages                                                         */
/* ------------------------------------------------------------------------- */

/*
 * Verify one configured remote advertises both `refs/tags/<tag>` and the
 * peeled `refs/tags/<tag>^{}` resolving to `head_commit`. Emits a diagnostic
 * naming the failing remote and returns CLI_EXIT_VERIFY on any mismatch.
 */
static int provenance_remote_synced(const char *quoted_root,
                                    const char *remote,
                                    const char *tag,
                                    const char *head_commit) {
    char quoted_remote[512];
    char command[PATH_MAX * 6];
    char direct_ref[256];
    char peeled_ref[256];
    char *output = NULL;
    char *line;
    int direct_seen = 0;
    int peeled_match = 0;
    int rc;

    if (deploy_shell_quote(remote, quoted_remote, sizeof(quoted_remote)) != 0) {
        return CLI_EXIT_VERIFY;
    }
    rc = snprintf(direct_ref, sizeof(direct_ref), "refs/tags/%s", tag);
    if (rc < 0 || (size_t)rc >= sizeof(direct_ref)) {
        return CLI_EXIT_VERIFY;
    }
    rc = snprintf(peeled_ref, sizeof(peeled_ref), "refs/tags/%s^{}", tag);
    if (rc < 0 || (size_t)rc >= sizeof(peeled_ref)) {
        return CLI_EXIT_VERIFY;
    }
    rc = snprintf(command, sizeof(command),
                  "git -C %s ls-remote %s '%s' '%s'", quoted_root,
                  quoted_remote, direct_ref, peeled_ref);
    if (rc < 0 || (size_t)rc >= sizeof(command)) {
        return CLI_EXIT_VERIFY;
    }
    if (run_capture(command, &output) != 0) {
        fprintf(stderr,
                "stackctl: provenance gate failed: remote %s is unreachable "
                "or rejected tag lookup for %s\n",
                remote, tag);
        return CLI_EXIT_VERIFY;
    }
    line = output;
    while (*line != '\0') {
        char *newline = strchr(line, '\n');
        char *tab;

        if (newline != NULL) {
            *newline = '\0';
        }
        tab = strchr(line, '\t');
        if (tab == NULL) {
            tab = strchr(line, ' ');
        }
        if (tab != NULL) {
            char *ref;

            *tab = '\0';
            ref = tab + 1;
            while (*ref == ' ' || *ref == '\t') {
                ref++;
            }
            if (strcmp(ref, direct_ref) == 0) {
                direct_seen = 1;
            }
            if (strcmp(ref, peeled_ref) == 0 &&
                strcmp(line, head_commit) == 0) {
                peeled_match = 1;
            }
        }
        if (newline == NULL) {
            break;
        }
        line = newline + 1;
    }
    free(output);
    if (!direct_seen || !peeled_match) {
        fprintf(stderr,
                "stackctl: provenance gate failed: remote %s lacks release "
                "tag %s at HEAD %s\n",
                remote, tag, head_commit);
        return CLI_EXIT_VERIFY;
    }
    return 0;
}

static int prod_provenance(void *ud, const char *repo_root, int allow_dirty,
                           char *tag, size_t tag_cap, char *commit,
                           size_t commit_cap) {
    char command[PATH_MAX * 4];
    char quoted_root[PATH_MAX * 2];
    char *tags = NULL;
    const char *cursor;
    char selected[128] = {0};
    char head_commit[65] = {0};
    int found = 0;
    int rc;

    (void)ud;
    if (tag == NULL || commit == NULL || tag_cap == 0 || commit_cap == 0) {
        return CLI_EXIT_VERIFY;
    }
    if (deploy_shell_quote(repo_root, quoted_root, sizeof(quoted_root)) != 0) {
        return CLI_EXIT_VERIFY;
    }
    rc = snprintf(command, sizeof(command),
                  "git -C %s tag --points-at HEAD", quoted_root);
    if (rc < 0 || (size_t)rc >= sizeof(command)) {
        return CLI_EXIT_VERIFY;
    }
    if (run_capture(command, &tags) != 0) {
        return CLI_EXIT_VERIFY;
    }
    cursor = tags;
    {
        char line[128];

        while (scan_next_semver_tag(&cursor, line, sizeof(line))) {
            if (found == 0) {
                snprintf(selected, sizeof(selected), "%s", line);
            }
            found++;
        }
    }
    if (found == 0) {
        free(tags);
        return CLI_EXIT_VERIFY;
    }
    if (found > 1) {
        char message[512];

        (void)deploy_ambiguous_tag_error(tags, message, sizeof(message));
        fputs(message, stderr);
        free(tags);
        return CLI_EXIT_USAGE;
    }
    free(tags);

    /* The tag must be annotated. */
    rc = snprintf(command, sizeof(command), "git -C %s cat-file -t '%s'",
                  quoted_root, selected);
    if (rc < 0 || (size_t)rc >= sizeof(command)) {
        return CLI_EXIT_VERIFY;
    }
    {
        char *kind = NULL;

        if (run_capture(command, &kind) != 0) {
            return CLI_EXIT_VERIFY;
        }
        {
            char *token = first_token(kind);
            int annotated = token != NULL && strcmp(token, "tag") == 0;

            free(kind);
            if (!annotated) {
                return CLI_EXIT_VERIFY;
            }
        }
    }

    if (!allow_dirty) {
        rc = snprintf(command, sizeof(command),
                      "git -C %s status --porcelain", quoted_root);
        if (rc < 0 || (size_t)rc >= sizeof(command)) {
            return CLI_EXIT_VERIFY;
        }
        {
            char *status = NULL;

            if (run_capture(command, &status) != 0) {
                return CLI_EXIT_VERIFY;
            }
            if (status[0] != '\0') {
                free(status);
                return CLI_EXIT_VERIFY;
            }
            free(status);
        }
    }

    {
        char head_command[PATH_MAX * 2];
        char remote_command[PATH_MAX * 2];
        char *head = NULL;
        char *remotes = NULL;
        char *head_token;
        int remote_count = 0;
        int rc2;

        rc2 = snprintf(head_command, sizeof(head_command),
                       "git -C %s rev-parse HEAD", quoted_root);
        if (rc2 < 0 || (size_t)rc2 >= sizeof(head_command) ||
            run_capture(head_command, &head) != 0) {
            return CLI_EXIT_VERIFY;
        }
        head_token = first_token(head);
        if (head_token == NULL) {
            free(head);
            return CLI_EXIT_VERIFY;
        }
        if (strlen(head_token) >= sizeof(head_commit)) {
            free(head);
            return CLI_EXIT_VERIFY;
        }
        snprintf(head_commit, sizeof(head_commit), "%s", head_token);
        if (!commit_is_hex(head_commit)) {
            free(head);
            return CLI_EXIT_VERIFY;
        }
        rc2 = snprintf(remote_command, sizeof(remote_command),
                       "git -C %s remote", quoted_root);
        if (rc2 < 0 || (size_t)rc2 >= sizeof(remote_command) ||
            run_capture(remote_command, &remotes) != 0) {
            free(head);
            return CLI_EXIT_VERIFY;
        }
        {
            char *line = remotes;

            while (*line != '\0') {
                char *newline = strchr(line, '\n');
                size_t len = newline != NULL ? (size_t)(newline - line)
                                             : strlen(line);
                char remote[256];

                if (len >= sizeof(remote)) {
                    fprintf(stderr,
                            "stackctl: provenance gate failed: configured git "
                            "remote name is too long to verify\n");
                    free(remotes);
                    free(head);
                    return CLI_EXIT_VERIFY;
                }
                if (len > 0) {
                    memcpy(remote, line, len);
                    remote[len] = '\0';
                    if (remote[len - 1] == '\r') {
                        remote[len - 1] = '\0';
                    }
                    if (remote[0] != '\0') {
                        remote_count++;
                        if (provenance_remote_synced(quoted_root, remote,
                                                     selected,
                                                     head_token) != 0) {
                            free(remotes);
                            free(head);
                            return CLI_EXIT_VERIFY;
                        }
                    }
                }
                if (newline == NULL) {
                    break;
                }
                line = newline + 1;
            }
        }
        free(remotes);
        free(head);
        if (remote_count == 0) {
            fprintf(stderr,
                    "stackctl: provenance gate failed: no git remotes "
                    "configured to verify release tag %s\n",
                    selected);
            return CLI_EXIT_VERIFY;
        }
    }
    snprintf(tag, tag_cap, "%s", selected);
    snprintf(commit, commit_cap, "%s", head_commit);
    return 0;
}

int deploy_prod_provenance_for_test(const char *repo_root, int allow_dirty,
                                    char *tag, size_t tag_cap, char *commit,
                                    size_t commit_cap) {
    return prod_provenance(NULL, repo_root, allow_dirty, tag, tag_cap, commit,
                           commit_cap);
}

static int prod_freshness(void *ud, const char *repo_root,
                          const char *targets) {
    const struct prod_context *ctx = ud;
    const char *bazel = ctx != NULL && ctx->bazel != NULL ? ctx->bazel
                                                           : "bazel";
    char command[PATH_MAX * 8];
    char quoted_root[PATH_MAX * 2];
    char expr[PATH_MAX];
    char list[PATH_MAX];
    char config_flag[768];
    int rc;

    if (ctx == NULL ||
        deploy_release_config_flag(ctx->release_config, config_flag,
                                   sizeof(config_flag)) != 0) {
        return CLI_EXIT_FRESHNESS;
    }
    if (deploy_shell_quote(repo_root, quoted_root, sizeof(quoted_root)) != 0 ||
        deploy_cquery_expr(targets, expr, sizeof(expr)) != 0 ||
        deploy_targets_csv_to_list(targets, list, sizeof(list)) != 0) {
        return CLI_EXIT_FRESHNESS;
    }
    rc = snprintf(command, sizeof(command),
                  "cd %s && '%s' cquery --output=files %s '%s' >/dev/null "
                  "2>&1 && '%s' build --check_up_to_date %s %s >/dev/null 2>&1",
                  quoted_root, bazel, config_flag, expr, bazel, config_flag,
                  list);
    if (rc < 0 || (size_t)rc >= sizeof(command)) {
        return CLI_EXIT_FRESHNESS;
    }
    return system(command) == 0 ? 0 : CLI_EXIT_FRESHNESS;
}

int deploy_prod_freshness_for_test(const char *repo_root, const char *bazel,
                                   const char *targets,
                                   const char *release_config) {
    struct prod_context ctx = {0};

    ctx.bazel = bazel;
    ctx.release_config = release_config;
    return prod_freshness(&ctx, repo_root, targets);
}

static int prod_bucket(void *ud, const char *project, const char *region,
                       char *out, size_t cap) {
    libaws_ctx *aws = NULL;
    char *account = NULL;
    char *arn = NULL;
    char *user_id = NULL;
    int rc;

    (void)ud;
    rc = stackctl_aws_init(&aws, project);
    if (rc != 0) {
        return rc;
    }
    libaws_set_abort_hook(aws, cli_abort_check, NULL);
    rc = libaws_iam_get_caller_identity(aws, &account, &arn, &user_id);
    if (rc == 0) {
        snprintf(out, cap, "%s-artifacts-%s-%s", project,
                 account != NULL ? account : "", region);
    }
    free(account);
    free(arn);
    free(user_id);
    libaws_ctx_destroy(aws);
    return rc;
}

static int prod_resolve_ami(void *ud, const stackctl_config *cfg,
                            const char *region, const char *arch, char *out,
                            size_t cap) {
    const char *policy = config_get(cfg, "AMI_POLICY");
    char key[64];
    char suffix[16];
    const char *value;

    (void)ud;
    snprintf(suffix, sizeof(suffix), "%s",
             strcmp(arch, "amd64") == 0 ? "AMD64" : "ARM64");
    if (policy != NULL && strcmp(policy, "pinned") == 0) {
        snprintf(key, sizeof(key), "AMI_ID_%s", suffix);
        value = config_get(cfg, key);
        if (value == NULL || value[0] == '\0') {
            return ENOENT;
        }
        snprintf(out, cap, "%s", value);
        return 0;
    }
    if (policy != NULL && strcmp(policy, "ssm") == 0) {
        char name[256];

        snprintf(key, sizeof(key), "AMI_SSM_%s", suffix);
        value = config_get(cfg, key);
        if (value == NULL || value[0] == '\0') {
            return ENOENT;
        }
        snprintf(name, sizeof(name), "%s", value);
        return ssm_fetch(config_project(cfg), region, name, out, cap);
    }
    {
        char name[512];

        snprintf(name, sizeof(name), "/%s/ami/baked/latest",
                 config_project(cfg));
        return ssm_fetch(config_project(cfg), region, name, out, cap);
    }
}

static int prod_ami_exists(void *ud, const char *region, const char *ami,
                           int *found) {
    libaws_ctx *aws = NULL;
    libaws_ec2_client *client = NULL;
    libaws_ec2_image_list images = {0};
    const char *ids[1] = {ami};
    int rc;

    const struct prod_context *ctx = ud;

    rc = stackctl_aws_init(&aws, ctx != NULL ? ctx->project : "default");
    if (rc != 0) {
        return rc;
    }
    libaws_set_abort_hook(aws, cli_abort_check, NULL);
    rc = libaws_ec2_client_init(&client, aws, region);
    if (rc == 0) {
        rc = libaws_ec2_describe_images(client, ids, 1, &images);
    }
    if (rc == 0) {
        *found = images.count > 0;
    }
    libaws_ec2_image_list_free(&images);
    libaws_ec2_client_free(client);
    libaws_ctx_destroy(aws);
    return rc;
}

static int manifest_key(const char *tag, char *out, size_t cap) {
    int rc = snprintf(out, cap, "releases/%s/release-manifest.txt", tag);

    return rc < 0 || (size_t)rc >= cap ? ENAMETOOLONG : 0;
}

static int prod_release_exists(void *ud, const char *bucket, const char *tag,
                               int *exists) {
    libaws_ctx *aws = NULL;
    libaws_s3_client *client = NULL;
    char key[512];
    unsigned long long size = 0;
    char etag[LIBAWS_S3_ETAG_MAX];
    int rc;

    const struct prod_context *ctx = ud;

    rc = manifest_key(tag, key, sizeof(key));
    if (rc != 0) {
        return rc;
    }
    rc = s3_open(ctx != NULL ? ctx->project : "default",
                 ctx != NULL ? ctx->region : "us-east-1", &aws, &client);
    if (rc != 0) {
        return rc;
    }
    rc = libaws_s3_head_object(client, bucket, key, &size, etag);
    s3_close(aws, client);
    if (rc == ENOENT) {
        *exists = 0;
        return 0;
    }
    if (rc != 0) {
        return rc;
    }
    *exists = 1;
    return 0;
}

/* Verify every manifest member by read-back; return the manifest sha. */
static int prod_verify_release(void *ud, const char *bucket, const char *tag,
                               char *sha_out, size_t cap) {
    libaws_ctx *aws = NULL;
    libaws_s3_client *client = NULL;
    char key[512];
    char *manifest = NULL;
    size_t len = 0;
    int rc;

    const struct prod_context *ctx = ud;

    rc = manifest_key(tag, key, sizeof(key));
    if (rc != 0) {
        return rc;
    }
    rc = s3_open(ctx != NULL ? ctx->project : "default",
                 ctx != NULL ? ctx->region : "us-east-1", &aws, &client);
    if (rc != 0) {
        return rc;
    }
    rc = libaws_s3_get_object(client, bucket, key, &manifest, &len);
    if (rc == 0) {
        char digest[65];
        char *line = manifest;

        sha256_hex(manifest, len, digest);
        snprintf(sha_out, cap, "%s", digest);
        while (*line != '\0') {
            char *newline = strchr(line, '\n');
            char *sha = line;
            char *sep;
            char *name;
            char *payload = NULL;
            size_t payload_len = 0;
            char object_key[768];

            if (newline != NULL) {
                *newline = '\0';
            }
            while (*sha == ' ' || *sha == '\t') {
                sha++;
            }
            sep = strpbrk(sha, " \t");
            if (sep != NULL) {
                *sep++ = '\0';
                while (*sep == ' ' || *sep == '\t') {
                    sep++;
                }
                name = sep;
                {
                    size_t name_len = strlen(name);

                    while (name_len > 0 && (name[name_len - 1] == '\r' ||
                                            name[name_len - 1] == ' ')) {
                        name[--name_len] = '\0';
                    }
                }
                if (strlen(sha) != 64 || name[0] == '\0') {
                    rc = EBADMSG;
                } else if (snprintf(object_key, sizeof(object_key),
                                    "releases/%s/%s", tag, name) >=
                           (int)sizeof(object_key)) {
                    rc = ENAMETOOLONG;
                } else {
                    /* HEAD proves existence; GET verifies the member sha. */
                    unsigned long long size = 0;
                    char etag[LIBAWS_S3_ETAG_MAX];

                    rc = libaws_s3_head_object(client, bucket, object_key, &size,
                                        etag);
                    if (rc == 0) {
                        rc = libaws_s3_get_object_sha256(client, bucket, object_key,
                                                  sha, &payload, &payload_len);
                    }
                    free(payload);
                }
            } else if (sha[0] != '\0') {
                rc = EBADMSG;
            }
            if (rc == EBADMSG || rc == ENOENT) {
                rc = CLI_EXIT_VERIFY;
            }
            if (rc != 0) {
                break;
            }
            if (newline == NULL) {
                break;
            }
            line = newline + 1;
        }
    }
    free(manifest);
    s3_close(aws, client);
    return rc;
}

/* Trim a manifest member name in place; return its length. */
static size_t trim_member_name(char *name) {
    size_t len = strlen(name);

    while (len > 0 && (name[len - 1] == '\r' || name[len - 1] == ' ' ||
                       name[len - 1] == '\t')) {
        name[--len] = '\0';
    }
    return len;
}

/*
 * F7 cheap verification: parse `<sha256>  <member>` lines and HEAD every
 * member. A successful HEAD plus a non-empty payload is the whole test; the
 * full re-hash in prod_verify_release stays reserved for publish provenance
 * (prune tolerates false negatives: unverifiable releases are kept).
 */
static int cheap_verify_manifest_members(libaws_s3_client *client, const char *bucket,
                                         const char *tag, char *manifest) {
    char *line = manifest;
    int member_count = 0;

    while (*line != '\0') {
        char *newline = strchr(line, '\n');
        char *sha = line;
        char *sep;
        char *name = NULL;
        char object_key[768];
        unsigned long long size = 0;
        char etag[LIBAWS_S3_ETAG_MAX];
        int rc = 0;

        if (newline != NULL) {
            *newline = '\0';
        }
        while (*sha == ' ' || *sha == '\t') {
            sha++;
        }
        sep = strpbrk(sha, " \t");
        if (sep != NULL) {
            *sep++ = '\0';
            while (*sep == ' ' || *sep == '\t') {
                sep++;
            }
            name = sep;
            (void)trim_member_name(name);
        }
        if (sep == NULL || strlen(sha) != 64 || name == NULL ||
            name[0] == '\0') {
            if (sha[0] != '\0') {
                return CLI_EXIT_VERIFY;
            }
        } else if (snprintf(object_key, sizeof(object_key), "releases/%s/%s",
                            tag, name) >= (int)sizeof(object_key)) {
            return ENAMETOOLONG;
        } else {
            member_count++;
            rc = libaws_s3_head_object(client, bucket, object_key, &size, etag);
            if (rc == 0 && size == 0) {
                rc = EBADMSG; /* present but empty: inconsistent payload */
            }
            if (rc == EBADMSG || rc == ENOENT) {
                rc = CLI_EXIT_VERIFY;
            }
            if (rc != 0) {
                return rc;
            }
        }
        if (newline == NULL) {
            break;
        }
        line = newline + 1;
    }
    /* A manifest with no member lines proves nothing; it is not verified. */
    return member_count > 0 ? 0 : CLI_EXIT_VERIFY;
}

/* Test-only: drive the manifest-member cheap verifier without S3. */
int deploy_cheap_verify_manifest_for_test(const char *bucket, const char *tag,
                                          char *manifest) {
    return cheap_verify_manifest_members(NULL, bucket, tag, manifest);
}

/* Cheap prune-time verification seam (F7). */
static int prod_verify_release_cheap(void *ud, const char *bucket,
                                     const char *tag, char *sha_out,
                                     size_t cap) {
    const struct prod_context *ctx = ud;
    libaws_ctx *aws = NULL;
    libaws_s3_client *client = NULL;
    char key[512];
    char *manifest = NULL;
    size_t len = 0;
    int rc;

    rc = manifest_key(tag, key, sizeof(key));
    if (rc != 0) {
        return rc;
    }
    rc = s3_open(ctx != NULL ? ctx->project : "default",
                 ctx != NULL ? ctx->region : "us-east-1", &aws, &client);
    if (rc != 0) {
        return rc;
    }
    rc = libaws_s3_get_object(client, bucket, key, &manifest, &len);
    if (rc == 0) {
        char digest[65];

        sha256_hex(manifest, len, digest);
        if (sha_out != NULL && cap > 0) {
            snprintf(sha_out, cap, "%s", digest);
        }
        rc = cheap_verify_manifest_members(client, bucket, tag, manifest);
    }
    free(manifest);
    s3_close(aws, client);
    return rc;
}

size_t deploy_prune_verify(deploy_release_entry *entries, size_t count,
                           size_t cap,
                           int (*verify)(void *ud, const char *tag), void *ud,
                           deploy_prune_result *result, FILE *err) {
    deploy_prune_result counts = {0};
    size_t remaining = 0;

    if (entries == NULL || count == 0) {
        if (result != NULL) {
            *result = counts;
        }
        return 0;
    }
    for (size_t i = 0; i < count; i++) {
        int rc;

        if (entries[i].delete_me == 0) {
            continue;
        }
        if (counts.candidates >= cap) {
            entries[i].delete_me = 0;
            counts.deferred++;
            continue;
        }
        counts.candidates++;
        rc = verify != NULL ? verify(ud, entries[i].tag) : EINVAL;
        if (rc == 0) {
            counts.verified++;
            remaining++;
            continue;
        }
        entries[i].delete_me = 0;
        counts.kept_unverifiable++;
        if (err != NULL) {
            const char *reason = "verification failed";

            if (rc == CLI_EXIT_VERIFY) {
                reason = "missing or malformed member";
            } else if (rc > 0 && rc < 4096) {
                reason = strerror(rc);
            }
            fprintf(err, "warning: release %s kept: unverifiable (%s)\n",
                    entries[i].tag, reason);
        }
    }
    if (err != NULL && counts.kept_unverifiable > 0) {
        if (counts.verified == 0 && counts.deferred == 0) {
            /* All-fail: nothing is pruned; use the design's wording. */
            fprintf(err, "%zu releases kept: unverifiable\n",
                    counts.kept_unverifiable);
        } else {
            fprintf(err, "%zu release(s) kept: unverifiable\n",
                    counts.kept_unverifiable);
        }
    }
    if (err != NULL && counts.deferred > 0) {
        fprintf(err,
                "%zu release(s) deferred: verification cap reached (%zu per "
                "run)\n",
                counts.deferred, cap);
    }
    if (result != NULL) {
        *result = counts;
    }
    return remaining;
}

static int upload_artifact(libaws_s3_client *client, const char *bucket,
                           const char *tag, const char *path,
                           buffer *manifest, FILE *err) {
    FILE *file;
    long size;
    char *data;
    char digest[65];
    char sidecar[65];
    char base[PATH_MAX];
    char object_key[768];
    char side_key[800];
    const char *slash;
    int rc;

    file = fopen(path, "rb");
    if (file == NULL) {
        rc = errno != 0 ? errno : ENOENT;
        fprintf(err, "stackctl: s3 put: cannot read artifact %s: %s\n", path,
                strerror(rc));
        return DEPLOY_PUBLISH_LOCAL_ERROR;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        fprintf(err, "stackctl: s3 put: cannot seek artifact %s: %s\n", path,
                strerror(EIO));
        return DEPLOY_PUBLISH_LOCAL_ERROR;
    }
    size = ftell(file);
    if (size < 0) {
        fclose(file);
        fprintf(err, "stackctl: s3 put: cannot size artifact %s: %s\n", path,
                strerror(EIO));
        return DEPLOY_PUBLISH_LOCAL_ERROR;
    }
    rewind(file);
    data = malloc((size_t)size + 1);
    if (data == NULL) {
        fclose(file);
        fprintf(err, "stackctl: s3 put: out of memory reading %s: %s\n", path,
                strerror(ENOMEM));
        return ENOMEM;
    }
    if (fread(data, 1, (size_t)size, file) != (size_t)size) {
        free(data);
        fclose(file);
        fprintf(err, "stackctl: s3 put: cannot read artifact %s: %s\n", path,
                strerror(EIO));
        return DEPLOY_PUBLISH_LOCAL_ERROR;
    }
    fclose(file);

    slash = strrchr(path, '/');
    snprintf(base, sizeof(base), "%s", slash != NULL ? slash + 1 : path);
    sha256_hex(data, (size_t)size, digest);
    snprintf(sidecar, sizeof(sidecar), "%s\n", digest);

    if (snprintf(object_key, sizeof(object_key), "releases/%s/%s", tag, base) >=
            (int)sizeof(object_key) ||
        snprintf(side_key, sizeof(side_key), "releases/%s/%s.sha256", tag,
                 base) >= (int)sizeof(side_key)) {
        free(data);
        fprintf(err, "stackctl: s3 put: object key for %s is too long: %s\n",
                path, strerror(ENAMETOOLONG));
        return ENAMETOOLONG;
    }

    rc = libaws_s3_put_object(client, bucket, side_key, sidecar, strlen(sidecar),
                       "text/plain", NULL);
    if (rc != 0) {
        fprintf(err, "stackctl: s3 put %s failed: %s\n", side_key,
                strerror(rc));
    } else {
        rc = libaws_s3_put_object(client, bucket, object_key, data, (size_t)size,
                           "application/octet-stream", NULL);
        if (rc != 0) {
            fprintf(err, "stackctl: s3 put %s failed: %s\n", object_key,
                    strerror(rc));
        }
    }
    if (rc == 0) {
        char line[PATH_MAX + 80];

        if (deploy_manifest_line(digest, base, line, sizeof(line)) != 0) {
            rc = ENAMETOOLONG;
            fprintf(err, "stackctl: manifest line for %s is too long: %s\n",
                    base, strerror(rc));
        } else {
            rc = buffer_append(manifest, line, strlen(line));
        }
    }
    free(data);
    return rc;
}

/*
 * Upload every artifact path in `paths` (newline-separated), then the release
 * manifest. The partial-prefix wipe is best effort: a list or delete failure
 * warns and continues, because an incomplete cleanup must not block a publish.
 */
static int publish_paths(libaws_s3_client *client, const char *bucket, const char *tag,
                         const char *paths, FILE *err, char *sha_out,
                         size_t cap) {
    buffer manifest = {0};
    char prefix[512];
    libaws_s3_object_list existing = {0};
    char *cursor = (char *)paths;
    int rc;

    snprintf(prefix, sizeof(prefix), "releases/%s/", tag);
    rc = libaws_s3_list_objects_v2(client, bucket, prefix, &existing);
    if (rc != 0) {
        fprintf(err,
                "stackctl: warning: s3 list %s failed: %s; continuing without "
                "partial-prefix cleanup\n",
                prefix, strerror(rc));
    } else {
        for (size_t i = 0; i < existing.count; i++) {
            int drc = libaws_s3_delete_object(client, bucket, existing.items[i].key);

            if (drc != 0) {
                fprintf(err, "stackctl: warning: s3 delete %s failed: %s\n",
                        existing.items[i].key, strerror(drc));
            }
        }
    }
    libaws_s3_object_list_free(&existing);

    while (cursor != NULL && *cursor != '\0') {
        char *line = cursor;
        char *newline = strchr(cursor, '\n');

        if (newline != NULL) {
            *newline = '\0';
            cursor = newline + 1;
        } else {
            cursor = NULL;
        }
        if (line[0] != '\0') {
            rc = upload_artifact(client, bucket, tag, line, &manifest, err);
            if (rc != 0) {
                free(manifest.data);
                return rc;
            }
        }
    }

    if (manifest.data == NULL) {
        manifest.data = strdup("");
        if (manifest.data == NULL) {
            fprintf(err, "stackctl: publishing release %s: %s\n", tag,
                    strerror(ENOMEM));
            return ENOMEM;
        }
        manifest.len = 0;
    }
    {
        char manifest_key_name[512];
        char digest[65];

        sha256_hex(manifest.data, manifest.len, digest);
        snprintf(sha_out, cap, "%s", digest);
        snprintf(manifest_key_name, sizeof(manifest_key_name),
                 "releases/%s/release-manifest.txt", tag);
        rc = libaws_s3_put_object(client, bucket, manifest_key_name, manifest.data,
                           manifest.len, "text/plain", NULL);
        if (rc != 0) {
            fprintf(err, "stackctl: s3 put %s failed: %s\n", manifest_key_name,
                    strerror(rc));
        }
    }
    free(manifest.data);
    return rc;
}

/* Test-only: drive the production publish path with an injected S3 client. */
int deploy_prod_publish_paths_for_test(libaws_s3_client *client, const char *bucket,
                                       const char *tag, const char *paths,
                                       FILE *err, char *sha_out, size_t cap) {
    return publish_paths(client, bucket, tag, paths, err, sha_out, cap);
}

/*
 * cquery --output=files prints workspace-relative paths. Publish, however,
 * runs with the runfiles directory as its cwd under `bazel run`, so a relative
 * path would be opened against the wrong tree. Anchor every relative path at
 * the repo root; absolute paths pass through verbatim. Returns a new
 * newline-separated string (caller frees), or NULL when out of memory.
 */
static char *resolve_artifact_paths(const char *repo_root, const char *paths) {
    buffer resolved = {0};
    const char *cursor;
    size_t root_len;

    if (paths == NULL) {
        return NULL;
    }
    if (repo_root == NULL || repo_root[0] == '\0') {
        return strdup(paths);
    }
    root_len = strlen(repo_root);
    cursor = paths;
    while (cursor != NULL && *cursor != '\0') {
        const char *newline = strchr(cursor, '\n');
        size_t len = newline != NULL ? (size_t)(newline - cursor)
                                     : strlen(cursor);
        int rc = 0;

        if (len > 0 && cursor[0] != '/') {
            rc = buffer_append(&resolved, repo_root, root_len);
            if (rc == 0 && repo_root[root_len - 1] != '/') {
                rc = buffer_append(&resolved, "/", 1);
            }
        }
        if (rc == 0 && len > 0) {
            rc = buffer_append(&resolved, cursor, len);
        }
        if (rc == 0 && newline != NULL) {
            rc = buffer_append(&resolved, "\n", 1);
        }
        if (rc != 0) {
            free(resolved.data);
            return NULL;
        }
        cursor = newline != NULL ? newline + 1 : NULL;
    }
    if (resolved.data == NULL) {
        return strdup("");
    }
    return resolved.data;
}

static int prod_cquery_files(const struct prod_context *ctx,
                             const char *repo_root, const char *targets,
                             char **paths) {
    char command[PATH_MAX * 8];
    char quoted_root[PATH_MAX * 2];
    char expr[PATH_MAX];
    char config_flag[768];
    const char *bazel = ctx != NULL && ctx->bazel != NULL ? ctx->bazel
                                                           : "bazel";
    char *raw = NULL;
    int rc;

    if (ctx == NULL ||
        deploy_release_config_flag(ctx->release_config, config_flag,
                                   sizeof(config_flag)) != 0) {
        return EINVAL;
    }
    if (deploy_shell_quote(repo_root, quoted_root, sizeof(quoted_root)) != 0 ||
        deploy_cquery_expr(targets, expr, sizeof(expr)) != 0) {
        return EINVAL;
    }
    rc = snprintf(command, sizeof(command),
                  "cd %s && '%s' cquery --output=files %s '%s'", quoted_root,
                  bazel, config_flag, expr);
    if (rc < 0 || (size_t)rc >= sizeof(command)) {
        return EIO;
    }
    rc = run_capture(command, &raw);
    if (rc != 0) {
        return rc;
    }
    *paths = resolve_artifact_paths(repo_root, raw);
    free(raw);
    return *paths != NULL ? 0 : ENOMEM;
}

/*
 * Reuse the preflight enumeration when it is present; otherwise (a caller that
 * skipped preflight) enumerate once here. Taking the cached list prevents a
 * second cquery from observing a different artifact set mid-publish.
 */
static int take_publish_paths(struct prod_context *ctx, const char *repo_root,
                              const char *targets, char **paths) {
    if (ctx != NULL && ctx->pending_publish_paths != NULL) {
        *paths = ctx->pending_publish_paths;
        ctx->pending_publish_paths = NULL;
        return 0;
    }
    return prod_cquery_files(ctx, repo_root, targets, paths);
}

static int prod_preflight_publish(void *ud, const char *repo_root,
                                  const char *targets);

int deploy_prod_cquery_files_for_test(const char *repo_root, const char *bazel,
                                      const char *targets,
                                      const char *release_config,
                                      char **paths_out) {
    struct prod_context ctx = {0};

    ctx.bazel = bazel;
    ctx.release_config = release_config;
    return prod_cquery_files(&ctx, repo_root, targets, paths_out);
}

int deploy_prod_preflight_publish_for_test(const char *repo_root,
                                           const char *bazel,
                                           const char *targets,
                                           const char *release_config,
                                           FILE *err) {
    struct prod_context ctx = {0};

    ctx.bazel = bazel;
    ctx.release_config = release_config;
    ctx.err = err;
    return prod_preflight_publish(&ctx, repo_root, targets);
}

static int prod_publish_release(void *ud, const char *bucket, const char *tag,
                                const char *repo_root, const char *targets,
                                char *sha_out, size_t cap) {
    libaws_ctx *aws = NULL;
    libaws_s3_client *client = NULL;
    char *paths = NULL;
    int rc;

    struct prod_context *ctx = ud;
    FILE *err = ctx != NULL && ctx->err != NULL ? ctx->err : stderr;

    /*
     * Enumerate local artifacts before touching S3: a local cquery failure is
     * a local freshness problem, not an AWS error. Reuse the preflight list
     * when available so publish does not run the same cquery twice.
     */
    if (take_publish_paths(ctx, repo_root, targets, &paths) != 0) {
        fprintf(err,
                "stackctl: publishing release %s: cannot enumerate release "
                "artifacts with bazel cquery\n",
                tag);
        return DEPLOY_PUBLISH_LOCAL_ERROR;
    }
    if (paths == NULL || paths[0] == '\0') {
        fprintf(err,
                "stackctl: publishing release %s: no release artifacts were "
                "enumerated\n",
                tag);
        free(paths);
        return DEPLOY_PUBLISH_LOCAL_ERROR;
    }
    rc = s3_open(ctx != NULL ? ctx->project : "default",
                 ctx != NULL ? ctx->region : "us-east-1", &aws, &client);
    if (rc != 0) {
        fprintf(err, "stackctl: publishing release %s: cannot open S3 client: "
                     "%s\n",
                tag, strerror(rc));
        free(paths);
        return rc;
    }
    rc = publish_paths(client, bucket, tag, paths, err, sha_out, cap);
    free(paths);
    s3_close(aws, client);
    return rc;
}

/*
 * Invoke the project-owned site deploy plugin exactly once:
 *   BAZEL_COMMAND run --config=<BAZEL_RELEASE_CONFIG> <DEPLOY_PLUGIN> -- deploy
 * with working directory = repo root. argv is passed straight to execvp (no
 * shell string), stdout/stderr inherit the operator streams, and the plugin
 * environment is the documented STACKCTL_* context.
 */
static int prod_run_deploy_plugin(void *ud, const deploy_plugin_invocation *inv) {
    const struct prod_context *ctx = ud;
    FILE *err = ctx != NULL && ctx->err != NULL ? ctx->err : stderr;
    char config_arg[300];
    char *argv[7];
    pid_t pid;
    int status;
    int rc;

    if (inv == NULL || inv->repo_root == NULL || inv->bazel_command == NULL ||
        inv->bazel_command[0] == '\0' || inv->plugin_label == NULL ||
        inv->plugin_label[0] == '\0' ||
        !config_bazel_release_config_is_valid(inv->release_config)) {
        fprintf(err, "stackctl: invalid site deploy plugin invocation\n");
        return CLI_EXIT_USAGE;
    }
    if (deploy_validate_targets(inv->plugin_label) != 0 ||
        strchr(inv->plugin_label, ',') != NULL) {
        fprintf(err, "stackctl: invalid DEPLOY_PLUGIN label %s\n",
                inv->plugin_label);
        return CLI_EXIT_USAGE;
    }
    rc = snprintf(config_arg, sizeof(config_arg), "--config=%s",
                  inv->release_config);
    if (rc < 0 || (size_t)rc >= sizeof(config_arg)) {
        return CLI_EXIT_USAGE;
    }
    argv[0] = (char *)inv->bazel_command;
    argv[1] = (char *)"run";
    argv[2] = config_arg;
    argv[3] = (char *)inv->plugin_label;
    argv[4] = (char *)"--";
    argv[5] = (char *)"deploy";
    argv[6] = NULL;

    pid = fork();
    if (pid < 0) {
        fprintf(err, "stackctl: cannot start the site deploy plugin: %s\n",
                strerror(errno));
        return CLI_EXIT_AWS;
    }
    if (pid == 0) {
        const char *tag = inv->tag != NULL ? inv->tag : "";
        const char *commit = inv->commit != NULL ? inv->commit : "";
        const char *region = inv->region != NULL ? inv->region : "";
        const char *project = inv->project != NULL ? inv->project : "";
        const char *config_dir = inv->config_dir != NULL ? inv->config_dir : "";
        const char *release_files =
            inv->release_files != NULL ? inv->release_files : "";
        const char *dist_id =
            inv->distribution_id != NULL ? inv->distribution_id : "";
        const char *dist_domain = inv->distribution_domain != NULL
                                      ? inv->distribution_domain
                                      : "";
        const char *site_bucket = inv->site_bucket != NULL ? inv->site_bucket : "";
        const char *video_bucket =
            inv->video_bucket != NULL ? inv->video_bucket : "";
        int ok = 1;

        if (chdir(inv->repo_root) != 0) {
            _exit(127);
        }
        ok = ok && setenv("STACKCTL_TAG", tag, 1) == 0;
        ok = ok && setenv("STACKCTL_COMMIT", commit, 1) == 0;
        ok = ok && setenv("STACKCTL_REGION", region, 1) == 0;
        ok = ok && setenv("STACKCTL_PROJECT", project, 1) == 0;
        ok = ok && setenv("STACKCTL_CONFIG_DIR", config_dir, 1) == 0;
        ok = ok && setenv("STACKCTL_RELEASE_FILES", release_files, 1) == 0;
        ok = ok && setenv("STACKCTL_DISTRIBUTION_ID", dist_id, 1) == 0;
        ok = ok && setenv("STACKCTL_DISTRIBUTION_DOMAIN", dist_domain, 1) == 0;
        ok = ok && setenv("STACKCTL_SITE_BUCKET", site_bucket, 1) == 0;
        ok = ok && setenv("STACKCTL_VIDEO_BUCKET", video_bucket, 1) == 0;
        if (inv->dry_run != 0) {
            ok = ok && setenv("STACKCTL_DRY_RUN", "1", 1) == 0;
        } else {
            (void)unsetenv("STACKCTL_DRY_RUN");
        }
        if (!ok) {
            _exit(127);
        }
        execvp(inv->bazel_command, argv);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            fprintf(err, "stackctl: wait for the site deploy plugin failed: %s\n",
                    strerror(errno));
            return CLI_EXIT_AWS;
        }
    }
    if (WIFEXITED(status)) {
        int code = WEXITSTATUS(status);

        if (code != 0) {
            fprintf(err,
                    "stackctl: site deploy plugin %s exited with status %d\n",
                    inv->plugin_label != NULL ? inv->plugin_label : "(unset)",
                    code);
            return CLI_EXIT_AWS;
        }
        return CLI_EXIT_OK;
    }
    if (WIFSIGNALED(status)) {
        fprintf(err,
                "stackctl: site deploy plugin %s terminated by signal %d\n",
                inv->plugin_label != NULL ? inv->plugin_label : "(unset)",
                WTERMSIG(status));
    } else {
        fprintf(err, "stackctl: site deploy plugin %s failed\n",
                inv->plugin_label != NULL ? inv->plugin_label : "(unset)");
    }
    return CLI_EXIT_AWS;
}

int deploy_prod_plugin_for_test(const deploy_plugin_invocation *invocation) {
    return prod_run_deploy_plugin(NULL, invocation);
}

/* ------------------------------------------------------------------------- */
/* Production CFN vtable                                                     */
/* ------------------------------------------------------------------------- */

static int prod_aws_init(void *ud, const char *profile, libaws_ctx **out) {
    int rc;

    (void)ud;
    rc = stackctl_aws_init(out, profile);
    if (rc != 0) {
        return rc;
    }
    libaws_set_abort_hook(*out, cli_abort_check, NULL);
    return 0;
}

/* Test-only entry point for the production init seam. */
int deploy_prod_aws_init_for_test(const char *profile, libaws_ctx **out) {
    return prod_aws_init(NULL, profile, out);
}

static int prod_assert_identity(void *ud, libaws_ctx *aws, const char *project) {
    (void)ud;
    return cli_assert_operator_identity(aws, project);
}

static void prod_aws_free(void *ud, libaws_ctx *aws) {
    (void)ud;
    libaws_ctx_destroy(aws);}

static int prod_cfn_create(void *ud, libaws_ctx *aws, libaws_cfn_client **out) {
    (void)ud;
    return libaws_cfn_client_create(out, aws);
}

static void prod_cfn_destroy(void *ud, libaws_cfn_client *client) {
    (void)ud;
    libaws_cfn_client_destroy(client);
}

static int prod_describe(void *ud, libaws_cfn_client *client, const char *region,
                         const char *stack_name, libaws_cfn_stack_list *out) {
    (void)ud;
    return libaws_cfn_describe_stacks(client, region, stack_name, out);
}

static void prod_stack_list_free(void *ud, libaws_cfn_stack_list *list) {
    (void)ud;
    libaws_cfn_stack_list_free(list);
}

static int prod_create_cs(void *ud, libaws_cfn_client *client, const char *region,
                          const libaws_cfn_change_set_spec *spec,
                          libaws_cfn_change_set_result *out) {
    (void)ud;
    return libaws_cfn_create_change_set(client, region, spec, out);
}

static int prod_wait_cs(void *ud, libaws_cfn_client *client, const char *region,
                        const char *stack, const char *cs, int attempts,
                        int interval, int *timed_out, int *no_changes) {
    (void)ud;
    return libaws_cfn_wait_for_change_set(client, region, stack, cs, attempts, interval,
                                   timed_out, no_changes);
}

static int prod_desc_cs(void *ud, libaws_cfn_client *client, const char *region,
                        const char *stack, const char *cs,
                        libaws_cfn_change_set *out) {
    (void)ud;
    return libaws_cfn_describe_change_set(client, region, stack, cs, out);
}

static void prod_change_set_free(void *ud, libaws_cfn_change_set *cs) {
    (void)ud;
    libaws_cfn_change_set_free(cs);
}

static int prod_execute(void *ud, libaws_cfn_client *client, const char *region,
                        const char *stack, const char *cs) {
    (void)ud;
    return libaws_cfn_execute_change_set(client, region, stack, cs);
}

static int prod_delete_cs(void *ud, libaws_cfn_client *client, const char *region,
                          const char *stack, const char *cs) {
    (void)ud;
    return libaws_cfn_delete_change_set(client, region, stack, cs);
}

static int prod_wait_stack(void *ud, libaws_cfn_client *client, const char *region,
                           const char *stack, libaws_cfn_wait_operation op,
                           int attempts, int interval, int *timed_out) {
    (void)ud;
    return libaws_cfn_wait_for_stack(client, region, stack, op, attempts, interval,
                              timed_out);
}

static int prod_delete_stack(void *ud, libaws_cfn_client *client, const char *region,
                             const char *stack) {
    (void)ud;
    return libaws_cfn_delete_stack(client, region, stack);
}

/*
 * Resolve TEMPLATE_OVERRIDE to an absolute path. Absolute overrides are used
 * verbatim; relative overrides are anchored at the repository root, matching
 * the canonical `deploy/stackctl-*.yaml` location. A NULL override selects the
 * canonical infra template.
 */
static int resolve_template_path(const char *repo_root, const char *override,
                                 char *out, size_t cap) {
    int written;

    if (repo_root == NULL || out == NULL || cap == 0) {
        return EINVAL;
    }
    if (override == NULL || override[0] == '\0') {
        written = snprintf(out, cap, "%s/deploy/stackctl-infra.yaml", repo_root);
    } else if (override[0] == '/') {
        written = snprintf(out, cap, "%s", override);
    } else {
        written = snprintf(out, cap, "%s/%s", repo_root, override);
    }
    if (written < 0 || (size_t)written >= cap) {
        return ENAMETOOLONG;
    }
    return 0;
}

static int prod_read_template_path(void *ud, const char *path,
                                   char **body_out) {
    FILE *file;
    long size;
    char *body;

    (void)ud;
    file = fopen(path, "rb");
    if (file == NULL) {
        return errno != 0 ? errno : ENOENT;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return EIO;
    }
    size = ftell(file);
    if (size < 0) {
        fclose(file);
        return EIO;
    }
    rewind(file);
    body = malloc((size_t)size + 1);
    if (body == NULL) {
        fclose(file);
        return ENOMEM;
    }
    if (fread(body, 1, (size_t)size, file) != (size_t)size) {
        free(body);
        fclose(file);
        return EIO;
    }
    body[size] = '\0';
    fclose(file);
    *body_out = body;
    return 0;
}

static int prod_read_template(void *ud, const char *repo_root,
                              char **body_out) {
    char path[PATH_MAX];

    if (repo_root == NULL) {
        return EINVAL;
    }
    snprintf(path, sizeof(path), "%s/deploy/stackctl-infra.yaml", repo_root);
    return prod_read_template_path(ud, path, body_out);
}

static int prod_count_live(void *ud, const char *region, int *count) {
    const struct prod_context *ctx = ud;
    libaws_ctx *aws = NULL;
    libaws_ec2_client *client = NULL;
    libaws_ec2_instance_list list = {0};
    const char *project_values[1];
    const char *state_values[2] = {"running", "pending"};
    libaws_ec2_filter filters[2];
    int rc;

    rc = stackctl_aws_init(&aws, ctx != NULL ? ctx->project : "default");
    if (rc != 0) {
        return rc;
    }
    libaws_set_abort_hook(aws, cli_abort_check, NULL);
    rc = libaws_ec2_client_init(&client, aws, region);
    if (rc != 0) {
        libaws_ctx_destroy(aws);
        return rc;
    }
    project_values[0] = ctx != NULL ? ctx->project : "";
    filters[0].name = "tag:Project";
    filters[0].values = project_values;
    filters[0].value_count = 1;
    filters[1].name = "instance-state-name";
    filters[1].values = state_values;
    filters[1].value_count = 2;
    rc = libaws_ec2_describe_instances(client, filters, 2, &list);
    if (rc == 0) {
        *count = (int)list.count;
    }
    libaws_ec2_instance_list_free(&list);
    libaws_ec2_client_free(client);
    libaws_ctx_destroy(aws);
    return rc;
}

static deploy_release_entry *find_entry(deploy_release_entry *entries,
                                        size_t *count, const char *tag) {
    for (size_t i = 0; i < *count; i++) {
        if (strcmp(entries[i].tag, tag) == 0) {
            return &entries[i];
        }
    }
    if (*count >= 256) {
        return NULL;
    }
    deploy_release_entry *entry = &entries[*count];
    memset(entry, 0, sizeof(*entry));
    snprintf(entry->tag, sizeof(entry->tag), "%s", tag);
    (*count)++;
    return entry;
}

/* Adapter from the ops cheap-verify seam to the prune-selection callback. */
typedef struct cheap_verify_ctx {
    const struct prod_context *ctx;
    const char *bucket;
} cheap_verify_ctx;

static int cheap_verify_candidate(void *ud, const char *tag) {
    const cheap_verify_ctx *verify_ctx = ud;
    const struct prod_context *ctx = verify_ctx->ctx;
    char sha[65];

    if (ctx != NULL && ctx->ops != NULL &&
        ctx->ops->verify_release_cheap != NULL) {
        return ctx->ops->verify_release_cheap(ctx->ops_ud, verify_ctx->bucket,
                                             tag, sha, sizeof(sha));
    }
    return prod_verify_release_cheap((void *)ctx, verify_ctx->bucket, tag, sha,
                                     sizeof(sha));
}

static int prod_prune(void *ud, const char *bucket, const char *pinned,
                      const char *previous, const char *just_uploaded) {
    const struct prod_context *ctx = ud;
    libaws_ctx *aws = NULL;
    libaws_s3_client *client = NULL;
    libaws_s3_object_list listing = {0};
    deploy_release_entry entries[256] = {0};
    deploy_prune_result prune_result = {0};
    cheap_verify_ctx verify_ctx = {ctx, bucket};
    size_t entry_count = 0;
    long long now = (long long)time(NULL);
    int rc;

    rc = s3_open(ctx != NULL ? ctx->project : "default",
                 ctx != NULL ? ctx->region : "us-east-1", &aws, &client);
    if (rc != 0) {
        return rc;
    }
    rc = libaws_s3_list_objects_v2(client, bucket, "releases/", &listing);
    if (rc != 0) {
        s3_close(aws, client);
        return rc;
    }
    for (size_t i = 0; i < listing.count; i++) {
        const char *key = listing.items[i].key;
        const char *tag_start;
        const char *slash;
        char tag[128];
        size_t tag_len;
        long long stamp = 0;
        deploy_release_entry *entry;

        if (key == NULL || strncmp(key, "releases/", 9) != 0) {
            continue;
        }
        tag_start = key + 9;
        slash = strchr(tag_start, '/');
        if (slash == NULL) {
            continue;
        }
        tag_len = (size_t)(slash - tag_start);
        if (tag_len == 0 || tag_len >= sizeof(tag)) {
            continue;
        }
        memcpy(tag, tag_start, tag_len);
        tag[tag_len] = '\0';
        if (!tag_is_semver(tag)) {
            continue;
        }
        entry = find_entry(entries, &entry_count, tag);
        if (entry == NULL) {
            continue;
        }
        if (deploy_iso8601_to_epoch(listing.items[i].last_modified, &stamp) ==
                0 &&
            stamp > entry->newest_epoch) {
            entry->newest_epoch = stamp;
        }
        if (strcmp(slash + 1, "release-manifest.txt") == 0) {
            if (deploy_iso8601_to_epoch(listing.items[i].last_modified,
                                        &stamp) == 0) {
                entry->manifest_epoch = stamp;
            }
        }
    }
    libaws_s3_object_list_free(&listing);

    (void)deploy_prune_mark(entries, entry_count, pinned, previous,
                            just_uploaded, now);
    /* F7: verification only for candidates past the protections, capped per
     * run; failures keep the release (prune must never fail a deploy). */
    (void)deploy_prune_verify(entries, entry_count, DEPLOY_PRUNE_VERIFY_CAP,
                              cheap_verify_candidate, &verify_ctx,
                              &prune_result, stderr);

    rc = 0;
    for (size_t i = 0; i < entry_count; i++) {
        char prefix[256];
        libaws_s3_object_list prefix_list = {0};

        if (entries[i].delete_me == 0) {
            continue;
        }
        if (snprintf(prefix, sizeof(prefix), "releases/%s/", entries[i].tag) >=
            (int)sizeof(prefix)) {
            continue;
        }
        if (libaws_s3_list_objects_v2(client, bucket, prefix, &prefix_list) == 0) {
            for (size_t j = 0; j < prefix_list.count; j++) {
                if (libaws_s3_delete_object(client, bucket,
                                     prefix_list.items[j].key) != 0) {
                    rc = EIO;
                }
            }
        } else {
            rc = EIO;
        }
        libaws_s3_object_list_free(&prefix_list);
    }
    s3_close(aws, client);
    return rc;
}

static int prod_list_releases(void *ud, const char *bucket, char *out,
                               size_t cap) {
    const struct prod_context *ctx = ud;
    libaws_ctx *aws = NULL;
    libaws_s3_client *client = NULL;
    libaws_s3_object_list listing = {0};
    int rc;

    if (out == NULL || cap == 0) {
        return EINVAL;
    }
    out[0] = '\0';
    rc = s3_open(ctx != NULL ? ctx->project : "default",
                 ctx != NULL ? ctx->region : "us-east-1", &aws, &client);
    if (rc != 0) {
        return rc;
    }
    /* Single page by design: S3 caps ListObjectsV2 at 1000 keys, so a bucket
     * with more release objects may omit older tags from the hint. */
    rc = libaws_s3_list_objects_v2(client, bucket, "releases/", &listing);
    if (rc == 0) {
        (void)deploy_collect_release_tags(&listing, out, cap);
    }
    libaws_s3_object_list_free(&listing);
    s3_close(aws, client);
    return rc;
}

/* Resolve a bare command name or explicit path to an executable regular file. */
static int deploy_tool_available(const char *name) {
    const char *path;
    const char *start;
    struct stat info;

    if (name == NULL || name[0] == '\0') {
        return 0;
    }
    if (strchr(name, '/') != NULL) {
        return stat(name, &info) == 0 && S_ISREG(info.st_mode) &&
               access(name, X_OK) == 0;
    }
    path = getenv("PATH");
    if (path == NULL) {
        return 0;
    }
    start = path;
    for (;;) {
        const char *end = strchr(start, ':');
        size_t dir_len = end != NULL ? (size_t)(end - start) : strlen(start);
        char candidate[PATH_MAX];
        int written;

        if (dir_len == 0) {
            written = snprintf(candidate, sizeof candidate, "./%s", name);
        } else {
            written = snprintf(candidate, sizeof candidate, "%.*s/%s",
                               (int)dir_len, start, name);
        }
        if (written > 0 && (size_t)written < sizeof candidate &&
            stat(candidate, &info) == 0 && S_ISREG(info.st_mode) &&
            access(candidate, X_OK) == 0) {
            return 1;
        }
        if (end == NULL) {
            break;
        }
        start = end + 1;
    }
    return 0;
}

static int prod_preflight_local(void *ud, const char *repo_root,
                                const char *bazel_command, int require_git,
                                int require_bazel) {
    (void)ud;
    if (require_git) {
        char quoted_root[PATH_MAX * 2];
        char command[PATH_MAX * 3];

        if (!deploy_tool_available("git")) {
            fprintf(stderr,
                    "stackctl: git not found on PATH; install git for release "
                    "provenance\n");
            return CLI_EXIT_USAGE;
        }
        if (deploy_shell_quote(repo_root, quoted_root,
                               sizeof quoted_root) != 0) {
            return CLI_EXIT_USAGE;
        }
        if (snprintf(command, sizeof command,
                     "git -C %s rev-parse --is-inside-work-tree >/dev/null "
                     "2>&1",
                     quoted_root) >= (int)sizeof command) {
            return CLI_EXIT_USAGE;
        }
        if (system(command) != 0) {
            fprintf(stderr,
                    "stackctl: %s is not a Git work tree; deploy needs the "
                    "repository checkout\n",
                    repo_root);
            return CLI_EXIT_USAGE;
        }
    }
    if (require_bazel &&
        (bazel_command == NULL || bazel_command[0] == '\0' ||
         !deploy_tool_available(bazel_command))) {
        fprintf(stderr,
                "stackctl: BAZEL_COMMAND %s not found; install Bazel or fix "
                "BAZEL_COMMAND\n",
                bazel_command != NULL && bazel_command[0] != '\0'
                    ? bazel_command
                    : "(unset)");
        return CLI_EXIT_USAGE;
    }
    return CLI_EXIT_OK;
}

static int prod_preflight_publish(void *ud, const char *repo_root,
                                  const char *targets) {
    struct prod_context *ctx = ud;
    FILE *err = ctx != NULL && ctx->err != NULL ? ctx->err : stderr;
    char *paths = NULL;
    const char *cursor;
    int regular_count = 0;
    int rc;

    rc = prod_cquery_files(ctx, repo_root, targets, &paths);
    if (rc != 0 || paths == NULL) {
        fprintf(err,
                "stackctl: cannot enumerate release artifacts with bazel "
                "cquery; build the release targets or drop --skip-build\n");
        free(paths);
        return CLI_EXIT_FRESHNESS;
    }
    cursor = paths;
    while (cursor != NULL && *cursor != '\0') {
        const char *newline = strchr(cursor, '\n');
        size_t len = newline != NULL ? (size_t)(newline - cursor)
                                     : strlen(cursor);
        char artifact[PATH_MAX];
        struct stat info;

        if (len > 0 && len < sizeof artifact) {
            memcpy(artifact, cursor, len);
            artifact[len] = '\0';
            if (stat(artifact, &info) != 0 || !S_ISREG(info.st_mode) ||
                access(artifact, R_OK) != 0) {
                fprintf(err,
                        "stackctl: release artifact %s is missing or "
                        "unreadable; build the release targets or drop "
                        "--skip-build\n",
                        artifact);
                free(paths);
                return CLI_EXIT_FRESHNESS;
            }
            regular_count++;
        }
        cursor = newline != NULL ? newline + 1 : NULL;
    }
    if (regular_count == 0) {
        fprintf(err,
                "stackctl: no release artifacts were enumerated; build the "
                "release targets or drop --skip-build\n");
        free(paths);
        return CLI_EXIT_FRESHNESS;
    }
    if (ctx != NULL) {
        free(ctx->pending_publish_paths);
        ctx->pending_publish_paths = paths;
    } else {
        free(paths);
    }
    return CLI_EXIT_OK;
}

/* Test-only: run the production preflight, then take the publish artifact
 * list through the same reuse path publish_release uses. */
int deploy_prod_publish_paths_after_preflight_for_test(
    const char *repo_root, const char *bazel, const char *targets,
    const char *release_config, char **paths_out) {
    struct prod_context ctx = {0};
    int rc;

    ctx.bazel = bazel;
    ctx.release_config = release_config;
    ctx.err = stderr;
    rc = prod_preflight_publish(&ctx, repo_root, targets);
    if (rc != CLI_EXIT_OK) {
        free(ctx.pending_publish_paths);
        return rc;
    }
    rc = take_publish_paths(&ctx, repo_root, targets, paths_out);
    free(ctx.pending_publish_paths);
    return rc;
}

/* Enumerate and validate the built release files for the site plugin. */
static int prod_resolve_release_files(void *ud, const char *repo_root,
                                      const char *targets, char **paths_out) {
    struct prod_context *ctx = ud;
    int rc;

    if (ctx == NULL || paths_out == NULL) {
        return CLI_EXIT_FRESHNESS;
    }
    rc = prod_preflight_publish(ud, repo_root, targets);
    if (rc != CLI_EXIT_OK) {
        return rc;
    }
    if (take_publish_paths(ctx, repo_root, targets, paths_out) != 0) {
        fprintf(ctx->err != NULL ? ctx->err : stderr,
                "stackctl: cannot enumerate release artifacts with bazel "
                "cquery; build the release targets or drop --skip-build\n");
        return CLI_EXIT_FRESHNESS;
    }
    return CLI_EXIT_OK;
}

static const deploy_ops complete_ops = {
    .preflight_local = prod_preflight_local,
    .preflight_publish = prod_preflight_publish,
    .git_provenance = prod_provenance,
    .freshness = prod_freshness,
    .resolve_bucket = prod_bucket,
    .resolve_ami = prod_resolve_ami,
    .ami_exists = prod_ami_exists,
    .release_exists = prod_release_exists,
    .verify_release = prod_verify_release,
    .verify_release_cheap = prod_verify_release_cheap,
    .publish_release = prod_publish_release,
    .count_live_instances = prod_count_live,
    .prune_releases = prod_prune,
    .list_releases = prod_list_releases,
    .aws_init = prod_aws_init,
    .aws_free = prod_aws_free,
    .assert_identity = prod_assert_identity,
    .cfn_create = prod_cfn_create,
    .cfn_destroy = prod_cfn_destroy,
    .describe_stacks = prod_describe,
    .stack_list_free = prod_stack_list_free,
    .create_change_set = prod_create_cs,
    .wait_change_set = prod_wait_cs,
    .describe_change_set = prod_desc_cs,
    .change_set_free = prod_change_set_free,
    .execute_change_set = prod_execute,
    .delete_change_set = prod_delete_cs,
    .wait_stack = prod_wait_stack,
    .delete_stack = prod_delete_stack,
    .read_template = prod_read_template,
    .read_template_path = prod_read_template_path,
    .resolve_release_files = prod_resolve_release_files,
    .run_deploy_plugin = prod_run_deploy_plugin,
};

/* ------------------------------------------------------------------------- */
/* Reporting                                                                 */
/* ------------------------------------------------------------------------- */

typedef void (*deploy_param_diff_emit)(void *ud, const char *name,
                                       const char *old_value,
                                       const char *new_value);

static const libaws_cfn_parameter *find_param(const libaws_cfn_parameter *params,
                                       size_t count, const char *key) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(params[i].key, key) == 0) {
            return &params[i];
        }
    }
    return NULL;
}

/*
 * Walk the planned parameter set against the current stack. New parameters are
 * "Added", parameters present in both with different values are "Changed", and
 * current parameters missing from the plan are "Removed". Unchanged parameters
 * are skipped. `emit` may be NULL to count only.
 */
static size_t param_diff_each(const libaws_cfn_stack *current,
                              const libaws_cfn_parameter *params, size_t param_count,
                              deploy_param_diff_emit emit, void *ud) {
    size_t count = 0;

    for (size_t i = 0; i < param_count; i++) {
        const char *old_value =
            current != NULL ? libaws_cfn_stack_parameter(current, params[i].key)
                            : NULL;

        if (old_value == NULL) {
            if (emit != NULL) {
                emit(ud, params[i].key, NULL, params[i].value);
            }
            count++;
        } else if (strcmp(old_value, params[i].value) != 0) {
            if (emit != NULL) {
                emit(ud, params[i].key, old_value, params[i].value);
            }
            count++;
        }
    }
    if (current != NULL) {
        for (size_t i = 0; i < current->parameter_count; i++) {
            const libaws_cfn_parameter *old = &current->parameters[i];

            if (find_param(params, param_count, old->key) == NULL) {
                if (emit != NULL) {
                    emit(ud, old->key, old->value, NULL);
                }
                count++;
            }
        }
    }
    return count;
}

static void emit_param_diff_human(void *ud, const char *name,
                                  const char *old_value,
                                  const char *new_value) {
    FILE *out = ud;

    if (old_value == NULL) {
        fprintf(out, "  %s: Added = %s\n", name, new_value);
    } else if (new_value == NULL) {
        fprintf(out, "  %s: Removed = %s\n", name, old_value);
    } else {
        fprintf(out, "  %s: Changed: %s -> %s\n", name, old_value, new_value);
    }
}

size_t deploy_param_diff_write(FILE *out, const libaws_cfn_stack *current,
                               const libaws_cfn_parameter *params,
                               size_t param_count) {
    size_t count;

    if (out == NULL) {
        return 0;
    }
    count = param_diff_each(current, params, param_count, NULL, NULL);
    if (count == 0) {
        return 0;
    }
    fprintf(out, "parameter changes:\n");
    (void)param_diff_each(current, params, param_count, emit_param_diff_human,
                          out);
    return count;
}

typedef struct param_diff_json {
    yyjson_mut_doc *doc;
    yyjson_mut_val *array;
} param_diff_json;

static void emit_param_diff_json(void *ud, const char *name,
                                 const char *old_value,
                                 const char *new_value) {
    param_diff_json *ctx = ud;
    yyjson_mut_val *entry = yyjson_mut_obj(ctx->doc);

    yyjson_mut_obj_add_str(ctx->doc, entry, "name", name);
    yyjson_mut_obj_add_str(ctx->doc, entry, "action",
                           old_value == NULL ? "Added"
                           : new_value == NULL ? "Removed"
                                               : "Changed");
    if (old_value != NULL) {
        yyjson_mut_obj_add_str(ctx->doc, entry, "old", old_value);
    } else {
        yyjson_mut_obj_add_null(ctx->doc, entry, "old");
    }
    if (new_value != NULL) {
        yyjson_mut_obj_add_str(ctx->doc, entry, "new", new_value);
    } else {
        yyjson_mut_obj_add_null(ctx->doc, entry, "new");
    }
    yyjson_mut_arr_append(ctx->array, entry);
}

static void report_json(const deploy_env *env, const char *stack, size_t changes,
                        int executed, const char *status,
                        const libaws_cfn_stack *current, const libaws_cfn_parameter *params,
                        size_t param_count) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root;
    param_diff_json diff_ctx;

    if (doc == NULL) {
        return;
    }
    root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "verb", "deploy");
    yyjson_mut_obj_add_str(doc, root, "stack", stack);
    yyjson_mut_obj_add_str(doc, root, "tag", env->tag);
    yyjson_mut_obj_add_str(doc, root, "manifest_sha256", env->manifest_sha);
    yyjson_mut_obj_add_uint(doc, root, "changes", changes);
    yyjson_mut_obj_add_bool(doc, root, "executed", executed != 0);
    yyjson_mut_obj_add_bool(doc, root, "dry_run", env->dry_run != 0);
    yyjson_mut_obj_add_str(doc, root, "status", status);
    diff_ctx.doc = doc;
    diff_ctx.array = yyjson_mut_arr(doc);
    (void)param_diff_each(current, params, param_count, emit_param_diff_json,
                          &diff_ctx);
    yyjson_mut_obj_add_val(doc, root, "parameter_diff", diff_ctx.array);
    (void)cli_json_write(env->out != NULL ? env->out : stdout, doc);
    yyjson_mut_doc_free(doc);
}

/* ------------------------------------------------------------------------- */
/* Verb body                                                                 */
/* ------------------------------------------------------------------------- */

static int status_is_healthy(libaws_cfn_stack_status status) {
    return status == LIBAWS_CFN_STACK_STATUS_CREATE_COMPLETE ||
           status == LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE ||
           status == LIBAWS_CFN_STACK_STATUS_UPDATE_ROLLBACK_COMPLETE;
}

static void add_param(libaws_cfn_parameter *params, size_t *count, const char *key,
                      const char *value) {
    snprintf(params[*count].key, sizeof(params[*count].key), "%s", key);
    snprintf(params[*count].value, sizeof(params[*count].value), "%s", value);
    (*count)++;
}

static int add_release_tags(libaws_cfn_tag *tags, size_t *count, const char *tag,
                            const char *sha) {
    if (tags == NULL || count == NULL || tag == NULL || sha == NULL) {
        return EINVAL;
    }
    snprintf(tags[*count].key, sizeof(tags[*count].key),
             "stackctl:release-tag");
    snprintf(tags[*count].value, sizeof(tags[*count].value), "%s", tag);
    (*count)++;
    snprintf(tags[*count].key, sizeof(tags[*count].key),
             "stackctl:release-sha");
    snprintf(tags[*count].value, sizeof(tags[*count].value), "%s", sha);
    (*count)++;
    return 0;
}


/*
 * Build the planned parameter set. Release identity (ReleaseTag and
 * ReleaseManifestSha256) is passed explicitly on every change set: the
 * bootstrap CREATE sends empty values so the stack and its artifact bucket
 * can be created before any publish. CFN treats an empty Default as "no
 * default" ("Parameters must have values"), but accepts explicit empty
 * parameter values, so omitting them is not an option.
 */
static void build_change_set_params(const deploy_env *env, const char *project,
                                    int with_release, int ami_pinned,
                                    char ami_ids[2][64],
                                    char ami_arches[2][8], size_t ami_count,
                                    libaws_cfn_parameter *params,
                                    size_t *param_count) {
    *param_count = 0;
    add_param(params, param_count, "ProjectName", project);
    add_param(params, param_count, "ReleaseTag",
              with_release ? env->tag : "");
    add_param(params, param_count, "ReleaseManifestSha256",
              with_release ? env->manifest_sha : "");
    add_param(params, param_count, "AmiPolicy",
              config_get(env->cfg, "AMI_POLICY"));
    /* Spec §6.2: per-arch AmiId parameters exist only under pinned policy. */
    if (ami_pinned) {
        for (size_t i = 0; i < ami_count; i++) {
            char key[32];

            if (make_camel_arch(ami_arches[i], key, sizeof(key)) == 0) {
                add_param(params, param_count, key, ami_ids[i]);
            }
        }
    }
    add_param(params, param_count, "OperatorCidr",
              config_get(env->cfg, "OPERATOR_CIDR"));
    add_param(params, param_count, "IngressTcp",
              config_get(env->cfg, "INGRESS_TCP"));
    add_param(params, param_count, "IngressUdp",
              config_get(env->cfg, "INGRESS_UDP"));
    /* F2: map each parsed rule to its indexed port+cidr pair. Unused slots are
     * omitted so the template's conditional resources stay off. */
    {
        const config_ingress_rule *rules = NULL;
        size_t count = config_ingress_tcp(env->cfg, &rules);

        for (size_t i = 0; i < count; i++) {
            char key[32];
            char port[16];

            snprintf(port, sizeof port, "%u", rules[i].port);
            snprintf(key, sizeof key, "IngressTcpPort%zu", i);
            add_param(params, param_count, key, port);
            snprintf(key, sizeof key, "IngressTcpCidr%zu", i);
            add_param(params, param_count, key, rules[i].cidr);
        }
    }
    {
        const config_ingress_rule *rules = NULL;
        size_t count = config_ingress_udp(env->cfg, &rules);

        for (size_t i = 0; i < count; i++) {
            char key[32];
            char port[16];

            snprintf(port, sizeof port, "%u", rules[i].port);
            snprintf(key, sizeof key, "IngressUdpPort%zu", i);
            add_param(params, param_count, key, port);
            snprintf(key, sizeof key, "IngressUdpCidr%zu", i);
            add_param(params, param_count, key, rules[i].cidr);
        }
    }
    /* F4: pass the DDNS identity only when the pair is configured. */
    if (config_get(env->cfg, "DDNS_HOST") != NULL) {
        add_param(params, param_count, "DdnsHost",
                  config_get(env->cfg, "DDNS_HOST"));
        add_param(params, param_count, "DdnsDomain",
                  config_get(env->cfg, "DDNS_DOMAIN"));
    }
    {
        const char *buckets = config_get(env->cfg, "BUCKET_MODULES");

        add_param(params, param_count, "CertBucketEnabled",
                  buckets != NULL && strstr(buckets, "cert") != NULL ? "true"
                                                                     : "false");
    }
    add_param(params, param_count, "EnableImageBuilder",
              config_get(env->cfg, "ENABLE_IMAGE_BUILDER"));
    /* F10: the spot-alert switch is always passed; the email only when on
     * (config already enforces email-when-on). */
    {
        const char *alerts = config_get(env->cfg, "ENABLE_SPOT_ALERTS");
        int alerts_on = alerts != NULL && strcmp(alerts, "true") == 0;

        add_param(params, param_count, "EnableSpotAlerts",
                  alerts_on != 0 ? "true" : "false");
        if (alerts_on) {
            add_param(params, param_count, "SpotAlertEmail",
                      config_get(env->cfg, "SPOT_ALERT_EMAIL"));
        }
    }
    /* F11: the image-builder parent image is passed iff configured. */
    {
        const char *parent = config_get(env->cfg, "IMAGE_BUILDER_PARENT_IMAGE");

        if (parent != NULL) {
            add_param(params, param_count, "ImageBuilderParentImage", parent);
        }
    }
}

typedef struct deploy_cs_outcome {
    size_t change_count;
    int executed;
    int unchanged;
    int aborted;
} deploy_cs_outcome;

/*
 * Create, wait for, preview, confirm (when asked), execute and wait on one
 * change set. `prior_review` cleans up a REVIEW_IN_PROGRESS stack on a
 * no-op/abort, matching the historical single-change-set behavior. On success
 * the caller reports the final outcome; no-change and abort paths report here.
 */
static int run_change_set(deploy_env *env, const deploy_ops *ops, void *ud,
                          libaws_cfn_client *client, const char *region,
                          const char *stack, const char *change_set_name,
                          libaws_cfn_change_set_type type,
                          const libaws_cfn_parameter *params, size_t param_count,
                          const libaws_cfn_tag *tags, size_t tag_count,
                          const char *template_source, int ask_confirm,
                          int prior_review, const libaws_cfn_stack *current_stack,
                          int live_count, deploy_cs_outcome *out) {
    libaws_cfn_change_set_spec spec = {0};
    libaws_cfn_change_set_result result = {0};
    libaws_cfn_change_set change_set = {0};
    int timed_out = 0;
    int no_changes = 0;
    int rc;

    out->change_count = 0;
    out->executed = 0;
    out->unchanged = 0;
    out->aborted = 0;

    spec.stack_name = stack;
    spec.change_set_name = change_set_name;
    spec.template_body = template_source;
    spec.type = type;
    spec.parameters = params;
    spec.parameter_count = param_count;
    spec.tags = tags;
    spec.tag_count = tag_count;
    spec.description = "stackctl deploy";
    spec.capabilities = 0;

    rc = ops->create_change_set(ud, client, region, &spec, &result);
    if (rc != 0) {
        fprintf(env->err, "stackctl: cannot create the change set for %s\n",
                stack);
        return CLI_EXIT_AWS;
    }
    rc = ops->wait_change_set(ud, client, region, stack, change_set_name, 120,
                              5, &timed_out, &no_changes);
    if (rc != 0 || timed_out != 0) {
        fprintf(env->err, "stackctl: change set for %s did not complete\n",
                stack);
        return CLI_EXIT_AWS;
    }
    if (no_changes != 0) {
        /*
         * The stack already matches this release. AWS reports the empty change
         * set as FAILED with the fixed no-changes reason; that is a successful
         * idempotent re-deploy, so clean up and report "unchanged".
         */
        (void)ops->delete_change_set(ud, client, region, stack,
                                     change_set_name);
        if (prior_review != 0) {
            (void)ops->delete_stack(ud, client, region, stack);
        }
        if (env->json != 0) {
            report_json(env, stack, 0, 0, "unchanged", current_stack, params,
                        param_count);
        } else if (cli_project_is_site(env->cfg)) {
            fprintf(env->out, "%s: no changes\n", stack);
        } else {
            fprintf(env->out, "%s: no changes (release %s recorded)\n", stack,
                    env->tag);
        }
        out->unchanged = 1;
        return CLI_EXIT_OK;
    }
    rc = ops->describe_change_set(ud, client, region, stack, change_set_name,
                                  &change_set);
    if (rc != 0) {
        fprintf(env->err, "stackctl: cannot describe the change set for %s\n",
                stack);
        ops->change_set_free(ud, &change_set);
        return CLI_EXIT_AWS;
    }
    if (change_set.change_count == 0) {
        (void)ops->delete_change_set(ud, client, region, stack,
                                     change_set_name);
        if (prior_review != 0) {
            (void)ops->delete_stack(ud, client, region, stack);
        }
        if (env->json != 0) {
            report_json(env, stack, 0, 0, "unchanged", current_stack, params,
                        param_count);
        } else if (cli_project_is_site(env->cfg)) {
            fprintf(env->out, "%s: no changes\n", stack);
        } else {
            fprintf(env->out, "%s: no changes (release %s recorded)\n", stack,
                    env->tag);
        }
        ops->change_set_free(ud, &change_set);
        out->unchanged = 1;
        return CLI_EXIT_OK;
    }

    if (env->json == 0) {
        fprintf(env->out,
                "release: %s; template/config from current checkout "
                "(dirty: %s)\n",
                env->tag, env->allow_dirty != 0 ? "yes" : "no");
        fprintf(env->out, "%s: %zu change(s) in the change set\n", stack,
                change_set.change_count);
        (void)deploy_param_diff_write(env->out, current_stack, params,
                                      param_count);
        fprintf(env->out, "live Project instances: %d\n", live_count);
        if (live_count > 0) {
            fprintf(env->out,
                    "warning: %d live instance(s) may be disrupted by this "
                    "change; review the change set before applying\n",
                    live_count);
        }
    }

    if (ask_confirm != 0) {
        int decision = env->confirm != NULL
                           ? env->confirm(env->confirm_ud, "apply? [y/N] ")
                           : CLI_CONFIRM_NONINTERACTIVE;

        if (decision == CLI_CONFIRM_NONINTERACTIVE ||
            decision == CLI_CONFIRM_EOF) {
            (void)ops->delete_change_set(ud, client, region, stack,
                                         change_set_name);
            if (prior_review != 0) {
                (void)ops->delete_stack(ud, client, region, stack);
            }
            fprintf(env->err,
                    "stackctl: refusing to apply non-interactively without "
                    "--yes\n");
            ops->change_set_free(ud, &change_set);
            return CLI_EXIT_USAGE;
        }
        if (decision != CLI_CONFIRM_YES) {
            (void)ops->delete_change_set(ud, client, region, stack,
                                         change_set_name);
            if (prior_review != 0) {
                (void)ops->delete_stack(ud, client, region, stack);
            }
            if (env->json != 0) {
                report_json(env, stack, change_set.change_count, 0, "aborted",
                            current_stack, params, param_count);
            } else {
                fprintf(env->out, "aborted; change set deleted\n");
            }
            ops->change_set_free(ud, &change_set);
            out->unchanged = 1;
            out->aborted = 1;
            return CLI_EXIT_OK;
        }
    }

    rc = ops->execute_change_set(ud, client, region, stack, change_set_name);
    if (rc != 0) {
        fprintf(env->err, "stackctl: failed to execute the change set for %s\n",
                stack);
        ops->change_set_free(ud, &change_set);
        return CLI_EXIT_AWS;
    }
    timed_out = 0;
    rc = ops->wait_stack(ud, client, region, stack,
                         type == LIBAWS_CFN_CHANGE_SET_TYPE_CREATE ? LIBAWS_CFN_WAIT_CREATE
                                                            : LIBAWS_CFN_WAIT_UPDATE,
                         180, 5, &timed_out);
    if (rc != 0 || timed_out != 0) {
        fprintf(env->err,
                "stackctl: stack operation on %s did not complete; continues "
                "server-side; run `stackctl status`\n",
                stack);
        ops->change_set_free(ud, &change_set);
        return CLI_EXIT_AWS;
    }
    out->change_count = change_set.change_count;
    out->executed = 1;
    env->executed = 1;
    ops->change_set_free(ud, &change_set);
    return CLI_EXIT_OK;
}

/* Publish this release, then read every member and the manifest back. */
static int publish_and_verify(deploy_env *env, const deploy_ops *ops, void *ud,
                              const char *bucket, const char *repo_root,
                              const char *targets) {
    int rc;

    rc = ops->publish_release(ud, bucket, env->tag, repo_root, targets,
                              env->manifest_sha, sizeof(env->manifest_sha));
    if (rc == DEPLOY_PUBLISH_LOCAL_ERROR) {
        fprintf(env->err,
                "stackctl: cannot enumerate or read local release artifacts "
                "for %s; build the release targets or drop --skip-build\n",
                env->tag);
        return CLI_EXIT_FRESHNESS;
    }
    if (rc != 0) {
        fprintf(env->err, "stackctl: publishing release %s failed: %s\n",
                env->tag, strerror(rc));
        return CLI_EXIT_AWS;
    }
    {
        char readback_sha[65];

        rc = ops->verify_release(ud, bucket, env->tag, readback_sha,
                                 sizeof(readback_sha));
    }
    if (rc != 0) {
        fprintf(env->err,
                "stackctl: published release %s failed read-back "
                "verification\n",
                env->tag);
        return rc == CLI_EXIT_VERIFY ? CLI_EXIT_VERIFY : CLI_EXIT_AWS;
    }
    return CLI_EXIT_OK;
}


/* ------------------------------------------------------------------------- */
/* Site-kind deploy                                                          */
/* ------------------------------------------------------------------------- */

/*
 * Compute the local release manifest sha256 from the built RELEASE_TARGETS
 * output paths (newline-separated). The manifest format matches the instance
 * path (`<sha256>  <basename>` per line) but is computed locally: for a site
 * project the plugin owns archives and S3 layout, so stackctl records only a
 * content digest over the built release files.
 */
static int site_release_manifest_sha(const char *paths, char *sha_out,
                                     size_t cap) {
    buffer manifest = {0};
    const char *cursor = paths;
    size_t entries = 0;

    if (paths == NULL || paths[0] == '\0') {
        return CLI_EXIT_FRESHNESS;
    }
    while (cursor != NULL && *cursor != '\0') {
        const char *newline = strchr(cursor, '\n');
        size_t len = newline != NULL ? (size_t)(newline - cursor)
                                     : strlen(cursor);

        if (len > 0 && len < PATH_MAX) {
            char path[PATH_MAX];
            FILE *file;
            long size;
            char *data;
            char digest[65];
            char line[PATH_MAX + 80];
            const char *slash;

            memcpy(path, cursor, len);
            path[len] = '\0';
            file = fopen(path, "rb");
            if (file == NULL || fseek(file, 0, SEEK_END) != 0 ||
                (size = ftell(file)) < 0) {
                fprintf(stderr, "stackctl: cannot read release artifact %s: %s\n",
                        path, strerror(errno != 0 ? errno : EIO));
                if (file != NULL) {
                    fclose(file);
                }
                free(manifest.data);
                return CLI_EXIT_FRESHNESS;
            }
            rewind(file);
            data = malloc((size_t)size + 1);
            if (data == NULL) {
                fclose(file);
                free(manifest.data);
                return ENOMEM;
            }
            if (fread(data, 1, (size_t)size, file) != (size_t)size) {
                free(data);
                fclose(file);
                free(manifest.data);
                return CLI_EXIT_FRESHNESS;
            }
            fclose(file);
            sha256_hex(data, (size_t)size, digest);
            free(data);
            slash = strrchr(path, '/');
            if (deploy_manifest_line(digest,
                                     slash != NULL ? slash + 1 : path, line,
                                     sizeof(line)) != 0) {
                free(manifest.data);
                return ENAMETOOLONG;
            }
            if (buffer_append(&manifest, line, strlen(line)) != 0) {
                free(manifest.data);
                return ENOMEM;
            }
            entries++;
        }
        cursor = newline != NULL ? newline + 1 : NULL;
    }
    if (entries == 0) {
        free(manifest.data);
        return CLI_EXIT_FRESHNESS;
    }
    {
        char digest[65];

        sha256_hex(manifest.data, manifest.len, digest);
        snprintf(sha_out, cap, "%s", digest);
    }
    free(manifest.data);
    return CLI_EXIT_OK;
}

int deploy_site_manifest_sha_for_test(const char *paths, char *sha_out,
                                      size_t cap) {
    return site_release_manifest_sha(paths, sha_out, cap);
}

static void build_site_params(const deploy_env *env, const char *project,
                              const char *release_tag, const char *release_sha,
                              libaws_cfn_parameter *params,
                              size_t *param_count) {
    *param_count = 0;
    add_param(params, param_count, "ProjectName", project);
    add_param(params, param_count, "CertificateArn",
              config_get(env->cfg, "CERTIFICATE_ARN"));
    add_param(params, param_count, "DomainNames",
              config_get(env->cfg, "DOMAIN_NAMES"));
    add_param(params, param_count, "ReleaseTag",
              release_tag != NULL ? release_tag : "");
    add_param(params, param_count, "ReleaseManifestSha256",
              release_sha != NULL ? release_sha : "");
}

static void copy_stack_output(const libaws_cfn_stack *stack, const char *key,
                              char *out, size_t cap) {
    const char *value = stack != NULL ? libaws_cfn_stack_output(stack, key)
                                      : NULL;

    snprintf(out, cap, "%s", value != NULL ? value : "");
}

static void build_site_plugin_invocation(
    const deploy_env *env, const char *repo_root, const char *project,
    const char *region, const char *release_files, const char *dist_id,
    const char *dist_domain, const char *site_bucket, const char *video_bucket,
    int dry_run, deploy_plugin_invocation *inv) {
    memset(inv, 0, sizeof(*inv));
    inv->repo_root = repo_root;
    inv->bazel_command = config_get(env->cfg, "BAZEL_COMMAND");
    inv->release_config = config_get(env->cfg, "BAZEL_RELEASE_CONFIG");
    inv->plugin_label = config_get(env->cfg, "DEPLOY_PLUGIN");
    inv->tag = env->tag;
    inv->commit = env->commit;
    inv->region = region;
    inv->project = project;
    inv->config_dir = env->config_dir;
    inv->release_files = release_files;
    inv->distribution_id = dist_id;
    inv->distribution_domain = dist_domain;
    inv->site_bucket = site_bucket;
    inv->video_bucket = video_bucket;
    inv->dry_run = dry_run;
}

/*
 * PROJECT_KIND=site deploy branch: the same provenance/freshness/identity
 * gates as instance mode, then create/update `<project>-infra` from the
 * consumer's deploy/stackctl-infra.yaml (site-infra contract), invoke the
 * project-owned DEPLOY_PLUGIN once with the stack outputs, and on success
 * record the release identity on the stack. No S3 release prefixes exist for
 * a site project, so there is no prune step.
 */
static int site_deploy_run(deploy_env *env, const deploy_ops *ops, void *ud,
                           const char *repo_root, const char *template_source,
                           const char *project, const char *region,
                           const char *targets) {
    char stack[LIBAWS_CFN_STACK_NAME_MAX];
    char change_set_name[LIBAWS_CFN_CHANGE_SET_NAME_MAX];
    char create_change_set_name[LIBAWS_CFN_CHANGE_SET_NAME_MAX];
    char record_change_set_name[LIBAWS_CFN_CHANGE_SET_NAME_MAX];
    libaws_ctx *aws = NULL;
    libaws_cfn_client *client = NULL;
    libaws_cfn_stack_list stacks = {0};
    libaws_cfn_change_set_type type = LIBAWS_CFN_CHANGE_SET_TYPE_CREATE;
    int prior_review = 0;
    libaws_cfn_parameter params[16] = {0};
    size_t param_count = 0;
    libaws_cfn_tag tags[2] = {0};
    size_t tag_count = 0;
    const libaws_cfn_stack *current_stack = NULL;
    char prior_tag[128] = {0};
    char prior_sha[128] = {0};
    char dist_id[LIBAWS_CFN_OUTPUT_VALUE_MAX] = {0};
    char dist_domain[LIBAWS_CFN_OUTPUT_VALUE_MAX] = {0};
    char site_bucket[LIBAWS_CFN_OUTPUT_VALUE_MAX] = {0};
    char video_bucket[LIBAWS_CFN_OUTPUT_VALUE_MAX] = {0};
    char *release_paths = NULL;
    deploy_plugin_invocation inv;
    deploy_cs_outcome outcome = {0};
    int rc;

    if (ops->resolve_release_files == NULL || ops->run_deploy_plugin == NULL) {
        return CLI_EXIT_USAGE;
    }
    snprintf(stack, sizeof(stack), "%s-infra", project);
    snprintf(change_set_name, sizeof(change_set_name), "%s-infra-deploy",
             project);
    snprintf(create_change_set_name, sizeof(create_change_set_name),
             "%s-infra-create", project);
    snprintf(record_change_set_name, sizeof(record_change_set_name),
             "%s-infra-record", project);

    /* Local release enumeration + manifest digest before any AWS mutation. */
    rc = ops->resolve_release_files(ud, repo_root, targets, &release_paths);
    if (rc != CLI_EXIT_OK) {
        rc = rc == CLI_EXIT_FRESHNESS ? rc : CLI_EXIT_FRESHNESS;
        goto done;
    }
    rc = site_release_manifest_sha(release_paths, env->manifest_sha,
                                   sizeof(env->manifest_sha));
    if (rc != CLI_EXIT_OK) {
        fprintf(env->err,
                "stackctl: cannot compute the release manifest sha256 from "
                "the built release artifacts\n");
        rc = CLI_EXIT_FRESHNESS;
        goto done;
    }

    rc = ops->aws_init(ud, project, &aws);
    if (rc != 0) {
        fprintf(env->err, "stackctl: cannot authenticate as %s\n", project);
        rc = CLI_EXIT_AWS;
        goto done;
    }
    rc = ops->cfn_create(ud, aws, &client);
    if (rc != 0) {
        rc = CLI_EXIT_AWS;
        goto done;
    }
    if (ops->assert_identity != NULL) {
        rc = ops->assert_identity(ud, aws, project);
        if (rc != CLI_EXIT_OK) {
            goto done;
        }
    }

    rc = ops->describe_stacks(ud, client, region, stack, &stacks);
    if (rc == ENOENT || (rc == 0 && stacks.count == 0)) {
        type = LIBAWS_CFN_CHANGE_SET_TYPE_CREATE;
    } else if (rc != 0) {
        fprintf(env->err, "stackctl: cannot describe %s\n", stack);
        rc = CLI_EXIT_AWS;
        goto done;
    } else {
        libaws_cfn_stack_status status = stacks.items[0].status;

        if (libaws_cfn_stack_status_is_in_progress(status)) {
            fprintf(env->err,
                    "stackctl: another operation is in progress on %s\n",
                    stack);
            rc = CLI_EXIT_AWS;
            goto done;
        }
        if (status_is_healthy(status)) {
            type = LIBAWS_CFN_CHANGE_SET_TYPE_UPDATE;
        } else if (status == LIBAWS_CFN_STACK_STATUS_REVIEW_IN_PROGRESS) {
            type = LIBAWS_CFN_CHANGE_SET_TYPE_CREATE;
            prior_review = 1;
        } else if (status == LIBAWS_CFN_STACK_STATUS_ROLLBACK_COMPLETE) {
            fprintf(env->err,
                    "stackctl: %s is in ROLLBACK_COMPLETE (failed create); "
                    "delete the stack, then re-run deploy\n",
                    stack);
            rc = CLI_EXIT_AWS;
            goto done;
        } else if (status == LIBAWS_CFN_STACK_STATUS_UPDATE_ROLLBACK_FAILED) {
            fprintf(env->err,
                    "stackctl: %s is in UPDATE_ROLLBACK_FAILED; run "
                    "`aws cloudformation continue-update-rollback` (manual)\n",
                    stack);
            rc = CLI_EXIT_AWS;
            goto done;
        } else if (status == LIBAWS_CFN_STACK_STATUS_DELETE_FAILED) {
            fprintf(env->err,
                    "stackctl: %s is in DELETE_FAILED; inspect and remove the "
                    "failed resources, then re-run deploy\n",
                    stack);
            rc = CLI_EXIT_AWS;
            goto done;
        } else {
            fprintf(env->err, "stackctl: %s is in %s; refusing to proceed\n",
                    stack, libaws_cfn_stack_status_string(status));
            rc = CLI_EXIT_AWS;
            goto done;
        }
    }
    current_stack = stacks.count > 0 ? &stacks.items[0] : NULL;
    if (current_stack != NULL) {
        const char *pinned =
            libaws_cfn_stack_tag(current_stack, "stackctl:release-tag");
        const char *pinned_sha =
            libaws_cfn_stack_tag(current_stack, "stackctl:release-sha");

        if (pinned != NULL) {
            snprintf(prior_tag, sizeof(prior_tag), "%s", pinned);
        }
        if (pinned_sha != NULL) {
            snprintf(prior_sha, sizeof(prior_sha), "%s", pinned_sha);
        }
        copy_stack_output(current_stack, "DistributionId", dist_id,
                          sizeof(dist_id));
        copy_stack_output(current_stack, "DistributionDomainName", dist_domain,
                          sizeof(dist_domain));
        copy_stack_output(current_stack, "SiteBucketName", site_bucket,
                          sizeof(site_bucket));
        copy_stack_output(current_stack, "VideoBucketName", video_bucket,
                          sizeof(video_bucket));
    }

    if (env->dry_run != 0) {
        /* Dry run: no change set, no stack write, no plugin mutation; the
         * plugin still gets STACKCTL_DRY_RUN=1 and the current outputs. */
        build_site_plugin_invocation(env, repo_root, project, region,
                                     release_paths, dist_id, dist_domain,
                                     site_bucket, video_bucket, 1, &inv);
        rc = ops->run_deploy_plugin(ud, &inv);
        if (rc != CLI_EXIT_OK) {
            goto done;
        }
        build_site_params(env, project, env->tag, env->manifest_sha, params,
                          &param_count);
        if (env->json != 0) {
            report_json(env, stack, 0, 0, "dry-run", current_stack, params,
                        param_count);
        } else {
            fprintf(env->out,
                    "release: %s (dry-run: nothing published or applied)\n",
                    env->tag);
            fprintf(env->out, "%s: no change set created\n", stack);
            (void)deploy_param_diff_write(env->out, current_stack, params,
                                          param_count);
        }
        rc = CLI_EXIT_OK;
        goto done;
    }

    /* Apply the infra stack (bootstrap CREATE carries no release identity;
     * an UPDATE preserves the prior release identity until the plugin
     * succeeds and the record step runs). */
    if (type == LIBAWS_CFN_CHANGE_SET_TYPE_CREATE) {
        build_site_params(env, project, "", "", params, &param_count);
        if (env->json == 0) {
            fprintf(env->out,
                    "stackctl: bootstrapping %s before deploying release %s\n",
                    stack, env->tag);
        }
        rc = run_change_set(env, ops, ud, client, region, stack,
                            create_change_set_name,
                            LIBAWS_CFN_CHANGE_SET_TYPE_CREATE, params,
                            param_count, NULL, 0, template_source, 1,
                            prior_review, current_stack, 0, &outcome);
    } else {
        build_site_params(env, project, prior_tag, prior_sha, params,
                          &param_count);
        if (prior_tag[0] != '\0' && prior_sha[0] != '\0') {
            (void)add_release_tags(tags, &tag_count, prior_tag, prior_sha);
        }
        rc = run_change_set(env, ops, ud, client, region, stack,
                            change_set_name, type, params, param_count, tags,
                            tag_count, template_source, 1, prior_review,
                            current_stack, 0, &outcome);
    }
    if (rc != CLI_EXIT_OK) {
        goto done;
    }
    if (outcome.aborted != 0) {
        rc = CLI_EXIT_OK;
        goto done;
    }
    if (outcome.executed == 0) {
        /* The apply change set was a no-op, so it did not prompt. Ask before
         * the plugin performs any site writes. */
        int decision = env->confirm != NULL
                           ? env->confirm(env->confirm_ud, "deploy? [y/N] ")
                           : CLI_CONFIRM_NONINTERACTIVE;

        if (decision == CLI_CONFIRM_NONINTERACTIVE ||
            decision == CLI_CONFIRM_EOF) {
            fprintf(env->err,
                    "stackctl: refusing to apply non-interactively without "
                    "--yes\n");
            rc = CLI_EXIT_USAGE;
            goto done;
        }
        if (decision != CLI_CONFIRM_YES) {
            if (env->json != 0) {
                report_json(env, stack, 0, 0, "aborted", current_stack, params,
                            param_count);
            } else {
                fprintf(env->out, "aborted\n");
            }
            rc = CLI_EXIT_OK;
            goto done;
        }
    }

    /* Refresh the stack outputs after any executed update. */
    if (outcome.executed != 0) {
        ops->stack_list_free(ud, &stacks);
        memset(&stacks, 0, sizeof(stacks));
        current_stack = NULL;
        rc = ops->describe_stacks(ud, client, region, stack, &stacks);
        if (rc != 0 || stacks.count == 0) {
            fprintf(env->err, "stackctl: cannot read outputs from %s\n",
                    stack);
            rc = CLI_EXIT_AWS;
            goto done;
        }
        current_stack = &stacks.items[0];
    }
    copy_stack_output(current_stack, "DistributionId", dist_id,
                      sizeof(dist_id));
    copy_stack_output(current_stack, "DistributionDomainName", dist_domain,
                      sizeof(dist_domain));
    copy_stack_output(current_stack, "SiteBucketName", site_bucket,
                      sizeof(site_bucket));
    copy_stack_output(current_stack, "VideoBucketName", video_bucket,
                      sizeof(video_bucket));

    /* Invoke the project-owned plugin exactly once, after the stack update. */
    build_site_plugin_invocation(env, repo_root, project, region,
                                 release_paths, dist_id, dist_domain,
                                 site_bucket, video_bucket, 0, &inv);
    rc = ops->run_deploy_plugin(ud, &inv);
    if (rc != CLI_EXIT_OK) {
        goto done;
    }

    /* Record release state on the stack (same tags/params as instance). */
    build_site_params(env, project, env->tag, env->manifest_sha, params,
                      &param_count);
    tag_count = 0;
    rc = add_release_tags(tags, &tag_count, env->tag, env->manifest_sha);
    if (rc != 0) {
        fprintf(env->err,
                "stackctl: cannot determine release identity for tagging\n");
        rc = CLI_EXIT_USAGE;
        goto done;
    }
    rc = run_change_set(env, ops, ud, client, region, stack,
                        record_change_set_name, LIBAWS_CFN_CHANGE_SET_TYPE_UPDATE,
                        params, param_count, tags, tag_count, template_source,
                        0, 0, current_stack, 0, &outcome);
    if (rc != CLI_EXIT_OK) {
        goto done;
    }
    if (env->json != 0) {
        report_json(env, stack, outcome.change_count, env->executed != 0,
                    "deployed", current_stack, params, param_count);
    } else {
        fprintf(env->out, "%s: deployed release %s\n", stack, env->tag);
    }
    rc = CLI_EXIT_OK;

done:
    free(release_paths);
    ops->stack_list_free(ud, &stacks);
    ops->cfn_destroy(ud, client);
    ops->aws_free(ud, aws);
    return rc;
}

static int deploy_run_impl(deploy_env *env) {
    const deploy_ops *ops;
    void *ud;
    struct prod_context prod_ctx = {0};
    const char *project;
    const char *region;
    const char *targets;
    char repo_root[PATH_MAX];
    char template_path[PATH_MAX];
    char *allocated_root = NULL;
    char *template_body = NULL;
    const char *template_source = "";
    const char *template_override;
    int ami_pinned;
    int site;
    char bucket[256];
    char stack[LIBAWS_CFN_STACK_NAME_MAX];
    char change_set_name[LIBAWS_CFN_CHANGE_SET_NAME_MAX];
    char ami_ids[2][64] = {{0}};
    char ami_arches[2][8] = {{0}};
    size_t ami_count = 0;
    const char *const *arches;
    int rollback;
    int exists = 0;
    libaws_ctx *aws = NULL;
    libaws_cfn_client *client = NULL;
    libaws_cfn_stack_list stacks = {0};
    libaws_cfn_change_set_type type = LIBAWS_CFN_CHANGE_SET_TYPE_CREATE;
    int prior_review = 0;
    libaws_cfn_parameter params[64] = {0};
    size_t param_count = 0;
    libaws_cfn_tag tags[2] = {0};
    size_t tag_count = 0;
    char create_change_set_name[LIBAWS_CFN_CHANGE_SET_NAME_MAX];
    char record_change_set_name[LIBAWS_CFN_CHANGE_SET_NAME_MAX];
    char prior_pinned[128] = {0};
    int live_count = 0;
    const libaws_cfn_stack *current_stack = NULL;
    int rc;

    if (env == NULL || env->cfg == NULL || env->config_dir == NULL) {
        return CLI_EXIT_USAGE;
    }
    ops = env->ops != NULL ? env->ops : test_ops;
    ud = env->ops_ud != NULL ? env->ops_ud : test_ops_ud;
    if (ops == NULL) {
        ops = &complete_ops;
        prod_ctx.project = config_project(env->cfg);
        prod_ctx.region = config_region(env->cfg);
        prod_ctx.bazel = config_get(env->cfg, "BAZEL_COMMAND");
        prod_ctx.release_config =
            config_get(env->cfg, "BAZEL_RELEASE_CONFIG");
        prod_ctx.err = env->err;
        prod_ctx.ops = &complete_ops;
        prod_ctx.ops_ud = &prod_ctx;
        ud = &prod_ctx;
    }
    if (ops->git_provenance == NULL || ops->resolve_bucket == NULL ||
        ops->create_change_set == NULL) {
        return CLI_EXIT_USAGE;
    }

    project = config_project(env->cfg);
    region = config_region(env->cfg);
    site = cli_project_is_site(env->cfg);
    targets = config_get(env->cfg, "RELEASE_TARGETS");
    ami_pinned = !site &&
                 strcmp(config_get(env->cfg, "AMI_POLICY"), "pinned") == 0;
    snprintf(stack, sizeof(stack), "%s-infra", project);
    snprintf(change_set_name, sizeof(change_set_name), "%s-infra-deploy",
             project);
    snprintf(create_change_set_name, sizeof(create_change_set_name),
             "%s-infra-create", project);
    snprintf(record_change_set_name, sizeof(record_change_set_name),
             "%s-infra-record", project);
    rollback = env->tag_arg != NULL && env->tag_arg[0] != '\0';

    rc = config_repo_root(env->config_dir, &allocated_root);
    if (rc == 0) {
        snprintf(repo_root, sizeof(repo_root), "%s", allocated_root);
        free(allocated_root);
    } else {
        const char *bwd = config_build_working_directory();

        snprintf(repo_root, sizeof(repo_root), "%s", bwd != NULL ? bwd : ".");
    }

    /*
     * Local tool/repository preflight before any provenance, freshness or AWS
     * work. A missing git/BAZEL_COMMAND or a non-Git checkout is a usage error,
     * not a provenance or freshness failure.
     */
    if (ops->preflight_local != NULL) {
        rc = ops->preflight_local(ud, repo_root,
                                  config_get(env->cfg, "BAZEL_COMMAND"),
                                  !rollback, !rollback);
        if (rc != CLI_EXIT_OK) {
            return rc;
        }
    }

    template_override = config_get(env->cfg, "TEMPLATE_OVERRIDE");
    if (ops->read_template_path != NULL) {
        rc = resolve_template_path(repo_root, template_override, template_path,
                                   sizeof(template_path));
        if (rc != 0) {
            fprintf(env->err, "stackctl: cannot resolve the infra template path\n");
            return CLI_EXIT_USAGE;
        }
        rc = ops->read_template_path(ud, template_path, &template_body);
        if (rc != 0) {
            fprintf(env->err, "stackctl: cannot read the infra template %s\n",
                    template_path);
            return CLI_EXIT_USAGE;
        }
        template_source = template_body;
        /* §6.3 structural contract, fail-closed before any AWS call. */
        rc = tc_check_buffer(template_path, template_source,
                             strlen(template_source),
                             site ? TC_MODE_SITE_INFRA : TC_MODE_INFRA);
        if (rc != 0) {
            fprintf(env->err,
                    "stackctl: template %s violates the §6.3 contract\n",
                    template_path);
            return CLI_EXIT_USAGE;
        }
    } else if (ops->read_template != NULL) {
        /* Legacy test seam: no real path to name in diagnostics. */
        rc = ops->read_template(ud, repo_root, &template_body);
        if (rc != 0) {
            fprintf(env->err, "stackctl: cannot read the infra template\n");
            return CLI_EXIT_USAGE;
        }
        template_source = template_body;
    }

    if (rollback) {
        if (!tag_is_semver(env->tag_arg)) {
            fprintf(env->err, "stackctl: invalid release tag %s\n",
                    env->tag_arg);
            return CLI_EXIT_USAGE;
        }
        snprintf(env->tag, sizeof(env->tag), "%s", env->tag_arg);
    } else {
        {
            /*
             * A dirty tree is tolerated only for rollback (--tag) or
             * --skip-build. A fresh stamped deploy must never build from a
             * dirty checkout, so --allow-dirty has no effect there.
             */
            int provenance_allow_dirty =
                env->allow_dirty && (rollback || env->skip_build);

            rc = ops->git_provenance(ud, repo_root, provenance_allow_dirty,
                                     env->tag, sizeof(env->tag), env->commit,
                                     sizeof(env->commit));
        }
        if (rc != 0) {
            /* The production provenance stage emits the ambiguity diagnostic
             * itself so it can name every offending tag (F14). */
            if (rc != CLI_EXIT_USAGE) {
                fprintf(env->err,
                        "stackctl: provenance gate failed (annotated vX.Y.Z "
                        "tag on HEAD and all configured remotes)\n");
            }
            return rc;
        }
        if (!tag_is_semver(env->tag)) {
            fprintf(env->err, "stackctl: HEAD has no vX.Y.Z release tag\n");
            return CLI_EXIT_VERIFY;
        }
        if (env->skip_build == 0) {
            rc = ops->freshness(ud, repo_root, targets);
            if (rc != 0) {
                fprintf(env->err,
                        "stackctl: freshness gate failed: deployment artifact "
                        "stale or unbuilt\n");
                return rc;
            }
        }
    }

    if (site) {
        rc = site_deploy_run(env, ops, ud, repo_root, template_source, project,
                             region, targets);
        free(prod_ctx.pending_publish_paths);
        free(template_body);
        return rc;
    }

    rc = ops->resolve_bucket(ud, project, region, bucket, sizeof(bucket));
    if (rc != 0) {
        fprintf(env->err, "stackctl: cannot resolve the artifact bucket\n");
        return CLI_EXIT_AWS;
    }

    /* AMI-region preflight before any publish or stack mutation. */
    arches = config_arch_list(env->cfg);
    for (size_t i = 0; arches != NULL && arches[i] != NULL; i++) {
        int found = 0;

        if (ami_count >= 2) {
            break;
        }
        rc = ops->resolve_ami(ud, env->cfg, region, arches[i], ami_ids[ami_count],
                              sizeof(ami_ids[ami_count]));
        if (rc != 0) {
            fprintf(env->err,
                    "stackctl: cannot resolve the %s AMI in %s\n", arches[i],
                    region);
            return CLI_EXIT_USAGE;
        }
        rc = ops->ami_exists(ud, region, ami_ids[ami_count], &found);
        if (rc != 0) {
            fprintf(env->err, "stackctl: cannot verify the %s AMI in %s\n",
                    arches[i], region);
            return CLI_EXIT_AWS;
        }
        if (found == 0) {
            fprintf(env->err,
                    "stackctl: AMI %s for %s does not resolve in %s\n",
                    ami_ids[ami_count], arches[i], region);
            return CLI_EXIT_USAGE;
        }
        snprintf(ami_arches[ami_count], sizeof(ami_arches[ami_count]), "%s",
                 arches[i]);
        ami_count++;
    }

    /* F3: create the mutating AWS client and assert project identity before
     * any S3/CFN mutation and before the dry-run bail. Bucket naming may have
     * already made its own read-only STS call. */
    rc = ops->aws_init(ud, project, &aws);
    if (rc != 0) {
        fprintf(env->err, "stackctl: cannot authenticate as %s\n", project);
        return CLI_EXIT_AWS;
    }
    rc = ops->cfn_create(ud, aws, &client);
    if (rc != 0) {
        ops->aws_free(ud, aws);
        return CLI_EXIT_AWS;
    }
    if (ops->assert_identity != NULL) {
        rc = ops->assert_identity(ud, aws, project);
        if (rc != 0) {
            goto done;
        }
    }

    /* Detect stack absence before publishing: on FIRST deploy the artifact
     * bucket is created by the infra stack's CREATE, so the upload must wait
     * until that CREATE has completed (the bootstrap branch below). */
    rc = ops->describe_stacks(ud, client, region, stack, &stacks);
    if (rc == ENOENT || (rc == 0 && stacks.count == 0)) {
        type = LIBAWS_CFN_CHANGE_SET_TYPE_CREATE;
    } else if (rc != 0) {
        fprintf(env->err, "stackctl: cannot describe %s\n", stack);
        rc = CLI_EXIT_AWS;
        goto done;
    } else {
        libaws_cfn_stack_status status = stacks.items[0].status;

        if (libaws_cfn_stack_status_is_in_progress(status)) {
            fprintf(env->err,
                    "stackctl: another operation is in progress on %s\n",
                    stack);
            rc = CLI_EXIT_AWS;
            goto done;
        }
        if (status_is_healthy(status)) {
            type = LIBAWS_CFN_CHANGE_SET_TYPE_UPDATE;
        } else if (status == LIBAWS_CFN_STACK_STATUS_REVIEW_IN_PROGRESS) {
            type = LIBAWS_CFN_CHANGE_SET_TYPE_CREATE;
            prior_review = 1;
        } else if (status == LIBAWS_CFN_STACK_STATUS_ROLLBACK_COMPLETE) {
            fprintf(env->err,
                    "stackctl: %s is in ROLLBACK_COMPLETE (failed create); "
                    "delete the stack, then re-run deploy\n",
                    stack);
            rc = CLI_EXIT_AWS;
            goto done;
        } else if (status == LIBAWS_CFN_STACK_STATUS_UPDATE_ROLLBACK_FAILED) {
            fprintf(env->err,
                    "stackctl: %s is in UPDATE_ROLLBACK_FAILED; run "
                    "`aws cloudformation continue-update-rollback` (manual)\n",
                    stack);
            rc = CLI_EXIT_AWS;
            goto done;
        } else if (status == LIBAWS_CFN_STACK_STATUS_DELETE_FAILED) {
            fprintf(env->err,
                    "stackctl: %s is in DELETE_FAILED; inspect and remove the "
                    "failed resources, then re-run deploy\n",
                    stack);
            rc = CLI_EXIT_AWS;
            goto done;
        } else {
            fprintf(env->err, "stackctl: %s is in %s; refusing to proceed\n",
                    stack, libaws_cfn_stack_status_string(status));
            rc = CLI_EXIT_AWS;
            goto done;
        }
        {
            const char *pinned =
                libaws_cfn_stack_tag(&stacks.items[0], "stackctl:release-tag");

            if (pinned != NULL) {
                snprintf(prior_pinned, sizeof(prior_pinned), "%s", pinned);
            }
        }
    }
    current_stack = stacks.count > 0 ? &stacks.items[0] : NULL;

    if (ops->count_live_instances != NULL) {
        int counted = 0;

        if (ops->count_live_instances(ud, region, &counted) == 0) {
            live_count = counted;
        }
    }

    rc = ops->release_exists(ud, bucket, env->tag, &exists);
    if (rc != 0) {
        fprintf(env->err, "stackctl: cannot check releases/%s/\n", env->tag);
        return CLI_EXIT_AWS;
    }

    int need_publish = 0;

    if (exists != 0) {
        if (env->skip_build != 0 && !rollback) {
            fprintf(env->err,
                    "stackctl: tag %s is immutable; cut a new tag (--skip-build "
                    "does not override tag immutability)\n",
                    env->tag);
            return CLI_EXIT_VERIFY;
        }
        rc = ops->verify_release(ud, bucket, env->tag, env->manifest_sha,
                                 sizeof(env->manifest_sha));
        if (rc != 0) {
            fprintf(env->err,
                    "stackctl: release %s failed manifest verification\n",
                    env->tag);
            return rc == CLI_EXIT_VERIFY ? CLI_EXIT_VERIFY : CLI_EXIT_AWS;
        }
    } else if (rollback) {
        char available[512] = {0};

        if (ops->list_releases != NULL &&
            ops->list_releases(ud, bucket, available, sizeof(available)) == 0 &&
            available[0] != '\0') {
            fprintf(env->err,
                    "stackctl: release %s no longer exists (pruned); "
                    "available releases: %s\n",
                    env->tag, available);
        } else {
            fprintf(env->err,
                    "stackctl: release %s no longer exists (pruned); "
                    "available releases are listed by `stackctl status`\n",
                    env->tag);
        }
        return CLI_EXIT_VERIFY;
    } else if (env->dry_run != 0) {
        /* F22: a dry run performs no S3 writes; skip publishing entirely. */
    } else {
        need_publish = 1;
    }

    /* F22: a dry run stops here — identity/provenance/AMI checks already ran,
     * but nothing is published and no change set is created. */
    if (env->dry_run != 0) {
        build_change_set_params(env, project, 1, ami_pinned, ami_ids,
                                ami_arches, ami_count, params, &param_count);
        if (env->json != 0) {
            report_json(env, stack, 0, 0, "dry-run", current_stack, params,
                        param_count);
        } else {
            fprintf(env->out,
                    "release: %s (dry-run: nothing published or applied)\n",
                    env->tag);
            fprintf(env->out, "%s: no change set created\n", stack);
            (void)deploy_param_diff_write(env->out, current_stack, params,
                                          param_count);
            fprintf(env->out, "live Project instances: %d\n", live_count);
        }
        rc = CLI_EXIT_OK;
        goto done;
    }

    deploy_cs_outcome outcome = {0};

    if (type == LIBAWS_CFN_CHANGE_SET_TYPE_CREATE) {
        /*
         * First deploy: create the stack (and its artifact bucket) BEFORE
         * publishing. The CREATE change set carries no release identity — the
         * template defaults ReleaseTag/ReleaseManifestSha256 to "" — and no
         * stackctl:release-* tags. After it completes, publish, then run an
         * UPDATE change set that records the release with the usual parameters
         * and tags. If publishing fails after the stack exists, this command
         * returns failure but leaves a usable stack: a re-run takes the UPDATE
         * path (publish -> record) and self-heals.
         */
        deploy_cs_outcome create_outcome = {0};

        /*
         * Prove the local publish path before the first CREATE change set:
         * --skip-build can bypass freshness, but the bootstrap must not create
         * the stack only to fail enumerating/reading local artifacts.
         */
        if (need_publish != 0 && ops->preflight_publish != NULL) {
            rc = ops->preflight_publish(ud, repo_root, targets);
            if (rc != CLI_EXIT_OK) {
                goto done;
            }
        }
        build_change_set_params(env, project, 0, ami_pinned, ami_ids,
                                ami_arches, ami_count, params, &param_count);
        if (env->json == 0) {
            fprintf(env->out,
                    "stackctl: bootstrapping %s before publishing release %s\n",
                    stack, env->tag);
        }
        rc = run_change_set(env, ops, ud, client, region, stack,
                            create_change_set_name, LIBAWS_CFN_CHANGE_SET_TYPE_CREATE,
                            params, param_count, NULL, 0, template_source, 1,
                            prior_review, current_stack, live_count,
                            &create_outcome);
        if (rc != CLI_EXIT_OK) {
            goto done;
        }
        if (create_outcome.executed == 0) {
            rc = CLI_EXIT_OK;
            goto done;
        }

        if (need_publish != 0) {
            rc = publish_and_verify(env, ops, ud, bucket, repo_root, targets);
            if (rc != CLI_EXIT_OK) {
                goto done;
            }
        }

        build_change_set_params(env, project, 1, ami_pinned, ami_ids,
                                ami_arches, ami_count, params, &param_count);
        rc = add_release_tags(tags, &tag_count, env->tag, env->manifest_sha);
        if (rc != 0) {
            fprintf(env->err,
                    "stackctl: cannot determine release identity for "
                    "tagging\n");
            rc = CLI_EXIT_USAGE;
            goto done;
        }
        if (env->json == 0) {
            fprintf(env->out, "stackctl: recording release %s on %s\n",
                    env->tag, stack);
        }
        rc = run_change_set(env, ops, ud, client, region, stack,
                            record_change_set_name, LIBAWS_CFN_CHANGE_SET_TYPE_UPDATE,
                            params, param_count, tags, tag_count,
                            template_source, 0, 0, current_stack, live_count,
                            &outcome);
        if (rc != CLI_EXIT_OK) {
            goto done;
        }
        if (outcome.executed == 0) {
            rc = CLI_EXIT_OK;
            goto done;
        }
    } else {
        /* Existing stack: prove the local publish set, then publish first and
         * run a single recording change set. An empty cquery result is a local
         * freshness problem, not a successful manifest-less release. */
        if (need_publish != 0) {
            if (ops->preflight_publish != NULL) {
                rc = ops->preflight_publish(ud, repo_root, targets);
                if (rc != CLI_EXIT_OK) {
                    goto done;
                }
            }
            rc = publish_and_verify(env, ops, ud, bucket, repo_root, targets);
            if (rc != CLI_EXIT_OK) {
                goto done;
            }
        }
        build_change_set_params(env, project, 1, ami_pinned, ami_ids,
                                ami_arches, ami_count, params, &param_count);
        rc = add_release_tags(tags, &tag_count, env->tag, env->manifest_sha);
        if (rc != 0) {
            fprintf(env->err,
                    "stackctl: cannot determine release identity for "
                    "tagging\n");
            rc = CLI_EXIT_USAGE;
            goto done;
        }
        rc = run_change_set(env, ops, ud, client, region, stack,
                            change_set_name, type, params, param_count, tags,
                            tag_count, template_source, 1, prior_review,
                            current_stack, live_count, &outcome);
        if (rc != CLI_EXIT_OK) {
            goto done;
        }
        if (outcome.executed == 0) {
            rc = CLI_EXIT_OK;
            goto done;
        }
    }

    /* Step 5: prune old releases. A prune failure never fails the deploy. */
    if (ops->prune_releases != NULL) {
        rc = ops->prune_releases(ud, bucket,
                                 prior_pinned[0] != '\0' ? prior_pinned : NULL,
                                 env->previous_tag[0] != '\0'
                                     ? env->previous_tag
                                     : NULL,
                                 env->tag);
        if (rc != 0) {
            fprintf(env->err,
                    "stackctl: warning: release pruning was incomplete\n");
        }
        rc = CLI_EXIT_OK;
    }

    if (env->json != 0) {
        report_json(env, stack, outcome.change_count, 1, "deployed",
                    current_stack, params, param_count);
    } else {
        fprintf(env->out, "%s: deployed release %s\n", stack, env->tag);
    }
    rc = CLI_EXIT_OK;

done:
    free(prod_ctx.pending_publish_paths);
    free(template_body);
    ops->stack_list_free(ud, &stacks);
    ops->cfn_destroy(ud, client);
    ops->aws_free(ud, aws);
    return rc;
}

int deploy_run(deploy_env *env) { return deploy_run_impl(env); }

/* ------------------------------------------------------------------------- */
/* Public entry point                                                        */
/* ------------------------------------------------------------------------- */

static int confirm_with_ctx(void *ud, const char *prompt) {
    return cli_confirm((cli_ctx *)ud, prompt);
}

/*
 * Read the tag recorded immediately before this run from the release-history
 * file (`<timestamp>\t<tag>` lines). A fresh state dir yields no tag.
 */
static void last_release_tag(state_store *store, char *out, size_t cap) {
    const char *path;
    FILE *file;
    char line[256];

    out[0] = '\0';
    if (store == NULL) {
        return;
    }
    path = state_release_history_path(store);
    if (path == NULL) {
        return;
    }
    file = fopen(path, "r");
    if (file == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), file) != NULL) {
        char *tab = strchr(line, '\t');
        char *tag;
        char *end;

        if (tab == NULL) {
            continue;
        }
        tag = tab + 1;
        end = tag + strlen(tag);
        while (end > tag && (end[-1] == '\n' || end[-1] == '\r')) {
            *--end = '\0';
        }
        if (tag[0] != '\0') {
            snprintf(out, cap, "%s", tag);
        }
    }
    fclose(file);
}

static void log_outcome(cli_ctx *ctx, int code) {
    state_store *store = cli_ctx_state(ctx);
    char args[512];
    char outcome[32];
    char **argv = cli_ctx_verb_argv(ctx);
    int argc = cli_ctx_verb_argc(ctx);

    if (store == NULL) {
        return;
    }
    if (cli_redact_args((const char *const *)argv, (size_t)argc, args,
                        sizeof(args)) != 0) {
        snprintf(args, sizeof(args), "deploy");
    }
    snprintf(outcome, sizeof(outcome), "%s",
             code == CLI_EXIT_OK ? "success" : "failure");
    (void)state_operations_log_append(store, "deploy", args, outcome);
}

int cli_cmd_deploy(cli_ctx *ctx) {
    static const cli_option_spec specs[] = {
        {"tag", 0, 1, 0, "<vX.Y.Z>", "deploy/roll back an existing release tag"},
        {"allow-dirty", 0, 0, 0, NULL, "allow a dirty working tree"},
        {"skip-build", 0, 0, 0, NULL, "skip the freshness gate"},
    };
    cli_args args = {0};
    deploy_env env = {0};
    int rc;

    if (ctx == NULL) {
        return cli_fail(NULL, CLI_EXIT_USAGE, "deploy: no context");
    }
    rc = cli_ctx_parse_args(ctx, specs, sizeof(specs) / sizeof(specs[0]),
                            &args);
    if (rc != 0) {
        return cli_fail(ctx, CLI_EXIT_USAGE, "deploy: invalid arguments");
    }
    if (args.positional_count != 0) {
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE,
                        "deploy does not take positional arguments");
    }
    env.tag_arg = cli_args_value(&args, "tag");
    env.allow_dirty = cli_args_flag(&args, "allow-dirty");
    env.skip_build = cli_args_flag(&args, "skip-build");
    /* Keep the tag pointer valid until after deploy_run(). */
    env.cfg = cli_ctx_config(ctx);
    if (env.tag_arg != NULL && cli_project_is_site(env.cfg)) {
        cli_args_free(&args);
        return cli_fail(
            ctx, CLI_EXIT_USAGE,
            "deploy --tag is not supported for PROJECT_KIND=site; roll back "
            "by checking out the old tag and running `deploy`");
    }
    env.config_dir = config_dir(env.cfg);
    if (env.config_dir == NULL) {
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE,
                        "deploy: cannot locate the project config directory");
    }
    env.yes = cli_ctx_yes(ctx);
    env.dry_run = cli_ctx_dry_run(ctx);
    env.json = cli_ctx_json(ctx);
    env.out = stdout;
    env.err = stderr;
    env.ops = NULL;
    env.ops_ud = NULL;
    env.confirm = confirm_with_ctx;
    env.confirm_ud = ctx;
    last_release_tag(cli_ctx_state(ctx), env.previous_tag,
                     sizeof(env.previous_tag));

    rc = deploy_run(&env);
    if (rc == CLI_EXIT_OK && env.dry_run == 0 && env.tag[0] != '\0') {
        state_store *store = cli_ctx_state(ctx);

        if (store != NULL) {
            (void)state_release_history_append(store, env.tag);
        }
    }
    cli_args_free(&args);
    log_outcome(ctx, rc);
    return rc;
}
