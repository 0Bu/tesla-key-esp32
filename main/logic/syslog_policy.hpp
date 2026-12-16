#pragma once
#include "service_target_limits.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

// Pure, hardware-free logic shared by the firmware and the host-side mock build
// (test/, built without ESP-IDF). Anything in this directory must stay free of IDF,
// FreeRTOS, NimBLE, NVS, cJSON and esp_http_server includes so it compiles with a
// plain host toolchain. See test/README.md and the project AGENTS.md.
namespace tk {

// ASCII controls and additional ECMAScript whitespace that new targets reject. Keep the legacy read
// grammar below so updating the firmware does not change existing forwarding.
inline bool syslog_host_has_invalid_characters(std::string_view host) {
    for (unsigned char c : host) {
        if (c < 0x20 || c == 0x7f) return true;
    }
    static constexpr char spaces[] =
        "\u00a0\u1680\u2000\u2001\u2002\u2003\u2004\u2005\u2006\u2007\u2008\u2009\u200a"
        "\u2028\u2029\u202f\u205f\u3000\ufeff";
    for (const char* space = spaces; *space; ) {
        const size_t width = static_cast<unsigned char>(*space) < 0xe0 ? 2 : 3;
        if (host.find(std::string_view(space, width)) != host.npos) return true;
        space += width;
    }
    return false;
}

// Parse a bare host (default UDP port 514) or host:port. Newly submitted and stored
// targets share this grammar. Stored values can exceed the current input length limit.
inline bool syslog_target_parts(std::string_view raw, std::string_view& host, int& port) {
    const size_t colon = raw.find(':');
    const auto name = raw.substr(0, colon);
    if (name.empty() || name.find_first_of("/ \t\r\n") != name.npos) return false;
    int number = 514;
    if (colon != raw.npos) {
        const auto digits = raw.substr(colon + 1);
        if (digits.empty() || digits.size() > 5) return false;
        number = 0;
        for (char c : digits) {
            if (c < '0' || c > '9') return false;
            number = number * 10 + c - '0';
        }
        if (number == 0 || number > 65535) return false;
    }
    host = name;
    port = number;
    return true;
}

inline bool syslog_target_parse(const std::string& raw, std::string& host, int& port) {
    std::string_view name;
    int number;
    if (!syslog_target_parts(raw, name, number)) return false;
    host.assign(name);
    port = number;
    return true;
}

// Empty disables forwarding. Validate the rest without allocating a temporary hostname.
inline bool syslog_target_is_plausible(const std::string& raw) {
    if (raw.empty()) return true;
    std::string_view name;
    int port;
    return raw.size() <= kServiceTargetInputMaxBytes && syslog_target_parts(raw, name, port) &&
           !syslog_host_has_invalid_characters(name);
}

inline constexpr int      kSyslogTcpProbeTimeoutMs = 800;
inline constexpr uint32_t kSyslogTcpProbeHoldMs    = 60000;

inline bool syslog_tcp_probe_port_valid(int port) { return port >= 1 && port <= 65535; }

inline bool syslog_tcp_probe_connected(int connect_rc, int connect_err, int select_rc,
                                       int so_error) {
    if (connect_rc == 0) return true;
    if (connect_err != EINPROGRESS) return false;
    return select_rc > 0 && so_error == 0;
}

inline bool syslog_tcp_probe_hold_active(bool last_tcp_reachable, uint32_t last_ip, int last_port,
                                         uint32_t ip, int port, uint32_t elapsed_ms) {
    return last_tcp_reachable && last_ip == ip && last_port == port &&
           elapsed_ms < kSyslogTcpProbeHoldMs;
}

// True when `err` (an errno from sendto()/socket()) indicts the destination or the
// route, so re-resolving DNS and re-probing the collector is worth doing now rather
// than at the next resolve-cadence tick.
//
// A send failure says one of two very different things:
//   HARD      — the destination or the route is the problem (network unreachable,
//               host down, our address gone). Re-resolving could plausibly help.
//   TRANSIENT — the stack momentarily couldn't take the datagram (out of memory/
//               pbufs, would block, interrupted). The destination is fine; a fresh
//               getaddrinfo() wouldn't change anything.
//
// Defaulting the unknown case to TRANSIENT is deliberate and cheap: clearing the
// throttle only *accelerates* the next resolve (the ordinary cadence still runs
// regardless), so mis-classifying a hard error costs at most one cadence of delay,
// while mis-classifying a transient one as hard would re-run getaddrinfo()+TCP probe on
// every failing send — a storm that runs hardest exactly when the link is worst
// (e.g. a chatty failure mode logging several lines a second). The asymmetry is the
// whole point.
inline bool syslog_error_is_hard(int err) {
    switch (err) {
        case ENETUNREACH:     // no route to that network
        case EHOSTUNREACH:    // no route to that host
        case ENETDOWN:        // our interface went down
        case EHOSTDOWN:       // the peer is down
        case EADDRNOTAVAIL:   // our source address is gone (lease lost)
            return true;
        default:
            // ENOMEM / ENOBUFS (no pbufs), EAGAIN / EWOULDBLOCK, EINTR, and anything
            // unrecognised: the collector is not implicated. Hold the destination,
            // keep the throttle, let the cadence re-check.
            return false;
    }
}

// What a send failure should do to the forwarding state machine (syslog.cpp handle_send_failure).
// The subtlety this pins down: on a hard error the immediate re-resolve+re-probe (clearing the
// throttle so getaddrinfo()+TCP probe run NOW) must happen at most ONCE per outage — only on the first
// failure, before `send_failing` latches. Firing it on every hard failure re-runs getaddrinfo()+TCP probe
// per queued line — the very probe storm syslog_error_is_hard's asymmetry exists to prevent, run
// hardest exactly when the link is worst. Subsequent hard failures still pause forwarding, but let
// the ordinary resolve cadence (check_interval) govern re-checks.
struct SendFailureActions {
    bool stop_forwarding;   // set resolved = false — the route/destination is implicated
    bool reprobe_once;      // clear have_checked + logged_state — ONE immediate re-resolve+re-probe
};

inline constexpr SendFailureActions syslog_send_failure_actions(bool hard, bool already_failing) {
    return { /*stop_forwarding*/ hard, /*reprobe_once*/ hard && !already_failing };
}

// RFC 5424 PRI for one captured log line: facility * 8 + severity, facility 1 (user).
//
// Every line used to ship as a hardcoded <14> (user.info). That made the collector's own
// severity field a constant: 211366 lines over a week in VictoriaLogs, all "info", including
// 61417 ESP_LOGE and 81708 ESP_LOGW ones — so `severity:error` matched nothing and the only
// way to find a fault was a substring match on `_msg:"E ("`. The level is already in hand:
// diag_log.cpp's capture hook sees the FORMATTED line, and esp_log renders the level as the
// first character ("E (12345) tag: message").
//
// Robustness rules, both load-bearing:
//   * Skip a leading ANSI colour escape. With CONFIG_LOG_COLORS=y (the IDF default) the line
//     starts "\033[0;31mE (…"; keying on line[0] would then classify every line as unknown
//     and silently reproduce the constant-severity bug this function exists to fix.
//   * Anything that is not a recognised "<L> (" prefix stays INFO. Plenty of forwarded lines
//     come from the tesla-ble library and NimBLE, which print without an esp_log prefix at
//     all ("Loaded private key from storage"). Guessing a severity for those would be worse
//     than the honest default — a wrong "error" is a false alarm someone has to chase.
inline constexpr int kSyslogFacilityUser = 1;

inline int syslog_severity_for_line(const char* text, size_t len) {
    constexpr int kInfo = 6;
    if (text == nullptr) return kInfo;

    size_t i = 0;
    // ESC '[' … 'm' — one CSI SGR sequence, bounded so a malformed line can't run off the end.
    if (len >= 2 && text[0] == '\033' && text[1] == '[') {
        i = 2;
        while (i < len && text[i] != 'm') i++;
        if (i < len) i++;   // step past the 'm'; if none was found we fall through to no match
    }

    // The level letter is only meaningful as the esp_log prefix "<L> (" — requiring the
    // space and paren keeps an ordinary sentence starting with "エ"/"Warning:"/"I " from
    // being read as a level.
    if (i + 2 >= len || text[i + 1] != ' ' || text[i + 2] != '(') return kInfo;

    switch (text[i]) {
        case 'E': return 3;   // err
        case 'W': return 4;   // warning
        case 'I': return kInfo;
        case 'D':
        case 'V': return 7;   // debug
        default:  return kInfo;
    }
}

inline int syslog_pri_for_line(const char* text, size_t len) {
    return kSyslogFacilityUser * 8 + syslog_severity_for_line(text, len);
}
// Only the firmware replay caller supplies a typed record. Arbitrary message text
// keeps the normal esp_log-prefix classifier, including an unprefixed "CRASH" line.
enum class SyslogRecord { Ordinary, Boot, Crash };

inline int syslog_pri_for_record(SyslogRecord record, const char* text, size_t len) {
    if (record == SyslogRecord::Boot) return kSyslogFacilityUser * 8 + 6;
    if (record == SyslogRecord::Crash) return kSyslogFacilityUser * 8 + 3;
    return syslog_pri_for_line(text, len);
}

}  // namespace tk
