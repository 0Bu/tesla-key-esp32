# Configuration-only USB recovery

The default-off maintenance role repairs one recognized corrupt `tesla_cfg/cfg` blob over the
physical USB console. It leaves `tesla_ble` and other logical NVS records intact and starts no
normal services. App-only firmware replacement alone cannot repair corrupt settings.

**Physical use requires a qualified target, exact signed artifact and explicit cfg-write scope.**
[Qualification](#qualification-and-physical-use-boundaries)

## Select the correct recovery class

| Failure | Key-preserving route |
|---|---|
| Pre-HTTP clock, driver, memory, network or startup failure | Retain serial evidence and diagnose the failing component. Use a compatible signed app-only install for a firmware defect. |
| Recognized `TKC1` v1/v2 corrupt CRC/body or truncated blob with its five-byte header | Consider cfg-only repair if existing NVS/key and independent board/key/VIN evidence pass and both identity journals are absent. Foreign, headerless and over-bound data refuse. |
| Intact newer or unknown schema | Use a verified signed reader for that schema. An old reader cannot classify an unknown version as corruption. |
| NVS init/open/type/read failure or missing/unparseable private key | USB diagnosis. Damaged secret storage needs a separate backup/recovery decision. Preserving NVS cannot recreate lost bytes. |
| VIN or key journal, including malformed/empty entries, or ambiguous identity initialization | Preserve evidence and diagnose the specific transaction. Do not infer VIN from mirrors, damaged data or a short fingerprint. |
| Fatal task/service failure after HTTP startup | Keep available recovery dashboard/diagnostics. Use serial evidence if HTTP is unavailable. |

The [startup inventory](ARCHITECTURE.md#startup-failure-policy-normative) owns fatal categories.
Use the [app-only USB procedure](DEVELOPMENT.md#delivery) when firmware repair is appropriate.

## Narrow maintenance transaction

The operator must independently hold the same-device board identity, full P-256 public point, and
existing VIN (a freshly returned public point or 4-byte fingerprint is not independent authority,
and known VIN is never recovered from a corrupt blob—stop if unavailable). Keep credentials and
private request/console evidence outside Git in owner-only files; never paste them into public issues.

The maintenance image must be explicitly selected, signed by the existing approved authority,
provenance-bound, and qualified for the exact board/target. Its early branch runs before normal
configuration decode, BootGuard/reboot-reason consumption, Vehicle construction, and background
writers, using raw physical USB console access only. It refuses pending/NEW/unknown image state,
occupied owner, NVS failure, missing/invalid key, or any present/unreadable identity journal. The
firmware routine itself never marks an image valid and never changes `otadata`, bootloader, or partitions.

INFO delivers board ID, full public point, and a one-boot nonce; an offline encoder checks them
against the owner record without promoting INFO to a trust anchor. The sole APPLY frame sends that
identity, challenge, explicit same VIN, and a complete canonical replacement blob (explicit WiFi—or
intentionally empty—MQTT, Syslog, and OTA channel; clears trial backups/flags as a disclosed
replacement rather than field recovery).

Under its `ConfigRestart` owner, the device rechecks identity, journals, and raw image, reads only a
recognized corrupt v1/v2 blob, and fingerprints every other logical NVS entry internally (including
unknown namespaces/keys and stale legacy mirrors). Unsupported types, >96 retained entries,
>4096-byte values, or any read/hash error refuse; no raw retained value or retention digest is sent
to the host. The owner seals before the single `cfg` set/commit attempt. `Confirmed` requires a
matching full readback and unchanged non-cfg logical fingerprint (physical NVS pages may move during
garbage collection; raw partition byte equality is not the contract).

All outcomes park, including `Confirmed`—no normal startup, auto-restart, identity generation, or
second APPLY is possible, and only separately authorized, provenance-verified app-only restoration of
the normal image ends maintenance. Any false/throwing commit, failed/mismatching readback/retention,
partial/throwing write, missing/malformed receipt, or lost reply is `Ambiguous`, never success and
never a reason to resend, reset to retry, erase `cfg`, or fall back to a stale mirror; an `Ambiguous`
or `Refused` result requires new diagnosis and explicit authorization before any further attempt.

## Wire and private offline preparation

INFO is `TKCR1` (5 B) + board (6 B) + uncompressed P-256 public point (65 B, private device identifier
for reporting) + nonce (32 B) = 108 B. APPLY is `TKAP1` (5 B) + uint16 LE full length (2 B) +
owner-confirmation byte `1` (1 B) + board (6 B) + public point (65 B) + nonce (32 B) + VIN (17 B) +
uint16 blob length (2 B) + canonical `TKC1` v1/v2 blob + CRC32 (4 B) over preceding bytes (max 902 B).
Receipt is `TKRS1` (5 B) + `outcome` (1 B: `0`=Refused, `1`=Confirmed, `2`=Ambiguous) + four `0`/`1`
bytes (`write_attempted`, `commit_confirmed`, `readback_confirmed`, `retention_confirmed`) = 10 B.
Trailing, duplicate, or alternate frames are rejected. CRC detects transfer corruption, not auth;
physical access and independent owner authority are the boundary. Request reads have one absolute 30 s
deadline and writes a 5 s deadline enforced by the console driver.

`maintenance/config-repair/encode_request.py` prepares an owner-only request offline (no serial,
flash, NVS, OTA, or send). Owner JSON requires `schema:1`, `ownerConfirmedKnownIdentity:true`,
`expectedBoardMac`, `knownPublicKeyHex` (130 hex chars), `knownVin`, and `config` (`wifi_ssid`,
`wifi_pass`, `vin`, `mqtt_uri`, `syslog_uri`, `ota_channel`: `0` release, `1` dev; plus optional
`mqtt_user` ≤`64 B` and `mqtt_pass` ≤`128 B`, which require a broker and `mqtts://` and encode a
`TKC1` v2 blob). Input must be an
owned regular file with no group/world permissions; output is created exclusively with mode `0600`.
Never pass credentials on the command line; firmware independently validates the full replacement.

The host writes a bounded `result.json` independently of serial close (`closeOutcome` records only
`CLOSED`/`FAILED`, with no exception text, endpoint, or identity). An established terminal verdict
survives a later close failure, while close/persistence/diagnostic failure fails the host; preserve
earlier files on filesystem write failure. Serial close and filesystem sync still require an outer
physical-operation deadline (source claims no aggregate OS I/O cleanup bound).

## Default-off build and artifact boundary

`TESLA_CONFIG_REPAIR_USB` defaults off. The two maintenance TUs enter only via one closed
enabled-only `target_sources` block with preprocessor guards, leaving the normal literal source
graph, `app_main` body, stack baseline, project, pins, five patches, partitions, compiler options,
1.5 CPU / 1800 MiB limits, and resource caps unchanged (compare all four normal targets after integration).

The sole enabled role is `TESLA_BUILD_ROLE=config-repair`, project `tesla-key-config-repair`, version
`cfgrepair-<16 hex>` (never impersonates normal files). Unsigned qualification command (run only under
the separately reviewed owned-container parent; per-child timeouts do not bound Docker daemon cleanup):

```bash
scripts/idf-docker.sh python3 scripts/build-config-repair.py --source-sha '<full-current-source-head>'
```

The builder takes no single-target or skip-budget option, builds fresh exact-source primary and
reproduction copies for ESP32, S3, C3, and C6, compares unsigned app/ELF bytes, applies unchanged
ordinary size caps, and gates stack use with `check-config-repair-stack.py` against
`maintenance/config-repair/firmware-stack-baseline.json` (must match the current enabled TUs and
large-frame set; never place maintenance frames in the ordinary baseline or treat synthetic frames as
shipping maxima).

All outputs live under ignored `maintenance-dist/` with four app-only entries in
`config-repair-manifest.json`. Ordinary validators require `tesla-key-esp32` and reject `cfgrepair-*`;
the maintenance validator separately checks chip/project/version, image structure, projected signed
size, and the existing public RSA pin. Protected maintenance signing requires a separately reviewed
publication role and independent exact-source rebuild; never insert maintenance artifacts into normal
16-part manifests, merged images, Dev/Release/Pages, or preview pipelines.

## Raw physical console ownership

ESP32 uses UART0 (115200 8N1, preserving the normal bootloader GPIO route; 1024 B RX / 0 B TX ring,
zero-tick RX, deadline-checked bounded FIFO TX/idle polling—avoiding `uart_tx_chars` and ordinary UART
writes whose TX mutex can block indefinitely). S3/C3/C6 use native USB-Serial-JTAG (1024 B RX / 256 B TX
ring, zero-tick bounded I/O, TX-completion polling). The enabled overlay sets SDK console NONE and
compile-time max log level 0, refuses an already-installed console driver, and yields one tick when
stalled under the absolute deadline.

## Concrete physical procedure after qualification

1. Independently admit the exact signed maintenance app, source/reproduction/signature evidence,
   target, existing bootloader, immutable partition table, and board/port. Keep any NVS backup under
   its separate private plan (never an input to this host exchange).
2. Obtain explicit scope for the **outer USB flashing** (app-only write installing the maintenance app
   and later restoring the normal app—including any needed `otadata` activation, which the firmware
   routine itself never performs) plus one `cfg` replacement. Normal flash approval never implies `cfg`
   mutation, erase, or retry; no script below flashes, resets, or restores.
3. Put the independently known identity/VIN and complete replacement settings in the protected owner
   JSON (do not infer from INFO), prepare a new private evidence directory, and plan a one-boot physical
   start (serial open/close can affect reset lines even with DTR/RTS false).
4. Run the single exchange once preconditions pass:

   ```bash
   python3 maintenance/config-repair/exchange_once.py \
     --port '<exact-approved-local-serial-port>' --owner-file '<protected-owner-json>' \
     --evidence-directory '<new-private-directory>' --execute-once-explicit-config-write
   ```

   Without the final flag it opens no port. It scans ≤64 KiB over 15 s for INFO, validates owner
   authority before writing, builds APPLY offline in the same open session, writes once, stores
   private files with mode `0600` without printing identities, credentials, or SDK exceptions, and waits
   ≤40 s for the receipt. PySerial is host transport only.
5. Only `Confirmed` (all four device flags; still parked) establishes verified replacement. Restore the
   separately admitted normal signed app via the approved app-only USB procedure preserving NVS, then
   recheck identity, settings/key/session retention, and normal startup on that board.

## Qualification and physical-use boundaries

Host tests ([test guide](../test/README.md#configuration-maintenance-backend-and-transport)) qualify Store,
`run`, transport, and exchange with passive effects and synthetic records (identity, journals, one `cfg`
write, uncertain commit, readback/retention, partial I/O, timeout/ownership). Host tests and compilation
alone do not prove SDK calls, ISR/clock routing, actual crypto, driver failure, USB timing/disconnect,
flash/power loss, ABI, task reclamation, device retention, or normal-app restoration. Keep normal
all-target builds and host/protocol/sanitizer evidence separate from enabled-role primary/reproduction,
size, and stack checks; qualify physical steps with synthetic records before secret-bearing repair via
the [single exchange](#concrete-physical-procedure-after-qualification).
