/*
 * stackctl_aws_test.c — explicit credential-policy tests for stackctl_aws_init.
 *
 * Proves profile-only credential resolution from $HOME/.aws/credentials,
 * eager failure for missing HOME/file/profile, and that ambient AWS_* variables
 * can neither supply nor override credentials. STACKCTL_ENDPOINT_URL is the
 * only environment override honored.
 */

#include "stackctl_aws.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "libaws/aws.h"
#include "libaws/credentials.h"
#include "libaws/internal/aws_internal.h"

static int failures;

#define CHECK(cond, label)                                                     \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, label);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static void write_file(const char *path, const char *text) {
    FILE *file = fopen(path, "w");

    if (file == NULL) {
        perror(path);
        exit(1);
    }
    if (fputs(text, file) == EOF) {
        perror(path);
        exit(1);
    }
    fclose(file);
}

static void make_home(char *out, size_t out_size, const char *credentials) {
    char template[] = "/tmp/stackctl-cred-XXXXXX";
    char *root = mkdtemp(template);
    char aws_dir[4096];
    char path[4096];

    if (root == NULL) {
        perror("mkdtemp");
        exit(1);
    }
    snprintf(out, out_size, "%s", root);
    snprintf(aws_dir, sizeof aws_dir, "%s/.aws", root);
    if (mkdir(aws_dir, 0700) != 0) {
        perror(aws_dir);
        exit(1);
    }
    if (credentials != NULL) {
        snprintf(path, sizeof path, "%s/credentials", aws_dir);
        write_file(path, credentials);
    }
}

static void set_ambient_env(void) {
    (void)setenv("AWS_ACCESS_KEY_ID", "AKIDENVAMBIENT", 1);
    (void)setenv("AWS_SECRET_ACCESS_KEY", "SECRETENVAMBIENT", 1);
    (void)setenv("AWS_SESSION_TOKEN", "TOKENENVAMBIENT", 1);
    (void)setenv("AWS_PROFILE", "env-profile", 1);
    (void)setenv("AWS_DEFAULT_PROFILE", "env-profile", 1);
    (void)setenv("AWS_SHARED_CREDENTIALS_FILE", "/nonexistent/env-creds", 1);
}

static const char CREDENTIALS[] =
    "[demo]\n"
    "aws_access_key_id = AKIDFILEDEMO\n"
    "aws_secret_access_key = SECRETFILEDEMO\n"
    "aws_session_token = TOKENFILEDEMO\n"
    "\n"
    "[env-profile]\n"
    "aws_access_key_id = AKIDENVPROFILE\n"
    "aws_secret_access_key = SECRETENVPROFILE\n";

static void test_valid_file_profile_ignores_env(void) {
    char home[4096];
    libaws_ctx *ctx = NULL;
    int rc;

    make_home(home, sizeof home, CREDENTIALS);
    CHECK(setenv("HOME", home, 1) == 0, "HOME set");
    set_ambient_env();

    rc = stackctl_aws_init(&ctx, "demo");
    CHECK(rc == 0 && ctx != NULL, "valid named profile initialises");
    if (ctx != NULL) {
        CHECK(libaws_ctx_ensure_credentials(ctx) == 0,
              "credentials resolve from the profile provider");
        CHECK(ctx->cached_credential.access_key != NULL &&
                  strcmp(ctx->cached_credential.access_key,
                         "AKIDFILEDEMO") == 0,
              "access key comes from the named profile section");
        CHECK(ctx->cached_credential.secret_key != NULL &&
                  strcmp(ctx->cached_credential.secret_key,
                         "SECRETFILEDEMO") == 0,
              "secret key comes from the named profile section");
        CHECK(ctx->cached_credential.session_token != NULL &&
                  strcmp(ctx->cached_credential.session_token,
                         "TOKENFILEDEMO") == 0,
              "session token comes from the named profile section");
        CHECK(ctx->cached_credential.access_key != NULL &&
                  strstr(ctx->cached_credential.access_key, "ENV") == NULL,
              "ambient access key is ignored");
        libaws_ctx_destroy(ctx);
    }
}

static void test_missing_home_fails(void) {
    libaws_ctx *ctx = NULL;

    (void)unsetenv("HOME");
    CHECK(stackctl_aws_init(&ctx, "demo") == ENOENT,
          "missing HOME fails with ENOENT");
    CHECK(ctx == NULL, "failed init leaves out NULL");

    (void)setenv("HOME", "", 1);
    CHECK(stackctl_aws_init(&ctx, "demo") == ENOENT,
          "empty HOME fails with ENOENT");
    CHECK(ctx == NULL, "empty HOME leaves out NULL");
}

static void test_missing_credentials_file_fails(void) {
    char home[4096];
    libaws_ctx *ctx = NULL;

    make_home(home, sizeof home, NULL);
    CHECK(setenv("HOME", home, 1) == 0, "HOME set");
    set_ambient_env();
    CHECK(stackctl_aws_init(&ctx, "demo") == ENOENT,
          "missing credentials file fails with ENOENT");
    CHECK(ctx == NULL, "missing file leaves out NULL");
}

static void test_missing_and_incomplete_profile_fail(void) {
    char home[4096];
    libaws_ctx *ctx = NULL;
    static const char incomplete[] =
        "[demo]\n"
        "aws_access_key_id = AKIDONLY\n"
        "\n"
        "[other]\n"
        "aws_access_key_id = AKIDOTHER\n"
        "aws_secret_access_key = SECRETOTHER\n";

    make_home(home, sizeof home, incomplete);
    CHECK(setenv("HOME", home, 1) == 0, "HOME set");
    set_ambient_env();

    CHECK(stackctl_aws_init(&ctx, "absent-profile") == ENOENT,
          "missing profile fails with ENOENT");
    CHECK(ctx == NULL, "missing profile leaves out NULL");
    CHECK(stackctl_aws_init(&ctx, "demo") == ENOENT,
          "incomplete profile fails with ENOENT");
    CHECK(ctx == NULL, "incomplete profile leaves out NULL");
    CHECK(stackctl_aws_init(&ctx, "") == EINVAL,
          "empty profile name is EINVAL");
    CHECK(stackctl_aws_init(NULL, "demo") == EINVAL,
          "NULL out is EINVAL");
}

static void test_endpoint_override_env(void) {
    char home[4096];
    libaws_ctx *ctx = NULL;
    int rc;

    make_home(home, sizeof home, CREDENTIALS);
    CHECK(setenv("HOME", home, 1) == 0, "HOME set");
    (void)setenv("STACKCTL_ENDPOINT_URL", "http://127.0.0.1:9000/", 1);

    rc = stackctl_aws_init(&ctx, "demo");
    CHECK(rc == 0 && ctx != NULL, "init succeeds with endpoint override");
    if (ctx != NULL) {
        CHECK(ctx->endpoint != NULL &&
                  strcmp(ctx->endpoint, "http://127.0.0.1:9000") == 0,
              "STACKCTL_ENDPOINT_URL configures the endpoint override");
        libaws_ctx_destroy(ctx);
    }
    (void)unsetenv("STACKCTL_ENDPOINT_URL");
}

int main(void) {
    test_valid_file_profile_ignores_env();
    test_missing_home_fails();
    test_missing_credentials_file_fails();
    test_missing_and_incomplete_profile_fail();
    test_endpoint_override_env();

    if (failures != 0) {
        fprintf(stderr, "stackctl_aws_test: %d check(s) failed\n", failures);
        return 1;
    }
    printf("stackctl_aws_test: all checks passed\n");
    return 0;
}
