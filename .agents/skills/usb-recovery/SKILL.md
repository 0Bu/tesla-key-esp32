---
name: usb-recovery
description: Emergency no-build USB recovery using an already-published, provenance-verified signed CI image. Run only after explicit user approval for the exact board, port, target, app write, and otadata erase. Live HTTP verification is a separate approval boundary. The minimal flow preserves secret NVS at 0x9000/0x6000; NVS wipe, merged images, and broader bootloader/partition recovery are outside this authorization unless separately and explicitly approved.
---

Invoke `$usb-recovery`. Read [AGENTS.md](../../../AGENTS.md) first; this workflow grants no
additional authorization. Canonical skills live under `.agents/skills/`; hooks enforce local policy.

# usb-recovery — no-build emergency reflash of a bricked / OTA-refusing board

Last-resort recovery for a board that won't OTA or recover via normal reflash. It builds
**nothing** — it USB-writes an *already-published, signed* CI image to `ota_0@0x20000` and erases
`otadata@0xf000/0x2000`, leaving `nvs@0x9000` untouched so pairing, private key, VIN, and WiFi
survive. Typical causes are an unsigned-app boot loop or a verified signing-authority mismatch
(`download or image validation failed` alone does not prove key mismatch; rule out transport,
chip/revision, and corruption first).

When `$deploy-bench` delegates steps 1 and 3 (directly or via `$deploy`), reuse its board-specific
bounded preflight/read/reset, app/otadata write, and passive HTTP acceptance approvals; all
artifact, layout, NVS, and failure-stop checks remain mandatory.

> **Destructive recovery boundary.** Diagnosis or review does not authorize a USB write. Before
> writing, identify the exact board/port/chip, target, signed image provenance, and minimal write
> set (`app@0x20000` + `otadata@0xf000/0x2000` erase), then obtain explicit user approval. Never
> write, erase, dump, print, archive, or upload `nvs@0x9000/0x6000` (secret WiFi, VIN, MQTT,
> vehicle key, and BLE sessions). Bootloader/partition-table recovery requires a second explicit
> approval after evidence of damage.
> The USB-write approval does not authorize live verification.
> Before any HTTP request, obtain separate explicit user approval for the exact recovered device/IP and the named HTTP methods and endpoints.
> `POST /ota/check` is state-changing and must be named explicitly in that live approval.

> ### Which path do I need?
> - **OTA still works** (`/ota/check` → `offer_id` → `/ota/update?offer=...`) → use OTA or
>   [`$ship`](../ship/SKILL.md), not this skill.
> - **Boots old version and refuses OTA** (`download or image validation failed`, transport ruled
>   out) or **dead / boot-looping** → **this skill**.
> - **Wipe pairing too** → stop and hand off to the global `$nvs-backup`/`$nvs-delete` workflow with
>   separate explicit authorization (no project copy or whole-flash erase shortcut).

