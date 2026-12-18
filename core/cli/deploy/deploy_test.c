/*
 * deploy_test.c — orchestration tests for `stackctl deploy`.
 *
 * Exercises the provenance -> freshness -> AMI preflight -> publish -> CFN
 * change-set pipeline, rollback of an existing tag, idempotency, confirmation
 * and failure mapping. All external stages are injected; no git/bazel/AWS.
 */

#include "deploy_internal.h"

#include "libaws/internal/s3_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "yyjson.h"

static int failures;

#define TEST_TAG "v1.2.3"
#define TEST_COMMIT "0123456789abcdef0123456789abcdef01234567"

#define CHECK(cond, label)                                                     \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, label);   \
            failures++;                                                        \
        }                                                                      \
    } while (0)

enum trace_tag {
    TRACE_PROVENANCE = 1,
    TRACE_TEMPLATE,
    TRACE_FRESHNESS,
    TRACE_BUCKET,
    TRACE_AMI_RESOLVE,
    TRACE_AMI_EXISTS,
    TRACE_RELEASE_EXISTS,
    TRACE_VERIFY,
    TRACE_PUBLISH,
    TRACE_AWS_INIT,
    TRACE_IDENTITY,
    TRACE_CFN_CREATE,
    TRACE_DESCRIBE,
    TRACE_CREATE_CS,
    TRACE_WAIT_CS,
    TRACE_DESC_CS,
    TRACE_EXECUTE,
    TRACE_WAIT_STACK,
    TRACE_DELETE_CS,
    TRACE_DELETE_STACK,
    TRACE_LIVE,
    TRACE_PRUNE,
    TRACE_RELEASE_FILES,
    TRACE_PLUGIN
};

typedef struct fake {
    int trace[96];
    int trace_count;

    int provenance_rc;
    int provenance_calls;
    int last_allow_dirty;
    int preflight_local_rc;
    int preflight_publish_rc;
    int preflight_local_calls;
    int preflight_publish_calls;
    char provenance_tag[64];
    char provenance_commit[65];
    int freshness_rc;
    int bucket_rc;
    int ami_resolve_rc;
    char ami_value[64];
    int ami_found;
    int rel_exists;
    int rel_exists_rc;
    int verify_rc;
    char verify_sha[65];
    int publish_rc;
    char publish_sha[65];
    int live_count;
    int live_rc;
    int prune_rc;
    int prune_calls;
    int prune_all_unverifiable;
    int prune_unverifiable_swept;
    FILE *prune_err;
    int identity_rc;
    int identity_calls;
    char prune_pinned[128];
    char prune_previous[128];
    char prune_uploaded[128];
    int list_releases_rc;
    int list_releases_calls;
    char available_releases[256];

    int release_files_rc;
    char release_files[4096];
    int plugin_rc;
    int plugin_calls;
    int plugin_dry_run;
    char plugin_repo_root[512];
    char plugin_bazel_command[256];
    char plugin_release_config[128];
    char plugin_label[256];
    char plugin_tag[128];
    char plugin_commit[128];
    char plugin_region[128];
    char plugin_project[128];
    char plugin_config_dir[512];
    char plugin_release_files[4096];
    char plugin_distribution_id[256];
    char plugin_distribution_domain[256];
    char plugin_site_bucket[256];
    char plugin_video_bucket[256];
    size_t output_count;
    char output_keys[8][128];
    char output_values[8][512];
    size_t old_tag_count;
    char old_tag_keys[4][128];
    char old_tag_values[4][257];
    int flip_stack_on_execute;

    int stack_present;
    libaws_cfn_stack_status status;
    int describe_rc;
    int create_rc;
    int wait_cs_rc;
    int wait_cs_no_changes;
    int describe_cs_rc;
    int change_count;
    int execute_rc;
    int wait_stack_rc;
    int delete_cs_rc;
    int delete_stack_rc;

    int published_count;
    int verified_count;
    int executed;
    int deleted_change_sets;
    int deleted_stacks;

    int read_templates;
    int last_type;
    unsigned last_caps;
    char last_stack[128];
    char last_template[512];
    size_t last_param_count;
    char params[48][128];
    char param_values[48][256];
    size_t last_tag_count;
    char tag_keys[8][128];
    char tag_values[8][256];

    /* Per-type capture so a bootstrap run can assert both change sets. */
    size_t create_param_count;
    char create_params[48][128];
    char create_param_values[48][256];
    size_t create_tag_count;
    size_t update_param_count;
    char update_params[48][128];
    char update_param_values[48][256];
    size_t update_tag_count;

    size_t old_param_count;
    char old_param_keys[8][64];
    char old_param_values[8][128];

    int confirm_calls;
    int confirm_result;
} fake;

static void trace(fake *f, int tag) {
    if (f->trace_count < (int)(sizeof(f->trace) / sizeof(f->trace[0]))) {
        f->trace[f->trace_count++] = tag;
    }
}

static int trace_index(const fake *f, int tag) {
    for (int i = 0; i < f->trace_count; i++) {
        if (f->trace[i] == tag) {
            return i;
        }
    }
    return -1;
}

/* Index of the `nth` (1-based) occurrence of `tag`, or -1. */
static int trace_nth_index(const fake *f, int tag, int nth) {
    for (int i = 0; i < f->trace_count; i++) {
        if (f->trace[i] == tag) {
            if (--nth == 0) {
                return i;
            }
        }
    }
    return -1;
}

static int trace_count_tag(const fake *f, int tag) {
    int count = 0;

    for (int i = 0; i < f->trace_count; i++) {
        if (f->trace[i] == tag) {
            count++;
        }
    }
    return count;
}

static const char *tag_value(const fake *f, const char *key) {
    for (size_t i = 0; i < f->last_tag_count; i++) {
        if (strcmp(f->tag_keys[i], key) == 0) {
            return f->tag_values[i];
        }
    }
    return NULL;
}

static void check_release_tags(const fake *f, const char *tag,
                               const char *sha) {
    const char *tagged = tag_value(f, "stackctl:release-tag");
    const char *sha_tagged = tag_value(f, "stackctl:release-sha");

    CHECK(tagged != NULL && strcmp(tagged, tag) == 0,
          "stack tagged with stackctl:release-tag");
    CHECK(sha_tagged != NULL && strcmp(sha_tagged, sha) == 0,
          "stack tagged with stackctl:release-sha");
}

