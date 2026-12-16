/*
 * logs_test.c — orchestration tests for `stackctl logs collect`, driven by an
 * injected services vtable. The collector itself is faked; these tests assert
 * the verb's instance/bucket resolution, request construction and the frozen
 * status-to-exit/output mapping (CONTRACT §9).
 */

#include "logs_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "libaws/cfn.h"
#include "core/logs/logs.h"
#include "core/state/state.h"
#include "yyjson.h"

static int failures;

#define CHECK(cond, label)                                                     \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, label);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

/* --- captured request ---------------------------------------------------- */

typedef struct captured_request {
    char project[128];
    char region[64];
    char instance_id[64];
    char public_ip[64];
    char spec_json[256];
    char trigger[32];
    char artifact_bucket[128];
    char state_dir[512];
    char ssh_identity[512];
    char known_hosts[512];
    char ssh_user[64];
    int ssh_port;
    int deadline_sec;
    size_t max_bytes;
} captured_request;

static captured_request g_req;
static int g_collect_calls;

/* --- canned collector result -------------------------------------------- */

static int g_collect_rc;
static logs_status g_status;
static char g_s3_uri[LOGS_S3_URI_MAX];
static char g_local_dir[LOGS_PATH_MAX];
static char g_bundle_path[LOGS_PATH_MAX];
static char g_run_id[LOGS_RUN_ID_MAX];
static size_t g_bytes;
static char g_sha256[LOGS_SHA256_HEX];
static char g_error[LOGS_ERROR_MAX];

static void copy_str(char *dst, size_t cap, const char *src) {
    snprintf(dst, cap, "%s", src != NULL ? src : "");
}

static int fake_logs_collect(const logs_request *req,
                             logs_ssh_capture_fn capture, libaws_s3_client *s3,
                             logs_put_fn put, logs_result *out) {
    (void)capture;
    (void)s3;
    (void)put;
    g_collect_calls++;
    copy_str(g_req.project, sizeof g_req.project, req->project);
    copy_str(g_req.region, sizeof g_req.region, req->region);
    copy_str(g_req.instance_id, sizeof g_req.instance_id, req->instance_id);
    copy_str(g_req.public_ip, sizeof g_req.public_ip, req->public_ip);
    copy_str(g_req.spec_json, sizeof g_req.spec_json, req->spec_json);
    copy_str(g_req.trigger, sizeof g_req.trigger, req->trigger);
    copy_str(g_req.artifact_bucket, sizeof g_req.artifact_bucket,
             req->artifact_bucket);
    copy_str(g_req.state_dir, sizeof g_req.state_dir, req->state_dir);
    copy_str(g_req.ssh_identity, sizeof g_req.ssh_identity, req->ssh_identity);
    copy_str(g_req.known_hosts, sizeof g_req.known_hosts, req->known_hosts);
    copy_str(g_req.ssh_user, sizeof g_req.ssh_user, req->ssh_user);
    g_req.ssh_port = req->ssh_port;
    g_req.deadline_sec = req->deadline_sec;
    g_req.max_bytes = req->max_bytes;

    memset(out, 0, sizeof *out);
    out->status = g_status;
    copy_str(out->run_id, sizeof out->run_id, g_run_id);
    copy_str(out->s3_uri, sizeof out->s3_uri, g_s3_uri);
    copy_str(out->local_dir, sizeof out->local_dir, g_local_dir);
    copy_str(out->bundle_path, sizeof out->bundle_path, g_bundle_path);
    copy_str(out->sha256, sizeof out->sha256, g_sha256);
    copy_str(out->error, sizeof out->error, g_error);
    out->bytes = g_bytes;
    return g_collect_rc;
}

/* --- fake EC2 ------------------------------------------------------------ */

static libaws_ec2_instance fixtures[8];
static size_t fixture_count;

static int fake_describe(libaws_ec2_client *client, const libaws_ec2_filter *filters,
                         size_t filter_count, libaws_ec2_instance_list *out) {
    (void)client;
    (void)filters;
    (void)filter_count;
    out->count = fixture_count;
    out->items = NULL;
    if (fixture_count > 0) {
        out->items = calloc(fixture_count, sizeof(libaws_ec2_instance));
        if (out->items == NULL) {
            return ENOMEM;
        }
        memcpy(out->items, fixtures, fixture_count * sizeof(libaws_ec2_instance));
    }
    return 0;
}

/* --- fake CloudFormation ------------------------------------------------- */

static char g_bucket[128];

