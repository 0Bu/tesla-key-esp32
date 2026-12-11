---
name: ship
description: Coordinate an explicitly authorized PR merge, the resulting main build run (Dev channel, or a separately authorized manual stable-Release run), and one explicitly chosen delivery path (USB flash or OTA) for tesla-key-esp32. Never infer merge, release, flash, OTA, push, or PR-edit authority from a review, approval, or another step; confirm each mutation scope separately and use only provenance-bound signed artifacts while preserving NVS.
---

Invoke `$ship`. Read [AGENTS.md](../../../AGENTS.md) first; this workflow grants no
additional authorization. Canonical skills live under `.agents/skills/`; hooks enforce local policy.

# ship — merge the PR, ride CI, put the signed build on the board

This skill can coordinate several independently authorized stages. It deploys the **signed CI artifact**
(never a local build — the CI image carries the real `OTA_SIGNING_KEY` signature and the
CI-stamped release version), so the device's OTA trust anchor stays intact.

> **Hard authorization boundary.** Obtain explicit user approval separately for: (1) merging the
> exact numeric PR/head, (2) the main build's protected signing/publication side effect (`dev` on
> firmware-relevant pushes; stable Release only via manual `workflow_dispatch` with `release: true`),
> (3) one delivery path (USB flash to an identified board or OTA to an identified device), and
> (4) live verification. Approval for review, CI observation, commit, push, PR approval, or one
> delivery method grants none of the others; this skill never commits, pushes, edits/stamps a PR,
> creates a release, falls back to OTA, or reads the real signing key.