static const char *fake_param_value(const fake *f, const char *key) {
    for (size_t i = 0; i < f->last_param_count; i++) {
        if (strcmp(f->params[i], key) == 0) {
            return f->param_values[i];
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Fakes                                                                     */
/* ------------------------------------------------------------------------- */

static int fake_preflight_local(void *ud, const char *repo_root,
                                const char *bazel, int require_git,
                                int require_bazel) {
    fake *f = ud;

    (void)repo_root;
    (void)bazel;
    (void)require_git;
    (void)require_bazel;
    f->preflight_local_calls++;
    return f->preflight_local_rc;
}

static int fake_preflight_publish(void *ud, const char *repo_root,
                                  const char *targets) {
    fake *f = ud;

    (void)repo_root;
    (void)targets;
    f->preflight_publish_calls++;
    return f->preflight_publish_rc;
}

static int fake_provenance(void *ud, const char *repo_root, int allow_dirty,
                           char *tag, size_t tag_cap, char *commit,
                           size_t commit_cap) {
    fake *f = ud;

    (void)repo_root;
    f->provenance_calls++;
    f->last_allow_dirty = allow_dirty;
    trace(f, TRACE_PROVENANCE);
    if (f->provenance_rc != 0) {
        return f->provenance_rc;
    }
    snprintf(tag, tag_cap, "%s", f->provenance_tag);
    snprintf(commit, commit_cap, "%s", f->provenance_commit);
    return 0;
}

static int fake_freshness(void *ud, const char *repo_root, const char *targets) {
    fake *f = ud;

    (void)repo_root;
    (void)targets;
    trace(f, TRACE_FRESHNESS);
    return f->freshness_rc;
}

static int fake_bucket(void *ud, const char *project, const char *region,
                       char *out, size_t cap) {
    fake *f = ud;

    (void)project;
    (void)region;
    trace(f, TRACE_BUCKET);
    snprintf(out, cap, "demo-artifacts-123456789012-us-east-1");
    return f->bucket_rc;
}

static int fake_resolve_ami(void *ud, const stackctl_config *cfg,
                            const char *region, const char *arch, char *out,
                            size_t cap) {
    fake *f = ud;

    (void)cfg;
    (void)region;
    (void)arch;
    trace(f, TRACE_AMI_RESOLVE);
    if (f->ami_resolve_rc != 0) {
        return f->ami_resolve_rc;
    }
    snprintf(out, cap, "%s", f->ami_value[0] != '\0' ? f->ami_value : "ami-ok");
    return 0;
}

static int fake_ami_exists(void *ud, const char *region, const char *ami,
                           int *found) {
    fake *f = ud;

    (void)region;
    (void)ami;
    trace(f, TRACE_AMI_EXISTS);
    *found = f->ami_found;
    return 0;
}

static int fake_release_exists(void *ud, const char *bucket, const char *tag,
                               int *exists) {
    fake *f = ud;

    (void)bucket;
    (void)tag;
    trace(f, TRACE_RELEASE_EXISTS);
    if (f->rel_exists_rc != 0) {
        return f->rel_exists_rc;
    }
    *exists = f->rel_exists;
    return 0;
}

static int fake_verify(void *ud, const char *bucket, const char *tag,
                       char *sha_out, size_t cap) {
    fake *f = ud;

    (void)bucket;
    (void)tag;
    trace(f, TRACE_VERIFY);
    f->verified_count++;
    if (f->verify_rc != 0) {
        return f->verify_rc;
    }
    snprintf(sha_out, cap, "%s", f->verify_sha);
    return 0;
}

static int fake_publish(void *ud, const char *bucket, const char *tag,
                        const char *repo_root, const char *targets,
                        char *sha_out, size_t cap) {
    fake *f = ud;

    (void)bucket;
    (void)tag;
    (void)repo_root;
    (void)targets;
    trace(f, TRACE_PUBLISH);
    f->published_count++;
    if (f->publish_rc != 0) {
        return f->publish_rc;
    }
    snprintf(sha_out, cap, "%s", f->publish_sha);
    return 0;
}

static int fake_count_live(void *ud, const char *region, int *count) {
    fake *f = ud;

    (void)region;
    trace(f, TRACE_LIVE);
    *count = f->live_count;
    return f->live_rc;
}

static int fake_prune(void *ud, const char *bucket, const char *pinned,
                      const char *previous, const char *just_uploaded) {
    fake *f = ud;

    (void)bucket;
    trace(f, TRACE_PRUNE);
    f->prune_calls++;
    snprintf(f->prune_pinned, sizeof(f->prune_pinned), "%s",
             pinned != NULL ? pinned : "");
    snprintf(f->prune_previous, sizeof(f->prune_previous), "%s",
             previous != NULL ? previous : "");
    snprintf(f->prune_uploaded, sizeof(f->prune_uploaded), "%s",
             just_uploaded != NULL ? just_uploaded : "");
    /* prune_all_unverifiable models a sweep where every candidate failed cheap
     * verification: production keeps them all, warns per tag, prints a summary
     * and returns success. */
    if (f->prune_all_unverifiable != 0) {
        f->prune_unverifiable_swept++;
        if (f->prune_err != NULL) {
            fprintf(f->prune_err,
                    "warning: release %s kept: unverifiable (verification "
                    "failed)\n",
                    just_uploaded != NULL ? just_uploaded : "candidate");
            fprintf(f->prune_err, "1 release(s) kept: unverifiable\n");
        }
    }
    return f->prune_rc;
}

static int fake_list_releases(void *ud, const char *bucket, char *out,
                              size_t cap) {
    fake *f = ud;

    (void)bucket;
    f->list_releases_calls++;
    if (f->list_releases_rc != 0) {
        return f->list_releases_rc;
    }
    snprintf(out, cap, "%s", f->available_releases);
    return 0;
}

static int fake_resolve_release_files(void *ud, const char *repo_root,
                                      const char *targets, char **paths_out) {
    fake *f = ud;

    (void)repo_root;
    (void)targets;
    trace(f, TRACE_RELEASE_FILES);
    if (f->release_files_rc != 0) {
        return f->release_files_rc;
    }
    *paths_out = strdup(f->release_files);
    return *paths_out != NULL ? 0 : ENOMEM;
}

static int fake_run_deploy_plugin(void *ud,
                                  const deploy_plugin_invocation *inv) {
    fake *f = ud;

    trace(f, TRACE_PLUGIN);
    f->plugin_calls++;
    f->plugin_dry_run = inv->dry_run;
    snprintf(f->plugin_repo_root, sizeof(f->plugin_repo_root), "%s",
             inv->repo_root != NULL ? inv->repo_root : "");
    snprintf(f->plugin_bazel_command, sizeof(f->plugin_bazel_command), "%s",
             inv->bazel_command != NULL ? inv->bazel_command : "");
    snprintf(f->plugin_release_config, sizeof(f->plugin_release_config), "%s",
             inv->release_config != NULL ? inv->release_config : "");
    snprintf(f->plugin_label, sizeof(f->plugin_label), "%s",
             inv->plugin_label != NULL ? inv->plugin_label : "");
    snprintf(f->plugin_tag, sizeof(f->plugin_tag), "%s",
             inv->tag != NULL ? inv->tag : "");
    snprintf(f->plugin_commit, sizeof(f->plugin_commit), "%s",
             inv->commit != NULL ? inv->commit : "");
    snprintf(f->plugin_region, sizeof(f->plugin_region), "%s",
             inv->region != NULL ? inv->region : "");
    snprintf(f->plugin_project, sizeof(f->plugin_project), "%s",
             inv->project != NULL ? inv->project : "");
    snprintf(f->plugin_config_dir, sizeof(f->plugin_config_dir), "%s",
             inv->config_dir != NULL ? inv->config_dir : "");
    snprintf(f->plugin_release_files, sizeof(f->plugin_release_files), "%s",
             inv->release_files != NULL ? inv->release_files : "");
    snprintf(f->plugin_distribution_id, sizeof(f->plugin_distribution_id),
             "%s", inv->distribution_id != NULL ? inv->distribution_id : "");
    snprintf(f->plugin_distribution_domain,
             sizeof(f->plugin_distribution_domain), "%s",
             inv->distribution_domain != NULL ? inv->distribution_domain : "");
    snprintf(f->plugin_site_bucket, sizeof(f->plugin_site_bucket), "%s",
             inv->site_bucket != NULL ? inv->site_bucket : "");
    snprintf(f->plugin_video_bucket, sizeof(f->plugin_video_bucket), "%s",
             inv->video_bucket != NULL ? inv->video_bucket : "");
    return f->plugin_rc;
}

static int fake_read_template_path(void *ud, const char *path,
                                   char **body_out) {
    fake *f = ud;
    FILE *file;
    long size;
    char *body;

    trace(f, TRACE_TEMPLATE);
    file = fopen(path, "rb");
    if (file == NULL) {
        return errno != 0 ? errno : ENOENT;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return EIO;
    }
    size = ftell(file);
    if (size < 0) {
        fclose(file);
        return EIO;
    }
    rewind(file);
    body = malloc((size_t)size + 1);
    if (body == NULL) {
        fclose(file);
        return ENOMEM;
    }
    if (fread(body, 1, (size_t)size, file) != (size_t)size) {
        free(body);
        fclose(file);
        return EIO;
    }
    fclose(file);
    body[size] = '\0';
    *body_out = body;
    return 0;
}

static int fake_aws_init(void *ud, const char *profile, libaws_ctx **out) {
    fake *f = ud;

    (void)profile;
    trace(f, TRACE_AWS_INIT);
    *out = (libaws_ctx *)f;
    return 0;
}

static void fake_aws_free(void *ud, libaws_ctx *aws) {
    (void)ud;
    (void)aws;
}

static int fake_assert_identity(void *ud, libaws_ctx *aws, const char *project) {
    fake *f = ud;

    (void)aws;
    (void)project;
    trace(f, TRACE_IDENTITY);
    f->identity_calls++;
    return f->identity_rc;
}

static int fake_cfn_create(void *ud, libaws_ctx *aws, libaws_cfn_client **out) {
    fake *f = ud;

    (void)aws;
    trace(f, TRACE_CFN_CREATE);
    *out = (libaws_cfn_client *)f;
    return 0;
}

static void fake_cfn_destroy(void *ud, libaws_cfn_client *client) {
    (void)ud;
    (void)client;
}

static int fake_describe(void *ud, libaws_cfn_client *client, const char *region,
                         const char *stack_name, libaws_cfn_stack_list *out) {
    fake *f = ud;

    (void)client;
    (void)region;
    trace(f, TRACE_DESCRIBE);
    if (f->describe_rc != 0) {
        return f->describe_rc;
    }
    if (!f->stack_present) {
        return ENOENT;
    }
    out->items = calloc(1, sizeof(*out->items));
    if (out->items == NULL) {
        return ENOMEM;
    }
    out->count = 1;
    snprintf(out->items[0].stack_name, sizeof(out->items[0].stack_name), "%s",
             stack_name);
    out->items[0].status = f->status;
    if (f->old_param_count > 0) {
        size_t n = f->old_param_count;

        out->items[0].parameters = calloc(n, sizeof(*out->items[0].parameters));
        if (out->items[0].parameters == NULL) {
            free(out->items);
            out->items = NULL;
            out->count = 0;
            return ENOMEM;
        }
        out->items[0].parameter_count = n;
        for (size_t i = 0; i < n; i++) {
            snprintf(out->items[0].parameters[i].key,
                     sizeof(out->items[0].parameters[i].key), "%s",
                     f->old_param_keys[i]);
            snprintf(out->items[0].parameters[i].value,
                     sizeof(out->items[0].parameters[i].value), "%s",
                     f->old_param_values[i]);
        }
    }
    if (f->output_count > 0) {
        size_t n = f->output_count;

        out->items[0].outputs = calloc(n, sizeof(*out->items[0].outputs));
        if (out->items[0].outputs == NULL) {
            free(out->items[0].parameters);
            free(out->items);
            out->items = NULL;
            out->count = 0;
            return ENOMEM;
        }
        out->items[0].output_count = n;
        for (size_t i = 0; i < n && i < 8; i++) {
            snprintf(out->items[0].outputs[i].key,
                     sizeof(out->items[0].outputs[i].key), "%s",
                     f->output_keys[i]);
            snprintf(out->items[0].outputs[i].value,
                     sizeof(out->items[0].outputs[i].value), "%s",
                     f->output_values[i]);
        }
    }
    if (f->old_tag_count > 0) {
        size_t n = f->old_tag_count;

        out->items[0].tags = calloc(n, sizeof(*out->items[0].tags));
        if (out->items[0].tags == NULL) {
            free(out->items[0].parameters);
            free(out->items[0].outputs);
            free(out->items);
            out->items = NULL;
            out->count = 0;
            return ENOMEM;
        }
        out->items[0].tag_count = n;
        for (size_t i = 0; i < n && i < 4; i++) {
            snprintf(out->items[0].tags[i].key,
                     sizeof(out->items[0].tags[i].key), "%s",
                     f->old_tag_keys[i]);
            snprintf(out->items[0].tags[i].value,
                     sizeof(out->items[0].tags[i].value), "%s",
                     f->old_tag_values[i]);
        }
    }
    return 0;
}

static void fake_stack_list_free(void *ud, libaws_cfn_stack_list *list) {
    (void)ud;
    if (list != NULL) {
        for (size_t i = 0; i < list->count; i++) {
            free(list->items[i].parameters);
            free(list->items[i].outputs);
            free(list->items[i].tags);
        }
        free(list->items);
        list->items = NULL;
        list->count = 0;
    }
}

static int fake_create_cs(void *ud, libaws_cfn_client *client, const char *region,
                          const libaws_cfn_change_set_spec *spec,
                          libaws_cfn_change_set_result *out) {
    fake *f = ud;

    (void)client;
    (void)region;
    trace(f, TRACE_CREATE_CS);
    f->last_type = (int)spec->type;
    f->last_caps = spec->capabilities;
    snprintf(f->last_stack, sizeof(f->last_stack), "%s", spec->stack_name);
    snprintf(f->last_template, sizeof(f->last_template), "%.*s", 511,
             spec->template_body != NULL ? spec->template_body : "");
    f->last_param_count = spec->parameter_count;
    for (size_t i = 0; i < spec->parameter_count && i < 16; i++) {
        snprintf(f->params[i], sizeof(f->params[i]), "%s",
                 spec->parameters[i].key);
        snprintf(f->param_values[i], sizeof(f->param_values[i]), "%s",
                 spec->parameters[i].value);
    }
    f->last_tag_count = spec->tag_count;
    for (size_t i = 0; i < spec->tag_count && i < 8; i++) {
        snprintf(f->tag_keys[i], sizeof(f->tag_keys[i]), "%s",
                 spec->tags[i].key);
        snprintf(f->tag_values[i], sizeof(f->tag_values[i]), "%s",
                 spec->tags[i].value);
    }

    if (spec->type == LIBAWS_CFN_CHANGE_SET_TYPE_CREATE) {
        f->create_param_count = spec->parameter_count;
        for (size_t i = 0; i < spec->parameter_count && i < 48; i++) {
            snprintf(f->create_params[i], sizeof(f->create_params[i]), "%s",
                     spec->parameters[i].key);
            snprintf(f->create_param_values[i],
                     sizeof(f->create_param_values[i]), "%s",
                     spec->parameters[i].value);
        }
        f->create_tag_count = spec->tag_count;
    } else {
        f->update_param_count = spec->parameter_count;
        for (size_t i = 0; i < spec->parameter_count && i < 48; i++) {
            snprintf(f->update_params[i], sizeof(f->update_params[i]), "%s",
                     spec->parameters[i].key);
            snprintf(f->update_param_values[i],
                     sizeof(f->update_param_values[i]), "%s",
                     spec->parameters[i].value);
        }
        f->update_tag_count = spec->tag_count;
    }
    snprintf(out->change_set_id, sizeof(out->change_set_id), "cs-1");
    return f->create_rc;
}

static int fake_wait_cs(void *ud, libaws_cfn_client *client, const char *region,
                        const char *stack, const char *cs, int attempts,
                        int interval, int *timed_out, int *no_changes) {
    fake *f = ud;

    (void)client;
    (void)region;
    (void)stack;
    (void)cs;
    (void)attempts;
    (void)interval;
    trace(f, TRACE_WAIT_CS);
    if (timed_out != NULL)
        *timed_out = 0;
    if (no_changes != NULL)
        *no_changes = f->wait_cs_no_changes;
    return f->wait_cs_rc;
}

static int fake_desc_cs(void *ud, libaws_cfn_client *client, const char *region,
                        const char *stack, const char *cs,
                        libaws_cfn_change_set *out) {
    fake *f = ud;

    (void)client;
    (void)region;
    (void)stack;
    (void)cs;
    trace(f, TRACE_DESC_CS);
    out->change_count = (size_t)f->change_count;
    out->execution_status = LIBAWS_CFN_CHANGE_SET_EXECUTION_AVAILABLE;
    return f->describe_cs_rc;
}

static void fake_change_set_free(void *ud, libaws_cfn_change_set *cs) {
    (void)ud;
    (void)cs;
}

static int fake_execute(void *ud, libaws_cfn_client *client, const char *region,
                        const char *stack, const char *cs) {
    fake *f = ud;

    (void)client;
    (void)region;
    (void)stack;
    (void)cs;
    trace(f, TRACE_EXECUTE);
    f->executed++;
    if (f->flip_stack_on_execute != 0 &&
        f->last_type == LIBAWS_CFN_CHANGE_SET_TYPE_CREATE) {
        f->stack_present = 1;
        f->status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    }
    return f->execute_rc;
}

static int fake_delete_cs(void *ud, libaws_cfn_client *client, const char *region,
                          const char *stack, const char *cs) {
    fake *f = ud;

    (void)client;
    (void)region;
    (void)stack;
    (void)cs;
    trace(f, TRACE_DELETE_CS);
    f->deleted_change_sets++;
    return f->delete_cs_rc;
}

static int fake_wait_stack(void *ud, libaws_cfn_client *client, const char *region,
                           const char *stack, libaws_cfn_wait_operation op,
                           int attempts, int interval, int *timed_out) {
    fake *f = ud;

    (void)client;
    (void)region;
    (void)stack;
    (void)op;
    (void)attempts;
    (void)interval;
    trace(f, TRACE_WAIT_STACK);
    if (timed_out != NULL)
        *timed_out = 0;
    return f->wait_stack_rc;
}

static int fake_delete_stack(void *ud, libaws_cfn_client *client, const char *region,
                             const char *stack) {
    fake *f = ud;

    (void)client;
    (void)region;
    (void)stack;
    trace(f, TRACE_DELETE_STACK);
    f->deleted_stacks++;
    return f->delete_stack_rc;
}

static deploy_ops fake_ops = {
    .preflight_local = fake_preflight_local,
    .preflight_publish = fake_preflight_publish,
    .git_provenance = fake_provenance,
    .freshness = fake_freshness,
    .resolve_bucket = fake_bucket,
    .resolve_ami = fake_resolve_ami,
    .ami_exists = fake_ami_exists,
    .release_exists = fake_release_exists,
    .verify_release = fake_verify,
    .publish_release = fake_publish,
    .count_live_instances = fake_count_live,
    .prune_releases = fake_prune,
    .list_releases = fake_list_releases,
    .aws_init = fake_aws_init,
    .aws_free = fake_aws_free,
    .assert_identity = fake_assert_identity,
    .cfn_create = fake_cfn_create,
    .cfn_destroy = fake_cfn_destroy,
    .describe_stacks = fake_describe,
    .stack_list_free = fake_stack_list_free,
    .create_change_set = fake_create_cs,
    .wait_change_set = fake_wait_cs,
    .describe_change_set = fake_desc_cs,
    .change_set_free = fake_change_set_free,
    .execute_change_set = fake_execute,
    .delete_change_set = fake_delete_cs,
    .wait_stack = fake_wait_stack,
    .delete_stack = fake_delete_stack,
    .resolve_release_files = fake_resolve_release_files,
    .run_deploy_plugin = fake_run_deploy_plugin,
};

/* Fake S3 transport for the production publish diagnostics test. */
typedef struct publish_transport {
    const char *fail_key; /* PUT path containing this key fails with 403 */
    int puts;
} publish_transport;

static int publish_transport_send(void *ud, const libaws_req *req,
                                  libaws_resp *resp) {
    publish_transport *t = ud;

    resp->status = 200;
    if (strcmp(req->method, "GET") == 0) {
        const char *body = "<ListBucketResult></ListBucketResult>";

        resp->body = strdup(body);
        resp->body_len = strlen(body);
        return 0;
    }
    if (strcmp(req->method, "PUT") == 0) {
        t->puts++;
        if (t->fail_key != NULL && strstr(req->path, t->fail_key) != NULL) {
            const char *body =
                "<Error><Code>AccessDenied</Code>"
                "<Message>Access Denied</Message></Error>";

            resp->status = 403;
            resp->body = strdup(body);
            resp->body_len = strlen(body);
        }
    }
    return 0;
}

/* Variant that exercises template loading; the base fake keeps the seam NULL
 * so the existing pipeline tests do not need a filesystem template. */
static deploy_ops configured_ops;

/* ------------------------------------------------------------------------- */
/* Fixture                                                                   */
/* ------------------------------------------------------------------------- */

static const char *base_env =
    "PROJECT=demo\n"
    "REGION=us-east-1\n"
    "ARCH=amd64\n"
    "SPOT_DEFAULT=false\n"
    "AMI_POLICY=pinned\n"
    "AMI_ID_AMD64=ami-0123456789abcdef0\n"
    "INSTANCE_TYPES_AMD64=g4dn.xlarge\n"
    "ROOT_VOLUME_SIZE=100\n"
    "KEY_NAME=demo-key\n"
    "SSH_IDENTITY=/home/operator/.ssh/demo\n"
    "BUCKET_MODULES=artifact,cert\n"
    "ENABLE_IMAGE_BUILDER=false\n"
    "SETUP_ENTRYPOINT=deploy.sh\n"
    "SSH_PORT=22\n"
    "OPERATOR_CIDR=203.0.113.0/24\n"
    "INGRESS_TCP=443\n"
    "INGRESS_UDP=\n"
    "RELEASE_TARGETS=//app:deploy.tar.gz\n"
    "ENABLE_CI_USER=true\n";

typedef struct fixture {
    char root[PATH_MAX];
    char config_dir[PATH_MAX];
} fixture;

static void mkdir_p(const char *path) {
    char buffer[PATH_MAX];
    size_t len;

    snprintf(buffer, sizeof(buffer), "%s", path);
    len = strlen(buffer);
    for (size_t i = 1; i < len; i++) {
        if (buffer[i] == '/') {
            buffer[i] = '\0';
            (void)mkdir(buffer, 0755);
            buffer[i] = '/';
        }
    }
    (void)mkdir(buffer, 0755);
}

static void write_text(const char *path, const char *text) {
    FILE *file = fopen(path, "w");

    if (file == NULL) {
        perror(path);
        exit(1);
    }
    fputs(text, file);
    fclose(file);
}

static void append_text(const char *path, const char *text) {
    FILE *file = fopen(path, "a");

    if (file == NULL) {
        perror(path);
        exit(1);
    }
    fputs(text, file);
    fclose(file);
}

static int count_substr(const char *text, const char *needle) {
    int count = 0;
    size_t len = strlen(needle);

    while (text != NULL && (text = strstr(text, needle)) != NULL) {
        count++;
        text += len;
    }
    return count;
}

static char *read_text_file(const char *path) {
    FILE *file = fopen(path, "rb");
    long size;
    char *body;

    if (file == NULL) {
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    size = ftell(file);
    if (size < 0) {
        fclose(file);
        return NULL;
    }
    rewind(file);
    body = malloc((size_t)size + 1);
    if (body == NULL) {
        fclose(file);
        return NULL;
    }
    if (fread(body, 1, (size_t)size, file) != (size_t)size) {
        free(body);
        fclose(file);
        return NULL;
    }
    fclose(file);
    body[size] = '\0';
    return body;
}

static char *read_runfile(const char *relative) {
    const char *srcdir = getenv("TEST_SRCDIR");
    const char *workspace = getenv("TEST_WORKSPACE");
    char path[PATH_MAX];

    if (srcdir == NULL || workspace == NULL) {
        return NULL;
    }
    snprintf(path, sizeof(path), "%s/%s/%s", srcdir, workspace, relative);
    return read_text_file(path);
}

static void fixture_install_canonical(fixture *fx) {
    char path[PATH_MAX];
    char *text = read_runfile("deploy/stackctl-infra.yaml");

    if (text == NULL) {
        fprintf(stderr, "cannot load the canonical infra template\n");
        exit(1);
    }
    snprintf(path, sizeof(path), "%s/deploy/stackctl-infra.yaml", fx->root);
    write_text(path, text);
    free(text);
}

static void fixture_install_override(fixture *fx, const char *relative,
                                     const char *runfile_relative,
                                     const char *prefix) {
    char path[PATH_MAX];
    char *text = read_runfile(runfile_relative);
    char *body;

    if (text == NULL) {
        fprintf(stderr, "cannot load fixture %s\n", runfile_relative);
        exit(1);
    }
    snprintf(path, sizeof(path), "%s/%s", fx->root, relative);
    body = malloc((prefix != NULL ? strlen(prefix) : 0) + strlen(text) + 1);
    if (body == NULL) {
        exit(1);
    }
    body[0] = '\0';
    if (prefix != NULL) {
        strcpy(body, prefix);
    }
    strcat(body, text);
    write_text(path, body);
    free(body);
    free(text);
}

static void fixture_append_env(fixture *fx, const char *line) {
    char path[PATH_MAX];

    snprintf(path, sizeof(path), "%s/.env", fx->config_dir);
    append_text(path, line);
}

static void fixture_write_env(fixture *fx, const char *text) {
    char path[PATH_MAX];

    snprintf(path, sizeof(path), "%s/.env", fx->config_dir);
    write_text(path, text);
}

/* Rewrite the fixture .env with custom ingress lists, builder flag, extras. */
static void fixture_write_env_custom_builder(fixture *fx, const char *tcp,
                                             const char *udp,
                                             const char *builder,
                                             const char *extra) {
    char text[4096];

    snprintf(text, sizeof(text),
             "PROJECT=demo\n"
             "REGION=us-east-1\n"
             "ARCH=amd64\n"
             "SPOT_DEFAULT=false\n"
             "AMI_POLICY=pinned\n"
             "AMI_ID_AMD64=ami-0123456789abcdef0\n"
             "INSTANCE_TYPES_AMD64=g4dn.xlarge\n"
             "ROOT_VOLUME_SIZE=100\n"
             "KEY_NAME=demo-key\n"
             "SSH_IDENTITY=/home/operator/.ssh/demo\n"
             "BUCKET_MODULES=artifact,cert\n"
             "ENABLE_IMAGE_BUILDER=%s\n"
             "SETUP_ENTRYPOINT=deploy.sh\n"
             "SSH_PORT=22\n"
             "OPERATOR_CIDR=203.0.113.0/24\n"
             "INGRESS_TCP=%s\n"
             "INGRESS_UDP=%s\n"
             "RELEASE_TARGETS=//app:deploy.tar.gz\n"
             "ENABLE_CI_USER=true\n"
             "%s",
             builder, tcp, udp, extra != NULL ? extra : "");
    fixture_write_env(fx, text);
}

/* Rewrite the fixture .env with custom ingress lists and extra lines. */
static void fixture_write_env_custom(fixture *fx, const char *tcp,
                                     const char *udp, const char *extra) {
    fixture_write_env_custom_builder(fx, tcp, udp, "false", extra);
}

static void fixture_write_site_env(fixture *fx) {
    fixture_write_env(
        fx,
        "PROJECT=demo\n"
        "REGION=us-east-1\n"
        "PROJECT_KIND=site\n"
        "DOMAIN_NAMES=example.com,www.example.com\n"
        "CERTIFICATE_ARN=arn:aws:acm:us-east-1:123456789012:certificate/abc\n"
        "RELEASE_TARGETS=//site:site.tar.gz\n"
        "DEPLOY_PLUGIN=//tools/site_deploy:site_deploy\n");
}

/* Install the site infra template as the consumer's deploy/stackctl-infra.yaml
 * and create one built release file for the plugin/manifest seam. */
static void fixture_install_site(fixture *fx, char *release_path,
                                 size_t release_cap) {
    fixture_install_override(fx, "deploy/stackctl-infra.yaml",
                             "deploy/stackctl-site-infra.yaml", NULL);
    fixture_write_site_env(fx);
    snprintf(release_path, release_cap, "%s/site.tar.gz", fx->root);
    write_text(release_path, "site release payload\n");
}

static void fake_set_site_outputs(fake *f) {
    f->output_count = 4;
    snprintf(f->output_keys[0], sizeof(f->output_keys[0]), "DistributionId");
    snprintf(f->output_values[0], sizeof(f->output_values[0]), "EDIST123");
    snprintf(f->output_keys[1], sizeof(f->output_keys[1]),
             "DistributionDomainName");
    snprintf(f->output_values[1], sizeof(f->output_values[1]),
             "d111111abcdef8.cloudfront.net");
    snprintf(f->output_keys[2], sizeof(f->output_keys[2]), "SiteBucketName");
    snprintf(f->output_values[2], sizeof(f->output_values[2]),
             "example.com");
    snprintf(f->output_keys[3], sizeof(f->output_keys[3]), "VideoBucketName");
    snprintf(f->output_values[3], sizeof(f->output_values[3]),
             "example.com-video");
}

static void fake_set_prior_release_tags(fake *f, const char *tag,
                                        const char *sha) {
    f->old_tag_count = 2;
    snprintf(f->old_tag_keys[0], sizeof(f->old_tag_keys[0]),
             "stackctl:release-tag");
    snprintf(f->old_tag_values[0], sizeof(f->old_tag_values[0]), "%s", tag);
    snprintf(f->old_tag_keys[1], sizeof(f->old_tag_keys[1]),
             "stackctl:release-sha");
    snprintf(f->old_tag_values[1], sizeof(f->old_tag_values[1]), "%s", sha);
}

static int is_sha256_hex(const char *value) {
    if (value == NULL || strlen(value) != 64) {
        return 0;
    }
    for (size_t i = 0; i < 64; i++) {
        char c = value[i];

        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return 0;
        }
    }
    return 1;
}

static void fixture_init(fixture *fx) {
    char template[] = "/tmp/stackctl-deploy-XXXXXX";
    char *root = mkdtemp(template);
    char path[PATH_MAX];

    memset(fx, 0, sizeof(*fx));
    if (root == NULL) {
        perror("mkdtemp");
        exit(1);
    }
    snprintf(fx->root, sizeof(fx->root), "%s", root);
    snprintf(fx->config_dir, sizeof(fx->config_dir), "%s/deploy/aws", fx->root);
    mkdir_p(fx->config_dir);
    snprintf(path, sizeof(path), "%s/MODULE.bazel", fx->root);
    write_text(path, "");
    snprintf(path, sizeof(path), "%s/.env", fx->config_dir);
    write_text(path, base_env);
}

static stackctl_config *load_config(const fixture *fx) {
    stackctl_config *cfg = NULL;

    if (config_load(fx->config_dir, 0, NULL, &cfg) != 0) {
        return NULL;
    }
    return cfg;
}

static int confirm_yes(void *ud, const char *prompt) {
    fake *f = ud;

    (void)prompt;
    f->confirm_calls++;
    return f->confirm_result;
}

static deploy_env make_env(fake *f, stackctl_config *cfg, fixture *fx) {
    deploy_env env = {0};

    env.cfg = cfg;
    env.config_dir = fx->config_dir;
    env.out = stdout;
    env.err = stderr;
    if (f->read_templates != 0) {
        configured_ops = fake_ops;
        configured_ops.read_template_path = fake_read_template_path;
        env.ops = &configured_ops;
    } else {
        env.ops = &fake_ops;
    }
    env.ops_ud = f;
    env.confirm = confirm_yes;
    env.confirm_ud = f;

    f->ami_found = 1;
    f->change_count = 1;
    f->confirm_result = CLI_CONFIRM_YES;
    snprintf(f->provenance_tag, sizeof(f->provenance_tag), "v1.2.3");
    snprintf(f->verify_sha, sizeof(f->verify_sha),
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    snprintf(f->publish_sha, sizeof(f->publish_sha),
             "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    return env;
}

/* ------------------------------------------------------------------------- */
/* Cases                                                                     */
/* ------------------------------------------------------------------------- */

static int stream_contains(FILE *stream, const char *needle) {
    char buffer[8192];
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

static void test_null_env(void) {
    CHECK(deploy_run(NULL) == CLI_EXIT_USAGE, "NULL env is usage");
}

static void test_provenance_failure(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.provenance_rc = CLI_EXIT_VERIFY;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_VERIFY, "provenance failure exits 3");
    CHECK(trace_index(&f, TRACE_FRESHNESS) < 0, "freshness not reached");
    CHECK(f.published_count == 0, "nothing published");
    config_free(cfg);
}

static void test_ambiguous_tag_is_usage(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.provenance_rc = CLI_EXIT_USAGE;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_USAGE, "ambiguous tag exits 1");
    config_free(cfg);
}

static void test_freshness_failure_is_6(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.freshness_rc = CLI_EXIT_FRESHNESS;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_FRESHNESS, "stale artifacts exit 6");
    CHECK(f.published_count == 0, "stale artifacts are not published");
    config_free(cfg);
}

static void test_skip_build_bypasses_freshness(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.freshness_rc = CLI_EXIT_FRESHNESS;
    env = make_env(&f, cfg, &fx);
    env.skip_build = 1;
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "skip-build proceeds");
    CHECK(trace_index(&f, TRACE_FRESHNESS) < 0, "freshness skipped");
    CHECK(f.published_count == 1, "still publishes");
    config_free(cfg);
}

static void test_ami_preflight_failure_is_usage(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.ami_found = 0;
    env = make_env(&f, cfg, &fx);
    f.ami_found = 0;
    CHECK(deploy_run(&env) == CLI_EXIT_USAGE, "missing AMI exits 1");
    CHECK(f.published_count == 0, "no publish after AMI preflight failure");
    CHECK(trace_index(&f, TRACE_DESCRIBE) < 0, "no stack mutation");
    config_free(cfg);
}

static void test_in_progress_stack_is_aws(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_IN_PROGRESS;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_AWS, "in-progress stack exits 2");
    CHECK(f.executed == 0, "nothing executed");
    config_free(cfg);
}

static void test_stack_state_recovery_guidance(void) {
    struct {
        libaws_cfn_stack_status status;
        const char *needle;
        const char *label;
    } cases[] = {
        {LIBAWS_CFN_STACK_STATUS_ROLLBACK_COMPLETE, "delete the stack",
         "ROLLBACK_COMPLETE names the delete-stack recovery"},
        {LIBAWS_CFN_STACK_STATUS_UPDATE_ROLLBACK_FAILED, "continue-update-rollback",
         "UPDATE_ROLLBACK_FAILED names continue-update-rollback"},
        {LIBAWS_CFN_STACK_STATUS_DELETE_FAILED, "DELETE_FAILED",
         "DELETE_FAILED names the failed stack state"},
    };

    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        fixture fx;
        fake f = {0};
        stackctl_config *cfg;
        deploy_env env;
        FILE *err;

        fixture_init(&fx);
        cfg = load_config(&fx);
        f.stack_present = 1;
        f.status = cases[i].status;
        env = make_env(&f, cfg, &fx);
        err = tmpfile();
        env.err = err;
        CHECK(deploy_run(&env) == CLI_EXIT_AWS, cases[i].label);
        CHECK(stream_contains(err, cases[i].needle), cases[i].label);
        CHECK(f.executed == 0, "no change-set execution on a bad stack state");
        if (err != NULL) {
            fclose(err);
        }
        config_free(cfg);
    }
}

