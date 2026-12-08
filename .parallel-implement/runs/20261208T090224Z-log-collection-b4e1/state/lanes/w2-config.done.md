---
lane: w2-config
wave: 2
attempt: 1
status: complete
assumptions: LOG_SOURCE_SPEC is only allowlisted in known_keys with no default_for entry, so an absent key makes config_get return NULL (the built-in generic spec signal) rather than an empty string; JSON validation is deliberately not performed in core/config because the collector validates.
confidence: high
started: 2026-12-08T10:05:00Z
finished: 2026-12-08T10:14:30Z
timestamp: 2026-12-08T10:14:30Z
---

## Evidence
- inbox: empty
- build: bazel build //... -> exit 0
- produced: core/config/config.c core/config/config_test.c
- disconfirming: did not exercise the 16384-byte cap or downstream collector parsing (owned by the collector lane); did not run the full //... test suite, only the config test target plus the //... build.

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 pins declared, 0 killed; 2 production-seam mutations executed and killed (see the Production seams section)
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
| LOG_SOURCE_SPEC allowlist entry (known_keys -> key_is_known -> validate_config) | core/config/config.c:77 | core/config/config_test.c:685 | removed "LOG_SOURCE_SPEC" from known_keys on scratch copy, making the key unreachable; bazel test //core/config:config_test exit 3, FAIL config_test.c:685 (unknown configuration key LOG_SOURCE_SPEC) | renamed allowlisted key to "LOG_SOURCE_SPECX" on scratch copy (semantic rewrite); bazel test exit 3, FAIL config_test.c:685 and :697/:706 |

<!-- RECORD-COMPLETE -->
