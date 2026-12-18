/*
 * logs.c — `stackctl logs collect` (CONTRACT §9).
 *
 * Resolves the Project-tagged instance, reads its public IP and the infra
 * stack's ArtifactBucketName, then calls the core/logs collector over SSH. The
 * local bundle is always written first; S3 is the secondary copy. Exit codes
 * follow the frozen table (0 OK, 1 usage, 2 AWS/internal, 5 cleanup incomplete,
 * 7 SSH transport).
 */

#include "logs_internal.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "libaws/cfn.h"
#include "core/logs/logs.h"
#include "core/state/state.h"
#include "yyjson.h"

const cli_option_spec logs_option_specs[] = {
    {"instance-id", 0, 1, 0, "<id>", "collect logs from one Project-tagged instance"},
};

const size_t logs_option_count =
    sizeof logs_option_specs / sizeof logs_option_specs[0];

/* Copy the infra stack's ArtifactBucketName into `out`; empty when unresolved. */
static void resolve_artifact_bucket(instance_runtime *rt, char *out,
                                    size_t cap) {
    libaws_cfn_stack_list stacks = {0};
    char stack_name[INST_PROJECT_MAX + 16];
    int rc;

    out[0] = '\0';
    if (rt->svc.libaws_cfn_describe_stacks == NULL) {
        return;
    }
    if (snprintf(stack_name, sizeof stack_name, "%s-infra", rt->cfg.project) >=
        (int)sizeof stack_name) {
        return;
    }
    rc = rt->svc.libaws_cfn_describe_stacks(rt->svc.cfn, rt->cfg.region, stack_name,
                                     &stacks);
    if (rc == 0 && stacks.count > 0) {
        const char *bucket =
            libaws_cfn_stack_output(&stacks.items[0], "ArtifactBucketName");

        if (bucket != NULL && bucket[0] != '\0') {
            snprintf(out, cap, "%s", bucket);
        }
    }
    libaws_cfn_stack_list_free(&stacks);
}

/* Emit the single --json object; returns 0 or an errno-style code. */
static int emit_json(instance_runtime *rt, const char *instance_id,
                     const logs_result *res) {
    yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
    yyjson_mut_val *root;
    int rc;

    if (doc == NULL) {
        return ENOMEM;
    }
    root = yyjson_mut_obj(doc);
    if (root == NULL) {
        yyjson_mut_doc_free(doc);
        return ENOMEM;
    }
    yyjson_mut_doc_set_root(doc, root);
    yyjson_mut_obj_add_str(doc, root, "status", logs_status_name(res->status));
    yyjson_mut_obj_add_str(doc, root, "run_id", res->run_id);
    yyjson_mut_obj_add_str(doc, root, "instance_id",
                           instance_id != NULL ? instance_id : "");
    yyjson_mut_obj_add_str(doc, root, "s3_uri", res->s3_uri);
    yyjson_mut_obj_add_str(doc, root, "local_path", res->bundle_path);
    yyjson_mut_obj_add_uint(doc, root, "bytes", (uint64_t)res->bytes);
    yyjson_mut_obj_add_str(doc, root, "sha256", res->sha256);

    rc = cli_json_write(rt->out, doc);
    yyjson_mut_doc_free(doc);
    return rc;
}

/* Map the collector outcome to frozen output and exit semantics. */
static int finish(instance_runtime *rt, const char *instance_id,
                  const logs_result *res, int collect_rc) {
    if (rt->json && emit_json(rt, instance_id, res) != 0) {
        return instance_fail(rt, CLI_EXIT_AWS,
                             "cannot render the log collection result");
    }

    /* A non-zero return with an otherwise-OK status is an internal failure. */
    if (collect_rc != 0 && res->status == LOGS_STATUS_OK) {
        return instance_fail(rt, CLI_EXIT_AWS, "log collection failed");
    }

    switch (res->status) {
    case LOGS_STATUS_OK:
        if (!rt->json) {
            if (res->s3_uri[0] != '\0') {
                instance_out(rt, "%s\n", res->s3_uri);
            } else {
                instance_out(rt, "%s\n", res->local_dir);
            }
        }
        return CLI_EXIT_OK;
    case LOGS_STATUS_PARTIAL:
        instance_warn(rt, "log collection incomplete%s%s",
                      res->error[0] != '\0' ? ": " : "", res->error);
        if (!rt->json) {
            instance_out(rt, "%s\n", res->bundle_path);
        }
        return CLI_EXIT_CLEANUP;
    case LOGS_STATUS_LOCAL_ONLY:
        instance_warn(rt, "log upload failed; local bundle kept at %s",
                      res->bundle_path);
        if (!rt->json) {
            instance_out(rt, "%s\n", res->bundle_path);
        }
        return CLI_EXIT_CLEANUP;
    case LOGS_STATUS_SSH_FAILED:
        return instance_fail(rt, CLI_EXIT_SSH,
                             "log collection over SSH failed%s%s",
                             res->error[0] != '\0' ? ": " : "", res->error);
    case LOGS_STATUS_INVALID:
        return instance_fail(rt, CLI_EXIT_USAGE,
                             "log collection request is invalid%s%s",
                             res->error[0] != '\0' ? ": " : "", res->error);
    case LOGS_STATUS_NOMEM:
        return instance_fail(rt, CLI_EXIT_AWS,
                             "out of memory during log collection");
    }
    return CLI_EXIT_AWS;
}