static int params_contain(const char keys[48][128], size_t count,
                          const char *key, const char **value,
                          const char values[48][256]) {
    for (size_t i = 0; i < count; i++) {
        if (strcmp(keys[i], key) == 0) {
            if (value != NULL && values != NULL) {
                *value = values[i];
            }
            return 1;
        }
    }
    return 0;
}

static void test_first_deploy_bootstraps_then_records(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    const char *release_tag_value = NULL;
    const char *sha_value = NULL;
    int first_create;
    int first_execute;
    int first_wait;
    int second_create;
    int second_execute;
    int second_wait;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 0;
    f.change_count = 4;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "first deploy succeeds");
    CHECK(strcmp(env.tag, "v1.2.3") == 0, "HEAD tag resolved");
    CHECK(f.published_count == 1, "published once");

    /* Two change sets: bootstrap CREATE then recording UPDATE. */
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 2,
          "bootstrap and record change sets are created");
    first_create = trace_nth_index(&f, TRACE_CREATE_CS, 1);
    first_execute = trace_nth_index(&f, TRACE_EXECUTE, 1);
    first_wait = trace_nth_index(&f, TRACE_WAIT_STACK, 1);
    second_create = trace_nth_index(&f, TRACE_CREATE_CS, 2);
    second_execute = trace_nth_index(&f, TRACE_EXECUTE, 2);
    second_wait = trace_nth_index(&f, TRACE_WAIT_STACK, 2);
    CHECK(first_create >= 0 && first_create < first_execute,
          "bootstrap change set executes");
    CHECK(first_execute < first_wait,
          "bootstrap waits for stack create-complete");
    CHECK(first_wait < trace_index(&f, TRACE_PUBLISH),
          "publish happens after the artifact bucket exists");
    CHECK(trace_index(&f, TRACE_PUBLISH) < second_create,
          "recording change set follows publish");
    CHECK(second_create < second_execute && second_execute < second_wait,
          "record change set executes and waits");

    /* Bootstrap CREATE passes release identity explicitly EMPTY (CFN rejects
     * omitted params whose only Default is the empty string) and no tags. */
    CHECK(f.create_tag_count == 0, "bootstrap change set has no release tags");
    {
        const char *v = NULL;

        CHECK(params_contain(f.create_params, f.create_param_count, "ReleaseTag",
                             &v, f.create_param_values) && v != NULL &&
                  strcmp(v, "") == 0,
              "bootstrap change set passes ReleaseTag empty");
        CHECK(params_contain(f.create_params, f.create_param_count,
                             "ReleaseManifestSha256", &v, f.create_param_values) &&
                  v != NULL && strcmp(v, "") == 0,
              "bootstrap change set passes ReleaseManifestSha256 empty");
    }
    CHECK(params_contain(f.create_params, f.create_param_count, "AmiIdAmd64",
                         NULL, NULL),
          "bootstrap change set keeps the pinned AmiId");

    /* Recording UPDATE carries the release identity and tags. */
    CHECK(f.last_type == LIBAWS_CFN_CHANGE_SET_TYPE_UPDATE, "record change set is UPDATE");
    CHECK(params_contain(f.update_params, f.update_param_count, "ReleaseTag",
                         &release_tag_value, f.update_param_values) &&
              release_tag_value != NULL &&
              strcmp(release_tag_value, "v1.2.3") == 0,
          "record change set passes ReleaseTag");
    CHECK(params_contain(f.update_params, f.update_param_count,
                         "ReleaseManifestSha256", &sha_value,
                         f.update_param_values) &&
              sha_value != NULL && strcmp(sha_value, f.publish_sha) == 0,
          "record change set passes the published manifest sha");
    CHECK(f.update_tag_count == 2, "record change set tags the release");
    check_release_tags(&f, "v1.2.3", f.publish_sha);
    config_free(cfg);
}

static void test_update_tags_release_identity(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    f.rel_exists = 1;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "existing release update succeeds");
    CHECK(f.last_type == LIBAWS_CFN_CHANGE_SET_TYPE_UPDATE, "UPDATE change set");
    check_release_tags(&f, "v1.2.3", f.verify_sha);
    config_free(cfg);
}

static void test_rollback_existing_tag_skips_gates_and_publish(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    f.rel_exists = 1;
    env = make_env(&f, cfg, &fx);
    env.tag_arg = "v1.0.0";
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "rollback succeeds");
    CHECK(trace_index(&f, TRACE_PROVENANCE) < 0, "rollback skips provenance");
    CHECK(trace_index(&f, TRACE_FRESHNESS) < 0, "rollback skips freshness");
    CHECK(f.published_count == 0, "rollback never publishes");
    CHECK(f.verified_count == 1, "rollback verifies the manifest");
    CHECK(strcmp(env.tag, "v1.0.0") == 0, "rollback tag retained");
    CHECK(f.executed == 1, "stack update executed");
    check_release_tags(&f, "v1.0.0", f.verify_sha);
    config_free(cfg);
}

static void test_rollback_missing_tag_is_verify(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.rel_exists = 0;
    env = make_env(&f, cfg, &fx);
    env.tag_arg = "v1.0.0";
    CHECK(deploy_run(&env) == CLI_EXIT_VERIFY,
          "missing rollback tag exits 3");
    CHECK(f.published_count == 0, "no publish for a rollback");
    config_free(cfg);
}

static void test_existing_release_verify_failure_is_verify(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.rel_exists = 1;
    f.verify_rc = CLI_EXIT_VERIFY;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_VERIFY,
          "immutable-tag verification failure exits 3");
    CHECK(f.published_count == 0, "immutable tag never republished");
    config_free(cfg);
}

static void test_publish_failure_is_aws(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.publish_rc = EIO;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_AWS, "publish failure exits 2");
    /* First deploy creates the stack (and bucket) before publishing, so that
     * CREATE has executed; the recording change set must not run. */
    CHECK(f.executed == 1, "bootstrap CREATE executed before publish");
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 1,
          "no recording change set after publish failure");
    config_free(cfg);
}

static int write_capture_bazel_output(const char *path, const char *capture,
                                      const char *output);

static void test_publish_local_failure_is_freshness(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    f.change_count = 1;
    f.publish_rc = DEPLOY_PUBLISH_LOCAL_ERROR;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_FRESHNESS,
          "existing-stack local publish failure is a freshness error");
    CHECK(f.published_count == 1, "publish was attempted");
    config_free(cfg);
}

static void test_prod_publish_preflight_rejects_empty_set(void) {
    char template[] = "/tmp/stackctl-preflight-empty-XXXXXX";
    char *dir = mkdtemp(template);
    char bazel_path[PATH_MAX];
    char capture_path[PATH_MAX];
    char repo_root[PATH_MAX];
    FILE *err;
    int rc;

    CHECK(dir != NULL, "empty preflight fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(bazel_path, sizeof bazel_path, "%s/bazel", dir);
    snprintf(capture_path, sizeof capture_path, "%s/capture.txt", dir);
    snprintf(repo_root, sizeof repo_root, "%s/repo", dir);
    CHECK(mkdir(repo_root, 0700) == 0, "empty preflight repo root created");
    CHECK(write_capture_bazel_output(bazel_path, capture_path, "") == 0,
          "empty-output fake bazel writes");
    err = tmpfile();
    CHECK(err != NULL, "empty preflight stderr opens");
    if (err != NULL) {
        rc = deploy_prod_preflight_publish_for_test(
            repo_root, bazel_path, "//:tar", "release", err);
        CHECK(rc == CLI_EXIT_FRESHNESS,
              "an empty artifact set is rejected as stale/freshness");
        CHECK(stream_contains(err, "no release artifacts"),
              "empty-set diagnostic names the missing artifacts");
        fclose(err);
    }
    (void)unlink(capture_path);
    (void)unlink(bazel_path);
    (void)rmdir(repo_root);
    (void)rmdir(dir);
}

static void test_empty_change_set_skips_execute(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    f.rel_exists = 1;
    env = make_env(&f, cfg, &fx);
    f.change_count = 0;
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "empty change set succeeds");
    CHECK(f.executed == 0, "nothing executed");
    CHECK(f.confirm_calls == 0, "no prompt for an empty change set");
    CHECK(f.deleted_change_sets == 1, "change set deleted");
    config_free(cfg);
}

/* Re-deploying the same release against a conforming stack makes AWS report
 * the change set FAILED with the "didn't contain changes" reason. That is a
 * successful no-op, not an error. */
static void test_no_changes_redeploy_is_success(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    f.rel_exists = 1;
    f.wait_cs_no_changes = 1;
    f.change_count = 0;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK,
          "no-changes re-deploy is success");
    CHECK(f.executed == 0, "no-changes change set is never executed");
    CHECK(f.confirm_calls == 0, "no-changes change set skips the prompt");
    CHECK(f.deleted_change_sets == 1, "no-changes change set deleted");
    config_free(cfg);
}

static void test_dry_run_is_fully_dry(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    env = make_env(&f, cfg, &fx);
    env.dry_run = 1;
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "dry-run succeeds");
    CHECK(f.executed == 0, "dry-run never executes");
    CHECK(f.published_count == 0, "dry-run performs no S3 writes");
    CHECK(f.prune_calls == 0, "dry-run never prunes");
    CHECK(f.deleted_change_sets == 0, "dry-run deletes no change set");
    CHECK(trace_index(&f, TRACE_CREATE_CS) < 0,
          "dry-run creates no change set");
    CHECK(trace_index(&f, TRACE_IDENTITY) >= 0,
          "dry-run asserts identity before bailing");
    CHECK(f.identity_calls == 1, "identity asserted once");
    config_free(cfg);
}

/* F2: the strimserver draft maps to indexed TCP/UDP port+cidr parameters. */
static void test_ingress_indexed_params(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    fixture_write_env_custom(&fx, "4000", "9000", NULL);
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "strimserver ingress config loads");
    if (cfg == NULL) {
        return;
    }
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "ingress deploy succeeds");

    CHECK(fake_param_value(&f, "IngressTcpPort0") != NULL &&
              strcmp(fake_param_value(&f, "IngressTcpPort0"), "4000") == 0,
          "IngressTcpPort0=4000");
    CHECK(fake_param_value(&f, "IngressTcpCidr0") != NULL &&
              strcmp(fake_param_value(&f, "IngressTcpCidr0"), "0.0.0.0/0") == 0,
          "IngressTcpCidr0=0.0.0.0/0");
    CHECK(fake_param_value(&f, "IngressUdpPort0") != NULL &&
              strcmp(fake_param_value(&f, "IngressUdpPort0"), "9000") == 0,
          "IngressUdpPort0=9000");
    CHECK(fake_param_value(&f, "IngressUdpCidr0") != NULL &&
              strcmp(fake_param_value(&f, "IngressUdpCidr0"), "0.0.0.0/0") == 0,
          "IngressUdpCidr0=0.0.0.0/0");
    CHECK(fake_param_value(&f, "IngressTcpPort1") == NULL,
          "unused TCP slot is not passed");
    CHECK(fake_param_value(&f, "IngressUdpPort1") == NULL,
          "unused UDP slot is not passed");
    config_free(cfg);
}

/* F4: DDNS identity params are passed iff DDNS_HOST is configured. */
static void test_ddns_params(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    fixture_write_env_custom(&fx, "443", "", "DDNS_HOST=home\n"
                                            "DDNS_DOMAIN=example.com\n");
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "DDNS config loads");
    if (cfg == NULL) {
        return;
    }
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "DDNS deploy succeeds");
    CHECK(fake_param_value(&f, "DdnsHost") != NULL &&
              strcmp(fake_param_value(&f, "DdnsHost"), "home") == 0,
          "DdnsHost passed when configured");
    CHECK(fake_param_value(&f, "DdnsDomain") != NULL &&
              strcmp(fake_param_value(&f, "DdnsDomain"), "example.com") == 0,
          "DdnsDomain passed when configured");
    config_free(cfg);

    /* Unset: neither param is passed. */
    fixture fx2;
    fake f2 = {0};

    fixture_init(&fx2);
    cfg = load_config(&fx2);
    env = make_env(&f2, cfg, &fx2);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "no-DDNS deploy succeeds");
    CHECK(fake_param_value(&f2, "DdnsHost") == NULL,
          "DdnsHost absent when unset");
    CHECK(fake_param_value(&f2, "DdnsDomain") == NULL,
          "DdnsDomain absent when unset");
    config_free(cfg);
}

/* F10: EnableSpotAlerts is always passed; SpotAlertEmail only when on. */
static void test_spot_alert_params(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    /* Alerts on: both parameters, email carried through. */
    fixture_init(&fx);
    fixture_write_env_custom(&fx, "443", "",
                             "ENABLE_SPOT_ALERTS=true\n"
                             "SPOT_ALERT_EMAIL=ops@example.com\n");
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "spot-alert config loads");
    if (cfg == NULL) {
        return;
    }
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "spot-alert deploy succeeds");
    CHECK(fake_param_value(&f, "EnableSpotAlerts") != NULL &&
              strcmp(fake_param_value(&f, "EnableSpotAlerts"), "true") == 0,
          "EnableSpotAlerts=true when alerts are on");
    CHECK(fake_param_value(&f, "SpotAlertEmail") != NULL &&
              strcmp(fake_param_value(&f, "SpotAlertEmail"),
                     "ops@example.com") == 0,
          "SpotAlertEmail passed when alerts are on");
    config_free(cfg);

    /* Alerts off (default): EnableSpotAlerts=false, no email parameter. */
    {
        fixture fx2;
        fake f2 = {0};

        fixture_init(&fx2);
        cfg = load_config(&fx2);
        CHECK(cfg != NULL, "default spot-alert config loads");
        if (cfg == NULL) {
            return;
        }
        env = make_env(&f2, cfg, &fx2);
        CHECK(deploy_run(&env) == CLI_EXIT_OK, "no-alert deploy succeeds");
        CHECK(fake_param_value(&f2, "EnableSpotAlerts") != NULL &&
                  strcmp(fake_param_value(&f2, "EnableSpotAlerts"), "false") ==
                      0,
              "EnableSpotAlerts=false when alerts are off");
        CHECK(fake_param_value(&f2, "SpotAlertEmail") == NULL,
              "SpotAlertEmail absent when alerts are off");
        config_free(cfg);
    }
}

/* F11: ImageBuilderParentImage is required when the builder is on. */
static void test_image_builder_parent_image_param(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    fixture_write_env_custom_builder(&fx, "443", "", "true",
                                     "IMAGE_BUILDER_PARENT_IMAGE=ami-0198b63ccfac121e8\n");
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "builder-parent config loads");
    if (cfg == NULL) {
        return;
    }
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "builder-parent deploy succeeds");
    CHECK(fake_param_value(&f, "ImageBuilderParentImage") != NULL &&
              strcmp(fake_param_value(&f, "ImageBuilderParentImage"),
                     "ami-0198b63ccfac121e8") == 0,
          "ImageBuilderParentImage passed when set");
    config_free(cfg);

    /* Builder on without a parent fails closed at the config boundary. */
    {
        fixture fx2;

        fixture_init(&fx2);
        fixture_write_env_custom_builder(&fx2, "443", "", "true", NULL);
        cfg = load_config(&fx2);
        CHECK(cfg == NULL, "builder config without parent rejected");
        config_free(cfg);
    }

    /* Builder off: the parameter is omitted. */
    {
        fixture fx3;
        fake f3 = {0};

        fixture_init(&fx3);
        fixture_write_env_custom_builder(&fx3, "443", "", "false", NULL);
        cfg = load_config(&fx3);
        CHECK(cfg != NULL, "builder-off config loads");
        if (cfg == NULL) {
            return;
        }
        env = make_env(&f3, cfg, &fx3);
        CHECK(deploy_run(&env) == CLI_EXIT_OK, "builder-off deploy succeeds");
        CHECK(fake_param_value(&f3, "ImageBuilderParentImage") == NULL,
              "ImageBuilderParentImage absent when builder off");
        config_free(cfg);
    }
}

/* F3: identity guard runs before publish and blocks mismatches. */
static void test_identity_guard(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    /* Matching identity proceeds. */
    fixture_init(&fx);
    cfg = load_config(&fx);
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "matching identity proceeds");
    CHECK(f.identity_calls == 1, "identity asserted once");
    CHECK(trace_index(&f, TRACE_IDENTITY) >= 0 &&
              trace_index(&f, TRACE_IDENTITY) < trace_index(&f, TRACE_PUBLISH),
          "identity asserted before publish");
    config_free(cfg);

    /* Suffix mismatch aborts before any S3/CFN mutation with exit 3. */
    {
        fixture fx2;
        fake f2 = {0};

        fixture_init(&fx2);
        cfg = load_config(&fx2);
        env = make_env(&f2, cfg, &fx2);
        f2.identity_rc = CLI_EXIT_VERIFY;
        CHECK(deploy_run(&env) == CLI_EXIT_VERIFY,
              "identity mismatch exits 3");
        CHECK(f2.published_count == 0, "mismatch publishes nothing");
        CHECK(trace_index(&f2, TRACE_RELEASE_EXISTS) < 0,
              "mismatch aborts before S3 release checks");
        CHECK(trace_index(&f2, TRACE_CREATE_CS) < 0,
              "mismatch creates no change set");
        config_free(cfg);
    }

    /* STS failure maps to exit 2. */
    {
        fixture fx3;
        fake f3 = {0};

        fixture_init(&fx3);
        cfg = load_config(&fx3);
        env = make_env(&f3, cfg, &fx3);
        f3.identity_rc = CLI_EXIT_AWS;
        CHECK(deploy_run(&env) == CLI_EXIT_AWS, "STS failure exits 2");
        CHECK(f3.published_count == 0, "STS failure publishes nothing");
        config_free(cfg);
    }

    /* dry-run still asserts identity before bailing. */
    {
        fixture fx4;
        fake f4 = {0};

        fixture_init(&fx4);
        cfg = load_config(&fx4);
        env = make_env(&f4, cfg, &fx4);
        env.dry_run = 1;
        f4.identity_rc = CLI_EXIT_VERIFY;
        CHECK(deploy_run(&env) == CLI_EXIT_VERIFY,
              "dry-run still fails on identity mismatch");
        CHECK(f4.published_count == 0, "dry-run mismatch publishes nothing");
        CHECK(trace_index(&f4, TRACE_CREATE_CS) < 0,
              "dry-run mismatch creates no change set");
        config_free(cfg);
    }
}