For builds/previews use [`$flash-esp32`](../flash-esp32/SKILL.md); for merge/main delivery use
[`$ship`](../ship/SKILL.md); [`$deploy-bench`](../deploy-bench/SKILL.md) reuses steps 1 and 3.
Run these stateful blocks through a scratch script as
[Development](../../../docs/DEVELOPMENT.md#running-workflow-shell-blocks) describes.

## Host prerequisites

`esptool` runs on the **host** (`brew install esptool`; Docker on macOS has no USB passthrough, and
macOS lacks `timeout`). Identify the physical port in step 3 via
[`$deploy-bench`](../deploy-bench/SKILL.md#2-find-the-physical-bench-without-probing-every-board)
before probing.

## Partition map (from [`partitions.csv`](../../../partitions.csv)) — what recovery touches

| Region          | Offset                         | Size      | Recovery action                                   |
|-----------------|--------------------------------|-----------|---------------------------------------------------|
| bootloader      | `0x1000` esp32 / `0x0` s3·c3·c6 | —         | leave alone (never signature-checked); rewrite only if also damaged; read in step 3 when retained, because its ESP-IDF version bounds the app |
| partition-table | `0x8000`                       | —         | leave alone; rewrite only if also damaged         |
| **nvs**         | `0x9000`                       | `0x6000`  | **NEVER touch** — holds pairing / key / VIN / WiFi |
| **otadata**     | `0xf000`                       | `0x2000`  | **ERASE** — a blank `otadata` cleanly boots `ota_0` |
| phy_init        | `0x11000`                      | `0x1000`  | leave alone                                       |
| coredump        | `0x12000`                      | `0xc000`  | leave alone (absent on tables older than it)      |
| **ota_0 (app)** | `0x20000`                      | `0x1f0000`| **write the signed app here**                     |
| ota_1           | `0x210000`                     | `0x1f0000`| leave alone                                       |

> ⚠️ **Never flash `tesla-key-esp32<sfx>-<ver>-merged.bin` for a recovery-with-pairing** — it
> spans `0x0`, **overwrites `nvs@0x9000`**, and forces a full NFC re-pair.

## 1. Get the published, SIGNED image (never a local `build/*.bin`)

Pick the target (`""` / `-s3` / `-c3` / `-c6`, matching
[`ci-sign-artifacts.sh`](../../../scripts/ci-sign-artifacts.sh) and [`main/ota_update.cpp`](../../../main/ota_update.cpp));
both options below verify signatures against the production pin via
[`scripts/check-firmware-artifacts.py`](../../../scripts/check-firmware-artifacts.py):

```bash
set -euo pipefail
: "${TARGET:?set TARGET to esp32, esp32s3, esp32c3 or esp32c6}"
case "$TARGET" in
  esp32)   SFX=""; FAMILY=ESP32 ;;  esp32s3) SFX=-s3; FAMILY=ESP32-S3 ;;
  esp32c3) SFX=-c3; FAMILY=ESP32-C3 ;; esp32c6) SFX=-c6; FAMILY=ESP32-C6 ;;
  *) echo "REFUSING: unsupported TARGET=$TARGET" >&2; exit 1 ;;
esac
```

**Option A — exact GitHub Release asset, cross-checked against its signed main artifact.** Require
an explicit release tag; bind it to the successful main `workflow_dispatch` build (`release: true`)
that produced that stable Release — a main push run only publishes the Dev channel and never
carries the stable `X.Y.Z` artifact — select exactly the versioned target asset, verify GitHub's recorded length/SHA-256, then require byte identity with
the source-SHA-bound signed Actions artifact. Both create and verified reuse runs produce that
artifact; reuse performs no signing or Release mutation/re-upload and accepts only RSA-PSS-valid
apps matching the production-authority pin. A mutable Release asset alone is not provenance:

```bash
set -euo pipefail
: "${TARGET:?run the target-selection block first}"
: "${FAMILY:?run the target-selection block first}"
[ "${SFX+x}" = x ] || { echo "REFUSING: image suffix is unset" >&2; exit 1; }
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
RUN_IDS=$(gh run list --workflow build --branch main --commit "$SOURCE_SHA" --event workflow_dispatch --limit 20 \
  --json databaseId,headSha,event,conclusion \
  --jq ".[] | select(.headSha == \"$SOURCE_SHA\" and .event == \"workflow_dispatch\" and .conclusion == \"success\") | .databaseId")
# A same-SHA retry that reused the immutable Release also uploads this recovery artifact, so more
# than one successful dispatch run can qualify; take the newest one that still holds exactly one
# unexpired artifact of the exact name. The byte comparison below binds the Release asset to it.
RUNID=""
for CANDIDATE in $RUN_IDS; do
  CANDIDATE_ROWS=$(gh api "repos/:owner/:repo/actions/runs/$CANDIDATE/artifacts" \
    --jq ".artifacts[] | select(.expired == false and .name == \"$SIGNED_ART\") | .name")
  if [ "$(printf '%s\n' "$CANDIDATE_ROWS" | awk 'NF {n++} END {print n+0}')" -eq 1 ]; then
    RUNID=$CANDIDATE; break
  fi
done
[ -n "$RUNID" ] || {
  echo "REFUSING: release tag has no successful release-dispatch build with an unexpired signed artifact" >&2; exit 1;
}
RUN_SHA="$SOURCE_SHA"
RELEASE_JSON=$(gh api "repos/:owner/:repo/releases/tags/$RELEASE_TAG")
[ "$(printf '%s' "$RELEASE_JSON" | jq -r .tag_name)" = "$RELEASE_TAG" ] \
  && [ "$(printf '%s' "$RELEASE_JSON" | jq -r .draft)" = false ] || {
  echo "REFUSING: release is missing, draft or has the wrong tag" >&2; exit 1;
}
ASSET="tesla-key-esp32$SFX-$VERSION.bin"
ASSET_ROWS=$(printf '%s' "$RELEASE_JSON" | jq -r --arg n "$ASSET" \
  '.assets[] | select(.name == $n) | [.name, .size, (.digest // "")] | @tsv')
[ "$(printf '%s\n' "$ASSET_ROWS" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
  echo "REFUSING: expected exactly one release asset named $ASSET" >&2; exit 1;
}
IFS=$'\t' read -r _ EXPECTED_SIZE EXPECTED_DIGEST <<< "$ASSET_ROWS"
[[ "$EXPECTED_SIZE" =~ ^[1-9][0-9]*$ && "$EXPECTED_DIGEST" =~ ^sha256:[0-9a-f]{64}$ ]] || {
  echo "REFUSING: release asset lacks an exact size/SHA-256 digest" >&2; exit 1;
}
(( EXPECTED_SIZE <= 0x1e8000 )) || {
  echo "REFUSING: release app exceeds the signed-app policy limit" >&2; exit 1;
}
CI_DIR=$(mktemp -d "${TMPDIR:-/tmp}/tesla-recovery.XXXXXX")
gh release download "$RELEASE_TAG" -p "$ASSET" -D "$CI_DIR"
APP="$CI_DIR/$ASSET"
[ -f "$APP" ] && [ ! -L "$APP" ] || { echo "REFUSING: release app missing/unsafe" >&2; exit 1; }
[ "$(wc -c < "$APP" | tr -d ' ')" = "$EXPECTED_SIZE" ] || {
  echo "REFUSING: release app length mismatch" >&2; exit 1;
}
if command -v sha256sum >/dev/null 2>&1; then ACTUAL_DIGEST=sha256:$(sha256sum "$APP" | awk '{print $1}')
else ACTUAL_DIGEST=sha256:$(shasum -a 256 "$APP" | awk '{print $1}'); fi
[ "$ACTUAL_DIGEST" = "$EXPECTED_DIGEST" ] || {
  echo "REFUSING: release app SHA-256 mismatch" >&2; exit 1;
}

# A Release asset can be replaced. Bind these bytes to the unique build run and its metadata by
# comparing them with the exact signed artifact produced by that run. Expiry is a hard stop; a
# durable standalone Release path needs a future signed provenance manifest published with it.
PROVENANCE_DIR=$(mktemp -d "${TMPDIR:-/tmp}/tesla-release-provenance.XXXXXX")
gh run download "$RUNID" -n "$SIGNED_ART" -D "$PROVENANCE_DIR"
PROVENANCE_META="$PROVENANCE_DIR/dist/build-metadata.txt"
[ -f "$PROVENANCE_META" ] && [ ! -L "$PROVENANCE_META" ] \
  && [ "$(grep -c '^head_sha=' "$PROVENANCE_META")" -eq 1 ] \
  && [ "$(sed -n 's/^head_sha=//p' "$PROVENANCE_META")" = "$SOURCE_SHA" ] \
  && [ "$(grep -c '^display_version=' "$PROVENANCE_META")" -eq 1 ] \
  && [ "$(sed -n 's/^display_version=//p' "$PROVENANCE_META")" = "$VERSION" ] || {
  echo "REFUSING: release source artifact metadata does not match tag SHA/version" >&2; exit 1;
}
PROVENANCE_APP="$PROVENANCE_DIR/tesla-key-esp32$SFX.bin"
[ -f "$PROVENANCE_APP" ] && [ ! -L "$PROVENANCE_APP" ] || {
  echo "REFUSING: source-SHA-bound target app is missing/unsafe" >&2; exit 1;
}
if command -v sha256sum >/dev/null 2>&1; then
  PROVENANCE_DIGEST=sha256:$(sha256sum "$PROVENANCE_APP" | awk '{print $1}')
else
  PROVENANCE_DIGEST=sha256:$(shasum -a 256 "$PROVENANCE_APP" | awk '{print $1}')
fi
[ "$PROVENANCE_DIGEST" = "$ACTUAL_DIGEST" ] || {
  echo "REFUSING: Release bytes differ from the source-SHA-bound signed artifact" >&2; exit 1;
}
python3 scripts/check-firmware-artifacts.py --app-only --target "$TARGET" --version "$VERSION" --app "$APP" --signed-app --expected-public-key-digest scripts/ota-signing-public-key.sha256
```

**Option B — exact signed artifact from a specific successful main `build` run** (never `firmware-unsigned`,
Pages, or an inferred first Actions artifact):

```bash
set -euo pipefail
: "${TARGET:?run the target-selection block first}"
: "${FAMILY:?run the target-selection block first}"
[ "${SFX+x}" = x ] || { echo "REFUSING: image suffix is unset" >&2; exit 1; }
: "${RUNID:?set RUNID to a specific successful main build run}"
[[ "$RUNID" =~ ^[1-9][0-9]*$ ]] || { echo "REFUSING: RUNID must be numeric" >&2; exit 1; }
RUN_JSON=$(gh run view "$RUNID" --json headSha,workflowName,headBranch,conclusion,event)
RUN_SHA=$(printf '%s' "$RUN_JSON" | jq -r .headSha)
[[ "$RUN_SHA" =~ ^[0-9a-f]{40}$ ]] || { echo "REFUSING: malformed run SHA" >&2; exit 1; }
printf '%s' "$RUN_JSON" | jq -e '
  .workflowName == "build" and .headBranch == "main" and .conclusion == "success" and
  (.event == "push" or .event == "workflow_dispatch")
' >/dev/null || {
  echo "REFUSING: selected run is not a successful main build" >&2; exit 1;
}
ARTS=$(gh api "repos/:owner/:repo/actions/runs/$RUNID/artifacts" \
  --jq '.artifacts[] | select(.expired == false) | .name' \
  | grep -E "^tesla-key-esp32-(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)(-[0-9A-Za-z.-]+)?-${RUN_SHA}$" || true)
[ "$(printf '%s\n' "$ARTS" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
  echo "REFUSING: expected exactly one unexpired signed main artifact" >&2; exit 1;
}
ART=$(printf '%s\n' "$ARTS" | awk 'NF {print}')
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
[ -f "$APP" ] && [ ! -L "$APP" ] || {
  echo "REFUSING: signed target app is missing or unsafe" >&2; exit 1;
}
[ "$(wc -c < "$APP" | tr -d ' ')" -le $((0x1e8000)) ] || {
  echo "REFUSING: signed target app exceeds the policy limit" >&2; exit 1;
}
python3 scripts/check-firmware-artifacts.py --app-only --target "$TARGET" --version "$VERSION" --app "$APP" --signed-app --expected-public-key-digest scripts/ota-signing-public-key.sha256
```

Confirm the selected app's ESP descriptor matches `$FAMILY` and `$VERSION` (after Option A or B):

```bash
set -euo pipefail
APP_INFO=$(esptool image-info "$APP")
printf '%s\n' "$APP_INFO"
printf '%s\n' "$APP_INFO" | grep -qx "Detected image type: $FAMILY" \
  && printf '%s\n' "$APP_INFO" | grep -qx "App version: $VERSION" || {
  echo "REFUSING: signed app target/version does not match metadata" >&2; exit 1;
}
```

> The image **must** be the published CI-signed one — flashing an unsigned local build re-creates
> the boot loop, while a development-key signature creates a trust anchor no public
> image matches. Recovery must not search for or expose the real CI key locally. There is
> deliberately **no Pages fallback** here: without hardware Secure Boot, a USB write cannot
> authenticate the signer and would trust the selected Pages origin. If neither an exact Release
> asset nor an exact signed main artifact passes every check above, stop. See
> [`docs/SECURITY.md`](../../../docs/SECURITY.md).

## 2. (Only with separate explicit approval if bootloader / partition-table are ALSO damaged)

The two writes in step 3 fix the app + boot-select and are enough for the signing-authority
mismatch / unsigned-app cases. If serial shows the *bootloader itself* failing (not the app signature
check), restore those regions too — but only from the exact `firmware-unsigned` support artifact
of the **same validated main run**. A local build or Pages copy is not source-SHA-bound recovery
material. If the support artifact expired, stop.

Do not infer permission for these extra regions from approval of the minimal app/otadata recovery.
Present the evidence of bootloader/partition damage and the exact additional offsets, then obtain a
second explicit user approval before proceeding:

```bash
set -euo pipefail
: "${RUNID:?select and validate Option A or B first}"
: "${RUN_SHA:?select and validate Option A or B first}"
: "${VERSION:?select and validate Option A or B first}"
SUPPORT_ROWS=$(gh api "repos/:owner/:repo/actions/runs/$RUNID/artifacts" \
  --jq '.artifacts[] | select(.expired == false and .name == "firmware-unsigned") | .name')
[ "$(printf '%s\n' "$SUPPORT_ROWS" | awk 'NF {n++} END {print n+0}')" -eq 1 ] || {
  echo "REFUSING: exact same-run firmware-unsigned support artifact unavailable" >&2; exit 1;
}
SUPPORT_DIR=$(mktemp -d "${TMPDIR:-/tmp}/tesla-recovery-support.XXXXXX")
gh run download "$RUNID" -n firmware-unsigned -D "$SUPPORT_DIR"
SUPPORT_META="$SUPPORT_DIR/dist/build-metadata.txt"
[ -f "$SUPPORT_META" ] && [ ! -L "$SUPPORT_META" ] \
  && [ "$(grep -c '^head_sha=' "$SUPPORT_META")" -eq 1 ] \
  && [ "$(sed -n 's/^head_sha=//p' "$SUPPORT_META")" = "$RUN_SHA" ] \
  && [ "$(grep -c '^display_version=' "$SUPPORT_META")" -eq 1 ] \
  && [ "$(sed -n 's/^display_version=//p' "$SUPPORT_META")" = "$VERSION" ] || {
  echo "REFUSING: support artifact metadata does not match selected source/version" >&2; exit 1;
}
BOOTLOADER="$SUPPORT_DIR/_unsigned/$TARGET/bootloader/bootloader.bin"
PARTITION_TABLE="$SUPPORT_DIR/_unsigned/$TARGET/partition_table/partition-table.bin"
[ -f "$BOOTLOADER" ] && [ ! -L "$BOOTLOADER" ] \
  && [ -f "$PARTITION_TABLE" ] && [ ! -L "$PARTITION_TABLE" ] || {
  echo "REFUSING: target support binaries are missing/unsafe" >&2; exit 1;
}
BOOT_OFFSET=0x0; BOOT_MAX=$((0x8000))
[ "$TARGET" != esp32 ] || { BOOT_OFFSET=0x1000; BOOT_MAX=$((0x7000)); }
[ "$(wc -c < "$BOOTLOADER" | tr -d ' ')" -le "$BOOT_MAX" ] \
  && [ "$(wc -c < "$PARTITION_TABLE" | tr -d ' ')" -le $((0x1000)) ] || {
  echo "REFUSING: support binary exceeds its partition boundary" >&2; exit 1;
}
BOOT_INFO=$(esptool image-info "$BOOTLOADER")
printf '%s\n' "$BOOT_INFO" | grep -qx "Detected image type: $FAMILY" || {
  echo "REFUSING: support bootloader target mismatch" >&2; exit 1;
}
```

These variables add only the exact bootloader and partition table at their trusted offsets in the
step-3 command below — **still never `nvs@0x9000`**.

## 3. Recovery flash — signed app + erase otadata (NVS preserved)

Identify the physical board and set its **exact** `PORT` via
[`$deploy-bench`](../deploy-bench/SKILL.md#2-find-the-physical-bench-without-probing-every-board)
(native USB `/dev/cu.usbmodem*` vs classic UART `/dev/cu.usbserial-*`; never guess or pick the
first node, since two same-target boards share chip family). Reconfirm explicit user approval for
this board, port, target, signed app, `0x20000` write, and `0xf000/0x2000` erase before running:

```bash
# esptool v5 renamed chip_id → chip-id (v5 still accepts the old spelling; v4 only has it).
set -euo pipefail
: "${PORT:?set PORT to the explicitly identified /dev device; never auto-select}"
[ -c "$PORT" ] || { echo "REFUSING: PORT is not a character device: $PORT" >&2; exit 1; }
esptool chip-id --help >/dev/null 2>&1 && CHIP_CMD=chip-id || CHIP_CMD=chip_id
CHIP_RAW=$(esptool -p "$PORT" "$CHIP_CMD" 2>&1 \
  | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
  | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
if [ -z "$CHIP_RAW" ]; then
  CHIP_RAW=$(esptool -p "$PORT" --before no-reset "$CHIP_CMD" 2>&1 \
    | grep -m1 -oE '(Chip is|Chip type:)[[:space:]]*[A-Za-z0-9()+/. -]+' \
    | sed -E 's/^(Chip is|Chip type:)[[:space:]]*//' || true)
fi
[ -n "$CHIP_RAW" ] || {
  echo "REFUSING: no board answered on explicit PORT=$PORT; check cable or hold BOOT" >&2; exit 1;
}

case "$CHIP_RAW" in
  ESP32-S3*)                   DETECTED=esp32s3 ;;
  ESP32-C3*)                   DETECTED=esp32c3 ;;
  ESP32-C6*)                   DETECTED=esp32c6 ;;
  ESP32-D0WD*|ESP32-D2WD*|ESP32-S0WD*|ESP32-U4WDH*|ESP32-PICO-*|ESP32|"ESP32 "*) DETECTED=esp32 ;;
  *) echo "REFUSING: could not identify connected chip (esptool said: '$CHIP_RAW')"; exit 1 ;;
esac
echo "Connected: $DETECTED on explicit $PORT (recovering as TARGET=$TARGET)"

if [ "$DETECTED" != "$TARGET" ]; then
  echo "REFUSING: connected board is $DETECTED but TARGET=$TARGET" \
    "(set in step 1) — wrong board/port. Unplug other boards and identify the intended port." >&2
  exit 1
fi
```

### Retained-bootloader compatibility

Complete the shared [installed-layout proof](../../../docs/DEVELOPMENT.md#installed-layout-proof)
first (table integrity, protected NVS/otadata ranges, app capacity, boot selection) before any
app-only write; never infer layout compatibility from chip or signature.

ESP-IDF bootloaders boot apps from the same or newer ESP-IDF only (never older). For both
bootloader and app, [`scripts/check-bootloader-compat.py`](../../../scripts/check-bootloader-compat.py)
accepts only stable `vMAJOR.MINOR[.PATCH]` ESP-IDF SDK version descriptors (not firmware
`-dev.N`/`-PR-N` app versions; metadata checks never replace signature validation). Bootloaders
without an esptool-reported ESP-IDF version must match an exact entry in
[`scripts/bootloader-references.json`](../../../scripts/bootloader-references.json) (exact image or
all-`0xff` suffix; see [reference contract](../../../docs/DEVELOPMENT.md#retained-bootloader-references)).
When retaining the installed bootloader (`BOOTLOADER` unset), read its pre-table region (far from
`nvs@0x9000`); when step 2 provides `BOOTLOADER`, check against it instead. No-auto-reset boards
need BOOT held and `NO_AUTO_RESET=1`:

```bash
set -euo pipefail
: "${APP:?select and validate Option A or B first}"
: "${PORT:?run the explicit-port probe first}"
case "${NO_AUTO_RESET:-0}" in
  0) RESET_ARGS=() ;;
  1) RESET_ARGS=(--before no-reset --after no-reset) ;;
  *) echo "REFUSING: NO_AUTO_RESET must be 0 or 1" >&2; exit 1 ;;
esac
# Capture image-info whole: `esptool … | grep -q` lets grep close the pipe early, and under
# pipefail esptool's broken pipe would turn a match into a refusal.
if [ -n "${BOOTLOADER:-}" ]; then
  BOOT_IMAGE="$BOOTLOADER"  # step 2 writes the same run's bootloader
else
  INSTALLED_BOOT_OFFSET=0x0; INSTALLED_BOOT_LEN=0x8000
  [ "$TARGET" != esp32 ] || { INSTALLED_BOOT_OFFSET=0x1000; INSTALLED_BOOT_LEN=0x7000; }
  BOOT_IMAGE="$(mktemp -d "${TMPDIR:-/tmp}/tesla-recovery-boot.XXXXXX")/installed-bootloader.bin"
  esptool --chip "$TARGET" -p "$PORT" ${RESET_ARGS[@]+"${RESET_ARGS[@]}"} \
    read_flash "$INSTALLED_BOOT_OFFSET" "$INSTALLED_BOOT_LEN" "$BOOT_IMAGE"
  BOOT_INFO=$(esptool image-info "$BOOT_IMAGE" 2>/dev/null) || BOOT_INFO=""
  printf '%s\n' "$BOOT_INFO" | grep -qx "Detected image type: $FAMILY" || {
    echo "REFUSING: the installed bootloader is not a readable $FAMILY image;" \
      "present that evidence and seek the separate step-2 approval" >&2; exit 1;
  }
fi
python3 scripts/check-bootloader-compat.py --target "$TARGET" --bootloader "$BOOT_IMAGE" --app "$APP"
```

**s3 / c3 / c6 / classic esp32** (auto-reset works):

```bash
set -euo pipefail
EXTRA_FLASH_ARGS=()
if [ -n "${BOOTLOADER:-}" ] || [ -n "${PARTITION_TABLE:-}" ]; then
  [ -n "${BOOTLOADER:-}" ] && [ -n "${PARTITION_TABLE:-}" ] && [ -n "${BOOT_OFFSET:-}" ] || {
    echo "REFUSING: partial bootloader/partition recovery selection" >&2; exit 1;
  }
  EXTRA_FLASH_ARGS=("$BOOT_OFFSET" "$BOOTLOADER" 0x8000 "$PARTITION_TABLE")
fi
if ! esptool --chip "$TARGET" -p "$PORT" --after no-reset write_flash \
    ${EXTRA_FLASH_ARGS[@]+"${EXTRA_FLASH_ARGS[@]}"} 0x20000 "$APP"; then
  echo "REFUSING: recovery write failed; otadata was not activated" >&2; exit 1
fi
if ! esptool --chip "$TARGET" -p "$PORT" --before no-reset --after hard-reset erase_region 0xf000 0x2000; then
  echo "RECOVERY INCOMPLETE: app wrote but otadata activation erase failed" >&2; exit 1
fi
```

**A board with no auto-reset** — run the block below instead of the one above; it already passes
`--before no-reset --after no-reset` to both commands. Hold BOOT continuously through the probe
(which retries with `--before no-reset` itself), the retained-bootloader read (`NO_AUTO_RESET=1`)
and this block. The download-mode port node can differ from the app node, which is why the probe
re-detects rather than reusing an earlier port. Release BOOT and replug afterwards.

```bash
set -euo pipefail
EXTRA_FLASH_ARGS=()
if [ -n "${BOOTLOADER:-}" ] || [ -n "${PARTITION_TABLE:-}" ]; then
  [ -n "${BOOTLOADER:-}" ] && [ -n "${PARTITION_TABLE:-}" ] && [ -n "${BOOT_OFFSET:-}" ] || {
    echo "REFUSING: partial bootloader/partition recovery selection" >&2; exit 1;
  }
  EXTRA_FLASH_ARGS=("$BOOT_OFFSET" "$BOOTLOADER" 0x8000 "$PARTITION_TABLE")
fi
if ! esptool --chip "$TARGET" -p "$PORT" --before no-reset --after no-reset \
    write_flash ${EXTRA_FLASH_ARGS[@]+"${EXTRA_FLASH_ARGS[@]}"} 0x20000 "$APP"; then
  echo "REFUSING: recovery write failed; otadata was not activated" >&2; exit 1
fi
if ! esptool --chip "$TARGET" -p "$PORT" --before no-reset --after no-reset \
    erase_region 0xf000 0x2000; then
  echo "RECOVERY INCOMPLETE: app wrote but otadata activation erase failed" >&2; exit 1
fi
```

`Hash of data verified.` on the `write_flash` and a clean `erase_region` mean success. The blank
`otadata` makes the bootloader fall back to the freshly written `ota_0`.

## 4. Verify — the board is recovered only when it says so

> **Separate live-device boundary.**
> Do not run this section merely because the USB recovery was approved.
> First obtain explicit user approval to contact the exact recovered device/IP and list the intended HTTP methods and endpoints: GET reads of `/api/proxy/1/version`, `/status` and `/ota/status`, plus `POST /ota/check`.
> If that approval is absent, stop after the verified USB write and report that live recovery acceptance remains pending.
> `POST /ota/check` is state-changing and must be named explicitly in that live approval.

After that separate approval, and after the board reboots and rejoins WiFi:

```bash
set -euo pipefail
: "${DEVICE_IP:?set DEVICE_IP to the recovered board address}"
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
RECOVERY_VERIFIED=0
RECOVERY_DEADLINE=$((SECONDS + 60))
while (( SECONDS < RECOVERY_DEADLINE )); do
  if recovery_matches; then RECOVERY_VERIFIED=1; break; fi
  sleep 2
done
[ "$RECOVERY_VERIFIED" -eq 1 ] || {
  echo "RECOVERY INCOMPLETE: exact version/platform/paired state not reachable within 60 seconds" >&2
  exit 1
}
curl -fsS -X POST "http://$DEVICE_IP/ota/check" >/dev/null
sleep 2
curl -fsS "http://$DEVICE_IP/ota/status" | jq .
```

- `version` / `platform` must match the flashed `VERSION` and `FAMILY` (not the `version.txt`
  floor); the loop above checks both.
- `paired:true` shows VCSEC-session presence only — it does not prove private-key/config
  preservation, full NVS integrity, or a live vehicle handshake (the prescribed write ranges do not
  overlap NVS).
- Interpret `/ota/status` against the recovered version and channel: a valid older recovery image
  can legitimately report a newer offer, while an up-to-date result does not verify OTA signatures
  (a subsequent OTA requires its own separate approval and evidence).

To confirm the live device is otherwise healthy (BLE up, no evcc timeouts), propose
global `$tesla-key-e2e-evcc` skill and obtain its separate explicit live-test approval.
