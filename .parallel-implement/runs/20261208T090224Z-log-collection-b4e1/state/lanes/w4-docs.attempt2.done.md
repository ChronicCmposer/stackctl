---
lane: w4-docs
wave: 4
attempt: 2
status: complete
assumptions: none; the three defects were fixed against the shipped source (core/cli/logs/logs.c calls instance_identity_guard before collection, core/cli/terminate/terminate.c does the same, cli_verb_mutates returns true for logs because cli_verb_known("logs") is true and it is not status). No other README prose was rewritten beyond the three defect locations.
confidence: high
started: 2026-12-08T20:23:00Z
finished: 2026-12-08T20:26:30Z
timestamp: 2026-12-08T20:26:30Z
---
## Evidence
- inbox: empty
- build: bazel run //tools/lint:lint-markdown -> exit 0; bazel run //tools/lint:lint -> exit 0; bazel build //... -> exit 0
- produced: README.md
- disconfirming: no live `logs collect` or `terminate` invocation was executed; the identity-guard exit (3) and mutating-verb behavior are read from the shipped C source, so a code/test divergence would not be caught here. Only README.md was changed; docs/onboarding.md and docs/migration.md were left untouched because this retry is scoped to D8/D9/D10, which are all README.md defects.
- red_run: `grep -n '0, 1, 2, 5, 7' README.md` -> matched README.md:546 (logs exit list without 3); `sed -n '484p' README.md` -> `Exit codes: 0, 1, 2, 5.` (terminate without 3); `sed -n '7,15p' README.md` -> overview listed eight verbs with no `logs`; `sed -n '759,762p' README.md` -> mutating-verb list ended at `start`, `stop`.
- green_run: `grep -n '0, 1, 2, 5, 7\|Exit codes: 0, 1, 2, 5\.' README.md` -> exit 1 (no stale lines remain); README.md:485 now `Exit codes: 0, 1, 2, 3, 5.`; README.md:547 now `Exit codes: 0, 1, 2, 3, 5, 7.` plus a `Caller ARN / project mismatch ... 3` outcome row; README.md:12 now lists `logs`; README.md:764 mutating list now includes `logs`.

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 declared, 0 killed
- shims: none

## Affected build targets
none — README.md is documentation, not a Bazel build target.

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