static int fake_cfn(libaws_cfn_client *client, const char *region,
                    const char *stack_name, libaws_cfn_stack_list *out) {
    (void)client;
    (void)region;
    (void)stack_name;
    if (g_bucket[0] == '\0') {
        return ENOENT;
    }
    out->count = 1;
    out->items = calloc(1, sizeof(libaws_cfn_stack));
    if (out->items == NULL) {
        return ENOMEM;
    }
    out->items[0].outputs = calloc(1, sizeof(libaws_cfn_output));
    if (out->items[0].outputs == NULL) {
        free(out->items);
        out->items = NULL;
        out->count = 0;
        return ENOMEM;
    }
    snprintf(out->items[0].outputs[0].key,
             sizeof out->items[0].outputs[0].key, "%s", "ArtifactBucketName");
    snprintf(out->items[0].outputs[0].value,
             sizeof out->items[0].outputs[0].value, "%s", g_bucket);
    out->items[0].output_count = 1;
    return 0;
}

/* --- harness ------------------------------------------------------------- */

static state_store *g_state;
static char g_state_home[256];

static void reset_all(void) {
    memset(&g_req, 0, sizeof g_req);
    g_collect_calls = 0;
    g_collect_rc = 0;
    g_status = LOGS_STATUS_OK;
    g_s3_uri[0] = '\0';
    g_local_dir[0] = '\0';
    g_bundle_path[0] = '\0';
    snprintf(g_run_id, sizeof g_run_id, "%s", "20260101T000000Z");
    g_bytes = 0;
    g_sha256[0] = '\0';
    g_error[0] = '\0';
    g_bucket[0] = '\0';
    memset(fixtures, 0, sizeof fixtures);
    fixture_count = 0;
}

static void add_instance(const char *id, const char *ip, const char *project) {
    libaws_ec2_instance *item = &fixtures[fixture_count++];

    memset(item, 0, sizeof *item);
    snprintf(item->instance_id, sizeof item->instance_id, "%s", id);
    snprintf(item->public_ip, sizeof item->public_ip, "%s", ip);
    snprintf(item->state, sizeof item->state, "%s", "running");
    if (project != NULL) {
        snprintf(item->tags[0].key, sizeof item->tags[0].key, "%s", "Project");
        snprintf(item->tags[0].value, sizeof item->tags[0].value, "%s",
                 project);
        item->tag_count = 1;
    }
}

static void make_runtime(instance_runtime *rt, instance_services *svc,
                         int json) {
    instance_config cfg;

    memset(&cfg, 0, sizeof cfg);
    snprintf(cfg.project, sizeof cfg.project, "%s", "demo");
    snprintf(cfg.region, sizeof cfg.region, "%s", "us-east-1");
    snprintf(cfg.ssh_identity, sizeof cfg.ssh_identity, "%s", "/tmp/key");
    snprintf(cfg.ssh_user, sizeof cfg.ssh_user, "%s", "ec2-user");
    cfg.ssh_port = 22;
    snprintf(cfg.log_source_spec, sizeof cfg.log_source_spec, "%s",
             "{\"version\":1,\"sources\":[]}");

    memset(svc, 0, sizeof *svc);
    svc->libaws_ec2_describe_instances = fake_describe;
    svc->libaws_cfn_describe_stacks = fake_cfn;
    svc->logs_collect = fake_logs_collect;

    instance_runtime_init(rt, &cfg, g_state, svc, json, 0, 0);
    rt->out = tmpfile();
    rt->err = tmpfile();
}

static void free_runtime(instance_runtime *rt) {
    if (rt->out != NULL) {
        fclose(rt->out);
    }
    if (rt->err != NULL) {
        fclose(rt->err);
    }
}

static int stream_contains(FILE *stream, const char *needle) {
    char buffer[16384];
    size_t got;

    if (stream == NULL) {
        return 0;
    }
    fflush(stream);
    rewind(stream);
    got = fread(buffer, 1, sizeof buffer - 1, stream);
    buffer[got] = '\0';
    clearerr(stream);
    return strstr(buffer, needle) != NULL;
}

static int read_stream(FILE *stream, char *out, size_t cap) {
    size_t got;

    if (stream == NULL) {
        return -1;
    }
    fflush(stream);
    rewind(stream);
    got = fread(out, 1, cap - 1, stream);
    out[got] = '\0';
    clearerr(stream);
    return (int)got;
}

/* --- tests --------------------------------------------------------------- */

