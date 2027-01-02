#include "mqtt_ha.hpp"
#include "time_sync.hpp"
#include "config_blob.hpp"
#include "net.hpp"
#include "vehicle_ctrl.hpp"
#include "nvs_storage.hpp"
#include "platform.hpp"
#include "logic/ha_identity.hpp"
#include "logic/mqtt_discovery_registry.hpp"
#include "logic/mqtt_state_lifecycle.hpp"
#include "logic/connect_outcome.hpp"
#include "logic/units.hpp"
#include "logic/link_state.hpp"
#include "task_config.hpp"
#include "logic/mqtt_uri.hpp"
#include "diag_crash.hpp"
#include "mqtt_json_publish.hpp"
#include "mqtt_payloads.hpp"
#include "mqtt_publish_sequence.hpp"
#include "safe_mode.hpp"
#include "runtime_admission.hpp"
#include "stack_watch.hpp"
#include "task_watchdog_subscription.hpp"
#include <esp_heap_caps.h>

#include <atomic>
#include <array>
#include <string>
#include <ctime>
#include <cstring>
#include <exception>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_app_desc.h"
#include "esp_netif.h"
#include <cJSON.h>

static const char* TAG = "mqtt_ha";


// Cumulative broker RE-connects since boot (the first connect of a boot is not counted). Written
// from the esp-mqtt event task, read by the publisher task — an atomic, since neither may take a
// lock on those paths.
static std::atomic<unsigned> s_reconnects{0};

// ─── Module state ─────────────────────────────────────────────────────────────
static esp_mqtt_client_handle_t s_client = nullptr;
static VehicleController*        s_vehicle = nullptr;
static std::atomic<bool>         s_connected{false};
static std::atomic<bool>         s_need_discovery{false};
// atomic: written once in mqtt_ha_start (app_main task), read from the HTTP /status task and
// the MQTT event callback — a cross-task scalar, so atomic gives it a defined value.
static std::atomic<bool>         s_configured{false};
static std::atomic<bool>         s_tls{false};           // connection uses mqtts:// (TLS)
static std::atomic<bool>         s_auth{false};          // credentials configured (fields or legacy userinfo)

// Last connection error, surfaced in /status so the web UI can explain a stuck connection
// (especially a TLS handshake failure, since we never silently fall back to plaintext mqtt).
// An atomic code (mapped to text in mqtt_ha_last_error) avoids locking a string across tasks.
enum MqttErr { ME_NONE = 0, ME_TRANSPORT, ME_TLS, ME_REFUSED, ME_OTHER, ME_CONFIG, ME_AUTH_TLS, ME_AUTH_INVALID };
static std::atomic<int>          s_last_err{ME_NONE};
static std::atomic<bool> s_disconnect_reported{false};

// Resolved config + derived topics (built once in mqtt_ha_start).
static std::string s_uri, s_user, s_pass;     // broker connection
static std::string s_prefix;                   // HA discovery prefix (e.g. "homeassistant")
static std::string s_node;                     // vehicle-stable node id (teslakey_<vin>)
static std::string s_base;                     // state-topic base (<base_prefix>/<node>)
static std::string s_avail;                    // availability (LWT) topic
static std::string s_devname;                  // HA device display name
static std::string s_broker_disp;              // "host:port" for the web UI
static int         s_interval_s = 15;
static bool        s_client_started = false;

// The configuration worker or OTA leases the stopped client; the publisher owns all resume retries.
enum class BridgeState { Running, Publishing, Paused, ResumeDue, Resuming };
static std::atomic<BridgeState> s_bridge_state{BridgeState::Running};

enum class MqttStopPausedResult { Stopped, OutboxBusy, Failed };
static MqttStopPausedResult mqtt_ha_stop_paused_client() noexcept {
    // The SDK can retransmit an unacknowledged retained "online" independently of
    // the publisher. No new QoS 1 writes enter the outbox while the bridge is paused.
    if (esp_mqtt_client_get_outbox_size(s_client) != 0) {
        s_bridge_state.store(BridgeState::Running);
        return MqttStopPausedResult::OutboxBusy;
    }
    // SDK stop sends a clean DISCONNECT, cancelling the broker's last will. Clear
    // the old retained availability first, even when the candidate is another broker.
    // QoS 0 writes to the current connection and cannot replay a stale offline after resume.
    if ((s_connected.load() &&
         esp_mqtt_client_publish(s_client, s_avail.c_str(), "offline", 0, 0, 1) < 0) ||
        esp_mqtt_client_stop(s_client) != ESP_OK) {
        s_need_discovery.store(true);
        s_bridge_state.store(BridgeState::Running);
        return MqttStopPausedResult::Failed;
    }
    s_connected.store(false);
    return MqttStopPausedResult::Stopped;
}

// State topics are indexed by the hardware-free production registry's domain enum.
static std::array<std::string, tk::mqtt::kStateDomainCount> s_topic;

static const std::string& state_topic(tk::mqtt::StateDomain domain) {
    return s_topic[tk::mqtt::state_domain_index(domain)];
}

// What the broker currently holds for each retained state topic. Only the mqtt_pub task reads or
// writes it (publish_state() is its sole user), so it needs no lock. Value-initialised to
// Unknown: right after a boot the broker may still hold pre-reboot readings.
static std::array<tk::mqtt::DomainPublishState, tk::mqtt::kStateDomainCount> s_domain_state{};
static std::atomic<bool> s_reset_domain_state{false};
static tk::TaskWatchdogSubscription* s_pub_watchdog = nullptr;

