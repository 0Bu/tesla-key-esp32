#include "logic/mqtt_uri.hpp"
#include "mqtt_probe_owner.hpp"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <utility>

// A deterministic scheduler: the wait either runs the worker immediately or advances
// to the request deadline while retaining the worker for an explicitly late completion.
using TickType_t = uint32_t;
using SemaphoreHandle_t = bool*;
constexpr int pdTRUE = 1, pdPASS = 1, ESP_OK = 0;
#define pdMS_TO_TICKS(ms) (ms)
#define ESP_LOGW(...) ((void)0)
static TickType_t now;
static int semaphores, starts, stops, probes;
static bool late, refuse, no_reply, slow_cleanup, restart_ok = true, stop_ok = true, spawn_ok = true;
static int s_client = 1;
static std::atomic<bool> s_configured{false}, s_tls{false}, s_connected{false}, s_need_discovery{false};
static const std::string s_avail = "test/availability";
static std::string retained;
static bool publish_ok = true;
static int outbox_bytes;
static int outbox_drain_after_polls = 0;
static int esp_mqtt_client_get_outbox_size(int) {
    if (outbox_drain_after_polls > 0 && --outbox_drain_after_polls == 0) outbox_bytes = 0;
    return outbox_bytes;
}
struct PublisherWatchdog { void feed() {} };
static PublisherWatchdog* s_pub_watchdog = nullptr;
static int esp_mqtt_client_publish(int, const char*, const char*, int, int, int);
static void (*pending)(void*);
static void* argument;
static void run_worker() {
    auto task = std::exchange(pending, nullptr);
    assert(task);
    task(argument);
}
static TickType_t xTaskGetTickCount() { return now; }
static SemaphoreHandle_t xSemaphoreCreateBinary() { ++semaphores; return new bool(false); }
static void vSemaphoreDelete(SemaphoreHandle_t sem) { --semaphores; delete sem; }
static void xSemaphoreGive(SemaphoreHandle_t sem) { *sem = true; }
static int xSemaphoreTake(SemaphoreHandle_t sem, TickType_t wait) {
    if (!*sem) {
        if (late || !pending) now += wait;
        else run_worker();
    }
    return *sem;
}
static int xTaskCreate(void (*task)(void*), const char*, int stack, void* arg, int, void*) {
    assert(stack >= 6144);
    if (!spawn_ok) return 0;
    assert(!pending);
    pending = task;
    argument = arg;
    return pdPASS;
}
static void vTaskDelete(void*) {}
static void vTaskDelay(TickType_t ticks) { now += ticks; }
static size_t largest_free = 64 * 1024;
static size_t pause_frees_to = 0;
static int last_cfg_stack_size = -1;
static int last_cfg_crt_bundle = 0;
static std::string last_cfg_username;
static std::string last_cfg_password;
static int esp_mqtt_client_stop(int) {
    ++stops;
    // Pinned SDK stop sends DISCONNECT before closing the socket; no will is published.
    if (s_connected) assert(retained == "offline");
    if (stop_ok && pause_frees_to > largest_free) largest_free = pause_frees_to;
    return stop_ok ? ESP_OK : -1;
}
static int esp_mqtt_client_start(int) { ++starts; return restart_ok ? ESP_OK : -1; }
namespace tk {
constexpr auto kPrioMqttPub = 4;
enum class StackWatch { MqttProbeEvent };
static void stack_watch_sample(StackWatch) {}
struct StackWatchScope { explicit StackWatchScope(StackWatch) {} };
enum class RuntimeAdmissionState { Booting, Ready, SafeMode };
static auto admission = RuntimeAdmissionState::Ready;
static auto runtime_admission_state() { return admission; }
}

