#!/usr/bin/env python3
"""Compile the actual cache snapshot against passive RTOS facades."""

from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile

from test_runtime_boundary_contract import function_body_in, scrub_cpp_preserving_layout, scope_around


ROOT = Path(__file__).resolve().parents[1]


def require_http_snapshot(source: str) -> None:
    body = scrub_cpp_preserving_layout(function_body_in(source, "build_status_object"))
    code = re.sub(r"\s+", "", body)
    statement = "in.charge = g_vehicle->get_cached_charge_with_age(in.have_charge_age, in.charge_age_s, &in.charge_seq);"
    assert code.count("in.vcsec_sleep=g_vehicle->vcsec_sleep_raw();" + re.sub(r"\s+", "", statement)) == 1
    assert scope_around(body, statement)[0] == 0, "charge snapshot must be unconditional"
    assert not re.search(r"(?m)^\s*#", body), "status producer must not preprocess away the snapshot"
    # No later hardcoded age or second cache read may replace the coherent result.
    assert re.findall(r"\bin\.(charge|have_charge_age|charge_age_s|charge_seq)\b", body) == [
        "charge", "have_charge_age", "charge_age_s", "charge_seq"]


def main() -> None:
    source = (ROOT / "main/vehicle_ctrl.cpp").read_text()
    getter = function_body_in(source, "get_cached_charge_with_age")
    layout = scrub_cpp_preserving_layout(getter)
    start, end = scope_around(layout, "tk::SemGuard g(cache_mutex_);")
    for statement in ("charge = last_known_charge_;", "sample = last_charge_s_.load();",
                      "gen = charge_state_generation_.load();", "have_age = gen != 0;"):
        assert start < layout.index(statement) < end, statement
    assert layout.index("activity_seconds_()") > end
    producer = (ROOT / "main/http_status.cpp").read_text()
    require_http_snapshot(producer)
    expected = "in.charge = g_vehicle->get_cached_charge_with_age(in.have_charge_age, in.charge_age_s, &in.charge_seq);"
    assert producer.count(expected) == 1
    for replacement in (
        "// " + expected + "\n    in.charge = g_vehicle->get_cached_charge(); in.have_charge_age = true; in.charge_age_s = 0;",
        expected + "\n    in.have_charge_age = true; in.charge_age_s = 0;",
        "if (false) { " + expected + " }",
        "#if 0\n    " + expected + "\n#endif",
    ):
        try:
            require_http_snapshot(producer.replace(expected, replacement, 1))
        except AssertionError:
            pass
        else:
            raise AssertionError("HTTP comment-decoy/hardcoded-age control escaped")
    require_http_snapshot(producer)

    # These producers populate independent optional fields for each transport. Keep their
    # actual presence assignments bound to the control-field checks exercised by the wire tests.
    for file, field, helper in (
        ("mqtt_ha.cpp", "payload.has_battery_level", "charge_battery_level_valid"),
        ("mqtt_ha.cpp", "payload.has_usable_battery_level", "charge_usable_battery_level_valid"),
        ("mqtt_ha.cpp", "payload.has_charge_limit", "charge_limit_soc_valid"),
        ("mqtt_ha.cpp", "payload.has_amps", "charge_amps_valid"),
        ("mcp_server.cpp", "state.has_soc", "charge_battery_level_valid"),
        ("mcp_server.cpp", "state.has_usable_soc", "charge_usable_battery_level_valid"),
        ("mcp_server.cpp", "state.has_charge_limit", "charge_limit_soc_valid"),
        ("mcp_server.cpp", "state.has_charge_amps", "charge_amps_valid"),
    ):
        text = scrub_cpp_preserving_layout((ROOT / "main" / file).read_text())
        assignments = re.findall(r"\b" + re.escape(field) + r"\s*=\s*([^;]+);", text)
        assert assignments == [f"tk::{helper}(cs)"], f"{file}: {field} must omit invalid charge readings"

    header = (ROOT / "main/vehicle_ctrl.hpp").read_text()
    telemetry = (ROOT / "main/vehicle_telemetry.cpp").read_text()
    clock = function_body_in(header, "activity_seconds_")
    age_methods = "\n".join(
        "bool " + signature + " " + function_body_in(source, signature.split("(")[0])
        for source, signature in (
            (header, "seconds_since_contact(uint32_t& out) const"),
            (header, "seconds_since_reachable(uint32_t& out) const"),
            (telemetry, "seconds_since_charge_state_(uint32_t& out) const"),
            (telemetry, "active_window_now_(bool charging_state) const"),
        )
    )
    facade = r'''
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <functional>
#include "logic/active_window.hpp"
#include "logic/vehicle_data.hpp"
static uint64_t ticks = 0;
static constexpr uint32_t configTICK_RATE_HZ = 100;
#include "logic/uptime.hpp"
static uint64_t esp_timer_get_time() { return ticks * 1000000 / configTICK_RATE_HZ; }
static uint32_t activity_seconds_() ''' + clock + r'''
struct Mutex { bool available = true, held = false; std::function<void()> after_unlock; };
namespace tk {
struct SemGuard {
    Mutex* mutex;
    explicit SemGuard(Mutex* m) : mutex(m && m->available ? m : nullptr) {
        if (mutex) { assert(!mutex->held); mutex->held = true; }
    }
    explicit operator bool() const { return mutex != nullptr; }
    ~SemGuard() {
        if (mutex) {
            mutex->held = false;
            auto after = std::move(mutex->after_unlock);
            mutex->after_unlock = {};
            if (after) after();
        }
    }
};
}
struct VehicleController {
    Mutex mutex;
    Mutex* cache_mutex_ = &mutex;
    ChargeStateResult last_known_charge_;
    std::atomic<uint32_t> last_charge_s_{0}, charge_state_generation_{0};
    std::atomic<uint32_t> last_contact_s_{0}, last_reachable_s_{0}, last_cmd_s_{0};
    static constexpr uint32_t kActiveWindowS = 300;
    ''' + age_methods + r'''
    ChargeStateResult get_cached_charge_with_age(bool& have_age, uint32_t& age_s, uint32_t* generation = nullptr);
};
ChargeStateResult VehicleController::get_cached_charge_with_age(bool& have_age, uint32_t& age_s, uint32_t* generation)
''' + getter + r'''
int main() {
    VehicleController vc;
    vc.last_known_charge_.valid = true;
    vc.last_known_charge_.has_battery_level = true;
    vc.last_known_charge_.battery_level = 0;
    vc.last_known_charge_.charging_state = "Charging";
    vc.charge_state_generation_ = 1; vc.last_charge_s_ = 1;
    for (uint32_t age : {0u, 29u, 30u, 31u, 86400u}) {
        ticks = age * configTICK_RATE_HZ;
        bool have = false; uint32_t reported = 999;
        auto cs = vc.get_cached_charge_with_age(have, reported);
        assert(cs.valid && have && reported == age && !vc.mutex.held);
    }
    ticks = 0; vc.charge_state_generation_ = 0;
    bool have_zero = true; uint32_t zero_age = 999;
    vc.get_cached_charge_with_age(have_zero, zero_age);
    assert(!have_zero && zero_age == 0);
    vc.charge_state_generation_ = 1; vc.last_charge_s_ = 1;
    vc.get_cached_charge_with_age(have_zero, zero_age);
    assert(have_zero && zero_age == 0);
    vc.last_known_charge_.valid = true;
    vc.last_charge_s_ = 1; ticks = (uint64_t{1} << 32) + 1000;
    bool have = false; uint32_t age = 999;
    vc.get_cached_charge_with_age(have, age);
    assert(have && age == ticks / configTICK_RATE_HZ); // one full RTOS tick cycle without data
    vc.last_contact_s_ = vc.last_reachable_s_ = vc.last_cmd_s_ = 1;
    assert(vc.seconds_since_reachable(age) && age == ticks / configTICK_RATE_HZ);
    assert(vc.seconds_since_contact(age) && age == ticks / configTICK_RATE_HZ);
    assert(!vc.active_window_now_(true));  // old command and formerly charging at boot
    vc.last_cmd_s_ = activity_seconds_();
    assert(vc.active_window_now_(false));
    vc.last_charge_s_ = 1; ticks = 4000;
    vc.charge_state_generation_ = 7;
    vc.mutex.after_unlock = [&] {
        vc.last_known_charge_.battery_level = 80;
        vc.last_charge_s_ = activity_seconds_();
        vc.charge_state_generation_ = 8;
    };
    uint32_t seq = 999;
    auto old = vc.get_cached_charge_with_age(have, age, &seq);
    assert(old.battery_level == 0 && have && age == 40 && seq == 7); // no old value/new stamp mixture
    auto fresh = vc.get_cached_charge_with_age(have, age, &seq);
    assert(fresh.battery_level == 80 && age == 0 && seq == 8);
    vc.mutex.available = false;
    have = true; age = 999; seq = 999;
    assert(!vc.get_cached_charge_with_age(have, age, &seq).valid && !have && age == 0 && seq == 0);
    assert(!vc.mutex.held);
}
'''
    compiler = shutil.which(os.environ.get("CXX", "c++"))
    assert compiler, "host C++ compiler is required"
    with tempfile.TemporaryDirectory(prefix="charge-presentation-") as directory:
        work = Path(directory)
        cpp, binary = work / "probe.cpp", work / "probe"
        cpp.write_text(facade)
        subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT/"main"),
                        str(cpp), "-o", str(binary)], check=True, timeout=40)
        subprocess.run([str(binary)], check=True, timeout=10)
    print("charge presentation: PASS (actual coherent snapshot, tick zero/wrap, lock failure and post-unlock publication)")


if __name__ == "__main__":
    main()
