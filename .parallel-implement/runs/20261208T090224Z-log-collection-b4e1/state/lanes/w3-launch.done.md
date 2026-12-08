---
lane: w3-launch
wave: 3
attempt: 1
status: complete
assumptions: collection is skipped when the state store is absent (state_dir would dereference NULL); strict_yes follows the runtime --yes flag; collection success emits no stdout so the failing launch's output contract is unchanged; a kept instance is never collected because it is not terminated.
confidence: high
started: 2026-12-08T10:40:00Z
finished: 2026-12-08T10:58:30Z
timestamp: 2026-12-08T10:58:30Z
---
## Evidence
- inbox: empty
- build: bazel build //... -> exit 0
- produced: core/cli/launch/launch.c core/cli/launch/launch_test.c
- disconfirming: no live host, sshd, or S3 upload was exercised; the collector call is proven only through the injected vtable fake, so production capture/put wiring (NULL capture/put means sshc_exec_capture/s3_put_object) is compile-checked but not run end-to-end.
## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 declared, 0 killed
- shims: fake logs_collect vtable entry; it records the request and returns a configurable status/rc.
## Affected build targets
| target | command | exit |
|---|---|---|
| //core/cli/launch:launch_test | bazel test //core/cli/launch:launch_test | 0 |
| //core/cli/launch:launch | bazel build --config=lint-c //core/cli/launch:launch | 0 |
| //... | bazel build //... | 0 |
## EF evidence
| item | test id | exact command | exit code | status |
|---|---|---|---|---|
## Pins & injections
none
## Mutation evidence
none
## Production seams
| seam | production caller | behavioral test file:line | unreachable mutation | ignored-result/semantic mutation |
|---|---|---|---|---|
| pre-terminate collector call | core/cli/launch/launch.c:376 calls collect_launch_failure_logs before terminate_and_wait | core/cli/launch/launch_test.c:1586 | S1: call moved after termination (pre-terminate collection unreachable) | none |
| 30s launch-fail deadline | core/cli/launch/launch.c:345 request.deadline_sec = LOGS_LAUNCH_DEADLINE_SEC | core/cli/launch/launch_test.c:1614 | none | S2: deadline constant ignored (rewritten to 120) |
| exit-preservation branch | core/cli/launch/launch.c:426 return cleanup_failed ? CLI_EXIT_CLEANUP : code | core/cli/launch/launch_test.c:1647 | none | S3: collection failure ignored (folded into cleanup_failed) |
| keep/skip branch | core/cli/launch/launch.c:372 keeps-collect/terminate gated by !keep_on_failure; launch.c:319 guards collector on new_ip/collector | core/cli/launch/launch_test.c:1762,1732,1704 | S4: keep flag ignored (collection unreachable for kept instance) | S5: new_ip guard dropped; S6: NULL-collector guard dropped |
<!-- RECORD-COMPLETE -->
