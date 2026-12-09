---
name: deploy
description: Verify and independently review a committed tesla-key-esp32 change locally before pushing, record the results in the PR, and squash merge the verified head. Follow the Dev build, passively detect an unambiguous USB tesla-key-esp32 bench for acceptance via deploy-bench, and skip bench acceptance without asking when none is unambiguously attached.
---

Invoke `$deploy`. Read [AGENTS.md](../../../AGENTS.md) first. The user's explicit invocation
authorizes the workflow below; automatic selection by an agent does not. Canonical skills live
under `.agents/skills/`.

# deploy — commit, push, PR and merge

Take the scoped change through verification, commit, push, PR creation and canonical squash merge.
Follow the resulting main build. Use [$deploy-bench](../deploy-bench/SKILL.md) for USB flash and
acceptance on the intended test board. Production delivery belongs to [$ship](../ship/SKILL.md).

## Authorization and baseline

The user's own `$deploy` invocation provides explicit user authorization for the current task's
local checks, commit, push, PR creation/updates, earned gate records, independent reviews,
canonical squash merge of the verified head, protected Dev signing/publication, and the
delegated `$deploy-bench` USB scope (passive USB bench discovery, bounded NVS-excluding flash-header
inspection for `tesla-key-esp32` on one unambiguous candidate, preflight, signed app-only flash,
final `otadata` activation, and passive acceptance). For an auto-detected lone USB
`tesla-key-esp32` board, `$deploy` also covers the local bench-isolation assumption unless private
inventory, session context, or observed boot/runtime logs indicate a production or VIN-configured
board in BLE range. Honor any narrower scope; ask only for missing target info or extra scope.
Stable Releases, production delivery, OTA, NVS/identity changes, cluster and vehicle actions require
separate authorization.

Inspect status, branch, `origin/main`, merge-base and intervening changes. Preserve user changes and
other tasks' worktrees. Stage only this change; do not reset, stash or rewrite history. If the user
explicitly requires a bench test before merge (or explicitly requires post-merge bench acceptance),
keep it mandatory: hand the exact candidate and the existing authorization to `$deploy-bench`,
stopping to ask if board identity or isolation is missing, and resume only after its required
acceptance. A new push invalidates that candidate's evidence.

## Prepare and verify the candidate

Finish the scoped implementation and relevant checks. Synchronize
[$feature-docs](../feature-docs/SKILL.md) when relevant, then stage only the intended files and
commit with a concise English message. Ensure the clean committed candidate includes the current
`main` before verification so the local checks cover the integration result.

Run `scripts/check-local.sh --candidate`, adding `--firmware` for firmware, installer runtime,
or build/signing changes requiring the four-target container build, size/stack, reproducibility,
and disposable-signing checks. An unavailable required check stops the push. Record the command,
result, candidate SHA, base SHA, and target evidence alongside the `$local-checks` checkbox.

Complete independent [$skill-audit](../skill-audit/SKILL.md) and
[$project-review](../project-review/SKILL.md) reviews and the conditional
[$vehicle-command-audit](../vehicle-command-audit/SKILL.md) on that candidate. Confirm any required
feature catalog sync against the same commit. Run [$pr-hygiene](../pr-hygiene/SKILL.md) against the
candidate and the intended PR title/body, including the test and review evidence. Keep the wording
reviewed when adding its final hygiene record. Resolve findings and repeat verification for a new
candidate before pushing.

## Record local results and push

Prepare the English PR title/body from the [PR template](../../../.github/PULL_REQUEST_TEMPLATE.md).
Set each earned checkbox to the same full candidate SHA. For an existing PR, preserve unrelated
edits and publish the earned records for the proposed candidate before pushing. Check the proposed
body locally with `tools/agent-hooks/require-pr-gates.sh --check --body-file <path> --head-sha
<full-40-hex-sha> --changed-files-file <path>` using the complete rename-expanded diff.

