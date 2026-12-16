#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

class NvsStorageAdapter;

// UDP Syslog forwarder (RFC 5424, best-effort). Every line the in-RAM diag log
// captures (diag_log.cpp's esp_log hook) is queued here and forwarded to a
// configured collector — a network home for /diag once the ring wraps or the
// device reboots. See docs/ARCHITECTURE.md.

struct SyslogStatus {
    bool        configured;  // "syslog_uri" (NVS/Kconfig) is set
    bool        resolved;    // DNS resolved -> a destination is known, lines are being forwarded
    bool        reachable;   // ADVISORY: last ARP/ICMP/TCP-port probe answered. Never gates delivery —
                              // syslog is best-effort UDP, and a healthy collector routinely
                              // firewalls ICMP — this is a /status hint only.
    std::string host;
    int         port;
    std::string error;
    uint32_t dropped_lines{0};  // queue-full losses since boot, modulo 2^32
};

// Fixed bounded queue payload shared with diag_log.cpp so captured lines fit in a single
// 256-byte stack frame without duplicating the message buffer across call boundaries.
struct SyslogMsg {
    char     text[256];
    uint16_t len;
};

// Start the forwarder task. Reads NVS "syslog_uri" (web UI: Syslog row,
// POST /set_syslog), falling back to CONFIG_TESLA_SYSLOG_SERVER. "" disables
// forwarding (the task idles, draining and dropping whatever is queued). Config is
// resolved once here, at boot — like the MQTT bridge, /set_syslog reboots to apply
// a change, so there is nothing to re-read at runtime. Call once, early (before
// WiFi), from app_main; safe to call before the network stack is up.
//
// Syslog is an OPTIONAL subsystem (issue #204): returns true when forwarding is either
// disabled-by-config (nothing to start) or fully up, and false only when a configured
// forwarder could not allocate its resources/task. On false it unwinds any partial
// allocation and leaves forwarding disabled (syslog_send() a no-op, syslog_status()
// reports not-forwarding) so it degrades visibly instead of half-running. A false return
// must NOT stop boot — the primary BLE/HTTP proxy runs on regardless.
bool syslog_start(NvsStorageAdapter& config_store);

// Queue one already-formatted line for forwarding. Non-blocking (counts queue-full losses;
// a no-op before syslog_start() has run) so a stuck collector can never
// stall the caller. Called from diag_log.cpp's esp_log capture hook.
void syslog_send_msg(const SyslogMsg& msg) noexcept;
void syslog_send(const char* msg, size_t len);

// Snapshot for GET /status (the web UI's Syslog row).
SyslogStatus syslog_status();
