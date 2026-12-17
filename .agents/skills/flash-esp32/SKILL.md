---
name: flash-esp32
description: Build tesla-key-esp32 firmware or, only with explicit user approval for the identified board and target, USB-flash a verified signed image (ESP32 / S3 / C3 / C6). Local builds are compile-only until an explicit development signing key is supplied; ordinary unsigned PR artifacts are never flash sources. Every flash preserves NVS and requires unambiguous port/chip verification.
---

Invoke `$flash-esp32`. Read [AGENTS.md](../../../AGENTS.md) first; this workflow grants no
additional authorization. Canonical skills live under `.agents/skills/`; hooks enforce local policy.

# flash-esp32 — build & USB-flash the firmware

Builds the ESP-IDF project in Docker and, only from a verified **signed** app with explicit user
approval, USB-flashes a connected board (`esp32`, `esp32s3`, `esp32c3`, `esp32c6`) from the host.
Set `TARGET` (`esp32s3` default for compile; required explicitly in the local signing and
signed-preview blocks; flash paths refuse mismatched chips). NVS stays untouched, preserving
pairing, private key, VIN, and WiFi. Editing `main/` — including the compiled-in web UI
(`main/www/`: `index.html`, `style.css`, `app.js`, and captive-portal `setup.html`) — does not
authorize hardware access, and local compiles are unsigned
(`CONFIG_SECURE_BOOT_BUILD_SIGNED_BINARIES=n`) and unflashable. For cable-free updates, use
web UI **Firmware → Check for firmware updates** (OTA).

> **Authorization boundary.** A build request authorizes no signing-key use or USB write. A review,
> merge, release, or prior flash authorizes no new flash. Before `write-flash`/`write_flash` or
> `erase-region`/`erase_region`, identify the exact port, detected chip, image provenance, target,
> app offset `0x20000`, and activation erase `otadata@0xf000/0x2000`, then verify the explicit approval.
> `$deploy-bench` carries this approval from the user's direct invocation or from `$deploy` for
> the selected bench, including the bounded preflight reads and USB resets. Reuse that approval.
> Never touch `nvs@0x9000/0x6000`, never use a merged full-flash image, and never read or search for
> the real OTA signing key.