// ─── Publish helpers ──────────────────────────────────────────────────────────
static bool pub(const char* topic, const char* payload, bool retain = true) {
    if (!s_client || !topic || !payload) return false;
    // Order every in-flight write (especially retained "online") before a probe can
    // retire the bridge. Neither task waits for the other to release this state.
    auto running = BridgeState::Running;
    if (!s_bridge_state.compare_exchange_strong(running, BridgeState::Publishing)) return false;
    const int message_id =
        esp_mqtt_client_publish(s_client, topic, payload, 0, 1, retain ? 1 : 0);
    s_bridge_state.store(BridgeState::Running);
    // Every caller runs on mqtt_pub. Feeding only AFTER the blocking call returns preserves the
    // watchdog's ability to catch a wedged socket while proving progress through a long discovery
    // burst, whose many individually-completed publishes may legitimately outlive one 60 s cycle.
    if (s_pub_watchdog) s_pub_watchdog->feed();
    return message_id >= 0;
}

// Print the complete object before touching a retained topic. The tested seam owns and frees the
// tree and print buffer on every failure; a nullptr tree or print OOM is therefore a hard failure,
// never a partial retained overwrite.
static bool pub_json(const std::string& topic, tk::JsonOwner root) {
    return tk::mqtt_publish_json(
        topic.c_str(), std::move(root), true,
        [](const char* publish_topic, const char* payload, bool retain) {
            return pub(publish_topic, payload, retain);
        });
}

// Retained state topics keep their last message until something replaces it. A domain whose cache
// is not valid must therefore overwrite it once with an empty object (every template renders an
// absent field as `None`, i.e. unknown) instead of silently going quiet — otherwise Home Assistant
// presents the last readings as current again after each reconnect while /status already says
// unknown. The lifecycle decision is host-tested in logic/mqtt_state_lifecycle.hpp.
static bool clear_state_domain(tk::mqtt::StateDomain domain) {
    return pub_json(state_topic(domain), tk::mqtt::build_empty_payload());
}

static tk::mqtt::DomainPublishDecision plan_domain(tk::mqtt::StateDomain domain, bool cache_valid) {
    return tk::mqtt::decide_domain_publish(cache_valid,
                                           s_domain_state[tk::mqtt::state_domain_index(domain)]);
}

// Adopt the planned state only after the publish (or the deliberate skip) succeeded, so a failed
// enqueue is retried on the next cycle.
static void commit_domain(tk::mqtt::StateDomain domain,
                          const tk::mqtt::DomainPublishDecision& step) {
    s_domain_state[tk::mqtt::state_domain_index(domain)] = step.next;
}

// ─── HA discovery ─────────────────────────────────────────────────────────────
static void current_configuration_url(char* out, size_t capacity) {
    if (!out || capacity < 8) return;
    out[0] = '\0';
    esp_netif_t* netif = tk::net_active_netif();
    esp_netif_ip_info_t ip{};
    if (!netif || esp_netif_get_ip_info(netif, &ip) != ESP_OK ||
        ip.ip.addr == 0 || tk::net_active_netif() != netif) return;
    std::memcpy(out, "http://", 7);
    if (!esp_ip4addr_ntoa(&ip.ip, out + 7, capacity - 7)) out[0] = '\0';
}

[[gnu::noinline]] static bool publish_discovery_rows(const char* cfgurl) {
    using Field = tk::mqtt::DiscoveryTextField;
    for (const auto& entry : tk::mqtt::kDiscoveryEntries.packed_rows()) {
        tk::JsonOwner document;
        {
            const std::string uid = tk::mqtt::discovery_unique_id(s_node, entry);
            const std::string value_template = tk::mqtt::discovery_value_template(entry);

            // HA's "lock" device_class is inverted vs every other binary here: it renders ON as
            // "Unlocked" and OFF as "Locked". The host-tested template already applies that inversion
            // and its presence guard; the shared emitter below is the exact production serializer.
            const tk::mqtt::DiscoveryPayload payload{
                tk::mqtt::discovery_optional_text(entry, Field::Name),
                uid.c_str(),
                state_topic(tk::mqtt::discovery_domain(entry)).c_str(),
                s_avail.c_str(),
                value_template.c_str(),
                tk::mqtt::discovery_optional_text(entry, Field::DeviceClass),
                tk::mqtt::discovery_optional_text(entry, Field::Unit),
                tk::mqtt::discovery_optional_text(entry, Field::StateClass),
                tk::mqtt::discovery_optional_text(entry, Field::EntityCategory),
                tk::mqtt::discovery_is_binary(entry),
                s_node.c_str(),
                s_devname.c_str(),
                TK_PLATFORM,
                esp_app_get_description()->version,
                cfgurl[0] ? cfgurl : nullptr,
            };
            document = tk::mqtt::build_discovery_payload(payload);

        }
        if (!document) return false;
        // The tree owns copied strings before temporary UID/template storage is retired.
        const std::string config_topic =
            tk::mqtt::discovery_config_topic(s_prefix, s_node, entry);

        // Retained so HA recreates entities after a restart. A failed builder, print, or broker
        // enqueue stops the round before availability and is retried as a complete discovery pass.
        if (!pub_json(config_topic, std::move(document))) return false;
    }
    // Clear retained discovery topics for retired entities (empty payload per HA MQTT spec).
    for (const auto& retired : tk::mqtt::kRetiredDiscoveryEntries) {
        const std::string retired_topic =
            tk::mqtt::retired_discovery_config_topic(s_prefix, s_node, retired);
        if (!pub(retired_topic.c_str(), "", true)) return false;
    }
    ESP_LOGI(TAG, "published %d HA-discovery configs under %s/",
             static_cast<int>(tk::mqtt::kDiscoveryEntries.size()), s_prefix.c_str());
    return true;
}

static bool publish_discovery() {
    // One bounded address snapshot per round; keep it outside the row builder's frame.
    char cfgurl[24] = {};
    current_configuration_url(cfgurl, sizeof(cfgurl));
    return publish_discovery_rows(cfgurl);
}

