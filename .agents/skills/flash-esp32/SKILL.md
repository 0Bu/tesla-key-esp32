---
name: flash-esp32
description: Build local tesla-key-esp32 firmware with pinned Docker ESP-IDF or download a provenance-bound signed-pr-preview artifact, verify signing and bootloader compatibility, and perform an explicitly authorized app-only USB flash (preserving bootloader, partition table, and NVS).
---

Invoke `$flash-esp32`. Read [AGENTS.md](../../../AGENTS.md) first; no extra authorization is implied.

# flash-esp32 — build & USB-flash the firmware

Builds with pinned Docker ESP-IDF (`scripts/idf-docker.sh`) and performs NVS-preserving app-only USB flashes (`ota_0@0x20000` + erase `otadata@0xf000/0x2000`) via [`scripts/flash-esp32.sh`](../../../scripts/flash-esp32.sh).

> **Hard authorization boundary.** Obtain explicit user approval for the exact board, serial `PORT`, `TARGET`, signing authority, and USB write before probing or flashing. Never flash unsigned `build/tesla-key-esp32.bin` (boot-loops under `CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT`; see [Security](../../../docs/SECURITY.md#signed-ota-images)) or `*-merged.bin` (wipes `nvs@0x9000`). Complete [installed-layout proof](../../../docs/DEVELOPMENT.md#installed-layout-proof) and collect `BOOT_IMAGE` via `TARGET=<target> PORT=<dev> scripts/usb-recovery.sh read-bootloader` (per [retained-bootloader preflight](../usb-recovery/SKILL.md#retained-bootloader-compatibility)) before `flash-local` or `flash-pr-preview` (`flash-esp32.sh` verifies `APP` against `BOOT_IMAGE` before writing).

## 1. Local tree: compile first; signing is an explicit flash gate

Compile only (safe without USB):

```bash
TARGET=<esp32|esp32s3|esp32c3|esp32c6> scripts/flash-esp32.sh build-local
```

To flash a local build, the operator must supply an existing RSA-3072 development key (`DEV_SIGNING_KEY_FILE` — never auto-generate one; changing keys alters the board's TOFU OTA trust anchor). Sign with the standalone unchained `espsecure.py` command (never wrap a private-key path inside a helper script):

```bash
espsecure.py sign_data --version 2 --keyfile "$DEV_SIGNING_KEY_FILE" --output build/tesla-key-esp32.local-signed.bin build/tesla-key-esp32.bin
```

Then verify signature, size (`<= 0x1e8000`), chip match, bootloader compatibility, and flash app-only + activate `otadata`:

```bash
TARGET=<target> DISPLAY_VERSION=<ver> BENCH_SIGNING_PUBLIC_KEY_DIGEST_FILE=<digest-file> \
  PORT=<dev> BOOT_IMAGE=<boot> scripts/flash-esp32.sh flash-local
```

## 2. Flashing a specific PR / branch (signed CI preview artifact)

Requires a completed `signed-pr-preview` run on an open same-repo PR carrying label `signed-preview` (never flash `firmware-unsigned`):

```bash
TARGET=<target> PR=<num> RUNID=<run-id> PORT=<dev> BOOT_IMAGE=<boot> scripts/flash-esp32.sh flash-pr-preview
```

Binds artifact name `tesla-key-esp32-pr<PR>-<40-hex-head-SHA>`, metadata `display_version` (`<= 31` bytes), production signing pin (`scripts/ota-signing-public-key.sha256`), ESP descriptor, connected chip, and bootloader compatibility before writing `0x20000` and erasing `0xf000/0x2000`.

## Picking the right serial port

| Host / node (example) | USB product / bridge | Interface |
|---|---|---|
| macOS `/dev/cu.usbmodem<SERIAL>` | USB Single Serial (WCH) | UART bridge |
| macOS `/dev/cu.usbmodem<NNNN>` | USB JTAG/serial debug unit | S3/C3/C6 native USB |
| macOS `/dev/cu.usbserial-*` | Classic ESP32 USB-UART bridge | UART bridge |
| Linux `/dev/ttyACM*` / `/dev/ttyUSB*` | Native USB or WCH / CP210x / CH340 | Host `esptool` via `pipx install esptool` |

Collect the passive USB parent/interface mapping via [`$deploy-bench`](../deploy-bench/SKILL.md#2-find-the-physical-bench-without-probing-every-board) and set one explicit `PORT`. Never drop `-p "$PORT"` or auto-pick the first responder.

## Notes

- Every `idf.py` step uses `scripts/idf-docker.sh` (`esp-idf-toolchain.txt` pin; host-owned `build/`).
- Never run a serial monitor in an automated session (it blocks indefinitely).
- NVS is preserved (`0x9000/0x6000` untouched); for NVS backup/restore/erase use the global `$tesla-key-nvs` skill.
- For post-flash live BLE/evcc verification, propose the global `$tesla-key-e2e-evcc` skill with separate explicit approval.
