---
lane: w4-docs
wave: 4
attempt: 1
status: complete
assumptions: none; commands, keys, paths, and exit codes were derived from the SHIPPED source (core/cli/logs/logs.c, core/cli/terminate/terminate.c, core/cli/launch/launch.c, core/config/config.c, core/cli/launch/common/instance_config.c, core/logs/collector.py, core/state/state.c) rather than assumed, and docs/migration.md was left unchanged because it does not enumerate all verbs or config keys.
confidence: high
started: 2026-12-08T11:27:00Z
finished: 2026-12-08T11:34:30Z
timestamp: 2026-12-08T11:34:30Z
---
## Evidence
- inbox: empty
- build: bazel run //tools/lint:lint-markdown -> exit 0; bazel run //tools/lint:lint -> exit 0; bazel build //... -> exit 0
- produced: README.md, docs/onboarding.md
- disconfirming: no real SSH pull or S3 upload was executed by this documentation lane; behavior is derived from the shipped implementations and their lane tests, so a divergence between the code and its own tests would not be caught here. The README describes exit codes and stdout shapes from core/cli/logs/logs.c and core/cli/terminate/terminate.c, not from a live invocation.

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 declared, 0 killed
- shims: none

## Affected build targets
none — README.md and docs/** are documentation, not Bazel build targets.

## EF evidence
| item | test id | exact command | exit code | status |
|---|---|---|---|---|

## Pins & injections
none

## Mutation evidence
none

## Production seams
none

<!-- RECORD-COMPLETE -->
