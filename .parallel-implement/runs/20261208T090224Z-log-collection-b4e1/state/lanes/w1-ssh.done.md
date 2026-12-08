---
lane: w1-ssh
wave: 1
attempt: 1
status: complete
assumptions: sshc_exec_capture is the single exec core and sshc_exec delegates to it with a NULL sink; sink filtering is applied post-capture to the in-memory stdout.
confidence: high
started: 2026-12-08T09:04:00Z
finished: 2026-12-08T09:20:09Z
timestamp: 2026-12-08T09:20:09Z
---

## Evidence
- inbox: empty
- build: bazel build //core/ssh:ssh -> exit 0
- produced: core/ssh/ssh.h core/ssh/ssh.c core/ssh/ssh_test.c core/ssh/BUILD.bazel
- disconfirming: did not run the full //... build/test suite; did not exercise the capture path under a real ssh(1) transport or with a sink whose stdout exceeds memory.

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 pins declared, 0 killed; 2 production-seam mutations executed and killed (see the Production seams section)
- shims: none

## Affected build targets
| target | command | exit |
|---|---|---|
| //core/ssh:ssh | bazel build //core/ssh:ssh | 0 |
| //core/ssh:ssh_test | bazel test //core/ssh:ssh_test | 0 |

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
| sshc_exec_capture stdout sink | sshc_exec_capture (logs capture fn) | core/ssh/ssh_test.c:447 | if (0) around both fwrite calls; sink capture unreachable; bazel test exit 3, FAIL ssh_test.c:462 and :484 | return 0 instead of sink_rc; ignores sink result; bazel test exit 3, FAIL ssh_test.c:517 |
| sshc_exec -> sshc_exec_capture(NULL) delegation | sshc_exec | core/ssh/ssh_test.c:488 | if (0) around sink fwrite; delegation unaffected by design, capture seam killed at core/ssh/ssh_test.c:462 | ignore sink result via return 0; bazel test exit 3, FAIL core/ssh/ssh_test.c:517 |

<!-- RECORD-COMPLETE -->
