---
lane: w1-ssh
wave: 1
attempt: 3
status: complete
assumptions: stdout is streamed to the sink as it is read when a sink is supplied, while a NULL sink keeps the whole in-memory capture so sshc_exec stays byte-for-byte unchanged; the last non-empty line is sufficient to reproduce sentinel parsing; drain errors from stdout and stderr are reported as the call's errno-style return.
confidence: high
started: 2026-12-08T09:45:00Z
finished: 2026-12-08T09:56:30Z
timestamp: 2026-12-08T09:56:30Z
---

## Evidence
- inbox: empty
- build: bazel build //core/ssh:ssh -> exit 0; bazel build --config=lint-c //core/ssh:ssh -> exit 0
- produced: core/ssh/ssh.c core/ssh/ssh_test.c
- red_run: before the fix, `bazel test //core/ssh:ssh_test --test_output=all` -> exit 3 with FAIL core/ssh/ssh_test.c:543 "capture timeout still writes the bytes printed before the timeout", FAIL core/ssh/ssh_test.c:590 "capture abort still writes the bytes printed before the abort", and FAIL core/ssh/ssh_test.c:639 "sink-backed capture does not retain the whole stream in memory" (the timeout/abort sinks were empty and the sink path buffered the full 32 MiB stream).
- green_run: `bazel test //core/ssh:ssh_test` -> exit 0 (all 19 tests pass, including the four new capture cases).
- disconfirming: did not run the full //... suite; did not exercise the capture path against a real ssh(1) transport or a sink backed by a slow/blocking file. The RSS streaming assertion measures the parent only and assumes the test runs on a quiet process.

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 declared, 0 killed; 2 production-seam mutations executed and killed (see Production seams)
- shims: none

## Affected build targets
| target | command | exit |
|---|---|---|
| //core/ssh:ssh | bazel build //core/ssh:ssh | 0 |
| //core/ssh:ssh | bazel build --config=lint-c //core/ssh:ssh | 0 |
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
| stdout streamed to sink (D1) | core/ssh/ssh.c drain_pipe -> stdout_out_feed (called from run_once) | core/ssh/ssh_test.c:546 | in stdout_out_feed force the capture branch with `if (1)` (the `out->sink == NULL` test replaced by a constant true), making the stream branch unreachable; bazel test exit 3, FAIL :546 timeout bytes and :593 abort bytes | make stdout_out_feed always return capture_append (semantic rewrite of streaming to full buffering); bazel test exit 3, FAIL :546,:593 and :642 full-stream memory |
| drain error propagation (D2) | core/ssh/ssh.c drain_pipe records stdout_out_feed errors into io_error | core/ssh/ssh_test.c:522 | replace the error-recording body with `(void)stdout_out_feed(...)` so the drain result is ignored; bazel test exit 3, FAIL :522 capture returns EIO when the sink write fails | same ignored-result mutation on a scratch copy; bazel test exit 3, FAIL :522 |

<!-- RECORD-COMPLETE -->
