---
name: ci-heal
description: Monitors GitHub Actions CI after push, runs host preflights, pushes an operator-authored fix commit with attested pre-push records, and reports merge readiness only from green CI on the exact head plus explicitly attested gate records. Protocol, sanitizer and compiler reproduction are separate operator steps. Never authors commits, never runs the reviews it records, and never merges without separate authorization.
---

Invoke `$ci-heal`. Read [AGENTS.md](../../../AGENTS.md) first. Its one standing exception is the
authorization stated in the boundary below; this workflow grants nothing beyond it. Canonical
skills live under `.agents/skills/`; hooks enforce local policy.

# ci-heal — Post-Push CI Monitoring, Failure Reproduction & Merge-Readiness Gate

This skill orchestrates the post-push CI lifecycle for `tesla-key-esp32`. It monitors GitHub
Actions for an open pull request, extracts failed logs, runs host preflights, pushes a fix
commit that the operator already made, and
verifies that the PR reaches a mergeable state with current gate records.

> **Authorization and Safety Boundary.** The user's own invocation of this skill (not an agent's or
> another workflow's decision to run it) is the user's explicit authorization, recorded as a
> standing exception in [AGENTS.md](../../../AGENTS.md), for running the repository
> verification scripts, editing the PR body's gate records **from explicit attestations**, and
> pushing an already-committed fix to the active PR branch up to the iteration limit. It does
> **not** authorize authoring commits, running or simulating a review, modifying `partitions.csv`,
> Secure-Boot keys, NVS layouts, or PSA crypto seams. Any P1/P2 security, signing, NVS, pairing,
> partition, or vehicle-safety finding is a stop condition. Executing the canonical squash merge
> requires the user's separate explicit authorization for this exact PR; pass `--auto-merge` only
> after that authorization. The flag executes the merge; it does not grant it.

## What the script guarantees (and what it refuses)

`scripts/ci-heal.sh --self-test` in `scripts/test-pr-gates.sh` pins every refusal below.

- **It never commits.** A fix must already be committed by the operator (English message, no
  private identifiers). An uncommitted working tree stops the run. ci-heal only pushes when local
  `HEAD` descends from the PR head, and never rewrites history.
- **It never invents a review.** A gate record is written only from `--attest <gate>=<evidence>`,
where the evidence names the local check or independent review completed for the exact head
  being stamped (for example a report path and its finding count). A syntax or configuration
  check such as `python3 tools/agent-config/check.py` is **not** a `$skill-audit`, and a green CI
  run is **not** a `$project-review`. Without an attestation the run ends with exit code 3 and the
  exact `--attest` flags that are missing.
