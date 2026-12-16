/*
 * logs_test.c — unit tests for core/logs (CONTRACT §4-§8).
 *
 * A fake capture writes canned bytes (or returns ETIMEDOUT/ENOTCONN) and a fake
 * PUT reports success/failure; the real filesystem backs state_dir, so bundle
 * bytes, manifest keys and the S3 URI are asserted end-to-end.
 */

#include "core/logs/logs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "collector_py.h"
#include "yyjson.h"

#define CHECK(cond)                                                           \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__,  \
                    #cond);                                                   \
            return 1;                                                         \
        }                                                                     \
    } while (0)

static const char *g_capture_data;
static size_t g_capture_len;
static int g_capture_rc;
static int g_remote_rc;
static int g_capture_calls;
static int g_last_timeout;

static int fake_capture(char *const argv[], int timeout_sec,
                        const sshc_sentinel_spec *sentinel, int *remote_rc,
                        FILE *stdout_sink) {
    (void)argv;
    (void)sentinel;
    g_capture_calls++;
    g_last_timeout = timeout_sec;
    if (stdout_sink != NULL && g_capture_data != NULL) {
        fwrite(g_capture_data, 1, g_capture_len, stdout_sink);
    }
    *remote_rc = g_remote_rc;
    return g_capture_rc;
}

static int g_put_calls;
static int g_put_fail_all;
static int g_put_fail_manifest;

static int fake_put(libaws_s3_client *client, const char *bucket, const char *key,
                    const void *data, size_t len, const char *ctype,
                    char etag_out[LIBAWS_S3_ETAG_MAX]) {
    (void)client;
    (void)bucket;
    (void)data;
    (void)len;
    (void)ctype;
    (void)etag_out;
    g_put_calls++;
    if (g_put_fail_all) {
        return EIO;
    }
    if (g_put_fail_manifest != 0 && strstr(key, "manifest.json") != NULL) {
        return EIO;
    }
    return 0;
}

static void reset_fakes(void) {
    g_capture_data = NULL;
    g_capture_len = 0;
    g_capture_rc = 0;
    g_remote_rc = 0;
    g_capture_calls = 0;
    g_last_timeout = 0;
    g_put_calls = 0;
    g_put_fail_all = 0;
    g_put_fail_manifest = 0;
}

static void set_capture(const char *data) {
    g_capture_data = data;
    g_capture_len = strlen(data);
}

static int make_state_dir(char *out, size_t cap) {
    char template[] = "/tmp/stackctl-logs-test-XXXXXX";

    if (mkdtemp(template) == NULL) {
        return 1;
    }
    snprintf(out, cap, "%s", template);
    return 0;
}

static void cleanup_state_dir(const char *state_dir, const logs_result *out) {
    char path[LOGS_PATH_MAX];

    if (out != NULL && out->bundle_path[0] != '\0') {
        unlink(out->bundle_path);
    }
    if (out != NULL && out->manifest_path[0] != '\0') {
        unlink(out->manifest_path);
        snprintf(path, sizeof path, "%s.tmp", out->manifest_path);
        unlink(path);
    }
    if (out != NULL && out->local_dir[0] != '\0') {
        char *slash;

        rmdir(out->local_dir);
        snprintf(path, sizeof path, "%s", out->local_dir);
        slash = strrchr(path, '/');
        if (slash != NULL) {
            *slash = '\0';
            rmdir(path); /* <state>/logs/<instance> */
            slash = strrchr(path, '/');
            if (slash != NULL) {
                *slash = '\0';
                rmdir(path); /* <state>/logs */
            }
        }
    }
    rmdir(state_dir);
}

static int read_all(const char *path, char **data_out, size_t *len_out) {
    FILE *file = fopen(path, "rb");
    long size;
    char *data;

    if (file == NULL) {
        return 1;
    }
    fseek(file, 0, SEEK_END);
    size = ftell(file);
    rewind(file);
    data = malloc((size_t)size + 1);
    if (data == NULL) {
        fclose(file);
        return 1;
    }
    if ((size_t)size > 0 && fread(data, 1, (size_t)size, file) != (size_t)size) {
        fclose(file);
        free(data);
        return 1;
    }
    data[size] = '\0';
    fclose(file);
    *data_out = data;
    *len_out = (size_t)size;
    return 0;
}

