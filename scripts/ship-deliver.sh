#!/usr/bin/env bash
# Delivery workflow helpers for $ship (watch main CI, download & verify signed artifacts,
# USB app-only flash, OTA trigger, and single-boot delivery verification).
# Source with SHIP_DELIVER_SOURCE_ONLY=1 to test functions directly.
set -euo pipefail

resolve_target() {
  local target="${1:-${TARGET:-}}"
  : "${target:?set TARGET to esp32, esp32s3, esp32c3 or esp32c6}"
  case "$target" in
    esp32)   SFX="";   FAMILY=ESP32 ;;
    esp32s3) SFX=-s3;  FAMILY=ESP32-S3 ;;
    esp32c3) SFX=-c3;  FAMILY=ESP32-C3 ;;
    esp32c6) SFX=-c6;  FAMILY=ESP32-C6 ;;
    *) echo "REFUSING: unsupported target" >&2; exit 1 ;;
  esac
  TARGET="$target"
}

watch_main() {
  : "${MERGE_SHA:?set MERGE_SHA to the 40-hex merged commit SHA}"
  [[ "$MERGE_SHA" =~ ^[0-9a-f]{40}$ ]] || {
    echo "REFUSING: MERGE_SHA must be a 40-hex commit SHA" >&2; exit 1;
  }
  local channel_run="${CHANNEL_RUN:-push}"
  [[ "$channel_run" =~ ^(push|workflow_dispatch)$ ]] || {
    echo "REFUSING: CHANNEL_RUN must be push or workflow_dispatch" >&2; exit 1;
  }
  local run_ids run_id
  run_ids=$(gh run list --workflow build --branch main --commit "$MERGE_SHA" --event "$channel_run" --limit 20 \
    --json databaseId,headSha,event \
    --jq ".[] | select(.headSha == \"$MERGE_SHA\" and .event == \"$channel_run\") | .databaseId")
  [ "$(printf '%s\n' "$run_ids" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
    echo "REFUSING: expected exactly one build run for merge SHA $MERGE_SHA" >&2; exit 1;
  }
  run_id=$(printf '%s\n' "$run_ids" | awk 'NF {print}')
  gh run watch "$run_id" --exit-status
  printf '%s\n' "$run_id"
}

download_signed() {
  : "${RUN_ID:?set RUN_ID to the successful main build run id}"
  : "${MERGE_SHA:?set MERGE_SHA to the 40-hex merged commit SHA}"
  [[ "$MERGE_SHA" =~ ^[0-9a-f]{40}$ ]] || {
    echo "REFUSING: MERGE_SHA must be a 40-hex commit SHA" >&2; exit 1;
  }
  local channel_run="${CHANNEL_RUN:-push}"
  local run_json run_sha arts
  run_json=$(gh run view "$RUN_ID" --json headSha,workflowName,headBranch,conclusion)
  run_sha=$(printf '%s' "$run_json" | jq -r .headSha)
  [ "$run_sha" = "$MERGE_SHA" ] || {
    echo "REFUSING: selected run SHA is not the merged commit" >&2; exit 1;
  }
  printf '%s' "$run_json" | jq -e \
    '.workflowName == "build" and .headBranch == "main" and .conclusion == "success"' >/dev/null || {
    echo "REFUSING: selected run is not a successful main build" >&2; exit 1;
  }
  RUN_SHA="$run_sha"
  arts=$(gh api "repos/:owner/:repo/actions/runs/$RUN_ID/artifacts" \
    --jq '.artifacts[] | select(.expired == false) | .name' \
    | grep -E "^tesla-key-esp32-(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-[0-9A-Za-z.-]+)?-${RUN_SHA}$" || true)
  [ "$(printf '%s\n' "$arts" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
    echo "REFUSING: expected exactly one unexpired signed main artifact" >&2; exit 1;
  }
  ART=$(printf '%s\n' "$arts" | awk 'NF {print}')
  SHIP_DIR="${SHIP_DIR:-$(mktemp -d "${TMPDIR:-/tmp}/tesla-main-artifact.XXXXXX")}"
  gh run download "$RUN_ID" -n "$ART" -D "$SHIP_DIR"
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
  if [[ "$VERSION" =~ -dev\.[0-9]+$ ]]; then CHANNEL=dev
  elif [[ "$VERSION" != *-* ]]; then CHANNEL=release
  else echo "REFUSING: unexpected prerelease channel version $VERSION" >&2; exit 1; fi
  { [ "$channel_run" = push ] && [ "$CHANNEL" = dev ]; } \
    || { [ "$channel_run" = workflow_dispatch ] && [ "$CHANNEL" = release ]; } || {
    echo "REFUSING: run event $channel_run does not match version channel $CHANNEL" >&2; exit 1;
  }
  if [ "$CHANNEL" = release ]; then
    git fetch --tags --force -q
    [ "$(git rev-parse "v$VERSION^{commit}")" = "$RUN_SHA" ] || {
      echo "REFUSING: release tag v$VERSION does not resolve to the merged commit" >&2; exit 1;
    }
  fi
  printf 'SHIP_DIR=%s\nVERSION=%s\nCHANNEL=%s\nRUN_SHA=%s\n' "$SHIP_DIR" "$VERSION" "$CHANNEL" "$RUN_SHA"
}

