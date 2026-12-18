/*
 * deploy_internal.h — injectable seams for the deploy verb.
 *
 * Deploy is a release-publish + CloudFormation-update pipeline. Each stage is a
 * vtable entry (git provenance, freshness, S3 release publish/verify, AMI
 * preflight, CFN change set, confirmation) so unit tests can assert order,
 * idempotency and failure semantics without git, bazel, credentials or network.
 *
 * Optional stages return a frozen cli_exit_code directly (0 on success) where
 * the failure class is part of the spec: provenance -> 1/3, freshness -> 6,
 * release verification -> 3, AWS-bound operations -> 2.
 */

#ifndef STACKCTL_CLI_DEPLOY_INTERNAL_H
#define STACKCTL_CLI_DEPLOY_INTERNAL_H

#include <stddef.h>
#include <stdio.h>

#include "libaws/cfn.h"
#include "cli.h"
#include "deploy.h"
#include "libaws/s3.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Environment contract passed to the project-owned site deploy plugin. The
 * plugin owns archives, S3 layout and topology; stackctl supplies only the
 * release identity, config context, built release paths and stack outputs.
 */
typedef struct deploy_plugin_invocation {
    const char *repo_root;
    const char *bazel_command;
    const char *release_config;
    const char *plugin_label;
    const char *tag;
    const char *commit;
    const char *region;
    const char *project;
    const char *config_dir;
    const char *release_files; /* newline-separated absolute paths */
    const char *distribution_id;
    const char *distribution_domain;
    const char *site_bucket;
    const char *video_bucket;
    int dry_run;
} deploy_plugin_invocation;

