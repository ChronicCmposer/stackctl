# CONTRACT — log collection on terminate

## 1. Scope and invariants

- Goal: logs survive `stackctl terminate` and launch-failure cleanup. Local-first: a bundle + manifest are ALWAYS written under `$XDG_STATE_HOME/stackctl/<project>.<region>/logs/<instance-id>/<run-id>/` before any S3 upload; S3 is the secondary copy.
- Transport: agentless SSH pull. The operator runs an on-box Python 3 collector (delivered over SSH) that reads a declarative JSON source spec and streams framed text to stdout; stackctl captures that stream, redacts, hashes, writes the bundle, writes the manifest, then PUTs both to the existing artifact bucket.
- Ground truth: `core/aws` is the only AWS seam; `core/s3` (single non-multipart PUT), `core/ssh` (exec OpenSSH, no libssh), `core/state`, `core/config`, `core/cfn` are reused. No new bucket, no new IAM surface, no presigned URLs.
- Exit codes are frozen (`core/cli/cli.h`): 0 OK, 1 usage/config, 2 AWS/transport-class, 5 cleanup incomplete, 7 SSH transport. Never invent a code.
- `terminate` and launch-failure collection are best-effort and never block termination. Only `stackctl logs collect` is fail-loud.

## 2. Config key `LOG_SOURCE_SPEC`

- New allowlisted key in `core/config` (`known_keys`), default empty string. Value is an optional INLINE JSON document (the declarative source spec). Empty => the Python collector uses its built-in generic discovery spec.
- Fail-closed: any other unknown key still errors. Maximum accepted length 16384 bytes; longer is truncated by `instance_config` and the collector reports `INVALID`.
- Docs: `README.md` config table and the `.env.example` snippet in `docs/onboarding.md` must show `LOG_SOURCE_SPEC=` (documentation lane).

## 3. `core/ssh` addition (wave 1, lane `w1-ssh`)

Add to `core/ssh/ssh.h`:
```c
/*
 * Identical to sshc_exec(), but every stdout byte not consumed as a sentinel
 * line is written verbatim to `stdout_sink`. `stdout_sink == NULL` behaves
 * exactly like sshc_exec(). Sentinel parsing (when sentinel is non-NULL) uses
 * only the in-memory capture; bytes starting with the sentinel prefix are not
 * written to the sink. Returns 0 on a completed remote execution (remote status
 * in *remote_rc), ETIMEDOUT on timeout, EIO if the sink write fails, or the
 * transport classification sshc_exec() returns (ENOTCONN/SSHC_EAUTH/local
 * exec errno). Timeout/abort/255 semantics are unchanged.
 */
int sshc_exec_capture(char *const argv[], int timeout_sec,
                      const sshc_sentinel_spec *sentinel, int *remote_rc,
                      FILE *stdout_sink);
```
Implement by refactoring the existing exec core; `sshc_exec` must delegate to the capture path with `NULL` and keep byte-for-byte behavior. Add a `ssh_test.c` case that runs `/bin/sh -c 'printf "a\\nb\\nc\\n"'` with a tmpfile sink and asserts the exact bytes, plus a sentinel case that the sentinel line is excluded from the sink. `FILE` must be included from `<stdio.h>`.

## 4. `core/logs` C API (wave 2, lane `w2-collector`)

