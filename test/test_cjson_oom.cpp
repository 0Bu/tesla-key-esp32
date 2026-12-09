#include "json_builder.hpp"
#include "json_http_reply.hpp"
#include "http_effect_reply.hpp"
#include "logic/json_syntax.hpp"
#include "logic/status_model.hpp"
#include "mcp_json_payloads.hpp"
#include "ota_manifest.hpp"
#include "status_json_emitter.hpp"

#include <cJSON.h>

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

// Passive provider only: the actual production emitter helper below is included unchanged.
namespace status_snapshot_fixture {
tk::stack_sample::Snapshot next{};
size_t calls{0};
}
namespace tk {
stack_sample::Snapshot stack_watch_snapshot() noexcept {
    ++status_snapshot_fixture::calls;
    return status_snapshot_fixture::next;
}
}

namespace {

size_t checks = 0;
size_t allocation_attempt = 0;
size_t fail_at = 0;
size_t live_allocations = 0;
size_t live_bytes = 0;
size_t peak_live_bytes = 0;

struct alignas(std::max_align_t) AllocationHeader {
    size_t size;
};

#define CHECK(condition)                                                         \
    do {                                                                         \
        ++checks;                                                                \
        if (!(condition)) {                                                      \
            std::cerr << "FAIL " << __FILE__ << ':' << __LINE__ << ": "         \
                      << #condition << '\n';                                     \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

void* tracked_malloc(size_t size) {
    ++allocation_attempt;
    if (fail_at != 0 && allocation_attempt == fail_at) return nullptr;
    AllocationHeader* header = static_cast<AllocationHeader*>(
        std::malloc(sizeof(AllocationHeader) + size));
    if (!header) return nullptr;
    header->size = size;
    ++live_allocations;
    live_bytes += size;
    if (live_bytes > peak_live_bytes) peak_live_bytes = live_bytes;
    return header + 1;
}

void tracked_free(void* value) {
    if (!value) return;
    CHECK(live_allocations > 0);
    AllocationHeader* header = static_cast<AllocationHeader*>(value) - 1;
    CHECK(live_bytes >= header->size);
    live_bytes -= header->size;
    --live_allocations;
    std::free(header);
}

void reset_allocator(size_t failure) {
    CHECK(live_allocations == 0);
    CHECK(live_bytes == 0);
    allocation_attempt = 0;
    fail_at = failure;
    peak_live_bytes = 0;
}

struct HttpReplySpy {
    bool json_type{false};
    bool status_set{false};
    int status{200};
    int status_at_send{-1};
    size_t send_calls{0};
    char body[4096]{};

    void set_json_type() noexcept { json_type = true; }
    void set_status(int value) noexcept {
        status_set = true;
        status = value;
    }
    int send(const char* value) noexcept {
        ++send_calls;
        status_at_send = status_set ? status : 200;
        if (!value) {
            body[0] = '\0';
            return -1;
        }
        std::strncpy(body, value, sizeof(body) - 1);
        body[sizeof(body) - 1] = '\0';
        return 0;
    }
};

tk::JsonOwner build_status_fixture() {
    tk::status::Inputs inputs;
    inputs.ip = "192.0.2.1";
    inputs.vin = "5YJ00000000000000";
    inputs.version = "0.0.0-test";
    inputs.key_present = true;
    inputs.key_fingerprint = "AA:BB:CC:DD:EE:FF";
    inputs.key_created = 1750000000;
    inputs.paired = true;
    inputs.sessions.vcsec = {true, true, tk::SessionSaveState::Error};
    inputs.sessions.infotainment = {true, true, tk::SessionSaveState::Confirmed};
    inputs.paired_at = 1750000100;
    inputs.reauth = true;
    inputs.wifi_connected = true;
    inputs.wifi_ssid = "fixture";
    inputs.wifi_rssi = -61;
    inputs.wifi_std = "Wi-Fi 6";
    inputs.wifi_rolled_back = true;
    inputs.eth_link = true;
    inputs.eth_speed_mbps = 100;
    inputs.eth_full_duplex = true;
    inputs.mqtt_configured = true;
    inputs.mqtt_connected = true;
    inputs.mqtt_tls = true;
    inputs.mqtt_broker = "mqtts://broker.example.invalid:8883";
    inputs.mqtt_error = "last bounded broker error";
    inputs.syslog_configured = true;
    inputs.syslog_resolved = true;
    inputs.syslog_reachable = true;
    inputs.syslog_host = "syslog.example.invalid";
    inputs.syslog_port = 514;
    inputs.syslog_error = "last bounded syslog error";
    inputs.ble_connected = true;
    inputs.ble_scanning = true;
    inputs.have_ble_rssi = true;
    inputs.ble_rssi = -62;
    inputs.ble_addr = "00:11:22:33:44:55";
    inputs.ble_phase = "connecting";
    inputs.ble_phase_s = 19;
    inputs.link = tk::LinkState::Awake;
    inputs.vcsec_sleep = "AWAKE";
    inputs.climate.valid = true;
    inputs.climate.has_inside = inputs.climate.has_outside = inputs.climate.has_setpoint = true;
    inputs.climate.inside_temp = 21.5;
    inputs.climate.outside_temp = 8.5;
    inputs.climate.driver_setpoint = 20.0;
    inputs.climate.has_climate_on = inputs.climate.has_preconditioning = true;
    inputs.climate.is_climate_on = true;
    inputs.climate.is_preconditioning = false;
    inputs.climate.has_cop = inputs.climate.has_cop_cooling = true;
    inputs.climate.cop = "On";
    inputs.climate.cop_cooling = false;
    inputs.climate.has_cop_temp = inputs.climate.has_cop_reason = true;
    inputs.climate.cop_temp = "Medium";
    inputs.climate.cop_reason = "available";
    inputs.climate.has_front_defrost = inputs.climate.has_rear_defrost = true;
    inputs.climate.front_defrost = inputs.climate.rear_defrost = false;
    inputs.climate.has_defrost_mode = true;
    inputs.climate.defrost_mode = "Off";
    inputs.drive.valid = true;
    inputs.drive.shift_state = "P";
    inputs.drive.has_odometer = true;
    inputs.drive.odometer_km = 12345.5;
    inputs.tires.valid = true;
    inputs.tires.has_fl = inputs.tires.has_fr = inputs.tires.has_rl = inputs.tires.has_rr = true;
    inputs.tires.fl = 2.7;
    inputs.tires.fr = 2.8;
    inputs.tires.rl = 2.9;
    inputs.tires.rr = 3.0;
    inputs.closures.valid = true;
    inputs.closures.has_locked = true;
    inputs.closures.locked = true;
    inputs.closures.has_user_present = true;
    inputs.closures.user_present = true;
    inputs.charge.valid = true;
    inputs.have_charge_age = true;
    inputs.charge_age_s = 0;
    inputs.charge.has_battery_level = true;
    inputs.charge.battery_level = 63;
    inputs.charge.charging_state = "Charging";
    inputs.charge.has_charge_limit_soc = inputs.charge.has_charger_power = true;
    inputs.charge.charge_limit_soc = 80;
    inputs.charge.charger_power = 11;
    inputs.charge.has_charging_amps = inputs.charge.has_actual_current = true;
    inputs.charge.charging_amps = 16;
    inputs.charge.charger_actual_current = 15;
    inputs.charge.has_voltage = inputs.charge.has_charger_phases = true;
    inputs.charge.charger_voltage = 231;
    inputs.charge.charger_phases = 3;
    inputs.have_last_seen = true;
    inputs.last_seen_s = 7;
    inputs.last_reboot = "heap:2";
    inputs.board_mac = "02:00:00:00:00:01";
    inputs.free_heap = 16384;
    inputs.min_free_heap = 12288;
    inputs.largest_block = 8192;
    inputs.uptime_s = 123456;
    inputs.wifi_reconnects = 4;
    inputs.reset_reason = "power_on";
    status_snapshot_fixture::next = {};
    status_snapshot_fixture::next[0] = tk::stack_sample::merge(status_snapshot_fixture::next[0], 0, 4096);
    status_snapshot_fixture::next[0] = tk::stack_sample::merge(status_snapshot_fixture::next[0], 1, 3072);
    status_snapshot_fixture::next[0] = tk::stack_sample::merge(status_snapshot_fixture::next[0], 2, 2048);
    status_snapshot_fixture::next[0] = tk::stack_sample::merge(status_snapshot_fixture::next[0], 3, 1024);
    inputs.have_crash = true;
    inputs.crash_reason = "panic";
    inputs.crash_reason_code = 3;
    inputs.crash_fault = true;
    inputs.crash_coredump = true;
    inputs.crash_summary_available = true;
    inputs.crash_artifact_present = inputs.crash_raw_available = true;
    inputs.crash_checksum_verified = true;
    inputs.crash_dump_identity = tk::DumpIdentity::VerifiedCurrent;
    inputs.crash_truncated = inputs.crash_isr = true;
    inputs.crash_corrupted = true;
    inputs.crash_task = "vehicle";
    inputs.crash_pc = 0x40001234;
    inputs.crash_backtrace = {0x40001234, 0x40005678, 0x40009abc, 0x4000def0};
    inputs.crash_elf_sha256 =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

    const size_t before = status_snapshot_fixture::calls;
    tk::JsonOwner result(tk::emit_status_object(inputs));
    CHECK(status_snapshot_fixture::calls == before + 1);
    return result;
}

void test_status_emitter_structure_guards() {
    reset_allocator(0);
    {
        tk::JsonBuilder json;
        tk::StatusJsonEmitter emitter(json);
        for (size_t i = 1; i < tk::StatusJsonEmitter::kStackCapacity; ++i) {
            emitter.obj_begin("nested");
        }
        for (size_t i = 1; i < tk::StatusJsonEmitter::kStackCapacity; ++i) {
            emitter.obj_end();
        }
        tk::JsonOwner root = emitter.finish();
        CHECK(root != nullptr);
    }
    CHECK(live_allocations == 0);

    reset_allocator(0);
    {
        tk::JsonBuilder json;
        tk::StatusJsonEmitter emitter(json);
        for (size_t i = 0; i < tk::StatusJsonEmitter::kStackCapacity + 1; ++i) {
            emitter.obj_begin("overflow");
        }
        CHECK(emitter.finish() == nullptr);
    }
    CHECK(live_allocations == 0);

    reset_allocator(0);
    {
        tk::JsonBuilder json;
        tk::StatusJsonEmitter emitter(json);
        emitter.obj_end();
        CHECK(emitter.finish() == nullptr);
    }
    CHECK(live_allocations == 0);

    reset_allocator(0);
    {
        tk::JsonBuilder json;
        tk::StatusJsonEmitter emitter(json);
        emitter.arr_begin("open");
        CHECK(emitter.finish() == nullptr);
    }
    CHECK(live_allocations == 0);
}

// Inputs of one /vehicle_data reply. Mirrors the handler's cache reads: the charge result, the
// climate snapshot plus its window/age inputs (tk::climate_cache_usable), and the drive snapshot.
struct VehicleDataFixture {
    bool preconditioning = true;
    bool has_preconditioning = true;
    bool charge_ok = true;
    bool climate_valid = true;
    bool active_window = false;
    bool have_climate_age = true;
    uint32_t climate_age_s = 0;
    bool drive_valid = true;
    bool has_odometer = true;
    float odometer_km = 1609.344f;   // 1000 mi
    float energy = 12.5f;
};

tk::VehicleDataEndpoints select_endpoints(std::string_view endpoints) {
    return endpoints.empty() ? tk::parse_vehicle_data_endpoints({})
                             : tk::parse_vehicle_data_endpoint_list(endpoints);
}

tk::JsonOwner build_vehicle_data_fixture(std::string_view endpoints,
                                         const VehicleDataFixture& in = {},
                                         tk::LinkState link = tk::LinkState::Awake) {
    const auto selected = select_endpoints(endpoints);
    ChargeStateResult charge{};
    charge.valid = true;
    charge.has_battery_level = charge.has_charge_limit_soc = charge.has_charging_amps = true;
    charge.charging_state = "Charging";
    charge.battery_level = 63;
    charge.charge_limit_soc = 80;
    charge.charging_amps = 16;
    charge.battery_range = 280.5f;
    charge.minutes_to_full_charge = 45;
    charge.charge_energy_added = in.energy;
    charge.has_energy_added = true;
    ClimateStateResult climate{};
    climate.valid = in.climate_valid;
    climate.has_preconditioning = in.has_preconditioning;
    climate.is_preconditioning = in.preconditioning;
    DriveStateResult drive{};
    drive.valid = in.drive_valid;
    drive.has_odometer = in.has_odometer;
    drive.odometer_km = in.odometer_km;
    tk::JsonBuilder json;
    tk::StatusJsonEmitter e(json);
    e.obj_begin("response");
    e.str("vin", "<VIN>");
    e.obj_begin("response");
    if (selected.charge_state) {
        e.obj_begin("charge_state");
        tk::emit_vehicle_charge_state(charge, link, e);
        e.obj_end();
    }
    bool climate_ok = false;
    if (selected.climate_state) {
        e.obj_begin("climate_state");
        tk::emit_vehicle_climate_state(climate, e);
        climate_ok = tk::climate_cache_usable(climate.valid, in.active_window, in.have_climate_age,
                                              in.climate_age_s);
        e.obj_end();
    }
    bool drive_ok = false;
    if (selected.drive_state) {
        e.obj_begin("drive_state");
        const tk::VehicleDriveData snapshot = tk::vehicle_drive_data(drive);
        tk::emit_vehicle_drive_state(snapshot, e);
        drive_ok = tk::vehicle_drive_available(snapshot);
        e.obj_end();
    }
    e.obj_end();
    const bool ok = tk::vehicle_data_available(selected, in.charge_ok, climate_ok, drive_ok);
    e.boolean("result", ok);
    e.str("reason", ok ? "success" : "stale or unavailable");
    e.obj_end();
    return e.finish();
}

tk::JsonOwner build_rest_fixture() { return build_vehicle_data_fixture("charge_state"); }
tk::JsonOwner build_unreachable_rest_fixture() {
    return build_vehicle_data_fixture("charge_state", {}, tk::LinkState::Unreachable);
}
tk::JsonOwner build_climate_fixture() { return build_vehicle_data_fixture("climate_state"); }
tk::JsonOwner build_drive_fixture() { return build_vehicle_data_fixture("drive_state"); }
tk::JsonOwner build_combined_fixture() {
    return build_vehicle_data_fixture("charge_state;climate_state");
}
tk::JsonOwner build_all_domains_fixture() {
    return build_vehicle_data_fixture("charge_state;climate_state;drive_state");
}

// Print and reparse with the actual pinned cJSON: its in-memory Number type alone would
// miss the regression, because NaN/infinity become null only when cJSON prints them.
void check_wire_number(tk::JsonOwner root, const char* key, double expected) {
    CHECK(root != nullptr);
    tk::JsonPrintOwner printed(cJSON_PrintUnformatted(root.get()));
    CHECK(printed != nullptr);
    tk::JsonOwner parsed(cJSON_Parse(printed.get()));
    CHECK(parsed != nullptr);
    const cJSON* number = cJSON_GetObjectItemCaseSensitive(parsed.get(), key);
    CHECK(cJSON_IsNumber(number));
    CHECK(std::isfinite(number->valuedouble));
    // The wire values originate as protobuf floats. cJSON may choose 15 decimal digits;
    // require exact recovery of that float, rather than unrelated double-print precision.
    CHECK(static_cast<float>(number->valuedouble) == static_cast<float>(expected));
}

void test_vehicle_data_numeric_domain() {
    struct NumberCase { float input; double expected; };
    const NumberCase cases[] = {
        {std::numeric_limits<float>::quiet_NaN(), 0.0},
        {std::numeric_limits<float>::infinity(), 0.0},
        {-std::numeric_limits<float>::infinity(), 0.0},
        {0.0f, 0.0}, {-0.0f, 0.0}, {12.5f, 12.5}, {-3.25f, -3.25},
        {std::numeric_limits<float>::max(), std::numeric_limits<float>::max()},
        {std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()},
        {std::numeric_limits<float>::denorm_min(), std::numeric_limits<float>::denorm_min()},
    };
    struct ChargeField { float ChargeStateResult::* member; const char* key; };
    const ChargeField charge_fields[] = {
        {&ChargeStateResult::charger_power, "charger_power"},
        {&ChargeStateResult::charge_rate, "charge_rate"},
        {&ChargeStateResult::charge_energy_added, "charge_energy_added"},
        {&ChargeStateResult::battery_range, "battery_range"},
    };
    for (const auto& field : charge_fields) {
        for (const auto& sample : cases) {
            reset_allocator(0);
            {
                ChargeStateResult charge{};
                charge.valid = true;
                charge.*(field.member) = sample.input;
                tk::JsonBuilder json;
                tk::StatusJsonEmitter emitter(json);
                tk::emit_vehicle_charge_state(charge, tk::LinkState::Awake, emitter);
                check_wire_number(emitter.finish(), field.key, sample.expected);
            }
            CHECK(live_allocations == 0);
        }
    }
    for (bool present : {false, true}) {
        for (bool plausible : {false, true}) {
            reset_allocator(0);
            {
                ChargeStateResult charge{};
                charge.valid = true;
                charge.has_battery_level = charge.has_charge_limit_soc = charge.has_charging_amps = present;
                charge.battery_level = plausible ? 0.0f : std::numeric_limits<float>::quiet_NaN();
                charge.charge_limit_soc = plausible ? 80.0f : 0.0f;
                charge.charging_amps = plausible ? 0 : -1;
                tk::JsonBuilder json;
                tk::StatusJsonEmitter emitter(json);
                tk::emit_vehicle_charge_state(charge, tk::LinkState::Awake, emitter);
                const auto root = emitter.finish();
                const tk::JsonPrintOwner wire(cJSON_PrintUnformatted(root.get()));
                CHECK(wire != nullptr);
                const auto parsed = tk::json_owner(cJSON_Parse(wire.get()));
                CHECK(parsed != nullptr);
                for (const char* key : {"battery_level", "charge_limit_soc", "charge_amps"}) {
                    const auto* item = cJSON_GetObjectItemCaseSensitive(parsed.get(), key);
                    if (present && plausible) {
                        CHECK(cJSON_IsNumber(item));
                        CHECK(item->valuedouble == (std::strcmp(key, "charge_limit_soc") == 0 ? 80 : 0));
                    } else {
                        CHECK(cJSON_IsNull(item));
                    }
                }
            }
            CHECK(live_allocations == 0);
        }
    }
    struct ClimateField { float ClimateStateResult::* member; const char* key; };
    const ClimateField climate_fields[] = {
        {&ClimateStateResult::inside_temp, "inside_temp"},
        {&ClimateStateResult::outside_temp, "outside_temp"},
        {&ClimateStateResult::driver_setpoint, "driver_temp_setting"},
    };
    for (const auto& field : climate_fields) {
        for (const auto& sample : cases) {
            for (bool projected : {false, true}) {
                reset_allocator(0);
                {
                    ClimateStateResult climate{};
                    climate.valid = true;
                    climate.*(field.member) = sample.input;
                    tk::JsonBuilder json;
                    tk::StatusJsonEmitter emitter(json);
                    if (projected) tk::emit_vehicle_climate_state(tk::vehicle_climate_data(climate), emitter);
                    else tk::emit_vehicle_climate_state(climate, emitter);
                    check_wire_number(emitter.finish(), field.key, sample.expected);
                }
                CHECK(live_allocations == 0);
            }
        }
    }
    for (const auto& sample : cases) {
        // Conversion is independently covered by the ordinary drive fixtures. Here, verify
        // its output is always a number, including absent/invalid inputs and float extremes.
        for (bool present : {false, true}) {
            reset_allocator(0);
            {
                tk::VehicleDriveData drive{};
                drive.valid = true;
                drive.has_odometer = present;
                drive.odometer_km = sample.input;
                tk::JsonBuilder json;
                tk::StatusJsonEmitter emitter(json);
                tk::emit_vehicle_drive_state(drive, emitter);
                auto root = emitter.finish();
                const double expected = present && std::isfinite(sample.input) && sample.input > 0
                    ? static_cast<float>(tk::km_to_mi(sample.input)) : 0.0;
                check_wire_number(std::move(root), "odometer", expected);
            }
            CHECK(live_allocations == 0);
        }
    }
}

void check_charge_percentages(const ChargeStateResult& charge, tk::LinkState link,
                              std::optional<float> battery, std::optional<float> usable) {
    reset_allocator(0);
    {
        tk::JsonBuilder json;
        tk::StatusJsonEmitter emitter(json);
        tk::emit_vehicle_charge_state(charge, link, emitter);
        auto root = emitter.finish();
        CHECK(root != nullptr);
        auto wire = tk::JsonPrintOwner(cJSON_PrintUnformatted(root.get()));
        CHECK(wire != nullptr);
        auto parsed = tk::json_owner(cJSON_Parse(wire.get()));
        CHECK(parsed != nullptr);
        auto check = [&](const char* key, std::optional<float> expected) {
            const auto* value = cJSON_GetObjectItemCaseSensitive(parsed.get(), key);
            if (expected) {
                CHECK(cJSON_IsNumber(value));
                CHECK(static_cast<float>(value->valuedouble) == *expected);
            } else {
                CHECK(cJSON_IsNull(value));
            }
        };
        check("battery_level", battery);
        check("usable_battery_level", usable);
    }
    CHECK(live_allocations == 0);
}

void test_vehicle_charge_percentages() {
    struct Sample { bool present; float value; std::optional<float> expected; };
    const Sample samples[] = {
        {false, 0, std::nullopt},
        {false, 42, std::nullopt}, // A previously filled value without a presence tag.
        {true, 0, 0},
        {true, 37.5f, 37.5f},
        {true, 100, 100},
        {true, -0.5f, std::nullopt},
        {true, 100.5f, std::nullopt},
        {true, std::numeric_limits<float>::quiet_NaN(), std::nullopt},
        {true, std::numeric_limits<float>::infinity(), std::nullopt},
        {true, -std::numeric_limits<float>::infinity(), std::nullopt},
    };
    for (const auto& battery : samples) {
        for (const auto& usable : samples) {
            ChargeStateResult charge{};
            charge.valid = true;
            charge.has_battery_level = battery.present;
            charge.battery_level = battery.value;
            charge.has_usable_battery_level = usable.present;
            charge.usable_battery_level = usable.value;
            check_charge_percentages(charge, tk::LinkState::Awake, battery.expected,
                                     usable.expected ? usable.expected : battery.expected);
            check_charge_percentages(charge, tk::LinkState::Unreachable, std::nullopt, std::nullopt);
        }
    }
    // A failed read still uses the legacy 503 envelope with numeric placeholders.
    check_charge_percentages({}, tk::LinkState::Awake, 0, 0);
    check_charge_percentages({}, tk::LinkState::Unreachable, 0, 0);
}

void test_evcc_vehicle_data_fields() {
    for (const char* endpoints : {"", "charge_state", "climate_state", "drive_state",
                                  "charge_state;climate_state", "climate_state%3Bcharge_state",
                                  "charge_state;drive_state", "climate_state;drive_state",
                                  "charge_state;climate_state;drive_state",
                                  "drive_state%3Bclimate_state%3Bcharge_state"}) {
        const auto selected = select_endpoints(endpoints);
        for (bool preconditioning : {false, true}) {
            reset_allocator(0);
            {
                VehicleDataFixture in;
                in.preconditioning = preconditioning;
                tk::JsonOwner root = build_vehicle_data_fixture(endpoints, in);
                CHECK(root != nullptr);
                const cJSON* outer = cJSON_GetObjectItemCaseSensitive(root.get(), "response");
                const cJSON* response = cJSON_GetObjectItemCaseSensitive(outer, "response");
                CHECK(cJSON_IsObject(response));
                CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(outer, "result")));
                const cJSON* charge = cJSON_GetObjectItemCaseSensitive(response, "charge_state");
                const cJSON* climate = cJSON_GetObjectItemCaseSensitive(response, "climate_state");
                const cJSON* drive = cJSON_GetObjectItemCaseSensitive(response, "drive_state");
                // These are the actual jq paths consumed by the standard evcc template.
                if (selected.charge_state) {
                    for (const char* field : {"battery_level", "charge_amps", "charge_limit_soc",
                                               "battery_range", "minutes_to_full_charge"}) {
                        CHECK(cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(charge, field)));
                    }
                    const cJSON* status = cJSON_GetObjectItemCaseSensitive(charge, "charging_state");
                    CHECK(cJSON_IsString(status));
                    CHECK(std::strcmp(status->valuestring, "Charging") == 0);
                    const cJSON* energy = cJSON_GetObjectItemCaseSensitive(charge, "charge_energy_added");
                    CHECK(cJSON_IsNumber(energy));
                    CHECK(energy->valuedouble == 12.5);
                } else {
                    CHECK(charge == nullptr);
                }
                if (selected.climate_state) {
                    const cJSON* value = cJSON_GetObjectItemCaseSensitive(climate, "is_preconditioning");
                    CHECK(cJSON_IsBool(value));
                    CHECK(static_cast<bool>(cJSON_IsTrue(value)) == preconditioning);
                    CHECK(cJSON_IsBool(cJSON_GetObjectItemCaseSensitive(climate, "is_climate_on")));
                    for (const char* field : {"inside_temp", "outside_temp", "driver_temp_setting"}) {
                        CHECK(cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(climate, field)));
                    }
                } else {
                    CHECK(climate == nullptr);
                }
                if (selected.drive_state) {
                    // evcc scales the odometer by 1.60934, so it must be miles (1609.344 km = 1000 mi).
                    const cJSON* odometer = cJSON_GetObjectItemCaseSensitive(drive, "odometer");
                    CHECK(cJSON_IsNumber(odometer));
                    CHECK(odometer->valuedouble > 999.9 && odometer->valuedouble < 1000.1);
                    CHECK(cJSON_GetObjectItemCaseSensitive(drive, "shift_state") == nullptr);
                } else {
                    CHECK(drive == nullptr);
                }
            }
            CHECK(live_allocations == 0);
        }
    }
}

