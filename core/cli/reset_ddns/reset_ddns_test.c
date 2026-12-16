/*
 * reset_ddns_test.c — orchestration tests for `stackctl reset-ddns` driven by
 * an injected services vtable. No network, no AWS, no real DDNS.
 */

#include "reset_ddns_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

#define CHECK(cond, label)                                                     \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, label);    \
            failures++;                                                        \
        }                                                                      \
    } while (0)

static char calls[64][32];
static size_t call_count;

static void reset_calls(void) {
    memset(calls, 0, sizeof calls);
    call_count = 0;
}

static void log_call(const char *name) {
    if (call_count < 64) {
        snprintf(calls[call_count], sizeof calls[call_count], "%s", name);
        call_count++;
    }
}

static int called(const char *name) {
    for (size_t i = 0; i < call_count; i++) {
        if (strcmp(calls[i], name) == 0) {
            return 1;
        }
    }
    return 0;
}

static const char SECRET[] = "ddns-super-secret";

static int ssm_fail;
static int ssm_calls;
static char ssm_name[256];
static int ssm_decrypt;

static int fake_ssm(libaws_ssm_client *client, const char *name, int decrypt,
                    libaws_ssm_parameter *out) {
    (void)client;
    log_call("ssm");
    ssm_calls++;
    snprintf(ssm_name, sizeof ssm_name, "%s", name != NULL ? name : "");
    ssm_decrypt = decrypt;
    if (ssm_fail) {
        return EIO;
    }
    memset(out, 0, sizeof *out);
    out->name = strdup(name);
    out->value = strdup(SECRET);
    return out->name != NULL && out->value != NULL ? 0 : ENOMEM;
}

static char dns_ip[64];
static int dns_calls;

static int ddns_fail;
static int ddns_no_propagate;
static int ddns_calls;
static char ddns_last_ip[64];
static char ddns_last_password[128];

static int fake_ddns(const char *host, const char *domain, const char *password,
                     const char *ip, bool *updated) {
    (void)host;
    (void)domain;
    log_call("ddns_update");
    ddns_calls++;
    snprintf(ddns_last_password, sizeof ddns_last_password, "%s",
             password != NULL ? password : "");
    snprintf(ddns_last_ip, sizeof ddns_last_ip, "%s", ip != NULL ? ip : "");
    if (ddns_fail) {
        *updated = false;
        return EIO;
    }
    if (!ddns_no_propagate) {
        snprintf(dns_ip, sizeof dns_ip, "%s", ip);
    }
    *updated = true;
    return 0;
}

static int fake_dns(const char *domain, const char *host, char *ip,
                    bool *parked) {
    (void)domain;
    (void)host;
    log_call("dns_a_record");
    dns_calls++;
    if (dns_ip[0] == '\0') {
        return ENOENT;
    }
    snprintf(ip, 64, "%s", dns_ip);
    if (parked != NULL) {
        *parked = strcmp(dns_ip, "0.0.0.0") == 0;
    }
    return 0;
}

static void reset_all(void) {
    reset_calls();
    ssm_fail = 0;
    ssm_calls = 0;
    memset(ssm_name, 0, sizeof ssm_name);
    ssm_decrypt = 0;
    ddns_fail = 0;
    ddns_no_propagate = 0;
    ddns_calls = 0;
    memset(ddns_last_ip, 0, sizeof ddns_last_ip);
    memset(ddns_last_password, 0, sizeof ddns_last_password);
    memset(dns_ip, 0, sizeof dns_ip);
    dns_calls = 0;
}