Create `core/logs/logs.h` with these exact declarations (you may add private internals in `logs_internal.h`):
```c
#define LOGS_RUN_ID_MAX 32
#define LOGS_PATH_MAX 4096
#define LOGS_SHA256_HEX 65
#define LOGS_ERROR_MAX 512
#define LOGS_S3_URI_MAX 1024
#define LOGS_DEFAULT_DEADLINE_SEC 120
#define LOGS_LAUNCH_DEADLINE_SEC 30
#define LOGS_MAX_BUNDLE_BYTES (512u * 1024u * 1024u)
#define LOGS_UPLOAD_RETRIES 2

typedef enum logs_status {
    LOGS_STATUS_OK = 0,
    LOGS_STATUS_PARTIAL = 1,
    LOGS_STATUS_LOCAL_ONLY = 2,
    LOGS_STATUS_SSH_FAILED = 3,
    LOGS_STATUS_INVALID = 4,
    LOGS_STATUS_NOMEM = 5
} logs_status;

typedef struct logs_request {
    const char *project;
    const char *region;
    const char *instance_id;
    const char *public_ip;
    const char *spec_json;        /* NULL/empty => collector default spec */
    const char *trigger;          /* "terminate" | "collect" | "launch-fail" */
    const char *artifact_bucket;  /* NULL/empty => local-only, no upload */
    const char *state_dir;        /* .../<project>.<region>; logs/<id>/<run>/ created under it */
    const char *ssh_identity;
    const char *known_hosts;
    const char *ssh_user;
    int ssh_port;
    int strict_yes;
    int deadline_sec;             /* <=0 => LOGS_DEFAULT_DEADLINE_SEC */
    size_t max_bytes;             /* 0 => LOGS_MAX_BUNDLE_BYTES */
} logs_request;

typedef struct logs_result {
    logs_status status;
    char run_id[LOGS_RUN_ID_MAX];
    char local_dir[LOGS_PATH_MAX];
    char bundle_path[LOGS_PATH_MAX];
    char manifest_path[LOGS_PATH_MAX];
    char s3_uri[LOGS_S3_URI_MAX];
    size_t bytes;
    char sha256[LOGS_SHA256_HEX];
    char error[LOGS_ERROR_MAX];
} logs_result;

typedef int (*logs_ssh_capture_fn)(char *const argv[], int timeout_sec,
                                   const sshc_sentinel_spec *sentinel,
                                   int *remote_rc, FILE *stdout_sink);
typedef int (*logs_put_fn)(s3_client *, const char *bucket, const char *key,
                           const void *data, size_t len, const char *ctype,
                           char etag_out[S3_ETAG_MAX]);

int logs_collect(const logs_request *req, logs_ssh_capture_fn capture,
                 s3_client *s3, logs_put_fn put, logs_result *out);
int logs_run_id_now(char out[LOGS_RUN_ID_MAX]);
int logs_redact_line(const char *in, char *out, size_t out_size);
int logs_build_remote_command(const char *spec_json, size_t max_bytes,
                              char **cmd_out);
const char *logs_status_name(logs_status status);
```
- `capture == NULL` => use `sshc_exec_capture`; `put == NULL` => use `s3_put_object`.
- `logs_collect` returns 0 on a completed attempt for all statuses except `LOGS_STATUS_INVALID`/`LOGS_STATUS_NOMEM`/internal errors, which return non-zero errno-style; the authoritative outcome is `out->status`.
- The Python collector source is `core/logs/collector.py` in the same lane; embed it into the binary hermetically (Bazel genrule producing a C string header is acceptable; the generated symbol is `extern const char logs_collector_py[];`). Add a unit test asserting the embedded string contains `STACKCTL_LOG_SPEC_B64` and `def main`.
- `logs_build_remote_command` builds exactly:
  `sudo env STACKCTL_LOG_SPEC_B64=<base64(spec_or_empty)> STACKCTL_LOG_MAX_BYTES=<n> STACKCTL_LOG_PY_B64=<base64(collector.py)> bash -c 'python3 -c "..."'`
  where the quoted bootstrap decodes `STACKCTL_LOG_PY_B64` and execs the collector. The command contains no
  heredoc and is valid under any login shell (sh, bash, fish, csh); it explicitly re-execs `bash` and fails
  loudly if `bash` is absent. Use a base64 implementation local to `core/logs` (do NOT depend on
  `instance_common`; that would create a cycle).
- `logs_run_id_now`: UTC `%Y%m%dT%H%M%SZ`.
- `logs_redact_line`: see section 8.

### 4.1 Behavioral contract of `logs_collect`
1. Validate `req` (project/region/instance_id/public_ip/state_dir/ssh_identity/known_hosts non-empty; trigger non-NULL). Invalid => `LOGS_STATUS_INVALID`.
2. `run_id = logs_run_id_now()`; create `<state_dir>/logs/<instance_id>/<run_id>/` mode 0700; open `<...>/bundle.log` for writing.
3. Build remote command and run `capture(argv, deadline_sec, NULL, &remote_rc, bundle_file)`.
   - Capture non-zero: `ETIMEDOUT` => treat as `PARTIAL` (keep captured bytes); any other non-zero => `SSH_FAILED` (close and unlink any partial bundle; write nothing more).
   - `remote_rc != 0` => `PARTIAL` (the collector emitted an error/truncation; keep bytes).
