---
name: skill-audit
description: Read-only drift audit of every canonical skill under .agents/skills and read-only reviewer under .agents/agents/ against tesla-key-esp32. Report contradictions and gate readiness only; never correct files, edit or stamp a PR body, commit, push, merge, release, flash, OTA, or contact a live device/vehicle unless the user separately authorizes implementation.
---

# Skill audit

Invoke `$skill-audit`. Read [AGENTS.md](../../../AGENTS.md). This is one read-only pass through affected
canonical skills and reviewers (all in full scope): discover → verify → report → stop. No fixes, stamps,
commits, publication or live device/vehicle contact. Independent later audit verifies an authorized
implementation. This workflow establishes only its own gate; whole-project review may cover both.

## Scope

For a bounded change against an accepted baseline, discover the canonical inventory and inspect
all skills/reviewers whose facts, commands, prerequisites or permissions the diff can affect.
Follow driven scripts and owning documents through their consumers. Report inherited/unaffected
areas explicitly; do not mark them newly verified. Use the complete inventory for explicit full
audits, cross-cutting migrations, target/dependency or trust-boundary changes, and unknown baselines.
A current-head record certifies the complete declared scope. It never replaces independent review,
CI, hardware evidence or publication authorization.

## Audit

0. **Step 0 — pin the baseline and review purpose.** Use a permitted fresh `git fetch origin` (or
   verified fetch result). Require HEAD to equal `origin/main` (main audit) or exact remote PR head
   (published PR review); for pre-push/PR-create, pin the clean local candidate SHA and branch,
   verify against fresh main/merge-base, and ensure an existing PR's published head is an ancestor
   without history rewrites. State whether the SHA is a local candidate or remote PR head; after
   push, re-read GitHub to confirm the remote head matches before using records.
   **Fail-fast on divergence or local drift**; report sync limits rather than certifying stale text.
   **State reviewed SHA in report** with baseline evidence.
1. Discover every canonical `.agents/skills/*/SKILL.md` and reviewer; do not hardcode the inventory.
   Check Antigravity reviewer definitions under `.agents/agents/` and hook configuration with
   `tools/agent-config/selftest.sh`, effective hook trust and runtime overrides. Global host/cluster skills are outside this project audit.
2. Extract claims about paths, numbers, targets, pins, hooks, commands, permissions and evidence.
   Verify against source/config/scripts and owning docs with `rg` and safe host checks. The library
   pin is v6.4.0 here; always compare to `main/idf_component.yml`, not this remembered value.
3. Name a contradicting fact for every `SKILL-DRIFT` finding. Prose preference alone is not drift;
   whole-document quality is assessed by `$project-review`. Audit its mandatory material
   `DOC-QUALITY` blocker too.
4. Give every affected skill/reviewer a coverage verdict and proposed correction; list unaffected exclusions. Full scope covers every discovered entry. Apply no corrections.
   Only a contradiction-free complete audit may provide the exact record for separate PR editing.

## Per-target checklist

Read each in-scope canonical SKILL.md **in full**, its reviewer prompts and driven scripts/validators
and owning documents. Audit **all** prerequisites, authorization, required validations, failure/stop
conditions, commands, outputs and evidence contracts. The bullets below focus coverage; they do not
replace or relax any workflow requirement.

This is the single per-sibling checklist. `$project-review` uses it by reference. Read current
workflow scripts and [deep document owners](../../../docs/README.md), not historical skill verdicts.

- **`$project-review`**: declared focused/full coverage, current invariants/consumer map, documentation-quality
  criteria and clean blocker, evidence bounds and exact records; check its self-coverage too.
- **`$flash-esp32`**: pinned compile-only path, explicit development key versus signed preview,
  exact PR/head artifact and metadata version, signature/pin, chip/port/size and app→otadata ordering.
- **`$ship`**: canonical exact-head merge, exact main run/channel/artifact, metadata/signature identity;
  separate USB/OTA scopes. OTA requires candidate equality and ≥100 s monotonic+wall-clock delta
  from first post-OTA baseline, no hidden reboot and boot-local mark-valid success. USB has only
  bounded boot retries. Manual stable release is separate from main Dev publication.
