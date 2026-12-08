---
lane: w2-config
wave: 2
attempt: 2
status: complete
assumptions: ENVFILE_LINE_MAX is raised to 32768 (>= the 16384-byte contract maximum); the long-line buffer is heap-allocated and freed on every path; config still does not validate LOG_SOURCE_SPEC JSON (the collector owns schema validation).
confidence: high
started: 2026-12-08T10:39:00Z
finished: 2026-12-08T10:42:00Z
timestamp: 2026-12-08T10:42:00Z
---

## Evidence
- inbox: empty
- build: bazel build //... -> exit 0
- produced: core/config/envfile.c core/config/config_test.c
- disconfirming: did not run the full //... test suite, only //core/config:config_test plus the //... build; did not exercise a valid spec between 10 KiB and the 16384-byte contract maximum; the first bazel build //... attempt failed transiently because the concurrent w2-collector lane was mid-edit in core/cli/launch/common, and the re-run after that lane finished was clean.
- red_run: bazel test //core/config:config_test -> exit 3; test.log reported ".env:20: line too long" and FAIL core/config/config_test.c:276 and :758 (multi-KiB LOG_SOURCE_SPEC accepted).
- green_run: bazel test //core/config:config_test -> exit 0 (config_test: all checks passed).

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 pins declared, 0 killed; 2 production-seam mutations executed and killed (see Production seams)
- shims: none

## Affected build targets
| target | command | exit |
|---|---|---|
| //core/config:config_test | bazel test //core/config:config_test | 0 |
| //core/config:config | bazel build //core/config:config | 0 |
| //... | bazel build //... | 0 |
| //core/config:config | bazel build --config=lint-c //core/config:config | 0 |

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
| .env line-cap overflow rejection (ENVFILE_LINE_MAX in config_envfile_load) | core/config/envfile.c:195 | core/config/config_test.c:394 | on a scratch copy forced `if (0 && strlen(line) == ENVFILE_LINE_MAX - 1 ...)`, making the branch unreachable; bazel test //core/config:config_test exit 3, FAIL config_test.c:418 "over-cap line reports line too long" | on a scratch copy replaced the branch's `goto fail;` with a fall-through so the detection result is ignored; bazel test //core/config:config_test exit 3, same assertion |

<!-- RECORD-COMPLETE -->
