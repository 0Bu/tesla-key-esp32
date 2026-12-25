#!/usr/bin/env bash
# Shared target, GitHub-host, file-size, SHA-256, and chip-probe helpers for
# flash-esp32.sh, ship-deliver.sh, usb-recovery.sh, and ota-release-verify.sh.

guard_github_env() {
  case "${GH_HOST:-}" in
    ""|github.com) ;;
    *) echo "REFUSING: inherited GH_HOST targets a foreign GitHub host: $GH_HOST" >&2; exit 1 ;;
  esac
  case "${GH_REPO:-}" in
    ""|0Bu/tesla-key-esp32|github.com/0Bu/tesla-key-esp32) ;;
    *) echo "REFUSING: inherited GH_REPO targets a foreign repository: $GH_REPO" >&2; exit 1 ;;
  esac
}

file_sha256() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum "$1" | awk '{print $1}'
  else
    shasum -a 256 "$1" | awk '{print $1}'
  fi
}

resolve_target() {
  local target="${1:-${TARGET:-}}"
  : "${target:?set TARGET to esp32, esp32s3, esp32c3 or esp32c6}"
  case "$target" in
    esp32)   SFX="";   FAMILY=ESP32;    EXPECTED_BOOT_OFFSET=0x1000; EXPECTED_BOOT_MAX=$((0x7000)) ;;
    esp32s3) SFX=-s3;  FAMILY=ESP32-S3; EXPECTED_BOOT_OFFSET=0x0;    EXPECTED_BOOT_MAX=$((0x8000)) ;;
    esp32c3) SFX=-c3;  FAMILY=ESP32-C3; EXPECTED_BOOT_OFFSET=0x0;    EXPECTED_BOOT_MAX=$((0x8000)) ;;
    esp32c6) SFX=-c6;  FAMILY=ESP32-C6; EXPECTED_BOOT_OFFSET=0x0;    EXPECTED_BOOT_MAX=$((0x8000)) ;;
    *) echo "REFUSING: unsupported TARGET=$target" >&2; exit 1 ;;
  esac
  TARGET="$target"
}

validate_regular_file_size() {
  local path="$1" max_bytes="$2" label="$3" size
  [ -f "$path" ] && [ ! -L "$path" ] || {
    echo "REFUSING: $label is missing or unsafe (symlink): $path" >&2
    exit 1
  }
  size=$(wc -c < "$path" | tr -d ' ')
  (( size <= max_bytes )) || {
    echo "REFUSING: $label ($size bytes) exceeds limit ($max_bytes bytes): $path" >&2
    exit 1
  }
}

# Detect chip on explicit $PORT and verify it matches $TARGET.
# Pass --fallback-no-reset as $1 to retry with --before no-reset if default probe returns empty,
# or pass additional esptool flags after --.
detect_and_match_chip() {
  local fallback_no_reset=0
  if [ "${1:-}" = "--fallback-no-reset" ]; then
    fallback_no_reset=1
    shift
  fi
  local -a extra_args=()
  if [ "${1:-}" = "--" ]; then
    shift
    extra_args=("$@")
  fi
  [ -c "${PORT:-}" ] || { echo "REFUSING: PORT is not a character device: ${PORT:-<unset>}" >&2; exit 1; }
  local chip_cmd chip_raw detected
  esptool chip-id --help >/dev/null 2>&1 && chip_cmd=chip-id || chip_cmd=chip_id
  chip_raw=$(esptool -p "$PORT" ${extra_args[@]+"${extra_args[@]}"} "$chip_cmd" 2>&1 \
    | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
    | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
  if [ -z "$chip_raw" ] && [ "$fallback_no_reset" -eq 1 ]; then
    chip_raw=$(esptool -p "$PORT" --before no-reset "$chip_cmd" 2>&1 \
      | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
      | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
  fi
  [ -n "$chip_raw" ] || {
    echo "REFUSING: no board answered on explicit PORT=$PORT; check cable or hold BOOT" >&2
    exit 1
  }
  case "$chip_raw" in
    ESP32-S3*) detected=esp32s3 ;;
    ESP32-C3*) detected=esp32c3 ;;
    ESP32-C6*) detected=esp32c6 ;;
    ESP32-D0WD*|ESP32-D2WD*|ESP32-S0WD*|ESP32-U4WDH*|ESP32-PICO-*|ESP32|"ESP32 "*) detected=esp32 ;;
    *) echo "REFUSING: could not identify chip on $PORT (esptool said: '$chip_raw')" >&2; exit 1 ;;
  esac
  [ "$detected" = "$TARGET" ] || {
    echo "REFUSING: selected port is $detected, requested target is $TARGET" >&2
    exit 1
  }
}
