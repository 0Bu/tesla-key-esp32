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
static std::atomic<bool> s_configured{false}, s_connected{false}, s_need_discovery{false};
static const std::string s_avail = "test/availability";
static std::string retained;
static bool publish_ok = true;
static int outbox_bytes;
static int esp_mqtt_client_get_outbox_size(int) { return outbox_bytes; }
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
static int esp_mqtt_client_stop(int) {
    ++stops;
    // Pinned SDK stop sends DISCONNECT before closing the socket; no will is published.
    if (s_connected) assert(retained == "offline");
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

constexpr char CONFIG_TESLA_MQTT_USERNAME[] = "", CONFIG_TESLA_MQTT_PASSWORD[] = "";
constexpr int MALLOC_CAP_8BIT = 1, MALLOC_CAP_INTERNAL = 2;
static size_t heap_caps_get_largest_free_block(int) { return 64 * 1024; }
enum esp_mqtt_event_id_t {MQTT_EVENT_ANY, MQTT_EVENT_CONNECTED, MQTT_EVENT_DISCONNECTED, MQTT_EVENT_ERROR};
using esp_event_base_t = int;
constexpr int MQTT_ERROR_TYPE_TCP_TRANSPORT = 7;
struct Error { int error_type, esp_tls_stack_err; unsigned esp_tls_cert_verify_flags; };
struct Event { Error* error_handle; };
using esp_mqtt_event_handle_t = Event*;
struct esp_mqtt_client_config_t {
    struct { struct {const char* uri;} address; struct {int crt_bundle_attach;} verification; } broker;
    struct { const char* username; struct {const char* password;} authentication; const char* client_id; } credentials;
    struct { int timeout_ms; bool disable_auto_reconnect; } network;
    struct { int keepalive; } session;
};
constexpr int esp_crt_bundle_attach = 1;
using Callback = void (*)(void*, esp_event_base_t, int32_t, void*);
struct ProbeClient { Callback callback{}; void* context{}; };
using esp_mqtt_client_handle_t = ProbeClient*;
static ProbeClient* esp_mqtt_client_init(esp_mqtt_client_config_t* cfg) {
    // The pinned SDK supplies the live MAC-based client ID when this pointer is null.
    assert(cfg->credentials.client_id == nullptr && cfg->network.timeout_ms > 0);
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
static int esp_mqtt_client_start(ProbeClient* client) {
    assert(!s_configured || s_bridge_state.load() == BridgeState::Paused);
    ++probes;
    Error denial{0, 0, 0};
    Event event{&denial};
    if (!no_reply) client->callback(client->context, 0, refuse ? MQTT_EVENT_ERROR : MQTT_EVENT_CONNECTED, &event);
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
    assert(mqtt_ha_pause_for_probe() && !s_connected && !mqtt_ha_ready_to_publish());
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
}
