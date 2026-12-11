#pragma once

#include <cstdint>

namespace tk {

// A charging car, or one that has just received a command, is expected to answer the
// 10-second background ChargeState poll. Older data must not be presented to evcc as a
// live reading: doing so hides a broken BLE feedback loop behind a successful HTTP 200.
// Outside the active window the last value remains intentionally usable so an idle car
// can sleep without being woken by read-only evcc polling.
inline constexpr uint32_t kActiveChargeStateMaxAgeS = 30;

// Live presentation needs the ChargeState's own timestamp even when unrelated
// infotainment data keeps the link awake. Last-known cache consumers remain separate.
inline bool charge_sample_fresh(bool valid, bool have_sample_age, uint32_t sample_age_s) {
    return valid && have_sample_age && sample_age_s <= kActiveChargeStateMaxAgeS;
}

// Stale non-charging caches remain usable outside the active window so a parked/sleeping car
// is not woken by read-only evcc polling. An unreachable car is also permitted outside the active
// window because emit_vehicle_charge_state() sanitizes it to charging_state="Unknown" and 0 kW.
// A still-reachable vehicle whose last cached state is Charging/Starting must NEVER resurrect
// stale charging power as HTTP 200 once the 60 s active-window arm expires.
inline bool charge_cache_usable(bool valid, bool active_window,
                                bool have_sample_age, uint32_t sample_age_s,
                                bool cached_charging = false,
                                bool link_unreachable = false) {
    if (!valid) return false;
    if (active_window || (cached_charging && !link_unreachable)) {
        return charge_sample_fresh(valid, have_sample_age, sample_age_s);
    }
    return true;
}

enum class ChargingAmpsReadback {
    Verified,
    Missing,
    Mismatch,
};

inline constexpr bool reported_charge_amps_valid(bool present, int amps) noexcept {
    return present && amps >= 0;
}

// A Tesla actionStatus=OK only acknowledges that the command was accepted. The
// ChargeState returned by a subsequent, independently completed request is the proof
// that the requested limit became the vehicle's effective charging-amps setting.
inline ChargingAmpsReadback verify_charging_amps(int requested_amps,
                                                 bool charge_state_valid,
                                                 bool has_charging_amps,
                                                 int applied_amps) {
    if (!charge_state_valid || !reported_charge_amps_valid(has_charging_amps, applied_amps))
        return ChargingAmpsReadback::Missing;
    return applied_amps == requested_amps
        ? ChargingAmpsReadback::Verified
        : ChargingAmpsReadback::Mismatch;
}

struct ChargingAmpsVerificationState {
    bool saw_mismatch{false};
    int  mismatch_amps{0};
};

inline void note_charging_amps_readback(ChargingAmpsVerificationState& state,
                                        ChargingAmpsReadback readback,
                                        int observed_amps) noexcept {
    if (readback == ChargingAmpsReadback::Mismatch) {
        state.saw_mismatch = true;
        state.mismatch_amps = observed_amps;
    }
}

}  // namespace tk
