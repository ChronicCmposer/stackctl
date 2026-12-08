> PROTOCOL-VERSION: 7

# Parallel Inbox Protocol

## Run layout

| path | writer | purpose |
|---|---|---|
| `.parallel-implement/` | scaffold | run root |
| `.gitignore` | scaffold | exact block below |
| `runs/<UTCyyyymmddThhmmssZ>-<slug>-<nonce4>/` | orchestrator | one directory per run |
| `RUN.md` | orchestrator | id (with nonce), title, started, invoking command |
| `RUN.lock` | orchestrator | coordination lease (ownership, not progress) |
| `REPORT.md` | coder (Phase 4) | written once at the end |
| `HANDOFF.md` | orchestrator | durable append-only resume pack |
| `PROTOCOL.md` | scaffold | frozen copy of this block; line 1 is the frozen protocol marker |
| `WAVES.md` | orchestrator | sole ownership source of truth |
| `CONTRACT.md` | orchestrator | frozen interface contract (multi-lane or qualifying); append-only |
| `state/release.md` | coder (release gate) | commit, tag, artifact/build-manifest sha256 |
| `inbox/orchestrator/` | orchestrator | global for the whole run |
| `inbox/<w<n>-<lane>/` | scaffold | every lane of every known wave, pre-created |
| `logs/<w<n>-<lane>.md` | lane | single-writer journal; first line `ATTEMPT: <k>` |
| `state/lanes/<w<n>-<lane>.done.md` | lane | positive per-lane completion record |
| `state/lane-packets/<w<n>-<lane>.md` | scaffold | one compact brief per lane, scaffold-generated |
| `state/metrics.json` | derived (coder) | derived run metrics, rewritten atomically |
| `state/defects/D<k>.md` | stage writer | one write-once record per defect |
| `state/defects/D<k>.fix.md` | retry review | write-once; reviewer-signed; presence = fixed |
| `state/defects/D<k>.remediated.md` | coder | post-gate fix without rewriting the earlier gate |
| `state/defects/D<k>.waiver.md` | operator/coder | write-once; operator waiver |
| `state/canary/grant.md` | coder from operator msg | agent mode only; operator-issued grant |
| `state/canary/runbook.md` | coder | operator mode; commands + expected evidence |
| `state/canary/preflight-<k>.md` | coder | non-counting readiness/artifact precondition |
| `state/canary/changes.md` | orchestrator | append-only `CANARY-CHANGE` store |
| `state/canary/exception.md` | coder | write-once cap exception with operator msgid |
| `state/canary/opt-out.md` | coder | committed msgid-backed canary opt-out |
| `state/canary/output-<k>.md` | coder | operator mode; verbatim pasted output |
| `state/waves/<n>.gate.md` | coder | written once when wave `n` passes |
| `state/waves/<n>.blocked-<k>.md` | coder | one per failed attempt `k` |
| `state/waves/<n>.retry-<k>.md` | operator/coder | operator-authorized retry |
| `state/waves/<n>.verify-<k>.md` | coder | per-wave verify result |
| `state/waves/<n>.review-<k>.md` | coder | independent review verdict (multi-lane or EF-only) |
| `state/waves/<n>.reconcile-<k>.md` | coder | cross-lane reconciliation (multi-lane waves) |
| `state/waves/<n>.mutations-<k>.md` | reviewer | reviewer-owned committed mutation log |
| `state/waves/verify.gate.md` | coder | terminal stage passed (or skipped) |
| `state/waves/verify-<k>.gate.md` | coder | terminal re-verify before canary attempt `k≥2` |
| `state/waves/verify.blocked-<k>.md` | coder | terminal verify blocked |
| `state/waves/canary-<k>.gate.md` | coder | canary attempt `k` passed |
| `state/waves/canary.blocked-<k>.md` | coder | canary attempt `k` failed / awaiting operator |
| `state/waves/canary.retry-<k>.md` | coder | operator-authorized retry for attempt `k` |
| `state/waves/canary.exception-<k>.md` | coder | write-once cap-exception record |

`.parallel-implement/.gitignore` contains exactly:

```
runs/*/inbox/
runs/*/logs/
runs/*/RUN.lock
runs/*/state/*
!runs/*/state/waves/
!runs/*/state/lanes/
runs/*/state/waves/*
!runs/*/state/waves/*.md
runs/*/state/lanes/*
!runs/*/state/lanes/*.md
!runs/*/state/defects/
runs/*/state/defects/*
!runs/*/state/defects/*.md
!runs/*/state/canary/
runs/*/state/canary/*
!runs/*/state/canary/*.md
```

There is **no mutable pointer file** (no `CURRENT`). Progress is derived from immutable records: gate files, done records, journals, and inbox replies. `RUN.lock` is a lease, never a progress marker. Nothing in this protocol is mutated in place except append-only operations (a new wave section, a retry marker, a stale-lease takeover line) and rewriting a lane `done` record that never had its sentinel.

## Waves, ordering, ownership

- The run is a **strict total-order ladder**: Wave 1 → Wave 2 → … → Wave N, then the implicit terminal stage `verify`.
- `WAVES.md` is the only ownership source of truth. Each section declares `depends-on`, `consumes`, `verify`, and a `| lane | owner | globs |` table. `LANES.md` and `LANES-wave2.md` do not exist in this protocol.
- Within a wave, lane globs must be disjoint at pattern level (strip one trailing `/**`; equal or prefix-related prefixes conflict). Cross-wave overlap is legitimate because waves are sequential.
- `depends-on` references earlier waves only and is advisory documentation: this protocol does not parallelize independent waves.
- `consumes` lists repo-relative paths that must exist when the wave gates. Paths only; symbols are out of scope.
- `verify` is `-` or comma-separated key names from the project's `build-policy [verify]` table. Positional indices are invalid.
- New work may only **append** a wave numbered `N = max(existing) + 1`, with no gap. The appending task also creates that wave's inbox directories and re-runs env-fidelity qualification on the new globs; a run can become qualifying mid-run and then requires an EF amendment before the wave spawns. The only exception to "no append after terminal verification begins" is a canary fix wave (`N+1`), which runs the full ladder before a re-verify. Existing sections are immutable once wave 1 spawns.

## Contract

- `CONTRACT.md` is the frozen interface contract: shared interfaces, schemas/types, error semantics, and acceptance criteria per lane.
- It is **required whenever the run has more than one lane total, and mandatory for every env-fidelity-qualifying run at any N; optional only for non-qualifying `N=1` runs.** The orchestrator authors it before wave 1 spawns; the scaffold task creates it create-if-absent. Existing sections are immutable once wave 1 spawns.
- Every lane reads `runs/<run-id>/CONTRACT.md` immediately after `PROTOCOL.md` and codes only against it — never against guessed peer behavior.
- Lanes never edit the contract. A lane needing a change sends an `escalation`; the orchestrator may only **append** an `## Amendment <k>` section citing the escalation msgid. In-place edits are prohibited.

### Contract changes invalidate in-flight work

- An amendment is a **contract change**, not a silent note. Appending one also appends a `CONTRACT-CHANGE <utc> <field>=<value> msgid=<id>` line to `CONTRACT.md` (same append-only convention as `CANARY-CHANGE`).
- On a contract change the orchestrator **freezes new spawns**, sends an inbox `note` to every live lane, and requires each live lane to re-read `CONTRACT.md` before its next step. A lane may not continue against the superseded clause.
- Any work already completed against a superseded clause is recorded as a `supersedes` defect (`root_class: process`) naming the amendment, and the affected lanes are re-tasked. Unaffected lanes are not re-run.
- `CONTRACT-CHANGE` lines are never edited. A change that does not cite an amendment or an operator msgid is invalid.