// The default selection stays charge_state + climate_state; drive_state is opt-in.
void test_evcc_default_selection_excludes_drive() {
    reset_allocator(0);
    {
        tk::JsonOwner root = build_vehicle_data_fixture("");
        const cJSON* outer = cJSON_GetObjectItemCaseSensitive(root.get(), "response");
        const cJSON* response = cJSON_GetObjectItemCaseSensitive(outer, "response");
        CHECK(cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(response, "charge_state")));
        CHECK(cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(response, "climate_state")));
        CHECK(cJSON_GetObjectItemCaseSensitive(response, "drive_state") == nullptr);
    }
    CHECK(live_allocations == 0);
}

void test_evcc_energy_zero() {
    reset_allocator(0);
    {
        VehicleDataFixture in;
        in.preconditioning = false;
        in.energy = 0;
        tk::JsonOwner root = build_vehicle_data_fixture("charge_state", in);
        const cJSON* outer = cJSON_GetObjectItemCaseSensitive(root.get(), "response");
        const cJSON* response = cJSON_GetObjectItemCaseSensitive(outer, "response");
        const cJSON* charge = cJSON_GetObjectItemCaseSensitive(response, "charge_state");
        const cJSON* energy = cJSON_GetObjectItemCaseSensitive(charge, "charge_energy_added");
        CHECK(cJSON_IsNumber(energy));
        CHECK(energy->valuedouble == 0);
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(outer, "result")));
    }
    CHECK(live_allocations == 0);
}