verify_app() {
  : "${SHIP_DIR:?set SHIP_DIR to the downloaded signed artifact directory}"
  : "${VERSION:?set VERSION to the metadata display version}"
  resolve_target "${TARGET:-}"
  APP="$SHIP_DIR/tesla-key-esp32$SFX.bin"
  [ -f "$APP" ] && [ ! -L "$APP" ] || { echo "REFUSING: signed target app missing/unsafe" >&2; exit 1; }
  [ "$(wc -c < "$APP" | tr -d ' ')" -le $((0x1e8000)) ] || {
    echo "REFUSING: signed main app exceeds the policy limit" >&2; exit 1;
  }
  python3 scripts/check-firmware-artifacts.py --app-only --target "$TARGET" --version "$VERSION" --app "$APP" --signed-app --expected-public-key-digest scripts/ota-signing-public-key.sha256
  printf 'APP=%s\nFAMILY=%s\n' "$APP" "$FAMILY"
}

usb_flash() {
  local explicit_family="${FAMILY:-}"
  resolve_target "${TARGET:-}"
  if [ -n "$explicit_family" ] && [ "$explicit_family" != "$FAMILY" ]; then
    echo "REFUSING: FAMILY=$explicit_family does not match TARGET=$TARGET ($FAMILY)" >&2; exit 1
  fi
  : "${VERSION:?set VERSION}"
  if [ -z "${APP:-}" ] && [ -n "${SHIP_DIR:-}" ]; then
    APP="$SHIP_DIR/tesla-key-esp32$SFX.bin"
  fi
  : "${APP:?set APP (or SHIP_DIR)}"
  : "${PORT:?set PORT to the explicitly identified serial device}"
  [ -c "$PORT" ] || { echo "REFUSING: PORT is not a character device: $PORT" >&2; exit 1; }
  local -a reset_args=() write_args=() activate_args=()
  case "${NO_AUTO_RESET:-0}" in
    0) reset_args=()
       write_args=(--after no-reset)
       activate_args=(--before no-reset --after hard-reset) ;;
    1) reset_args=(--before no-reset --after no-reset)
       write_args=("${reset_args[@]}")
       activate_args=("${reset_args[@]}") ;;
    *) echo "REFUSING: NO_AUTO_RESET must be 0 or 1" >&2; exit 1 ;;
  esac
  local app_info chip_cmd chip_raw detected
  app_info=$(esptool image-info "$APP")
  printf '%s\n' "$app_info"
  printf '%s\n' "$app_info" | grep -qx "Detected image type: $FAMILY" \
    && printf '%s\n' "$app_info" | grep -qx "App version: $VERSION" || {
    echo "REFUSING: signed main app target/version does not match metadata" >&2; exit 1;
  }
  esptool chip-id --help >/dev/null 2>&1 && chip_cmd=chip-id || chip_cmd=chip_id
  chip_raw=$(esptool -p "$PORT" ${reset_args[@]+"${reset_args[@]}"} "$chip_cmd" 2>&1 \
    | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
    | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
  case "$chip_raw" in
    ESP32-S3*) detected=esp32s3 ;;
    ESP32-C3*) detected=esp32c3 ;;
    ESP32-C6*) detected=esp32c6 ;;
    ESP32-D0WD*|ESP32-D2WD*|ESP32-S0WD*|ESP32-U4WDH*|ESP32-PICO-*|ESP32|"ESP32 "*) detected=esp32 ;;
    *) echo "REFUSING: could not identify chip on $PORT" >&2; exit 1 ;;
  esac
  [ "$detected" = "$TARGET" ] || {
    echo "REFUSING: selected port is $detected, requested target is $TARGET" >&2; exit 1;
  }
  python3 scripts/check-bootloader-compat.py --target "$TARGET" --bootloader "${BOOT_IMAGE:?collect the retained bootloader for this board first}" --app "$APP"
  if ! esptool --chip "$TARGET" -p "$PORT" "${write_args[@]}" \
      write_flash 0x20000 "$APP"; then
    echo "REFUSING: signed app write failed; otadata was not activated" >&2; exit 1
  fi
  if ! esptool --chip "$TARGET" -p "$PORT" "${activate_args[@]}" \
      erase_region 0xf000 0x2000; then
    echo "DEPLOYMENT INCOMPLETE: app wrote but otadata activation erase failed" >&2; exit 1
  fi
  DELIVERY=usb
}