## Environment Fidelity

- Qualification is **mechanical and upgrade-only**. A run is qualifying iff any lane glob in any wave matches a default pattern: `**/deploy*.sh`, `**/setup*.sh`, `**/install*.sh`, `**/lib/**/*.sh`, `**/*.service`, `**/*.timer`, `**/*.socket`, `**/systemd/**`, `**/*.conf.d/**`, `**/imagebuilder/**`, `**/image-builder/**`, `**/*component*.y*ml`, `**/cloudformation/**`, `**/*.cfn.y*ml`, `**/*.template.y*ml`, `**/packer/**`, `**/udev/**`, `**/sudoers*`, `**/cron*/**`.
- A project may add patterns in one fenced `env-fidelity-paths` block in its `AGENTS.md`; the block is additive and can never remove a default.
- `RUN.md` records `env_fidelity: required|not-required` and `env_fidelity_basis: <glob → pattern|no lane glob matched|upgraded — <reason>>`. The orchestrator MAY upgrade `not-required` to `required`; it MUST NOT downgrade. Validation recomputes qualification. Appended waves re-run qualification and can only make a run qualifying.
- A qualifying run MUST have an `## Environment Fidelity` section in `CONTRACT.md`, authored before wave 1 spawns. Silent omission fails validation. `EF1`–`EF10` are the frozen floor; projects add `EF11+` with the same grammar.

  | EF | property | requirement |
  |---|---|---|
  | EF1 | Privilege & umask | Files crossing a privilege boundary pin mode/ownership at creation; tests reproduce a restrictive umask. |
  | EF2 | PATH under sudo / non-interactive shells | sudo's secure_path resolves commands; remote/sudoed invocations state which PATH resolves them. |
  | EF3 | Self-matching patterns | Every `pgrep -f`/`grep -f` pattern is tested against its own argv and a real matching process. |
  | EF4 | Boot-time services | First-boot enabled units are enumerated, each accepted with a reason or masked; a bake audit enforces the set difference. |
  | EF5 | Bounded waits | Every ssh, subprocess, and remote command names its timeout; no unbounded probe exists. |
  | EF6 | Error-path observability | Every refusal carries the failing probe's return code and captured output. |
  | EF7 | Real-rendering variance | Accepted external-tool output matches what real binaries emit, pinned by executing them where available. |
  | EF8 | Provisioning prerequisites | IAM permissions, log groups, quotas, and service-linked roles are enumerated and verified by canary or deploy dry-run. |
  | EF9 | Readiness & observability | Readiness transitions (e.g. `/healthz` 503→200) and metric/status agreement (e.g. `/metrics` gauges equal `/status`) are in-lane obligations; readiness is not canary-only. |
  | EF10 | Pacing | Egress/publish pacing is measured against real time (e.g. media duration vs wall clock) and bounded; drift beyond tolerance is a canary assertion. |
- Row grammar (exactly one row per EF id): `EF<n>: <surfaces> — <property> — <decision> — proof: in-lane|canary|both`, or `EF<n>: not applicable — <reason>`. The `proof:` tag makes `in-lane`/`both` items lane test obligations and `canary`/`both` items canary assertions. A skipped in-lane test is not a pass and forces the item to canary.
- Image-touching runs: `EF4` MUST contain a boot-service allowlist (`accept <unit> — <reason>` or `mask <unit> — <lane>`). The image-build lane runs an audit after installation and before finalization that computes `enabled − accepted` and `declared-masked − actually-masked`, prints both sets, and exits `1` if either is non-empty.
- **Closure rule:** an env-fidelity defect whose `ef_item:` is `none` obliges the next design touching that project to add an EF9+ item; the report lists it under `## Uncovered env-fidelity classes`.

## Decomposition and parallelism

- A wave is a **dependency stage**, not a plan phase. A plan phase may become one wave, several waves, or share a wave with other phases.
- Enumerate independent write surfaces first (packages, modules, services, tests, docs trees, infra), then make each surface or cohesive group a lane with specific, disjoint globs.
- Lanes are logical workstreams, not execution slots: a wave may declare more lanes than `cap`; the orchestrator runs at most `cap` at once and slot-fills as lanes finish.
- Depend on real artifacts. A ledger or status file that every wave appends to is not a `consumes` dependency and must not chain the ladder.
- **No degenerate ladders:** in a run with `N>1`, total lanes must exceed `N`, no lane may use `**` or another repo-wide glob, and no wave may be a single `w<n>-impl` lane owning the whole tree. Work that is genuinely serial is a single-wave (`N=1`) run.
- **Parallelism payoff:** fan out only with ≥2 independent write surfaces **and** a verification path (executable `[verify]` commands, or independent review for multi-lane waves); otherwise run `N=1`. Record `payoff`, `basis`, and `budget` in `RUN.md`.

### Lane balance

- Counting lanes is not enough. In a parallel run (`N>1`), **surface per lane** must stay bounded: a lane declares at most **10 globs** and at most **4 distinct top-level path prefixes**. A lane that exceeds either bound is a decomposition defect and must be split (or the run is `N=1`).
- `validate.py --run` enforces the glob and top-level-prefix caps. The meter is reported per wave as `lane_surface: <lane>=<globs>/<prefixes>`.
- A wave may still declare more lanes than `cap`; balance is about write surface, not slot count.

### Run preflight and baseline

- Before wave 1 spawns, record two append-only fields in `RUN.md`:
  - `preflight: <disk-free-gb>:<bazel-slots>:<other>` — the environment check (free disk, available slots, and any host constraint). A run whose preflight fails does not spawn.
  - `baseline: green` or `baseline: known-red(<comma-separated targets>)` — the build-policy `[verify]` state at HEAD before the run starts. Run it once, or record the known-red set from a recent run.
- Terminal verify classifies each failing target as `run-caused` (not in the baseline) or `baseline` (pre-existing). Baseline failures are reported, never silently fixed inside the run.
- These fields are part of `RUN.md` and are required even when no build policy exists (`preflight: <...>`, `baseline: n/a`).

## Lanes and ownership

