---
lane: w2-collector
wave: 2
attempt: 1
status: complete
assumptions: retries are one initial PUT plus LOGS_UPLOAD_RETRIES immediate retries; truncation marker reports the configured cap; manifest error carries the content/upload reason and never a secret; spec_json may be empty so the collector default applies.
confidence: high
started: 2026-12-08T10:13:35Z
finished: 2026-12-08T10:20:07Z
timestamp: 2026-12-08T10:20:07Z
---
## Evidence
- inbox: empty
- build: bazel build //... -> exit 0
- produced: core/logs/logs.h core/logs/logs_internal.h core/logs/collector.py core/logs/collector_py.h core/logs/embed.c core/logs/logs.c core/logs/logs_test.c core/logs/collector_py_test.sh core/logs/BUILD.bazel core/cli/launch/common/instance.h core/cli/launch/common/instance_config.c core/cli/launch/common/instance_services.c core/cli/launch/common/BUILD.bazel
- disconfirming: no live host or real sshd/S3 was exercised; upload success is proven by the fake PUT seam only, and the collector's journal/http/command sources were not run against this host (only files framing was executed).
## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 declared, 6 killed
- shims: none
## Affected build targets
| target | command | exit |
|---|---|---|
| //core/logs:logs | bazel build //core/logs:logs | 0 |
| //core/logs:collect_test | bazel test //core/logs:collect_test | 0 |
| //core/logs:collector_py_test | bazel test //core/logs:collector_py_test | 0 |
| //core/cli/launch/common:instance_common | bazel build --config=lint-c //core/cli/launch/common:instance_common | 0 |
| //... | bazel build //... | 0 |
| //... | bazel test //... | 0 |
## EF evidence
| item | test id | exact command | exit code | status |
|---|---|---|---|---|
## Pins & injections
none
## Mutation evidence
| pin id | mechanism | mutation (exact) | rerun (exact) | exit | failing assertion |
|---|---|---|---|---|---|
| S1 | sed | sed -i 's/for (attempt = 0; attempt <= LOGS_UPLOAD_RETRIES; attempt++) {/for (attempt = LOGS_UPLOAD_RETRIES + 1; attempt <= LOGS_UPLOAD_RETRIES; attempt++) {/' /tmp/stackctl-mut/core/logs/logs.c | cd /tmp/stackctl-mut && bazel test //core/logs:collect_test | 3 | core/logs/logs_test.c:301 out.status == LOGS_STATUS_OK (PUT loop unreachable) |
| S2 | sed | sed -i 's/    return rc != 0 ? rc : EIO;/    return 0;/' /tmp/stackctl-mut/core/logs/logs.c | cd /tmp/stackctl-mut && bazel test //core/logs:collect_test | 3 | core/logs/logs_test.c:423 out.status == LOGS_STATUS_LOCAL_ONLY (PUT result ignored) |
| S3 | sed | sed -i 's/    if (capture_rc == ETIMEDOUT) {/    if (0 \&\& capture_rc == ETIMEDOUT) {/' /tmp/stackctl-mut/core/logs/logs.c | cd /tmp/stackctl-mut && bazel test //core/logs:collect_test | 3 | core/logs/logs_test.c:379 out.status == LOGS_STATUS_PARTIAL (timeout branch unreachable) |
| S4 | sed | sed -i '0,/content_complete = 0;/s//content_complete = 1;/' /tmp/stackctl-mut/core/logs/logs.c | cd /tmp/stackctl-mut && bazel test //core/logs:collect_test | 3 | core/logs/logs_test.c:379 out.status == LOGS_STATUS_PARTIAL (timeout completion semantic rewrite) |
| S5 | sed | sed -i '192s/return 1;/return 0;/' /tmp/stackctl-mut/core/logs/logs.c | cd /tmp/stackctl-mut && bazel test //core/logs:collect_test | 3 | redaction case 0: got password=hunter2 (case-insensitive matcher forced to never match, redaction branch unreachable) |
| S6 | sed | sed -i 's/"<redacted>", 10/"", 0/' /tmp/stackctl-mut/core/logs/logs.c | cd /tmp/stackctl-mut && bazel test //core/logs:collect_test | 3 | redaction case 0: got password= (replacement semantic rewrite) |
## Production seams
| seam | production caller | behavioral test file:line | unreachable mutation | ignored-result/semantic mutation |
|---|---|---|---|---|
| logs upload/retry | core/logs/logs.c:517 put_with_retries called from logs_collect | core/logs/logs_test.c:301 | S1: PUT loop made unreachable | S2: PUT result ignored by returning 0 |
| logs timeout-PARTIAL | core/logs/logs.c:628 ETIMEDOUT branch in logs_collect | core/logs/logs_test.c:379 | S3: ETIMEDOUT branch made unreachable | S4: timeout completion rewritten to success |
| logs redaction | core/logs/logs.c:215 logs_redact_line | core/logs/logs_test.c:191 | S5: redaction match branch made unreachable | S6: replacement marker rewritten empty |
<!-- RECORD-COMPLETE -->