ota_trigger() {
  : "${DEVICE_IP:?set DEVICE_IP to the deployed board address}"
  : "${VERSION:?set VERSION}"
  : "${CHANNEL:?set CHANNEL}"
  local check_json ota_json ota_state offer_id update_json
  check_json=$(curl --connect-timeout 5 --max-time 10 -fsS -X POST \
    "http://$DEVICE_IP/ota/check?ms=$(date +%s000)")
  printf '%s' "$check_json" | jq -e '.started == true' >/dev/null || {
    echo "REFUSING: OTA check did not start" >&2; exit 1;
  }
  local ota_ready=0 check_deadline=$((SECONDS + 60))
  while (( SECONDS < check_deadline )); do
    ota_json=$(curl --connect-timeout 5 --max-time 10 -fsS \
      "http://$DEVICE_IP/ota/status") || { sleep 2; continue; }
    printf '%s' "$ota_json" | jq -e '
      (.state == "idle" or .state == "checking" or .state == "downloading" or
       .state == "done" or .state == "error") and
      (.available | type == "string") and (.current | type == "string") and
      (.message | type == "string") and (.update_available | type == "boolean")
    ' >/dev/null || { echo "REFUSING: invalid OTA status schema" >&2; exit 1; }
    ota_state=$(printf '%s' "$ota_json" | jq -r .state)
    case "$ota_state" in
      checking) sleep 2; continue ;;
      error)
        echo "REFUSING: OTA check failed: $(printf '%s' "$ota_json" | jq -r .message)" >&2
        exit 1 ;;
      idle)
        printf '%s' "$ota_json" | jq -e --arg v "$VERSION" --arg c "$CHANNEL" \
          '.update_available == true and .available == $v and .channel == $c and
           (.offer_id | type == "string" and test("^[0-9a-f]{24}$"))' >/dev/null || {
          echo "REFUSING: OTA manifest is not an available $CHANNEL-channel update for exact version $VERSION" >&2
          exit 1
        }
        ota_ready=1
        break ;;
      *) echo "REFUSING: OTA check entered unexpected state $ota_state" >&2; exit 1 ;;
    esac
  done
  [ "$ota_ready" -eq 1 ] || { echo "REFUSING: OTA check timed out" >&2; exit 1; }
  offer_id=$(printf '%s' "$ota_json" | jq -r .offer_id)
  update_json=$(curl --connect-timeout 5 --max-time 10 -fsS -X POST \
    "http://$DEVICE_IP/ota/update?offer=$offer_id")
  printf '%s' "$update_json" | jq -e '.result == true' >/dev/null || {
    echo "REFUSING: OTA update did not start" >&2; exit 1;
  }
  DELIVERY=ota
}