constexpr int MALLOC_CAP_8BIT = 1, MALLOC_CAP_INTERNAL = 2;
static size_t heap_caps_get_largest_free_block(int) { return largest_free; }
enum esp_mqtt_event_id_t {MQTT_EVENT_ANY, MQTT_EVENT_CONNECTED, MQTT_EVENT_DISCONNECTED, MQTT_EVENT_ERROR};
using esp_event_base_t = int;
constexpr int MQTT_ERROR_TYPE_CONNECTION_REFUSED = 2;
constexpr int MQTT_ERROR_TYPE_TCP_TRANSPORT = 7;
struct Error { int error_type, esp_tls_stack_err; unsigned esp_tls_cert_verify_flags; };
struct Event { Error* error_handle; };
using esp_mqtt_event_handle_t = Event*;
struct esp_mqtt_client_config_t {
    struct { struct {const char* uri;} address; struct {int crt_bundle_attach;} verification; } broker;
    struct { const char* username; struct {const char* password;} authentication; const char* client_id; } credentials;
    struct { int timeout_ms; bool disable_auto_reconnect; } network;
    struct { int keepalive; } session;
    struct { int stack_size; } task;
};
constexpr int esp_crt_bundle_attach = 1;
using Callback = void (*)(void*, esp_event_base_t, int32_t, void*);
struct ProbeClient { Callback callback{}; void* context{}; };
using esp_mqtt_client_handle_t = ProbeClient*;
static ProbeClient* esp_mqtt_client_init(esp_mqtt_client_config_t* cfg) {
    // The pinned SDK supplies the live MAC-based client ID when this pointer is null.
    assert(cfg->credentials.client_id == nullptr && cfg->network.timeout_ms > 0);
    last_cfg_stack_size = cfg->task.stack_size;
    last_cfg_crt_bundle = cfg->broker.verification.crt_bundle_attach;
    last_cfg_username = cfg->credentials.username ? cfg->credentials.username : "";
    last_cfg_password = cfg->credentials.authentication.password ? cfg->credentials.authentication.password : "";
    return new ProbeClient;
}
static int esp_mqtt_client_register_event(ProbeClient* client, esp_mqtt_event_id_t, Callback callback, void* ctx) {
    client->callback = callback;
    client->context = ctx;
    return ESP_OK;
}
static int esp_mqtt_client_start(ProbeClient*);
static int esp_mqtt_client_stop(ProbeClient*);
static int esp_mqtt_client_destroy(ProbeClient* client) { delete client; return ESP_OK; }

#include "mqtt_probe_runtime.generated.hpp"

using Result = tk::MqttProbeResult;
static int esp_mqtt_client_publish(int, const char* topic, const char* payload, int, int qos, int retain) {
    assert(s_avail == topic && retain == 1);
    if (std::string(payload) == "online") {
        assert(qos == 1 && !mqtt_ha_pause_for_probe()); // pause racing an in-flight publish
    } else {
        assert(std::string(payload) == "offline" && qos == 0);
        assert(!pub(s_avail.c_str(), "online")); // publisher racing a graceful stop
    }
    if (!publish_ok) return -1;
    retained = payload;
    return 0;
}
static int esp_mqtt_client_stop(ProbeClient*) {
    assert(!s_configured || s_bridge_state.load() == BridgeState::Paused);
    if (slow_cleanup) now += kMqttProbeWindowMs + 1;
    return ESP_OK;
}
static bool tls_fail = false;
static int esp_mqtt_client_start(ProbeClient* client) {
    assert(!s_configured || s_bridge_state.load() == BridgeState::Paused);
    ++probes;
    Error denial{tls_fail ? MQTT_ERROR_TYPE_TCP_TRANSPORT : MQTT_ERROR_TYPE_CONNECTION_REFUSED,
                 tls_fail ? -0x3000 : 0, tls_fail ? 8u : 0u};
    Event event{&denial};
    if (!no_reply) client->callback(client->context, 0, (refuse || tls_fail) ? MQTT_EVENT_ERROR : MQTT_EVENT_CONNECTED, &event);
    return ESP_OK;
}

