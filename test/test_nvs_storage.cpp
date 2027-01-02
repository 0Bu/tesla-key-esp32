#include "nvs_storage.hpp"
#include "config_blob.hpp"
#include "logic/key_rotation.hpp"
#include "logic/vin_transition.hpp"
#include "logic/wifi_rollback.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>
#include <functional>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>

// Fault the real vector allocation immediately after the passive NVS length probe. The shim
// never reads device data and is inert outside the explicitly armed synthetic test.
namespace {
size_t fail_allocation_bytes = 0;
bool allocation_fault_consumed = false;
bool arm_allocation_after_blob_probe = false;
[[gnu::noinline]] void* allocate_for_test(size_t bytes) {
    if (fail_allocation_bytes && bytes == fail_allocation_bytes) {
        fail_allocation_bytes = 0;
        allocation_fault_consumed = true;
        throw std::bad_alloc();
    }
    if (void* p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}
}
void* operator new(size_t bytes) { return allocate_for_test(bytes); }
void* operator new[](size_t bytes) { return allocate_for_test(bytes); }
void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
void operator delete[](void* p, size_t) noexcept { std::free(p); }

namespace {

int checks = 0;

#define CHECK(condition)                                                         \
    do {                                                                         \
        ++checks;                                                                \
        if (!(condition)) {                                                      \
            std::cerr << "FAIL " << __FILE__ << ':' << __LINE__ << ": "         \
                      << #condition << '\n';                                     \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

struct StringRead {
    esp_err_t error;
    size_t length;
    std::string value;
};

struct BlobRead {
    esp_err_t error;
    size_t length;
    std::vector<uint8_t> value;
};

struct NvsCall {
    std::string api;
    std::string name_space;
    std::string key;
    int mode{-1};
};

std::vector<StringRead> string_reads;
size_t string_read_index = 0;
std::vector<BlobRead> blob_reads;
size_t blob_read_index = 0;
std::string last_namespace;
std::string last_blob_key;
std::string last_string_key;
size_t nvs_calls = 0;
std::vector<NvsCall> nvs_call_log;
std::map<nvs_handle_t, std::string> handle_namespaces;
nvs_handle_t next_handle = 1;
esp_err_t next_open_error = ESP_OK;
esp_err_t next_set_blob_error = ESP_OK;
esp_err_t next_erase_error = ESP_OK;
esp_err_t next_commit_error = ESP_OK;
esp_err_t next_set_str_error = ESP_OK;
std::string fail_erase_key;
std::string fail_set_str_key;
std::string fail_commit_key;
std::string current_write_key;
std::vector<uint8_t> last_blob_written;
// Synthetic save observation only; the production buffer remains private. The pointed-to
// storage is static and checked only after the owned cfg_save call has returned/unwound.
const uint8_t* observed_config_buffer = nullptr;
std::function<void(const uint8_t*, size_t)> observe_config_blob_save;

esp_err_t consume_error(esp_err_t& value) {
    const esp_err_t result = value;
    value = ESP_OK;
    return result;
}

std::string namespace_for(nvs_handle_t handle) {
    const auto found = handle_namespaces.find(handle);
    return found == handle_namespaces.end() ? std::string{} : found->second;
}

void record_call(const char* api, nvs_handle_t handle, const char* key = nullptr) {
    nvs_call_log.push_back({api, namespace_for(handle), key ? key : "", -1});
}

void clear_call_log() {
    nvs_call_log.clear();
}

void check_last_call(const char* api, const char* name_space, const char* key) {
    CHECK(!nvs_call_log.empty());
    const auto& call = nvs_call_log.back();
    CHECK(call.api == api);
    CHECK(call.name_space == name_space);
    CHECK(call.key == key);
}

void check_call(size_t index, const char* api, const char* name_space, const char* key = "") {
    CHECK(index < nvs_call_log.size());
    const auto& call = nvs_call_log[index];
    CHECK(call.api == api);
    CHECK(call.name_space == name_space);
    CHECK(call.key == key);
}

void script_string_reads(std::initializer_list<StringRead> reads) {
    string_reads.assign(reads);
    string_read_index = 0;
}

void check_script_consumed() {
    CHECK(string_read_index == string_reads.size());
}

void script_blob_reads(std::initializer_list<BlobRead> reads) {
    blob_reads.assign(reads);
    blob_read_index = 0;
}

void check_blob_script_consumed() {
    CHECK(blob_read_index == blob_reads.size());
}

}  // namespace

extern "C" esp_err_t nvs_open(const char* name_space, nvs_open_mode_t mode,
                               nvs_handle_t* out_handle) {
    last_namespace = name_space ? name_space : "";
    ++nvs_calls;
    const esp_err_t error = consume_error(next_open_error);
    nvs_call_log.push_back({"open", last_namespace, "", static_cast<int>(mode)});
    if (error != ESP_OK) return error;
    *out_handle = next_handle++;
    handle_namespaces[*out_handle] = last_namespace;
    return ESP_OK;
}

extern "C" void nvs_close(nvs_handle_t handle) {
    handle_namespaces.erase(handle);
}

extern "C" esp_err_t nvs_get_blob(nvs_handle_t handle, const char* key, void* out_value,
                                  size_t* length) {
    last_blob_key = key ? key : "";
    ++nvs_calls;
    record_call("get_blob", handle, key);
    if (blob_read_index >= blob_reads.size()) std::abort();
    const BlobRead& scripted = blob_reads[blob_read_index++];
    const size_t capacity = *length;
    *length = scripted.length;
    if (scripted.error != ESP_OK) return scripted.error;
    if (!out_value) {
        if (arm_allocation_after_blob_probe) {
            arm_allocation_after_blob_probe = false;
            fail_allocation_bytes = scripted.length;
        }
        return ESP_OK;
    }
    if (capacity < scripted.length) return ESP_ERR_NVS_INVALID_LENGTH;
    std::memcpy(out_value, scripted.value.data(),
                std::min(scripted.length, scripted.value.size()));
    return ESP_OK;
}

extern "C" esp_err_t nvs_set_blob(nvs_handle_t handle, const char* key, const void* data, size_t size) {
    last_blob_key = key ? key : "";
    ++nvs_calls;
    record_call("set_blob", handle, key);
    current_write_key = key ? key : "";
    const auto* bytes = static_cast<const uint8_t*>(data);
    last_blob_written.assign(bytes, bytes + size);
    if (observe_config_blob_save && key && std::strcmp(key, tk::kConfigBlobKey) == 0) {
        observed_config_buffer = bytes;
        observe_config_blob_save(bytes, size);
    }
    return consume_error(next_set_blob_error);
}

extern "C" esp_err_t nvs_erase_key(nvs_handle_t handle, const char* key) {
    last_blob_key = key ? key : "";
    ++nvs_calls;
    record_call("erase_key", handle, key);
    if (!fail_erase_key.empty() && fail_erase_key == (key ? key : "")) {
        return ESP_FAIL;
    }
    return consume_error(next_erase_error);
}

extern "C" esp_err_t nvs_commit(nvs_handle_t handle) {
    ++nvs_calls;
    record_call("commit", handle);
    if (!fail_commit_key.empty() && current_write_key == fail_commit_key) return ESP_FAIL;
    return consume_error(next_commit_error);
}

extern "C" esp_err_t nvs_get_str(nvs_handle_t handle, const char* key, char* out_value,
                                 size_t* length) {
    last_string_key = key ? key : "";
    ++nvs_calls;
    record_call("get_str", handle, key);
    if (string_read_index >= string_reads.size()) std::abort();
    const StringRead& scripted = string_reads[string_read_index++];
    const size_t capacity = *length;
    *length = scripted.length;
    if (scripted.error != ESP_OK) return scripted.error;
    if (!out_value) return ESP_OK;
    if (capacity < scripted.length) return ESP_ERR_NVS_INVALID_LENGTH;

    std::fill_n(out_value, scripted.length, '\0');
    const size_t payload_size = scripted.length == 0 ? 0 : scripted.length - 1;
    std::memcpy(out_value, scripted.value.data(),
                std::min(payload_size, scripted.value.size()));
    return ESP_OK;
}

extern "C" esp_err_t nvs_set_str(nvs_handle_t handle, const char* key, const char*) {
    last_string_key = key ? key : "";
    ++nvs_calls;
    record_call("set_str", handle, key);
    current_write_key = key ? key : "";
    if (!fail_set_str_key.empty() && current_write_key == fail_set_str_key) return ESP_FAIL;
    return consume_error(next_set_str_error);
}

extern "C" const char* esp_err_to_name(esp_err_t err) {
    switch (err) {
        case ESP_OK: return "ESP_OK";
        case ESP_FAIL: return "ESP_FAIL";
        case ESP_ERR_NVS_NOT_FOUND: return "ESP_ERR_NVS_NOT_FOUND";
        case ESP_ERR_NVS_TYPE_MISMATCH: return "ESP_ERR_NVS_TYPE_MISMATCH";
        case ESP_ERR_NVS_INVALID_LENGTH: return "ESP_ERR_NVS_INVALID_LENGTH";
        default: return "UNKNOWN";
    }
}

static void test_nvs_contract() {
    namespace NC = tk::nvs_contract;

    // Exact namespace/key/owner/API/retention inventory. This deliberately duplicates the
    // production table as a test oracle: adding, deleting, moving or reclassifying a record must
    // update an explicit gate rather than silently expanding the persistence surface.
    constexpr std::array<NC::Entry, 17> expected{{
        {NC::Namespace::Config, "cfg", "cfg", NC::StorageApi::RawBlob,
         NC::Owner::ConfigHttp, NC::Retention::DurableAcrossOta, true},
        {NC::Namespace::Config, "wifi_ssid", "wifi_ssid", NC::StorageApi::String,
         NC::Owner::LegacyConfigMirror, NC::Retention::LegacyDowngradeMirror, true},
        {NC::Namespace::Config, "wifi_pass", "wifi_pass", NC::StorageApi::String,
         NC::Owner::LegacyConfigMirror, NC::Retention::LegacyDowngradeMirror, true},
        {NC::Namespace::Config, "vin", "vin", NC::StorageApi::String,
         NC::Owner::LegacyConfigMirror, NC::Retention::LegacyDowngradeMirror, true},
        {NC::Namespace::Config, "mqtt_uri", "mqtt_uri", NC::StorageApi::String,
         NC::Owner::LegacyConfigMirror, NC::Retention::LegacyDowngradeMirror, true},
        {NC::Namespace::Config, "syslog_uri", "syslog_uri", NC::StorageApi::String,
         NC::Owner::LegacyConfigMirror, NC::Retention::LegacyDowngradeMirror, true},
        {NC::Namespace::Config, "last_time", "last_time", NC::StorageApi::String,
         NC::Owner::Clock, NC::Retention::ReplaceableCache, false},
        {NC::Namespace::Config, "vin_txn", "vin_txn", NC::StorageApi::String,
         NC::Owner::VinTransition, NC::Retention::RecoveryJournal, true},
        {NC::Namespace::Config, "ble_mac", "ble_mac", NC::StorageApi::String,
         NC::Owner::BleDiscovery, NC::Retention::ReplaceableCache, true},
        {NC::Namespace::Config, "reboot_why", "reboot_why", NC::StorageApi::String,
         NC::Owner::HeapWatchdog, NC::Retention::RecoveryJournal, false},
        {NC::Namespace::Config, "boot_fails", "boot_fails", NC::StorageApi::String,
         NC::Owner::BootGuard, NC::Retention::RecoveryJournal, false},
        {NC::Namespace::TeslaBle, "private_key", "private_key", NC::StorageApi::Blob,
         NC::Owner::TeslaBleLibrary, NC::Retention::DurableAcrossOta, true},
        {NC::Namespace::TeslaBle, "session_vcsec", "sess_vcsec", NC::StorageApi::Blob,
         NC::Owner::TeslaBleLibrary, NC::Retention::ReplaceableCache, true},
        {NC::Namespace::TeslaBle, "session_infotainment", "sess_info", NC::StorageApi::Blob,
         NC::Owner::TeslaBleLibrary, NC::Retention::ReplaceableCache, true},
        {NC::Namespace::TeslaBle, "paired_at", "paired_at", NC::StorageApi::String,
         NC::Owner::Pairing, NC::Retention::ReplaceableCache, false},
        {NC::Namespace::TeslaBle, "key_created", "key_created", NC::StorageApi::String,
         NC::Owner::Pairing, NC::Retention::DurableAcrossOta, false},
        {NC::Namespace::TeslaBle, "key_rotate", "key_rotate", NC::StorageApi::Blob,
         NC::Owner::KeyRotation, NC::Retention::RecoveryJournal, true},
    }};
    CHECK(NC::valid());
    CHECK(NC::kEntries.size() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        const auto& actual = NC::kEntries[i];
        const auto& wanted = expected[i];
        CHECK(actual.name_space == wanted.name_space);
        CHECK(actual.logical_key == wanted.logical_key);
        CHECK(actual.stored_key == wanted.stored_key);
        CHECK(actual.api == wanted.api);
        CHECK(actual.owner == wanted.owner);
        CHECK(actual.retention == wanted.retention);
        CHECK(actual.secret == wanted.secret);
        CHECK(actual.stored_key.size() <= 15);
        CHECK(NC::find(actual.name_space, actual.logical_key) == &actual);
    }

    constexpr std::string_view exactly_fifteen{"123456789012345"};
    constexpr std::string_view sixteen{"1234567890123456"};
    static_assert(exactly_fifteen.size() == 15);
    static_assert(sixteen.size() == 16);
    CHECK(exactly_fifteen.size() <= 15);  // ESP-IDF accepts all fifteen payload bytes.
    CHECK(sixteen.size() > 15);
    CHECK(NC::classify_namespace(NC::kConfigNamespace) == NC::Namespace::Config);
    CHECK(NC::classify_namespace(NC::kTeslaBleNamespace) == NC::Namespace::TeslaBle);
    CHECK(NC::classify_namespace("tesla_unknown") == NC::Namespace::Unknown);

    // Unknown namespaces and unknown/16-byte/wrong-API keys are rejected before any NVS call.
    {
        NvsStorageAdapter unknown("tesla_unknown");
        const size_t before = nvs_calls;
        CHECK(!unknown.initialize());
        CHECK(nvs_calls == before);
    }

    {
        NvsStorageAdapter unavailable(NC::kConfigNamespace);
        next_open_error = ESP_FAIL;
        clear_call_log();
        CHECK(!unavailable.initialize());
        CHECK(nvs_call_log.size() == 1);
        CHECK(nvs_call_log[0].api == "open");
        CHECK(nvs_call_log[0].name_space == NC::kConfigNamespace);
        CHECK(nvs_call_log[0].mode == NVS_READWRITE);
    }

    {
        NvsStorageAdapter idempotent(NC::kConfigNamespace);
        clear_call_log();
        CHECK(idempotent.initialize());
        CHECK(idempotent.initialize());
        CHECK(nvs_call_log.size() == 1);
    }
}

template <typename Fn>
void check_rejected_without_nvs(Fn&& operation) {
    const size_t before = nvs_calls;
    clear_call_log();
    CHECK(!operation());
    CHECK(nvs_calls == before);
    CHECK(nvs_call_log.empty());
}

static const char* namespace_name(tk::nvs_contract::Namespace value) {
    namespace NC = tk::nvs_contract;
    return value == NC::Namespace::Config ? NC::kConfigNamespace : NC::kTeslaBleNamespace;
}

static void test_registered_physical_key_mapping(NvsStorageAdapter& config,
                                                 NvsStorageAdapter& tesla) {
    namespace NC = tk::nvs_contract;
    for (const auto& entry : NC::kEntries) {
        NvsStorageAdapter& storage =
            entry.name_space == NC::Namespace::Config ? config : tesla;
        clear_call_log();
        if (entry.api == NC::StorageApi::Blob) {
            bool exists = true;
            script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
            CHECK(storage.probe_blob(std::string(entry.logical_key), exists));
            CHECK(!exists);
            check_blob_script_consumed();
            CHECK(nvs_call_log.size() == 1);
            check_last_call("get_blob", namespace_name(entry.name_space), entry.stored_key.data());
        } else if (entry.api == NC::StorageApi::String) {
            std::string out = "unchanged";
            script_string_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
            CHECK(storage.load_str_state(entry.logical_key.data(), out) ==
                  tk::NvsStringLoadState::Missing);
            CHECK(out.empty());
            check_script_consumed();
            CHECK(nvs_call_log.size() == 1);
            check_last_call("get_str", namespace_name(entry.name_space), entry.stored_key.data());
        } else if (entry.api == NC::StorageApi::RawBlob) {
            std::vector<uint8_t> out{0xAA};
            script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
            CHECK(storage.load_blob_state(entry.logical_key.data(), out) ==
                  tk::NvsBlobLoadState::Missing);
            CHECK(out.empty());
            check_blob_script_consumed();
            CHECK(nvs_call_log.size() == 1);
            check_last_call("get_blob", namespace_name(entry.name_space), entry.stored_key.data());
        } else {
            CHECK(false);  // Every registered storage API must be exercised above.
        }
    }
}

static void test_adapter_no_call_guards(NvsStorageAdapter& config,
                                        NvsStorageAdapter& tesla) {
    namespace NC = tk::nvs_contract;
    const std::vector<uint8_t> bytes{1, 2, 3};
    const std::array<const char*, 4> bad_blob_keys{{
        NC::kPairedAt, NC::kLastTime, "unknown", "abcdefghijklmnop",
    }};
    for (const char* key : bad_blob_keys) {
        std::vector<uint8_t> out{0xAA};
        check_rejected_without_nvs([&] { return tesla.load(key, out); });
        CHECK(out.empty());
        check_rejected_without_nvs([&] { return tesla.save(key, bytes); });
        check_rejected_without_nvs([&] { return tesla.blob_exists(key); });
        bool exists = true;
        check_rejected_without_nvs([&] { return tesla.probe_blob(key, exists); });
        CHECK(!exists);
    }

    const std::array<const char*, 4> bad_string_keys{{
        NC::kPrivateKey, NC::kLastTime, "unknown", "abcdefghijklmnop",
    }};
    for (const char* key : bad_string_keys) {
        std::string out = "preserved";
        check_rejected_without_nvs([&] { return tesla.load_str(key, out); });
        CHECK(out == "preserved");
        check_rejected_without_nvs([&] {
            return tesla.load_str_state(key, out) == tk::NvsStringLoadState::Present;
        });
        CHECK(out.empty());
        check_rejected_without_nvs([&] { return tesla.save_str(key, "value"); });
    }

    const std::array<const char*, 4> bad_raw_blob_keys{{
        NC::kLastTime, NC::kPrivateKey, "unknown", "abcdefghijklmnop",
    }};
    for (const char* key : bad_raw_blob_keys) {
        std::vector<uint8_t> out{0xAA};
        check_rejected_without_nvs([&] { return config.load_blob(key, out); });
        CHECK(out.empty());
        check_rejected_without_nvs([&] {
            return config.load_blob_state(key, out) == tk::NvsBlobLoadState::Present;
        });
        CHECK(out.empty());
        check_rejected_without_nvs([&] {
            return config.save_blob(key, bytes.data(), bytes.size());
        });
    }

    for (const char* key : {"disp_rot", "disp_flip", NC::kPrivateKey, "unknown",
                            "abcdefghijklmnop"}) {
        check_rejected_without_nvs([&] { return config.remove(key); });
    }
    std::string null_text = "preserved";
    check_rejected_without_nvs([&] { return config.load_str(nullptr, null_text); });
    CHECK(null_text == "preserved");
    check_rejected_without_nvs([&] {
        return config.load_str_state(nullptr, null_text) ==
               tk::NvsStringLoadState::Present;
    });
    CHECK(null_text.empty());
    check_rejected_without_nvs([&] { return config.save_str(nullptr, "value"); });
    std::vector<uint8_t> null_blob{0xAA};
    check_rejected_without_nvs([&] { return config.load_blob(nullptr, null_blob); });
    CHECK(null_blob.empty());
    check_rejected_without_nvs([&] {
        return config.load_blob_state(nullptr, null_blob) ==
               tk::NvsBlobLoadState::Present;
    });
    CHECK(null_blob.empty());
    check_rejected_without_nvs([&] {
        return config.save_blob(nullptr, bytes.data(), bytes.size());
    });
}

static void test_uninitialized_no_call_guards() {
    namespace NC = tk::nvs_contract;
    NvsStorageAdapter config(NC::kConfigNamespace);
    NvsStorageAdapter tesla(NC::kTeslaBleNamespace);
    std::vector<uint8_t> blob{0xAA};
    std::string text = "preserved";
    bool exists = true;
    const std::vector<uint8_t> bytes{1};

    check_rejected_without_nvs([&] { return tesla.load(NC::kPrivateKey, blob); });
    CHECK(blob.empty());
    check_rejected_without_nvs([&] { return tesla.save(NC::kPrivateKey, bytes); });
    check_rejected_without_nvs([&] { return config.remove(NC::kLastTime); });
    check_rejected_without_nvs([&] { return tesla.blob_exists(NC::kPrivateKey); });
    check_rejected_without_nvs([&] { return tesla.probe_blob(NC::kPrivateKey, exists); });
    CHECK(!exists);
    check_rejected_without_nvs([&] { return config.load_str(NC::kLastTime, text); });
    CHECK(text == "preserved");
    check_rejected_without_nvs([&] {
        return config.load_str_state(NC::kLastTime, text) ==
               tk::NvsStringLoadState::Present;
    });
    CHECK(text.empty());
    check_rejected_without_nvs([&] { return config.save_str(NC::kLastTime, "value"); });
    check_rejected_without_nvs([&] { return config.load_blob(NC::kConfigBlob, blob); });
    CHECK(blob.empty());
    check_rejected_without_nvs([&] {
        return config.load_blob_state(NC::kConfigBlob, blob) ==
               tk::NvsBlobLoadState::Present;
    });
    CHECK(blob.empty());
    check_rejected_without_nvs([&] {
        return config.save_blob(NC::kConfigBlob, bytes.data(), bytes.size());
    });
}

static void test_blob_probe_and_write_paths(NvsStorageAdapter& tesla) {
    namespace NC = tk::nvs_contract;
    const std::vector<uint8_t> bytes{1, 2, 3};

    for (const BlobRead& read : {
             BlobRead{ESP_ERR_NVS_NOT_FOUND, 0, {}},
             BlobRead{ESP_ERR_NVS_TYPE_MISMATCH, 0, {}},
             BlobRead{ESP_FAIL, 0, {}},
             BlobRead{ESP_OK, 0, {}},
             BlobRead{ESP_OK, 3, {}},
         }) {
        script_blob_reads({read});
        clear_call_log();
        const bool expected = read.error == ESP_OK && read.length != 0;
        CHECK(tesla.blob_exists(NC::kPrivateKey) == expected);
        CHECK(nvs_call_log.size() == 1);
        check_last_call("get_blob", NC::kTeslaBleNamespace, NC::kPrivateKey);
        check_blob_script_consumed();
    }

    {
        bool exists = true;
        script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        clear_call_log();
        CHECK(tesla.probe_blob(NC::kPrivateKey, exists));
        CHECK(!exists);
        CHECK(nvs_call_log.size() == 1);
        check_last_call("get_blob", NC::kTeslaBleNamespace, NC::kPrivateKey);
        check_blob_script_consumed();
    }
    for (const esp_err_t error : {ESP_ERR_NVS_TYPE_MISMATCH, ESP_FAIL}) {
        bool exists = true;
        script_blob_reads({{error, 0, {}}});
        clear_call_log();
        CHECK(!tesla.probe_blob(NC::kPrivateKey, exists));
        CHECK(!exists);
        CHECK(nvs_call_log.size() == 1);
        check_last_call("get_blob", NC::kTeslaBleNamespace, NC::kPrivateKey);
        check_blob_script_consumed();
    }
    {
        bool exists = false;
        script_blob_reads({{ESP_OK, 0, {}}});
        clear_call_log();
        CHECK(tesla.probe_blob(NC::kPrivateKey, exists));
        CHECK(exists);  // Existing-but-empty is corruption requiring cleanup, never Missing.
        CHECK(nvs_call_log.size() == 1);
        check_blob_script_consumed();
    }

    next_set_blob_error = ESP_FAIL;
    clear_call_log();
    CHECK(!tesla.save(NC::kSessionVcsec, bytes));
    CHECK(nvs_call_log.size() == 1);
    check_call(0, "set_blob", NC::kTeslaBleNamespace, "sess_vcsec");

    next_commit_error = ESP_FAIL;
    clear_call_log();
    CHECK(!tesla.save(NC::kSessionVcsec, bytes));
    CHECK(nvs_call_log.size() == 2);
    check_call(0, "set_blob", NC::kTeslaBleNamespace, "sess_vcsec");
    check_call(1, "commit", NC::kTeslaBleNamespace);

    clear_call_log();
    CHECK(tesla.save(NC::kSessionInfotainment, bytes));
    CHECK(nvs_call_log.size() == 2);
    check_call(0, "set_blob", NC::kTeslaBleNamespace, "sess_info");
    check_call(1, "commit", NC::kTeslaBleNamespace);
}

static void test_session_presence_cache() {
    namespace NC = tk::nvs_contract;
    NvsStorageAdapter storage(NC::kTeslaBleNamespace);
    CHECK(storage.initialize());

    // The hot VCSEC session-presence check probes once, then follows successful durable writes
    // and removals from the adapter cache without touching NVS again.
    script_blob_reads({{ESP_OK, 4, {}}});
    clear_call_log();
    CHECK(storage.blob_exists(NC::kSessionVcsec));
    CHECK(storage.blob_exists(NC::kSessionVcsec));
    CHECK(nvs_call_log.size() == 1);
    check_blob_script_consumed();

    clear_call_log();
    CHECK(storage.remove(NC::kSessionVcsec));
    CHECK(nvs_call_log.size() == 2);
    clear_call_log();
    CHECK(!storage.blob_exists(NC::kSessionVcsec));
    CHECK(nvs_call_log.empty());

    CHECK(storage.save(NC::kSessionVcsec, std::vector<uint8_t>{1, 2, 3, 4}));
    clear_call_log();
    CHECK(storage.blob_exists(NC::kSessionVcsec));
    CHECK(nvs_call_log.empty());

    // A read fault remains Unknown and must be retried rather than cached as ordinary absence.
    NvsStorageAdapter retrying(NC::kTeslaBleNamespace);
    CHECK(retrying.initialize());
    script_blob_reads({{ESP_FAIL, 0, {}}, {ESP_OK, 4, {}}});
    clear_call_log();
    CHECK(!retrying.blob_exists(NC::kSessionVcsec));
    CHECK(retrying.blob_exists(NC::kSessionVcsec));
    CHECK(nvs_call_log.size() == 2);
    check_blob_script_consumed();
}

static void test_string_read_write_paths(NvsStorageAdapter& config) {
    namespace NC = tk::nvs_contract;

    for (const StringRead& read : {
             StringRead{ESP_ERR_NVS_NOT_FOUND, 0, {}},
             StringRead{ESP_ERR_NVS_TYPE_MISMATCH, 0, {}},
             StringRead{ESP_FAIL, 0, {}},
             StringRead{ESP_OK, 0, {}},
         }) {
        std::string out = "preserved";
        script_string_reads({read});
        clear_call_log();
        CHECK(!config.load_str(NC::kLastTime, out));
        CHECK(out == "preserved");
        CHECK(nvs_call_log.size() == 1);
        check_last_call("get_str", NC::kConfigNamespace, NC::kLastTime);
        check_script_consumed();
    }

    for (const std::initializer_list<StringRead> reads : {
             std::initializer_list<StringRead>{{ESP_OK, 8, {}}, {ESP_FAIL, 8, {}}},
             std::initializer_list<StringRead>{{ESP_OK, 8, {}}, {ESP_OK, 4, "abc"}},
             std::initializer_list<StringRead>{{ESP_OK, 8, {}},
                                               {ESP_ERR_NVS_INVALID_LENGTH, 12, {}}},
         }) {
        std::string out = "preserved";
        script_string_reads(reads);
        clear_call_log();
        CHECK(!config.load_str(NC::kLastTime, out));
        CHECK(out == "preserved");
        CHECK(nvs_call_log.size() == 2);
        check_script_consumed();
    }

    {
        const std::string embedded_nul("ab\0cd", 5);
        std::string out = "preserved";
        script_string_reads({{ESP_OK, embedded_nul.size() + 1, {}},
                             {ESP_OK, embedded_nul.size() + 1, embedded_nul}});
        CHECK(!config.load_str(NC::kLastTime, out));
        CHECK(out == "preserved");
        check_script_consumed();
    }
    {
        std::string out = "preserved";
        script_string_reads({{ESP_OK, 1, {}}, {ESP_OK, 1, {}}});
        CHECK(config.load_str(NC::kLastTime, out));
        CHECK(out.empty());  // Explicit empty is a valid ordinary config value.
        check_script_consumed();
    }
    {
        const std::string value = "1700000000";
        std::string out = "preserved";
        script_string_reads({{ESP_OK, value.size() + 1, {}},
                             {ESP_OK, value.size() + 1, value}});
        clear_call_log();
        CHECK(config.load_str(NC::kLastTime, out));
        CHECK(out == value);
        CHECK(nvs_call_log.size() == 2);
        check_call(0, "get_str", NC::kConfigNamespace, NC::kLastTime);
        check_call(1, "get_str", NC::kConfigNamespace, NC::kLastTime);
        check_script_consumed();
    }

    next_set_str_error = ESP_FAIL;
    clear_call_log();
    CHECK(!config.save_str(NC::kLastTime, "1700000000"));
    CHECK(nvs_call_log.size() == 1);
    check_call(0, "set_str", NC::kConfigNamespace, NC::kLastTime);

    next_commit_error = ESP_FAIL;
    clear_call_log();
    CHECK(!config.save_str(NC::kLastTime, "1700000000"));
    CHECK(nvs_call_log.size() == 2);
    check_call(0, "set_str", NC::kConfigNamespace, NC::kLastTime);
    check_call(1, "commit", NC::kConfigNamespace);

    clear_call_log();
    CHECK(config.save_str(NC::kVinTransition, "marker"));
    CHECK(nvs_call_log.size() == 2);
    check_call(0, "set_str", NC::kConfigNamespace, NC::kVinTransition);
    check_call(1, "commit", NC::kConfigNamespace);
}

static void test_raw_blob_write_paths(NvsStorageAdapter& config) {
    namespace NC = tk::nvs_contract;
    const std::array<uint8_t, 3> bytes{{1, 2, 3}};

    check_rejected_without_nvs([&] {
        return config.save_blob(NC::kConfigBlob, nullptr, bytes.size());
    });
    check_rejected_without_nvs([&] {
        return config.save_blob(NC::kConfigBlob, bytes.data(), 0);
    });

    next_set_blob_error = ESP_FAIL;
    clear_call_log();
    CHECK(!config.save_blob(NC::kConfigBlob, bytes.data(), bytes.size()));
    CHECK(nvs_call_log.size() == 1);
    check_call(0, "set_blob", NC::kConfigNamespace, NC::kConfigBlob);

    next_commit_error = ESP_FAIL;
    clear_call_log();
    CHECK(!config.save_blob(NC::kConfigBlob, bytes.data(), bytes.size()));
    CHECK(nvs_call_log.size() == 2);
    check_call(0, "set_blob", NC::kConfigNamespace, NC::kConfigBlob);
    check_call(1, "commit", NC::kConfigNamespace);

    clear_call_log();
    CHECK(config.save_blob(NC::kConfigBlob, bytes.data(), bytes.size()));
    CHECK(nvs_call_log.size() == 2);
    check_call(0, "set_blob", NC::kConfigNamespace, NC::kConfigBlob);
    check_call(1, "commit", NC::kConfigNamespace);
}

static void test_remove_paths(NvsStorageAdapter& config, NvsStorageAdapter& tesla) {
    namespace NC = tk::nvs_contract;
    struct Case {
        NvsStorageAdapter* storage;
        const char* logical;
        const char* physical;
        const char* name_space;
    };
    const std::array<Case, 3> cases{{
        {&config, NC::kLastTime, NC::kLastTime, NC::kConfigNamespace},
        {&config, NC::kConfigBlob, NC::kConfigBlob, NC::kConfigNamespace},
        {&tesla, NC::kSessionInfotainment, "sess_info", NC::kTeslaBleNamespace},
    }};
    for (const auto& value : cases) {
        clear_call_log();
        CHECK(value.storage->remove(value.logical));
        CHECK(nvs_call_log.size() == 2);
        check_call(0, "erase_key", value.name_space, value.physical);
        check_call(1, "commit", value.name_space);
    }

    next_erase_error = ESP_FAIL;
    clear_call_log();
    CHECK(!config.remove(NC::kLastTime));
    CHECK(nvs_call_log.size() == 1);
    check_call(0, "erase_key", NC::kConfigNamespace, NC::kLastTime);

    next_erase_error = ESP_ERR_NVS_NOT_FOUND;
    next_commit_error = ESP_FAIL;
    clear_call_log();
    CHECK(!config.remove(NC::kLastTime));
    CHECK(nvs_call_log.size() == 2);
    check_call(0, "erase_key", NC::kConfigNamespace, NC::kLastTime);
    check_call(1, "commit", NC::kConfigNamespace);

    next_erase_error = ESP_ERR_NVS_NOT_FOUND;
    clear_call_log();
    CHECK(config.remove(NC::kLastTime));
    CHECK(nvs_call_log.size() == 2);
}

static void test_vin_transition_cleanup_ordering(NvsStorageAdapter& config, NvsStorageAdapter& tesla) {
    namespace NC = tk::nvs_contract;
    // CompleteNewIdentity cleanup ordering:
    // If deleting session or MAC fails, kVinTransition marker must NOT be erased.
    // The retry journal remains so the next boot can complete the unfinished cleanup.
    auto perform_cleanup = [&]() -> bool {
        const bool vcsec_removed = tesla.remove(NC::kSessionVcsec);
        const bool info_removed = tesla.remove(NC::kSessionInfotainment);
        const bool paired_removed = tesla.remove(NC::kPairedAt);
        const bool mac_removed = config.remove(NC::kBleMac);
        if (!tk::vin_transition_cleanup_ready_for_marker_removal(
                vcsec_removed, info_removed, paired_removed, mac_removed)) {
            return false;
        }
        return config.remove(NC::kVinTransition);
    };

    // Test failure of each individual erase: marker removal is never reached
    for (const char* key_to_fail : {"sess_vcsec", "sess_info", "paired_at", "ble_mac"}) {
        fail_erase_key = key_to_fail;
        clear_call_log();
        CHECK(!perform_cleanup());
        for (const auto& call : nvs_call_log) {
            CHECK(call.key != NC::kVinTransition);
        }
    }
    fail_erase_key = "";

    // Test commit failure on first erase: marker removal is never reached
    next_commit_error = ESP_FAIL;
    clear_call_log();
    CHECK(!perform_cleanup());
    for (const auto& call : nvs_call_log) {
        CHECK(call.key != NC::kVinTransition);
    }

    // When all succeed, marker removal is executed
    clear_call_log();
    CHECK(perform_cleanup());
    bool erased_marker = false;
    for (const auto& call : nvs_call_log) {
        if (call.api == "erase_key" && call.name_space == NC::kConfigNamespace && call.key == NC::kVinTransition) {
            erased_marker = true;
        }
    }
    CHECK(erased_marker);
}

static void check_config_buffer_wiped() {
    CHECK(observed_config_buffer);
    for (size_t i=0;i<tk::kConfigBlobCapBytes;++i) CHECK(observed_config_buffer[i]==0);
}

static void test_config_encode_lease(NvsStorageAdapter& storage) {
    tk::ConfigBlob config;
    config.wifi_ssid.assign(32,'s'); config.wifi_pass.assign(64,'p');
    config.wifi_ssid_backup.assign(32,'b'); config.wifi_pass_backup.assign(64,'q');
    config.vin.assign(17,'V'); config.mqtt_uri.assign(120,'m'); config.syslog_uri.assign(120,'l');
    observe_config_blob_save=[](const uint8_t*,size_t size) { CHECK(size==473); };
    clear_call_log(); CHECK(tk::cfg_save(storage,config)); CHECK(last_blob_written.size()==473);
    check_config_buffer_wiped();
    tk::ConfigBlob decoded;
    CHECK(tk::config_blob_decode(last_blob_written.data(),last_blob_written.size(),decoded));
    CHECK(decoded.mqtt_uri==config.mqtt_uri && decoded.syslog_uri==config.syslog_uri);

    // v2 max-size blob with runtime MQTT credentials (64 B user + 128 B pass) encodes to 669 B
    // and still wipes the shared scratch buffer on exit.
    tk::ConfigBlob v2_config = config;
    v2_config.mqtt_user.assign(tk::kConfigMaxMqttUserLen, 'u');
    v2_config.mqtt_pass.assign(tk::kConfigMaxMqttPassLen, 'k');
    observe_config_blob_save=[](const uint8_t* bytes,size_t size) { CHECK(size==669 && bytes[4]==2); };
    clear_call_log(); CHECK(tk::cfg_save(storage,v2_config)); CHECK(last_blob_written.size()==669);
    check_config_buffer_wiped();
    tk::ConfigBlob v2_decoded;
    CHECK(tk::config_blob_decode(last_blob_written.data(),last_blob_written.size(),v2_decoded));
    CHECK(v2_decoded.mqtt_user==v2_config.mqtt_user && v2_decoded.mqtt_pass==v2_config.mqtt_pass);
    v2_config.mqtt_pass.assign(tk::kConfigMaxMqttPassLen+1, 'k'); clear_call_log();
    CHECK(!tk::cfg_save(storage,v2_config) && nvs_call_log.empty()); check_config_buffer_wiped();

    for (int fault : {1,2,3}) {
        next_set_blob_error=next_commit_error=ESP_OK;
        observe_config_blob_save=[&](const uint8_t*,size_t) {
            if (fault==3) throw std::bad_alloc();
        };
        if (fault==1) next_set_blob_error=ESP_FAIL;
        if (fault==2) next_commit_error=ESP_FAIL;
        bool result=true, threw=false;
        try { result=tk::cfg_save(storage,config); } catch (const std::bad_alloc&) { threw=true; }
        CHECK(fault==3?threw:!result);
        check_config_buffer_wiped();
        next_set_blob_error=next_commit_error=ESP_OK;
        observe_config_blob_save=[](const uint8_t*,size_t) {};
        CHECK(tk::cfg_save(storage,config)); check_config_buffer_wiped(); // lease released on every exit
    }
    for (const char* key : {tk::nvs_contract::kLegacyWifiSsid, tk::nvs_contract::kLegacyWifiPass,
                           tk::nvs_contract::kLegacyVin, tk::nvs_contract::kLegacyMqttUri,
                           tk::nvs_contract::kLegacySyslogUri}) {
        for (bool commit : {false,true}) {
            if (commit) fail_commit_key=key; else fail_set_str_key=key;
            CHECK(tk::cfg_save(storage,config)); // blob already committed; mirror is best effort
            check_config_buffer_wiped();
            fail_commit_key.clear(); fail_set_str_key.clear();
        }
    }
    // Encoding refusal owns and wipes the entire buffer, but never reaches an NVS call.
    config.mqtt_uri.assign(121,'x'); clear_call_log();
    CHECK(!tk::cfg_save(storage,config) && nvs_call_log.empty()); check_config_buffer_wiped();
    config.mqtt_uri.assign(120,'m');

    // Real adapter reentry from the passive SDK save hook refuses before any new NVS/log work;
    // it must not wipe or clear the outer owner's storage/permit.
    int hook_calls=0;
    observe_config_blob_save=[&](const uint8_t* bytes,size_t size) {
        CHECK(++hook_calls==1); // a busy reentry must never reach this SDK hook
        const std::vector<uint8_t> held_bytes(bytes,bytes+size);
        const size_t calls=nvs_call_log.size();
        CHECK(!tk::cfg_save(storage,config));
        CHECK(nvs_call_log.size()==calls);
        CHECK(std::equal(held_bytes.begin(),held_bytes.end(),bytes));
    };
    CHECK(tk::cfg_save(storage,config)); check_config_buffer_wiped();

    // Controlled real thread entry while the first save is paused at its SDK call. Synchronize
    // all observations; the refusing thread may touch only the atomic permit, never the NVS stub.
    std::mutex mutex;
    std::condition_variable condition;
    bool entered=false, release=false, outer_result=false;
    observe_config_blob_save=[&](const uint8_t*,size_t) {
        std::unique_lock<std::mutex> lock(mutex); entered=true; condition.notify_all();
        CHECK(condition.wait_for(lock,std::chrono::seconds(10),[&] { return release; }));
    };
    std::thread outer([&] { outer_result=tk::cfg_save(storage,config); });
    {
        std::unique_lock<std::mutex> lock(mutex); CHECK(condition.wait_for(lock,std::chrono::seconds(10),[&] { return entered; }));
        const size_t calls=nvs_call_log.size();
        const std::vector<uint8_t> held_bytes(observed_config_buffer,observed_config_buffer+473);
        CHECK(!tk::cfg_save(storage,config)); CHECK(nvs_call_log.size()==calls);
        CHECK(std::equal(held_bytes.begin(),held_bytes.end(),observed_config_buffer));
        release=true; condition.notify_all();
    }
    outer.join(); CHECK(outer_result); check_config_buffer_wiped();
    observe_config_blob_save={}; observed_config_buffer=nullptr;
}

static void test_key_date_stamp_or_retire(NvsStorageAdapter& tesla) {
    namespace NC = tk::nvs_contract;
    using R = tk::KeyCreatedDateResult;
    for (bool allowed : {false,true}) for (int stamp_fault : {0,1,2,3})
    for (bool retire_fault : {false,true}) {
        next_set_str_error=next_commit_error=ESP_OK;
        fail_erase_key=retire_fault?NC::kKeyCreated:"";
        clear_call_log();
        int stamp_calls=0, retire_calls=0;
        const auto result=tk::stamp_or_retire_key_date(allowed,
            [&] {
                ++stamp_calls;
                if (stamp_fault==1) next_set_str_error=ESP_FAIL;
                if (stamp_fault==2) next_commit_error=ESP_FAIL;
                if (stamp_fault==3) throw std::bad_alloc();
                return tesla.save_str(NC::kKeyCreated,"1800000000");
            },
            [&] { ++retire_calls; return tesla.remove(NC::kKeyCreated); });
        const bool stamped=allowed && stamp_fault==0;
        CHECK(stamp_calls==int(allowed) && retire_calls==int(!stamped));
        CHECK(result==(stamped?R::Stamped:retire_fault?R::Untrusted:R::Retired));
        size_t set_index=nvs_call_log.size(), erase_index=nvs_call_log.size();
        for (size_t i=0;i<nvs_call_log.size();++i) {
            const auto& call=nvs_call_log[i];
            CHECK(call.key.empty() || call.key==NC::kKeyCreated); // never touches identity/journal
            if (call.api=="set_str") set_index=i;
            if (call.api=="erase_key") erase_index=i;
        }
        if (allowed && stamp_fault!=3 && !stamped) CHECK(set_index<erase_index);
        if (stamped) CHECK(erase_index==nvs_call_log.size());
    }
    fail_erase_key.clear(); next_set_str_error=next_commit_error=ESP_OK;
}

static void test_key_rotation_date_cleanup_ordering(NvsStorageAdapter& tesla) {
    namespace NC = tk::nvs_contract;
    using B = tk::KeyRotationBootState;
    using J = tk::KeyRotationJournalRetire;
    // These run the PRODUCTION templates (logic/key_rotation.hpp) that
    // VehicleController::recover_pending_key_rotation_at_boot_() and
    // finish_key_rotation_cleanup_() call, against the real NvsStorageAdapter and its NVS fault
    // injection: no copy of the sequence lives in the test.
    auto erase_index = [](const char* key) {
        for (size_t i = 0; i < nvs_call_log.size(); ++i) {
            if (nvs_call_log[i].api == "erase_key" && nvs_call_log[i].key == key) return i;
        }
        return nvs_call_log.size();
    };
    auto journal_touched = [] {
        for (const auto& call : nvs_call_log) {
            if (call.key == NC::kKeyRotation) return true;
        }
        return false;
    };

    // --- boot recovery: a failed key_created erase blocks the journal, the rest still run -----
    fail_erase_key = NC::kKeyCreated;
    clear_call_log();
    tk::KeyRotationBootCleanup boot = tk::run_key_rotation_boot_cleanup(tesla);
    CHECK(boot.vcsec_removed && boot.info_removed && boot.paired_removed);
    CHECK(!boot.date_removed && !boot.marker_removed);
    CHECK(boot.state() == B::Blocked);
    CHECK(!journal_touched());
    fail_erase_key.clear();

    // A failed NVS commit is equally non-authoritative: the first erase reports failure, the
    // journal is never reached, and the next boot repeats the whole idempotent sequence.
    next_commit_error = ESP_FAIL;
    clear_call_log();
    boot = tk::run_key_rotation_boot_cleanup(tesla);
    CHECK(!boot.peers_erased() && !boot.marker_removed);
    CHECK(boot.state() == B::Blocked);
    CHECK(!journal_touched());
    clear_call_log();
    boot = tk::run_key_rotation_boot_cleanup(tesla);
    CHECK(boot.state() == B::Ready);
    CHECK(erase_index(NC::kKeyCreated) < erase_index(NC::kKeyRotation));
    CHECK(erase_index(NC::kKeyRotation) < nvs_call_log.size());

    // --- runtime rotation: an untrusted date is retired before the journal -------------------
    bool untrusted = true;
    fail_erase_key = NC::kKeyCreated;
    clear_call_log();
    CHECK(tk::retire_key_rotation_journal(tesla, untrusted) == J::DatePending);
    CHECK(untrusted);          // still distrusted: the stored date is still the old key's
    CHECK(!journal_touched()); // the journal stays armed
    fail_erase_key.clear();

    next_commit_error = ESP_FAIL;
    clear_call_log();
    CHECK(tk::retire_key_rotation_journal(tesla, untrusted) == J::DatePending);
    CHECK(untrusted && !journal_touched());

    clear_call_log();
    CHECK(tk::retire_key_rotation_journal(tesla, untrusted) == J::Retired);
    CHECK(!untrusted);
    CHECK(erase_index(NC::kKeyCreated) < erase_index(NC::kKeyRotation));
    CHECK(erase_index(NC::kKeyRotation) < nvs_call_log.size());

    // A date that is already trusted is not touched: only the journal goes.
    untrusted = false;
    clear_call_log();
    CHECK(tk::retire_key_rotation_journal(tesla, untrusted) == J::Retired);
    CHECK(erase_index(NC::kKeyCreated) == nvs_call_log.size());
    CHECK(erase_index(NC::kKeyRotation) < nvs_call_log.size());

    // Date erased, journal erase failed: JournalPending, and the retry has only the journal left.
    untrusted = true;
    fail_erase_key = NC::kKeyRotation;
    clear_call_log();
    CHECK(tk::retire_key_rotation_journal(tesla, untrusted) == J::JournalPending);
    CHECK(!untrusted);
    fail_erase_key.clear();
    clear_call_log();
    CHECK(tk::retire_key_rotation_journal(tesla, untrusted) == J::Retired);
    CHECK(erase_index(NC::kKeyCreated) == nvs_call_log.size());
}

static void test_nvs_blob_load() {
    using B = tk::NvsBlobLoadState;
    namespace NC = tk::nvs_contract;

    // The raw ConfigBlob reader has the same safety boundary as vin_txn: only exact NOT_FOUND is
    // absence. A present-zero, probe/read fault or changing length is recovery ambiguity.
    {
        NvsStorageAdapter unavailable(NC::kConfigNamespace);
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({});
        CHECK(unavailable.load_blob_state(tk::kConfigBlobKey, out) == B::Error);
        CHECK(out.empty());
        check_blob_script_consumed();
    }

    NvsStorageAdapter storage(NC::kConfigNamespace);
    CHECK(storage.initialize());
    {
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        CHECK(storage.load_blob_state(tk::kConfigBlobKey, out) == B::Missing);
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    for (const esp_err_t error : {ESP_ERR_NVS_TYPE_MISMATCH, ESP_FAIL}) {
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{error, 0, {}}});
        CHECK(storage.load_blob_state(tk::kConfigBlobKey, out) == B::Error);
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    {
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{ESP_OK, 0, {}}});
        CHECK(storage.load_blob_state(tk::kConfigBlobKey, out) == B::Error);
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    {
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{ESP_OK, 4, {}}, {ESP_FAIL, 4, {}}});
        CHECK(storage.load_blob_state(tk::kConfigBlobKey, out) == B::Error);
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    {
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{ESP_OK, 4, {}}, {ESP_OK, 2, {1, 2}}});
        CHECK(storage.load_blob_state(tk::kConfigBlobKey, out) == B::Error);
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    {
        std::vector<uint8_t> out;
        script_blob_reads({{ESP_OK, 4, {}}, {ESP_OK, 4, {1, 2, 3, 4}}});
        CHECK(storage.load_blob_state(tk::kConfigBlobKey, out) == B::Present);
        CHECK(out == std::vector<uint8_t>({1, 2, 3, 4}));
        check_blob_script_consumed();
    }
    {
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{ESP_FAIL, 0, {}}});
        CHECK(!storage.load_blob(tk::kConfigBlobKey, out));
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    {
        const std::vector<uint8_t> stable{5, 6, 7};
        std::vector<uint8_t> out;
        script_blob_reads({{ESP_OK, stable.size(), {}},
                           {ESP_OK, stable.size(), stable}});
        clear_call_log();
        CHECK(storage.load_blob(tk::kConfigBlobKey, out));
        CHECK(out == stable);
        CHECK(nvs_call_log.size() == 2);
        check_call(0, "get_blob", NC::kConfigNamespace, NC::kConfigBlob);
        check_call(1, "get_blob", NC::kConfigNamespace, NC::kConfigBlob);
        check_blob_script_consumed();
    }
}