Run the multi-line blocks below through a scratch script as
[Development](../../../docs/DEVELOPMENT.md#running-workflow-shell-blocks) describes. The canonical
merge command in step 1 is never part of such a script; it runs alone.

When `$deploy` uses steps 0–2, the user's explicit deploy invocation supplies the task's merge and
protected Dev-publication approval. Bind it to the verified PR/head without asking again. `$deploy`
uses `$deploy-bench` for any approved USB bench acceptance. Device delivery through `$ship` still
requires its own explicit user authorization.

## 0. Preconditions (check, don't assume)

```bash
set -euo pipefail
: "${PR:?set PR to the pull-request number}"
[[ "$PR" =~ ^[1-9][0-9]*$ ]] || { echo "REFUSING: PR must be numeric" >&2; exit 1; }
gh pr view "$PR" --json number,state,mergeable,headRefOid,body
```

- A `MERGEABLE` PR exists with no unpushed local commits (`git status -sb` shows no ahead-count),
  and the user explicitly authorized merging that exact numeric PR/head (plus any main-build
  signing/publication side effect).
- **Merge gate:** [`tools/agent-hooks/require-pr-gates.sh`](../../../tools/agent-hooks/require-pr-gates.sh)
  enforces [PR policy](../../../AGENTS.md#pr-and-review) records: SHA-bound `$local-checks`, ticked
  `- [x] $project-review clean — merge gate @ <sha>` and
  `- [x] $pr-hygiene clean — content gate @ <sha>` boxes, plus (when applicable via
  [`pr-gate-lib.sh`](../../../tools/agent-hooks/pr-gate-lib.sh))
  `- [x] $feature-docs synced — merge gate @ <sha>` and
  `- [x] $vehicle-command-audit clean — merge gate @ <sha>`. Local `HEAD` and
  `--match-head-commit` must match that exact PR head SHA. If any record is missing or stale, run
  the read-only workflow and request a separately authorized PR-body update; `$project-review` does
  not establish `$pr-hygiene` readiness. Never stamp here or use an alternate/MCP merge; only the
  exact CLI form below is permitted.

## 1. Merge (squash — repo convention)

The PR gate hook statically inspects the literal merge command, rejecting unexpanded shell variables
(`"$PR"`, `"$PR_HEAD"`). Resolve the head SHA first, then run the single-line CLI merge with
literal numeric PR and 40-hex SHA:

1. Resolve the current PR head commit:
```bash
gh pr view <pr_number> --json headRefOid --jq .headRefOid
```

2. Execute the exact canonical merge on a single line (its own tool call, no continuation):
```bash
gh --repo github.com/0Bu/tesla-key-esp32 pr merge <pr_number> --match-head-commit <40_hex_head_sha> --squash
```

3. Confirm and capture the resulting merge commit on `main`:
```bash
set -euo pipefail
: "${PR:?set PR to the merged pull-request number}"
[[ "$PR" =~ ^[1-9][0-9]*$ ]] || { echo "REFUSING: PR must be numeric" >&2; exit 1; }
MERGE_SHA="$(gh pr view "$PR" --json mergeCommit --jq '.mergeCommit.oid')"
printf '%s\n' "$MERGE_SHA" | grep -Eq '^[0-9a-fA-F]{40}$' || {
  echo "REFUSING: invalid or missing merge commit SHA from PR $PR" >&2; exit 1;
}
echo "Merged commit: $MERGE_SHA"
```

## 2. Watch the post-merge build on main — `gh run watch`, never sleep-polling

```bash
set -euo pipefail
# Select by the exact merge SHA. Absence or multiple matching runs is not permission to guess;
# wait for Actions to enqueue the run, or set an explicitly reviewed run id and repeat the checks.
# A merge publishes the Dev channel from the main PUSH run. A stable Release exists for this commit
# only if a separately authorized manual `workflow_dispatch` run of `build` with `release: true`
# was made for it; select that run explicitly with CHANNEL_RUN=workflow_dispatch.
CHANNEL_RUN="${CHANNEL_RUN:-push}"
[[ "$CHANNEL_RUN" =~ ^(push|workflow_dispatch)$ ]] || {
  echo "REFUSING: CHANNEL_RUN must be push or workflow_dispatch" >&2; exit 1;
}
RUN_IDS=$(gh run list --workflow build --branch main --commit "$MERGE_SHA" --event "$CHANNEL_RUN" --limit 20 \
  --json databaseId,headSha,event \
  --jq ".[] | select(.headSha == \"$MERGE_SHA\" and .event == \"$CHANNEL_RUN\") | .databaseId")
[ "$(printf '%s\n' "$RUN_IDS" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
  echo "REFUSING: expected exactly one build run for merge SHA $MERGE_SHA" >&2; exit 1;
}
run_id=$(printf '%s\n' "$RUN_IDS" | awk 'NF {print}')
gh run watch "$run_id" --exit-status    # blocks until done, fails on a red run
```

A red run: stop, report the failing job (`gh run view "$run_id" --log-failed | tail -40`).

**Publication is conditional and channel-specific.** Only a firmware-relevant run (`firmware`
output) signs and publishes (`dev` pushes → `gh-pages:/dev/`; stable Release + root Pages require a
separately authorized `workflow_dispatch` with `release: true`, selected via
`CHANNEL_RUN=workflow_dispatch`) — see
[Security](../../../docs/SECURITY.md#release-pipeline-and-trust-boundaries). If the run reports
`firmware=no` and skips publication, report that no firmware was produced and stop.

## 3. Download the signed image

Select only the `tesla-key-esp32-<version>-<full-source-SHA>` artifact (never `firmware-unsigned`
or Pages) and bind its metadata to the run SHA; both create and immutable-Release reuse runs upload
this pin-verified recovery artifact:

```bash
set -euo pipefail
RUN_JSON=$(gh run view "$run_id" --json headSha,workflowName,headBranch,conclusion)
RUN_SHA=$(printf '%s' "$RUN_JSON" | jq -r .headSha)
[ "$RUN_SHA" = "$MERGE_SHA" ] || {
  echo "REFUSING: selected run SHA is not the merged commit" >&2; exit 1;
}
printf '%s' "$RUN_JSON" | jq -e \
  '.workflowName == "build" and .headBranch == "main" and .conclusion == "success"' >/dev/null || {
  echo "REFUSING: selected run is not a successful main build" >&2; exit 1;
}
ARTS=$(gh api "repos/:owner/:repo/actions/runs/$run_id/artifacts" \
  --jq '.artifacts[] | select(.expired == false) | .name' \
  | grep -E "^tesla-key-esp32-(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-[0-9A-Za-z.-]+)?-${RUN_SHA}$" || true)
[ "$(printf '%s\n' "$ARTS" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
  echo "REFUSING: expected exactly one unexpired signed main artifact" >&2; exit 1;
}
ART=$(printf '%s\n' "$ARTS" | awk 'NF {print}')
SHIP_DIR=$(mktemp -d "${TMPDIR:-/tmp}/tesla-main-artifact.XXXXXX")
gh run download "$run_id" -n "$ART" -D "$SHIP_DIR"
META="$SHIP_DIR/dist/build-metadata.txt"
[ -f "$META" ] && [ ! -L "$META" ] \
  && [ "$(grep -c '^head_sha=' "$META")" -eq 1 ] \
  && [ "$(sed -n 's/^head_sha=//p' "$META")" = "$RUN_SHA" ] \
  && [ "$(grep -c '^display_version=' "$META")" -eq 1 ] || {
  echo "REFUSING: signed artifact metadata does not match the main run SHA" >&2; exit 1;
}
VERSION=$(sed -n 's/^display_version=//p' "$META")
[[ "$VERSION" =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-[0-9A-Za-z.-]+)?$ ]] \
  && (( ${#VERSION} <= 31 )) \
  && [ "$ART" = "tesla-key-esp32-$VERSION-$RUN_SHA" ] || {
  echo "REFUSING: signed artifact name is not bound to metadata version and run SHA" >&2; exit 1;
}
# The channel follows from the selected run and version: a push run is the Dev channel
# (X.Y.Z-dev.N); the stable channel is valid only for the manual release run that tagged exactly
# this commit. A newest-Release lookup is never a substitute for this binding.
if [[ "$VERSION" =~ -dev\.[0-9]+$ ]]; then CHANNEL=dev
elif [[ "$VERSION" != *-* ]]; then CHANNEL=release
else echo "REFUSING: unexpected prerelease channel version $VERSION" >&2; exit 1; fi
{ [ "$CHANNEL_RUN" = push ] && [ "$CHANNEL" = dev ]; } \
  || { [ "$CHANNEL_RUN" = workflow_dispatch ] && [ "$CHANNEL" = release ]; } || {
  echo "REFUSING: run event $CHANNEL_RUN does not match version channel $CHANNEL" >&2; exit 1;
}
if [ "$CHANNEL" = release ]; then
  git fetch --tags --force -q
  [ "$(git rev-parse "v$VERSION^{commit}")" = "$RUN_SHA" ] || {
    echo "REFUSING: release tag v$VERSION does not resolve to the merged commit" >&2; exit 1;
  }
fi
```

Target images are `tesla-key-esp32<sfx>.bin` (`""` / `-s3` / `-c3` / `-c6`); never flash
`*-merged.bin` (wipes `nvs@0x9000` and pairing/WiFi/VIN).

## 4. Select target, then USB-flash or OTA

Target selection is common to both branches; verification must not inherit it only from a skipped
USB block:

```bash
set -euo pipefail
: "${TARGET:?set TARGET to esp32, esp32s3, esp32c3 or esp32c6}"
case "$TARGET" in esp32) SFX=""; FAMILY=ESP32 ;; esp32s3) SFX=-s3; FAMILY=ESP32-S3 ;;
  esp32c3) SFX=-c3; FAMILY=ESP32-C3 ;; esp32c6) SFX=-c6; FAMILY=ESP32-C6 ;;
  *) echo "REFUSING: unsupported target" >&2; exit 1 ;; esac
APP="$SHIP_DIR/tesla-key-esp32$SFX.bin"
[ -f "$APP" ] && [ ! -L "$APP" ] || { echo "REFUSING: signed target app missing/unsafe" >&2; exit 1; }
[ "$(wc -c < "$APP" | tr -d ' ')" -le $((0x1e8000)) ] || {
  echo "REFUSING: signed main app exceeds the policy limit" >&2; exit 1;
}
python3 scripts/check-firmware-artifacts.py --app-only --target "$TARGET" --version "$VERSION" --app "$APP" --signed-app --expected-public-key-digest scripts/ota-signing-public-key.sha256
```

### Explicitly selected USB delivery (app slot only — NVS and pairing survive)

Write to `ota_0` (`0x20000`) and erase `otadata@0xf000/0x2000` (leaves `nvs@0x9000/0x6000` untouched;
required if the device previously OTA'd to `ota_1`). Obtain approval covering the exact
port/board/target, retained-bootloader read, and both writes. After establishing the board's
[installed-layout proof](../../../docs/DEVELOPMENT.md#installed-layout-proof), collect a fresh
board-local `BOOT_IMAGE` via the
[retained-bootloader preflight](../usb-recovery/SKILL.md#retained-bootloader-compatibility); the flash
block below checks it with [`scripts/check-bootloader-compat.py`](../../../scripts/check-bootloader-compat.py)
and stops on unknown metadata, chip mismatch, or older-IDF apps:


```bash
set -euo pipefail
: "${PORT:?set PORT to the explicitly identified serial device}"
[ -c "$PORT" ] || { echo "REFUSING: PORT is not a character device: $PORT" >&2; exit 1; }
case "${NO_AUTO_RESET:-0}" in
  0) RESET_ARGS=()
     WRITE_ARGS=(--after no-reset)
     ACTIVATE_ARGS=(--before no-reset --after hard-reset) ;;
  1) RESET_ARGS=(--before no-reset --after no-reset)
     WRITE_ARGS=("${RESET_ARGS[@]}")
     ACTIVATE_ARGS=("${RESET_ARGS[@]}") ;;
  *) echo "REFUSING: NO_AUTO_RESET must be 0 or 1" >&2; exit 1 ;;
esac
APP_INFO=$(esptool image-info "$APP")
printf '%s\n' "$APP_INFO"
printf '%s\n' "$APP_INFO" | grep -qx "Detected image type: $FAMILY" \
  && printf '%s\n' "$APP_INFO" | grep -qx "App version: $VERSION" || {
  echo "REFUSING: signed main app target/version does not match metadata" >&2; exit 1;
}
esptool chip-id --help >/dev/null 2>&1 && CHIP_CMD=chip-id || CHIP_CMD=chip_id
CHIP_RAW=$(esptool -p "$PORT" ${RESET_ARGS[@]+"${RESET_ARGS[@]}"} "$CHIP_CMD" 2>&1 \
  | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
  | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
case "$CHIP_RAW" in ESP32-S3*) DETECTED=esp32s3 ;; ESP32-C3*) DETECTED=esp32c3 ;;
  ESP32-C6*) DETECTED=esp32c6 ;; ESP32-D0WD*|ESP32-D2WD*|ESP32-S0WD*|ESP32-U4WDH*|ESP32-PICO-*|ESP32|"ESP32 "*) DETECTED=esp32 ;;
  *) echo "REFUSING: could not identify chip on $PORT" >&2; exit 1 ;; esac
[ "$DETECTED" = "$TARGET" ] || {
  echo "REFUSING: selected port is $DETECTED, requested target is $TARGET" >&2; exit 1;
}
python3 scripts/check-bootloader-compat.py --target "$TARGET" --bootloader "${BOOT_IMAGE:?collect the retained bootloader for this board first}" --app "$APP"
if ! esptool --chip "$TARGET" -p "$PORT" "${WRITE_ARGS[@]}" \
    write_flash 0x20000 "$APP"; then
  echo "REFUSING: signed app write failed; otadata was not activated" >&2; exit 1
fi
if ! esptool --chip "$TARGET" -p "$PORT" "${ACTIVATE_ARGS[@]}" \
    erase_region 0xf000 0x2000; then
  echo "DEPLOYMENT INCOMPLETE: app wrote but otadata activation erase failed" >&2; exit 1
fi
DELIVERY=usb
```

No-auto-reset boards: hold BOOT through the probe and both esptool calls with `NO_AUTO_RESET=1`
(adds `--before no-reset --after no-reset`, as in [`$usb-recovery`](../usb-recovery/SKILL.md)), then
release BOOT and replug before step 5. Port selection: see
[`$flash-esp32`](../flash-esp32/SKILL.md#picking-the-right-serial-port).

### Explicitly selected OTA delivery

Do not choose OTA as a fallback or infer it from release/merge approval. Only run this branch after
the user explicitly authorizes OTA to the identified device. The selected run publishes the manifest
through the sole branch-backed Pages authority — `gh-pages:/dev/` for the Dev channel, or
`gh-pages:/` accepted against the immutable Release for the stable channel — and the device sees it
only while its configured OTA channel matches (`/ota/status` reports `configured_channel` as
`dev` or `release`). The completed offer's `channel` identifies its checked source separately.
Changing the device's channel is a separate configuration change that needs its own
approval. The check is asynchronous, so bind its completed status to the artifact's exact `VERSION`
and `CHANNEL` before authorizing the POST. A stale/different manifest,
an error, an unexpected state or a timeout is a hard stop:

```bash
set -euo pipefail
: "${DEVICE_IP:?set DEVICE_IP to the deployed board address}"
CHECK_JSON=$(curl --connect-timeout 5 --max-time 10 -fsS -X POST \
  "http://$DEVICE_IP/ota/check?ms=$(date +%s000)")
printf '%s' "$CHECK_JSON" | jq -e '.started == true' >/dev/null || {
  echo "REFUSING: OTA check did not start" >&2; exit 1;
}

OTA_READY=0
CHECK_DEADLINE=$((SECONDS + 60))
while (( SECONDS < CHECK_DEADLINE )); do
  OTA_JSON=$(curl --connect-timeout 5 --max-time 10 -fsS \
    "http://$DEVICE_IP/ota/status") || { sleep 2; continue; }
  printf '%s' "$OTA_JSON" | jq -e '
    (.state == "idle" or .state == "checking" or .state == "downloading" or
     .state == "done" or .state == "error") and
    (.available | type == "string") and (.current | type == "string") and
    (.message | type == "string") and (.update_available | type == "boolean")
  ' >/dev/null || { echo "REFUSING: invalid OTA status schema" >&2; exit 1; }
  OTA_STATE=$(printf '%s' "$OTA_JSON" | jq -r .state)
  case "$OTA_STATE" in
    checking) sleep 2; continue ;;
    error)
      echo "REFUSING: OTA check failed: $(printf '%s' "$OTA_JSON" | jq -r .message)" >&2
      exit 1 ;;
    idle)
      printf '%s' "$OTA_JSON" | jq -e --arg v "$VERSION" --arg c "$CHANNEL" \
        '.update_available == true and .available == $v and .channel == $c and
         (.offer_id | type == "string" and test("^[0-9a-f]{24}$"))' >/dev/null || {
        echo "REFUSING: OTA manifest is not an available $CHANNEL-channel update for exact version $VERSION" >&2
        exit 1
      }
      OTA_READY=1
      break ;;
    *) echo "REFUSING: OTA check entered unexpected state $OTA_STATE" >&2; exit 1 ;;
  esac
done
[ "$OTA_READY" -eq 1 ] || { echo "REFUSING: OTA check timed out" >&2; exit 1; }
OFFER_ID=$(printf '%s' "$OTA_JSON" | jq -r .offer_id)

UPDATE_JSON=$(curl --connect-timeout 5 --max-time 10 -fsS -X POST \
  "http://$DEVICE_IP/ota/update?offer=$OFFER_ID")
printf '%s' "$UPDATE_JSON" | jq -e '.result == true' >/dev/null || {
  echo "REFUSING: OTA update did not start" >&2; exit 1;
}
DELIVERY=ota
```

The device enforces exact version identity, channel/PR eligibility
([Architecture](../../../docs/ARCHITECTURE.md#ota-self-update)), and a valid RSA signature. Each
checked `offer_id` is single-use (any channel/candidate change needs a fresh check). Rollback stays
armed until the 90 s probation and `ImageConfirmation` gates pass
([`ota_recovery_memory.hpp`](../../../main/logic/ota_recovery_memory.hpp),
[`health_gate.hpp`](../../../main/logic/health_gate.hpp)); after 600 s without confirmation it stays
pending for reboot rollback.

## 5. Verify — the loop is closed only when the device says so

```bash
set -euo pipefail
: "${DEVICE_IP:?set DEVICE_IP to the deployed board address}"
: "${DELIVERY:?run exactly one delivery branch (usb or ota) first}"
case "$DELIVERY" in usb|ota) ;; *) echo "REFUSING: invalid delivery mode" >&2; exit 1 ;; esac

live_matches_artifact() {
  LIVE_REACHABLE=0
  LIVE_STATUS_JSON=$(curl --connect-timeout 3 --max-time 5 -fsS \
    "http://$DEVICE_IP/status") || return 1
  LIVE_STATUS_WALL=$SECONDS
  LIVE_VERSION_JSON=$(curl --connect-timeout 3 --max-time 5 -fsS \
    "http://$DEVICE_IP/api/proxy/1/version") || return 1
  LIVE_REACHABLE=1
  printf '%s' "$LIVE_STATUS_JSON" | jq -e --arg v "$VERSION" '.version == $v' >/dev/null \
    && printf '%s' "$LIVE_VERSION_JSON" | jq -e --arg v "$VERSION" --arg p "$FAMILY" \
         '.version == ($v + "-esp32") and .platform == $p' >/dev/null
}

if [ "$DELIVERY" = usb ]; then
  # USB flashing returns while the board is still booting/rejoining WiFi. Retry reachability and
  # exact identity briefly, but do not impose the OTA-only 100-s rollback probation.
  USB_VERIFIED=0
  USB_DEADLINE=$((SECONDS + 60))
  while (( SECONDS < USB_DEADLINE )); do
    if live_matches_artifact; then USB_VERIFIED=1; break; fi
    sleep 2
  done
  [ "$USB_VERIFIED" -eq 1 ] || {
    echo "DEPLOYMENT INCOMPLETE: USB-flashed $VERSION/$FAMILY not reachable within 60 seconds" >&2
    exit 1
  }
else
  read_ota_boot_id() {
    local status
    status=$(curl --connect-timeout 3 --max-time 5 -fsS \
      -H 'Cache-Control: no-cache, no-store' \
      "http://$DEVICE_IP/ota/status") || return 1
    OTA_BOOT_ID=$(printf '%s' "$status" \
      | jq -ser 'select(length == 1) | .[0].boot_id | strings | select(length == 16 and test("^[0-9a-f]{16}$"))') || {
      echo "DEPLOYMENT INCOMPLETE: invalid OTA boot identity" >&2; exit 1;
    }
  }

  require_same_ota_boot() {
    [ "$OTA_BOOT_ID" = "$1" ] || {
      echo "DEPLOYMENT INCOMPLETE: OTA boot identity changed" >&2; exit 1;
    }
  }

  live_ota_sample() {
    LIVE_REACHABLE=0
    read_ota_boot_id || return 1
    local sample_boot_id=$OTA_BOOT_ID
    require_same_ota_boot "${PROBATION_BOOT_ID:-$sample_boot_id}"
    live_matches_artifact || return 1
    if ! read_ota_boot_id; then
      LIVE_REACHABLE=0
      return 1
    fi
    require_same_ota_boot "$sample_boot_id"
  }

  # OTA is asynchronous and deliberately reboots. Bound the whole download/reboot/probe window;
  # transient connection failures are expected, but a reported OTA error is terminal.
  VERIFIED=0
  PROBATION_BOOT_ID=""
  UPDATE_DEADLINE=$((SECONDS + 600))
  while (( SECONDS < UPDATE_DEADLINE )); do
    if live_matches_artifact && live_ota_sample; then VERIFIED=1; break; fi
    if OTA_JSON=$(curl --connect-timeout 3 --max-time 5 -fsS \
        "http://$DEVICE_IP/ota/status"); then
      printf '%s' "$OTA_JSON" | jq -e '
        (.state == "idle" or .state == "checking" or .state == "downloading" or
         .state == "done" or .state == "error") and (.message | type == "string")
      ' >/dev/null || { echo "DEPLOYMENT INCOMPLETE: invalid OTA status schema" >&2; exit 1; }
      if [ "$(printf '%s' "$OTA_JSON" | jq -r .state)" = error ]; then
        echo "DEPLOYMENT INCOMPLETE: OTA failed: $(printf '%s' "$OTA_JSON" | jq -r .message)" >&2
        exit 1
      fi
    fi
    sleep 2
  done
  [ "$VERIFIED" -eq 1 ] || {
    echo "DEPLOYMENT INCOMPLETE: OTA did not boot exact $VERSION/$FAMILY within 600 seconds" >&2
    exit 1
  }

  # A first successful boot is still PENDING_VERIFY. The rollback health gate starts only after
  # the firmware services have proved a link, so absolute device uptime is not evidence that its
  # 90-s probation has elapsed. Bind the baseline to the boot that supplied the status and version.
  PROBATION_BOOT_ID=$OTA_BOOT_ID
  PROBATION_BASELINE_UPTIME=$(printf '%s' "$LIVE_STATUS_JSON" \
    | jq -er '.sys.uptime_s | select(type == "number" and . >= 0) | floor') || {
    echo "DEPLOYMENT INCOMPLETE: live status lacks numeric sys.uptime_s" >&2; exit 1;
  }
  PROBATION_BASELINE_WALL=$LIVE_STATUS_WALL
  LAST_UPTIME=$PROBATION_BASELINE_UPTIME
  PROBATION_VERIFIED=0
  PROBATION_DEADLINE=$((PROBATION_BASELINE_WALL + 180))
  while (( SECONDS < PROBATION_DEADLINE )); do
    if live_ota_sample; then
      LIVE_UPTIME=$(printf '%s' "$LIVE_STATUS_JSON" \
        | jq -er '.sys.uptime_s | select(type == "number" and . >= 0) | floor') || {
        echo "DEPLOYMENT INCOMPLETE: live status lacks numeric sys.uptime_s" >&2; exit 1;
      }
      if (( LIVE_UPTIME < LAST_UPTIME )); then
        echo "DEPLOYMENT INCOMPLETE: device rebooted during OTA probation" >&2
        exit 1
      fi
      LAST_UPTIME=$LIVE_UPTIME
      OBSERVED_WALL=$((LIVE_STATUS_WALL - PROBATION_BASELINE_WALL))
      OBSERVED_UPTIME=$((LIVE_UPTIME - PROBATION_BASELINE_UPTIME))
      CLOCK_SKEW=$((OBSERVED_UPTIME - OBSERVED_WALL))
      if (( CLOCK_SKEW < -5 || CLOCK_SKEW > 5 )); then
        echo "DEPLOYMENT INCOMPLETE: uptime/wall-clock drift suggests a hidden reboot" >&2
        exit 1
      fi
      if (( OBSERVED_WALL >= 100 && OBSERVED_UPTIME >= 100 )); then
        PROBATION_VERIFIED=1
        break
      fi
    elif [ "${LIVE_REACHABLE:-0}" -eq 1 ]; then
      echo "DEPLOYMENT INCOMPLETE: device changed version/platform during OTA probation" >&2
      exit 1
    fi
    sleep 2
  done
  [ "$PROBATION_VERIFIED" -eq 1 ] || {
    echo "DEPLOYMENT INCOMPLETE: exact image was not stable for 100 seconds after first live observation" >&2
    exit 1
  }

  # Time and identity prove a stable boot, but not that ESP-IDF accepted the irreversible
  # mark-valid call. This boot-local diagnostic line is emitted only after that API returns
  # ESP_OK; its absence (including a wrapped/unavailable diagnostic ring) must remain inconclusive.
  OTA_DIAG=$(curl --connect-timeout 3 --max-time 5 -fsS \
    "http://$DEVICE_IP/diag?redact=1") || {
    echo "DEPLOYMENT INCOMPLETE: cannot verify OTA mark-valid result" >&2
    exit 1
  }
  # The last accepted sample precedes the diagnostic read. Confirm the same boot after it.
  read_ota_boot_id || {
    echo "DEPLOYMENT INCOMPLETE: cannot verify OTA boot after diagnostic read" >&2; exit 1;
  }
  require_same_ota_boot "$PROBATION_BOOT_ID"
  printf '%s' "$OTA_DIAG" | grep -F 'OTA image healthy after ' \
    | grep -F 'marked valid (rollback cancelled' >/dev/null || {
    echo "DEPLOYMENT INCOMPLETE: firmware did not confirm OTA rollback cancellation" >&2
    exit 1
  }
fi
```

Report the merged PR, channel, version, flashed targets, and device-confirmed version/platform (for
OTA: ≥100 s uptime advancing within 5 s of wall time under one `boot_id`, plus `/diag?redact=1`
rollback-cancellation output from that same boot). If the old version remains, check `/ota/status`
`message` and compare candidate identity, integrity, and signing-authority evidence before proposing
separately authorized [`$usb-recovery`](../usb-recovery/SKILL.md); see
[Security](../../../docs/SECURITY.md).
