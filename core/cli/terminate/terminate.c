/*
 * terminate.c — `stackctl terminate` (spec §4).
 *
 * Sweeps every Project-tagged instance in a live state (or exactly one
 * --instance-id that must carry the Project tag), waits for `terminated`,
 * parks the DDNS A record at 0.0.0.0 (unconditionally for the sweep, including
 * zero matches), verifies the park against the authoritative NS and forgets the
 * known-hosts bindings. The instance terminates server-side regardless of the
 * waiter, so a waiter error/timeout still parks DNS and forgets host keys
 * (best-effort) before exiting 5: leaving the record pointed at a dying
 * instance and the host-key store stale is worse than a late cleanup. A park
 * failure on the normal path is exit 5.
 */

#include "terminate_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

const cli_option_spec terminate_option_specs[] = {
    {"instance-id", 0, 1, 0, "<id>",
     "terminate exactly one Project-tagged instance"},
};

const size_t terminate_option_count =
    sizeof terminate_option_specs / sizeof terminate_option_specs[0];

int terminate_wait_attempts(int interval_sec) {
    int attempts;

    if (interval_sec <= 0) {
        /* Test seam: no real sleep, but keep the budget in one-second slots. */
        return TERMINATE_WAIT_BUDGET_SEC;
    }
    attempts = TERMINATE_WAIT_BUDGET_SEC / interval_sec;
    return attempts > 0 ? attempts : 1;
}

/* Sleep between bounded polls; a zero/negative interval keeps tests instant. */
static void sleep_seconds(int seconds) {
    struct timespec delay;

    if (seconds <= 0) {
        return;
    }
    delay.tv_sec = seconds;
    delay.tv_nsec = 0;
    while (nanosleep(&delay, &delay) != 0 && errno == EINTR) {
    }
}

/*
 * Poll the termination waiter one attempt at a time so each poll can be
 * announced on stderr. A single-attempt call is exactly one libaws_wait poll, so
 * the effective budget (polls x interval) and abort-check semantics are
 * unchanged. Returns 0 with *timed_out set, or a propagated waiter error.
 */
static int wait_terminated_with_progress(instance_runtime *rt,
                                         const char *const *ids, size_t count,
                                         int *timed_out) {
    int interval = rt->wait_interval > 0 ? rt->wait_interval : 0;
    int attempts = terminate_wait_attempts(interval);
    int elapsed = 0;

    *timed_out = 0;
    instance_err(rt,
                 "stackctl: waiting for termination of %zu instance(s) "
                 "(budget %ds)\n",
                 count, TERMINATE_WAIT_BUDGET_SEC);
    for (int attempt = 0; attempt < attempts; attempt++) {
        int step_timed_out = 0;
        int rc = rt->svc.libaws_ec2_wait_terminated(rt->svc.ec2, ids, count, 1, 0,
                                             &step_timed_out);

        if (rc != 0) {
            return rc;
        }
        if (!step_timed_out) {
            return 0;
        }
        elapsed += interval > 0 ? interval : 1;
        if (attempt + 1 < attempts) {
            if (elapsed % 15 == 0) {
                instance_err(rt,
                             "stackctl: waiting for termination (%ds elapsed / "
                             "budget %ds)\n",
                             elapsed, TERMINATE_WAIT_BUDGET_SEC);
            }
            sleep_seconds(interval);
        }
    }
    *timed_out = 1;
    return 0;
}

/* Read the DDNS password and park the record at 0.0.0.0, then verify it. */
static int park_record(instance_runtime *rt) {
    instance_ddns_stage stage = 0;
    bool updated = false;

    if (!instance_ddns_configured(rt)) {
        return CLI_EXIT_OK;
    }
    if (instance_ddns_apply(rt, "0.0.0.0", &updated, &stage) == 0) {
        return CLI_EXIT_OK;
    }
    switch (stage) {
    case INSTANCE_DDNS_STAGE_SSM:
        return instance_fail(rt, CLI_EXIT_CLEANUP,
                             "cannot read the DDNS password to park the record");
    case INSTANCE_DDNS_STAGE_UPDATE:
        return instance_fail(rt, CLI_EXIT_CLEANUP,
                             "failed to park the DDNS record at 0.0.0.0");
    case INSTANCE_DDNS_STAGE_VERIFY:
        return instance_fail(rt, CLI_EXIT_CLEANUP,
                             "DDNS record did not verify as parked at 0.0.0.0");
    default:
        return instance_fail(rt, CLI_EXIT_CLEANUP,
                             "failed to park the DDNS record at 0.0.0.0");
    }
}

