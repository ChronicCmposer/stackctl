/*
 * logs_test.c — end-to-end log collection across module boundaries.
 *
 * Composes the real terminate verb body with the real core/logs collector over
 * one hermetic fake world: EC2/CFN/STS are fakes, the SSH capture and the S3
 * PUT are fakes, and the local bundle/manifest are written to a real temp state
 * store. No network, no AWS, no ssh.
 *
 * Covered seams:
 *   - terminate invokes log collection for every swept id BEFORE
 *     TerminateInstances; a collection failure still terminates and degrades an
 *     otherwise-OK exit to CLI_EXIT_CLEANUP (5); a clean collection keeps exit 0
 *     and, under --json, prints no human `logs:` line.
 *   - terminate -> real logs_collect writes <state_dir>/logs/<id>/<run>/ before
 *     any upload, redacts the bundle, and uploads to the
 *     logs/<project>/<region>/<id>/<run>/bundle.log key.
 *   - logs_collect (fake capture + fake PUT) on a PUT failure keeps the local
 *     bundle and reports LOCAL_ONLY.
 *
 * Unit-level redaction/cap/deadline/manifest behaviour lives in
 * //core/logs:collect_test; this file asserts only the cross-module seam.
 */

#include "core/cli/launch/common/instance.h"
#include "core/cli/terminate/terminate_internal.h"
#include "libaws/crypto.h"
#include "core/logs/logs.h"
#include "core/state/state.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "yyjson.h"

static int failures;

#define CHECK(cond, label)                                                     \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, label);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* ------------------------------------------------------------------------- */
/* Ordered call log                                                          */
/* ------------------------------------------------------------------------- */

static char g_calls[64][24];
static size_t g_call_count;

static void reset_calls(void) {
    memset(g_calls, 0, sizeof g_calls);
    g_call_count = 0;
}

static void log_call(const char *name) {
    if (g_call_count < 64) {
        snprintf(g_calls[g_call_count], sizeof g_calls[0], "%s", name);
        g_call_count++;
    }
}