- Lane IDs are `w<n>-<lane>` from the manifest. The `n` must equal the wave number. `verify` and `orchestrator` are reserved as *manifest* lane slugs: `w<N>-verify` is a stage label created by the orchestrator, never a manifest lane.
- Owners are write-capable agents only: `coder`, `scribe`, `editor`, `assistant`. Read-only agents (`explore`, `researcher`, `plan`, `build`) are never lane owners.
- `coder` and `assistant` may run commands and must give command+exit-code evidence. `scribe` and `editor` may write but have bash denied: they make no build/test claim, run no command, and escalate if a build is required.
- A lane is scoped to one wave; a **fresh instance** runs each wave. Continuity lives in the logs and artifacts, never in a persistent live agent.
- No new lanes may be created mid-run, and **lanes must not spawn subagents**.
- A lane may write only: its declared globs, its journal `logs/<lane>.md`, protocol messages/replies in `inbox/`, and its own `state/lanes/<lane>.done.md`.
- A first attempt writes `ATTEMPT: 1` as the **first line** of its journal; a retasked instance appends `ATTEMPT: <k>` to the existing journal before its new steps. Each lane then journals each step, drains, and writes its completion record **as its last action**:

  ```markdown
  ---
  lane: w2-api
  wave: 2
  attempt: 1
  status: complete
  assumptions: none
  confidence: high
  started: 2026-11-12T03:10:00Z
  finished: 2026-11-12T03:40:00Z
  timestamp: 2026-11-12T03:40:00Z
  ---
  ## Evidence
  - inbox: empty | <n> drained
  - build: <command> -> exit 0   (bash-capable lanes only)
  - produced: <exact artifact paths> | none — <reason why this lane produces no tracked path>
  - disconfirming: <what was NOT checked / what would falsify this>
  ## Self-audit
  - ef-commands: <n> executed, <n> pass
  - mutations: <n> declared, <n> killed
  - shims: none | <n> declared
  ## Affected build targets
  | target | command | exit |
  |---|---|---|
  | //core:foo | tools/bazel/mn-bazel-lane test //core:foo | 0 |
  ## EF evidence
  | item | test id | exact command | exit code | status |
  |---|---|---|---|---|
  | EF1 | tests/deploy_lock_test.sh::umask077 | bash tests/deploy_lock_test.sh umask077 | 0 | pass |
  ## Pins & injections
  | id | kind | test file:line | mechanism | invariant guarded |
  |---|---|---|---|---|
  | P1 | pin | tests/deploy_lock_test.sh:42 | awk source pin on the umask preamble | lock mode pinned at creation |
  ## Mutation evidence
  | pin id | mechanism | mutation (exact) | rerun (exact) | exit | failing assertion |
  |---|---|---|---|---|---|
  | P1 | sed | sed -i 's/^chmod 600/:/' <scratch>/deploy.sh | bash <scratch>/deploy_lock_test.sh | 1 | expected mode 0644, got 0600 |
  ## Production seams
  | seam | production caller | behavioral test file:line | unreachable mutation | ignored-result/semantic mutation |
  |---|---|---|---|---|
  | deploy_lock | deploy/aws/deploy.sh:120 | tests/deploy_lock_test.sh:30 | if false { set_lock_mode } | ignore set_lock_mode() result |
  <!-- RECORD-COMPLETE -->
  ```

  Required frontmatter: `lane`, `wave`, `attempt`, `status`, `assumptions`, `confidence`, `started`, `finished`, `timestamp`. An invalid `finished` (missing, non-ISO-8601, or earlier than `started`) or a `finished` more than 192 hours after `started` makes the record invalid. A record missing any required field (or the sentinel) is treated as absent. `status: partial` still means the lane is NOT done.

  Done-record naming tracks the attempt: attempt 1 is `<lane>.done.md`, attempt `k ≥ 2` is `<lane>.attempt<k>.done.md` (the `.attempt<k>.done.md` form); the `attempt:` value MUST agree with the filename, and "latest" means the highest attempt present.

  `## Pins & injections` declares every diff-scoped structural pin and failure-injection shim the lane introduced or modified in this run (see "Test evidence"); when there are none, the body is the literal word `none`. `## Mutation evidence` records one row per mutation kill (or the literal word `none` when there are none); the `pin id` cell may list several ids (a single kill can prove several pins), and the union of killed ids must cover the declared pins. Mutation rows live only here — never in `## EF evidence` — because their `exit` is intentionally non-zero.

### Lane preflight and self-audit

Before writing its done record, every lane runs **all** of the following and records the outcome in `## Self-audit`:

1. Every command in `## EF evidence`, capturing its exit code. `ef-commands: <n> executed, <n> pass` must match the table.
2. Every declared pin's mutation kill on a scratch copy, confirming a non-zero exit. `mutations: <n> declared, <n> killed` must match, and the killed-id union must cover the declared pins.
3. The shim scan (next section): every diff-scoped command substitution is declared, or `shims: none`.
4. Write the staged record at `state/lanes/<lane>.done.md.tmp` (or the attempt form) with the `## Self-audit` numbers, then run `python3 <skill>/validate.py --lane <run-dir> <lane> <tmp-path>` — draft mode does not yet require the sentinel. It exits 0 only when the record, EF rows, pins, and shim declarations are structurally valid. Fix any non-zero result, then `rename(2)` the draft into its final name as the last action. Running `--lane` without a path re-checks the published record.

A self-audit line that disagrees with the tables is a defect of severity ≥ `MAJOR` (`root_class: process`). `validate.py --run` checks the block is present with its three counters; the reviewer checks that the numbers are true.

### Lane packets

- The scaffold writes `state/lane-packets/<lane>.md` for every lane: its globs, its `CONTRACT.md` acceptance rows, its applicable EF items with `proof:`, the build command + slot, and the done-record template.
- A lane reads `PROTOCOL.md`, `CONTRACT.md`, then its own packet, and works from the packet. The packet is generated, never lane-edited; a stale packet is a scaffold defect.
- `validate.py --run` requires a packet for every lane.

## Message schema

Immutable files only. Requests are written to `inbox/<to>/<msgid>.md`. Replies are written to the ORIGINAL SENDER's inbox as `inbox/<from>/<msgid>.reply.md`. Never edit an existing file. Never rewrite a reply file — if it exists, the message is already answered; skip it.

MSG-ID = `<from>-<UTCyyyymmddThhmmssZ>-<slug>`.

Request template:

```markdown
---
msg: fixa-caddy-20261027T021500Z-esbuild-comment
from: fixa-caddy
to: fixb-packaging
kind: request            # request | note | answer | blocker | escalation
step: 3
blocking: false
ref: -
created: 2026-10-27T02:15:00Z
---
## Ask
<imperative, one paragraph>
## Files
- tools/ci/x.sh:40-88 — <what must change>
## Acceptance
- <test to add> + <gate command>
```

A reply uses the same frontmatter with `ref: <msgid>` set, `kind: answer`, and a REQUIRED `disposition:` field whose value is exactly one of `done`, `rejected`, `answered`, `deferred`, `escalated`. A reply without a `disposition` field is invalid and is treated as unreplied.

Reply example:

```markdown
---
msg: fixb-packaging-20261027T024000Z-esbuild-comment
from: fixb-packaging
to: fixa-caddy
kind: answer
disposition: rejected
ref: fixa-caddy-20261027T021500Z-esbuild-comment
---
## Disposition
`rejected` — outside my globs; the correct owner is `fixa-caddy`.
```

Status is DERIVED, never stored: a message is OPEN iff no file matching `inbox/*/<msgid>.reply.md` exists. There is no CLAIMED state; in-progress is evidenced by the recipient's journal step citing the msgid.

## Kinds and capabilities

| kind | who may send |
| --- | --- |
| request | writers only (coder, scribe, editor, assistant) |
| note, answer | anyone |
| blocker, escalation | anyone |

Read-only lanes (explore, researcher) may NOT send `request`. They file a `note` to the owning lane plus an `escalation` to the orchestrator.

Every message addressed to a lane requires a reply regardless of its `kind` — `answered` is the correct reply to a `note`, and `escalated` is the correct reply when the item needs the orchestrator. A lane may never leave an inbound message without a reply file.

Escalation is a normal message with `kind: escalation`, `to: orchestrator`, `ref: <msgid>`.

## No authority transfer

A request is actionable ONLY if it falls inside the recipient's declared globs. Otherwise the recipient writes a `rejected` reply naming the correct owner. `rejected` is a correct outcome and is never treated as a failure. A lane must never edit outside its globs because a peer asked it to.