static void make_runtime(instance_runtime *rt, instance_services *svc,
                         int with_ddns) {
    instance_config cfg;

    memset(&cfg, 0, sizeof cfg);
    snprintf(cfg.project, sizeof cfg.project, "%s", "demo");
    snprintf(cfg.region, sizeof cfg.region, "%s", "us-east-1");
    if (with_ddns) {
        snprintf(cfg.ddns_host, sizeof cfg.ddns_host, "%s", "box");
        snprintf(cfg.ddns_domain, sizeof cfg.ddns_domain, "%s", "example.com");
    }
    memset(svc, 0, sizeof *svc);
    svc->libaws_ssm_get_parameter = fake_ssm;
    svc->ddns_update = fake_ddns;
    svc->dns_a_record = fake_dns;

    instance_runtime_init(rt, &cfg, NULL, svc, 0, 0, 0);
    rt->dns_attempts = 2;
    rt->dns_interval = 0;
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

static char *stream_text(FILE *stream) {
    static char buffer[8192];
    size_t got;

    if (stream == NULL) {
        buffer[0] = '\0';
        return buffer;
    }
    fflush(stream);
    rewind(stream);
    got = fread(buffer, 1, sizeof buffer - 1, stream);
    buffer[got] = '\0';
    clearerr(stream);
    return buffer;
}

static int is_single_json_object(const char *text) {
    size_t start = 0;
    size_t end;
    int depth = 0;
    int in_string = 0;
    int escaped = 0;

    if (text == NULL) {
        return 0;
    }
    end = strlen(text);
    while (start < end &&
           (text[start] == ' ' || text[start] == '\n' ||
            text[start] == '\r' || text[start] == '\t')) {
        start++;
    }
    while (end > start &&
           (text[end - 1] == ' ' || text[end - 1] == '\n' ||
            text[end - 1] == '\r' || text[end - 1] == '\t')) {
        end--;
    }
    if (start >= end || text[start] != '{' || text[end - 1] != '}') {
        return 0;
    }
    for (size_t i = start; i < end; i++) {
        char c = text[i];

        if (in_string) {
            if (escaped) {
                escaped = 0;
            } else if (c == '\\') {
                escaped = 1;
            } else if (c == '"') {
                in_string = 0;
            }
            continue;
        }
        if (c == '"') {
            in_string = 1;
        } else if (c == '{') {
            depth++;
        } else if (c == '}') {
            depth--;
            if (depth < 0) {
                return 0;
            }
            if (depth == 0 && i != end - 1) {
                return 0;
            }
        }
    }
    return depth == 0;
}

static void test_options_and_help_table(void) {
    char *good[] = {(char *)"reset-ddns", (char *)"--ip",
                    (char *)"198.51.100.5"};
    char *bad[] = {(char *)"reset-ddns", (char *)"--password", (char *)"x"};
    cli_args args;

    CHECK(reset_ddns_option_count == 1, "only --ip is declared");
    CHECK(strcmp(reset_ddns_option_specs[0].name, "ip") == 0,
          "option table declares ip");
    CHECK(cli_args_parse(3, good, reset_ddns_option_specs,
                         reset_ddns_option_count, &args) == 0,
          "valid --ip parses");
    CHECK(strcmp(cli_args_value(&args, "ip"), "198.51.100.5") == 0,
          "ip value captured");
    cli_args_free(&args);
    CHECK(cli_args_parse(3, bad, reset_ddns_option_specs,
                         reset_ddns_option_count, &args) == EINVAL,
          "no password option exists");
    cli_args_free(&args);
    CHECK(cli_args_parse(1, (char *[]){(char *)"reset-ddns"}, NULL, 0,
                         &args) == 0,
          "empty option table still parses");
    cli_args_free(&args);
    CHECK(cli_verb_mutates("reset-ddns") == 1, "reset-ddns is mutating");
    CHECK(cli_verb_known("reset-ddns") == 1, "reset-ddns is a known verb");
}

static void test_valid_ip_success_text(void) {
    instance_runtime rt;
    instance_services svc;
    reset_ddns_options opts = {.ip = "198.51.100.5"};
    int rc;

    reset_all();
    make_runtime(&rt, &svc, 1);
    rc = reset_ddns_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_OK, "valid --ip succeeds");
    CHECK(ssm_calls == 1 && ssm_decrypt == 1, "SSM read is decrypted");
    CHECK(strcmp(ssm_name, "/demo/ddns/password") == 0,
          "SSM parameter path is per-project");
    CHECK(ddns_calls == 1 && strcmp(ddns_last_ip, "198.51.100.5") == 0,
          "update targets the requested IP");
    CHECK(strcmp(ddns_last_password, SECRET) == 0,
          "update uses the SSM password");
    CHECK(dns_calls >= 1, "verification queried authoritative DNS");
    CHECK(!called("logs_collect"), "no log collection involved");
    {
        char *out = stream_text(rt.out);

        CHECK(strstr(out,
                     "DDNS record box.example.com set to 198.51.100.5 and "
                     "verified\n") != NULL,
              "text identifies host, domain, target and verification");
        CHECK(strstr(out, SECRET) == NULL, "secret absent from stdout");
        CHECK(strstr(stream_text(rt.err), SECRET) == NULL,
              "secret absent from stderr");
    }
    free_runtime(&rt);
}