4. Redact the raw bundle into the final `bundle.log` (line filter, section 8), enforcing `max_bytes`: stop at the first complete line crossing the cap, append `=== truncated at <n> bytes ===\n`, set `PARTIAL`.
5. Read `bundle.log` fully; compute `sha256 = s3_sha256_hex(bytes,len)` and `bytes = len`.
6. Write `<...>/manifest.json` (section 6) atomically: status `complete` iff the bundle was captured without PARTIAL/SSH issues AND the upload (step 7) succeeds; otherwise `partial`.
7. If `artifact_bucket` non-empty and `s3` non-NULL: PUT `bundle.log` to key `logs/<project>/<region>/<instance_id>/<run_id>/bundle.log`, then `manifest.json` to the sibling key, each with up to `LOGS_UPLOAD_RETRIES` immediate retries. On success set `s3_uri = s3://<bucket>/logs/.../` and `OK` (or `PARTIAL` if content was partial). On final failure => rewrite local manifest with status `partial` and `error="upload failed"`, set `LOCAL_ONLY`.
   If `artifact_bucket` empty/NULL or `s3` NULL => no upload; `OK` when content complete (local-first) but `s3_uri` empty.
8. Fill `out`; on any heap allocation failure return `LOGS_STATUS_NOMEM`.

## 5. Bundle and manifest schema

Local dir: `<state_dir>/logs/<instance-id>/<run-id>/` containing `bundle.log` (plain text, redacted) and `manifest.json`.
S3 key prefix: `logs/<project>/<region>/<instance-id>/<run-id>/` (same two filenames).
Manifest EXACT keys (JSON object):
```json
{"run_id":"...","project":"...","region":"...","instance_id":"...","client":"<project>","trigger":"terminate|collect|launch-fail","created_at":"YYYY-MM-DDTHH:MM:SSZ","bytes":0,"sha256":"...","status":"complete|partial","error":""}
```
`sha256` is lowercase hex SHA-256 of the EXACT `bundle.log` bytes; `bytes` is its length. `error` is empty on clean success and never contains secrets.

## 6. Remote Python collector contract (`core/logs/collector.py`)

- Runs under `sudo` after an explicit `bash` re-exec, via a tiny `python3 -c` bootstrap that base64-decodes the embedded collector from env `STACKCTL_LOG_PY_B64` and execs it. There is no heredoc, so the command parses under any login shell; a missing `bash` fails loudly. Reads spec from env `STACKCTL_LOG_SPEC_B64` (standard base64; empty/absent => built-in default spec). Reads the byte cap from env `STACKCTL_LOG_MAX_BYTES` (decimal; default 536870912).
- Emits framed UTF-8 text on stdout only. stderr is diagnostics (forwarded to the operator) and must contain no secrets.
- Exit codes: 0 = ran (even if some sources missing/errored); 2 = invalid spec/unknown type; 4 = no sources. Any non-zero is treated by stackctl as `PARTIAL`.
- Spec schema v1 (unknown keys ignored):
```json
{"version":1,"sources":[
  {"type":"journal","unit":"strimserver","priority":"","extra_args":[],"header":"journal:strimserver"},
  {"type":"files","globs":["/mnt/nvme/logs/*.log"]},
  {"type":"http","url":"http://localhost:4000/metrics","timeout":5,"header":"metrics"},
  {"type":"command","command":"dmesg","timeout":10,"header":"dmesg"}
]}
```
- Framing: for each source, emit `=== <header> ===\n` then its content, ensuring a trailing newline before the next header.
  - `journal`: `journalctl` with `-o short-iso --no-pager`, `-u <unit>` when unit is non-empty, `-p <priority>` when priority is non-empty, plus `extra_args`; default header `journal:<unit>` or `journal`.
  - `files`: expand each glob with `glob.glob`, sort; for each regular file emit `=== <path> ===\n` then its bytes; if a glob matches no regular file emit `=== <glob> (missing) ===\n` (a per-glob missing marker).
  - `http`: `urllib.request` with `timeout`; header default the URL; on error emit `=== <url> (error: <message>) ===\n`.
  - `command`: run via subprocess streaming stdout with `timeout`; header required/default the command; on error emit `=== <command> (error: <message>) ===\n`.
  - Source-level failures never abort the other sources.