## Drain protocol

Drain at three points: at lane start, after each completed step, and before declaring done.

A "step" is one announced unit of work in the lane's journal — never per-file-edit.

Anti-polling: never sleep, never wait, never watch. If blocked, record it and continue with the next unblocked step.

Journal path `logs/<lane>.md`, single-writer (only that lane writes it). Required shape:

```
ATTEMPT: 1
## STEP 3 — <title> [started|done]
<result / commands / evidence>
INBOX: empty
```

The final `INBOX:` line uses one of the two permitted literal forms `INBOX: empty` and `INBOX: <n> drained`, where `<n>` is an actual integer.

`blocking: true` means the sender cannot complete its current step: it journals `PENDING-<msgid>` and proceeds to the next unblocked step. If no unblocked step remains, it escalates and ends its run.

## Build & test

This section applies only when the repository declares a `build-policy` block (for example in its root `AGENTS.md`). When it declares none, this section imposes nothing and the lane follows the build command the project documents.

- Before the first build: load the declared `build_skill`, read the repository's `build-policy` block, and run the preflight it specifies. If the preflight fails, do not start work — report the failure and its exit code.
- All build, test, and query commands go through the declared wrapper with a unique slot claimed for this lane. Never invoke a bare build tool, and never reuse another lane's slot.
- A lane's completion record MUST include, for every build or test claim, the exact command and its exit code. A lane that could not build must say so and give the reason; it must not claim success.
- Do not paste whole build logs into replies. Quote the failing action and its error line.
- A verifier that cannot claim a slot or whose preflight fails records `status: failed`; it never runs a verify command with a shared slot.

## Test evidence

- **Outcome assertions are primary:** exit codes, file bytes and modes, output lines, state transitions. "The code called X" is not an outcome.
- **Structural pins are secondary and mutation-proven:** a source-text pin is legitimate only for invariants unobservable at runtime, and each pin or injection introduced or modified by the lane in this run (**diff-scoped**) MUST be paired with (a) a runtime outcome test and (b) a **mutation kill** — a recorded edit to the implementation that the paired test must fail on. The kill runs on a scratch copy (never the repo tree) and is recorded in the lane's `## Mutation evidence` section. An unverifiable pin, a pin absent from `## Pins & injections`, or a declared pin/injection without a killing mutation row is a defect of severity ≥ `MAJOR`.
- **Diff-scoped pins and injections:** mandatory mutation evidence applies to every structural pin (awk/grep source pin) the lane added or changed, and every **injection** — a test-controlled substitution of a real command (sudo/systemctl/chmod/chown/ssh/sed) whose failure path is the asserted behavior. Pre-existing untouched pins are out of scope (but still citable if wrong); pure environment-modeling shims that assert a runtime outcome (umask→mode, secure_path→resolved-binary) owe nothing.
- **Mutation rows are separate from EF evidence:** the terminal verify step explicitly **ignores `## Mutation evidence`** — it re-executes only `## EF evidence` commands — because a mutation row's expected exit is non-zero. A mutation the suite survives (exit 0) is itself a defect of severity ≥ `MAJOR`.
- **Shims model the environment, never the answer:** a fake `sudo`/`systemctl`/ssh may reproduce privilege drop, secure_path, non-zero rc, latency, or umask, but must not encode the expected result. A test that can only pass is vacuous — a defect of severity ≥ `MAJOR` with `root_class: env-fidelity`.
- **Real binaries for environment properties:** use real `timeout`+`pgrep`, a real restrictive umask, and `runuser`/`setpriv` for non-root. A skipped EF test is reported as `skipped`, never `pass`; an item whose only evidence is skipped is forced to `proof: canary`.
- A lane done record gains an `## EF evidence` table with one row per applicable `in-lane`/`both` item: `| EF1 | tests/deploy_lock_test.sh::umask077 | bash tests/deploy_lock_test.sh umask077 | 0 | pass |` (`item | test id | exact command | exit code | pass|skipped`).
- Evidence is reproduced, not trusted: the per-wave verify re-executes every cited command. A missing test, a different exit code, or a non-existent command fails verify and then writes a `D<k>` citing the verify record.
- **Build-touching lanes run affected targets.** A lane whose globs match a build manifest (`BUILD`, `BUILD.bazel`, `MODULE.bazel`, `WORKSPACE`, `*.bzl`) must run the affected build/test targets and record them under `## Affected build targets` (`| target | command | exit |`). Terminal verify treats a missing affected-target table as a lane defect; per-wave verify uses it as the affected-target set.

### Shim declaration

- A **shim** is any test-controlled substitution of a real command. Diff-scoped shims must be declared in `## Pins & injections` with their exact file:line, exactly like structural pins.
- The mechanical scan flags, in any `produced:` test file, a function or file that shadows a real command — `sudo`, `systemctl`, `chmod`, `chown`, `ssh`, `scp`, `sed`, `timeout`, `curl`, `pgrep`, `runuser`, `setpriv`, `install`, `tar` — or a `PATH` prepend that creates a shim directory. Each flagged file must appear in some declared pin row's `test file:line`.
- An undeclared shim is a defect ≥ `MAJOR` (`root_class: process`): it is invisible to review and evasion of the mutation rule. A declared shim still owes a mutation kill. Pure environment-modeling shims (umask, secure_path) declare `kind: injection` and owe a runtime outcome, not a kill.

## Defect records