// An unreported is_preconditioning is false (TeslaBleHttpProxy parity), not a failed read.
void test_evcc_absent_preconditioning_is_false_success() {
    for (const char* endpoints : {"climate_state", "charge_state;climate_state", ""}) {
        reset_allocator(0);
        {
            VehicleDataFixture in;
            in.has_preconditioning = false;
            in.preconditioning = true;   // a stale value must not leak through an absent field
            tk::JsonOwner root = build_vehicle_data_fixture(endpoints, in);
            const cJSON* outer = cJSON_GetObjectItemCaseSensitive(root.get(), "response");
            const cJSON* response = cJSON_GetObjectItemCaseSensitive(outer, "response");
            const cJSON* climate = cJSON_GetObjectItemCaseSensitive(response, "climate_state");
            const cJSON* value = cJSON_GetObjectItemCaseSensitive(climate, "is_preconditioning");
            CHECK(cJSON_IsBool(value));
            CHECK(cJSON_IsFalse(value));
            CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(outer, "result")));
        }
        CHECK(live_allocations == 0);
    }
}

// Inside the active window an old climate sample is not live: result false, 503 upstream.
void test_evcc_stale_in_window_climate_fails() {
    constexpr uint32_t limit = tk::kActiveClimateStateMaxAgeS;
    struct Case { bool window; bool have_age; uint32_t age; bool usable; };
    for (const Case c : {Case{true, true, 0, true}, Case{true, true, limit, true},
                         Case{true, true, limit + 1, false}, Case{true, false, 0, false},
                         // Outside the window the last-known value stays usable.
                         Case{false, true, limit + 1, true}, Case{false, false, 0, true}}) {
        for (const char* endpoints : {"climate_state", "charge_state;climate_state",
                                      "charge_state;climate_state;drive_state"}) {
            reset_allocator(0);
            {
                VehicleDataFixture in;
                in.active_window = c.window;
                in.have_climate_age = c.have_age;
                in.climate_age_s = c.age;
                tk::JsonOwner root = build_vehicle_data_fixture(endpoints, in);
                const cJSON* outer = cJSON_GetObjectItemCaseSensitive(root.get(), "response");
                const cJSON* result = cJSON_GetObjectItemCaseSensitive(outer, "result");
                CHECK(cJSON_IsBool(result));
                CHECK(static_cast<bool>(cJSON_IsTrue(result)) == c.usable);
                // The typed climate fields are still emitted; only availability decides the status.
                const cJSON* response = cJSON_GetObjectItemCaseSensitive(outer, "response");
                CHECK(cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(response, "climate_state")));
            }
            CHECK(live_allocations == 0);
        }
        // A stale climate sample never fails a read that did not select climate.
        reset_allocator(0);
        {
            VehicleDataFixture in;
            in.active_window = c.window;
            in.have_climate_age = c.have_age;
            in.climate_age_s = c.age;
            tk::JsonOwner root = build_vehicle_data_fixture("charge_state;drive_state", in);
            const cJSON* outer = cJSON_GetObjectItemCaseSensitive(root.get(), "response");
            CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(outer, "result")));
        }
        CHECK(live_allocations == 0);
    }
}

