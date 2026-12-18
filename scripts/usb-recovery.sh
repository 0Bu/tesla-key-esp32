#!/usr/bin/env bash
# Emergency USB recovery helpers for $usb-recovery (NVS-preserving signed recovery).
# Source with USB_RECOVERY_SOURCE_ONLY=1 to test functions directly.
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

file_sha256() {
  if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | awk '{print $1}'
  else shasum -a 256 "$1" | awk '{print $1}'; fi
}

verify_app_descriptor() {
  local app="${1:-${APP:?set APP}}"
  local app_info
  app_info=$(esptool image-info "$app")
  printf '%s\n' "$app_info"
  printf '%s\n' "$app_info" | grep -qx "Detected image type: $FAMILY" \
    && printf '%s\n' "$app_info" | grep -qx "App version: $VERSION" || {
    echo "REFUSING: signed app target/version does not match metadata" >&2; exit 1;
  }
}

fetch_release() {
  resolve_target "${TARGET:-}"
  : "${RELEASE_TAG:?set RELEASE_TAG explicitly to the stable vX.Y.Z release to recover}"
  [[ "$RELEASE_TAG" =~ ^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$ ]] || {
    echo "REFUSING: release tag is not canonical stable vX.Y.Z" >&2; exit 1;
  }
  VERSION=${RELEASE_TAG#v}
  (( ${#VERSION} <= 31 )) || {
    echo "REFUSING: release version exceeds the 31-byte app descriptor" >&2; exit 1;
  }
  git fetch --tags -q
  SOURCE_SHA=$(git rev-parse "$RELEASE_TAG^{commit}")
  [[ "$SOURCE_SHA" =~ ^[0-9a-f]{40}$ ]] || {
    echo "REFUSING: release source SHA is unavailable" >&2; exit 1;
  }
  SIGNED_ART="tesla-key-esp32-$VERSION-$SOURCE_SHA"
  local run_ids candidate candidate_rows
  run_ids=$(gh run list --workflow build --branch main --commit "$SOURCE_SHA" --event workflow_dispatch --limit 20 \
    --json databaseId,headSha,event,conclusion \
    --jq ".[] | select(.headSha == \"$SOURCE_SHA\" and .event == \"workflow_dispatch\" and .conclusion == \"success\") | .databaseId")
  RUNID=""
  for candidate in $run_ids; do
    candidate_rows=$(gh api "repos/:owner/:repo/actions/runs/$candidate/artifacts" \
      --jq ".artifacts[] | select(.expired == false and .name == \"$SIGNED_ART\") | .name")
    if [ "$(printf '%s\n' "$candidate_rows" | awk 'NF {n++} END {print n+0}')" -eq 1 ]; then
      RUNID=$candidate; break
    fi
  done
  [ -n "$RUNID" ] || {
    echo "REFUSING: release tag has no successful release-dispatch build with an unexpired signed artifact" >&2; exit 1;
  }
  RUN_SHA="$SOURCE_SHA"
  local release_json asset asset_rows expected_size expected_digest actual_digest
  release_json=$(gh api "repos/:owner/:repo/releases/tags/$RELEASE_TAG")
  [ "$(printf '%s' "$release_json" | jq -r .tag_name)" = "$RELEASE_TAG" ] \
    && [ "$(printf '%s' "$release_json" | jq -r .draft)" = false ] || {
    echo "REFUSING: release is missing, draft or has the wrong tag" >&2; exit 1;
  }
  asset="tesla-key-esp32$SFX-$VERSION.bin"
  asset_rows=$(printf '%s' "$release_json" | jq -r --arg n "$asset" \
    '.assets[] | select(.name == $n) | [.name, .size, (.digest // "")] | @tsv')
  [ "$(printf '%s\n' "$asset_rows" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
    echo "REFUSING: expected exactly one release asset named $asset" >&2; exit 1;
  }
  IFS=$'\t' read -r _ expected_size expected_digest <<< "$asset_rows"
  [[ "$expected_size" =~ ^[1-9][0-9]*$ && "$expected_digest" =~ ^sha256:[0-9a-f]{64}$ ]] || {
    echo "REFUSING: release asset lacks an exact size/SHA-256 digest" >&2; exit 1;
  }
  (( expected_size <= 0x1e8000 )) || {
    echo "REFUSING: release app exceeds the signed-app policy limit" >&2; exit 1;
  }
  CI_DIR=$(mktemp -d "${TMPDIR:-/tmp}/tesla-recovery.XXXXXX")
  gh release download "$RELEASE_TAG" -p "$asset" -D "$CI_DIR"
  APP="$CI_DIR/$asset"
  [ -f "$APP" ] && [ ! -L "$APP" ] || { echo "REFUSING: release app missing/unsafe" >&2; exit 1; }
  [ "$(wc -c < "$APP" | tr -d ' ')" = "$expected_size" ] || {
    echo "REFUSING: release app length mismatch" >&2; exit 1;
  }
  actual_digest="sha256:$(file_sha256 "$APP")"
  [ "$actual_digest" = "$expected_digest" ] || {
    echo "REFUSING: release app SHA-256 mismatch" >&2; exit 1;
  }
  (
    prov_dir=$(mktemp -d "${TMPDIR:-/tmp}/tesla-release-provenance.XXXXXX") || exit 1
    trap 'rm -rf -- "$prov_dir"' EXIT
    gh run download "$RUNID" -n "$SIGNED_ART" -D "$prov_dir" || exit 1
    prov_meta="$prov_dir/dist/build-metadata.txt"
    [ -f "$prov_meta" ] && [ ! -L "$prov_meta" ] \
      && [ "$(grep -c '^head_sha=' "$prov_meta")" -eq 1 ] \
      && [ "$(sed -n 's/^head_sha=//p' "$prov_meta")" = "$SOURCE_SHA" ] \
      && [ "$(grep -c '^display_version=' "$prov_meta")" -eq 1 ] \
      && [ "$(sed -n 's/^display_version=//p' "$prov_meta")" = "$VERSION" ] || {
      echo "REFUSING: release source artifact metadata does not match tag SHA/version" >&2; exit 1;
    }
    prov_app="$prov_dir/tesla-key-esp32$SFX.bin"
    [ -f "$prov_app" ] && [ ! -L "$prov_app" ] || {
      echo "REFUSING: source-SHA-bound target app is missing/unsafe" >&2; exit 1;
    }
    prov_digest="sha256:$(file_sha256 "$prov_app")" || exit 1
    [ "$prov_digest" = "$actual_digest" ] || {
      echo "REFUSING: Release bytes differ from the source-SHA-bound signed artifact" >&2; exit 1;
    }
  ) || exit 1
  python3 scripts/check-firmware-artifacts.py --app-only --target "$TARGET" --version "$VERSION" --app "$APP" --signed-app --expected-public-key-digest scripts/ota-signing-public-key.sha256
  verify_app_descriptor "$APP"
  printf 'APP=%s\nVERSION=%s\nRUNID=%s\nRUN_SHA=%s\n' "$APP" "$VERSION" "$RUNID" "$RUN_SHA"
}

fetch_main_artifact() {
  resolve_target "${TARGET:-}"
  : "${RUNID:?set RUNID to a specific successful main build run}"
  [[ "$RUNID" =~ ^[1-9][0-9]*$ ]] || { echo "REFUSING: RUNID must be numeric" >&2; exit 1; }
  local run_json arts
  run_json=$(gh run view "$RUNID" --json headSha,workflowName,headBranch,conclusion,event)
  RUN_SHA=$(printf '%s' "$run_json" | jq -r .headSha)
  [[ "$RUN_SHA" =~ ^[0-9a-f]{40}$ ]] || { echo "REFUSING: malformed run SHA" >&2; exit 1; }
  printf '%s' "$run_json" | jq -e '
    .workflowName == "build" and .headBranch == "main" and .conclusion == "success" and
    (.event == "push" or .event == "workflow_dispatch")
  ' >/dev/null || {
    echo "REFUSING: selected run is not a successful main build" >&2; exit 1;
  }
  arts=$(gh api "repos/:owner/:repo/actions/runs/$RUNID/artifacts" \
    --jq '.artifacts[] | select(.expired == false) | .name' \
    | grep -E "^tesla-key-esp32-(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-[0-9A-Za-z.-]+)?-${RUN_SHA}$" || true)
  [ "$(printf '%s\n' "$arts" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
    echo "REFUSING: expected exactly one unexpired signed main artifact" >&2; exit 1;
  }
  ART=$(printf '%s\n' "$arts" | awk 'NF {print}')
  CI_DIR=$(mktemp -d "${TMPDIR:-/tmp}/tesla-recovery.XXXXXX")
  gh run download "$RUNID" -n "$ART" -D "$CI_DIR"
  META="$CI_DIR/dist/build-metadata.txt"
  [ -f "$META" ] && [ ! -L "$META" ] \
    && [ "$(grep -c '^head_sha=' "$META")" -eq 1 ] \
    && [ "$(sed -n 's/^head_sha=//p' "$META")" = "$RUN_SHA" ] \
    && [ "$(grep -c '^display_version=' "$META")" -eq 1 ] || {
    echo "REFUSING: signed artifact metadata does not match the selected main run SHA" >&2; exit 1;
  }
  VERSION=$(sed -n 's/^display_version=//p' "$META")
  [[ "$VERSION" =~ ^(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-[0-9A-Za-z.-]+)?$ ]] \
    && (( ${#VERSION} <= 31 )) \
    && [ "$ART" = "tesla-key-esp32-$VERSION-$RUN_SHA" ] || {
    echo "REFUSING: signed artifact name is not bound to metadata version and run SHA" >&2; exit 1;
  }
  APP="$CI_DIR/tesla-key-esp32$SFX.bin"
  [ -f "$APP" ] && [ ! -L "$APP" ] || { echo "REFUSING: signed target app is missing or unsafe" >&2; exit 1; }
  [ "$(wc -c < "$APP" | tr -d ' ')" -le $((0x1e8000)) ] || {
    echo "REFUSING: signed target app exceeds the policy limit" >&2; exit 1;
  }
  python3 scripts/check-firmware-artifacts.py --app-only --target "$TARGET" --version "$VERSION" --app "$APP" --signed-app --expected-public-key-digest scripts/ota-signing-public-key.sha256
  verify_app_descriptor "$APP"
  printf 'APP=%s\nVERSION=%s\nRUNID=%s\nRUN_SHA=%s\n' "$APP" "$VERSION" "$RUNID" "$RUN_SHA"
}

fetch_support_images() {
  resolve_target "${TARGET:-}"
  : "${RUNID:?select and validate Option A or B first}"
  : "${RUN_SHA:?select and validate Option A or B first}"
  : "${VERSION:?select and validate Option A or B first}"
  local support_rows support_dir support_meta boot_max boot_info
  support_rows=$(gh api "repos/:owner/:repo/actions/runs/$RUNID/artifacts" \
    --jq '.artifacts[] | select(.expired == false and .name == "firmware-unsigned") | .name')
  [ "$(printf '%s\n' "$support_rows" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
    echo "REFUSING: exact same-run firmware-unsigned support artifact unavailable" >&2; exit 1;
  }
  support_dir=$(mktemp -d "${TMPDIR:-/tmp}/tesla-recovery-support.XXXXXX")
  gh run download "$RUNID" -n firmware-unsigned -D "$support_dir"
  support_meta="$support_dir/dist/build-metadata.txt"
  [ -f "$support_meta" ] && [ ! -L "$support_meta" ] \
    && [ "$(grep -c '^head_sha=' "$support_meta")" -eq 1 ] \
    && [ "$(sed -n 's/^head_sha=//p' "$support_meta")" = "$RUN_SHA" ] \
    && [ "$(grep -c '^display_version=' "$support_meta")" -eq 1 ] \
    && [ "$(sed -n 's/^display_version=//p' "$support_meta")" = "$VERSION" ] || {
    echo "REFUSING: support artifact metadata does not match selected source/version" >&2; exit 1;
  }
  BOOTLOADER="$support_dir/_unsigned/$TARGET/bootloader/bootloader.bin"
  PARTITION_TABLE="$support_dir/_unsigned/$TARGET/partition_table/partition-table.bin"
  [ -f "$BOOTLOADER" ] && [ ! -L "$BOOTLOADER" ] \
    && [ -f "$PARTITION_TABLE" ] && [ ! -L "$PARTITION_TABLE" ] || {
    echo "REFUSING: target support binaries are missing/unsafe" >&2; exit 1;
  }
  BOOT_OFFSET=0x0; boot_max=$((0x8000))
  [ "$TARGET" != esp32 ] || { BOOT_OFFSET=0x1000; boot_max=$((0x7000)); }
  [ "$(wc -c < "$BOOTLOADER" | tr -d ' ')" -le "$boot_max" ] \
    && [ "$(wc -c < "$PARTITION_TABLE" | tr -d ' ')" -le $((0x1000)) ] || {
    echo "REFUSING: support binary exceeds its partition boundary" >&2; exit 1;
  }
  boot_info=$(esptool image-info "$BOOTLOADER")
  printf '%s\n' "$boot_info" | grep -qx "Detected image type: $FAMILY" || {
    echo "REFUSING: support bootloader target mismatch" >&2; exit 1;
  }
  printf 'BOOTLOADER=%s\nPARTITION_TABLE=%s\nBOOT_OFFSET=%s\n' "$BOOTLOADER" "$PARTITION_TABLE" "$BOOT_OFFSET"
}

probe_port() {
  resolve_target "${TARGET:-}"
  : "${PORT:?set PORT to the explicitly identified /dev device; never auto-select}"
  [ -c "$PORT" ] || { echo "REFUSING: PORT is not a character device: $PORT" >&2; exit 1; }
  local chip_cmd chip_raw detected
  esptool chip-id --help >/dev/null 2>&1 && chip_cmd=chip-id || chip_cmd=chip_id
  chip_raw=$(esptool -p "$PORT" "$chip_cmd" 2>&1 \
    | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
    | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
  if [ -z "$chip_raw" ]; then
    chip_raw=$(esptool -p "$PORT" --before no-reset "$chip_cmd" 2>&1 \
      | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
      | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
  fi
  [ -n "$chip_raw" ] || {
    echo "REFUSING: no board answered on explicit PORT=$PORT; check cable or hold BOOT" >&2; exit 1;
  }
  case "$chip_raw" in
    ESP32-S3*) detected=esp32s3 ;;
    ESP32-C3*) detected=esp32c3 ;;
    ESP32-C6*) detected=esp32c6 ;;
    ESP32-D0WD*|ESP32-D2WD*|ESP32-S0WD*|ESP32-U4WDH*|ESP32-PICO-*|ESP32|"ESP32 "*) detected=esp32 ;;
    *) echo "REFUSING: could not identify connected chip (esptool said: '$chip_raw')" >&2; exit 1 ;;
  esac
  [ "$detected" = "$TARGET" ] || {
    echo "REFUSING: connected board is $detected but TARGET=$TARGET" >&2; exit 1;
  }
  echo "Connected: $detected on explicit $PORT (recovering as TARGET=$TARGET)"
}

read_bootloader() {
  resolve_target "${TARGET:-}"
  : "${PORT:?run the explicit-port probe first}"
  local -a reset_args=()
  case "${NO_AUTO_RESET:-0}" in
    0) reset_args=() ;;
    1) reset_args=(--before no-reset --after no-reset) ;;
    *) echo "REFUSING: NO_AUTO_RESET must be 0 or 1" >&2; exit 1 ;;
  esac
  local installed_boot_offset=0x0 installed_boot_len=0x8000 boot_info
  [ "$TARGET" != esp32 ] || { installed_boot_offset=0x1000; installed_boot_len=0x7000; }
  BOOT_IMAGE="$(mktemp -d "${TMPDIR:-/tmp}/tesla-recovery-boot.XXXXXX")/installed-bootloader.bin"
  esptool --chip "$TARGET" -p "$PORT" ${reset_args[@]+"${reset_args[@]}"} \
    read_flash "$installed_boot_offset" "$installed_boot_len" "$BOOT_IMAGE"
  boot_info=$(esptool image-info "$BOOT_IMAGE" 2>/dev/null) || boot_info=""
  printf '%s\n' "$boot_info" | grep -qx "Detected image type: $FAMILY" || {
    echo "REFUSING: the installed bootloader is not a readable $FAMILY image; seek separate step-2 approval" >&2
    exit 1
  }
  printf 'BOOT_IMAGE=%s\n' "$BOOT_IMAGE"
}