static void test_ok_prints_s3_uri(void) {
    instance_runtime rt;
    instance_services svc;
    logs_options opts = {.instance_id = "i-1"};
    int rc;

    reset_all();
    add_instance("i-1", "203.0.113.7", "demo");
    snprintf(g_bucket, sizeof g_bucket, "%s", "artifacts");
    snprintf(g_s3_uri, sizeof g_s3_uri, "%s",
             "s3://artifacts/logs/demo/us-east-1/i-1/20260101T000000Z/");
    snprintf(g_bundle_path, sizeof g_bundle_path, "%s", "/tmp/bundle.log");
    g_status = LOGS_STATUS_OK;
    make_runtime(&rt, &svc, 0);

    rc = logs_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_OK, "OK exits 0");
    CHECK(stream_contains(rt.out, "s3://artifacts/logs/"),
          "OK prints the exact s3:// URI");
    CHECK(g_collect_calls == 1, "collector called once");
    CHECK(strcmp(g_req.public_ip, "203.0.113.7") == 0, "public IP resolved");
    CHECK(strcmp(g_req.artifact_bucket, "artifacts") == 0, "bucket resolved");
    CHECK(strcmp(g_req.trigger, "collect") == 0, "trigger is collect");
    CHECK(g_req.deadline_sec == 120, "deadline is 120 seconds");
    CHECK(g_req.max_bytes == 0, "max_bytes is 0 (default cap)");
    CHECK(strcmp(g_req.ssh_user, "ec2-user") == 0, "ssh user from config");
    CHECK(strcmp(g_req.instance_id, "i-1") == 0, "instance id passed");
    free_runtime(&rt);
}

static void test_ok_without_bucket_prints_local_dir(void) {
    instance_runtime rt;
    instance_services svc;
    logs_options opts = {.instance_id = "i-1"};
    int rc;

    reset_all();
    add_instance("i-1", "203.0.113.7", "demo");
    /* g_bucket empty => CloudFormation output unresolvable. */
    snprintf(g_local_dir, sizeof g_local_dir, "%s",
             "/tmp/state/logs/i-1/20260101T000000Z");
    g_status = LOGS_STATUS_OK;
    make_runtime(&rt, &svc, 0);

    rc = logs_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_OK, "local-only OK exits 0");
    CHECK(g_collect_calls == 1, "collector called once");
    CHECK(g_req.artifact_bucket[0] == '\0',
          "unresolvable bucket is passed empty");
    CHECK(stream_contains(rt.out, "/tmp/state/logs/i-1/"),
          "local fallback prints the local dir");
    CHECK(stream_contains(rt.err, "artifact bucket unavailable"),
          "unresolvable bucket warns but is not an error");
    free_runtime(&rt);
}

static void test_partial_is_exit5_and_prints_bundle(void) {
    instance_runtime rt;
    instance_services svc;
    logs_options opts = {.instance_id = "i-1"};
    int rc;

    reset_all();
    add_instance("i-1", "203.0.113.7", "demo");
    snprintf(g_bundle_path, sizeof g_bundle_path, "%s",
             "/tmp/state/logs/i-1/run/bundle.log");
    g_status = LOGS_STATUS_PARTIAL;
    snprintf(g_error, sizeof g_error, "%s", "truncated at 512 bytes");
    make_runtime(&rt, &svc, 0);

    rc = logs_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_CLEANUP, "PARTIAL exits 5");
    CHECK(stream_contains(rt.out, "/tmp/state/logs/i-1/run/bundle.log"),
          "PARTIAL prints the local bundle path");
    CHECK(stream_contains(rt.err, "incomplete"), "PARTIAL warns on stderr");
    free_runtime(&rt);
}

static void test_local_only_is_exit5_and_prints_bundle(void) {
    instance_runtime rt;
    instance_services svc;
    logs_options opts = {.instance_id = "i-1"};
    int rc;

    reset_all();
    add_instance("i-1", "203.0.113.7", "demo");
    snprintf(g_bucket, sizeof g_bucket, "%s", "artifacts");
    snprintf(g_bundle_path, sizeof g_bundle_path, "%s",
             "/tmp/state/logs/i-1/run/bundle.log");
    g_status = LOGS_STATUS_LOCAL_ONLY;
    make_runtime(&rt, &svc, 0);

    rc = logs_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_CLEANUP, "LOCAL_ONLY exits 5");
    CHECK(stream_contains(rt.out, "/tmp/state/logs/i-1/run/bundle.log"),
          "LOCAL_ONLY prints the local bundle path");
    CHECK(stream_contains(rt.err, "upload failed"),
          "LOCAL_ONLY warns about the failed upload");
    free_runtime(&rt);
}

static void test_ssh_failed_is_exit7(void) {
    instance_runtime rt;
    instance_services svc;
    logs_options opts = {.instance_id = "i-1"};
    int rc;

    reset_all();
    add_instance("i-1", "203.0.113.7", "demo");
    g_status = LOGS_STATUS_SSH_FAILED;
    snprintf(g_error, sizeof g_error, "%s", "connection refused");
    make_runtime(&rt, &svc, 0);

    rc = logs_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_SSH, "SSH_FAILED exits 7");
    CHECK(stream_contains(rt.err, "log collection over SSH failed"),
          "SSH failure is reported on stderr");
    CHECK(!stream_contains(rt.out, "bundle.log"),
          "SSH failure writes nothing to stdout");
    free_runtime(&rt);
}