// ─── State publish ────────────────────────────────────────────────────────────
// Each domain is published only when its cache is valid, and each numeric field
// only when the car actually reported it (proto3-optional presence flags) — so a
// value the car never sent stays "unknown" in HA rather than reading a phantom 0. A domain whose
// cache is (or becomes) invalid is cleared once with an empty object so the retained readings on
// the broker cannot outlive the RAM cache they came from.
static bool publish_state() {
    if (!s_vehicle) return false;

    // Charge
    {
        ChargeStateResult cs = s_vehicle->get_cached_charge();
        const tk::mqtt::DomainPublishDecision step =
            plan_domain(tk::mqtt::StateDomain::Charge, cs.valid);
        if (step.action == tk::mqtt::DomainPublishAction::Publish) {
            tk::mqtt::ChargePayload payload;
            payload.has_battery_level = tk::charge_battery_level_valid(cs);
            payload.battery_level = cs.battery_level;
            payload.has_usable_battery_level = tk::charge_usable_battery_level_valid(cs);
            payload.usable_battery_level = cs.usable_battery_level;
            payload.has_charge_limit = tk::charge_limit_soc_valid(cs);
            payload.charge_limit = cs.charge_limit_soc;
            payload.has_power = cs.has_charger_power;
            payload.power = cs.charger_power;
            payload.has_amps = tk::charge_amps_valid(cs);
            payload.amps = cs.charging_amps;
            // Tesla reports these imperial; convert to metric for HA (the Tesla-compatible
            // /api path keeps miles for evcc). range: miles → km, rate: mph → km/h.
            payload.has_range = cs.has_battery_range;
            payload.range_km = tk::mi_to_km(cs.battery_range);
            payload.has_rate = cs.has_charge_rate;
            payload.rate_kmh = tk::mph_to_kmh(cs.charge_rate);
            payload.charging_state =
                cs.charging_state.empty() ? nullptr : cs.charging_state.c_str();
            // Extended charge telemetry (read-only enrichment for HA; currents in A, energy in
            // kWh, time in minutes — all native units, no imperial conversion needed).
            payload.has_actual_current = cs.has_actual_current;
            payload.actual_current = cs.charger_actual_current;
            payload.has_voltage = cs.has_voltage;
            payload.voltage = cs.charger_voltage;
            payload.has_current_request = cs.has_current_request;
            payload.current_request = cs.charge_current_request;
            payload.has_phases = cs.has_charger_phases;
            payload.phases = cs.charger_phases;
            payload.has_energy_added = cs.has_energy_added;
            payload.energy_added = cs.charge_energy_added;
            payload.has_minutes_to_full = cs.has_minutes_to_full;
            payload.minutes_to_full = cs.minutes_to_full_charge;
            payload.limit_reason =
                cs.charge_limit_reason.empty() ? nullptr : cs.charge_limit_reason.c_str();
            if (!pub_json(state_topic(tk::mqtt::StateDomain::Charge),
                          tk::mqtt::build_charge_payload(payload)))
                return false;
        } else if (step.action == tk::mqtt::DomainPublishAction::PublishClear) {
            if (!clear_state_domain(tk::mqtt::StateDomain::Charge)) return false;
        }
        commit_domain(tk::mqtt::StateDomain::Charge, step);
    }
    // Climate
    {
        ClimateStateResult cl = s_vehicle->get_cached_climate();
        const tk::mqtt::DomainPublishDecision step =
            plan_domain(tk::mqtt::StateDomain::Climate, cl.valid);
        if (step.action == tk::mqtt::DomainPublishAction::Publish) {
            tk::mqtt::ClimatePayload payload;
            payload.has_inside = cl.has_inside;
            payload.inside = cl.inside_temp;
            payload.has_outside = cl.has_outside;
            payload.outside = cl.outside_temp;
            payload.has_setpoint = cl.has_setpoint;
            payload.setpoint = cl.driver_setpoint;
            payload.has_climate_on = cl.has_climate_on;
            payload.climate_on = cl.is_climate_on;
            payload.has_preconditioning = cl.has_preconditioning;
            payload.preconditioning = cl.is_preconditioning;
            payload.has_cop = cl.has_cop && !cl.cop.empty();
            payload.cop = cl.cop.c_str();
            payload.has_cop_cooling = cl.has_cop_cooling;
            payload.cop_cooling = cl.cop_cooling;
            payload.has_cop_temp = cl.has_cop_temp && !cl.cop_temp.empty();
            payload.cop_temp = cl.cop_temp.c_str();
            payload.has_cop_reason = cl.has_cop_reason && !cl.cop_reason.empty();
            payload.cop_reason = cl.cop_reason.c_str();
            payload.has_front_defrost = cl.has_front_defrost;
            payload.front_defrost = cl.front_defrost;
            payload.has_rear_defrost = cl.has_rear_defrost;
            payload.rear_defrost = cl.rear_defrost;
            payload.has_defrost_mode = cl.has_defrost_mode && !cl.defrost_mode.empty();
            payload.defrost_mode = cl.defrost_mode.c_str();
            if (!pub_json(state_topic(tk::mqtt::StateDomain::Climate),
                          tk::mqtt::build_climate_payload(payload)))
                return false;
        } else if (step.action == tk::mqtt::DomainPublishAction::PublishClear) {
            if (!clear_state_domain(tk::mqtt::StateDomain::Climate)) return false;
        }
        commit_domain(tk::mqtt::StateDomain::Climate, step);
    }
    // Drive
    {
        DriveStateResult dr = s_vehicle->get_cached_drive();
        const tk::mqtt::DomainPublishDecision step =
            plan_domain(tk::mqtt::StateDomain::Drive, dr.valid);
        if (step.action == tk::mqtt::DomainPublishAction::Publish) {
            const tk::mqtt::DrivePayload payload{
                dr.shift_state.empty() ? nullptr : dr.shift_state.c_str(),
                dr.has_odometer,
                dr.odometer_km,
            };
            if (!pub_json(state_topic(tk::mqtt::StateDomain::Drive),
                          tk::mqtt::build_drive_payload(payload)))
                return false;
        } else if (step.action == tk::mqtt::DomainPublishAction::PublishClear) {
            if (!clear_state_domain(tk::mqtt::StateDomain::Drive)) return false;
        }
        commit_domain(tk::mqtt::StateDomain::Drive, step);
    }
    // Tires
    {
        TirePressureResult tp = s_vehicle->get_cached_tires();
        const tk::mqtt::DomainPublishDecision step =
            plan_domain(tk::mqtt::StateDomain::Tires, tp.valid);
        if (step.action == tk::mqtt::DomainPublishAction::Publish) {
            const tk::mqtt::TiresPayload payload{
                tp.has_fl, tp.fl,
                tp.has_fr, tp.fr,
                tp.has_rl, tp.rl,
                tp.has_rr, tp.rr,
                tp.warn,
            };
            if (!pub_json(state_topic(tk::mqtt::StateDomain::Tires),
                          tk::mqtt::build_tires_payload(payload)))
                return false;
        } else if (step.action == tk::mqtt::DomainPublishAction::PublishClear) {
            if (!clear_state_domain(tk::mqtt::StateDomain::Tires)) return false;
        }
        commit_domain(tk::mqtt::StateDomain::Tires, step);
    }
    // Closures
    {
        ClosuresStateResult cz = s_vehicle->get_cached_closures();
        const tk::mqtt::DomainPublishDecision step =
            plan_domain(tk::mqtt::StateDomain::Closures, cz.valid);
        if (step.action == tk::mqtt::DomainPublishAction::Publish) {
            const tk::mqtt::ClosuresPayload payload{
                cz.has_locked,
                cz.locked,
                cz.any_door_open,
                cz.frunk_open,
                cz.trunk_open,
                cz.any_window_open,
                cz.has_user_present,
                cz.user_present,
            };
            if (!pub_json(state_topic(tk::mqtt::StateDomain::Closures),
                          tk::mqtt::build_closures_payload(payload)))
                return false;
        } else if (step.action == tk::mqtt::DomainPublishAction::PublishClear) {
            if (!clear_state_domain(tk::mqtt::StateDomain::Closures)) return false;
        }
        commit_domain(tk::mqtt::StateDomain::Closures, step);
    }
    // Vehicle reachability / sleep state — taken straight from VehicleController::link_state(),
    // the same source the web UI uses, so the two never drift. AWAKE = fresh live telemetry;
    // ASLEEP = no live data AND the car's VCSEC sleep flag has held ASLEEP long enough to be
    // proven (debounced past the COP flap); IDLE = reachable but not provably asleep yet (we
    // stopped polling to let the car sleep and the flag hasn't confirmed) — published as a
    // distinct value, never a phantom "ASLEEP"; UNREACHABLE = the car answers nothing over BLE
    // (driven off / out of range / deep sleep). Nothing heard since boot/re-pair ⇒ cleared (HA
    // shows "unknown").
    {
        // Same mapping the web UI uses, from logic/link_state.hpp (host-tested) so the two
        // never drift. nullptr (Unknown) ⇒ the domain is cleared once (HA shows "unknown").
        const char* ss = tk::link_state_mqtt_str(s_vehicle->link_state());
        const tk::mqtt::DomainPublishDecision step =
            plan_domain(tk::mqtt::StateDomain::Vehicle, ss != nullptr);
        if (step.action == tk::mqtt::DomainPublishAction::Publish) {
            if (!pub_json(state_topic(tk::mqtt::StateDomain::Vehicle),
                          tk::mqtt::build_vehicle_payload(ss)))
                return false;
        } else if (step.action == tk::mqtt::DomainPublishAction::PublishClear) {
            if (!clear_state_domain(tk::mqtt::StateDomain::Vehicle)) return false;
        }
        commit_domain(tk::mqtt::StateDomain::Vehicle, step);
    }
    // Device diagnostics
    {
        tk::mqtt::DevicePayload payload;
        // WiFi signal — OMITTED, not zeroed, on a wired device: HA renders a missing value as
        // "unavailable", whereas a published 0 dBm would be read as an implausibly perfect link.
        int rssi = 0;
        payload.has_wifi_rssi = tk::net_wifi_signal(&rssi, nullptr);
        payload.wifi_rssi = rssi;
        payload.ble_connected = s_vehicle->ble_connected();
        int8_t r = 0;
        payload.has_ble_rssi = s_vehicle->ble_rssi(r);
        payload.ble_rssi = r;
        payload.paired = s_vehicle->has_session();
        payload.session_available = s_vehicle->session_available();
        // Boot time as an ISO-8601 timestamp → HA renders it as auto-scaling relative
        // time ("8 minutes ago" → "2 days ago"), so it's human-readable and each reboot
        // shows as a step change. Only emit once the wall clock is authoritatively synced
        // by NTP, not by browser/restored estimates. Cached once synced so it stays stable per boot.
        static time_t s_boot_epoch = 0;
        static bool   s_latched_via_ntp = false;
        if (clock_is_authoritative()) {
            const bool is_ntp = clock_synced_via_ntp();
            if (s_boot_epoch == 0 || (!s_latched_via_ntp && is_ntp)) {
                time_t now_ = time(nullptr);
                if (tk::historical_date_valid(now_, clock_plausibility_ceiling())) {
                    s_boot_epoch = now_ - (time_t)(esp_timer_get_time() / 1000000);
                    if (is_ntp) s_latched_via_ntp = true;
                }
            }
        }
        char boot_time[32] = {};
        if (s_boot_epoch > 0) {
            struct tm tmv; gmtime_r(&s_boot_epoch, &tmv);
            strftime(boot_time, sizeof(boot_time), "%Y-%m-%dT%H:%M:%S+00:00", &tmv);
            payload.boot_time = boot_time;
        }
        payload.free_heap = (double)heap_caps_get_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        payload.version = esp_app_get_description()->version;

        // INTERNAL caps for all three, matching the heap watchdog and the /heap trend exactly: plain
        // 8BIT would report any PSRAM too and make such a board look permanently healthy.
        payload.largest_block =
            (double)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
        payload.min_free_heap =
            (double)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);

        const auto ci = tk::diag_crash_info_live();
        payload.reset_reason = tk::reset_reason_slug(ci.reset_code);
        payload.reset_reason_code = (double)ci.reset_code;
        // "a dump for THIS build is downloadable right now" — re-read from flash per publish, since
        // GET /coredump?clear=1 can erase it mid-session and a latched `true` would leave HA
        // reporting a crash whose evidence is gone.
        payload.crash_dump = ci.coredump;
        payload.safe_mode = tk::safe_mode_active();
        payload.runtime = tk::runtime_admission_snapshot(); // cached; no SDK/storage/BLE work
        payload.pairing_block_reason = s_vehicle->pairing_block_reason();

        payload.wifi_reconnects = (double)tk::net_reconnect_count();
        payload.mqtt_reconnects = (double)s_reconnects.load();
        // One cached snapshot, no stack probe in telemetry. Nullable per-context fields keep
        // missing/absent observations distinct from a measured conservative lower bound zero.
        payload.stack_context_samples = tk::stack_watch_snapshot();
        if (!pub_json(state_topic(tk::mqtt::StateDomain::Device),
                      tk::mqtt::build_device_payload(payload)))
            return false;
    }
    return true;
}

