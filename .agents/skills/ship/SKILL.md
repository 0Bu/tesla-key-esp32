---
name: ship
description: Coordinate an explicitly authorized PR merge, the resulting main build run (Dev channel, or a separately authorized manual stable-Release run), and one explicitly chosen delivery path (USB flash or OTA) for tesla-key-esp32. Never infer merge, release, flash, OTA, push, or PR-edit authority from a review, approval, or another step; confirm each mutation scope separately and use only provenance-bound signed artifacts while preserving NVS.
---

Invoke `$ship`. Read [AGENTS.md](../../../AGENTS.md) first; this workflow grants no additional authorization. Canonical skills live under `.agents/skills/`; hooks enforce local policy.

# ship — merge the PR, ride CI, put the signed build on the board

Deploys the **signed CI artifact** (never a local build) via [`scripts/ship-deliver.sh`](../../../scripts/ship-deliver.sh), keeping the device's OTA trust anchor and NVS intact.

> **Hard authorization boundary.** Obtain explicit user approval separately for: (1) merging the exact numeric PR/head, (2) the main build's protected signing/publication side effect (`dev` on firmware-relevant pushes; stable Release only via manual `workflow_dispatch` with `release: true`), (3) one delivery path (USB flash to an identified board or OTA to an identified device), and (4) live verification. Approval for review, CI observation, commit, push, PR approval, or one delivery method grants none of the others; this skill never commits, pushes, edits/stamps a PR, creates a release, falls back to OTA, or reads the real signing key.

When `$deploy` uses steps 0–2, the user's explicit deploy invocation supplies the task's merge and protected Dev-publication approval. `$deploy` uses `$deploy-bench` for approved USB bench acceptance; device delivery through `$ship` still requires its own explicit user authorization.

## 0. Preconditions

Confirm `gh pr view <PR> --json number,state,mergeable,headRefOid,body` shows a `MERGEABLE` PR with no unpushed local commits. [`tools/agent-hooks/require-pr-gates.sh`](../../../tools/agent-hooks/require-pr-gates.sh) enforces [PR policy](../../../AGENTS.md#pr-and-review) records: SHA-bound `$local-checks`, ticked `- [x] $project-review clean — merge gate @ <sha>` and `- [x] $pr-hygiene clean — content gate @ <sha>` boxes, plus (when applicable via [`pr-gate-lib.sh`](../../../tools/agent-hooks/pr-gate-lib.sh)) `- [x] $feature-docs synced — merge gate @ <sha>` and `- [x] $vehicle-command-audit clean — merge gate @ <sha>`. `$project-review` does not establish `$pr-hygiene` readiness. Never stamp here or use an alternate/MCP merge.

## 1. Merge (squash — repo convention)

Resolve the head SHA first, then run the single-line canonical CLI merge alone (never wrapped in a script or shell variable):

```bash
gh pr view <pr_number> --json headRefOid --jq .headRefOid
gh --repo github.com/0Bu/tesla-key-esp32 pr merge <pr_number> --match-head-commit <40_hex_head_sha> --squash
```

Capture `MERGE_SHA="$(gh pr view <pr_number> --json mergeCommit --jq '.mergeCommit.oid')"` (must be 40 hex chars).

## 2. Watch the post-merge build on main

```bash
MERGE_SHA=<40-hex> CHANNEL_RUN=push scripts/ship-deliver.sh watch-main
```

Use `CHANNEL_RUN=workflow_dispatch` only for a separately authorized manual stable Release (`release: true`). Stop on a red run (`gh run view "$RUN_ID" --log-failed | tail -40`) or if `firmware=no` skipped publication.

## 3. Download the signed image

```bash
RUN_ID=<run-id> MERGE_SHA=<40-hex> CHANNEL_RUN=push scripts/ship-deliver.sh download-signed
```

Validates the single unexpired `tesla-key-esp32-<version>-<full-SHA>` artifact, metadata `head_sha`/`display_version` (`<= 31` bytes), channel match, and release tag commit (never `firmware-unsigned`, Pages, or `*-merged.bin`).

## 4. Select target, then USB-flash or OTA

Always verify the selected target app against the production signing pin before either USB or OTA delivery:

```bash
SHIP_DIR=<dir> TARGET=<esp32|esp32s3|esp32c3|esp32c6> VERSION=<ver> scripts/ship-deliver.sh verify-app
```

### Explicitly selected USB delivery (app slot only — NVS and pairing survive)

Obtain approval for exact port/board/target, retained-bootloader read, and writes (`ota_0@0x20000` + `otadata@0xf000/0x2000`). Complete [installed-layout proof](../../../docs/DEVELOPMENT.md#installed-layout-proof) and collect `BOOT_IMAGE` via [retained-bootloader preflight](../usb-recovery/SKILL.md#retained-bootloader-compatibility) (port selection: [`$flash-esp32`](../flash-esp32/SKILL.md#picking-the-right-serial-port)):

```bash
TARGET=<target> VERSION=<ver> APP=<signed-app> PORT=<dev> BOOT_IMAGE=<boot> \
  NO_AUTO_RESET=0 scripts/ship-deliver.sh usb-flash
```

Use `NO_AUTO_RESET=1` for no-auto-reset boards (hold BOOT, release and replug afterwards).

### Explicitly selected OTA delivery

Only with explicit OTA approval for the identified device (`configured_channel` must already match; changing channel needs separate approval):

```bash
DEVICE_IP=<ip> VERSION=<ver> CHANNEL=<dev|release> scripts/ship-deliver.sh ota-trigger
```

Triggers `POST /ota/check`, polls `/ota/status` for exact `VERSION`/`CHANNEL` and single-use 24-hex `offer_id`, then posts `/ota/update?offer=$OFFER_ID`. Rollback stays armed until the 90 s probation and `ImageConfirmation` gates pass ([`ota_recovery_memory.hpp`](../../../main/logic/ota_recovery_memory.hpp), [`health_gate.hpp`](../../../main/logic/health_gate.hpp)).

## 5. Verify — the loop is closed only when the device says so

```bash
DELIVERY=<usb|ota> DEVICE_IP=<ip> VERSION=<ver> TARGET=<target> scripts/ship-deliver.sh verify-delivery
```

Confirms exact `version`/`platform` reachability for USB, or for OTA: single `boot_id` across ≥100 s uptime advancing within 5 s of wall time plus `/diag?redact=1` rollback-cancellation confirmation from that same boot. Report the merged PR, channel, version, flashed targets, and device-confirmed evidence; on failure inspect `/ota/status` before proposing separately authorized [`$usb-recovery`](../usb-recovery/SKILL.md) (see [Security](../../../docs/SECURITY.md)).
