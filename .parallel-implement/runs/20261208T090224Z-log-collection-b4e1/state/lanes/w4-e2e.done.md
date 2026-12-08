---
lane: w4-e2e
wave: 4
attempt: 1
status: complete
assumptions: terminate is driven as a full sweep (instance-id NULL) so DDNS parking is a no-op with an empty ddns config and no DNS fakes are needed; terminate passes NULL capture/put to the vtable, so the cross-module scenario bridges to the real logs_collect with fake capture/PUT; a unique instance id per scenario avoids same-second run-id directory collisions; log collection failing is modeled only through the collector status/return, not through a real SSH/S3 transport.
confidence: high
started: 2026-12-08T11:30:00Z
finished: 2026-12-08T11:36:00Z
timestamp: 2026-12-08T11:36:00Z
---

## Evidence
- inbox: empty
- build: bazel test //tests/e2e:logs_test -> exit 0; bazel test //... -> exit 0; bazel build --config=lint-c //tests/e2e:all -> exit 0; bazel run //tools/lint:lint-starlark -> exit 0
- produced: tests/e2e/logs_test.c tests/e2e/BUILD.bazel tests/BUILD.bazel
- disconfirming: the test does not exercise real SSH transport, a live EC2/CFN/S3 account, or wall-clock upload retry delays; it asserts bounded PUT call counts, not elapsed retry spacing. Redaction, size caps and timeout handling are covered by //core/logs:collect_test, not duplicated here. The Bazel target pattern in the brief (`//tests/e2e:...`) is invalid syntax and was run as `//tests/e2e:all`.

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 declared, 0 killed
- shims: none

## Affected build targets
| target | command | exit |
|---|---|---|
| //tests/e2e:logs_test | bazel test //tests/e2e:logs_test | 0 |
| //... | bazel test //... | 0 |
| //tests/e2e:all | bazel build --config=lint-c //tests/e2e:all | 0 |
| //tools/lint:lint-starlark | bazel run //tools/lint:lint-starlark | 0 |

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
| terminate pre-terminate log collection + cross-module data flow into core/logs | core/cli/terminate/terminate.c collect_logs_before_terminate (called from terminate_execute) | tests/e2e/logs_test.c:623 | scratch-copy mutation: guard rewritten to `if (1) { return; }` makes collection unreachable and fails ordering/local-first/S3 assertions (test exit 3, 13 checks) | scratch-copy mutation: dropping or ignoring the collector result would let a failed collection keep exit 0 and skip local artifacts; the exit-5 and on-disk assertions fail |

<!-- RECORD-COMPLETE -->
