#pragma once
#include "service_target_limits.hpp"
#include "tls_memory.hpp"
// The ONE place that turns a saved broker string into the URI the client actually dials, plus the
// rules the save-time pre-flight is decided by. Pure, IDF-free, host-tested.
//
// WHY THIS IS ONE TABLE AND NOT TWO. `/set_mqtt` now CONNECTS to the broker before it persists it
// (http_config.cpp) and the bridge connects to it at boot (mqtt_ha.cpp). If those two derived the
// URI separately they would eventually derive it differently — and the failure would be the worst
// shape available for a test-before-persist endpoint: a probe that succeeds against something the
// bridge never dials, i.e. a green check followed by a broker that does not connect. The scheme
// rule in particular is not obvious enough to retype (see mqtt_effective_uri): it silently decides
// whether the password crosses the network in the clear.
//
// The plausibility check moved here from http_config.cpp for the same reason it belongs in
// main/logic/ at all — it is a decision with edge cases (port range, userinfo, an explicit scheme)
// and it was previously only checkable on the device.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace tk {

inline std::string mqtt_ascii_lower(std::string_view in) {
    std::string out(in);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

// Surrounding whitespace, as every entry path trims it: the web UI form, a curl body and the NVS
// value read back at boot must all agree on what "the same broker" means, or an unchanged value
// looks changed and reboots the device.
inline std::string mqtt_trim(const std::string& in) {
    const size_t s = in.find_first_not_of(" \t\r\n");
    if (s == std::string::npos) return {};
    const size_t e = in.find_last_not_of(" \t\r\n");
    return in.substr(s, e - s + 1);
}

inline bool mqtt_ascii_hex(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// The SDK's strict authority grammar permits different punctuation in host, zone and userinfo.
inline bool mqtt_authority_chars(std::string_view value, std::string_view punctuation) {
    for (char c : value) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) continue;
        if (punctuation.find(c) == punctuation.npos) return false;
    }
    return true;
}

// A dotted IPv4 tail occupies the last two groups of an IPv6 literal.
inline bool mqtt_ipv4_tail(std::string_view tail) {
    for (unsigned part = 0; part < 4; ++part) {
        const auto dot = tail.find('.');
        if ((dot == tail.npos) != (part == 3)) return false;
        const auto digits = tail.substr(0, dot);
        if (digits.empty() || digits.size() > 3 || (digits.size() > 1 && digits[0] == '0')) return false;
        unsigned value = 0;
        for (char c : digits) {
            if (c < '0' || c > '9') return false;
            value = value * 10 + (c - '0');
        }
        if (value > 255) return false;
        if (part != 3) tail.remove_prefix(dot + 1);
    }
    return true;
}

// Keep the syntax check available in IPv4-only firmware and in the offline repair image.
inline bool mqtt_ipv6_literal(std::string_view host) {
    const auto zone = host.find('%');
    if (zone != host.npos) {
        const auto id = host.substr(zone + 1);
        if (id.empty() || !mqtt_authority_chars(id, "-._~%")) return false;
        host = host.substr(0, zone);
    }
    bool compressed = host.substr(0, 2) == "::";
    if (compressed) host.remove_prefix(2);
    unsigned groups = 0;
    while (!host.empty()) {
        const auto end = host.find(':');
        const auto group = host.substr(0, end);
        if (end == host.npos && group.find('.') != group.npos) {
            if (!mqtt_ipv4_tail(group)) return false;
            groups += 2;
            break;
        }
        if (group.empty() || group.size() > 4) return false;
        for (char c : group) if (!mqtt_ascii_hex(c)) return false;
        ++groups;
        if (end == host.npos) break;
        host.remove_prefix(end + 1);
        if (host.empty()) return false;  // trailing single colon
        if (host.front() == ':') {
            if (compressed) return false;
            compressed = true;
            host.remove_prefix(1);
        }
    }
    return compressed ? groups < 8 : groups == 8;
}

