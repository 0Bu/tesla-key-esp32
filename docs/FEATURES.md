# Feature catalog

Implementation index. `logic/` paths are under `main/`. See the [ESP-IDF inventory](ESP_IDF_MATRIX.md) for SDK coverage.

## 1. Boot, crash forensics and recovery

Architecture: [boot-loop safe mode and recovery](ARCHITECTURE.md#boot-loop-safe-mode).

| Feature | Where | Prevents |
|---|---|---|
| Shared OTA entry and confirmation recovery policy | `logic/ota_recovery_memory.hpp`, `main/ota_recovery_memory.hpp`, `main/ota_update.cpp`, `main/ota_transport.cpp`; [reference contract](ARCHITECTURE.md) | Divergent entry/confirmation decisions, retained post-check heap pinning and unsafe heap estimates |
| Normal-boot crypto, ISR and shared GDMA pre-warm, skipped in safe mode | `logic/crypto_warmup.hpp`, `main/crypto_warmup.hpp`, `main/main.cpp` (`warm_crypto_runtime_`); [memory admission](ARCHITECTURE.md#ota-self-update) | Lazy IDF process-lifetime crypto allocations bisecting the contiguous INTERNAL free block during the first TLS handshake |
| ESP32-C3, ESP32-S3 and classic esp32 INTERNAL RAM budget for OTA | `sdkconfig.defaults.esp32c3`, `sdkconfig.defaults.esp32s3`, `sdkconfig.defaults.esp32`, `main/diag_log.cpp`; [architecture](ARCHITECTURE.md#ota-self-update), [ESP-IDF matrix](ESP_IDF_MATRIX.md#used-esp-idf-and-espressif-features) | OTA refusal or rollback from fragmented INTERNAL memory |
| ESP32-C6 flash budget for the OTA slot | `sdkconfig.defaults.esp32c6`, `sdkconfig.defaults` (unused SDK trims); [size contract](DEVELOPMENT.md#build-and-evidence-contracts), [ESP-IDF matrix](ESP_IDF_MATRIX.md#used-esp-idf-and-espressif-features) | Signed images overflowing the OTA slot |
| Shared reset-reason capture | `main/main.cpp`, `main/diag_crash.cpp`, `logic/reset_reason.hpp` | Unattributed reboots or inconsistent reset labels |
| Core dump to flash | `sdkconfig.defaults` (`ESP_COREDUMP_ENABLE_TO_FLASH`), `partitions.csv` (`coredump`, 48 KB at `0x12000`), `main/diag_crash.cpp` | Loss of panic evidence after restart |
| Bounded crash identity and summary | `logic/coredump_image.hpp`, `logic/crashinfo.hpp`, `main/coredump_hash.hpp`, `main/diag_crash.cpp` | Unchecked dump offsets and foreign-build ABI parsing |
| Preserved foreign or unverified dumps | `main/diag_crash.cpp`, `main/http_status.cpp` | Erasing evidence or advertising unverified current-build dumps |
| Request-owned crash export/deletion | `main/diag_crash.cpp`, `main/http_status.cpp`, `logic/effect_reply.hpp` | Deletion racing export or reporting false success |
| Boot-loop safe mode | `main/safe_mode.cpp`, `logic/boot_guard.hpp`, `logic/heap_supervision.hpp`, `main/heap_supervisor.cpp`, `main/vehicle_ctrl.cpp` `init_safe_mode`, `main/www/app.js` | Repeated automatic resets without proven recovery |
| Independent heap recovery | `main/heap_supervisor.cpp`, `logic/heap_watchdog.hpp`, `logic/heap_supervision.hpp`, `main/reboot_reason.hpp` | Stalled Vehicle task blocking heap recovery |
| Task watchdog (TWDT) | `sdkconfig.defaults` (60 s, `PANIC=y`), `vehicle_loop` and `mqtt_pub`; `main/mqtt_ha.cpp` feeds after each completed publish | Blocked task activity escaping heap supervision |
| Stack-overflow watchpoint | `sdkconfig.defaults` (`FREERTOS_WATCHPOINT_END_OF_STACK`) | Stack overruns corrupting adjacent memory |
| Stack-headroom telemetry for task and callback contexts | `main/stack_watch.cpp`, `logic/stack_context.hpp`, `logic/stack_sample_codec.hpp`, `logic/status_model.hpp`; [context semantics](API.md) | Unobserved stack growth in tasks and callbacks |
| OTA rollback health gate | `logic/health_gate.hpp` ordered sampler, `logic/net_link.hpp`, `main/net.cpp` (`net_has_live_ip`), `main/main.cpp` `ota_health_gate_task`, `main/ota_update.cpp` (`ota_runtime_health`, `OtaIdentityMutationGuard`, `OtaHealthCommitGuard`, `OtaConfigRestartGuard`) | Confirming OTA without a live IP or stable runtime health |
| Default-off configuration-only USB maintenance | `logic/config_repair.hpp`, `main/config_repair{,_console}.cpp`, `main/config_repair_store.hpp`, separate build/role/artifact and exchange controls; [recovery contract](CONFIG_RECOVERY.md) | Unqualified writes, identity loss and uncertain-write replay |
| Essential-startup failure | `main/boot_fatal.hpp` (defined in `main/main.cpp`) | Partially initialized runtime reported as ready |
| Atomic vehicle-task start and runtime admission | `logic/task_start_gate.hpp`, `logic/runtime_admission.hpp`, `main/runtime_admission.cpp`; [recovery](ARCHITECTURE.md#boot-loop-safe-mode) | Vehicle work before both tasks are admitted |

## 2. Configuration and storage

Security: [NVS retention](SECURITY.md#nvs-retention).

| Feature | Where | Prevents |
|---|---|---|
| Request-local mutation replies | `logic/effect_reply.hpp`, `main/http_effect_reply.hpp`, HTTP/MCP handlers; [API](API.md#response-classes) | Lost effects, duplicate replies and lost restart continuation |
| Atomic CRC config blob (adaptive v1/v2) and bounded save buffer | `logic/config_store.hpp`, `logic/service_target_limits.hpp`, `main/config_blob.cpp` | Torn settings, shared scratch corruption, truncated values, and unnecessary v1 downgrade breakage |
| Legacy per-key fallback | `logic/nvs_string_load.hpp`, `logic/nvs_blob_load.hpp`, `main/nvs_storage.cpp`, `main/config_blob.cpp` `cfg_load()`, `cfg_load_for_update()` | Partial legacy data overwriting durable configuration |
| `[[nodiscard]]` NVS writes | `main/nvs_storage.hpp` + `-Werror=unused-result` | Silently ignoring persistent write errors |
| Exact fail-closed NVS registry | `logic/nvs_contract.hpp`, `main/nvs_storage.cpp`, `scripts/check-nvs-contract.py`, `test/test_nvs_storage.cpp` | Unknown keys, storage collisions and invalid persistence APIs |
| Request-scoped VCSEC replies and synchronized timeout latch | `logic/vcsec_response.hpp`, `logic/status_completion.hpp`, `main/vehicle_telemetry.cpp`, `logic/command_runner.hpp` | Late or passive status completing an unrelated request, or a timeout racing callback error publication |
| Cached VCSEC pairing evidence and on-demand authentication after boot | `main/nvs_storage.{cpp,hpp}`, `main/vehicle_pairing.cpp`, `main/vehicle_ctrl.cpp`; [session policy](adr/0005-tesla-ble-seam.md#native-execution-framing-and-session-reuse) | Repeated flash-backed presence queries and reuse of outdated peer state after boot |
| RAM session availability independent of persistence | `main/logic/session_availability.hpp`, `main/vehicle_telemetry.cpp`, `main/vehicle_pairing.cpp`, `logic/status_model.hpp`, `main/mqtt_payloads.hpp`, `main/mcp_json_payloads.hpp`; [runtime contract](ARCHITECTURE.md#pairing-lifecycle--invalidation) | Failed persistence disabling a usable live session |
| WiFi credential rollback | `logic/wifi_rollback.hpp`, `main/main.cpp`, `main/net.cpp`, `main/config_blob.cpp`, `main/heap_supervisor.cpp`, `POST /set_wifi` | Invalid credentials, loss of the rollback backup on Ethernet, or a later outage leaving WiFi recovery deferred |
| Request-owned configuration restart and image result | `logic/config_commit.hpp`, `logic/effect_reply.hpp`, `main/ota_update.cpp`, HTTP config/common handlers, `main/provisioning.cpp` | Durable writes before admission or false OTA confirmation |
| Config survives OTA | `partitions.csv` (`nvs` at `0x9000`) | Loss of configuration and keys during OTA |
| Shared WiFi credential contract + safe host provisioning | `logic/wifi_credentials.hpp`, `main/provisioning.cpp`, `main/http_config.cpp`, `provision.py`; [storage](SECURITY.md#nvs-retention) | Invalid WiFi inputs, echoed credentials in error messages, credential redirection and destructive partial NVS writes |
| Runtime MQTT user/password auth with mandatory MQTTS, bounded broker test, 8 KiB TLS task stack, and OTA MQTTS pause/resume | `logic/mqtt_uri.hpp`, `logic/config_store.hpp`, `main/http_config.cpp` (`POST /set_mqtt`), `main/mqtt_ha.cpp`, `main/www/app.js`, `main/ota_update.cpp`, `main/main.cpp` | Plaintext credential leaks, embedded URI-userinfo leaks, testing the wrong port, client-ID collisions, live-TLS heap starvation during probes/OTA or boot task allocation, TLS handshake stack overflow, stale online availability, or slow cleanup blocking HTTP |
| Fail-closed HTTP body, JSON and config intake | `logic/http_body.hpp`, `logic/json_syntax.hpp`, `logic/config_request.hpp`, `main/json_input_validation.hpp`; [request contract](ARCHITECTURE.md#http-request-body-and-allocator-failure-contract) | Unbounded parsing and ambiguous input reaching effects |
| Ready-to-copy evcc vehicle configuration | `main/www/app.js`, `main/www/index.html`, `main/www/style.css`; `docs/examples/evcc-custom-vehicle.yaml`; [evcc setup](../README.md#3-connect-evcc) | Wrong host/VIN or stale evcc configuration |
| Cache-only vehicle_data/evcc read contract | `logic/vehicle_data.hpp`, `logic/charge_control.hpp`, `logic/active_window.hpp`, `logic/link_state.hpp`, `logic/units.hpp`, `main/vehicle_telemetry.cpp`, `main/http_api.cpp`; [API](API.md#vehicle-data) | Cache reads waking the car, asserting stale telemetry, or serving stale unreachable SoC values |
| MCP charge-cache availability | `main/vehicle_telemetry.cpp` `get_charge_state`, `main/mcp_server.cpp`, `main/mcp_json_payloads.hpp`; [MCP](MCP.md) | MCP bypassing shared charge-cache freshness rules |
| Shared HTTP/MCP command dispatch and JSON-RPC 2.0 boundary | `main/command_exec.cpp`, `logic/command_registry.hpp`, `logic/mcp.hpp`, `main/http_api.cpp`, `main/mcp_server.cpp`; [API](API.md#commands), [MCP](MCP.md) | Divergent REST/MCP command bounds, unknown arguments and uncontained JSON-RPC errors |
| Single-source HA discovery registry | `logic/mqtt_discovery_registry.hpp`, `logic/ha_templates.hpp`, `logic/units.hpp`, `main/mqtt_ha.cpp`, `main/mqtt_payloads.hpp`, `test/test_mqtt_json_publish.cpp` | Discovery metadata, retired-entity clears, and retained state diverging |
| Fail-closed retained MQTT JSON | `main/mqtt_ha.cpp`, `logic/mqtt_state_lifecycle.hpp`, `main/mqtt_json_publish.hpp`, `main/mqtt_payloads.hpp`; [storage](SECURITY.md#nvs-retention) | Partial retained JSON and lost stale-state clears |
| Vehicle-stable HA identity | `logic/ha_identity.hpp`, `main/mqtt_ha.cpp` | Duplicate HA device identity after board replacement |

## 3. Security

Security: [security model](SECURITY.md).

| Feature | Where | Prevents |
|---|---|---|
| Signed OTA (Secure Boot v2 RSA-3072, no hardware Secure Boot) | `sdkconfig.defaults`, `scripts/ci-build-all.sh`, `ci-sign-artifacts.sh`; [security](SECURITY.md) | Unsigned firmware or substituted signing authority |
| Provenance-bound signed PR previews | `.github/workflows/signed-pr-preview.yml`, `pr-preview-cleanup.yml`, `scripts/check-pr-preview-served.py`, `.agents/skills/flash-esp32/SKILL.md`; [served acceptance](DEVELOPMENT.md#served-pr-preview-acceptance), [security](SECURITY.md) | Signing foreign or stale source and leaving stale previews |
| Transactional key rotation + automatic same-key enrollment | `main/vehicle_pairing.cpp`, `main/provisioning.cpp`, `logic/key_rotation.hpp`, `logic/auto_enrollment.hpp`, `logic/vin.hpp`, `logic/vin_transition.hpp`, `main/main.cpp`; [pairing](USER_GUIDE.md#pairing-and-identity) | Reusing old keys/sessions across an identity change |
| Tesla protocol and patch known-answer gate | `test/tesla_protocol_vectors.test.mjs`, `test/test_tesla_ble_harness.cpp`, `scripts/test-tesla-ble-harness.sh`; [security](SECURITY.md) | Wire, key and response-authentication regressions |
| Existing-peer SessionInfo continuity | `patches/tesla-ble/0008-bind-existing-session-info-key.patch`, `main/vehicle_telemetry.cpp`, `test/test_tesla_ble_harness.cpp`; [lifetime](adr/0005-tesla-ble-seam.md#established-session-continuity-2026-10-23) | Refresh replacing an established peer's trusted key |
| Exact patch source admission | `CMakeLists.txt`, `scripts/apply-tesla-ble-patches.py`, `scripts/tesla-ble-patch-state.json`, `scripts/check-dependency-contract.py` | Fuzzy patches and stale admission state |
| Exact dependency source admission | `cmake/admit-dependency-sources.cmake`, `scripts/dependency_source.py`, `scripts/nanopb-source.json`, `test/test_dependency_sources.py`, `test/test_dependency_cmake.py`, `test/test_dependency_process.py`; [source/cache contract](DEVELOPMENT.md#exact-dependency-source-admission) | Mutable dependencies and unowned Git/cache inputs |
| Bounded dependency crypto/logging failures | `patches/tesla-ble/0006-port-crypto-bindings-to-psa.patch`, `CMakeLists.txt`, `test/test_dependency_guards.py`; [protocol seam](adr/0005-tesla-ble-seam.md) | Leaking failed decrypt output or evaluating disabled logs |
| Generation-bound deferred BLE command readiness | `logic/ble_readiness.hpp`, `logic/ble_deferred_event.hpp`, `main/ble_client.{cpp,hpp}`; [security](SECURITY.md) | Premature readiness and stale BLE handle events |
| Deterministic BLE RX/TX framing and bounded deferred storage | `logic/rx_framing.hpp`, `logic/ble_deferred_queue.hpp`, `main/vehicle_ctrl.{cpp,hpp}`, `main/vehicle_telemetry.cpp`, `test/test_tesla_ble_harness.cpp`, `test/ble_deferred_delivery_fixture.hpp` | Lost RX timing, invalid frames and duplicate TX prefix |
| Bounded BLE command runner and execution uncertainty | `logic/command_runner.hpp`, `logic/command_fault.hpp`, `logic/command_deadline.hpp`, `logic/ble_dispatcher.hpp`, `logic/session_state.hpp`, `main/vehicle_commands.cpp`, `main/vehicle_telemetry.cpp`; [protocol contract](adr/0005-tesla-ble-seam.md) | Deadline renewal, stranded slots and uncertain command replay |
| Contextual charging no-op outcomes | `logic/command_result.hpp`, `logic/command_runner.hpp`, `main/vehicle_commands.cpp`, REST/MCP and web UI; [API](API.md#commands) | Treating already-satisfied results as physical transitions |
| Acknowledged NimBLE host startup | `logic/nimble_start_gate.hpp`, `main/ble_client.{cpp,hpp}`, `main/main.cpp`, `main/ota_update.cpp` | OTA confirmation without acknowledged NimBLE startup |
| Channel, manifest and retained-bootloader checks before app-only OTA | `logic/ota_contract.hpp`, `main/ota_update.cpp`, `main/ota_writer.cpp`, `main/ota_bootloader_references.hpp` | Offering an incompatible known release or writing an image that the installed bootloader cannot start |
| Bounded exact OTA manifest intake | `logic/ota_contract.hpp`, `logic/ota_changelog_range.hpp`, `main/ota_manifest.hpp`; [security](SECURITY.md) | Ambiguous metadata and unbounded memory use |
| OTA buffer lifetimes | `main/ota_update.cpp`, `main/ota_coordinator.{hpp,cpp}`, `main/ota_http.{hpp,cpp}`, `main/http_ota.cpp`, `main/www/app.js`; [architecture](ARCHITECTURE.md#ota-self-update) | HTTP scratch, keep-alive sockets, oversized pre-TLS reserves, retained operations, UI polls and OTA allocations overlapping |
| Confirmed OTA offer, exact image binding and post-reboot verification | `logic/ota_contract.hpp`, `main/ota_update.cpp`, `main/ota_manifest.hpp`, `main/ota_hash.hpp`, `main/ota_writer.cpp`, `main/http_ota.cpp`, `main/www/app.js`, `scripts/build-pages.sh`, `scripts/check-pages-manifest.py`; [API](API.md), [architecture](ARCHITECTURE.md#ota-self-update) | Applying expired confirmation or a substituted image, or reporting success on a previous boot, same-version rollback, or unconfirmed image |
| INTERNAL largest-block TLS attempt admission | `logic/tls_memory.hpp`, `logic/mqtt_uri.hpp`, `logic/ota_recovery_memory.hpp`, `main/ota_transport.cpp`; [architecture](ARCHITECTURE.md#ota-self-update) | Starting TLS without enough contiguous memory |
| Absolute OTA lifetime and quarantined transport | `logic/ota_lifetime.hpp`, `main/ota_update.cpp`, `main/ota_transport.{hpp,cpp}`, `main/ota_http.cpp`, `main/ota_coordinator.cpp`, `main/ota_writer.cpp`; [architecture](ARCHITECTURE.md#ota-self-update) | Trickled data renewing deadlines or stale writer access |
| Compile-time HTTPS OTA endpoints | `logic/ota_contract.hpp`, `main/ota_update.cpp` | Plaintext firmware or manifest fetch |
| Dev-only direct signed HTTP app upload, advertised by MCP | `logic/ota_contract.hpp`, `main/http_ota.cpp`, `main/ota_update.cpp`, `main/ota_coordinator.cpp`, `main/ota_writer.cpp`, `main/mcp_server.cpp`; [API](API.md#direct-signed-firmware-upload) | Release upload and bypassed signature/probation checks |
| Local OTA evidence and one-upload execution | `scripts/dev-ota-upload.py`, `test/test_dev_ota_upload.py`; global `$esp32-ota`, [local test workflow](DEVELOPMENT.md#local-ota-test-before-merge) | Unbound build/target or repeated uncertain writes |
| Coherent allocation-free OTA status lock | `main/ota_update.cpp`, `test/test_runtime_boundary_contract.py` | Mixed-generation status or allocation under its lock |
| Fresh OTA probation admission and cached verification diagnostics | `logic/health_gate.hpp`, `logic/ota_contract.hpp`, `main/ota_update.cpp`, `main/http_ota.cpp`, `main/http_status.cpp` | New installs before image verification |
| OTA update channel (Release vs Dev) | `logic/ota_contract.hpp`, `main/ota_update.cpp`, `main/http_ota.cpp`; [security](SECURITY.md) | Unintended Dev updates on production boards |
| Firmware row: channel modal + on-demand check | `main/www/app.js`, `main/www/index.html`, `main/www/style.css`, `test/web_ui_http.test.mjs`, `test/web_ui_browser_gate.py` | Hidden refusals or inaccessible OTA controls |
| Readable 3-line color-coded device settings and keyboard feedback | `main/www/index.html`, `main/www/app.js`, `main/www/style.css`, `test/web_ui_http.test.mjs`, `test/web_ui_browser_gate.py` | Clipped warnings, ambiguous row status, lost focus or feedback below 4.5:1 contrast |
| Bug-report redaction | `logic/redact.hpp`, `main/diag_log.cpp`, `GET /status?redact=1`, `GET /diag?redact=1`; `test/test_diagnostic_export_guidance.py` | Exposing vehicle, network or credential data in reports |
| Device-bound HTTP origin/Host checks and UI frame denial | `logic/http_origin.hpp`, `logic/http_route.hpp`, `logic/device_hostname.hpp`, `main/http_server.cpp`, `main/http_status.cpp`; [HTTP exposure](SECURITY.md#http-api-exposure) | Foreign browser mutations and framed controls |
| Private wake capture | `scripts/capture_wake.py` | Publishing raw VIN and authenticated BLE frames |
| Restricted setup-AP surface | `main/provisioning.cpp` | Management routes exposed through the open AP |
| Charging-Manager-only key role | `main/vehicle_pairing.cpp` | Unnecessary vehicle body privileges |
| No BLE link-layer pairing or bonding | `sdkconfig.defaults` (`CONFIG_BT_NIMBLE_SECURITY_ENABLE=n`), `scripts/check-build-gate-contract.py` (also refuses a per-target override); [ATT/SMP departures](adr/0005-tesla-ble-seam.md#2-platform-forced-departures-and-reference-deviations) | Unauthenticated SMP and excess C6 code |

The device HTTP API has no authentication or TLS; use it only on a trusted LAN
([security model](SECURITY.md#http-api-exposure)).

## 4. Network

Architecture: [WiFi and LAN connectivity](ARCHITECTURE.md#wifi--lan-connectivity).

| Feature | Where | Prevents |
|---|---|---|
| Captive portal | `main/provisioning.cpp`, `logic/captive.hpp` | Captive detection and DNS answer errors |
| ESP32-C3 WiFi power ceiling from startup | `sdkconfig.defaults.esp32c3` (`ESP_PHY_MAX_WIFI_TX_POWER`); [hardware limits](USER_GUIDE.md#hardware) | High transmit power during C3 startup |
| Recoverable setup portal | `main/provisioning.cpp`, `logic/setup_portal.hpp`, `main/main.cpp`, `main/net.cpp` | Stuck setup or an indefinitely open recovery AP |
| SPI Ethernet (W5500) | `main/net.cpp` (`CONFIG_TESLA_ETH_ENABLED`), `logic/eth_board.hpp`, `main/Kconfig.projbuild`; [network](ARCHITECTURE.md#wifi--lan-connectivity) | WiFi/BLE contention and callbacks using freed resources |
| One image, multiple boards | `main/board.{cpp,hpp}`, `logic/eth_board.hpp` | W5500 probes driving the T-Dongle display pin |
| Transport seam | `main/net.hpp`, `main/net.cpp`, `logic/net_link.hpp` | Runtime paths assuming every lease is WiFi |
| Gateway ICMP watchdog | `main/net.cpp` `net_watchdog_task`, `logic/net_link.hpp` `watch_step()` | A broken LAN link with no disconnect event |
| Generation-owned ICMP probe | `logic/ping_probe.hpp`, `main/ping_probe.hpp`, `main/net.cpp` | Late callbacks using retired state and incomplete probes triggering recovery |
| Endless runtime reconnect | `main/net.cpp` `wifi_event_handler` | Temporary outages forcing setup unnecessarily |
| mDNS + DHCP hostname, privacy-bounded TXT | `main/main.cpp` | Manual discovery or broadcasting the VIN |
| Firmware-started ATT MTU exchange, bounded writes | `logic/ble_chunk.hpp`, `main/ble_client.{cpp,hpp}`, `sdkconfig.defaults` (`BT_NIMBLE_ATT_PREFERRED_MTU`); [ADR-0005 §2](adr/0005-tesla-ble-seam.md#2-platform-forced-departures-and-reference-deviations) | Oversize ATT writes and truncated response fragments |
| Bounded climate refresh priority | `logic/telemetry_poll.hpp`, `main/vehicle_telemetry.cpp`; [scheduling](ARCHITECTURE.md#read-only-telemetry-and-command-correctness) | Missed climate refresh or starvation of other domains |
| Bounded ChargeState probes after a charging pause | `logic/wake_poll.hpp`, `main/vehicle_telemetry.cpp`; [scheduling](ARCHITECTURE.md#read-only-telemetry-and-command-correctness) | A frozen SoC after charging resumes through the EVSE |
| Bounded incomplete-ChargeState bootstrap retries | `logic/wake_poll.hpp`, `logic/vehicle_data.hpp`, `main/vehicle_telemetry.cpp`; [scheduling](ARCHITECTURE.md#read-only-telemetry-and-command-correctness) | Incomplete ChargeState latching null evcc fields, unsent requests exhausting retries, or repeated companion drive polls |
| NTP authority, bounded checkpoints and temporary browser-clock fallback | `main/main.cpp`, `logic/clock_policy.hpp`, `main/time_sync.hpp`, `POST /set_time`, `main/mqtt_ha.cpp` | Untrusted time becoming durable or breaking TLS |
| UDP Syslog (RFC 5424) | `main/syslog.cpp`, `logic/syslog_policy.hpp`, `main/www/app.js` | Invalid collector addresses and loss of reboot diagnostics |
| Commit-gated Syslog queue lifetime | `logic/syslog_start_gate.hpp`, `main/syslog.cpp` | Consumers touching uncommitted or freed queue state |
| Bounded iteration-fault reporting | `logic/iteration_fault.hpp`, `main/runtime_fault_log.hpp`; vehicle task catches | Repeated fault reports flooding log sinks |
| Bounded boot crash records | `logic/bootlog.hpp`, `main/diag_crash.cpp`, `main/syslog.cpp` | Truncated crash identity and final frames |
| Syslog boot replay | `logic/bootlog.hpp`, `logic/syslog_policy.hpp`, `main/syslog.cpp` | Lost boot evidence or replay of dismissed reports |

## 5. Diagnostics and observability

API: [management and diagnostics](API.md#management).

| Feature | Where | Prevents |
|---|---|---|
| Cached recovery visibility and owned automatic commit reload | `logic/runtime_admission.hpp`, `logic/identity_recovery.hpp`, `logic/key_rotation.hpp`, `logic/status_model.hpp`, `main/runtime_admission.cpp`, `main/http_status.cpp`, `main/mqtt_payloads.hpp`, `main/mqtt_ha.cpp`, `main/vehicle_pairing.cpp`, `main/www/app.js`; `test/test_identity_recovery_contract.py` | Inconsistent recovery status or repeated automatic reloads |
| `/status.sys` block | `logic/status_model.hpp`, `main/http_status.cpp` | Missing board identity and numeric reset reason |
| `/status.last_crash` | `logic/status_model.hpp`, `main/diag_crash.cpp` | Crash diagnosis requiring serial access |
| 24-hour heap trend (`GET /heap`) | `logic/heap_history.hpp`, `logic/heap_json_stream.hpp`, `logic/uptime.hpp`, `main/heap_trend.cpp`, `main/heap_supervisor.cpp` | Leaked or fragmented heap hidden by one sample |
| Trend survives restart | `main/heap_trend.cpp` (`__NOINIT_ATTR`), `logic/heap_history.hpp` `HeapPersist` | Restart erasing the memory trend explaining it |
| Observable best-effort log capture | `main/diag_log.cpp`, `main/syslog.cpp`, `logic/status_model.hpp`; `test/test_runtime_boundaries.cpp` | Blocking log producers and hiding dropped lines |
| HTTP request logs with fixed route and command names | `main/logic/http_route.hpp`, `main/http_server.cpp`, `main/http_api.cpp`; [log privacy](SECURITY.md#syslog-and-diagnostic-export) | VINs and caller-supplied URL or header values entering request logs |
| In-RAM diag ring (`GET /diag`) | `main/diag_log.cpp` (size `CONFIG_TESLA_DIAG_LOG_BYTES`, `main/Kconfig.projbuild`), `main/http_status.cpp` | Network log reads holding the ring lock |
| MQTT device diagnostics | `main/mqtt_ha.cpp` | Missing reset, heap and stack fleet diagnostics |
| Explicit web-feed availability and gauge actions | `main/www/app.js`, `main/www/index.html`, `main/www/style.css`; `test/web_ui_http.test.mjs`, `web_ui_browser_gate.py` | Failed polling presenting stale data as live |
| Cache-aware vehicle status card with a compact telemetry footer | `main/www/app.js`, `main/www/index.html`, `main/www/style.css`; `test/web_ui_http.test.mjs`, `web_ui_browser_gate.py` | Attributing charger power to climate or presenting the last known charge level as a fresh reading |
| Golden-pinned `/status` contract | `logic/status_model.hpp`, `test/test_logic.cpp` | Silent status schema drift |
| Independent ChargeState freshness and post-command gauge confirmation | `logic/charge_control.hpp`, `logic/status_model.hpp`, `main/vehicle_ctrl.cpp`, `main/http_status.cpp`, `main/www/app.js`; [status API](API.md#status-fields) | Unrelated telemetry refreshing a stale charge sample or an older sample re-enabling the gauge after a command |
| evcc numeric field availability | `logic/vehicle_data.hpp`, `test/test_cjson_oom.cpp`; [vehicle data](API.md#vehicle-data) | Absent numbers reported as zero or invalid odometer success |

## 6. Build, test and CI

Workflow: [development and review](DEVELOPMENT.md).

| Feature | Where | Prevents |
|---|---|---|
| Runner-neutral agent policy and SHA-bound PR records | `AGENTS.md`, `.agents/`, `.github/PULL_REQUEST_TEMPLATE.md`, `tools/agent-hooks/`, `tools/agent-config/`, `scripts/with-host-python.sh`; [build and review](DEVELOPMENT.md) and [bounded read forms](DEVELOPMENT.md#standalone-read-checks) | Stale approval and publishing personal/private identifiers or non-English PR/docs content |
| `$deploy` carries user authorization through publication and passive USB `tesla-key-esp32` bench detection/acceptance (skipping without prompting when absent, ambiguous or foreign) | `AGENTS.md`, `.agents/skills/deploy/SKILL.md`, `.agents/skills/deploy-bench/SKILL.md`, `test/test_deploy_target.py`; [delivery](DEVELOPMENT.md#delivery) | Probing NVS through assumed offsets on unknown layouts, accidental overwrites of foreign firmware, or actions on an unidentified board or mismatched artifact |
| Shared app-only USB safety preflight | [Installed-layout proof](DEVELOPMENT.md#installed-layout-proof), `scripts/check-bootloader-compat.py`, `scripts/bootloader-references.json`, `scripts/lib-usb-flash.sh`, USB paths in `flash-esp32`, `ship` and `usb-recovery`; [retained bootloader](../.agents/skills/usb-recovery/SKILL.md#retained-bootloader-compatibility) | Incompatible bootloader, partition or slot writes |
| OTA acceptance tied to one boot | [Ship verification](../.agents/skills/ship/SKILL.md#5-verify--the-loop-is-closed-only-when-the-device-says-so), `GET /ota/status` | Combining health observations across boots |
| Resource-bounded, init-reaped build container with exact mounts | `scripts/idf-docker.sh`, `scripts/check-idf-container-mounts.py`, `scripts/check-build-gate-contract.py` | Unbounded build resources and writable external Git state |
| Explicit task retirement and fault containment | `main/task_watchdog_subscription.hpp`, `main/mqtt_ha.cpp`, `main/vehicle_telemetry.cpp` (current-task TWDT release), `main/net.cpp` (iteration proof reset with retained asynchronous ping ownership), `main/ble_client.{cpp,hpp}` (bounded callback faults); [host limits](../test/README.md#actual-task-and-runtime-layers) | Self-deleting a task before confirmed cleanup |
| Fail-closed host verification | `scripts/run-mock-tests.sh --require-all`, `run-sanitizer-tests.sh`, `run-fuzz-smoke.sh`; [test scope](../test/README.md) | Skipped required host/runtime/browser checks |
| Efficient complete host contracts | `test/test_runtime_boundary_contract.py`, `test/test_deploy_candidate.py`, `scripts/check-host-gate-contract.py`, `scripts/check-build-gate-contract.py`, `scripts/check-dependency-contract.py`, `scripts/test-build-contracts.sh`; [verification](DEVELOPMENT.md#validate-a-change) | Repeated fixture setup obscuring gate cost |
| Reuse of identical local host results | `scripts/run-local-checks.py`, `test/test_local_checks.py`; [local checks](DEVELOPMENT.md#validate-a-change) | Stale results and duplicate worktree checks |
| One cumulative CI scheduling decision | `.github/workflows/build.yml` (`prepare`), `scripts/check-workflow-policy.py` | Repeated upstream baseline reads and running publication test suites when no firmware is due |
| Pre-push local verification and PR records, with strict Renovate and digest-only browser-image merge/check exceptions | `scripts/check-local.sh`, `scripts/check-change-scope.py`, `tools/agent-hooks/pr_gates.py`, `tools/agent-hooks/require-pr-gates.sh`, `tools/agent-hooks/pr-gate-lib.sh`, `scripts/ci-heal.sh`, `.github/workflows/pr-policy.yml`, `.github/renovate.json`; [verification](DEVELOPMENT.md#validate-a-change) | Stale local evidence for project changes, unverified Dockerfile edits, or unrelated manual gates blocking allowlisted Renovate maintenance |
| Parallel trusted preview rebuild | `.github/workflows/signed-pr-preview.yml` (`preview-version`, `trusted-rebuild-target`, `trusted-rebuild`); [preview acceptance](DEVELOPMENT.md#served-pr-preview-acceptance) | Publication before all independent targets complete |
| Key-free immutable Release site recovery | `scripts/recover-release-pages.py`, `publish-pages-branch.sh` (`root-recovery`), `test/test_release_pages_recovery.py`; [recovery](DEVELOPMENT.md#recover-a-published-stable-site) | Re-signing immutable bytes or recovering a changed site |
| Generation-owned BLE lifecycle retries | `main/ble_client.{cpp,hpp}`, `logic/ble_readiness.hpp`, `logic/connect_outcome.hpp`, `logic/ble_phase.hpp`, `logic/link_state.hpp`, `main/vehicle_telemetry.cpp`, `test/test_ble_lifecycle.py` | Retired links, dropped connects, `ENOTCONN` zombies, or scan stops stranding reconnects |
| Split publication host gates and concurrent artifact assembly | `.github/workflows/build.yml` (`logic-harness`, `logic-test`, `build`, `independent-rebuild`, `publish`), `scripts/check-workflow-policy.py`, `scripts/check-release-assets.py`, `scripts/prepare-reused-release.py`; [publication](SECURITY.md#release-pipeline-and-trust-boundaries) | Signing before both host jobs and byte comparison pass, or mismatched reused Release assets |
| Four-target signed candidate admission before Pages writes | `.github/workflows/build.yml`, `scripts/check-workflow-policy.py`, `test/test_deploy_candidate.py` | Pages writes with missing or invalid production signatures |
| Linux-only browser execution, trusted keyboard and bounded startup | `test/web_ui_browser_gate.py`, `test/browser_cdp.py`, their policy/transport tests, `scripts/run-browser-tests-linux.sh`, `tools/browser/Dockerfile`, `scripts/run-mock-tests.sh` | Skipped browser coverage or broken keyboard activation |
| Repository/workflow lint with mutation canaries | `scripts/repo-lint.sh`, `check-workflow-policy.py`, `check-host-gate-contract.py`, `check-markdown-links.py` | Broken links, malformed workflows and fail-open gates |
| ESP-IDF matrix audit | `scripts/check-esp-idf-matrix.py` (via `repo-lint.sh`); [ESP-IDF matrix](ESP_IDF_MATRIX.md#what-the-gate-proves) | Inventory drift from IDF source and defaults |
| Fail-closed Web Serial installer with installed-firmware check | `docs/index.html`, `installer-bootstrap.mjs`, `esp-serial-flasher.mjs`, `web-installer.mjs`, `test/esp_serial_flasher.test.mjs`, `test/web_installer.test.mjs`; [NVS retention](SECURITY.md#nvs-retention) | Late serial writes after an inspection timeout, unsafe partition reads, accidental NVS erase and incompatible installs |
| Standalone Web Serial flasher and verified target stubs | `docs/esp-serial-flasher.mjs`, `docs/vendor/`, `scripts/verify-vendored-stub.sh`, `scripts/build-pages.sh`, `scripts/run-mock-tests.sh`, `build.yml` and `signed-pr-preview.yml` host gates; [third-party notices](THIRD_PARTY.md) | Third-party JS bundler supply-chain surface, mutable stub payloads and missing license notices |
| Post-Clean-flash Improv Wi-Fi Serial provisioning | `logic/improv_serial.hpp`, `main/provisioning.cpp`, `docs/improv-serial.mjs`, `docs/index.html`, `docs/web-installer.mjs`, `test/improv_serial.test.mjs`, `test/web_installer.test.mjs`, `test/test_logic.cpp`; [updates and recovery](USER_GUIDE.md#updates-and-recovery) | Manual setup-AP switching after a Clean flash, credential leakage on error, or unrequested serial probes on normal Flash |
| Single-open serial-port ownership | `docs/index.html`, `serial-port-release.mjs`, `web-installer.mjs`, `test/web_installer.test.mjs`, `test/serial_port_release.test.mjs`, `scripts/build-pages.sh` | Port lockup and overlapping serial operations |
| Trusted cleanup and runner-context bootstrap | `.github/workflows/pr-preview-cleanup.yml`, `bench-acceptance.yml`, `scripts/reconcile-pr-previews.sh`, `scripts/check-workflow-policy.py` | PR code gaining Pages write authority or stale `PR/<N>/` previews remaining |
| Release-bound signed Pages channel | `.github/workflows/build.yml`, `.github/workflows/signed-pr-preview.yml`, `.github/workflows/pr-preview-cleanup.yml`, `scripts/prefetch-idf-image.sh`, `scripts/pages_publish_control.py`, `scripts/check-pages-source.py`, `scripts/wait-pages-build.py`, `scripts/check-dev-pages.py`, `scripts/check-published-release.py`, `scripts/release-relevance.sh`; [delivery verification](../.agents/skills/ship/SKILL.md#4-select-target-then-usb-flash-or-ota); [build and review](DEVELOPMENT.md) | Mixed or stale served bytes, wrong Pages source and unverified deployment |
| Warning contract on `main/` | `main/CMakeLists.txt`, `test/test_runtime_boundary_contract.py` | Build warnings depending on SDK defaults |
| Browser presenter parity | `scripts/check-ble-row-parity.sh`, `logic/ble_row.hpp`, `test/web_presentation_reference.hpp` | JS and C++ presentation decisions diverging |
| Reproducible toolchain and complete effective-build graph | `esp-idf-toolchain.txt`, `.github/workflows/mirror-idf-image.yml`, `main/idf_component.yml`, `dependencies.lock.*`, `scripts/check-build-semantics.py`; [build and review](DEVELOPMENT.md) | Unpinned compilers, hidden inputs and unexpected flags |
| Closed OTA size profile | `main/CMakeLists.txt`, `scripts/check-build-semantics.py`; [per-role size-optimized source list](DEVELOPMENT.md#build-and-evidence-contracts) | Signed C6 overflow or overly broad optimization |
| Web asset pruning before gzip | `main/www/prune_css_comments.py`, `main/www/inline_assets.cmake`, `main/CMakeLists.txt`; [web assets](DEVELOPMENT.md#embedded-web-assets) | Flash waste and changed embedded source semantics |
| Artifact, partition and memory-budget identity | `scripts/check-build-artifact-inventory.py`, `check-build-gate-contract.py`, `check-partition-contract.py`; [build and review](DEVELOPMENT.md) | Invalid artifacts and unreviewed budget/layout growth |
| Reviewed memory-budget ratchets | `scripts/report-firmware-size.py`, `scripts/precheck-firmware.sh`, `check-firmware-size.sh`, `check-stack-usage.py`; [size rule](../.agents/rules/firmware-size-budget.md) | Budget drift and unreviewed 64 KiB size steps |
| Commit- and base-bound local push receipt | `.githooks/pre-push`, `scripts/check-local.sh`; [verification](DEVELOPMENT.md#validate-a-change) | Pushing an unverified candidate or repeating its build inside the push |
| Parallel reproducibility leg | `.github/workflows/build.yml` (`build-target` `leg` matrix, `build`), `scripts/check-reproducible-build.sh --emit`, `scripts/check-reproducible-artifacts.py`, `scripts/ci-build-verify.sh --skip-repro` | Unnecessary serial waits for independent rebuilds |
| Parallel Dev host checks | `.github/workflows/build.yml`, `scripts/run-mock-tests.sh`; [validation](DEVELOPMENT.md#validate-a-change) | Serial host checks delaying Dev signing after the builds finish |
| Early stop for superseded Dev builds | `.github/workflows/build.yml`, `scripts/run-current-dev.py`; [build and review](DEVELOPMENT.md#validate-a-change) | A superseded build holding the Dev queue until its publication check |
| Four targets, one tree | `logic/target.hpp`, `sdkconfig.defaults.*`, `scripts/ci-build-all.sh`, `.github/workflows/build.yml`, `scripts/release-relevance.sh` | Per-target drift and silently missing firmware jobs |
| Vehicle-free bench report ingest | `.github/workflows/bench-acceptance.yml`, `scripts/check-bench-acceptance.py`, `check-workflow-policy.py` | Importing private or mismatched reports as bench evidence |