static void test_decline_and_noninteractive(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    env = make_env(&f, cfg, &fx);
    f.confirm_result = CLI_CONFIRM_NO;
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "decline is not an error");
    CHECK(f.executed == 0, "decline never executes");
    CHECK(f.deleted_change_sets == 1, "decline deletes the change set");
    config_free(cfg);

    fixture_init(&fx);
    cfg = load_config(&fx);
    env = make_env(&f, cfg, &fx);
    f.confirm_result = CLI_CONFIRM_NONINTERACTIVE;
    CHECK(deploy_run(&env) == CLI_EXIT_USAGE,
          "non-TTY without --yes exits 1");
    CHECK(f.executed == 0, "non-interactive never executes");
    config_free(cfg);
}

static void test_execute_failure_is_aws(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.execute_rc = EIO;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_AWS, "execute failure exits 2");
    CHECK(trace_index(&f, TRACE_WAIT_STACK) < 0, "no wait after failure");
    config_free(cfg);
}

static void test_idempotent_redeploy_uses_existing_release(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.rel_exists = 0;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "first deploy publishes");
    CHECK(f.published_count == 1, "one publish");
    config_free(cfg);

    /* Second run sees the now-immutable tag and takes the verify path. */
    f.published_count = 0;
    f.verified_count = 0;
    f.rel_exists = 1;
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    f.change_count = 0;
    cfg = load_config(&fx);
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "second deploy is idempotent");
    CHECK(f.published_count == 0, "immutable tag is not republished");
    CHECK(f.verified_count == 1, "existing manifest verified");
    config_free(cfg);
}

/* ------------------------------------------------------------------------- */
/* Publish read-back, prune, immutability, escaping                          */
/* ------------------------------------------------------------------------- */

static void test_skip_build_against_immutable_tag_is_verify(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.rel_exists = 1;
    env = make_env(&f, cfg, &fx);
    env.skip_build = 1;
    CHECK(deploy_run(&env) == CLI_EXIT_VERIFY,
          "--skip-build against an immutable tag exits 3");
    CHECK(f.executed == 0, "no stack update");
    config_free(cfg);
}

static void test_publish_readback_before_record(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.rel_exists = 0;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "first release deploy succeeds");
    CHECK(trace_nth_index(&f, TRACE_CREATE_CS, 1) <
              trace_index(&f, TRACE_PUBLISH),
          "bootstrap stack precedes publish");
    CHECK(trace_index(&f, TRACE_PUBLISH) < trace_index(&f, TRACE_VERIFY),
          "publish read-back after upload");
    CHECK(trace_index(&f, TRACE_VERIFY) < trace_nth_index(&f, TRACE_CREATE_CS, 2),
          "read-back before recording on the stack");
    config_free(cfg);

    fixture_init(&fx);
    cfg = load_config(&fx);
    f = (fake){0};
    f.rel_exists = 0;
    f.verify_rc = CLI_EXIT_VERIFY;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_VERIFY,
          "read-back failure exits 3 before recording");
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 1,
          "bootstrap ran, but no recording change set after failed read-back");
    CHECK(f.executed == 1, "only the bootstrap change set executed");
    config_free(cfg);
}

static void test_prune_runs_after_execute(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.rel_exists = 0;
    env = make_env(&f, cfg, &fx);
    snprintf(env.previous_tag, sizeof(env.previous_tag), "v1.0.0");
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "deploy with prune succeeds");
    CHECK(f.prune_calls == 1, "prune runs once");
    CHECK(trace_index(&f, TRACE_WAIT_STACK) < trace_index(&f, TRACE_PRUNE),
          "prune after the stack update");
    CHECK(strcmp(f.prune_uploaded, "v1.2.3") == 0, "just-uploaded protected");
    CHECK(strcmp(f.prune_previous, "v1.0.0") == 0, "previous tag protected");
    config_free(cfg);
}

static void test_prune_selection(void) {
    deploy_release_entry entries[14];
    long long now = 1700000000;

    memset(entries, 0, sizeof(entries));
    for (int i = 0; i < 12; i++) {
        snprintf(entries[i].tag, sizeof(entries[i].tag), "v1.0.%d", i + 1);
        entries[i].manifest_epoch = 1000 + i;
    }
    /* entries[12] is old manifest-less garbage; [13] is recent garbage. */
    snprintf(entries[12].tag, sizeof(entries[12].tag), "v9.9.9");
    entries[12].newest_epoch = now - 90000;
    snprintf(entries[13].tag, sizeof(entries[13].tag), "v9.9.8");
    entries[13].newest_epoch = now - 60;

    CHECK(deploy_prune_mark(entries, 14, NULL, NULL, NULL, now) == 3,
          "keeps 10 newest + deletes one old garbage prefix");
    CHECK(entries[0].delete_me == 1 && entries[1].delete_me == 1,
          "two oldest releases pruned");
    CHECK(entries[2].delete_me == 0 && entries[11].delete_me == 0,
          "ten newest releases kept");
    CHECK(entries[12].delete_me == 1, "manifest-less garbage older than 24h");
    CHECK(entries[13].delete_me == 0, "recent garbage kept");

    memset(entries, 0, sizeof(entries));
    for (int i = 0; i < 12; i++) {
        snprintf(entries[i].tag, sizeof(entries[i].tag), "v1.0.%d", i + 1);
        entries[i].manifest_epoch = 1000 + i;
    }
    /* Protection wins even for an old release. */
    CHECK(deploy_prune_mark(entries, 12, "v1.0.1", "v1.0.2", "v1.0.3", now) ==
              0,
          "protected old releases are kept");
}

/* F7: verify-before-prune decisions are driven by a cheap-verify callback. */
typedef struct prune_verify_fake {
    const char *fail_tag; /* tag to fail, or NULL when rc drives the failure */
    int rc;               /* uniform failure code for every candidate */
    int calls;
} prune_verify_fake;

static int fake_cheap_verify(void *ud, const char *tag) {
    prune_verify_fake *v = ud;

    v->calls++;
    if (v->rc != 0) {
        return v->rc;
    }
    if (v->fail_tag != NULL && strcmp(tag, v->fail_tag) == 0) {
        return ENOENT;
    }
    return 0;
}

static void prune_entries_init(deploy_release_entry *entries, size_t count,
                               const char *prefix) {
    for (size_t i = 0; i < count; i++) {
        snprintf(entries[i].tag, sizeof(entries[i].tag), "%s%zu", prefix, i);
        entries[i].manifest_epoch = 1000 + (long long)i;
        entries[i].delete_me = 1;
    }
}

static void test_prune_verify_keeps_one_failure(void) {
    deploy_release_entry entries[3] = {0};
    deploy_prune_result result = {0};
    prune_verify_fake v = {.fail_tag = "v1.0.1"};
    FILE *err = tmpfile();
    size_t remaining;

    prune_entries_init(entries, 3, "v1.0.");
    remaining =
        deploy_prune_verify(entries, 3, DEPLOY_PRUNE_VERIFY_CAP,
                            fake_cheap_verify, &v, &result, err);
    CHECK(remaining == 2, "verified candidates remain deletable");
    CHECK(entries[0].delete_me == 1 && entries[2].delete_me == 1,
          "verified releases are pruned");
    CHECK(entries[1].delete_me == 0, "unverifiable release is kept");
    CHECK(result.candidates == 3 && result.verified == 2 &&
              result.kept_unverifiable == 1 && result.deferred == 0,
          "prune result counts one unverifiable candidate");
    CHECK(stream_contains(err, "v1.0.1"), "warning names the kept tag");
    CHECK(stream_contains(err, "kept"), "warning says the release was kept");
    CHECK(stream_contains(err, "kept: unverifiable"),
          "partial failure reports the unverifiable summary");
    if (err != NULL) {
        fclose(err);
    }
}

static void test_prune_verify_all_verifiable(void) {
    deploy_release_entry entries[3] = {0};
    deploy_prune_result result = {0};
    prune_verify_fake v = {0};
    FILE *err = tmpfile();
    size_t remaining;

    prune_entries_init(entries, 2, "v1.0.");
    /* A protected/unmarked entry must not be verified or counted. */
    snprintf(entries[2].tag, sizeof(entries[2].tag), "v9.9.9");
    remaining = deploy_prune_verify(entries, 3, DEPLOY_PRUNE_VERIFY_CAP,
                                    fake_cheap_verify, &v, &result, err);
    CHECK(remaining == 2, "all verifiable candidates are pruned");
    CHECK(entries[0].delete_me == 1 && entries[1].delete_me == 1,
          "verifiable releases stay marked");
    CHECK(entries[2].delete_me == 0, "unmarked entry is untouched");
    CHECK(result.candidates == 2 && result.verified == 2 &&
              result.kept_unverifiable == 0,
          "only marked candidates are verified");
    CHECK(v.calls == 2, "cheap verify called once per marked candidate");
    CHECK(!stream_contains(err, "unverifiable"),
          "no unverifiable summary on a clean sweep");
    if (err != NULL) {
        fclose(err);
    }
}

static void test_prune_verify_all_fail_keeps_everything(void) {
    deploy_release_entry entries[3] = {0};
    deploy_prune_result result = {0};
    prune_verify_fake v = {.rc = ENOENT};
    FILE *err = tmpfile();
    size_t remaining;

    prune_entries_init(entries, 3, "v1.0.");
    remaining = deploy_prune_verify(entries, 3, DEPLOY_PRUNE_VERIFY_CAP,
                                    fake_cheap_verify, &v, &result, err);
    CHECK(remaining == 0, "nothing is pruned when every candidate fails");
    CHECK(entries[0].delete_me == 0 && entries[1].delete_me == 0 &&
              entries[2].delete_me == 0,
          "every unverifiable release is kept");
    CHECK(result.verified == 0 && result.kept_unverifiable == 3,
          "all candidates counted unverifiable");
    CHECK(stream_contains(err, "kept: unverifiable"),
          "all-fail emits the kept-unverifiable summary");
    CHECK(stream_contains(err, "3 releases kept: unverifiable"),
          "all-fail uses the design wording naming the number kept");
    if (err != NULL) {
        fclose(err);
    }
}

static void test_prune_verify_caps_at_twenty(void) {
    deploy_release_entry entries[25] = {0};
    deploy_prune_result result = {0};
    prune_verify_fake v = {0};
    FILE *err = tmpfile();
    size_t remaining;

    prune_entries_init(entries, 25, "v1.0.");
    remaining = deploy_prune_verify(entries, 25, DEPLOY_PRUNE_VERIFY_CAP,
                                    fake_cheap_verify, &v, &result, err);
    CHECK(DEPLOY_PRUNE_VERIFY_CAP == 20, "verification cap is 20 per run");
    CHECK(v.calls == 20, "only twenty candidates are verified");
    CHECK(remaining == 20, "only verified candidates are pruned");
    CHECK(result.deferred == 5, "remainder is deferred");
    CHECK(entries[20].delete_me == 0 && entries[24].delete_me == 0,
          "deferred candidates are kept for the next run");
    CHECK(stream_contains(err, "deferred"), "deferral emits a summary line");
    if (err != NULL) {
        fclose(err);
    }
}

/* F7: a manifest with no member lines proves nothing and must not verify. */
static void test_cheap_verify_rejects_zero_member_manifest(void) {
    char empty[1] = "";
    char blank_lines[] = "\n\n";

    CHECK(deploy_cheap_verify_manifest_for_test("bucket", "v1.0.0", empty) ==
              CLI_EXIT_VERIFY,
          "empty manifest fails cheap verification");
    CHECK(deploy_cheap_verify_manifest_for_test("bucket", "v1.0.0",
                                                blank_lines) ==
              CLI_EXIT_VERIFY,
          "manifest with no member lines fails cheap verification");
}

static void test_manifest_line_sha_first(void) {
    char line[128];
    const char *sha =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

    CHECK(deploy_manifest_line(sha, "bundle.tar", line, sizeof(line)) == 0,
          "manifest line formats");
    CHECK(strcmp(line,
                 "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                 "aaaaaaaa  bundle.tar\n") == 0,
          "manifest is <sha>  <member>");
}

static void test_shell_quote_escapes(void) {
    char quoted[128];

    CHECK(deploy_shell_quote("/tmp/a'b c", quoted, sizeof(quoted)) == 0,
          "shell quote succeeds");
    CHECK(strcmp(quoted, "'/tmp/a'\\''b c'") == 0,
          "embedded single quote is escaped");
}

static void test_iso8601_parser(void) {
    long long epoch = 0;

    CHECK(deploy_iso8601_to_epoch("2024-01-02T03:04:05.000Z", &epoch) == 0,
          "S3 timestamp parses");
    CHECK(epoch > 1700000000, "timestamp is sane");
    CHECK(deploy_iso8601_to_epoch("not-a-date", &epoch) == EINVAL,
          "malformed timestamp rejected");
}

static void test_live_instance_count_queried(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.live_count = 2;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "deploy with live instances");
    CHECK(trace_index(&f, TRACE_LIVE) >= 0, "live count queried");
    CHECK(trace_index(&f, TRACE_LIVE) < trace_index(&f, TRACE_CREATE_CS),
          "live count before change-set preview");
    config_free(cfg);
}

static void put_param(libaws_cfn_parameter *p, const char *key, const char *value) {
    snprintf(p->key, sizeof(p->key), "%s", key);
    snprintf(p->value, sizeof(p->value), "%s", value);
}

static void test_param_diff_listing(void) {
    libaws_cfn_parameter old_params[3] = {0};
    libaws_cfn_parameter new_params[3] = {0};
    libaws_cfn_stack current = {0};
    char buf[1024];
    size_t got;
    size_t diffs;
    FILE *out;

    put_param(&old_params[0], "ProjectName", "demo");
    put_param(&old_params[1], "ReleaseTag", "v0.9.0");
    put_param(&old_params[2], "LegacyFlag", "on");
    current.parameters = old_params;
    current.parameter_count = 3;

    put_param(&new_params[0], "ProjectName", "demo");   /* unchanged */
    put_param(&new_params[1], "ReleaseTag", "v1.2.3");  /* changed */
    put_param(&new_params[2], "AmiIdAmd64", "ami-new"); /* added */

    out = tmpfile();
    CHECK(out != NULL, "diff sink opens");
    if (out == NULL) {
        return;
    }
    diffs = deploy_param_diff_write(out, &current, new_params, 3);
    fflush(out);
    rewind(out);
    got = fread(buf, 1, sizeof(buf) - 1, out);
    buf[got] = '\0';
    fclose(out);

    CHECK(diffs == 3, "three parameter differences");
    CHECK(strstr(buf, "parameter changes:") != NULL, "diff header present");
    CHECK(strstr(buf, "ReleaseTag: Changed: v0.9.0 -> v1.2.3") != NULL,
          "changed parameter listed old -> new");
    CHECK(strstr(buf, "AmiIdAmd64: Added = ami-new") != NULL,
          "added parameter listed");
    CHECK(strstr(buf, "LegacyFlag: Removed = on") != NULL,
          "removed parameter listed");
    CHECK(strstr(buf, "ProjectName") == NULL,
          "unchanged parameter not listed");
}

static void test_json_preview_has_structured_param_diff(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    char buf[8192];
    size_t got;
    FILE *sink;
    yyjson_doc *doc;
    yyjson_val *root;
    yyjson_val *arr;
    yyjson_val *entry;
    int saw_changed = 0;
    int saw_removed = 0;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    f.rel_exists = 1;
    f.change_count = 2;
    f.old_param_count = 2;
    snprintf(f.old_param_keys[0], sizeof(f.old_param_keys[0]), "%s",
             "ReleaseTag");
    snprintf(f.old_param_values[0], sizeof(f.old_param_values[0]), "%s",
             "v0.9.0");
    snprintf(f.old_param_keys[1], sizeof(f.old_param_keys[1]), "%s",
             "LegacyFlag");
    snprintf(f.old_param_values[1], sizeof(f.old_param_values[1]), "%s", "on");

    env = make_env(&f, cfg, &fx);
    env.tag_arg = "v1.0.0";
    env.json = 1;
    env.dry_run = 1;
    sink = tmpfile();
    CHECK(sink != NULL, "json sink opens");
    if (sink == NULL) {
        config_free(cfg);
        return;
    }
    env.out = sink;
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "json dry-run deploy succeeds");
    fflush(sink);
    rewind(sink);
    got = fread(buf, 1, sizeof(buf) - 1, sink);
    buf[got] = '\0';
    fclose(sink);

    doc = yyjson_read(buf, got, 0);
    CHECK(doc != NULL, "deploy --json output is valid JSON");
    if (doc != NULL) {
        root = yyjson_doc_get_root(doc);
        arr = yyjson_obj_get(root, "parameter_diff");
        CHECK(yyjson_is_arr(arr), "parameter_diff is a JSON array");
        if (yyjson_is_arr(arr)) {
            yyjson_arr_iter iter = yyjson_arr_iter_with(arr);

            while ((entry = yyjson_arr_iter_next(&iter)) != NULL) {
                const char *name = yyjson_get_str(yyjson_obj_get(entry, "name"));
                const char *action =
                    yyjson_get_str(yyjson_obj_get(entry, "action"));

                if (name != NULL && strcmp(name, "ReleaseTag") == 0 &&
                    action != NULL && strcmp(action, "Changed") == 0) {
                    const char *old_v =
                        yyjson_get_str(yyjson_obj_get(entry, "old"));
                    const char *new_v =
                        yyjson_get_str(yyjson_obj_get(entry, "new"));

                    if (old_v != NULL && strcmp(old_v, "v0.9.0") == 0 &&
                        new_v != NULL && strcmp(new_v, "v1.0.0") == 0) {
                        saw_changed = 1;
                    }
                }
                if (name != NULL && strcmp(name, "LegacyFlag") == 0 &&
                    action != NULL && strcmp(action, "Removed") == 0) {
                    saw_removed = 1;
                }
            }
        }
        yyjson_doc_free(doc);
    }
    CHECK(saw_changed, "JSON diff records changed ReleaseTag old -> new");
    CHECK(saw_removed, "JSON diff records removed parameter");
    config_free(cfg);
}

/* ------------------------------------------------------------------------- */
/* TEMPLATE_OVERRIDE and AMI policy                                          */
/* ------------------------------------------------------------------------- */

static void test_template_override_valid_is_used_and_checked(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    fixture_install_override(&fx, "deploy/custom.yaml",
                             "deploy/stackctl-infra.yaml",
                             "# override-marker\n");
    fixture_append_env(&fx, "TEMPLATE_OVERRIDE=deploy/custom.yaml\n");
    cfg = load_config(&fx);
    f.read_templates = 1;
    f.stack_present = 0;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK,
          "valid TEMPLATE_OVERRIDE deploy succeeds");
    CHECK(strstr(f.last_template, "override-marker") != NULL,
          "override template is used in the change-set body");
    CHECK(trace_index(&f, TRACE_TEMPLATE) < trace_index(&f, TRACE_BUCKET),
          "template load and check before bucket preflight");
    config_free(cfg);
}

static void test_template_override_invalid_aborts_before_aws(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    FILE *errors;
    char captured[4096];
    size_t got;
    int saved_stderr;
    int rc;

    fixture_init(&fx);
    fixture_install_override(&fx, "deploy/bad.yaml",
                             "deploy/check/testdata/bad_infra_bucket.yaml",
                             NULL);
    fixture_append_env(&fx, "TEMPLATE_OVERRIDE=deploy/bad.yaml\n");
    cfg = load_config(&fx);
    f.read_templates = 1;
    env = make_env(&f, cfg, &fx);
    errors = tmpfile();
    CHECK(errors != NULL, "stderr capture opens");
    if (errors == NULL) {
        config_free(cfg);
        return;
    }
    saved_stderr = dup(STDERR_FILENO);
    CHECK(saved_stderr >= 0, "stderr can be duplicated");
    (void)dup2(fileno(errors), STDERR_FILENO);
    rc = deploy_run(&env);
    fflush(stderr);
    if (saved_stderr >= 0) {
        (void)dup2(saved_stderr, STDERR_FILENO);
        close(saved_stderr);
    }
    rewind(errors);
    got = fread(captured, 1, sizeof(captured) - 1, errors);
    captured[got] = '\0';
    fclose(errors);

    CHECK(rc == CLI_EXIT_USAGE, "invalid override exits usage (1)");
    CHECK(trace_index(&f, TRACE_BUCKET) < 0, "no bucket preflight");
    CHECK(trace_index(&f, TRACE_AMI_RESOLVE) < 0, "no AMI preflight");
    CHECK(trace_index(&f, TRACE_AWS_INIT) < 0, "no AWS init");
    CHECK(trace_index(&f, TRACE_CREATE_CS) < 0, "no change set");
    CHECK(f.published_count == 0, "nothing published");
    CHECK(strstr(captured, "DeletionPolicy") != NULL,
          "violation is named in stderr");
    CHECK(strstr(captured, "bad.yaml") != NULL, "filename is named in stderr");
    config_free(cfg);
}

