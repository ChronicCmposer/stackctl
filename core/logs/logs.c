/*
 * logs.c — local-first log collection (CONTRACT §4.1).
 *
 * Capture → redact → hash → manifest → optional S3 PUT. The bundle and
 * manifest are always written locally before any upload; an upload failure
 * demotes the result to LOCAL_ONLY and rewrites the manifest as partial.
 */

#include "logs.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include "yyjson.h"

#include "collector_py.h"
#include "logs_internal.h"

#define LOGS_BUNDLE_NAME "bundle.log"
#define LOGS_MANIFEST_NAME "manifest.json"

static const char BASE64_ALPHABET[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* ---------------------------------------------------------------------- */
/* small helpers                                                          */
/* ---------------------------------------------------------------------- */

static void set_error(logs_result *out, const char *fmt, ...) {
    va_list args;

    if (out == NULL) {
        return;
    }
    va_start(args, fmt);
    vsnprintf(out->error, sizeof out->error, fmt, args);
    va_end(args);
}

const char *logs_status_name(logs_status status) {
    switch (status) {
    case LOGS_STATUS_OK:
        return "OK";
    case LOGS_STATUS_PARTIAL:
        return "PARTIAL";
    case LOGS_STATUS_LOCAL_ONLY:
        return "LOCAL_ONLY";
    case LOGS_STATUS_SSH_FAILED:
        return "SSH_FAILED";
    case LOGS_STATUS_INVALID:
        return "INVALID";
    case LOGS_STATUS_NOMEM:
        return "NOMEM";
    }
    return "UNKNOWN";
}

int logs_base64_encode(const unsigned char *data, size_t len, char **out) {
    size_t out_len;
    char *encoded;
    size_t i;
    size_t o;

    if (out == NULL) {
        return EINVAL;
    }
    *out = NULL;
    if (data == NULL && len != 0) {
        return EINVAL;
    }
    out_len = ((len + 2) / 3) * 4;
    encoded = malloc(out_len + 1);
    if (encoded == NULL) {
        return ENOMEM;
    }
    o = 0;
    for (i = 0; i + 2 < len; i += 3) {
        uint32_t triple = ((uint32_t)data[i] << 16) |
                          ((uint32_t)data[i + 1] << 8) | (uint32_t)data[i + 2];

        encoded[o++] = BASE64_ALPHABET[(triple >> 18) & 0x3f];
        encoded[o++] = BASE64_ALPHABET[(triple >> 12) & 0x3f];
        encoded[o++] = BASE64_ALPHABET[(triple >> 6) & 0x3f];
        encoded[o++] = BASE64_ALPHABET[triple & 0x3f];
    }
    if (i < len) {
        uint32_t triple = (uint32_t)data[i] << 16;

        if (i + 1 < len) {
            triple |= (uint32_t)data[i + 1] << 8;
        }
        encoded[o++] = BASE64_ALPHABET[(triple >> 18) & 0x3f];
        encoded[o++] = BASE64_ALPHABET[(triple >> 12) & 0x3f];
        encoded[o++] = i + 1 < len ? BASE64_ALPHABET[(triple >> 6) & 0x3f] : '=';
        encoded[o++] = '=';
    }
    encoded[o] = '\0';
    *out = encoded;
    return 0;
}

int logs_utc_format(const char *fmt, char *out, size_t out_size) {
    time_t now;
    struct tm utc;

    if (fmt == NULL || out == NULL || out_size == 0) {
        return EINVAL;
    }
    now = time(NULL);
    if (now == (time_t)-1 || gmtime_r(&now, &utc) == NULL) {
        return EINVAL;
    }
    if (strftime(out, out_size, fmt, &utc) == 0) {
        return ERANGE;
    }
    return 0;
}

int logs_run_id_now(char out[LOGS_RUN_ID_MAX]) {
    return logs_utc_format("%Y%m%dT%H%M%SZ", out, LOGS_RUN_ID_MAX);
}

int logs_mkdir_p(const char *path) {
    char buffer[LOGS_PATH_MAX];
    size_t len;

    if (path == NULL || path[0] == '\0') {
        return EINVAL;
    }
    len = strlen(path);
    if (len >= sizeof buffer) {
        return ENAMETOOLONG;
    }
    memcpy(buffer, path, len + 1);
    for (size_t i = 1; i < len; i++) {
        if (buffer[i] != '/') {
            continue;
        }
        buffer[i] = '\0';
        if (mkdir(buffer, 0700) != 0 && errno != EEXIST) {
            return errno != 0 ? errno : EIO;
        }
        buffer[i] = '/';
    }
    if (mkdir(buffer, 0700) != 0 && errno != EEXIST) {
        return errno != 0 ? errno : EIO;
    }
    return 0;
}

/* ---------------------------------------------------------------------- */
/* redaction (CONTRACT §7)                                                */
/* ---------------------------------------------------------------------- */

typedef struct redaction_key {
    const char *text;
    int query_param;  /* value may end at '&' or whitespace */
    int allow_equals; /* accept `key = value` (optional whitespace) */
    int allow_colon;  /* accept `key: value` (optional whitespace) */
} redaction_key;

static const redaction_key REDACTION_KEYS[] = {
    {"password", 0, 1, 1},
    {"passphrase", 0, 1, 1},
    {"secret", 0, 1, 1},
    {"token", 0, 1, 1},
    {"Authorization", 0, 0, 1},
    {"aws_secret_access_key", 1, 1, 1},
    {"x-amz-signature", 1, 1, 0},
};

static int ci_match_at(const char *haystack, const char *needle) {
    size_t i;

    for (i = 0; needle[i] != '\0'; i++) {
        if (haystack[i] == '\0') {
            return 0;
        }
        if (tolower((unsigned char)haystack[i]) !=
            tolower((unsigned char)needle[i])) {
            return 0;
        }
    }
    return 1;
}

static int append_bytes(char *out, size_t out_size, size_t *pos, const char *src,
                        size_t len) {
    if (*pos + len >= out_size) {
        return ERANGE;
    }
    memcpy(out + *pos, src, len);
    *pos += len;
    out[*pos] = '\0';
    return 0;
}

int logs_redact_line(const char *in, char *out, size_t out_size) {
    size_t i = 0;
    size_t o = 0;

    if (in == NULL || out == NULL || out_size == 0) {
        return EINVAL;
    }
    out[0] = '\0';
    while (in[i] != '\0') {
        const redaction_key *match = NULL;
        size_t key_len = 0;
        size_t value_start = 0;
        int query_tail = 0;
        int rc;

        for (size_t k = 0; k < sizeof REDACTION_KEYS / sizeof REDACTION_KEYS[0];
             k++) {
            size_t p;
            size_t ws_before = 0;
            size_t ws_after = 0;
            char separator = '\0';

            if (!ci_match_at(in + i, REDACTION_KEYS[k].text)) {
                continue;
            }
            p = i + strlen(REDACTION_KEYS[k].text);
            while (in[p] == ' ' || in[p] == '\t') {
                ws_before++;
                p++;
            }
            if (REDACTION_KEYS[k].allow_equals && in[p] == '=') {
                separator = '=';
            } else if (REDACTION_KEYS[k].allow_colon && in[p] == ':') {
                separator = ':';
            }
            if (separator == '\0') {
                continue;
            }
            p++;
            while (in[p] == ' ' || in[p] == '\t') {
                ws_after++;
                p++;
            }
            match = &REDACTION_KEYS[k];
            key_len = p - i;
            value_start = p;
            query_tail = match->query_param && separator == '=' &&
                         ws_before == 0 && ws_after == 0;
            break;
        }
        if (match == NULL) {
            rc = append_bytes(out, out_size, &o, in + i, 1);
            if (rc != 0) {
                return rc;
            }
            i++;
            continue;
        }
        {
            size_t j;

            rc = append_bytes(out, out_size, &o, in + i, key_len);
            if (rc != 0) {
                return rc;
            }
            rc = append_bytes(out, out_size, &o, "<redacted>", 10);
            if (rc != 0) {
                return rc;
            }
            j = value_start;
            if (query_tail) {
                while (in[j] != '\0' && in[j] != '&' &&
                       !isspace((unsigned char)in[j])) {
                    j++;
                }
            } else {
                while (in[j] != '\0' && in[j] != '\n') {
                    j++;
                }
            }
            i = j;
        }
    }
    out[o] = '\0';
    return 0;
}

/* ---------------------------------------------------------------------- */
/* remote command                                                         */
/* ---------------------------------------------------------------------- */

/*
 * Remote invocation shape. The login shell parses the whole string, so no
 * construct may be shell-specific: every token is either a plain word, a
 * base64 value (safe alphabet), or a single-quoted argument containing only
 * double quotes and backslashes, all valid in sh, bash, fish and csh. The
 * single-quoted payload re-execs bash explicitly, then runs a tiny Python
 * bootstrap that decodes the embedded collector from the environment and
 * execs it, keeping the collector's stdout/stderr and exit code intact.
 */
#define LOGS_REMOTE_BOOTSTRAP                                                  \
    "bash -c 'python3 -c \"import base64,os;"                                \
    "exec(base64.b64decode(os.environ[\\\"STACKCTL_LOG_PY_B64\\\"],"    \
    "validate=True))\"'"

int logs_build_remote_command(const char *spec_json, size_t max_bytes,
                              char **cmd_out) {
    static const char format[] =
        "sudo env STACKCTL_LOG_SPEC_B64=%s STACKCTL_LOG_MAX_BYTES=%zu "
        "STACKCTL_LOG_PY_B64=%s " LOGS_REMOTE_BOOTSTRAP;
    char *encoded = NULL;
    char *py_encoded = NULL;
    char *command = NULL;
    int len;
    int rc;

    if (cmd_out == NULL) {
        return EINVAL;
    }
    *cmd_out = NULL;
    if (max_bytes == 0) {
        max_bytes = LOGS_MAX_BUNDLE_BYTES;
    }
    rc = logs_base64_encode((const unsigned char *)(spec_json != NULL ? spec_json : ""),
                            spec_json != NULL ? strlen(spec_json) : 0, &encoded);
    if (rc != 0) {
        return rc;
    }
    rc = logs_base64_encode((const unsigned char *)logs_collector_py,
                            strlen(logs_collector_py), &py_encoded);
    if (rc != 0) {
        free(encoded);
        return rc;
    }
    len = snprintf(NULL, 0, format, encoded, max_bytes, py_encoded);
    if (len < 0) {
        free(encoded);
        free(py_encoded);
        return EINVAL;
    }
    command = malloc((size_t)len + 1);
    if (command == NULL) {
        free(encoded);
        free(py_encoded);
        return ENOMEM;
    }
    rc = snprintf(command, (size_t)len + 1, format, encoded, max_bytes,
                  py_encoded);
    free(encoded);
    free(py_encoded);
    if (rc < 0 || rc > len) {
        free(command);
        return ENOMEM;
    }
    *cmd_out = command;
    return 0;
}

/* ---------------------------------------------------------------------- */
/* manifest                                                               */
/* ---------------------------------------------------------------------- */

static int write_manifest(const char *path, const logs_request *req,
                          const char *run_id, size_t bytes, const char *sha256,
                          int complete, const char *error) {
    yyjson_mut_doc *doc = NULL;
    yyjson_mut_val *root;
    char created_at[64];
    char tmp_path[LOGS_PATH_MAX];
    char *json = NULL;
    size_t json_len = 0;
    FILE *file = NULL;
    int rc = 0;

    if (logs_utc_format("%Y-%m-%dT%H:%M:%SZ", created_at, sizeof created_at) != 0) {
        return EINVAL;
    }
    doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return ENOMEM;
    }
    root = yyjson_mut_obj(doc);
    yyjson_mut_doc_set_root(doc, root);
    if (!yyjson_mut_obj_add_str(doc, root, "run_id", run_id) ||
        !yyjson_mut_obj_add_str(doc, root, "project", req->project) ||
        !yyjson_mut_obj_add_str(doc, root, "region", req->region) ||
        !yyjson_mut_obj_add_str(doc, root, "instance_id", req->instance_id) ||
        !yyjson_mut_obj_add_str(doc, root, "client", req->project) ||
        !yyjson_mut_obj_add_str(doc, root, "trigger", req->trigger) ||
        !yyjson_mut_obj_add_str(doc, root, "created_at", created_at) ||
        !yyjson_mut_obj_add_uint(doc, root, "bytes", (uint64_t)bytes) ||
        !yyjson_mut_obj_add_str(doc, root, "sha256", sha256) ||
        !yyjson_mut_obj_add_str(doc, root, "status",
                                complete ? "complete" : "partial") ||
        !yyjson_mut_obj_add_str(doc, root, "error", error != NULL ? error : "")) {
        yyjson_mut_doc_free(doc);
        return ENOMEM;
    }
    json = yyjson_mut_write(doc, 0, &json_len);
    yyjson_mut_doc_free(doc);
    if (json == NULL) {
        return ENOMEM;
    }
    if (snprintf(tmp_path, sizeof tmp_path, "%s.tmp", path) >= (int)sizeof tmp_path) {
        free(json);
        return ENAMETOOLONG;
    }
    file = fopen(tmp_path, "wb");
    if (file == NULL) {
        rc = errno != 0 ? errno : EIO;
        free(json);
        return rc;
    }
    if (fwrite(json, 1, json_len, file) != json_len) {
        rc = errno != 0 ? errno : EIO;
    }
    if (fclose(file) != 0 && rc == 0) {
        rc = errno != 0 ? errno : EIO;
    }
    if (rc == 0 && rename(tmp_path, path) != 0) {
        rc = errno != 0 ? errno : EIO;
    }
    if (rc != 0) {
        unlink(tmp_path);
    }
    free(json);
    return rc;
}