- **`$deploy`**: the user's explicit invocation authorizes its commit/push/PR/merge, protected Dev
  publication and the intended USB bench through `$deploy-bench`. Check the current-head gates,
  canonical squash, exact-main run/artifact, automatic passive USB `tesla-key-esp32` bench detection
  (skipping without asking on absent, ambiguous, excluded, or foreign-firmware boards; never
  overwriting foreign firmware; hard-stopping after confirmation or when a bench test was
  explicitly requested), and bench handoff with the existing approval. Honor a narrower user scope.
  Production delivery, OTA, live evcc, vehicle and cluster work stay separate.
- **`$deploy-bench`**: physical USB identity across Tesla/Daikin firmware, no probing unrelated or
  ambiguous boards, direct user invocation or authorized `$deploy` handoff carries its standard USB
  preflight and passive acceptance scope through delegated skills. Verify automatic `$deploy` mode
  (passive single-board/inventory filter, validated partition table and NVS-excluding reads of
  `otadata` and the boot candidate's `esp_app_desc_t`, matching `tesla-key-esp32` project names
  in that descriptor and the fresh boot log from the same port, no overwrite of foreign firmware, skip without asking when ineligible,
  `$deploy` local bench-isolation assumption unless production/VIN evidence applies) vs. direct
  interactive mode (explicit boot-isolation proof and Daikin cross-flash support), retained-layout
  checks, app-only recovery inputs and the pairing-timestamp guard on the status read, explicit
  port/chip and compatible retained layout, delegated signed `$flash-esp32` or published-image
  `$usb-recovery` steps, exact-source targeted positive/negative tests and same-board health
  evidence; separate vehicle/cluster scope.
- **`$ci-heal`**: the user's own invocation authorizes only attested stamping and fix pushes (the
  AGENTS.md exception); script never authors commits/reviews; explicit gate attestations, green current-head
  CI (`build` successful or skipped on an ordinary PR; a lone failing
  `current-head-records` counts as records pending), local HEAD equality, mergeability/relevance
  and unchanged-head check before merge-readiness stamping, then a passing new
  `current-head-records` run (or, when the stamp leaves the PR body unchanged and so starts no run,
  a passing latest run) and required checks green before readiness or merge; Phase 3 pre-push records attest the
  locally checked and independently reviewed fix commit; iteration cap, actual red/green selftests and separate
  merge authority.
- **`$vehicle-command-audit`**: upstream/local/pinned-library feasibility, lexical full patch chain,
  resolved upstream paths, role restrictions, replay/authentication/request binding and clock domains.
- **`$add-logic-test`**: firmware delegation or shipped-code parity with negative control, real owner
  function definition/invocation, repeated-cycle boundary tests, candidate/CI wiring and static asserts.
- **`$mock-test`**: current fast/mock/sanitizer entry points, strict mode and host-only evidence.
- **`$pr-hygiene`**: independent privacy/English gate on title/body/all commits/touched docs/comments;
  create/push/merge requirement, redacted findings and current-head invalidation.
- **`$feature-docs`**: verify `gate_feature_docs_relevant` against `main/`, `test/`,
  `sdkconfig.defaults*`, `partitions.csv`, `AGENTS.md`, `.agents/`,
  `.github/PULL_REQUEST_TEMPLATE.md`, `tools/agent-hooks/`, `tools/agent-config/`, `scripts/with-host-python.sh`,
  shipped Pages (`docs/index.html`, `installer-bootstrap.mjs`, `serial-port-release.mjs`,
  `web-installer.mjs`, `docs/vendor/`),
  `.github/workflows/{build,signed-pr-preview,pr-preview-cleanup,pr-policy,bench-acceptance}.yml`
  and `scripts/release-relevance.sh`. A missing, truncated or incomplete `pr-gate-lib.sh` must block
  `require-pr-gates.sh` before any verification or review record is read; `scripts/test-pr-gates.sh` pins
  those negative cases.
- **`$skill-audit`**: discovered inventory, current fact pointers, exact head and report-only gate;
  report self-drift without correcting it.
- **`$device-diag`**: collected evidence first; separate live-target permission; cache-only GETs with
  no verbosity/clear changes; state-changing checks use separately authorized POST aliases. Current status keys/units/presence, internal spot/log/trend heap sources,
  classified BLE failures, reset/crash/pairing causes and read-only handoff.
