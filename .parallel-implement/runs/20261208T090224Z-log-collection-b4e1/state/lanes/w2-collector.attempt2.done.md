---
lane: w2-collector
wave: 2
attempt: 2
status: complete
assumptions: an over-capacity LOG_SOURCE_SPEC is truncated only by the new instance_copy_log_source_spec helper while every other config field keeps copy_field's empty-on-overflow behavior; redaction treats an unspaced `=` on a query-param key as URL form (value ends at `&`/whitespace) and a spaced or colon form as line form (value to end-of-line); the helper is exercised directly because the current envfile 4096-byte line cap prevents loading a 16385-byte value through config_load until the parallel w2-config D5 fix lands.
confidence: high
started: 2026-12-08T10:38:25Z
finished: 2026-12-08T10:42:00Z
timestamp: 2026-12-08T10:42:00Z
---

## Evidence
- inbox: empty
- build: bazel build //... -> exit 0; bazel build --config=lint-c //core/logs:logs //core/cli/launch/common:instance_common -> exit 0
- produced: core/cli/launch/common/instance.h core/cli/launch/common/instance_config.c core/cli/launch/common/instance_util_test.c core/logs/logs.c core/logs/logs_test.c
- red_run: before the fix, `bazel test //core/logs:collect_test //core/cli/launch/common:instance_util_test` -> exit 1 (instance_util_test failed to build: undeclared identifier `instance_copy_log_source_spec`), and `bazel test //core/logs:collect_test` -> exit 3 with `redaction case 8: got aws_secret_access_key<redacted> = SECRET want aws_secret_access_key = <redacted>`.
- green_run: after the fix, `bazel test //core/logs:collect_test //core/cli/launch/common:instance_util_test` -> exit 0 (both targets pass); `bazel test //core/logs:collect_test` -> exit 0 and `bazel test //core/logs:collector_py_test` -> exit 0.
- disconfirming: the D4 truncation branch is proven through the new helper, not through a real 16385-byte config_load (the parallel D5 envfile-cap fix is required for that end-to-end path); redaction proves the listed credential forms only, not arbitrary real credential-file syntax or multi-line values.

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 declared, 0 killed
- shims: none

## Affected build targets
| target | command | exit |
|---|---|---|
| //core/logs:collect_test | bazel test //core/logs:collect_test | 0 |
| //core/logs:collector_py_test | bazel test //core/logs:collector_py_test | 0 |
| //core/cli/launch/common:instance_util_test | bazel test //core/cli/launch/common:instance_util_test | 0 |
| //core/logs:logs | bazel build --config=lint-c //core/logs:logs | 0 |
| //core/cli/launch/common:instance_common | bazel build --config=lint-c //core/cli/launch/common:instance_common | 0 |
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
| LOG_SOURCE_SPEC truncation (D4) | core/cli/launch/common/instance_config.c instance_config_from_ctx -> instance_copy_log_source_spec | core/cli/launch/common/instance_util_test.c:394 | M1: truncation condition made impossible, branch unreachable -> oversized memcpy segfault | M2: truncation length rewritten to cap-2, test sees the wrong truncated length |
| redaction whitespace/colon forms (D6) | core/logs/logs.c logs_redact_line | core/logs/logs_test.c:176 | M3: both optional-whitespace scans disabled, whitespace branch unreachable -> `aws_secret_access_key = SECRET` leaks | M4: colon separator recognition rewritten, `token:`/`Authorization:` branches semantically unreachable |

<!-- RECORD-COMPLETE -->