static void test_no_override_uses_canonical_template(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    fixture_install_canonical(&fx);
    cfg = load_config(&fx);
    f.read_templates = 1;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "canonical template deploy succeeds");
    CHECK(strncmp(f.last_template, "AWSTemplateFormatVersion", 24) == 0,
          "canonical template is used in the change-set body");
    config_free(cfg);
}

static void test_ami_params_only_when_pinned(void) {
    static const char *ssm_env =
        "PROJECT=demo\n"
        "REGION=us-east-1\n"
        "ARCH=amd64\n"
        "SPOT_DEFAULT=false\n"
        "AMI_POLICY=ssm\n"
        "AMI_SSM_AMD64=/aws/service/ami-amazon-linux-latest/al2023-ami\n"
        "INSTANCE_TYPES_AMD64=g4dn.xlarge\n"
        "ROOT_VOLUME_SIZE=100\n"
        "KEY_NAME=demo-key\n"
        "SSH_IDENTITY=/home/operator/.ssh/demo\n"
        "BUCKET_MODULES=artifact,cert\n"
        "ENABLE_IMAGE_BUILDER=false\n"
        "SETUP_ENTRYPOINT=deploy.sh\n"
        "SSH_PORT=22\n"
        "OPERATOR_CIDR=203.0.113.0/24\n"
        "INGRESS_TCP=443\n"
        "INGRESS_UDP=\n"
        "RELEASE_TARGETS=//app:deploy.tar.gz\n"
        "ENABLE_CI_USER=true\n";
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    int ami_param = 0;
    int policy_param = 0;

    fixture_init(&fx);
    fixture_write_env(&fx, ssm_env);
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "ssm config loads");
    if (cfg == NULL) {
        return;
    }
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "ssm deploy succeeds");
    for (size_t i = 0; i < f.last_param_count && i < 16; i++) {
        if (strncmp(f.params[i], "AmiId", 5) == 0) {
            ami_param = 1;
        }
        if (strcmp(f.params[i], "AmiPolicy") == 0) {
            policy_param = strcmp(f.param_values[i], "ssm") == 0;
        }
    }
    CHECK(ami_param == 0, "non-pinned deploy passes no AmiId parameters");
    CHECK(policy_param, "AmiPolicy parameter is ssm");
    config_free(cfg);
}

static char *make_credentials_home(void) {
    char *home = strdup("/tmp/stackctl-abort-XXXXXX");
    char dir[PATH_MAX];
    char path[PATH_MAX];
    FILE *file;

    if (home == NULL || mkdtemp(home) == NULL) {
        perror("mkdtemp");
        exit(2);
    }
    if (snprintf(dir, sizeof dir, "%s/.aws", home) >= (int)sizeof dir ||
        mkdir(dir, 0700) != 0) {
        perror("mkdir .aws");
        exit(2);
    }
    if (snprintf(path, sizeof path, "%s/credentials", dir) >= (int)sizeof path) {
        exit(2);
    }
    file = fopen(path, "w");
    if (file == NULL) {
        perror("fopen credentials");
        exit(2);
    }
    fputs("[prod-abort]\n"
          "aws_access_key_id = AKIAFAKEFAKEFAKEFAKE\n"
          "aws_secret_access_key = fake-secret\n",
          file);
    if (fclose(file) != 0) {
        exit(2);
    }
    return home;
}


static int abort_wait_probe(libaws_ctx *ctx, void *ud, int *done) {
    (void)ctx;
    (void)ud;
    *done = 1;
    return 0;
}

static void test_prod_aws_init_installs_abort_hook(void) {
    char *home = make_credentials_home();
    const char *saved_home = getenv("HOME");
    char *saved = saved_home != NULL ? strdup(saved_home) : NULL;
    libaws_ctx *aws = NULL;
    int rc;

    CHECK(setenv("HOME", home, 1) == 0, "HOME points at fake credentials");
    rc = deploy_prod_aws_init_for_test("prod-abort", &aws);
    CHECK(rc == 0, "production aws_init succeeds");
    if (rc == 0) {
        CHECK(aws != NULL, "production aws_init returns a client");
        {
            int timed_out = 0;
            cli_signal_test_reset();
            cli_signal_test_fire(2);
            CHECK(libaws_wait(aws, abort_wait_probe, NULL, 1, 0,
                              &timed_out) == EINTR,
                  "production client honors the CLI abort hook");
            cli_signal_test_reset();
            timed_out = 0;
            CHECK(libaws_wait(aws, abort_wait_probe, NULL, 1, 0,
                              &timed_out) == 0 && timed_out == 0,
                  "production client waits normally without a signal");
        }
    }
    libaws_ctx_destroy(aws);
    if (saved != NULL) {
        CHECK(setenv("HOME", saved, 1) == 0, "HOME restored");
        free(saved);
    } else {
        unsetenv("HOME");
    }
}


/* F14: the ambiguity diagnostic names every release tag on HEAD. */
static void test_ambiguous_tag_error_names_tags(void) {
    char message[512] = {0};

    CHECK(deploy_ambiguous_tag_error("v1.0.0\nv2.0.0\n", message,
                                     sizeof(message)) == 2,
          "two semver tags are collected");
    CHECK(strstr(message, "v1.0.0") != NULL,
          "ambiguous error names the first tag");
    CHECK(strstr(message, "v2.0.0") != NULL,
          "ambiguous error names the second tag");
}

/* Large tag sets are truncated explicitly, never silently (F14 nit). */
static void test_ambiguous_tag_error_marks_truncation(void) {
    char input[4096] = {0};
    char message[512] = {0};
    size_t used = 0;
    size_t count;

    for (int i = 0; i < 120; i++) {
        int rc =
            snprintf(input + used, sizeof(input) - used, "v1.0.%03d\n", i);

        CHECK(rc > 0 && (size_t)rc < sizeof(input) - used, "tag fits input");
        if (rc <= 0) {
            return;
        }
        used += (size_t)rc;
    }
    count = deploy_ambiguous_tag_error(input, message, sizeof(message));
    CHECK(count == 120, "every semver tag is counted");
    CHECK(strstr(message, " more)") != NULL,
          "truncated tag list ends with a (+N more) tail");
    {
        const char *tail = strstr(message, " … (+");
        const char *last_sep = NULL;
        const char *token;

        CHECK(tail != NULL, "truncation tail is present");
        if (tail != NULL) {
            for (const char *p = tail; p > message; p--) {
                if (p[-1] == ',' && p[0] == ' ') {
                    last_sep = p - 1;
                    break;
                }
            }
            token = last_sep != NULL ? last_sep + 2 : message;
            /* Every full tag is v1.0.NNN (three patch digits); a mid-tag clip
             * would leave a shorter patch, so this proves the cut is on a
             * tag boundary. */
            CHECK(strncmp(token, "v1.0.", 5) == 0,
                  "truncation ends on a complete tag prefix");
            CHECK(token[7] >= '0' && token[7] <= '9',
                  "truncation ends on a full three-digit patch tag");
            CHECK(token[8] == ' ',
                  "truncation tag is followed by the tail separator");
        }
    }
}

/* F14 production path: the real provenance scan consumes a multi-line
 * `git tag --points-at HEAD` result without destroying it before the
 * diagnostic formats the names. A fake git keeps the test hermetic. */
static void test_prod_provenance_ambiguous_names_tags(void) {
    char template[] = "/tmp/stackctl-provenance-XXXXXX";
    char *dir = mkdtemp(template);
    char git_path[PATH_MAX];
    char *saved_path;
    char tag[128] = {0};
    char commit[65] = {0};
    FILE *captured;
    int saved_stderr;
    int rc = CLI_EXIT_VERIFY;

    CHECK(dir != NULL, "provenance fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(git_path, sizeof(git_path), "%s/git", dir);
    {
        FILE *script = fopen(git_path, "w");

        CHECK(script != NULL, "fake git script opens");
        if (script == NULL) {
            return;
        }
        fputs("#!/bin/sh\nprintf 'v1.0.0\\nv2.0.0\\n'\n", script);
        fclose(script);
    }
    CHECK(chmod(git_path, 0755) == 0, "fake git script executable");
    saved_path = getenv("PATH");
    {
        char path[PATH_MAX * 2];

        snprintf(path, sizeof(path), "%s:%s", dir,
                 saved_path != NULL ? saved_path : "");
        CHECK(setenv("PATH", path, 1) == 0, "PATH points at fake git");
    }
    captured = tmpfile();
    CHECK(captured != NULL, "stderr capture opens");
    saved_stderr = dup(STDERR_FILENO);
    CHECK(saved_stderr >= 0, "stderr saved");
    if (captured != NULL && saved_stderr >= 0) {
        CHECK(dup2(fileno(captured), STDERR_FILENO) >= 0, "stderr redirected");
        rc = deploy_prod_provenance_for_test(dir, 0, tag, sizeof(tag), commit,
                                             sizeof(commit));
        fflush(stderr);
        CHECK(dup2(saved_stderr, STDERR_FILENO) >= 0, "stderr restored");
        close(saved_stderr);
        CHECK(rc == CLI_EXIT_USAGE, "ambiguous production provenance exits 1");
        CHECK(stream_contains(captured, "v1.0.0"),
              "production diagnostic names the first tag");
        CHECK(stream_contains(captured, "v2.0.0"),
              "production diagnostic names the second tag");
        fclose(captured);
    } else {
        if (saved_stderr >= 0) {
            close(saved_stderr);
        }
        if (captured != NULL) {
            fclose(captured);
        }
    }
    if (saved_path != NULL) {
        CHECK(setenv("PATH", saved_path, 1) == 0, "PATH restored");
    } else {
        unsetenv("PATH");
    }
    (void)unlink(git_path);
    (void)rmdir(dir);
}

/* A single annotated, pushed release tag yields both the tag and the validated
 * HEAD commit, so the freshness gate no longer depends on operator exports. */
static void test_prod_provenance_resolves_tag_and_commit(void) {
    char template[] = "/tmp/stackctl-provenance-ok-XXXXXX";
    char *dir = mkdtemp(template);
    char git_path[PATH_MAX];
    char *saved_path;
    char tag[128] = {0};
    char commit[65] = {0};
    FILE *script;
    int rc;

    CHECK(dir != NULL, "provenance success fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(git_path, sizeof(git_path), "%s/git", dir);
    script = fopen(git_path, "w");
    CHECK(script != NULL, "provenance success fake git opens");
    if (script == NULL) {
        (void)rmdir(dir);
        return;
    }
    fprintf(script,
            "#!/bin/sh\n"
            "shift 2\n"
            "case \"$1\" in\n"
            "  tag) printf 'v1.2.3\\n' ;;\n"
            "  cat-file) printf 'tag\\n' ;;\n"
            "  status) : ;;\n"
            "  rev-parse) printf '%%s\\n' '%s' ;;\n"
            "  remote) printf 'origin\\ngithub\\n' ;;\n"
            "  ls-remote)\n"
            "    printf '%%s\\trefs/tags/v1.2.3\\n' '%s'\n"
            "    printf '%%s\\trefs/tags/v1.2.3^{}\\n' '%s' ;;\n"
            "  *) exit 1 ;;\n"
            "esac\n",
            TEST_COMMIT, TEST_COMMIT, TEST_COMMIT);
    CHECK(fclose(script) == 0, "provenance success fake git closes");
    CHECK(chmod(git_path, 0755) == 0, "provenance success fake git executable");
    saved_path = getenv("PATH");
    {
        char path[PATH_MAX * 2];

        snprintf(path, sizeof(path), "%s:%s", dir,
                 saved_path != NULL ? saved_path : "");
        CHECK(setenv("PATH", path, 1) == 0, "PATH points at fake git");
    }

    rc = deploy_prod_provenance_for_test(dir, 0, tag, sizeof(tag), commit,
                                         sizeof(commit));
    CHECK(rc == 0, "single annotated pushed tag passes provenance");
    CHECK(strcmp(tag, TEST_TAG) == 0, "provenance returns the release tag");
    CHECK(strcmp(commit, TEST_COMMIT) == 0,
          "provenance returns the validated HEAD commit");
    CHECK(strlen(commit) == 40, "returned commit is 40 hex characters");

    if (saved_path != NULL) {
        CHECK(setenv("PATH", saved_path, 1) == 0, "PATH restored");
    } else {
        unsetenv("PATH");
    }
    (void)unlink(git_path);
    (void)rmdir(dir);
}

static int write_fake_git(const char *dir, const char *body) {
    char git_path[PATH_MAX];
    FILE *script;

    snprintf(git_path, sizeof(git_path), "%s/git", dir);
    script = fopen(git_path, "w");
    if (script == NULL) {
        return -1;
    }
    fputs(body, script);
    if (fclose(script) != 0) {
        return -1;
    }
    return chmod(git_path, 0755) == 0 ? 0 : -1;
}

/* One unsynced remote among several must fail verification and name it. */
static void test_prod_provenance_one_remote_unsynced_fails(void) {
    char template[] = "/tmp/stackctl-provenance-remote-XXXXXX";
    char *dir = mkdtemp(template);
    char *saved_path;
    char tag[128] = {0};
    char commit[65] = {0};
    FILE *captured;
    int saved_stderr;
    int rc = 0;

    CHECK(dir != NULL, "provenance remote fixture dir");
    if (dir == NULL) {
        return;
    }
    CHECK(write_fake_git(
              dir,
              "#!/bin/sh\n"
              "shift 2\n"
              "case \"$1\" in\n"
              "  tag) printf 'v1.2.3\\n' ;;\n"
              "  cat-file) printf 'tag\\n' ;;\n"
              "  status) : ;;\n"
              "  rev-parse) printf '%s\\n' '" TEST_COMMIT "' ;;\n"
              "  remote) printf 'origin\\ngithub\\n' ;;\n"
              "  ls-remote)\n"
              "    if [ \"$2\" = github ]; then\n"
              "      printf '%s\\trefs/tags/v1.2.3\\n' '" TEST_COMMIT "'\n"
              "    else\n"
              "      printf '%s\\trefs/tags/v1.2.3\\n' '" TEST_COMMIT "'\n"
              "      printf '%s\\trefs/tags/v1.2.3^{}\\n' '" TEST_COMMIT "'\n"
              "    fi ;;\n"
              "  *) exit 1 ;;\n"
              "esac\n") == 0,
          "provenance remote fake git writes");
    saved_path = getenv("PATH");
    {
        char path[PATH_MAX * 2];

        snprintf(path, sizeof(path), "%s:%s", dir,
                 saved_path != NULL ? saved_path : "");
        CHECK(setenv("PATH", path, 1) == 0, "PATH points at fake git");
    }
    captured = tmpfile();
    CHECK(captured != NULL, "stderr capture opens");
    saved_stderr = dup(STDERR_FILENO);
    CHECK(saved_stderr >= 0, "stderr saved");
    if (captured != NULL && saved_stderr >= 0) {
        CHECK(dup2(fileno(captured), STDERR_FILENO) >= 0, "stderr redirected");
        rc = deploy_prod_provenance_for_test(dir, 0, tag, sizeof(tag), commit,
                                             sizeof(commit));
        fflush(stderr);
        CHECK(dup2(saved_stderr, STDERR_FILENO) >= 0, "stderr restored");
        close(saved_stderr);
        CHECK(rc == CLI_EXIT_VERIFY,
              "an unsynced remote fails provenance verification");
        CHECK(stream_contains(captured, "github"),
              "diagnostic names the failing remote");
        fclose(captured);
    } else {
        if (saved_stderr >= 0) {
            close(saved_stderr);
        }
        if (captured != NULL) {
            fclose(captured);
        }
    }
    if (saved_path != NULL) {
        CHECK(setenv("PATH", saved_path, 1) == 0, "PATH restored");
    } else {
        unsetenv("PATH");
    }
    {
        char git_path[PATH_MAX];

        snprintf(git_path, sizeof(git_path), "%s/git", dir);
        (void)unlink(git_path);
    }
    (void)rmdir(dir);
}

/* No configured remotes means the tag cannot be proven published. */
static void test_prod_provenance_no_remotes_fails(void) {
    char template[] = "/tmp/stackctl-provenance-noremote-XXXXXX";
    char *dir = mkdtemp(template);
    char *saved_path;
    char tag[128] = {0};
    char commit[65] = {0};
    FILE *captured;
    int saved_stderr;
    int rc = 0;

    CHECK(dir != NULL, "provenance no-remote fixture dir");
    if (dir == NULL) {
        return;
    }
    CHECK(write_fake_git(
              dir,
              "#!/bin/sh\n"
              "shift 2\n"
              "case \"$1\" in\n"
              "  tag) printf 'v1.2.3\\n' ;;\n"
              "  cat-file) printf 'tag\\n' ;;\n"
              "  status) : ;;\n"
              "  rev-parse) printf '%s\\n' '" TEST_COMMIT "' ;;\n"
              "  remote) : ;;\n"
              "  *) exit 1 ;;\n"
              "esac\n") == 0,
          "provenance no-remote fake git writes");
    saved_path = getenv("PATH");
    {
        char path[PATH_MAX * 2];

        snprintf(path, sizeof(path), "%s:%s", dir,
                 saved_path != NULL ? saved_path : "");
        CHECK(setenv("PATH", path, 1) == 0, "PATH points at fake git");
    }
    captured = tmpfile();
    CHECK(captured != NULL, "stderr capture opens");
    saved_stderr = dup(STDERR_FILENO);
    CHECK(saved_stderr >= 0, "stderr saved");
    if (captured != NULL && saved_stderr >= 0) {
        CHECK(dup2(fileno(captured), STDERR_FILENO) >= 0, "stderr redirected");
        rc = deploy_prod_provenance_for_test(dir, 0, tag, sizeof(tag), commit,
                                             sizeof(commit));
        fflush(stderr);
        CHECK(dup2(saved_stderr, STDERR_FILENO) >= 0, "stderr restored");
        close(saved_stderr);
        CHECK(rc == CLI_EXIT_VERIFY,
              "no configured remotes fails provenance verification");
        CHECK(stream_contains(captured, "no git remotes"),
              "diagnostic explains the missing remotes");
        fclose(captured);
    } else {
        if (saved_stderr >= 0) {
            close(saved_stderr);
        }
        if (captured != NULL) {
            fclose(captured);
        }
    }
    if (saved_path != NULL) {
        CHECK(setenv("PATH", saved_path, 1) == 0, "PATH restored");
    } else {
        unsetenv("PATH");
    }
    {
        char git_path[PATH_MAX];

        snprintf(git_path, sizeof(git_path), "%s/git", dir);
        (void)unlink(git_path);
    }
    (void)rmdir(dir);
}

/* Dirty-tree policy: reject by default, allow only when allow_dirty is set
 * (which the orchestrator wires only for rollback/--skip-build). */
static void test_prod_provenance_dirty_tree_allow_disallow(void) {
    char template[] = "/tmp/stackctl-provenance-dirty-XXXXXX";
    char *dir = mkdtemp(template);
    char *saved_path;
    char tag[128] = {0};
    char commit[65] = {0};
    int rc;

    CHECK(dir != NULL, "provenance dirty fixture dir");
    if (dir == NULL) {
        return;
    }
    CHECK(write_fake_git(
              dir,
              "#!/bin/sh\n"
              "shift 2\n"
              "case \"$1\" in\n"
              "  tag) printf 'v1.2.3\\n' ;;\n"
              "  cat-file) printf 'tag\\n' ;;\n"
              "  status) printf ' M dirty-file\\n' ;;\n"
              "  rev-parse) printf '%s\\n' '" TEST_COMMIT "' ;;\n"
              "  remote) printf 'origin\\n' ;;\n"
              "  ls-remote)\n"
              "    printf '%s\\trefs/tags/v1.2.3\\n' '" TEST_COMMIT "'\n"
              "    printf '%s\\trefs/tags/v1.2.3^{}\\n' '" TEST_COMMIT "' ;;\n"
              "  *) exit 1 ;;\n"
              "esac\n") == 0,
          "provenance dirty fake git writes");
    saved_path = getenv("PATH");
    {
        char path[PATH_MAX * 2];

        snprintf(path, sizeof(path), "%s:%s", dir,
                 saved_path != NULL ? saved_path : "");
        CHECK(setenv("PATH", path, 1) == 0, "PATH points at fake git");
    }

    rc = deploy_prod_provenance_for_test(dir, 0, tag, sizeof(tag), commit,
                                         sizeof(commit));
    CHECK(rc == CLI_EXIT_VERIFY, "dirty tree rejected without allow_dirty");
    rc = deploy_prod_provenance_for_test(dir, 1, tag, sizeof(tag), commit,
                                         sizeof(commit));
    CHECK(rc == 0, "dirty tree accepted with allow_dirty");
    CHECK(strcmp(tag, TEST_TAG) == 0, "allow_dirty still resolves the tag");

    if (saved_path != NULL) {
        CHECK(setenv("PATH", saved_path, 1) == 0, "PATH restored");
    } else {
        unsetenv("PATH");
    }
    {
        char git_path[PATH_MAX];

        snprintf(git_path, sizeof(git_path), "%s/git", dir);
        (void)unlink(git_path);
    }
    (void)rmdir(dir);
}

/* --allow-dirty is ignored for a fresh stamped deploy (no --tag, no
 * --skip-build); --skip-build makes it effective. */
static void test_fresh_deploy_ignores_allow_dirty_without_skip_build(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    env = make_env(&f, cfg, &fx);
    env.allow_dirty = 1;
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "fresh deploy with flag succeeds");
    CHECK(f.provenance_calls == 1, "provenance ran once");
    CHECK(f.last_allow_dirty == 0,
          "fresh stamped deploy passes allow_dirty=0 to provenance");
    config_free(cfg);
}

static void test_skip_build_honors_allow_dirty(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    env = make_env(&f, cfg, &fx);
    env.allow_dirty = 1;
    env.skip_build = 1;
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "skip-build with flag succeeds");
    CHECK(f.provenance_calls == 1, "provenance ran once");
    CHECK(f.last_allow_dirty == 1,
          "skip-build passes allow_dirty=1 to provenance");
    config_free(cfg);
}