void test_evcc_vehicle_data_failure_matrix() {
    constexpr uint32_t limit = tk::kActiveClimateStateMaxAgeS;
    for (const char* endpoints : {"charge_state", "climate_state", "drive_state",
                                  "charge_state;climate_state", "charge_state;drive_state",
                                  "climate_state;drive_state",
                                  "charge_state;climate_state;drive_state"}) {
        const auto selected = tk::parse_vehicle_data_endpoint_list(endpoints);
        for (bool charge_ok : {false, true}) {
            for (bool climate_valid : {false, true}) {
                for (bool active_window : {false, true}) {
                    for (uint32_t age : {uint32_t{0}, limit, limit + 1}) {
                        for (bool drive_valid : {false, true}) {
                            for (bool has_odometer : {false, true}) {
                                reset_allocator(0);
                                {
                                    VehicleDataFixture in;
                                    in.preconditioning = false;
                                    in.charge_ok = charge_ok;
                                    in.climate_valid = climate_valid;
                                    in.active_window = active_window;
                                    in.climate_age_s = age;
                                    in.drive_valid = drive_valid;
                                    in.has_odometer = has_odometer;
                                    tk::JsonOwner root = build_vehicle_data_fixture(endpoints, in);
                                    // Spelled out independently of tk::climate_cache_usable().
                                    const bool climate_usable =
                                        climate_valid && (!active_window || age <= limit);
                                    const bool expected =
                                        (!selected.charge_state || charge_ok) &&
                                        (!selected.climate_state || climate_usable) &&
                                        (!selected.drive_state || (drive_valid && has_odometer));
                                    const cJSON* outer =
                                        cJSON_GetObjectItemCaseSensitive(root.get(), "response");
                                    const cJSON* result =
                                        cJSON_GetObjectItemCaseSensitive(outer, "result");
                                    CHECK(cJSON_IsBool(result));
                                    CHECK(static_cast<bool>(cJSON_IsTrue(result)) == expected);
                                    const cJSON* reason =
                                        cJSON_GetObjectItemCaseSensitive(outer, "reason");
                                    CHECK(cJSON_IsString(reason));
                                    CHECK(std::strcmp(reason->valuestring,
                                                      expected ? "success" : "stale or unavailable") == 0);
                                    if (selected.drive_state && !has_odometer) {
                                        // evcc rejects <= 0, so an absent odometer must read 0.
                                        const cJSON* response =
                                            cJSON_GetObjectItemCaseSensitive(outer, "response");
                                        const cJSON* drive =
                                            cJSON_GetObjectItemCaseSensitive(response, "drive_state");
                                        const cJSON* odometer =
                                            cJSON_GetObjectItemCaseSensitive(drive, "odometer");
                                        CHECK(cJSON_IsNumber(odometer));
                                        CHECK(odometer->valuedouble == 0);
                                    }
                                }
                                CHECK(live_allocations == 0);
                            }
                        }
                    }
                }
            }
        }
    }
}

tk::JsonOwner build_mcp_result_fixture() {
    tk::mcp_json::RpcId id;
    id.kind = tk::mcp_json::RpcIdKind::Number;
    id.number = 7;
    return tk::mcp_json::build_result_envelope(
        id, tk::mcp_json::build_tool_result("command succeeded", false));
}

tk::JsonOwner build_mcp_max_safe_id_fixture() {
    tk::mcp_json::RpcId id;
    id.kind = tk::mcp_json::RpcIdKind::Number;
    id.number = tk::kJsonSafeIntegerMax;
    return tk::mcp_json::build_error_envelope(id, -32600, "fixture");
}

tk::JsonOwner build_mcp_error_fixture() {
    tk::mcp_json::RpcId id;
    id.kind = tk::mcp_json::RpcIdKind::String;
    std::strcpy(id.string, "request-1");
    return tk::mcp_json::build_error_envelope(id, -32602, "invalid params");
}

tk::JsonOwner build_tools_list_fixture() {
    tk::mcp_json::RpcId id;
    id.kind = tk::mcp_json::RpcIdKind::String;
    std::strcpy(id.string, "tools-list-gate");
    return tk::mcp_json::build_result_envelope(
        id, tk::mcp_json::build_tools_list_result());
}

tk::JsonOwner build_vehicle_state_fixture() {
    tk::mcp_json::VehicleStatePayload state;
    state.vin = "5YJ00000000000000";
    state.paired = true;
    state.session_available = true;
    state.charge_available = true;
    state.link = "awake";
    state.has_last_seen = true;
    state.last_seen_s = 5;
    state.has_soc = true;
    state.soc = 63;
    state.charging_state = "Charging";
    state.has_charge_limit = true;
    state.charge_limit = 80;
    state.has_charge_amps = true;
    state.charge_amps = 16;
    state.has_charger_power = true;
    state.charger_power_kw = 11;
    tk::mcp_json::RpcId id;
    id.kind = tk::mcp_json::RpcIdKind::Number;
    id.number = 8;
    return tk::mcp_json::build_result_envelope(
        id, tk::mcp_json::build_vehicle_state_result(state));
}

template <typename Build>
void exhaust_every_allocation(const char* name, Build build) {
    reset_allocator(0);
    size_t allocation_count = 0;
    {
        tk::JsonOwner root = build();
        CHECK(root != nullptr);
        allocation_count = allocation_attempt;
        CHECK(allocation_count > 0);
    }
    CHECK(live_allocations == 0);

    for (size_t nth = 1; nth <= allocation_count; ++nth) {
        reset_allocator(nth);
        {
            tk::JsonOwner root = build();
            CHECK(root == nullptr);
        }
        CHECK(live_allocations == 0);
    }
    std::cout << "  " << name << ": " << allocation_count << " allocation stages\n";
}

template <typename Build>
void exhaust_build_and_print(const char* name, Build build, const char* oom_body) {
    reset_allocator(0);
    size_t build_allocations = 0;
    size_t total_allocations = 0;
    {
        HttpReplySpy transport;
        tk::JsonOwner root = build();
        CHECK(root != nullptr);
        build_allocations = allocation_attempt;
        CHECK(tk::json_http_reply(transport, std::move(root), 200, oom_body) == 0);
        total_allocations = allocation_attempt;
        CHECK(transport.json_type);
        CHECK(transport.send_calls == 1);
        CHECK(transport.status_at_send == 200);
        CHECK(std::strcmp(transport.body, oom_body) != 0);
        CHECK(total_allocations > build_allocations);  // Print stage is part of the matrix.
    }
    CHECK(live_allocations == 0);

    for (size_t nth = 1; nth <= total_allocations; ++nth) {
        reset_allocator(nth);
        {
            HttpReplySpy transport;
            CHECK(tk::json_http_reply(transport, build(), 200, oom_body) == 0);
            // Neither a partially built body nor a default-200 can escape: the shared production
            // seam performs exactly one fallback send, after setting 503.
            CHECK(transport.json_type);
            CHECK(transport.send_calls == 1);
            CHECK(transport.status_at_send == 503);
            CHECK(std::strcmp(transport.body, oom_body) == 0);
        }
        CHECK(live_allocations == 0);
    }

    reset_allocator(0);
    {
        HttpReplySpy transport;
        CHECK(tk::json_http_reply(transport, build(), 409, oom_body) == 0);
        CHECK(transport.send_calls == 1);
        CHECK(transport.status_at_send == 409);
        CHECK(std::strcmp(transport.body, oom_body) != 0);
    }
    CHECK(live_allocations == 0);
    std::cout << "  " << name << ": " << total_allocations
              << " build+print allocation stages\n";
}

size_t tools_list_released_bytes(const char* body,
                                 tk::mcp_json::RpcIdStatus expected,
                                 tk::mcp_json::RpcId* captured = nullptr) {
    reset_allocator(0);
    const tk::JsonRawNumberId raw_numeric_id =
        tk::json_top_level_numeric_id(body, std::strlen(body));
    size_t peak = 0;
    {
        tk::JsonOwner msg(cJSON_Parse(body));
        CHECK(msg != nullptr);
        peak = peak_live_bytes;
        tk::mcp_json::RpcId id;
        const auto status = tk::mcp_json::capture_id(
            cJSON_GetObjectItemCaseSensitive(msg.get(), "id"), raw_numeric_id, id);
        CHECK(status == expected);
        const cJSON* method = cJSON_GetObjectItemCaseSensitive(msg.get(), "method");
        CHECK(cJSON_IsString(method));
        CHECK(std::strcmp(method->valuestring, "tools/list") == 0);
        msg.reset();
        CHECK(live_allocations == 0);
        CHECK(live_bytes == 0);
        if (captured) *captured = id;
    }
    CHECK(live_allocations == 0);
    CHECK(live_bytes == 0);
    return peak;
}

