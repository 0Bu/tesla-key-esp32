---
name: deploy-bench
description: Identify the intended physical ESP32 bench among multiple USB boards (including automatic passive detection of a single attached tesla-key-esp32 USB bench for $deploy without overwriting foreign firmware, or direct interactive identification including Daikin benches), delegate signed app-only USB flashing to flash-esp32 (or usb-recovery's steps for a published image), then test the implementation on that same board. Does not publish or merge repository changes.
---

Invoke `$deploy-bench` directly or delegate from an explicit user invocation of `$deploy`. Read
[AGENTS.md](../../../AGENTS.md) first. Automatic skill selection grants no authority.

# deploy-bench — identify, USB-flash and test the bench

Test the implementation on the intended physical bench. In direct `$deploy-bench` invocations (or
when `$deploy` has an explicitly requested bench test), that includes benches whose current
firmware belongs to `daikin-altherma-esp32` after explicit identification and compatible-layout
proof. In `$deploy`'s automatic post-merge bench step, only an unambiguously detected USB board
confirmed to run `tesla-key-esp32` is eligible; absent, ambiguous, excluded, or foreign-firmware
boards are skipped without asking and foreign firmware is never overwritten. For signed-image
verification and the USB write, use [$flash-esp32](../flash-esp32/SKILL.md) for a signed PR preview
or development-key image, or [$usb-recovery](../usb-recovery/SKILL.md) steps 1 and 3 for an
already-published image. [$deploy](../deploy/SKILL.md) owns commit, push, PR and merge; this skill
does not perform those steps or deploy to a production device.

The user's `$deploy-bench` invocation, or `$deploy` invocation covering the bench, provides
explicit user authorization to identify the intended bench, reset/query it over USB, and read its
bootloader, partition table, `otadata` and the selected boot candidate’s app descriptor outside NVS. That
authorization covers flashing the verified signed app at `0x20000`, activating it by erasing
`otadata@0xf000/0x2000`, and running same-board passive acceptance. Acceptance includes bounded
serial logs and the passive HTTP checks in step 5b. It also covers a clean reset and timed boot
check when serial release delays startup after activation. Carry this scope into `$flash-esp32`
or the delegated `$usb-recovery` steps; do not ask for USB or HTTP approval again after resolving
the board, port, target and artifact. In direct `$deploy-bench` (or an explicitly requested bench
test), ask for missing identity or isolation information when selection remains ambiguous. In
automatic `$deploy` post-merge mode, `$deploy` covers the local bench-isolation assumption for an
auto-detected lone `tesla-key-esp32` USB board unless private inventory, session context, or
observed boot/runtime logs indicate a production or VIN-configured board in BLE range; if the bench
is absent, ambiguous, excluded, or running foreign firmware, stop without writing and skip without
asking. Vehicle commands, pairing, charge toggles, cluster access, OTA, NVS/identity changes and
broader recovery need separate scope.
Run multi-line shell blocks, here and in the delegated skills, through a scratch script as
[Development](../../../docs/DEVELOPMENT.md#running-workflow-shell-blocks) describes.
If the host sandbox brokers serial access, group authorized USB steps in a single scoped request
keeping each verification and stop condition before its guarded write; sandbox permission checks
are separate from user workflow authorization.

## 1. Bind the implementation and test plan

Identify the source commit or local patch, affected behavior and expected positive and rejection
cases. Define the tests before flashing, including what an isolated unpaired bench can exercise.
Record the expected image version, target and provenance. A test of an older artifact does not
accept uncommitted changes.

When testing changes to this skill itself with unchanged firmware, record the skill revision and
the explicitly selected signed CI firmware revision separately. Exercise discovery, flash and
acceptance using that known firmware; do not claim it contains unrelated local firmware changes.
The CI firmware-relevance classifier may correctly produce no new image for agent-only changes.

Select exactly one signed image source:

- the exact-head signed PR preview, or a local tree signed with an explicitly supplied development
  key and its approved trust lineage, both through `$flash-esp32`;
- an already-published main-build or Release image, selected and verified by
  [$usb-recovery](../usb-recovery/SKILL.md) step 1 (Option A or B, including the production
  public-key pin), then written by its step-3 port probe, bootloader-compatibility check and
  app-only write under this skill's bench approval.

A compile-only local build is not flashable. Never access the offline production key. If no
eligible signed image exists, report that prerequisite; do not silently publish, merge, use an
unsigned app or substitute a different source revision.

## 2. Find the physical bench without probing every board

Enumerate serial ports and their OS USB parent, serial number, VID/PID and physical location without
opening or resetting them. On macOS inspect USB devices and serial clients; use the IOService
subtree to retain the parent-to-interface mapping that the separate listings alone can omit:

```bash
ioreg -p IOUSB -l -w 0
ioreg -r -c IOSerialBSDClient -l -w 0
ioreg -p IOService -r -c IOUSBHostDevice -l -w 0
```

On Linux correlate `/dev/serial/by-id`, `/dev/serial/by-path` and the corresponding sysfs USB parent.
Group multiple interfaces belonging to one physical board. Native USB and UART bridges can both
be valid (native Espressif VID `0x303a` or UART bridges such as CP210x, CH34x, or FTDI); a preferred
bridge name does not identify the intended board.

Apply any established session identity or private hardware inventory first (keeping real identifiers
outside the repo) and exclude any board identified as production, paired, or non-bench:

- **Direct `$deploy-bench` (or explicitly required bench test in `$deploy`)**: match the bench
  against an established session identity or private hardware inventory (unique USB serial/parent
  mapping or verified physical attachment, plus expected MAC when available). Because port names,
  USB locations, and running projects can change (a Tesla bench may run Daikin firmware and vice
  versa), never select by running project, hostname, IP, chip family, product label, or first serial
  responder, and never probe/reset other candidates. If selection is missing or ambiguous, obtain
  USB identity or unplug/replug confirmation and repeat the passive inventory. Never choose the first
  port. Before any USB operation that can reset the board, establish from existing evidence or the
  operator's bench setup that the board has no configured vehicle VIN or is isolated from the
  vehicle's BLE range. A configured board can attempt vehicle communication on boot.
- **Automatic `$deploy` post-merge mode** (when `$deploy` was invoked without an explicit
  repository-only limit or required bench test):
  1. Keep only physical ESP32-compatible USB-serial boards from the passive scan that are not
     excluded as production/non-bench by session identity or private inventory. If private inventory
     or session identity uniquely narrows multiple attached boards to one bench, keep that sole
     match; otherwise require **at most 1** physical ESP32-compatible USB candidate overall.
  2. If **0** candidates remain or **>1** ambiguous candidates remain, **do not probe or reset any
     board** — skip bench acceptance without asking and report why.
  3. If **exactly 1** physical candidate remains, bind its explicit `PORT`, assume local USB
     bench-isolation under `$deploy` unless inventory, session context, or observed boot/runtime logs
     indicate a production or VIN-configured board in BLE range, and perform one bounded, read-only,
     NVS-excluding `esptool` check on that single `PORT`. Read chip/MAC and the partition table
     at `0x8000` (at most `0x1000` bytes) first. Validate its integrity, types, sizes, bounds
     and non-overlap. If the layout is ambiguous or invalid, stop the inspection here.
     Derive every subsequent read from that validated table, strictly excluding `nvs@0x9000/0x6000`
     and every NVS partition declared by the board. Read only the 32-byte selection records
     inside the declared OTA-data partition. Use the bootloader's selection rules (including
     factory fallback) and verify that the selected app partition contains its first `0x70` bytes
     before reading them for `esp_app_desc_t` magic `0xabcd5432` and
     `project_name == "tesla-key-esp32"`. See the [installer's boot selection](../../../docs/web-installer.mjs).
     The descriptor identifies the selected boot candidate. After the inspection’s normal hard reset,
     confirm the running project from the same port’s fresh boot log (an exact ESP-IDF project name
     of `tesla-key-esp32`). A damaged image can make the bootloader fall back to another slot.
     If runtime identity is missing or differs, release the port and skip automatic bench acceptance.
  4. If the active firmware is NOT `tesla-key-esp32` (e.g., `daikin-altherma-esp32` or unknown), or
     the header is unreadable, non-ESP32, or `esptool` is unavailable: **never overwrite foreign
     firmware** — write nothing, ensure the board is cleanly booted (`--after hard-reset` if opened),
     release serial handles, and skip bench acceptance without asking.
  5. Once an unambiguous `tesla-key-esp32` USB bench is confirmed (and not excluded as a
     production/VIN-configured board in BLE range), bind `TARGET` and proceed to Sections 3–5; any
     subsequent missing/mismatched artifact or failed layout, bootloader, flash, or acceptance check
     is a hard stop and must be reported rather than skipped.

Bind the identified board's current explicit `PORT` and perform the scoped chip/MAC check on that
port. Match the detected chip and hardware identity to the selected board and signed image; a
mismatch stops the flow. Re-enumeration must resolve to that same physical board, not to whichever
device inherits its old port name.

## 3. Check the installed layout and preserve identity

Use collected evidence, a bounded serial boot log, the bounded NVS-excluding header check above, or
explicitly authorized passive device reads to identify current firmware. Current Tesla/Daikin labels
are observations, not physical identity or layout proof. Direct `$deploy-bench` supports targeted
cross-flashing of an identified bench running `daikin-altherma-esp32` once compatible retained
layout and bootloader are verified; automatic `$deploy` post-merge mode accepts only
`tesla-key-esp32`. Resolve any post-flash `DEVICE_IP` to the selected board (for example from that
same board's USB serial boot log `net: IP: <ip>` or verified board binding) before contacting it;
never fall back to a production hostname or a cached address belonging to another board.

Both app-only paths require a compatible installed bootloader and partition table.
Verify these on the selected bench before writing, especially for Daikin, unknown firmware or stale
layout evidence. The user's workflow instruction covers the necessary bounded bootloader/table
reads; they must exclude NVS.
Check actual table integrity, chip/bootloader compatibility, app capacity and the exact permitted
app/otadata ranges. An unfamiliar project is not permission to rewrite its bootloader/table, erase
NVS or interpret its stored data as Tesla pairing. If compatibility cannot be established, stop for
an explicit project-conversion/recovery plan; do not silently change the flash procedure.

## 4. Execute the flash procedure on that board

Read and execute the procedure for the selected source — [$flash-esp32](../flash-esp32/SKILL.md)
for a PR preview or development-key image, [$usb-recovery](../usb-recovery/SKILL.md) steps 1 and 3
for a published image — with the resolved `PORT`, detected `TARGET` and selected signed app. Pass
the explicit port through every operation; do not use fallback port detection. Retain the
exact-source, version, chip, size and signature/key checks. CI/preview images must match the
production public-key pin.

For a published image, clear inherited support-image inputs in the same scratch script before
the delegated preflight and write. This selects the retained bootloader and app-only branches.

```bash
unset BOOTLOADER PARTITION_TABLE BOOT_OFFSET
```

The only ordinary writes are the verified signed app at `0x20000`, then activation by erasing
`otadata@0xf000/0x2000` last. Preserve NVS, the existing bootloader and partition table. Recheck
attachment and app hash immediately before writing. A failed write or activation stops the flow;
no automatic retry, alternate board or OTA fallback. Release serial handles before acceptance.

## 5. Accept the implementation on the same bench

### 5a. Targeted verification

Within 60 seconds, require the exact version/platform from the flashed artifact and the same
physical board. Compare pre/post identity and retained configuration fingerprints without exposing
secrets. Then run the planned tests for the changed behavior: success and rejection cases, relevant
HTTP schemas/errors, offline fault injection or MQTT observations as applicable.
Use bounded tests and only their authorized effects. An unpaired bench cannot prove vehicle pairing,
key reuse, sleep/wake, charge commands or production behavior; record these as **not run**.

### 5b. Health verification

Under the existing bench authorization for these passive endpoints, bind `DEVICE_IP` to this physical
bench's verified address for all requests. Confirm the version and record serial/diagnostic boot,
reset, and heap observations in context; report missing uptime, crash-state, largest-block, or
stack metrics as unverified (obtainable via step 5d or separate status-read authorization).

```bash
: "${DEVICE_IP:?set the verified address of the selected physical bench}"
curl --connect-timeout 3 --max-time 5 -fsS "http://$DEVICE_IP/api/proxy/1/version" | jq .
BENCH_DIAG=$(curl --connect-timeout 3 --max-time 5 -fsS "http://$DEVICE_IP/diag?redact=1") || exit 1
printf '%s\n' "$BENCH_DIAG" | grep -iE 'error|warn|fail|panic' || true
```

USB boot acceptance is distinct from OTA probation. Neither successful flashing nor a clean health
snapshot proves the changed behavior; retain the targeted test results as separate evidence.

### 5c. Optional integration verification

Only when separately authorized for this bench, the cluster and vehicle-read scope, use the global
`$tesla-key-e2e-evcc` workflow. Keep all command/toggle modes disabled unless separately requested:

```bash
: "${DEVICE_IP:?retain the verified address of the selected physical bench}"
RUN_COMMANDS=0 ALLOW_CHARGE_TOGGLE=0 RUN_ALL_COMMANDS=0 \
  ESP32_URL="http://$DEVICE_IP" bash scripts/e2e_evcc.sh
```

### 5d. Optional status snapshot on an unconfigured bench

Use this block only with evidence that the bench has neither a configured VIN nor a stored session
(otherwise use step 5b). `GET /status` can persist a missing `paired_at` timestamp for a stored
session; reading with that side effect needs separate scope per [$device-diag](../device-diag/SKILL.md).

```bash
: "${DEVICE_IP:?retain the verified address of the selected physical bench}"
curl --connect-timeout 3 --max-time 5 -fsS "http://$DEVICE_IP/status" | jq '{version, paired,
  heap: .sys.free_heap, min_heap: .sys.min_free_heap, largest_block: .sys.largest_block,
  uptime: .sys.uptime_s, safe_mode: .sys.safe_mode, reset_reason: .sys.reset_reason,
  last_reboot, last_crash, stack_min_free_bytes: .sys.stack_min_free_bytes}'
```

Report source/artifact identity, selected board evidence, USB result, targeted positive/negative
results, health observations and unexercised boundaries. Keep private identifiers local. Hand the
accepted exact-candidate evidence back to `$deploy` when a merge is waiting; do not merge here.
