---
lane: w3-terminate
wave: 3
attempt: 1
status: complete
assumptions: terminate unit tests keep a NULL state store, so the collector request carries empty state_dir/known_hosts there while production passes the real store; the vtable logs_collect signature takes capture/put function pointers, so terminate passes NULL/NULL and rt->svc.s3; an OK result with an empty s3_uri is treated as a failure because a resolved bucket should always yield an upload URI.
confidence: high
started: 2026-12-08T10:52:00Z
finished: 2026-12-08T10:58:00Z
timestamp: 2026-12-08T10:58:00Z
---

## Evidence
- inbox: empty
- build: bazel build //... -> exit 0; bazel build --config=lint-c //core/cli/terminate:terminate -> exit 0; bazel test //core/cli/terminate:terminate_test -> exit 0
- produced: core/cli/terminate/terminate.c core/cli/terminate/terminate_test.c core/cli/terminate/BUILD.bazel
- disconfirming: the tests inject a fake collector and a fake CFN describe; they do not exercise the real SSH/S3 collector or a live CloudFormation stack (those are covered by the w2 collector lane). The production branch that opens a real state store is not unit-tested here; the NULL-store test path passes empty state paths to the fake collector, which ignores them.

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 declared, 0 killed
- shims: none

## Affected build targets
| target | command | exit |
|---|---|---|
| //core/cli/terminate:terminate_test | bazel test //core/cli/terminate:terminate_test | 0 |
| //... | bazel build //... | 0 |
| //core/cli/terminate:terminate | bazel build --config=lint-c //core/cli/terminate:terminate | 0 |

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
| pre-terminate log collection call | core/cli/terminate/terminate.c terminate_execute -> collect_logs_before_terminate | core/cli/terminate/terminate_test.c:725 | M1: early return widened with `or 1` makes the collector call unreachable (test exit 3) | M2: collector result status ignored via `if (rc == 0)` treats a failed collection as success (test exit 3) |
| collect_failed -> exit 5 branch | core/cli/terminate/terminate.c terminate_execute final return | core/cli/terminate/terminate_test.c:756 | M3: `collect_failed = 0;` inserted before the return makes the branch unreachable (test exit 3) | M4: final condition drops collect_failed, ignoring the recorded failure (test exit 3) |
| artifact-bucket unresolvable skip | core/cli/terminate/terminate.c collect_logs_before_terminate -> resolve_artifact_bucket | core/cli/terminate/terminate_test.c:782 | M5: skip condition rewritten `&& 0` makes the skip branch unreachable (test exit 3) | M6: skip `return` deleted so collection proceeds with an empty bucket (test exit 3) |

<!-- RECORD-COMPLETE -->