static int call_index(const char *name) {
    for (size_t i = 0; i < g_call_count; i++) {
        if (strcmp(g_calls[i], name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* ------------------------------------------------------------------------- */
/* Fake AWS world                                                            */
/* ------------------------------------------------------------------------- */

typedef struct world {
    libaws_ec2_instance instances[8];
    size_t instance_count;
    int terminate_calls;
    int terminated_count;
    char terminated[8][24];
} world;

static world W;

static void world_reset(void) {
    memset(&W, 0, sizeof W);
}

static libaws_ec2_instance *world_add(const char *id, const char *state,
                               const char *ip) {
    libaws_ec2_instance *item = &W.instances[W.instance_count++];

    memset(item, 0, sizeof *item);
    snprintf(item->instance_id, sizeof item->instance_id, "%s", id);
    snprintf(item->state, sizeof item->state, "%s", state);
    snprintf(item->public_ip, sizeof item->public_ip, "%s", ip);
    snprintf(item->tags[0].key, sizeof item->tags[0].key, "%s", "Project");
    snprintf(item->tags[0].value, sizeof item->tags[0].value, "%s", "demo");
    item->tag_count = 1;
    return item;
}

static libaws_ec2_instance *world_find(const char *id) {
    for (size_t i = 0; i < W.instance_count; i++) {
        if (strcmp(W.instances[i].instance_id, id) == 0) {
            return &W.instances[i];
        }
    }
    return NULL;
}

static int fake_describe_instances(libaws_ec2_client *client, const libaws_ec2_filter *filters,
                                   size_t filter_count, libaws_ec2_instance_list *out) {
    (void)client;
    (void)filters;
    (void)filter_count;
    memset(out, 0, sizeof *out);
    if (W.instance_count == 0) {
        return 0;
    }
    out->items = calloc(W.instance_count, sizeof(libaws_ec2_instance));
    if (out->items == NULL) {
        return ENOMEM;
    }
    memcpy(out->items, W.instances, W.instance_count * sizeof(libaws_ec2_instance));
    out->count = W.instance_count;
    return 0;
}

static int fake_terminate(libaws_ec2_client *client, const char *const *ids,
                          size_t id_count, int dry_run, libaws_ec2_terminate_result *out) {
    (void)client;
    (void)dry_run;
    log_call("terminate_instances");
    W.terminate_calls++;
    memset(out, 0, sizeof *out);
    out->items = calloc(id_count, sizeof(libaws_ec2_terminate_entry));
    if (out->items == NULL) {
        return ENOMEM;
    }
    out->count = id_count;
    W.terminated_count = (int)id_count;
    for (size_t i = 0; i < id_count; i++) {
        snprintf(out->items[i].instance_id, sizeof out->items[i].instance_id,
                 "%s", ids[i]);
        snprintf(W.terminated[i], sizeof W.terminated[i], "%s", ids[i]);
        libaws_ec2_instance *item = world_find(ids[i]);
        if (item != NULL) {
            snprintf(item->state, sizeof item->state, "%s", "shutting-down");
        }
    }
    return 0;
}

static int fake_wait_terminated(libaws_ec2_client *client, const char *const *ids,
                                size_t id_count, int attempts, int interval,
                                int *timed_out) {
    (void)client;
    (void)ids;
    (void)attempts;
    (void)interval;
    *timed_out = 0;
    for (size_t i = 0; i < id_count; i++) {
        libaws_ec2_instance *item = world_find(ids[i]);
        if (item != NULL) {
            snprintf(item->state, sizeof item->state, "%s", "terminated");
        }
    }
    W.instance_count = 0;
    return 0;
}

static int fake_describe_stacks(libaws_cfn_client *client, const char *region,
                                const char *name, libaws_cfn_stack_list *out) {
    (void)client;
    (void)region;
    (void)name;
    memset(out, 0, sizeof *out);
    out->items = calloc(1, sizeof(libaws_cfn_stack));
    if (out->items == NULL) {
        return ENOMEM;
    }
    out->count = 1;
    out->items[0].outputs = calloc(1, sizeof(libaws_cfn_output));
    if (out->items[0].outputs == NULL) {
        libaws_cfn_stack_list_free(out);
        return ENOMEM;
    }
    out->items[0].output_count = 1;
    snprintf(out->items[0].outputs[0].key,
             sizeof out->items[0].outputs[0].key, "%s", "ArtifactBucketName");
    snprintf(out->items[0].outputs[0].value,
             sizeof out->items[0].outputs[0].value, "%s", "demo-bucket");
    return 0;
}

static int fake_identity(libaws_ctx *ctx, char **account, char **arn,
                         char **user_id) {
    (void)ctx;
    if (account != NULL) {
        *account = NULL;
    }
    if (user_id != NULL) {
        *user_id = NULL;
    }
    *arn = strdup("arn:aws:iam::123456789012:user/demo");
    return *arn != NULL ? 0 : ENOMEM;
}

/* ------------------------------------------------------------------------- */
/* Fake capture + PUT                                                        */
/* ------------------------------------------------------------------------- */

static const char *g_capture_data;
static size_t g_capture_len;
static int g_capture_calls;

static int fake_capture(char *const argv[], int timeout_sec,
                        const sshc_sentinel_spec *sentinel, int *remote_rc,
                        FILE *stdout_sink) {
    (void)argv;
    (void)timeout_sec;
    (void)sentinel;
    g_capture_calls++;
    if (stdout_sink != NULL && g_capture_data != NULL) {
        fwrite(g_capture_data, 1, g_capture_len, stdout_sink);
    }
    if (remote_rc != NULL) {
        *remote_rc = 0;
    }
    return 0;
}

static int g_put_calls;
static int g_put_fail_all;
static char g_put_bundle_key[LOGS_PATH_MAX];
static char g_put_manifest_key[LOGS_PATH_MAX];
static int g_put_saw_local;
static char g_probe_state_dir[LOGS_PATH_MAX];
static char g_probe_instance[64];

/* Any <state>/logs/<id>/<run>/ that already holds a non-empty bundle and a
 * manifest proves the local artifacts predate the upload. */
static int local_artifacts_present(void) {
    char root[PATH_MAX];
    DIR *dir;
    struct dirent *entry;
    int found = 0;

    if (g_probe_state_dir[0] == '\0' || g_probe_instance[0] == '\0') {
        return 0;
    }
    if (snprintf(root, sizeof root, "%s/logs/%s", g_probe_state_dir,
                 g_probe_instance) >= (int)sizeof root) {
        return 0;
    }
    dir = opendir(root);
    if (dir == NULL) {
        return 0;
    }
    while ((entry = readdir(dir)) != NULL) {
        char bundle[PATH_MAX];
        char manifest[PATH_MAX];
        struct stat sb;

        if (entry->d_name[0] == '.') {
            continue;
        }
        if (snprintf(bundle, sizeof bundle, "%s/%s/bundle.log", root,
                     entry->d_name) >= (int)sizeof bundle ||
            snprintf(manifest, sizeof manifest, "%s/%s/manifest.json", root,
                     entry->d_name) >= (int)sizeof manifest) {
            continue;
        }
        if (stat(bundle, &sb) == 0 && sb.st_size > 0 &&
            stat(manifest, &sb) == 0) {
            found = 1;
            break;
        }
    }
    closedir(dir);
    return found;
}

static int fake_put(libaws_s3_client *client, const char *bucket, const char *key,
                    const void *data, size_t len, const char *ctype,
                    char etag_out[LIBAWS_S3_ETAG_MAX]) {
    (void)client;
    (void)bucket;
    (void)data;
    (void)len;
    (void)ctype;
    (void)etag_out;
    if (g_put_calls == 0) {
        g_put_saw_local = local_artifacts_present();
    }
    if (strstr(key, "bundle.log") != NULL && g_put_bundle_key[0] == '\0') {
        snprintf(g_put_bundle_key, sizeof g_put_bundle_key, "%s", key);
    }
    if (strstr(key, "manifest.json") != NULL && g_put_manifest_key[0] == '\0') {
        snprintf(g_put_manifest_key, sizeof g_put_manifest_key, "%s", key);
    }
    g_put_calls++;
    return g_put_fail_all ? EIO : 0;
}

static void reset_logs_fakes(void) {
    g_capture_data = NULL;
    g_capture_len = 0;
    g_capture_calls = 0;
    g_put_calls = 0;
    g_put_fail_all = 0;
    g_put_bundle_key[0] = '\0';
    g_put_manifest_key[0] = '\0';
    g_put_saw_local = 0;
}

/* ------------------------------------------------------------------------- */
/* Recording collectors                                                      */
/* ------------------------------------------------------------------------- */

static int g_collect_fail;
static int g_collect_calls;
static char g_collected_ids[8][24];
static logs_result g_last_result;

static void record_request(const logs_request *req) {
    log_call("logs_collect");
    if (g_collect_calls < 8 && req->instance_id != NULL) {
        snprintf(g_collected_ids[g_collect_calls],
                 sizeof g_collected_ids[0], "%s", req->instance_id);
    }
    g_collect_calls++;
}

/* Pure recorder: no real collector, used to assert ordering and exit mapping. */
static int recording_logs_collect(const logs_request *req,
                                  logs_ssh_capture_fn capture, libaws_s3_client *s3,
                                  logs_put_fn put, logs_result *out) {
    (void)capture;
    (void)s3;
    (void)put;
    record_request(req);
    memset(out, 0, sizeof *out);
    if (g_collect_fail) {
        out->status = LOGS_STATUS_SSH_FAILED;
        snprintf(out->error, sizeof out->error, "%s", "collector failed");
        return 0;
    }
    out->status = LOGS_STATUS_OK;
    snprintf(out->s3_uri, sizeof out->s3_uri, "s3://demo-bucket/logs/%s/",
             req->instance_id != NULL ? req->instance_id : "");
    return 0;
}

/* Bridge: terminate supplies NULL capture/put, so substitute the fakes and run
 * the real collector over the real state store. */
static int bridge_logs_collect(const logs_request *req,
                               logs_ssh_capture_fn capture, libaws_s3_client *s3,
                               logs_put_fn put, logs_result *out) {
    (void)capture;
    (void)s3;
    (void)put;
    record_request(req);
    memset(&g_last_result, 0, sizeof g_last_result);
    int rc = logs_collect(req, fake_capture, (libaws_s3_client *)0x1, fake_put,
                          &g_last_result);
    if (out != NULL) {
        *out = g_last_result;
    }
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Fixture                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct fixture {
    char root[PATH_MAX];
    char state_root[PATH_MAX];
    char identity[PATH_MAX];
    state_store *state;
} fixture;

static void mkdir_p(const char *path) {
    char buffer[PATH_MAX];
    size_t length = strlen(path);

    if (length == 0 || length >= sizeof buffer) {
        exit(1);
    }
    memcpy(buffer, path, length + 1);
    for (char *p = buffer + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(buffer, 0700);
            *p = '/';
        }
    }
    (void)mkdir(buffer, 0700);
}

static void remove_tree(const char *path) {
    struct stat st;
    DIR *dir;
    struct dirent *entry;

    if (lstat(path, &st) != 0) {
        return;
    }
    if (!S_ISDIR(st.st_mode)) {
        (void)unlink(path);
        return;
    }
    dir = opendir(path);
    if (dir != NULL) {
        while ((entry = readdir(dir)) != NULL) {
            char child[PATH_MAX];

            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            if (snprintf(child, sizeof child, "%s/%s", path, entry->d_name) >=
                (int)sizeof child) {
                continue;
            }
            remove_tree(child);
        }
        closedir(dir);
    }
    (void)rmdir(path);
}

static void fixture_init(fixture *fx) {
    char template[] = "/tmp/stackctl-e2e-logs-XXXXXX";
    char *root = mkdtemp(template);

    memset(fx, 0, sizeof *fx);
    if (root == NULL) {
        perror("mkdtemp");
        exit(1);
    }
    snprintf(fx->root, sizeof fx->root, "%s", root);
    snprintf(fx->state_root, sizeof fx->state_root, "%s/state", fx->root);
    mkdir_p(fx->state_root);
    snprintf(fx->identity, sizeof fx->identity, "%s/id_demo", fx->root);
    {
        FILE *file = fopen(fx->identity, "w");

        if (file == NULL) {
            perror(fx->identity);
            exit(1);
        }
        fputs("test-key\n", file);
        fclose(file);
    }
    if (setenv("XDG_STATE_HOME", fx->state_root, 1) != 0) {
        perror("setenv");
        exit(1);
    }
    if (state_open("demo", "us-east-1", &fx->state) != 0) {
        fprintf(stderr, "state_open failed\n");
        exit(1);
    }
}

static void fixture_done(fixture *fx) {
    state_close(fx->state);
    remove_tree(fx->root);
}

static void config_init(instance_config *cfg, const fixture *fx) {
    memset(cfg, 0, sizeof *cfg);
    snprintf(cfg->project, sizeof cfg->project, "%s", "demo");
    snprintf(cfg->region, sizeof cfg->region, "%s", "us-east-1");
    snprintf(cfg->ssh_identity, sizeof cfg->ssh_identity, "%s", fx->identity);
    snprintf(cfg->ssh_user, sizeof cfg->ssh_user, "%s", "ec2-user");
    cfg->ssh_port = 22;
}

static void services_init(instance_services *svc) {
    memset(svc, 0, sizeof *svc);
    svc->libaws_ec2_describe_instances = fake_describe_instances;
    svc->libaws_ec2_terminate_instances = fake_terminate;
    svc->libaws_ec2_wait_terminated = fake_wait_terminated;
    svc->libaws_cfn_describe_stacks = fake_describe_stacks;
    svc->libaws_iam_get_caller_identity = fake_identity;
}

static void runtime_init(instance_runtime *rt, const instance_config *cfg,
                         fixture *fx) {
    instance_services svc;

    services_init(&svc);
    instance_runtime_init(rt, cfg, fx->state, &svc, 0, 1, 0);
    rt->wait_attempts = 1;
    rt->wait_interval = 0;
    rt->dns_attempts = 1;
    rt->dns_interval = 0;
    rt->out = tmpfile();
    rt->err = tmpfile();
}

static void runtime_done(instance_runtime *rt) {
    if (rt->out != NULL) {
        fclose(rt->out);
    }
    if (rt->err != NULL) {
        fclose(rt->err);
    }
}

static char *read_stream(FILE *stream) {
    long size;
    char *buffer;

    if (fflush(stream) != 0 || fseek(stream, 0, SEEK_END) != 0) {
        return NULL;
    }
    size = ftell(stream);
    if (size < 0 || fseek(stream, 0, SEEK_SET) != 0) {
        return NULL;
    }
    buffer = calloc((size_t)size + 1, 1);
    if (buffer == NULL) {
        return NULL;
    }
    if (fread(buffer, 1, (size_t)size, stream) != (size_t)size) {
        free(buffer);
        return NULL;
    }
    return buffer;
}

static int stream_contains(FILE *stream, const char *needle) {
    char *text = read_stream(stream);
    int found = text != NULL && strstr(text, needle) != NULL;

    free(text);
    return found;
}

static char *read_file_alloc(const char *path, size_t *len_out) {
    FILE *file = fopen(path, "rb");
    long size;
    char *data;

    if (file == NULL) {
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) != 0 || (size = ftell(file)) < 0 ||
        fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    data = calloc((size_t)size + 1, 1);
    if (data == NULL) {
        fclose(file);
        return NULL;
    }
    if ((size_t)size > 0 && fread(data, 1, (size_t)size, file) != (size_t)size) {
        free(data);
        fclose(file);
        return NULL;
    }
    fclose(file);
    if (len_out != NULL) {
        *len_out = (size_t)size;
    }
    return data;
}

static void sha256_hex(const void *data, size_t len, char out[65]) {
    uint8_t digest[32];

    libaws_crypto_sha256(data, len, digest);
    for (size_t i = 0; i < 32; i++) {
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    }
}

/* ------------------------------------------------------------------------- */
/* Scenarios                                                                 */
/* ------------------------------------------------------------------------- */

/* 1. terminate collects for every id before TerminateInstances, keeps exit 0,
 *    and suppresses the human `logs:` line under --json. */
static void scenario_terminate_ordering_and_json(fixture *fx) {
    instance_config cfg;
    instance_runtime rt;
    terminate_options opts = {.instance_id = NULL};

    world_reset();
    reset_calls();
    reset_logs_fakes();
    g_collect_fail = 0;
    g_collect_calls = 0;
    memset(g_collected_ids, 0, sizeof g_collected_ids);
    world_add("i-1", "running", "198.51.100.1");
    world_add("i-2", "running", "198.51.100.2");
    config_init(&cfg, fx);
    runtime_init(&rt, &cfg, fx);
    rt.json = 1;
    rt.svc.logs_collect = recording_logs_collect;

    int rc = terminate_execute(&rt, &opts);
    CHECK(rc == CLI_EXIT_OK, "clean collection keeps exit 0");
    CHECK(g_collect_calls == 2, "collector called once per swept id");
    CHECK(strcmp(g_collected_ids[0], "i-1") == 0 &&
              strcmp(g_collected_ids[1], "i-2") == 0,
          "collector saw ids in termination order");
    CHECK(call_index("logs_collect") >= 0 &&
              call_index("logs_collect") < call_index("terminate_instances"),
          "collection happens before TerminateInstances");
    CHECK(W.terminate_calls == 1 && W.terminated_count == 2,
          "both instances terminated after collection");
    CHECK(!stream_contains(rt.out, "logs: s3://"),
          "JSON mode suppresses the raw logs line");
    CHECK(stream_contains(rt.out, "\"verb\":\"terminate\""),
          "JSON mode still emits the terminate document");

    runtime_done(&rt);
}

/* 2. A collection failure still terminates and degrades exit 0 -> 5. */
static void scenario_terminate_failure_degrades_exit(fixture *fx) {
    instance_config cfg;
    instance_runtime rt;
    terminate_options opts = {.instance_id = NULL};

    world_reset();
    reset_calls();
    reset_logs_fakes();
    g_collect_fail = 1;
    g_collect_calls = 0;
    memset(g_collected_ids, 0, sizeof g_collected_ids);
    world_add("i-3", "running", "198.51.100.3");
    config_init(&cfg, fx);
    runtime_init(&rt, &cfg, fx);
    rt.svc.logs_collect = recording_logs_collect;

    int rc = terminate_execute(&rt, &opts);
    CHECK(rc == CLI_EXIT_CLEANUP,
          "collection failure after a clean terminate is exit 5");
    CHECK(W.terminate_calls == 1 && W.terminated_count == 1,
          "termination still proceeds after a collection failure");
    CHECK(call_index("logs_collect") >= 0 &&
              call_index("logs_collect") < call_index("terminate_instances"),
          "failed collection is attempted before TerminateInstances");
    CHECK(stream_contains(rt.err, "log collection for i-3 failed"),
          "collection failure is warned on stderr");

    runtime_done(&rt);
}

/* 3. terminate -> real logs_collect: local-first artifacts, redaction, matching
 *    sha/manifest, and the S3 key layout. */
static void scenario_terminate_collects_end_to_end(fixture *fx) {
    instance_config cfg;
    instance_runtime rt;
    terminate_options opts = {.instance_id = NULL};
    static const char *const payload =
        "=== /var/log/syslog (missing) ===\n"
        "2026-01-01T00:00:00Z boot ok\n"
        "password=hunter2\n"
        "aws_secret_access_key=AKIAIOSFODNN7EXAMPLE\n";

    world_reset();
    reset_calls();
    reset_logs_fakes();
    g_collect_fail = 0;
    g_collect_calls = 0;
    memset(g_collected_ids, 0, sizeof g_collected_ids);
    world_add("i-e2e", "running", "203.0.113.44");
    config_init(&cfg, fx);
    runtime_init(&rt, &cfg, fx);
    rt.svc.logs_collect = bridge_logs_collect;

    g_capture_data = payload;
    g_capture_len = strlen(payload);
    snprintf(g_probe_state_dir, sizeof g_probe_state_dir, "%s",
             state_dir(fx->state));
    snprintf(g_probe_instance, sizeof g_probe_instance, "%s", "i-e2e");

    int rc = terminate_execute(&rt, &opts);
    CHECK(rc == CLI_EXIT_OK, "successful end-to-end collection keeps exit 0");
    CHECK(g_capture_calls == 1, "real collector ran once for the swept id");
    CHECK(g_last_result.status == LOGS_STATUS_OK, "collector reported OK");
    CHECK(g_put_saw_local,
          "bundle and manifest exist on disk before the first upload");
    CHECK(g_put_calls == 2, "bundle then manifest uploaded");

    char *bundle = read_file_alloc(g_last_result.bundle_path, NULL);
    CHECK(bundle != NULL, "local bundle exists");
    if (bundle != NULL) {
        CHECK(strstr(bundle, "=== /var/log/syslog (missing) ===") != NULL,
              "missing-file marker is preserved");
        CHECK(strstr(bundle, "password=<redacted>") != NULL,
              "secret line is redacted");
        CHECK(strstr(bundle, "hunter2") == NULL, "raw password is absent");
        CHECK(strstr(bundle, "AKIAIOSFODNN7EXAMPLE") == NULL,
              "raw AWS key is absent");
        char expected_sha[65];
        size_t bundle_len = strlen(bundle);

        sha256_hex(bundle, bundle_len, expected_sha);
        CHECK(strcmp(expected_sha, g_last_result.sha256) == 0,
              "result sha256 matches the bundle bytes");
        CHECK(g_last_result.bytes == bundle_len,
              "result byte count matches the bundle");
        free(bundle);
    }

    /* Manifest sha/status reflect the redacted bundle. */
    {
        size_t manifest_len = 0;
        char *manifest = read_file_alloc(g_last_result.manifest_path,
                                         &manifest_len);
        CHECK(manifest != NULL, "local manifest exists");
        if (manifest != NULL) {
            yyjson_doc *doc = yyjson_read(manifest, manifest_len, 0);
            CHECK(doc != NULL, "manifest is valid JSON");
            if (doc != NULL) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *sha = yyjson_obj_get(root, "sha256");
                yyjson_val *status = yyjson_obj_get(root, "status");
                yyjson_val *bytes = yyjson_obj_get(root, "bytes");

                CHECK(yyjson_is_str(sha) &&
                          strcmp(yyjson_get_str(sha),
                                 g_last_result.sha256) == 0,
                      "manifest sha256 matches the bundle");
                CHECK(yyjson_is_str(status) &&
                          strcmp(yyjson_get_str(status), "complete") == 0,
                      "manifest status is complete");
                CHECK(yyjson_is_uint(bytes) &&
                          yyjson_get_uint(bytes) == g_last_result.bytes,
                      "manifest bytes match the bundle");
                yyjson_doc_free(doc);
            }
            free(manifest);
        }
    }

    char expected_key[LOGS_PATH_MAX];
    snprintf(expected_key, sizeof expected_key,
             "logs/demo/us-east-1/i-e2e/%s/bundle.log",
             g_last_result.run_id);
    CHECK(strcmp(g_put_bundle_key, expected_key) == 0,
          "S3 bundle key is logs/<project>/<region>/<id>/<run>/bundle.log");
    {
        const char *prefix = "s3://demo-bucket/logs/demo/us-east-1/i-e2e/";

        CHECK(strncmp(g_last_result.s3_uri, prefix, strlen(prefix)) == 0,
              "S3 URI uses the resolved artifact bucket and layout");
    }

    runtime_done(&rt);
}

/* 4. A PUT failure keeps the local bundle and reports LOCAL_ONLY. */
static void scenario_put_failure_local_only(fixture *fx) {
    logs_request req;
    logs_result out;
    static const char *const payload =
        "=== /var/log/messages (missing) ===\n"
        "token=ghp_deadbeef\n";

    reset_logs_fakes();
    g_put_fail_all = 1;
    g_capture_data = payload;
    g_capture_len = strlen(payload);
    snprintf(g_probe_state_dir, sizeof g_probe_state_dir, "%s",
             state_dir(fx->state));
    snprintf(g_probe_instance, sizeof g_probe_instance, "%s", "i-put");

    memset(&req, 0, sizeof req);
    req.project = "demo";
    req.region = "us-east-1";
    req.instance_id = "i-put";
    req.public_ip = "203.0.113.55";
    req.trigger = "collect";
    req.artifact_bucket = "demo-bucket";
    req.state_dir = state_dir(fx->state);
    req.ssh_identity = fx->identity;
    req.known_hosts = state_known_hosts_path(fx->state);
    req.ssh_user = "ec2-user";
    req.ssh_port = 22;
    req.deadline_sec = 5;

    int rc = logs_collect(&req, fake_capture, (libaws_s3_client *)0x1, fake_put, &out);
    CHECK(rc == 0, "PUT failure still returns a completed attempt");
    CHECK(out.status == LOGS_STATUS_LOCAL_ONLY, "PUT failure is LOCAL_ONLY");
    CHECK(out.s3_uri[0] == '\0', "LOCAL_ONLY carries no S3 URI");
    CHECK(g_put_calls == 1 + LOGS_UPLOAD_RETRIES,
          "upload retries are bounded by LOGS_UPLOAD_RETRIES");
    CHECK(g_put_saw_local, "local artifacts exist before the failed upload");
    {
        struct stat sb;

        CHECK(stat(out.bundle_path, &sb) == 0 && sb.st_size > 0,
              "local bundle survives a PUT failure");
        char *bundle = read_file_alloc(out.bundle_path, NULL);
        CHECK(bundle != NULL && strstr(bundle, "ghp_deadbeef") == NULL,
              "bundle stays redacted after a PUT failure");
        free(bundle);
    }
    {
        size_t manifest_len = 0;
        char *manifest = read_file_alloc(out.manifest_path, &manifest_len);
        CHECK(manifest != NULL, "manifest exists after a PUT failure");
        if (manifest != NULL) {
            yyjson_doc *doc = yyjson_read(manifest, manifest_len, 0);
            CHECK(doc != NULL, "manifest is valid JSON");
            if (doc != NULL) {
                yyjson_val *root = yyjson_doc_get_root(doc);
                yyjson_val *status = yyjson_obj_get(root, "status");
                yyjson_val *error = yyjson_obj_get(root, "error");

                CHECK(yyjson_is_str(status) &&
                          strcmp(yyjson_get_str(status), "partial") == 0,
                      "manifest is rewritten partial on upload failure");
                CHECK(yyjson_is_str(error) &&
                          strcmp(yyjson_get_str(error), "upload failed") == 0,
                      "manifest records the upload failure");
                yyjson_doc_free(doc);
            }
            free(manifest);
        }
    }
}

int main(void) {
    fixture fx;

    fixture_init(&fx);
    scenario_terminate_ordering_and_json(&fx);
    scenario_terminate_failure_degrades_exit(&fx);
    scenario_terminate_collects_end_to_end(&fx);
    scenario_put_failure_local_only(&fx);
    fixture_done(&fx);

    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    return 0;
}
