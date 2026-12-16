/*
 * reset_ddns.h — public entry point for `stackctl reset-ddns`.
 *
 * The wave-5 dispatcher only needs the frozen `cli_cmd_reset_ddns` prototype
 * from core/cli/cli.h. The orchestration seam lives in reset_ddns_internal.h.
 */

#ifndef STACKCTL_CLI_RESET_DDNS_RESET_DDNS_H
#define STACKCTL_CLI_RESET_DDNS_RESET_DDNS_H

#include "cli.h"

#ifdef __cplusplus
extern "C" {
#endif

int cli_cmd_reset_ddns(cli_ctx *ctx);

#ifdef __cplusplus
}
#endif

#endif /* STACKCTL_CLI_RESET_DDNS_RESET_DDNS_H */
