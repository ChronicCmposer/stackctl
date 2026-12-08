/*
 * logs_internal.h — private helpers for core/logs. NOT part of the frozen
 * public surface in logs.h (which mirrors CONTRACT §4 exactly).
 */

#ifndef STACKCTL_CORE_LOGS_LOGS_INTERNAL_H
#define STACKCTL_CORE_LOGS_LOGS_INTERNAL_H

#include <stddef.h>

#include "logs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Standard base64 (with '=' padding). Empty input yields an empty string. */
int logs_base64_encode(const unsigned char *data, size_t len, char **out);

/* UTC timestamp using strftime(3) `fmt`; returns 0 or EINVAL/ERANGE. */
int logs_utc_format(const char *fmt, char *out, size_t out_size);

/* Create `path` and every missing parent, each with mode 0700. */
int logs_mkdir_p(const char *path);

#ifdef __cplusplus
}
#endif

#endif /* STACKCTL_CORE_LOGS_LOGS_INTERNAL_H */
