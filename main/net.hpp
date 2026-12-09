#pragma once

#include "esp_netif.h"
#include "logic/net_link.hpp"
#include "logic/wifi_rollback.hpp"

#include <optional>
#include <string>

// The firmware's ONE network-transport seam. Everything above it — the HTTP server, MQTT,
// Syslog, mDNS, SNTP and OTA — asks these questions and never touches
// esp_wifi (or, from the Ethernet backend, esp_eth) directly.
//
// Before this existed the answers were WiFi-shaped: a hand-declared `wifi_is_connected()`
// repeated as an `extern` in five translation units, and `esp_netif_get_handle_from_ifkey(
// "WIFI_STA_DEF")` hardcoded in three more (the watchdog's gateway probe, /status.ip and the
// Home Assistant config URL). Each was correct while WiFi was the only transport and silently
// wrong the moment it was not.
//
// Link-state snapshots use atomic loads with the default sequentially consistent ordering.
// They are available before net_init(). Transport-specific readings use the guards below.
namespace tk {

// One-time bring-up of the shared substrate every transport needs: esp_netif and the default
// event loop. Idempotent — the second call is a no-op — because provisioning_run() may have
// created both already on the setup-AP path. Call before any net_start_*().
void net_init();

// Is a W5500 Ethernet controller actually wired to this board? Probes the SPI bus ONCE and
// caches the answer; safe to call very early, and deliberately CHEAP — it reads one identity
// register and does not wait for a link or a lease.
//
// Call it before deciding whether a device with no stored WiFi credentials should fall into the
// setup portal: a wired board does not need credentials, and stranding it in a captive AP it
// has no reason to run would be a regression created by adding a transport.
//
// Always false on a build without the Ethernet backend, and on the T-Dongle-S3 (whose ST7735
// panel clock is the same GPIO the probe would drive as SPI SCLK).
bool net_eth_probe();

// Bring up Ethernet, allow up to 4 s for PHY link, then wait up to three
// CONFIG_TESLA_ETH_WAIT_S intervals for DHCP while the link remains present.
// Returns true only with a lease in hand — a controller with no cable, a dead switch port or an
// absent DHCP server all return false so the caller can give WiFi a turn. The driver keeps
// running after a link/lease deadline, so a cable plugged in later still comes up. Construction
// failures release the driver instead; use net_eth_started() to distinguish those outcomes.
bool net_start_eth();

// A successfully activated Ethernet driver remains available for late link/DHCP recovery.
// False after construction fallback and on builds without Ethernet; not a current lease check.
bool net_eth_started();

// Bring up the WiFi station and wait for a DHCP lease.
//
// rollback_pending: a /set_wifi change is on trial this boot, so a failure is not simply
// "fall back to the setup portal" — it may mean restoring the previous credentials. That
// changes how long we wait and why (logic/wifi_rollback.hpp owns the policy), hence a
// parameter rather than a second function.
//
// Returns Connected once a WiFi IP arrived, DeferredToEthernet if Ethernet took the link during
// the probe (trial inconclusive; keep any rollback backup), or Failed when the boot window (or
// reason-aware rollback deadline) elapsed without a lease.
WifiStartResult net_start_wifi(const std::string& ssid, const std::string& password, bool rollback_pending);

// Disarm the running WiFi station's automatic reconnect callbacks before switching the already-
// initialized WiFi driver to the terminal AP-only setup portal (unpersisted rollback fallback).
void net_wifi_disarm_station();

// Start a station association attempt with the stored credentials, after net_start_wifi() spent
// its boot window. The setup portal's background retry (logic/setup_portal.hpp) drives these. Once
// the boot retry budget is spent on a device that was never online, the station's own event
// handler no longer reconnects, so each call is one attempt; a window that timed out with budget
// left still has the handler's own reconnects running, and a call then only adds one. A lease
// that arrives is handled like any other, and the runtime reconnect is endless from then on.
void net_wifi_retry_station();

// True once net_start_wifi() started the station. False when it rejected the stored credentials
// (or had none) before the WiFi driver was initialized.
bool net_wifi_station_started();

// True once the WiFi station has obtained a DHCP lease on this boot (even if Ethernet took over
// during the boot trial and WiFi associated only later).
bool net_wifi_ever_up();
// True after either transport's first lease, including one lost during startup.
bool net_ever_up();
uint32_t net_ethernet_last_loss_s();
DiscoClass net_wifi_disconnect_class();

// Enter normal post-boot runtime retry mode: once boot networking completes (no setup portal is
// running), an Ethernet unplug before WiFi ever got an IP must retry WiFi indefinitely rather
// than exhausting the boot retry budget and stranding the device offline.
void net_wifi_enable_runtime_retry();

// True while SOME transport holds an IP. The successor to wifi_is_connected(): same meaning,
// no assumption about which radio (or none) is behind it.
bool net_is_up();

// True when a leased transport currently holds a live non-zero IPv4 address on an up netif.
// Closes the ESP-IDF DHCP lost-IP delay window (default 120 s > 90 s OTA health-gate floor)
// where s_kind still reports up after esp_netif already zeroed the interface IPv4 address.
bool net_has_live_ip();

// Which transport holds the lease — NetLink::None while nothing does.
NetLink net_kind();

// The netif carrying the default route, or nullptr when the link is down. Use this instead
// of esp_netif_get_handle_from_ifkey(): the ifkey differs per transport ("WIFI_STA_DEF" vs
// "ETH_DEF"), and a hardcoded one turns into a null deref the day the other is in use.
esp_netif_t* net_active_netif();

// Cumulative RE-establishments of the link since boot; the first lease of a boot is NOT
// counted, so a healthy device reports 0 rather than a permanent 1 that would hide a real
// flap. Published as /status.sys.wifi_reconnects and as an MQTT diagnostic.
unsigned net_reconnect_count();

// The WiFi station's live RSSI in dBm. Returns false — leaving *rssi_dbm and ssid untouched —
// when no WiFi lease is held or the station record cannot be read. A retained WiFi lease
// can still supply these readings while Ethernet carries the default route.
// ssid must have room for 33 bytes (32 + NUL, per 802.11); pass nullptr if not wanted.
//
// The guard matters: esp_wifi_sta_get_ap_info() has transiently-null fields while the station
// is associating, and a concurrent read there faults (LoadProhibited, EXCVADDR=0x1). Callers
// must not re-derive that gate themselves.
bool net_wifi_signal(int* rssi_dbm, char* ssid);

// The Ethernet PHY's negotiated speed (10 / 100 Mbit) and duplex. Returns true if at least
// one requested PHY property was read (leaving unreadable or unrequested outputs untouched).
// Surfaced as /status.eth; either pointer may be null.
bool net_eth_phy(int* speed_mbps, std::optional<bool>* full_duplex);

// The WiFi AP's advertised 802.11 generation ("Wi-Fi 6", "802.11g", …), or nullptr when no
// WiFi lease is held or the station record cannot be read. Surfaced as /status.wifi.std.
const char* net_wifi_standard();

// Start the connectivity watchdog task (logic/net_link.hpp's watch_step drives it). Call once
// the link is up; it probes the default gateway every ~30 s and, only on a PROVEN ghost link,
// forces the active transport to re-establish. It deliberately never reboots — a reboot during
// an outage would hit the boot-window timeout and drop into the setup portal, which retries good
// credentials only with backoff. Returns false if the task could not be created (an essential
// failure).
bool net_watchdog_start();

}  // namespace tk
