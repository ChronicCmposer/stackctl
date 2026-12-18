/*
 * reset_ddns.c — `stackctl reset-ddns` (Phase 4 task 4.3).
 *
 * Sets the configured DDNS A record to an explicit IPv4 target (default
 * 0.0.0.0 to park it) and verifies it against the authoritative nameservers.
 * The DDNS password is read only from the decrypted SSM SecureString, reused
 * through the shared instance_ddns_apply() path, and never enters argv or
 * output.
 */

#include "reset_ddns_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "yyjson.h"

const cli_option_spec reset_ddns_option_specs[] = {
    {"ip", 0, 1, 0, "<ipv4>",
     "target IPv4 address (default 0.0.0.0 to park the record)"},
};

const size_t reset_ddns_option_count =
    sizeof reset_ddns_option_specs / sizeof reset_ddns_option_specs[0];

static int emit_result(instance_runtime *rt, const char *ip) {
    char fqdn[INST_FQDN_MAX];
    yyjson_mut_doc *doc;
    yyjson_mut_val *root;
    int rc;

    if (instance_fqdn(rt->cfg.ddns_host, rt->cfg.ddns_domain, fqdn,
                      sizeof fqdn) != 0) {
        return instance_fail(rt, CLI_EXIT_USAGE,
                             "DDNS host/domain is too long");
    }
    if (!rt->json) {
        instance_out(rt, "DDNS record %s set to %s and verified\n", fqdn, ip);
        return CLI_EXIT_OK;
    }

    doc = yyjson_mut_doc_new(NULL);
    if (doc == NULL) {
        return instance_fail(rt, CLI_EXIT_AWS,
                             "cannot allocate the JSON result");
    }
    root = yyjson_mut_obj(doc);
    if (root == NULL) {
        yyjson_mut_doc_free(doc);
        return instance_fail(rt, CLI_EXIT_AWS,
                             "cannot allocate the JSON result");
    }
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "verb", "reset-ddns");
    yyjson_mut_obj_add_str(doc, root, "host", rt->cfg.ddns_host);
    yyjson_mut_obj_add_str(doc, root, "domain", rt->cfg.ddns_domain);
    yyjson_mut_obj_add_str(doc, root, "ip", ip);
    yyjson_mut_obj_add_bool(doc, root, "updated", true);
    yyjson_mut_obj_add_bool(doc, root, "verified", true);
    rc = cli_json_write(rt->out != NULL ? rt->out : stdout, doc);
    yyjson_mut_doc_free(doc);
    if (rc != 0) {
        return instance_fail(rt, CLI_EXIT_AWS,
                             "cannot write the JSON result");
    }
    return CLI_EXIT_OK;
}

int reset_ddns_execute(instance_runtime *rt,
                       const reset_ddns_options *opts) {
    const char *target_ip;
    instance_ddns_stage stage = 0;
    bool updated = false;
    int rc;

    if (rt == NULL || opts == NULL) {
        return CLI_EXIT_USAGE;
    }
    if (rt->cfg.project[0] == '\0') {
        return instance_fail(rt, CLI_EXIT_USAGE, "missing project");
    }
    target_ip = opts->ip != NULL ? opts->ip : "0.0.0.0";
    if (!instance_ipv4_valid(target_ip)) {
        return instance_fail(rt, CLI_EXIT_USAGE,
                             "invalid IPv4 address: %s", target_ip);
    }
    if (!instance_ddns_configured(rt)) {
        return instance_fail(
            rt, CLI_EXIT_USAGE,
            "DDNS_HOST and DDNS_DOMAIN must be configured for reset-ddns");
    }

    rc = instance_ddns_apply(rt, target_ip, &updated, &stage);
    if (rc != 0) {
        switch (stage) {
        case INSTANCE_DDNS_STAGE_SSM:
            return instance_fail(rt, CLI_EXIT_AWS,
                                 "cannot read the DDNS password from SSM");
        case INSTANCE_DDNS_STAGE_UPDATE:
            return instance_fail(rt, CLI_EXIT_CLEANUP,
                                 "failed to update the DDNS record to %s",
                                 target_ip);
        case INSTANCE_DDNS_STAGE_VERIFY:
            return instance_fail(rt, CLI_EXIT_CLEANUP,
                                 "DDNS record did not verify as %s",
                                 target_ip);
        default:
            return instance_fail(rt, CLI_EXIT_AWS,
                                 "cannot update the DDNS record");
        }
    }

    rc = emit_result(rt, target_ip);
    if (rc == CLI_EXIT_OK) {
        instance_audit(rt, "reset-ddns", target_ip, "success");
    }
    return rc;
}

int cli_cmd_reset_ddns(cli_ctx *ctx) {
    instance_services svc;
    instance_runtime rt;
    reset_ddns_options opts;
    const stackctl_config *cfg;
    cli_args args;
    int rc;

    if (ctx == NULL) {
        return CLI_EXIT_USAGE;
    }
    rc = cli_reject_verb_for_site(
        cli_ctx_config(ctx), "reset-ddns",
        "site projects have no DDNS record");
    if (rc != CLI_EXIT_OK) {
        return rc;
    }
    rc = cli_ctx_parse_args(ctx, reset_ddns_option_specs,
                            reset_ddns_option_count, &args);
    if (rc != 0) {
        return cli_fail(ctx, CLI_EXIT_USAGE, "invalid reset-ddns arguments");
    }
    if (args.positional_count != 0) {
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE,
                        "reset-ddns does not take positional arguments");
    }
    opts.ip = cli_args_value(&args, "ip");
    if (opts.ip != NULL && !instance_ipv4_valid(opts.ip)) {
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE, "invalid IPv4 address: %s",
                        opts.ip);
    }

    /*
     * Preconditions are checked before any AWS/SSM client is opened or any
     * network call is made.
     */
    cfg = cli_ctx_config(ctx);
    if (cfg == NULL) {
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE, "missing project configuration");
    }
    {
        const char *host = config_get(cfg, "DDNS_HOST");
        const char *domain = config_get(cfg, "DDNS_DOMAIN");

        if (host == NULL || host[0] == '\0' || domain == NULL ||
            domain[0] == '\0') {
            cli_args_free(&args);
            return cli_fail(
                ctx, CLI_EXIT_USAGE,
                "DDNS_HOST and DDNS_DOMAIN must be configured for reset-ddns");
        }
    }

    rc = instance_services_open(&svc, config_project(cfg),
                                config_region(cfg));
    if (rc != 0) {
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_AWS,
                        "cannot initialise AWS clients");
    }
    if (instance_runtime_from_ctx(&rt, ctx, &svc) != 0) {
        instance_services_close(&svc);
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE, "cannot initialise the runtime");
    }
    rc = reset_ddns_execute(&rt, &opts);
    instance_services_close(&svc);
    cli_args_free(&args);
    return rc;
}
