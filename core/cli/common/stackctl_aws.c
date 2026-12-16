/*
 * stackctl_aws.c — profile-only credential setup for libaws.
 *
 * Reads only [<profile>] from $HOME/.aws/credentials through
 * libaws_credential_provider_profile and injects that provider into
 * libaws_ctx_create. No ambient AWS_* variable is consulted (libaws has no
 * environment credential policy), and no profile-selection env override is
 * honored.
 */

#include "stackctl_aws.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "libaws/aws.h"
#include "libaws/credentials.h"

int stackctl_aws_init(libaws_ctx **out, const char *profile_name) {
    const char *home;
    const char *endpoint;
    char path[4096];
    int written;
    libaws_credential_provider provider = {0};
    libaws_credential probe = {0};
    char provider_error[LIBAWS_CREDENTIAL_ERROR_MAX] = {0};
    libaws_ctx_config config = {0};
    int rc;

    if (out == NULL || profile_name == NULL || profile_name[0] == '\0') {
        return EINVAL;
    }
    *out = NULL;

    home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        return ENOENT;
    }
    written = snprintf(path, sizeof path, "%s/.aws/credentials", home);
    if (written < 0 || (size_t)written >= sizeof path) {
        return ENAMETOOLONG;
    }

    rc = libaws_credential_provider_profile(&provider, path, profile_name);
    if (rc != 0) {
        return rc;
    }

    /* Preserve stackctl's eager init failure for a missing file/profile while
     * keeping the lazy provider for the context's credential cache. */
    rc = provider.get_credentials(NULL, provider.state, &probe, provider_error,
                                  sizeof provider_error);
    libaws_credential_free(&probe);
    if (rc != 0) {
        if (provider.destroy != NULL) {
            provider.destroy(provider.state);
        }
        return rc;
    }

    endpoint = getenv("STACKCTL_ENDPOINT_URL");
    config.provider = provider;
    if (endpoint != NULL && endpoint[0] != '\0') {
        config.endpoint_override = endpoint;
    }
    rc = libaws_ctx_create(out, &config);
    if (rc != 0) {
        if (provider.destroy != NULL) {
            provider.destroy(provider.state);
        }
        return rc;
    }
    return 0;
}