// ─── MQTT event handler ───────────────────────────────────────────────────────
static void mqtt_event_handler(void*, esp_event_base_t, int32_t event_id, void* event_data) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::MqttEvent);

    // The pinned NoTaskLoop dispatch runs in the current MQTT/client or publisher caller.
    // This lane aggregates those callers; it does not identify one dedicated SDK task.
    // Keep a final boundary so future allocating work cannot unwind into the C dispatcher
    // and terminate the process (issue #204, C-callback boundary).
    try {
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED: {
        // Count RE-connects only: the first connect of a boot is not churn, and counting it would
        // put a permanent 1 on every healthy device and hide the difference from a real flap.
        static bool first = true;
        if (first) first = false; else s_reconnects.fetch_add(1);
        ESP_LOGI(TAG, "connected to broker%s", s_tls.load() ? " (TLS)" : "");
        s_disconnect_reported.store(false, std::memory_order_relaxed);
        s_last_err.store(ME_NONE, std::memory_order_relaxed);    // clear any prior failure now that we're up
        s_reset_domain_state.store(true, std::memory_order_relaxed);
        s_need_discovery.store(true, std::memory_order_relaxed);  // (re)announce discovery + state from the publisher task
        s_connected.store(true, std::memory_order_release);
        break;
    }
    case MQTT_EVENT_DISCONNECTED:
        if (!s_disconnect_reported.exchange(true)) ESP_LOGW(TAG, "disconnected from broker");
        s_connected.store(false, std::memory_order_release);
        break;
    case MQTT_EVENT_ERROR: {
        // Record why the connection failed so /status can explain it. The common case for a
        // credentialed broker is a TLS handshake failure (untrusted cert / wrong port) — we do
        // NOT retry over plaintext, so the user needs to see the reason rather than a silent stall.
        auto* ev = static_cast<esp_mqtt_event_handle_t>(event_data);
        int code = ME_OTHER;
        if (ev && ev->error_handle) {
            switch (ev->error_handle->error_type) {
            case MQTT_ERROR_TYPE_TCP_TRANSPORT:
                code = tk::mqtt_tls_error_present(ev->error_handle->esp_tls_stack_err,
                                                  ev->error_handle->esp_tls_cert_verify_flags) ? ME_TLS : ME_TRANSPORT;
                break;
            case MQTT_ERROR_TYPE_CONNECTION_REFUSED: code = ME_REFUSED;  break;
            default: break;
            }
        }
        if (s_last_err.exchange(code) != code) {
            const auto* h = ev ? ev->error_handle : nullptr;
            ESP_LOGE(TAG, "MQTT err %d (%d/%x)",
                     h ? (int)h->error_type : -1,
                     h ? h->esp_tls_stack_err : 0,
                     h ? (unsigned)h->esp_tls_cert_verify_flags : 0u);
        }
        break;
    }
    default:
        break;
    }
    } catch (...) {
        ESP_LOGE(TAG, "mqtt event handler threw — ignored");
    }
}

