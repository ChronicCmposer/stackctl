# Defect log — cboyle.dev plan phase 05 (stackctl deploy site path + DEPLOY_PLUGIN hook)

- Date: 2026-12-18
- Repo: /var/lib/opencode/dev/stackctl @ f4c3374 (base; phases 01-05 in working tree)
- Scope: `core/cli/deploy/deploy.c`, `core/cli/deploy/deploy_internal.h`,
  `core/cli/deploy/deploy_test.c`, `core/cli/deploy/BUILD.bazel`
- Tests: `bazel query 'tests(//core/cli/deploy/...)'` -> `//core/cli/deploy:deploy_test`;
  `bazel test //core/cli/deploy/...` PASS; `bazel build //:stackctl` PASS;
  `bazel test //...` (39/39 PASS); `bazel run //tools/lint:lint-shell` PASS;
  `git diff --check` clean

| ID | Category | Sev | Location | Description | Resolution |
| --- | --- | --- | --- | --- | --- |
| D-05-01 | Failure-mode/Edge | Medium | `deploy.c:3505` | NULL `AMI_POLICY` strcmp on site | Fixed: `!site` guard |
| D-05-02 | Missing/Underspecified | Low | `deploy.c` | Site release sha undefined | Fixed: local digest |
| D-05-03 | Risk/Privacy/Security | Medium | `deploy.c` | No prompt before plugin write | Fixed: confirm |
| D-05-04 | Failure-mode/Edge | Low | `deploy.c` dry-run | Empty outputs on first dry-run | Open — plugin handles |
| D-05-05 | Process/Usability | Low | `README.md` | Site deploy docs missing | Open — phase 08 docs |

Self-review also checked: env var names match the contract exactly (`STACKCTL_TAG`,
`STACKCTL_COMMIT`, `STACKCTL_REGION`, `STACKCTL_PROJECT`, `STACKCTL_CONFIG_DIR`,
`STACKCTL_RELEASE_FILES`, `STACKCTL_DISTRIBUTION_ID`, `STACKCTL_DISTRIBUTION_DOMAIN`,
`STACKCTL_SITE_BUCKET`, `STACKCTL_VIDEO_BUCKET`, and `STACKCTL_DRY_RUN=1` only on dry-run);
the plugin is launched via `BAZEL_COMMAND run --config=<BAZEL_RELEASE_CONFIG> <label> -- deploy`
with `execvp` (no shell string), cwd = repo root, inherited stdout/stderr, and non-zero exit
propagation; one plugin invocation per deploy; no `--tag` path for site; no prune/S3 publish
for site; tests re-run after the final edit.
