---
name: usb-recovery
description: Recover a tesla-key-esp32 board that is boot-looping, refusing OTA with a confirmed signing-authority mismatch, or otherwise unreachable over WiFi by USB-flashing a published, provenance-verified CI-signed image to ota_0 and erasing otadata while preserving NVS (WiFi, VIN, pairing, sessions). Requires explicit user authorization for the target board, port, and write ranges, and separate explicit approval before any live HTTP/OTA verification.
---

Invoke `$usb-recovery`. Read [AGENTS.md](../../../AGENTS.md) first; no extra authorization is implied.

# usb-recovery — no-build emergency reflash of a bricked / OTA-refusing board

No-build recovery via [`scripts/usb-recovery.sh`](../../../scripts/usb-recovery.sh) using only a published, provenance-bound **CI-signed** image (`ota_0@0x20000` + erase `otadata@0xf000/0x2000`), leaving `nvs@0x9000/0x6000` untouched.

> **Hard authorization boundaries.** Obtain explicit user approval for the exact board, serial `PORT`, `TARGET`, signed artifact, and write ranges before touching USB. Never flash `*-merged.bin` (overwrites `nvs@0x9000`), unsigned local builds, or Pages copies. For builds/previews use [`$flash-esp32`](../flash-esp32/SKILL.md); for merge/main delivery use [`$ship`](../ship/SKILL.md); [`$deploy-bench`](../deploy-bench/SKILL.md) reuses steps 1 and 3.
>
> **Separate live-device boundary.** The USB-write approval does not authorize live verification. Before any HTTP request, obtain separate explicit user approval for the exact recovered device/IP and the named HTTP methods and endpoints. `POST /ota/check` is state-changing and must be named explicitly in that live approval.

## Partition map ([`partitions.csv`](../../../partitions.csv))

- `bootloader` (`0x1000` esp32 / `0x0` s3/c3/c6) & `partition_table` (`0x8000`) — untouched unless step 2 is separately approved.
- `nvs` (`0x9000`, `0x6000`) — **never written** (preserves WiFi, VIN, private key, BLE sessions).
- `otadata` (`0xf000`, `0x2000`) — **erased last** so bootloader selects `ota_0`.
- `ota_0` (`0x20000`, `0x1f0000`) — **written** with the verified CI-signed app.

## 1. Get the published, SIGNED image (never a local `build/*.bin`)

Both subcommands verify the production signing pin via [`scripts/check-firmware-artifacts.py`](../../../scripts/check-firmware-artifacts.py) and confirm the ESP image descriptor (`FAMILY` + `VERSION`):

- **Option A — exact canonical stable Release tag** (cross-checked byte-for-byte against its `workflow_dispatch` signed artifact):
  ```bash
  TARGET=<esp32|esp32s3|esp32c3|esp32c6> RELEASE_TAG=vX.Y.Z scripts/usb-recovery.sh fetch-release
  ```
- **Option B — exact signed artifact from a specific successful main `build` run**:
  ```bash
  TARGET=<esp32|esp32s3|esp32c3|esp32c6> RUNID=<run-id> scripts/usb-recovery.sh fetch-main-artifact
  ```

Stop if neither passes every check — there is no Pages fallback (see [`docs/SECURITY.md`](../../../docs/SECURITY.md)).

## 2. Optional bootloader / partition-table restore (separate explicit approval only)

Only if serial output proves the bootloader or partition table itself is damaged, obtain a second explicit approval for the extra offsets and fetch the same-run `firmware-unsigned` support binaries (still never `nvs@0x9000`):

```bash
TARGET=<target> RUNID=<run-id> RUN_SHA=<40-hex> VERSION=<ver> scripts/usb-recovery.sh fetch-support-images
```

## 3. Recovery flash — signed app + erase otadata (NVS preserved)

Identify the exact board `PORT` passively via [`$deploy-bench`](../deploy-bench/SKILL.md#2-find-the-physical-bench-without-probing-every-board) (never auto-select), then probe and verify chip match:

```bash
TARGET=<target> PORT=<dev> scripts/usb-recovery.sh probe-port
```

### Retained-bootloader compatibility

Complete [installed-layout proof](../../../docs/DEVELOPMENT.md#installed-layout-proof) first. To collect `BOOT_IMAGE` alone (e.g. before `flash-esp32.sh flash-pr-preview` downloads `APP`), run `TARGET=<target> PORT=<dev> NO_AUTO_RESET=0 scripts/usb-recovery.sh read-bootloader`. Verify the retained (or step-2) bootloader against [`scripts/check-bootloader-compat.py`](../../../scripts/check-bootloader-compat.py) and [`scripts/bootloader-references.json`](../../../scripts/bootloader-references.json) (`NO_AUTO_RESET=1` for no-auto-reset boards with BOOT held):

```bash
TARGET=<target> PORT=<dev> APP=<signed-app> NO_AUTO_RESET=0 scripts/usb-recovery.sh check-bootloader
```

Flash the verified signed app to `0x20000` and erase `otadata@0xf000/0x2000` last (pass `BOOTLOADER`, `PARTITION_TABLE`, `BOOT_OFFSET` only if step 2 was separately approved; set `NO_AUTO_RESET=1` on no-auto-reset boards, then release BOOT and replug):

```bash
TARGET=<target> PORT=<dev> APP=<signed-app> NO_AUTO_RESET=0 scripts/usb-recovery.sh flash
```

## 4. Verify — the board is recovered only when it says so

Do not run this section merely because the USB recovery was approved. If that approval is absent, stop after the verified USB write and report that live recovery acceptance remains pending.

Only after obtaining separate explicit user approval for the exact `DEVICE_IP` and endpoints (`GET /api/proxy/1/version`, `GET /status`, `GET /ota/status`, and state-changing `POST /ota/check`):

```bash
TARGET=<target> DEVICE_IP=<ip> VERSION=<ver> scripts/usb-recovery.sh verify-live
```

`verify-live` requires `.paired == true` in `/status` (an unpaired board fails `verify-live` even when HTTP is healthy), and `paired:true` shows VCSEC-session presence only (not full NVS integrity or a live vehicle handshake). For full BLE/evcc health, propose the global `$tesla-key-e2e-evcc` skill with separate approval.