void test_max_tools_list_input_lifetime() {
    static constexpr char minimal[] =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/list\"}";
    char maximal[2049]{};
    static constexpr char prefix[] =
        "{\"jsonrpc\":\"2.0\",\"id\":\"12345678901234567890123456789012"
        "12345678901234567890123456789012\",\"method\":\"tools/list\",\"padding\":\"";
    static constexpr char suffix[] = "\"}";
    const size_t prefix_len = std::strlen(prefix);
    const size_t suffix_len = std::strlen(suffix);
    CHECK(prefix_len + suffix_len < 2048);
    std::memcpy(maximal, prefix, prefix_len);
    std::memset(maximal + prefix_len, 'x', 2048 - prefix_len - suffix_len);
    std::memcpy(maximal + 2048 - suffix_len, suffix, suffix_len);
    maximal[2048] = '\0';
    CHECK(std::strlen(maximal) == 2048);

    tk::mcp_json::RpcId captured;
    const size_t small_peak = tools_list_released_bytes(
        minimal, tk::mcp_json::RpcIdStatus::Valid);
    const size_t large_peak = tools_list_released_bytes(
        maximal, tk::mcp_json::RpcIdStatus::Valid, &captured);
    CHECK(large_peak > small_peak);
    CHECK(captured.kind == tk::mcp_json::RpcIdKind::String);
    CHECK(std::strlen(captured.string) == tk::mcp_json::kMaxStringIdBytes);

    char oversized[2049]{};
    static constexpr char oversized_prefix[] =
        "{\"jsonrpc\":\"2.0\",\"id\":\"";
    static constexpr char oversized_suffix[] = "\",\"method\":\"tools/list\"}";
    const size_t op = std::strlen(oversized_prefix);
    const size_t os = std::strlen(oversized_suffix);
    std::memcpy(oversized, oversized_prefix, op);
    std::memset(oversized + op, 'y', 2048 - op - os);
    std::memcpy(oversized + 2048 - os, oversized_suffix, os);
    oversized[2048] = '\0';
    CHECK(tools_list_released_bytes(oversized, tk::mcp_json::RpcIdStatus::Invalid) > 0);
    CHECK(tools_list_released_bytes(
              "{\"jsonrpc\":\"2.0\",\"id\":{\"nested\":[1,2,3]},"
              "\"method\":\"tools/list\"}",
              tk::mcp_json::RpcIdStatus::Invalid) > 0);
    CHECK(tools_list_released_bytes(
              "{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"tools/list\"}",
              tk::mcp_json::RpcIdStatus::Invalid) > 0);
    std::cout << "  MCP max-body tools/list: " << large_peak
              << " peak input bytes reduced to 0 before response build\n";
}

tk::mcp_json::RpcRequestEnvelope inspect_request(const char* body) {
    const tk::JsonRawNumberId raw_numeric_id =
        tk::json_top_level_numeric_id(body, std::strlen(body));
    tk::mcp_json::RpcRequestEnvelope result;
    {
        tk::JsonOwner request(cJSON_Parse(body));
        CHECK(request != nullptr);
        result = tk::mcp_json::inspect_request_envelope(request.get(), raw_numeric_id);
    }
    CHECK(live_allocations == 0);
    CHECK(live_bytes == 0);
    return result;
}

void check_numeric_id_echo(const char* request_body, int64_t expected,
                           const char* expected_reply) {
    const auto request = inspect_request(request_body);
    CHECK(request.status == tk::mcp_json::RpcRequestStatus::Valid);
    CHECK(request.id_status == tk::mcp_json::RpcIdStatus::Valid);
    CHECK(request.id.kind == tk::mcp_json::RpcIdKind::Number);
    CHECK(request.id.number == expected);
    {
        tk::JsonOwner reply =
            tk::mcp_json::build_error_envelope(request.id, -32600, "fixture");
        CHECK(reply != nullptr);
        tk::JsonPrintOwner printed(cJSON_PrintUnformatted(reply.get()));
        CHECK(printed != nullptr);
        CHECK(std::strcmp(printed.get(), expected_reply) == 0);
        tk::JsonOwner echoed(cJSON_Parse(printed.get()));
        CHECK(echoed != nullptr);
        const cJSON* echoed_id = cJSON_GetObjectItemCaseSensitive(echoed.get(), "id");
        CHECK(cJSON_IsNumber(echoed_id));
        CHECK(echoed_id->valuedouble == static_cast<double>(expected));
        const cJSON* error = cJSON_GetObjectItemCaseSensitive(echoed.get(), "error");
        CHECK(cJSON_IsObject(error));
        CHECK(cJSON_GetObjectItemCaseSensitive(error, "code")->valueint == -32600);
    }
    CHECK(live_allocations == 0);
    CHECK(live_bytes == 0);
}

void test_rpc_request_envelope() {
    using tk::mcp_json::RpcIdKind;
    using tk::mcp_json::RpcIdStatus;
    using tk::mcp_json::RpcRequestStatus;

    reset_allocator(0);
    check_numeric_id_echo(
        "{\"jsonrpc\":\"2.0\",\"id\":9007199254740991,\"method\":\"ping\"}",
        tk::kJsonSafeIntegerMax,
        "{\"jsonrpc\":\"2.0\",\"id\":9007199254740991,\"error\":"
        "{\"code\":-32600,\"message\":\"fixture\"}}");
    check_numeric_id_echo(
        "{\"jsonrpc\":\"2.0\",\"id\":-9007199254740991,\"method\":\"ping\"}",
        -tk::kJsonSafeIntegerMax,
        "{\"jsonrpc\":\"2.0\",\"id\":-9007199254740991,\"error\":"
        "{\"code\":-32600,\"message\":\"fixture\"}}");
    check_numeric_id_echo(
        "{\"jsonrpc\":\"2.0\",\"\\u0069d\":17,\"method\":\"ping\"}", 17,
        "{\"jsonrpc\":\"2.0\",\"id\":17,\"error\":"
        "{\"code\":-32600,\"message\":\"fixture\"}}");
    check_numeric_id_echo(
        "{\"jsonrpc\":\"2.0\",\"i\\u0064\":18,\"method\":\"ping\"}", 18,
        "{\"jsonrpc\":\"2.0\",\"id\":18,\"error\":"
        "{\"code\":-32600,\"message\":\"fixture\"}}");

    for (const char* body : {
             "{\"jsonrpc\":\"2.0\",\"id\":9007199254740992,\"method\":\"ping\"}",
             "{\"jsonrpc\":\"2.0\",\"id\":9007199254740993,\"method\":\"ping\"}",
             "{\"jsonrpc\":\"2.0\",\"id\":-9007199254740992,\"method\":\"ping\"}",
             "{\"jsonrpc\":\"2.0\",\"id\":1.5,\"method\":\"ping\"}",
             "{\"jsonrpc\":\"2.0\",\"id\":1e-400,\"method\":\"ping\"}",
             "{\"jsonrpc\":\"2.0\",\"id\":1e3,\"method\":\"ping\"}",
             "{\"jsonrpc\":\"2.0\",\"id\":9007199254740990.5,"
             "\"method\":\"ping\"}",
             "{\"jsonrpc\":\"2.0\",\"id\":-0,\"method\":\"ping\"}",
             "{\"jsonrpc\":\"2.0\",\"\\u0069\\u0064\":1e3,"
             "\"method\":\"ping\"}"}) {
        const auto request = inspect_request(body);
        CHECK(request.status == RpcRequestStatus::InvalidId);
        CHECK(request.id_status == RpcIdStatus::Invalid);
        CHECK(request.id.kind == RpcIdKind::Missing);
    }

    for (double nonfinite : {std::nan(""), HUGE_VAL, -HUGE_VAL}) {
        {
            // Construct the malformed node without cJSON_CreateNumber(NaN)'s own
            // float-to-int UB. This tests capture_id's defensive input domain.
            tk::JsonOwner value(cJSON_CreateNumber(0));
            CHECK(value != nullptr);
            value->valuedouble = nonfinite;
            tk::mcp_json::RpcId id;
            const tk::JsonRawNumberId invalid_raw{0, tk::JsonRawNumberStatus::InvalidNumber};
            CHECK(tk::mcp_json::capture_id(value.get(), invalid_raw, id) == RpcIdStatus::Invalid);
            CHECK(id.kind == RpcIdKind::Missing);
        }
        CHECK(live_allocations == 0);
    }

    for (const char* body : {
             "{\"id\":17,\"method\":\"ping\"}",
             "{\"jsonrpc\":\"1.0\",\"id\":17,\"method\":\"ping\"}",
             "{\"jsonrpc\":2.0,\"id\":17,\"method\":\"ping\"}"}) {
        const auto request = inspect_request(body);
        CHECK(request.status == RpcRequestStatus::InvalidVersion);
        CHECK(request.id_status == RpcIdStatus::Valid);
        CHECK(request.id.kind == RpcIdKind::Number && request.id.number == 17);
    }

    {
        const auto notification = inspect_request(
            "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}");
        CHECK(notification.status == RpcRequestStatus::Valid);
        CHECK(notification.id_status == RpcIdStatus::Missing);
        CHECK(notification.id.kind == RpcIdKind::Missing);
    }
    {
        const auto invalid_null = inspect_request(
            "{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"ping\"}");
        CHECK(invalid_null.status == RpcRequestStatus::InvalidId);
        CHECK(invalid_null.id_status == RpcIdStatus::Invalid);
        CHECK(invalid_null.id.kind == RpcIdKind::Missing);
    }

    for (const char* body : {
             "{\"jsonrpc\":\"2.0\",\"jsonrpc\":\"1.0\",\"id\":19,"
             "\"method\":\"ping\"}",
             "{\"jsonrpc\":\"2.0\",\"id\":20,\"method\":\"ping\","
             "\"method\":\"tools/call\"}",
             "{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
             "\"params\":{\"name\":\"set_charging_amps\",\"arguments\":"
             "{\"amps\":16,\"amps\":17}}}",
             "{\"jsonrpc\":\"2.0\",\"id\":22,\"\\u006dethod\":\"ping\","
             "\"method\":\"tools/list\"}"}) {
        const auto request = inspect_request(body);
        CHECK(request.status == RpcRequestStatus::DuplicateKey);
        CHECK(request.id_status == RpcIdStatus::Valid);
        CHECK(request.id.kind == RpcIdKind::Number);
    }
    {
        const auto duplicate_id = inspect_request(
            "{\"jsonrpc\":\"2.0\",\"id\":23,\"id\":24,\"method\":\"ping\"}");
        CHECK(duplicate_id.status == RpcRequestStatus::DuplicateKey);
        CHECK(duplicate_id.id_status == RpcIdStatus::Invalid);
        CHECK(duplicate_id.id.kind == RpcIdKind::Missing);
    }
    {
        const auto escaped_duplicate_id = inspect_request(
            "{\"jsonrpc\":\"2.0\",\"id\":25,\"\\u0069d\":26,"
            "\"method\":\"ping\"}");
        CHECK(escaped_duplicate_id.status == RpcRequestStatus::DuplicateKey);
        CHECK(escaped_duplicate_id.id_status == RpcIdStatus::Invalid);
        CHECK(escaped_duplicate_id.id.kind == RpcIdKind::Missing);
    }

    CHECK(live_allocations == 0);
    CHECK(live_bytes == 0);
}

