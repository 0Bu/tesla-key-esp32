#!/usr/bin/env bash
# Build and app-only USB flash helpers for $flash-esp32 (preserves bootloader, partition table, and NVS).
# Source with FLASH_ESP32_SOURCE_ONLY=1 to test functions directly.
set -euo pipefail

resolve_target() {
  local target="${1:-${TARGET:-}}"
  : "${target:?set TARGET to esp32, esp32s3, esp32c3 or esp32c6}"
  case "$target" in
    esp32)   SFX="";   FAMILY=ESP32 ;;
    esp32s3) SFX=-s3;  FAMILY=ESP32-S3 ;;
    esp32c3) SFX=-c3;  FAMILY=ESP32-C3 ;;
    esp32c6) SFX=-c6;  FAMILY=ESP32-C6 ;;
    *) echo "REFUSING: unsupported TARGET=$target" >&2; exit 1 ;;
  esac
  TARGET="$target"
}

require_explicit_port() {
  : "${PORT:?set PORT to the explicitly identified serial device}"
}

detect_and_match_port() {
  require_explicit_port
  [ -c "$PORT" ] || { echo "REFUSING: PORT is not a character device: $PORT" >&2; exit 1; }
  local chip_cmd chip_raw detected
  esptool chip-id --help >/dev/null 2>&1 && chip_cmd=chip-id || chip_cmd=chip_id
  chip_raw=$(esptool -p "$PORT" "$chip_cmd" 2>&1 \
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
}

build_local() {
  resolve_target "${TARGET:-esp32s3}"
  if [ -f sdkconfig ] && grep -qx "CONFIG_IDF_TARGET=\"$TARGET\"" sdkconfig; then
    scripts/idf-docker.sh idf.py build 2>&1 | tail -15
  else
    scripts/idf-docker.sh idf.py set-target "$TARGET" build 2>&1 | tail -15
  fi
}

flash_local_signed() {
  resolve_target "${TARGET:-}"
  : "${DISPLAY_VERSION:?set DISPLAY_VERSION to the actual compiled display version}"
  : "${BENCH_SIGNING_PUBLIC_KEY_DIGEST_FILE:?set the approved public digest file for the selected key}"
  SIGNED_APP="${SIGNED_APP:-build/tesla-key-esp32.local-signed.bin}"
  [ -f "$SIGNED_APP" ] && [ ! -L "$SIGNED_APP" ] || {
    echo "REFUSING: signed app missing or symlink: $SIGNED_APP (sign separately with standalone espsecure.py first)" >&2
    exit 1
  }
  env -i PATH=/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin \
    LANG=C LC_ALL=C PYTHONDONTWRITEBYTECODE=1 \
    python3 -I -B scripts/check-firmware-artifacts.py --app-only --target "$TARGET" \
    --version "$DISPLAY_VERSION" --app "$SIGNED_APP" --signed-app \
    --expected-public-key-digest "$BENCH_SIGNING_PUBLIC_KEY_DIGEST_FILE" || exit 1
  local signed_size signed_info
  signed_size=$(wc -c < "$SIGNED_APP" | tr -d ' ')
  (( signed_size <= 0x1e8000 )) || {
    echo "REFUSING: signed app is $signed_size bytes, over policy 0x1e8000" >&2; exit 1;
  }
  signed_info=$(esptool image-info "$SIGNED_APP")
  printf '%s\n' "$signed_info"
  printf '%s\n' "$signed_info" | grep -qx "Detected image type: $FAMILY" || {
    echo "REFUSING: signed app target does not match TARGET=$TARGET" >&2; exit 1;
  }
  detect_and_match_port
  python3 scripts/check-bootloader-compat.py --target "$TARGET" --bootloader "${BOOT_IMAGE:?collect the retained bootloader for this board first}" --app "$SIGNED_APP"
  if ! esptool --chip "$TARGET" -p "$PORT" -b 460800 --before default-reset --after no-reset \
      write_flash 0x20000 "$SIGNED_APP"; then
    echo "REFUSING: signed app write failed; otadata was not activated" >&2; exit 1
  fi
  if ! esptool --chip "$TARGET" -p "$PORT" --before no-reset --after hard-reset \
      erase_region 0xf000 0x2000; then
    echo "FLASH INCOMPLETE: app wrote but otadata activation erase failed" >&2; exit 1
  fi
}

flash_pr_preview() {
  resolve_target "${TARGET:-}"
  : "${PR:?set PR to the pull-request number}"
  : "${RUNID:?set RUNID to the successful signed-pr-preview run for this PR}"
  [[ "$PR" =~ ^[1-9][0-9]*$ && "$RUNID" =~ ^[1-9][0-9]*$ ]] || {
    echo "REFUSING: PR and RUNID must be positive integers" >&2; exit 1;
  }
  local pr_json expected_sha expected_art arts art app_info
  pr_json=$(gh api "repos/:owner/:repo/pulls/$PR")
  expected_sha=$(printf '%s' "$pr_json" | jq -r .head.sha)
  [[ "$expected_sha" =~ ^[0-9a-f]{40}$ ]] || {
    echo "REFUSING: current PR head SHA is unavailable or malformed" >&2; exit 1;
  }
  printf '%s' "$pr_json" | jq -e \
    '.state == "open" and .head.repo.full_name == .base.repo.full_name and any(.labels[]; .name == "signed-preview")' >/dev/null || {
    echo "REFUSING: PR is closed, forked or no longer approved for signed preview" >&2; exit 1;
  }
  gh run view "$RUNID" --json workflowName,conclusion \
    | jq -e '.workflowName == "signed-pr-preview" and .conclusion == "success"' >/dev/null || {
    echo "REFUSING: run is not a successful signed-pr-preview" >&2; exit 1;
  }
  EXPECTED_SHA="$expected_sha"
  EXPECTED_ART="tesla-key-esp32-pr${PR}-${EXPECTED_SHA}"
  arts=$(gh api "repos/:owner/:repo/actions/runs/$RUNID/artifacts" \
    --jq ".artifacts[] | select(.expired == false and .name == \"$EXPECTED_ART\") | .name")
  [ "$(printf '%s\n' "$arts" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
    echo "REFUSING: expected exactly one unexpired signed artifact for current PR head $EXPECTED_SHA" >&2; exit 1;
  }
  art=$(printf '%s\n' "$arts" | awk 'NF {print}')
  (
    ci_dir=$(mktemp -d "${TMPDIR:-/tmp}/tesla-pr-artifact.XXXXXX")
    trap 'rm -rf -- "$ci_dir"' EXIT
    gh run download "$RUNID" -n "$art" -D "$ci_dir" || exit 1
    META="$ci_dir/_ci-input/dist/build-metadata.txt"
    [ -f "$META" ] && [ ! -L "$META" ] || { echo "REFUSING: metadata missing/unsafe" >&2; exit 1; }
    [ "$(grep -c '^head_sha=' "$META")" -eq 1 ] \
      && [ "$(sed -n 's/^head_sha=//p' "$META")" = "$EXPECTED_SHA" ] \
      && [ "$(grep -c '^display_version=' "$META")" -eq 1 ] || {
      echo "REFUSING: signed artifact provenance is not the current PR head" >&2; exit 1;
    }
    VERSION=$(sed -n 's/^display_version=//p' "$META")
    [[ "$VERSION" =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)-PR-([1-9][0-9]*)$ ]] \
      && (( ${#VERSION} <= 31 )) \
      && [ "${BASH_REMATCH[4]}" = "$PR" ] || {
      echo "REFUSING: signed artifact display version is not the exact PR preview identity" >&2; exit 1;
    }
    APP="$ci_dir/tesla-key-esp32$SFX.bin"
    [ -f "$APP" ] && [ ! -L "$APP" ] || { echo "REFUSING: signed target app missing/unsafe" >&2; exit 1; }
    [ "$(wc -c < "$APP" | tr -d ' ')" -le $((0x1e8000)) ] || {
      echo "REFUSING: signed preview app exceeds the policy limit" >&2; exit 1;
    }
    python3 scripts/check-firmware-artifacts.py --app-only --target "$TARGET" --version "$VERSION" --app "$APP" --signed-app --expected-public-key-digest scripts/ota-signing-public-key.sha256
    app_info=$(esptool image-info "$APP")
    printf '%s\n' "$app_info"
    printf '%s\n' "$app_info" | grep -qx "Detected image type: $FAMILY" \
      && printf '%s\n' "$app_info" | grep -qx "App version: $VERSION" || {
      echo "REFUSING: signed preview target/version does not match metadata" >&2; exit 1;
    }
    detect_and_match_port
    python3 scripts/check-bootloader-compat.py --target "$TARGET" --bootloader "${BOOT_IMAGE:?collect the retained bootloader for this board first}" --app "$APP"
    if ! esptool --chip "$TARGET" -p "$PORT" -b 460800 --before default-reset --after no-reset \
        write_flash 0x20000 "$APP"; then
      echo "REFUSING: signed preview app write failed; otadata was not activated" >&2; exit 1
    fi
    if ! esptool --chip "$TARGET" -p "$PORT" --before no-reset --after hard-reset \
        erase_region 0xf000 0x2000; then
      echo "FLASH INCOMPLETE: app wrote but otadata activation erase failed" >&2; exit 1
    fi
  )
}

if [ "${FLASH_ESP32_SOURCE_ONLY:-0}" != 1 ]; then
  cd "$(git rev-parse --show-toplevel)"
  case "${1:-}" in
    build-local)      shift; build_local "$@" ;;
    flash-local)      shift; flash_local_signed "$@" ;;
    flash-pr-preview) shift; flash_pr_preview "$@" ;;
    *)
      echo "Usage: $0 {build-local|flash-local|flash-pr-preview}" >&2
      exit 2 ;;
  esac
fi
