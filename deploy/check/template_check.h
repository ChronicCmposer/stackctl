/*
 * template_check — dependency-free structural validator for the canonical
 * stackctl CloudFormation templates (spec §6.1/§6.2/§6.3).
 *
 * Modes:
 *   TC_MODE_OPERATOR       account-global instance operator stack
 *   TC_MODE_INFRA          regional instance infra stack
 *   TC_MODE_SITE_OPERATOR  account-global static-site operator stack
 *   TC_MODE_SITE_INFRA     regional static-site infra stack
 *
 * The same implementation is used by the colocated cc_test and is intended to
 * be reused as the fail-closed runtime gate for TEMPLATE_OVERRIDE files.
 *
 * Return values:
 *   0  template satisfies the contracted structure
 *   1  one or more structural violations (diagnostics on stderr)
 *   2  IO or YAML-subset parse error or unknown mode (diagnostics on stderr)
 */

#ifndef STACKCTL_DEPLOY_CHECK_TEMPLATE_CHECK_H_
#define STACKCTL_DEPLOY_CHECK_TEMPLATE_CHECK_H_

#include <stddef.h>

typedef enum {
    TC_MODE_OPERATOR = 0,
    TC_MODE_INFRA = 1,
    TC_MODE_SITE_OPERATOR = 2,
    TC_MODE_SITE_INFRA = 3
} tc_mode;

int tc_check_string(const char *text, size_t length, tc_mode mode);
/* Same as tc_check_string but labels diagnostics with the source path. */
int tc_check_buffer(const char *path, const char *text, size_t length,
                    tc_mode mode);
int tc_check_file(const char *path, tc_mode mode);

#endif /* STACKCTL_DEPLOY_CHECK_TEMPLATE_CHECK_H_ */