- Enforce `max_bytes` on total emitted bytes: when exceeded, emit `=== truncated at <n> bytes ===\n` and exit 0.
- Built-in default spec when env spec is empty:
  `sources=[{"type":"journal","unit":"","priority":"warning","header":"journal:warn+"},{"type":"files","globs":["/mnt/nvme/logs/*.log","/var/log/cloud-init-output.log","/var/log/messages","/var/log/syslog"]}]`
- Add `core/logs/collector_py_test.sh` (a `sh_test`) that invokes `python3 core/logs/collector.py` against a temp spec with a temp file and asserts the framing and the missing-file marker; it may use `python3` (the feature's own runtime prerequisite).

## 7. Redaction (in C, before hashing)

Line filter. For each line, redact the value after any of these case-insensitive keys to end-of-line (or, for the `aws_*`/`x-amz-*` query params, to the next `&`/whitespace):
`password=`, `passphrase=`, `secret=`, `token=`, `Authorization:`, `aws_secret_access_key`, `x-amz-signature`.
Replacement is `<redacted>`. Lines without a key are copied unchanged. Never write the DDNS password. `logs_redact_line` must be unit-tested for each key and for a clean line; the manifest and any stderr never contain secrets.

## 8. Vtable seam (`core/cli/launch/common`)

Add to `instance_services` (in `instance.h`, include `core/logs/logs.h`):
```c
/* Collector for terminate/launch-failure. NULL => skip collection (tests). */
int (*logs_collect)(const logs_request *, logs_ssh_capture_fn, s3_client *,
                    logs_put_fn, logs_result *);
```
Add to `instance_config` a fixed `char log_source_spec[16384];` populated by `instance_config_from_ctx` from `config_get(cfg,"LOG_SOURCE_SPEC")` (empty when absent). Production wiring in `instance_services.c` sets `svc->logs_collect = logs_collect;` and its BUILD gains `//core/logs`. Existing tests that zero-initialize the vtable see NULL and skip collection unchanged.

## 9. `logs collect` verb (wave 3, lane `w3-verb`)

- Dispatch entry: name `logs`, summary `collect and preserve instance logs`, usage `logs collect --instance-id <id>`, `run=cli_cmd_logs`, `mutates=1`, `supports_dry_run=0`.
- `core/cli/logs/` implements `int cli_cmd_logs(cli_ctx *ctx)`: parse subcommand `collect`; require `--instance-id <id>`; identity guard; describe project instances (filter `tag:Project`); find id (usage error if absent/untagged); take its `public_ip`; resolve `ArtifactBucketName` via `cfn_describe_stacks`+`cfn_stack_output` (if unresolvable, treat bucket as empty => local-only); build `logs_request{trigger="collect", spec_json=config LOG_SOURCE_SPEC, deadline_sec=120, max_bytes=0}`; call `logs_collect` with production capture/put; print output:
  - `OK` => print exact `s3://` URI on stdout, exit 0 (if `s3_uri` empty, print local dir and exit 0).
  - `PARTIAL` => warn, print local `bundle_path` on stdout, exit 5.
  - `LOCAL_ONLY` => warn, print local `bundle_path` on stdout, exit 5.
  - `SSH_FAILED` => error to stderr, exit 7.
  - `INVALID` => usage error, exit 1.
  - `NOMEM` => exit 2.
  Under `--json`, emit one object with `status,run_id,instance_id,s3_uri,local_path,bytes,sha256`.
- Register in `cli.h` + `core/cli/common/cli.h` (both copies), `cli_verb_names`/`cli_verb_known`/`cli_verb_mutates` (top-level `logs`), the duplicated names array in `core/cli/common/cli_ctx.c`, `command_options()` for `logs`, and `dispatch/BUILD.bazel` deps `//core/cli/logs`. Bump `CLI_DISPATCH_SPEC_REV` 8 -> 9 and update `dispatch_test.c` and help assertions. Update `tests/contract/contract_test.c` (nine verbs) and any `tests/cli/*` assertion of "eight verbs"/verb list.
- Update the "eight" language in comments/docs touched by the verb lane to nine where it refers to the frozen verb count.

## 10. `terminate` hook (wave 3, lane `w3-terminate`)

- After target ids are resolved and BEFORE `ec2_terminate_instances`, while the described list still holds public IPs, capture `{instance_id, public_ip}` for up to 64 ids and free the list.
- Resolve `ArtifactBucketName` once via `rt->svc.cfn_describe_stacks`+`cfn_stack_output`. If stack/bucket is unresolvable: warn, skip collection, terminate normally (no exit change).
- If `rt->svc.logs_collect == NULL`: skip silently (test/back-compat path).
- For each id sequentially: build `logs_request{trigger="terminate", spec_json=rt->cfg.log_source_spec, artifact_bucket=<resolved>, deadline_sec=120, max_bytes=0, ssh fields from rt->cfg}`; call `rt->svc.logs_collect`. On `OK` (and `s3_uri` non-empty) print one line `logs: <s3_uri>` and audit; on any non-OK warn `stackctl: warning: log collection for <id> failed (<status>): <error>` and set `collect_failed=1`. NEVER abort or change the terminate order.
- Final exit: if `collect_failed` and the existing result would be `CLI_EXIT_OK`, return `CLI_EXIT_CLEANUP`; otherwise preserve the existing code (2/5). Do not change the park/forget semantics or `--instance-id` parking rule.
- Update `core/cli/terminate/terminate_test.c` to (a) keep existing tests green with a NULL collector, and (b) add tests: collector called before terminate (order), collection failure leaves terminate proceeding and yields exit 5, unresolvable bucket skips collection and keeps exit 0.

## 11. Launch-failure hook (wave 3, lane `w3-launch`)

- In `launch_fail`, BEFORE `terminate_and_wait`, call `rt->svc.logs_collect` with `trigger="launch-fail"`, `deadline_sec=30`, the resolved artifact bucket, and the new instance's public IP when known. Extend `launch_fail` with the needed parameters (`const char *new_ip`, `const char *artifact_bucket`) and update all call sites; pass `NULL` new_ip where the IP is unknown (then skip collection).
- A collection failure must NOT change the returned launch exit code; preserve the existing `cleanup_failed ? CLI_EXIT_CLEANUP : code` rule. When `svc->logs_collect == NULL`, skip.
- Update `core/cli/launch/launch_test.c` to assert the 30 s deadline is passed, the collector runs before terminate, and the original launch exit code is preserved on collection failure.

## 12. Per-lane acceptance

- w1-lint: `tools/lint/lint.sh` prunes the `designs/` tree from the workspace lint walk (wide ASCII concept maps exceed the 120-col prose rule); no other tree is pruned; shellcheck-clean. Add a committed `sh_test` (e.g. `tools/lint/prune_test.sh` + a `sh_test` target in `tools/lint/BUILD.bazel`) that builds a temp workspace with a wide `designs/*.md` and a clean tracked file, invokes the driver's markdown mode with a stub checker, and fails if the `designs/` file is not pruned.
- w1-ssh: `sshc_exec_capture` added exactly as section 3; `sshc_exec` unchanged behaviorally; new tests pass.
- w2-collector: `core/logs` API, embedded `collector.py`, redaction, bundle/manifest/S3/local behavior per sections 4-7; `//core/logs:collect_test` covers redaction, sha256, manifest, cap, deadline, missing-file framing, SSH-failure, local-only; vtable seam/wiring per section 8.
- w2-config: `LOG_SOURCE_SPEC` allowlisted with empty default and docs-ready accessor; unknown keys still rejected; tests updated.
- w3-verb: `logs collect` per section 9 with `//core/cli/logs:logs_test` (exit 0/5/7, URI output, local fallback) and frozen-surface tests updated.
- w3-terminate: hook per section 10; `//core/cli/terminate:terminate_test` updates.
- w3-launch: hook per section 11; `//core/cli/launch:launch_test` updates.
- w4-e2e: an end-to-end internal-body test proving `logs collect` then `terminate` ordering/failure degradation across the shared fake world.
- w4-docs: `README.md` + `docs/**` document the new verb, `LOG_SOURCE_SPEC`, local-first path, S3 layout, exit behavior, and the python3-on-host prerequisite; `.env.example` snippet includes `LOG_SOURCE_SPEC=`.

## 13. Environment Fidelity

EF9: not applicable — this change reads existing remote endpoints and does not alter stackctl's readiness or metric/status agreement.
EF10: not applicable — no egress/publish pacing surface is changed.