static void forget_bindings(instance_runtime *rt, const char *const *ids,
                            size_t count) {
    const char *store = rt->state != NULL ? state_known_hosts_path(rt->state) : "";

    for (size_t i = 0; i < count; i++) {
        if (rt->svc.kh_forget != NULL) {
            (void)rt->svc.kh_forget(store, ids[i]);
        }
        if (rt->state != NULL) {
            (void)state_binding_forget(rt->state, ids[i]);
        }
    }
}

/*
 * Resolve the infra stack's ArtifactBucketName once, if possible. Returns 0
 * with `out` filled, or a non-zero errno-style code (including ENOENT when the
 * stack, the output, or the CFN service itself is unavailable). Callers treat
 * any failure as "no bucket": log collection is skipped, termination proceeds.
 */
static int resolve_artifact_bucket(instance_runtime *rt, char *out,
                                   size_t cap) {
    libaws_cfn_stack_list stacks;
    char stack_name[INST_PROJECT_MAX + 16];
    const char *bucket;
    int rc;

    out[0] = '\0';
    if (rt->svc.libaws_cfn_describe_stacks == NULL) {
        return ENOENT;
    }
    if (snprintf(stack_name, sizeof stack_name, "%s-infra", rt->cfg.project) >=
        (int)sizeof stack_name) {
        return ENAMETOOLONG;
    }
    memset(&stacks, 0, sizeof stacks);
    rc = rt->svc.libaws_cfn_describe_stacks(rt->svc.cfn, rt->cfg.region, stack_name,
                                     &stacks);
    if (rc != 0 || stacks.count == 0) {
        libaws_cfn_stack_list_free(&stacks);
        return rc != 0 ? rc : ENOENT;
    }
    bucket = libaws_cfn_stack_output(&stacks.items[0], "ArtifactBucketName");
    if (bucket == NULL || bucket[0] == '\0') {
        libaws_cfn_stack_list_free(&stacks);
        return ENOENT;
    }
    snprintf(out, cap, "%s", bucket);
    libaws_cfn_stack_list_free(&stacks);
    return 0;
}

/*
 * Best-effort log collection for every id about to be terminated. Runs after
 * ids (and their public IPs) are captured and before TerminateInstances. A
 * missing collector is the test/back-compat path and skips silently; an
 * unresolvable artifact bucket warns and skips; any collection failure is
 * recorded in *collect_failed but never aborts or reorders termination.
 */
static void collect_logs_before_terminate(instance_runtime *rt,
                                          const char *const *ids,
                                          char ips[][LIBAWS_EC2_IP_MAX],
                                          size_t id_count,
                                          int *collect_failed) {
    char bucket[LIBAWS_CFN_OUTPUT_VALUE_MAX];

    if (id_count == 0 || rt->svc.logs_collect == NULL) {
        return;
    }
    if (resolve_artifact_bucket(rt, bucket, sizeof bucket) != 0) {
        instance_warn(rt,
                      "stackctl: warning: cannot resolve ArtifactBucketName; "
                      "skipping log collection\n");
        return;
    }
    for (size_t i = 0; i < id_count; i++) {
        logs_request req;
        logs_result res;
        int rc;

        memset(&req, 0, sizeof req);
        req.project = rt->cfg.project;
        req.region = rt->cfg.region;
        req.instance_id = ids[i];
        req.public_ip = ips[i];
        req.spec_json = rt->cfg.log_source_spec;
        req.trigger = "terminate";
        req.artifact_bucket = bucket;
        req.state_dir = rt->state != NULL ? state_dir(rt->state) : "";
        req.ssh_identity = rt->cfg.ssh_identity;
        req.known_hosts = rt->state != NULL
                              ? state_known_hosts_path(rt->state)
                              : "";
        req.ssh_user = rt->cfg.ssh_user;
        req.ssh_port = rt->cfg.ssh_port;
        req.deadline_sec = 120;
        req.max_bytes = 0;

        memset(&res, 0, sizeof res);
        rc = rt->svc.logs_collect(&req, NULL, rt->svc.s3, NULL, &res);
        if (rc == 0 && res.status == LOGS_STATUS_OK && res.s3_uri[0] != '\0') {
            /* stdout carries exactly one JSON document under --json. */
            if (!rt->json) {
                instance_out(rt, "logs: %s\n", res.s3_uri);
            }
            instance_audit(rt, "logs", ids[i], "collected");
        } else {
            instance_warn(rt,
                          "stackctl: warning: log collection for %s failed "
                          "(%s): %s\n",
                          ids[i], logs_status_name(res.status), res.error);
            *collect_failed = 1;
        }
    }
}