/* F15: rollback of a pruned tag lists the manifest-bearing releases. */
static void test_rollback_missing_lists_available_releases(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    FILE *errors;

    fixture_init(&fx);
    cfg = load_config(&fx);
    errors = tmpfile();
    CHECK(cfg != NULL && errors != NULL, "rollback listing fixture opens");
    if (cfg == NULL || errors == NULL) {
        config_free(cfg);
        if (errors != NULL) {
            fclose(errors);
        }
        return;
    }
    f.rel_exists = 0;
    snprintf(f.available_releases, sizeof(f.available_releases),
             "v1.0.0, v1.1.0");
    env = make_env(&f, cfg, &fx);
    env.tag_arg = "v9.9.9";
    env.err = errors;
    CHECK(deploy_run(&env) == CLI_EXIT_VERIFY,
          "missing rollback tag still exits 3");
    CHECK(f.list_releases_calls == 1, "S3 listing seam is consulted");
    CHECK(stream_contains(errors, "v1.0.0") &&
              stream_contains(errors, "v1.1.0"),
          "pruned-tag error names the available releases");
    fclose(errors);
    config_free(cfg);
}

/* F15: only manifest-bearing release prefixes are listed. */
static void test_collect_release_tags_needs_manifest(void) {
    libaws_s3_object_list listing = {0};
    libaws_s3_object_info items[4] = {0};
    char tags[256] = {0};

    items[0].key = "releases/v1.0.0/release-manifest.txt";
    items[1].key = "releases/v1.1.0/artifact.tar.gz";
    items[2].key = "releases/v1.2.0/release-manifest.txt";
    items[3].key = "releases/notes.txt";
    listing.items = items;
    listing.count = 4;
    CHECK(deploy_collect_release_tags(&listing, tags, sizeof(tags)) == 2,
          "only manifest-bearing prefixes are available releases");
    CHECK(strstr(tags, "v1.0.0") != NULL && strstr(tags, "v1.2.0") != NULL,
          "available release list names manifest-bearing tags");
    CHECK(strstr(tags, "v1.1.0") == NULL,
          "manifest-less prefix is not an available release");
}

/* F20: an interrupted stack wait says the work continues server-side. */
static void test_wait_stack_signal_diagnostic(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    FILE *errors;

    fixture_init(&fx);
    cfg = load_config(&fx);
    errors = tmpfile();
    CHECK(cfg != NULL && errors != NULL, "wait diagnostic fixture opens");
    if (cfg == NULL || errors == NULL) {
        config_free(cfg);
        if (errors != NULL) {
            fclose(errors);
        }
        return;
    }
    f.rel_exists = 0;
    f.wait_stack_rc = EINTR;
    env = make_env(&f, cfg, &fx);
    env.err = errors;
    CHECK(deploy_run(&env) == CLI_EXIT_AWS, "interrupted wait exits 2");
    CHECK(stream_contains(errors, "continues server-side"),
          "interrupted-wait diagnostic says the operation continues");
    CHECK(stream_contains(errors, "stackctl status"),
          "interrupted-wait diagnostic points at stackctl status");
    fclose(errors);
    config_free(cfg);
}

/* Deferred (b): an all-unverifiable prune never fails the deploy. */
static void test_prune_all_unverifiable_still_exit_ok(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    FILE *errors;

    fixture_init(&fx);
    cfg = load_config(&fx);
    errors = tmpfile();
    CHECK(cfg != NULL && errors != NULL, "prune fixture opens");
    if (cfg == NULL || errors == NULL) {
        config_free(cfg);
        if (errors != NULL) {
            fclose(errors);
        }
        return;
    }
    f.rel_exists = 0;
    f.prune_all_unverifiable = 1;
    env = make_env(&f, cfg, &fx);
    env.err = errors;
    f.prune_err = errors;
    CHECK(deploy_run(&env) == CLI_EXIT_OK,
          "all-unverifiable prune leaves the deploy at exit 0");
    CHECK(f.prune_calls == 1, "prune ran");
    CHECK(f.prune_unverifiable_swept == 1,
          "prune took the all-unverifiable sweep path");
    CHECK(stream_contains(errors, "release(s) kept: unverifiable"),
          "all-unverifiable sweep prints the kept summary");
    fclose(errors);
    config_free(cfg);
}

/*
 * Write a fake `bazel` that records every argv element (one `ARG:<value>` line
 * per element) to `capture` and prints a synthetic artifact path, so the real
 * shell command construction can be asserted without invoking bazel.
 */
static int write_capture_bazel_output(const char *path, const char *capture,
                                      const char *output) {
    FILE *script = fopen(path, "w");
    int rc = 0;

    if (script == NULL) {
        return -1;
    }
    fprintf(script,
            "#!/bin/sh\n"
            "for arg in \"$@\"; do\n"
            "  printf 'ARG:%%s\\n' \"$arg\" >> '%s'\n"
            "done\n"
            "printf '%%s' '%s'\n"
            "exit 0\n",
            capture, output);
    if (ferror(script)) {
        rc = -1;
    }
    if (fclose(script) != 0) {
        rc = -1;
    }
    if (rc == 0 && chmod(path, 0755) != 0) {
        rc = -1;
    }
    return rc;
}

static int write_capture_bazel(const char *path, const char *capture) {
    return write_capture_bazel_output(path, capture, "/tmp/fake-artifact\n");
}

static void test_prod_freshness_builds_valid_bazel_commands(void) {
    char template[] = "/tmp/stackctl-freshness-XXXXXX";
    char *dir = mkdtemp(template);
    char bazel_path[PATH_MAX];
    char capture_path[PATH_MAX];
    char repo_root[PATH_MAX];
    char *captured;
    int rc;

    CHECK(dir != NULL, "freshness fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(bazel_path, sizeof(bazel_path), "%s/bazel", dir);
    snprintf(capture_path, sizeof(capture_path), "%s/capture.txt", dir);
    snprintf(repo_root, sizeof(repo_root), "%s/repo", dir);
    CHECK(mkdir(repo_root, 0700) == 0, "freshness repo root created");
    CHECK(write_capture_bazel(bazel_path, capture_path) == 0,
          "fake bazel script writes");

    rc = deploy_prod_freshness_for_test(repo_root, bazel_path,
                                        "//:a,//:b,//:c", "release");
    CHECK(rc == 0, "production freshness accepts multiple targets");
    captured = read_text_file(capture_path);
    CHECK(captured != NULL, "captured bazel argv reads");
    if (captured != NULL) {
        CHECK(strstr(captured, "ARG:cquery\n") != NULL,
              "freshness runs cquery");
        CHECK(strstr(captured, "ARG:set(//:a //:b //:c)\n") != NULL,
              "cquery receives one set() expression");
        CHECK(strstr(captured, "ARG:--check_up_to_date\n") != NULL,
              "freshness runs build --check_up_to_date");
        CHECK(strstr(captured, "ARG://:a\n") != NULL &&
                  strstr(captured, "ARG://:b\n") != NULL &&
                  strstr(captured, "ARG://:c\n") != NULL,
              "build receives space-separated targets");
        CHECK(count_substr(captured, "ARG:--config=release\n") == 2,
              "both cquery and build receive --config=release");
        CHECK(strstr(captured, "--action_env=") == NULL,
              "freshness no longer injects action-env provenance");
        CHECK(strchr(captured, ',') == NULL, "no comma reaches bazel");
        free(captured);
    }

    /* A non-default config (including comma-separated Bazel configs) reaches
     * both invocations verbatim as one --config flag. */
    (void)unlink(capture_path);
    rc = deploy_prod_freshness_for_test(repo_root, bazel_path,
                                        "//:a,//:b,//:c", "release,ci");
    CHECK(rc == 0, "production freshness accepts a custom release config");
    captured = read_text_file(capture_path);
    CHECK(captured != NULL, "captured custom bazel argv reads");
    if (captured != NULL) {
        CHECK(count_substr(captured, "ARG:--config=release,ci\n") == 2,
              "both cquery and build receive the custom release config");
        CHECK(strstr(captured, "--action_env=") == NULL,
              "custom config freshness injects no action env");
        free(captured);
    }

    (void)unlink(capture_path);
    (void)unlink(bazel_path);
    (void)rmdir(repo_root);
    (void)rmdir(dir);
}

/* The tag validator is the consumer's exact `^vX.Y.Z$` contract: three
 * non-empty digit runs separated by single dots, nothing else. */
static void test_tag_is_semver_contract(void) {
    CHECK(deploy_tag_is_semver_for_test("v1.2.3"),
          "v1.2.3 is a release tag");
    CHECK(deploy_tag_is_semver_for_test("v10.20.30"),
          "multi-digit release tag is accepted");
    CHECK(!deploy_tag_is_semver_for_test("v1.2"),
          "v1.2 is rejected");
    CHECK(!deploy_tag_is_semver_for_test("v1.2.3.4"),
          "v1.2.3.4 is rejected");
    CHECK(!deploy_tag_is_semver_for_test("v1.2.3-rc1"),
          "a prerelease suffix is rejected");
    CHECK(!deploy_tag_is_semver_for_test("v.."),
          "empty numeric components are rejected");
    CHECK(!deploy_tag_is_semver_for_test("v1..2"),
          "a missing patch component is rejected");
    CHECK(!deploy_tag_is_semver_for_test("1.2.3"),
          "the v prefix is required");
}

/* The release gate must always pass a valid --config flag (default release or
 * a configured name) and fail before bazel starts on an empty/malformed value. */
static void test_prod_freshness_requires_release_config(void) {
    char template[] = "/tmp/stackctl-freshness-config-XXXXXX";
    char *dir = mkdtemp(template);
    char bazel_path[PATH_MAX];
    char repo_root[PATH_MAX];
    char marker_path[PATH_MAX];
    FILE *script;
    int rc;

    CHECK(dir != NULL, "freshness config fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(bazel_path, sizeof(bazel_path), "%s/bazel", dir);
    snprintf(repo_root, sizeof(repo_root), "%s/repo", dir);
    snprintf(marker_path, sizeof(marker_path), "%s/ran", dir);
    CHECK(mkdir(repo_root, 0700) == 0, "freshness config repo root created");

    script = fopen(bazel_path, "w");
    CHECK(script != NULL, "strict fake bazel opens");
    if (script == NULL) {
        (void)rmdir(repo_root);
        (void)rmdir(dir);
        return;
    }
    fprintf(script,
            "#!/bin/sh\n"
            ": > '%s'\n"
            "have_config=0\n"
            "for arg in \"$@\"; do\n"
            "  case \"$arg\" in\n"
            "    --config=release,ci) have_config=1 ;;\n"
            "  esac\n"
            "done\n"
            "[ \"$have_config\" -eq 1 ] || exit 1\n"
            "exit 0\n",
            marker_path);
    CHECK(fclose(script) == 0, "strict fake bazel closes");
    CHECK(chmod(bazel_path, 0755) == 0, "strict fake bazel executable");

    rc = deploy_prod_freshness_for_test(repo_root, bazel_path, "//:a",
                                        "release,ci");
    CHECK(rc == 0, "freshness passes the configured release config");
    CHECK(access(marker_path, F_OK) == 0, "bazel ran for valid config");
    (void)unlink(marker_path);

    rc = deploy_prod_freshness_for_test(repo_root, bazel_path, "//:a",
                                        "release");
    CHECK(rc == CLI_EXIT_FRESHNESS,
          "a wrong config fails freshness because fake bazel rejects it");
    (void)unlink(marker_path);

    rc = deploy_prod_freshness_for_test(repo_root, bazel_path, "//:a", "");
    CHECK(rc == CLI_EXIT_FRESHNESS,
          "an empty config fails freshness before bazel runs");
    CHECK(access(marker_path, F_OK) != 0,
          "bazel did not run for an empty config");

    rc = deploy_prod_freshness_for_test(repo_root, bazel_path, "//:a",
                                        "release;id");
    CHECK(rc == CLI_EXIT_FRESHNESS,
          "a malformed config fails freshness before bazel runs");
    CHECK(access(marker_path, F_OK) != 0,
          "bazel did not run for a malformed config");

    (void)unlink(bazel_path);
    (void)rmdir(repo_root);
    (void)rmdir(dir);
}

static void test_prod_publish_cquery_uses_set_expr(void) {
    char template[] = "/tmp/stackctl-publish-XXXXXX";
    char *dir = mkdtemp(template);
    char bazel_path[PATH_MAX];
    char capture_path[PATH_MAX];
    char repo_root[PATH_MAX];
    char *captured;
    char *paths = NULL;
    int rc;

    CHECK(dir != NULL, "publish fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(bazel_path, sizeof(bazel_path), "%s/bazel", dir);
    snprintf(capture_path, sizeof(capture_path), "%s/capture.txt", dir);
    snprintf(repo_root, sizeof(repo_root), "%s/repo", dir);
    CHECK(mkdir(repo_root, 0700) == 0, "publish repo root created");
    CHECK(write_capture_bazel(bazel_path, capture_path) == 0,
          "publish fake bazel script writes");

    rc = deploy_prod_cquery_files_for_test(repo_root, bazel_path, "//:a,//:b",
                                           "release", &paths);
    CHECK(rc == 0, "production publish cquery succeeds");
    CHECK(paths != NULL && strstr(paths, "/tmp/fake-artifact") != NULL,
          "publish cquery returns the artifact paths");
    free(paths);
    captured = read_text_file(capture_path);
    CHECK(captured != NULL, "captured publish argv reads");
    if (captured != NULL) {
        CHECK(strstr(captured, "ARG:cquery\n") != NULL,
              "publish runs cquery");
        CHECK(strstr(captured, "ARG:--output=files\n") != NULL,
              "publish requests output=files");
        CHECK(strstr(captured, "ARG:set(//:a //:b)\n") != NULL,
              "publish cquery receives one set() expression");
        CHECK(strstr(captured, "ARG:--config=release\n") != NULL,
              "publish cquery receives --config=release");
        CHECK(strstr(captured, "--action_env=") == NULL,
              "publish cquery injects no action env");
        CHECK(strchr(captured, ',') == NULL, "no comma reaches publish bazel");
        free(captured);
    }

    (void)unlink(capture_path);
    (void)unlink(bazel_path);
    (void)rmdir(repo_root);
    (void)rmdir(dir);
}

static void test_prod_preflight_artifacts_reused_for_publish(void) {
    char template[] = "/tmp/stackctl-publish-reuse-XXXXXX";
    char *dir = mkdtemp(template);
    char bazel_path[PATH_MAX];
    char capture_path[PATH_MAX];
    char repo_root[PATH_MAX];
    char artifact_path[PATH_MAX];
    char *captured;
    char *paths = NULL;
    int cquery_count = 0;
    int rc;

    CHECK(dir != NULL, "publish reuse fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(bazel_path, sizeof bazel_path, "%s/bazel", dir);
    snprintf(capture_path, sizeof capture_path, "%s/capture.txt", dir);
    snprintf(repo_root, sizeof repo_root, "%s/repo", dir);
    snprintf(artifact_path, sizeof artifact_path, "%s/release.tar", dir);
    CHECK(mkdir(repo_root, 0700) == 0, "publish reuse repo root created");
    write_text(artifact_path, "artifact\n");
    CHECK(write_capture_bazel_output(bazel_path, capture_path,
                                     artifact_path) == 0,
          "publish reuse fake bazel writes");

    rc = deploy_prod_publish_paths_after_preflight_for_test(
        repo_root, bazel_path, "//:tar", "release", &paths);
    CHECK(rc == 0, "publish takes the preflight artifact list");
    CHECK(paths != NULL && strstr(paths, artifact_path) != NULL,
          "reused artifact list is the validated preflight set");
    free(paths);
    captured = read_text_file(capture_path);
    CHECK(captured != NULL, "publish reuse bazel argv reads");
    if (captured != NULL) {
        const char *at = captured;

        while ((at = strstr(at, "ARG:cquery\n")) != NULL) {
            cquery_count++;
            at += strlen("ARG:cquery\n");
        }
        free(captured);
    }
    CHECK(cquery_count == 1,
          "preflight and publish share a single cquery invocation");

    (void)unlink(artifact_path);
    (void)unlink(capture_path);
    (void)unlink(bazel_path);
    (void)rmdir(repo_root);
    (void)rmdir(dir);
}

/*
 * cquery prints workspace-relative paths, but under `bazel run` the binary's
 * cwd is the runfiles tree, not the workspace. The publish path must anchor
 * every relative path at the repo root; absolute paths stay verbatim.
 */
static void test_prod_cquery_resolves_paths_against_repo_root(void) {
    char template[] = "/tmp/stackctl-cquery-resolve-XXXXXX";
    char *dir = mkdtemp(template);
    char bazel_path[PATH_MAX];
    char capture_path[PATH_MAX];
    char repo_root[PATH_MAX];
    char relative[PATH_MAX];
    char rel_dir[PATH_MAX];
    char rel_artifact[PATH_MAX];
    char abs_artifact[PATH_MAX];
    char output[PATH_MAX * 2];
    char expected[PATH_MAX * 2];
    char *paths = NULL;
    char sha[65] = {0};
    publish_transport t = {0};
    libaws_s3_client *client = NULL;
    FILE *err = NULL;
    int rc;

    CHECK(dir != NULL, "cquery resolve fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(bazel_path, sizeof(bazel_path), "%s/bazel", dir);
    snprintf(capture_path, sizeof(capture_path), "%s/capture.txt", dir);
    snprintf(repo_root, sizeof(repo_root), "%s/repo", dir);
    CHECK(mkdir(repo_root, 0700) == 0, "cquery resolve repo root created");

    /* The relative artifact exists only beneath the temp repo root. */
    snprintf(relative, sizeof(relative),
             "bazel-out/aarch64-fastbuild/bin/artifact-%ld.tar", (long)getpid());
    snprintf(rel_dir, sizeof(rel_dir), "%s/bazel-out/aarch64-fastbuild/bin",
             repo_root);
    mkdir_p(rel_dir);
    snprintf(rel_artifact, sizeof(rel_artifact), "%s/%s", repo_root, relative);
    write_text(rel_artifact, "relative payload");
    snprintf(abs_artifact, sizeof(abs_artifact), "%s/absolute-%ld.tar", dir,
             (long)getpid());
    write_text(abs_artifact, "absolute payload");

    snprintf(output, sizeof(output), "%s\n%s\n", relative, abs_artifact);
    CHECK(write_capture_bazel_output(bazel_path, capture_path, output) == 0,
          "cquery resolve fake bazel script writes");

    rc = deploy_prod_cquery_files_for_test(repo_root, bazel_path, "//:tar",
                                           "release", &paths);
    CHECK(rc == 0, "cquery enumeration succeeds");
    snprintf(expected, sizeof(expected), "%s/%s\n%s\n", repo_root, relative,
             abs_artifact);
    CHECK(paths != NULL && strcmp(paths, expected) == 0,
          "relative cquery paths resolve against the repo root and absolute "
          "paths pass through");

    err = tmpfile();
    CHECK(err != NULL, "cquery resolve stderr capture opens");
    CHECK(libaws_s3_client_init_with_transport(&client, "us-east-1",
                                        publish_transport_send, &t) == 0,
          "cquery resolve fake S3 client initializes");
    if (paths != NULL && err != NULL && client != NULL) {
        rc = deploy_prod_publish_paths_for_test(client, "bkt", "v1.2.3", paths,
                                                err, sha, sizeof(sha));
        CHECK(rc == 0,
              "publish reads an artifact that exists only relative to repo "
              "root");
        CHECK(t.puts == 5,
              "publish uploads sidecar, object, and manifest for both "
              "artifacts");
    }
    libaws_s3_client_free(client);
    if (err != NULL) {
        fclose(err);
    }

    free(paths);
    (void)unlink(capture_path);
    (void)unlink(bazel_path);
    (void)unlink(rel_artifact);
    (void)unlink(abs_artifact);
    (void)rmdir(rel_dir);
    (void)rmdir(repo_root);
    (void)rmdir(dir);
}

static void test_targets_csv_to_list(void) {
    char out[128];
    char small[6];
    char overlong[1600];

    CHECK(deploy_targets_csv_to_list("//:a", out, sizeof(out)) == 0,
          "single target converts");
    CHECK(strcmp(out, "//:a") == 0, "single target stays intact");
    CHECK(deploy_targets_csv_to_list("//:a,//:b,//:c", out, sizeof(out)) == 0,
          "multiple targets convert");
    CHECK(strcmp(out, "//:a //:b //:c") == 0,
          "multiple targets become space-separated");
    CHECK(deploy_targets_csv_to_list("//pkg:name+tag", out, sizeof(out)) == 0 &&
              strcmp(out, "//pkg:name+tag") == 0,
          "label charset punctuation is preserved");

    CHECK(deploy_targets_csv_to_list("", out, sizeof(out)) == EINVAL,
          "empty list rejected");
    CHECK(deploy_targets_csv_to_list(NULL, out, sizeof(out)) == EINVAL,
          "NULL list rejected");
    CHECK(deploy_targets_csv_to_list("//:a", NULL, sizeof(out)) == EINVAL,
          "NULL output rejected");
    CHECK(deploy_targets_csv_to_list("//:a,\"x\"", out, sizeof(out)) == EINVAL,
          "quote rejected");
    CHECK(deploy_targets_csv_to_list("//:a,//:b)", out, sizeof(out)) == EINVAL,
          "paren rejected");
    CHECK(deploy_targets_csv_to_list("//:a,//:b c", out, sizeof(out)) == EINVAL,
          "space rejected");
    CHECK(deploy_targets_csv_to_list("//:a;rm", out, sizeof(out)) == EINVAL,
          "shell metacharacter rejected");
    CHECK(deploy_targets_csv_to_list("//:a,", out, sizeof(out)) == EINVAL,
          "trailing empty field rejected");
    CHECK(deploy_targets_csv_to_list(",//:a", out, sizeof(out)) == EINVAL,
          "leading empty field rejected");
    CHECK(deploy_targets_csv_to_list("//:a,,//:b", out, sizeof(out)) == EINVAL,
          "doubled comma rejected");

    CHECK(deploy_targets_csv_to_list("//:a,//:b", small, sizeof(small)) ==
              ENAMETOOLONG,
          "too-small output reports truncation");
    memset(overlong, 'a', sizeof(overlong) - 1);
    overlong[sizeof(overlong) - 1] = '\0';
    CHECK(deploy_targets_csv_to_list(overlong, out, sizeof(out)) ==
              ENAMETOOLONG,
          "over-long input reports truncation");
}

static void test_cquery_expr(void) {
    char out[128];
    char small[6];
    char overlong[1600];

    CHECK(deploy_cquery_expr("//:a", out, sizeof(out)) == 0,
          "single-target expression builds");
    CHECK(strcmp(out, "set(//:a)") == 0,
          "single-target expression is set(label)");
    CHECK(deploy_cquery_expr("//:a,//:b,//:c", out, sizeof(out)) == 0,
          "multi-target expression builds");
    CHECK(strcmp(out, "set(//:a //:b //:c)") == 0,
          "multi-target expression is one set() over space-separated labels");

    CHECK(deploy_cquery_expr("", out, sizeof(out)) == EINVAL,
          "empty expression rejected");
    CHECK(deploy_cquery_expr(NULL, out, sizeof(out)) == EINVAL,
          "NULL expression rejected");
    CHECK(deploy_cquery_expr("//:a", NULL, sizeof(out)) == EINVAL,
          "NULL output rejected");
    CHECK(deploy_cquery_expr("//:a,'x'", out, sizeof(out)) == EINVAL,
          "quote rejected");
    CHECK(deploy_cquery_expr("//:a,//:b)", out, sizeof(out)) == EINVAL,
          "paren rejected");
    CHECK(deploy_cquery_expr("//:a,//:b c", out, sizeof(out)) == EINVAL,
          "space rejected");

    CHECK(deploy_cquery_expr("//:a,//:b", small, sizeof(small)) ==
              ENAMETOOLONG,
          "too-small expression output reports truncation");
    memset(overlong, 'a', sizeof(overlong) - 1);
    overlong[sizeof(overlong) - 1] = '\0';
    CHECK(deploy_cquery_expr(overlong, out, sizeof(out)) == ENAMETOOLONG,
          "over-long expression input reports truncation");
}

/* Fix 1: every publish failure names the operation/key and the errno class. */
static void test_publish_failure_is_diagnostic(void) {
    publish_transport t = {.fail_key = "fail.bin"};
    libaws_s3_client *client = NULL;
    FILE *err;
    char dir[] = "/tmp/stackctl-pub-XXXXXX";
    char ok_path[PATH_MAX];
    char fail_path[PATH_MAX];
    char paths[PATH_MAX * 2];
    char sha[65] = {0};
    char captured[8192];
    size_t got;
    int rc;

    CHECK(mkdtemp(dir) != NULL, "publish test dir created");
    snprintf(ok_path, sizeof(ok_path), "%s/ok.bin", dir);
    snprintf(fail_path, sizeof(fail_path), "%s/fail.bin", dir);
    write_text(ok_path, "ok payload");
    write_text(fail_path, "fail payload");
    snprintf(paths, sizeof(paths), "%s\n%s\n", ok_path, fail_path);

    err = tmpfile();
    CHECK(err != NULL, "publish stderr capture opens");
    CHECK(libaws_s3_client_init_with_transport(&client, "us-east-1",
                                        publish_transport_send, &t) == 0,
          "fake S3 client initializes");
    if (err != NULL && client != NULL) {
        rc = deploy_prod_publish_paths_for_test(client, "bkt", "v9.9.9", paths,
                                                err, sha, sizeof(sha));
        CHECK(rc == EACCES, "failing PUT returns the mapped errno");
        CHECK(stream_contains(err, "fail.bin"),
              "publish diagnostic names the failing key");
        CHECK(stream_contains(err, strerror(EACCES)),
              "publish diagnostic includes the errno string");
        CHECK(stream_contains(err, "s3 put"),
              "publish diagnostic names the S3 operation");
        rewind(err);
        got = fread(captured, 1, sizeof(captured) - 1, err);
        captured[got] = '\0';
        CHECK(strstr(captured, "releases/v9.9.9/") != NULL,
              "publish diagnostic includes the release prefix");
    }
    libaws_s3_client_free(client);
    if (err != NULL) {
        fclose(err);
    }
    (void)unlink(ok_path);
    (void)unlink(fail_path);
    (void)rmdir(dir);
}

/*
 * Fix 2 self-heal: the bootstrap CREATE succeeds, publish fails, and the
 * command exits failure. A re-run now sees the stack and takes the UPDATE
 * path (publish -> record) to completion.
 */
static void test_bootstrap_publish_failure_self_heals(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 0;
    f.rel_exists = 0;
    f.publish_rc = EIO;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_AWS,
          "bootstrap succeeds but publish failure exits 2");
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 1,
          "only the bootstrap change set ran before publish");
    CHECK(f.executed == 1, "the stack was created");
    config_free(cfg);

    /* The failed run left the stack in place; a re-run takes UPDATE. */
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    f.rel_exists = 0;
    f.publish_rc = 0;
    f.published_count = 0;
    f.executed = 0;
    f.trace_count = 0;
    f.create_param_count = 0;
    f.update_param_count = 0;
    f.create_tag_count = 0;
    f.update_tag_count = 0;
    cfg = load_config(&fx);
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "second run self-heals");
    CHECK(f.published_count == 1, "second run publishes the release");
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 1,
          "a single recording change set");
    CHECK(trace_index(&f, TRACE_PUBLISH) < trace_index(&f, TRACE_CREATE_CS),
          "UPDATE path publishes before recording");
    CHECK(f.last_type == LIBAWS_CFN_CHANGE_SET_TYPE_UPDATE, "recording is UPDATE");
    check_release_tags(&f, "v1.2.3", f.publish_sha);
    config_free(cfg);
}

static void test_local_preflight_fails_before_provenance(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.preflight_local_rc = CLI_EXIT_USAGE;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_USAGE,
          "local preflight failure is a usage error");
    CHECK(f.preflight_local_calls == 1, "local preflight ran once");
    CHECK(trace_index(&f, TRACE_PROVENANCE) < 0,
          "no provenance after a local preflight failure");
    CHECK(trace_index(&f, TRACE_AWS_INIT) < 0,
          "no AWS init after a local preflight failure");
    config_free(cfg);
}