static void test_config_save_commit_and_mirrors() {
    namespace NC = tk::nvs_contract;
    NvsStorageAdapter storage(NC::kConfigNamespace);
    CHECK(storage.initialize());
    tk::ConfigBlob cfg;
    cfg.wifi_ssid = "synthetic-station";
    cfg.wifi_pass = "synthetic-password";
    cfg.vin = "SYNTHETIC00000001";
    cfg.mqtt_uri = "broker.invalid:1883";
    cfg.syslog_uri = "collector.invalid:514";
    cfg.wifi_ssid_backup = "synthetic-prior";
    cfg.wifi_pass_backup = "synthetic-prior-password";
    cfg.wifi_rollback_active = true;
    const std::array<const char*, 5> mirrors{{NC::kLegacyWifiSsid, NC::kLegacyWifiPass,
        NC::kLegacyVin, NC::kLegacyMqttUri, NC::kLegacySyslogUri}};

    clear_call_log();
    CHECK(tk::cfg_save(storage, cfg));
    CHECK(nvs_call_log.size() == 12);
    check_call(0, "set_blob", NC::kConfigNamespace, NC::kConfigBlob);
    check_call(1, "commit", NC::kConfigNamespace);
    for (size_t i = 0; i < mirrors.size(); ++i) {
        check_call(2 + 2*i, "set_str", NC::kConfigNamespace, mirrors[i]);
        check_call(3 + 2*i, "commit", NC::kConfigNamespace);
    }
    tk::ConfigBlob decoded;
    CHECK(tk::config_blob_decode(last_blob_written.data(), last_blob_written.size(), decoded));
    CHECK(decoded.wifi_ssid == cfg.wifi_ssid && decoded.wifi_pass == cfg.wifi_pass);
    CHECK(decoded.vin == cfg.vin && decoded.mqtt_uri == cfg.mqtt_uri);
    CHECK(decoded.syslog_uri == cfg.syslog_uri);
    CHECK(decoded.wifi_ssid_backup == cfg.wifi_ssid_backup);
    CHECK(decoded.wifi_pass_backup == cfg.wifi_pass_backup && decoded.wifi_rollback_active);

    for (bool fail_commit : {false, true}) {
        clear_call_log();
        if (fail_commit) next_commit_error = ESP_FAIL;
        else next_set_blob_error = ESP_FAIL;
        CHECK(!tk::cfg_save(storage, cfg));
        CHECK(nvs_call_log.size() == (fail_commit ? 2u : 1u));
        check_call(0, "set_blob", NC::kConfigNamespace, NC::kConfigBlob);
        if (fail_commit) check_call(1, "commit", NC::kConfigNamespace);
        // A false commit result is unconfirmed; the stub does not assert old/new durability.
    }
    for (size_t failed = 0; failed < mirrors.size(); ++failed) {
        for (bool fail_commit : {false, true}) {
            clear_call_log();
            if (fail_commit) fail_commit_key = mirrors[failed];
            else fail_set_str_key = mirrors[failed];
            CHECK(tk::cfg_save(storage, cfg)); // already committed blob remains a successful save
            CHECK(nvs_call_log.size() == 2 + 2*failed + (fail_commit ? 2 : 1));
            check_call(0, "set_blob", NC::kConfigNamespace, NC::kConfigBlob);
            check_call(1, "commit", NC::kConfigNamespace);
            for (size_t i = 0; i <= failed; ++i) {
                check_call(2 + 2*i, "set_str", NC::kConfigNamespace, mirrors[i]);
                if (i < failed || fail_commit)
                    check_call(3 + 2*i, "commit", NC::kConfigNamespace);
            }
            fail_commit_key.clear();
            fail_set_str_key.clear();
        }
    }
    cfg.wifi_ssid.assign(tk::kConfigMaxSsidLen + 1, 'x');
    clear_call_log();
    CHECK(!tk::cfg_save(storage, cfg));
    CHECK(nvs_call_log.empty()); // refusal before the blob or any downgrade mirror write
}

