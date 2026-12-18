# Runtime review & cross-cutting consistency checklist

Reference for [`$project-review`](../SKILL.md). Derive checks from the current implementation and the named [architecture sections](../../../../docs/ARCHITECTURE.md).

## Runtime review checklist

| Area | Required checks |
|---|---|
| Sleep/wake | Cached status and MQTT never wake; NO_WAKE background polls pause under commands; non-waking VCSEC GET_STATUS health probe does not open Infotainment; fresh-contact charging and recent-command active window; debounce, retry and episode quiescence survive repeated cycles. |
| Link/presentation | One link-state owner; live Infotainment proves awake, debounced VCSEC proves sleep, reachability proves idle; unknown/unreachable and last-known labels remain honest across UI/MQTT/API; phase timers/presenter mirrors agree. |
| Commands/protocol | One registry/dispatcher; required/optional bounds and REST/MCP differences; fixed evcc charge_state fields, conditional link for Unknown, optional status/MQTT fields and imperial versus metric units; Charging-Manager feasibility; request UUID/replay/authentication binding, initialized-secret admission and fail-closed encrypted VCSEC before telemetry; late completion generation/lifetime; charging-current ACK plus fresh exact readback. |
| Heap/locks | INTERNAL largest block, bounded payloads, all allocation outcomes and unwind paths; RAII ordering; no Vehicle lock while waiting; POD callbacks/zero-wait host locks; parse after unlock; sticky JSON with exactly one failure reply and no partial retained publish. |
| Startup/recovery | Essential versus optional failure, Ready admission, dual-task handshake, NimBLE sync/late callbacks; fatal pending rollback versus stable halt; durable watchdog breadcrumb/cap and suppressed restart active window. |
| NVS/identity | Exact registered namespace/key/API surface (no truncation); config durability including unreadable legacy keys; VIN/key journals, timestamp retirement and fail-closed recovery; Stable-only mutation; durable pairing evidence separate from authenticated runtime sessions; authoritative-clock gating for key_created/paired_at/MQTT boot_time; OTA retention and reset/identity distinction. |
| OTA | Bounded complete manifest/JSON/version intake; exact manifest/descriptor equality, channel/preview/return exceptions; wrong target/signature; shared operation ownership; no false health confirmation from setup, automatic recovery or partial runtime; network/heap/NimBLE evidence. |
| Network | Trial WiFi rollback, reconnect after proven lease, transport/lease/gateway-bound baseline and stale in-flight verdict rejection, no ICMP-induced restart; cached board detection before GPIO drive, ordered W5500 probe/all-later-board pin safety/partial unwind; route/lease ownership; quarantined asynchronous ping generations. |
| MQTT/Syslog | TLS credentials/certification policy, no command subscription; presence/units/identity; discovery→availability→state retries and invalid-cache clearing; post-unlock sinks, bounded logging, generation-safe redaction and storm throttling. |
| Build/publication | Exact four targets; v6.4.0 pin and full patch chain; pinned IDF/locks; effective-build closure and flags; both host gates plus concurrent producer/independent target legs; size/stack/projection; fresh independent bytes; protected key boundary; production RSA-PSS pin; immutable reuse, Release/Pages equality and stale-preview cleanup. |

## Cross-cutting consistency

For every changed contract, follow **all** its consumers:

| Change | Also inspect |
|---|---|
| Route/command/argument | Route table, common registry, executor, REST/MCP schemas, web UI, API/MCP docs and host fixtures |
| Telemetry/status field | Parser/presence/cache, status emitter, MQTT payload/discovery, web UI, API docs and golden/OOM tests |
| State/timer/task | Owner/lock/atomic model, runtime admission, all consumers, repeated-cycle tests, architecture and any presenter parity |
| Persistent record/config | NVS registry/oracle, storage adapter, journals/rollback, provisioning, retention table, UI and privacy exports |
| Target/dependency/patch | All lockfiles/defaults, root CMake, patch application, vectors/harness, build/sign/manifest/reproducibility, ADR departures and skills |
| Flash/sign/channel | Layout validators, consumer provenance/signature checks, projected/actual sizes, immutable publication/preview cleanup and delivery skills |
| Agent/review policy | AGENTS/scoped rules, hooks, canonical skills/reviewers, contract/safety-invariant pins, relevance classifiers, PR template and negative canaries |
