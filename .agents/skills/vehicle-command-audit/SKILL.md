---
name: vehicle-command-audit
description: Read-only three-way conformance audit of tesla-key-esp32 against teslamotors/vehicle-command and the capabilities of the pinned yoziru/tesla-ble. Report upstream/local/feasibility findings; do not edit code/docs/dependencies, publish, or contact a vehicle unless the user separately authorizes implementation.
---

Invoke `$vehicle-command-audit`. Read [AGENTS.md](../../../AGENTS.md) first; this workflow grants no
additional authorization. Canonical skills live under `.agents/skills/`; hooks enforce local policy.

# vehicle-command-audit — upstream conformance audit against teslamotors/vehicle-command

This firmware is a **BLE↔HTTP proxy for a Tesla**, built on **yoziru/tesla-ble** (a C++ port),
which itself mirrors Tesla's official Go SDK **teslamotors/vehicle-command**. `$vehicle-command-audit`
checks the firmware against that authoritative upstream reference and reports drift.

> **Read-only boundary.** An audit request authorizes source retrieval, repository inspection, and a
> report only. Do not edit code/docs/dependencies, create tracking items, commit, push, merge,
> release, flash, OTA, or contact/wake/command a vehicle. Any accepted fix is a separately
> authorized implementation task.

It is the *external-conformance* counterpart to [`$project-review`](../project-review/SKILL.md)
(internal coherence). project-review asks "do our code/docs/config/build agree with **each
other**?"; this skill asks "do they agree with **Tesla's protocol**, and is each proposed fix
**physically possible** with the library we link?"

## The one rule that makes this skill different — the **tesla-ble feasibility gate**

`teslamotors/vehicle-command` is the **truth**, but we link **yoziru/tesla-ble** (pinned in
[`main/idf_component.yml`](../../../main/idf_component.yml), currently `v6.4.0` — read the pin
first). The Go SDK exposes commands, builders, fields, and enums that the pinned C++ port may lack,
so every check is **three-way**:

```
1. UPSTREAM truth  — does teslamotors/vehicle-command say/do X?
2. LOCAL behaviour — does the firmware do X?
3. FEASIBILITY     — CAN tesla-ble <pin> do X? (builder, enum, and API support)
```

| upstream says X | we do X | tesla-ble can do X | → correct action |
|---|---|---|---|
| yes | no | **yes** | **recommend a code fix** to match upstream, including every cross-cutting sink |
| yes | no | **no** | **do not recommend local protocol code**; propose a doc note and/or separately authorized library-bump tracking item |
| yes | yes | yes | conformant — verify docs *describe* it accurately |
| no  | yes | — | we do *more* than upstream (e.g. a clamp). Fine if safe and documented; flag only if it hides a caller error |

**Role gate (Charging Manager only).** This device enrolls a **Charging-Manager key only** (charging
+ wake). Commands outside that role (lights/horn/sentry/climate/locks) are rejected by the car even
when `tesla-ble` has a builder; docs implying a role-denied command works are defects. Never
hand-edit managed components; propose an authorized pin/patch migration instead.

## Sources — what to read, and how to fetch it

### Upstream truth — `teslamotors/vehicle-command`
Fetch **raw** files (base `https://raw.githubusercontent.com/teslamotors/vehicle-command/main`).
Verify these paths at the reviewed upstream revision:

| Dimension | Upstream file(s) |
|---|---|
| BLE transport (UUIDs, name, framing, MTU, max-conns, ATT write/subscription type) | `pkg/connector/ble/ble.go`, `pkg/protocol/protocol.md` (characteristics, "write with response"), go-ble at the version pinned in `go.mod` (`linux/gatt/client.go`, `linux/att/client.go`) |
| Session / signing / anti-replay / clock | `pkg/protocol/protocol.md`, `internal/authentication/signer.go`, `pkg/protocol/protobuf/signatures.proto` |
| Roles | `pkg/protocol/protobuf/keys.proto` (Role enum), `pkg/protocol/protocol.md` (role *scope* prose) |
| Wake / sleep / body controller | `pkg/vehicle/vcsec.go`, `pkg/vehicle/state.go`, `pkg/vehicle/vehicle.go`, `pkg/protocol/protobuf/vcsec.proto` |
| Commands + params/ranges | `pkg/vehicle/charge.go` (**note: `charge.go`, not `charging.go`**), `pkg/vehicle/climate.go`, `cmd/tesla-control/commands.go` |
| Error / fault taxonomy | `pkg/protocol/protobuf/universal_message.proto` (`MessageFault_E`, `OperationStatus_E`), `pkg/protocol/protobuf/car_server.proto` |
| Command outcome / HTTP status | `pkg/vehicle/infotainment.go` (`getCarServerResponse`), `pkg/vehicle/vcsec.go` (VCSEC nominal errors), `pkg/protocol/error.go` (`NominalError`, `IsNominalError`, `GetError`), `pkg/proxy/proxy.go` (`handleVehicleCommand`, `httpStatusCode`, `writeJSONError`) |

