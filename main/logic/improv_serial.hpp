#pragma once

// Pure C++17 Improv Wi-Fi Serial v1 protocol codec and streaming parser.
// Specification: https://www.improv-wifi.com/serial/
//
// Zero dynamic allocation, bounded fixed-size framing. Used by provisioning_run()
// in terminal first-time setup (when no Wi-Fi credentials are stored in NVS) so
// normal runtime bears zero RAM or task overhead.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace tk {

inline constexpr uint8_t kImprovHeader[6] = {'I', 'M', 'P', 'R', 'O', 'V'};
inline constexpr uint8_t kImprovVersion   = 0x01;
// 6 header + 1 version + 1 type + 1 length + 255 max payload + 1 checksum + 1 LF
inline constexpr size_t  kImprovMaxPacketBytes = 266;

enum class ImprovPacketType : uint8_t {
    CurrentState = 0x01,
    ErrorState   = 0x02,
    RpcCommand   = 0x03,
    RpcResult    = 0x04,
};

enum class ImprovState : uint8_t {
    Stopped               = 0x00,
    AwaitingAuthorization = 0x01,
    Ready                 = 0x02,
    Provisioning          = 0x03,
    Provisioned           = 0x04,
};

enum class ImprovError : uint8_t {
    None            = 0x00,
    InvalidRpc      = 0x01,
    UnknownRpc      = 0x02,
    UnableToConnect = 0x03,
    NotAuthorized   = 0x04,
    BadHostname     = 0x05,
    Unknown         = 0xFF,
};

enum class ImprovRpc : uint8_t {
    SendWifiSettings = 0x01,
    GetCurrentState  = 0x02,
    GetDeviceInfo    = 0x03,
    GetWifiNetworks  = 0x04,
};

enum class ImprovFeedStatus : uint8_t {
    NeedMore = 0,
    ValidCommand,
    ChecksumError,
    InvalidPacket,
    UnknownCommand,
};

struct ImprovCommand {
    ImprovRpc        command  = ImprovRpc::GetCurrentState;
    std::string_view ssid{};
    std::string_view password{};
};

inline uint8_t improv_checksum(const uint8_t* data, size_t len) noexcept {
    uint8_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum = static_cast<uint8_t>(sum + data[i]);
    return sum;
}

inline size_t improv_encode_packet(ImprovPacketType type,
                                   const uint8_t* payload, size_t payload_len,
                                   uint8_t* out, size_t cap) noexcept {
    if (!out || payload_len > 255 || (payload_len > 0 && !payload)) return 0;
    const size_t total = 6 + 3 + payload_len + 1 + 1;  // + checksum + '\n'
    if (cap < total) return 0;
    std::memcpy(out, kImprovHeader, 6);
    out[6] = kImprovVersion;
    out[7] = static_cast<uint8_t>(type);
    out[8] = static_cast<uint8_t>(payload_len);
    if (payload_len > 0) std::memcpy(out + 9, payload, payload_len);
    const size_t csum_idx = 9 + payload_len;
    out[csum_idx]     = improv_checksum(out, csum_idx);
    out[csum_idx + 1] = 0x0A;
    return total;
}

inline size_t improv_encode_state(ImprovState state, uint8_t* out, size_t cap) noexcept {
    const uint8_t value = static_cast<uint8_t>(state);
    return improv_encode_packet(ImprovPacketType::CurrentState, &value, 1, out, cap);
}

inline size_t improv_encode_error(ImprovError err, uint8_t* out, size_t cap) noexcept {
    const uint8_t value = static_cast<uint8_t>(err);
    return improv_encode_packet(ImprovPacketType::ErrorState, &value, 1, out, cap);
}

inline size_t improv_encode_rpc_result(ImprovRpc cmd,
                                       const std::string_view* strings, size_t count,
                                       uint8_t* out, size_t cap) noexcept {
    if (!out || (count > 0 && !strings)) return 0;
    size_t strings_len = 0;
    for (size_t i = 0; i < count; ++i) {
        if (strings[i].size() > 255) return 0;
        strings_len += 1 + strings[i].size();
        if (strings_len + 2 > 255) return 0;
    }
    const size_t payload_len = 2 + strings_len;
    const size_t total       = 6 + 3 + payload_len + 1 + 1;
    if (cap < total) return 0;

    std::memcpy(out, kImprovHeader, 6);
    out[6] = kImprovVersion;
    out[7] = static_cast<uint8_t>(ImprovPacketType::RpcResult);
    out[8] = static_cast<uint8_t>(payload_len);
    out[9] = static_cast<uint8_t>(cmd);
    out[10] = static_cast<uint8_t>(strings_len);
    size_t pos = 11;
    for (size_t i = 0; i < count; ++i) {
        out[pos++] = static_cast<uint8_t>(strings[i].size());
        if (!strings[i].empty()) {
            std::memcpy(out + pos, strings[i].data(), strings[i].size());
            pos += strings[i].size();
        }
    }
    out[pos]     = improv_checksum(out, pos);
    out[pos + 1] = 0x0A;
    return total;
}

