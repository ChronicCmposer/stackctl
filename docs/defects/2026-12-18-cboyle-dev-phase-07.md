# Defect log — cboyle.dev plan phase 07 (stackctl release archives)

- Date: 2026-12-18
- Repo: /var/lib/opencode/dev/stackctl @ f4c3374 (phases 01-07 released as v0.4.0)
- Scope: `BUILD.bazel`, `MODULE.bazel`, `VERSION`, `rules/**`, `README.md`,
  `deploy/stackctl-site-*.yaml`, `docs/defects/2026-12-18-cboyle-dev-phase-01.md`
- Tests: `bazel query 'tests(//...)'`; `bazel test //...` 41/41 PASS;
  `bazel build //:release_tars` PASS; `bazel run //tools/lint:lint-markdown` PASS;
  `bazel run //tools/lint:lint-yaml` PASS; archive member/mode/ELF checks PASS;
  `bazel build --config=release //:release_tars` and `bazel run --config=release //:publish`
  run on the clean tagged `main` (results in final report).

| ID | Category | Severity | Location | Description | Resolution |
| --- | --- | --- | --- | --- | --- |
| D-07-01 | Failure-mode/Edge | Medium | `dispatch.c:229` | Version `unknown` outside repo. | Open — see note. |
| D-07-02 | Consistency | Low | `MODULE.bazel` | Pre-existing buildifier diff. | Open — pre-existing. |
| D-07-03 | Consistency | Low | `MODULE.bazel:29` | Direct-dep warning after rules_pkg. | Fixed: bumped 1.9.0. |
| D-07-04 | Process/Usability | Low | `phase-01.md:6` | Long lines failed markdown lint. | Fixed: wrapped lines. |
| D-07-05 | Process/Usability | Low | repo root | Untracked vgcore blocked preflight. | Fixed: moved out. |

Notes:

- D-07-01: verified by extracting `stackctl-linux-arm64.tar.gz` and running
  `stackctl --version` from `/tmp` → `stackctl unknown (spec rev 9)`; from a
  directory containing `VERSION` it prints `stackctl 0.4.0 (spec rev 9)`. The
  archive convention forbids shipping `VERSION`; a later CLI change should
  embed the release version without breaking `VERSION` as source of truth.
- D-07-02: buildifier still requests `MODULE.bazel` reformatting unrelated to
  this phase; `BUILD.bazel`, `rules/BUILD.bazel`, `rules/arch_transition.bzl`
  and `rules/publish.bzl` are clean.
- D-07-03: adding `rules_pkg@1.3.0` resolved `bazel_skylib@1.9.0`; the direct
  dependency was updated to silence the direct-dependencies warning.