static void test_default_ip_parks(void) {
    instance_runtime rt;
    instance_services svc;
    reset_ddns_options opts = {.ip = NULL};
    int rc;

    reset_all();
    make_runtime(&rt, &svc, 1);
    rc = reset_ddns_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_OK, "default target succeeds");
    CHECK(ddns_calls == 1 && strcmp(ddns_last_ip, "0.0.0.0") == 0,
          "default target parks at 0.0.0.0");
    CHECK(strstr(stream_text(rt.out),
                 "DDNS record box.example.com set to 0.0.0.0 and verified") !=
              NULL,
          "default success text names the park address");
    free_runtime(&rt);
}

static void test_json_output(void) {
    instance_runtime rt;
    instance_services svc;
    reset_ddns_options opts = {.ip = "203.0.113.8"};
    int rc;

    reset_all();
    make_runtime(&rt, &svc, 1);
    rt.json = 1;
    rc = reset_ddns_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_OK, "JSON run succeeds");
    {
        char *out = stream_text(rt.out);

        CHECK(is_single_json_object(out), "stdout is one JSON object");
        CHECK(strstr(out, "\"verb\"") != NULL &&
                  strstr(out, "\"reset-ddns\"") != NULL,
              "JSON carries verb reset-ddns");
        CHECK(strstr(out, "\"host\"") != NULL &&
                  strstr(out, "\"box\"") != NULL,
              "JSON carries host");
        CHECK(strstr(out, "\"domain\"") != NULL &&
                  strstr(out, "\"example.com\"") != NULL,
              "JSON carries domain");
        CHECK(strstr(out, "\"ip\"") != NULL &&
                  strstr(out, "\"203.0.113.8\"") != NULL,
              "JSON carries target ip");
        CHECK(strstr(out, "\"updated\": true") != NULL ||
                  strstr(out, "\"updated\":true") != NULL,
              "JSON carries updated=true");
        CHECK(strstr(out, "\"verified\": true") != NULL ||
                  strstr(out, "\"verified\":true") != NULL,
              "JSON carries verified=true");
        CHECK(strstr(out, SECRET) == NULL, "secret absent from JSON");
    }
    free_runtime(&rt);
}

static void test_malformed_ip_is_usage_without_calls(void) {
    static const char *const bad_ips[] = {
        "not-an-ip", "256.1.1.1", "1.2.3", "1.2.3.4.5",
        "1.2.3.04", " 1.2.3.4", "1.2.3.4 ",
    };
    instance_runtime rt;
    instance_services svc;

    for (size_t i = 0; i < sizeof bad_ips / sizeof bad_ips[0]; i++) {
        reset_ddns_options opts = {.ip = bad_ips[i]};
        int rc;

        reset_all();
        make_runtime(&rt, &svc, 1);
        rc = reset_ddns_execute(&rt, &opts);
        CHECK(rc == CLI_EXIT_USAGE, "malformed --ip is exit 1");
        CHECK(ssm_calls == 0 && ddns_calls == 0 && dns_calls == 0,
              "malformed --ip makes no service calls");
        CHECK(stream_text(rt.out)[0] == '\0',
              "malformed --ip writes nothing to stdout");
        CHECK(strstr(stream_text(rt.err), "invalid IPv4") != NULL,
              "malformed --ip diagnostic");
        free_runtime(&rt);
    }
}

