// Compiles the actual extracted handlers and outer catch boundary against locked cJSON.
// Device, vehicle, storage, RTOS and transport doubles are counters/faults, never live I/O.
#include "stack_watch.hpp"
#include "http_effect_reply.hpp"
#include "time_sync.hpp"
#include "logic/command_result.hpp"
#include "logic/command_runner.hpp"
#include "logic/config_request.hpp"
#include "logic/http_route.hpp"
#include "logic/json_syntax.hpp"
#include "json_input_validation.hpp"
#include "logic/key_rotation.hpp"
#include "logic/vin_transition.hpp"
#include "logic/vin.hpp"
#include "logic/wifi_credentials.hpp"
#include "logic/wifi_rollback.hpp"
#include "logic/mqtt_uri.hpp"
#include "logic/syslog_policy.hpp"
#include "logic/crashinfo.hpp"
#include "logic/ota_contract.hpp"
#include "logic/http_body.hpp"
#include "logic/mcp.hpp"
#include "logic/nvs_contract.hpp"
#include "logic/config_store.hpp"
#include "logic/health_gate.hpp"
#include "ota_recovery_memory.hpp"
#include "logic/heap_watchdog.hpp"
#include <cJSON.h>
#include <atomic>
#include <array>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <stdexcept>
#include <iostream>
#include <utility>

static int checks;
static bool runner_reply_enabled, runner_success;
static tk::CommandNoOp runner_noop = tk::CommandNoOp::None;
static std::string runner_error;
static bool throw_confirmation;
static bool allocation_fault_armed;
static int allocation_fault_index, effect_allocations;
#define CHECK(x) do { ++checks; if (!(x)) { std::cerr << "FAIL " << __LINE__ << ": " << #x << '\n'; std::exit(1); } } while (0)
// Passive own-task SDK I/O only: the real stack_watch.cpp owns encoding/CAS/minimum logic.
// The host stub ABI is UBaseType_t=unsigned, TaskHandle_t=void*; no SDK/target ABI is claimed.
static unsigned f135_hwm_queries = 0;
extern "C" unsigned uxTaskGetStackHighWaterMark(void* task) {
    CHECK(task == nullptr); ++f135_hwm_queries; return 4096;
}
using esp_err_t = int;
constexpr int ESP_OK=0, ESP_FAIL=-1, ESP_ERR_NOT_FOUND=-2;
static constexpr char TAG[]="offline-effect-adapter";
static int fake_http_server;
struct httpd_req_t { const char* uri{"/offline"}; size_t content_len{}; const char* input{"{}"}; void* handle{&fake_http_server}; };
#include "ota_status.generated.hpp"
#include "config_commit_owner.generated.hpp"
#include "effect_reply_context.generated.hpp"
using Handler = esp_err_t(*)(GuardedReq);
static Handler selected;
static bool fail_json, throw_error, throw_remove, throw_effect, save_ok, start_ok, ntp_synced;
static bool fail_json_after_effect, guard_ok, key_refused, require_config_owner;
static int effects, saves, removes, restarts, confirms, clock_calls, vin_transaction_entries, identity_guard_seals;
static int transport_calls, fail_transport, response_attempts, response_status, response_ends;
static BrowserClockStatus clock_status;
static bool updating;
static int check_starts, update_starts, query_read_error;
static int immediate_check_starts, deferred_check_starts;
static void* deferred_check_server;
static unsigned last_ota_pr;
static tk::OtaStartResult ota_result;
static tk::OtaChannel upload_channel=tk::OtaChannel::Release;
static std::string upload_content_type,upload_transfer_encoding;
static OtaStatus ota_payload{};
static unsigned upload_starts=0,body_retirements=0;
static std::string query;
static char wire[4096]; static size_t wire_size;
static tk::KeyRotationResult rotation;
static tk::VinTransitionApply vin_result;
static std::string previous_key_id;
static void* gate_malloc(size_t n) {
    if (allocation_fault_armed && ++effect_allocations==allocation_fault_index) return nullptr;
    return fail_json ? nullptr : std::malloc(n);
}
static void gate_free(void* p) { std::free(p); }
static void effect_done() {
    ++effects; allocation_fault_armed=true;
    if (throw_effect) throw std::bad_alloc();
    if (fail_json_after_effect) fail_json=true;
}
template<typename... Args> void offline_log(Args...) noexcept {}
#define ESP_LOGI(...) offline_log(__VA_ARGS__)
#define ESP_LOGW(...) offline_log(__VA_ARGS__)
#define ESP_LOGE(...) offline_log(__VA_ARGS__)
#define CONFIG_TESLA_MQTT_USERNAME ""
#define CONFIG_TESLA_MQTT_PASSWORD ""
#define CONFIG_IDF_TARGET "esp32"
struct esp_app_desc_t { char project_name[32]{"tesla-key-esp32"}; uint8_t app_elf_sha256[32]{}; };
static const esp_app_desc_t* esp_app_get_description() { static const esp_app_desc_t description; return &description; }
static uint32_t esp_random() { static uint32_t calls=0; return ++calls; }
#define pdMS_TO_TICKS(x) (x)
constexpr int SHUT_RD=0;
static int one_tick_delays = 0;
static void vTaskDelay(int ticks) noexcept { if (ticks == 1) ++one_tick_delays; }
static void esp_restart();
static int httpd_req_to_sockfd(httpd_req_t*) noexcept { return 0; }
static int shutdown(int,int) noexcept { ++body_retirements; return 0; }
static tk::OtaIdentityOperationGate s_operation_gate;
// This reply-effect fixture has no previous OTA operation. Keep the complete generated
// production query; config spies and the OTA application family cover non-null traversal.
struct EffectReferenceJob {};
struct EffectReferenceCoordinator {
    bool can_reclaim() const noexcept { return false; }
};
struct EffectReferenceOperation {
    std::atomic<bool> coordinator_done{false};
    EffectReferenceCoordinator coordinator;
    EffectReferenceJob job;
};
static const std::atomic<EffectReferenceOperation*> s_operation{nullptr};
struct EffectReferenceSlot {
    bool owns(const EffectReferenceJob&) const noexcept { return false; }
};
static EffectReferenceSlot s_network_slot;
enum esp_ota_img_states_t : uint32_t { ESP_OTA_IMG_NEW, ESP_OTA_IMG_PENDING_VERIFY,
    ESP_OTA_IMG_VALID, ESP_OTA_IMG_INVALID, ESP_OTA_IMG_ABORTED, ESP_OTA_IMG_UNDEFINED=UINT32_MAX };
struct esp_partition_t {};
#include "crash_diag_owner.generated.hpp"
static tk::CrashEraseResult crash_erase_result;
static tk::CoredumpOpenResult crash_open_result;
static bool crash_owned, crash_dismissed;
static int crash_erase_calls, crash_read_calls, fail_crash_read, throw_crash_read;
static constexpr uint32_t crash_bytes=1200;
namespace tk {
CoredumpLease::CoredumpLease() noexcept : held_(!crash_owned) { if (held_) crash_owned=true; }
CoredumpLease::~CoredumpLease() { if (held_) crash_owned=false; }
CoredumpOpenResult diag_crash_open_dump(const CoredumpLease& lease,bool,CoredumpDownload& out) {
    out={};
    if (!lease.held()) return CoredumpOpenResult::Busy;
    if (crash_open_result==CoredumpOpenResult::Ready) {
        static esp_partition_t partition;
        out={&partition,crash_bytes};
    }
    return crash_open_result;
}
CrashEraseResult diag_crash_erase(bool dismiss,EffectReplyState& state) noexcept {
    ++crash_erase_calls;
    if (crash_owned || crash_erase_result==CrashEraseResult::Busy) return CrashEraseResult::Busy;
    if (crash_erase_result!=CrashEraseResult::Absent) {
        state.attempting(RequestEffect::CoredumpErase);
        try { effect_done(); } catch (...) { return CrashEraseResult::Unconfirmed; }
    }
    if (crash_erase_permits_dismiss(crash_erase_result)) {
        if (dismiss) crash_dismissed=true;
        state.succeeded();
    }
    return crash_erase_result;
}
}
static esp_err_t esp_partition_read(const esp_partition_t* partition,size_t offset,void* data,size_t bytes) {
    CHECK(partition && crash_owned && bytes<=256 && offset<=crash_bytes && bytes<=crash_bytes-offset);
    ++crash_read_calls;
    if (crash_read_calls==throw_crash_read) throw std::bad_alloc();
    if (crash_read_calls==fail_crash_read) return ESP_FAIL;
    std::memset(data,0x5a,bytes); return ESP_OK;
}

