/*
 * stackctl_aws.h — stackctl-owned credential setup over libaws.
 *
 * stackctl's policy is profile-only: credentials come exclusively from the
 * named section of $HOME/.aws/credentials. libaws never reads ambient AWS_*
 * environment variables or HOME, so the consumer supplies both the credential
 * provider (libaws_credential_provider_profile) and the path. The only
 * environment override honored here is STACKCTL_ENDPOINT_URL for tests.
 */

#ifndef STACKCTL_CLI_COMMON_STACKCTL_AWS_H
#define STACKCTL_CLI_COMMON_STACKCTL_AWS_H

#include "libaws/aws.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Create a libaws context for `profile_name` using stackctl's profile-only
 * policy. The credential profile is read/validated eagerly so a missing HOME,
 * credentials file or incomplete profile fails at init (ENOENT/EFBIG/...)
 * exactly as stackctl's old aws_init did; later credential fetches still go
 * through the injected libaws_credential_provider_profile provider.
 *
 * Returns 0, EINVAL, ENOENT, EFBIG, ENAMETOOLONG, ENOMEM or a read error.
 */
int stackctl_aws_init(libaws_ctx **out, const char *profile_name);

#ifdef __cplusplus
}
#endif

#endif /* STACKCTL_CLI_COMMON_STACKCTL_AWS_H */