static void test_missing_ddns_config_no_calls(void) {
    instance_runtime rt;
    instance_services svc;
    reset_ddns_options opts = {.ip = "198.51.100.5"};
    int rc;

    reset_all();
    make_runtime(&rt, &svc, 0);
    rc = reset_ddns_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_USAGE, "missing DDNS config is exit 1");
    CHECK(ssm_calls == 0 && ddns_calls == 0 && dns_calls == 0,
          "missing DDNS config makes no SSM/DNS/update calls");
    CHECK(strstr(stream_text(rt.err), "DDNS_HOST") != NULL,
          "missing DDNS config names the keys");
    free_runtime(&rt);
}

static void test_ssm_failure_is_aws_exit(void) {
    instance_runtime rt;
    instance_services svc;
    reset_ddns_options opts = {.ip = "198.51.100.5"};
    int rc;

    reset_all();
    make_runtime(&rt, &svc, 1);
    ssm_fail = 1;
    rc = reset_ddns_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_AWS, "SSM failure is exit 2");
    CHECK(ddns_calls == 0 && dns_calls == 0,
          "no update/verify after SSM failure");
    CHECK(strstr(stream_text(rt.err), SECRET) == NULL,
          "SSM failure leaks no secret");
    free_runtime(&rt);
}

static void test_update_failure_is_cleanup_exit(void) {
    instance_runtime rt;
    instance_services svc;
    reset_ddns_options opts = {.ip = "198.51.100.5"};
    int rc;

    reset_all();
    make_runtime(&rt, &svc, 1);
    ddns_fail = 1;
    rc = reset_ddns_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_CLEANUP, "Namecheap update failure is exit 5");
    CHECK(ddns_calls == 1, "update was attempted");
    CHECK(dns_calls == 0, "verification skipped after update failure");
    CHECK(strstr(stream_text(rt.err), "failed to update") != NULL,
          "update failure diagnostic");
    CHECK(strstr(stream_text(rt.err), SECRET) == NULL,
          "update failure leaks no secret");
    free_runtime(&rt);
}

static void test_verify_mismatch_is_cleanup_exit(void) {
    instance_runtime rt;
    instance_services svc;
    reset_ddns_options opts = {.ip = "198.51.100.5"};
    int rc;

    reset_all();
    make_runtime(&rt, &svc, 1);
    snprintf(dns_ip, sizeof dns_ip, "%s", "198.51.100.99");
    ddns_no_propagate = 1;
    rc = reset_ddns_execute(&rt, &opts);

    CHECK(rc == CLI_EXIT_CLEANUP,
          "authoritative verification mismatch is exit 5");
    CHECK(ddns_calls == 1 && dns_calls == 2,
          "verification retries stay bounded");
    CHECK(strstr(stream_text(rt.err), "did not verify") != NULL,
          "verification failure diagnostic");
    CHECK(strstr(stream_text(rt.out), SECRET) == NULL,
          "verification failure print path leaks no secret");
    free_runtime(&rt);
}

int main(void) {
    test_options_and_help_table();
    test_valid_ip_success_text();
    test_default_ip_parks();
    test_json_output();
    test_malformed_ip_is_usage_without_calls();
    test_missing_ddns_config_no_calls();
    test_ssm_failure_is_aws_exit();
    test_update_failure_is_cleanup_exit();
    test_verify_mismatch_is_cleanup_exit();

    if (failures != 0) {
        fprintf(stderr, "%d reset_ddns test check(s) failed\n", failures);
        return 1;
    }
    printf("reset_ddns_test: all checks passed\n");
    return 0;
}