typedef struct deploy_ops {
    /*
     * Local tool/repository preflight: resolve git when `require_git`, resolve
     * the configured BAZEL_COMMAND when `require_bazel`, and confirm the repo
     * root is a Git work tree. Returns 0 or CLI_EXIT_USAGE.
     */
    int (*preflight_local)(void *ud, const char *repo_root,
                           const char *bazel_command, int require_git,
                           int require_bazel);
    /*
     * Prove the local publish path before a first-deploy bootstrap: enumerate
     * the release artifacts and confirm each is present and readable. Returns
     * 0 or a usage/freshness exit code.
     */
    int (*preflight_publish)(void *ud, const char *repo_root,
                             const char *targets);
    /* Provenance: fills `tag` and the validated HEAD `commit` on success;
     * returns 0, CLI_EXIT_USAGE (ambiguous) or CLI_EXIT_VERIFY
     * (missing/annotated/dirty/all-remotes/bad commit). */
    int (*git_provenance)(void *ud, const char *repo_root, int allow_dirty,
                          char *tag, size_t tag_cap, char *commit,
                          size_t commit_cap);
    /* Freshness: returns 0 or CLI_EXIT_FRESHNESS. */
    int (*freshness)(void *ud, const char *repo_root, const char *targets);
    /* Account-derived artifact bucket name. */
    int (*resolve_bucket)(void *ud, const char *project, const char *region,
                          char *out, size_t cap);
    /* Effective AMI for one arch (pinned/ssm/baked per AMI_POLICY). */
    int (*resolve_ami)(void *ud, const stackctl_config *cfg, const char *region,
                       const char *arch, char *out, size_t cap);
    /* Does the AMI resolve in the region? */
    int (*ami_exists)(void *ud, const char *region, const char *ami, int *found);
    /* Complete, verified manifest present under releases/<tag>/? */
    int (*release_exists)(void *ud, const char *bucket, const char *tag,
                          int *exists);
    /* Verify the existing release by read-back; fills its manifest sha256. */
    int (*verify_release)(void *ud, const char *bucket, const char *tag,
                          char *sha_out, size_t cap);
    /* Cheap verify for prune (F7): GET the manifest, HEAD every member; no
     * payload re-hash. Same parameter list as verify_release. */
    int (*verify_release_cheap)(void *ud, const char *bucket, const char *tag,
                                char *sha_out, size_t cap);
    /* Publish a new release (sidecars, objects, manifest) and verify; fills the
     * manifest sha256. */
    int (*publish_release)(void *ud, const char *bucket, const char *tag,
                           const char *repo_root, const char *targets,
                           char *sha_out, size_t cap);
    /* F15: list manifest-bearing release tags, comma-separated, from a single
     * ListObjectsV2 page of releases/. Optional: NULL falls back to the
     * `stackctl status` hint. */
    int (*list_releases)(void *ud, const char *bucket, char *out, size_t cap);

    /* Count running/pending Project-tagged instances (best effort preview). */
    int (*count_live_instances)(void *ud, const char *region, int *count);
    /* Prune old releases (spec §7.4). Protections always win. */
    int (*prune_releases)(void *ud, const char *bucket, const char *pinned_tag,
                          const char *previous_tag, const char *just_uploaded);

    int (*aws_init)(void *ud, const char *profile, libaws_ctx **out);
    void (*aws_free)(void *ud, libaws_ctx *aws);
    /* Verify the caller is the project IAM user (F3). Optional: when NULL the
     * guard is skipped (tests that do not exercise it). */
    int (*assert_identity)(void *ud, libaws_ctx *aws, const char *project);
    int (*cfn_create)(void *ud, libaws_ctx *aws, libaws_cfn_client **out);
    void (*cfn_destroy)(void *ud, libaws_cfn_client *client);
    int (*describe_stacks)(void *ud, libaws_cfn_client *client, const char *region,
                           const char *stack_name, libaws_cfn_stack_list *out);
    void (*stack_list_free)(void *ud, libaws_cfn_stack_list *list);
    int (*create_change_set)(void *ud, libaws_cfn_client *client, const char *region,
                             const libaws_cfn_change_set_spec *spec,
                             libaws_cfn_change_set_result *out);
    int (*wait_change_set)(void *ud, libaws_cfn_client *client, const char *region,
                           const char *stack_name, const char *change_set_name,
                           int attempts, int interval_sec, int *timed_out,
                           int *no_changes);
    int (*describe_change_set)(void *ud, libaws_cfn_client *client, const char *region,
                               const char *stack_name,
                               const char *change_set_name,
                               libaws_cfn_change_set *out);
    void (*change_set_free)(void *ud, libaws_cfn_change_set *change_set);
    int (*execute_change_set)(void *ud, libaws_cfn_client *client, const char *region,
                              const char *stack_name,
                              const char *change_set_name);
    int (*delete_change_set)(void *ud, libaws_cfn_client *client, const char *region,
                             const char *stack_name,
                             const char *change_set_name);
    int (*wait_stack)(void *ud, libaws_cfn_client *client, const char *region,
                      const char *stack_name, libaws_cfn_wait_operation operation,
                      int attempts, int interval_sec, int *timed_out);
    int (*delete_stack)(void *ud, libaws_cfn_client *client, const char *region,
                        const char *stack_name);
    /* Optional: read the canonical template body from the checkout. NULL => "". */
    int (*read_template)(void *ud, const char *repo_root, char **body_out);
    /* Optional: read a fully resolved template path (canonical or override).
     * When set, deploy runs the §6.3 structural checker before any AWS call. */
    int (*read_template_path)(void *ud, const char *path, char **body_out);
    /* Site-kind hooks. resolve_release_files returns the built RELEASE_TARGETS
     * output paths, newline-separated. run_deploy_plugin invokes the project
     * owned DEPLOY_PLUGIN once. Both are required for PROJECT_KIND=site. */
    int (*resolve_release_files)(void *ud, const char *repo_root,
                                 const char *targets, char **paths_out);
    int (*run_deploy_plugin)(void *ud,
                             const deploy_plugin_invocation *invocation);
} deploy_ops;

typedef struct deploy_env {
    const stackctl_config *cfg;
    const char *config_dir;
    const char *tag_arg; /* --tag <vX.Y.Z> rollback, or NULL */
    int allow_dirty;
    int skip_build;
    int yes;
    int dry_run;
    int json;
    FILE *out;
    FILE *err;

    char tag[128];          /* resolved release tag */
    char commit[65];        /* validated HEAD commit (40-64 lowercase hex) */
    char previous_tag[128]; /* tag recorded immediately before this one */
    char manifest_sha[65];  /* verified/published manifest sha256 */
    int executed;           /* stack update executed */

    const deploy_ops *ops;
    void *ops_ud;
    int (*confirm)(void *ud, const char *prompt);
    void *confirm_ud;
} deploy_env;