static esp_ota_img_states_t image_state;
static bool image_query_failure;
static int image_queries;
static bool runtime_ready=true, host_synced=true;
static unsigned host_resets;
static size_t commit_heap=4096, recovery_required=4096;
namespace tk {
std::size_t ota_recovery_required_bytes(OtaRecoveryUse use) noexcept {
    return use==OtaRecoveryUse::ImageConfirmation ? recovery_required : 0;
}
}
constexpr int MALLOC_CAP_8BIT=1, MALLOC_CAP_INTERNAL=2;
static const esp_partition_t* esp_ota_get_running_partition() { static esp_partition_t p; return &p; }
static int esp_ota_get_state_partition(const esp_partition_t*,esp_ota_img_states_t* out) { ++image_queries; if (image_query_failure) return ESP_FAIL; *out=image_state; return ESP_OK; }
static bool runtime_admission_vehicle_ready() { return runtime_ready; }
namespace tk { using ::runtime_admission_vehicle_ready; }
static bool ble_host_synced() { return host_synced; }
static unsigned ble_host_reset_count() { return host_resets; }
static size_t heap_caps_get_largest_free_block(int caps) { CHECK(caps==(MALLOC_CAP_8BIT|MALLOC_CAP_INTERNAL)); return commit_heap; }
static int esp_ota_mark_app_valid_cancel_rollback() {
    ++confirms; image_state=ESP_OTA_IMG_VALID;
    if (throw_confirmation) throw std::bad_alloc();
    return ESP_OK;
}
// This fixture observes config reply effects; actual cache/admission methods are tested separately.
static tk::OtaVerificationState ota_refresh_verification_cache() noexcept { return tk::OtaVerificationState::Unknown; }
#include "config_commit_runtime.generated.hpp"
static void esp_restart() {
    if (require_config_owner) CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::ConfigRestart);
    ++restarts;
}
static int transport_operation() {
    if (++transport_calls != fail_transport) return ESP_OK;
    return -7;
}
static int httpd_resp_set_status(httpd_req_t*,const char* status) {
    ++response_attempts; response_status=std::atoi(status); return transport_operation();
}
static int httpd_resp_set_type(httpd_req_t*,const char*) { return transport_operation(); }
static int httpd_resp_set_hdr(httpd_req_t*,const char*,const char*) { return transport_operation(); }
static int httpd_resp_send_chunk(httpd_req_t*,const char* body,size_t size) {
    CHECK(!body || size); if (!body) ++response_ends;
    CHECK(wire_size+size<sizeof(wire));
    const int result=transport_operation();
    if (result && size>1) size/=2;
    if (body) std::memcpy(wire+wire_size,body,size);
    wire_size+=size; wire[wire_size]='\0'; return result;
}
static int httpd_resp_sendstr(httpd_req_t* req,const char* body) { return httpd_resp_send_chunk(req,body,std::strlen(body)); }
static constexpr size_t kQueryBufBytes=128;
static int validate_query_string(httpd_req_t*) { return 0; }
static bool query_param_is(httpd_req_t*,const char*,const char*) { return true; }
bool clock_synced_via_ntp() noexcept { return ntp_synced; }
int64_t clock_plausibility_ceiling() noexcept { return tk::clock_jan1_seconds(2036); }
BrowserClockResult apply_browser_clock_sample(tk::ClockSample) noexcept {
    ++clock_calls;
    if (clock_status==BrowserClockStatus::Applied || clock_status==BrowserClockStatus::SetFailed) {
        try { effect_done(); } catch (...) { return {BrowserClockStatus::SetFailed, 0}; }
    }
    return {clock_status, 1800000000};
}
BrowserClockResult apply_browser_clock(double) noexcept { return apply_browser_clock_sample({}); }
static size_t httpd_req_get_url_query_len(httpd_req_t*) { return query.size(); }
static size_t httpd_req_get_hdr_value_len(httpd_req_t*,const char*) { return upload_transfer_encoding.size(); }
static int httpd_req_get_hdr_value_str(httpd_req_t*,const char*,char* out,size_t n) {
    if (upload_content_type.empty()||upload_content_type.size()>=n) return ESP_FAIL;
    std::snprintf(out,n,"%s",upload_content_type.c_str()); return ESP_OK;
}
static int httpd_req_get_url_query_str(httpd_req_t*,char* out,size_t size) {
    if (query_read_error) return query_read_error;
    if (query.empty()) return ESP_ERR_NOT_FOUND;
    if (query.size()>=size) return -3;
    std::snprintf(out,size,"%s",query.c_str()); return 0;
}
static bool ota_is_updating() { return updating; }
[[maybe_unused]] static tk::OtaStartResult ota_check_start(unsigned pr) { ++immediate_check_starts; ++check_starts; last_ota_pr=pr; if (ota_result==tk::OtaStartResult::Started) effect_done(); return ota_result; }
[[maybe_unused]] static tk::OtaStartResult ota_check_start_after_http(unsigned pr, void* server) { ++deferred_check_starts; deferred_check_server=server; ++check_starts; last_ota_pr=pr; if (ota_result==tk::OtaStartResult::Started) effect_done(); return ota_result; }
static tk::OtaStartResult ota_start(unsigned pr,std::string_view offer) { CHECK(tk::ota_offer_id_valid(offer)); ++update_starts; last_ota_pr=pr; if (ota_result==tk::OtaStartResult::Started) effect_done(); return ota_result; }
static void ota_set_channel(tk::OtaChannel) { effect_done(); }
static tk::OtaChannel ota_get_channel() { return upload_channel; }
static OtaStatus ota_get_status() { return ota_payload; }
static bool ota_is_busy() { return updating; }
static tk::OtaVerificationState ota_cached_verification_state() { return tk::OtaVerificationState::Stable; }
static tk::OtaStartResult ota_upload_start(httpd_req_t*,bool& handed) noexcept {
    ++upload_starts; handed=ota_result==tk::OtaStartResult::Started; return ota_result;
}
struct OtaIdentityMutationGuard {
    explicit OtaIdentityMutationGuard(tk::IdentityMutationEntry) {}
    explicit operator bool() const { return guard_ok; }
    void seal() noexcept { if (guard_ok) ++identity_guard_seals; }
};
struct NvsStorageAdapter {
    bool save_str(const char*,const std::string&) { ++saves; return save_ok; }
    bool remove(const char*) { ++removes; if (throw_remove) throw std::bad_alloc(); return save_ok; }
};
static NvsStorageAdapter config_store;
static NvsStorageAdapter* g_config=&config_store;
static tk::ConfigBlob stored, captured_cfg;
static int mqtt_probes, config_loads;
static bool config_readable;
static bool wifi_ever_up_stub = false;
static int ota_update_busy_remaining = 0;
// Parser classification is a platform seam here; the shipped handlers own admission ordering.
static tk::ConfigSubmissionStatus submitted_status;
namespace tk {
static bool wifi_credentials_proven(const ConfigBlob& cfg) {
    return wifi_ever_up_stub && wifi_credentials_match(cfg, "net-b", "pass-b-123");
}
static bool cfg_load_for_update(NvsStorageAdapter&,ConfigBlob& cfg) { ++config_loads; if (!config_readable) return false; cfg=stored; return true; }
static bool cfg_save(NvsStorageAdapter&,const ConfigBlob& cfg) {
    if (require_config_owner) CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::ConfigRestart);
    captured_cfg=cfg; ++saves; effect_done(); return save_ok;
}
enum class ConfigUpdateResult : uint8_t { Saved, Busy, Error };
static ConfigUpdateResult cfg_update_ota_channel(NvsStorageAdapter& store,uint8_t ota_channel,bool (*wifi_proven_fn)(const ConfigBlob&)) {
    if (ota_update_busy_remaining > 0) { --ota_update_busy_remaining; return ConfigUpdateResult::Busy; }
    ConfigBlob loaded;
    if (!cfg_load_for_update(store, loaded)) return ConfigUpdateResult::Error;
    loaded.ota_channel = ota_channel;
    loaded.has_ota = true;
    if (wifi_proven_fn) (void)clear_proven_wifi_trial(loaded, wifi_proven_fn(loaded), false);
    return cfg_save(store, loaded) ? ConfigUpdateResult::Saved : ConfigUpdateResult::Error;
}
}
static bool strict_vin_plausibility = false;
static bool scan_ok = true;
struct VehicleController {
    struct KeyGenerationResult { tk::KeyRotationResult rotation; bool key_probe_failed{},existing_key_refused{},transition_blocked{}; };
    struct NewVehicleResetResult { tk::VinTransitionApply state; };
    bool ble_scan(int = 12000) { return runtime_ready && scan_ok; }
    static bool vin_is_plausible(const std::string& v) { return !strict_vin_plausibility || tk::vin_is_plausible(v); }
    const std::string& vin() const {
        static const std::string configured="TESTVIN0000000001"; return configured;
    }
    KeyGenerationResult generate_key_result(bool) {
        if (key_refused) return {rotation,false,true,false};
        effect_done(); return {rotation};
    }
    template<typename Stage> NewVehicleResetResult reset_for_new_vehicle(Stage stage) {
        ++vin_transaction_entries;
        // Model the platform transaction only; the compiled handler owns every result branch.
        if (vin_result==tk::VinTransitionApply::IdentityUnverified ||
            vin_result==tk::VinTransitionApply::IdentityRecoveryPending) {
            // Actual transaction returns before the stage callback and all identity writes.
            if (fail_json_after_effect) fail_json=true; // fault the refusal response only
            return {vin_result};
        }
        if (!stage(previous_key_id)) return {tk::VinTransitionApply::StageFailed};
        effect_done(); return {vin_result};
    }
    std::string last_command_error() { if (throw_error) throw std::bad_alloc(); return runner_reply_enabled ? runner_error : "offline refusal"; }
};
static VehicleController vehicle;
static VehicleController* g_vehicle=&vehicle;
static bool execute_vehicle_command(VehicleController&,tk::CmdKind,const int*,const bool*,tk::CommandNoOp* no_op) { if(no_op)*no_op=runner_noop;effect_done(); return runner_reply_enabled ? runner_success : start_ok; }
static const char* api_command_name="charge_start";
static const char* api_path_vin="TESTVIN0000000001";
static const char* api_body=nullptr;
static bool parse_uri(const char*,char* vin,size_t nv,char* cmd,size_t nc) { std::snprintf(vin,nv,"%s",api_path_vin); std::snprintf(cmd,nc,"%s",api_command_name); return true; }
static bool json_int_arg(const cJSON*,const tk::CmdArg&,int&,const char*&) { return true; }
static tk::BodyReadResult read_body_result(httpd_req_t*) {
    if (!api_body) return {nullptr,tk::BodyReadStatus::Empty};
    char* data=static_cast<char*>(std::malloc(std::strlen(api_body)+1));
    CHECK(data); std::strcpy(data,api_body);
    return {data,tk::BodyReadStatus::Ok};
}
static tk::JsonOwner vehicle_state_result_() { return tk::JsonBuilder().finish(); }
static std::string last_mqtt_probe_uri, last_mqtt_probe_user, last_mqtt_probe_pass;
static tk::MqttProbeResult mqtt_probe_broker(std::string uri, std::string user = {}, std::string pass = {}) {
    ++mqtt_probes;
    last_mqtt_probe_uri = std::move(uri);
    last_mqtt_probe_user = std::move(user);
    last_mqtt_probe_pass = std::move(pass);
    return tk::MqttProbeResult::Ok;
}
struct ParsedJsonBody {
    tk::JsonOwner json;
    tk::ConfigSubmissionStatus status{tk::ConfigSubmissionStatus::Ready};
    explicit operator bool() const { return json!=nullptr; }
};
static ParsedJsonBody parse_json_object_body_(httpd_req_t* req) {
    if (submitted_status != tk::ConfigSubmissionStatus::Ready) return {tk::JsonOwner{}, submitted_status};
    return {tk::json_owner(cJSON_Parse(req->input)), tk::ConfigSubmissionStatus::Ready};
}
static const char* required_string_(const cJSON* object,const char* key) { const auto* j=cJSON_GetObjectItemCaseSensitive(object,key); return cJSON_IsString(j)?j->valuestring:nullptr; }
static bool optional_string_(const cJSON* object, const char* key, std::string& out) {
    const auto* j = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!j) { out.clear(); return true; }
    if (!cJSON_IsString(j) || !j->valuestring) return false;
    out = j->valuestring;
    return true;
}
static tk::ConfigStringSubmission parse_string_submission_(httpd_req_t* req,const char* key) {
    if (submitted_status != tk::ConfigSubmissionStatus::Ready) return {submitted_status,{}};
    const auto parsed=parse_json_object_body_(req); const auto* value=required_string_(parsed.json.get(),key);
    return {tk::ConfigSubmissionStatus::Ready,value?value:""};
}
esp_err_t send_json(httpd_req_t*,int,cJSON*);
cJSON* make_response(bool,const char*,const char*,const char*,const char* = nullptr);
static int send_config_body_error_(httpd_req_t* req,const char* command,const ParsedJsonBody& body) {
    return send_json(req, tk::config_submission_http_status(body.status),
                     make_response(false, command, "", tk::config_submission_reason(body.status)));
}
static int send_config_unreadable_(httpd_req_t*,const char*,const char* = "") { return -4; }
static esp_err_t send_rpc_error_(httpd_req_t* req,const tk::mcp_json::RpcId& id,int code,const char* reason) { return send_json(req,200,tk::mcp_json::build_error_envelope(id,code,reason).release()); }
static esp_err_t send_rpc_result_(httpd_req_t* req,const tk::mcp_json::RpcId& id,tk::JsonOwner result) { return send_json(req,200,tk::mcp_json::build_result_envelope(id,std::move(result)).release()); }
static esp_err_t handle_all_dispatch(GuardedReq rq) { return selected(rq); }
#include "effect_reply_adapters.generated.hpp"