static int read_file_alloc(const char *path, char **data_out, size_t *len_out) {
    FILE *file;
    long size;
    char *data;

    if (path == NULL || data_out == NULL || len_out == NULL) {
        return EINVAL;
    }
    *data_out = NULL;
    *len_out = 0;
    file = fopen(path, "rb");
    if (file == NULL) {
        return errno != 0 ? errno : EIO;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return errno != 0 ? errno : EIO;
    }
    size = ftell(file);
    if (size < 0) {
        fclose(file);
        return errno != 0 ? errno : EIO;
    }
    rewind(file);
    data = malloc((size_t)size + 1);
    if (data == NULL) {
        fclose(file);
        return ENOMEM;
    }
    if ((size_t)size > 0 && fread(data, 1, (size_t)size, file) != (size_t)size) {
        fclose(file);
        free(data);
        return EIO;
    }
    data[size] = '\0';
    fclose(file);
    *data_out = data;
    *len_out = (size_t)size;
    return 0;
}

/* ---------------------------------------------------------------------- */
/* capture → redact                                                       */
/* ---------------------------------------------------------------------- */

static int redact_to_bundle(FILE *raw, const char *bundle_path, size_t max_bytes,
                            size_t *bytes_out, int *truncated_out) {
    FILE *bundle = NULL;
    char *line = NULL;
    size_t line_cap = 0;
    ssize_t got;
    size_t written = 0;
    int truncated = 0;
    int rc = 0;

    *bytes_out = 0;
    *truncated_out = 0;
    rewind(raw);
    bundle = fopen(bundle_path, "wb");
    if (bundle == NULL) {
        return errno != 0 ? errno : EIO;
    }
    while ((got = getline(&line, &line_cap, raw)) != -1) {
        size_t out_cap = (size_t)got * 2 + 64;
        char *redacted = malloc(out_cap);
        size_t redacted_len;

        if (redacted == NULL) {
            rc = ENOMEM;
            break;
        }
        if (logs_redact_line(line, redacted, out_cap) != 0) {
            free(redacted);
            rc = EIO;
            break;
        }
        redacted_len = strlen(redacted);
        if (written + redacted_len > max_bytes) {
            free(redacted);
            truncated = 1;
            break;
        }
        if (redacted_len > 0 &&
            fwrite(redacted, 1, redacted_len, bundle) != redacted_len) {
            free(redacted);
            rc = errno != 0 ? errno : EIO;
            break;
        }
        written += redacted_len;
        free(redacted);
    }
    free(line);
    if (rc == 0 && truncated) {
        char marker[128];

        int marker_len = snprintf(marker, sizeof marker,
                                  "=== truncated at %zu bytes ===\n", max_bytes);

        if (marker_len > 0 && fwrite(marker, 1, (size_t)marker_len, bundle) !=
                                  (size_t)marker_len) {
            rc = errno != 0 ? errno : EIO;
        } else {
            written += (size_t)marker_len;
        }
    }
    if (fclose(bundle) != 0 && rc == 0) {
        rc = errno != 0 ? errno : EIO;
    }
    *bytes_out = written;
    *truncated_out = truncated;
    return rc;
}