static void test_first_deploy_publish_preflight_before_create(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 0;
    f.change_count = 1;
    f.preflight_publish_rc = CLI_EXIT_FRESHNESS;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_FRESHNESS,
          "publish preflight failure keeps its freshness class");
    CHECK(f.preflight_publish_calls == 1, "publish preflight ran once");
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 0,
          "no CREATE change set before publish prerequisites are proven");
    CHECK(trace_index(&f, TRACE_EXECUTE) < 0,
          "no stack was created before the publish preflight");
    CHECK(trace_index(&f, TRACE_PUBLISH) < 0,
          "no publish attempted after a preflight failure");
    config_free(cfg);
}

static void test_existing_deploy_rejects_empty_artifact_set(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;

    fixture_init(&fx);
    cfg = load_config(&fx);
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    f.change_count = 1;
    f.preflight_publish_rc = CLI_EXIT_FRESHNESS;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_FRESHNESS,
          "existing-stack empty publish set is a freshness error");
    CHECK(f.preflight_publish_calls == 1,
          "existing-stack deploy runs the publish preflight");
    CHECK(trace_index(&f, TRACE_PUBLISH) < 0,
          "no publish after an empty-set preflight failure");
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 0,
          "no change set before the local publish set is proven");
    config_free(cfg);
}


static void test_site_first_deploy_hook_and_record(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    char release_path[PATH_MAX];
    char expected_sha[65];

    fixture_init(&fx);
    fixture_install_site(&fx, release_path, sizeof(release_path));
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "site config loads");
    if (cfg == NULL) {
        return;
    }
    f.read_templates = 1;
    f.flip_stack_on_execute = 1;
    snprintf(f.provenance_commit, sizeof(f.provenance_commit), "%s", TEST_COMMIT);
    fake_set_site_outputs(&f);
    snprintf(f.release_files, sizeof(f.release_files), "%s", release_path);
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "site first deploy succeeds");
    CHECK(strcmp(f.last_stack, "demo-infra") == 0,
          "site deploy targets <project>-infra");
    CHECK(fake_param_value(&f, "ProjectName") != NULL &&
              strcmp(fake_param_value(&f, "ProjectName"), "demo") == 0,
          "ProjectName passed");
    CHECK(fake_param_value(&f, "CertificateArn") != NULL &&
              strstr(fake_param_value(&f, "CertificateArn"),
                     "certificate/abc") != NULL,
          "CertificateArn passed");
    CHECK(fake_param_value(&f, "DomainNames") != NULL &&
              strcmp(fake_param_value(&f, "DomainNames"),
                     "example.com,www.example.com") == 0,
          "DomainNames passed");
    CHECK(f.create_param_count > 0 &&
              strcmp(f.create_param_values[3], "") == 0,
          "bootstrap CREATE carries empty ReleaseTag");
    CHECK(trace_index(&f, TRACE_AMI_RESOLVE) < 0,
          "site deploy does not resolve AMIs");
    CHECK(trace_index(&f, TRACE_BUCKET) < 0,
          "site deploy does not name an artifact bucket");
    CHECK(trace_index(&f, TRACE_PUBLISH) < 0 &&
              trace_index(&f, TRACE_RELEASE_EXISTS) < 0,
          "site deploy performs no S3 release publish");
    CHECK(f.prune_calls == 0, "site deploy never prunes");
    CHECK(trace_index(&f, TRACE_LIVE) < 0,
          "site deploy does not count EC2 instances");

    CHECK(f.plugin_calls == 1, "plugin invoked exactly once");
    CHECK(f.plugin_dry_run == 0, "real deploy clears dry-run flag");
    CHECK(strcmp(f.plugin_repo_root, fx.root) == 0,
          "plugin cwd is the repo root");
    CHECK(strcmp(f.plugin_bazel_command, "bazel") == 0,
          "plugin uses BAZEL_COMMAND default");
    CHECK(strcmp(f.plugin_release_config, "release") == 0,
          "plugin uses BAZEL_RELEASE_CONFIG default");
    CHECK(strcmp(f.plugin_label, "//tools/site_deploy:site_deploy") == 0,
          "plugin label comes from DEPLOY_PLUGIN");
    CHECK(strcmp(f.plugin_tag, "v1.2.3") == 0, "plugin gets STACKCTL_TAG");
    CHECK(strcmp(f.plugin_commit, TEST_COMMIT) == 0,
          "plugin gets STACKCTL_COMMIT");
    CHECK(strcmp(f.plugin_region, "us-east-1") == 0,
          "plugin gets STACKCTL_REGION");
    CHECK(strcmp(f.plugin_project, "demo") == 0,
          "plugin gets STACKCTL_PROJECT");
    CHECK(strcmp(f.plugin_config_dir, fx.config_dir) == 0,
          "plugin gets STACKCTL_CONFIG_DIR");
    CHECK(strcmp(f.plugin_release_files, release_path) == 0,
          "plugin gets built RELEASE_TARGETS paths");
    CHECK(strcmp(f.plugin_distribution_id, "EDIST123") == 0,
          "plugin gets DistributionId output");
    CHECK(strcmp(f.plugin_distribution_domain,
                 "d111111abcdef8.cloudfront.net") == 0,
          "plugin gets DistributionDomainName output");
    CHECK(strcmp(f.plugin_site_bucket, "example.com") == 0,
          "plugin gets SiteBucketName output");
    CHECK(strcmp(f.plugin_video_bucket, "example.com-video") == 0,
          "plugin gets VideoBucketName output");

    CHECK(trace_index(&f, TRACE_PLUGIN) >
              trace_nth_index(&f, TRACE_EXECUTE, 1),
          "plugin runs after the stack update executes");
    CHECK(trace_index(&f, TRACE_PLUGIN) <
              trace_nth_index(&f, TRACE_CREATE_CS, 2),
          "plugin runs before the release record step");
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 2,
          "site deploy has apply and record change sets");

    CHECK(fake_param_value(&f, "ReleaseTag") != NULL &&
              strcmp(fake_param_value(&f, "ReleaseTag"), "v1.2.3") == 0,
          "record change set passes ReleaseTag");
    CHECK(is_sha256_hex(fake_param_value(&f, "ReleaseManifestSha256")),
          "record change set passes a sha256 ReleaseManifestSha256");
    CHECK(tag_value(&f, "stackctl:release-tag") != NULL &&
              strcmp(tag_value(&f, "stackctl:release-tag"), "v1.2.3") == 0,
          "record change set tags release-tag");
    CHECK(tag_value(&f, "stackctl:release-sha") != NULL &&
              strcmp(tag_value(&f, "stackctl:release-sha"),
                     fake_param_value(&f, "ReleaseManifestSha256")) == 0,
          "record change set tags release-sha");
    CHECK(deploy_site_manifest_sha_for_test(release_path, expected_sha,
                                            sizeof(expected_sha)) ==
              CLI_EXIT_OK,
          "site manifest sha test helper succeeds");
    CHECK(strcmp(fake_param_value(&f, "ReleaseManifestSha256"),
                 expected_sha) == 0,
          "manifest sha matches the built release artifact digest");
    config_free(cfg);
}

static void test_site_update_preserves_prior_then_records(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    char release_path[PATH_MAX];
    char prior_sha[65] = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

    fixture_init(&fx);
    fixture_install_site(&fx, release_path, sizeof(release_path));
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "site update config loads");
    if (cfg == NULL) {
        return;
    }
    f.read_templates = 1;
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    snprintf(f.provenance_commit, sizeof(f.provenance_commit), "%s", TEST_COMMIT);
    fake_set_site_outputs(&f);
    fake_set_prior_release_tags(&f, "v1.0.0", prior_sha);
    snprintf(f.release_files, sizeof(f.release_files), "%s", release_path);
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "site update deploy succeeds");
    CHECK(f.plugin_calls == 1, "update deploy invokes the plugin once");
    CHECK(fake_param_value(&f, "ReleaseTag") != NULL &&
              strcmp(fake_param_value(&f, "ReleaseTag"), "v1.2.3") == 0,
          "record updates ReleaseTag");
    CHECK(tag_value(&f, "stackctl:release-tag") != NULL &&
              strcmp(tag_value(&f, "stackctl:release-tag"), "v1.2.3") == 0,
          "record updates release tag");
    CHECK(trace_index(&f, TRACE_PLUGIN) >
              trace_nth_index(&f, TRACE_EXECUTE, 1),
          "plugin runs after the apply update");
    config_free(cfg);
}

static void test_site_plugin_failure_fails_without_record(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    char release_path[PATH_MAX];

    fixture_init(&fx);
    fixture_install_site(&fx, release_path, sizeof(release_path));
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "site plugin failure config loads");
    if (cfg == NULL) {
        return;
    }
    f.read_templates = 1;
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    snprintf(f.provenance_commit, sizeof(f.provenance_commit), "%s", TEST_COMMIT);
    fake_set_site_outputs(&f);
    snprintf(f.release_files, sizeof(f.release_files), "%s", release_path);
    f.plugin_rc = CLI_EXIT_AWS;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_AWS,
          "plugin non-zero exit fails the deploy");
    CHECK(f.plugin_calls == 1, "failing plugin invoked once");
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 1,
          "plugin failure prevents the release record change set");
    config_free(cfg);
}