- **`$ota-release-verify`**: immutable stable tag dereference, complete 16-part local snapshot,
  length/hash/merged ranges and target/version identity, signature/artifact limits, end-snapshot race
  recheck and separately approved live reads; no publication/ref mutation.
- **`$usb-recovery`**: exact signed Release/main sources (not Pages), same-run provenance, expiry/
  ambiguity stops, production signature pin, explicit chip/port/regions, retained bootloader-IDF
  compatibility, NVS preservation, app-first activation-last and independent live HTTP approval.

Reviewers are also read-only: `agent_config_reviewer` checks policy/config/hook authority;
`doc_drift_checker` checks concrete changed contracts and doc quality; `heap_safety_reviewer` checks
allocation/unwind/locks; `multi_target_build_reviewer` checks all-target graph, offsets/suffixes,
effective builds, independent signing/publication DAG and byte identity. Verify each prompt's facts
against its sources, scope and no-mutation sandbox.

## The PR gate

After clean complete coverage, provide without inserting:

```text
- [x] `$skill-audit` clean — PR create/push gate @ <full-40-hex-sha>
```

`tools/agent-hooks/require-pr-gates.sh` and `pr-gate-lib.sh` require unique top-level current-head
records in the PR body (no file marker; fenced/quoted/HTML/dynamic/ambiguous/foreign/stale forms,
unreadable GitHub state, and new commits fail closed; hygiene stays independent). Supply the
record in the initial body or edit an existing PR before push.

Guarded create/push/merge must be the sole shell segment; the hook classifies text and configured
aliases lexically (not shell expansion) and fails closed on cwd/repo changes, foreign remotes,
ambiguous context, or prior HEAD/config/PR mutations. `scripts/test-pr-gates.sh` pins these limits.

| Form | Local gate behavior |
|---|---|
| Literal `git push`, `gh pr create` and `gh pr merge` | Recognized through executable paths, `VAR=value`, and the wrappers `env`, `command`, `builtin`, `sudo`, `nohup`, `nice`, `time`, `timeout`, `exec`, `xargs`, `eval`, and `bash`/`sh`/`zsh`/`dash` `-c`. Any wrapped, chained, or global-option form is marked unsafe context (`__GATE_UNSAFE_SHELL_CONTEXT__`) and refused for `push`/`create`/non-canonical `merge`. |
| Read-only inspection commands | Only static `rg` (without `--pre`/`--hostname-bin`), `grep`/`egrep`/`fgrep`/`cat`/`head`/`tail`/`wc`/`less`/`more`, and read-only `git` (`diff`/`show`/`log`/`status`/`blame`/`grep`/`rev-parse`/`ls-files`, without `-c`/`--config-env`) bypass mutation scanning (`awk` and `sed` are not exempted). |
| Non-canonical `gh` merge / API / MCP | Literal non-canonical `gh pr merge`, `gh api` REST/GraphQL merge mutations, and GitHub MCP publish/merge tools are refused across wrappers and quoting. Read-only `gh` queries (`pr view`, `run view`, `api --method GET`) remain permitted. |
| Shell expansion or indirect argv | Dynamic shell syntax outside single quotes (`$VAR`, `$(...)`, backticks) fails closed when matching `git push`, `gh pr create`/`new`, or merge patterns. Indirect forms like `git {push,origin}`, `gh {pr,create}`, `$X merge 1` and `eval "$(cat x)"` stay unclassified and should not be assumed safe. |

Push supports only current HEAD→current branch on sole matching origin fetch/push URL, one refspec.
Alternate refs/remotes, tag/all/mirror pushes, followTags, custom multiple pushes and ambiguous syntax
fail closed. A checkbox for local HEAD cannot authorize other bytes. Separately authorized standalone
origin deletion of an existing unambiguous non-protected feature branch is permitted without gate
records. main/master/gh-pages, tags and other namespaces remain prohibited.

## Report

State SHA/scope, discovered skill/reviewer counts and coverage for every in-scope entry and explicit unaffected exclusions (every entry in full scope). Findings name
skill/agent path/line, contradictory ground-truth path/line, impact and exact proposed edit.
Conclude readiness record or withheld reason. No self-invocation, correction or publication in audit.
