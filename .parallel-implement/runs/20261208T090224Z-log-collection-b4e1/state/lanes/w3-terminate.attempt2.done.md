---
lane: w3-terminate
wave: 3
attempt: 2
status: complete
assumptions: the runtime JSON flag is `instance_runtime.json` (core/cli/launch/common/instance.h), set by --json; suppressing the human `logs:` line under JSON is acceptable versus folding the URI into the terminate object, and the audit record still captures collection; the JSON check is structural (balanced top-level object with no leading/trailing text) rather than a full yyjson parse because the unit test links no JSON library, which is sufficient to reject the leading human line.
confidence: high
started: 2026-12-08T11:21:31Z
finished: 2026-12-08T11:24:30Z
timestamp: 2026-12-08T11:24:30Z
---

## Evidence
- inbox: empty
- build: bazel test //core/cli/terminate:terminate_test -> exit 0; bazel build //... -> exit 0; bazel build --config=lint-c //core/cli/terminate:terminate -> exit 0
- produced: core/cli/terminate/terminate.c core/cli/terminate/terminate_test.c
- disconfirming: the JSON assertion is a structural single-document check (balanced outer object, no leading/trailing content), not a full JSON grammar parse, so it would not catch malformed JSON inside the object; it does catch the D7 leading `logs:` line. The test drives the fake collector, not the real SSH/S3 collector.
- red_run: bazel test //core/cli/terminate:terminate_test -> exit 3 on the pre-fix tree; FAIL terminate_test.c:885 `--json stdout starts with the JSON document, not a logs line`, :887 `--json stdout has no human logs line`, :889 `--json stdout is exactly one JSON document`.
- green_run: bazel test //core/cli/terminate:terminate_test -> exit 0 on the fixed tree.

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
| JSON guard on the collection-success `logs:` line | core/cli/terminate/terminate.c:228 collect_logs_before_terminate (from terminate_execute) | core/cli/terminate/terminate_test.c:867 | M2: `if (!rt->json)` rewritten `if (!rt->json && 0)` makes the plain-text print branch unreachable; terminate_test.c:813 (non-JSON `logs:` line) fails, exit 3 on scratch /tmp/w3-terminate-scratch2 | M1: `if (!rt->json)` rewritten `if (1)` ignores the JSON flag and prints under --json; terminate_test.c:885/887/889 fail, exit 3 on scratch /tmp/w3-terminate-scratch2 |

<!-- RECORD-COMPLETE -->
