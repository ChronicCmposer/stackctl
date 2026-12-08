---
lane: w3-verb
wave: 3
attempt: 1
status: complete
assumptions: none
confidence: high
started: 2026-12-08T10:05:00Z
finished: 2026-12-08T11:02:00Z
timestamp: 2026-12-08T11:02:00Z
---
## Evidence
- inbox: empty
- build: bazel test //core/cli/logs:logs_test //core/cli/dispatch:dispatch_test //tests/contract:contract_test //tests/cli:guide_examples_test -> exit 0; bazel build //... -> exit 0
- produced: core/cli/logs/logs.c, core/cli/logs/logs_internal.h, core/cli/logs/logs_test.c, core/cli/logs/BUILD.bazel, core/cli/cli.h, core/cli/common/cli_ctx.c, core/cli/common/cli_ctx_test.c, core/cli/dispatch/BUILD.bazel, core/cli/dispatch/dispatch.c, core/cli/dispatch/dispatch.h, core/cli/dispatch/dispatch_test.c, tests/cli/cli_contract_test.sh, tests/cli/guide_examples_test.c, tests/contract/contract_test.c
- disconfirming: production S3 upload and real SSH transport were not exercised here (they are core/logs and core/ssh lane obligations); the verb is proven against injected services only. A wrong CloudFormation output key name other than ArtifactBucketName would silently degrade to local-only, which is the contract's chosen non-error path.

## Self-audit
- ef-commands: 0 executed, 0 pass
- mutations: 0 declared, 0 killed
- shims: none

## Affected build targets
| target | command | exit |
|---|---|---|
| //core/cli/logs:logs_test | bazel test //core/cli/logs:logs_test | 0 |
| //core/cli/dispatch:dispatch_test | bazel test //core/cli/dispatch:dispatch_test | 0 |
| //tests/contract:contract_test | bazel test //tests/contract:contract_test | 0 |
| //tests/cli:guide_examples_test | bazel test //tests/cli:guide_examples_test | 0 |
| //core/cli/common:cli_ctx_test | bazel test //core/cli/common:cli_ctx_test | 0 |
| //tests/cli:cli_contract_test | bazel test //tests/cli:cli_contract_test | 0 |
| //... | bazel build //... | 0 |
| //core/cli/logs:cli_logs | bazel build --config=lint-c //core/cli/logs:cli_logs | 0 |
| //core/cli/dispatch:stackctl | bazel build --config=lint-c //core/cli/dispatch:stackctl | 0 |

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
| logs status-to-exit mapping | core/cli/logs/logs.c:89 | core/cli/logs/logs_test.c:332 | logs.c:216 `if false { return finish(...); } return CLI_EXIT_OK;` | logs.c:117 PARTIAL returns CLI_EXIT_OK instead of CLI_EXIT_CLEANUP |
| s3-uri vs local-path output branch | core/cli/logs/logs.c:104 | core/cli/logs/logs_test.c:276 | logs.c:104 `if false` forces the local-dir branch | swap the s3_uri and local_dir instance_out arguments |
<!-- RECORD-COMPLETE -->
