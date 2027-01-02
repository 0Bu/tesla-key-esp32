# Architecture

Owns runtime data flow, telemetry, sleep/link state, pairing, OTA, networking and concurrency. [API](API.md) owns external fields; [Security](SECURITY.md) owns trust boundaries and [Development tooling trust](SECURITY.md#development-tooling-trust-boundary); [Development](DEVELOPMENT.md) owns build contracts; [AGENTS.md](../AGENTS.md) owns agent policy/review records; [FEATURES](FEATURES.md) locates mechanisms.

| Layer | Principal owner | Responsibility |
|---|---|---|
| Transport | `ble_client.*` | NimBLE lifecycle, bounded deferred Link/RX records |
| Orchestration | `vehicle_ctrl.*`, `vehicle_commands.cpp`, `vehicle_pairing.cpp`, `vehicle_telemetry.cpp` | Client/session access, serialized commands, pairing, caches |
| Decisions | `main/logic/` | Hardware-free bounded state machines and validation |
| HTTP/MCP | `http_server.cpp`, `http_*.cpp`, `mcp_server.cpp`, `command_exec.cpp` | Contained routing, validation, cache reads, shared command dispatch |
| Presentation | `main/www/`, `mqtt_ha.cpp` | Cached snapshots; no hidden vehicle wake path |
| Platform | `main.cpp`, `net.cpp`, `ota_update.cpp`, `safe_mode.cpp` | Startup admission, connectivity, update/recovery |

## Web UI

`main/www/` compiles to one gzipped page; `app.js` polls `/status?ms=<now>` every `4 s` (`no-store`) and after actions, diffing DOM updates to keep animations smooth (failed polls retain the frame, clear `feedOk` and stop countdowns).

- On page load, the dashboard checks `/ota/status` before regular polling or enabling controls. When it sees an active update or `ota.busy: true` in `/status`, it pauses full status polling and follows OTA progress (post-OTA verification polls every second). When an external check reports `idle`, settings reopen immediately. Vehicle actions wait for a fresh `/status`. If the startup or external-check progress request fails, both stay disabled until a full status confirms OTA is idle ([OTA self-update](#ota-self-update), [User controls](USER_GUIDE.md)).
- **Freshness and action gating:** A charge sample on its `30`-second mark stays visible, while vehicle controls refresh status before sending a command once estimated sample age reaches `30 s` or the system clock moves backwards (including after browser sleep). Awake states without a fresh charge sample hide charge/wake actions, and post-charge-command controls wait for a newer vehicle sample.
- **Card presentation:** The vehicle card footer shows reported charging current/power and a single snowflake summarizing climate, preconditioning, cabin overheat protection and defrost (hidden when empty; no climate-specific age or power exists, and phase count alone does not establish AC multiplier). The grey ring displays last-known charge level while parked, asleep or waking.

## Read-only telemetry and command correctness

`vehicle_loop` runs one rotating telemetry slot roughly every `30 s` (`climate → drive → tires → closures`, restarting at `climate` on active-window entry), and during the active window runs an additional `10 s` `ChargeState` poll (`main/vehicle_telemetry.cpp`, `main/logic/charge_control.hpp`). Windowed telemetry uses `NO_WAKE_SKIP`; supervisor health/enrollment probes use `NoWakeFail` (VCSEC `GET_STATUS` does not use Infotainment wake policy and shares an `8 s` connect/response budget). Active commands and VCSEC probes pause windowed telemetry; the idle-window falling edge takes the command owner immediately, resamples recency (event timestamps precede clock reads, and long-lived telemetry ages use monotonic ESP timer seconds across FreeRTOS tick rollover), defers disconnect if owned, and otherwise drops the link or calls `stop_connecting()`. Every entry point selects foreground or background `ConnectOrigin`.

Callbacks copy fixed nanopb state into latest-value mailboxes under `portMUX` (`telemetry_pending_mux_`) and never allocate or touch `cache_mutex_`; `vehicle_loop` parses strings and updates caches after releasing `vehicle_mutex_`.

- **Command & no-op rules:** Non-empty CarServer UUIDs must match the active domain request (late/foreign replies drop). `command_result.hpp` shares `already_set` across requests; only charge-start/stop producers normalize authenticated Infotainment `ERROR` counter reasons once before completion (`complete`/`is_charging` for start, `not_charging` for stop; [API](API.md#commands); never grants retries/telemetry updates).
- **`set_charging_amps`:** Holds `command_mutex_` through the action, ACK and up to two independent ChargeState reads. Only a newer feedback generation with the requested current confirms success. A different nonnegative current is evidence of a mismatch. If both reads lack a valid current, including a reported negative value, the command outcome is uncertain.
- **`vehicle_data` & active window:** Cache-only/non-blocking ([API](API.md#vehicle-data)). Active window = command in last `5 min` or live `Charging`/`Starting` ChargeState sample <`60 s` (charge TTL `30 s`, climate TTL `300 s`; climate copies POD+generation/ticks under `cache_mutex_` and checks after unlock; drive copies POD without timestamps/unrelated strings; `/status.tele` requires live BLE, whereas MQTT retains valid caches).
- **Wake, pause & rotation (`wake_poll.hpp`, `telemetry_poll.hpp`):**
  - Self-wake episodes allow one `NO_WAKE_SKIP` charge poll (armed on debounced `ASLEEP→AWAKE`, or paired + connected with stale/empty/incomplete cache; `30–300 s` backoff on failure; snapshots missing a known charging state or valid `battery_level`, `charge_limit_soc`, or `charging_amps` retry up to `3` successfully transmitted requests per awake episode at `30/60/120 s` before latching episode quiescence until stable sleep/disconnect) plus one `10 s`-expiring Drive poll between cadence ticks.
  - A fresh `Charging`/`Starting` → `Stopped` transition outside the active window schedules a `30 s` ChargeState probe for `5 min` while BLE is connected and VCSEC reports `AWAKE` (survives short reconnects; ends on sleep or leaving `Stopped`).
  - Missing or stale climate gets at most `2` consecutive `30 s` attempts before advancing rotation (queue refusal keeps the pending domain and cadence).

## OTA self-update

`ota_update.cpp` coordinates one check or install inside a bounded dynamic `OtaOperation` (operation lease, single nonrenewable deadline, `1024 B` mailbox, raw inactive-slot writer). `ota_net` receives only its `Job` (URL, TLS context, `1024 B` mailbox; no OTA/NVS/status/restart/owner access) using pinned ESP-TLS and `http_parser` (`esp_http_client`/`esp_https_ota` unused; [Security](SECURITY.md#signed-ota-images)).

- **Browser scheduling & HTTP check admission:** Browser waits for any in-flight `/status` before starting OTA and pauses general polls until done (without renewing deadlines). HTTP checks reserve the operation gate and queue one nonblocking `httpd_queue_work` callback (after parser scratch frees) carrying time/PR/channel and a nonwrapping ticket; the entry memory screen runs there before allocating `OtaOperation`/task/TLS and publishes async errors to `/ota/status` (refused/uncertain queue submissions revoke the ticket before releasing the gate). Coordinator copies manifest version and frees the parsed manifest before reserving notes or opening TLS.
- **Deadline & worker ownership:**
  - Nonrenewable budget captured before allocation: `15 s` setup + `ceil(max_bytes / 16 KiB/s)` + `10 s` finalization (metadata: two `8192 B` bodies; install: inactive slot size; declared size only shortens budget; DNS/TLS/flash SDK calls are non-preemptible).
  - Clean exits wait up to `200 ms` under `OtaIdentityGateState::Ota` for worker `Acked` and reclaim `OtaOperation` before releasing the gate.
  - On timeout or stall, coordinator retires generation (`fetch_or` on lock-free targets, strong CAS elsewhere preserving flags), aborts its raw handle and releases the lease after writer quiescence (`busy`→false), keeping the stalled `Job` quarantined in `s_operation` until actual worker `Ack` allows a later admission to reclaim it (no replacement worker, forced task kill or job reuse; `Ack` is the worker's last `Job` access before stack sample + self-delete). Uncertain cleanup or committed/uncertain boot selection retains the lease and parks after returning restart.
- **Memory admission & per-target trims:**
  - Ordinary entry and health confirmation both require **`55296 B` INTERNAL largest free block** (`logic/ota_recovery_memory.hpp`), sampled live under its owner (never credits estimated deltas). Before sampling `OperationEntry` heap, `prepare_owned_operation()` pauses an active `mqtts://` TLS bridge via `mqtt_ha_pause_for_ota()` (`mqtt_ha.cpp`, `logic/mqtt_uri.hpp`) so its fixed mbedTLS record buffers and `8192 B` client task stack are reclaimed before admission and cannot compete with OTA HTTPS TLS; an immediately following check→update transition reclaims an already-stopped `ResumeDue` bridge without TLS churn, and `OtaLease::release_owned()` hands resume back to `mqtt_pub` before unlocking the operation gate (committed reboots and uncertain writers keep the bridge paused). If pausing returns `Busy` (e.g. during `Booting`, an active broker probe, or a non-draining outbox), OTA logs a `WARN` and continues fail-closed against live heap without claiming resume ownership. Entry refusals log a `WARN` with observed vs. required INTERNAL largest block, and prompt reclamation clears `s_operation` on clean `Ack`.
  - Early boot pre-warms ESP-IDF's lazy process-lifetime crypto locks, hardware-accelerator ISRs, shared crypto GDMA channels and PSA runtime (`logic/crypto_warmup.hpp`, `crypto_warmup.hpp`, `main.cpp` `warm_crypto_runtime_()`) before `log_heap("preinit")` during normal startup so the first outbound TLS handshake does not allocate permanent SDK objects at peak handshake watermark and bisect the main contiguous INTERNAL free block until reboot. Safe Mode skips the warmup so an SDK abort while allocating a crypto interrupt cannot prevent the recovery UI from starting. Normal startup also defers `mqtt_ha_start()` until after `net_watchdog_start()`, `ota_health_gate_task`, `vehicle.start_tasks()`, and NimBLE host sync (still before `runtime_admission_mark_ready()`) so the initial MQTTS handshake cannot race permanent task stack allocations.
  - Per-target SDK/RAM trims and diagnostic ring placement (`sdkconfig.defaults.*`, `diag_log.cpp`) are cataloged in [ESP-IDF feature matrix](ESP_IDF_MATRIX.md#used-esp-idf-and-espressif-features).
- **TLS phases & checkpoints:**
  - Each TLS leg samples INTERNAL largest block before and after TLS context creation (`max(16384+2048+13, 4096+2048+13) = 18445 B` conservative TLS 1.2 record screen; MQTT keeps `48 KiB`).
  - Fixed `ota_mem` INFO logs record `manifest_ready`, `notes_ready`, `image_ready` checkpoints, free/largest blocks, `headers_observed`, `destroy` and `reclaim_ready` (pre-task-delete). Write, size or hash failures abort live handles (`esp_ota_end` always consumes handle); OOM, deadline or cleanup failures withdraw offers and quarantine failed cleanups.

### Direct signed app upload

Wildcard enforces Origin guard and checks operation, probation and memory before receiving; obtains an SDK async request copy (`HttpGuardContext.async_owned`) transferred to the worker on startup (shutdown precedes async release so reused sockets stay untouched). `Coordinator::start_upload/upload/finish_upload` stream through the `1024 B` buffer and raw writer under the entry budget tightened to `Content-Length` (no outbound TLS job; `dev` rechecked at entry, reads and verify; committed/uncertain boot selection retains ownership; other exits reclaim after writer quiescence; [Upload API](API.md#direct-signed-firmware-upload), [Authority](SECURITY.md#ota-self-update)).

### Transport, manifest and version validation

Feed checks capture `channel` and a nonwrapping channel revision at admission (real channel changes invalidate in-flight/completed offers; unchanged saves no-op). A nonwrapping generation advances per accepted check/install/upload (exhaustion disables offers until reboot); a per-boot nonce + generation forms `offer_id`. Readers expose offers only when revision and generation match (`configured_channel` stays separate; withdrawn state derived from stale records; [API](API.md#management)).

Install consumes `offer_id` + `pr` once, copies manifest/notes/image SHA-256 + size into the operation, and rechecks live manifest/notes before streaming image bytes + SHA-256 into the inactive slot prior to mandatory SDK signature verification and boot selection (unsigned manifests cannot alter URL or partition; direct Dev upload is manifest-free and invalidates old offers).

- **HTTP/JSON bounds:** Incremental parser caps headers at `8192 B`, `64` fields (`64 B` name, `1023 B` value), chunk metadata `65536 B`, chunk lines `256 B`, `2` interim replies, `10` redirects (`1024 B` URLs; never renew deadline; EOF framing allowed on images only due to full hash/signature verification). Metadata HTTP bodies cap at `8192 B` (initial reserves `4096 B` manifest, `1536 B` changelog; exact `Content-Length` or complete non-empty chunked body); decoded/stored changelog text caps at `1024 B`. Pre-cJSON gate checks valid UTF-8/escapes, depth ≤`16`, no `U+0000`, single document, unique keys, string `version` (no-leading-zero numeric core + optional `[0-9A-Za-z.-]+`, ≤`31 B`), and one matching app part (`offset 0x20000`, bounded size, lowercase SHA-256); release body storage before copying fields.
- **Channel & version eligibility (`logic/ota_contract.hpp`):** App descriptor must match manifest version. Stable updates must be newer; explicit exceptions allow targeted same-core PR previews (`<stable>-PR-<N>`), same-core transitions to Dev (`x.y.z-dev.N`), and returns from Dev/PR to Release (including older stable cores from Dev). ConfigBlob v1 reserved bits persist explicit channel choice with downgrade compatibility.
- **Retained bootloader compatibility.** Before opening the inactive slot, both feed installs and direct uploads compare the app descriptor’s ESP-IDF version with the primary bootloader on flash. They read its descriptor or identify a descriptorless release bootloader by the target-specific reviewed SHA-256, image length and erased remainder. A known manifest bootloader also lets the check withdraw an incompatible offer before fetching the image. An older app SDK or unrecognized bootloader requires a compatible USB installation. A Dev app installed over an older Stable bootloader can return to a Stable app built with that bootloader’s SDK.
- **Probation timer:** `logic/health_gate.hpp` (`ota_runtime_health()`: Ready + NimBLE sync + sticky zero-reset + proven lease + fresh `55296 B` INTERNAL largest block) polls over `90 s` from `ota_gate` start (`600 s` timeout with missing lease keeps `PendingVerify` armed rather than rebooting for a router outage; setup never reaches Ready).
- **Health & restart confirmation:** Timed confirmation acquires `HealthCommit` and re-samples before marking. `OtaConfigRestartGuard` (`ConfigRestart`) on changed MQTT/Syslog borrows the lease to confirm `PendingVerify` when healthy (WiFi refuses while pending/unknown; setup, VIN/key recovery, rollback, watchdogs, brownouts and cleanup-unknown resources never confirm; only a held operation owner reads `Operation` after `coordinator_done` + worker `Ack`/writer quiescence).
- **Update & identity admission:** Blank-otadata first boot initializes `VALID` only if metadata write succeeds; `UNDEFINED` is non-probation. Identity mutations require Stable (`OtaIdentityMutationGuard`, `503` otherwise). Update admission checks `esp_ota_get_state_partition()` under the operation gate before worker creation (`409` on `NEW`/`PENDING_VERIFY` or busy; `503` on unknown state/unavailable/entry memory refusal, withdrawing stale offers; `500` on startup fail; terminal worker-start errors publish before releasing gate; `/status.ota.verification` is an atomic cached snapshot only).
- **Layout & flashing safety:** Two `0x1f0000` app slots start at `0x20000` ([build contracts](DEVELOPMENT.md#build-and-evidence-contracts), [publication trust](SECURITY.md#release-pipeline-and-trust-boundaries)). OTA writes only the inactive slot and `otadata` (bootloader, partition table and NVS stay untouched); **Clean flash** and merged writes erase NVS ([retention](SECURITY.md#nvs-retention), [USB delivery](DEVELOPMENT.md#delivery)).

## Pinned tesla-ble and native orchestration

All targets build pinned `yoziru/tesla-ble` `v6.4.0` with active hash-checked patches (`0004–0008`, documented in [ADR-0005](adr/0005-tesla-ble-seam.md) and [ADR-0002](adr/0002-idf6-mbedtls4-crypto-seam.md)). NimBLE SMP/bonding is compiled out (`CONFIG_BT_NIMBLE_SECURITY_ENABLE=n`; peer SMP drops with `rc=6` = unsupported SMP, not OOM); C3/S3 also disable controller security, advertising and DTM (`ADV:0, ..., DTM:0, ..., SMP:0`).

The firmware drives `TeslaBLE::Client` directly from `main/logic/` framing, UUID/session tracking and an 8-slot command runner (`VCSEC auth → sleep probe → wake → Infotainment auth → payload`, 2-byte BE framing, inter-chunk timeout; upstream `Vehicle` estimator/C5 support unused).
- Encrypted VCSEC requires an initialized peer secret and non-empty request hash. Missing context, bad tags or repeated counters (including `0`) drop before protobuf, sleep or callbacks without plaintext fallback (passive plaintext `VehicleStatus` stays separate; native retries rebuild and sign fresh UUID/counter bytes).
- Key rotation wipes/exports bounded PEM, rolls back failed persistence and journals `key_rotate` (armed `key_rotate` or uncertain probe blocks signing; interrupted rotation clears `key_created` before clearing journal). VIN transitions use `vin_txn` so power loss never pairs a new VIN with old keys/sessions.

## Home Assistant MQTT bridge

`mqtt_ha.cpp` runs in `mqtt_pub` reading caches only (no command subscriptions). Discovery rounds snapshot active IPv4 for configuration links (omitted if missing or changed); presence-aware templates emit `None` for unknown values; `boot_time` requires NTP authority; stack minima add no entities.

Saving a changed broker reserves the configuration restart gate first. A transient worker pauses the bridge (freeing any active TLS session before checking INTERNAL contiguous heap) and tests the candidate with the same SDK client ID (`8192 B` task stack for `mqtts://`, `6144 B` SDK default for `mqtt://`). Before a clean disconnect cancels its last will, the bridge publishes retained `offline` to its current broker. An in-flight publish, pending QoS 1 messages or a failed offline write defers the probe. HTTP waits up to `8 s`. Only HTTP can commit, so a late worker result cannot persist a timed-out submission. The worker keeps exclusive probe ownership through SDK shutdown and callback retirement. The publisher then restarts its original client, retrying SDK startup failures. OTA operations (`ota_update.cpp`) share the same stop/resume state machine for active `mqtts://` bridges (waiting briefly up to `1 s` for in-flight publish/outbox drain or resume, reclaiming `ResumeDue` directly on back-to-back check→update transitions, and releasing back to `ResumeDue` when the OTA lease finishes without rebooting).

On reconnect, the publisher sends `discovery → online → state`. Invalid domains publish `{}` once per connection (rearmed on reconnect), sticky JSON ownership prevents partial retained objects, build/publish failures rearm, and the task feeds the `60 s` TWDT at loop boundaries and after each completed publish ([Topics](API.md#mqtt-topics), [Setup](USER_GUIDE.md#home-assistant-mqtt), [TLS](SECURITY.md#mqtt-transport)).

## Crash diagnostics

`diag_crash.cpp` captures once before service tasks: a bounded shared reader admits the partition header, verifies SHA-256 via PSA, checks serialized ELF identity, then reads target TCB/frame ABI. SDK boot parsing and DRAM capture stay off, foreign or unverified dumps survive boot, and RISC-V does not invent stack unwinding.

Boot metadata sits in immutable fixed arrays (no dynamic payload allocation). Live readers recheck atomic admission after building a view, and query errors suppress current-build summaries and downloads for that boot. Notable or unverified crash reports emit bounded `CRASH` ERROR records with running/dump ELF hashes (ordinary or dismissed reports emit none). Export and deletion share one nonblocking request token across I/O without a leaf lock: deletion marks outcome uncertain and revokes admission before erase, and only confirmed absence or erase permits dismissal ([API](API.md#diagnostic-export-and-heap-trend)).

## Syslog forwarder

Mirrors console lines to the RAM ring and a fixed `24`-item queue (`SyslogMsg`: `256 B` payload + `2 B` length = `258 B`). `diag_vprintf_` formats directly into one stack `SyslogMsg`, checks `diag_capture_context_safe_()` (also used by stack HWM sampling) to skip ISR/critical/nonrunning-scheduler contexts under `dropped_lines`, and runs unconditional MQTT URI error replacement on Serial. RFC5424 facility `user` maps `E/W/I/D/V` → `3/4/6/7` (unrecognized → info; boot replay marks `BOOT` INFO, `CRASH` ERROR from live snapshot so dismissed crashes never replay; best-effort, [unredacted](SECURITY.md#syslog-and-diagnostic-export)).

- **Ring lock & exports:** Ring lock covers bounded copies and sink snapshots only; sinks run after unlock. Chunked exports bind append count + clear epoch, drop wrapped first lines and redact overlong lines whole; recognized V1 library and identifier-bearing app records flatten embedded CR/LF in the ring copy, and the boot sink replaces known MQTT URI parse errors before all sinks even if ring lock fails ([API](API.md#diagnostic-export-and-heap-trend)).
- **Resolution & reachability:** DNS resolves and reprobes every ~`10 s` (delivery requires resolution, not the advisory TCP probe). Reachability runs an `800 ms` non-blocking TCP connect probe on the configured port (clean close without `SO_LINGER`, held `60 s` on success to avoid `TIME_WAIT` churn; no ARP or ICMP ping), logging only transitions and rejecting `syslog:` lines to prevent loops.
- **Startup gate:** `syslog_start_gate.hpp` publishes the process-lifetime queue only after task creation succeeds.

## Heap-exhaustion watchdog (last-resort escalation)

Subsystem teardown cannot reliably reclaim fragmented live heap while callbacks own resources, so bounded local recovery handles transient OOM and a capped recorded restart handles sustained failure.

`heap_supervisor.cpp` starts after BootGuard before optional Syslog/Ethernet/portal, needing no Vehicle handle/lock (survives stalled/dead vehicle loop, portal, SafeMode, Fatal). Every `30 s` (`kRecoverySampleMs`), it samples INTERNAL 8-bit largest block: `<4096 B` (`4 KiB`) for `300000 ms` (`5 min`) requests restart; any sample `>=4096 B` resets elapsed time (wrap-safe monotonic ms; `ota_is_busy()` does not reset critical elapsed time, and max `300000 ms` writer grace applies from first critical sample before requesting writer abort without stealing its owner or restarting pre-quiescence; cleanup quarantine never delays an admitted restart).

Samples feed the `.noinit` retained trend after critical evaluation under a zero-wait mutex (no network, storage or logging under lock; optional failure never blocks the watchdog; INFO logs report `free`, `largest_block`, `min_free`, `internal_largest` and separate `supervisor_min_stack`).
- Restart requires a `FaultRestart` lease, a fresh post-CAS INTERNAL/OTA check, raw `Stable` verification and two confirmed commits (`tesla_cfg/boot_fails` increment, then `reboot_why=heap:<n>`, using the [shared restart ledger](#boot-loop-safe-mode)).
- Missing or unreadable counters refuse reset; failed reservations or reason writes retry after `5 min`; confirmed reservations are never undone; a sealed lease parks across logging, `300 ms` Syslog yield and returning restart.
- `Pending`/`unknown` image states never confirm or restart, and a confirmed 30-min healthy clear resets the diagnostic streak without reopening closed vehicle windows.

## WiFi / LAN connectivity

`net.cpp` owns WiFi and W5500 Ethernet; `net_link.hpp` selects the active transport from leases (Ethernet preferred; both may coexist on hot-plug; each keeps its own gateway-reachability baseline).

- **Bring-up (ESP32-S3 W5500 + fallback):** Cache T-Dongle detection before driving any W5500 pin (GPIO5 display conflict); audit every candidate's SPI/INT/RST pins against all later boards. Before first start, failed prerequisites clean up only confirmed steps; after start attempt, cleanup does best-effort stop and retains the graph until reset for fatal boot (no WiFi fallback on fatal init). Normal fallback triggers after `4 s` without PHY link or `3 × 20 s` DHCP intervals (wired DHCP before fallback skips WiFi init and preserves trial backup). W5500 polls at `10 ms` (S3-only, no INT/RST); Ethernet route priority `128` wins off-subnet traffic (on-subnet lwIP uses first matching netif; [board mappings](USER_GUIDE.md#wired-networking-optional-esp32s3)).
- **Boot & portal:**
  - Boot tries WiFi for `30 s` or `10` fast fails before opening the portal; a late Ethernet lease during a WiFi trial defers rollback and preserves the backup.
  - The terminal portal stays open until its form or Improv Wi-Fi Serial over USB (`provisioning_run()` on `app_main`, which switches temporarily to `WIFI_MODE_APSTA` to scan/verify station WiFi and commits via `OtaConfigRestartGuard`) saves credentials and reboots. Boot enters it if neither a WiFi STA nor a started Ethernet driver can retry, or if boot cannot confirm a WiFi rollback and has seen no lease. In the rollback case, `portal_open` disarms a running STA and switches its driver directly to `WIFI_MODE_AP`.
  - The retrying portal waits for a wired lease if only Ethernet is running. Closing that AP stops and deinitializes WiFi before wired boot continues. With a running STA, the portal uses APSTA (`logic/setup_portal.hpp`) and retries credentials at `30 s`, doubling to `5 min`. A connected AP client pauses new attempts before the `30 min` cap. The STA event handler retains unused retries.
- **Runtime reconnect & Ethernet handover:**
  - In the retrying portal, either lease closes the AP and lets boot continue. The AP also closes after `10 min` without a client or `30 min` total, while boot keeps waiting for a lease. Close failures retry with backoff.
  - `IP_EVENT_STA_LOST_IP` and `IP_EVENT_ETH_LOST_IP` clear the affected lease (Ethernet link/lease loss rearms STA), and a lease for the exact station credentials clears their pending backup.
  - A late wired lease interrupts an active station trial; its loss starts a fresh rollback window even if the lease disappears before the station wait returns or before boot hands the trial to the supervisor, where two authentication-refusal checkpoints or the `180 s` deadline restore the saved pair and reboot after confirmed persistence.
- **Gateway ICMP watchdog:** The `30 s` gateway watchdog recovers (disconnects WiFi or restarts Ethernet, never reboots) after `2` completed no-reply probes when link is up and that exact `(transport, lease_generation, gateway_IPv4)` previously answered at least once (link-down/IP-change clears streak; ping uses persistent generation-owned state with `PendingEnd` quarantine on double-timeout until worker exit).

## Sleep / link-state (the single source of truth)

`VehicleController::link_state()` drives web UI, `/status`, MCP, MQTT, `wake_up` and unreachable `charging_state`:

| State | Proof |
|---|---|
| `AWAKE` | Live Infotainment telemetry `<60 s` old |
| `ASLEEP` | No live data; uninterrupted VCSEC `ASLEEP` held `~120 s` and BLE reachability `<150 s` |
| `IDLE` | Reachable within `150 s`, without proven sleep or fresh Infotainment data |
| `UNREACHABLE` | No BLE reachability within `150 s` and no live Infotainment data within `60 s` |

- **Unknown & raw VCSEC rules:** Pre-evidence state is unknown/omitted. Raw VCSEC `AWAKE` never proves `AWAKE`; `AWAKE`/`UNKNOWN` reset `ASLEEP` debounce (`next_asleep_since`/`vcsec_asleep_proven`). Plaintext `GET_STATUS` probes outside the active window must not open Infotainment or wake (and do not prove session auth).
- **Connection scheduling & GAP lifecycle retries:**
  - `ble_phase.hpp` supplies `connecting`/`waiting` deadlines (`connecting` wins overlap; `0` = now; `ble_row.hpp` matches shipped JS; listing/warm-up/manual scans arm no countdown). Scheduling enforces caller deadlines, a `15 s` warm-up throttle, `30 s` supervisor idle after health probes, and auto-enrollment backoff (no global explicit-wake debounce; GAP connect-start fail resumes scanning).
  - `stop_connecting()` cancels in-flight GAP connects (`ble_gap_conn_cancel`); `on_gap_event` restarts scanning on `BLE_GAP_EVENT_DISC_COMPLETE` while connect intent remains (deferring via `scan_pending_` on lock contention). `service_pending()` recovers wedged connects (`>=15 s` without GAP completion), `BLE_HS_EBUSY` scan-start collisions, zombie handles after repeated `BLE_HS_ENOTCONN`, and contested `scan_pending_` retries (consecutive identical scan-start failure codes log `WARN` at most once per `60 s`).
- **Cache-only exceptions & failure classification:** Exceptions to cache-only reads are `body_controller_state` (foreground plaintext `GET_STATUS`) and `/status` (saves unknown guarded `paired_at` once; queries local HCI RSSI). Failure classification uses freshest valid target advert (`connectable_us`, tie-broken `last_us`: none = out of range, non-connectable = BLE limit, connectable-but-failed = connect fail; `90 s` UI history; named `SCAN_RSP` never freshens stale primary connectability).

## Startup and recovery

### Startup failure policy (normative)

`runtime_admission.hpp` transitions `Booting → Ready` only after all essential services (NVS, controller primitives/tasks, network/watchdog, NimBLE host-sync ack, primary HTTP, early heap supervisor, OTA gate) and both vehicle tasks (`vehicle_loop`, `auto_pair`) succeed (`SafeMode`/`Fatal` are terminal; HTTP/MCP vehicle routes fail `503` pre-Ready; post-admission host reset/sync loss blocks confirmation).
- Fatal `PendingVerify` yields past temporary owners, re-queries under `FaultRestart`, and marks invalid without confirmation (uncertain rollback retains lease; `Stable`/unknown releases and parks).
- VIN-journal repair and WiFi rollback hold `ConfigRestart` across mutation + reboot without confirming images; initial-key recovery keeps its identity owner. Optional MQTT/Syslog contain failures and degrade cleanly; pre-HTTP `Fatal` logs only to available sinks ([recovery steps](USER_GUIDE.md#safe-mode-and-fatal-startup)).

### Boot-loop safe mode

`kBootFailThreshold = 4` unhealthy restarts before a qualified `1800 s` (`30 min`) normal run latches `SafeMode` (network, UI and OTA stay up; BLE, vehicle, auto-pair and MQTT stay down).
- `tesla_cfg/boot_fails` (canonical decimal, saturates at `100`) is the shared ledger: faults increment even beside a heap breadcrumb, verified heap SW boots keep prior charge, and non-Clean legacy enrollment floors at `max(old_counter, heap_streak)` before charging (`5`-unit bound starts there).
- Counter/parse/exception failures enter `SafeMode`, unknown resets or `Reason Error` veto clears, and known Clean exits require a valid read plus confirmed zero.

- **Healthy-run qualification (`1800 s`):** `logic/heap_supervision.hpp` requires continuous `64`-bit monotonic samples (`<=60 s` gaps, else interval resets): `Ready` pre-BLE-read, current host sync, zero sticky host resets, successful `vehicle_loop` iteration within `60 s`, network lease, INTERNAL largest `>=4096 B` and no active OTA (sleeping/unpaired eligible without probe/wake; runner/parse failures do not count as progress; `Fatal` marks terminal first).
- **Clear & alternating budget:** Only a completed `1800 s` run lets `HealthCommit` re-check health + counter and write durable zero (refilling RAM mirror/streak; failures retry no faster than `5 min`; `SafeMode`/portal/Fatal/uptime-only never clear). From verified zero, alternating heap/fault boots share 5 units (`H/F/H/F/H` hits `SafeMode` at 4, allows one final Stable heap recovery at 5, then refuses; does not block external resets, unrelated SafeMode faults, or Clean exits; [recovery steps](USER_GUIDE.md#safe-mode-and-fatal-startup)).

### Live stack-headroom evidence

`stack_watch.cpp` records current-task high-water minima across `24` context lanes packed into a `24 B` atomic bank via strong CAS (`C3` uses SDK interrupt-masked 32-bit atomics; other targets require lock-free 32-bit atomics; stack scans precede CAS with zero allocation, logging or mutex waits).
- Values are conservative `256 B` lower bounds (`0` = `0–255 B`, `null` = unsampled, `>=15872` saturates); consumers emit `stack_min_free_quantum_bytes:256` and never use the bank for health, restart or command admission (the supervisor keeps its separate exact own-stack sample).
- `test/stack_context_hook_owners.json` (`test/test_stack_context_hooks.py`) pins entry-to-lane mappings including the fixed `PingNet` callback. Task entries, loop scopes and pre-delete/restart hooks complement callback exit scopes; logger exit refuses ISR/critical/nonrunning-scheduler/no-task contexts and aggregates caller tasks (`OtaParser` likewise aggregates coordinator-caller parser callbacks, separate from `ota_net`).

### Clock authority and session establishment

Boot restores a validated `last_time` checkpoint when below the floor (`1700000000`). BLE sessions establish in RAM via `SessionInfo` (stored `SessionInfo` provides durable pairing evidence; [ADR-0005](adr/0005-tesla-ble-seam.md)). Durable `key_created`, `paired_at` (first NTP-authorized status observation of stored session, not pairing event; failed saves retry later) and MQTT `boot_time` require `clock_is_authoritative()` (`time_sync.hpp`), set only by validated NTP (browser `/set_time` is non-authoritative and never writes `last_time`; restored checkpoints are non-authoritative; historical plausible dates remain readable without invented provenance). Date getters require `(1600000000, ceiling)` (`ceiling` = `year + 10` from build date, or `2033-01-01` from `2023` fallback when build date is omitted; browser/NTP floor is `1700000000`; values at/beyond ceiling are rejected).

`sntp_sync_time` (on lwIP `tiT`) shares a static boot mutex with browser time (`IMMED` mode, `100 ms` admission wait, NTP sets authority once before release; early `gettimeofday` initializes libc locks before producers; no storage/logging/time-formatting on `tiT`), updates atomic synced seconds with release ordering, emits sync/error log, and defers checkpoint NVS/formatting/logs to `heap_supervisor` via `clock_service_ntp_checkpoint()` (`try/catch` contained; first sync + every `6 h`, `>=5 min` retry spacing; records attempt before fallible work and success only after NVS confirm; failed sync never clears authority).

## Pairing lifecycle / invalidation

Requires a 17-char VIN (else supervisor idles and scans list-only; no manual enrollment endpoint; [User guide](USER_GUIDE.md#pairing-and-identity)). `paired` = stored VCSEC session (not fresh car acceptance).
- Remote faults and command errors set volatile `reauth` without erasing sessions or rotating keys. `poll_existing_key_()` invalidates only RAM VCSEC peer/runner state (`invalidate_vcsec_ram_session_()`, failing closed on lock timeout while keeping NVS and Infotainment intact so live sessions renegotiate `SessionInfo`; healthy probes clear `reauth`).
- Confirmed session absence or a persistent recovery hint allows same-key enrollment via `logic/auto_enrollment.hpp` (`60/120/240/300 s` pre-I/O backoff, unchanged by healthy/hint oscillation). It rechecks VIN, runtime, key and session under command FIFO + Stable OTA gate using `Background`, `NoWakeFail`, zero immediate BLE retries, and no wake or Infotainment (NVS existence probes cache while read errors retry).
- Forced keygen and VIN changes clear sessions and cache (changed VIN drops BLE MAC and reboots; same VIN no-ops).

- **Cached recovery (`logic/runtime_admission.hpp`, `logic/identity_recovery.hpp`):** `runtime_admission.hpp` packs admission state + first coarse `fatal_component` into one atomic byte (`boot_fatal` publishes before rollback/diag); `identity_recovery.hpp` feeds cache-only HTTP/MQTT `identity_state` (`ok` = Ready without a known local recovery block, not usable key/session/car acceptance).
- **`AutomaticCommitReload`:** Only an ambiguous commit on the locked automatic first-key path publishes `AutomaticCommitReload`. The pairing task may trigger one reload after `ConfigRestart` lock, `100 ms` command-mutex check, fresh Ready/identity facts, raw `VALID`/`UNDEFINED` image state, readable `key_rotate` journal, and `Ready → Ready+claim` CAS in that atomic byte (command mutex unlocks before logging/delay/reboot; Fatal winning first refuses; local failure or returning restart parks with sealed lock; never confirms `PendingVerify`; next boot replays journal recovery and `HaltAfterEmptyRecovery` blocks auto-regen if empty; pre-HTTP recovery requires USB).
- **`SessionInfo` & availability:**
  - Existing peers require identical vehicle pubkey + HMAC check with retained secret (even if `session_valid==false`; key mismatch aborts before peer/storage edits; explicit reset clears binding; [ADR-0005](adr/0005-tesla-ble-seam.md#established-session-continuity-2026-10-23)). Verified `SessionInfo` sets RAM peer/tracker before best-effort NVS save (write failure records persistence error without discarding usable RAM session).
  - `logic/session_availability.hpp` publishes `identity_epoch_`-bound status (`session_available` = usable VCSEC RAM; Infotainment availability is diagnostic only). `ASLEEP` / `SendWake` marks `info_session_` stale and clears diagnostic Infotainment availability while keeping `Peer` material; link loss, cleanup or repair clears affected RAM cache while command cancel preserves it; NimBLE posts fixed `LinkUp` only while the vehicle task materializes and persists MAC outside shared locks.

## Configuration durability

HTTP/UI cap new MQTT/Syslog targets at `64` UTF-8 bytes, MQTT username at `64` UTF-8 bytes and MQTT password at `128` UTF-8 bytes; ConfigBlob preserves existing targets up to `120 B` across unrelated saves (WiFi trials/rollback included; reader bound stays `256 B`; >`120 B` is unsupported and never silently truncated; setup replaces WiFi and retires trial state without rollback; downgrade to an old `64 B` writer with >`64 B` targets is unsupported). Adaptive encoding writes `TKC1` v1 whenever `mqtt_user` and `mqtt_pass` are both empty (preserving downgrade compatibility to older v1 builds) and writes `TKC1` v2 atomically when runtime MQTT credentials are present (clear MQTT credentials before downgrading to a pre-v2 build).
- Encoder uses a private static `768 B` scratch buffer guarded by a nonblocking permit (no wait, vehicle or cache lock; busy returns false; all exits wipe via `volatile`).
- `cfg_load_state()` accepts one CRC-checked blob (legacy per-key load runs only when blob is strictly absent; corrupt or unreadable blobs fail closed); `cfg_load_for_update()` rejects the whole snapshot on **any** unreadable legacy key when blob is absent (empty values stay valid; saves commit blob before best-effort legacy mirrors).

## HTTP request-body and allocator-failure contract

Shared body reader enforces a `15 s` monotonic receive budget (unchecked by progress) plus `5 s` socket timeout (~`20 s` max excluding scheduling; 2 consecutive recoverable timeouts cap); late/incomplete bodies never parse or persist, both adapters shut down read-side on failure, and wildcard sends `Connection: close` retiring every body-bearing connection (plus dispatched `/ota/check` and `/ota/update` with `content_len==0`; captive preflight fails return `ESP_FAIL`). `read_body_result()` distinguishes empty/oversize/OOM/recv-fail (`2 KiB` cap; `/ota/upload` streams separately). Captive `POST /save` caps at `1024 B` (`400` pre-parse on empty/oversize/fail).

`json_syntax.hpp` validates UTF-8/escapes, depth ≤`16`, no `U+0000` and single document before `cJSON` (valid syntax returning null = OOM; three HTTP materializers cap values at `64`, excluding keys, while syntax errors keep priority; manifest materializer stays unlimited); `json_input_validation.hpp` enforces unique decoded keys and canonical decimal strings across REST/MCP. Arguments copy out and body/tree free before BLE/probe/NVS/restart; MQTT/Syslog/WiFi run authoritative config load (plus MQTT probe) and changed submissions take `ConfigRestart` before save (WiFi acquires pre-compare; captive `/save` loads/checks VIN pre-lease without LAN probe; `""` disables MQTT/Syslog).

`JsonBuilder` failures discard the tree; pre-effect OOM returns `503` fallback. Mutations hold `HttpEffectReply` (`logic/effect_reply.hpp`) inside `GuardedReq` across unwind:
- `http_effect_reply.hpp` emits allocation-free fixed JSON on post-effect OOM, latches terminal before headers or chunks (stopping retries after outer catch), consumes once-only restart continuations (`ConfigRestart` stays held; `IdentityMutation` seals `OtaIdentityMutationGuard` across unwind until reboot), and never retries effects ([REST classes](API.md#response-classes), [MCP errors](MCP.md#json-rpc-error-codes)).
- During active OTA download/flash, time, MQTT, Syslog, WiFi and channel mutations return `409` before body intake (entry snapshot). Because OTA checks hold the operation gate, changed MQTT/Syslog and WiFi return `409` on `ConfigRestart`, key/VIN return `503`, and crash clear/dismiss stay unguarded.

**MCP endpoint (`/mcp`):** Shares `command_registry.hpp` bounds, `command_exec.cpp` dispatch, `get_charge_state` admission, `handle_all`/`GuardedReq` containment, static cJSON registry refs, and pre-work tree release ([MCP](MCP.md)).

## Concurrency (normative contract)

New code must fit this contract or revise it with implementation and evidence in the same change.
- **Scope & Evidence:** Configured stack sizes, compiler frame baselines (`4096 B`), finite source/allocation-matrix checks and host multi-boot/mock tests verify structure and deterministic seams only—they do not establish target runtime stack/RAM/timing margins, physical power-cut/flash durability, or live vehicle acceptance (which require pinned 4-target IDF builds and explicit bench tests; [test scope](../test/README.md#whats-not-covered-by-design)).

### Lock hierarchy (`VehicleController`)

| Primitive | Kind | Protects |
|---|---|---|
| `command_mutex_` | mutex, RAII | one whole command/query transaction and command FIFO generation; for `set_charging_amps`, the action and the verifying ChargeState poll are one transaction |
| `vehicle_mutex_` | mutex, RAII (`SemGuard`) | runtime `client_` and command-runner access (payload build/dispatch, `drive_command_runner_`, `process_rx_frame_`); exclusive pre-publication initialization is described below |
| `cache_mutex_` | mutex, RAII, leaf | the `last_known_*` caches (`std::string` members ⇒ an unlocked copy is torn-read UB) |
| `result_mutex_` | mutex, RAII, leaf | the externally visible `last_error_` snapshot HTTP/MCP read after a foreground command |
| `CommandCompletion::sem` | per-request binary semaphore, shared ownership | fixed callback result/error record and generation-checked completion, signalled even after its catch-all |
| `StatusCompletion::sem` | per-request binary semaphore, shared ownership | fixed status-success fields and a fixed 96-byte error buffer (`kErrorCapacity`) written atomically with generation checks and catch-all semantics |
| `ble_events_.mux` | dedicated `portMUX`, bounded POD and lock-free timer read | every ready/queue push, pop and clear; same-generation/window RX bytes pack into 16 static 244-byte cells; arrival and empty-queue timestamps are linearized here; ordered link barriers; unlock before generation/Client/runner/storage/link work |
| `telemetry_pending_mux_` | `portMUX`, innermost, POD only | the fixed latest-value nanopb mailboxes, pending mask and charging-amps feedback generation written synchronously by tesla-ble callbacks |

Order for identity/OTA-coordinated work: operation gate (atomic exclusive owner, non-blocking) → `command_mutex_` → `vehicle_mutex_`. Cache/result locks are independent leaves. `init()` builds/probes `client_` before publishing BLE callbacks/tasks; post-publication access requires `vehicle_mutex_` (no raw-pointer escape). Use `tk::SemGuard`/`MutexGuard` and `InFlightGuard`.

- **`ble_events_.mux` & `telemetry_pending_mux_`:** Neither permits semaphore waits, allocation, logging, parsing or callbacks. `ble_events_.mux` accepts `1..244 B` callbacks all-or-nothing into `16 × 244 B` static cells (`3 s` coalescing window; RX arrival uses allocation/lock-free `esp_timer_get_time()` linearized with empty-queue expiry; Vehicle pops `<=20 B` per read; fixed `256 B` cell / `32 B` pop / `4100 B` queue limits; `2050 B` framed response uses 9 cells; old `LinkDown` is a barrier, `LinkUp`/RX require current generation; overflow clears/resets fail-closed).
- **Vehicle & completion rules:**
  - Never hold `vehicle_mutex_` across completion-semaphore waits (synchronous `10 ms`-chunked BLE writes and best-effort session saves hold it). Background enqueue rechecks `cmd_in_flight_` under `vehicle_mutex_`; `clear_session_and_cache_()` takes `vehicle_mutex_` internally (never call while holding it).
  - Shared `CommandCompletion`/`StatusCompletion` survive timeouts with generation checks, write fixed buffers and signal even after catch-all without logging or allocating. Synchronous runner callbacks run under `vehicle_mutex_` (Vehicle task or caller cancel), copy bounded error bytes before signalling, and are not NimBLE/SDK C callbacks. `cmd_in_flight_` (under `command_mutex_`) pauses background work without ordering other fields.

### Other synchronization owners

Separate subsystem owners (no single global nesting order); keep diagnostic/cache locks as leaves with zero network, storage, logging or external sinks underneath:

| Primitive | Protects / permitted context |
|---|---|
| `BleClient::scan_mutex_` | fixed nearby/primary-advertisement caches; host callbacks try with zero wait, task readers use bounded waits |
| `BleClient::intent_mutex_` | connect/cancel, discovery and CCCD readiness transitions; host callbacks try with zero wait and fail/drop/retry on contention |
| `BleClient::link_mux_` | `portMUX_TYPE` innermost leaf serializing `connection_generation_` odd/even snapshots and handle publication/retirement across `on_reset`, `BLE_GAP_EVENT_CONNECT`/`DISCONNECT`, and `service_pending()` without blocking, allocation, logging or callbacks |
| `BleClient::write_mutex_` | outbound BLE chunk sequence; task-side bounded acquisition, including calls made under Vehicle ownership |
| `BleClient::client_mutex_` | peer-address metadata; zero-wait callback publication and bounded task snapshots |
| diagnostic `s_mtx` | ring bytes, append/clear generation and sink snapshots; capture uses zero wait and counts dropped lines, sinks run after unlock |
| Syslog `s_status_mtx` | resolved/reachable/error snapshot; error strings may allocate, so RAII releases on failure |
| Syslog queue | the boot-published fixed queue lives until reboot |
| OTA `s_lock` | bounded POD status/offer/notes copy/update; hashing and SDK/network/storage work run after unlock |
| OTA shared operation gate | mutually exclusive Ota, IdentityMutation, FaultRestart, HealthCommit or ConfigRestart owner; refusals do not acquire another owner's operation |
| heap-trend `mutex()` | retained ring adoption, carry, seal and bounded snapshots; adoption logging runs after unlock, with no NVS or network operation under this lock |

Diagnostic/OTA mutex handles publish atomically (snapshotted once by consumers; boot-owned handles/queues never delete; completion records and ping end ack own their async lifetime).

### Task fault containment and explicit watchdog retirement

Task iteration catches hold a `16 B` task-local fault state across passes (first logs immediately, subsequent `>=30 s` monotonic with saturating suppressed count; advances before sink; outer catch logs terminal exit; optional telemetry round isolates snapshot/builders in a non-inlined frame). Both `mqtt_pub` and `vehicle_loop` use `tk::TaskWatchdogSubscription` to verify TWDT removal before self-deletion (unconfirmed cleanup parks without replaying work, logs once, feeds, and samples stack on `vehicle_loop`). `net_wd` contains iteration faults, clears gateway proof, and keeps persistent ping owners/semaphores across pending late completions.

### HTTP request serialization

One `esp_http_server` task runs synchronous handlers: commands can hold it up to their budget (`20 s` default), auto-enrollment uses `auto_pair`, and identity operations can also wait on `command_mutex_`. Concurrent status/UI/evcc clients queue behind active handlers—size client timeouts for queueing + operation (a client timeout never proves command failure or authorizes auto-retry).

### Task inventory

Project priorities live in `task_config.hpp`; stacks live at creation sites (narrative inventory; reviewed alongside source edits):

| Task | Priority | Stack | Created in | Purpose |
|---|---|---|---|---|
| `vehicle_loop` | `kPrioVehicleLoop` = 5 | 10240 | `vehicle_ctrl.cpp` (fn: `vehicle_telemetry.cpp`) | drain fixed NimBLE Link/RX events, drive `drive_command_runner_()`, parse deferred telemetry after unlock, rotating NO_WAKE poll, sleep gating, BLE-fault link reset |
| `captive_dns` | `kPrioCaptiveDns` = 5 | 4096 | `provisioning.cpp` | captive-portal DNS (setup-AP mode only; vehicle stack not running) |
| `ota` | `kPrioOta` = 5 | 8192 | `ota_update.cpp` | transient install coordinator; sole OTA writer/lease owner |
| `ota_chk` | `kPrioOtaCheck` = 5 | 8192 | `ota_update.cpp` | transient metadata coordinator; same operation/lease rules |
| `ota_net` | `kPrioOta` = 5 | 8192 | `ota_update.cpp` (fn: `ota_transport.cpp`) | one network-only context; quarantined until actual cleanup Ack |
| `auto_pair` | `kPrioAutoPair` = 4 | 8192 | `vehicle_ctrl.cpp` (fn: `vehicle_pairing.cpp`) | pairing supervisor: status/health probes and bounded automatic same-key enrollment |
| `net_wd` | `kPrioWifiWatchdog` = 4 | 3072 | `net.cpp` | ghost-link watchdog (forces the active transport to re-establish, never reboots) |
| `mqtt_pub` | `kPrioMqttPub` = 4 | 6144 | `mqtt_ha.cpp` | MQTT/HA publisher (reads the caches) |
| `mqtt_probe` | `kPrioMqttPub` = 4 | 6144 | `http_config.cpp` | temporary broker test and SDK teardown; the `mqtt_probe_event` lane samples both worker and SDK callback |
| `ota_gate` | `kPrioOtaGate` = 3 | 3072 | `main.cpp` | one-shot OTA rollback health gate (polls every 5 s; commits on proven link and the shared `ImageConfirmation` INTERNAL-largest requirement from `logic/ota_recovery_memory.hpp` past 90 s under the shared owner, gives up at 600 s) |
| `heapsup` | `kPrioHeapSupervisor` = 4 | 3072 | `heap_supervisor.cpp` | essential early independent INTERNAL heap sampling/recovery and qualified healthy-counter maintenance; own stack observation, no Vehicle handle |
| `syslog_task` | `kPrioSyslog` = 3 | 6144 | `syslog.cpp` | best-effort UDP Syslog forwarder (opt-in; degraded-not-fatal on a failed start) |

OTA roles reuse the `8192 B` stack limit and are non-essential. Vehicle/`auto_pair` startup uses `Creating→Running/Cancelled` acknowledgement (on second-create fail, first self-deletes—never cross-core delete—after TWDT unwind, then waits for runtime admission).

IDF/library tasks also run project code (configured/default sizes shared across the 4 targets; review generated `sdkconfig` on SDK/config changes):

| Context | Stack source | Project work |
|---|---|---|
| `app_main` | `CONFIG_ESP_MAIN_TASK_STACK_SIZE=8192` | startup and ownership publication |
| NimBLE host | `CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE=8192` | GAP/GATT/lifecycle callbacks; Link/RX adapters copy bounded bytes/barriers into the static mailbox, remaining callbacks use zero-wait locks |
| primary HTTP server | `http_server.cpp`: `config.stack_size=8192` | synchronous REST/MCP/UI/diagnostic handlers |
| setup HTTP server | `provisioning.cpp`: `hcfg.stack_size=6144` | setup form handlers, while the vehicle stack is down |
| ESP timer task | `CONFIG_ESP_TIMER_TASK_STACK_SIZE=3584` | `ble_scan` timeout callback (not an ISR or the FreeRTOS timer service) |
| default event loop | `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE=2304` | WiFi/IP/Ethernet lifecycle callbacks (including terminal setup `improv_sta_event_handler`) |
| ESP-MQTT client tasks | locked component `MQTT_TASK_STACK`, default 6144 (`mqtts://` sets `cfg.task.stack_size=8192` via `logic/mqtt_uri.hpp`) | publisher events and the transient configuration broker-probe callback in `http_config.cpp` |
| ping session task | project leaves `ESP_PING_DEFAULT_CONFIG()` task settings unchanged | network-watchdog ping completion callback |
| lwIP task | `CONFIG_LWIP_TCPIP_TASK_STACK_SIZE=3072` | `sntp_sync_time` clock update, atomic checkpoint publication and sync/error status log (no checkpoint NVS or time formatting) |

SDK also owns FreeRTOS `timer_svc` (`CONFIG_FREERTOS_TIMER_TASK_STACK_DEPTH=2048`) and driver tasks.

### Atomics doctrine

Use atomics for independent cross-task scalars (`volatile` provides no happens-before edge); multi-field snapshots and strings require mutexes. Default to `seq_cst`; explicit `acquire`/`release` pairs must document the ownership/publication edge (relaxed counters/samples never order other fields; memory-order edits require reviewing both sides).

### Exception containment (normative)

Exceptions must never escape C/RTOS frames. Vehicle and MQTT loops contain expected failures with RAII cleanup + retry delays (outer boundary may stop); `net_wd` deletes itself on unexpected outer catch without auto-resume; OTA jobs publish terminal errors; callbacks catch locally (terminal `catch (...)`) or pass fixed-buffer/C/atomic audits while keeping host/timer locks zero-wait; `app_main` contains fatal startup failures. `test_runtime_boundary_contract.py` derives tasks/callbacks from source registrations and rejects hidden or runtime-selected boundaries.