- `state/defects/` is created empty by the scaffold. Each defect is one write-once record using the standard primitive (hidden tmp → fsync → `rename(2)`, `O_CREAT|O_EXCL`, `<!-- RECORD-COMPLETE -->`). There is no mutable ledger; gate audits and the report derive a ledger table.
- ID allocation: `k = 1 + highest existing D<k>.md` (sentinel or not). Create with exclusive create; on `EEXIST` re-scan and retry with max+1. A byte-identical replay is already written. Gaps from quarantined torn records are permitted and reported.
- Severity is totally ordered: **CRITICAL > HIGH > MAJOR > MEDIUM > MINOR > LOW**. The single blocking threshold is **≥ MAJOR**, applied identically at wave gates (R1), the terminal audit, and the REPORT headline's `open (>=MAJOR m)` count. Severity is assigned by the rubric in "Verification", not by free judgment.
- `D<k>.md` frontmatter is required: `id`, `discovered_by` (`review-<n>-<k>|verify-<n>|test|canary-<k>|operator|post-release|w<n>-<lane>`), `location`, `severity` (`CRITICAL|HIGH|MAJOR|MEDIUM|MINOR|LOW`), `severity_basis` (one clause naming the rubric row or the concrete consequence that sets the severity), `root_class` (`env-fidelity|logic|interface|observability|process`), `ef_item` (`EF<n>|none`, required when `root_class: env-fidelity`, else `-`), `why_missed`, `source`, `timestamp`. `why_missed` is mandatory, one sentence, and names a mechanism — never a person or model; `-` is invalid. `source` points at the **already-written stage record** that cited the defect — a wave record (`state/waves/<n>.*`), a canary or verify record (`state/waves/canary*.md` / `state/waves/verify*.md`), or a lane record (`state/lanes/<lane>.*`). Write that stage record first, then the `D<k>` citing it (for review, verify, and canary sources); a `D<k>.source` must reference an already-committed record.
- Optional linkage records a re-find of an existing issue: `duplicate_of: D<j>` when the prior defect was **open** at discovery time (no pre-discovery `.fix.md`), or `supersedes: D<j>` when the prior defect was **closed** (a `.fix.md` existed before this record) — i.e. a fix that did not hold. A linked record still carries the full required frontmatter (including `severity_basis`); linkage never replaces the `why_missed` mechanism sentence. Links must be **acyclic** and reference an **existing lower-numbered** record; a dangling or forward link is invalid.
- `D<k>.fix.md` (`id`, `fixed_by`, `verified_by`, `timestamp`, and `reviewer_agent`, `producer_agents`, `raw_review_sha256`, `red_run`, `green_run`) and `D<k>.waiver.md` (`id`, `reason`, `operator_msgid`, `timestamp`) are write-once. A defect with neither is open; presence is the state and nothing is rewritten. The fix is reviewer-signed: `verified_by` must resolve to an existing committed `status: passed` review or gate whose timestamp follows the change; a producer may never write its own closure.
- `D<k>.remediated.md` records a post-gate fix without rewriting the earlier gate: `id`, `fixed_by`, `verified_by`, `supersedes_gate`, `operator_msgid`, `timestamp`, plus the same reviewer/red-green fields. It must cite the gate it amends. Carried debt is capped: `RUN.md` records `carried_cap: <n>` (default 10), the report lists every carried id, and each carried MEDIUM+ needs an operator acceptance msgid; a waiver of a shipped-artifact break needs an owner wave and a present acceptance test.
- **R4 — fix/waiver records are gate-time artifacts:** a `.fix.md` or `.waiver.md` is written **when the defect is closed, by the stage that closes it**, and MUST carry a `timestamp` **earlier than the gate** it supports. A fix/waiver written or timestamped at or after its wave gate is invalid, and a gate that relied on it is invalid (quarantined). Never batch-write fix or waiver records after the run.
- `D<k>.fix.md` is written by the **retry review** that re-verifies the fix (a producer may not certify its own fix); `verified_by:` names that review. In a wave with no review (a non-qualifying single-lane wave), the **gate writer** dispositions the defect and writes `D<k>.fix.md` with `dispositioned_by: gate-<n>`.
- Writers: the coder writing a review writes every defect that review cites; verify writes EF-evidence mismatches (`verify-<n>`); the coder writing a canary record writes the canary record first and then its findings citing it; a lane's later attempt writes its own finding before re-task. For review, verify, and canary findings the stage record that evidences the defect is written first, then the `D<k>` citing it. A post-release defect is a `post-release` record in the run's `state/defects/`; the run directory remains the durable home and the ledger is regenerated on demand.

## Production reachability and fix acceptance (R10)

- **R10 — production seams are behaviorally reachable.** Every changed production call site or branch must have a behavioral test that fails when the call/branch is made unreachable (`if false { <call> }`, early return, ignored result, or a semantic rewrite) and passes on the fixed tree. A source-text/substring/count pin is **supplementary** and is never sufficient for a production seam. Each lane done record carries a `## Production seams` section: `none`, or a table `| seam | production caller | behavioral test file:line | unreachable mutation | ignored-result/semantic mutation |`. A missing reachability test, or a seam whose only kill is a text pin, is a defect ≥ `MAJOR` (`root_class: process`) and blocks the gate.
- **Red-green fix acceptance.** A fix is accepted only with a test that fails on the pre-fix tree and passes on the fixed tree. The fix record carries `red_run:` (the exact failing pre-fix command, exit, and failing assertion) and `green_run:` (the same command after the fix). A fix without a recorded red run is invalid; a green-only test proves nothing.
- **Reviewer-owned mutation logs.** The reviewer, never the producer, writes and commits `state/waves/<n>.mutations-<k>.md` with exact diff, command, exit, failing assertion, scratch path, and `sha256` for every replaced mutation claim. Mutations run on a fresh copy. Each round must add adversarial negative controls — present-but-ignored, unreachable, decoy comment, wrong argument — and the coder is not shown the negative-control list before submitting.
- **Bounded defect remediation.** Independent of wave retries, a defect may have at most two failed fix reviews. At the second FAIL, halt and require an operator checkpoint plus a second independent adjudicator; at the third FAIL, append no further fix round, report `NOT DONE (defect D<k>: 3 failed reviews)`, and require a re-scope, a new run, or a recorded waiver. A PASS after two or more FAILs is valid only when the adjudicator reproduces the original operator symptom end-to-end and signs it.
- **Lifecycle matrix.** Every run with a stateful service/stream seam declares, in `CONTRACT.md`, an invariant + transition matrix covering A/B publisher × `accept`/`probe`/`materialize`/`validate`/`install`/`confirm` × egress `stop`/`restart`/`override`/`error`. The validator parses the matrix table (not just the heading). A new sibling defect on the same seam is charged to the prior fix round, not treated as a fresh discovery.
- **Post-terminal scope drift.** Any code change after the terminal verify must be a canary-fix wave `N+1` with a gate, or a new run. A change with no wave/gate is scope drift: stop, append the wave, and run the ladder. `STATUS: DONE` is refused while the working tree/HEAD differs from the last gated artifact (no fix or waiver timestamp may postdate the terminal verify).

## Release integrity and artifact binding

- **Artifact binding is mandatory.** Every terminal verify and every canary record carries `commit`, `tag`, `artifact_sha256`, and `verify_sha256`; a terminal verify also carries `artifact_target`. On a terminal verify, `verify_sha256` is the hash of the verified artifact and must equal its own `artifact_sha256`; on a canary it equals the referenced verify's `artifact_sha256`. `state/release.md` records the release tuple `commit`, `tag`, `artifact_sha256`, `binary_sha256`, `manifest_sha256`, and is created at the release gate (never at scaffold); it is required for a DONE or canary-passed run and must match the latest canary and terminal verify. A canary for a different `artifact_sha256`/`commit` is stale and does not count.
- **Verified hash chain.** A passed canary's `verify_sha256` must equal the referenced fresh terminal verify's `artifact_sha256`; the referenced verify must postdate the last gate and every fix/waiver. Each canary attempt `k≥2` is preceded by `verify-<k>.gate.md` for the identical artifact.
- **Release gate.** Tag/publish/deploy is refused unless a passed canary's `artifact_sha256` and `revision` equal the release artifact's; the only override is a recorded `CANARY-CHANGE <utc> release=waived msgid=<id>` surfaced in the report as `release: waived`.
- Canary preflight, authorization/cap exceptions, parsed teardown, the ordered assertion ladder, opt-out records, and non-vacuous assertions are defined in §Canary; this section owns only binding, hash chain, and the release gate.

## Gates and records

