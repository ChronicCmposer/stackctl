/*
 * logs_internal.h — orchestration seam for `stackctl logs collect`.
 *
 * `logs_execute` is the whole verb body against an injected runtime; it is what
 * the unit tests drive. `cli_cmd_logs` in logs.c is the thin production wrapper
 * (parse argv, open services, call execute).
 */

#ifndef STACKCTL_CLI_LOGS_INTERNAL_H
#define STACKCTL_CLI_LOGS_INTERNAL_H

#include "core/cli/launch/common/instance.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct logs_options {
    const char *instance_id; /* required --instance-id */
} logs_options;

/* Frozen option table (exposed for argv tests and help rendering). */
extern const cli_option_spec logs_option_specs[];
extern const size_t logs_option_count;

/*
 * Collect one instance's logs. Returns a frozen CLI_EXIT_* code:
 *   0 for a complete bundle (with or without an S3 copy),
 *   1 usage (bad args, missing/untagged instance, invalid request),
 *   2 AWS/transport-class/internal failure,
 *   5 cleanup incomplete (partial bundle or local-only S3 failure),
 *   7 SSH transport failure.
 */
int logs_execute(instance_runtime *rt, const logs_options *opts);

#ifdef __cplusplus
}
#endif

#endif /* STACKCTL_CLI_LOGS_INTERNAL_H */