// ─── Publisher task ───────────────────────────────────────────────────────────
// Owns all publishing (off the MQTT event-loop task). On (re)connect it pushes the
// discovery configs, the "online" availability, then an immediate state snapshot;
// thereafter it republishes state every s_interval_s.
static bool mqtt_ha_ready_to_publish() noexcept {
    auto state = s_bridge_state.load();
    if (state != BridgeState::ResumeDue) return state == BridgeState::Running;
    if (!s_bridge_state.compare_exchange_strong(state, BridgeState::Resuming)) return false;
    if (esp_mqtt_client_start(s_client) == ESP_OK) {
        s_bridge_state.store(BridgeState::Running);
    } else {
        s_bridge_state.store(BridgeState::ResumeDue);
        ESP_LOGW(TAG, "could not resume MQTT client after pause; retrying");
        vTaskDelay(pdMS_TO_TICKS(5000));
    }
    return false;
}

static void publisher_task(void*) {
    tk::stack_watch_sample(tk::StackWatch::Mqtt); // current task at entry
    tk::StackWatchScope f135_task_exit(tk::StackWatch::Mqtt);

  tk::TaskWatchdogSubscription watchdog;
  try {
    TickType_t last = 0;
    const TickType_t interval = pdMS_TO_TICKS(s_interval_s * 1000);
    tk::PeriodicLogState outage_notice{};

    // Subscribe to the task watchdog: this task performs real, blocking network I/O (a publish over
    // a TLS socket to a broker that may be gone), and a wedge here is silent — HA simply stops
    // receiving, which looks exactly like a device that is off.
    if (!watchdog.subscribe()) {
        ESP_LOGW(TAG, "mqtt_pub could not subscribe to the task watchdog — a wedged publish will no "
                      "longer reboot the device automatically");
    }
    struct ScopedPubWatchdog {
        explicit ScopedPubWatchdog(tk::TaskWatchdogSubscription& w) noexcept { s_pub_watchdog = &w; }
        ~ScopedPubWatchdog() noexcept { s_pub_watchdog = nullptr; }
        ScopedPubWatchdog(const ScopedPubWatchdog&) = delete;
        ScopedPubWatchdog& operator=(const ScopedPubWatchdog&) = delete;
    } pub_watchdog_scope(watchdog);

    while (true) {
        tk::StackWatchScope f135_iteration_exit(tk::StackWatch::Mqtt);
        // UNCONDITIONAL, at the top: not gated on s_connected or on a successful publish, so a long
        // broker outage — during which this task correctly does nothing — can never be mistaken for
        // a hang. What must trip the watchdog is a publish that never returns, not a broker that
        // never answers.
        watchdog.feed();
        // The outer iteration scope records the historical mark after this round, including
        // broker outages, early continues and contained faults, after local guards retire.

        // Iteration-boundary containment (issue #204): publish_discovery()/publish_state()
        // build cJSON + std::string discovery payloads that can throw std::bad_alloc on a
        // fragmented heap. An escape would unwind into the FreeRTOS C task trampoline →
        // std::terminate → reboot; contain it, skip this round, and try again next tick.
        try {
            if (mqtt_ha_ready_to_publish() && s_connected.load(std::memory_order_acquire)) {
                tk::periodic_log_reset(outage_notice);
                if (s_reset_domain_state.exchange(false)) {
                    for (auto& state : s_domain_state) state = tk::mqtt::domain_after_reconnect(state);
                }
                if (s_need_discovery.exchange(false)) {
                    const bool success = tk::mqtt_run_discovery_round(
                        [] { return publish_discovery(); },
                        [] {
                            // Retained and strictly after every discovery config, so HA never sees
                            // an online bridge whose entity set failed to build or enqueue.
                            return pub(s_avail.c_str(), "online");
                        },
                        [] { return publish_state(); },
                        [] { s_need_discovery = true; });
                    if (!success) {
                        ESP_LOGE(TAG, "MQTT discovery publish failed — retrying complete round");
                        vTaskDelay(pdMS_TO_TICKS(5000));
                    } else {
                        last = xTaskGetTickCount();
                    }
                } else if ((xTaskGetTickCount() - last) >= interval) {
                    const bool success = tk::mqtt_run_state_round(
                        [] { return publish_state(); },
                        [] { s_need_discovery = true; });
                    if (!success) {
                        // Re-run discovery too: a state build/print/enqueue failure is evidence that
                        // the retained MQTT surface may be incomplete, not merely a skipped tick.
                        ESP_LOGE(TAG, "MQTT state publish failed — rearming discovery");
                        vTaskDelay(pdMS_TO_TICKS(5000));
                    } else {
                        last = xTaskGetTickCount();
                    }
                }
            } else {
                const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL;
                if (!outage_notice.active) {
                    outage_notice.active = true;
                    outage_notice.last_emit_ms = now_ms;
                } else if (tk::periodic_log_due(outage_notice, now_ms, tk::kAutoPairNoticeRepeatMs)) {
                    ESP_LOGW(TAG, "broker still disconnected (error %d)", s_last_err.load());
                }
            }
        } catch (const std::exception& e) {
            s_need_discovery = true;
            ESP_LOGE(TAG, "mqtt publish iteration threw (%s) — skipping round", e.what());
            vTaskDelay(pdMS_TO_TICKS(5000));
        } catch (...) {
            s_need_discovery = true;
            ESP_LOGE(TAG, "mqtt publish iteration threw (unknown) — skipping round");
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
  } catch (...) {
      s_need_discovery = true;
  }
  // Do not delete a task whose watchdog entry might still exist. An uncertain
  // cleanup parks this task without replaying any publish or discovery round.
  bool reported = false;
  while (!watchdog.release()) {
      if (!reported) {
          reported = true;
          try { ESP_LOGE(TAG, "mqtt publisher parked: watchdog removal unconfirmed"); }
          catch (...) {}
      }
      watchdog.feed(true);
      tk::stack_watch_sample(tk::StackWatch::Mqtt); // owned park after diagnostics/feed
      vTaskDelay(pdMS_TO_TICKS(1000));
  }
  try { ESP_LOGE(TAG, "mqtt publisher stopped after boundary failure"); } catch (...) {}
  tk::stack_watch_sample(tk::StackWatch::Mqtt); // deepest terminal path before self-delete
  vTaskDelete(nullptr);
}

// ─── Public API ───────────────────────────────────────────────────────────────
static void mqtt_ha_cleanup_start_failure() noexcept {
    if (s_client) {
        if (s_client_started) esp_mqtt_client_stop(s_client);
        esp_mqtt_client_destroy(s_client);
        s_client = nullptr;
    }
    s_client_started = false;
    s_connected = false;
    s_need_discovery = false;
    s_tls.store(false);
    s_auth.store(false);
    s_configured.store(false);
}

static bool mqtt_ha_start_impl(VehicleController& vehicle,
                               NvsStorageAdapter& config_store) {
    s_vehicle = &vehicle;

    // Resolve broker URI and credentials: NVS ConfigBlob overrides the Kconfig defaults
    // (seeded only before the first blob save). An empty broker URI leaves MQTT off.
    tk::ConfigBlob stored_cfg;
    if (tk::cfg_load_state(config_store, stored_cfg) == tk::ConfigLoadState::Error) {
        s_last_err.store(ME_CONFIG);
        ESP_LOGE(TAG, "MQTT configuration is unreadable");
        return false;
    }
    s_uri = tk::mqtt_trim(stored_cfg.mqtt_uri);
    s_user = stored_cfg.mqtt_user;
    s_pass = stored_cfg.mqtt_pass;

    if (s_uri.empty()) {
        ESP_LOGI(TAG, "MQTT disabled (no broker configured)");
        s_tls.store(false);
        s_auth.store(false);
        s_configured = false;
        return true;   // nothing to start is a healthy outcome, not a failure
    }
    const tk::MqttConfigError cfg_err = tk::mqtt_validate_runtime_config(s_uri, s_user, s_pass);
    if (cfg_err != tk::MqttConfigError::None) {
        s_last_err.store(cfg_err == tk::MqttConfigError::AuthRequiresTls ? ME_AUTH_TLS : ME_AUTH_INVALID);
        s_tls.store(false);
        s_auth.store(false);
        s_configured.store(false);
        ESP_LOGE(TAG, "MQTT configuration rejected (%s) — bridge disabled",
                 tk::mqtt_config_error_reason(cfg_err));
        return false;
    }
    s_prefix = CONFIG_TESLA_MQTT_DISCOVERY_PREFIX;

    // Scheme (credential-aware TLS default) — the rule lives in logic/mqtt_uri.hpp, because
    // /set_mqtt's save-time pre-flight has to dial the SAME URI this does. A probe that succeeded
    // against a differently-derived URI would be a green check for a broker the bridge never
    // connects to, which is worse than no check at all.
    const bool has_auth = !s_user.empty() || !s_pass.empty() || tk::mqtt_uri_has_userinfo(s_uri);
    s_uri = tk::mqtt_effective_uri(s_uri, has_auth);
    s_tls = tk::mqtt_uri_is_tls(s_uri);
    s_auth = has_auth;
    // Status, UI defaults and logs receive only the credential-free authority. Keep s_uri intact
    // for the client itself: removing userinfo there would break authentication.
    s_broker_disp = tk::mqtt_broker_display(s_uri);
    s_interval_s = CONFIG_TESLA_MQTT_PUBLISH_INTERVAL_S;
    if (s_interval_s < 5) s_interval_s = 5;

    // Every HA identity surface must survive replacement of the ESP32 board: discovery topic,
    // state topic, unique_id and device identifier all derive from s_node. The VIN identifies the
    // vehicle those entities describe and is already strictly validated before pairing. Using the
    // board's eFuse MAC here created a second 54-entity device on every board replacement.
    const std::string& vin = vehicle.vin();
    s_node = tk::ha_node_id_from_vin(vin);
    if (s_node.empty()) {
        // Setup-mode fallback only. A configured vehicle always has a plausible VIN, but MQTT is
        // optional and may have been provisioned first. Do not collapse all such devices onto one
        // shared node while the VIN is absent; /set_vin reboots and selects the stable identity.
        uint8_t mac[6] = {0};
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        char node[24];
        snprintf(node, sizeof(node), "teslakey_%02x%02x%02x", mac[3], mac[4], mac[5]);
        s_node = node;
        ESP_LOGW(TAG, "plausible VIN unavailable — HA identity temporarily uses this board");
    }

    std::string base_prefix = CONFIG_TESLA_MQTT_BASE_TOPIC;
    if (base_prefix.empty()) base_prefix = "tesla-key";
    s_base  = base_prefix + "/" + s_node;
    s_avail = s_base + "/availability";
    for (size_t i = 0; i < tk::mqtt::kStateDomainCount; ++i) {
        const auto domain = static_cast<tk::mqtt::StateDomain>(i);
        s_topic[i] = tk::mqtt::discovery_state_topic(s_base, domain);
    }

    // Device display name + a clickable link back to this device's web UI.
    s_devname = "Tesla Key";
    if (vin.size() == 17) s_devname += " (" + vin + ")";

    // esp-mqtt v5 nested config struct. LWT marks us "offline" if the link drops.
    esp_mqtt_client_config_t cfg = {};
    cfg.broker.address.uri          = s_uri.c_str();
    // For mqtts:// verify the broker certificate against the bundled CA roots (same trust store
    // as OTA). A broker presenting an untrusted/self-signed cert fails the handshake and the
    // bridge stays disconnected with an error in /status — we never downgrade to plaintext.
    if (s_tls) cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.task.stack_size = tk::mqtt_client_task_stack_bytes(s_tls);
    if (!s_user.empty()) cfg.credentials.username = s_user.c_str();
    if (!s_pass.empty()) cfg.credentials.authentication.password = s_pass.c_str();
    cfg.session.last_will.topic     = s_avail.c_str();
    cfg.session.last_will.msg       = "offline";
    cfg.session.last_will.qos       = 1;
    cfg.session.last_will.retain    = 1;
    cfg.session.keepalive           = 30;

    // Check every resource; on any failure unwind the partially-created client and fall back to
    // the disabled state so the public status honestly reports not-configured/not-connected (an
    // OPTIONAL subsystem must degrade visibly, never half-run).
    s_client = esp_mqtt_client_init(&cfg);
    if (!s_client) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed — MQTT bridge disabled (degraded)");
        s_configured.store(false);
        return false;
    }
    if (esp_mqtt_client_register_event(s_client, MQTT_EVENT_ANY, mqtt_event_handler, nullptr) != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_register_event failed — MQTT bridge disabled (degraded)");
        mqtt_ha_cleanup_start_failure();
        return false;
    }
    if (esp_mqtt_client_start(s_client) != ESP_OK) {
        ESP_LOGE(TAG, "esp_mqtt_client_start failed — MQTT bridge disabled (degraded)");
        mqtt_ha_cleanup_start_failure();
        return false;
    }
    s_client_started = true;
    if (xTaskCreate(publisher_task, "mqtt_pub", 6144, nullptr, tk::kPrioMqttPub, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "publisher task creation failed — MQTT bridge disabled (degraded)");
        mqtt_ha_cleanup_start_failure();
        return false;
    }

    // Release-publish the immutable topic/configuration strings only after the complete bridge
    // is live. Concurrent HTTP readers see disabled defaults until this point.
    s_configured.store(true);
    ESP_LOGI(TAG, "MQTT bridge started → %s (base topic %s, HA prefix %s)",
             s_broker_disp.c_str(), s_base.c_str(), s_prefix.c_str());
    return true;
}

bool mqtt_ha_start(VehicleController& vehicle, NvsStorageAdapter& config_store) {
    try {
        return mqtt_ha_start_impl(vehicle, config_store);
    } catch (const std::exception& e) {
        mqtt_ha_cleanup_start_failure();
        ESP_LOGE(TAG, "MQTT initialization threw (%s); bridge disabled", e.what());
    } catch (...) {
        mqtt_ha_cleanup_start_failure();
        ESP_LOGE(TAG, "MQTT initialization threw (unknown); bridge disabled");
    }
    return false;
}

bool mqtt_ha_pause_for_probe() noexcept {
    // HTTP starts before the optional bridge. Wait for startup to settle before treating
    // the absence of a configured client as permission to use its ID.
    if (tk::runtime_admission_state() == tk::RuntimeAdmissionState::Booting) return false;
    if (!s_configured.load()) return true;
    auto running = BridgeState::Running;
    if (!s_bridge_state.compare_exchange_strong(running, BridgeState::Paused)) return false;
    if (mqtt_ha_stop_paused_client() != MqttStopPausedResult::Stopped) return false;
    // Yield briefly so FreeRTOS Idle reclaims the stopped mqtt_task stack (8 KiB for MQTTS)
    // before the probe worker samples INTERNAL largest free block and allocates its client.
    vTaskDelay(pdMS_TO_TICKS(tk::kMqttOtaPauseReclaimMs));
    return true;
}

void mqtt_ha_resume_after_probe() noexcept {
    auto paused = BridgeState::Paused;
    s_bridge_state.compare_exchange_strong(paused, BridgeState::ResumeDue);
}

tk::MqttOtaPauseResult mqtt_ha_pause_for_ota() noexcept {
    if (tk::runtime_admission_state() == tk::RuntimeAdmissionState::Booting) {
        return tk::MqttOtaPauseResult::Busy;
    }
    if (!tk::mqtt_ota_pause_needed(s_configured.load(), s_tls.load()) || !s_client) {
        return tk::MqttOtaPauseResult::NotNeeded;
    }
    // Wait briefly for an in-flight publish, QoS 1 outbox drain, or in-progress resume so
    // routine telemetry does not race OTA admission. Never wait on an already-Paused bridge.
    for (unsigned attempt = 0; attempt < tk::kMqttOtaPauseMaxAttempts; ++attempt) {
        auto state = s_bridge_state.load();
        if (state == BridgeState::ResumeDue) {
            // Reclaim an already-stopped client (e.g. POST /ota/update immediately after
            // POST /ota/check or a broker probe) before publisher_task restarts it — zero TLS
            // churn, still yielding briefly so idle can reclaim any just-deleted task stack.
            if (s_bridge_state.compare_exchange_strong(state, BridgeState::Paused)) {
                vTaskDelay(pdMS_TO_TICKS(tk::kMqttOtaPauseReclaimMs));
                return tk::MqttOtaPauseResult::Paused;
            }
            continue;
        }
        if (state == BridgeState::Running) {
            if (s_bridge_state.compare_exchange_strong(state, BridgeState::Paused)) {
                const auto stopped = mqtt_ha_stop_paused_client();
                if (stopped == MqttStopPausedResult::Stopped) {
                    vTaskDelay(pdMS_TO_TICKS(tk::kMqttOtaPauseReclaimMs));
                    return tk::MqttOtaPauseResult::Paused;
                }
                if (stopped == MqttStopPausedResult::Failed) {
                    return tk::MqttOtaPauseResult::Busy;
                }
            }
        } else if (state == BridgeState::Paused) {
            return tk::MqttOtaPauseResult::Busy;
        }
        if (attempt + 1 < tk::kMqttOtaPauseMaxAttempts) {
            vTaskDelay(pdMS_TO_TICKS(tk::kMqttOtaPauseStepMs));
        }
    }
    return tk::MqttOtaPauseResult::Busy;
}

void mqtt_ha_resume_after_ota() noexcept {
    mqtt_ha_resume_after_probe();
}

bool mqtt_ha_configured() { return s_configured.load(); }
bool mqtt_ha_connected()  { return s_configured.load() && s_connected.load(); }
bool mqtt_ha_tls()        { return s_configured.load() && s_tls.load(); }
bool mqtt_ha_auth()       { return s_configured.load() && s_auth.load(); }
std::string mqtt_ha_broker() { return s_configured.load() ? s_broker_disp : std::string{}; }

// Human-readable last connection error ("" when none / connected). Surfaced in /status.
std::string mqtt_ha_last_error() {
    const int err = s_last_err.load();
    if (err == ME_CONFIG) return "stored configuration is unreadable";
    if (err == ME_AUTH_TLS) return tk::mqtt_config_error_reason(tk::MqttConfigError::AuthRequiresTls);
    if (err == ME_AUTH_INVALID) return "stored MQTT credentials are invalid";
    if (!s_configured.load() || s_connected.load()) return {};
    switch (err) {
    case ME_TRANSPORT: return "transport error (DNS, host or port?)";
    case ME_TLS:       return "TLS handshake or certificate verification failed";
    case ME_REFUSED:   return "broker refused connection (credentials?)";
    case ME_OTHER:     return "connection error";
    default:           return {};
    }
}
