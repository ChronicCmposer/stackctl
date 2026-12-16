/*
 * reset_ddns_internal.h — orchestration seam for `stackctl reset-ddns`.
 */

#ifndef STACKCTL_CLI_RESET_DDNS_INTERNAL_H
#define STACKCTL_CLI_RESET_DDNS_INTERNAL_H

#include "core/cli/launch/common/instance.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct reset_ddns_options {
    const char *ip; /* --ip target, or NULL for the park address 0.0.0.0 */
} reset_ddns_options;

/* Frozen option table (exposed for argv/help tests). */
extern const cli_option_spec reset_ddns_option_specs[];
extern const size_t reset_ddns_option_count;

/*
 * Run reset-ddns. Returns a frozen CLI_EXIT_* code:
 *   0 success (record updated to the target IP and verified),
 *   1 usage or DDNS not configured,
 *   2 SSM/credential/AWS failure,
 *   5 Namecheap update or authoritative verification failure.
 */
int reset_ddns_execute(instance_runtime *rt,
                       const reset_ddns_options *opts);

#ifdef __cplusplus
}
#endif

#endif /* STACKCTL_CLI_RESET_DDNS_INTERNAL_H */