- A wave passes only when: every lane has a valid done record and a clean directory-truth audit; every `consumes` path exists; the orchestrator inbox has a reply for every item; no orphan or live lane remains; a declared per-wave verify record is `passed`; for a wave with **≥2 lanes** a committed review record with `status: passed` and a committed reconcile record with a valid status (`consistent|contradictions-resolved|escalated`); messages to already-gate-passed waves have been converted; and **(12) open-defect block** — no defect record whose `source` cites this wave has severity ≥ MAJOR without a `.fix.md` or `.waiver.md` that predates this gate (R4). MEDIUM/LOW defects on an otherwise-passing wave do not block: record them in the gate record as `carried: D3,D5` (grammar `carried: D<k>,D<k>,…`, or `-` when none) and surface them as open items in the REPORT; they are not force-reassigned to a later lane.
- A gate or review record that `validate.py --run` rejects is **quarantined**: renamed `<name>.invalid-<utc>` (reusing the torn-record convention). The wave re-enters the rejected stage at the same attempt number `k`; quarantined names never match the gate/review record patterns and are ignored by resume contiguity. Quarantine events are listed in the REPORT.
- A gate, verify, or canary record is written only after the coder runs `validate.py --run <run-dir>` and gets exit 0; a non-zero exit routes the wave to `blocked`/quarantine instead of writing the record. Write the stage record (verify/canary) first, then any `D<k>` it evidences, so every `source` names an already-committed record.
- Gate, blocked, retry, verify, review, reconcile, and report records are written by a delegated `coder` atomically: write a hidden temp file, fsync, `rename(2)`, final line `<!-- RECORD-COMPLETE -->`. Creation uses `O_CREAT|O_EXCL`; on `EEXIST`, verify a byte-identical replay or abort.
- A torn coder-written record is treated as ABSENT and quarantined by rename. A record is present only with the sentinel and parseable required frontmatter.
- `<n>.blocked-<k>.md` is written once per failed attempt `k`; it never overwrites an earlier attempt. A blocked wave does not auto-retry: it halts until an operator authorizes `state/waves/<n>.retry-<k>.md` naming the highest blocked `k`. The wave-retry cap is hard: a wave may be retried at most 3 times, so only `retry-1` and `retry-2` are authorizable. A `<n>.retry-3.md` is invalid (the validator rejects it); after `<n>.blocked-3.md` the orchestrator must offer the operator **waive, re-scope, or abandon**.
- **Retry scoping.** A retry record carries `lanes: <lane>,<lane>` naming only the lanes that own the cited defects (or `lanes: all` for a genuine whole-wave defect). Only those lanes are re-tasked; a retry review verifies each cited fix plus a named regression set, not the whole wave. Unaffected lanes keep their prior done record and are re-audited, not re-run. A retry that re-tasks a lane outside `lanes:` is invalid.
- If both `<n>.gate.md` and `<n>.blocked-<k>.md` exist, **gate wins**; blocked files are retained as history.
- Resume: `current_wave = 1 + highest contiguous <n>.gate.md`; the gate set excludes `verify.gate.md` and `verify-<k>.gate.md`. A gate beyond a missing prefix is corruption: quarantine and re-run.
- Gate audit checks 9–17 — (9) defect completeness, (10) EF coverage and mutation proof, (11) review validity, (12) open-defect block, (13) lane preflight, (14) lane balance, (15) verify coverage, (16) shim declaration, (17) metrics/rework — are executed mechanically by `validate.py --run`; their predicates are defined in §Defect records, §Test evidence, §Verification, §Lanes and ownership, §Decomposition and parallelism, and §Metrics.
- Terminal audit: the canary verdict exists and is consistent with `RUN.md` `canary:`/`canary_executor:`; a passed canary references the latest `verify.gate.md` or `verify-<k>.gate.md`; and no defect of severity **≥ MAJOR** is open (each such `D<k>` has a `.fix.md` or `.waiver.md`), otherwise the run is NOT DONE.

## Verification

- `w<N>-verify` runs when the wave's `verify` is non-empty, after all implementation lanes audit clean and no other lane is live. It has empty tree globs, runs each selected command through the wrapper with its own slot, and writes `state/waves/<n>.verify-<k>.md` with per-command exit codes. It **never** creates an inbox item, so it cannot block its own gate.
- **Per-wave verify is mandatory for build-touching waves.** When the project declares a build policy, a wave with any lane glob matching a build manifest (`BUILD`, `BUILD.bazel`, `MODULE.bazel`, `WORKSPACE`, `*.bzl`) must declare a non-empty `verify:`; `verify: -` is valid only for waves with no build-touching lane. This is the mechanism that prevents a wave from gating while its targets do not build. A wave that declares `verify: -` anyway is invalid at scaffold time.
- **Cross-platform debt.** When the run ships a platform-specific artifact, terminal verify records `verification_debt: cross-arch(<host>-><target>)` if tests ran only off-target. A run may report DONE with recorded cross-platform debt, but the debt is surfaced in `## Run health` and the report.
- Every wave with **≥2 lanes** gets an independent review after its verify drain and before reconciliation. A read-only reviewer (never a lane owner, never a producer of that wave's artifacts, and never shown the producers' journals or reasoning) returns per-criterion verdicts with cited defects (file:line) against the rubric: (1) correctness vs contract, (2) cross-lane interface consistency, (3) error-handling gaps, (4) unverifiable claims, (5) **environment fidelity** — for each applicable EF item, does the artifact behave the same on a real host? The reviewer actively falsifies privilege/umask boundaries, PATH under sudo, self-matching patterns, boot-time service interactions, bounded waits, refusal observability, real-tool renderings, and provisioning prerequisites; a test that passes only because its shim models the happy path is cited as an environment-fidelity defect with the vacuous test's file:line, and `not applicable` rows and allowlist reasons are second-guessed. A `coder` then writes `state/waves/<n>.review-<k>.md` (`wave`, `status: passed|failed`, rubric table, cited defects) first, then the `D<k>` records citing it; `k = 1 + highest blocked attempt for this wave`. On `failed`, write `blocked-<k>`, halt, and escalate.
- **Review verdict is mechanical:** a review that cites **any** defect of severity ≥ MAJOR returns `status: failed`, regardless of rubric-row outcomes; `passed` with an open ≥ MAJOR citation is an invalid review record (quarantined). MEDIUM/LOW citations may accompany `passed` and are carried in the gate. The review dispositions every open defect sourced to its wave: it confirms a fix by writing `D<j>.fix.md` (a producer may not certify its own fix) or mints a linked `supersedes`/`duplicate_of` record.
- **Independence is recorded:** every review record carries `reviewer_agent`, `producer_agents`, and `raw_review_sha256`. `reviewer_agent` must not appear in `producer_agents`, and the review `timestamp` must be at or after the newest lane done record and every fix/waiver for its wave. One task may never write both the review and the gate for the same wave.
- **Criterion→severity rubric:** criterion 4 (an unverifiable claim / a diff-scoped pin or injection without a mutation kill / a vacuous shim) ⇒ **≥ MAJOR**; criterion 3 (error handling that can corrupt or silently lose host state) ⇒ **≥ MAJOR**; criterion 1/2 (a cross-lane contract break that changes a shipped interface) ⇒ **≥ MAJOR**; default ⇒ **MEDIUM**; **MINOR/LOW** only for cosmetic, non-behavioral findings.
- **Independence loosening:** the reviewer MAY read a done record's artifact sections — `## Evidence`, `## EF evidence`, `## Pins & injections`, `## Mutation evidence` — and the repo tests, because these are claims under test, not the producer's reasoning. Producer `logs/`, journals, and reconciliation records stay hidden.
- In a qualifying run, a review record lacking the criterion-5 row is invalid (treated as absent). Every qualifying **single-lane** wave gets one EF-only review `state/waves/<n>.review-<k>.md` containing only the criterion-5 row with `status: passed|failed`; reconciliation stays skipped and a failed EF-only review blocks the gate like a full review.
- Reconciliation then has a `coder` read all lane done records (`assumptions`, `confidence`, `produced`) plus the review verdicts, diff them against `CONTRACT.md`, and write `state/waves/<n>.reconcile-<k>.md` with a decision table (agreements, contradictions, the assumption each contradiction hinges on) and `status: consistent|contradictions-resolved|escalated`. A contradiction resolves only with a cited contract clause or test; otherwise it stays `escalated` and also files an orchestrator escalation.
- Review and reconciliation stages **never create inbox items** — like verify, they cannot block their own gate. Non-qualifying single-lane waves skip both.
- The implicit terminal stage `verify` runs after the last numbered wave gates. With a build policy it runs the full `[verify]` table and writes `state/waves/verify.gate.md` (`status: passed`) or `verify.blocked-<k>.md`. In a qualifying run — with or without a build policy — it also re-executes every lane `## EF evidence` command and records the per-command results in the gate record; a missing test, a different exit code, or a non-existent command fails verify (writing `verify.blocked-<k>.md`) and then writes a `D<k>` citing it. With no build policy and a non-qualifying run it writes `verify.gate.md` with `status: skipped`; no command runs. A re-verify before canary attempt `k≥2` writes `state/waves/verify-<k>.gate.md`.
- A run is DONE only when **every** manifest wave `1..N` has a passed gate, the terminal verify gate exists with `status: passed|skipped` and is after the last gate/fix with the release artifact binding, and, for a canary-qualifying run, either a committed `state/canary/opt-out.md` with a resolvable operator msgid exists or the latest canary attempt has a passed `canary-<k>.gate.md` whose `artifact_sha256`/`commit`/`tag` equal the terminal verify and `state/release.md`. No fix/waiver timestamp may postdate the terminal verify (no scope drift).