// Formats a signed Wi-Fi RSSI (e.g. -67) into a small caller buffer without snprintf/locale.
inline std::string_view improv_format_rssi(int rssi, char* buf, size_t cap) noexcept {
    if (!buf || cap < 6) return {};
    if (rssi < -127) rssi = -127;
    if (rssi > 0) rssi = 0;
    size_t pos = 0;
    int v = rssi;
    if (v < 0) {
        buf[pos++] = '-';
        v = -v;
    }
    char digits[4];
    size_t n = 0;
    do {
        digits[n++] = static_cast<char>('0' + (v % 10));
        v /= 10;
    } while (v > 0 && n < sizeof(digits));
    while (n > 0 && pos < cap) buf[pos++] = digits[--n];
    return std::string_view(buf, pos);
}

// Streaming byte-by-byte parser for host-to-device Improv Serial RPC_COMMAND packets.
// Returned string_views in `ImprovCommand` alias the internal buffer and stay valid until
// the next feed() or reset() call.
class ImprovParser {
public:
    void reset() noexcept {
        wipe_buf();
        pos_        = 0;
        expected_   = 0;
        needs_wipe_ = false;
    }

    ImprovFeedStatus feed(uint8_t byte, ImprovCommand& out) noexcept {
        if (needs_wipe_) {
            wipe_buf();
            needs_wipe_ = false;
        }
        if (pos_ < 6) {
            if (byte == kImprovHeader[pos_]) {
                buf_[pos_++] = byte;
                return ImprovFeedStatus::NeedMore;
            }
            pos_ = (byte == kImprovHeader[0]) ? 1 : 0;
            if (pos_ == 1) buf_[0] = byte;
            return ImprovFeedStatus::NeedMore;
        }

        buf_[pos_++] = byte;
        if (pos_ == 7 || pos_ == 8) {
            const uint8_t want = (pos_ == 7)
                ? kImprovVersion
                : static_cast<uint8_t>(ImprovPacketType::RpcCommand);
            if (byte != want) {
                reset();
                if (byte == kImprovHeader[0]) { buf_[0] = byte; pos_ = 1; }
                return ImprovFeedStatus::InvalidPacket;
            }
            return ImprovFeedStatus::NeedMore;
        }
        if (pos_ == 9) {
            expected_ = 10u + static_cast<size_t>(byte);  // 6 + ver + type + len + payload + csum
            return ImprovFeedStatus::NeedMore;
        }
        if (pos_ < expected_) return ImprovFeedStatus::NeedMore;

        const size_t total        = expected_;
        const uint8_t payload_len = buf_[8];
        const uint8_t actual_csum = buf_[total - 1];
        const uint8_t expect_csum = improv_checksum(buf_, total - 1);
        pos_      = 0;
        expected_ = 0;

        ImprovFeedStatus status = ImprovFeedStatus::InvalidPacket;
        if (actual_csum != expect_csum) {
            status = ImprovFeedStatus::ChecksumError;
        } else if (payload_len >= 2 && static_cast<size_t>(buf_[10]) + 2u == static_cast<size_t>(payload_len)) {
            const uint8_t cmd_id   = buf_[9];
            const uint8_t data_len = buf_[10];
            if (cmd_id == static_cast<uint8_t>(ImprovRpc::GetCurrentState) ||
                cmd_id == static_cast<uint8_t>(ImprovRpc::GetDeviceInfo) ||
                cmd_id == static_cast<uint8_t>(ImprovRpc::GetWifiNetworks)) {
                if (data_len == 0) {
                    out = ImprovCommand{static_cast<ImprovRpc>(cmd_id), {}, {}};
                    status = ImprovFeedStatus::ValidCommand;
                }
            } else if (cmd_id == static_cast<uint8_t>(ImprovRpc::SendWifiSettings)) {
                const size_t end = 11u + static_cast<size_t>(data_len);
                size_t cur = 11u;
                if (cur < end) {
                    const size_t ssid_len = buf_[cur++];
                    if (cur + ssid_len < end) {
                        const std::string_view ssid(reinterpret_cast<const char*>(buf_ + cur), ssid_len);
                        cur += ssid_len;
                        const size_t pass_len = buf_[cur++];
                        if (cur + pass_len == end) {
                            const std::string_view pass(reinterpret_cast<const char*>(buf_ + cur), pass_len);
                            out = ImprovCommand{ImprovRpc::SendWifiSettings, ssid, pass};
                            needs_wipe_ = true;  // keep buf_ alive until next feed() or reset()
                            return ImprovFeedStatus::ValidCommand;
                        }
                    }
                }
            } else {
                status = ImprovFeedStatus::UnknownCommand;
            }
        }
        wipe_buf();
        return status;
    }

private:
    void wipe_buf() noexcept {
        volatile uint8_t* p = buf_;
        for (size_t i = 0; i < sizeof(buf_); ++i) p[i] = 0;
    }

    uint8_t buf_[265]   = {};
    size_t  pos_        = 0;
    size_t  expected_   = 0;
    bool    needs_wipe_ = false;
};

}  // namespace tk
