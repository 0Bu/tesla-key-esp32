# User guide

[Quick start](https://github.com/0Bu/tesla-key-esp32/blob/main/README.md)

## Hardware

- **ESP32, ESP32-S3, ESP32-C3 and ESP32-C6** need at least 4 MB flash for dual OTA. WiFi uses 2.4 GHz.
- Classic ESP32 requires rev. v3.0 (ECO3) or newer; the web installer blocks older detected revisions,
  and the bootloader rechecks at startup if detection fails.
- ESP32-C3 requires rev. v0.3 or newer; the web installer blocks older detected revisions, and
  the bootloader rechecks at startup if detection fails.
  Its 10 dBm WiFi limit mitigates [reported Super Mini startup failures](https://github.com/0Bu/tesla-key-esp32/issues/415);
  if startup fails, retain the serial log and check USB power and the antenna.

[C5 target decision](https://github.com/0Bu/tesla-key-esp32/blob/main/docs/adr/0004-drop-esp32c5-target.md)

### Wired networking (optional, esp32s3)

The ESP32-S3 image supports **WIZnet W5500 Ethernet** via SPI. It probes these pinouts in order.

| Board | SCLK | CS | MISO | MOSI |
|---|---:|---:|---:|---:|
| M5Stack AtomS3 Lite + ATOMIC PoE Base (802.3af) | 5 | 6 | 7 | 8 |
| Waveshare ESP32-S3-ETH | 13 | 14 | 12 | 11 |

Custom builds can prepend a pinout in Kconfig. Connect Ethernet before boot. With an early DHCP
lease, WiFi stays off. Set the VIN in the web UI. Without a lease, the device falls back to WiFi or
the setup portal. Late Ethernet can coexist with station WiFi. See
[network startup and fallback](ARCHITECTURE.md#wifi--lan-connectivity).

## Provision without rebuilding

Use `provision.py` over HTTP to preserve non-volatile storage (NVS). A partial NVS image replaces the entire partition,
including private keys and sessions. After a **Clean flash** in the web installer, you can configure
WiFi directly over USB ([USB setup](#updates-and-recovery)). For first-time setup over WiFi instead,
join `tesla-key-esp32-setup`. Open `http://192.168.4.1/` in a browser if the setup form does not
appear automatically, or run the command below.

```bash
python3 provision.py --url http://192.168.4.1 --ssid MyNet --vin '<VIN>'
# password is prompted without echo; automation: --password-stdin or a chmod-600 --password-file
```

On the LAN, use `--url http://tesla-key-esp32.local` or the board's IP address. Use the IP address
when there are multiple boards. Failed WiFi changes roll back once. Use the separate VIN command
only for an intentional identity change, which clears pairing.

```bash
python3 provision.py --url 'http://<ESP32-IP>' --mode lan \
  --vin-only --vin '<VIN>' --confirm-vin-change
```

- SSID and password must not contain NUL bytes. SSID must be 1–32 UTF-8 bytes. Use an 8–63-byte UTF-8 WPA2/WPA3 passphrase or 64 ASCII hex digits for a raw PSK.
- For open WiFi, leave the password blank in the setup portal or LAN API. Use `--open-network` with
  `provision.py`.
- For low-level recovery, verify a complete NVS backup before writing to `0x9000`.

If the board is retrying WiFi or waiting for Ethernet, the setup AP closes when either
gets a DHCP lease, after 10 minutes without an AP client, or after 30 minutes total.
Power-cycle to reopen it if the network is still down. If neither interface can retry,
or boot could not confirm a WiFi rollback and saw no lease, the AP stays open until
you save the setup form or complete USB Wi-Fi setup.

## Pairing and identity

With a VIN configured, the device sends its Charging Manager key automatically. If the session is
still unconfirmed, retries back off to 60, 120, 240 and then 300 seconds. Keep the keycard on the
console reader and watch for the prompt. A failed storage read or active OTA pauses enrollment.

Changing VIN or regenerating the key clears the old pairing. Re-saving the same VIN is a no-op.
Connection recovery reuses the existing key. [Pairing lifecycle](ARCHITECTURE.md#pairing-lifecycle--invalidation)

If setup reports that VIN recovery is pending or unreadable, leave the VIN blank to save network
settings first, then boot into normal firmware so automatic recovery can finish (or inspect the
web UI and diagnostics if recovery stays paused) before setting the VIN.

## evcc

- The web UI fills in the VIN and prefers the device's IPv4 address. Reserve that address in your
  router if evcc uses it.
- For the [YAML example](https://github.com/0Bu/tesla-key-esp32/blob/main/docs/examples/evcc-custom-vehicle.yaml), replace `DEVICE_HOST` and
  `REPLACE_WITH_VIN` in every URI. The device uses HTTP port 80.
- Paste the mapping directly into **Custom device**. In `evcc.yaml`, put the mapping inside one
  `vehicles:` list item with `name: tesla` and `type: custom`, then restart evcc.
- Check vehicle state before repeating a command after a timeout. [Request deadlines and results](API.md#commands)

## Updates and recovery

In **Firmware**, click the version to choose **Release** (default) or **Development** (main builds).
Click the download icon, confirm the update and wait for reboot. OTA preserves configuration and
keys. If a channel change, another check or an updated candidate invalidates the offer, check again.

In the USB installer, **Connect** restarts the board to read its chip, partition table and selected app header. The log shows the **Boot candidate** with its project, version and slot. The bootloader can fall back to another slot if the rest of that image fails validation. Choose the write mode based on the result.

| Mode | Effect |
|---|---|
| **Flash** | Updates the bootloader, partition table, app and OTA selector. Preserves WiFi, VIN, MQTT, pairing and sessions on a compatible tesla-key-esp32 layout. If the log reports `Installed firmware unknown`, choose this only for a known tesla-key-esp32 installation. |
| **Clean flash** | Erases all flash after confirmation. Use for first installation or intentional recovery. Back up NVS before erasing an existing configuration. |

If the installer reports an unsupported partition layout, it stops inspecting the board after reading the partition table and offers **Clean flash**. The installer checks the table’s MD5 checksum when present, its end marker, the OTA slot numbering and the flash ranges. To keep configuration, the installed table must have exactly one partition named `nvs`, with type `data/nvs`, offset `0x9000` and size `0x6000`. Compatible older layouts without a checksum or coredump partition can still keep their settings.

- After an install the log shows `Booted <version>`, or a warning after 20 s.
- After a **Clean flash**, the installer automatically detects first-time setup over USB (Improv Wi-Fi Serial), shows a Wi-Fi setup dialog to scan and join a 2.4 GHz network without switching to the setup AP, and opens `http://tesla-key-esp32.local` in a new tab once connected (reload after a few seconds if the board is still restarting, then enter your 17-character VIN in the web UI to enable pairing). Click **Skip** to fall back to the `tesla-key-esp32-setup` AP; ordinary **Flash** (keeping NVS) skips this dialog.
- A single authorized port can auto-reconnect and reset the board. After a board reset or with
  several authorized ports, follow the log's prompt to click **Connect**.
- After a timeout, wait for the serial operation to release the port. If the port remains reserved,
  reconnect the board and reload the page.
- Add `?trace` to the installer URL for a serial packet trace.

Never flash an unsigned local build: it cannot boot. [Verified delivery procedures](DEVELOPMENT.md#delivery).

A reviewed same-repository PR with the `signed-preview` label may offer a signed installer at
`https://0bu.github.io/tesla-key-esp32/PR/<N>/`. Its version is `<stable>-PR-<N>` and it remains on
the selected update channel. The preview disappears when closed, force-pushed or unlabelled.
Preview OTA updates and direct Dev uploads still block downgrading the `major.minor.patch` base
version. A preview built on an older Release version cannot replace a newer Development version
over OTA—use the preview's signed USB installer instead. Previews on an equal or newer base
version follow the normal update checks.

### Update memory recovery

Boards running a build without target RAM settings refuse OTA checks with `not enough memory for update` (or stay pending verification and roll back on reboot for `esp32s3`). Reinstall once via USB **Flash** ([Updates and recovery](#updates-and-recovery)) from a compatible signed release—keeping WiFi, VIN, pairing and sessions—or use the [app-only USB procedure](DEVELOPMENT.md#delivery) for a signed app. Never use an unsigned local build or `v1.6.5` on `esp32s3`.

| Target | Affected builds | Minimum fixed release | Notes |
|---|---|---|---|
| `esp32c3` | `v1.6.3` / older Dev builds | `v1.6.4+` | `v1.6.2` and older are not refused upfront but must still update only to a fixed release to avoid rollback. |
| `esp32` | `v1.6.3`–`v1.6.4` / older Dev builds | `v1.6.5+` | Margin stays tight; if a live vehicle link or MQTTS causes refusal, reboot and retry. |
| `esp32s3` | `v1.6.5` and older / older Dev builds | `v1.6.7+` | If an unconfirmed OTA stays pending and checks refuse, power-cycle once (unplug PoE or USB) before updating. |

## Home Assistant (MQTT)

Edit the broker (`host:port` or `mqtt[s]://host[:port]`) in the web UI's **MQTT** row; optional **Username** and **Password** fields appear once a TLS target (`mqtts://…` or `:8883`) is entered. The dialog stays open while the device briefly pauses the existing bridge to test the new settings with its normal client ID. A successful test closes the dialog, saves the configuration and reboots. A failed test keeps the dialog open with the error shown inline so nothing is saved and the bridge reconnects to its saved broker. Active `mqtts://` bridges also publish `offline` and pause briefly during OTA checks and updates so TLS memory stays available, then reconnect automatically if the device does not reboot. [MQTT Discovery](https://www.home-assistant.io/integrations/mqtt/#mqtt-discovery)
adds a **Tesla Key** device with read-only telemetry.

Use `host:8883` or `mqtts://host[:port]` for TLS (verified against bundled CA roots with SNI and no plaintext fallback; use explicit `mqtt://host:8883` only for anonymous plaintext on port `8883`). Setting a username or password requires TLS (`mqtts://`; on `POST /set_mqtt`, schemeless `host:port` with credentials selects `mqtts://`, while explicit `mqtt://` with credentials is rejected). Each save replaces the full MQTT configuration — re-enter credentials when updating an authenticated broker, or leave both empty to switch to anonymous — and check `mqtt.tls`, `mqtt.auth` and `mqtt.error` in `/status`.
[Transport selection and trust](SECURITY.md#mqtt-transport)

Build defaults are in `scripts/idf-docker.sh idf.py menuconfig` → *Tesla Key Configuration* (used only before the first saved runtime configuration).

| Option | Default | Purpose |
|--------|---------|---------|
| `CONFIG_TESLA_MQTT_BROKER_URI` | `""` | Initial broker (`mqtt://host[:port]`, `mqtts://host[:port]`, or `host:port`; `:8883` and credentials select `mqtts://`; empty = disabled). Overridden by the runtime configuration saved through the web UI. |
| `CONFIG_TESLA_MQTT_USERNAME` / `_PASSWORD` | `""` | Initial broker auth (optional; requires `mqtts://`; overridden by runtime saves). |
| `CONFIG_TESLA_MQTT_DISCOVERY_PREFIX` | `homeassistant` | HA discovery prefix. |
| `CONFIG_TESLA_MQTT_BASE_TOPIC` | `tesla-key` | State-topic prefix. |
| `CONFIG_TESLA_MQTT_PUBLISH_INTERVAL_S` | `15` | Republish cadence (also publishes on every reconnect). |

## Syslog

The device forwards console logs over UDP (RFC 5424) in **cleartext and unredacted**. Set `host:port`
in the **Syslog** row (default port 514; blank disables). It saves the value in persistent configuration storage,
overriding `CONFIG_TESLA_SYSLOG_SERVER`, and reboots.

`syslog.reachable` in `/status` is an advisory TCP port connect hint (`800 ms` timeout, held `60 s` on success); verify delivery on the collector.
[Diagnostic export](SECURITY.md#syslog-and-diagnostic-export)

## Troubleshooting

Inspect the web UI first, then `/status`, `/diag` and `/heap` as needed. Device requests require
access to your trusted LAN. Commands, pairing, update checks, verbose logging and clearing a crash dump
change state; distinguish them from reading an existing log or cached status.

| Symptom | Check | Next step |
|---|---|---|
| Update check always reports insufficient memory, or an update rolls back | Target RAM settings and running version | Follow [update memory recovery](#update-memory-recovery); preserve NVS and use a compatible signed image. |
| Installer has no serial port | Data cable, browser Web Serial support, port already in use | Close other serial programs or tabs; hold BOOT while connecting or use BOOT + RESET. |
| Installer: version not seen within 20 s | Adapter without reset lines, a native USB port that reconnected late, or an image that does not boot | The firmware is already on flash: press **Reset** or the board's RESET button, or reconnect the cable, and read the log. If it still does not start, reinstall with **Flash** rather than **Clean flash**. |
| `.local` will not load | DHCP lease in router | Open the current IP. Use that IP or `.local` for browser saves. |
| No WiFi | SSID/password, open or WPA2/WPA3 network | Use the setup AP or `provision.py`. If the AP closed while the board was waiting for a lease, power-cycle to reopen it. [Provisioning and AP time limits](#provision-without-rebuilding) |
| No pairing prompt | VIN configured, `key_present`, BLE range, NFC card on reader | Place the keycard on the reader and wait for the automatic same-key retry with backoff, then confirm on the touchscreen. |
| BLE connection fails | `/status.ble.connect_fail`, `car_connectable`, log cause | Move closer; disconnect another phone/fob if the car advertises non-connectable. |
| Command times out | BLE availability and vehicle state | Check whether the command took effect before retrying. [Command results](API.md#commands) |
| evcc shows the car as disconnected while it is plugged in | BLE range, `link` in `/status` | Bring the device back into Bluetooth range. An unreachable car reports `charging_state: Unknown`, which evcc maps to status A until the car answers again. With a charger that reports its own status, only the vehicle card and vehicle detection change; [other chargers](API.md#evcc-integration) end the session. |
| evcc has no SOC/current | `port: 80`, VIN, cache freshness | Inspect `.response.response.charge_state` from `vehicle_data`; active stale telemetry returns `503`. |
| Key needs attention | `/status.reauth`, stored session and BLE availability | Reconnection and same-key pairing run automatically. Place the NFC card on the reader and confirm a pairing prompt on the touchscreen. No firmware erase is required. |
| MQTT save fails | HTTP status and reason returned by `/set_mqtt` | For `400`, check the broker URI and credentials. For `502`, check connectivity and TLS. For `503`, retry if the reason reports a busy MQTT connection or insufficient contiguous memory. A failed probe leaves the saved broker unchanged. |
| Syslog says unreachable | Collector DNS and UDP delivery | The TCP port connect check is only advisory; a UDP-only collector still receives logs. |
| Restart or crash | `sys.reset_reason`, `last_crash`, `last_reboot`, heap trend | Retain evidence and match a dump to the same build's ELF before clearing it. |

### Web status and pairing recovery

Failed or timed-out UI polls retain the last values and clear on the next successful refresh. Send
actions from the button inside the gauge; tapping the surrounding card does nothing. Bottom lines
show reported charging current/power; the snowflake reflects the last climate, preconditioning,
overheat-protection or defrost state (possibly cached); the grey ring shows the last charge level
while parked, asleep or waking. If the car reports a charge level with a missing or unknown charging state,
the gauge still shows the level and disables the charge action until the state is known.

**Pairing paused** indicates a local storage or identity-recovery block; storage checks and
saved-key cleanup retry automatically. If an automatic first-time key save cannot be immediately
confirmed, the device restarts once to reload the saved identity cleanly. Other mismatches stay
paused—inspect diagnostics instead of regenerating the key. Normal pairing has no extra key-send button or notice.

**Device recovery required** names the subsystem that failed during startup and indicates that vehicle services are stopped.
Use HTTP diagnostics when available, or serial logs on early boot failures, and retain
evidence before recovery.

### Safe mode and fatal startup

Safe mode keeps networking, the web UI and OTA running when started, while BLE, vehicle tasks and
MQTT stay off. Inspect `sys.safe_mode`, boot logs, the first crash and counter-storage errors before
restarting or changing settings.

After fixing the cause, one intentional restart clears the crash sequence only if its counter in NVS
is readable, valid and resets cleanly; confirm `sys.safe_mode` returns false. If storage errors or
safe mode persist, preserve logs and investigate recovery—repeated resets or firmware flashes do not
repair shared NVS, and erase/restore/key replacement needs a separate plan
([NVS retention](SECURITY.md#nvs-retention)).

A fatal startup failure can halt a valid image before HTTP or Syslog starts (while a pending OTA
image rolls back). Save the serial boot log and note which startup subsystem reported `FATAL`, then use the signed
[delivery/recovery procedure](DEVELOPMENT.md#delivery) if firmware repair is needed; do not erase
configuration or change identity on a halt alone.

### Sharing diagnostics

For sharing, use `/status?redact=1` and `/diag?redact=1`, then inspect the output: the board MAC
remains visible. Core dumps, NVS backups and unredacted Syslog are private artifacts.
[Diagnostic export](SECURITY.md#syslog-and-diagnostic-export).

For a specifically authorized wake investigation, `scripts/capture_wake.py <url> --wake` writes
an exclusive 0600 log under a private 0700 directory, redacts VIN/frame bytes by default and resets
verbose logging on exit. `--include-sensitive` produces private evidence; never publish it.