check_bootloader() {
  resolve_target "${TARGET:-}"
  : "${APP:?select and validate Option A or B first}"
  : "${PORT:?run the explicit-port probe first}"
  if [ -n "${BOOTLOADER:-}" ]; then
    BOOT_IMAGE="$BOOTLOADER"
    printf 'BOOT_IMAGE=%s\n' "$BOOT_IMAGE"
  else
    read_bootloader
  fi
  python3 scripts/check-bootloader-compat.py --target "$TARGET" --bootloader "$BOOT_IMAGE" --app "$APP"
}

flash_recovery() {
  resolve_target "${TARGET:-}"
  : "${APP:?set APP}"
  : "${PORT:?set PORT}"
  local -a extra_flash_args=() write_args=() activate_args=()
  case "${NO_AUTO_RESET:-0}" in
    0) write_args=(--after no-reset)
       activate_args=(--before no-reset --after hard-reset) ;;
    1) write_args=(--before no-reset --after no-reset)
       activate_args=(--before no-reset --after no-reset) ;;
    *) echo "REFUSING: NO_AUTO_RESET must be 0 or 1" >&2; exit 1 ;;
  esac
  if [ -n "${BOOTLOADER:-}" ] || [ -n "${PARTITION_TABLE:-}" ]; then
    [ -n "${BOOTLOADER:-}" ] && [ -n "${PARTITION_TABLE:-}" ] && [ -n "${BOOT_OFFSET:-}" ] || {
      echo "REFUSING: partial bootloader/partition recovery selection" >&2; exit 1;
    }
    extra_flash_args=("$BOOT_OFFSET" "$BOOTLOADER" 0x8000 "$PARTITION_TABLE")
  fi
  if ! esptool --chip "$TARGET" -p "$PORT" "${write_args[@]}" write_flash \
      ${extra_flash_args[@]+"${extra_flash_args[@]}"} 0x20000 "$APP"; then
    echo "REFUSING: recovery write failed; otadata was not activated" >&2; exit 1
  fi
  if ! esptool --chip "$TARGET" -p "$PORT" "${activate_args[@]}" erase_region 0xf000 0x2000; then
    echo "RECOVERY INCOMPLETE: app wrote but otadata activation erase failed" >&2; exit 1
  fi
}

