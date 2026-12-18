# Defect log — cboyle.dev plan phase 02 (stackctl site template checker modes)

- Date: 2026-12-18
- Repo: /var/lib/opencode/dev/stackctl @ f4c3374 (base; phase 02 changes in working tree)
- Scope: `deploy/check/*` (checker, CLI modes, tests, fixtures, BUILD) and README mode line
- Tests: `bazel test //deploy/check:template_check_test` (PASS); `bazel test //...` (38 PASS);
  `bazel build //:stackctl` (PASS); `bazel build --config=lint-c //deploy/check/...` (PASS);
  `bazel run //tools/lint:lint-yaml` (PASS); `git diff --check` (clean)

|ID|Category|Severity|Location|Description|Resolution|
|---|---|---|---|---|---|
|D-02-01|Missing/Underspecified|Medium|template_check.c:3802|Site infra accepted >=2 buckets.|Fixed: require ==2.|
|D-02-02|Risk/Privacy/Security|Medium|template_check.c:3579|Grant scan ignored Effect.|Fixed: require Allow.|
|D-02-03|Process/Usability|Low|deploy/check/BUILD.bazel:69|Pre-existing unsorted data entries.|Fixed: buildifier.|
|D-02-04|Process/Usability|Low|phase-01 defect log line 6|Two lines exceed 120 columns.|Open: later docs cleanup.|
|D-02-05|Process/Usability|Low|core/cli/*/BUILD.bazel|Lint-starlark wants reformat (untouched).|Open: separate cleanup.|

Self-review also checked: each invalid fixture emits exactly one diagnostic; messages name the
template/param/output/property; existing operator/infra tests unchanged; CLI mode dispatch works
for `site-operator` and `site-infra`. No other defects found.