std::string raw_string_document(const char* bytes, size_t length) {
    return std::string("{\"text\":\"") + std::string(bytes, length) + "\"}";
}

void test_raw_utf8_before_cjson() {
    static constexpr char valid_scalars[] =
        "\xc2\xa2" "\xe2\x82\xac" "\xf0\x90\x8d\x88";
    const std::string valid = raw_string_document(valid_scalars, sizeof(valid_scalars) - 1);
    reset_allocator(0);
    int parser_calls = 0;
    {
        const auto parsed = tk::json_materialize<cJSON>(
            valid.c_str(), valid.size(), [&](const char* text) {
                ++parser_calls;
                return cJSON_Parse(text);
            });
        CHECK(parsed.status == tk::JsonMaterializeStatus::Ok);
        tk::JsonOwner owner(parsed.root);
        CHECK(owner != nullptr);
    }
    CHECK(parser_calls == 1);
    CHECK(live_allocations == 0);

    struct InvalidUtf8 {
        const char* bytes;
        size_t length;
    };
    static constexpr char lone_continuation[] = "\x80";
    static constexpr char bad_lead[] = "\xc0\x80";
    static constexpr char truncated[] = "\xf0\x90\x80";
    static constexpr char overlong[] = "\xe0\x80\x80";
    static constexpr char surrogate[] = "\xed\xa0\x80";
    static constexpr char above_unicode[] = "\xf4\x90\x80\x80";
    const InvalidUtf8 invalid[] = {
        {lone_continuation, sizeof(lone_continuation) - 1},
        {bad_lead, sizeof(bad_lead) - 1},
        {truncated, sizeof(truncated) - 1},
        {overlong, sizeof(overlong) - 1},
        {surrogate, sizeof(surrogate) - 1},
        {above_unicode, sizeof(above_unicode) - 1},
    };
    for (const InvalidUtf8& raw : invalid) {
        const std::string body = raw_string_document(raw.bytes, raw.length);
        reset_allocator(0);
        parser_calls = 0;
        const auto parsed = tk::json_materialize<cJSON>(
            body.c_str(), body.size(), [&](const char* text) {
                ++parser_calls;
                return cJSON_Parse(text);
            });
        CHECK(parsed.status == tk::JsonMaterializeStatus::Malformed);
        CHECK(parsed.root == nullptr);
        CHECK(parser_calls == 0);
        CHECK(allocation_attempt == 0);
        CHECK(live_allocations == 0);
    }
}

void test_real_parser_oom() {
    static constexpr char body[] =
        "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\","
        "\"params\":{\"name\":\"set_charging_amps\",\"arguments\":{\"charging_amps\":16}}}";

    reset_allocator(0);
    size_t allocation_count = 0;
    {
        const auto parsed = tk::json_materialize<cJSON>(
            body, std::strlen(body), [](const char* text) { return cJSON_Parse(text); });
        CHECK(parsed.status == tk::JsonMaterializeStatus::Ok);
        tk::JsonOwner owner(parsed.root);
        allocation_count = allocation_attempt;
    }
    CHECK(live_allocations == 0);

    for (size_t nth = 1; nth <= allocation_count; ++nth) {
        reset_allocator(nth);
        const auto parsed = tk::json_materialize<cJSON>(
            body, std::strlen(body), [](const char* text) { return cJSON_Parse(text); });
        CHECK(parsed.status == tk::JsonMaterializeStatus::NoMemory);
        CHECK(parsed.root == nullptr);
        CHECK(live_allocations == 0);
    }
    std::cout << "  real cJSON_Parse: " << allocation_count << " allocation stages\n";
}

void test_embedded_nul_rejected_before_cjson() {
    static constexpr char body[] =
        "{\"jsonrpc\":\"2.0\",\"id\":\"a\\u0000b\",\"method\":\"tools/list\"}";
    reset_allocator(0);
    int parser_calls = 0;
    const auto parsed = tk::json_materialize<cJSON>(
        body, std::strlen(body), [&](const char* text) {
            ++parser_calls;
            return cJSON_Parse(text);
        });
    CHECK(parsed.status == tk::JsonMaterializeStatus::UnsupportedNul);
    CHECK(parsed.root == nullptr);
    CHECK(parser_calls == 0);
    CHECK(allocation_attempt == 0);
    CHECK(live_allocations == 0);
}

void test_ota_manifest_inspector() {
    using Status = tk::OtaManifestInspectStatus;
    const auto inspect_status = [](const char* body) {
        tk::JsonOwner root(cJSON_Parse(body));
        CHECK(root != nullptr);
        return tk::inspect_ota_manifest(root.get()).status;
    };

    reset_allocator(0);
    {
        tk::JsonOwner root(cJSON_Parse("{\"version\":\"1.2.3\",\"ignored\":true}"));
        CHECK(root != nullptr);
        const auto manifest = tk::inspect_ota_manifest(root.get());
        CHECK(manifest.status == Status::Valid);
        CHECK(manifest.value != nullptr && std::strcmp(manifest.value, "1.2.3") == 0);
    }
    CHECK(inspect_status("[]") == Status::ObjectRequired);
    CHECK(inspect_status("{}") == Status::VersionRequired);
    CHECK(inspect_status("{\"version\":1}") == Status::VersionRequired);
    CHECK(inspect_status("{\"version\":\"1.2.3\",\"version\":\"2.0.0\"}") ==
          Status::DuplicateKey);
    CHECK(inspect_status("{\"version\":\"1.2.3\",\"ignored\":1,\"ignored\":2}") ==
          Status::DuplicateKey);
    CHECK(inspect_status("{\"version\":\"1.2.3\",\"ver\\u0073ion\":\"2.0.0\"}") ==
          Status::DuplicateKey);
    CHECK(live_allocations == 0);
}

void test_throw_ownership() {
    static constexpr char body[] =
        "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":{}}";
    const tk::JsonRawNumberId raw_numeric_id =
        tk::json_top_level_numeric_id(body, std::strlen(body));
    struct FixtureThrow : std::runtime_error {
        FixtureThrow() : std::runtime_error("fixture") {}
    };

    for (int stage = 0; stage < 3; ++stage) {
        reset_allocator(0);
        try {
            tk::JsonOwner request(cJSON_Parse(body));
            CHECK(request != nullptr);
            if (stage == 0) throw FixtureThrow();
            tk::mcp_json::RpcId id;
            CHECK(tk::mcp_json::capture_id(
                      cJSON_GetObjectItemCaseSensitive(request.get(), "id"), raw_numeric_id, id)
                  == tk::mcp_json::RpcIdStatus::Valid);
            if (stage == 1) throw FixtureThrow();
            request.reset();  // mirrors tools/call after fixed argument extraction
            if (stage == 2) throw FixtureThrow();
        } catch (const FixtureThrow&) {
        }
        CHECK(live_allocations == 0);
    }
}

}  // namespace

void test_ram_only_mcp_state() {
    reset_allocator(0);
    {
        tk::mcp_json::VehicleStatePayload state;
        state.vin = "TESTVIN0000000001"; state.link = "unknown";
        state.paired = false; state.session_available = true;
        auto result = tk::mcp_json::build_vehicle_state_object(state);
        CHECK(result != nullptr);
        CHECK(cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(result.get(), "paired")));
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(result.get(), "session_available")));
    }
    CHECK(live_allocations == 0);
}

void test_mcp_charge_availability() {
    for (bool available : {false, true}) {
        reset_allocator(0);
        {
            tk::mcp_json::VehicleStatePayload state;
            state.vin = "TESTVIN0000000001"; state.link = "awake";
            state.charge_available = available;
            // Deliberately leave all telemetry flags set even for an unavailable cache.
            state.has_soc = true; state.soc = 70;
            state.has_usable_soc = true; state.usable_soc = 68;
            state.charging_state = "Charging";
            state.has_charge_limit = true; state.charge_limit = 80;
            state.has_charge_amps = true; state.charge_amps = 16;
            state.has_charger_power = true; state.charger_power_kw = 11;
            auto result = tk::mcp_json::build_vehicle_state_object(state);
            CHECK(result != nullptr);
            const cJSON* flag = cJSON_GetObjectItemCaseSensitive(result.get(), "charge_available");
            CHECK(available ? cJSON_IsTrue(flag) : cJSON_IsFalse(flag));
            for (const char* key : {"soc", "usable_soc", "charging_state", "charge_limit",
                                    "charge_amps", "charger_power_kw"}) {
                CHECK((cJSON_GetObjectItemCaseSensitive(result.get(), key) != nullptr) == available);
            }
        }
        CHECK(live_allocations == 0);
    }
}