static void test_blob_allocation_failure() {
    namespace NC = tk::nvs_contract;
    NvsStorageAdapter storage(NC::kConfigNamespace);
    CHECK(storage.initialize());
    for (bool full_config_load : {false, true}) {
        script_blob_reads({{ESP_OK, 371, {}}});
        script_string_reads({}); // OOM must not read stale legacy mirrors
        std::vector<uint8_t> out{0xaa};
        tk::ConfigBlob config;
        config.wifi_ssid = "untouched-synthetic";
        clear_call_log();
        allocation_fault_consumed = false;
        arm_allocation_after_blob_probe = true;
        if (full_config_load) {
            CHECK(!tk::cfg_load_for_update(storage, config));
            CHECK(config.wifi_ssid == "untouched-synthetic");
        } else {
            CHECK(storage.load_blob_state(tk::kConfigBlobKey, out) == tk::NvsBlobLoadState::Error);
            CHECK(out.empty());
        }
        CHECK(allocation_fault_consumed);
        CHECK(fail_allocation_bytes == 0 && !arm_allocation_after_blob_probe);
        CHECK(nvs_call_log.size() == 1);
        check_call(0, "get_blob", NC::kConfigNamespace, NC::kConfigBlob);
        check_blob_script_consumed();
        check_script_consumed();
    }
}