### Feasibility — `yoziru/tesla-ble` at the pinned tag
Fetch raw at the **pin** (base `https://raw.githubusercontent.com/yoziru/tesla-ble/<pin>`; confirm
`<pin>` from `main/idf_component.yml`). Layout at v6.4.0:
`include/{vehicle.h, client.h, command_error.h, message_builders.h, peer.h, vin_utils.h, errors.h, …}`
and `src/{vehicle.cpp, client.cpp, peer.cpp, message_builders.cpp, message_processor.cpp, crypto_context.cpp, vin_utils.cpp, errors.cpp, …}`.
- **Does a command builder exist?** → `src/message_builders.cpp`. v6.4.0 registers both
  `scheduledChargingAction` and `scheduledDepartureAction`; the firmware deliberately does not
  expose scheduled departure. Builder availability alone is not implementation, role or hardware acceptance.
- **Enum / API values** (roles, form factors) → `include/client.h`; firmware-level `SleepState`, `WakePolicy` → `main/logic/command_runner.hpp`.
- **How a fault becomes a string** the firmware matches → `include/command_error.h`, `main/logic/command_runner.hpp`, `main/logic/command_result.hpp`, `main/vehicle_telemetry.cpp`.
- **VIN→BLE-name / matching** → `include/vin_utils.h`, `src/vin_utils.cpp` (the firmware delegates here; it does **not** build the name itself).

### Local — firmware and owning documents
Code: `main/ble_client.{cpp,hpp}`, `main/vehicle_ctrl.{cpp,hpp}` (+ `vehicle_commands.cpp`,
`vehicle_telemetry.cpp`, `vehicle_pairing.cpp`), `main/http_server.cpp` (+ `http_api.cpp`,
`http_status.cpp`, `http_ota.cpp`, `http_config.cpp`), `main/command_exec.cpp`, `main/mqtt_ha.cpp`,
`main/ota_update.cpp`, `main/Kconfig.projbuild`, `sdkconfig.defaults*`, `partitions.csv`.
Docs to hold accountable: [`README.md`](../../../README.md) and
[`docs/SECURITY.md`](../../../docs/SECURITY.md).
[`docs/API.md`](../../../docs/API.md) owns the HTTP command catalog.
[`docs/ARCHITECTURE.md`](../../../docs/ARCHITECTURE.md) owns link-state and pairing semantics.
[`docs/MCP.md`](../../../docs/MCP.md) owns MCP tools.
`AGENTS.md` owns only runner policy and safety boundaries.

### Source retrieval

Record the upstream commit and local dependency pin; retrieve source at those revisions.
Use raw source or an authorized GitHub read when an HTML/private endpoint fails. A 403/404 alone
is not evidence that a protocol feature is absent. Role scope is in protocol prose, not enum names.

## Dimensions to compare

Verify every dimension against the reviewed revisions; previous audit results are not evidence.

1. **BLE transport** — service `00000211-b2d1-43f0-9b88-960cebf8b91e`, write
   `00000212-b2d1-43f0-9b88-960cebf8b91e`, notify `00000213-b2d1-43f0-9b88-960cebf8b91e`;
   VIN→name `S` + 8×`%02x` + `C` over the **first 8 bytes** of `sha1(VIN)` (⇒ `S` + 16 hex + `C`);
   2-byte big-endian length prefix; block `min(txMtu,maxBLEMessageSize)-3`;
   `ErrMaxConnectionsExceeded` keyed off the advert **`Connectable`** flag (not the connect
   error). The firmware starts MTU exchange after the CCCD write succeeds and cannot accept one;
   writes use 20-byte chunks until `BLE_GAP_EVENT_MTU` raises them to `min(MTU-3, 244)`, and one
   timed-out exchange causes NimBLE to drop that link and skip MTU exchange until reboot. Check
   ATT Write Command vs reference Write Request, CCCD `0x0001` notifications vs Linux indications,
   no ATT server, and disabled SMP against [ADR-0005](../../../docs/adr/0005-tesla-ble-seam.md),
   treating negotiated MTU as field behavior only with hardware evidence. Across all
   `sdkconfig.defaults*` files, compare BLE roles, SMP, controller features, connection count,
   preferred MTU, and NimBLE pools against those departures (target defaults apply after root).