int logs_execute(instance_runtime *rt, const logs_options *opts) {
    libaws_ec2_instance_list list;
    const libaws_ec2_instance *target;
    const char *project_values[1];
    libaws_ec2_filter filter;
    char public_ip[64];
    char bucket[INST_BUCKETS_MAX];
    logs_request req;
    logs_result res;
    int rc;

    if (rt == NULL || opts == NULL || opts->instance_id == NULL) {
        return CLI_EXIT_USAGE;
    }
    if (rt->cfg.project[0] == '\0') {
        return instance_fail(rt, CLI_EXIT_USAGE, "missing project");
    }
    rc = instance_identity_guard(rt);
    if (rc != CLI_EXIT_OK) {
        return rc;
    }
    if (rt->svc.libaws_ec2_describe_instances == NULL) {
        return instance_fail(rt, CLI_EXIT_USAGE, "EC2 services unavailable");
    }

    instance_err(rt, "stackctl: resolving project instances\n");
    project_values[0] = rt->cfg.project;
    filter = (libaws_ec2_filter){"tag:Project", project_values, 1};
    memset(&list, 0, sizeof list);
    rc = rt->svc.libaws_ec2_describe_instances(rt->svc.ec2, &filter, 1, &list);
    if (rc != 0) {
        return instance_fail(rt, CLI_EXIT_AWS,
                             "cannot describe project instances");
    }

    target = instance_find(&list, opts->instance_id);
    if (target == NULL || libaws_ec2_instance_tag(target, "Project") == NULL ||
        strcmp(libaws_ec2_instance_tag(target, "Project"), rt->cfg.project) != 0) {
        libaws_ec2_instance_list_free(&list);
        return instance_fail(
            rt, CLI_EXIT_USAGE,
            "instance %s was not found or is not tagged Project=%s",
            opts->instance_id, rt->cfg.project);
    }
    snprintf(public_ip, sizeof public_ip, "%s", target->public_ip);
    libaws_ec2_instance_list_free(&list);

    resolve_artifact_bucket(rt, bucket, sizeof bucket);
    if (bucket[0] == '\0') {
        instance_warn(rt,
                      "artifact bucket unavailable; keeping logs locally only");
    }

    memset(&req, 0, sizeof req);
    req.project = rt->cfg.project;
    req.region = rt->cfg.region;
    req.instance_id = opts->instance_id;
    req.public_ip = public_ip;
    req.spec_json = rt->cfg.log_source_spec;
    req.trigger = "collect";
    req.artifact_bucket = bucket;
    req.state_dir = rt->state != NULL ? state_dir(rt->state) : "";
    req.ssh_identity = rt->cfg.ssh_identity;
    req.known_hosts =
        rt->state != NULL ? state_known_hosts_path(rt->state) : "";
    req.ssh_user = rt->cfg.ssh_user;
    req.ssh_port = rt->cfg.ssh_port;
    req.deadline_sec = 120;
    req.max_bytes = 0;

    if (rt->svc.logs_collect == NULL) {
        return instance_fail(rt, CLI_EXIT_AWS,
                             "log collection service unavailable");
    }
    memset(&res, 0, sizeof res);
    rc = rt->svc.logs_collect(&req, NULL, rt->svc.s3, NULL, &res);
    return finish(rt, opts->instance_id, &res, rc);
}

/* ------------------------------------------------------------------------- */
/* Production entry point                                                    */
/* ------------------------------------------------------------------------- */

int cli_cmd_logs(cli_ctx *ctx) {
    instance_services svc;
    instance_runtime rt;
    logs_options opts;
    cli_args args;
    int rc;

    if (ctx == NULL) {
        return CLI_EXIT_USAGE;
    }
    rc = cli_reject_verb_for_site(
        cli_ctx_config(ctx), "logs",
        "site projects have no EC2 instance to collect logs from");
    if (rc != CLI_EXIT_OK) {
        return rc;
    }
    rc = cli_ctx_parse_args(ctx, logs_option_specs, logs_option_count, &args);
    if (rc != 0) {
        return cli_fail(ctx, CLI_EXIT_USAGE, "invalid logs arguments");
    }
    if (args.positional_count != 1 ||
        strcmp(args.positionals[0], "collect") != 0) {
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE, "expected `logs collect`");
    }
    opts.instance_id = cli_args_value(&args, "instance-id");
    if (opts.instance_id == NULL) {
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE,
                        "logs collect requires --instance-id <id>");
    }

    rc = instance_services_open(&svc, config_project(cli_ctx_config(ctx)),
                                config_region(cli_ctx_config(ctx)));
    if (rc != 0) {
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE, "cannot initialise AWS clients");
    }
    if (instance_runtime_from_ctx(&rt, ctx, &svc) != 0) {
        instance_services_close(&svc);
        cli_args_free(&args);
        return cli_fail(ctx, CLI_EXIT_USAGE, "cannot initialise the runtime");
    }
    rc = logs_execute(&rt, &opts);
    instance_services_close(&svc);
    cli_args_free(&args);
    return rc;
}
