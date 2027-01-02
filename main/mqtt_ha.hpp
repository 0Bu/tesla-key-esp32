#pragma once

#include "logic/mqtt_uri.hpp"
#include <string>

class VehicleController;
class NvsStorageAdapter;

// ─── Home Assistant MQTT bridge ───────────────────────────────────────────────
// Publishes every cached telemetry value + device status to an MQTT broker using
// Home Assistant's MQTT-Discovery convention, so all entities auto-appear in HA
// grouped under one device. Read-only: no command topics are subscribed (the car
// is never controlled or woken from HA — see the "telemetry only" design choice).
//
// Broker config is resolved at start: NVS key "mqtt_uri" (set from the web UI)
// overrides CONFIG_TESLA_MQTT_BROKER_URI. If no broker is configured the bridge
// stays disabled and mqtt_ha_start() is a no-op.

// Start the bridge (call after WiFi is up). Spawns its own publisher task; returns
// immediately. Safe to call when MQTT is unconfigured (logs and returns).
//
// OPTIONAL subsystem (issue #204): returns true when the bridge is either
// disabled-by-config (nothing to start) or fully up, and false only when a configured
// bridge could not create its client/task — in which case it unwinds the partial client
// and leaves the bridge disabled (public status reports not-configured/not-connected). A
// false return must NOT stop boot; the primary BLE/HTTP proxy runs on regardless.
bool mqtt_ha_start(VehicleController& vehicle, NvsStorageAdapter& config_store);

// The transient probe exclusively borrows the SDK client ID. Its worker resumes the
// existing client after the probe has retired, including failed and timed-out probes.
bool mqtt_ha_pause_for_probe() noexcept;
void mqtt_ha_resume_after_probe() noexcept;

// Pause an active MQTTS TLS bridge before OTA heap admission and across OTA transfers so
// its mbedTLS record buffers and 8 KiB task stack do not run concurrently with OTA TLS.
// Call mqtt_ha_resume_after_ota() on every non-reboot exit when Paused is returned.
tk::MqttOtaPauseResult mqtt_ha_pause_for_ota() noexcept;
void mqtt_ha_resume_after_ota() noexcept;

// Status accessors for GET /status (the web-UI "Connection" block).
bool        mqtt_ha_configured();  // a broker URI is set (bridge enabled)
bool        mqtt_ha_connected();   // a live MQTT session is up
bool        mqtt_ha_tls();         // the connection uses mqtts:// (TLS)
bool        mqtt_ha_auth();        // credentials (runtime fields or legacy userinfo) are configured
std::string mqtt_ha_broker();      // "host:port" shown in /status ("" if unconfigured)
std::string mqtt_ha_last_error();  // last connection error ("" when none / connected)
