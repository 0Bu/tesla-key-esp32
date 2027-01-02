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

inline char mqtt_ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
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
inline bool mqtt_ipv4_tail(const char* p, const char* end) {
    for (unsigned part = 0; part < 4; ++part) {
        const char* start = p;
        unsigned octet = 0;
        while (p != end && *p >= '0' && *p <= '9') {
            octet = octet * 10 + (*p++ - '0');
            if (octet > 255) return false;
        }
        if (p == start || (p - start > 1 && *start == '0')) return false;
        if (p == end) return part == 3;
        if (*p++ != '.') return false;
    }
    return false;
}

// Keep the syntax check available in IPv4-only firmware and in the offline repair image.
inline bool mqtt_ipv6_literal(std::string_view host) {
    const auto zone = host.find('%');
    if (zone != host.npos) {
        const auto id = host.substr(zone + 1);
        if (id.empty() || !mqtt_authority_chars(id, "-._~%")) return false;
        host = host.substr(0, zone);
    }
    const char* p = host.data();
    const char* end = p + host.size();
    bool compressed = host.size() >= 2 && p[0] == ':' && p[1] == ':';
    if (compressed) p += 2;
    unsigned groups = 0;
    while (p != end) {
        const char* start = p;
        while (p != end && mqtt_ascii_hex(*p)) ++p;
        if (p != end && *p == '.') {
            if (!mqtt_ipv4_tail(start, end)) return false;
            groups += 2;
            break;
        }
        if (p == start || p - start > 4) return false;
        ++groups;
        if (p == end) break;
        if (*p++ != ':' || p == end) return false;  // trailing single colon
        if (*p == ':') {
            if (compressed) return false;
            compressed = true;
            ++p;
        }
    }
    return compressed ? groups < 8 : groups == 8;
}

// Is this a broker value we are willing to store? Empty is fine (it DISABLES MQTT); otherwise it
// must be host:port (or mqtt[s]://host[:port]). An optional "mqtt://" or "mqtts://" scheme
// prefix (case-insensitive) is tolerated, as are bracketed IPv6 literals. Embedded userinfo
// ("user:pass@") is rejected on new saves (use separate username/password fields instead).
inline constexpr uint16_t kMqttDefaultPlainPort = 1883u;
inline constexpr uint16_t kMqttDefaultTlsPort   = 8883u;
inline constexpr int      kMqttTlsTaskStackBytes = 8192;
inline constexpr size_t   kMqttUsernameMaxBytes = 64u;
inline constexpr size_t   kMqttPasswordMaxBytes = 128u;

inline bool mqtt_credential_text_valid(std::string_view value, size_t max_bytes) noexcept {
    if (value.size() > max_bytes) return false;
    for (unsigned char c : value) {
        if (c < 0x20u || c == 0x7fu) return false;
    }
    return true;
}

inline bool mqtt_uri_has_userinfo(std::string_view uri) noexcept {
    const size_t s = uri.find_first_not_of(" \t\r\n");
    if (s == std::string_view::npos) return false;
    const size_t e = uri.find_last_not_of(" \t\r\n");
    std::string_view authority = uri.substr(s, e - s + 1);
    const size_t scheme = authority.find("://");
    if (scheme != std::string_view::npos) authority.remove_prefix(scheme + 3);
    const size_t end = authority.find_first_of("/?#");
    if (end != std::string_view::npos) authority = authority.substr(0, end);
    return authority.find('@') != std::string_view::npos;
}

// esp-mqtt defaults to 6144 B (MQTT_TASK_STACK), which is tight for TLS 1.2 + multi-CA chain
// verification; raise only TLS sessions to 8192 B (matching ota_net) while keeping plaintext at 0
// (= SDK default) so non-TLS bridges pay no extra RAM.
inline constexpr int mqtt_client_task_stack_bytes(bool tls) noexcept {
    return tls ? kMqttTlsTaskStackBytes : 0;
}

inline size_t mqtt_port_colon(std::string_view hp) noexcept {
    if (hp.empty()) return hp.npos;
    const size_t colon = hp.rfind(':');
    if (colon == hp.npos) return hp.npos;
    if (hp.front() == '[') {
        const size_t close = hp.find(']');
        return (close != hp.npos && colon == close + 1) ? colon : hp.npos;
    }
    return colon;
}