// Is this a broker value we are willing to store? Empty is fine (it DISABLES MQTT); otherwise it
// must be host:port — a non-empty host, a ':' separator, and a numeric port in 1..65535. An
// optional "mqtt://" or "mqtts://" scheme prefix (case-insensitive) is tolerated, and so is
// "user:pass@host:port" userinfo and bracketed IPv6. Only the authority can contain the port.
inline bool mqtt_broker_is_plausible(const std::string& broker) {
    if (broker.empty()) return true;                  // empty = disable
    if (broker.size() > kServiceTargetInputMaxBytes) return false;
    if (broker.find_first_of(" \t\r\n") != std::string::npos) return false;

    std::string_view authority = broker;
    const size_t scheme = authority.find("://");
    if (scheme != std::string::npos) {
        const std::string s = mqtt_ascii_lower(authority.substr(0, scheme));
        if (s != "mqtt" && s != "mqtts") return false;
        authority.remove_prefix(scheme + 3);
    }
    if (authority.find_first_of("/?#") != std::string_view::npos) return false;
    const auto at = authority.find('@');
    if (at != authority.npos) {
        const auto userinfo = authority.substr(0, at);
        if (!mqtt_authority_chars(userinfo, "-_.!~*'();:&=+$,%")) return false;
        for (auto i = userinfo.find('%'); i != userinfo.npos; i = userinfo.find('%', i + 3)) {
            if (i + 2 >= userinfo.size() || !mqtt_ascii_hex(userinfo[i + 1]) ||
                !mqtt_ascii_hex(userinfo[i + 2])) return false;
            // esp-mqtt decodes before strdup; a decoded NUL would shorten the credentials.
            if (userinfo[i + 1] == '0' && userinfo[i + 2] == '0') return false;
        }
        authority.remove_prefix(at + 1);
    }
    if (authority.find('@') != std::string_view::npos) return false;
    const size_t colon = authority.rfind(':');
    if (colon == std::string_view::npos || colon == 0) return false;
    auto host = authority.substr(0, colon);
    const bool bracketed = host.front() == '[' && host.back() == ']';
    if (bracketed) {
        if (!mqtt_ipv6_literal(host.substr(1, host.size() - 2))) return false;
    } else if (!mqtt_authority_chars(host, ".-")) return false;
    const auto port = authority.substr(colon + 1);
    if (port.empty() || port.size() > 5) return false;
    unsigned p = 0;
    for (char c : port) {
        if (c < '0' || c > '9') return false;
        p = p * 10u + static_cast<unsigned>(c - '0');
    }
    return p >= 1 && p <= 65535;
}

// The URI the client dials, from the stored broker string.
//
// THE SCHEME RULE, which is the part worth having in one place: the web UI keeps the simple
// "host:port" form, so most entries arrive without a scheme. When credentials are present we
// default to TLS rather than plaintext, because an MQTT CONNECT carries username and password in
// the clear on plain mqtt — and a credentialed broker is exactly the one that tends to live off the
// trusted LAN (a cloud, VLAN or VPN broker in the usual Home Assistant setup). Credentials are
// "present" if credentials are configured or the authority embeds userinfo. A bare, credential-free
// local broker stays on plaintext. An explicit scheme is always honoured, in either direction.
inline std::string mqtt_effective_uri(const std::string& broker, bool have_credentials) {
    const std::string b = mqtt_trim(broker);
    if (b.empty()) return {};
    const size_t scheme = b.find("://");
    if (scheme != std::string::npos) {
        return mqtt_ascii_lower(std::string_view(b).substr(0, scheme)) + b.substr(scheme);
    }
    const bool has_creds = have_credentials || b.find('@') != std::string::npos;
    return (has_creds ? "mqtts://" : "mqtt://") + b;
}

// Credential-free authority for status, UI and logs. The stored URI remains untouched for the
// MQTT client; only human-readable surfaces use this projection. `rfind('@')` is intentional:
// userinfo may contain percent escapes or unusual characters, while the final '@' separates it
// from the host. A path is not part of the broker identity shown to the user.
inline std::string mqtt_broker_display(const std::string& uri) {
    std::string authority = mqtt_trim(uri);
    const size_t scheme = authority.find("://");
    if (scheme != std::string::npos) authority.erase(0, scheme + 3);
    const size_t userinfo = authority.rfind('@');
    if (userinfo != std::string::npos) authority.erase(0, userinfo + 1);
    const size_t slash = authority.find('/');
    if (slash != std::string::npos) authority.erase(slash);
    return authority;
}

