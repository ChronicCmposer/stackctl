# Defect log — cboyle.dev plan phase 01 (stackctl site config)

- Date: 2026-12-18
- Repo: /var/lib/opencode/dev/stackctl @ f4c3374 (base commit; phase 01 changes in working tree)
- Scope: `core/config/config.c`, `core/config/config.h`, `core/config/config_test.c`, `README.md`
- Tests: `bazel test //core/config:config_test` (PASS), `bazel test //...` (38 tests PASS),
  `bazel build //:stackctl` (PASS), `bazel build --config=lint-c //core/config/...` (PASS),
  `bazel run //tools/lint:lint-markdown` (PASS)

| ID | Category | Severity | Location | Description | Resolution |
| --- | --- | --- | --- | --- | --- |
| D-01-01 | Consistency | Medium | `docs/onboarding.md:122` | Allowlist 37 vs 41. | Open — later docs. |