inline bool mqtt_broker_is_plausible(const std::string& broker) {
    if (broker.empty()) return true;                  // empty = disable
    if (broker.size() > kServiceTargetInputMaxBytes) return false;

    std::string_view authority = broker;
    const size_t scheme = authority.find("://");
    const bool has_scheme = (scheme != std::string_view::npos);
    if (has_scheme) {
        if (scheme != 4 && scheme != 5) return false;
        for (size_t i = 0; i < scheme; ++i) {
            if (mqtt_ascii_lower(authority[i]) != "mqtts"[i]) return false;
        }
        authority.remove_prefix(scheme + 3);
    }
    if (authority.find('@') != authority.npos) return false;
    if (authority.empty()) return false;
    const size_t colon = mqtt_port_colon(authority);
    if (colon == 0 || (colon == authority.npos && !has_scheme)) return false;
    const auto host = (colon == authority.npos) ? authority : authority.substr(0, colon);
    if (host.front() == '[') {
        if (host.size() < 3 || host.back() != ']' ||
            !mqtt_ipv6_literal(host.substr(1, host.size() - 2))) return false;
    } else if (!mqtt_authority_chars(host, ".-")) return false;
    if (colon == authority.npos) return true;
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
// "host:port" form, so most entries arrive without a scheme. When credentials are present or the
// broker uses the standard MQTTS port 8883 we default to TLS rather than plaintext, because an MQTT
// CONNECT carries username and password in the clear on plain mqtt and port 8883 is the IANA
// MQTT-over-TLS port. A bare, credential-free local broker on any other port stays on plaintext.
// An explicit scheme is always honoured, in either direction, and defaults an omitted port to
// 8883 (mqtts) or 1883 (mqtt).
inline std::string mqtt_effective_uri(const std::string& broker, bool have_credentials) {
    std::string b = mqtt_trim(broker);
    if (b.empty()) return {};
    const size_t scheme = b.find("://");
    const size_t auth_pos = (scheme != std::string::npos) ? scheme + 3 : 0;
    const size_t at = b.rfind('@');
    const size_t hp_pos = (at != std::string::npos && at >= auth_pos) ? at + 1 : auth_pos;
    const std::string_view hp(b.data() + hp_pos, b.size() - hp_pos);
    const size_t colon = mqtt_port_colon(hp);
    if (scheme != std::string::npos) {
        for (size_t i = 0; i < scheme; ++i) b[i] = mqtt_ascii_lower(b[i]);
        if ((scheme == 4 || scheme == 5) && b.compare(0, scheme, "mqtts", scheme) == 0 &&
            !hp.empty() && colon == hp.npos) {
            b += (scheme == 5) ? ":8883" : ":1883";
        }
        return b;
    }
    bool tls = have_credentials || at != std::string::npos;
    if (!tls && colon != hp.npos && colon > 0 &&
        (hp.front() == '[' || hp.find(':') == colon)) {
        auto ps = hp.substr(colon + 1);
        if (ps.size() <= 5) {
            if (ps.size() == 5 && ps.front() == '0') ps.remove_prefix(1);
            tls = (ps == "8883");
        }
    }
    return (tls ? "mqtts://" : "mqtt://") + b;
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
    constexpr std::string_view tls = "mqtts://";
    if (uri.size() < tls.size()) return false;
    for (size_t i = 0; i < tls.size(); ++i) {
        if (mqtt_ascii_lower(uri[i]) != tls[i]) return false;
    }
    return true;
}

enum class MqttConfigError : uint8_t {
    None,
    InvalidBroker,
    EmbeddedCredentialsNotAllowed,
    CredentialsWithoutBroker,
    PasswordWithoutUsername,
    UsernameTooLong,
    PasswordTooLong,
    InvalidCredentialChars,
    AuthRequiresTls,
};

// Validates a new MQTT configuration submission (HTTP /set_mqtt and offline config-repair).
// `trimmed_broker` must already be trimmed with mqtt_trim(). Credentials are NOT trimmed so
// passphrases containing spaces work verbatim; ASCII control chars and DEL are rejected.
inline MqttConfigError mqtt_validate_config(const std::string& trimmed_broker,
                                            std::string_view username,
                                            std::string_view password) {
    const bool has_user = !username.empty();
    const bool has_pass = !password.empty();
    const bool has_auth = has_user || has_pass;
    if (trimmed_broker.empty()) {
        return has_auth ? MqttConfigError::CredentialsWithoutBroker : MqttConfigError::None;
    }
    if (mqtt_uri_has_userinfo(trimmed_broker)) {
        return MqttConfigError::EmbeddedCredentialsNotAllowed;
    }
    if (!mqtt_broker_is_plausible(trimmed_broker)) {
        return MqttConfigError::InvalidBroker;
    }
    if (!has_user && has_pass) {
        return MqttConfigError::PasswordWithoutUsername;
    }
    if (username.size() > kMqttUsernameMaxBytes) {
        return MqttConfigError::UsernameTooLong;
    }
    if (password.size() > kMqttPasswordMaxBytes) {
        return MqttConfigError::PasswordTooLong;
    }
    if (!mqtt_credential_text_valid(username, kMqttUsernameMaxBytes) ||
        !mqtt_credential_text_valid(password, kMqttPasswordMaxBytes)) {
        return MqttConfigError::InvalidCredentialChars;
    }
    if (has_auth && !mqtt_uri_is_tls(mqtt_effective_uri(trimmed_broker, true))) {
        return MqttConfigError::AuthRequiresTls;
    }
    return MqttConfigError::None;
}

// Runtime/boot policy for already-persisted (or Kconfig-seeded) MQTT settings. Preserves legacy
// stored mqtts:// (or schemeless) URIs containing user:pass@ across OTA upgrades, while still
// failing closed on plaintext mqtt:// with any credentials or password-without-username.
inline MqttConfigError mqtt_validate_runtime_config(const std::string& trimmed_broker,
                                                    std::string_view username,
                                                    std::string_view password) {
    if (trimmed_broker.empty()) return MqttConfigError::None;
    const bool has_user = !username.empty();
    const bool has_pass = !password.empty();
    if (!has_user && has_pass) return MqttConfigError::PasswordWithoutUsername;
    if (username.size() > kMqttUsernameMaxBytes) return MqttConfigError::UsernameTooLong;
    if (password.size() > kMqttPasswordMaxBytes) return MqttConfigError::PasswordTooLong;
    if (!mqtt_credential_text_valid(username, kMqttUsernameMaxBytes) ||
        !mqtt_credential_text_valid(password, kMqttPasswordMaxBytes)) {
        return MqttConfigError::InvalidCredentialChars;
    }
    const bool has_auth = has_user || has_pass || mqtt_uri_has_userinfo(trimmed_broker);
    if (has_auth && !mqtt_uri_is_tls(mqtt_effective_uri(trimmed_broker, has_auth))) {
        return MqttConfigError::AuthRequiresTls;
    }
    return MqttConfigError::None;
}

inline const char* mqtt_config_error_reason(MqttConfigError error) noexcept {
    switch (error) {
        case MqttConfigError::None:                          return "";
        case MqttConfigError::InvalidBroker:                 return "invalid broker (use host:port)";
        case MqttConfigError::EmbeddedCredentialsNotAllowed: return "embedded credentials in broker URI are not allowed; use username and password fields";
        case MqttConfigError::CredentialsWithoutBroker:      return "MQTT username/password require a broker";
        case MqttConfigError::PasswordWithoutUsername:       return "MQTT password requires a username";
        case MqttConfigError::UsernameTooLong:               return "MQTT username too long (max 64 bytes)";
        case MqttConfigError::PasswordTooLong:               return "MQTT password too long (max 128 bytes)";
        case MqttConfigError::InvalidCredentialChars:        return "MQTT credentials contain unsupported control characters";
        case MqttConfigError::AuthRequiresTls:               return "MQTT authentication requires TLS (mqtts://)";
    }
    return "invalid MQTT configuration";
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

enum class MqttOtaPauseResult : uint8_t {
    NotNeeded,      // bridge is unconfigured or plaintext — no TLS buffers to release
    Paused,         // active MQTTS TLS bridge was paused (or reclaimed) for this OTA operation
    Busy,           // bridge could not be paused in time (booting, probe-paused, outbox/stop busy)
};

// Only an active MQTTS TLS bridge holds the fixed mbedTLS record buffers + 8 KiB task stack
// that compete with OTA HTTPS TLS for contiguous INTERNAL heap.
inline constexpr bool mqtt_ota_pause_needed(bool configured, bool tls) noexcept {
    return configured && tls;
}

// Bounded pause wait/reclaim timings for OTA admission: wait up to 1000 ms for an in-flight
// publish/outbox drain, and yield 20 ms after esp_mqtt_client_stop() so the FreeRTOS idle task
// reclaims the deleted 8 KiB mqtt_task stack before sampling INTERNAL largest free block.
inline constexpr unsigned kMqttOtaPauseMaxAttempts = 50;
inline constexpr unsigned kMqttOtaPauseStepMs      = 20;
inline constexpr unsigned kMqttOtaPauseReclaimMs   = 20;

}  // namespace tk