/* One release prefix considered by the prune selector (spec §7.4). */
typedef struct deploy_release_entry {
    char tag[128];
    long long manifest_epoch; /* manifest LastModified; 0 = no manifest */
    long long newest_epoch;   /* newest object LastModified in the prefix */
    int delete_me;            /* set by deploy_prune_mark() */
} deploy_release_entry;

/*
 * Parse an S3 ISO-8601 timestamp (`2024-01-02T15:04:05.000Z`) to epoch seconds.
 * Returns 0 on success, EINVAL on a malformed value.
 */
int deploy_iso8601_to_epoch(const char *iso, long long *out);

/*
 * Mark which release entries the prune stage deletes. Keeps the 10 newest
 * manifest-bearing releases (by manifest LastModified), never deletes a
 * protected tag (pinned/previous/just-uploaded), and deletes manifest-less
 * garbage prefixes older than 24 h. Unverifiable entries are kept. Returns the
 * number of marked entries.
 */
size_t deploy_prune_mark(deploy_release_entry *entries, size_t count,
                         const char *pinned, const char *previous,
                         const char *just_uploaded, long long now_epoch);

/* Maximum candidates cheap-verified per prune run (F7). */
#define DEPLOY_PRUNE_VERIFY_CAP 20

/*
 * publish_release() returns this (not an errno) when the local release
 * enumeration or artifact read fails. publish_and_verify() maps it to a local
 * freshness/usage exit class rather than CLI_EXIT_AWS.
 */
#define DEPLOY_PUBLISH_LOCAL_ERROR 2001

/* Outcome counters for deploy_prune_verify(). */
typedef struct deploy_prune_result {
    size_t candidates;         /* marked candidates considered */
    size_t verified;           /* cheap-verified, still deletable */
    size_t kept_unverifiable;  /* failed verify, kept */
    size_t deferred;           /* over the cap, kept for the next run */
} deploy_prune_result;

/*
 * Apply cheap verification to the entries already marked for deletion by
 * deploy_prune_mark() (F7). At most `cap` marked candidates are verified; each
 * one that fails `verify` is un-marked and kept, with a one-line stderr warning.
 * Candidates over the cap are un-marked and counted as deferred. When any
 * candidate is kept, a `N release(s) kept: unverifiable` summary is written.
 * Returns the number of entries left marked for deletion.
 */
size_t deploy_prune_verify(deploy_release_entry *entries, size_t count,
                           size_t cap,
                           int (*verify)(void *ud, const char *tag), void *ud,
                           deploy_prune_result *result, FILE *err);

/*
 * F14: scan `git tag --points-at HEAD` output and format the ambiguity
 * diagnostic naming every vX.Y.Z tag. Returns the number of release tags
 * found; writes to `out` only when more than one is present.
 */
size_t deploy_ambiguous_tag_error(const char *tags_output, char *out,
                                  size_t cap);

/*
 * F15: collect the tags of manifest-bearing `releases/<tag>/` prefixes from a
 * single ListObjectsV2 page. Writes them comma-separated to `out` and returns
 * the count. Bounded to one page (S3 caps ListObjectsV2 at 1000 keys).
 */
size_t deploy_collect_release_tags(const libaws_s3_object_list *listing, char *out,
                                   size_t cap);

/* Format one manifest line: `<sha256>  <member>\n` (sha first, two spaces). */
int deploy_manifest_line(const char *sha, const char *member, char *out,
                         size_t cap);

/*
 * Write a human-readable per-parameter diff between the current stack's
 * parameters (`current`, or NULL for a brand-new stack) and the planned
 * `params`. Each changed parameter is rendered as
 *   <name>: Added = <new>
 *   <name>: Changed: <old> -> <new>
 *   <name>: Removed = <old>
 * prefixed by a `parameter changes:` header. Prints nothing and returns 0 when
 * there are no differences.
 */
size_t deploy_param_diff_write(FILE *out, const libaws_cfn_stack *current,
                               const libaws_cfn_parameter *params,
                               size_t param_count);

/* Single-quote `in` for POSIX sh, escaping embedded single quotes. */
int deploy_shell_quote(const char *in, char *out, size_t cap);