int main() {
    // All clients are SDK-default-ID clients. A probe cannot run until the old connection
    // has stopped; a failed SDK resume is retried by the next publisher iteration.
    tk::admission = tk::RuntimeAdmissionState::Booting;
    assert(!mqtt_ha_pause_for_probe());
    tk::admission = tk::RuntimeAdmissionState::SafeMode;
    assert(mqtt_ha_pause_for_probe() && stops == 0);
    mqtt_ha_resume_after_probe();
    assert(mqtt_ha_ready_to_publish() && starts == 0);
    tk::admission = tk::RuntimeAdmissionState::Ready;
    s_configured = true; s_connected = true;
    assert(pub(s_avail.c_str(), "online") && retained == "online");
    // The SDK can retransmit unacknowledged online independently of the publisher.
    // It may even reconnect while the probe is attempting to stop a disconnected client.
    outbox_bytes = 16;
    for (bool connected : {true, false}) {
        s_connected = connected;
        assert(!mqtt_ha_pause_for_probe() && retained == "online" && stops == 0);
    }
    outbox_bytes = 0;
    s_connected = true;
    publish_ok = false;
    assert(!mqtt_ha_pause_for_probe() && retained == "online" && stops == 0);
    publish_ok = true;
    s_need_discovery = false;
    stop_ok = false;
    assert(!mqtt_ha_pause_for_probe() && mqtt_ha_ready_to_publish());
    assert(retained == "offline" && s_need_discovery);
    assert(pub(s_avail.c_str(), "online"));
    stop_ok = true;
    const TickType_t t_before_probe_pause = now;
    assert(mqtt_ha_pause_for_probe() && !s_connected && !mqtt_ha_ready_to_publish());
    assert(now - t_before_probe_pause == tk::kMqttOtaPauseReclaimMs);
    assert(retained == "offline" && !pub(s_avail.c_str(), "online"));
    assert(!mqtt_ha_pause_for_probe());
    mqtt_ha_resume_after_probe();
    restart_ok = false;
    assert(!mqtt_ha_ready_to_publish() && starts == 1 && !mqtt_ha_pause_for_probe());
    restart_ok = true;
    assert(!mqtt_ha_ready_to_publish() && starts == 2);
    assert(mqtt_ha_ready_to_publish());

    assert(mqtt_probe_broker("mqtt://candidate:1883") == Result::Ok);
    assert(probes == 1 && semaphores == 0 && !mqtt_ha_ready_to_publish());
    refuse = true;
    assert(mqtt_probe_broker("mqtt://candidate:1883") == Result::Refused);
    assert(probes == 2 && semaphores == 0 && !mqtt_ha_ready_to_publish());
    no_reply = true;
    assert(mqtt_probe_broker("mqtt://candidate:1883") == Result::Timeout);
    assert(probes == 3 && semaphores == 0 && !mqtt_ha_ready_to_publish());
    no_reply = false; refuse = false; slow_cleanup = true;
    // CONNACK arrived in time, but the SDK join completed past the request budget.
    assert(mqtt_probe_broker("mqtt://candidate:1883") == Result::Timeout);
    assert(probes == 4 && semaphores == 0 && !mqtt_ha_ready_to_publish());
    slow_cleanup = false; late = true;
    const auto start = now;
    assert(mqtt_probe_broker("mqtt://candidate:1883") == Result::Timeout);
    assert(now - start == kMqttProbeWindowMs && semaphores == 1);
    assert(mqtt_probe_broker("mqtt://next:1883") == Result::Busy);
    run_worker();
    assert(semaphores == 0 && !s_mqtt_probe_busy);
    late = false; spawn_ok = false;
    assert(mqtt_probe_broker("mqtt://next:1883") == Result::NoHeap);
    assert(semaphores == 0 && !s_mqtt_probe_busy);
    spawn_ok = true;
    assert(mqtt_probe_broker("mqtt://next:1883") == Result::Ok);
    assert(last_cfg_stack_size == 0 && last_cfg_crt_bundle == 0);

    // MQTTS probe uses the 8192 B TLS task stack, attaches the CA bundle, and pauses the live
    // bridge BEFORE sampling INTERNAL heap so stopping a live TLS bridge frees its buffers first.
    largest_free = 32 * 1024;
    pause_frees_to = 64 * 1024;
    s_bridge_state.store(BridgeState::Running);
    s_configured = true;
    s_connected = true;
    retained = "online";
    assert(mqtt_probe_broker("mqtts://candidate:8883") == Result::Ok);
    assert(last_cfg_stack_size == 8192 && last_cfg_crt_bundle == esp_crt_bundle_attach);
    assert(!mqtt_ha_ready_to_publish() && starts == 7);
    assert(mqtt_ha_ready_to_publish());

    // If INTERNAL heap remains below the TLS floor even after pausing, NoHeap resumes the bridge.
    largest_free = 32 * 1024;
    pause_frees_to = 0;
    s_connected = true;
    retained = "online";
    assert(mqtt_probe_broker("mqtts://candidate:8883") == Result::NoHeap);
    assert(s_bridge_state.load() == BridgeState::ResumeDue);
    assert(!mqtt_ha_ready_to_publish() && starts == 8);
    assert(mqtt_ha_ready_to_publish());

    // MQTTS probe with runtime username + password forwards credentials to esp-mqtt over TLS.
    largest_free = 64 * 1024;
    assert(mqtt_probe_broker("mqtts://candidate:8883", "alice", "s3cr3t pass") == Result::Ok);
    assert(last_cfg_stack_size == 8192 && last_cfg_crt_bundle == esp_crt_bundle_attach);
    assert(last_cfg_username == "alice" && last_cfg_password == "s3cr3t pass");
    assert(!mqtt_ha_ready_to_publish() && mqtt_ha_ready_to_publish());

    // Anonymous probe passes null credential pointers (empty strings).
    assert(mqtt_probe_broker("mqtt://candidate:1883") == Result::Ok);
    assert(last_cfg_username.empty() && last_cfg_password.empty());
    assert(!mqtt_ha_ready_to_publish() && mqtt_ha_ready_to_publish());

    // TLS handshake / cert verification error surfaces as TlsFailed.
    largest_free = 64 * 1024;
    tls_fail = true;
    assert(mqtt_probe_broker("mqtts://candidate:8883") == Result::TlsFailed);
    tls_fail = false;

    // OTA pause/resume lifecycle: only an active MQTTS TLS bridge is paused, reclaiming buffers
    // and task stack before OTA admission while allowing zero-churn ResumeDue -> Paused handoff.
    using OtaPause = tk::MqttOtaPauseResult;
    s_bridge_state.store(BridgeState::Running);
    tk::admission = tk::RuntimeAdmissionState::Booting;
    s_configured = true; s_tls = true; s_connected = true;
    assert(mqtt_ha_pause_for_ota() == OtaPause::Busy);

    tk::admission = tk::RuntimeAdmissionState::Ready;
    s_configured = false; s_tls = true;
    const int stops_before_ota = stops;
    assert(mqtt_ha_pause_for_ota() == OtaPause::NotNeeded && stops == stops_before_ota);

    s_configured = true; s_tls = false;
    assert(mqtt_ha_pause_for_ota() == OtaPause::NotNeeded && stops == stops_before_ota);

    // Active MQTTS bridge stops cleanly, clears retained availability, and yields 20 ms for
    // FreeRTOS idle stack reclamation.
    s_tls = true; s_connected = true; retained = "online";
    largest_free = 48128; pause_frees_to = 106496;
    const TickType_t t_before_ota_pause = now;
    assert(mqtt_ha_pause_for_ota() == OtaPause::Paused);
    assert(stops == stops_before_ota + 1 && !s_connected && retained == "offline");
    assert(largest_free == 106496 && now - t_before_ota_pause == tk::kMqttOtaPauseReclaimMs);
    assert(s_bridge_state.load() == BridgeState::Paused);
    // Already-Paused fails immediately without spinning the bounded wait.
    const TickType_t t_already_paused = now;
    assert(mqtt_ha_pause_for_ota() == OtaPause::Busy && now == t_already_paused);

    // Back-to-back POST /ota/check -> POST /ota/update reclaims ResumeDue -> Paused with zero
    // extra stop/start before publisher_task restarts the TLS client, while still yielding 20 ms
    // so idle can reclaim any just-deleted task stack from a prior probe or OTA worker.
    mqtt_ha_resume_after_ota();
    assert(s_bridge_state.load() == BridgeState::ResumeDue);
    const int starts_before_reclaim = starts;
    const TickType_t t_before_reclaim = now;
    assert(mqtt_ha_pause_for_ota() == OtaPause::Paused);
    assert(stops == stops_before_ota + 1 && starts == starts_before_reclaim);
    assert(now - t_before_reclaim == tk::kMqttOtaPauseReclaimMs);
    assert(!mqtt_ha_ready_to_publish() && starts == starts_before_reclaim);

    // Resuming after OTA hands back to publisher_task; retry on start failure preserves ResumeDue.
    mqtt_ha_resume_after_ota();
    restart_ok = false;
    assert(!mqtt_ha_ready_to_publish() && starts == starts_before_reclaim + 1);
    assert(s_bridge_state.load() == BridgeState::ResumeDue);
    restart_ok = true;
    assert(!mqtt_ha_ready_to_publish() && starts == starts_before_reclaim + 2);
    assert(mqtt_ha_ready_to_publish() && s_bridge_state.load() == BridgeState::Running);

    // Transient outbox drain within the bounded wait still pauses cleanly.
    s_connected = true; retained = "online"; outbox_bytes = 16; outbox_drain_after_polls = 3;
    assert(mqtt_ha_pause_for_ota() == OtaPause::Paused && outbox_bytes == 0);
    mqtt_ha_resume_after_ota();
    assert(!mqtt_ha_ready_to_publish() && mqtt_ha_ready_to_publish());

    // Persistent outbox past the bounded wait returns Busy and leaves the bridge Running.
    s_connected = true; retained = "online"; outbox_bytes = 32; outbox_drain_after_polls = 0;
    const TickType_t t_outbox_busy = now;
    assert(mqtt_ha_pause_for_ota() == OtaPause::Busy);
    assert(now - t_outbox_busy == (tk::kMqttOtaPauseMaxAttempts - 1) * tk::kMqttOtaPauseStepMs);
    assert(s_bridge_state.load() == BridgeState::Running);
    outbox_bytes = 0;

    // Stop failure aborts immediately without retrying and leaves discovery rearmed.
    stop_ok = false; s_need_discovery = false; s_connected = true; retained = "online";
    const TickType_t t_stop_fail = now;
    assert(mqtt_ha_pause_for_ota() == OtaPause::Busy);
    assert(now == t_stop_fail && s_need_discovery && s_bridge_state.load() == BridgeState::Running);
    stop_ok = true;
}