// Does this URI open a TLS session? Decides both the CA bundle attachment and the pre-flight's
// memory budget below.
inline bool mqtt_uri_is_tls(const std::string& uri) {
    return uri.size() >= 8 && mqtt_ascii_lower(std::string_view(uri).substr(0, 8)) == "mqtts://";
}

// ── save-time pre-flight ────────────────────────────────────────────────────────────────────────
// What the probe may cost, and when it must refuse to run.
//
// The worker creates a temporary MQTT client while the bridge's client object remains
// allocated. It stops the live connection before connecting with the same client ID.
// On TLS, the input and output buffers each require contiguous INTERNAL memory. The
// handshake, certificate chain and parsed CA have additional costs. Check the largest
// available block before allocating the probe so the HTTP request can return 503 and
// leave the saved configuration intact when memory is tight.
inline constexpr size_t kMqttProbeHeapTlsB   = kTlsAttemptPolicyFloorB;
inline constexpr size_t kMqttProbeHeapPlainB = 12u * 1024u;

inline constexpr size_t mqtt_probe_heap_need(bool tls) {
    return tls ? kMqttProbeHeapTlsB : kMqttProbeHeapPlainB;
}

// May the probe run right now? `largest_free_b` is heap_caps_get_largest_free_block over
// MALLOC_CAP_8BIT|MALLOC_CAP_INTERNAL — INTERNAL for the same reason the heap watchdog uses it: a
// plain 8BIT query reports any PSRAM too, and mbedTLS's buffers are not satisfied from there.
inline constexpr bool mqtt_probe_affordable(size_t largest_free_b, bool tls) {
    return largest_free_b >= mqtt_probe_heap_need(tls);
}

// How the probe ended. Mapped to an HTTP status by mqtt_probe_http_status() so the browser and a
// curl caller cannot disagree about which failures are the user's input and which are the device's.
constexpr bool mqtt_tls_error_present(int stack_error, unsigned verify_flags) noexcept {
    return stack_error != 0 || verify_flags != 0;
}

enum class MqttProbeResult {
    Ok,             // CONNECT accepted (and authenticated, where credentials were sent)
    Unreachable,    // DNS or TCP never got there
    TlsFailed,      // TLS handshake or certificate verification failed; never retry plaintext
    Refused,        // the broker answered and rejected us — bad credentials, or not authorised
    Timeout,        // it neither accepted nor refused within the window
    NoHeap,         // the probe could not be afforded (see above) — nothing was attempted
    Busy,           // another probe is cleaning up, or the live client cannot be paused
    Internal,       // client/semaphore creation failed
};

// 400 for "your broker value is wrong", 502 for "the broker is not answering", 503 for "ask again
// later". Notably NOT 200-with-an-error: a save endpoint that reports failure inside a 200 body is
// how a UI ends up showing a success toast for a broker that was never reachable.
inline constexpr int mqtt_probe_http_status(MqttProbeResult r) {
    return r == MqttProbeResult::Ok          ? 200
         : r == MqttProbeResult::Refused     ? 400
         : (r == MqttProbeResult::NoHeap || r == MqttProbeResult::Busy) ? 503
         : r == MqttProbeResult::Internal    ? 500
                                             : 502;   // Unreachable, Timeout
}

inline const char* mqtt_probe_reason(MqttProbeResult r) {
    switch (r) {
        case MqttProbeResult::Ok:          return "broker reachable";
        case MqttProbeResult::Unreachable: return "broker unreachable (DNS or TCP failed) — not saved";
        case MqttProbeResult::TlsFailed:   return "broker TLS handshake or certificate verification failed — not saved";
        case MqttProbeResult::Refused:     return "broker refused the connection (credentials or "
                                                  "authorisation) — not saved";
        case MqttProbeResult::Timeout:     return "broker did not answer in time — not saved";
        case MqttProbeResult::NoHeap:      return "device busy — not enough contiguous memory to "
                                                  "verify the broker; retry";
        case MqttProbeResult::Busy:         return "MQTT connection is busy; retry";
        case MqttProbeResult::Internal:    return "could not start the broker check — not saved";
    }
    return "not saved";
}

}  // namespace tk
