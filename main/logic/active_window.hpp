#pragma once
// Active-window decision for the background infotainment poll (vehicle_telemetry.cpp loop_task_fn_).
// Pure, IDF-free, host-tested (test/test_logic.cpp).
//
// The window gates whether we open an INFOTAINMENT session (which keeps the car's main computer
// awake). It must be open only while the car has a reason to be awake, so a parked/idle car can
// reach sleep. Two independent reasons open it:
//   - a recent evcc/manual command (kActiveWindowMs), OR
//   - the car is CHARGING *and we can prove it right now* — i.e. we have fresh live contact.
//
// Why the charging arm needs a ChargeState-specific freshness gate. `charging_state` comes from a
// RAM cache that is only invalidated on a pairing reset — never on a link drop or on staleness. So
// a car that was "Charging" when it last answered keeps that cached state forever. Without a
// ChargeState-specific freshness gate, a car that unplugs and drives away (or stops answering
// ChargeState while climate/tire/drive polls still keep generic infotainment contact fresh) would
// hold the window open indefinitely — stealing WiFi/BT coexistence airtime, preventing MCU sleep,
// and failing evcc's 30 s freshness check. A genuinely charging, reachable car answers the ~10 s
// charge poll, so its ChargeState age stays well under kAwakeMaxAgeS. Gating the charging arm on
// the ChargeState timestamp (`charge_age_s < kAwakeMaxAgeS`) holds the window open only while
// charging is freshly confirmed, and closes it ~kAwakeMaxAgeS after ChargeState stops updating.
#include <cstdint>
#include "logic/link_state.hpp"   // kAwakeMaxAgeS — the shared fresh-infotainment threshold

namespace tk {

// The shell snapshots last_cmd before sampling now; unsigned subtraction preserves real wrap.
inline constexpr bool command_is_recent(uint32_t last_cmd, uint32_t now, uint32_t window) {
    return last_cmd != 0 && (now - last_cmd) < window;
}

struct WindowInputs {
    bool     recent_cmd;      // a command was sent within kActiveWindowMs
    bool     charging_state;  // cached charging_state is "Charging" or "Starting"
    bool     have_contact;    // a ChargeState sample has been received (charge_state_generation_ != 0)
    uint32_t contact_age_s;   // seconds since the last ChargeState update (valid iff have_contact)
};

// True when the background infotainment poll window should be open.
inline constexpr bool active_window_open(const WindowInputs& in) {
    const bool fresh_charging =
        in.charging_state && in.have_contact && in.contact_age_s < kAwakeMaxAgeS;
    return in.recent_cmd || fresh_charging;
}

} // namespace tk