void test_request_intake_limits_and_duplicates() {
    const auto array_of = [](unsigned items) {
        std::string body = "[";
        for (unsigned i = 0; i < items; ++i) { if (i) body += ','; body += '0'; }
        return body + "]";
    };
    const std::string large = array_of(1023);
    CHECK(large.size() == 2047);
    reset_allocator(0);
    {
        tk::JsonOwner old_parse(cJSON_Parse(large.c_str()));
        CHECK(old_parse != nullptr);
        CHECK(allocation_attempt == 2047); // actual locked cJSON high-allocation positive control
    }
    CHECK(live_allocations == 0);
    reset_allocator(0);
    int parser_calls = 0;
    auto parsed = tk::json_materialize<cJSON>(large.c_str(), large.size(), [&](const char* text) {
        ++parser_calls; return cJSON_Parse(text);
    }, tk::kJsonMaxRequestValues);
    CHECK(parsed.status == tk::JsonMaterializeStatus::TooManyValues);
    CHECK(parsed.root == nullptr && parser_calls == 0 && allocation_attempt == 0);
    CHECK(live_allocations == 0);
    // Generic/OTA callers retain the unlimited default, including large valid manifests/documents.
    reset_allocator(0);
    {
        const auto unlimited = tk::json_materialize<cJSON>(large.c_str(), large.size(),
            [](const char* text) { return cJSON_Parse(text); });
        CHECK(unlimited.status == tk::JsonMaterializeStatus::Ok);
        tk::JsonOwner owner(unlimited.root);
        CHECK(allocation_attempt == 2047);
    }
    CHECK(live_allocations == 0);
    for (const std::string& body : {array_of(63), std::string("{\"params\":{\"v\":16},\"escaped\":\"[0,0]\\\"{}\"}")}) {
        reset_allocator(0);
        size_t original_allocations = 0;
        {
            tk::JsonOwner direct(cJSON_Parse(body.c_str()));
            CHECK(direct != nullptr);
            original_allocations = allocation_attempt;
        }
        CHECK(live_allocations == 0);
        reset_allocator(0);
        {
            const auto bounded = tk::json_materialize<cJSON>(body.c_str(), body.size(),
                [](const char* text) { return cJSON_Parse(text); }, tk::kJsonMaxRequestValues);
            CHECK(bounded.status == tk::JsonMaterializeStatus::Ok);
            tk::JsonOwner owner(bounded.root);
            CHECK(!tk::has_duplicate_json_keys(owner.get()));
            CHECK(allocation_attempt == original_allocations);
        }
        CHECK(live_allocations == 0);
        for (size_t nth = 1; nth <= original_allocations; ++nth) {
            reset_allocator(nth);
            const auto failed = tk::json_materialize<cJSON>(body.c_str(), body.size(),
                [](const char* text) { return cJSON_Parse(text); }, tk::kJsonMaxRequestValues);
            CHECK(failed.status == tk::JsonMaterializeStatus::NoMemory);
            CHECK(failed.root == nullptr && live_allocations == 0);
        }
    }
    reset_allocator(0);
    parsed = tk::json_materialize<cJSON>(array_of(64).c_str(), array_of(64).size(),
        [](const char* text) { return cJSON_Parse(text); }, tk::kJsonMaxRequestValues);
    CHECK(parsed.status == tk::JsonMaterializeStatus::TooManyValues);
    CHECK(parsed.root == nullptr && allocation_attempt == 0);
    for (const char* body : {"{\"broker\":\"\",\"broker\":\"x\"}",
                            "{\"broker\":\"\",\"bro\\u006ber\":\"x\"}",
                            "{\"nested\":{\"x\":0,\"x\":1}}", "[{\"x\":0,\"x\":1}]"}) {
        reset_allocator(0);
        {
            const auto result = tk::json_materialize<cJSON>(body, std::strlen(body),
                [](const char* text) { return cJSON_Parse(text); }, tk::kJsonMaxRequestValues);
            CHECK(result.status == tk::JsonMaterializeStatus::Ok);
            tk::JsonOwner owner(result.root);
            const size_t before = allocation_attempt;
            CHECK(tk::has_duplicate_json_keys(owner.get()));
            CHECK(tk::mcp_json::has_duplicate_json_keys(owner.get()));
            CHECK(allocation_attempt == before); // shared decoded-key walk itself allocates nothing
        }
        CHECK(live_allocations == 0);
    }
    reset_allocator(0);
    {
        tk::JsonOwner unique(cJSON_Parse("{\"A\":0,\"a\":1,\"n\":{\"x\":0},\"m\":{\"x\":1}}"));
        CHECK(!tk::has_duplicate_json_keys(unique.get()));
    }
    CHECK(live_allocations == 0);
    struct Numeric { const char* json; double number; };
    for (const Numeric& value : {Numeric{"\"16\"",16}, {"16",16}, {"1e1",10}, {"\"-5\"",-5}}) {
        reset_allocator(0);
        {
            tk::JsonOwner json(cJSON_Parse(value.json));
            CHECK(json != nullptr);
            double number = 123;
            CHECK(tk::json_command_number(json.get(), number));
            CHECK(number == value.number);
        }
        CHECK(live_allocations == 0);
    }
    for (const char* text : {"0x10", "1e1", " 16", "16 ", "+16", "016", "-0", "16.0", "",
                             "9007199254740992", "999999999999999999999999999999999999"}) {
        reset_allocator(0);
        {
            tk::JsonOwner json(cJSON_CreateString(text));
            CHECK(json != nullptr);
            double number = 123;
            CHECK(!tk::json_command_number(json.get(), number));
            CHECK(number == 123);
        }
        CHECK(live_allocations == 0);
    }
}


struct EffectTransportSpy {
    int calls{};
    int fail_call{};
    bool throw_failure{};
    int status{};
    int status_calls{};
    int type_calls{};
    int sends{};
    int ends{};
    size_t size{};
    char body[2048]{};

    int operation() {
        ++calls;
        if (calls != fail_call) return 0;
        if (throw_failure) throw std::runtime_error("transport fault");
        return -7;
    }
    int set_status(int value) { ++status_calls; status = value; return operation(); }
    int set_json_type() { ++type_calls; return operation(); }
    int chunk(const char* value, size_t count) {
        CHECK(value == nullptr || count != 0); // zero-sized IDF chunks END the response
        if (!value) ++ends;
        CHECK(size + count < sizeof(body));
        const int code = operation();
        // Simulate a partial network write before ESP_FAIL. A retry would corrupt the reply.
        if (code && count > 1) count /= 2;
        if (value) std::memcpy(body + size, value, count);
        size += count;
        body[size] = '\0';
        return code;
    }
    int send(const char* value) { ++sends; return chunk(value, std::strlen(value)); }
};

tk::JsonOwner build_effect_fixture() {
    tk::JsonBuilder json;
    cJSON* response = json.object(json.root(), "response");
    json.boolean(response, "result", true);
    json.string(response, "reason", "normal request result");
    return json.finish();
}

void check_effect_wire(const EffectTransportSpy& transport, const tk::HttpEffectReply& reply,
                       bool degraded) {
    CHECK(transport.status == (degraded && reply.state.shape == tk::ReplyShape::WrappedRest &&
                               !reply.state.success() ? 502 : 200));
    CHECK(transport.status_calls == 1);
    CHECK(transport.type_calls == 1);
    auto json = tk::json_owner(cJSON_Parse(transport.body));
    CHECK(json != nullptr);
    const bool rpc = reply.state.shape == tk::ReplyShape::Rpc;
    const cJSON* payload = (reply.state.shape == tk::ReplyShape::WrappedRest)
        ? cJSON_GetObjectItemCaseSensitive(json.get(), "response")
        : rpc ? cJSON_GetObjectItemCaseSensitive(json.get(), "result") : json.get();
    CHECK(cJSON_IsObject(payload));
    CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload, "result")) == reply.state.success());
    if (!degraded) {
        CHECK(!cJSON_GetObjectItemCaseSensitive(payload, "reply_degraded"));
        return;
    }
    CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload, "reply_degraded")));
    const auto* outcome = cJSON_GetObjectItemCaseSensitive(payload, "outcome");
    CHECK(cJSON_IsString(outcome));
    CHECK(std::strcmp(outcome->valuestring, reply.state.outcome_text()) == 0);
    if (reply.state.recovery_pending)
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload, "recovery_pending")));
    if (reply.state.shape == tk::ReplyShape::OtaCheck) {
        const auto* started = cJSON_GetObjectItemCaseSensitive(payload, "started");
        CHECK(reply.state.success() ? cJSON_IsTrue(started) : cJSON_IsNull(started));
    }
    if (rpc) {
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(payload, "isError")) == !reply.state.success());
        const auto* id = cJSON_GetObjectItemCaseSensitive(json.get(), "id");
        if (reply.id.kind == tk::mcp_json::RpcIdKind::String) {
            CHECK(cJSON_IsString(id)); CHECK(std::strcmp(id->valuestring, reply.id.string) == 0);
        } else {
            CHECK(cJSON_IsNumber(id)); CHECK(id->valuedouble == double(reply.id.number));
        }
        CHECK(!cJSON_GetObjectItemCaseSensitive(json.get(), "error"));
    }
}

void test_rpc_envelope_reference_after_input_release() {
    const char* bodies[] = {
        R"({"jsonrpc":"2.0","id":9007199254740991,"method":"ping"})",
        R"({"jsonrpc":"2.0","id":-9007199254740991,"method":"ping"})",
        R"({"jsonrpc":"2.0","id":"quote\"\\\n\u00e4","method":"ping"})"
    };
    for (int i=0;i<3;++i) {
        reset_allocator(0);
        auto input=tk::json_owner(cJSON_Parse(bodies[i])); CHECK(input);
        const auto envelope=tk::mcp_json::inspect_request_envelope(input.get(),
            tk::json_top_level_numeric_id(bodies[i],std::strlen(bodies[i])));
        CHECK(envelope.status==tk::mcp_json::RpcRequestStatus::Valid);
        const tk::mcp_json::RpcId& id=envelope.id; // same ownership/lifetime as the production entry point
        input.reset(); CHECK(live_allocations==0);
        {
            auto response=tk::mcp_json::build_result_envelope(id,tk::JsonBuilder().finish()); CHECK(response);
            tk::JsonPrintOwner text(cJSON_PrintUnformatted(response.get())); CHECK(text);
            response.reset();
            const auto wire=tk::json_owner(cJSON_Parse(text.get())); CHECK(wire);
            const auto* value=cJSON_GetObjectItemCaseSensitive(wire.get(),"id");
            if (i<2) { CHECK(cJSON_IsNumber(value)); CHECK(value->valuedouble==(i?-9007199254740991.0:9007199254740991.0)); }
            else {
                const char expected[]={'q','u','o','t','e',0x22,0x5c,0x0a,char(0xc3),char(0xa4),0};
                CHECK(cJSON_IsString(value)); CHECK(std::strcmp(value->valuestring,expected)==0);
            }
        }
        CHECK(live_allocations==0);
    }
}