static void test_site_dry_run_invokes_plugin_without_writes(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    char release_path[PATH_MAX];

    fixture_init(&fx);
    fixture_install_site(&fx, release_path, sizeof(release_path));
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "site dry-run config loads");
    if (cfg == NULL) {
        return;
    }
    f.read_templates = 1;
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    snprintf(f.provenance_commit, sizeof(f.provenance_commit), "%s", TEST_COMMIT);
    fake_set_site_outputs(&f);
    snprintf(f.release_files, sizeof(f.release_files), "%s", release_path);
    env = make_env(&f, cfg, &fx);
    env.dry_run = 1;
    CHECK(deploy_run(&env) == CLI_EXIT_OK, "site dry-run succeeds");
    CHECK(f.plugin_calls == 1, "dry-run invokes the plugin once");
    CHECK(f.plugin_dry_run == 1, "dry-run passes STACKCTL_DRY_RUN=1");
    CHECK(strcmp(f.plugin_distribution_id, "EDIST123") == 0,
          "dry-run passes existing stack outputs");
    CHECK(trace_count_tag(&f, TRACE_CREATE_CS) == 0,
          "dry-run creates no change set");
    CHECK(trace_count_tag(&f, TRACE_EXECUTE) == 0,
          "dry-run executes nothing");
    CHECK(f.executed == 0, "dry-run performs no stack mutation");
    CHECK(f.prune_calls == 0 && f.published_count == 0,
          "dry-run performs no publish or prune");
    config_free(cfg);
}

static void test_site_gates_block_before_mutation_and_plugin(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    char release_path[PATH_MAX];

    fixture_init(&fx);
    fixture_install_site(&fx, release_path, sizeof(release_path));
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "site gate config loads");
    if (cfg == NULL) {
        return;
    }
    f.read_templates = 1;
    f.stack_present = 1;
    f.status = LIBAWS_CFN_STACK_STATUS_UPDATE_COMPLETE;
    snprintf(f.provenance_commit, sizeof(f.provenance_commit), "%s", TEST_COMMIT);
    fake_set_site_outputs(&f);
    snprintf(f.release_files, sizeof(f.release_files), "%s", release_path);

    /* Wrong identity blocks before any change set or plugin run. */
    f.identity_rc = CLI_EXIT_VERIFY;
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_VERIFY,
          "site identity mismatch exits 3");
    CHECK(f.plugin_calls == 0 && f.executed == 0 &&
              trace_count_tag(&f, TRACE_CREATE_CS) == 0,
          "identity mismatch mutates nothing and skips the plugin");

    /* Provenance failure (missing/multiple tags, dirty tree, unsynced remote
     * all map through this shared gate) stops before AWS or the plugin. */
    {
        fake f2 = {0};

        f2.read_templates = 1;
        f2.provenance_rc = CLI_EXIT_VERIFY;
        env = make_env(&f2, cfg, &fx);
        CHECK(deploy_run(&env) == CLI_EXIT_VERIFY,
              "site provenance failure exits 3");
        CHECK(trace_index(&f2, TRACE_AWS_INIT) < 0 && f2.plugin_calls == 0,
              "provenance failure precedes AWS and plugin");
    }

    /* Freshness failure likewise stops before AWS or the plugin. */
    {
        fake f3 = {0};

        f3.read_templates = 1;
        snprintf(f3.provenance_commit, sizeof(f3.provenance_commit), "%s",
                 TEST_COMMIT);
        f3.freshness_rc = CLI_EXIT_FRESHNESS;
        env = make_env(&f3, cfg, &fx);
        CHECK(deploy_run(&env) == CLI_EXIT_FRESHNESS,
              "site freshness failure exits 6");
        CHECK(trace_index(&f3, TRACE_AWS_INIT) < 0 && f3.plugin_calls == 0,
              "freshness failure precedes AWS and plugin");
    }
    config_free(cfg);
}

static void test_site_template_validated_with_site_infra_mode(void) {
    fixture fx;
    fake f = {0};
    stackctl_config *cfg;
    deploy_env env;
    char release_path[PATH_MAX];

    fixture_init(&fx);
    fixture_install_canonical(&fx); /* instance template at the site path */
    fixture_write_site_env(&fx);
    snprintf(release_path, sizeof(release_path), "%s/site.tar.gz", fx.root);
    write_text(release_path, "site release payload\n");
    cfg = load_config(&fx);
    CHECK(cfg != NULL, "site invalid-template config loads");
    if (cfg == NULL) {
        return;
    }
    f.read_templates = 1;
    snprintf(f.provenance_commit, sizeof(f.provenance_commit), "%s", TEST_COMMIT);
    snprintf(f.release_files, sizeof(f.release_files), "%s", release_path);
    env = make_env(&f, cfg, &fx);
    CHECK(deploy_run(&env) == CLI_EXIT_USAGE,
          "instance template fails the site-infra contract");
    CHECK(trace_index(&f, TRACE_TEMPLATE) >= 0,
          "site deploy reads the consumer template");
    CHECK(trace_index(&f, TRACE_AWS_INIT) < 0 && f.plugin_calls == 0,
          "invalid site template aborts before AWS and plugin");
    config_free(cfg);
}

static void test_site_manifest_sha_contract(void) {
    char template[] = "/tmp/stackctl-sitesha-XXXXXX";
    char *dir = mkdtemp(template);
    char path[PATH_MAX];
    char sha1[65];
    char sha2[65];

    CHECK(dir != NULL, "site sha fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(path, sizeof(path), "%s/a.bin", dir);
    write_text(path, "hello\n");
    CHECK(deploy_site_manifest_sha_for_test(path, sha1, sizeof(sha1)) ==
              CLI_EXIT_OK,
          "site manifest sha reads a built file");
    CHECK(is_sha256_hex(sha1), "site manifest sha is 64 lowercase hex");
    write_text(path, "different\n");
    CHECK(deploy_site_manifest_sha_for_test(path, sha2, sizeof(sha2)) ==
              CLI_EXIT_OK,
          "site manifest sha recomputes");
    CHECK(strcmp(sha1, sha2) != 0, "site manifest sha changes with content");
    CHECK(deploy_site_manifest_sha_for_test("", sha1, sizeof(sha1)) ==
              CLI_EXIT_FRESHNESS,
          "empty release path list is a freshness error");
    snprintf(path, sizeof(path), "%s/missing.bin", dir);
    CHECK(deploy_site_manifest_sha_for_test(path, sha1, sizeof(sha1)) ==
              CLI_EXIT_FRESHNESS,
          "missing release file is a freshness error");
    snprintf(path, sizeof(path), "%s/a.bin", dir);
    (void)unlink(path);
    (void)rmdir(dir);
}

static void test_prod_plugin_runner_argv_env_streams_and_exit(void) {
    char template[] = "/tmp/stackctl-plugin-XXXXXX";
    char *dir = mkdtemp(template);
    char repo_root[PATH_MAX];
    char bazel_path[PATH_MAX];
    char capture_path[PATH_MAX];
    char out_path[PATH_MAX];
    char err_path[PATH_MAX];
    FILE *script;
    char *captured;
    int saved_out;
    int saved_err;
    int out_fd;
    int err_fd;
    int rc;
    deploy_plugin_invocation inv;

    CHECK(dir != NULL, "plugin runner fixture dir");
    if (dir == NULL) {
        return;
    }
    snprintf(repo_root, sizeof(repo_root), "%s/repo", dir);
    snprintf(bazel_path, sizeof(bazel_path), "%s/bazel", dir);
    snprintf(capture_path, sizeof(capture_path), "%s/capture.txt", dir);
    snprintf(out_path, sizeof(out_path), "%s/out.txt", dir);
    snprintf(err_path, sizeof(err_path), "%s/err.txt", dir);
    CHECK(mkdir(repo_root, 0700) == 0, "plugin repo root created");
    script = fopen(bazel_path, "w");
    CHECK(script != NULL, "fake plugin bazel opens");
    if (script == NULL) {
        return;
    }
    fprintf(script,
            "#!/bin/sh\n"
            "{\n"
            "  echo \"CWD:$PWD\"\n"
            "  for a in \"$@\"; do echo \"ARG:$a\"; done\n"
            "  echo \"ENV_TAG:$STACKCTL_TAG\"\n"
            "  echo \"ENV_COMMIT:$STACKCTL_COMMIT\"\n"
            "  echo \"ENV_REGION:$STACKCTL_REGION\"\n"
            "  echo \"ENV_PROJECT:$STACKCTL_PROJECT\"\n"
            "  echo \"ENV_CONFIG_DIR:$STACKCTL_CONFIG_DIR\"\n"
            "  echo \"ENV_RELEASE_FILES:$STACKCTL_RELEASE_FILES\"\n"
            "  echo \"ENV_DIST_ID:$STACKCTL_DISTRIBUTION_ID\"\n"
            "  echo \"ENV_DIST_DOMAIN:$STACKCTL_DISTRIBUTION_DOMAIN\"\n"
            "  echo \"ENV_SITE_BUCKET:$STACKCTL_SITE_BUCKET\"\n"
            "  echo \"ENV_VIDEO_BUCKET:$STACKCTL_VIDEO_BUCKET\"\n"
            "  if [ \"${STACKCTL_DRY_RUN+set}\" = set ]; then\n"
            "    echo \"ENV_DRY:$STACKCTL_DRY_RUN\"\n"
            "  else\n"
            "    echo \"ENV_DRY_UNSET\"\n"
            "  fi\n"
            "} > '%s'\n"
            "echo PLUGIN-OUT-LINE\n"
            "echo PLUGIN-ERR-LINE >&2\n"
            "exit ${PLUGIN_TEST_EXIT:-0}\n",
            capture_path);
    fclose(script);
    CHECK(chmod(bazel_path, 0755) == 0, "fake plugin bazel executable");

    memset(&inv, 0, sizeof(inv));
    inv.repo_root = repo_root;
    inv.bazel_command = bazel_path;
    inv.release_config = "release";
    inv.plugin_label = "//tools/site_deploy:site_deploy";
    inv.tag = "v9.9.9";
    inv.commit = TEST_COMMIT;
    inv.region = "us-west-2";
    inv.project = "demo";
    inv.config_dir = "/tmp/cfg dir";
    inv.release_files = "/tmp/one.tar.gz\n/tmp/two.txt";
    inv.distribution_id = "EDIST";
    inv.distribution_domain = "d.cloudfront.net";
    inv.site_bucket = "demo.example";
    inv.video_bucket = "demo.example-video";
    inv.dry_run = 0;

    /* Inherited STACKCTL_DRY_RUN must be cleared on a real deploy. */
    CHECK(setenv("STACKCTL_DRY_RUN", "stale", 1) == 0,
          "seed stale dry-run env");
    out_fd = open(out_path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    err_fd = open(err_path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    CHECK(out_fd >= 0 && err_fd >= 0, "stream capture files open");
    fflush(stdout);
    fflush(stderr);
    saved_out = dup(STDOUT_FILENO);
    saved_err = dup(STDERR_FILENO);
    (void)dup2(out_fd, STDOUT_FILENO);
    (void)dup2(err_fd, STDERR_FILENO);
    rc = deploy_prod_plugin_for_test(&inv);
    fflush(stdout);
    fflush(stderr);
    (void)dup2(saved_out, STDOUT_FILENO);
    (void)dup2(saved_err, STDERR_FILENO);
    close(saved_out);
    close(saved_err);
    close(out_fd);
    close(err_fd);
    (void)unsetenv("STACKCTL_DRY_RUN");
    CHECK(rc == CLI_EXIT_OK, "production plugin runner succeeds");
    captured = read_text_file(capture_path);
    CHECK(captured != NULL, "plugin argv/env capture reads");
    if (captured != NULL) {
        char expected[PATH_MAX + 32];

        snprintf(expected, sizeof(expected), "CWD:%s\n", repo_root);
        CHECK(strstr(captured, expected) != NULL,
              "plugin runs with cwd = repo root");
        CHECK(strstr(captured, "ARG:run\n") != NULL,
              "plugin argv starts with bazel run");
        CHECK(strstr(captured, "ARG:--config=release\n") != NULL,
              "plugin argv carries --config=<release config>");
        CHECK(strstr(captured, "ARG://tools/site_deploy:site_deploy\n") != NULL,
              "plugin argv carries the DEPLOY_PLUGIN label");
        CHECK(strstr(captured, "ARG:--\n") != NULL &&
                  strstr(captured, "ARG:deploy\n") != NULL,
              "plugin argv ends with -- deploy");
        CHECK(strstr(captured, "ENV_TAG:v9.9.9\n") != NULL,
              "STACKCTL_TAG in env");
        CHECK(strstr(captured, "ENV_COMMIT:" TEST_COMMIT "\n") != NULL,
              "STACKCTL_COMMIT in env");
        CHECK(strstr(captured, "ENV_REGION:us-west-2\n") != NULL,
              "STACKCTL_REGION in env");
        CHECK(strstr(captured, "ENV_PROJECT:demo\n") != NULL,
              "STACKCTL_PROJECT in env");
        CHECK(strstr(captured, "ENV_CONFIG_DIR:/tmp/cfg dir\n") != NULL,
              "STACKCTL_CONFIG_DIR in env");
        CHECK(strstr(captured, "ENV_RELEASE_FILES:/tmp/one.tar.gz\n") != NULL &&
                  strstr(captured, "/tmp/two.txt\n") != NULL,
              "STACKCTL_RELEASE_FILES carries all built paths");
        CHECK(strstr(captured, "ENV_DIST_ID:EDIST\n") != NULL,
              "STACKCTL_DISTRIBUTION_ID in env");
        CHECK(strstr(captured, "ENV_DIST_DOMAIN:d.cloudfront.net\n") != NULL,
              "STACKCTL_DISTRIBUTION_DOMAIN in env");
        CHECK(strstr(captured, "ENV_SITE_BUCKET:demo.example\n") != NULL,
              "STACKCTL_SITE_BUCKET in env");
        CHECK(strstr(captured, "ENV_VIDEO_BUCKET:demo.example-video\n") !=
                  NULL,
              "STACKCTL_VIDEO_BUCKET in env");
        CHECK(strstr(captured, "ENV_DRY_UNSET\n") != NULL,
              "non-dry-run clears STACKCTL_DRY_RUN");
        free(captured);
    }
    captured = read_text_file(out_path);
    CHECK(captured != NULL && strstr(captured, "PLUGIN-OUT-LINE") != NULL,
          "plugin stdout is streamed to the operator");
    free(captured);
    captured = read_text_file(err_path);
    CHECK(captured != NULL && strstr(captured, "PLUGIN-ERR-LINE") != NULL,
          "plugin stderr is streamed to the operator");
    free(captured);

    /* Dry-run passes STACKCTL_DRY_RUN=1 and a custom release config. */
    (void)unlink(capture_path);
    inv.dry_run = 1;
    inv.release_config = "release,ci";
    CHECK(deploy_prod_plugin_for_test(&inv) == CLI_EXIT_OK,
          "dry-run plugin invocation succeeds");
    captured = read_text_file(capture_path);
    CHECK(captured != NULL && strstr(captured, "ARG:--config=release,ci\n") !=
                                  NULL,
          "custom release config passed as one flag");
    if (captured != NULL) {
        CHECK(strstr(captured, "ENV_DRY:1\n") != NULL,
              "dry-run sets STACKCTL_DRY_RUN=1");
        free(captured);
    }

    /* Non-zero plugin exit propagates as a failed deploy with a diagnostic. */
    (void)unlink(capture_path);
    inv.dry_run = 0;
    CHECK(setenv("PLUGIN_TEST_EXIT", "23", 1) == 0,
          "seed plugin exit status");
    out_fd = open(out_path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    err_fd = open(err_path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    saved_out = dup(STDOUT_FILENO);
    saved_err = dup(STDERR_FILENO);
    (void)dup2(out_fd, STDOUT_FILENO);
    (void)dup2(err_fd, STDERR_FILENO);
    rc = deploy_prod_plugin_for_test(&inv);
    fflush(stdout);
    fflush(stderr);
    (void)dup2(saved_out, STDOUT_FILENO);
    (void)dup2(saved_err, STDERR_FILENO);
    close(saved_out);
    close(saved_err);
    close(out_fd);
    close(err_fd);
    (void)unsetenv("PLUGIN_TEST_EXIT");
    CHECK(rc == CLI_EXIT_AWS, "non-zero plugin exit fails the deploy");
    captured = read_text_file(err_path);
    CHECK(captured != NULL && strstr(captured, "23") != NULL,
          "plugin failure diagnostic names the exit status");
    free(captured);

    (void)unlink(capture_path);
    (void)unlink(out_path);
    (void)unlink(err_path);
    (void)unlink(bazel_path);
    (void)rmdir(repo_root);
    (void)rmdir(dir);
}

int main(void) {
    test_prod_aws_init_installs_abort_hook();
    test_prod_freshness_builds_valid_bazel_commands();
    test_tag_is_semver_contract();
    test_prod_freshness_requires_release_config();
    test_prod_publish_cquery_uses_set_expr();
    test_prod_preflight_artifacts_reused_for_publish();
    test_prod_cquery_resolves_paths_against_repo_root();
    test_targets_csv_to_list();
    test_cquery_expr();
    test_null_env();
    test_provenance_failure();
    test_ambiguous_tag_is_usage();
    test_ambiguous_tag_error_names_tags();
    test_ambiguous_tag_error_marks_truncation();
    test_prod_provenance_ambiguous_names_tags();
    test_prod_provenance_resolves_tag_and_commit();
    test_prod_provenance_one_remote_unsynced_fails();
    test_prod_provenance_no_remotes_fails();
    test_prod_provenance_dirty_tree_allow_disallow();
    test_fresh_deploy_ignores_allow_dirty_without_skip_build();
    test_skip_build_honors_allow_dirty();
    test_rollback_missing_lists_available_releases();
    test_collect_release_tags_needs_manifest();
    test_wait_stack_signal_diagnostic();
    test_prune_all_unverifiable_still_exit_ok();
    test_freshness_failure_is_6();
    test_skip_build_bypasses_freshness();
    test_ami_preflight_failure_is_usage();
    test_in_progress_stack_is_aws();
    test_stack_state_recovery_guidance();
    test_first_deploy_bootstraps_then_records();
    test_publish_failure_is_diagnostic();
    test_bootstrap_publish_failure_self_heals();
    test_update_tags_release_identity();
    test_rollback_existing_tag_skips_gates_and_publish();
    test_rollback_missing_tag_is_verify();
    test_existing_release_verify_failure_is_verify();
    test_publish_failure_is_aws();
    test_publish_local_failure_is_freshness();
    test_prod_publish_preflight_rejects_empty_set();
    test_empty_change_set_skips_execute();
    test_no_changes_redeploy_is_success();
    test_dry_run_is_fully_dry();
    test_ingress_indexed_params();
    test_ddns_params();
    test_spot_alert_params();
    test_image_builder_parent_image_param();
    test_identity_guard();
    test_decline_and_noninteractive();
    test_execute_failure_is_aws();
    test_idempotent_redeploy_uses_existing_release();
    test_skip_build_against_immutable_tag_is_verify();
    test_publish_readback_before_record();
    test_prune_runs_after_execute();
    test_prune_selection();
    test_prune_verify_keeps_one_failure();
    test_prune_verify_all_verifiable();
    test_prune_verify_all_fail_keeps_everything();
    test_prune_verify_caps_at_twenty();
    test_cheap_verify_rejects_zero_member_manifest();
    test_manifest_line_sha_first();
    test_shell_quote_escapes();
    test_iso8601_parser();
    test_live_instance_count_queried();
    test_param_diff_listing();
    test_json_preview_has_structured_param_diff();
    test_template_override_valid_is_used_and_checked();
    test_template_override_invalid_aborts_before_aws();
    test_no_override_uses_canonical_template();
    test_ami_params_only_when_pinned();
    test_local_preflight_fails_before_provenance();
    test_first_deploy_publish_preflight_before_create();
    test_existing_deploy_rejects_empty_artifact_set();
    test_site_first_deploy_hook_and_record();
    test_site_update_preserves_prior_then_records();
    test_site_plugin_failure_fails_without_record();
    test_site_dry_run_invokes_plugin_without_writes();
    test_site_gates_block_before_mutation_and_plugin();
    test_site_template_validated_with_site_infra_mode();
    test_site_manifest_sha_contract();
    test_prod_plugin_runner_argv_env_streams_and_exit();

    if (failures != 0) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("deploy_test: ok\n");
    return 0;
}