## Metrics

- `state/metrics.json` is a **derived** artifact (the one exception to record immutability): rewritten atomically at each wave gate and again at the report. It is generated from records, never hand-edited.
- Required keys: `run_id`, `started`, `finished`, `wall_clock_seconds`, `waves`, `lanes`, `lane_executions`, `retries`, `operator_interventions`, `quarantine_events`, `defects_by_stage`, `defects_by_severity`, `defects_by_root_class`, `evidence_defect_share`, `rework_cost_share`, `first_pass_wave_yield`, `first_pass_lane_yield`, `verify_escapes`, `lane_surface`, plus `delegations_used`, `deadline_hours`, `artifact_sha256`, `revision`, `validator_exit`, `carried_count`, `quarantine_records`.
- **Values are derived, not asserted.** `waves`, `lanes`, `lane_executions`, `retries`, `quarantine_events`, `carried_count`, `defects_by_severity`, and `defects_by_root_class` are recomputed from records and must equal the ledger; `finished` is the newest committed record timestamp; `delegations_used` and `wall_clock_seconds` are compared to `RUN.md` `delegation_budget` and `deadline_hours`. A mismatch is a validator failure, not a warning.
- **Budget counts every delegation.** `RUN.md` records `delegation_budget` (every `task`/`delegate` invocation, including reviews, gates, fixes, and canaries) and `deadline_hours`. The orchestrator halts with `blocked` and escalates at 80% of either; exceeding either is a hard failure.
- The report's `## Run health` table echoes these keys against fixed targets: first-pass wave yield ≥ 0.70, first-pass lane yield ≥ 0.80, evidence-defect share ≤ 0.20, verify escapes = 0, rework cost share ≤ 0.20, operator interventions ≤ 1 per wave. A missed target is reported, not hidden; a first-pass wave yield of 0 or an evidence-defect share > 0.50 requires a retrospective note in `## Rework`.

## Canary

- Terminal ladder: waves → verify → **canary** → report → (optional) **Release gate**. A run is **canary-qualifying** iff it is env-fidelity-qualifying AND its artifacts ship to hosts (deploy/setup entrypoints, unit templates, or a baked image); `canary: required` is the operator's decision to run it, recorded in `RUN.md` before wave 1 spawns.
- `RUN.md` records `canary: required|opt-out(<reason>)|not-required`, `canary_executor: operator|agent`, `canary_attempts_authorized` (default 3), and `canary_attempts_reserved`; the default executor is `operator`. Changing any of these after wave 1 spawns requires an operator message, recorded as an append-only `CANARY-CHANGE <utc> <field>=<value> msgid=<id>` line in `state/canary/changes.md`. `canary: opt-out(<reason>)` is valid only with a committed `state/canary/opt-out.md` carrying `operator_msgid`, `reason`, `timestamp`, and the sentinel.
- **Preflight (does not consume an attempt).** Every attempt `k` has a committed `state/canary/preflight-<k>.md`: deployed binary SHA equals `artifact_sha256`; a local entrypoint/`run_media` smoke runs a real short fixture; `/healthz` transitions 503→200; `/metrics` gauges agree with `/status`; every `proof: in-lane|both` EF command re-executes. A missing preflight fails the run; a preflight failure is a normal fix cycle: re-run preflight, do not spend an attempt; the reserve is released only after preflight passes.
- **Operator mode (default):** a coder writes `state/canary/runbook.md` (or `runbook-<k>.md` when it changes) with host preparation, the exact entrypoint invocation, success assertions, and the evidence to paste back; the orchestrator halts at `STATUS: NOT DONE (canary: awaiting operator)`. Pasted output is written verbatim to `state/canary/output-<k>.md`; the coder checks it against the runbook without interpreting or editing it. There is no timeout and no automatic opt-out.
- **Agent mode:** requires write-once `state/canary/grant.md` from an operator message with `operator_msgid`, `target`, `credential_profile`, `allowed_commands`, `ttl`, `teardown`. A missing field refuses the spawn. The agent runs nothing outside `allowed_commands`, every command obeys EF5, exceeding `ttl` aborts the attempt as failed (`ttl exceeded`) and still performs teardown; the parsed teardown outcome is mandatory evidence.
- Assertions: (1) the changed entrypoint runs as an operator would; (2) declared success criteria hold; (3) every `proof: canary|both` item and every item forced to canary by skipped evidence is checked on the real host; (4) image-touching runs launch a fresh instance from the newly baked AMI and observe an enabled-unit set equal to the EF4 allowlist; (5) **contract-derived acceptance** — every observable acceptance criterion in `CONTRACT.md` (`C<k>`, canary/both `EF<n>`, `§5`/`§9`) has exactly one row in `## Assertions` (`| contract clause | assertion | observed |`), the frontmatter `assertions:` equals the required count, and a passed row rejects an empty/`-`/`n/a`/`not evaluated` `observed` cell unless explicitly carried with a defect id. (6) **artifact binding** — `commit`, `tag`, `artifact_sha256`, and `verify_sha256` are present; `verify_sha256` equals the referenced fresh terminal verify's `artifact_sha256`; the verify postdates the last gate/fix. (7) **ordered ladder** — assertions run in a fixed order and continue past non-destructive failures where safe.
- Records are write-once: `state/waves/canary-<k>.gate.md` (attempt passed) or `state/waves/canary.blocked-<k>.md` (failed or awaiting operator), with frontmatter `stage`, `attempt`, `status`, `executor`, `verify`, `verify_sha256`, `commit`, `tag`, `artifact_sha256`, `artifact_target`, `revision`, `host`, `ami`, `entrypoint`, `assertions`, `evidence`, `teardown`, `defects`, `timestamp`. `teardown` is parsed: `teardown: instance=<id> state=<terminated|stopped|left-running> reason=<...> operator_msgid=<...>`; `left-running` requires a valid msgid and an owner/deadline, the default is `terminated`. A passed canary is valid only if `verify:` points at the latest terminal verify gate for the identical artifact.
- **Canonical names only.** Only `canary-<k>.gate.md`, `canary.blocked-<k>.md`, `canary.retry-<k>.md`, and `canary.exception-<k>.md` are recognised under `state/waves/`. Attempts are contiguous `1..max`; the latest attempt has either a gate or a blocked record. Any other `canary*` name is invalid and the validator fails (no hidden attempts). Every `canary.retry-<k>.md` requires a matching `canary.blocked-<k>.md` and a resolvable `operator_msgid`.
- **Authorization cap.** Attempt `k` is authorized only when `k <= canary_attempts_authorized` or a write-once cap exception is present (`state/canary/exception.md` or `canary.exception-<k>.md`) with `operator_msgid` resolving in `inbox/orchestrator/`, `attempt` bound to `k`, `reason`, `timestamp`, and `authorized:` at least `k`. After a `canary.blocked-<k>.md`, an authorized `canary.retry-<k>.md` with a resolving msgid is required before attempt `k+1`. A prose exception in a record never satisfies the validator.
- Failure loop: canary attempt `k` fails → `canary.blocked-<k>.md` (written after `--run` exits 0) → `D<k>` records citing it → halt; operator authorizes `canary.retry-<k>.md`; the orchestrator appends fix wave `N+1` scoped to the cited defect locations, re-runs qualification, and the wave runs the full ladder; terminal verify re-runs as `verify-<k+1>.gate.md` for the identical artifact; then canary attempt `k+1`. After the authorized cap is exhausted no further wave is appended automatically; the run is NOT DONE and the operator must waive, re-scope, or abandon.
- **Release gate.** Tag/publish/deploy is refused unless a passed canary's `artifact_sha256` and `revision` equal the release artifact's (`state/release.md`). The only override is a recorded `CANARY-CHANGE <utc> release=waived msgid=<id>`; the report shows `release: waived` and the reason. After any commit that changes a shipped artifact the prior canary is stale: return to this phase.
- Report statuses: `STATUS: DONE` (only with a passed canary for the latest attempt bound to the release artifact, or a committed opt-out record); `STATUS: DONE (canary: skipped — operator opt-out: <reason>)`; `STATUS: NOT DONE (canary: awaiting operator)`; `STATUS: NOT DONE (canary: blocked, attempt <k>/<authorized>)`. **Never tag or publish before a canary pass or recorded opt-out.**