verify_delivery() {
  : "${DEVICE_IP:?set DEVICE_IP to the deployed board address}"
  : "${DELIVERY:?run exactly one delivery branch (usb or ota) first}"
  : "${VERSION:?set VERSION}"
  if [ -z "${FAMILY:-}" ] && [ -n "${TARGET:-}" ]; then
    resolve_target "$TARGET"
  fi
  : "${FAMILY:?set TARGET or FAMILY}"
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
    local usb_verified=0 usb_deadline=$((SECONDS + 60))
    while (( SECONDS < usb_deadline )); do
      if live_matches_artifact; then usb_verified=1; break; fi
      sleep 2
    done
    [ "$usb_verified" -eq 1 ] || {
      echo "DEPLOYMENT INCOMPLETE: USB-flashed $VERSION/$FAMILY not reachable within 60 seconds" >&2
      exit 1
    }
    return 0
  fi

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

  local verified=0 update_deadline=$((SECONDS + 600)) ota_json
  PROBATION_BOOT_ID=""
  while (( SECONDS < update_deadline )); do
    if live_matches_artifact && live_ota_sample; then verified=1; break; fi
    if ota_json=$(curl --connect-timeout 3 --max-time 5 -fsS \
        "http://$DEVICE_IP/ota/status"); then
      printf '%s' "$ota_json" | jq -e '
        (.state == "idle" or .state == "checking" or .state == "downloading" or
         .state == "done" or .state == "error") and (.message | type == "string")
      ' >/dev/null || { echo "DEPLOYMENT INCOMPLETE: invalid OTA status schema" >&2; exit 1; }
      if [ "$(printf '%s' "$ota_json" | jq -r .state)" = error ]; then
        echo "DEPLOYMENT INCOMPLETE: OTA failed: $(printf '%s' "$ota_json" | jq -r .message)" >&2
        exit 1
      fi
    fi
    sleep 2
  done
  [ "$verified" -eq 1 ] || {
    echo "DEPLOYMENT INCOMPLETE: OTA did not boot exact $VERSION/$FAMILY within 600 seconds" >&2
    exit 1
  }

  PROBATION_BOOT_ID=$OTA_BOOT_ID
  local baseline_uptime baseline_wall last_uptime probation_verified=0 probation_deadline
  baseline_uptime=$(printf '%s' "$LIVE_STATUS_JSON" \
    | jq -er '.sys.uptime_s | select(type == "number" and . >= 0) | floor') || {
    echo "DEPLOYMENT INCOMPLETE: live status lacks numeric sys.uptime_s" >&2; exit 1;
  }
  baseline_wall=$LIVE_STATUS_WALL
  last_uptime=$baseline_uptime
  probation_deadline=$((baseline_wall + 180))
  while (( SECONDS < probation_deadline )); do
    if live_ota_sample; then
      local live_uptime observed_wall observed_uptime clock_skew
      live_uptime=$(printf '%s' "$LIVE_STATUS_JSON" \
        | jq -er '.sys.uptime_s | select(type == "number" and . >= 0) | floor') || {
        echo "DEPLOYMENT INCOMPLETE: live status lacks numeric sys.uptime_s" >&2; exit 1;
      }
      if (( live_uptime < last_uptime )); then
        echo "DEPLOYMENT INCOMPLETE: device rebooted during OTA probation" >&2
        exit 1
      fi
      last_uptime=$live_uptime
      observed_wall=$((LIVE_STATUS_WALL - baseline_wall))
      observed_uptime=$((live_uptime - baseline_uptime))
      clock_skew=$((observed_uptime - observed_wall))
      if (( clock_skew < -5 || clock_skew > 5 )); then
        echo "DEPLOYMENT INCOMPLETE: uptime/wall-clock drift suggests a hidden reboot" >&2
        exit 1
      fi
      if (( observed_wall >= 100 && observed_uptime >= 100 )); then
        probation_verified=1
        break
      fi
    elif [ "${LIVE_REACHABLE:-0}" -eq 1 ]; then
      echo "DEPLOYMENT INCOMPLETE: device changed version/platform during OTA probation" >&2
      exit 1
    fi
    sleep 2
  done
  [ "$probation_verified" -eq 1 ] || {
    echo "DEPLOYMENT INCOMPLETE: exact image was not stable for 100 seconds after first live observation" >&2
    exit 1
  }

  local ota_diag
  ota_diag=$(curl --connect-timeout 3 --max-time 5 -fsS \
    "http://$DEVICE_IP/diag?redact=1") || {
    echo "DEPLOYMENT INCOMPLETE: cannot verify OTA mark-valid result" >&2
    exit 1
  }
  read_ota_boot_id || {
    echo "DEPLOYMENT INCOMPLETE: cannot verify OTA boot after diagnostic read" >&2; exit 1;
  }
  require_same_ota_boot "$PROBATION_BOOT_ID"
  printf '%s' "$ota_diag" | grep -F 'OTA image healthy after ' \
    | grep -F 'marked valid (rollback cancelled' >/dev/null || {
    echo "DEPLOYMENT INCOMPLETE: firmware did not confirm OTA rollback cancellation" >&2
    exit 1
  }
}

if [ "${SHIP_DELIVER_SOURCE_ONLY:-0}" != 1 ]; then
  cd "$(git rev-parse --show-toplevel)"
  case "${1:-}" in
    watch-main)      shift; watch_main "$@" ;;
    download-signed) shift; download_signed "$@" ;;
    verify-app)      shift; verify_app "$@" ;;
    usb-flash)       shift; usb_flash "$@" ;;
    ota-trigger)     shift; ota_trigger "$@" ;;
    verify-delivery) shift; verify_delivery "$@" ;;
    *)
      echo "Usage: $0 {watch-main|download-signed|verify-app|usb-flash|ota-trigger|verify-delivery}" >&2
      exit 2 ;;
  esac
fi