static void reset(Handler handler) {
    ota_payload={};
    upload_channel=tk::OtaChannel::Release; upload_content_type="application/octet-stream";
    upload_transfer_encoding.clear(); upload_starts=body_retirements=0;
    runner_reply_enabled=false; runner_success=false; runner_error.clear(); runner_noop=tk::CommandNoOp::None;
    CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
    crash_erase_result=tk::CrashEraseResult::Erased; crash_open_result=tk::CoredumpOpenResult::Ready;
    crash_owned=false; crash_dismissed=false; crash_erase_calls=0; crash_read_calls=0;
    fail_crash_read=0; throw_crash_read=0;
    require_config_owner=handler==handle_set_wifi||handler==handle_set_mqtt||handler==handle_set_syslog;
    image_state=ESP_OTA_IMG_VALID; image_query_failure=false; image_queries=0; runtime_ready=true; host_synced=true; host_resets=0; commit_heap=4096; recovery_required=4096;
    throw_confirmation=false; allocation_fault_armed=false; allocation_fault_index=0; effect_allocations=0;
    clock_status=BrowserClockStatus::Applied; updating=false; check_starts=0; update_starts=0; last_ota_pr=0;
    immediate_check_starts=deferred_check_starts=0; deferred_check_server=nullptr;
    ota_result=tk::OtaStartResult::Started;
    query="ms=1800000000000&offer=123456789abcdef000000001"; query_read_error=0;
    api_command_name="charge_start"; api_body=nullptr; api_path_vin="TESTVIN0000000001";
    selected=handler; fail_json=false; throw_error=false; throw_remove=false; throw_effect=false;
    fail_json_after_effect=false; save_ok=true; start_ok=true; ntp_synced=true; guard_ok=true;
    key_refused=false; effects=0; saves=0; removes=0; restarts=0; confirms=0; vin_transaction_entries=0; identity_guard_seals=0;
    clock_calls=0; transport_calls=0; fail_transport=0;
    response_attempts=0; response_status=0; response_ends=0; wire_size=0; wire[0]='\0';
    rotation=tk::KeyRotationResult::Complete; vin_result=tk::VinTransitionApply::Complete;
    config_loads=0; config_readable=true; submitted_status=tk::ConfigSubmissionStatus::Ready;
    wifi_ever_up_stub=false; ota_update_busy_remaining=0;
    captured_cfg={}; mqtt_probes=0; stored={}; stored.vin="OLDVIN00000000001"; previous_key_id.clear();
    strict_vin_plausibility=false;
}
static tk::JsonOwner reply_json() { fail_json=false; allocation_fault_armed=false; return tk::json_owner(cJSON_Parse(wire)); }
static const cJSON* payload(const tk::JsonOwner& j) {
    const auto* p=cJSON_GetObjectItemCaseSensitive(j.get(),"response"); return p?p:j.get();
}
static void check_outcome(const char* outcome,bool success) {
    CHECK(response_status==200); CHECK(response_attempts==1); const auto json=reply_json(); CHECK(json);
    const auto* value=payload(json); const auto* text=cJSON_GetObjectItemCaseSensitive(value,"outcome");
    CHECK(cJSON_IsString(text)); CHECK(std::strcmp(text->valuestring,outcome)==0);
    CHECK(bool(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(value,"result")))==success);
}
static esp_err_t mcp_command(GuardedReq rq) {
    auto request=tk::json_owner(cJSON_Parse("{\"params\":{\"name\":\"charge_start\"}}"));
    tk::mcp_json::RpcId id; id.kind=tk::mcp_json::RpcIdKind::Number; id.number=-9007199254740991LL;
    return handle_tools_call_(rq,id,std::move(request));
}
static esp_err_t shell_standard_fault_before_effect(GuardedReq) { throw std::bad_alloc(); }
static esp_err_t shell_unknown_fault_before_effect(GuardedReq) { throw 17; }
// Explicit shell fault after the real handler's single complete response. IDF C calls do not throw.
static esp_err_t shell_throw_after_reply(GuardedReq rq) {
    (void)handle_command(rq);
    throw std::bad_alloc();
}
// Copies of the real one-word wrapper and the outer catch must share the same request state.
static esp_err_t shared_context_fault(GuardedReq rq) {
    const GuardedReq forwarded=rq;
    CHECK(forwarded.req()==rq.req()); CHECK(forwarded.reply()==rq.reply());
    CHECK(rq.reply()==&rq.context->reply);
    forwarded.reply()->state.succeeded();
    throw std::bad_alloc();
}
static_assert(sizeof(GuardedReq)==sizeof(void*), "actual wrapper remains one pointer");
static_assert(noexcept(std::declval<GuardedReq>().req()) &&
              noexcept(std::declval<GuardedReq>().reply()), "actual getters are nothrow");
static int observed_effect_bits;
static esp_err_t observe_wifi_reply(GuardedReq rq) {
    const auto result=handle_set_wifi(rq);
    observed_effect_bits=rq.reply()->state.possible_effects;
    return result;
}
static esp_err_t mcp_named_command(GuardedReq rq) {
    char input[96];
    const int count=std::snprintf(input,sizeof(input),"{\"params\":{\"name\":\"%s\"}}",api_command_name);
    CHECK(count>=0 && static_cast<size_t>(count)<sizeof(input));
    auto request=tk::json_owner(cJSON_Parse(input));
    tk::mcp_json::RpcId id; id.kind=tk::mcp_json::RpcIdKind::Number; id.number=1;
    return handle_tools_call_(rq,id,std::move(request));
}

static void test_nominal_charge_reply_adapters() {
    using Policy=tk::CommandOutcomePolicy;
    struct Case { Policy policy; const char* reason; bool expected; };
    const Case cases[]={{Policy::ChargeStart,"is_charging",true},
        {Policy::ChargeStart,"Infotainment action failed: complete",true},
        {Policy::ChargeStop,"Infotainment action failed: not_charging",true},
        {Policy::ChargeStart,"not_charging",false},{Policy::ChargeStop,"complete",false},
        {Policy::AlreadySetOnly,"Infotainment action failed: complete",false},
        {Policy::ChargeStart,"requested",false},{Policy::ChargeStart,"complete_suffix",false}};
    for (const auto& sample:cases) for (bool authenticated:{false,true}) for (bool has_counter:{false,true}) {
        tk::CommandRunner runner;
        runner.vcsec_session().set_established({1},10,1000);
        runner.info_session().set_established({2},20,1000);
        tk::BleUuid uuid={0x41,0x42,0x43,0x44};
        unsigned calls=0;bool result=false;std::string error;tk::CommandNoOp no_op=tk::CommandNoOp::None;
        const auto id=runner.enqueue("Opaque label",tk::BleDomain::Infotainment,tk::WakePolicy::WakeIfNeeded,
            20000,1000,uuid,[&](bool ok,const std::string& err,tk::CommandFailureInfo info){++calls;result=ok;error=err;no_op=info.no_op;});
        CHECK(runner.set_command_effect(id,tk::CommandEffect::Mutating,sample.policy));
        CHECK(runner.tick(1000,true,true)==tk::TxAction::SendCommandPayload);
        runner.notify_tx_complete(tk::TxAction::SendCommandPayload,1010);
        CHECK(runner.handle_response(tk::BleDomain::Infotainment,uuid.data(),uuid.size(),has_counter,100,
                                     false,sample.reason,authenticated).routed);
        const bool expected=authenticated && has_counter && sample.expected;
        CHECK(calls==1 && result==expected);
        for (auto handler:{handle_command,mcp_named_command}) {
            reset(handler);runner_reply_enabled=true;runner_success=result;runner_error=error;runner_noop=no_op;
            api_command_name=sample.policy==Policy::ChargeStop?"charge_stop":"charge_start";
            httpd_req_t request;
            CHECK(handle_all(&request)==ESP_OK && effects==1);
            const auto json=reply_json();CHECK(json);
            if (handler==handle_command) {
                CHECK(response_status==(expected?200:502));
                const auto* response=cJSON_GetObjectItemCaseSensitive(json.get(),"response");CHECK(response);
                CHECK(bool(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(response,"result")))==expected);
                const auto* reason=cJSON_GetObjectItemCaseSensitive(response,"reason");CHECK(cJSON_IsString(reason));
                CHECK(std::strcmp(reason->valuestring,expected?tk::command_noop_text(no_op):error.c_str())==0);
                const auto* noop=cJSON_GetObjectItemCaseSensitive(response,"noop");
                CHECK(expected ? cJSON_IsString(noop) && std::strcmp(noop->valuestring,tk::command_noop_code(no_op))==0 : noop==nullptr);
            } else {
                CHECK(response_status==200);
                const auto* response=cJSON_GetObjectItemCaseSensitive(json.get(),"result");CHECK(response);
                CHECK(bool(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(response,"isError")))==!expected);
                const auto* content=cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(response,"content"),0);CHECK(content);
                const auto* text=cJSON_GetObjectItemCaseSensitive(content,"text");CHECK(cJSON_IsString(text));
                CHECK(std::strcmp(text->valuestring,expected?tk::command_noop_text(no_op):error.c_str())==0);
                const auto* structured=cJSON_GetObjectItemCaseSensitive(response,"structuredContent");
                const auto* noop=cJSON_GetObjectItemCaseSensitive(structured,"noop");
                CHECK(expected ? cJSON_IsString(noop) && std::strcmp(noop->valuestring,tk::command_noop_code(no_op))==0 : noop==nullptr);
            }
        }
    }
    // Raw "already_set" with !ok must keep REST 502 and MCP isError=true in parity.
    for (const auto no_op_state : {tk::CommandNoOp::None, tk::CommandNoOp::AlreadySet}) {
        for (auto handler : {handle_command, mcp_named_command}) {
            reset(handler);
            runner_reply_enabled=true; runner_success=false; runner_error="already_set"; runner_noop=no_op_state;
            api_command_name="charge_start";
            httpd_req_t request;
            CHECK(handle_all(&request)==ESP_OK && effects==1);
            const auto json=reply_json(); CHECK(json);
            if (handler==handle_command) {
                CHECK(response_status==502);
                const auto* response=cJSON_GetObjectItemCaseSensitive(json.get(),"response"); CHECK(response);
                CHECK(!cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(response,"result")));
                const auto* reason=cJSON_GetObjectItemCaseSensitive(response,"reason"); CHECK(cJSON_IsString(reason));
                CHECK(std::strcmp(reason->valuestring,tk::uncertain_command_reason())==0);
                CHECK(cJSON_GetObjectItemCaseSensitive(response,"noop")==nullptr);
            } else {
                CHECK(response_status==200);
                const auto* response=cJSON_GetObjectItemCaseSensitive(json.get(),"result"); CHECK(response);
                CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(response,"isError")));
                const auto* content=cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(response,"content"),0); CHECK(content);
                const auto* text=cJSON_GetObjectItemCaseSensitive(content,"text"); CHECK(cJSON_IsString(text));
                CHECK(std::strcmp(text->valuestring,tk::uncertain_command_reason())==0);
                CHECK(cJSON_GetObjectItemCaseSensitive(response,"structuredContent")==nullptr);
            }
        }
    }
}