static void test_wifi_rollback_status_cache(NvsStorageAdapter& storage) {
    tk::ConfigBlob cfg;
    cfg.wifi_ssid = "MyWiFi";
    cfg.wifi_pass = "test-pass";
    cfg.wifi_rolled_back = true;

    // A rollback survives boot. Polling the initialized diagnostic must not touch NVS.
    tk::cfg_init_wifi_rollback_status(cfg.wifi_rolled_back);
    clear_call_log();
    for (int poll = 0; poll < 100; ++poll) CHECK(tk::cfg_wifi_rolled_back());
    CHECK(nvs_call_log.empty());

    // An unrelated configuration commit retains the verdict.
    cfg.syslog_uri = "192.0.2.1:514";
    CHECK(tk::cfg_save(storage, cfg));
    CHECK(tk::cfg_wifi_rolled_back());

    // Exercise a changed configuration save directly, without a reboot or an HTTP/OTA check.
    tk::stage_wifi_change(cfg, std::string("NewWiFi"), std::string("test-pass-2"));
    CHECK(!cfg.wifi_rolled_back);
    next_set_blob_error = ESP_FAIL;
    CHECK(!tk::cfg_save(storage, cfg));
    CHECK(tk::cfg_wifi_rolled_back());
    next_commit_error = ESP_FAIL;
    CHECK(!tk::cfg_save(storage, cfg));
    CHECK(tk::cfg_wifi_rolled_back());

    tk::ConfigBlob oversized = cfg;
    oversized.wifi_ssid.assign(33, 'x');
    clear_call_log();
    CHECK(!tk::cfg_save(storage, oversized));
    CHECK(tk::cfg_wifi_rolled_back());
    CHECK(nvs_call_log.empty());

    // The blob is authoritative even when its best-effort legacy mirror fails.
    next_set_str_error = ESP_FAIL;
    CHECK(tk::cfg_save(storage, cfg));
    clear_call_log();
    for (int poll = 0; poll < 100; ++poll) CHECK(!tk::cfg_wifi_rolled_back());
    CHECK(nvs_call_log.empty());

    // Later rollback/retry cycles publish both true and false, without rebooting or latching.
    for (int cycle = 0; cycle < 3; ++cycle) {
        cfg.wifi_rolled_back = true;
        CHECK(tk::cfg_save(storage, cfg));
        CHECK(tk::cfg_wifi_rolled_back());
        tk::stage_wifi_change(cfg, std::string("RetryWiFi"), std::string("test-pass-3"));
        CHECK(tk::cfg_save(storage, cfg));
        CHECK(!tk::cfg_wifi_rolled_back());
    }
    tk::cfg_init_wifi_rollback_status(false);
    CHECK(!tk::cfg_wifi_rolled_back());

    // Deferred WiFi trial clear persists clearing wifi_rollback_active and backup credentials,
    // and is a no-op when already cleared.
    {
        tk::ConfigBlob deferred = cfg;
        deferred.wifi_ssid = "NetB";
        deferred.wifi_pass = "pass-b-123";
        deferred.wifi_ssid_backup = "NetA";
        deferred.wifi_pass_backup = "pass-a-123";
        deferred.wifi_rollback_active = true;
        CHECK(tk::cfg_save(storage, deferred));
        const std::vector<uint8_t> staged_blob = last_blob_written;
        script_blob_reads({{ESP_OK, staged_blob.size(), {}},
                           {ESP_OK, staged_blob.size(), staged_blob}});
        auto clear = +[](const tk::ConfigBlob&) {return tk::WifiTrialResolution::Clear;};
        CHECK(tk::cfg_resolve_wifi_trial(storage, clear, false) == tk::WifiTrialResolution::Clear);
        check_blob_script_consumed();

        const std::vector<uint8_t> cleared_blob = last_blob_written;
        script_blob_reads({{ESP_OK, cleared_blob.size(), {}},
                           {ESP_OK, cleared_blob.size(), cleared_blob}});
        tk::ConfigBlob reloaded;
        CHECK(tk::cfg_load_state(storage, reloaded) == tk::ConfigLoadState::Blob);
        check_blob_script_consumed();
        CHECK(!reloaded.wifi_rollback_active);
        CHECK(reloaded.wifi_ssid == "NetB" && reloaded.wifi_ssid_backup.empty() && reloaded.wifi_pass_backup.empty());

        // Already cleared -> returns true without writing NVS again.
        script_blob_reads({{ESP_OK, cleared_blob.size(), {}},
                           {ESP_OK, cleared_blob.size(), cleared_blob}});
        clear_call_log();
        CHECK(tk::cfg_resolve_wifi_trial(storage, clear, false) == tk::WifiTrialResolution::Inactive);
        check_blob_script_consumed();
        for (const auto& call : nvs_call_log) CHECK(call.api.find("set_blob") == std::string::npos);

        // A deferred restore changes the credential pair and verdict in the same NVS blob.
        script_blob_reads({{ESP_OK, staged_blob.size(), {}}, {ESP_OK, staged_blob.size(), staged_blob}});
        auto restore = +[](const tk::ConfigBlob&) { return tk::WifiTrialResolution::Restore; };
        CHECK(tk::cfg_resolve_wifi_trial(storage, restore, false) == tk::WifiTrialResolution::Restore);
        tk::ConfigBlob restored;
        CHECK(tk::config_blob_decode(last_blob_written.data(), last_blob_written.size(), restored));
        CHECK(restored.wifi_ssid == "NetA" && restored.wifi_pass == "pass-a-123");
        CHECK(restored.wifi_rolled_back && !restored.wifi_rollback_active && restored.wifi_ssid_backup.empty());

        // A set_blob error can follow the physical write. Verify the retained restore marker
        // and commit the same pair before authorizing an automatic reboot.
        script_blob_reads({{ESP_OK, staged_blob.size(), {}}, {ESP_OK, staged_blob.size(), staged_blob}});
        next_set_blob_error = ESP_FAIL;
        CHECK(tk::cfg_resolve_wifi_trial(storage, restore, false) == tk::WifiTrialResolution::RestoreUnconfirmed);
        const auto uncertain = last_blob_written;
        script_blob_reads({{ESP_OK, uncertain.size(), {}}, {ESP_OK, uncertain.size(), uncertain}});
        CHECK(tk::cfg_resolve_wifi_trial(storage, restore, true) == tk::WifiTrialResolution::Restore);
        CHECK(last_blob_written == uncertain);

        // Even with verify_previous_restore armed, a live link (Wait) or late WiFi proof (Inactive/Clear)
        // returned by decide() under the lease must suppress re-committing the restore without writing NVS.
        auto wait_cb = +[](const tk::ConfigBlob&) { return tk::WifiTrialResolution::Wait; };
        auto inactive_cb = +[](const tk::ConfigBlob&) { return tk::WifiTrialResolution::Inactive; };
        for (const auto& [cb, expected] : {
                std::pair{wait_cb, tk::WifiTrialResolution::Wait},
                std::pair{inactive_cb, tk::WifiTrialResolution::Inactive},
                std::pair{clear, tk::WifiTrialResolution::Inactive},
            }) {
            script_blob_reads({{ESP_OK, uncertain.size(), {}}, {ESP_OK, uncertain.size(), uncertain}});
            clear_call_log();
            CHECK(tk::cfg_resolve_wifi_trial(storage, cb, true) == expected);
            check_blob_script_consumed();
            for (const auto& call : nvs_call_log) CHECK(call.api.find("set_blob") == std::string::npos);
        }

        // A rescued boot that lost ownership or failed to write still sees the armed
        // trial. Its supervisor restores the original backup once the late wire is lost.
        script_blob_reads({{ESP_OK, staged_blob.size(), {}}, {ESP_OK, staged_blob.size(), staged_blob}});
        CHECK(tk::cfg_resolve_wifi_trial(storage, restore, true) == tk::WifiTrialResolution::Restore);
        CHECK(last_blob_written == uncertain);

        // Atomic cfg_update_ota_channel under ConfigEncodeLease: unproven trial preserves backup;
        // proven trial clears backup atomically alongside the new OTA channel.
        static bool wifi_proven_flag = false;
        auto proven_cb = +[](const tk::ConfigBlob& loaded) -> bool {
            return wifi_proven_flag && tk::wifi_credentials_match(loaded, "NetB", "pass-b-123");
        };
        // A failed /set_wifi save can expose its new blob immediately. The old lease
        // belongs to the previous password, even if the new pair kept the same SSID.
        auto untried = deferred;
        untried.wifi_pass = "untried-password";
        next_set_blob_error = ESP_FAIL;
        CHECK(!tk::cfg_save(storage, untried));
        const auto unconfirmed = last_blob_written;
        script_blob_reads({{ESP_OK, unconfirmed.size(), {}}, {ESP_OK, unconfirmed.size(), unconfirmed}});
        wifi_proven_flag = true;
        CHECK(tk::cfg_update_ota_channel(storage, 1, proven_cb) == tk::ConfigUpdateResult::Saved);
        tk::ConfigBlob after_ota;
        CHECK(tk::config_blob_decode(last_blob_written.data(), last_blob_written.size(), after_ota));
        CHECK(after_ota.wifi_rollback_active && after_ota.wifi_ssid_backup == "NetA");
        CHECK(after_ota.wifi_pass == "untried-password" && after_ota.wifi_pass_backup == "pass-a-123");
        wifi_proven_flag = false;
        script_blob_reads({{ESP_OK, staged_blob.size(), {}},
                           {ESP_OK, staged_blob.size(), staged_blob}});
        CHECK(tk::cfg_update_ota_channel(storage, 1, proven_cb) == tk::ConfigUpdateResult::Saved);
        check_blob_script_consumed();
        const std::vector<uint8_t> ota_unproven_blob = last_blob_written;
        script_blob_reads({{ESP_OK, ota_unproven_blob.size(), {}},
                           {ESP_OK, ota_unproven_blob.size(), ota_unproven_blob}});
        tk::ConfigBlob reloaded_ota;
        CHECK(tk::cfg_load_state(storage, reloaded_ota) == tk::ConfigLoadState::Blob);
        check_blob_script_consumed();
        CHECK(reloaded_ota.has_ota && reloaded_ota.ota_channel == 1);
        CHECK(reloaded_ota.wifi_rollback_active && reloaded_ota.wifi_ssid_backup == "NetA");

        wifi_proven_flag = true;
        script_blob_reads({{ESP_OK, ota_unproven_blob.size(), {}},
                           {ESP_OK, ota_unproven_blob.size(), ota_unproven_blob}});
        CHECK(tk::cfg_update_ota_channel(storage, 0, proven_cb) == tk::ConfigUpdateResult::Saved);
        check_blob_script_consumed();
        const std::vector<uint8_t> ota_proven_blob = last_blob_written;
        script_blob_reads({{ESP_OK, ota_proven_blob.size(), {}},
                           {ESP_OK, ota_proven_blob.size(), ota_proven_blob}});
        tk::ConfigBlob reloaded_ota2;
        CHECK(tk::cfg_load_state(storage, reloaded_ota2) == tk::ConfigLoadState::Blob);
        check_blob_script_consumed();
        CHECK(reloaded_ota2.has_ota && reloaded_ota2.ota_channel == 0);
        CHECK(!reloaded_ota2.wifi_rollback_active && reloaded_ota2.wifi_ssid_backup.empty());

        // Reentrant call while ConfigEncodeLease is held returns Busy without touching NVS.
        static NvsStorageAdapter* busy_storage = nullptr;
        static tk::ConfigUpdateResult nested_result = tk::ConfigUpdateResult::Error;
        busy_storage = &storage;
        nested_result = tk::ConfigUpdateResult::Error;
        auto reentrant_cb = +[](const tk::ConfigBlob&) -> bool {
            nested_result = tk::cfg_update_ota_channel(*busy_storage, 1, nullptr);
            return false;
        };
        script_blob_reads({{ESP_OK, ota_proven_blob.size(), {}},
                           {ESP_OK, ota_proven_blob.size(), ota_proven_blob}});
        CHECK(tk::cfg_update_ota_channel(storage, 1, reentrant_cb) == tk::ConfigUpdateResult::Saved);
        check_blob_script_consumed();
        CHECK(nested_result == tk::ConfigUpdateResult::Busy);
    }
}

