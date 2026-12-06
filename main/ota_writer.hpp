#pragma once
#include "ota_coordinator.hpp"
#include "logic/ota_contract.hpp"
#include "ota_hash.hpp"
#include <esp_ota_ops.h>
#include <esp_app_desc.h>
#include <esp_image_format.h>
#include <array>

namespace tk::ota {
struct ImagePolicy {
    char expected[32]{}, current[32]{};
    unsigned target_pr{0};
    tk::OtaChannel channel{tk::OtaChannel::Release};
    bool direct_upload{false};
    bool has_expected_elf_sha256{false};
    Digest expected_sha256{};
    Digest expected_elf_sha256{};
    uint32_t expected_bytes{0};
};
// Actual raw-OTA adapter. Only the application coordinator receives its Effects table.
// The caller supplies the existing owner-checked Ota-lease callback, never the network worker.
class RawWriter {
public:
    RawWriter(ImagePolicy policy,void* owner,bool(*release)(void*) noexcept) noexcept
        : policy_(policy),owner_(owner),release_(release) {}
    RawWriter(const RawWriter&) = delete;
    RawWriter& operator=(const RawWriter&) = delete;
    RawWriter(RawWriter&&) = delete;
    RawWriter& operator=(RawWriter&&) = delete;
    Effects effects() noexcept;
    bool configure(ImagePolicy policy) noexcept {
        if (handle_ || partition_ || uncertain_ || validated_ || hash_live_) return false;
        policy_ = policy;
        installed_elf_sha256_.fill(0);
        has_installed_elf_sha256_ = false;
        return true;
    }
    const Digest* installed_elf_sha256() const noexcept {
        return has_installed_elf_sha256_ ? &installed_elf_sha256_ : nullptr;
    }
private:
    static RawWriter& self(void* p) noexcept { return *static_cast<RawWriter*>(p); }
    static Effect prefix(void*,const std::uint8_t*,std::size_t) noexcept;
    static Effect begin(void*) noexcept;
    static Effect write(void*,const std::uint8_t*,std::size_t) noexcept;
    static Effect end(void*) noexcept;
    static Effect select(void*) noexcept;
    static bool abort(void*) noexcept;
    static bool quiescent(void*) noexcept;
    static bool release(void*) noexcept;
    ImagePolicy policy_;
    const esp_partition_t* partition_{nullptr};
    esp_ota_handle_t handle_{0};
    void* owner_;
    bool(*release_)(void*) noexcept;
    bool uncertain_{false}, validated_{false};
    psa_hash_operation_t hash_ = PSA_HASH_OPERATION_INIT;
    uint32_t received_{0};
    bool hash_live_{false};
    Digest installed_elf_sha256_{};
    bool has_installed_elf_sha256_{false};
};
} // namespace tk::ota
