# HTTP and MQTT API

Use `http://<ESP32-IP>` on a trusted LAN (unauthenticated HTTP; prefer `POST` for writes; [Host, Origin and framing checks](SECURITY.md#http-api-exposure)).

## Commands

```
POST /api/1/vehicles/{VIN}/command/{command}   Content-Type: application/json
```

`{VIN}` must exactly match `/status.vin` (case-sensitive, normally uppercase), else `404` before dispatch (same on vehicle-data routes).

| Command | Body |
|---|---|
| `wake_up` | — |
| `charge_start` / `charge_stop` | — |
| `set_charging_amps` | `{"charging_amps": 11}` (integer `0–48`; car enforces per-model max) |
| `set_charge_limit` | `{"percent": 80}` (`50–100`) |
| `charge_port_door_open` / `charge_port_door_close` | — |
| `door_lock` / `door_unlock` | — |
| `flash_lights` / `honk_horn` | — |
| `set_sentry_mode` | `{"on": true}` |
| `auto_conditioning_start` / `auto_conditioning_stop` | — |
| `set_scheduled_charging` | `{"enable": true, "start_minutes": 1380}` (`0–1439` min after local midnight; `1380` = `23:00`) |

- **Bodies:** JSON objects (`charge_start`/`wake_up` also accept `true` and `charge_stop` accepts `false` for evcc; other scalars return `400`). No-arg or legacy optional-body commands accept an empty body. `charging_amps` and `enable` are required; absent optional fields default to `percent:80`, `start_minutes:0`, `on:false`.
- **Bounds:** JSON command/config intake caps body at `2 KiB` (`413` if exceeded), depth `16`, and `64` values (root, containers and scalars; excludes keys). Excess depth/values, decoded duplicate keys, invalid UTF-8 and escaped `U+0000` return `400`. Keys are case-sensitive; integers must be integral and in range; JSON numbers allow exponents, whereas string integers require canonical decimal without whitespace, `+`, leading zeroes, `-0`, hex, exponents or fractions.
- **Current:** `set_charging_amps` requires fresh charge-state readback matching the requested current (`502` on missing/mismatched readback; [transaction](ARCHITECTURE.md#read-only-telemetry-and-command-correctness)).
- **No-ops:** Exact `already_set` succeeds on any command; authenticated current Infotainment rejections `is_charging`/`complete` satisfy `charge_start`, and `not_charging` satisfies `charge_stop` (inverse pairs, `requested` and uncertain results still fail). Complete no-op replies include `response.noop` and `reason` without claiming a physical transition or new telemetry ([response classes](#response-classes)).
- **Uncertain execution & wake:** Possible payload submission without confirmation returns `command outcome unknown; command may have executed`—inspect state before retrying (prerequisites retry before possible TX; post-TX retries allow only read-only requests and authenticated temporary rejections within the budget). `wake_up` requires fresh Infotainment evidence (even if already awake); definite send errors fail immediately, while possible TX waits within the deadline without resending. Default firmware budget is `20 s` plus shared HTTP worker queueing; [custom evcc example](examples/evcc-custom-vehicle.yaml) sets `30 s` for reads/setters and maps `Starting`→`B` so evcc can still stop (pinned [stock template](https://github.com/evcc-io/evcc/blob/bf5c276cdb395443fda4601b99151c0a962d0db4/templates/definition/vehicle/tesla-ble.yaml) leaves [10 s setters](https://github.com/evcc-io/evcc/blob/bf5c276cdb395443fda4601b99151c0a962d0db4/util/request/helper.go#L16)).

> The **Charging-Manager** role covers vehicle-data reads and charging control. MCP exposes charging and wake only; REST retains doors, lights, horn, sentry and climate routes for compatibility (expected to be denied by the car). Route presence never guarantees vehicle-version acceptance, notably on the [VCSEC charge-port path](adr/0005-tesla-ble-seam.md#native-execution-framing-and-session-reuse); inspect the returned result (no exact refusal string is guaranteed).

```json
{ "response": { "result": true, "command": "charge_start",
  "vin": "<VIN>", "reason": "command executed successfully" } }
```

## Vehicle data

```
GET /api/1/vehicles/{VIN}/vehicle_data
```
```json
{ "response": { "result": true, "vin": "<VIN>", "reason": "success",
  "response": {
  "charge_state": { "charging_state": "Charging", "battery_level": 72,
    "usable_battery_level": 72, "charge_limit_soc": 80, "charger_power": 11,
    "charge_rate": 58.3, "charge_amps": 16, "charge_energy_added": 12.5, "battery_range": 280.5,
    "minutes_to_full_charge": 45 },
  "climate_state": { "is_climate_on": true, "is_preconditioning": true,
    "inside_temp": 21.5, "outside_temp": 5, "driver_temp_setting": 22 } } } }
```

Matches Fleet API / TeslaBleHttpProxy doubled `response` and `charge_amps` (miles/mph here; MQTT uses km/km/h):

- **SOC fallback:** On a reachable car, `usable_battery_level` returns the reported usable percentage, or the nominal `battery_level` if the usable reading is missing or invalid. Both readings accept 0 through 100 inclusive. If neither reading is valid, the field is `null`.
- **Reachable missing/invalid fields:** When a reachable charge sample exists, unreported or invalid `battery_level`, `charge_limit_soc` and `charge_amps` emit JSON `null` so evcc's numeric getters reject those fields while reading the others (`0` stays `0` for `battery_level` and `charge_amps`; `charge_limit_soc` requires `1–100`).
- A valid cache with `charging_state: "Unknown"` includes `charge_state.link`. The custom evcc example maps only an unreachable vehicle or an explicit `Disconnected` reading to status A. An omitted or unrecognized charging state on a reachable vehicle leaves status unavailable while its other readings remain accessible.
- **Unreachable cache projection:** While `link` is `unreachable`, a valid cache emits `null` for `battery_level`, `usable_battery_level`, `charge_limit_soc`, `charge_amps` and `battery_range`, and `0` for `charger_power`, `charge_rate`, `charge_energy_added` and `minutes_to_full_charge` ([evcc integration](#evcc-integration)).
- **Other fields:** Remaining numeric fields and the zeroed `503` error envelope keep typed `0` fallbacks (including non-finite values). `/status` and MQTT omit unreported or invalid SoC percentages, charge limits and charging-current settings. A reported current setting of zero is valid.

Optional `?endpoints=` selects `charge_state`, `climate_state` and/or `drive_state` (default: charge + climate), combined with `;`, `,`, `%3B` or `%2C`. Exact query key required; empty, unsupported, duplicate or malformed selectors and queries ≥`128 B` return `400` (stricter than TeslaBleHttpProxy). Reads use caches only (never poll/wake); all selected caches must be usable for `200`, else `503` (`result:false`, `stale or unavailable`, or evcc single-domain tokens below):

| Selected domain | Availability and units |
|---|---|
| Charge | Valid non-charging idle cache may be old; in active window or while reachable with cached `Charging`/`Starting`, age must be ≤`30 s`. |
| Climate | Valid cache required; in active window, age must be ≤`300 s`. Unreported `is_preconditioning` → `false`; other optional fields use typed zero/false fallbacks. |
| Drive | Valid cache with positive finite odometer required (miles). Generic unavailable returns `503` with `odometer:0`. |

The **active window** is a command in the last `5 min` or cached `Charging`/`Starting` with a `ChargeState` sample <`60 s`; once expired without a recent command, valid last-known non-charging charge/climate data (and `unreachable`-sanitized charge data) is served again, while stale cached `Charging`/`Starting` on a still-reachable vehicle keeps returning `503` until refreshed. Climate stays unavailable after reboot until sampled (and boot window is not seeded after a heap-watchdog restart); background refresh schedules and charging-pause probing live in [telemetry scheduling](ARCHITECTURE.md#read-only-telemetry-and-command-correctness).

### evcc integration

evcc 0.318.2 queries each domain separately and matches [Known error values](https://docs.evcc.io/en/reference/plugins/#known-error-values):

| Single selected domain condition | HTTP result (`Cache-Control: no-store` on plain text) |
|---|---|
| Valid cache within freshness policy | `200` wrapped JSON |
| First sample missing + debounced reachable sleep | `503 text/plain`: `ErrAsleep` |
| First charge-state sample missing + link reachable and idle/awake | `503 text/plain`: `ErrMustRetry` (background polling active) |
| Stale active feedback, unusable odometer, or missing cache without sleep/bootstrap evidence | `503` wrapped JSON error |

Mixed/default requests and startup without reachability evidence return wrapped JSON; retained idle data still returns `200` JSON even while asleep. evcc's TWC3 current sync accepts both typed errors; its SoC poll retries `ErrMustRetry`, while `vehicle-api` maps `ErrAsleep`→status B (and may wake), though charger status checks can stop on `ErrMustRetry` or generic errors.

- **Unreachable & idle behavior:**
  - While `link` is `unreachable`, a valid idle cache with no command attempted in `5 min` (failed attempts count) returns HTTP `200` with `charging_state: "Unknown"` and the nulled/zeroed unreachable `charge_state` shape under [Vehicle data](#vehicle-data). This keeps evcc `vehicle-api`/`twc3` chargers mapping `Unknown` → status A without aborting loadpoint cycles, while `soc`, `limitsoc`, `getmaxcurrent` and `range` getters reject `null` and active-session power, rate, energy and remaining-time fields stay `0`.
  - Unmapped or absent states also emit `"Unknown"`, and reachable parked or sleeping cars keep serving last-known cached numbers without waking; `/status` and MCP keep the last-known string beside `link`, and MQTT reports it beside `sleep_status`.
- **Reconnect & BLE gap recovery:** On reconnect, charge state refreshes in one round trip if awake, or via `30–300 s` bootstrap backoff after failed polls; incomplete bootstrap samples missing a known `charging_state` or valid `battery_level`, `charge_limit_soc`, or `charge_amps` retry up to `3` transmitted requests (`30/60/120 s`) before latching episode quiescence. After a `150 s` BLE gap, evcc ends plugged-in sessions and applies the loadpoint default mode; after a >`10 min` BLE outage without a default vehicle, evcc treats a newly plugged-in car as guest (`twc3` skips relay until replug/manual select).

## Body controller state (foreground VCSEC request)

```
GET /api/1/vehicles/{VIN}/body_controller_state
```

Foreground read (may connect/establish VCSEC context before `GET_STATUS`; no explicit wake), bounded by the `20 s` shared transaction budget plus [HTTP queueing](ARCHITECTURE.md#http-request-serialization). Completed retrieval attempts return `200` (check `response.result` for failure). Requires an owned `Host` (evcc clients without `Origin`/`Referer` work, so a direct cross-site request to a known IP can still trigger a foreground BLE read; [security](SECURITY.md)):

```json
{ "response": { "result": true, "vin": "<VIN>", "data": {
  "vehicle_lock_state": "LOCKED", "vehicle_sleep_status": "ASLEEP",
  "user_presence": "NOT_PRESENT" }, "reason": "success" } }
```

## Management

| Endpoint | Purpose |
|---|---|
| `GET /` (`/index.html`) | Web UI (status, pairing, quick commands). |
| `GET /status[?redact=1]` | Full device/vehicle status (`redact=1` hides PII, keeps `sys.board_mac`). |
| `POST /scan` | Time-limited BLE scan (fills `ble.devices`); flat `200` `{result:true,reason}`, or `503` `{result:false,reason}` if busy/unable to start (pre-dispatch runtime unavailability uses [the standard `503` envelope](#response-classes)). |
| `GET`/`POST /diag[?verbose=0\|1][&clear=1][&redact=1]` | Plain-text RAM log (`verbose` toggles raw-RX; `clear=1` deletes). |
| `GET`/`POST /coredump[?raw=1\|clear=1]` | Private bounded crash dump (default needs verified current build; `raw=1` skips verification; `clear=1` erases; modes exclusive). |
| `POST /crash/dismiss` | Confirms absence or erase; unconfirmed erase returns `200` `{ok:false,result:false,outcome:"unknown"}` (no auto-retry). |
| `GET /heap` | `{dt, b0, b_boot, unit:"KiB", scale:10, free[], largest[]}` — 24 h memory trend. |
| `POST /gen_keys[?force=1]` | Generate ECDSA P-256 key (`409` without `force` if present; requires confirmed/non-probation image state; `503` if `pending_verify`/unknown or OTA active). |
| `POST /set_vin` | `{"vin":"<17-char VIN>"}` (trimmed/uppercased; unchanged skips write/reboot; changed rotates identity + reboots; `409` if pending recovery, requires confirmed/non-probation image state, else `503`). |
| `POST /set_mqtt` | `{"broker":"host:port","username?":"…","password?":"…"}` (or case-insensitive `mqtt[s]://host[:port]`; `""` disables; embedded `user:pass@` rejected; stateless replacement — omitting credentials clears them; any credentials require `mqtts://`); a worker tests changed settings with the bridge’s normal client ID. HTTP waits up to 8 s. A timeout saves nothing; further probes may return `503` until the SDK client finishes cleanup. |
| `POST /set_syslog` | `{"server":"host:port"}` (bare host defaults port `514`; `""` disables) + reboot. |
| `POST /set_wifi` | `{"ssid":"…","pass":"…"}` (`curl`/`provision.py` only; unchanged skips write/reboot, identical text). |
| `POST /set_time` | `{"ms":<epoch ms>}` — temporary browser estimate (not persisted/authority); synced NTP makes valid intake a no-op. |
| `POST /set_ota` | `{"channel":"release"\|"dev"}` — switch update channel. |
| `GET`/`POST /ota/check[?ms=<epoch>][&pr=<N>]` | Start background update check (`pr=<N>` targets PR preview). |
| `POST /ota/update?offer=<ID>[&pr=<N>]` | Consume checked offer and start background install. |
| `POST /ota/upload` | `dev`-only signed app upload ([direct upload](#direct-signed-firmware-upload)). |
| `GET /ota/status` | Progress/offer + `channel` (source of current record/error), `configured_channel`, `offer_id`, `offer_changed` (`true` only), `upload`, `busy`, `verification`, `recovery_required_bytes`, `project`, `target`, full `elf_sha256`, per-boot `boot_id`, `pr?` (while PR targeted), `image_sha256`/`image_bytes` (when offer available), `target_elf_sha256?` (when feed offer or active download carries target build identity). |
| `GET /ota/changelog[?offer=<ID>]` | Current offer notes: `text/plain`, ≤`1024 B`, `no-store`; `204` empty, `409` stale ID. |
| `GET /api/proxy/1/version` | `{version, platform}` (`"ESP32"`/`"ESP32-S3"`/`"ESP32-C3"`/`"ESP32-C6"`). |
| `POST /mcp` | Stateless JSON-RPC 2.0 MCP server (`GET`→`405`, no SSE; [MCP.md](MCP.md)). |

- **PR preview downgrade rule:** `pr=<N>` refuses replacing a newer Development `major.minor.patch` core with an older preview core via OTA/Dev upload (use the preview's [signed USB installer](USER_GUIDE.md#updates-and-recovery)).
- **Config save, exclusive restart lock & identity guards:**
  - `/set_mqtt` and `/set_syslog` validate the request body and schema before loading config. Changed saves acquire the exclusive restart lock (`409` if busy) and return `firmware_verification` (`already_valid`, `not_in_probation`, `confirmed`, or an explicit unconfirmed/uncertain code).
  - In that field, legacy `critical_heap` means insufficient OTA recovery headroom (separate from the `4096 B` watchdog floor); unknown cleanup leaves a newly booted image unconfirmed; `result:true` acknowledges saved config rather than OTA confirmation; unchanged saves omit the field; setup `/save` never confirms and displays warnings preserved by `provision.py`.
  - MQTT and Syslog trim leading and trailing ASCII spaces, tabs, carriage returns and line feeds. An empty result disables the service. New targets reject remaining ECMAScript whitespace characters, including non-breaking spaces. New Syslog targets also reject ASCII control characters and DEL.
  - `/set_time`, `/set_mqtt`, `/set_syslog`, `/set_wifi` and `/set_ota` return `409` while an OTA download or flash write is active. `/set_ota` also returns `409` if the configuration store remains busy after four scheduler-tick waits ([ARCHITECTURE](ARCHITECTURE.md#http-request-body-and-allocator-failure-contract)).
  - `/gen_keys` returns `409` on pending VIN transition (or existing key without `force=1`); both `/gen_keys` and `/set_vin` return `503` when key storage cannot be verified or the running firmware image is still unconfirmed, and `500` on incomplete rotation (uncommitted or ambiguous commits reboot; committed key with pending cleanup uses supervisor retry).
- **OTA check/update lifecycle:**
  - `/ota/check`, `/ota/update`, `/ota/upload` return `409` if the shared operation gate is occupied (including pending post-timeout cleanup), `503` if service/nonblocking queue unavailable, `500` on startup failure. `/ota/check` returns `started:true` (no check ID; memory admission and worker run post-HTTP and publish errors to `/ota/status`; queue wait consumes the deadline without starting an OTA worker).
  - `/ota/update` refuses immediately (`503` `not enough memory for update`, without starting a background update task, withdrawing any stale offer) on insufficient recovery memory, and returns `409` while a newly flashed image awaits confirmation (`503` if unreadable). UI displays refusal reason without polling/retrying. Deadlines, memory failures or terminal network-cleanup failures withdraw the offer; notes are best-effort after clean close ([Architecture](ARCHITECTURE.md#ota-self-update)).
  - **Offer binding & retirement:** Completed offers bind channel, PR, version, notes, image hash/size and (when present in the manifest) `elf_sha256` to a 24-hex `offer_id`. Offered `channel` must match both start-time and current `configured_channel` (along with `pr`); initial status defaults to `release`, or `error`/`unavailable` if status lock is busy. Channel changes (during check → `error`), new checks, accepted install/upload or reboot retire offers (`idle`, `update_available:false`, `offer_changed:true`, empty `available`/`offer_id`, notes `204` or `409` for stale ID), whereas re-saving the same channel preserves the offer. The web UI confirms feed-update success only after observing a new `boot_id`, matching `current` version and `elf_sha256`, and `verification:"stable"`.
  - **Pre-install admission & verification:** Missing/stale IDs or PR mismatches return `409` `{result:false,offer_changed:true,reason}`. Malformed or duplicate IDs return `400` without disturbing valid offers. The worker rechecks manifest/notes before streaming, then verifies full length, SHA-256 and RSA signature before boot selection ([validation](ARCHITECTURE.md#transport-manifest-and-version-validation)).
- **MQTT/Syslog/WiFi config rules:** New MQTT/Syslog targets cap at `64` UTF-8 bytes, while existing targets up to `120 B` survive unrelated saves ([durability](ARCHITECTURE.md#configuration-durability)). MQTT `username` caps at `64` UTF-8 bytes and `password` at `128` UTF-8 bytes (exact bytes, no trimming, no ASCII control characters or DEL). WiFi acquires the exclusive restart lock and requires a confirmed or non-probation firmware image state before comparing credentials (`409` on busy lock, pending confirmation, or unreadable/unconfirmed image state; unchanged WiFi skips write/reboot).
- **Browser clock (`/set_time` and `/ota/check?ms=`):**
  - Before NTP commits, `/set_time` accepts finite ms in `[1700000000000, ceiling)` (`ceiling` defaults to `2033-01-01` when build date is omitted; [clock contract](ARCHITECTURE.md#clock-authority-and-session-establishment)), returning `503` if busy or `500` on syscall failure.
  - `/ota/check?ms=` accepts canonical unsigned integer ms in the same interval even after NTP commits. Intake checks run in order (`400` malformed `pr`, `409` active update, `400` malformed `ms`, `503` busy, `500` clock failure), each returning `started:false`.

### Direct signed firmware upload

`POST /ota/upload` accepts one raw signed app-only `.bin` (`dev` channel only, `release` returns `403`; use [local OTA procedure](DEVELOPMENT.md#local-ota-test-before-merge), verify target/authority; reboots board):

```bash
curl --fail-with-body --max-time 180 "http://<ESP32-IP>/ota/upload" \
  -H 'Content-Type: application/octet-stream' -H 'Expect:' \
  --data-binary @signed-app.bin
```

Send a regular file so `curl` sends `Content-Length`. Queries, multipart, transfer encoding or <`512 B` return `400`; >`0x1f0000 B` returns `413`. Accepts only the target's trusted RSA signature and equal/newer canonical version core (including repeated or PR/local versions; merged images rejected).

Upload uses the same operation, memory and probation rules as feed installs (`409`/`503`/`500`; config writes blocked while active; connection stays open for async work and status polling).
- Success returns `200 {"result":true,"reason":"installed; rebooting"}`; transfer or image validation failures return `400` with `/ota/status` details. Uncertain writer/boot outcomes report `outcome:"unknown"` and keep ownership without auto-retry.
- `/ota/status` sets `upload:true`, clears prior offers/PR/notes (`available` empty), and reports cached `verification` (`stable`|`pending_verify`|`unknown`), `busy` (active or retained writer work; cleanup can still return `409` after `busy` clears), a distinct 16-hex `boot_id`, full `elf_sha256`, version, project and target ([ownership](ARCHITECTURE.md#direct-signed-app-upload), [trust](SECURITY.md#ota-self-update)).

### Response classes

Invalid queries on `/gen_keys`, `/status`, `/diag` and JSON OTA routes return JSON errors in each route's flat or wrapped envelope (`/diag` exports remain text; `/ota/changelog` sends `Cache-Control: no-store` on text and `204`).

| Route class | Status and envelope |
|---|---|
| Vehicle command | Wrapped `response`; `200` success/no-op, `502` command failure, `404` unknown command, `400`/`413`/`503` intake errors. |
| `vehicle_data` | `200` wrapped JSON; `503` wrapped error or [plain evcc error](#evcc-integration); `400` invalid URI/query/selectors; `404` VIN mismatch. |
| `body_controller_state` | Wrapped `response`; completed attempt returns `200` (check `response.result`). |
| Configuration | Wrapped `response` (time/VIN/MQTT/Syslog/WiFi), flat `{result,reason}` (`/gen_keys`), or flat `{ok,result,channel}` (`/set_ota`, wrapped errors); `200`/`400`/`409`/`413`/`500`/`502`/`503`. |
| OTA check | Flat `{started,reason?}`; `200` queued, `400` malformed `pr`/`ms`, `409` busy, `503` unavailable, `500` setup fail (later memory/worker failures in `/ota/status`). |
| OTA update | Flat `{result,reason,offer_changed?}`; `200` started, `400` malformed/duplicate ID, `409` busy/probation or missing/stale/mismatched offer (`offer_changed:true`), `503` unavailable/insufficient memory/unreadable image state, `500` worker start fail. |
| Pre-effect REST OOM fallback | Flat `{result:false,reason:"out of memory"}`, `503` (even on wrapped routes). |
| Degraded mutation reply | `502` on unconfirmed REST vehicle command; `200` on other degraded replies. |

Configuration error codes: `400`/`413` intake errors; `409` active OTA download/flash (time/MQTT/Syslog/WiFi/channel), busy exclusive restart lock, unconfirmed/pending-verification image state on WiFi, pending VIN, or existing key; `502` `/set_mqtt` unreachable/TLS probe failure; `503` unreadable config/image identity or unavailable runtime; `500` persistence/rotation failure.

Vehicle commands, `vehicle_data`, `body_controller_state`, `/gen_keys`, `/set_vin`, `/scan` and `POST /mcp` return `503 {"error":"vehicle runtime unavailable","retryable":false}` before dispatch when vehicle runtime is unavailable (non-JSON-RPC on `/mcp`); pre-effect allocation or internal handler errors return `503 text/plain` (`out of memory`).

REST/MCP commands, config saves, browser clock, key/VIN transactions and OTA starts latch a bounded request-local outcome; if post-effect reply allocation fails, fixed JSON emits `reply_degraded:true` (inside `response` on wrapped routes, at root on flat routes) and `outcome`:

| `outcome` | `result` | Meaning |
|---|---|---|
| `succeeded` | `true` | API op succeeded (adds no proof of physical execution, pairing or flash completion). |
| `unknown` | `false` | Primary outcome unconfirmed; effects may have occurred. |
| `applied_recovery_pending` | `false` | Changed identity saved; local recovery incomplete (`recovery_pending:true`). |

Degraded `/ota/check` emits `started:true` only if task start succeeded, else `started:null` (even if browser clock changed). Exclusive restart locks are acquired before saving and attempted at most once; identity continuations never confirm pending images; no mutation retries. Header/partial-send failures are terminal (no second reply; fixed fallback response needs no heap allocation, though socket writes can still fail—inspect state before retrying).

Key enrollment runs automatically with the existing Charging Manager key (no HTTP command; [pairing](USER_GUIDE.md#pairing-and-identity)).

### Diagnostic export and heap trend

- **`/status?redact=1`:** Replaces `vin`, `ip`, `wifi.ssid`, vehicle/scanned BLE addresses and names, `mqtt.broker` and `syslog.host` with `"<redacted>"`; keeps keys and `sys.board_mac`.
- **`/diag?redact=1`:**
  - Redacts identifiers per line (retaining `sys.board_mac`), drops a wrapped partial first line, replaces lines >`288 B` with `"<redacted>"` (and truncated secrets to EOL), and replaces known netif/WiFi (`<ba-add>` AP)/TLS DNS/MQTT URI parse-error records.
  - For recognized BLE protocol and identifier-bearing app records, the RAM ring flattens embedded CR/LF (also visible in raw `/diag`). Serial and Syslog keep original bytes except MQTT URI parse errors (replaced credential-free before all sinks even if ring allocation fails).
  - Inspect exports before sharing. `verbose=0` disables raw-RX logging (`X-Diag-Verbose` echoes); `clear=1` erases RAM log.
- **`/coredump`:**
  - Streams up to the admitted image length in `256 B` chunks (default export requires a verified current build; `raw=1` exports the admitted unverified artifact, never the full partition; `clear=1` erases).
  - Modes are exclusive: unknown or conflicting query modes return `400` before erase; missing dumps return `404`, unverified default exports `409`, query failures `503`, and concurrent operations `409`. Stream errors abort without a second JSON reply, and boot never erases foreign dumps.
  - Decode with the matching ELF (`last_crash.dump_elf_sha256` or running `elf_sha256`):
  ```bash
  esp-coredump info_corefile -c coredump.bin '<matching-build>.elf'
  ```
- **`/crash/dismiss` & deletion rules:** Clear and dismiss share one deletion owner, invalidate current-build summary/download before erasing, and acknowledge only confirmed absence/erase (SDK errors remain unconfirmed; dismiss hides report only on success, clear leaves fault-reset report; post-effect OOM preserves degraded outcome; no auto-retry; web UI has no crash delete/raw-download caller; [export privacy](SECURITY.md#syslog-and-diagnostic-export)).
- **`/heap`:** Samples in tenths of a KiB (oldest first, `null` for empty buckets). Falling `free[]` indicates leak; `largest[]` near `4 KiB` indicates fragmentation. `.noinit` DRAM ring survives soft restarts if magic, layout fingerprint and CRC match (OTA may relocate/overwrite it; [placement](ESP_IDF_MATRIX.md#retention-placement)); samples before `b_boot` are prior-boot.

### Configuration checks

VIN/MQTT/Syslog/WiFi/channel mutations return `503` if existing config cannot be read (never overwrite unreadable config with defaults).

- **`/set_mqtt`:** Connects to a changed non-empty broker before saving (`400` refusal/bad URI/invalid credentials/plaintext auth, `502` unreachable/TLS verify fail, `503` insufficient contiguous memory or MQTT connection busy (retry), `500` durable save fail; `""` disables and clears credentials). Use an ASCII hostname or IPv4 address with an explicit port, or an explicit `mqtt://` / `mqtts://` URI (omitted ports default to `1883` / `8883`). The parser also accepts bracketed IPv6 literals. The shipped firmware requires an IPv4-reachable broker. Paths, queries, fragments and embedded `user:pass@` userinfo are rejected on new saves — supply optional `username` (≤`64 B`) and `password` (≤`128 B`, requires `username`) fields instead. Each save replaces the full MQTT configuration (omitting or clearing `username`/`password` switches to anonymous). Schemeless entries pick `mqtts://` when credentials are set or port `8883` is specified, else `mqtt://`; explicit `mqtt://` is rejected when credentials are present. Case-insensitive `mqtt://`/`mqtts://` normalize to lowercase scheme preserving authority case (others rejected). Live bridges are paused before checking the INTERNAL largest free block for probe admission. TLS checks bundled CA roots with SNI and no plaintext fallback (see `/status.mqtt.tls`, `auth` and `error`).
- **`/set_wifi`:** Password may be `""` (open), `8–63` UTF-8 bytes (WPA2), or `64` ASCII hex chars (raw PSK). Atomic config retains the prior credentials until the new credential pair obtains a lease. Sustained authentication refusal or an absent SSID for `180 s` restores the backup and sets `wifi.rolled_back`. If Ethernet interrupts a running WiFi trial, the supervisor resumes that window after the wired lease is lost ([provisioning](USER_GUIDE.md#provision-without-rebuilding)). Confirmed changed saves clear `wifi.rolled_back` before legacy mirroring/reply; failed/unchanged requests keep it; a busy exclusive restart lock refuses before saving.

### Status fields

| Key | Content |
|---|---|
| `vin`, `ip`, `version` | Device identity. |
| `key_present`, `key_fingerprint`, `key_created` | Key state (`key_created` epoch omitted if unknown; new stamps require NTP). |
| `paired`, `paired_at`, `reauth` | `paired`: stored VCSEC session; `reauth`: advisory hint (may coexist with `paired:true`); `paired_at`: first status observation of stored session (new stamps require NTP; existing dates have unknown provenance; omitted if unknown). |
| `session_available`, `sessions` | `session_available`: usable RAM VCSEC session for current identity (not reachability/acceptance); `sessions.vcsec` and `sessions.infotainment`: `{runtime_known, runtime_usable, persistence}` (`unknown`\|`unconfirmed`\|`confirmed`\|`error` for current observation; cache-only, no storage/BLE I/O). |
| `wifi` | `{ssid?, rssi?, std?, rolled_back?}` is always present. A WiFi connection adds SSID, RSSI and the standard when known. After rollback, `rolled_back: true` appears even while disconnected. |
| `eth` | `{link, speed?, full_duplex?}` (present **only** when Ethernet holds lease; `speed` in Mbit once PHY negotiates; no MAC, no redaction). |
| `ble` | `{connected, scanning, phase?, phase_s?, rssi?, addr}` when connected; otherwise includes `devices:[{addr,name,rssi,connectable}]`, and `connect_fail?`/`rssi?`/`car_connectable?` appear while disconnected and actively failing. |
| `link` | `"awake"\|"idle"\|"asleep"\|"unreachable"\|"unknown"` (`"idle"` = reachable, not provably asleep = "Parked"). `vcsec_sleep` (`AWAKE\|ASLEEP\|UNKNOWN`) is raw un-debounced flag. |
| `vehicle` | `{soc, usable_soc, status, charge_limit, power, amps, actual_amps, volts, phases}` — present only when `link=="awake"` and the charge-state sample is ≤`30 s` old. Invalid SoC percentages, charge limits and negative `amps` readings are omitted ([Web UI](ARCHITECTURE.md#web-ui)). |
| `last`, `last_seen_s`, `charge_age_s`, `charge_seq` | Last `{soc, usable_soc, status}`, seconds since Infotainment contact, seconds since the last charge-state sample, and its sample sequence, which resets on reboot or pairing reset (`charge_age_s`/`charge_seq` omitted if none; [Web UI](ARCHITECTURE.md#web-ui)). |
| `mqtt` | `{configured, connected, tls, auth, broker?, error?}` (`broker` is credential-free `host:port`, omitted when unconfigured; `auth` reports whether credentials are active without exposing username or password). |
| `syslog` | `{configured, resolved, reachable, host?, port?, error?, dropped_lines?}` (`reachable` is advisory 800 ms TCP port connect hint held `60 s`, not delivery gate). |
| `ota` | `{channel, verification, busy?}` — configured channel (`release`\|`dev`), cached verification state (`stable`\|`pending_verify`\|`unknown`), and `busy: true` only while an OTA operation owns the gate ([Web UI](ARCHITECTURE.md#web-ui)). |
| `tele` | Optional `{climate, drive, tires, closures}` cached domains while BLE connected ([status emitter schema](../main/logic/status_model.hpp)). |
| `last_reboot` | `"heap:<n>"` consumed heap-restart breadcrumb, or `heap:nvs-read-error` / `heap:nvs-clear-error` / `heap:nvs-invalid` (ambiguity, not proof of cause); omitted when absent. |
| `pairing_blocked` | Optional cached reason: `key_reload_required`, `key_runtime_mismatch`, `key_storage_unavailable`, `key_cleanup_pending`, `vin_transition_pending`. |
| `identity_state` | Cached recovery state: `ok`, `reboot_required`, `cleanup_pending`, `vin_transition`, `storage_unavailable`, `unknown` (`ok` = Ready without known local recovery block, not usable key/session/vehicle proof). |
| `sys` | `{board_mac, free_heap, min_free_heap, largest_block, uptime_s, wifi_reconnects, reset_reason, safe_mode, runtime_state, fatal_component?, diag_dropped_lines?, stack_min_free_quantum_bytes, stack_min_free_bytes:{<context>:number|null}}`. |
| `last_crash` | `reason`, `reason_code`, `fault`, `coredump`, `artifact_present`, `raw_available`, `query_error`, `foreign_dump`, `checksum_verified`, `dump_identity` (`current`/`foreign`/`unverified`), `summary_available` (`pc`, optional `task`/hex `backtrace`, `corrupted`/`truncated`/`isr`, `elf_sha256?`, `dump_elf_sha256?`). Present for undismissed faults/artifacts/query errors. |

- **Stack headroom (`sys.stack_min_free_*`):**
  - Quantum is `256` B; `sys.stack_min_free_bytes` always includes all 24 [registered contexts](../main/logic/stack_context.hpp). Unsampled contexts emit `null`; sampled values are conservative historical minima rounded down to `256 B` (`0` = observed `0–255 B`, not unsampled/overflow; `15872` = saturated ≥`15872`).
  - Callback names mark entry contexts (shared/aggregated across tasks, e.g., MQTT dispatch and logger, so not per-task minima). Values are sampled per context rather than as one globally simultaneous snapshot, and do not reflect or restrict commands, maintenance or recovery (the supervisor keeps its separate exact minimum).
- **Runtime & crash fields:**
  - `sys.runtime_state` reports `booting`, `ready`, `safe_mode` or `fatal` (`fatal` stops services; status exists only if HTTP started). `sys.fatal_component` (`clock`, `nvs`, `configuration`, `identity`, `bluetooth`, `http`, `network`, `vehicle`, `ota`, `heap_supervisor`, `application`, `unknown`) appears only in `fatal` from the same atomic snapshot.
  - `sys.diag_dropped_lines` and `syslog.dropped_lines` are boot-local unsigned 32-bit counters (omitted at `0`; unaffected by log clear; neither proves UDP delivery).
  - Xtensa (`esp32`/`s3`) emits on-device `backtrace`; RISC-V (`c3`/`c6`) has no on-device backtrace (`corrupted` can appear; dumps unwind offline).
- **Link, heap & compatibility:**
  - `ble.rssi` reports the live link when connected, or the latest target-advertisement sample during connect failures (not proof of connection). `ble.phase` and `ble.phase_s` appear together (`connecting` countdown to give-up, `waiting` to retry; `0` = now).
  - Heap fields are INTERNAL-only (PSRAM cannot mask them; watchdog monitors `sys.largest_block`), and `sys.board_mac` is the physical eFuse MAC.
  - `/api/proxy/1/version` appends `-esp32` on all targets (strip to compare with `/status.version`; `platform` identifies chip). Synchronous commands hold the shared HTTP worker ([serialization](ARCHITECTURE.md#http-request-serialization)).

## MQTT topics

Node ID is `teslakey_<lowercase-vin>` (board-derived temporarily before a VIN is set; changing VIN creates a new HA device after reboot and **does not** delete old retained topics—manually clear `homeassistant/<sensor|binary_sensor>/<old-node>/` and `tesla-key/<old-node>/` on the broker to avoid stale entities).

```
tesla-key/<node>/availability                 online | offline   (LWT, retained)
tesla-key/<node>/charge      {soc,usable_soc,charge_limit,power,amps,range,rate,charging_state,
                              actual_current,current_request,volts,phases,energy_added,
                              minutes_to_full,limit_reason}
tesla-key/<node>/climate     {inside,outside,setpoint,on,preconditioning,
                              cop,cop_cooling,cop_temp,cop_reason,
                              front_defrost,rear_defrost,defrost_mode}
tesla-key/<node>/drive       {shift,odometer}
tesla-key/<node>/tires       {fl,fr,rl,rr,warn}
tesla-key/<node>/closures    {locked,door,frunk,trunk,window,user}
tesla-key/<node>/vehicle     {sleep_status: AWAKE | ASLEEP | IDLE | UNREACHABLE}
tesla-key/<node>/device      {wifi_rssi?,ble_rssi?,ble_connected,paired,session_available,boot_time?,free_heap,
                              version,largest_block,min_free_heap,reset_reason,
                              reset_reason_code,crash_dump,safe_mode,runtime_state,fatal_component?,identity_state,
                              wifi_reconnects,
                              mqtt_reconnects,stack_min_free_quantum_bytes,
                              <context>_stack_min_free_bytes}
homeassistant/<sensor|binary_sensor>/<node>/<object>/config   (discovery, retained)
```

`device` uses the same 24-context stack registry, `null`s, `256 B` quantum and `15872` saturation as `sys.stack_min_free_bytes`, flattened uniformly as `<context>_stack_min_free_bytes` (including `httpd_stack_min_free_bytes`, `vehicle_stack_min_free_bytes`, `auto_pair_stack_min_free_bytes` and `mqtt_stack_min_free_bytes`). `wifi_reconnects` counts post-outage network recoveries including Ethernet (not live WiFi/Eth handovers; HA discovery label **Network reconnects**).

- **State retention & empty caches:** All state topics are retained JSON. Unseen numeric fields are omitted (showing *unknown* in HA, not `0`); range, rate and odometer use metric units (`km`, `km/h`). `energy_added` keeps `device_class: energy` (`kWh`) without `state_class` because Tesla's per-session value can step downward and resets to `0` per session (`measurement` is invalid for `energy`, and `total` lacks MQTT `last_reset`). Invalid or initially empty caches publish retained `{}` once per connection (rearmed on reconnect) then stay quiet until valid data arrives.
- **Sleep, freshness & parity:** Parked sleep pauses source polls while serving last-known values (charge and drive can refresh via wake/bootstrap one-shot, charge via [charging-pause probe](#vehicle-data)); payloads carry no per-domain age. `paired` and `session_available` match `/status` (`availability` is independent of both), and recovery fields (`safe_mode`, `runtime_state`, `fatal_component`, `identity_state`) mirror `/status` (`fatal_component` omitted outside `fatal`) without adding command or discovery entities (Safe Mode intentionally skips the MQTT bridge, and active `mqtts://` bridges briefly publish `offline` while paused for OTA checks/updates or broker probes, so Home Assistant observes offline availability during those windows). Configure brokers in [User Guide](USER_GUIDE.md#home-assistant-mqtt); runtime admission and retries are in [Architecture](ARCHITECTURE.md#home-assistant-mqtt-bridge).