## Cross-wave messaging

- `inbox/orchestrator/` is global for the whole run; every lane inbox for every known wave is pre-created at scaffold or by the appending task.
- A lane may address a lane in its own or a later wave. It may not resurrect a lane in a gate-passed wave.
- An orchestrator item is resolved ONLY by a delegated `coder` writing `inbox/<original-sender>/<msgid>.reply.md` with a valid disposition and performing its effect. `plan_save` alone does not resolve it. Draining is idempotent.
- Before each gate, sweep the inboxes of all gate-passed waves. Any unreplied item is converted into `inbox/orchestrator/<msgid>.escalation.md` with `from:` preserved (the original stays immutable), replied `escalated`, and recorded in the gate. Escalated items are surfaced in the report.

## Coordination lease

- At most one orchestrator drives a run. `RUN.lock` is acquired with `O_CREAT|O_EXCL`, containing session id, UTC acquisition time, and nonce.
- A fresh lock with a live session refuses a second orchestrator. A lock older than 12 hours may be taken over by appending `TAKEOVER <utc> <session>`; the lease is append-only and never encodes progress.

## Dispositions

- `done` — implemented; list files + evidence.
- `rejected` — outside my globs; name the correct owner.
- `answered` — informational.
- `deferred` — legitimate; MUST be paired with an escalation or an appended wave.
- `escalated` — refer to the orchestrator.

## Termination

- No lane may wait on another.
- Max 2 message rounds per lane pair; the third becomes an escalation.
- A lane may declare DONE with OPEN items only if those items have been escalated with a reason.
- When the repository declares a `build-policy` block, the run is complete only after the terminal verification stage has run the `[verify]` commands and reported per-command results. Without that verdict the run is NOT done.
- A canary-qualifying run is complete only with a passed artifact-bound canary gate for the latest attempt or a committed msgid-backed opt-out record. An unanswered canary leaves the run NOT DONE indefinitely; it never silently becomes an opt-out. A run is also NOT DONE while any manifest wave is ungated, the terminal verify is stale (predates the last gate/fix), or a fix/waiver postdates the terminal verify.

## Report

- `REPORT.md` is a **derived** artifact: written atomically from records at each gate/report, with the sentinel. Historical sections are regenerated or appended as a generated changelog, never hand-edited; a closure writes a `STATUS-CHANGE` line. After the `STATUS:` line its first screen carries, in order, `env-fidelity: required|not-required — <basis>`, `canary: passed (attempt <k>, executor <operator|agent>)|skipped (opt-out: <reason>)|not-required|awaiting operator|blocked <k>/<authorized>`, and the ledger headline `defects: <n> records (<u> unique) — <counts by root_class> — open: <o> (>=MAJOR <m>) — duplicates: <d> — recurrences: <r> — carried: <c> — waived: <w>`. The first-screen `STATUS:` line for a DONE run is `STATUS: DONE artifact <sha> on <revision>`; the artifact/revision must equal the latest canary and terminal verify.
- Sections: `## Waves` (a row for **every** wave `1..N`), `## Defects` (derived ledger: id, discovered_by, location, severity, root_class, ef_item, why_missed, `duplicate_of`|`supersedes` column, fix|waiver|open), `## Quarantine events` (every `<name>.invalid-<utc>` under waves/defects/canary with its reason; the count equals `metrics.json` `quarantine_events`), `## Uncovered env-fidelity classes`, `## Rework` (attempts per lane, retry reasons, `recurrences = len(supersedes)`, the exact lane denominator used for yield, retry spend share, and a retrospective note when first-pass wave yield is 0 or evidence-defect share > 0.50), and `## Run health` (the `state/metrics.json` keys against their targets, with values derived not handwritten). The ledger is generated, never hand-edited: **unique** counts chain roots (records with neither link), **duplicates** counts `duplicate_of`, **recurrences** counts `supersedes` (fixes that did not hold), **carried** counts gate-carried MEDIUM/LOW/MINOR, and **waived** counts waivers.

## Prohibitions

Never commit, push, tag, or deploy. Never edit outside your globs. Never wait or poll. Never rewrite an existing reply file. Never treat `rejected` as a failure. Never spawn subagents. Never write a mutable progress pointer. Never edit `CONTRACT.md` in place. Never let a producer review its own wave. Never show a reviewer the producer's reasoning. Never skip or silently opt out of a canary. Never tag or publish before a canary pass or recorded opt-out. Never downgrade env-fidelity qualification. Never append to a write-once defect or canary record. Never edit a lane packet. Never let a live lane continue past an unapplied `CONTRACT-CHANGE`. Never re-task a lane outside a retry record's `lanes:`. Never hand-edit `state/metrics.json`; derive it. Never accept a text pin as proof of a production seam. Never accept a fix without a red run. Never spend a canary attempt on a failed preflight. Never hide a canary attempt under a non-canonical filename. Never write a record while `validate.py --run` is red. Never tag/publish a non-canaried artifact. Never leave a host running without a parsed teardown and, if left running, an operator msgid and deadline.