int main() {
    using S = tk::NvsStringLoadState;
    using C = tk::ConfigLoadState;
    namespace NC = tk::nvs_contract;

    test_nvs_contract();
    test_uninitialized_no_call_guards();
    test_nvs_blob_load();
    test_config_save_commit_and_mirrors();
    test_blob_allocation_failure();

    // Uninitialised storage is an error, not an absent journal, and performs no NVS read.
    {
        NvsStorageAdapter storage(NC::kConfigNamespace);
        std::string out = "stale";
        script_string_reads({});
        CHECK(storage.load_str_state(NC::kVinTransition, out) == S::Error);
        CHECK(out.empty());
        check_script_consumed();
    }

    NvsStorageAdapter storage(NC::kConfigNamespace);
    CHECK(storage.initialize());
    CHECK(last_namespace == NC::kConfigNamespace);
    CHECK(!nvs_call_log.empty());
    CHECK(nvs_call_log.back().mode == NVS_READWRITE);
    NvsStorageAdapter tesla_storage(NC::kTeslaBleNamespace);
    CHECK(tesla_storage.initialize());
    CHECK(last_namespace == NC::kTeslaBleNamespace);
    CHECK(!nvs_call_log.empty());
    CHECK(nvs_call_log.back().mode == NVS_READWRITE);

    test_registered_physical_key_mapping(storage, tesla_storage);
    test_adapter_no_call_guards(storage, tesla_storage);
    test_blob_probe_and_write_paths(tesla_storage);
    test_session_presence_cache();
    test_string_read_write_paths(storage);
    test_raw_blob_write_paths(storage);
    test_wifi_rollback_status_cache(storage);
    test_remove_paths(storage, tesla_storage);
    test_vin_transition_cleanup_ordering(storage, tesla_storage);
    test_config_encode_lease(storage);
    test_key_date_stamp_or_retire(tesla_storage);
    test_key_rotation_date_cleanup_ordering(tesla_storage);

    {
        const size_t before = nvs_calls;
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({});
        CHECK(!tesla_storage.load("abcdefghijklmnop", out));
        CHECK(!tesla_storage.load("unknown", out));
        CHECK(!storage.load(NC::kPrivateKey, out));
        CHECK(nvs_calls == before);
        CHECK(out.empty());
        check_blob_script_consumed();
    }

    // tesla-ble's generic StorageAdapter path loads the durable private key and sessions. Its
    // probe and data read must describe one stable blob: accepting a shorter second value can put
    // key B in Vehicle RAM while a later fingerprint read observes durable key A, invalidating the
    // armed-VIN recovery decision. Failures must not expose a partial/stale candidate to callers.
    {
        NvsStorageAdapter unavailable(NC::kTeslaBleNamespace);
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({});
        CHECK(!unavailable.load(NC::kPrivateKey, out));
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    {
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        CHECK(!tesla_storage.load(NC::kPrivateKey, out));
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    for (const std::initializer_list<BlobRead> reads : {
             std::initializer_list<BlobRead>{{ESP_FAIL, 0, {}}},
             std::initializer_list<BlobRead>{{ESP_OK, 4, {}}, {ESP_FAIL, 4, {}}},
             // Stub models the real API: a longer second record cannot fit the probed capacity
             // and is returned as INVALID_LENGTH even when the scripted backing read is OK.
             std::initializer_list<BlobRead>{{ESP_OK, 4, {}},
                                             {ESP_OK, 7, {1, 2, 3, 4, 5, 6, 7}}},
             std::initializer_list<BlobRead>{{ESP_OK, 4, {}},
                                             {ESP_ERR_NVS_INVALID_LENGTH, 7, {}}}}) {
        std::vector<uint8_t> out{0xAA};
        script_blob_reads(reads);
        CHECK(!tesla_storage.load(NC::kPrivateKey, out));
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    {
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{ESP_OK, 0, {}}});
        CHECK(!tesla_storage.load(NC::kPrivateKey, out));
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    {
        // Reproducer: probe sees durable PEM A, but the second read supplies a shorter, complete
        // PEM B. The old adapter returned true with B plus a zero-filled tail sized for A.
        const std::string durable_a =
            "-----BEGIN PRIVATE KEY-----\nAAAAAAAAAAAAAAAA\n-----END PRIVATE KEY-----\n";
        const std::string runtime_b =
            "-----BEGIN PRIVATE KEY-----\nBBBB\n-----END PRIVATE KEY-----\n";
        const std::vector<uint8_t> key_b(runtime_b.begin(), runtime_b.end());
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{ESP_OK, durable_a.size(), {}},
                           {ESP_OK, key_b.size(), key_b}});
        CHECK(!tesla_storage.load(NC::kPrivateKey, out));
        CHECK(out.empty());
        check_blob_script_consumed();
    }
    {
        const std::vector<uint8_t> stable{1, 2, 0, 4};
        std::vector<uint8_t> out{0xAA};
        script_blob_reads({{ESP_OK, stable.size(), {}},
                           {ESP_OK, stable.size(), stable}});
        CHECK(tesla_storage.load(NC::kSessionVcsec, out));
        CHECK(out == stable);  // generic session blobs are binary; embedded NUL is valid
        CHECK(last_blob_key == "sess_vcsec");
        check_blob_script_consumed();
    }

    tk::ConfigBlob encoded;
    encoded.wifi_ssid = "new-net";
    encoded.wifi_pass = "password";
    encoded.vin = "LRWYGCEK9PC000001";
    tk::ConfigBlobBuffer encoded_buf{};
    const size_t encoded_len =
        tk::config_blob_encode(encoded, encoded_buf.data(), encoded_buf.size());
    CHECK(encoded_len > 0);
    const std::vector<uint8_t> encoded_bytes(encoded_buf.begin(),
                                             encoded_buf.begin() + encoded_len);

    // Armed VIN recovery may classify only a stable, decoded blob or a verified Missing record.
    // Probe/read faults and present-but-invalid CRC/schema never invoke legacy reads.
    {
        tk::ConfigBlob out;
        script_blob_reads({{ESP_OK, encoded_len, {}},
                           {ESP_OK, encoded_len, encoded_bytes}});
        script_string_reads({});
        CHECK(tk::cfg_load_state(storage, out) == C::Blob);
        CHECK(out.vin == encoded.vin);
        check_blob_script_consumed();
        check_script_consumed();
    }
    {
        std::vector<uint8_t> corrupt = encoded_bytes;
        corrupt.back() ^= 0x01;
        tk::ConfigBlob out;
        out.vin = "untouched";
        script_blob_reads({{ESP_OK, corrupt.size(), {}},
                           {ESP_OK, corrupt.size(), corrupt}});
        script_string_reads({});
        CHECK(tk::cfg_load_state(storage, out) == C::Error);
        CHECK(out.vin == "untouched");
        check_blob_script_consumed();
        check_script_consumed();
    }
    {
        // An invalid/corrupt blob must NOT fall back to legacy mirrors. The configuration remains
        // untouched and false is returned so caller fails closed.
        std::vector<uint8_t> corrupt = encoded_bytes;
        corrupt.back() ^= 0x01;
        tk::ConfigBlob out;
        out.vin = "untouched-vin";
        script_blob_reads({{ESP_OK, corrupt.size(), {}},
                           {ESP_OK, corrupt.size(), corrupt}});
        CHECK(!tk::cfg_load(storage, out));
        CHECK(out.vin == "untouched-vin");
        check_blob_script_consumed();
        check_script_consumed();
    }

    // Exact blob NOT_FOUND does not authorize migration when any legacy probe or second read
    // fails. The output snapshot must remain untouched, including its VIN and credentials.
    {
        tk::ConfigBlob out;
        out.vin = "untouched";
        out.wifi_ssid = "untouched-ssid";
        script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        script_string_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_FAIL, 0, {}}});
        CHECK(!tk::cfg_load_for_update(storage, out));
        CHECK(out.vin == "untouched");
        CHECK(out.wifi_ssid == "untouched-ssid");
        check_blob_script_consumed();
        check_script_consumed();
    }
    {
        tk::ConfigBlob out;
        out.vin = "untouched";
        script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        script_string_reads({{ESP_OK, 5, {}}, {ESP_FAIL, 5, {}}});
        CHECK(!tk::cfg_load_for_update(storage, out));
        CHECK(out.vin == "untouched");
        check_blob_script_consumed();
        check_script_consumed();
    }
    {
        tk::ConfigBlob out;
        out.mqtt_uri = "previous";
        script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        script_string_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_OK, 1, {}}, {ESP_OK, 1, ""},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        CHECK(tk::cfg_load_for_update(storage, out));
        CHECK(out.mqtt_uri.empty());
        check_blob_script_consumed();
        check_script_consumed();
    }
    {
        // cfg_load() is the read-only compatibility path and must hold the same line: when a
        // legacy key cannot be read it returns false and leaves `out` exactly as the caller had
        // it, never a half-read snapshot.
        tk::ConfigBlob out;
        out.vin = "untouched";
        out.mqtt_uri = "previous";
        script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        script_string_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}, {ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_FAIL, 0, {}}});
        CHECK(!tk::cfg_load(storage, out));
        CHECK(out.vin == "untouched");
        CHECK(out.mqtt_uri == "previous");
        check_blob_script_consumed();
        check_script_consumed();
    }
    {
        std::vector<uint8_t> future = encoded_bytes;
        future[4] = static_cast<uint8_t>(tk::kConfigBlobVersion + 1);
        tk::ConfigBlob out;
        script_blob_reads({{ESP_OK, future.size(), {}},
                           {ESP_OK, future.size(), future}});
        script_string_reads({});
        CHECK(tk::cfg_load_state(storage, out) == C::Error);
        check_blob_script_consumed();
        check_script_consumed();
    }
    for (const std::initializer_list<BlobRead> reads : {
             std::initializer_list<BlobRead>{{ESP_FAIL, 0, {}}},
             std::initializer_list<BlobRead>{{ESP_OK, encoded_len, {}},
                                             {ESP_FAIL, encoded_len, {}}}}) {
        tk::ConfigBlob out;
        script_blob_reads(reads);
        script_string_reads({});
        CHECK(tk::cfg_load_state(storage, out) == C::Error);
        check_blob_script_consumed();
        check_script_consumed();
    }
    {
        tk::ConfigBlob out;
        script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        script_string_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        CHECK(tk::cfg_load_state(storage, out) == C::Legacy);
        CHECK(out.vin.empty());
        check_blob_script_consumed();
        check_script_consumed();
    }

    // Read-modify-save loads: only an authoritative blob, or a blob proven absent (legacy
    // migration), may prepare a write. A present-but-invalid blob and any probe/read fault refuse
    // BEFORE any legacy read, and leave the caller's snapshot untouched, so a channel-only, VIN,
    // WiFi, service or setup change can never persist stale legacy mirrors.
    {
        tk::ConfigBlob out;
        script_blob_reads({{ESP_OK, encoded_len, {}},
                           {ESP_OK, encoded_len, encoded_bytes}});
        script_string_reads({});
        CHECK(tk::cfg_load_for_update(storage, out));
        CHECK(out.vin == encoded.vin);
        CHECK(out.wifi_ssid == encoded.wifi_ssid);
        check_blob_script_consumed();
        check_script_consumed();
    }
    {
        std::vector<uint8_t> corrupt = encoded_bytes;
        corrupt.back() ^= 0x01;
        tk::ConfigBlob out;
        out.vin = "untouched";
        out.wifi_ssid = "untouched-ssid";
        script_blob_reads({{ESP_OK, corrupt.size(), {}},
                           {ESP_OK, corrupt.size(), corrupt}});
        script_string_reads({});   // legacy mirrors must not even be read
        CHECK(!tk::cfg_load_for_update(storage, out));
        CHECK(out.vin == "untouched");
        CHECK(out.wifi_ssid == "untouched-ssid");
        check_blob_script_consumed();
        check_script_consumed();
    }
    for (const std::initializer_list<BlobRead> reads : {
             std::initializer_list<BlobRead>{{ESP_FAIL, 0, {}}},
             std::initializer_list<BlobRead>{{ESP_OK, encoded_len, {}},
                                             {ESP_FAIL, encoded_len, {}}}}) {
        tk::ConfigBlob out;
        out.vin = "untouched";
        script_blob_reads(reads);
        script_string_reads({});
        CHECK(!tk::cfg_load_for_update(storage, out));
        CHECK(out.vin == "untouched");
        check_blob_script_consumed();
        check_script_consumed();
    }
    {
        // Exact NOT_FOUND is the migration path: the per-key values are the only truth.
        const std::string legacy_vin = "5YJ3E1EA7KF000316";
        const size_t legacy_vin_len = legacy_vin.size() + 1;
        tk::ConfigBlob out;
        script_blob_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        script_string_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_OK, legacy_vin_len, {}},
                             {ESP_OK, legacy_vin_len, legacy_vin},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}},
                             {ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        CHECK(tk::cfg_load_for_update(storage, out));
        CHECK(out.vin == legacy_vin);
        check_blob_script_consumed();
        check_script_consumed();
    }

    // The one and only Missing mapping is an exact first-probe NOT_FOUND.
    {
        std::string out = "stale";
        script_string_reads({{ESP_ERR_NVS_NOT_FOUND, 0, {}}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Missing);
        CHECK(out.empty());
        check_script_consumed();
    }

    // Wrong type, corrupt/probe I/O failure and empty values all fail closed.
    for (const esp_err_t error : {ESP_ERR_NVS_TYPE_MISMATCH, ESP_FAIL}) {
        std::string out = "stale";
        script_string_reads({{error, 0, {}}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Error);
        CHECK(out.empty());
        check_script_consumed();
    }
    for (const size_t invalid_length : {size_t{0}, size_t{1}}) {
        std::string out = "stale";
        script_string_reads({{ESP_OK, invalid_length, {}}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Error);
        CHECK(out.empty());
        check_script_consumed();
    }

    // Failure or shrinkage during the second read is not allowed to inherit the successful probe.
    {
        std::string out = "stale";
        script_string_reads({{ESP_OK, 16, {}}, {ESP_FAIL, 16, {}}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Error);
        CHECK(out.empty());
        check_script_consumed();
    }
    {
        std::string out = "stale";
        script_string_reads({{ESP_OK, 16, {}}, {ESP_OK, 1, {}}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Error);
        CHECK(out.empty());
        check_script_consumed();
    }
    {
        // Reproducer: the second value is shorter but nonempty and syntactically parseable as a
        // VIN marker. It must not inherit the successful longer probe and become Present.
        const std::string probed = "5YJ3E1EA7KF000316|AA:BB:CC:DD";
        const std::string shorter = "LRWYGCEK9PC000001|";
        std::string out = "stale";
        script_string_reads({{ESP_OK, probed.size() + 1, {}},
                             {ESP_OK, shorter.size() + 1, shorter}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Error);
        CHECK(out.empty());
        check_script_consumed();
    }
    {
        std::string out = "stale";
        script_string_reads({{ESP_OK, 8, {}},
                             {ESP_OK, 12, "longer-value"}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Error);
        CHECK(out.empty());
        check_script_consumed();
    }
    {
        std::string out = "stale";
        script_string_reads({{ESP_OK, 8, {}},
                             {ESP_ERR_NVS_INVALID_LENGTH, 12, {}}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Error);
        CHECK(out.empty());
        check_script_consumed();
    }
    {
        // Same length but an empty/NUL first byte is not a safety marker.
        std::string out = "stale";
        script_string_reads({{ESP_OK, 8, {}}, {ESP_OK, 8, {}}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Error);
        CHECK(out.empty());
        check_script_consumed();
    }

    // A stable, nonempty second read is the only Present result.
    {
        const std::string marker = "5YJ3E1EA7KF000316|AA:BB:CC:DD";
        const size_t encoded_length = marker.size() + 1;
        std::string out = "stale";
        script_string_reads({{ESP_OK, encoded_length, {}},
                             {ESP_OK, encoded_length, marker}});
        CHECK(storage.load_str_state("vin_txn", out) == S::Present);
        CHECK(out == marker);
        check_script_consumed();
    }

    std::cout << "OK  " << checks << " NVS adapter checks passed\n";
    return 0;
}