/* ---------------------------------------------------------------------- */
/* upload                                                                 */
/* ---------------------------------------------------------------------- */

static int put_with_retries(logs_put_fn put, libaws_s3_client *s3, const char *bucket,
                            const char *key, const void *data, size_t len,
                            const char *content_type) {
    char etag[LIBAWS_S3_ETAG_MAX];
    int attempt;
    int rc = EIO;

    for (attempt = 0; attempt <= LOGS_UPLOAD_RETRIES; attempt++) {
        memset(etag, 0, sizeof etag);
        rc = put(s3, bucket, key, data, len, content_type, etag);
        if (rc == 0) {
            return 0;
        }
    }
    return rc != 0 ? rc : EIO;
}

/* ---------------------------------------------------------------------- */
/* logs_collect                                                           */
/* ---------------------------------------------------------------------- */

static int request_is_valid(const logs_request *req) {
    if (req == NULL) {
        return 0;
    }
    if (req->project == NULL || req->project[0] == '\0') {
        return 0;
    }
    if (req->region == NULL || req->region[0] == '\0') {
        return 0;
    }
    if (req->instance_id == NULL || req->instance_id[0] == '\0') {
        return 0;
    }
    if (req->public_ip == NULL || req->public_ip[0] == '\0') {
        return 0;
    }
    if (req->state_dir == NULL || req->state_dir[0] == '\0') {
        return 0;
    }
    if (req->ssh_identity == NULL || req->ssh_identity[0] == '\0') {
        return 0;
    }
    if (req->known_hosts == NULL || req->known_hosts[0] == '\0') {
        return 0;
    }
    if (req->trigger == NULL) {
        return 0;
    }
    return 1;
}

