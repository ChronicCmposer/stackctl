# Defect log — cboyle.dev plan phase 06

- Date: 2026-12-18
- Repo: /var/lib/opencode/dev/stackctl @ f4c3374 (uncommitted)
- Scope: `third_party/workspace-tools/**`, `.bazelrc`, `MODULE.bazel`,
  `rules/**`, `tools/build_info/**`, `BUILD.bazel`, `README.md`
- Tests: `bazel test //...` 41/41 PASS; `bazel build //:stackctl
  //:stackctl_build_info` PASS; `--config=lint-c` PASS; `lint-shell` PASS;
  `pin_test` and `build_info_test` PASS; local stamped simulation PASS.

| ID | Category | Severity | Location | Description | Resolution |
| --- | --- | --- | --- | --- | --- |
| D-06-01 | Consistency | Low | `MODULE.bazel` | Pre-existing lint-starlark failures. | Open — pre-existing. |
| D-06-02 | Process/Usability | Low | `.gitignore` | `MODULE.bazel.lock` ignored/untracked. | Open — local regen. |
| D-06-03 | Failure-mode/Edge | Low | `README.md` | Live release needs clean tagged tree. | Open — Stage 07 build. |
| D-06-04 | Consistency | Low | `dispatch.c:521` | `--version` reads `VERSION`, not stamp. | Open — accepted. |

Notes:

- D-06-01: buildifier reports reformat on many untouched files; the new
  Starlark files were formatted and are lint-clean. The pre-existing
  `MODULE.bazel` double blank line is left untouched.
- D-06-02: `.gitignore` is orchestrator-owned; Bazel refreshed the untracked
  lockfile locally for the new workspace-tools repository.
- D-06-03: the working tree is intentionally dirty and untagged, so
  `bazel build --config=release //:stackctl_build_info` fails the strict
  preflight as designed. Stamped stamping and `BUILD-INFO.txt` output were
  verified with a clean annotated-tag two-remote local simulation of
  `workspace_status` and `build_info_writer`. Stage 07 runs the real build.
- D-06-04: `stackctl --version` prints the committed `VERSION` (0.3.4), not
  `STABLE_GIT_TAG`; this preserves `VERSION` semantics and the consistency
  test. README documents that the release tag must match `VERSION`.

No Critical or High severity defects were found in Phase 06 scope.
