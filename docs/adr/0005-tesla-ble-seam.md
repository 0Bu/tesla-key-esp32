# ADR-0005: Own the BLE orchestration layer modelled on teslamotors/vehicle-command

**Status:** accepted
**Date:** 2026-09-20
**Supersedes:** [`0003-reject-replayed-tesla-responses.md`](0003-reject-replayed-tesla-responses.md)
**Relates to:** [`0002-idf6-mbedtls4-crypto-seam.md`](0002-idf6-mbedtls4-crypto-seam.md), Issue [#306](https://github.com/0Bu/tesla-key-esp32/issues/306), Issue [#61](https://github.com/0Bu/tesla-key-esp32/issues/61), Issue [#65](https://github.com/0Bu/tesla-key-esp32/issues/65), [`../ARCHITECTURE.md`](../ARCHITECTURE.md#pinned-tesla-ble-and-native-orchestration)

## Context

The firmware integrates `yoziru/tesla-ble` v6.4.0 as an ESP-IDF component. Upstream `tesla-ble` divides into two distinct layers:
1. **The protocol crypto core** (`client.h`, `peer.h`, `crypto_context.h`, generated Nanopb protobufs): handles P-256 ECDH, HMAC key derivation, AES-GCM encryption/decryption, and protobuf serialization.
2. **The vehicle orchestration layer** (`vehicle.cpp`, `tb_logging.cpp`): manages BLE stream reassembly, request-response dispatch, command queuing, authentication flows, and retry/timeout heuristics.

The protocol primitives remain upstream with the reviewed binding patches below. The upstream orchestration layer has proven fragile across repeated production incidents:
- **RX framing failure modes**: The upstream framing code in `vehicle.cpp` attempts heuristic recovery loops when bytes are corrupted or split unexpectedly, causing log floods (which required patch 0003 to rate-limit). Upstream's v5.1.4 response adds complex speculative scanning rather than deterministic framing.
- **Incomplete anti-replay protection**: Patch 0001 (and ADR-0003) were introduced to halt execution in `handle_carserver_message_` when `validate_response_counter()` detects a duplicate counter. However, ADR-0003's rationale was incomplete: unauthenticated CarServer responses carry `response_counter == 0`, bypassing the replay check entirely in `vehicle.cpp`.
- **Non-transactional key regeneration**: Upstream's `Vehicle::regenerate_key()` replaces the in-memory key before persistence without roll-back safety on storage error (requiring patch 0002).
- **Session counter monotonicity inversion**: Upstream forces lower reported counters rather than maintaining `max(local, reported)` as the reference requires (requiring patch 0005).
- **Dead code bloat**: Unused Parental Controls actions in the protobufs waste flash on size-constrained targets like `esp32c6` (requiring patch 0004).

Previously, patches 0001–0003 and 0005 patched `vehicle.cpp`; native orchestration retired
0001–0003 (and the `vehicle.cpp` part of 0005), leaving five active patches (`0004–0008`). Maintaining source
patches against an upstream orchestration layer couples transport quirks to protocol decoding.

### Normative Reference: `teslamotors/vehicle-command`

Tesla's official [`teslamotors/vehicle-command`](https://github.com/teslamotors/vehicle-command) repository is the authoritative, normative specification for vehicle BLE protocol behavior. Where `tesla-ble` and `vehicle-command` diverge, `vehicle-command` defines correct behavior.

## Decision

**Own the BLE orchestration layer in this firmware, replacing `vehicle.cpp`, while retaining `yoziru/tesla-ble`'s protocol crypto core upstream.**

### Dependency source provenance

Repository consumers admit the already selected nanopb commit before IDF component configuration
and before incremental component compilation. The native harness uses complete exact-commit
pristine caches and a separately verified Tesla patch work copy. The
[Development source/cache contract](../DEVELOPMENT.md#exact-dependency-source-admission) owns the
failure and offline rules. This is a build-provenance boundary: the Tesla pin, five patch bytes,
seven nanopb runtime digests, generated protocol bytes and wire/key/session behavior are unchanged.
It does not correct the upstream standalone tag-fetch path or establish hardware acceptance.

### Pairing recovery and enrollment

Remote VCSEC faults and command error text are advisory recovery signals, never authority to replace
the local key or erase persisted sessions. When an advisory `pairing_recovery_hint_` persists,
`poll_existing_key_()` invalidates only the in-memory VCSEC peer and runner session
(`invalidate_vcsec_ram_session_()`) before probing status, keeping persisted NVS sessions and keys
intact. With no manual enrollment endpoint, the supervisor probes status and automatically sends the
stored Charging Manager key with bounded backoff if a session is absent or the hint persists
(NFC-card and touchscreen approval are still required; local TX is not car approval, and `paired`
still means a stored VCSEC session).

Verified `SessionInfo` establishes the RAM peer and runner before best-effort persistence (save failure
keeps the RAM session usable and suppresses enrollment without a recovery hint). The identity-bound
cache exposes VCSEC `session_available` separately from durable `paired` plus per-domain runtime and
save metadata (`Infotainment` alone never implies global availability). Automatic key generation runs
only on verified first-boot key absence; identity changes remain explicit. This policy does not alter
Tesla BLE wire encoding, crypto, or NVS key/session formats.

The architecture is implemented according to the reference specifications:

### 1. Normative Reference Mapping

| Component | Reference Implementation | Firmware Implementation | Key Characteristics |
|---|---|---|---|
| **RX/TX Framing** | `pkg/connector/ble/ble.go:67-127` | `main/logic/rx_framing.hpp` (`tk::RxFramer`, `tk::build_ble_tx_frame`, `tk::is_well_formed_ble_frame`) | Deterministic 2-byte big-endian length prefix. RX discards the buffer on inter-chunk timeout (3000 ms as configured by `tk::CommandRunner`; see departures) or invalid length (0 or > 2048). No heuristic scanning or speculative probe loops. TX writes the tesla-ble builder output unchanged and refuses a structurally malformed frame. The ATT transport underneath departs from the reference: TX chunks are Write Commands, RX uses notifications, the firmware starts the MTU exchange but cannot accept one, and inbound ATT requests go unanswered (see §2). |
| **Message Dispatch** | `internal/dispatcher/dispatcher.go` | `main/logic/ble_dispatcher.hpp` (`tk::BleDispatcher`), `main/vehicle_telemetry.cpp` | Route responses by UUID and domain. Routable VCSEC attempts also require the exact request-scoped reply address and a live transmitted command phase; only that context permits an empty response UUID. Passive plaintext `VehicleStatus` updates sleep/wake state without satisfying a status poll or action. Auth, payload, `SleepProbe`, and the Infotainment wake prerequisite have distinct typed admission. |
| **Anti-Replay Window** | `internal/dispatcher/session.go:43-53` | `main/logic/ble_dispatcher.hpp`, `main/vehicle_telemetry.cpp` | Replay windows follow successful authentication, including counter zero. Plaintext retains its separate per-request rule. UUID routing precedes telemetry. |
| **Session & Auth State** | `internal/authentication/signer.go` | `main/logic/session_state.hpp` (`tk::SessionTracker`), `main/vehicle_commands.cpp` | Counter progression follows `max(local, reported)`. Zero in-house crypto (P-256 ECDH, HMAC and AES-GCM remain upstream in `TeslaBLE::Client`/`Peer`). Durable NVS format and keys are strictly preserved. |
| **Outcome Classification** | `pkg/vehicle/infotainment.go` (`getCarServerResponse`), `pkg/proxy/proxy.go` (`handleVehicleCommand`, `httpStatusCode`) | `main/logic/command_result.hpp`, `main/logic/command_runner.hpp` | Deliberate local compatibility policy: preserve exact `already_set`, and normalize only authenticated current charge-start/stop reason pairs. The reference reports nominal errors rather than these success exceptions; see the outcome-status departure in §2. |

### 2. Platform-Forced Departures and Reference Deviations

The reference is written in Go, relying on goroutines, runtime-managed channels, garbage collection, and dynamic heap allocation. On ESP32 with FreeRTOS and tight memory constraints (10240 B `vehicle_loop` stack), the following deliberate or inherited adaptations and departures from `vehicle-command` are made:

#### Admission and session policy

- **Response replay window (64 vs 32)**: The pinned `Peer`/`SlidingWindow` and native dispatcher retain 64 response counters, while the reference `internal/authentication/crypto.go` selects 32. Authentication still precedes either local replay admission; a wider retained window is not reference equivalence.
- **SessionInfo age and tag length**: The reference BLE connector allows 4 s handshake latency and the dispatcher rejects older responses. Native admission instead uses the transmitted request's phase/command deadlines, with 5 s step and 7 s response timeout constants; it does not implement a separate 4 s age check. Pinned `Client::verify_session_info_tag` also accepts a matching 16-byte HMAC prefix, in addition to the reference's full 32-byte tag. These inherited library/orchestration choices are retained here; no crypto or timeout change is implied.
- **Advertisement admission**: Named target adverts can start a connection even when their connectable flag is false. The reference rejects that flag as a connection-limit signal. Local failure classification uses the flag, but that diagnostic is not a scan-admission guard.
- **Request-counter rollover**: The reference signer refuses `0xffffffff` before incrementing. Pinned `Peer::increment_counter()` has no equivalent guard. Monotonic session updates do not establish rollover protection; changing the library behavior requires its own reviewed migration.
- **VCSEC UUID strictness**: The reference exempts VCSEC response UUIDs. This adapter permits an empty UUID only for the current request-scoped address/phase; a nonempty UUID must match the captured request. This is deliberately stricter attribution.
- **Implicit foreground wake**: `WakeIfNeeded` can insert a VCSEC wake before an Infotainment command. This local prerequisite policy is distinct from the reference's explicit wake call; background `NoWakeSkip`/`NoWakeFail` paths do not gain that permission.

The entries above were checked against [vehicle-command `83baa078`](https://github.com/teslamotors/vehicle-command/tree/83baa078e81d08982dd997b8c8e4644e33a046a8), pinned tesla-ble v6.4.0 and the native adapter. They document current departures, not hardware acceptance or fixes to them.

- **Charging-pause polling**: After a fresh charging state changes to `Stopped`, the firmware can
  schedule a bounded series of the existing `GetVehicleData` ChargeState request. Scheduling
  requires an existing BLE connection and a VCSEC `AWAKE` sample. The runner uses `NoWakeSkip`. See the
  [telemetry schedule](../ARCHITECTURE.md#read-only-telemetry-and-command-correctness).

#### Native execution, framing and session reuse

- **Connection ownership**: Failed GAP connection attempts preserve link and runtime session state.
  An established disconnect publishes `LinkDown`, and an established disconnect or reset invalidates
  runtime sessions. Contested `BLE_GAP_EVENT_DISCONNECT` preserves `want_connect_` and defers scan
  reconciliation via `scan_pending_` (foreign/orphan handles cannot retire the active link);
  contested `BLE_GAP_EVENT_CONNECT` clears `connecting_`, retries failed `ble_gap_terminate` via
  `pending_terminate_handle_` in `service_pending()`, and sets `scan_pending_`. Deferred scan and
  termination retain the request's connection generation so they cannot retire a later link. Expired
  caller budgets are refused after the Vehicle-lock wait, before enqueue (never replaced with zero).
- **No goroutines / channels**: Replaced by a fixed byte-packing `logic/ble_deferred_queue.hpp` mailbox
  under its own short critical section and the single `vehicle_loop` execution thread. Adjacent RX
  bytes coalesce only within the same generation and a 3 s arrival window; first/last arrival times
  survive splitting and delayed consumption, and empty-queue/expiry-clock reads share the mailbox
  mux. Link records remain ordered barriers; pop slices stay at 20 bytes.
- **Bounded vector buffers**: `tk::RxFramer` limits frame payloads to 2048 bytes and buffered-data admission to 2562 bytes (payload + 2-byte header + 512-byte chunk headroom). This bounds buffered size, not `std::vector<uint8_t>` capacity.
- **Max frame length (2048 vs 1024 B)**: `ble.go:21` defines `maxBLEMessageSize = 1024`. tesla-ble used `Vehicle::MAX_MESSAGE_SIZE = 2048` (a `UniversalMessage_RoutableMessage` is ≤741 B); `kMaxFrameLength = 2048` retains that limit.
- **Inter-chunk timeout (3000 ms vs 1 s)**: `ble.go` drops a partial frame after `rxTimeout` = 1 s. `tk::CommandRunner` configures `tk::RxFramer` with `kDefaultRxInterChunkTimeoutMs = 3000` (while `tk::RxFramer` defaults to 1000 ms), tolerating up to 3 s gaps at the cost of holding torn frames up to 3 s.
- **Length 0 rejected**: `tk::RxFramer` rejects decoded length 0 fail-closed (`CorruptLength`).
- **SessionInfo at boot**: The reference [caches a capture time and exports the current counter](https://github.com/teslamotors/vehicle-command/blob/fc5a1910ad45c42921d541089e3e366d0b897f52/internal/authentication/signer.go#L62-L85). The firmware stores the authenticated wire reply (`clock_time` relative to vehicle epoch) and fetches fresh authenticated `SessionInfo` on demand at boot using the existing key, independent of the reference's 4 s live BLE age check.
- **Request-scoped VCSEC routing**: As in `vehicle-command` (`dispatcher.go:400-409`), each newly serialized routable VCSEC attempt gets a fresh nonzero 16-byte reply address. `logic/vcsec_response.hpp` captures frame metadata without extra allocation and binds generation, command, attempt, kind, and deadlines; only a successful BLE write activates it, and timeouts, failed builds/writes, retries, flushes, and link loss retire it. Auth and Infotainment wake admit correlated proactive `SessionInfo`/fault replies without letting them acknowledge the payload. Infotainment restores its stable address after temporary VCSEC scopes; raw `WhitelistAdd` stays transmit-only. This is attribution, not plaintext authentication.
- **Charge-port command domain**: The reference uses Infotainment CarServer open/close actions; this firmware uses VCSEC `ClosureMoveRequest.chargePort` (both builders exist at v6.4.0; static conformance does not establish role acceptance or hardware behavior).
- **One-plaintext-response rule**: Unlike `vehicle-command` (`dispatcher.go:301-308`), `BleDispatcher` enforces one unauthenticated response per request and drops foreign-UUID replies before telemetry callbacks.
- **Wake completion on transmission**: Explicit `Wake` completes when its RKE frame transmits (`vehicle-command` waits for a reply in `pkg/vehicle/vcsec.go`); public `wake_up()` separately requires fresh Infotainment evidence. Definite send failures return immediately; possible submission keeps uncertainty within the deadline without re-waking, and TX-only success never stamps reachability. `TxAction::SendWake` waits for VCSEC confirmation below.
- **Sleep state evaluation vs wake advancement**: Raw `vehicleSleepStatus` sets reported sleep state (`vcsec_sleep_state_`). When `WakeIfNeeded` encounters `SleepState::Unknown` (e.g. on a fresh link) or retries after a `WaitingWake` step timeout, `tk::CommandRunner` emits `TxAction::SendVcsecStatusRequest` (`CommandState::CheckingSleep` / `CommandPhase::CheckingSleep` / `VcsecReplyKind::SleepProbe`) to probe VCSEC `GET_STATUS` before sending `TxAction::SendWake`. During `CheckingSleep`, a definite `AWAKE` advances immediately while `UNKNOWN` advances only on a correlated `SleepProbe` reply (`ASLEEP` advances only on the `SleepProbe` reply via `notify_sleep_status_received`, not from stale cached `is_asleep` ticks); `closureStatuses` confirms wake only during `WaitingWake` (`CommandPhase::EnsuringAwake`), never during `CheckingSleep`. When a `WakeIfNeeded` command has not yet sent a wake and times out in `WaitingInfoAuth` (VCSEC reported `AWAKE` while Infotainment is still asleep), `CommandRunner` forces a single fallback `TxAction::SendWake` on retry; when VCSEC already reports `AWAKE`, it holds `WaitingWake` for one `kInitialRetryDelayMs` settle window (ignoring passive `notify_vehicle_awake` during that window) so VCSEC session repair stays addressable and Infotainment gets a wake head start before retrying `SendInfoSessionInfoRequest`. A VCSEC `AWAKE`, or `VehicleStatus` with `closureStatuses`, during a normal wake wait sets `CommandRequest::wake_confirmed`. `VehicleSleepStatus_E::UNKNOWN` (without `closureStatuses`) sets `SleepState::Unknown`, resets the ASLEEP debounce clock, and confirms no wake—whereas upstream `tesla-ble` treats any non-`ASLEEP` value as awake (`tk::sleep_state_from_vcsec`, `tk::vcsec_status_confirms_wake`). `wake_confirmed` resets on step timeout, link loss, or auth failure, and is preserved on safe read-only response-timeout retries (a possibly submitted mutation ends instead of retrying). Reporting `SleepState::Asleep` (unless an active wake-confirmed command already refreshed Infotainment) or emitting `TxAction::SendWake` marks `info_session_` stale via `SessionTracker::invalidate()` while keeping the Infotainment `Peer` key binding and counters intact, ensuring a wake-gated command verifies Infotainment readiness via a live `SendInfoSessionInfoRequest` before transmitting its payload.
- **VCSEC operation status handling**: `protocol.md` advises discarding legacy `CommandStatus OPERATIONSTATUS_ERROR` while waiting for a specific error; this adapter treats an attributed current-request `ERROR` as terminal (definite only on authenticated rejection; plaintext/unknown stays uncertain), keeps `WAIT` pending, and completes on `OK`.
- **Ordinary Infotainment reply address**: The [reference dispatcher](https://github.com/teslamotors/vehicle-command/blob/d6239bf377b8a5859e8f5c9d64409df2a057934a/internal/dispatcher/dispatcher.go#L262) checks destination routing address on every reply; ordinary CarServer replies here match domain, request UUID, and GCM/replay state without checking `to_destination.routing_address`.
- **Dispatcher-bypass protection and passive telemetry**: `SessionInfo` and signed-fault handling require the active request's routing address, phase, deadline, generation/UUID (`VCSEC` optional UUID; `Infotainment` required UUID), and valid HMAC/tag before updating state; foreign or retired replies are ignored. Passive plaintext `VehicleStatus` updates sleep/debounce and wake progress only. Matched action replies accept valid non-error payloads (including empty replies after GCM tag + zero-inclusive replay checks for encrypted replies), while rejecting malformed protobuf, unrelated universal payloads, `SessionInfo`, or signed errors as empty success.
- **Signed-fault recovery hint**: Proactive `session_info` on a signed fault (`dispatcher.go:295-299`) applies inline. Selected key faults set a volatile hint in `on_vehicle_message_` that never proves vehicle key deletion or modifies NVS, and may only trigger same-key enrollment retries. Periodic plaintext VCSEC `GET_STATUS` stays unauthenticated (`AuthMethodNone` on both request and response in `pkg/vehicle/vcsec.go`, `state.go`) even when a session exists; a successful status reply clears only the advisory hint.

#### Cryptographic bindings and output cleanup

- **Key fingerprint (`compute_key_fingerprint_()` / `key_fingerprint()`)**: Implemented natively in `main/vehicle_pairing.cpp`: Mbed TLS PK parses the stored PEM, imports it into a volatile PSA key, and PSA SHA-1 over the exported public point yields `SHA1(pubkey_bytes)[:4]`, decoupled from `tesla-ble` internals (the host harness checks a mirror against `tesla-ble`'s key ID).
- **Crypto bindings on PSA (patch 0006)**: Upstream `tesla-ble` v6.4.0 uses legacy Mbed TLS 3 APIs removed in ESP-IDF 6's Mbed TLS 4. `0006-port-crypto-bindings-to-psa.patch` re-binds ECDH (`SHA1(X)[:16]`), `"session info"` HMAC-SHA256, AES-128-GCM (12-byte nonce, AAD = `SHA256(metadata)`, 16-byte tag), and RNG to PSA Crypto while preserving SEC1 PEM keys and VIN BLE names (ADR-0002, "Execution"). A failed nonce draw fails `Peer::encrypt` rather than encrypting with an unfilled nonce.
- **Response authentication and explicit response AAD (patch 0006)**: Upstream `tesla-ble` (`v5.3.0+`) already verifies AES-GCM response tags (`mbedtls_gcm_finish` + `response_counter`); patch 0006 ports that check to `psa_aead_verify` using `AES_GCM_Response_data.counter` (`TAG_COUNTER`), keeps separate `construct_response_ad_buffer` while `construct_ad_buffer` rejects `SIGNATURE_TYPE_AES_GCM_RESPONSE` (whereas upstream overloads one helper), and adds `mbedtls_platform_zeroize` of the full caller output buffer on AEAD failure. V1 verifies mismatched request/response counters, request-counter AAD rejection, and tampered-tag rejection.
- **Failed-decrypt cleanup and library logging**: Both component and harness compile at `TESLA_BLE_LOG_LEVEL=2` (`INFO`), excluding DEBUG/VERBOSE logs; `test/test_dependency_guards.py` verifies the failure-wipe, redacted-export, and log-level guards (separate from V1 crypto vectors and hardware acceptance).

#### Command execution and response admission

- **Serialized command execution**: Protected by `command_mutex_` to prevent BLE radio contention and preserve FreeRTOS task high-water mark.
- **Encrypted VCSEC and CarServer admission**: Both `handle_carserver_frame_()` and the VCSEC
  handlers (`handle_vcsec_frame_()` / `handle_empty_vcsec_reply_()`) reject unsupported non-zero
  `which_sub_sigData` / non-`AES_GCM_Response_data` signature variants fail-closed, and non-empty
  frame parsing requires `protobuf_message_as_bytes_tag`. An AES-GCM-declared response requires an initialized VCSEC peer and a non-empty request hash before decryption. Missing context, a failed tag check or a repeated response-carried counter (including zero) drops it before protobuf decoding, sleep updates or status callbacks; it cannot fall through as plaintext. `Peer::validate_response_counter()` supplies the per-request window reset by `Client` when signing a new request, following `vehicle-command`'s decryption-context and counter handling. Intentional passive plaintext `VehicleStatus` broadcasts remain accepted by the separate status path.
- **Contextual application no-ops**: upstream
  [`getCarServerResponse`](https://github.com/teslamotors/vehicle-command/blob/fc5a1910ad45c42921d541089e3e366d0b897f52/pkg/vehicle/infotainment.go)
  returns a NominalError for an application ERROR; that error is not universal success. This
  firmware deliberately accepts only the command/reason pairs owned by [API](../API.md#commands),
  informed by the official [Fleet reason catalog](https://developer.tesla.com/docs/fleet-api/endpoints/vehicle-commands).
  The catalog does not prove which strings every BLE vehicle emits. An explicit per-request policy
  defaults to existing-only; only start/stop producers opt in. The runner requires its existing
  current-UUID/replay admission plus an authenticated Infotainment ERROR with counter evidence
  before one completion callback. The exact optional `Infotainment action failed: ` prefix is
  stripped; fuzzy, inverse, unrelated and uncertain reasons are not accepted. An already-finished
  no-op does not synthesize charge telemetry or change retry, wake, session or key behavior.
- **Command outcomes and retries**: `logic/command_fault.hpp` pins all 29 universal fault values
  to `vehicle-command` commit `83baa078e81d08982dd997b8c8e4644e33a046a8` (`pkg/protocol/error.go`).
  BUSY, TIMEOUT, INVALID_SIGNATURE, INVALID_TOKEN_OR_COUNTER, INTERNAL, INCORRECT_EPOCH,
  TIME_EXPIRED and TIME_TO_LIVE_TOO_LONG are temporary. RESPONSE_MTU_EXCEEDED may have executed;
  unknown faults are conservatively uncertain. Payload submission is recorded before the BLE
  write, including a write that returns false after submitting its last chunk. A timeout,
  disconnect, cancellation or unauthenticated fault then ends a mutating command without another
  serialization. Authentication and wake prerequisites do not count as the command payload.
  Known temporary rejections may clear this uncertainty only after the current actual payload's
  GCM fault/AAD, peer replay window and outstanding-request window have all verified. Known
  authenticated inner rejections retain a definite, permanent failure. Explicit read-only queries
  may retry; unlike the reference fixed one-second interval, retry backoff starts at one second,
  doubles up to five seconds, stays within the original deadline and retry limit,
  and precedes prerequisite or payload progression. Typed severity/outcome survives the native
  callback, bounded completion and shared HTTP/MCP reason; allocation failures cannot reopen a
  terminal command. Successful Wake/Whitelist TX-only completion remains a transmission contract.
  Conservative departures are intentional: outer ERROR/NONE reports an unknown outcome without
  retry, whereas the reference `GetError()` returns nil for ERROR/NONE. Unknown outer status stays
  unknown without retry (the reference returns `ErrUnknown`). Outer WAIT/NONE remains pending
  without starting a new mutation, whereas the reference returns `ErrBusy`. Outer `operation_status` is not
  authenticated by the GCM AAD; numeric fault is. Inner VCSEC CommandStatus WAIT remains pending.
  Host tests compile the native receive/transport/result methods with the patched library, GCM fixtures,
  and allocation-failure injection; they do not prove physical ATT delivery, pairing, NVS retention, or
  vehicle acceptance.
- **Command outcome status (REST/MCP)**:
  Successful charging no-op identity travels in a bounded request-owned enum through native completion
  to both surfaces (`response.noop` / `structuredContent.noop`), extending the upstream nominal-error policy.
  - *Reference*: CarServer refusals (`OPERATIONSTATUS_ERROR`) and VCSEC nominal errors become
    `protocol.NominalError` (HTTP `200`, `result:false`); other failures map to `408` (asleep), `412`
    (`ErrKeyNotPaired`), `500`, or `503` (per-VIN lock timeout) with `result` omitted.
  - *Firmware*: Complete replies return HTTP `200` (`result:true`) for success, exact `already_set`,
    and the contextual charge start/stop no-ops above; all other failures return HTTP `502`
    (`response.result:false` + reason, MCP `isError:true`) so status-only clients such as evcc's
    `tesla-ble` template retry instead of accepting an undelivered setpoint. Degraded replies keep
    HTTP `200` on confirmed success/no-op and `502` (`result:false`, `outcome:"unknown"`) when
    unconfirmed; MCP keeps its JSON-RPC outcome on `200`. [API](../API.md#response-classes) owns these
    response classes, implemented by `main/http_api.cpp` (`send_command_result`), `main/mcp_server.cpp`,
    `main/logic/command_result.hpp`, and `main/logic/command_runner.hpp`.
- **Explicit identity cleanup**: Key rotation resets both RAM peers, runner sessions, pending commands and dispatcher state even when session persistence failed and no link is ready. The RX owner receives a deferred reset request. A failed lock or cleanup erase keeps signing gated and the durable rotation journal armed; the journal is removed last. The host harness compiles the native cleanup methods with the real Client/Peer and command runner, using only simulated storage, locks and cache sinks. This does not establish the cause of a historical device key change or replace hardware NVS-retention evidence.
- **CarServer response counters**: A shared read-only dispatcher match rejects foreign UUIDs before parsing or consuming replay state. The AES-GCM response signature variant identifies an authenticated response, including counter zero. After the library verifies the tag, the native adapter applies both the peer and outstanding-request replay windows before command completion or telemetry delivery. Plaintext remains separate. The host harness compiles this adapter directly with the real patched library and public protocol test keys; it checks zero, duplicates, bad tags, nonzero/out-of-order replies, plaintext and foreign UUIDs followed by their correctly addressed replies. No wire or key format changes.

#### ATT and link-layer departures

- **SMP channel (`CONFIG_BT_NIMBLE_SECURITY_ENABLE=n`)**: Unlike Linux go-ble's malformed Pairing
  Failed stub (`linux/hci/smp.go`), NimBLE compiles out the Security Manager, so `ble_sm_cmd_get()`
  returns `NULL`, logs `ble_sm_rx` `rc=6` (`BLE_HS_ENOMEM`), and sends no SMP reply. Neither side
  pairs (Tesla's `protocol.md` requires no link-layer security on VCSEC/Infotainment characteristics;
  unverified on a live vehicle).
- **TX ATT write type (Write Command vs Write Request)**: `ble.go:121` sends ATT Write Requests
  ("write with response") so vehicle ATT errors reach the caller. `BleClient::write_chunk_()`
  (`main/ble_client.cpp`) sends ATT Write Commands (`ble_gattc_write_no_rsp_flat`) 10 ms apart in
  `BleClient::write()`. Consequence: `write()` reports only NimBLE queueing; vehicle ATT drops (e.g.
  `0x05`/`0x0F`) are silent and surface only via `tk::CommandRunner` timeouts/retries (7 s response /
  5 s step), and `Wake` completion carries no vehicle-side acceptance. 20 B Write Commands work in
  field use; >20 B Write Commands after MTU exchange lack live-vehicle evidence, and switching to
  Write Requests (bounded by `CONFIG_BT_NIMBLE_GATT_MAX_PROCS`) is unpinned by tests and requires
  hardware validation.
- **RX subscription type (notifications `0x0001` vs indications `0x0002`)**: `ble.go:345` subscribes
  with `ind = true` (`0x0002`), whereas `BleClient::on_dsc_disc()` writes `0x0001` (notifications)
  via Write Request (`on_subscribe_write()` gates readiness) and `BLE_GAP_EVENT_NOTIFY_RX` accepts
  both (NimBLE confirms indications on callback return). Application framing, AES-GCM, UUID matching,
  and retries provide end-to-end integrity; host queue/slot overflows drop the link fail-closed.
  Pinned incidentally via `on_dsc_disc` in `test/test_runtime_boundary_contract.py`; vehicle
  `0x212`/`0x213` characteristic properties have not been read on hardware.
- **MTU exchange started by the firmware only**: After CCCD write success,
  `BleClient::on_subscribe_write()` calls `ble_gattc_exchange_mtu`, and `BLE_GAP_EVENT_MTU` raises
  write payload to `min(MTU - 3, 244)` (`tk::ble_write_payload_for_mtu`). Four departures from
  `ble.go:349`:
  1. *Offered MTU*: Offers `CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU=247` (reference: `515`), matching
     `tk::kBleMaxWritePayload` = 244 B (enforced by `static_assert` in `BleClient::start()`).
  2. *Readiness*: Does not gate connection readiness, so the first request may still use 20 B chunks;
     failed start/ATT error keeps 20 B fallback.
  3. *Timeout*: NimBLE drops the link after a 30 s GATT procedure timeout (go-ble keeps the link), so
     after one timeout `BleClient::on_mtu_exchange()` skips MTU exchange until reboot (`ATT MTU
     exchange timed out; not retried until reboot`).
  4. *Vehicle-initiated exchange*: Disabled because `CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=n` omits
     `BLE_GATTS`. The exchange and >20 B writes have not been tested against a live vehicle.
- **No ATT server (`CONFIG_BT_NIMBLE_ROLE_PERIPHERAL=n`, `BLE_GATTS=0`)**: Inbound ATT requests are
  freed without an Error Response (`ble_att_rx_handle_unknown_request()` in `ble_att.c`, vs go-ble's
  MTU response and `"Request Not Supported"`). A peer request could hit its 30 s ATT transaction
  timeout and silence the bearer while appearing connected (unmeasured on a vehicle). Pinned by
  `scripts/check-build-gate-contract.py` against per-target overrides.

### 2.1 Framing edge cases

`tk::RxFramer` covers these boundary conditions verified in `test/test_logic.cpp`:
- **Case 2 (Split frame across multiple notifications)**: Reassembled cleanly across notifications without state corruption.
- **Case 3 (Several frames in one single notification)**: Back-to-back frames in one notification are sliced and delivered sequentially.
- **Case 4 (Corrupt length before split frame)**: Invalid length (> 2048 B) fails as `CorruptLength`, discarding corrupt bytes while admitting subsequent valid split frames.
- **Case 5 (Zero-length treated as corrupt)**: Decoded length 0 fails immediately as `CorruptLength`.
- **Case 13 (Malformed payload inside frame)**: Delivered deterministically to upper-layer decode without wedging subsequent frames.
- **Case 14 / 14a (Duplicate fragment and duplicate frame arrival)**: Duplicate fragments/frames fail-closed in upper-layer decode; residual bytes trigger `CorruptLength`/`BufferOverflow` or expire on the 3 s inter-chunk timeout.

### 3. Superseding of ADR-0003

ADR-0003 introduced patch 0001 to drop replayed CarServer responses. However, as noted in Issue #306, ADR-0003 only blocked replayed messages where `response_counter > 0`. Plaintext or unauthenticated CarServer responses (`response_counter == 0`) remained open to attribution confusion in `vehicle.cpp`. Under the new dispatcher model, every response must match an active request by UUID (or carry an empty VCSEC UUID with a matching active request-scoped reply address). Thus, ADR-0003 is formally **superseded** by this ADR.

### 4. Relationship to ADR-0002 and PSA migration

This architecture leaves `crypto_context.cpp` and `peer.cpp` upstream in `yoziru/tesla-ble` rather
than moving cryptographic operations into the firmware. Dropping `vehicle.cpp` keeps the PSA bridge
confined to `0006-port-crypto-bindings-to-psa.patch` (ADR-0002, "Execution"; Issues `#61`, `#65`).

### 5. Delivered Architecture and Patch Retirement

Native orchestration owns `TeslaBLE::Client` via `std::unique_ptr` (using `S<16 hex>C` scan
admission, checking `Peer::is_initialized()` after session updates, and rebuilding UUID, counter, and
signature bytes on retries), pinned at `yoziru/tesla-ble` `v6.4.0`
(`67ec5c7ff8cf14664d76810d9f8e3fb4b499387a`). See
[implementation](../ARCHITECTURE.md#pinned-tesla-ble-and-native-orchestration) and
[real-library coverage](../../test/README.md#logic-ble-protocol-and-presentation).

Patches 0001–0003 and the `vehicle.cpp` portion of 0005 were retired. The active series is:

1. `0004-drop-unused-parental-controls-actions.patch` trims unused Nanopb descriptors.
2. `0005-align-session-counter-replay-with-signer-go.patch` preserves monotonic peer counters.
3. `0006-port-crypto-bindings-to-psa.patch` ports bindings and preserves wire/key invariants. [ADR-0002](0002-idf6-mbedtls4-crypto-seam.md)
4. `0007-fail-closed-on-request-entropy-errors.patch` rejects failed address/UUID entropy.
5. `0008-bind-existing-session-info-key.patch` binds refresh to the domain's existing peer material.

### 6. Compilation of Dead Translation Units (TESLABLE_SRCS)

Upstream `CMakeLists.txt` lists `vehicle.cpp` and `tb_logging.cpp` in `TESLABLE_SRCS`. Both compile,
and `--gc-sections` drops their unused symbols at link time, avoiding a separate source-removal patch.

## Established-session continuity (2026-10-23)

Patch 0008 aligns refresh with [vehicle-command `fc5a1910`](https://github.com/teslamotors/vehicle-command/tree/fc5a1910ad45c42921d541089e3e366d0b897f52)
(`Signer.UpdateSignedSessionInfo` / `UpdateSessionInfo`). A `Client` verifier names VCSEC or
Infotainment explicitly; while that domain holds shared key material, incoming vehicle public keys must
match the stored key and HMAC uses the retained secret regardless of epoch/session flags (fresh peers
still derive via ECDH; bounded `const` reference payload checks declared length without copying or
allocating). Native admission and `Peer` update/load methods refuse missing, malformed, or mismatched
keys before mutating counters, epoch, time, replay window, or session storage. This binds a peer's
lifetime until explicit `clear_shared_secret/reset` (link loss, authenticated domain repair, identity
cleanup, or reboot), not a durable VIN-to-vehicle-key pin; sleep/wake readiness invalidation only
marks `SessionTracker` `Invalid` so refresh authenticates via HMAC using the retained secret. Checked
by the real-library harness and synthetic driver guards (not proof of live vehicle behavior).

## Consequences

Reuse existing PEM/NVS keys under the current peer/session admission rules. Keep the patch
series and [four-target build contract](../DEVELOPMENT.md#build-and-evidence-contracts) in sync.
Host protocol checks, compiler frame sizes and [runtime stack minima](../ARCHITECTURE.md#live-stack-headroom-evidence)
are separate evidence. Physical vehicle acceptance requires its own test.