static void base_request(logs_request *req, const char *state_dir) {
    memset(req, 0, sizeof *req);
    req->project = "proj";
    req->region = "us-east-1";
    req->instance_id = "i-abc123";
    req->public_ip = "203.0.113.10";
    req->spec_json = "{\"version\":1,\"sources\":[]}";
    req->trigger = "terminate";
    req->state_dir = state_dir;
    req->ssh_identity = "/tmp/key";
    req->known_hosts = "/tmp/known_hosts";
    req->ssh_user = "ec2-user";
    req->ssh_port = 22;
    req->strict_yes = 0;
    req->deadline_sec = 5;
}

static int test_redaction(void) {
    struct {
        const char *in;
        const char *expected;
    } cases[] = {
        {"password=hunter2\n", "password=<redacted>\n"},
        {"passphrase=letmein\n", "passphrase=<redacted>\n"},
        {"secret=abc123\n", "secret=<redacted>\n"},
        {"token=deadbeef\n", "token=<redacted>\n"},
        {"Authorization: Bearer abc\n", "Authorization: <redacted>\n"},
        {"?aws_secret_access_key=AKIA&foo=bar\n",
         "?aws_secret_access_key=<redacted>&foo=bar\n"},
        {"?x-amz-signature=cafe&x=1\n", "?x-amz-signature=<redacted>&x=1\n"},
        {"PASSWORD=upper\n", "PASSWORD=<redacted>\n"},
        {"aws_secret_access_key = SECRET\n",
         "aws_secret_access_key = <redacted>\n"},
        {"password = hunter2\n", "password = <redacted>\n"},
        {"token: abc\n", "token: <redacted>\n"},
        {"Authorization: Bearer x\n", "Authorization: <redacted>\n"},
        {"clean line with nothing\n", "clean line with nothing\n"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        char out[256];

        CHECK(logs_redact_line(cases[i].in, out, sizeof out) == 0);
        if (strcmp(out, cases[i].expected) != 0) {
            fprintf(stderr, "redaction case %zu: got %s want %s\n", i, out,
                    cases[i].expected);
            return 1;
        }
    }
    return 0;
}

static int b64_digit(char c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

/* Decode standard base64 into a NUL-terminated heap string. */
static char *b64_decode(const char *in, size_t *len_out) {
    size_t n = strlen(in);
    char *out;
    size_t o = 0;

    if (n % 4 != 0) {
        return NULL;
    }
    out = malloc(n / 4 * 3 + 1);
    if (out == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < n; i += 4) {
        int a = b64_digit(in[i]);
        int b = b64_digit(in[i + 1]);
        int c = in[i + 2] == '=' ? 0 : b64_digit(in[i + 2]);
        int d = in[i + 3] == '=' ? 0 : b64_digit(in[i + 3]);

        if (a < 0 || b < 0 || c < 0 || d < 0 ||
            (in[i + 2] == '=' && in[i + 3] != '=')) {
            free(out);
            return NULL;
        }
        uint32_t triple = ((uint32_t)a << 18) | ((uint32_t)b << 12) |
                          ((uint32_t)c << 6) | (uint32_t)d;

        out[o++] = (char)((triple >> 16) & 0xffu);
        if (in[i + 2] != '=') {
            out[o++] = (char)((triple >> 8) & 0xffu);
        }
        if (in[i + 3] != '=') {
            out[o++] = (char)(triple & 0xffu);
        }
    }
    out[o] = '\0';
    *len_out = o;
    return out;
}

static int test_build_command(void) {
    char *cmd = NULL;
    const char *marker = "STACKCTL_LOG_PY_B64=";
    const char *start;
    const char *end;
    char *py_b64;
    char *decoded;
    size_t py_b64_len;
    size_t decoded_len;

    CHECK(logs_build_remote_command("{\"version\":1,\"sources\":[]}", 1024,
                                    &cmd) == 0);
    CHECK(cmd != NULL);
    CHECK(strstr(cmd, "sudo env STACKCTL_LOG_SPEC_B64=") != NULL);
    CHECK(strstr(cmd, "STACKCTL_LOG_MAX_BYTES=1024") != NULL);
    CHECK(strstr(cmd, "eyJ2ZXJzaW9uIjoxLCJzb3VyY2VzIjpbXX0=") != NULL);
    CHECK(strstr(cmd, "<<") == NULL);
    CHECK(strstr(cmd, "bash -c ") != NULL);

    start = strstr(cmd, marker);
    CHECK(start != NULL);
    start += strlen(marker);
    end = strchr(start, ' ');
    CHECK(end != NULL);
    py_b64_len = (size_t)(end - start);
    py_b64 = malloc(py_b64_len + 1);
    CHECK(py_b64 != NULL);
    memcpy(py_b64, start, py_b64_len);
    py_b64[py_b64_len] = '\0';

    decoded = b64_decode(py_b64, &decoded_len);
    free(py_b64);
    CHECK(decoded != NULL);
    CHECK(decoded_len == strlen(logs_collector_py));
    CHECK(memcmp(decoded, logs_collector_py, decoded_len) == 0);
    free(decoded);
    free(cmd);
    return 0;
}

static int write_executable(const char *path, const char *body) {
    FILE *file = fopen(path, "wb");

    if (file == NULL) {
        return 1;
    }
    if (fputs(body, file) == EOF) {
        fclose(file);
        return 1;
    }
    if (fclose(file) != 0) {
        return 1;
    }
    return chmod(path, 0700) == 0 ? 0 : 1;
}

/*
 * Behavioral proof: parse the generated command with /bin/sh and stub
 * sudo/bash/python3 on PATH. The stubs prove the chain reaches python3 with
 * the bootstrap code and the spec/script environment intact; the script env is
 * decoded and compared byte-for-byte with the embedded collector.
 */
static int test_command_shell_exec(void) {
    char dir_template[] = "/tmp/stackctl_logs_cmd_XXXXXX";
    char *dir = mkdtemp(dir_template);
    char bin[512];
    char sudo_path[576];
    char bash_path[576];
    char python_path[576];
    char out_base[576];
    char argv_path[640];
    char env_path[640];
    char run_path[640];
    char *cmd = NULL;
    char *argv_data = NULL;
    char *env_data = NULL;
    char *py_b64;
    char *py_b64_start;
    char *py_b64_end;
    char *decoded;
    size_t argv_len;
    size_t env_len;
    size_t decoded_len;
    int status;

    CHECK(dir != NULL);
    CHECK(snprintf(bin, sizeof bin, "%s/bin", dir) < (int)sizeof bin);
    CHECK(mkdir(bin, 0700) == 0);
    CHECK(snprintf(sudo_path, sizeof sudo_path, "%s/sudo", bin) <
          (int)sizeof sudo_path);
    CHECK(snprintf(bash_path, sizeof bash_path, "%s/bash", bin) <
          (int)sizeof bash_path);
    CHECK(snprintf(python_path, sizeof python_path, "%s/python3", bin) <
          (int)sizeof python_path);
    CHECK(snprintf(out_base, sizeof out_base, "%s/record", dir) <
          (int)sizeof out_base);
    CHECK(snprintf(argv_path, sizeof argv_path, "%s.argv", out_base) <
          (int)sizeof argv_path);
    CHECK(snprintf(env_path, sizeof env_path, "%s.env", out_base) <
          (int)sizeof env_path);

    CHECK(write_executable(sudo_path, "#!/bin/sh\nexec \"$@\"\n") == 0);
    CHECK(write_executable(bash_path,
                           "#!/bin/sh\nshift\nexec /bin/sh -c \"$1\"\n") == 0);
    CHECK(write_executable(
              python_path,
              "#!/bin/sh\n"
              "printf '%s\\n' \"$@\" > \"$STACKCTL_TEST_OUT.argv\"\n"
              "env > \"$STACKCTL_TEST_OUT.env\"\n"
              "exit 0\n") == 0);

    CHECK(setenv("STACKCTL_TEST_OUT", out_base, 1) == 0);
    CHECK(snprintf(run_path, sizeof run_path, "%s:/usr/bin:/bin", bin) <
          (int)sizeof run_path);
    CHECK(setenv("PATH", run_path, 1) == 0);

    CHECK(logs_build_remote_command("{\"version\":1,\"sources\":[]}", 1024,
                                    &cmd) == 0);
    status = system(cmd);
    free(cmd);
    CHECK(status != -1);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);

    CHECK(read_all(argv_path, &argv_data, &argv_len) == 0);
    CHECK(read_all(env_path, &env_data, &env_len) == 0);
    (void)argv_len;
    (void)env_len;
    CHECK(strncmp(argv_data, "-c\n", 3) == 0);
    CHECK(strstr(argv_data, "STACKCTL_LOG_PY_B64") != NULL);
    CHECK(strstr(env_data,
                 "STACKCTL_LOG_SPEC_B64=eyJ2ZXJzaW9uIjoxLCJzb3VyY2VzIjpbXX0=") !=
          NULL);
    CHECK(strstr(env_data, "STACKCTL_LOG_MAX_BYTES=1024") != NULL);

    py_b64_start = strstr(env_data, "STACKCTL_LOG_PY_B64=");
    CHECK(py_b64_start != NULL);
    py_b64_start += strlen("STACKCTL_LOG_PY_B64=");
    py_b64_end = strchr(py_b64_start, '\n');
    CHECK(py_b64_end != NULL);
    py_b64 = malloc((size_t)(py_b64_end - py_b64_start) + 1);
    CHECK(py_b64 != NULL);
    memcpy(py_b64, py_b64_start, (size_t)(py_b64_end - py_b64_start));
    py_b64[py_b64_end - py_b64_start] = '\0';

    decoded = b64_decode(py_b64, &decoded_len);
    free(py_b64);
    CHECK(decoded != NULL);
    CHECK(decoded_len == strlen(logs_collector_py));
    CHECK(memcmp(decoded, logs_collector_py, decoded_len) == 0);
    free(decoded);
    free(argv_data);
    free(env_data);

    unlink(argv_path);
    unlink(env_path);
    unlink(sudo_path);
    unlink(bash_path);
    unlink(python_path);
    rmdir(bin);
    rmdir(dir);
    return 0;
}

static int test_run_id(void) {
    char run_id[LOGS_RUN_ID_MAX];

    CHECK(logs_run_id_now(run_id) == 0);
    CHECK(strlen(run_id) == 16);
    CHECK(run_id[8] == 'T');
    CHECK(run_id[15] == 'Z');
    for (int i = 0; i < 16; i++) {
        if (i == 8 || i == 15) {
            continue;
        }
        CHECK(run_id[i] >= '0' && run_id[i] <= '9');
    }
    return 0;
}

static int test_embedded_collector(void) {
    CHECK(strstr(logs_collector_py, "STACKCTL_LOG_SPEC_B64") != NULL);
    CHECK(strstr(logs_collector_py, "def main") != NULL);
    return 0;
}

static int manifest_expect(const char *path, const char *run_id,
                           const char *status, const char *error) {
    char *data = NULL;
    size_t len = 0;
    yyjson_doc *doc;
    yyjson_val *root;
    yyjson_val *value;

    CHECK(read_all(path, &data, &len) == 0);
    doc = yyjson_read(data, len, 0);
    free(data);
    CHECK(doc != NULL);
    root = yyjson_doc_get_root(doc);
    CHECK(yyjson_is_obj(root));
    value = yyjson_obj_get(root, "run_id");
    CHECK(yyjson_is_str(value) && strcmp(yyjson_get_str(value), run_id) == 0);
    value = yyjson_obj_get(root, "project");
    CHECK(yyjson_is_str(value) && strcmp(yyjson_get_str(value), "proj") == 0);
    value = yyjson_obj_get(root, "region");
    CHECK(yyjson_is_str(value) && strcmp(yyjson_get_str(value), "us-east-1") == 0);
    value = yyjson_obj_get(root, "instance_id");
    CHECK(yyjson_is_str(value) && strcmp(yyjson_get_str(value), "i-abc123") == 0);
    value = yyjson_obj_get(root, "client");
    CHECK(yyjson_is_str(value) && strcmp(yyjson_get_str(value), "proj") == 0);
    value = yyjson_obj_get(root, "trigger");
    CHECK(yyjson_is_str(value) && strcmp(yyjson_get_str(value), "terminate") == 0);
    value = yyjson_obj_get(root, "created_at");
    CHECK(yyjson_is_str(value) && strlen(yyjson_get_str(value)) == 20);
    value = yyjson_obj_get(root, "bytes");
    CHECK(yyjson_is_uint(value));
    value = yyjson_obj_get(root, "sha256");
    CHECK(yyjson_is_str(value) && strlen(yyjson_get_str(value)) == 64);
    value = yyjson_obj_get(root, "status");
    CHECK(yyjson_is_str(value) && strcmp(yyjson_get_str(value), status) == 0);
    value = yyjson_obj_get(root, "error");
    CHECK(yyjson_is_str(value) && strcmp(yyjson_get_str(value), error) == 0);
    yyjson_doc_free(doc);
    return 0;
}

static int test_success_upload(void) {
    char state_dir[LOGS_PATH_MAX];
    logs_request req;
    logs_result out;
    char *bundle = NULL;
    size_t len = 0;
    char expected_sha[LOGS_SHA256_HEX];

    reset_fakes();
    CHECK(make_state_dir(state_dir, sizeof state_dir) == 0);
    base_request(&req, state_dir);
    req.artifact_bucket = "my-bucket";
    set_capture("=== /var/log/syslog (missing) ===\n"
                "2026-01-01 clean line\n"
                "password=hunter2\n"
                "aws_secret_access_key=AKIA&x=1\n");

    CHECK(logs_collect(&req, fake_capture, (libaws_s3_client *)0x1, fake_put, &out) == 0);
    CHECK(out.status == LOGS_STATUS_OK);
    CHECK(strncmp(out.s3_uri, "s3://my-bucket/logs/proj/us-east-1/i-abc123/", 44) == 0);
    CHECK(out.bytes > 0);
    CHECK(read_all(out.bundle_path, &bundle, &len) == 0);
    CHECK(len == out.bytes);
    CHECK(strstr(bundle, "=== /var/log/syslog (missing) ===") != NULL);
    CHECK(strstr(bundle, "password=<redacted>") != NULL);
    CHECK(strstr(bundle, "hunter2") == NULL);
    CHECK(strstr(bundle, "AKIA") == NULL);
    CHECK(libaws_s3_sha256_hex(bundle, len, expected_sha) == 0);
    CHECK(strcmp(expected_sha, out.sha256) == 0);
    free(bundle);
    CHECK(g_put_calls == 2);
    CHECK(manifest_expect(out.manifest_path, out.run_id, "complete", "") == 0);
    cleanup_state_dir(state_dir, &out);
    return 0;
}

static int test_local_only(void) {
    char state_dir[LOGS_PATH_MAX];
    logs_request req;
    logs_result out;

    reset_fakes();
    CHECK(make_state_dir(state_dir, sizeof state_dir) == 0);
    base_request(&req, state_dir);
    req.artifact_bucket = NULL;
    set_capture("local line\n");

    CHECK(logs_collect(&req, fake_capture, NULL, fake_put, &out) == 0);
    CHECK(out.status == LOGS_STATUS_OK);
    CHECK(out.s3_uri[0] == '\0');
    CHECK(g_put_calls == 0);
    CHECK(manifest_expect(out.manifest_path, out.run_id, "complete", "") == 0);
    cleanup_state_dir(state_dir, &out);
    return 0;
}

static int test_cap_truncation(void) {
    char state_dir[LOGS_PATH_MAX];
    logs_request req;
    logs_result out;
    char *bundle = NULL;
    size_t len = 0;

    reset_fakes();
    CHECK(make_state_dir(state_dir, sizeof state_dir) == 0);
    base_request(&req, state_dir);
    req.max_bytes = 20;
    set_capture("aaaaaaaaaa\nbbbbbbbbbb\ncccccccccc\n");

    CHECK(logs_collect(&req, fake_capture, NULL, fake_put, &out) == 0);
    CHECK(out.status == LOGS_STATUS_PARTIAL);
    CHECK(read_all(out.bundle_path, &bundle, &len) == 0);
    CHECK(strstr(bundle, "=== truncated at 20 bytes ===") != NULL);
    CHECK(strstr(bundle, "aaaaaaaaaa") != NULL);
    CHECK(strstr(bundle, "cccccccccc") == NULL);
    free(bundle);
    CHECK(manifest_expect(out.manifest_path, out.run_id, "partial",
                          "truncated at 20 bytes") == 0);
    cleanup_state_dir(state_dir, &out);
    return 0;
}

static int test_timeout_keeps_bytes(void) {
    char state_dir[LOGS_PATH_MAX];
    logs_request req;
    logs_result out;
    char *bundle = NULL;
    size_t len = 0;

    reset_fakes();
    CHECK(make_state_dir(state_dir, sizeof state_dir) == 0);
    base_request(&req, state_dir);
    g_capture_rc = ETIMEDOUT;
    set_capture("timeout-bytes-kept\n");

    CHECK(logs_collect(&req, fake_capture, NULL, fake_put, &out) == 0);
    CHECK(out.status == LOGS_STATUS_PARTIAL);
    CHECK(g_capture_calls == 1);
    CHECK(read_all(out.bundle_path, &bundle, &len) == 0);
    CHECK(strstr(bundle, "timeout-bytes-kept") != NULL);
    free(bundle);
    cleanup_state_dir(state_dir, &out);
    return 0;
}

static int test_ssh_failure_no_bundle(void) {
    char state_dir[LOGS_PATH_MAX];
    logs_request req;
    logs_result out;
    struct stat sb;

    reset_fakes();
    CHECK(make_state_dir(state_dir, sizeof state_dir) == 0);
    base_request(&req, state_dir);
    g_capture_rc = ENOTCONN;
    set_capture("should-not-persist\n");

    CHECK(logs_collect(&req, fake_capture, NULL, fake_put, &out) == 0);
    CHECK(out.status == LOGS_STATUS_SSH_FAILED);
    CHECK(out.bundle_path[0] != '\0');
    CHECK(stat(out.bundle_path, &sb) != 0);
    CHECK(g_put_calls == 0);
    cleanup_state_dir(state_dir, &out);
    return 0;
}

static int test_put_failure_local_only(void) {
    char state_dir[LOGS_PATH_MAX];
    logs_request req;
    logs_result out;
    struct stat sb;

    reset_fakes();
    CHECK(make_state_dir(state_dir, sizeof state_dir) == 0);
    base_request(&req, state_dir);
    req.artifact_bucket = "my-bucket";
    g_put_fail_all = 1;
    set_capture("kept locally\n");

    CHECK(logs_collect(&req, fake_capture, (libaws_s3_client *)0x1, fake_put, &out) == 0);
    CHECK(out.status == LOGS_STATUS_LOCAL_ONLY);
    CHECK(out.s3_uri[0] == '\0');
    CHECK(stat(out.bundle_path, &sb) == 0);
    CHECK(g_put_calls == 1 + LOGS_UPLOAD_RETRIES);
    CHECK(manifest_expect(out.manifest_path, out.run_id, "partial",
                          "upload failed") == 0);
    cleanup_state_dir(state_dir, &out);
    return 0;
}

static int test_manifest_upload_failure(void) {
    char state_dir[LOGS_PATH_MAX];
    logs_request req;
    logs_result out;

    reset_fakes();
    CHECK(make_state_dir(state_dir, sizeof state_dir) == 0);
    base_request(&req, state_dir);
    req.artifact_bucket = "my-bucket";
    g_put_fail_manifest = 1;
    set_capture("bundle uploads fine\n");

    CHECK(logs_collect(&req, fake_capture, (libaws_s3_client *)0x1, fake_put, &out) == 0);
    CHECK(out.status == LOGS_STATUS_LOCAL_ONLY);
    CHECK(manifest_expect(out.manifest_path, out.run_id, "partial",
                          "upload failed") == 0);
    cleanup_state_dir(state_dir, &out);
    return 0;
}

static int test_remote_rc_partial(void) {
    char state_dir[LOGS_PATH_MAX];
    logs_request req;
    logs_result out;
    struct stat sb;

    reset_fakes();
    CHECK(make_state_dir(state_dir, sizeof state_dir) == 0);
    base_request(&req, state_dir);
    g_remote_rc = 2;
    set_capture("collector error bytes\n");

    CHECK(logs_collect(&req, fake_capture, NULL, fake_put, &out) == 0);
    CHECK(out.status == LOGS_STATUS_PARTIAL);
    CHECK(stat(out.bundle_path, &sb) == 0);
    cleanup_state_dir(state_dir, &out);
    return 0;
}

static int test_invalid_request(void) {
    logs_request req;
    logs_result out;

    reset_fakes();
    base_request(&req, "/tmp");
    req.project = NULL;
    CHECK(logs_collect(&req, fake_capture, NULL, fake_put, &out) == EINVAL);
    CHECK(out.status == LOGS_STATUS_INVALID);
    return 0;
}

int main(void) {
    struct {
        const char *name;
        int (*fn)(void);
    } tests[] = {
        {"redaction", test_redaction},
        {"build_command", test_build_command},
        {"command_shell_exec", test_command_shell_exec},
        {"run_id", test_run_id},
        {"embedded_collector", test_embedded_collector},
        {"success_upload", test_success_upload},
        {"local_only", test_local_only},
        {"cap_truncation", test_cap_truncation},
        {"timeout_keeps_bytes", test_timeout_keeps_bytes},
        {"ssh_failure_no_bundle", test_ssh_failure_no_bundle},
        {"put_failure_local_only", test_put_failure_local_only},
        {"manifest_upload_failure", test_manifest_upload_failure},
        {"remote_rc_partial", test_remote_rc_partial},
        {"invalid_request", test_invalid_request},
    };

    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        if (tests[i].fn() != 0) {
            fprintf(stderr, "FAIL: %s\n", tests[i].name);
            return 1;
        }
        printf("ok: %s\n", tests[i].name);
    }
    printf("logs_test: all tests passed\n");
    return 0;
}