static void emit_result(instance_runtime *rt, const char *const *ids,
                        size_t count, bool parked) {
    if (rt->json) {
        instance_out(rt, "{\"verb\":\"terminate\",\"terminated\":[");
        for (size_t i = 0; i < count; i++) {
            instance_out(rt, "%s\"%s\"", i == 0 ? "" : ",", ids[i]);
        }
        instance_out(rt, "],\"parked\":%s}\n", parked ? "true" : "false");
        return;
    }
    if (count == 0) {
        instance_out(rt, "no matching instances\n");
    } else {
        instance_out(rt, "terminated:");
        for (size_t i = 0; i < count; i++) {
            instance_out(rt, " %s", ids[i]);
        }
        instance_out(rt, "\n");
    }
    if (parked) {
        instance_out(rt, "DDNS record parked at 0.0.0.0\n");
    }
}

int terminate_execute(instance_runtime *rt, const terminate_options *opts) {
    libaws_ec2_instance_list list;
    char id_storage[64][LIBAWS_EC2_INSTANCE_ID_MAX];
    const char *ids[64];
    size_t id_count = 0;
    char target_ip[LIBAWS_EC2_IP_MAX] = {0};
    char pair_ips[64][LIBAWS_EC2_IP_MAX];
    char record_ip[64] = {0};
    bool parked = false;
    int waiter_failed = 0;
    int collect_failed = 0;
    int rc;
    int exit_code;

    if (rt == NULL || opts == NULL) {
        return CLI_EXIT_USAGE;
    }
    if (rt->cfg.project[0] == '\0') {
        return instance_fail(rt, CLI_EXIT_USAGE, "missing project");
    }
    /* Identity guard: re-assert the project identity before TerminateInstances. */
    rc = instance_identity_guard(rt);
    if (rc != CLI_EXIT_OK) {
        return rc;
    }
    if (rt->svc.libaws_ec2_describe_instances == NULL ||
        rt->svc.libaws_ec2_terminate_instances == NULL ||
        rt->svc.libaws_ec2_wait_terminated == NULL) {
        return instance_fail(rt, CLI_EXIT_USAGE, "EC2 services unavailable");
    }

    instance_err(rt, "stackctl: resolving project instances\n");
    {
        const char *const project_values[] = {rt->cfg.project};
        libaws_ec2_filter filter = {"tag:Project", project_values, 1};

        memset(&list, 0, sizeof list);
        rc = rt->svc.libaws_ec2_describe_instances(rt->svc.ec2, &filter, 1, &list);
        if (rc != 0) {
            return instance_fail(rt, CLI_EXIT_AWS,
                                 "cannot describe project instances");
        }
    }

    if (opts->instance_id != NULL) {
        const libaws_ec2_instance *target =
            instance_find(&list, opts->instance_id);

        if (target == NULL ||
            libaws_ec2_instance_tag(target, "Project") == NULL ||
            strcmp(libaws_ec2_instance_tag(target, "Project"), rt->cfg.project) != 0) {
            libaws_ec2_instance_list_free(&list);
            return instance_fail(
                rt, CLI_EXIT_USAGE,
                "instance %s was not found or is not tagged Project=%s",
                opts->instance_id, rt->cfg.project);
        }
        if (!instance_state_terminable(target->state)) {
            char target_state[64];

            snprintf(target_state, sizeof target_state, "%s", target->state);
            libaws_ec2_instance_list_free(&list);
            return instance_fail(
                rt, CLI_EXIT_USAGE,
                "instance %s is %s; there is nothing to terminate",
                opts->instance_id,
                target_state[0] != '\0' ? target_state : "unknown");
        }
        snprintf(target_ip, sizeof target_ip, "%s", target->public_ip);
        snprintf(pair_ips[id_count], sizeof pair_ips[0], "%s",
                 target->public_ip);
        snprintf(id_storage[id_count], sizeof id_storage[0], "%s",
                 target->instance_id);
        ids[id_count] = id_storage[id_count];
        id_count++;
    } else {
        for (size_t i = 0; i < list.count && id_count < 64; i++) {
            if (instance_state_terminable(list.items[i].state)) {
                snprintf(pair_ips[id_count], sizeof pair_ips[0], "%s",
                         list.items[i].public_ip);
                snprintf(id_storage[id_count], sizeof id_storage[0], "%s",
                         list.items[i].instance_id);
                ids[id_count] = id_storage[id_count];
                id_count++;
            }
        }
    }
    libaws_ec2_instance_list_free(&list);

    collect_logs_before_terminate(rt, ids, pair_ips, id_count,
                                  &collect_failed);

    if (id_count > 0) {
        libaws_ec2_terminate_result terminated;
        int timed_out = 0;

        instance_err(rt, "stackctl: terminating %zu instance(s):", id_count);
        for (size_t i = 0; i < id_count; i++) {
            instance_err(rt, " %s", ids[i]);
        }
        instance_err(rt, "\n");
        memset(&terminated, 0, sizeof terminated);
        rc = rt->svc.libaws_ec2_terminate_instances(rt->svc.ec2, ids, id_count, 0,
                                             &terminated);
        libaws_ec2_terminate_result_free(&terminated);
        if (rc != 0) {
            return instance_fail(rt, CLI_EXIT_AWS,
                                 "failed to terminate instances");
        }
        rc = wait_terminated_with_progress(rt, ids, id_count, &timed_out);
        if (rc != 0) {
            instance_err(rt,
                         "stackctl: failed while waiting for termination; "
                         "parking DDNS and forgetting host keys anyway\n");
            waiter_failed = 1;
        } else if (timed_out != 0) {
            instance_err(rt,
                         "stackctl: timed out waiting for instances to "
                         "terminate after %ds; parking DDNS and forgetting "
                         "host keys anyway\n",
                         TERMINATE_WAIT_BUDGET_SEC);
            waiter_failed = 1;
        }
    } else {
        instance_err(rt, "stackctl: no matching instances to terminate\n");
    }

    /*
     * --instance-id parks only when the record still points at that instance's
     * IP; the sweep always parks (including zero matches). After a waiter
     * failure the instance is still going away server-side, so park and forget
     * best-effort even though the verb reports exit 5.
     */
    if (opts->instance_id != NULL) {
        int snap = instance_dns_snapshot(rt, record_ip, sizeof record_ip, NULL);

        if (snap == 0 && target_ip[0] != '\0' &&
            strcmp(record_ip, target_ip) == 0) {
            exit_code = park_record(rt);
            if (exit_code != CLI_EXIT_OK) {
                if (!waiter_failed) {
                    return exit_code;
                }
                instance_warn(rt,
                              "DDNS park did not complete after a waiter "
                              "failure");
            } else {
                parked = true;
            }
        } else if (snap != 0 && snap != ENOENT) {
            if (!waiter_failed) {
                return instance_fail(
                    rt, CLI_EXIT_CLEANUP,
                    "cannot read the DDNS record to decide whether to park");
            }
            instance_warn(rt, "cannot read the DDNS record to park it");
        }
    } else {
        exit_code = park_record(rt);
        if (exit_code != CLI_EXIT_OK) {
            if (!waiter_failed) {
                return exit_code;
            }
            instance_warn(rt,
                          "DDNS park did not complete after a waiter failure");
        } else {
            parked = instance_ddns_configured(rt);
        }
    }

    forget_bindings(rt, ids, id_count);
    emit_result(rt, ids, id_count, parked);
    instance_audit(rt, "terminate", opts->instance_id != NULL
                                        ? opts->instance_id
                                        : "<sweep>",
                   waiter_failed ? "cleanup-incomplete" : "success");
    return (waiter_failed || collect_failed) ? CLI_EXIT_CLEANUP : CLI_EXIT_OK;
}

/* ------------------------------------------------------------------------- */
/* Production entry point                                                    */
/* ------------------------------------------------------------------------- */

int cli_cmd_terminate(cli_ctx *ctx) {
    instance_services svc;
    instance_runtime rt;
    terminate_options opts;
    cli_args args;
    int rc;

    if (ctx == NULL) {
        return CLI_EXIT_USAGE;
    }
    rc = cli_reject_verb_for_site(
        cli_ctx_config(ctx), "terminate",
        "site projects have no EC2 instance to terminate");
    if (rc != CLI_EXIT_OK) {
        return rc;
    }
    rc = cli_ctx_parse_args(ctx, terminate_option_specs, terminate_option_count,
                            &args);
    if (rc != 0) {
        return cli_fail(ctx, CLI_EXIT_USAGE, "invalid terminate arguments");
    }
    opts.instance_id = cli_args_value(&args, "instance-id");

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
    rc = terminate_execute(&rt, &opts);
    instance_services_close(&svc);
    cli_args_free(&args);
    return rc;
}