verify_live() {
  resolve_target "${TARGET:-}"
  : "${DEVICE_IP:?set DEVICE_IP to the recovered board address}"
  : "${VERSION:?set VERSION}"
  recovery_matches() {
    local version_json status_json
    version_json=$(curl --connect-timeout 3 --max-time 5 -fsS \
      "http://$DEVICE_IP/api/proxy/1/version") || return 1
    status_json=$(curl --connect-timeout 3 --max-time 5 -fsS \
      "http://$DEVICE_IP/status") || return 1
    printf '%s' "$version_json" | jq -e --arg v "$VERSION" --arg p "$FAMILY" \
      '.version == ($v + "-esp32") and .platform == $p' >/dev/null \
      && printf '%s' "$status_json" | jq -e --arg v "$VERSION" \
           '.version == $v and .paired == true' >/dev/null
  }
  local verified=0 deadline=$((SECONDS + 60))
  while (( SECONDS < deadline )); do
    if recovery_matches; then verified=1; break; fi
    sleep 2
  done
  [ "$verified" -eq 1 ] || {
    echo "RECOVERY INCOMPLETE: exact version/platform/paired state not reachable within 60 seconds" >&2
    exit 1
  }
  curl -fsS -X POST "http://$DEVICE_IP/ota/check" >/dev/null
  sleep 2
  curl -fsS "http://$DEVICE_IP/ota/status" | jq .
}

if [ "${USB_RECOVERY_SOURCE_ONLY:-0}" != 1 ]; then
  cd "$(git rev-parse --show-toplevel)"
  case "${1:-}" in
    fetch-release)        shift; fetch_release "$@" ;;
    fetch-main-artifact)  shift; fetch_main_artifact "$@" ;;
    fetch-support-images) shift; fetch_support_images "$@" ;;
    probe-port)           shift; probe_port "$@" ;;
    read-bootloader)      shift; read_bootloader "$@" ;;
    check-bootloader)     shift; check_bootloader "$@" ;;
    flash)                shift; flash_recovery "$@" ;;
    verify-live)          shift; verify_live "$@" ;;
    *)
      echo "Usage: $0 {fetch-release|fetch-main-artifact|fetch-support-images|probe-port|read-bootloader|check-bootloader|flash|verify-live}" >&2
      exit 2 ;;
  esac
fi