- Use this diagnostic workflow for a failed PR. For an ordinary verified contribution use
  [`$deploy`](../deploy/SKILL.md#record-local-results-and-push).
- **Readiness is about one commit.** Merge-readiness stamping, `READY FOR MERGE`, and `--auto-merge`
  apply to one exact head:
  - *Exact head*: local `HEAD` equals the PR head, the working tree is clean, the PR reports
    `MERGEABLE`, and the head stays unchanged right before the body edit. Any mismatch stops
    before stamping; a failed stamp, push, or merge stops the run.
  - *Green CI & records pending*: `build` passed or skipped (ordinary PRs skip `build`) and the
    required checks passed (CodeQL and preview cleanup are reported separately). A lone failing
    `pr-policy / current-head-records` counts as "records pending", not red CI.
  - *Post-stamp recheck & review-fix push*: after stamping, a new `current-head-records` run (or
    latest existing run if the body was already current) must pass on the unchanged head. If local
    `HEAD` holds a committed fix descending from the PR head, Phase 3 pushes it with attested
    pre-push records and exits 3; re-run against the confirmed remote head.
- **Relevance matches the merge hook.** The gates a PR needs come from the same GitHub-side
  changed-file list and the same shared predicates (`gate_feature_docs_relevant`,
  `gate_vehicle_command_relevant`, `gate_is_renovate_maintenance_pr`) as
  `tools/agent-hooks/require-pr-gates.sh`. Strict Renovate maintenance and diff-verified
  digest-only `tools/browser/Dockerfile` updates need no manual records at merge/check, including
  local checks: readiness requires the existing policy check to pass, without stamping or waiting
  for a body-triggered rerun. Human pushes still require attested `$skill-audit` and
  `$pr-hygiene` records. If that list cannot be read, no merge-readiness record is stamped.
- **It fails closed on its own inputs.** A missing or incomplete `tools/agent-hooks/pr-gate-lib.sh`,
  an unknown gate name, a non-numeric PR number or a non-40-hex head is a hard stop. The merge
  runs as a direct `gh` invocation with validated arguments, never through `eval`.

Exit codes: `0` ready or diagnosed, `1` blocked or failed, `2` usage/configuration, `3` gate
records withheld.

---

## 6-Phase Workflow

```mermaid
flowchart TD
    P1[Phase 1: PR Discovery & CI Monitoring] --> P2{CI Status}
    P2 -->|Failure| P3[Phase 2: Log Triage & Local Repro]
    P3 --> P4[Phase 3: Pre-push records & push for operator-committed fix]
    P4 --> P1
    P2 -->|Checks ready or awaiting records| P5[Phase 4: Confirm local reviews for the exact head]
    P5 --> P6{Findings?}
    P6 -->|P1/P2 Safety/Crypto| StopFail[Stop: Escalate P1/P2 Finding]
    P6 -->|Minor / Doc / Lint| P4
    P6 -->|Clean / 0 Findings| P7[Phase 5: Attested stamping & merge readiness]
    P7 --> Ready[Output Canonical Merge Command & Await Approval]
    Ready --> P8[Phase 6: Evaluation, Scorecard & Cache]
```

---

## Phase 1: PR Discovery & CI Monitoring

1. **Detect PR Context**:
   ```bash
   gh pr view --repo github.com/0Bu/tesla-key-esp32 "$(git branch --show-current)" --json number,headRefName,headRefOid
   ```
   The current branch (`git rev-parse --abbrev-ref HEAD`) must be the PR's `headRefName`; the
   script refuses otherwise.
2. **Watch CI Workflow Status**:
   ```bash
   gh pr checks <numeric-pr> --repo github.com/0Bu/tesla-key-esp32 --required --watch
   ```

---

## Phase 2: Failure Analysis & Local Reproduction

If any CI check fails, `ci-heal.sh` prints the failed job logs. It runs all five host preflights
below, first repeating the one matching the current failure category when supported:

- **Agent configuration / rules**: `./tools/agent-config/selftest.sh`
- **Repository linter / syntax**: `./scripts/repo-lint.sh`
- **Host logic / mock tests**: `./scripts/run-mock-tests.sh`
- **Build contracts / pins / partition**: `./scripts/test-build-contracts.sh`
- **PR gate matcher**: `./scripts/test-pr-gates.sh`

The operator must separately reproduce failures outside these automatic host preflights:

- **Tesla BLE integration harness**: `./scripts/test-tesla-ble-harness.sh`
- **Linux sanitizers**: `./scripts/run-sanitizer-tests.sh`
- **Pinned ESP-IDF compilation**: use `./scripts/idf-docker.sh` and the affected target's
  build entry point from [Development](../../../docs/DEVELOPMENT.md).

A failure that cannot be identified from the check rollup (pending, cancelled, API error) is not
treated as fixable; the script stops and points at `gh pr checks`.

---

## Phase 3: Fix, Pre-Push Records & Push

1. **Commit a scoped fix under its own authorization.** The `$ci-heal` invocation covers only the
   attested record edits and the push; editing and committing the fix need the user's separate
   implementation and commit authorization. Keep the fix minimal and within
   [`docs/ARCHITECTURE.md`](../../../docs/ARCHITECTURE.md) and [`AGENTS.md`](../../../AGENTS.md).
   Do not use `git add -A`; stage only the files the fix touches.
2. **Verify the new commit locally.** Refresh `origin/main` and follow the complete local
   check and review steps in [$deploy](../deploy/SKILL.md#prepare-and-verify-the-candidate).
   Obtain all applicable attestations for that clean commit before calling ci-heal.
3. **Re-run ci-heal with the attestations:**
   ```bash
   scripts/ci-heal.sh --pr <numeric-pr> \
     --attest local-checks="<full local run and result>" \
     --attest skill-audit="<report reference, 0 findings>" \
     --attest project-review="<report reference, clean>" \
     --attest pr-hygiene="<report reference, clean>"
   ```
   Include the conditional records when required. ci-heal stamps the completed checks and reviews
   for the local `HEAD`, pushes the branch, waits until GitHub reports
   that commit as the PR head, and resumes monitoring; after a review fix it stops there instead. A
   later commit stales every record and needs fresh attestations.
4. **Iteration Guard.** Iterations beyond the limit (default 3, maximum 5) stop the run. A run
   pushes at most one fix: after it the local `HEAD` is the PR head, so a red re-check stops with
   "nothing to push" until you commit the next fix and re-run.

---

## Phase 4: Independent Reviews for the Exact Head

Complete required reviews before pushing via `$deploy`, or collect their attestations for an
already-pushed commit:
`$skill-audit` (`selftest.sh` supports, never replaces), `$pr-hygiene` (English/no PII across
commits, PR text, touched docs), `$project-review` (coherence/contracts), conditional
`$feature-docs` (`gate_feature_docs_relevant`), and conditional `$vehicle-command-audit`
(`gate_vehicle_command_relevant`; `./scripts/test-tesla-ble-harness.sh` supports).
Consult `agent_config_reviewer`, `doc_drift_checker`, `heap_safety_reviewer`, and
`multi_target_build_reviewer` as needed. Any P1/P2 security, safety, crypto, signing, NVS, pairing,
or partition finding stops the run and must be escalated to the user.

---

## Phase 5: Attested Stamping & Merge Readiness

```bash
scripts/ci-heal.sh --pr <numeric-pr> \
  --attest local-checks="<evidence>" \
  --attest skill-audit="<evidence>" --attest project-review="<evidence>" \
  --attest pr-hygiene="<evidence>"    # plus feature-docs / vehicle-command-audit when relevant
```

With the other required check green, `MERGEABLE`, local `HEAD` equal to the PR head and every needed gate
attested, ci-heal stamps the records, waits until a new `current-head-records` run passes (or,
when the body did not change, checks that the latest run passed) and the required checks are green on the
same head, and only then prints the exact, single canonical squash merge command:

```bash
gh --repo github.com/0Bu/tesla-key-esp32 pr merge <PR> --match-head-commit <FULL_40_HEX_HEAD_SHA> --squash
```

Ask the user for explicit confirmation before executing the merge, or pass `--auto-merge` only when
the user has authorized the merge for this exact PR. `--dry-run` diagnoses without stamping,
pushing or merging and is incompatible with `--auto-merge`.

---

## Phase 6: Evaluation, Scorecard & Run Statistics

Paths that reach `evaluate_and_optimize()` report the following; some early refusals return
before evaluation:

1. **Report Run Metrics**: iterations vs limit, duration, and failure category (`repo-lint`,
   `agent-config`, `mock-tests`, `pr-gates`, `build-contracts`, `sanitizers`, `compiler`,
   `general-ci-failure`, or `unidentified`). Fix-footprint counters are unmeasured placeholders.
2. **Present Scorecard** summarizing the outcome and root cause.
3. **Persist Statistics (`.tmp/ci-heal-cache.json`)**: untracked local reporting cache; cache data
   does not select or prioritize checks (preflight priority comes from the current failure category).
