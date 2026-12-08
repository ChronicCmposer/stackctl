---
stage: verify
status: passed
timestamp: 2026-12-08T20:32:53Z
commit: 591fe0edfb7ad10c8ec3e9a04a55f3c11f6d60b7
tag: 0.2.2
artifact_sha256: bfdbbdb939a0d45579c3407e62b0c4d0f6f61578e34d7a0feabac209e9e1f078
artifact_target: //:stackctl
verify_sha256: bfdbbdb939a0d45579c3407e62b0c4d0f6f61578e34d7a0feabac209e9e1f078
failures: run-caused=0 baseline=0
---
## Commands
| key | command | exit |
|---|---|---|
| build | bazel build //... | 0 |
| test | bazel test //... | 0 |
| lint | bazel build --config=lint-c //... && bazel run //tools/lint:lint | 0 |
## Notes
Terminal verify ran the full build-policy table at HEAD. `bazel build //...` analyzed and built 95 targets with exit 0. `bazel test //...` ran 46 test targets, all passing with exit 0. The lint stage built the cppcheck aspect over 95 targets with exit 0 and the lint driver exited 0 after checking 41 Starlark, 4 shell, 78 YAML, and 4 Markdown files. The run baseline `known-red(//tools/lint:lint:designs-md-120col)` did not surface as a failing target in this pass, so baseline=0 and no run-caused failures were observed. Artifact //:stackctl resolved to `bazel-out/aarch64-fastbuild/bin/core/cli/dispatch/stackctl` and its sha256 was recorded as both artifact_sha256 and verify_sha256. Env fidelity was not required for this run, so no lane EF evidence was re-executed. The pre-write run validator returned PASS with exit 0 before this record was published.
<!-- RECORD-COMPLETE -->
