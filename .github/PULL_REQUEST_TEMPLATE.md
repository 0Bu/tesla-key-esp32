<!--
Fill in each section below. Delete checklist lines that don't apply to this change.
This template is used by human authors and coding agents — keep it short and honest:
record the checks completed locally before the push and note inapplicable or unexercised checks.
-->

## Summary

<!-- What changed and why, in 1–3 sentences. -->

## Changes

<!-- Bullet the concrete edits. -->
-

## Verification

<!-- Name the reviewed baseline, focused/full scope and affected consumers; full audits apply to migrations, target/dependency/trust changes and unknown baselines. -->

<!-- Include the full candidate and base SHAs, the command and result, and any applicable per-target evidence. -->
- [ ] `scripts/check-local.sh --candidate` passed before push. Record the chosen profile and the checks actually completed.
- [ ] For the firmware profile, record the pinned four-target build, size/stack, reproducibility and disposable-key signing results.
- [ ] Every raised size or stack baseline entry is listed here with its measured delta and cause (copy the update tool's change lines) — N/A when no maximum was raised

## Checklist

- [ ] Docs kept in sync where behavior changed (owning document from `docs/README.md`, including `docs/API.md`, `docs/USER_GUIDE.md`, `docs/DEVELOPMENT.md`, architecture/security/MCP; `AGENTS.md` for runner policy)
- [ ] New hardware-free logic lives in `main/logic/` with a `CHECK` in `test/test_logic.cpp` (see `$add-logic-test`)
- [ ] Heap safety considered — no new large *contiguous* allocations; exceptions/OOM contained at HTTP/MCP (`handle_all`), task and C callback boundaries (see `AGENTS.md` and `main/AGENTS.md`)
- [ ] Target-agnostic — still builds for all four chips (esp32 / esp32s3 / esp32c3 / esp32c6)

## Gates

<!--
These boxes record completed local checks, reviews and catalog sync. GitHub checks the record format
and SHA. After a clean local result, tick the box and enter the full reviewed commit SHA
(`git rev-parse HEAD`). A new commit requires fresh evidence; repeat `$pr-hygiene` if title or body changes.

Unconditional: `$local-checks`, `$skill-audit`, `$project-review`, and `$pr-hygiene` (a complete
`$project-review` covering the in-scope skills also clears `$skill-audit`, never `$feature-docs` or `$pr-hygiene`).
Conditional — delete the line only when `tools/agent-hooks/pr-gate-lib.sh` confirms it is unarmed:
- `$feature-docs`: `gate_feature_docs_relevant` (firmware/tests/configs/release/Pages/workflows/agent-policy, incl. `.github/PULL_REQUEST_TEMPLATE.md`)
- `$vehicle-command-audit`: `gate_vehicle_command_relevant` (BLE/command/pairing/tesla-ble/harness paths)
-->
- [ ] `$local-checks` passed — pre-push verification @ <full-40-hex-sha>
- [ ] `$skill-audit` clean — PR create/push gate @ <full-40-hex-sha>
- [ ] `$project-review` clean — merge gate @ <full-40-hex-sha>
- [ ] `$pr-hygiene` clean — content gate @ <full-40-hex-sha>
- [ ] `$feature-docs` synced — merge gate @ <full-40-hex-sha>
- [ ] `$vehicle-command-audit` clean — merge gate @ <full-40-hex-sha>