Push the literal intended branch. Open a PR with that title and body if one is needed. Use
`gh pr create --body-file <path>` or `gh pr edit <numeric-pr> --body-file <path>` for multiline
bodies. Confirm the remote head and PR text match the locally verified candidate and wording.
Wait for GitHub's required checks (`current-head-records` validates ordinary PRs while `build` is
skipped; an explicit `signed-preview` request runs PR artifact production and signing checks).

## Merge the exact reviewed head

Re-read the numeric PR, full head, base, mergeability, required checks and any required bench
evidence. If the checked source or base changed, verify the new integration candidate locally
before another push. If the PR title or body changed, recheck hygiene locally. Verify the
current records with `tools/agent-hooks/require-pr-gates.sh --pr <numeric-pr> --check`.
Bind the user's workflow authorization to that concrete PR/head after the required verification;
do not ask for another merge approval when the user already instructed `$deploy` for this task.
Execute only the canonical command with literal values:

```text
gh --repo github.com/0Bu/tesla-key-esp32 pr merge <numeric-pr> --match-head-commit <full-40-hex-head-sha> --squash
```

No admin, auto, queue, alternate API, merge-commit or rebase variant. A changed head requires fresh
verification before integration.

## Observe main and complete bench acceptance

Capture the resulting merge commit. When convenient and clean, refresh `origin/main` and
fast-forward local `main` (without overwriting dirty or unrelated work, and keeping branch
deletion subject to its own authorization). Follow exactly its main `build` PUSH run with
`gh run watch <run-id> --exit-status`, using the run selection in [$ship](../ship/SKILL.md).
A red run stops completion and needs diagnosis.

For a firmware deployment (unless the user requested repository-only scope or an accepted pre-merge
bench run already satisfies the requested test):

- If the user **explicitly required** a bench test, pass the exact signed artifact from that main
  run to `$deploy-bench` in direct interactive mode; if the bench is unresolved, finish the
  authorized repository phases and ask for the missing board or isolation details.
- Otherwise (automatic post-merge bench step), run [$deploy-bench](../deploy-bench/SKILL.md)
  automatic USB eligibility detection first without prompting:
  1. Perform a passive OS USB-serial scan without opening or resetting any port, applying private
     inventory or established session identity and excluding any production/paired/non-bench board.
     If **0** physical candidates remain or **>1** ambiguous candidates remain (not uniquely
     narrowed to one bench), **do not probe or reset any board** — skip bench acceptance without
     asking and record `skipped` with the reason.
  2. If **exactly 1** physical candidate remains, run one bounded read-only, NVS-excluding `esptool`
     inspection on that explicit `PORT`. Validate the partition table first and derive the OTA-data
     and selected app ranges from its entries, as specified by `$deploy-bench`. Inspect the selected
     app descriptor for magic `0xabcd5432` and `project_name == "tesla-key-esp32"`. Read only the validated ranges,
     never `nvs@0x9000/0x6000` or any declared NVS partition. After the inspection’s normal hard reset,
     confirm the running project from the same port’s fresh boot log before automatic bench acceptance.
     Skip acceptance if runtime identity is unavailable. If the active firmware is
     foreign (for example `daikin-altherma-esp32`) or unreadable, or the device is non-ESP32 or
     `esptool` is unavailable, **never overwrite foreign firmware**: leave the board cleanly booted
     (`--after hard-reset`), release serial handles, and skip bench acceptance without asking.
  3. Once an unambiguous `tesla-key-esp32` USB bench is confirmed (and not excluded as
     production/VIN-configured in BLE range), pass the exact signed artifact from that main run to
     `$deploy-bench`. From confirmation onward, any missing/mismatched artifact or failed layout,
     bootloader, flash, or acceptance check stops and reports the failure (never skip failures after
     confirmation).

Report the PR, reviewed head, merge SHA, CI result, Dev publication and bench acceptance separately
(stating `skipped` plus the exact reason when automatic USB bench detection found no eligible
`tesla-key-esp32` bench, or which artifact was accepted and whether it came from the PR head or the
resulting main build). Keep diagnostic evidence and other tasks' workspaces. Branch deletion or
broader cleanup requires its own applicable authorization.
