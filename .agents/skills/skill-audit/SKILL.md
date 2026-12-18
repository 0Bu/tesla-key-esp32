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

Read each in-scope canonical `SKILL.md` and `.agents/agents/*.md` **in full**, along with its driven scripts/validators and [document owners](../../../docs/README.md) (not historical verdicts). Verify prerequisites, authorization boundaries, required validations, failure/stop conditions, commands, outputs, and evidence contracts against these ground-truth validators:

| Scope | Ground-truth owners & validators to cross-check |
|---|---|
| Canonical config, pins (`v6.4.0`), frontmatter, hooks | `tools/agent-config/check.py`, `.agents/hooks.json`, `tools/agent-hooks/agent_hook.py`, `.github/workflows/{build,pr-policy,bench-acceptance}.yml` |
| Delivery, USB preflight, bootloader & bench acceptance | `scripts/{ship-deliver,flash-esp32,usb-recovery,ota-release-verify}.sh`, `test/test_deploy_target.py`, `test/test_bootloader_preflight.py`, `test/test_ship_ota_probation.py` |
| PR gates, CI healing & relevance classifiers | `tools/agent-hooks/{pr-gate-lib.sh,require-pr-gates.sh,merge_payload.py}`, `scripts/{ci-heal,stamp-pr-gates,release-relevance}.sh`, `scripts/test-pr-gates.sh`, `.github/PULL_REQUEST_TEMPLATE.md` |
| Host tests, pure logic & BLE conformance | `scripts/{run-mock-tests,run-fast-tests,run-sanitizer-tests}.sh`, `test/logic_test_ownership.json`, `scripts/check-vehicle-command-sync.py`, `docs/adr/0005-tesla-ble-seam.md` |
| Reviewers (`.agents/agents/*.md`) | `commandExecutionPolicy: "off"`, `inheritMcp: false`, `tools: [read_file]`, and exact contract parity with owning docs/scripts |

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
ambiguous context, or prior HEAD/config/PR mutations (`scripts/test-pr-gates.sh` pins these limits; see [standalone read checks](../../../docs/DEVELOPMENT.md#standalone-read-checks) for allowed read-only forms and wrapper rejections).

Push supports only current HEAD→current branch on sole matching origin fetch/push URL, one refspec.
Alternate refs/remotes, tag/all/mirror pushes, followTags, custom multiple pushes and ambiguous syntax
fail closed. A checkbox for local HEAD cannot authorize other bytes. Separately authorized standalone
origin deletion of an existing unambiguous non-protected feature branch is permitted without gate
records. main/master/gh-pages, tags and other namespaces remain prohibited.

## Report

State SHA/scope, discovered skill/reviewer counts and coverage for every in-scope entry and explicit unaffected exclusions (every entry in full scope). Findings name
skill/agent path/line, contradictory ground-truth path/line, impact and exact proposed edit.
Conclude readiness record or withheld reason. No self-invocation, correction or publication in audit.