/*
 * Convert a comma-separated Bazel target list into a space-separated list
 * suitable for `bazel build --check_up_to_date`. Returns 0, EINVAL for a
 * NULL/empty list or an empty/invalid field (charset: A-Za-z0-9 / : . _ + ~ - %),
 * or ENAMETOOLONG when `out` is too small.
 */
int deploy_targets_csv_to_list(const char *csv, char *out, size_t cap);

/*
 * Build the `set(...)` query expression for `bazel cquery --output=files` from
 * a comma-separated target list, e.g. `//:a,//:b` -> `set(//:a //:b)`. The
 * result contains spaces and parentheses, so callers must single-quote it in a
 * shell command. Returns 0, EINVAL, or ENAMETOOLONG.
 */
int deploy_cquery_expr(const char *csv, char *out, size_t cap);

/* Run the verb body; returns a frozen cli_exit_code value. */
int deploy_run(deploy_env *env);

/* Test-only override consumed by cli_cmd_deploy(). */
void deploy_set_ops_for_test(const deploy_ops *ops, void *ud);

/* Test-only: the production aws_init seam, so tests can assert the signal
 * abort hook is installed on a real client. */
int deploy_prod_aws_init_for_test(const char *profile, libaws_ctx **out);

/* Test-only: the production git-provenance seam, so tests drive the real
 * tag scan and ambiguity diagnostic rather than an injected stub. */
int deploy_prod_provenance_for_test(const char *repo_root, int allow_dirty,
                                    char *tag, size_t tag_cap, char *commit,
                                    size_t commit_cap);

/* Test-only: the release-tag validator used by the provenance, rollback and
 * freshness paths. Exposed so the exact `vX.Y.Z` contract is tested directly. */
int deploy_tag_is_semver_for_test(const char *tag);

/* Test-only: parse a manifest and cheap-verify its members. A `manifest` with
 * no member lines returns CLI_EXIT_VERIFY before any S3 call, so tests pass
 * NULL for the client. */
int deploy_cheap_verify_manifest_for_test(const char *bucket, const char *tag,
                                          char *manifest);

/* Test-only: the production freshness seam, so tests drive the real bazel
 * command construction (release --config flag, cquery set expression + build
 * target list) against a fake `bazel` on disk rather than an injected stub.
 * `release_config` is the BAZEL_RELEASE_CONFIG value. */
int deploy_prod_freshness_for_test(const char *repo_root, const char *bazel,
                                   const char *targets,
                                   const char *release_config);

/* Test-only: the production publish cquery seam, capturing the output paths of
 * the real `bazel cquery --output=files` invocation with the release config. */
int deploy_prod_cquery_files_for_test(const char *repo_root, const char *bazel,
                                      const char *targets,
                                      const char *release_config,
                                      char **paths_out);

/* Test-only: run the production publish preflight and then take its cached
 * artifact list through the publish reuse path, proving cquery runs once. */
int deploy_prod_publish_paths_after_preflight_for_test(
    const char *repo_root, const char *bazel, const char *targets,
    const char *release_config, char **paths_out);

/* Test-only: the production publish preflight, driving the real cquery. */
int deploy_prod_preflight_publish_for_test(const char *repo_root,
                                           const char *bazel,
                                           const char *targets,
                                           const char *release_config,
                                           FILE *err);

/* Test-only: drive the production publish path (partial-prefix wipe, sidecar +
 * object PUTs, manifest PUT) with an injected S3 client and diagnostics
 * stream. `paths` is a newline-separated list of local artifact paths. */
int deploy_prod_publish_paths_for_test(libaws_s3_client *client, const char *bucket,
                                       const char *tag, const char *paths,
                                       FILE *err, char *sha_out, size_t cap);

/* Test-only: run the production site plugin runner (BAZEL_COMMAND run ...)
 * against a real checkout root and fake bazel executable. */
int deploy_prod_plugin_for_test(const deploy_plugin_invocation *invocation);

/* Test-only: compute the site release manifest sha256 from built release
 * output paths (newline-separated). */
int deploy_site_manifest_sha_for_test(const char *paths, char *sha_out,
                                      size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* STACKCTL_CLI_DEPLOY_INTERNAL_H */