2. **Roles / Charging-Manager scope** — charging commands + wake only; lights/horn/sentry/**climate**/locks
   are role-rejected.
3. **Session / signing / clock** — `expires_at` = **vehicle's `SessionInfo.ClockTime` + a
   monotonic `steady_clock` delta** (`src/peer.cpp` `generate_expires_at`), per-domain counter +
   16-byte epoch, separate VCSEC/Infotainment sessions. The device wall clock is independent of
   command signing and expiry; `SessionInfo.ClockTime` counts seconds in the vehicle epoch.
   Persisted raw SessionInfo remains pairing evidence. Live session state starts empty after boot
   and requires authenticated SessionInfo. See [ADR-0005](../../../docs/adr/0005-tesla-ble-seam.md).
4. **Existing SessionInfo continuity** — a refresh must use the selected domain's retained secret
   and match its stored vehicle public key before peer, availability, or storage changes. Temporary
   invalidity is not absence of material. Check native and library callers and direct/force
   updates; explicit clear/reset still removes material without claiming a durable VIN-key pin.
5. **Pairing / whitelist** — the configured supervisor sends the existing Charging-Manager key
   automatically after status probes, with bounded backoff and no manual HTTP/UI send path.
   Verify storage-error rejection, the under-FIFO key/session/VIN recheck, Stable-only OTA
   exclusion, and zero immediate BLE retries. A recovery hint can request same-key flow but never
   proves key removal or authorizes replacement/session deletion; hint oscillation must not reset
   the cadence, and auto-generation remains limited to verified first-boot absence. Add-key carries
   role + `KEY_FORM_FACTOR_CLOUD_KEY` with no key name (car shows "Unknown key") and requires an
   **NFC card on the console reader**; local transmission is not approval (verify via authenticated
   session/status). Note: **"3"** is the simultaneous-BLE-**connection** limit, while a car stores
   up to **19 keys**.
6. **Command params / ranges** — amps **0–48** (faithful to real chargers; upstream has no cap),
   charge-limit **50–100**, scheduled-charging `start_minutes` **0–1439** after local midnight.
   REST and MCP reject supplied fractional/out-of-range values rather than silently clamping.
7. **Wake / sleep** — wake is a **VCSEC-domain** `RKE_ACTION_WAKE_VEHICLE` (not infotainment);
   `vehicleSleepStatus`/`vehicleLockState`/`userPresence` strings match upstream enums; "trust
   debounced VCSEC ASLEEP, never VCSEC AWAKE" is accurate.
8. **Error / fault taxonomy and recovery hints** — `OperationStatus`, `MessageFault`
   (`UNKNOWN_KEY_ID=3`, `INACTIVE_KEY=4`, `INSUFFICIENT_PRIVILEGES=7`, `INVALID_KEY_HANDLE=27`),
   `SESSION_INFO_STATUS_KEY_NOT_ON_WHITELIST`. Check `handle_signed_message_fault_` →
   `on_vehicle_message_`, `"whitelist"` error match, and health-probe-only auth-failure streak.
   These signals never prove key deletion or authorize key replacement/session deletion; under
   auto-pairing they can request only a bounded same-key Whitelist Add after status probes
   (dimension 5). In-memory peer/session resets stay distinct from persisted deletion. `paired`
   reports stored VCSEC-session presence (`reauth` may coexist with `paired:true`); a stored session
   does not clear `reauth`, and a clearing health response alone does not prove authentication.
9. **Library-version claims** — every command the firmware calls resolves to a real builder at the
   pin; distinguish the firmware registry's no-exposure policy (scheduled departure) from builder
   availability in `message_builders.cpp` and from role/hardware acceptance.
