#include "ota_writer.hpp"
#include "ota_bootloader_references.hpp"
#include <sdkconfig.h>
#if !CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT || !CONFIG_SECURE_SIGNED_APPS_RSA_SCHEME || !CONFIG_SECURE_SIGNED_ON_UPDATE_NO_SECURE_BOOT
#error "OTA raw writer requires the existing signed RSA update verification policy"
#endif
#include <algorithm>
#include <cstring>
#include <string_view>

namespace tk::ota {
namespace {
constexpr std::size_t kPrefixBytes = sizeof(esp_image_header_t) +
    sizeof(esp_image_segment_header_t) + sizeof(esp_app_desc_t);
static_assert(kPrefixBytes <= 288);
Effect error(esp_err_t result) noexcept {
    return result == ESP_OK ? Effect::Ok : result == ESP_ERR_NO_MEM ? Effect::NoMemory : Effect::Failed;
}
Effect hash_error(psa_status_t result) noexcept {
    return result == PSA_SUCCESS ? Effect::Ok :
        result == PSA_ERROR_INSUFFICIENT_MEMORY ? Effect::NoMemory : Effect::Failed;
}
// Released descriptorless bootloaders are recognized by exact reviewed image bytes with
// an erased suffix, as in check-bootloader-compat.py. Map only the primary bootloader region.
[[gnu::noinline]] std::optional<OtaIdfVersion> retained_bootloader_idf() noexcept {
    esp_bootloader_desc_t desc{};
    const auto result = esp_ota_get_bootloader_description(nullptr, &desc);
    if (result == ESP_OK) return ota_idf_version(bounded_c_string_view(desc.idf_ver));
    if (result != ESP_ERR_NOT_FOUND) return {};
    const auto* running = esp_ota_get_running_partition();
    if (!running) return {};
    esp_partition_t boot{};
    boot.flash_chip = running->flash_chip;
    boot.address = CONFIG_BOOTLOADER_OFFSET_IN_FLASH;
    boot.size = CONFIG_PARTITION_TABLE_OFFSET - CONFIG_BOOTLOADER_OFFSET_IN_FLASH;
    const void* mapped = nullptr;
    esp_partition_mmap_handle_t mapping{};
    if (esp_partition_mmap(&boot, 0, boot.size, ESP_PARTITION_MMAP_DATA, &mapped, &mapping) != ESP_OK)
        return {};
    const auto* data = static_cast<const uint8_t*>(mapped);
    std::optional<OtaIdfVersion> idf;
    for (const auto& ref : kBootloaderReferences) {
        if (ref.matches(data, boot.size)) {
            idf = ref.idf;
            break;
        }
    }
    esp_partition_munmap(mapping);
    return idf;
}
}

bool BootloaderReference::matches(const uint8_t* region, size_t region_bytes) const noexcept {
    if (bytes > region_bytes || !std::all_of(region + bytes, region + region_bytes,
                                              [](uint8_t b) { return b == 0xff; })) return false;
    Digest actual{};
    return tk::ota::sha256(region, bytes, actual) == PSA_SUCCESS && actual == sha256;
}

const OtaIdfVersion* offered_bootloader_idf(size_t bytes, const Digest& digest) noexcept {
    for (const auto& ref : kBootloaderReferences)
        if (ref.bytes == bytes && ref.sha256 == digest) return &ref.idf;
    return nullptr;
}

const char* bootloader_compatibility_error(const OtaIdfVersion& candidate) noexcept {
    const auto retained = retained_bootloader_idf();
    if (!retained) return "installed bootloader ESP-IDF unknown; use USB installer";
    if (candidate < *retained) return "app ESP-IDF predates installed bootloader; use USB installer";
    return nullptr;
}
Effects RawWriter::effects() noexcept {
    return {this,kPrefixBytes,prefix,begin,write,end,select,abort,quiescent,release};
}
Effect RawWriter::prefix(void* p,const std::uint8_t* data,std::size_t n) noexcept {
    auto& s = self(p);
    if (!data || n != kPrefixBytes || s.handle_ || s.uncertain_) return Effect::Failed;
    esp_image_header_t image{};
    std::memcpy(&image,data,sizeof(image));
    const auto* descriptor = data + sizeof(image) + sizeof(esp_image_segment_header_t);
    uint32_t magic{};
    char version[sizeof(esp_app_desc_t{}.version)]{};
    std::memcpy(&magic,descriptor + offsetof(esp_app_desc_t,magic_word),sizeof(magic));
    std::memcpy(version,descriptor + offsetof(esp_app_desc_t,version),sizeof(version));
    const esp_app_desc_t* spi_description = nullptr;
#if defined(CONFIG_ESP_HTTPS_OTA_VERIFY_SPI_MODE) && CONFIG_ESP_HTTPS_OTA_VERIFY_SPI_MODE
    // Only this SDK option needs the complete descriptor. Ordinary admission copies the
    // bounded fields it consumes instead of reserving 256 bytes on the coordinator stack.
    esp_app_desc_t description{};
    std::memcpy(&description,descriptor,sizeof(description));
    spi_description = &description;
#endif
    if (image.magic != ESP_IMAGE_HEADER_MAGIC || magic != ESP_APP_DESC_MAGIC_WORD ||
        std::memcmp(descriptor + offsetof(esp_app_desc_t,project_name),"tesla-key-esp32",sizeof("tesla-key-esp32")) != 0 ||
        esp_ota_check_image_validity(ESP_PARTITION_TYPE_APP,&image,spi_description) != ESP_OK)
        return Effect::Failed;
    Digest actual_elf{};
    std::memcpy(actual_elf.data(), descriptor + offsetof(esp_app_desc_t, app_elf_sha256), actual_elf.size());
    if (!tk::ota_elf_sha256_valid(actual_elf)) return Effect::Failed;
    const auto available = tk::bounded_c_string_view(version);
    const auto expected = tk::bounded_c_string_view(s.policy_.expected);
    const auto current = tk::bounded_c_string_view(s.policy_.current);
    if (s.policy_.direct_upload) {
        if (!tk::ota_upload_version_allowed(available,current,s.policy_.channel))
            return Effect::Failed;
    } else {
        if (!tk::canonical_ota_version(available) || !tk::canonical_ota_version(expected) ||
            !tk::canonical_ota_version(current) || available != expected ||
            !s.policy_.expected_bytes || s.policy_.expected_bytes > tk::kOtaUploadMaxBytes ||
            (s.policy_.has_expected_elf_sha256 && actual_elf != s.policy_.expected_elf_sha256) ||
            !tk::is_ota_update_available(available,current,s.policy_.target_pr,s.policy_.channel))
            return Effect::Failed;
    }
    char idf_ver[sizeof(esp_app_desc_t{}.idf_ver)];
    std::memcpy(idf_ver, descriptor + offsetof(esp_app_desc_t, idf_ver), sizeof(idf_ver));
    const auto candidate = ota_idf_version(bounded_c_string_view(idf_ver));
    s.compatibility_error_ = candidate ? bootloader_compatibility_error(*candidate)
                                       : "unrecognized app ESP-IDF version";
    if (s.compatibility_error_) return Effect::Failed;
    s.partition_ = esp_ota_get_next_update_partition(nullptr);
    const auto* running = esp_ota_get_running_partition();
    if (!s.partition_ || s.partition_ == running || s.partition_->type != ESP_PARTITION_TYPE_APP ||
        (s.partition_->address != 0x20000 && s.partition_->address != 0x210000) ||
        s.partition_->size != 0x1f0000) return Effect::Failed;
    s.installed_elf_sha256_ = actual_elf;
    s.has_installed_elf_sha256_ = true;
    return Effect::Ok;
}
Effect RawWriter::begin(void* p) noexcept {
    auto& s = self(p);
    if (!s.partition_ || s.handle_ || s.uncertain_) return Effect::Failed;
    if (!s.policy_.direct_upload) {
        auto status = psa_crypto_init();
        if (status != PSA_SUCCESS) return hash_error(status);
        s.hash_live_ = true; // Even a failed setup is explicitly aborted before lease release.
        status = psa_hash_setup(&s.hash_, PSA_ALG_SHA_256);
        if (status != PSA_SUCCESS) return hash_error(status);
    }
    // At this pin a failing begin may already publish a registered handle. Retain it for abort.
    const auto result = esp_ota_begin(s.partition_,OTA_WITH_SEQUENTIAL_WRITES,&s.handle_);
    if (result == ESP_OK && !s.handle_) { s.uncertain_ = true; return Effect::Uncertain; }
    return error(result);
}
Effect RawWriter::write(void* p,const std::uint8_t* data,std::size_t n) noexcept {
    auto& s = self(p);
    if (!s.handle_ || s.uncertain_ || !data || !n || n > kBlockBytes) return Effect::Failed;
    if (!s.policy_.direct_upload) {
        if (!s.hash_live_ || n > s.policy_.expected_bytes - s.received_) return Effect::Failed;
        const auto status = psa_hash_update(&s.hash_, data, n);
        if (status != PSA_SUCCESS) return hash_error(status);
        s.received_ += static_cast<uint32_t>(n);
    }
    return error(esp_ota_write(s.handle_,data,n));
}
Effect RawWriter::end(void* p) noexcept {
    auto& s = self(p);
    if (!s.handle_ || s.uncertain_) return Effect::Failed;
    if (!s.policy_.direct_upload) {
        if (!s.hash_live_ || s.received_ != s.policy_.expected_bytes) return Effect::Failed;
        Digest actual{};
        size_t written = 0;
        const auto status = psa_hash_finish(&s.hash_, actual.data(), actual.size(), &written);
        if (status != PSA_SUCCESS) return hash_error(status);
        s.hash_live_ = false;
        if (written != actual.size() || actual != s.policy_.expected_sha256) return Effect::Failed;
    }
    const auto h = s.handle_;
    s.handle_ = 0; // SDK consumes the registered handle even on verification failure.
    const auto result = esp_ota_end(h);
    s.validated_ = result == ESP_OK;
    return error(result); // Complete signature verification remains SDK-config/pin dependent.
}
Effect RawWriter::select(void* p) noexcept {
    auto& s = self(p);
    if (!s.validated_ || s.handle_ || s.uncertain_ || !s.partition_) return Effect::Failed;
    const auto result = esp_ota_set_boot_partition(s.partition_); // Keep validating public API.
    if (result == ESP_OK) return Effect::Committed;
    if (result == ESP_ERR_OTA_VALIDATE_FAILED) return Effect::Failed; // Before selector writes.
    s.uncertain_ = true; // Other returns may follow partial durable selector effects.
    return Effect::Uncertain;
}
bool RawWriter::abort(void* p) noexcept {
    auto& s = self(p);
    if (s.uncertain_) return false;
    if (s.hash_live_) {
        if (psa_hash_abort(&s.hash_) != PSA_SUCCESS) { s.uncertain_ = true; return false; }
        s.hash_live_ = false;
    }
    if (!s.handle_) return true;
    const auto h = s.handle_;
    const auto result = esp_ota_abort(h);
    if (result != ESP_OK && result != ESP_ERR_NOT_FOUND) { s.uncertain_ = true; return false; }
    s.handle_ = 0;
    return true;
}
bool RawWriter::quiescent(void* p) noexcept {
    const auto& s = self(p);
    return !s.handle_ && !s.uncertain_ && !s.hash_live_;
}
bool RawWriter::release(void* p) noexcept {
    auto& s = self(p);
    return s.release_ && s.release_(s.owner_);
}
} // namespace tk::ota