Build with the pinned Docker wrapper; USB delivery runs on the host. Compile is not signing or
flash approval. [Development](../../../docs/DEVELOPMENT.md#delivery) owns the shared build/delivery
contract; the exact artifact/key/port checks below remain mandatory. Run the multi-line blocks
through a scratch script as [Development](../../../docs/DEVELOPMENT.md#running-workflow-shell-blocks)
describes.

Every app-only path below retains the installed bootloader. Establish the
[installed-layout proof](../../../docs/DEVELOPMENT.md#installed-layout-proof) first, then collect a
fresh local `BOOT_IMAGE` for the approved target/port via the
[retained-bootloader preflight](../usb-recovery/SKILL.md#retained-bootloader-compatibility).
If you run that external preflight snippet directly, leave `BOOTLOADER` unset and pass
`APP="$SIGNED_APP"` (local) or `APP`; the flash blocks below invoke
[`scripts/check-bootloader-compat.py`](../../../scripts/check-bootloader-compat.py) directly with
`BOOT_IMAGE` and `--app "$SIGNED_APP"` (local) or `--app "$APP"` (PR preview). Bootloaders
without an esptool-reported ESP-IDF version require an exact reviewed reference match; unknown
metadata, a wrong chip, or an older-IDF app stops before writing (broader recovery needs
separate scope).

## Local tree: compile first; signing is an explicit flash gate

Run from the **repo root** (where `CMakeLists.txt` lives). This command deliberately stops after
the compile; never append a flash of `build/tesla-key-esp32.bin`, because that file is unsigned:

```bash
set -euo pipefail
TARGET=${TARGET:-esp32s3}   # chip being built/flashed
case "$TARGET" in esp32|esp32s3|esp32c3|esp32c6) ;;
  *) echo "REFUSING: unsupported TARGET=$TARGET" >&2; exit 1 ;; esac
# Build via the digest-pinned ESP-IDF image (build/ stays host-owned). Root CMake applies every
# committed tesla-ble patch in lexical order. Reuse sdkconfig only when it names THIS target;
# changing TARGET must run set-target instead of silently rebuilding the previous chip.
if [ -f sdkconfig ] && grep -qx "CONFIG_IDF_TARGET=\"$TARGET\"" sdkconfig; then
  scripts/idf-docker.sh idf.py build 2>&1 | tail -15
else
  scripts/idf-docker.sh idf.py set-target "$TARGET" build 2>&1 | tail -15
fi
```

To flash a local build, the operator must supply an existing RSA-3072 development key (never
auto-generate one — changing keys alters the board's TOFU OTA trust anchor until a CI-signed
image is USB-flashed). Keep the private-key path out of agent scratch scripts; an authorized
agent may use only the standalone `espsecure.py` exception in
[AGENTS.md](../../../AGENTS.md#secrets-and-delivery), while the multi-line block below is
operator-run. Verification checks `DISPLAY_VERSION` against
`BENCH_SIGNING_PUBLIC_KEY_DIGEST_FILE` ([production pin](../../../scripts/ota-signing-public-key.sha256)
for that authority) in a minimal env without reopening the PEM.

```bash
set -euo pipefail
: "${TARGET:?set TARGET to the target the compile block built}"
: "${DEV_SIGNING_KEY_FILE:?set DEV_SIGNING_KEY_FILE to an explicit RSA-3072 development key}"
: "${DISPLAY_VERSION:?set DISPLAY_VERSION to the actual compiled display version}"
: "${BENCH_SIGNING_PUBLIC_KEY_DIGEST_FILE:?set the approved public digest file for the selected key}"
[ -f "$DEV_SIGNING_KEY_FILE" ] && [ ! -L "$DEV_SIGNING_KEY_FILE" ] || {
  echo "REFUSING: signing key is missing, non-regular or a symlink" >&2; exit 1;
}
[ -f build/tesla-key-esp32.bin ] && [ ! -L build/tesla-key-esp32.bin ] || {
  echo "REFUSING: unsigned build input is missing or unsafe" >&2; exit 1;
}
SIGNED_APP=build/tesla-key-esp32.local-signed.bin
[ ! -L "$SIGNED_APP" ] || { echo "REFUSING: signed output path is a symlink" >&2; exit 1; }
espsecure.py sign_data --version 2 --keyfile "$DEV_SIGNING_KEY_FILE" \
  --output "$SIGNED_APP" build/tesla-key-esp32.bin
env -i PATH=/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin \
  LANG=C LC_ALL=C PYTHONDONTWRITEBYTECODE=1 \
  python3 -I -B scripts/check-firmware-artifacts.py --app-only --target "$TARGET" \
  --version "$DISPLAY_VERSION" --app "$SIGNED_APP" --signed-app \
  --expected-public-key-digest "$BENCH_SIGNING_PUBLIC_KEY_DIGEST_FILE" || exit 1
SIGNED_SIZE=$(wc -c < "$SIGNED_APP" | tr -d ' ')
(( SIGNED_SIZE <= 0x1e8000 )) || {
  echo "REFUSING: signed app is $SIGNED_SIZE bytes, over policy 0x1e8000" >&2; exit 1;
}
case "$TARGET" in esp32) FAMILY=ESP32 ;; esp32s3) FAMILY=ESP32-S3 ;;
  esp32c3) FAMILY=ESP32-C3 ;; esp32c6) FAMILY=ESP32-C6 ;;
  *) echo "REFUSING: unsupported TARGET=$TARGET" >&2; exit 1 ;; esac
SIGNED_INFO=$(esptool image-info "$SIGNED_APP")
printf '%s\n' "$SIGNED_INFO"
printf '%s\n' "$SIGNED_INFO" | grep -qx "Detected image type: $FAMILY" || {
  echo "REFUSING: signed app target does not match TARGET=$TARGET" >&2; exit 1;
}

# Flash from the HOST (Docker cannot reach USB). App-only write + otadata erase preserves the
# existing bootloader, partition table and nvs@0x9000; otadata is changed LAST as activation.
: "${PORT:?set PORT to the explicitly identified serial device}"
# Detect the chip on the chosen port and refuse a target mismatch before writing.
esptool chip-id --help >/dev/null 2>&1 && CHIP_CMD=chip-id || CHIP_CMD=chip_id
CHIP_RAW=$(esptool -p "$PORT" "$CHIP_CMD" 2>&1 \
  | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
  | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
case "$CHIP_RAW" in ESP32-S3*) DETECTED=esp32s3 ;; ESP32-C3*) DETECTED=esp32c3 ;;
  ESP32-C6*) DETECTED=esp32c6 ;; ESP32-D0WD*|ESP32-D2WD*|ESP32-S0WD*|ESP32-U4WDH*|ESP32-PICO-*|ESP32|"ESP32 "*) DETECTED=esp32 ;;
  *) echo "REFUSING: could not identify chip on $PORT" >&2; exit 1 ;; esac
[ "$DETECTED" = "$TARGET" ] || {
  echo "REFUSING: selected port is $DETECTED, requested target is $TARGET" >&2; exit 1;
}
python3 scripts/check-bootloader-compat.py --target "$TARGET" --bootloader "${BOOT_IMAGE:?collect the retained bootloader for this board first}" --app "$SIGNED_APP"
if ! esptool --chip "$TARGET" -p "$PORT" -b 460800 --before default-reset --after no-reset \
    write-flash 0x20000 "$SIGNED_APP"; then
  echo "REFUSING: signed app write failed; otadata was not activated" >&2; exit 1
fi
if ! esptool --chip "$TARGET" -p "$PORT" --before no-reset --after hard-reset \
    erase-region 0xf000 0x2000; then
  echo "FLASH INCOMPLETE: app wrote but otadata activation erase failed" >&2; exit 1
fi
```

Bind `PORT` to the identified physical board before flashing; see
[Picking the right serial port](#picking-the-right-serial-port) for macOS/Linux port names and host `esptool` setup.

**Success looks like:** `Hash of data verified.` for the app write, then
`Flash memory region erased successfully …` for the otadata erase and
`Hard resetting via RTS pin...`. The app image lands at `0x20000` (dual-OTA layout). After reset
the device rejoins WiFi in a few seconds; reload the board's IP address to see UI changes (every
board requests the same mDNS name, so `tesla-key-esp32.local` can reach another board).

> ⚠️ **Unsigned local builds boot-loop (`abort()` before `app_main`).** With
> `CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT` in `sdkconfig.defaults`, an unsigned image
> flashes (`Hash of data verified.`) then fails `check_signature_on_update_check` on every
> target. Never flash `firmware-unsigned`; use the local signing gate above (sets a dev TOFU
> trust anchor) or `signed-pr-preview` below. See
> [Security](../../../docs/SECURITY.md#signed-ota-images).

## Flashing a specific PR / branch onto a real board (use the *signed* CI artifact)

To test a PR/branch on a physical board, **do not USB-flash the local `scripts/idf-docker.sh`
build or the preview producer's `firmware-unsigned` artifact.** The real-key path is opt-in: a maintainer
adds `signed-preview`, the default-branch `signed-pr-preview` workflow validates the same-repo PR,
waits for `firmware-signing` Environment approval, and uploads a signed artifact. If that workflow
did not complete successfully, **stop**; there is no signed PR image to flash.

```bash
set -euo pipefail
: "${TARGET:?set TARGET to esp32, esp32s3, esp32c3 or esp32c6}"
: "${PR:?set PR to the pull-request number}"
: "${RUNID:?set RUNID to the successful signed-pr-preview run for this PR}"
[[ "$PR" =~ ^[1-9][0-9]*$ && "$RUNID" =~ ^[1-9][0-9]*$ ]] || {
  echo "REFUSING: PR and RUNID must be positive integers" >&2; exit 1;
}
PR_JSON=$(gh api "repos/:owner/:repo/pulls/$PR")
EXPECTED_SHA=$(printf '%s' "$PR_JSON" | jq -r .head.sha)
[[ "$EXPECTED_SHA" =~ ^[0-9a-f]{40}$ ]] || {
  echo "REFUSING: current PR head SHA is unavailable or malformed" >&2; exit 1;
}
printf '%s' "$PR_JSON" | jq -e \
  '.state == "open" and .head.repo.full_name == .base.repo.full_name and any(.labels[]; .name == "signed-preview")' >/dev/null || {
  echo "REFUSING: PR is closed, forked or no longer approved for signed preview" >&2; exit 1;
}
gh run view "$RUNID" --json workflowName,conclusion \
  | jq -e '.workflowName == "signed-pr-preview" and .conclusion == "success"' >/dev/null || {
  echo "REFUSING: run is not a successful signed-pr-preview" >&2; exit 1;
}

# Select the one exact signed-preview artifact for this PR and current full head SHA; ambiguity or
# absence is a hard stop. The display version is metadata, not artifact-name authority.
EXPECTED_ART="tesla-key-esp32-pr${PR}-${EXPECTED_SHA}"
ARTS=$(gh api "repos/:owner/:repo/actions/runs/$RUNID/artifacts" \
  --jq ".artifacts[] | select(.expired == false and .name == \"$EXPECTED_ART\") | .name")
[ "$(printf '%s\n' "$ARTS" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
  echo "REFUSING: expected exactly one unexpired signed artifact for current PR head $EXPECTED_SHA" >&2; exit 1;
}
ART=$(printf '%s\n' "$ARTS" | awk 'NF {print}')
CI_DIR=$(mktemp -d "${TMPDIR:-/tmp}/tesla-pr-artifact.XXXXXX")
gh run download "$RUNID" -n "$ART" -D "$CI_DIR"

# Bind downloaded bytes to the current PR head, not merely to a plausible artifact name.
META="$CI_DIR/_ci-input/dist/build-metadata.txt"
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
case "$TARGET" in esp32) SFX=""; FAMILY=ESP32 ;; esp32s3) SFX=-s3; FAMILY=ESP32-S3 ;;
  esp32c3) SFX=-c3; FAMILY=ESP32-C3 ;; esp32c6) SFX=-c6; FAMILY=ESP32-C6 ;;
  *) echo "REFUSING: unsupported TARGET=$TARGET" >&2; exit 1 ;; esac
APP="$CI_DIR/tesla-key-esp32$SFX.bin"
[ -f "$APP" ] && [ ! -L "$APP" ] || { echo "REFUSING: signed target app missing/unsafe" >&2; exit 1; }
[ "$(wc -c < "$APP" | tr -d ' ')" -le $((0x1e8000)) ] || {
  echo "REFUSING: signed preview app exceeds the policy limit" >&2; exit 1;
}
python3 scripts/check-firmware-artifacts.py --app-only --target "$TARGET" --version "$VERSION" --app "$APP" --signed-app --expected-public-key-digest scripts/ota-signing-public-key.sha256
APP_INFO=$(esptool image-info "$APP")
printf '%s\n' "$APP_INFO"
printf '%s\n' "$APP_INFO" | grep -qx "Detected image type: $FAMILY" \
  && printf '%s\n' "$APP_INFO" | grep -qx "App version: $VERSION" || {
  echo "REFUSING: signed preview target/version does not match metadata" >&2; exit 1;
}
# The suffix map is owned by scripts/ci-sign-artifacts.sh and mirrored by build-pages.sh,
# main/ota_update.cpp and main/logic/target.hpp.

# Flash only the signed app, then erase otadata as the final activation step. This requires an
# already-installed project bootloader/partition table; use the Web Serial installer for a
# blank board. Bootloader, partition table and nvs@0x9000 remain untouched here.
: "${PORT:?detect and set the intended serial PORT first}"
# Detect the chip on the chosen port and refuse a target mismatch before writing.
esptool chip-id --help >/dev/null 2>&1 && CHIP_CMD=chip-id || CHIP_CMD=chip_id
CHIP_RAW=$(esptool -p "$PORT" "$CHIP_CMD" 2>&1 \
  | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
  | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
case "$CHIP_RAW" in ESP32-S3*) DETECTED=esp32s3 ;; ESP32-C3*) DETECTED=esp32c3 ;;
  ESP32-C6*) DETECTED=esp32c6 ;; ESP32-D0WD*|ESP32-D2WD*|ESP32-S0WD*|ESP32-U4WDH*|ESP32-PICO-*|ESP32|"ESP32 "*) DETECTED=esp32 ;;
  *) echo "REFUSING: could not identify chip on $PORT" >&2; exit 1 ;; esac
[ "$DETECTED" = "$TARGET" ] || {
  echo "REFUSING: selected port is $DETECTED, requested target is $TARGET" >&2; exit 1;
}
python3 scripts/check-bootloader-compat.py --target "$TARGET" --bootloader "${BOOT_IMAGE:?collect the retained bootloader for this board first}" --app "$APP"
if ! esptool --chip "$TARGET" -p "$PORT" -b 460800 --before default-reset --after no-reset \
    write-flash 0x20000 "$APP"; then
  echo "REFUSING: signed preview app write failed; otadata was not activated" >&2; exit 1
fi
if ! esptool --chip "$TARGET" -p "$PORT" --before no-reset --after hard-reset \
    erase-region 0xf000 0x2000; then
  echo "FLASH INCOMPLETE: app wrote but otadata activation erase failed" >&2; exit 1
fi
```

- **Bonus:** the signed preview carries its **CI-stamped version** (`X.Y.Z-PR-<N>`, where
  `scripts/select-release-version.sh` chooses `X.Y.Z`; checked against its metadata above), whereas
  a local build reports only the `version.txt` **floor** (`cat version.txt`).
- **Never flash `tesla-key-esp32<sfx>-<ver>-merged.bin`** to preserve NVS — the merged image is a
  single full-flash blob spanning `0x0` and **wipes `nvs@0x9000`** (forces a full re-pair).

## Picking the right serial port

Boards may expose native USB, a UART bridge, or both. Examples are interface descriptions,
not a board-selection rule:

| Host / node (example) | USB product / bridge | What it is |
|---|---|---|
| macOS `/dev/cu.usbmodem<SERIAL>` | USB Single Serial (WCH) | UART bridge |
| macOS `/dev/cu.usbmodem<NNNN>` | USB JTAG/serial debug unit | S3/C3/C6 native USB |
| macOS `/dev/cu.usbserial-*` | Classic ESP32 USB-UART bridge | UART bridge |
| Linux `/dev/ttyACM*` / `/dev/ttyUSB*` | Native USB or WCH / CP210x / CH340 | `ioreg` & `/dev/cu.*` are macOS-only; install `esptool` via `pipx install esptool` |

The exact node name is device/cable-specific. Collect the passive USB parent/interface mapping
using [$deploy-bench](../deploy-bench/SKILL.md#2-find-the-physical-bench-without-probing-every-board),
bind the intended board's physical identity, and set one explicit `PORT` before any serial probe.

Either interface can be valid. Stop if the intended board remains ambiguous; never select by
bridge preference, drop `-p "$PORT"`, or accept esptool's first auto-detected responder.

## Notes & gotchas

- **No local IDF** — every `idf.py` step goes through `scripts/idf-docker.sh`, which uses the
  `ghcr.io/0bu/idf` image (verbatim multi-arch mirror of `espressif/idf`) pinned by
  `esp-idf-toolchain.txt` through `scripts/idf-version.sh`; CI reads that same contract. The
  mounted `build/` dir persists on the host, so
  Docker builds stay incremental. Run `idf.py` ad-hoc the same way, e.g.
  `scripts/idf-docker.sh idf.py size`.
- **Don't run a serial monitor in an automated session** — it never returns and hangs the
  turn. Flash without it. `idf.py monitor` isn't available on the host; for serial logs use a
  host terminal: `screen /dev/cu.usbmodemXXXX 115200` (exit `Ctrl-A` then `K`), or
  `pipx install esp-idf-monitor` → `esp-idf-monitor -p <PORT>`.
- **First build only** is slow (managed_components fetch + full compile). A `build/` dir
  already present means subsequent flashes are incremental and fast.
- **NVS is preserved** — writes hit only `app@0x20000` and `otadata@0xf000/0x2000`, never
  `nvs@0x9000/0x6000`. For an NVS wipe, hand off to the global `$nvs-backup`/`$nvs-delete`
  workflow (do not create a project copy).
- **Artifacts are host-owned** thanks to `-u $(id -u):$(id -g)` — no root-owned files in the
  worktree. `build/`, `managed_components/`, `sdkconfig` are all gitignored.

## After flashing

To confirm the live device is healthy (paired, BLE up, no evcc timeouts), propose the
global `$tesla-key-e2e-evcc` skill and obtain its separate explicit live-test approval.