10. **evcc / TeslaBleHttpProxy HTTP shape** — `/api/.../command/{name}` names, `vehicle_data` =
    `.response.response.charge_state.*` with **`charge_amps`** (not `charging_amps`), doubled
    `response`, **miles/mph on `/api`** (metric is MQTT-only), `charging_state` strings
    `Charging/Disconnected/Complete/Stopped/NoPower/Starting`, plus `Unknown` for unmapped/absent
    state (including upstream `Calibrating`) and while `link` is `unreachable`. Verify selectors,
    cache freshness, energy/preconditioning/odometer presence, and proxy departures in
    [API](../../../docs/API.md#vehicle-data) against all emitters/consumers. Verify command outcomes:
    REST status/`result` and MCP `isError` for success, `already_set`, contextual start/stop
    no-ops, car refusals, transport failures, and degraded reply (`main/http_api.cpp`
    `send_command_result`, `main/mcp_server.cpp`, `main/logic/command_result.hpp`,
    `main/logic/command_runner.hpp`, [API](../../../docs/API.md#commands)). Upstream's proxy answers
    CarServer refusals and VCSEC nominal errors with HTTP 200 and `result:false`, maps other errors
    via `httpStatusCode`, and passes Fleet errors through; record every departure in
    [ADR-0005](../../../docs/adr/0005-tesla-ble-seam.md).
11. **Response-counter anti-replay and patch series** — response-counter anti-replay and
    Request-UUID routing are enforced natively by `main/logic/ble_dispatcher.hpp` and
    `Peer::validate_response_counter()`, superseding patch 0001 and
    [ADR-0003](../../../docs/adr/0003-reject-replayed-tesla-responses.md). Verify the current 5
    patches under `patches/tesla-ble/` (0004 parental controls trim, 0005 session counter replay,
    0006 PSA crypto-binding port, 0007 request RNG failure, 0008 existing-session continuity) apply
    lexically/idempotently through root CMake and are rebased on every pin bump; 0006 must keep
    the V1 vectors in `test/test_tesla_ble_harness.cpp` byte-identical and verify response tags
    against metadata bound to the response counter (`Signer.Decrypt`), not request counter. Every
    `Peer::decrypt_response` call passes `AES_GCM_Response_data.counter`. Encrypted VCSEC requires
    an initialized peer and non-empty domain request hash; missing context, bad tag, or repeated
    response counter (including zero) drops before decoding, sleep/status updates, and callbacks.
    Plaintext passive status is separate; fresh sessions need a shared secret, request hashes are
    domain-isolated, and native retries re-sign rather than replaying identical payloads.
12. **ADRs and cryptographic / protocol boundary claims** — verify ADR/architecture protocol claims
    against `teslamotors/vehicle-command` (`internal/authentication/signer.go`,
    `internal/dispatcher/dispatcher.go`, `pkg/protocol/protocol.md`). Distinguish AEAD Associated
    Data binding (preventing cross-command injection between requests) from link-layer duplicate
    frames (RX buffer recovery) and unauthenticated plaintext responses (`response_counter = 0`
    requires Request-UUID matching); do not assert application-layer replay where AEAD already binds
    message-to-request integrity.
13. **Docs internal coherence vs code** — `/status.link` and MQTT `sleep_status` enum value sets,
    endpoint/CONFIG/partition/version drift across owning documents.

## How to run

1. **Confirm the pin** (`main/idf_component.yml`) — check every feasibility question against that
   exact version (not "latest"); if the pin differs from the listed layout, re-verify dimension 9 first.
2. **Audit each dimension** against raw upstream source, pinned `tesla-ble`, local code, and owning
   docs using the three-way and role gates. Classify each divergence as `technical`, `logical`,
   `documentation`, or `gap`.
3. **Refute by default** — verify against `tesla-ble` at the pin before claiming a divergence is
   fixable locally, and separate **confirmed** from **suspected**.
4. **Recommend the smallest safe fix** — prefer doc fixes when firmware is conformant; propose code
   only when all gates clear, listing every cross-cutting sink from `$project-review`. Never edit
   generated dependency trees during the audit.
5. **Write the report** (below), stating explicitly that no fixes were applied.

## Report structure

```
# vehicle-command audit — tesla-key-esp32 (<date>)  ·  tesla-ble pin: <pin>

## Summary
<reviewed SHAs/pin, scope, conformance and findings by severity; no presumed favorable verdict.>

## Findings   (priority order)
### [CATEGORY/SEV] <title>
- Upstream truth: <fact> — `<vehicle-command path>` (quote)
- tesla-ble <pin>: <can / cannot do it> — `<tesla-ble path>` (the feasibility gate result)
- Local: `<file:line>` (code) and/or `<doc:line>` (the claim)
- Verdict: technical | logical | documentation | gap · confirmed | suspected
- Proposed fix: <doc edit | code edit only if all gates clear | library-bump tracking item>, including every place that must move together

## Conformant (re-verified, no change)
<the dimensions that match upstream — name them, so "no finding" is an asserted result, not a gap in coverage.>

## Blocked by tesla-ble <pin> (cannot fix in code)
<divergences from upstream that the pinned library can't express — documented as such, optionally a pin-bump item.>

## Prioritized actions
1. <must-fix> … 2. <should-fix> … 3. <nice-to-have> …

## PR gate record
When clean, provide this record for a separately authorized PR-body update:
- [x] `$vehicle-command-audit` clean — merge gate @ <full-40-hex-sha>
```

Order by user impact: a role/protocol mismatch that misleads a user or breaks evcc outranks a
comment nit. Keep findings tight and actionable — someone should be able to fix the project from
the report without re-deriving the upstream context.