int main() {
    CHECK(!tk::stack_watch_min_free_bytes(tk::StackWatch::Httpd).has_value());
    cJSON_Hooks hooks{gate_malloc,gate_free}; cJSON_InitHooks(&hooks);
    // Serialize the actual typed upload snapshot through the shipped HTTP status handler.
    for(bool upload:{false,true}){
        reset(handle_ota_status);
        ota_payload={};ota_payload.state=OtaState::Downloading;ota_payload.progress=37;
        std::snprintf(ota_payload.message.data(),ota_payload.message.size(),"uploading");
        std::snprintf(ota_payload.available.data(),ota_payload.available.size(),"%s",upload?"":"1.6.4");
        std::snprintf(ota_payload.current.data(),ota_payload.current.size(),"1.6.3");
        ota_payload.update_available=!upload;ota_payload.upload=upload;ota_payload.channel=tk::OtaChannel::Dev;
        ota_payload.has_target_elf_sha256=true;
        for(size_t i=0;i<ota_payload.target_elf_sha256.size();++i) ota_payload.target_elf_sha256[i]=static_cast<uint8_t>(0x10+i);
        httpd_req_t req;
        CHECK(handle_all(&req)==ESP_OK);
        const auto json=reply_json();CHECK(json);
        CHECK(bool(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json.get(),"upload")))==upload);
        const auto* available=cJSON_GetObjectItemCaseSensitive(json.get(),"available");
        CHECK(cJSON_IsString(available)&&std::strcmp(available->valuestring,upload?"":"1.6.4")==0);
        const auto* target_elf=cJSON_GetObjectItemCaseSensitive(json.get(),"target_elf_sha256");
        if(upload) CHECK(target_elf==nullptr);
        else CHECK(cJSON_IsString(target_elf)&&std::strlen(target_elf->valuestring)==64);
        CHECK(cJSON_GetObjectItemCaseSensitive(json.get(),"pr")==nullptr);
    }
    // [#516 #5] POST /scan propagates BLE scan admission/start outcome to HTTP 200 vs 503.
    {
        reset(handle_scan); scan_ok=true; runtime_ready=true;
        httpd_req_t req;
        CHECK(handle_all(&req)==ESP_OK && (response_status?response_status:200)==200);
        const auto ok_json=reply_json(); CHECK(ok_json);
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ok_json.get(),"result")));

        reset(handle_scan); scan_ok=false; runtime_ready=true;
        CHECK(handle_all(&req)==ESP_OK && response_status==503);
        const auto busy_json=reply_json(); CHECK(busy_json);
        CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(busy_json.get(),"result")));
        const auto* reason=cJSON_GetObjectItemCaseSensitive(busy_json.get(),"reason");
        CHECK(cJSON_IsString(reason)&&std::strstr(reason->valuestring,"BLE scan")!=nullptr);

        reset(handle_scan); scan_ok=false; runtime_ready=false;
        CHECK(handle_all(&req)==ESP_OK && response_status==503);
        const auto unavail_json=reply_json(); CHECK(unavail_json);
        CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(unavail_json.get(),"result")));
        reason=cJSON_GetObjectItemCaseSensitive(unavail_json.get(),"reason");
        CHECK(cJSON_IsString(reason)&&std::strcmp(reason->valuestring,"vehicle runtime unavailable")==0);
        runtime_ready=true; scan_ok=true;
    }
    reset(handle_ota_status);ota_payload.upload=true;
    httpd_req_t empty_req;CHECK(handle_all(&empty_req)==ESP_OK);
    allocation_fault_armed=true;effect_allocations=0;allocation_fault_index=0;
    CHECK(handle_all(&empty_req)==ESP_OK);
    const int status_allocations=effect_allocations;
    for(int nth=1;nth<=status_allocations;++nth){
        reset(handle_ota_status);ota_payload.upload=true;
        allocation_fault_armed=true;allocation_fault_index=nth;
        CHECK(handle_all(&empty_req)==ESP_OK&&response_status==503);
        const auto json=reply_json();CHECK(json);
        CHECK(cJSON_GetObjectItemCaseSensitive(json.get(),"upload")==nullptr);
    }
    // Execute the actual upload admission handler and the outer request-retirement guard.
    httpd_req_t binary_request; binary_request.content_len=1024;
    reset(handle_ota_upload); query.clear();
    CHECK(handle_all(&binary_request)==ESP_OK&&response_status==403&&upload_starts==0);
    CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(reply_json().get(),"result")));
    CHECK(body_retirements==1);
    for(int scenario=0;scenario<6;++scenario){
        reset(handle_ota_upload); query.clear();upload_channel=tk::OtaChannel::Dev;
        binary_request.content_len=1024;
        if(scenario==0)binary_request.content_len=0;
        if(scenario==1)upload_content_type="multipart/form-data";
        if(scenario==2)upload_transfer_encoding="chunked";
        if(scenario==3)query="url=https://example.test/app.bin";
        if(scenario==4)binary_request.content_len=tk::kOtaUploadMaxBytes+1;
        if(scenario==5)upload_content_type.clear();
        (void)handle_all(&binary_request);
        CHECK(response_status==(scenario==4?413:400)&&upload_starts==0);
        CHECK(body_retirements==unsigned(binary_request.content_len>0));
    }
    binary_request.content_len=1024;
    for(const auto admission:{tk::OtaStartResult::Started,tk::OtaStartResult::Busy,tk::OtaStartResult::NoMemory}){
        reset(handle_ota_upload); query.clear();upload_channel=tk::OtaChannel::Dev;ota_result=admission;
        CHECK(handle_all(&binary_request)==ESP_OK&&upload_starts==1);
        CHECK(body_retirements==unsigned(admission!=tk::OtaStartResult::Started));
        if(admission==tk::OtaStartResult::Started)CHECK(response_attempts==0&&wire_size==0);
        else CHECK(response_status==tk::ota_start_http_status(admission));
    }
    // Execute the shipped HTTP handler: it must reserve a deferred check using the copied
    // server handle, rather than sample admission while this request still owns SDK scratch.
    reset(handle_ota_check); ntp_synced=true;
    httpd_req_t metadata_request;
    CHECK(handle_all(&metadata_request)==ESP_OK && response_status==200);
    CHECK(deferred_check_starts==1 && immediate_check_starts==0);
    CHECK(deferred_check_server==metadata_request.handle && check_starts==1);
    test_nominal_charge_reply_adapters();
    httpd_req_t req;
    for (auto handler : {shell_standard_fault_before_effect,shell_unknown_fault_before_effect}) {
        reset(handler); CHECK(handle_all(&req)==ESP_OK);
        CHECK(response_status==503 && response_attempts==1 && effects==0);
        CHECK(std::strcmp(wire,"out of memory")==0);
    }
    // Compile the production VIN matcher, not a permissive fixture. URI tokenization stays a
    // passive platform seam; these handler cases prove refusal before command dispatch.
    CHECK(request_vin_matches("TESTVIN0000000001"));
    for (const char* vin : {"testvin0000000001", "TestVIN0000000001", "OTHERVIN000000001", "", static_cast<const char*>(nullptr)}) {
        CHECK(!request_vin_matches(vin));
    }
    g_vehicle=nullptr;
    CHECK(!request_vin_matches("TESTVIN0000000001"));
    g_vehicle=&vehicle;
    for (const char* vin : {"testvin0000000001", "TestVIN0000000001", "OTHERVIN000000001", ""}) {
        reset(handle_command); api_path_vin=vin;
        CHECK(handle_all(&req)==ESP_OK); CHECK(response_status==404); CHECK(effects==0);
    }
    reset(handle_command);
    CHECK(handle_all(&req)==ESP_OK); CHECK(response_status==200); CHECK(effects==1);
    for (const char* body : {static_cast<const char*>(nullptr), "{}", "{\"start_minutes\":1380}",
                             "{\"enable\":null}", "{\"enable\":0}", "{\"enable\":\"false\"}"}) {
        reset(handle_command); api_command_name="set_scheduled_charging"; api_body=body;
        req.content_len=body?static_cast<int>(std::strlen(body)):0;
        CHECK(handle_all(&req)==ESP_OK); CHECK(response_status==400); CHECK(effects==0);
        CHECK(std::strstr(wire,"enable"));
    }
    for (const char* body : {"{\"enable\":true}", "{\"enable\":false}"}) {
        reset(handle_command); api_command_name="set_scheduled_charging"; api_body=body;
        req.content_len=body?static_cast<int>(std::strlen(body)):0;
        CHECK(handle_all(&req)==ESP_OK); CHECK(effects==1);
        const auto json=reply_json(); CHECK(json);
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload(json),"result")));
    }
    // Body-bearing requests first set Connection: close. Failure there must prevent dispatch;
    // later failures must stop after the effect without starting another response.
    for (int failure=1; failure<=4; ++failure) {
        reset(handle_command); api_command_name="set_scheduled_charging";
        api_body="{\"enable\":true}"; req.content_len=static_cast<int>(std::strlen(api_body));
        fail_transport=failure;
        CHECK(handle_all(&req)==-7);
        CHECK(effects==int(failure>1));
        CHECK(transport_calls==failure);
        CHECK(response_attempts==int(failure>1));
    }
    req.content_len=0; // restore the shared fixture for unrelated empty-body transport tests
    for (auto owner : {tk::OtaIdentityGateState::Ota,tk::OtaIdentityGateState::IdentityMutation,
                       tk::OtaIdentityGateState::FaultRestart,tk::OtaIdentityGateState::HealthCommit,
                       tk::OtaIdentityGateState::ConfigRestart}) {
        std::string first;
        for (bool same : {false,true}) {
            reset(handle_set_wifi); stored.wifi_ssid="offline";
            CHECK(s_operation_gate.try_begin(owner));
            req.input=same?"{\"ssid\":\"offline\",\"pass\":\"\"}":"{\"ssid\":\"different\",\"pass\":\"\"}";
            CHECK(handle_all(&req)==ESP_OK); CHECK(response_status==409);
            CHECK(effects==0 && saves==0 && confirms==0 && restarts==0 && image_queries==0);
            CHECK(s_operation_gate.state()==owner); CHECK(s_operation_gate.finish(owner));
            if (first.empty()) first=wire; else CHECK(first==wire);
        }
    }
    for (uint32_t raw : {uint32_t(ESP_OTA_IMG_VALID),uint32_t(ESP_OTA_IMG_UNDEFINED),
             uint32_t(ESP_OTA_IMG_NEW),uint32_t(ESP_OTA_IMG_PENDING_VERIFY),uint32_t(ESP_OTA_IMG_INVALID),
             uint32_t(ESP_OTA_IMG_ABORTED),uint32_t(99)}) for (bool query_error : {false,true}) {
        std::string first;
        for (bool same : {false,true}) {
            reset(handle_set_wifi); stored.wifi_ssid="offline";
            image_state=static_cast<esp_ota_img_states_t>(raw); image_query_failure=query_error;
            const bool allowed=!query_error && (raw==ESP_OTA_IMG_VALID||raw==ESP_OTA_IMG_UNDEFINED);
            req.input=same?"{\"ssid\":\"offline\",\"pass\":\"\"}":"{\"ssid\":\"different\",\"pass\":\"\"}";
            CHECK(handle_all(&req)==ESP_OK); CHECK((response_status?response_status:200)==(allowed?200:409));
            CHECK(saves==int(allowed&&!same) && effects==int(allowed&&!same));
            CHECK(restarts==int(allowed&&!same) && confirms==0 && image_queries==1);
            CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
            if (first.empty()) first=wire; else CHECK(first==wire);
        }
    }
    // Actual successful-save replies consume the injected policy without undoing storage.
    for (auto handler : {handle_set_mqtt,handle_set_syslog}) {
        for (size_t observed : {size_t(12344),size_t(12345),size_t(12346)}) {
            reset(handler); image_state=ESP_OTA_IMG_PENDING_VERIFY;
            recovery_required=12345; commit_heap=observed;
            req.input=handler==handle_set_mqtt ? "{\"broker\":\"example.test:1883\"}" : "{\"server\":\"example.test:514\"}";
            const bool affordable=observed==12345 || observed==12346;
            CHECK(handle_all(&req)==ESP_OK && saves==1 && restarts==1 && confirms==int(affordable));
            const auto json=reply_json(); CHECK(json); const auto* value=payload(json);
            CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(value,"result")));
            const auto* image=cJSON_GetObjectItemCaseSensitive(value,"firmware_verification");
            CHECK(cJSON_IsString(image) && std::strcmp(image->valuestring,affordable?"confirmed":"critical_heap")==0);
            CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
        }
    }
    for (auto handler : {handle_set_mqtt,handle_set_syslog}) for (bool degraded : {false,true}) {
        for (int health=0;health<6;++health) {
            reset(handler); image_state=ESP_OTA_IMG_PENDING_VERIFY; fail_json_after_effect=degraded;
            if (health==1) runtime_ready=false;
            if (health==2) host_synced=false;
            if (health==3) host_resets=1;
            if (health==4) commit_heap=4095;
            if (health==5) image_query_failure=true;
            req.input=handler==handle_set_mqtt?"{\"broker\":\"example.test:1883\"}":"{\"server\":\"example.test:514\"}";
            CHECK(handle_all(&req)==ESP_OK); CHECK(saves==1 && restarts==1 && confirms==int(health==0));
            const auto json=reply_json(); CHECK(json); const auto* value=payload(json);
            CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(value,"result")));
            const char* codes[]={"confirmed","runtime_not_ready","host_unsynced","host_reset","critical_heap","state_unknown"};
            const auto* image=cJSON_GetObjectItemCaseSensitive(value,"firmware_verification");
            CHECK(cJSON_IsString(image) && std::strcmp(image->valuestring,codes[health])==0);
            if (health) {
                const auto* reason=cJSON_GetObjectItemCaseSensitive(value,"reason");
                CHECK(cJSON_IsString(reason) && std::strstr(reason->valuestring,"configuration saved for the next boot")!=nullptr);
            }
            CHECK(s_operation_gate.state()==tk::OtaIdentityGateState::Idle);
        }
    }
    for (auto handler : {handle_set_mqtt,handle_set_syslog}) {
        for (bool readable : {false,true}) for (auto status : {
                tk::ConfigSubmissionStatus::MissingBody, tk::ConfigSubmissionStatus::TooLarge,
                tk::ConfigSubmissionStatus::BodyNoMemory, tk::ConfigSubmissionStatus::ReceiveFailed,
                tk::ConfigSubmissionStatus::MalformedJson, tk::ConfigSubmissionStatus::JsonTooDeep,
                tk::ConfigSubmissionStatus::JsonUnsupportedNul, tk::ConfigSubmissionStatus::JsonNoMemory,
                tk::ConfigSubmissionStatus::ObjectRequired, tk::ConfigSubmissionStatus::StringFieldRequired,
                tk::ConfigSubmissionStatus::JsonTooManyValues, tk::ConfigSubmissionStatus::DuplicateJsonKey}) {
            reset(handler); config_readable=readable; submitted_status=status;
            CHECK(handle_all(&req)==ESP_OK);
            CHECK(response_status==tk::config_submission_http_status(status));
            CHECK(config_loads==0 && mqtt_probes==0 && effects==0 && saves==0 && restarts==0 && confirms==0);
            const auto json=reply_json(); CHECK(json);
            const auto* reason=cJSON_GetObjectItemCaseSensitive(payload(json),"reason");
            CHECK(cJSON_IsString(reason)); CHECK(std::strcmp(reason->valuestring,tk::config_submission_reason(status))==0);
        }
        reset(handler); config_readable=false;
        req.input=handler==handle_set_mqtt?"{\"broker\":\"example.test:1883\"}":"{\"server\":\"example.test:514\"}";
        CHECK(handle_all(&req)==-4); CHECK(config_loads==1);
        CHECK(mqtt_probes==0 && effects==0 && saves==0 && restarts==0 && confirms==0);
    }
    for (bool mqtt : {false,true}) for (bool unchanged : {false,true}) {
        reset(mqtt?handle_set_mqtt:handle_set_syslog);
        const std::string value=std::string(mqtt?60:61,'h')+(mqtt?":1883":":514");
        if (unchanged) (mqtt?stored.mqtt_uri:stored.syslog_uri)=value;
        const std::string body=std::string("{\"")+(mqtt?"broker":"server")+"\":\""+value+"\"}";
        req.input=body.c_str(); CHECK(handle_all(&req)==0);
        CHECK((response_status?response_status:200)==(unchanged?200:400));
        CHECK(effects==0 && saves==0 && mqtt_probes==0 && restarts==0 && confirms==0);
    }
    // handle_set_mqtt runtime username/password auth + mandatory MQTTS + stateless clearing.
    reset(handle_set_mqtt);
    req.input="{\"broker\":\"broker.example:1883\",\"username\":\"ha\",\"password\":\"s3cr3t pass\"}";
    CHECK(handle_all(&req)==0 && response_status==200 && mqtt_probes==1 && saves==1 && restarts==1);
    CHECK(last_mqtt_probe_uri=="mqtts://broker.example:1883" && last_mqtt_probe_user=="ha" && last_mqtt_probe_pass=="s3cr3t pass");
    CHECK(captured_cfg.mqtt_uri=="broker.example:1883" && captured_cfg.mqtt_user=="ha" && captured_cfg.mqtt_pass=="s3cr3t pass");

    // Re-submitting identical (broker, username, password) is a no-op (no probe, save, or reboot).
    reset(handle_set_mqtt);
    stored.mqtt_uri="broker.example:1883"; stored.mqtt_user="ha"; stored.mqtt_pass="s3cr3t pass";
    req.input="{\"broker\":\"broker.example:1883\",\"username\":\"ha\",\"password\":\"s3cr3t pass\"}";
    CHECK(handle_all(&req)==0 && (response_status?response_status:200)==200 && mqtt_probes==0 && saves==0 && restarts==0);

    // Omitting username/password clears stored credentials (stateless replacement).
    reset(handle_set_mqtt);
    stored.mqtt_uri="mqtts://broker.example:8883"; stored.mqtt_user="ha"; stored.mqtt_pass="secret";
    req.input="{\"broker\":\"mqtts://broker.example:8883\"}";
    CHECK(handle_all(&req)==0 && response_status==200 && mqtt_probes==1 && saves==1 && restarts==1);
    CHECK(last_mqtt_probe_user.empty() && last_mqtt_probe_pass.empty());
    CHECK(captured_cfg.mqtt_user.empty() && captured_cfg.mqtt_pass.empty());

    // Explicit mqtt:// with auth, password without username, embedded userinfo, and non-string creds fail 400 without probe/save.
    for (const char* bad_mqtt : {
        "{\"broker\":\"mqtt://broker.example:1883\",\"username\":\"ha\",\"password\":\"secret\"}",
        "{\"broker\":\"mqtts://broker.example:8883\",\"password\":\"secret\"}",
        "{\"broker\":\"mqtts://user:pass@broker.example:8883\"}",
        "{\"broker\":\"\",\"username\":\"ha\"}",
        "{\"broker\":\"mqtts://broker.example:8883\",\"username\":123}",
        "{\"broker\":\"mqtts://broker.example:8883\",\"username\":\"ha\",\"password\":null}",
    }) {
        reset(handle_set_mqtt);
        req.input=bad_mqtt;
        CHECK(handle_all(&req)==0 && response_status==400 && mqtt_probes==0 && saves==0 && restarts==0);
    }

    for (bool mqtt : {false,true}) {
        reset(mqtt?handle_set_mqtt:handle_set_syslog);
        stored.mqtt_uri.assign(120,'m'); stored.syslog_uri.assign(120,'s');
        req.input=mqtt?"{\"broker\":\"example.test:1883\"}":"{\"server\":\"example.test:514\"}";
        CHECK(handle_all(&req)==0 && response_status==200 && saves==1);
        CHECK((mqtt?captured_cfg.syslog_uri:captured_cfg.mqtt_uri)==std::string(120,mqtt?'s':'m'));
        CHECK((mqtt?captured_cfg.mqtt_uri:captured_cfg.syslog_uri)==(mqtt?"example.test:1883":"example.test:514"));
        CHECK(effects==1 && restarts==1 && confirms==0 && mqtt_probes==int(mqtt));
    }
    std::string legacy_wifi_reply;
    for (bool mqtt : {false,true}) for (size_t size : {64u,65u,120u})
    for (bool changed : {false,true}) {
        reset(observe_wifi_reply); observed_effect_bits=-1;
        stored.wifi_ssid="offline"; stored.wifi_pass="";
        (mqtt?stored.mqtt_uri:stored.syslog_uri).assign(size,'h');
        (mqtt?stored.syslog_uri:stored.mqtt_uri).assign(120,'o');
        req.input=changed?"{\"ssid\":\"new-offline\",\"pass\":\"\"}":"{\"ssid\":\"offline\",\"pass\":\"\"}";
        CHECK(handle_all(&req)==0);
        const bool save=changed;
        CHECK((response_status?response_status:200)==200);
        CHECK(saves==int(save) && effects==int(save) && restarts==int(save) && confirms==0);
        CHECK(observed_effect_bits==(save?int(tk::RequestEffect::Configuration):0));
        if (save) {
            CHECK(captured_cfg.mqtt_uri==stored.mqtt_uri && captured_cfg.syslog_uri==stored.syslog_uri);
            CHECK(captured_cfg.wifi_ssid=="new-offline" && captured_cfg.wifi_pass.empty());
            CHECK(captured_cfg.wifi_ssid_backup=="offline" && captured_cfg.wifi_pass_backup.empty());
            CHECK(captured_cfg.wifi_rollback_active);
        }
        if (legacy_wifi_reply.empty()) legacy_wifi_reply=wire;
        else CHECK(legacy_wifi_reply==wire); // unchanged and changed credentials get the same reply
    }
    // Deferred WiFi trial proven in RAM: A -> B armed (Eth deferred), then B gets WiFi IP
    // (wifi_ever_up_stub=true) -> saving C must back up B rather than retaining stale A.
    {
        reset(handle_set_wifi);
        wifi_ever_up_stub = true;
        stored.wifi_ssid = "net-b"; stored.wifi_pass = "pass-b-123";
        stored.wifi_ssid_backup = "net-a"; stored.wifi_pass_backup = "pass-a-123";
        stored.wifi_rollback_active = true;
        req.input = "{\"ssid\":\"net-c\",\"pass\":\"pass-c-123\"}";
        CHECK(handle_all(&req) == 0 && (response_status ? response_status : 200) == 200 && saves == 1);
        CHECK(captured_cfg.wifi_ssid == "net-c" && captured_cfg.wifi_ssid_backup == "net-b");
        CHECK(captured_cfg.wifi_pass_backup == "pass-b-123" && captured_cfg.wifi_rollback_active);
        wifi_ever_up_stub = false;
    }
    // Deferred WiFi trial proven in RAM must also be cleared by /set_mqtt, /set_syslog, /set_vin,
    // and /set_ota (which retries brief ConfigEncodeLease Busy contention without failing 500).
    for (auto handler : {handle_set_mqtt, handle_set_syslog, handle_set_vin, handle_set_ota}) {
        for (bool proven : {false, true}) {
            reset(handler);
            wifi_ever_up_stub = proven;
            if (handler == handle_set_ota) { ota_update_busy_remaining = 2; one_tick_delays = 0; }
            stored.wifi_ssid = "net-b"; stored.wifi_pass = "pass-b-123";
            stored.wifi_ssid_backup = "net-a"; stored.wifi_pass_backup = "pass-a-123";
            stored.wifi_rollback_active = true;
            if (handler == handle_set_mqtt) req.input = "{\"broker\":\"example.test:1883\"}";
            else if (handler == handle_set_syslog) req.input = "{\"server\":\"example.test:514\"}";
            else if (handler == handle_set_vin) req.input = "{\"vin\":\"NEWVIN00000000002\"}";
            else req.input = "{\"channel\":\"dev\"}";
            CHECK(handle_all(&req) == 0 && (response_status ? response_status : 200) == 200);
            CHECK(saves >= 1);
            CHECK(captured_cfg.wifi_rollback_active == !proven);
            CHECK(captured_cfg.wifi_ssid_backup == (proven ? "" : "net-a"));
            CHECK(captured_cfg.wifi_pass_backup == (proven ? "" : "pass-a-123"));
            if (handler == handle_set_ota) CHECK(ota_update_busy_remaining == 0 && one_tick_delays == 2);
        }
    }
    // If an unconfirmed save is visible this boot, only the previous pair has proved a lease.
    // Even the same SSID with a newly stored password must keep its backup on a channel change.
    {
        reset(handle_set_ota);
        wifi_ever_up_stub = true;
        stored.wifi_ssid = "net-b"; stored.wifi_pass = "untried-password";
        stored.wifi_rollback_active = true; stored.wifi_ssid_backup = "net-a";
        req.input = "{\"channel\":\"dev\"}";
        CHECK(handle_all(&req) == 0 && captured_cfg.wifi_rollback_active);
        CHECK(captured_cfg.wifi_ssid_backup == "net-a");
        wifi_ever_up_stub = false;
    }
    // Exhausted /set_ota ConfigEncodeLease Busy contention reports a transient HTTP 409.
    {
        reset(handle_set_ota);
        ota_update_busy_remaining = 10;
        one_tick_delays = 0;
        req.input = "{\"channel\":\"dev\"}";
        CHECK(handle_all(&req) == 0 && response_status == 409 && saves == 0);
        CHECK(one_tick_delays == 4);
    }
    // Busy config_restart lease must reject /set_mqtt with HTTP 409 BEFORE dialing mqtt_probe_broker().
    {
        reset(handle_set_mqtt);
        CHECK(s_operation_gate.try_begin(tk::OtaIdentityGateState::ConfigRestart));
        req.input = "{\"broker\":\"example.test:1883\"}";
        CHECK(handle_all(&req) == 0 && response_status == 409);
        CHECK(mqtt_probes == 0 && saves == 0 && restarts == 0);
        CHECK(s_operation_gate.finish(tk::OtaIdentityGateState::ConfigRestart));
    }
    for (auto handler : {handle_set_time,handle_ota_check}) {
        for (auto status : {BrowserClockStatus::Applied, BrowserClockStatus::AlreadyNtpSynced,
                            BrowserClockStatus::Busy, BrowserClockStatus::Invalid, BrowserClockStatus::SetFailed}) {
            reset(handler); ntp_synced=false; clock_status=status;
            req.input="{\"ms\":1800000000000}";
            CHECK(handle_all(&req)==0);
            const bool permits=status==BrowserClockStatus::Applied || status==BrowserClockStatus::AlreadyNtpSynced;
            const int expected=status==BrowserClockStatus::Invalid?400:status==BrowserClockStatus::Busy?503
                               :status==BrowserClockStatus::SetFailed?500:200;
            // Ordinary 200 uses the IDF default (no explicit status setter in this double).
            CHECK((response_status?response_status:200)==expected && response_attempts<=1 && clock_calls==1);
            CHECK(check_starts==int(handler==handle_ota_check && permits));
            const auto json=reply_json(); CHECK(json);
            const auto* value=payload(json);
            CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(value,handler==handle_ota_check?"started":"result"))==permits);
            CHECK(effects==int(status==BrowserClockStatus::Applied || status==BrowserClockStatus::SetFailed)
                           +int(handler==handle_ota_check && permits));
        }
        reset(handler); ntp_synced=false; updating=true; req.input="{\"ms\":1800000000000}";
        CHECK(handle_all(&req)==0 && response_status==409 && effects==0 && clock_calls==0 && check_starts==0);
        reset(handler); ntp_synced=false; clock_status=BrowserClockStatus::SetFailed;
        fail_json_after_effect=true; CHECK(handle_all(&req)==0);
        check_outcome("unknown",false); CHECK(check_starts==0);
    }
    for (auto handler : {handle_set_time,handle_ota_check}) {
        for (bool allocation_failure : {false,true}) for (int failure : {1,2,3}) {
            reset(handler); ntp_synced=false; clock_status=BrowserClockStatus::SetFailed;
            fail_json_after_effect=allocation_failure; fail_transport=failure;
            req.input="{\"ms\":1800000000000}";
            const auto result=handle_all(&req);
            if (result!=-7 || clock_calls!=1 || effects!=1 || check_starts!=0)
                std::cerr << "clock transport: result=" << result << " calls=" << clock_calls
                          << " effects=" << effects << " checks=" << check_starts
                          << " transport=" << transport_calls << " failure=" << failure
                          << " allocation=" << allocation_failure << " wire=" << wire << '\n';
            CHECK(result==-7 && clock_calls==1 && effects==1 && check_starts==0);
            CHECK(response_attempts==1 && transport_calls==failure); // terminal; never retry
        }
    }
    for (const char* invalid : {"ms", "ms=", "ms=-1800000000000", "ms=01800000000000", "ms=1800000000000x",
                                "ms=1800000000000.0", "ms=18446744073709551616", "ms=2082758400000"}) {
        reset(handle_ota_check); ntp_synced=false; query=invalid;
        CHECK(handle_all(&req)==0 && response_status==400 && effects==0 && clock_calls==0 && check_starts==0);
        reset(handle_ota_check); ntp_synced=true; query=invalid;
        CHECK(handle_all(&req)==0 && response_status==400 && effects==0 && clock_calls==0 && check_starts==0);
    }
    for (auto handler : {handle_ota_check,handle_ota_update}) {
        for (const char* invalid : {"pr", "pr=", "pr=0", "pr=001", "pr=-1", "pr=abc", "pr=7x",
                                   "pr=10000000", "pr=99999999999999999999", "PR=abc"}) {
            reset(handler); ntp_synced=false; query=std::string(invalid)+"&ms=1800000000000";
            CHECK(handle_all(&req)==0 && response_status==400);
            CHECK(effects==0 && clock_calls==0 && check_starts==0 && update_starts==0);
            const auto json=reply_json(); CHECK(json);
            CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(payload(json),handler==handle_ota_check?"started":"result")));
        }
        for (const auto& valid : {std::pair<const char*,unsigned>{"",0}, {"other=1",0}, {"pr=1",1},
                                 {"PR=326",326}, {"pr=9999999",9999999}}) {
            reset(handler); query=valid.first;
            if(handler==handle_ota_update)query+="&offer=123456789abcdef000000001";
            CHECK(handle_all(&req)==0 && response_status==200);
            CHECK(check_starts==int(handler==handle_ota_check) && update_starts==int(handler==handle_ota_update));
            CHECK(last_ota_pr==valid.second && clock_calls==0 && effects==1);
        }
    }
    for (int error : {ESP_FAIL,-3}) {
        reset(handle_ota_check); ntp_synced=false; query_read_error=error;
        CHECK(handle_all(&req)==0 && response_status==400 && effects==0 && clock_calls==0 && check_starts==0);
    }
    for (const char* absent : {"", "pr=7"}) {
        reset(handle_ota_check); ntp_synced=false; query=absent;
        CHECK(handle_all(&req)==0 && response_status==200 && clock_calls==0 && check_starts==1);
    }
    reset(handle_set_vin); guard_ok=false; previous_key_id="AA:BB:CC:DD";
    req.input="{\"vin\":\"NEWVIN00000000001\"}";
    CHECK(handle_all(&req)==ESP_OK);
    CHECK(response_status==503 && response_attempts==1);
    CHECK(vin_transaction_entries==0);
    CHECK(effects==0 && saves==0 && removes==0 && restarts==0 && confirms==0);
    reset(handle_set_vin); previous_key_id="AA:BB:CC:DD";
    req.input="{\"vin\":\"NEWVIN00000000001\"}";
    CHECK(handle_all(&req)==ESP_OK);
    CHECK(response_status==200 && response_attempts==1);
    CHECK(vin_transaction_entries==1 && saves>0 && effects>0 && restarts==1);

    reset(handle_set_vin); previous_key_id="broken-format";
    req.input="{\"vin\":\"NEWVIN00000000001\"}";
    CHECK(handle_all(&req)==0); CHECK(response_status==500);
    CHECK(saves==0 && removes==0 && effects==0); // no empty journal, config write or key mutation
    CHECK(confirms==0); // existing StageFailed recovery policy remains unmodified

    for (const char* bad_vin : {"{\"vin\":\"\"}", "{\"vin\":\"   \"}"}) {
        reset(handle_set_vin); strict_vin_plausibility=true; stored.vin="";
        req.input=bad_vin;
        CHECK(handle_all(&req)==ESP_OK && response_status==400);
        CHECK(effects==0 && saves==0 && restarts==0 && vin_transaction_entries==0);
    }
    reset(handle_set_vin); strict_vin_plausibility=true; stored.vin="5YJ3E1EA1JF000001";
    req.input="{\"vin\":\"5YJ3E1EA1JF000001\"}";
    CHECK(handle_all(&req)==ESP_OK && response_status==0);
    CHECK(effects==0 && saves==0 && restarts==0);

    {
        tk::CmdArg opt_true{"enable", "enable", tk::CmdArgType::Bool, 0, 1, 1, false, false};
        tk::CmdArg opt_false{"enable", "enable", tk::CmdArgType::Bool, 0, 1, 0, false, false};
        bool out = false; const char* problem = nullptr;
        auto empty_obj = tk::json_owner(cJSON_Parse("{}"));
        CHECK(json_bool_arg(empty_obj.get(), opt_true, out, problem) && out && !problem);
        CHECK(json_bool_arg(empty_obj.get(), opt_false, out, problem) && !out && !problem);
    }

    for (const char* bad_mcp : {
        "{\"params\":[],\"id\":1}",
        "{\"params\":\"x\",\"id\":1}",
        "{\"params\":{\"name\":\"charge_start\",\"arguments\":\"bogus\"},\"id\":1}",
        "{\"params\":{\"name\":\"charge_start\",\"arguments\":null},\"id\":1}",
        "{\"params\":{\"name\":\"charge_start\",\"arguments\":[16]},\"id\":1}",
        "{\"params\":{\"name\":\"set_charging_amps\",\"arguments\":\"bogus\"},\"id\":1}",
        "{\"params\":{\"name\":\"set_charging_amps\",\"arguments\":[16]},\"id\":1}"
    }) {
        Handler bad_mcp_handler = +[](GuardedReq) -> esp_err_t { return ESP_OK; };
        reset(bad_mcp_handler);
        // Invoke handle_tools_call_ directly through a static lambda adapter.
        static const char* current_bad_mcp = nullptr;
        current_bad_mcp = bad_mcp;
        selected = +[](GuardedReq rq) -> esp_err_t {
            auto r = tk::json_owner(cJSON_Parse(current_bad_mcp));
            tk::mcp_json::RpcId id; id.kind = tk::mcp_json::RpcIdKind::Number; id.number = 1;
            return handle_tools_call_(rq, id, std::move(r));
        };
        CHECK(handle_all(&req) == ESP_OK);
        CHECK(response_status == 0 && effects == 0);
        const auto reply = reply_json(); CHECK(reply);
        const auto* err = cJSON_GetObjectItemCaseSensitive(reply.get(), "error");
        CHECK(cJSON_IsObject(err));
        const auto* code = cJSON_GetObjectItemCaseSensitive(err, "code");
        CHECK(cJSON_IsNumber(code) && static_cast<int>(code->valuedouble) == tk::kJsonRpcInvalidParams);
    }

    reset(handle_set_wifi); req.input="{\"ssid\":\"offline\",\"pass\":\"\"}";
    CHECK(handle_all(&req)==0); CHECK(response_status==200 && saves==1 && restarts==1);
    const std::string changed_wifi_reply(wire);
    reset(handle_set_wifi); stored.wifi_ssid="offline";
    req.input="{\"ssid\":\"offline\",\"pass\":\"\"}";
    CHECK(handle_all(&req)==0); CHECK(response_status==0 && saves==0 && restarts==0); // implicit IDF200, no status override
    CHECK(changed_wifi_reply==wire); // accepted text/envelope does not expose credential equality

    reset(shared_context_fault);
    CHECK(handle_all(&req)==0); check_outcome("succeeded",true); CHECK(effects==0);
    for (auto handler : {handle_command,mcp_command}) {
        for (bool known : {false,true}) {
            reset(handler); start_ok=known; throw_error=true;
            CHECK(handle_all(&req)==0); CHECK(effects==1); CHECK(restarts==0);
            const auto json=reply_json(); CHECK(json);
            const auto* p=handler==mcp_command?cJSON_GetObjectItemCaseSensitive(json.get(),"result"):payload(json);
            CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p,"result"))==known);
            CHECK(std::strcmp(cJSON_GetObjectItemCaseSensitive(p,"outcome")->valuestring,known?"succeeded":"unknown")==0);
            if (handler==mcp_command) CHECK(cJSON_GetObjectItemCaseSensitive(json.get(),"id")->valuedouble==-9007199254740991.0);
        }
    }
    for (auto handler : {handle_set_wifi,handle_set_mqtt,handle_set_syslog}) {
        for (bool stored_ok : {false,true}) {
            reset(handler); save_ok=stored_ok; fail_json_after_effect=true;
            req.input=handler==handle_set_wifi?"{\"ssid\":\"offline\",\"pass\":\"\"}":handler==handle_set_mqtt?"{\"broker\":\"example.test:1883\"}":"{\"server\":\"example.test:514\"}";
            CHECK(handle_all(&req)==0); CHECK(saves==1); CHECK(effects==1);
            check_outcome(stored_ok?"succeeded":"unknown",stored_ok);
            CHECK(confirms==0); CHECK(restarts==int(stored_ok));
        }
        reset(handler); fail_transport=3;
        CHECK(handle_all(&req)==-7); CHECK(saves==1); CHECK(effects==1); CHECK(restarts==1); CHECK(confirms==0); CHECK(response_attempts==1);
    }
    for (auto result : {tk::KeyRotationResult::NotCommitted,tk::KeyRotationResult::CommitUnknown,tk::KeyRotationResult::CleanupPending,tk::KeyRotationResult::Complete}) {
        reset(handle_gen_keys); rotation=result; fail_json_after_effect=true;
        CHECK(handle_all(&req)==0); CHECK(effects==1); CHECK(confirms==0);
        const bool complete=result==tk::KeyRotationResult::Complete;
        check_outcome(complete?"succeeded":result==tk::KeyRotationResult::CleanupPending?"applied_recovery_pending":"unknown",complete);
        CHECK(restarts==int(result==tk::KeyRotationResult::NotCommitted||result==tk::KeyRotationResult::CommitUnknown));
    }
    for (auto result : {tk::VinTransitionApply::IdentityUnverified,tk::VinTransitionApply::IdentityRecoveryPending,tk::VinTransitionApply::StageFailed,tk::VinTransitionApply::RollBackPreviousIdentity,tk::VinTransitionApply::RecoverAmbiguousIdentity,tk::VinTransitionApply::RecoverCommittedIdentity,tk::VinTransitionApply::Complete}) {
        reset(handle_set_vin); vin_result=result; fail_json_after_effect=true; req.input="{\"vin\":\"NEWVIN00000000001\"}";
        CHECK(handle_all(&req)==0); CHECK(confirms==0);
        const bool complete=result==tk::VinTransitionApply::Complete;
        const bool refused=result==tk::VinTransitionApply::IdentityUnverified||result==tk::VinTransitionApply::IdentityRecoveryPending;
        if (refused) { CHECK(response_status==503); CHECK(effects==0); CHECK(saves==0); CHECK(removes==0); }
        else {
            const bool rollback=result==tk::VinTransitionApply::StageFailed||result==tk::VinTransitionApply::RollBackPreviousIdentity;
            CHECK(saves==(rollback?3:2)); CHECK(effects==(rollback?3:2));
            CHECK(removes==int(rollback||complete));
            check_outcome(complete?"succeeded":result==tk::VinTransitionApply::RecoverCommittedIdentity?"applied_recovery_pending":"unknown",complete);
        }
        CHECK(restarts==int(!refused));
    }
    reset(handle_set_vin); throw_remove=true; // typed committed result, then post-result cleanup throws
    CHECK(handle_all(&req)==0); check_outcome("applied_recovery_pending",false); CHECK(restarts==1); CHECK(confirms==0);
    reset(handle_gen_keys); throw_effect=true;
    CHECK(handle_all(&req)==0); check_outcome("unknown",false); CHECK(restarts==1); CHECK(identity_guard_seals==1);
    reset(handle_set_vin); req.input="{\"vin\":\"NEWVIN00000000001\"}"; throw_effect=true;
    CHECK(handle_all(&req)==0); check_outcome("unknown",false); CHECK(restarts==1); CHECK(identity_guard_seals==1);
    for (auto handler : {handle_ota_check,handle_ota_update}) {
        for (auto result : {tk::OtaStartResult::Started,tk::OtaStartResult::Busy,
                            tk::OtaStartResult::PendingVerification,tk::OtaStartResult::Unavailable,
                            tk::OtaStartResult::InternalError,tk::OtaStartResult::NoMemory}) {
            reset(handler); ota_result=result;
            CHECK(handle_all(&req)==0); CHECK(response_status==tk::ota_start_http_status(result));
            if(result==tk::OtaStartResult::NoMemory){
                CHECK(response_status==503&&std::strstr(wire,"not enough memory for update"));
            }
            CHECK(response_attempts==1); CHECK(effects==int(result==tk::OtaStartResult::Started));
            const auto json=reply_json(); CHECK(json);
            const auto* value=cJSON_GetObjectItemCaseSensitive(json.get(),handler==handle_ota_check?"started":"result");
            CHECK(bool(cJSON_IsTrue(value))==(result==tk::OtaStartResult::Started));
            if (result!=tk::OtaStartResult::Started)
                CHECK(std::strstr(wire,tk::ota_start_reason(result,handler==handle_ota_check))!=nullptr);
            if (result!=tk::OtaStartResult::Started) {
                // No prior clock effect: a definite refusal must not become outcome_unknown.
                reset(handler); ota_result=result; fail_json=true;
                CHECK(handle_all(&req)==0);
                CHECK(response_status==503 && response_attempts==1 && effects==0 && clock_calls==0);
            }
        }
        reset(handler); ntp_synced=false; fail_json_after_effect=true;
        CHECK(handle_all(&req)==0); check_outcome("succeeded",true);
        CHECK(effects==(handler==handle_ota_check?2:1));
        CHECK(clock_calls==int(handler==handle_ota_check));
    }
    // A typed OTA refusal clears only that effect; a preceding clock change stays uncertain.
    reset(handle_ota_check); ntp_synced=false; ota_result=tk::OtaStartResult::Busy; fail_json_after_effect=true;
    CHECK(handle_all(&req)==0); check_outcome("unknown",false); CHECK(effects==1 && clock_calls==1);
    CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(reply_json().get(),"started")));
    reset(handle_set_time); ntp_synced=false; fail_json_after_effect=true; req.input="{\"ms\":1800000000000}";
    CHECK(handle_all(&req)==0); check_outcome("succeeded",true); CHECK(clock_calls==1); CHECK(restarts==0);
    reset(handle_set_ota); fail_json_after_effect=true; req.input="{\"channel\":\"dev\"}";
    CHECK(handle_all(&req)==0); check_outcome("succeeded",true); CHECK(saves==1); CHECK(restarts==0);
    for (int failing_call : {1,2,3}) {
        reset(handle_command); throw_error=true; fail_transport=failing_call;
        CHECK(handle_all(&req)==-7); CHECK(effects==1); CHECK(response_attempts==1); CHECK(transport_calls==failing_call);
    }
    reset(shell_throw_after_reply);
    CHECK(handle_all(&req)==ESP_FAIL); CHECK(effects==1); CHECK(response_attempts==1);
    CHECK(transport_calls==3); // actual outer catch cannot start another reply after the shell fault
    reset(handle_set_mqtt); image_state=ESP_OTA_IMG_PENDING_VERIFY; throw_confirmation=true;
    req.input="{\"broker\":\"example.test:1883\"}";
    CHECK(handle_all(&req)==0); CHECK(saves==1); CHECK(confirms==1); CHECK(restarts==1);
    CHECK(std::strstr(wire,"mark_outcome_unknown")!=nullptr);
    reset(handle_gen_keys); key_refused=true; CHECK(handle_all(&req)==0); CHECK(response_status==409); CHECK(effects==0); CHECK(restarts==0);
    // Exhaust every allocation of each actual post-effect builder AND its actual serializer.
    req.input="{\"ssid\":\"offline\",\"pass\":\"\",\"broker\":\"example.test:1883\",\"server\":\"example.test:514\",\"vin\":\"NEWVIN00000000001\",\"ms\":1800000000000,\"channel\":\"dev\"}";
    for (auto handler : {handle_command,mcp_command,handle_set_wifi,handle_set_mqtt,handle_set_syslog,
                         handle_gen_keys,handle_set_vin,handle_set_time,handle_set_ota,handle_ota_check,handle_ota_update}) {
        reset(handler); ntp_synced=false; CHECK(handle_all(&req)==0);
        const int count=effect_allocations; CHECK(count>0);
        for (int failure=1; failure<=count; ++failure) {
            reset(handler); ntp_synced=false; allocation_fault_index=failure;
            CHECK(handle_all(&req)==0);
            CHECK(response_status==(handler==handle_command && !start_ok ? 502 : 200));
            CHECK(response_attempts==1);
            const auto json=reply_json(); CHECK(json);
            const auto* p=handler==mcp_command?cJSON_GetObjectItemCaseSensitive(json.get(),"result"):payload(json);
            const auto* degraded=cJSON_GetObjectItemCaseSensitive(p,"reply_degraded"); CHECK(cJSON_IsTrue(degraded));
            const auto* outcome=cJSON_GetObjectItemCaseSensitive(p,"outcome"); CHECK(cJSON_IsString(outcome));
            CHECK(std::strcmp(outcome->valuestring,"succeeded")==0);
            CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(p,"result")));
            CHECK(restarts==int(handler==handle_set_wifi||handler==handle_set_mqtt||handler==handle_set_syslog||handler==handle_set_vin));
            CHECK(confirms==0);
        }
    }

    // Actual crash HTTP bodies plus actual F031 serializer/outer catch and locked cJSON.
    for (const char* invalid : {"raw=1&clear=1","clear=1&raw=1","raw=0","RAW=1","clear=01","raw=1&","x=1"}) {
        reset(handle_coredump); query=invalid;
        CHECK(handle_all(&req)==ESP_OK && response_status==400);
        CHECK(crash_erase_calls==0 && crash_read_calls==0 && effects==0);
    }
    reset(handle_coredump); query="raw=1"; query_read_error=ESP_FAIL;
    CHECK(handle_all(&req)==ESP_OK && response_status==400 && crash_read_calls==0 && effects==0);
    for (const char* mode : {"","raw=1"}) {
        reset(handle_coredump); query=mode;
        CHECK(handle_all(&req)==ESP_OK && wire_size==crash_bytes && response_ends==1);
        CHECK(crash_read_calls==5 && !crash_owned && effects==0 && response_attempts==0);
        for (int read=1; read<=5; ++read) for (bool throwing : {false,true}) {
            reset(handle_coredump); query=mode;
            if (throwing) throw_crash_read=read; else fail_crash_read=read;
            CHECK(handle_all(&req)==ESP_FAIL && response_ends==0 && response_attempts==0);
            CHECK(crash_read_calls==read && !crash_owned && effects==0);
            CHECK(wire_size==size_t(read-1)*256);
        }
        // Type, both headers, all five chunks, and the terminator: no fallback/retry.
        for (int call=1; call<=9; ++call) {
            reset(handle_coredump); query=mode; fail_transport=call;
            CHECK(handle_all(&req)!=ESP_OK && transport_calls==call && response_attempts==0);
            CHECK(response_ends==int(call==9) && !crash_owned && effects==0);
            if (call<=3) CHECK(crash_read_calls==0 && wire_size==0);
        }
    }
    for (auto opened : {tk::CoredumpOpenResult::Absent,tk::CoredumpOpenResult::Error,
                        tk::CoredumpOpenResult::Busy,tk::CoredumpOpenResult::Unverified}) {
        reset(handle_coredump); query=""; crash_open_result=opened;
        CHECK(handle_all(&req)==ESP_OK);
        CHECK(response_status==(opened==tk::CoredumpOpenResult::Absent?404:
                                opened==tk::CoredumpOpenResult::Error?503:409));
        CHECK(crash_read_calls==0 && effects==0 && !crash_owned);
    }
    for (auto handler : {handle_coredump,handle_crash_dismiss}) {
        for (auto result : {tk::CrashEraseResult::Busy,tk::CrashEraseResult::Absent,
                            tk::CrashEraseResult::Erased,tk::CrashEraseResult::Unconfirmed}) {
            reset(handler); query="clear=1"; crash_erase_result=result;
            CHECK(handle_all(&req)==ESP_OK && crash_erase_calls==1 && crash_read_calls==0);
            const bool success=tk::crash_erase_permits_dismiss(result);
            CHECK(response_status==(result==tk::CrashEraseResult::Busy?409:200));
            CHECK(crash_dismissed==(success && handler==handle_crash_dismiss));
            const auto json=reply_json(); CHECK(json);
            CHECK(bool(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(json.get(),"ok")))==success);
            if (result==tk::CrashEraseResult::Unconfirmed)
                CHECK(std::strstr(wire,"unknown") && std::strstr(wire,"do not retry automatically"));
        }
        for (auto result : {tk::CrashEraseResult::Erased,tk::CrashEraseResult::Unconfirmed}) {
            reset(handler); query="clear=1"; crash_erase_result=result;
            CHECK(handle_all(&req)==ESP_OK);
            const int allocations=effect_allocations; CHECK(allocations>0);
            for (int index=1; index<=allocations; ++index) {
                reset(handler); query="clear=1"; crash_erase_result=result; allocation_fault_index=index;
                CHECK(handle_all(&req)==ESP_OK && crash_erase_calls==1 && effects==1);
                check_outcome(result==tk::CrashEraseResult::Erased?"succeeded":"unknown",
                              result==tk::CrashEraseResult::Erased);
                CHECK(std::strstr(wire,"reply_degraded"));
            }
        }
        reset(handler); query="clear=1"; throw_effect=true;
        CHECK(handle_all(&req)==ESP_OK && effects==1 && !crash_dismissed);
        CHECK(std::strstr(wire,"unknown"));
        for (int call=1; call<=3; ++call) {
            reset(handler); query="clear=1"; fail_transport=call;
            CHECK(handle_all(&req)!=ESP_OK && crash_erase_calls==1 && effects==1);
            CHECK(response_attempts==1 && transport_calls==call);
        }
    }
    cJSON_InitHooks(nullptr);
    CHECK(f135_hwm_queries > 0);
    CHECK(tk::stack_watch_min_free_bytes(tk::StackWatch::Httpd) == 4096u);
    std::cout << "OK " << checks << " actual effect-adapter checks passed\n";
}