static void test_invalid_is_exit1(void) {
    instance_runtime rt;
    instance_services svc;
    logs_options opts = {.instance_id = "i-1"};
    int rc;

    reset_all();
    add_instance("i-1", "203.0.113.7", "demo");
    g_status = LOGS_STATUS_INVALID;
    make_runtime(&rt, &svc, 0);

    rc = logs_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_USAGE, "INVALID exits 1");
    free_runtime(&rt);
}

static void test_missing_instance_is_usage_error(void) {
    instance_runtime rt;
    instance_services svc;
    logs_options opts = {.instance_id = "i-404"};
    int rc;

    reset_all();
    add_instance("i-1", "203.0.113.7", "demo");
    make_runtime(&rt, &svc, 0);

    rc = logs_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_USAGE, "missing instance exits 1");
    CHECK(g_collect_calls == 0, "collector not called for a missing instance");
    free_runtime(&rt);
}

static void test_untagged_instance_is_usage_error(void) {
    instance_runtime rt;
    instance_services svc;
    logs_options opts = {.instance_id = "i-1"};
    int rc;

    reset_all();
    add_instance("i-1", "203.0.113.7", NULL);
    make_runtime(&rt, &svc, 0);

    rc = logs_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_USAGE, "untagged instance exits 1");
    CHECK(g_collect_calls == 0, "collector not called for an untagged instance");
    free_runtime(&rt);
}

static void test_json_shape(void) {
    instance_runtime rt;
    instance_services svc;
    logs_options opts = {.instance_id = "i-1"};
    char text[8192];
    yyjson_doc *doc;
    yyjson_val *root;
    int rc;

    reset_all();
    add_instance("i-1", "203.0.113.7", "demo");
    snprintf(g_bucket, sizeof g_bucket, "%s", "artifacts");
    snprintf(g_s3_uri, sizeof g_s3_uri, "%s",
             "s3://artifacts/logs/demo/us-east-1/i-1/run/");
    snprintf(g_bundle_path, sizeof g_bundle_path, "%s",
             "/tmp/state/logs/i-1/run/bundle.log");
    snprintf(g_sha256, sizeof g_sha256, "%s",
             "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    g_bytes = 42;
    g_status = LOGS_STATUS_OK;
    make_runtime(&rt, &svc, 1);

    rc = logs_execute(&rt, &opts);
    CHECK(rc == CLI_EXIT_OK, "JSON OK exits 0");
    CHECK(read_stream(rt.out, text, sizeof text) > 0, "JSON written to stdout");

    doc = yyjson_read(text, strlen(text), 0);
    CHECK(doc != NULL, "stdout is valid JSON");
    if (doc != NULL) {
        root = yyjson_doc_get_root(doc);
        CHECK(yyjson_is_obj(root), "JSON root is an object");
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "status")), "OK") == 0,
              "status field");
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "run_id")),
                     "20260101T000000Z") == 0,
              "run_id field");
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "instance_id")),
                     "i-1") == 0,
              "instance_id field");
        CHECK(strstr(yyjson_get_str(yyjson_obj_get(root, "s3_uri")),
                     "s3://artifacts/") != NULL,
              "s3_uri field");
        CHECK(strcmp(yyjson_get_str(yyjson_obj_get(root, "local_path")),
                     "/tmp/state/logs/i-1/run/bundle.log") == 0,
              "local_path field");
        CHECK(yyjson_get_uint(yyjson_obj_get(root, "bytes")) == 42,
              "bytes field");
        CHECK(strlen(yyjson_get_str(yyjson_obj_get(root, "sha256"))) == 64,
              "sha256 field");
        yyjson_doc_free(doc);
    }
    free_runtime(&rt);
}

int main(void) {
    char template[] = "/tmp/stackctl-logs-verb-XXXXXX";
    char *home = mkdtemp(template);
    int rc = 0;

    if (home == NULL) {
        perror("mkdtemp");
        return 1;
    }
    snprintf(g_state_home, sizeof g_state_home, "%s", home);
    if (setenv("XDG_STATE_HOME", g_state_home, 1) != 0 ||
        state_open("demo", "us-east-1", &g_state) != 0) {
        fprintf(stderr, "logs_test: cannot open a state store\n");
        return 1;
    }

    test_ok_prints_s3_uri();
    test_ok_without_bucket_prints_local_dir();
    test_partial_is_exit5_and_prints_bundle();
    test_local_only_is_exit5_and_prints_bundle();
    test_ssh_failed_is_exit7();
    test_invalid_is_exit1();
    test_missing_instance_is_usage_error();
    test_untagged_instance_is_usage_error();
    test_json_shape();

    state_close(g_state);
    if (failures != 0) {
        fprintf(stderr, "logs_test: %d failure(s)\n", failures);
        rc = 1;
    } else {
        printf("logs_test: ok\n");
    }
    return rc;
}
