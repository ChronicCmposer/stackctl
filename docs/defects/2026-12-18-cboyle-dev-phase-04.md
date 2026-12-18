# Defect log — cboyle.dev plan phase 04 (stackctl site provision + verb guards + status)

- Date: 2026-12-18
- Repo: /var/lib/opencode/dev/stackctl @ f4c3374 (base; phases 01-04 in working tree)
- Scope: `core/cli/cli.h`, `core/cli/common/cli_output.c`, `core/cli/provision/*`,
  `core/cli/status/*`, `core/cli/launch/launch.c`, `core/cli/launch/common/instance*.{c,h}`,
  `core/cli/terminate/terminate.c`, `core/cli/logs/logs.c`, `core/cli/startstop/startstop.c`,
  `core/cli/reset_ddns/reset_ddns.c`, `core/cli/refresh_ami/refresh_ami.c`,
  `core/cli/deploy/deploy.c`, `tests/cli/site_guards_test.sh`, `tests/cli/BUILD.bazel`,
  `tests/BUILD.bazel`
- Tests: `bazel query 'tests(//core/cli/...)'`; `bazel test //core/cli/... //tests/cli:site_guards_test`
  (18/18 PASS); `bazel build //:stackctl` (PASS); `bazel test //...` (39/39 PASS);
  `git diff --check` (clean)

| ID | Category | Severity | Location | Description | Resolution |
| --- | --- | --- | --- | --- | --- |
| D-04-01 | Factual | Medium | `status.c:1248` | Aliases reused a stack buffer. | Fixed: `add_strcpy`. |
| D-04-02 | Process/Usability | Low | `README.md:302` | Docs lack site provision/status/guards. | Open — docs stage. |

Self-review also checked: site provision validates with `TC_MODE_SITE_OPERATOR`, passes only
`ProjectName`/`SiteBucketName`/`VideoBucketName`, skips CI-user lifecycle, and references no
`InstanceRoleArn`/`InstanceProfileArn`; every listed guard names the verb and
`PROJECT_KIND=site` and exits 1; site status omits instance/DDNS/bindings sections; instance
provision/status output is unchanged; tests re-run after the final edit.
