/*
 * logs.h — local-first log collection over an agentless SSH pull (CONTRACT §4).
 *
 * The collector pulls a framed text stream from an on-box Python script,
 * redacts it line-by-line, writes `bundle.log` + `manifest.json` under the
 * project state directory, then (optionally) uploads both to the artifact
 * bucket. Local artifacts are always written before any upload; S3 is the
 * secondary copy.
 *
 * Error model: `logs_collect` returns 0 for a completed attempt at every
 * outcome except INVALID/NOMEM/internal errors (non-zero errno-style); the
 * authoritative result is `out->status`. All other functions return 0 or a
 * non-zero errno-style code.
 */

#ifndef STACKCTL_CORE_LOGS_LOGS_H
#define STACKCTL_CORE_LOGS_LOGS_H

#include <stddef.h>
#include <stdio.h>

#include "libaws/s3.h"
#include "core/ssh/ssh.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LOGS_RUN_ID_MAX 32
#define LOGS_PATH_MAX 4096
#define LOGS_SHA256_HEX 65
#define LOGS_ERROR_MAX 512
#define LOGS_S3_URI_MAX 1024
#define LOGS_DEFAULT_DEADLINE_SEC 120
#define LOGS_LAUNCH_DEADLINE_SEC 30
#define LOGS_MAX_BUNDLE_BYTES (512u * 1024u * 1024u)
#define LOGS_UPLOAD_RETRIES 2

typedef enum logs_status {
    LOGS_STATUS_OK = 0,
    LOGS_STATUS_PARTIAL = 1,
    LOGS_STATUS_LOCAL_ONLY = 2,
    LOGS_STATUS_SSH_FAILED = 3,
    LOGS_STATUS_INVALID = 4,
    LOGS_STATUS_NOMEM = 5
} logs_status;

typedef struct logs_request {
    const char *project;
    const char *region;
    const char *instance_id;
    const char *public_ip;
    const char *spec_json;        /* NULL/empty => collector default spec */
    const char *trigger;          /* "terminate" | "collect" | "launch-fail" */
    const char *artifact_bucket;  /* NULL/empty => local-only, no upload */
    const char *state_dir;        /* .../<project>.<region>; logs/<id>/<run>/ created under it */
    const char *ssh_identity;
    const char *known_hosts;
    const char *ssh_user;
    int ssh_port;
    int strict_yes;
    int deadline_sec;             /* <=0 => LOGS_DEFAULT_DEADLINE_SEC */
    size_t max_bytes;             /* 0 => LOGS_MAX_BUNDLE_BYTES */
} logs_request;

typedef struct logs_result {
    logs_status status;
    char run_id[LOGS_RUN_ID_MAX];
    char local_dir[LOGS_PATH_MAX];
    char bundle_path[LOGS_PATH_MAX];
    char manifest_path[LOGS_PATH_MAX];
    char s3_uri[LOGS_S3_URI_MAX];
    size_t bytes;
    char sha256[LOGS_SHA256_HEX];
    char error[LOGS_ERROR_MAX];
} logs_result;

typedef int (*logs_ssh_capture_fn)(char *const argv[], int timeout_sec,
                                   const sshc_sentinel_spec *sentinel,
                                   int *remote_rc, FILE *stdout_sink);
typedef int (*logs_put_fn)(libaws_s3_client *, const char *bucket, const char *key,
                           const void *data, size_t len, const char *ctype,
                           char etag_out[LIBAWS_S3_ETAG_MAX]);

/*
 * Collect one instance's logs. See CONTRACT §4.1 for the exact sequence.
 * `capture == NULL` uses sshc_exec_capture; `put == NULL` uses libaws_s3_put_object.
 */
int logs_collect(const logs_request *req, logs_ssh_capture_fn capture,
                 libaws_s3_client *s3, logs_put_fn put, logs_result *out);

/* Fill `out` with the UTC run id `%Y%m%dT%H%M%SZ`. Returns 0. */
int logs_run_id_now(char out[LOGS_RUN_ID_MAX]);

/* Redact one line (CONTRACT §7). Returns 0, or a non-zero errno-style code. */
int logs_redact_line(const char *in, char *out, size_t out_size);

/* Build the shell-neutral remote command; heap-owned result in `*cmd_out`. */
int logs_build_remote_command(const char *spec_json, size_t max_bytes,
                              char **cmd_out);

/* Human-readable status name ("OK", "PARTIAL", ...). Never NULL. */
const char *logs_status_name(logs_status status);

#ifdef __cplusplus
}
#endif

#endif /* STACKCTL_CORE_LOGS_LOGS_H */