void test_effect_reply_renderer() {
    using namespace tk;
    reset_allocator(0);
    size_t allocations = 0;
    {
        HttpEffectReply reply;
        reply.state.attempting(RequestEffect::Command);
        reply.state.succeeded();
        EffectTransportSpy transport;
        CHECK(effect_json_reply(transport, reply, 200, build_effect_fixture()) == 0);
        allocations = allocation_attempt;
        CHECK(allocations > 0);
        check_effect_wire(transport, reply, false);
    }
    for (size_t failure = 1; failure <= allocations; ++failure) {
        reset_allocator(failure);
        HttpEffectReply reply;
        reply.state.attempting(RequestEffect::Command);
        reply.state.succeeded();
        EffectTransportSpy transport;
        CHECK(effect_json_reply(transport, reply, 200, build_effect_fixture()) == 0);
        fail_at = 0;
        check_effect_wire(transport, reply, true);
        CHECK(reply.state.terminal);
    }
    for (const auto shape : {ReplyShape::WrappedRest, ReplyShape::FlatResult,
                             ReplyShape::OtaCheck, ReplyShape::Rpc}) {
        for (const auto outcome : {RequestOutcome::Uncertain, RequestOutcome::Succeeded,
                                  RequestOutcome::IdentityRecovery}) {
            for (int id_variant = 0; id_variant < 3; ++id_variant) {
                reset_allocator(0);
                HttpEffectReply reply;
                reply.state.attempting(RequestEffect::Command);
                reply.state.shape = shape;
                reply.state.outcome = outcome;
                reply.state.recovery_pending = outcome == RequestOutcome::IdentityRecovery;
                if (id_variant < 2) {
                    reply.id.kind = mcp_json::RpcIdKind::Number;
                    reply.id.number = id_variant ? -9007199254740991LL : 9007199254740991LL;
                } else {
                    reply.id.kind = mcp_json::RpcIdKind::String;
                    std::memset(reply.id.string, 'x', 64);
                    reply.id.string[0] = '"'; reply.id.string[1] = '\\';
                    reply.id.string[2] = '\n'; reply.id.string[3] = '\x01';
                    reply.id.string[4] = '\xc3'; reply.id.string[5] = '\xa4';
                }
                EffectTransportSpy positive;
                CHECK(degraded_effect_reply(positive, reply) == 0);
                CHECK(allocation_attempt == 0); // project renderer, not IDF networking
                CHECK(positive.ends == 1);
                check_effect_wire(positive, reply, true);
                const int total_calls = positive.calls;
                for (int fail = 1; fail <= total_calls; ++fail) {
                    for (bool throws : {false, true}) {
                        auto failed_reply = reply;
                        failed_reply.state.terminal = false;
                        EffectTransportSpy transport;
                        transport.fail_call = fail;
                        transport.throw_failure = throws;
                        bool caught = false;
                        try { CHECK(degraded_effect_reply(transport, failed_reply) == -7); }
                        catch (const std::runtime_error&) { caught = true; }
                        CHECK(caught == throws);
                        CHECK(failed_reply.state.terminal);
                        CHECK(transport.calls == fail);
                        CHECK(degraded_effect_reply(transport, failed_reply) == -1);
                        CHECK(transport.calls == fail); // no second logical response after header/partial failure
                        CHECK(transport.status_calls == 1);
                    }
                }
            }
        }
    }
    {
        reset_allocator(1);
        HttpEffectReply reply;
        reply.state.attempting(RequestEffect::Command);
        EffectTransportSpy transport;
        CHECK(effect_json_reply(transport, reply, 502, build_effect_fixture()) == 0);
        fail_at = 0;
        check_effect_wire(transport, reply, true);
    }
    {
        reset_allocator(0);
        HttpEffectReply reply;
        reply.state.attempting(RequestEffect::Configuration);
        EffectTransportSpy transport;
        CHECK(degraded_effect_reply(transport, reply) == 0);
        CHECK(transport.status == 200); // only status-based REST command clients need this split
    }
    // Normal complete response keeps its original status and still has one terminal send attempt.
    for (int fail : {0, 1, 2, 3}) {
        reset_allocator(0);
        HttpEffectReply reply;
        reply.state.attempting(RequestEffect::Command);
        EffectTransportSpy transport;
        transport.fail_call = fail;
        CHECK(effect_json_reply(transport, reply, 502, build_effect_fixture()) == (fail ? -7 : 0));
        CHECK(transport.status == 502);
        const int calls = transport.calls;
        CHECK(degraded_effect_reply(transport, reply) == -1);
        CHECK(transport.calls == calls);
    }
    reset_allocator(0);
}

int main() {
    cJSON_Hooks hooks{tracked_malloc, tracked_free};
    cJSON_InitHooks(&hooks);
    test_effect_reply_renderer();
    test_rpc_envelope_reference_after_input_release();
    test_request_intake_limits_and_duplicates();
    test_mcp_charge_availability();

    static constexpr char rest_oom[] =
        "{\"result\":false,\"reason\":\"out of memory\"}";
    static constexpr char mcp_oom[] =
        "{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":"
        "{\"code\":-32603,\"message\":\"out of memory\"}}";
    reset_allocator(0);
    {
        auto status = build_status_fixture();
        CHECK(status != nullptr);
        const auto* vehicle = cJSON_GetObjectItemCaseSensitive(status.get(), "vehicle");
        CHECK(cJSON_IsObject(vehicle));
        CHECK(cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(vehicle, "power")));
        const auto* age = cJSON_GetObjectItemCaseSensitive(status.get(), "charge_age_s");
        CHECK(cJSON_IsNumber(age) && age->valuedouble == 0);
        const auto* sys = cJSON_GetObjectItemCaseSensitive(status.get(), "sys");
        CHECK(cJSON_IsObject(sys));
        const auto* quantum = cJSON_GetObjectItemCaseSensitive(sys, "stack_min_free_quantum_bytes");
        CHECK(cJSON_IsNumber(quantum) && quantum->valuedouble == 256);
        const auto* samples = cJSON_GetObjectItemCaseSensitive(sys, "stack_min_free_bytes");
        CHECK(cJSON_IsObject(samples) && cJSON_GetArraySize(samples) == 25);
        for (unsigned slot = 0; slot < tk::kStackContextCount; ++slot) {
            const char* key = tk::stack_context_name(static_cast<tk::StackContext>(slot));
            const auto* sample = cJSON_GetObjectItemCaseSensitive(samples, key);
            if (slot < 4) CHECK(cJSON_IsNumber(sample) && sample->valuedouble == 4096 - slot * 1024);
            else CHECK(cJSON_IsNull(sample));
        }
    }
    CHECK(live_allocations == 0);
    reset_allocator(0);
    {
        tk::status::Inputs inputs;
        status_snapshot_fixture::next = {};
        // Literal codec values independently distinguish measured zero, unknown and saturation.
        status_snapshot_fixture::next[0] = 1;
        status_snapshot_fixture::next[4] = 63u << 24;  // ota_parser, lane 24
        const size_t before = status_snapshot_fixture::calls;
        tk::JsonOwner status(tk::emit_status_object(inputs));
        CHECK(status_snapshot_fixture::calls == before + 1);
        CHECK(status != nullptr);
        const auto* sys = cJSON_GetObjectItemCaseSensitive(status.get(), "sys");
        CHECK(cJSON_IsObject(sys));
        const auto* samples = cJSON_GetObjectItemCaseSensitive(sys, "stack_min_free_bytes");
        CHECK(cJSON_IsObject(samples) && cJSON_GetArraySize(samples) == 25);
        const auto* zero = cJSON_GetObjectItemCaseSensitive(samples, "httpd");
        const auto* unknown = cJSON_GetObjectItemCaseSensitive(samples, "vehicle");
        const auto* saturated = cJSON_GetObjectItemCaseSensitive(samples, "ota_parser");
        CHECK(cJSON_IsNumber(zero) && zero->valuedouble == 0);
        CHECK(cJSON_IsNull(unknown));
        CHECK(cJSON_IsNumber(saturated) && saturated->valuedouble == 15872);
    }
    CHECK(live_allocations == 0);
    exhaust_build_and_print("full /status production emitter", build_status_fixture, rest_oom);
    exhaust_build_and_print("evcc charge production reply", build_rest_fixture, rest_oom);
    exhaust_build_and_print(
        "evcc unreachable charge production reply", build_unreachable_rest_fixture, rest_oom);
    exhaust_build_and_print("evcc climate production reply", build_climate_fixture, rest_oom);
    exhaust_build_and_print("evcc drive production reply", build_drive_fixture, rest_oom);
    exhaust_build_and_print("evcc combined production reply", build_combined_fixture, rest_oom);
    exhaust_build_and_print("evcc all-domains production reply", build_all_domains_fixture, rest_oom);
    test_evcc_vehicle_data_fields();
    test_vehicle_data_numeric_domain();
    test_vehicle_charge_percentages();
    test_evcc_default_selection_excludes_drive();
    test_evcc_absent_preconditioning_is_false_success();
    test_evcc_stale_in_window_climate_fails();
    test_evcc_vehicle_data_failure_matrix();
    test_evcc_energy_zero();
    exhaust_build_and_print("MCP result production reply", build_mcp_result_fixture, mcp_oom);
    exhaust_build_and_print(
        "MCP max-safe-id exact reply", build_mcp_max_safe_id_fixture, mcp_oom);
    exhaust_build_and_print("MCP error production reply", build_mcp_error_fixture, mcp_oom);
    exhaust_build_and_print("MCP tools/list production reply", build_tools_list_fixture, mcp_oom);
    exhaust_build_and_print(
        "MCP vehicle-state double-print production reply", build_vehicle_state_fixture, mcp_oom);
    test_status_emitter_structure_guards();
    test_rpc_request_envelope();
    test_raw_utf8_before_cjson();
    test_real_parser_oom();
    test_embedded_nul_rejected_before_cjson();
    test_ota_manifest_inspector();
    test_throw_ownership();
    test_max_tools_list_input_lifetime();
    test_ram_only_mcp_state();

    reset_allocator(0);
    cJSON_InitHooks(nullptr);
    std::cout << "OK " << checks << " cJSON OOM/ownership checks passed\n";
    return 0;
}