int logs_collect(const logs_request *req, logs_ssh_capture_fn capture,
                 libaws_s3_client *s3, logs_put_fn put, logs_result *out) {
    char run_id[LOGS_RUN_ID_MAX];
    char dir[LOGS_PATH_MAX];
    char bundle_path[LOGS_PATH_MAX];
    char manifest_path[LOGS_PATH_MAX];
    char key_bundle[LOGS_PATH_MAX];
    char key_manifest[LOGS_PATH_MAX];
    char *command = NULL;
    char **argv = NULL;
    sshc_options opts;
    const char *operands[2];
    int deadline;
    size_t max_bytes;
    int remote_rc = 0;
    int capture_rc;
    int content_complete = 1;
    char content_error[LOGS_ERROR_MAX];
    FILE *raw = NULL;
    size_t bundle_bytes = 0;
    int truncated = 0;
    char *bundle_data = NULL;
    size_t bundle_len = 0;
    char sha256[LOGS_SHA256_HEX];
    char *manifest_data = NULL;
    size_t manifest_len = 0;
    int upload_enabled;
    int rc = 0;

    if (out == NULL) {
        return EINVAL;
    }
    memset(out, 0, sizeof *out);

    if (!request_is_valid(req)) {
        out->status = LOGS_STATUS_INVALID;
        set_error(out, "invalid logs request");
        return EINVAL;
    }
    content_error[0] = '\0';

    if (capture == NULL) {
        capture = sshc_exec_capture;
    }
    if (put == NULL) {
        put = libaws_s3_put_object;
    }
    deadline = req->deadline_sec > 0 ? req->deadline_sec : LOGS_DEFAULT_DEADLINE_SEC;
    max_bytes = req->max_bytes > 0 ? req->max_bytes : LOGS_MAX_BUNDLE_BYTES;

    rc = logs_run_id_now(run_id);
    if (rc != 0) {
        out->status = LOGS_STATUS_INVALID;
        set_error(out, "cannot format run id");
        return rc;
    }
    snprintf(out->run_id, sizeof out->run_id, "%s", run_id);

    if (snprintf(dir, sizeof dir, "%s/logs/%s/%s", req->state_dir,
                 req->instance_id, run_id) >= (int)sizeof dir ||
        snprintf(bundle_path, sizeof bundle_path, "%s/" LOGS_BUNDLE_NAME, dir) >=
            (int)sizeof bundle_path ||
        snprintf(manifest_path, sizeof manifest_path, "%s/" LOGS_MANIFEST_NAME,
                 dir) >= (int)sizeof manifest_path) {
        out->status = LOGS_STATUS_INVALID;
        set_error(out, "log path too long");
        return ENAMETOOLONG;
    }
    snprintf(out->local_dir, sizeof out->local_dir, "%s", dir);
    snprintf(out->bundle_path, sizeof out->bundle_path, "%s", bundle_path);
    snprintf(out->manifest_path, sizeof out->manifest_path, "%s", manifest_path);

    rc = logs_mkdir_p(dir);
    if (rc != 0) {
        out->status = rc == ENOMEM ? LOGS_STATUS_NOMEM : LOGS_STATUS_INVALID;
        set_error(out, "cannot create logs directory: %s", strerror(rc));
        return rc;
    }

    rc = logs_build_remote_command(req->spec_json, max_bytes, &command);
    if (rc != 0) {
        out->status = rc == ENOMEM ? LOGS_STATUS_NOMEM : LOGS_STATUS_INVALID;
        set_error(out, "cannot build remote command: %s", strerror(rc));
        return rc;
    }

    memset(&opts, 0, sizeof opts);
    opts.identity = req->ssh_identity;
    opts.known_hosts = req->known_hosts;
    opts.instance_id = req->instance_id;
    opts.strict_yes = req->strict_yes;
    opts.port = req->ssh_port > 0 ? req->ssh_port : 22;
    opts.user = req->ssh_user;
    operands[0] = req->public_ip;
    operands[1] = command;
    rc = sshc_build_argv(SSHC_KIND_SSH, &opts, operands, 2, &argv);
    free(command);
    if (rc != 0) {
        out->status = rc == ENOMEM ? LOGS_STATUS_NOMEM : LOGS_STATUS_INVALID;
        set_error(out, "cannot build ssh argv: %s", strerror(rc));
        return rc;
    }

    raw = tmpfile();
    if (raw == NULL) {
        sshc_argv_free(argv);
        out->status = LOGS_STATUS_INVALID;
        set_error(out, "cannot create capture buffer");
        return errno != 0 ? errno : EIO;
    }

    capture_rc = capture(argv, deadline, NULL, &remote_rc, raw);
    sshc_argv_free(argv);

    if (capture_rc == ETIMEDOUT) {
        content_complete = 0;
        snprintf(content_error, sizeof content_error, "capture timed out");
    } else if (capture_rc != 0) {
        fclose(raw);
        out->status = LOGS_STATUS_SSH_FAILED;
        set_error(out, "ssh transport failed: %s", strerror(capture_rc));
        return 0;
    } else if (remote_rc != 0) {
        content_complete = 0;
        snprintf(content_error, sizeof content_error,
                 "remote collector exited %d", remote_rc);
    }

    rc = redact_to_bundle(raw, bundle_path, max_bytes, &bundle_bytes, &truncated);
    fclose(raw);
    if (rc != 0) {
        unlink(bundle_path);
        out->status = rc == ENOMEM ? LOGS_STATUS_NOMEM : LOGS_STATUS_SSH_FAILED;
        set_error(out, "cannot redact bundle: %s", strerror(rc));
        return rc == ENOMEM ? rc : 0;
    }
    if (truncated) {
        content_complete = 0;
        snprintf(content_error, sizeof content_error, "truncated at %zu bytes",
                 max_bytes);
    }

    rc = read_file_alloc(bundle_path, &bundle_data, &bundle_len);
    if (rc != 0) {
        out->status = rc == ENOMEM ? LOGS_STATUS_NOMEM : LOGS_STATUS_SSH_FAILED;
        set_error(out, "cannot read bundle: %s", strerror(rc));
        return rc == ENOMEM ? rc : 0;
    }
    bundle_bytes = bundle_len;
    if (libaws_s3_sha256_hex(bundle_data, bundle_len, sha256) != 0) {
        free(bundle_data);
        out->status = LOGS_STATUS_INVALID;
        set_error(out, "cannot hash bundle");
        return EINVAL;
    }
    out->bytes = bundle_bytes;
    snprintf(out->sha256, sizeof out->sha256, "%s", sha256);

    rc = write_manifest(manifest_path, req, run_id, bundle_bytes, sha256,
                        content_complete, content_error);
    if (rc != 0) {
        free(bundle_data);
        out->status = rc == ENOMEM ? LOGS_STATUS_NOMEM : LOGS_STATUS_INVALID;
        set_error(out, "cannot write manifest: %s", strerror(rc));
        return rc;
    }

    upload_enabled = req->artifact_bucket != NULL &&
                     req->artifact_bucket[0] != '\0' && s3 != NULL;

    if (!upload_enabled) {
        free(bundle_data);
        out->status = content_complete ? LOGS_STATUS_OK : LOGS_STATUS_PARTIAL;
        if (!content_complete) {
            snprintf(out->error, sizeof out->error, "%s", content_error);
        }
        return 0;
    }

    if (snprintf(key_bundle, sizeof key_bundle,
                 "logs/%s/%s/%s/%s/" LOGS_BUNDLE_NAME, req->project,
                 req->region, req->instance_id, run_id) >= (int)sizeof key_bundle ||
        snprintf(key_manifest, sizeof key_manifest,
                 "logs/%s/%s/%s/%s/" LOGS_MANIFEST_NAME, req->project,
                 req->region, req->instance_id, run_id) >=
            (int)sizeof key_manifest) {
        free(bundle_data);
        out->status = LOGS_STATUS_INVALID;
        set_error(out, "s3 key too long");
        return ENAMETOOLONG;
    }

    rc = read_file_alloc(manifest_path, &manifest_data, &manifest_len);
    if (rc != 0) {
        free(bundle_data);
        out->status = rc == ENOMEM ? LOGS_STATUS_NOMEM : LOGS_STATUS_INVALID;
        set_error(out, "cannot read manifest: %s", strerror(rc));
        return rc;
    }

    rc = put_with_retries(put, s3, req->artifact_bucket, key_bundle, bundle_data,
                          bundle_len, "text/plain");
    if (rc == 0) {
        rc = put_with_retries(put, s3, req->artifact_bucket, key_manifest,
                              manifest_data, manifest_len, "application/json");
    }
    free(bundle_data);
    free(manifest_data);

    if (rc != 0) {
        int rewrite_rc = write_manifest(manifest_path, req, run_id, bundle_bytes,
                                        sha256, 0, "upload failed");
        (void)rewrite_rc;
        out->status = LOGS_STATUS_LOCAL_ONLY;
        snprintf(out->error, sizeof out->error, "upload failed");
        return 0;
    }

    snprintf(out->s3_uri, sizeof out->s3_uri, "s3://%s/logs/%s/%s/%s/%s/",
             req->artifact_bucket, req->project, req->region, req->instance_id,
             run_id);
    out->status = content_complete ? LOGS_STATUS_OK : LOGS_STATUS_PARTIAL;
    if (!content_complete) {
        snprintf(out->error, sizeof out->error, "%s", content_error);
    }
    return 0;
}
