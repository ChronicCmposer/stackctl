# 2026-12-12 deploy provenance and freshness defects

## Summary

`stackctl deploy` resolved only the release tag and never reused the commit it
already read from `git rev-parse HEAD`. The freshness gate and the publish
cquery therefore ran Bazel without the `GIT_TAG`/`GIT_COMMIT` provenance env
that the consumer's stamped build uses, so correctly stamped artifacts looked
stale and publish enumeration could select a different configuration/output
tree. The tag validator was also looser than the consumer's `^vX.Y.Z$`
contract.

The fix makes provenance return the validated tag and commit, renders both as
`--action_env` flags, and passes them to every freshness and publish cquery.
The tag validator now matches the consumer contract exactly, and the ambiguous
tag diagnostic explains how to recover.

## Root cause chain

1. `prod_provenance` ran `git rev-parse HEAD` only to compare it with
   `git ls-remote`, then discarded the SHA (`deploy.c` provenance block).
2. `deploy_env` held only `tag`, so the rest of the pipeline had no commit to
   stamp.
3. `prod_freshness` built `bazel cquery`/`build --check_up_to_date` without
   any `--action_env`, so Bazel used a different action key than the stamped
   build and reported stamped artifacts stale.
4. `prod_cquery_files` used for publish/preflight enumeration had the same
   omission, so enumeration could observe an unstamped configuration or output
   tree.
5. `tag_is_semver` only counted dots, accepting `v..`, `v1..2`, and similar
   malformed tags.

## Findings

| ID | Severity | Category | Location | Status | Evidence |
|----|----------|----------|----------|--------|----------|
| D1 | High | Correctness | core/cli/deploy/deploy.c:841 | Fixed | Freshness cquery/build omitted provenance env |
| D2 | High | Cache/Hermeticity | core/cli/deploy/deploy.c:1532 | Fixed | Publish cquery omitted the same env/tree |
| D3 | High | Correctness | core/cli/deploy/deploy.c:681 | Fixed | `rev-parse HEAD` SHA was discarded |
| D4 | Medium | Correctness | core/cli/deploy/deploy.c:164 | Fixed | Validator accepted `v..`, `v1..2`, suffixes |
| D5 | Low | UX/Diagnostics | core/cli/deploy/deploy.c:430 | Fixed | No recovery guidance |
| D6 | Medium | Tests | core/cli/deploy/deploy_test.c:2822 | Fixed | No test asserted env on both Bazel calls |
| D7 | Low | Docs | docs/onboarding.md:328 | Fixed | Pipeline omitted stamping |
| R1 | Low | Cache/Hermeticity | core/cli/deploy/deploy.c:841 | Residual | Gate still uses `system()` + shell string |
| R2 | Low | Correctness | core/cli/deploy/deploy.c:681 | Residual | Tag scan/rev-parse are separate calls |
| R3 | Low | UX/Diagnostics | core/cli/deploy/deploy.c:726 | Accepted | Multiple tags still fail closed |

## Fixed details

- `prod_provenance` now validates and returns the 40-64 lowercase hex HEAD
  commit beside the tag; the `git_provenance` vtable and `deploy_env` carry it.
- The shared `deploy_action_env_flags` helper validates tag/commit and emits two
  shell-quoted `--action_env` tokens.
- `prod_freshness` passes the tokens to both `cquery --output=files` and
  `build --check_up_to_date`, before the cquery expression and target list.
- `prod_cquery_files` passes the same tokens, so publish/preflight enumeration
  sees the stamped configuration.
- `tag_is_semver` now accepts exactly `v` plus three non-empty digit runs
  separated by single dots and nothing else.
- Tests cover the semver contract, valid provenance tag+commit, freshness with
  a strict stamped-build fake, and both Bazel calls receiving both flags.
- README and onboarding document the stamped freshness pipeline.

## Verification

All commands were run from `/var/lib/opencode/dev/stackctl`.

| Command | Result |
|---------|--------|
| `bazel test //core/cli/deploy:deploy_test` | PASS (1 test) |
| `bazel build //...` | PASS (95 targets) |
| `bazel test //...` | PASS (46 tests) |
| `bazel build --config=lint-c //... && bazel run //tools/lint:lint` | PASS |
| `git diff --check` | PASS (no whitespace errors) |

## Residual limitations

- The freshness and cquery gates still execute through `system()` and a shell
  command string. Values are validated and shell-quoted, but an argv-based exec
  seam would be stronger (R1).
- Provenance reads the tag with `git tag --points-at HEAD` and the commit with a
  later `git rev-parse HEAD`; a concurrent ref update between the calls remains
  theoretically visible (R2).
- More than one semver tag on HEAD still exits `CLI_EXIT_USAGE`; the diagnostic
  now suggests keeping one tag or creating a release commit and deleting the
  extras, but the tool intentionally does not auto-select (R3).
