// Telemetry caches: the protobuf→struct parsers,
// the background poll / sleep-gating loop (loop_task_fn_)
// cached charge/telemetry readers and the live VCSEC vehicle-status query.
// Part of the VehicleController implementation split — see vehicle_ctrl_internal.hpp.

#include "vehicle_ctrl.hpp"
#include "runtime_admission.hpp"
#include "runtime_fault_log.hpp"
#include "vehicle_ctrl_internal.hpp"
#include "logic/units.hpp"
#include "logic/active_window.hpp"
#include "logic/wake_poll.hpp"
#include "logic/status_completion.hpp"
#include "logic/telemetry_poll.hpp"
#include "logic/heap_supervision.hpp"
#include "logic/uptime.hpp"
#include "stack_watch.hpp"
#include "task_watchdog_subscription.hpp"
#include <esp_log.h>
#include <esp_timer.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <exception>
#include <type_traits>
#include <utility>
#include <vector>

// protobuf generated headers (from tesla-ble)
#include <vcsec.pb.h>
#include <car_server.pb.h>
#include <universal_message.pb.h>
#include <signatures.pb.h>
#include <crypto_context.h>
#include "logic/command_result.hpp"
#include "logic/nvs_contract.hpp"

static const char* TAG = "vehicle_ctrl";

namespace {

// Builder for the DriveState infotainment poll, shared by the telemetry rotation and the
// wake/bootstrap one-shot so both ask for exactly the same thing.
int build_drive_state_poll(TeslaBLE::Client* client, uint8_t* buff, size_t* len) {
    return client->build_car_server_get_vehicle_data_message(
        buff, len, CarServer_GetVehicleData_getDriveState_tag);
}

// Keep rare bootstrap-retry diagnostic formatting off loop_task_fn_'s hot stack frame.
[[gnu::noinline]] void log_incomplete_charge_bootstrap(uint8_t valid_mask, bool exhausted,
                                                       uint8_t retries) {
    if (exhausted) {
        ESP_LOGW(TAG,
                 "incomplete ChargeState bootstrap retries exhausted (%u) — pausing until sleep or reconnect",
                 static_cast<unsigned>(retries));
    } else {
        ESP_LOGW(TAG,
                 "incomplete ChargeState during bootstrap (soc_ok=%u limit_ok=%u amps_ok=%u state_ok=%u) — retrying with backoff",
                 static_cast<unsigned>((valid_mask & 1u) != 0),
                 static_cast<unsigned>((valid_mask & 2u) != 0),
                 static_cast<unsigned>((valid_mask & 4u) != 0),
                 static_cast<unsigned>((valid_mask & 8u) != 0));
    }
}

}  // namespace

namespace {
// Translate a nanopb CarServer_ChargeState into our flat result struct. Each scalar is a
// proto3 optional → a single-member oneof in nanopb: present iff which_optional_<f> matches.
void parse_charge_state(const CarServer_ChargeState& cs, ChargeStateResult& out) {
    // A ChargeState response is one snapshot, not a delta. Clear every presence bit
    // before decoding it: otherwise an omitted field inherits the previous response's
    // value and a new generation can falsely "verify" stale charging_amps.
    out = {};
    out.valid = true;
    if (cs.which_optional_battery_level == CarServer_ChargeState_battery_level_tag) {
        out.battery_level = (float)cs.optional_battery_level.battery_level; out.has_battery_level = true;
    }
    if (cs.which_optional_usable_battery_level == CarServer_ChargeState_usable_battery_level_tag) {
        out.usable_battery_level = (float)cs.optional_usable_battery_level.usable_battery_level; out.has_usable_battery_level = true;
    }
    if (cs.which_optional_charge_limit_soc == CarServer_ChargeState_charge_limit_soc_tag) {
        out.charge_limit_soc = (float)cs.optional_charge_limit_soc.charge_limit_soc; out.has_charge_limit_soc = true;
    }
    if (cs.which_optional_charger_power == CarServer_ChargeState_charger_power_tag) {
        out.charger_power = (float)cs.optional_charger_power.charger_power; out.has_charger_power = true;
    }
    if (cs.which_optional_charge_rate_mph_float == CarServer_ChargeState_charge_rate_mph_float_tag) {
        out.charge_rate = cs.optional_charge_rate_mph_float.charge_rate_mph_float; out.has_charge_rate = true;
    }
    if (cs.which_optional_charging_amps == CarServer_ChargeState_charging_amps_tag) {
        out.charging_amps = cs.optional_charging_amps.charging_amps; out.has_charging_amps = true;
    }
    if (cs.which_optional_battery_range == CarServer_ChargeState_battery_range_tag) {
        out.battery_range = cs.optional_battery_range.battery_range; out.has_battery_range = true;
    }

    // Extended read-only charge telemetry (HA bridge only). Same single-member-oneof pattern;
    // each costs nothing extra — it rides the charge_state poll the fields above already need.
    if (cs.which_optional_charger_actual_current == CarServer_ChargeState_charger_actual_current_tag) {
        out.charger_actual_current = cs.optional_charger_actual_current.charger_actual_current;
        out.has_actual_current = true;
    }
    if (cs.which_optional_charger_voltage == CarServer_ChargeState_charger_voltage_tag) {
        out.charger_voltage = cs.optional_charger_voltage.charger_voltage; out.has_voltage = true;
    }
    if (cs.which_optional_charge_current_request == CarServer_ChargeState_charge_current_request_tag) {
        out.charge_current_request = cs.optional_charge_current_request.charge_current_request;
        out.has_current_request = true;
    }
    if (cs.which_optional_charger_phases == CarServer_ChargeState_charger_phases_tag) {
        out.charger_phases = cs.optional_charger_phases.charger_phases; out.has_charger_phases = true;
    }
    if (cs.which_optional_charge_energy_added == CarServer_ChargeState_charge_energy_added_tag) {
        out.charge_energy_added = cs.optional_charge_energy_added.charge_energy_added;
        out.has_energy_added = true;
    }
    if (cs.which_optional_minutes_to_full_charge == CarServer_ChargeState_minutes_to_full_charge_tag) {
        out.minutes_to_full_charge = cs.optional_minutes_to_full_charge.minutes_to_full_charge;
        out.has_minutes_to_full = true;
    }
    if (cs.which_optional_charge_limit_reason == CarServer_ChargeState_charge_limit_reason_tag) {
        switch (cs.optional_charge_limit_reason.charge_limit_reason) {
            case CarServer_ChargeState_ChargeLimitReason_ChargeLimitReasonNone:        out.charge_limit_reason = "None";        break;
            case CarServer_ChargeState_ChargeLimitReason_ChargeLimitReasonEvse:        out.charge_limit_reason = "EVSE";        break;
            case CarServer_ChargeState_ChargeLimitReason_ChargeLimitReasonBattTempLow: out.charge_limit_reason = "BattTempLow"; break;
            case CarServer_ChargeState_ChargeLimitReason_ChargeLimitReasonHighSoc:     out.charge_limit_reason = "HighSoc";     break;
            case CarServer_ChargeState_ChargeLimitReason_ChargeLimitReasonCabin:       out.charge_limit_reason = "Cabin";       break;
            default:                                                                    out.charge_limit_reason = "";            break;  // Unknown → omit
        }
    }

    // charging_state is itself a oneof message (which_type holds the variant tag).
    if (cs.has_charging_state) {
        switch (cs.charging_state.which_type) {
            case CarServer_ChargeState_ChargingState_Charging_tag:     out.charging_state = "Charging";     break;
            case CarServer_ChargeState_ChargingState_Disconnected_tag: out.charging_state = "Disconnected"; break;
            case CarServer_ChargeState_ChargingState_Complete_tag:     out.charging_state = "Complete";     break;
            case CarServer_ChargeState_ChargingState_Stopped_tag:      out.charging_state = "Stopped";      break;
            case CarServer_ChargeState_ChargingState_NoPower_tag:      out.charging_state = "NoPower";      break;
            case CarServer_ChargeState_ChargingState_Starting_tag:     out.charging_state = "Starting";     break;
            default:                                                    out.charging_state = "Unknown";      break;
        }
    } else {
        out.charging_state = "Unknown";
    }
}

// ─── Telemetry parsers (same proto3-optional → single-member-oneof pattern) ──────

void parse_climate_state(const CarServer_ClimateState& cs, ClimateStateResult& out) {
    out = {};
    out.valid = true;
    if (cs.which_optional_inside_temp_celsius == CarServer_ClimateState_inside_temp_celsius_tag) {
        out.inside_temp = cs.optional_inside_temp_celsius.inside_temp_celsius; out.has_inside = true;
    }
    if (cs.which_optional_outside_temp_celsius == CarServer_ClimateState_outside_temp_celsius_tag) {
        out.outside_temp = cs.optional_outside_temp_celsius.outside_temp_celsius; out.has_outside = true;
    }
    if (cs.which_optional_driver_temp_setting == CarServer_ClimateState_driver_temp_setting_tag) {
        out.driver_setpoint = cs.optional_driver_temp_setting.driver_temp_setting; out.has_setpoint = true;
    }
    if (cs.which_optional_is_climate_on == CarServer_ClimateState_is_climate_on_tag) {
        out.is_climate_on = cs.optional_is_climate_on.is_climate_on; out.has_climate_on = true;
    }
    if (cs.which_optional_is_preconditioning == CarServer_ClimateState_is_preconditioning_tag) {
        out.is_preconditioning = cs.optional_is_preconditioning.is_preconditioning;
        out.has_preconditioning = true;
    }

    // Cabin Overheat Protection — separate from the main HVAC (see ClimateStateResult).
    if (cs.which_optional_cabin_overheat_protection == CarServer_ClimateState_cabin_overheat_protection_tag) {
        out.has_cop = true;
        switch (cs.optional_cabin_overheat_protection.cabin_overheat_protection) {
            case CarServer_ClimateState_CabinOverheatProtection_E_CabinOverheatProtectionOff:     out.cop = "Off";     break;
            case CarServer_ClimateState_CabinOverheatProtection_E_CabinOverheatProtectionOn:      out.cop = "On";      break;
            case CarServer_ClimateState_CabinOverheatProtection_E_CabinOverheatProtectionFanOnly: out.cop = "FanOnly"; break;
            default:                                                                              out.cop = "Unknown"; break;
        }
    }
    if (cs.which_optional_cabin_overheat_protection_actively_cooling ==
        CarServer_ClimateState_cabin_overheat_protection_actively_cooling_tag) {
        out.has_cop_cooling = true;
        out.cop_cooling = cs.optional_cabin_overheat_protection_actively_cooling.cabin_overheat_protection_actively_cooling;
    }
    if (cs.which_optional_cop_activation_temperature == CarServer_ClimateState_cop_activation_temperature_tag) {
        out.has_cop_temp = true;
        switch (cs.optional_cop_activation_temperature.cop_activation_temperature) {
            case CarServer_ClimateState_CopActivationTemp_CopActivationTempLow:    out.cop_temp = "Low";         break;
            case CarServer_ClimateState_CopActivationTemp_CopActivationTempMedium: out.cop_temp = "Medium";      break;
            case CarServer_ClimateState_CopActivationTemp_CopActivationTempHigh:   out.cop_temp = "High";        break;
            default:                                                               out.cop_temp = "Unspecified"; break;
        }
    }
    if (cs.which_optional_cop_not_running_reason == CarServer_ClimateState_cop_not_running_reason_tag) {
        out.has_cop_reason = true;
        switch (cs.optional_cop_not_running_reason.cop_not_running_reason) {
            case CarServer_ClimateState_COPNotRunningReason_COPNotRunningReasonNoReason:                 out.cop_reason = "None";           break;
            case CarServer_ClimateState_COPNotRunningReason_COPNotRunningReasonUserInteraction:          out.cop_reason = "UserInteract";   break;
            case CarServer_ClimateState_COPNotRunningReason_COPNotRunningReasonEnergyConsumptionReached: out.cop_reason = "EnergyReached";  break;
            case CarServer_ClimateState_COPNotRunningReason_COPNotRunningReasonTimeout:                  out.cop_reason = "Timeout";        break;
            case CarServer_ClimateState_COPNotRunningReason_COPNotRunningReasonLowSolarLoad:             out.cop_reason = "LowSolarLoad";   break;
            case CarServer_ClimateState_COPNotRunningReason_COPNotRunningReasonFault:                    out.cop_reason = "Fault";          break;
            case CarServer_ClimateState_COPNotRunningReason_COPNotRunningReasonCabinBelowThreshold:      out.cop_reason = "BelowThreshold"; break;
            default:                                                                                     out.cop_reason = "Unknown";        break;
        }
    }

    // Defrost — front/rear defroster booleans + the Max-defrost mode (Off/Normal/Max).
    if (cs.which_optional_is_front_defroster_on == CarServer_ClimateState_is_front_defroster_on_tag) {
        out.has_front_defrost = true;
        out.front_defrost = cs.optional_is_front_defroster_on.is_front_defroster_on;
    }
    if (cs.which_optional_is_rear_defroster_on == CarServer_ClimateState_is_rear_defroster_on_tag) {
        out.has_rear_defrost = true;
        out.rear_defrost = cs.optional_is_rear_defroster_on.is_rear_defroster_on;
    }
    if (cs.has_defrost_mode) {
        out.has_defrost_mode = true;
        switch (cs.defrost_mode.which_type) {
            case CarServer_ClimateState_DefrostMode_Off_tag:    out.defrost_mode = "Off";    break;
            case CarServer_ClimateState_DefrostMode_Normal_tag: out.defrost_mode = "Normal"; break;
            case CarServer_ClimateState_DefrostMode_Max_tag:    out.defrost_mode = "Max";    break;
            default:                                            out.defrost_mode = "";       break;
        }
    }
}

void parse_drive_state(const CarServer_DriveState& ds, DriveStateResult& out) {
    out = {};
    out.valid = true;
    if (ds.has_shift_state) {
        switch (ds.shift_state.which_type) {
            case CarServer_ShiftState_P_tag: out.shift_state = "P"; break;
            case CarServer_ShiftState_R_tag: out.shift_state = "R"; break;
            case CarServer_ShiftState_N_tag: out.shift_state = "N"; break;
            case CarServer_ShiftState_D_tag: out.shift_state = "D"; break;
            default: out.shift_state = ""; break;
        }
    }
    if (ds.which_optional_odometer_in_hundredths_of_a_mile ==
        CarServer_DriveState_odometer_in_hundredths_of_a_mile_tag) {
        // hundredths of a mile → km (logic/units.hpp, host-tested)
        out.odometer_km = (float)tk::odo_hundredths_mi_to_km(
            ds.optional_odometer_in_hundredths_of_a_mile.odometer_in_hundredths_of_a_mile);
        out.has_odometer = true;
    }
}

void parse_tire_pressure(const CarServer_TirePressureState& t, TirePressureResult& out) {
    out = {};
    out.valid = true;
    if (t.which_optional_tpms_pressure_fl == CarServer_TirePressureState_tpms_pressure_fl_tag) {
        out.fl = t.optional_tpms_pressure_fl.tpms_pressure_fl; out.has_fl = true;
    }
    if (t.which_optional_tpms_pressure_fr == CarServer_TirePressureState_tpms_pressure_fr_tag) {
        out.fr = t.optional_tpms_pressure_fr.tpms_pressure_fr; out.has_fr = true;
    }
    if (t.which_optional_tpms_pressure_rl == CarServer_TirePressureState_tpms_pressure_rl_tag) {
        out.rl = t.optional_tpms_pressure_rl.tpms_pressure_rl; out.has_rl = true;
    }
    if (t.which_optional_tpms_pressure_rr == CarServer_TirePressureState_tpms_pressure_rr_tag) {
        out.rr = t.optional_tpms_pressure_rr.tpms_pressure_rr; out.has_rr = true;
    }
    auto warn = [](pb_size_t w, pb_size_t tag, bool v) { return w == tag && v; };
    out.warn =
        warn(t.which_optional_tpms_soft_warning_fl, CarServer_TirePressureState_tpms_soft_warning_fl_tag,
             t.optional_tpms_soft_warning_fl.tpms_soft_warning_fl) ||
        warn(t.which_optional_tpms_soft_warning_fr, CarServer_TirePressureState_tpms_soft_warning_fr_tag,
             t.optional_tpms_soft_warning_fr.tpms_soft_warning_fr) ||
        warn(t.which_optional_tpms_soft_warning_rl, CarServer_TirePressureState_tpms_soft_warning_rl_tag,
             t.optional_tpms_soft_warning_rl.tpms_soft_warning_rl) ||
        warn(t.which_optional_tpms_soft_warning_rr, CarServer_TirePressureState_tpms_soft_warning_rr_tag,
             t.optional_tpms_soft_warning_rr.tpms_soft_warning_rr) ||
        warn(t.which_optional_tpms_hard_warning_fl, CarServer_TirePressureState_tpms_hard_warning_fl_tag,
             t.optional_tpms_hard_warning_fl.tpms_hard_warning_fl) ||
        warn(t.which_optional_tpms_hard_warning_fr, CarServer_TirePressureState_tpms_hard_warning_fr_tag,
             t.optional_tpms_hard_warning_fr.tpms_hard_warning_fr) ||
        warn(t.which_optional_tpms_hard_warning_rl, CarServer_TirePressureState_tpms_hard_warning_rl_tag,
             t.optional_tpms_hard_warning_rl.tpms_hard_warning_rl) ||
        warn(t.which_optional_tpms_hard_warning_rr, CarServer_TirePressureState_tpms_hard_warning_rr_tag,
             t.optional_tpms_hard_warning_rr.tpms_hard_warning_rr);
}

void parse_closures_state(const CarServer_ClosuresState& c, ClosuresStateResult& out) {
    out = {};
    out.valid = true;
    auto on = [](pb_size_t w, pb_size_t tag, bool v) { return w == tag && v; };
    if (c.which_optional_locked == CarServer_ClosuresState_locked_tag) {
        out.locked = c.optional_locked.locked; out.has_locked = true;
    }
    out.any_door_open =
        on(c.which_optional_door_open_driver_front, CarServer_ClosuresState_door_open_driver_front_tag,
           c.optional_door_open_driver_front.door_open_driver_front) ||
        on(c.which_optional_door_open_driver_rear, CarServer_ClosuresState_door_open_driver_rear_tag,
           c.optional_door_open_driver_rear.door_open_driver_rear) ||
        on(c.which_optional_door_open_passenger_front, CarServer_ClosuresState_door_open_passenger_front_tag,
           c.optional_door_open_passenger_front.door_open_passenger_front) ||
        on(c.which_optional_door_open_passenger_rear, CarServer_ClosuresState_door_open_passenger_rear_tag,
           c.optional_door_open_passenger_rear.door_open_passenger_rear);
    out.frunk_open = on(c.which_optional_door_open_trunk_front, CarServer_ClosuresState_door_open_trunk_front_tag,
                        c.optional_door_open_trunk_front.door_open_trunk_front);
    out.trunk_open = on(c.which_optional_door_open_trunk_rear, CarServer_ClosuresState_door_open_trunk_rear_tag,
                        c.optional_door_open_trunk_rear.door_open_trunk_rear);
    out.any_window_open =
        on(c.which_optional_window_open_driver_front, CarServer_ClosuresState_window_open_driver_front_tag,
           c.optional_window_open_driver_front.window_open_driver_front) ||
        on(c.which_optional_window_open_passenger_front, CarServer_ClosuresState_window_open_passenger_front_tag,
           c.optional_window_open_passenger_front.window_open_passenger_front) ||
        on(c.which_optional_window_open_driver_rear, CarServer_ClosuresState_window_open_driver_rear_tag,
           c.optional_window_open_driver_rear.window_open_driver_rear) ||
        on(c.which_optional_window_open_passenger_rear, CarServer_ClosuresState_window_open_passenger_rear_tag,
           c.optional_window_open_passenger_rear.window_open_passenger_rear);
    if (c.which_optional_is_user_present == CarServer_ClosuresState_is_user_present_tag) {
        out.user_present = c.optional_is_user_present.is_user_present; out.has_user_present = true;
    }
}
} // namespace

static_assert(std::is_trivially_copyable_v<CarServer_ChargeState>);
static_assert(std::is_trivially_copyable_v<CarServer_ClimateState>);
static_assert(std::is_trivially_copyable_v<CarServer_DriveState>);
static_assert(std::is_trivially_copyable_v<CarServer_TirePressureState>);
static_assert(std::is_trivially_copyable_v<CarServer_ClosuresState>);

void VehicleController::on_charge_state_(const CarServer_ChargeState& state) noexcept {
    portENTER_CRITICAL(&telemetry_pending_mux_);
    telemetry_pending_charge_ = state;
    telemetry_pending_charge_epoch_ = identity_epoch_.load(std::memory_order_relaxed);
    telemetry_pending_mask_ |= PendingCharge;
    uint32_t generation = charging_amps_feedback_.generation + 1;
    charging_amps_feedback_ = {};
    charging_amps_feedback_.generation = generation ? generation : 1;
    if (state.which_optional_charging_amps == CarServer_ChargeState_charging_amps_tag) {
        charging_amps_feedback_.has_charging_amps = true;
        charging_amps_feedback_.charging_amps = state.optional_charging_amps.charging_amps;
    }
    if (state.which_optional_charge_current_request ==
        CarServer_ChargeState_charge_current_request_tag) {
        charging_amps_feedback_.has_current_request = true;
        charging_amps_feedback_.current_request =
            state.optional_charge_current_request.charge_current_request;
    }
    if (state.which_optional_charger_actual_current ==
        CarServer_ChargeState_charger_actual_current_tag) {
        charging_amps_feedback_.has_actual_current = true;
        charging_amps_feedback_.actual_current =
            state.optional_charger_actual_current.charger_actual_current;
    }
    portEXIT_CRITICAL(&telemetry_pending_mux_);
}

VehicleController::ChargingAmpsFeedback VehicleController::charging_amps_feedback_snapshot_() noexcept {
    portENTER_CRITICAL(&telemetry_pending_mux_);
    const ChargingAmpsFeedback snapshot = charging_amps_feedback_;
    portEXIT_CRITICAL(&telemetry_pending_mux_);
    return snapshot;
}

void VehicleController::on_climate_state_(const CarServer_ClimateState& state) noexcept {
    portENTER_CRITICAL(&telemetry_pending_mux_);
    telemetry_pending_climate_ = state;
    telemetry_pending_climate_epoch_ = identity_epoch_.load(std::memory_order_relaxed);
    telemetry_pending_mask_ |= PendingClimate;
    portEXIT_CRITICAL(&telemetry_pending_mux_);
}

void VehicleController::on_drive_state_(const CarServer_DriveState& state) noexcept {
    portENTER_CRITICAL(&telemetry_pending_mux_);
    telemetry_pending_drive_ = state;
    telemetry_pending_drive_epoch_ = identity_epoch_.load(std::memory_order_relaxed);
    telemetry_pending_mask_ |= PendingDrive;
    portEXIT_CRITICAL(&telemetry_pending_mux_);
}

void VehicleController::on_tire_pressure_state_(
    const CarServer_TirePressureState& state) noexcept {
    portENTER_CRITICAL(&telemetry_pending_mux_);
    telemetry_pending_tires_ = state;
    telemetry_pending_tires_epoch_ = identity_epoch_.load(std::memory_order_relaxed);
    telemetry_pending_mask_ |= PendingTires;
    portEXIT_CRITICAL(&telemetry_pending_mux_);
}

void VehicleController::on_closures_state_(const CarServer_ClosuresState& state) noexcept {
    portENTER_CRITICAL(&telemetry_pending_mux_);
    telemetry_pending_closures_ = state;
    telemetry_pending_closures_epoch_ = identity_epoch_.load(std::memory_order_relaxed);
    telemetry_pending_mask_ |= PendingClosures;
    portEXIT_CRITICAL(&telemetry_pending_mux_);
}

void VehicleController::process_pending_telemetry_() {
    CarServer_ChargeState charge{};
    CarServer_ClimateState climate{};
    CarServer_DriveState drive{};
    CarServer_TirePressureState tires{};
    CarServer_ClosuresState closures{};
    uint32_t charge_epoch = 0;
    uint32_t climate_epoch = 0;
    uint32_t drive_epoch = 0;
    uint32_t tires_epoch = 0;
    uint32_t closures_epoch = 0;

    portENTER_CRITICAL(&telemetry_pending_mux_);
    const uint32_t pending = telemetry_pending_mask_;
    telemetry_pending_mask_ = 0;
    if (pending & PendingCharge) {
        charge = telemetry_pending_charge_;
        charge_epoch = telemetry_pending_charge_epoch_;
    }
    if (pending & PendingClimate) {
        climate = telemetry_pending_climate_;
        climate_epoch = telemetry_pending_climate_epoch_;
    }
    if (pending & PendingDrive) {
        drive = telemetry_pending_drive_;
        drive_epoch = telemetry_pending_drive_epoch_;
    }
    if (pending & PendingTires) {
        tires = telemetry_pending_tires_;
        tires_epoch = telemetry_pending_tires_epoch_;
    }
    if (pending & PendingClosures) {
        closures = telemetry_pending_closures_;
        closures_epoch = telemetry_pending_closures_epoch_;
    }
    portEXIT_CRITICAL(&telemetry_pending_mux_);

    // Parse outside both vehicle_mutex_ and cache_mutex_. Only bounded result publication is
    // serialized; temporary strings are created and destroyed in normal task context.
    // Each publication verifies the snapshot's identity epoch against current identity_epoch_
    // under cache_mutex_ so a concurrent pairing cleanup cannot be revived by delayed parsing.
    if (pending & PendingCharge) {
        ChargeStateResult parsed{};
        parse_charge_state(charge, parsed);
        if (!tk::telemetry_epoch_matches(charge_epoch, identity_epoch_.load(std::memory_order_acquire))) {
            ESP_LOGW(TAG, "discarding charge telemetry from defunct identity epoch (%u vs %u)",
                     (unsigned)charge_epoch, (unsigned)identity_epoch_.load(std::memory_order_acquire));
        } else {
            tk::MutexGuard g(cache_mutex_);
            if (tk::telemetry_epoch_matches(charge_epoch, identity_epoch_.load(std::memory_order_acquire))) {
                last_known_charge_ = std::move(parsed);
                const uint32_t now = activity_seconds_();
                last_charge_s_.store(now);
                charge_state_generation_.fetch_add(1);
                charge_cache_stale_reported_.store(false);
                note_contact_();
            }
        }
    }
    if (pending & PendingClimate) {
        ClimateStateResult parsed{};
        parse_climate_state(climate, parsed);
        {
            tk::MutexGuard g(cache_mutex_);
            if (tk::telemetry_epoch_matches(climate_epoch, identity_epoch_.load(std::memory_order_acquire))) {
                last_known_climate_ = std::move(parsed);
                last_climate_s_.store(activity_seconds_());
                climate_state_generation_.fetch_add(1);
                note_contact_();
            }
        }
    }
    if (pending & PendingDrive) {
        DriveStateResult parsed{};
        parse_drive_state(drive, parsed);
        {
            tk::MutexGuard g(cache_mutex_);
            if (tk::telemetry_epoch_matches(drive_epoch, identity_epoch_.load(std::memory_order_acquire))) {
                last_known_drive_ = std::move(parsed);
                note_contact_();
            }
        }
    }
    if (pending & PendingTires) {
        TirePressureResult parsed{};
        parse_tire_pressure(tires, parsed);
        {
            tk::MutexGuard g(cache_mutex_);
            if (tk::telemetry_epoch_matches(tires_epoch, identity_epoch_.load(std::memory_order_acquire))) {
                last_known_tires_ = std::move(parsed);
                note_contact_();
            }
        }
    }
    if (pending & PendingClosures) {
        ClosuresStateResult parsed{};
        parse_closures_state(closures, parsed);
        {
            tk::MutexGuard g(cache_mutex_);
            if (tk::telemetry_epoch_matches(closures_epoch, identity_epoch_.load(std::memory_order_acquire))) {
                last_known_closures_ = std::move(parsed);
                note_contact_();
            }
        }
    }
}

// ─── Background poll / sleep-gating loop ──────────────────────────────────────

bool VehicleController::apply_ble_link_state_(bool connected) {
    command_runner_.rx_framer().reset();
    tk::SemGuard g(vehicle_mutex_);
    if (!g) return false;
    try {
        if (!connected) {
            retire_vcsec_contexts_();
            session_runtime_bits_.store(0, std::memory_order_release);
            command_runner_.dispatcher().reset();
            mark_vcsec_unknown_();
            if (client_) {
                if (auto* p = client_->get_peer(UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY)) p->reset();
                if (auto* p = client_->get_peer(UniversalMessage_Domain_DOMAIN_INFOTAINMENT)) p->reset();
            }
            command_runner_.vcsec_session().reset();
            command_runner_.info_session().reset();
            command_runner_.notify_link_lost("connection lost");
        }
        return true;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "deferred apply_ble_link_state_(%d) threw (%s) — dropping link",
                 static_cast<int>(connected), e.what());
    } catch (...) {
        ESP_LOGE(TAG, "deferred apply_ble_link_state_(%d) threw (unknown) — dropping link",
                 static_cast<int>(connected));
    }
    mark_vcsec_unknown_();
    return false;
}

void VehicleController::persist_discovered_mac_after_ready_() {
    if (!persist_discovered_mac_.load() || !config_store_ || !ble_) return;
    // Both the string materialization and NVS commit occur on vehicle_loop and outside every
    // shared mutex. A failed persistence only costs one scan on the next boot.
    const std::string addr = ble_->peer_addr_str();
    bool expected = true;
    if (addr.empty() ||
        !persist_discovered_mac_.compare_exchange_strong(expected, false)) return;
    if (!config_store_->save_str(tk::nvs_contract::kBleMac, addr)) {
        ESP_LOGW(TAG, "could not persist Tesla MAC %s — next boot rescans", addr.c_str());
    } else {
        ESP_LOGI(TAG, "Tesla MAC saved: %s", addr.c_str());
    }
}

void VehicleController::process_ble_host_events_() {
    if (!ble_host_events_ready_() || !ble_ || !client_) return;

    if (ble_events_.overflow.exchange(false, std::memory_order_acq_rel)) {
        clear_ble_host_events_();
        // A lost byte or transition makes framing/state unknowable. Reset link and framer
        // first, then terminate the physical link. No stale LinkUp may become ready afterward.
        (void)apply_ble_link_state_(false);
        ble_->disconnect();
        ESP_LOGW(TAG, "BLE deferred-event queue overflow — link reset fail-closed");
        return;
    }

    if (rx_framer_reset_requested_.exchange(false, std::memory_order_acq_rel)) {
        command_runner_.rx_framer().reset();
    }

    BleHostEvent event{};
    static_assert(tk::BleDeferredQueue::kRxWindowMs == tk::CommandRunner::kDefaultRxInterChunkTimeoutMs);
    uint32_t empty_ms = 0;
    tk::RxCorruptBurst corrupt_burst{};
    const auto flush_corrupt_burst = [&]() {
        if (corrupt_burst.empty()) return;
        const tk::RxCorruptBurst snapshot = corrupt_burst;
        corrupt_burst.clear();
        if (snapshot.count == 1) {
            ESP_LOGW(TAG,
                     "RX framer: corrupt length prefix 0x%04x (declared=%u, slice=%u), dropped %lu bytes",
                     static_cast<unsigned>(snapshot.first_declared),
                     static_cast<unsigned>(snapshot.first_declared),
                     static_cast<unsigned>(snapshot.first_slice),
                     static_cast<unsigned long>(snapshot.dropped_bytes));
        } else {
            ESP_LOGW(TAG,
                     "RX framer: corrupt length prefix burst (%lu drops, %lu bytes dropped; first=0x%04x/%u slice=%u, last=0x%04x/%u slice=%u)",
                     static_cast<unsigned long>(snapshot.count),
                     static_cast<unsigned long>(snapshot.dropped_bytes),
                     static_cast<unsigned>(snapshot.first_declared),
                     static_cast<unsigned>(snapshot.first_declared),
                     static_cast<unsigned>(snapshot.first_slice),
                     static_cast<unsigned>(snapshot.last_declared),
                     static_cast<unsigned>(snapshot.last_declared),
                     static_cast<unsigned>(snapshot.last_slice));
        }
    };
    for (;;) {
        // Empty observation and its clock sample share the producer's short mux.
        // Anything enqueued later has an arrival time no earlier than this sample.
        if (!pop_ble_host_event_(event, &empty_ms)) break;
        const uint32_t current_generation = ble_->lifecycle_generation();
        if (!tk::ble_deferred_event_may_apply(event.kind, event.generation,
                                               current_generation)) {
            continue;
        }

        if (event.kind == tk::BleDeferredEventKind::LinkDown) {
            flush_corrupt_burst();
            if (!apply_ble_link_state_(false)) ble_fault_.store(true);
            continue;
        }

        if (event.kind == tk::BleDeferredEventKind::LinkUp) {
            flush_corrupt_burst();
            const bool applied = apply_ble_link_state_(true);
            if (!applied || !ble_->complete_ready(event.conn_handle, event.generation)) {
                // apply_ble_link_state_(true) may have succeeded just before cancellation won the ready
                // CAS. Explicitly unwind link state rather than waiting for a later event.
                if (applied) (void)apply_ble_link_state_(false);
                ble_->disconnect();
                continue;
            }
            persist_discovered_mac_after_ready_();
            ESP_LOGD(TAG, "BLE command-ready after deferred link ack (generation %lu)",
                     static_cast<unsigned long>(event.generation));
            continue;
        }

        try {
            command_runner_.rx_framer().push_chunk(
                event.data.data(), event.size, event.received_ms,
                [&](const uint8_t* payload, size_t len) {
                    flush_corrupt_burst();
                    tk::SemGuard g(vehicle_mutex_);
                    if (!g) {
                        command_runner_.rx_framer().reset();
                        ble_fault_.store(true);
                        return;
                    }
                    try {
                        process_rx_frame_(payload, len);
                    } catch (const std::exception& e) {
                        ESP_LOGE(TAG, "deferred process_rx_frame_ threw (%s) — dropping link", e.what());
                        command_runner_.rx_framer().reset();
                        ble_fault_.store(true);
                    } catch (...) {
                        ESP_LOGE(TAG, "deferred process_rx_frame_ threw (unknown) — dropping link");
                        command_runner_.rx_framer().reset();
                        ble_fault_.store(true);
                    }
                },
                [&](tk::RxFramerDropReason reason, size_t dropped) {
                    switch (reason) {
                        case tk::RxFramerDropReason::InterChunkTimeout:
                            flush_corrupt_burst();
                            ESP_LOGW(TAG, "RX framer: inter-chunk timeout, dropped %zu stale bytes", dropped);
                            break;
                        case tk::RxFramerDropReason::CorruptLength:
                            corrupt_burst.record(
                                command_runner_.rx_framer().last_corrupt_length(),
                                static_cast<size_t>(event.size), dropped);
                            break;
                        case tk::RxFramerDropReason::BufferOverflow:
                            flush_corrupt_burst();
                            ESP_LOGE(TAG, "RX framer: buffer overflow, dropped %zu bytes", dropped);
                            break;
                        default:
                            break;
                    }
                }, event.span_ms);
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "RX framer push_chunk threw (%s) — dropping link", e.what());
            command_runner_.rx_framer().reset();
            ble_fault_.store(true);
            break;
        } catch (...) {
            ESP_LOGE(TAG, "RX framer push_chunk threw (unknown) — dropping link");
            command_runner_.rx_framer().reset();
            ble_fault_.store(true);
            break;
        }
        if (ble_fault_.load()) {
            command_runner_.rx_framer().reset();
            break;
        }
    }
    flush_corrupt_burst();
    if (!ble_fault_.load()) {
        try {
            command_runner_.rx_framer().check_timeout(empty_ms, [&](tk::RxFramerDropReason reason, size_t dropped) {
                if (reason == tk::RxFramerDropReason::InterChunkTimeout) {
                    ESP_LOGW(TAG, "RX framer: periodic timeout check dropped %zu stale bytes", dropped);
                }
            });
        } catch (...) {
            command_runner_.rx_framer().reset();
            ble_fault_.store(true);
        }
    }
}

uint32_t VehicleController::enqueue_background_poll_(const std::string& name, tk::BleDomain domain, Builder builder) {
    // Caller holds vehicle_mutex_. Recheck after acquiring it: a foreground transaction may
    // have started since the scheduler's earlier snapshot, while this task waited for the lock.
    if (cmd_in_flight_.load()) return 0;
    if (!command_identity_ready_()) return 0;
    if (command_runner_.is_queue_full()) return 0;
    const uint32_t now_ms = static_cast<uint32_t>(pdTICKS_TO_MS(xTaskGetTickCount()));
    const uint32_t cmd_id = command_runner_.enqueue(
        name, domain, tk::WakePolicy::NoWakeSkip, 10000, now_ms, {}, nullptr);
    if (cmd_id > 0) {
        command_runner_.set_command_effect(cmd_id, tk::CommandEffect::ReadOnly);
        command_builders_[cmd_id % tk::CommandRunner::kMaxQueueSize] = std::move(builder);
        return cmd_id;
    }
    return 0;
}

// Keep optional telemetry snapshots/builders in their own bounded frame. Scheduling and the
// attempt timestamp remain in vehicle_loop; its outer catch contains exceptions from this call.
[[gnu::noinline]] void VehicleController::enqueue_telemetry_round_(tk::TelemetryPollState& telemetry_poll) {
    auto* self = this;
    tk::VehicleClimateData climate{};
    const bool climate_usable = self->get_vehicle_climate(climate);
    const auto domain = telemetry_poll.next(climate_usable);
    bool enqueued = false;
    {
        tk::SemGuard g(self->vehicle_mutex_);
        switch (domain) {
            case tk::TelemetryPollDomain::Climate:
                enqueued = self->enqueue_background_poll_(
                    "Climate State Poll", tk::BleDomain::Infotainment,
                    +[](TeslaBLE::Client* client, uint8_t* buff, size_t* len) {
                        return client->build_car_server_get_vehicle_data_message(
                            buff, len, CarServer_GetVehicleData_getClimateState_tag);
                    });
                break;
            case tk::TelemetryPollDomain::Drive:
                enqueued = self->enqueue_background_poll_(
                    "Drive State Poll", tk::BleDomain::Infotainment, build_drive_state_poll);
                break;
            case tk::TelemetryPollDomain::Tires:
                enqueued = self->enqueue_background_poll_(
                    "Tire Pressure Poll", tk::BleDomain::Infotainment,
                    +[](TeslaBLE::Client* client, uint8_t* buff, size_t* len) {
                        return client->build_car_server_get_vehicle_data_message(
                            buff, len, CarServer_GetVehicleData_getTirePressureState_tag);
                    });
                break;
            case tk::TelemetryPollDomain::Closures:
                enqueued = self->enqueue_background_poll_(
                    "Closures State Poll", tk::BleDomain::Infotainment,
                    +[](TeslaBLE::Client* client, uint8_t* buff, size_t* len) {
                        return client->build_car_server_get_vehicle_data_message(
                            buff, len, CarServer_GetVehicleData_getClosuresState_tag);
                    });
                break;
        }
    }
    telemetry_poll.note_admission(climate_usable, enqueued);
}

tk::SessionRuntimeState VehicleController::runtime_session_observation_locked_(
        UniversalMessage_Domain domain) noexcept {
    if (!client_ || (domain != UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY &&
                     domain != UniversalMessage_Domain_DOMAIN_INFOTAINMENT)) return {};
    auto* peer = client_->get_peer(domain);
    if (!peer || !peer->is_private_key_initialized()) return {};
    const auto* epoch = peer->get_epoch();
    uint8_t epoch_bits = 0;
    if (epoch) for (size_t i = 0; i < 16; ++i) epoch_bits |= epoch[i];
    const auto& tracker = domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY
        ? command_runner_.vcsec_session() : command_runner_.info_session();
    return tk::session_runtime_observation(true, peer->is_valid(), peer->has_shared_secret(),
                                           epoch_bits != 0, tracker.is_authenticated());
}

void VehicleController::publish_session_runtime_locked_(UniversalMessage_Domain domain,
        tk::SessionSaveState save, uint32_t identity_epoch) noexcept {
    if (identity_epoch != identity_epoch_.load(std::memory_order_acquire) ||
        (domain != UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY &&
         domain != UniversalMessage_Domain_DOMAIN_INFOTAINMENT)) return;
    const unsigned shift = domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY ? 0 : 4;
    auto observation = runtime_session_observation_locked_(domain);
    observation.save = save;
    // Preserve other-domain state only within the same identity. Clear before publishing
    // the new epoch; readers sample that epoch on both sides of the packed metadata load.
    if (session_runtime_epoch_.load(std::memory_order_relaxed) != identity_epoch) {
        session_runtime_bits_.store(0, std::memory_order_release);
        session_runtime_epoch_.store(identity_epoch, std::memory_order_release);
    }
    const uint32_t bits = session_runtime_bits_.load(std::memory_order_relaxed);
    session_runtime_bits_.store((bits & ~(15U << shift)) |
        (tk::encode_session_runtime(observation) << shift), std::memory_order_release);
}

void VehicleController::invalidate_session_runtime_locked_(UniversalMessage_Domain domain) noexcept {
    if (domain != UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY &&
        domain != UniversalMessage_Domain_DOMAIN_INFOTAINMENT) return;
    const unsigned shift = domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY ? 0 : 4;
    session_runtime_bits_.fetch_and(~(15U << shift), std::memory_order_release);
}

bool VehicleController::invalidate_vcsec_ram_session_() noexcept {
    if (!command_mutex_ || !vehicle_mutex_) return false;
    try {
        tk::SemGuard cmd_guard(command_mutex_, pdMS_TO_TICKS(500));
        if (!cmd_guard) return false;
        tk::SemGuard veh_guard(vehicle_mutex_, pdMS_TO_TICKS(500));
        if (!veh_guard) return false;
        retire_vcsec_contexts_();
        invalidate_session_runtime_locked_(UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY);
        if (client_) {
            if (auto* peer = client_->get_peer(UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY)) {
                peer->reset();
            }
        }
        command_runner_.vcsec_session().reset();
        return true;
    } catch (...) {
        return false;
    }
}

tk::SessionAvailability VehicleController::session_availability() const noexcept {
    const uint32_t identity = identity_epoch_.load(std::memory_order_acquire);
    if (!command_identity_ready_()) return {};
    const uint32_t cached_epoch = session_runtime_epoch_.load(std::memory_order_acquire);
    const uint32_t bits = session_runtime_bits_.load(std::memory_order_acquire);
    if (cached_epoch != identity || cached_epoch != session_runtime_epoch_.load(std::memory_order_acquire) ||
        identity != identity_epoch_.load(std::memory_order_acquire) || !command_identity_ready_()) return {};
    return {tk::decode_session_runtime(bits), tk::decode_session_runtime(bits >> 4)};
}

bool VehicleController::session_available() const noexcept {
    const auto runtime = session_availability().vcsec;
    return runtime.known && runtime.usable;
}

bool VehicleController::persist_session_(UniversalMessage_Domain domain,
                                         const UniversalMessage_RoutableMessage_session_info_t& info) {
    if (!storage_) return false;
    const char* key = (domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY)
        ? tk::nvs_contract::kSessionVcsec
        : tk::nvs_contract::kSessionInfotainment;
    std::vector<uint8_t> data(info.bytes, info.bytes + info.size);
    return storage_->save(key, data);
}

bool VehicleController::save_session_runtime_locked_(UniversalMessage_Domain domain,
        const UniversalMessage_RoutableMessage_session_info_t& info, uint32_t identity_epoch) noexcept {
    // Called synchronously under Vehicle after verified peer/tracker establishment. Keep the
    // fallible persistence frame separate from the response decoder's bounded nanopb locals.
    publish_session_runtime_locked_(domain, tk::SessionSaveState::Unconfirmed, identity_epoch);
    bool saved = false;
    try { saved = persist_session_(domain, info); } catch (...) {}
    publish_session_runtime_locked_(domain,
        saved ? tk::SessionSaveState::Confirmed : tk::SessionSaveState::Error, identity_epoch);
    return saved;
}

bool VehicleController::response_matches_current_(const UniversalMessage_RoutableMessage& msg) {
    if (!msg.has_from_destination || !msg.has_to_destination ||
        msg.from_destination.which_sub_destination != UniversalMessage_Destination_domain_tag) return false;
    const auto domain = msg.from_destination.sub_destination.domain;
    if (domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY)
        return vcsec_response_matches_(msg, vcsec_reply_context_.kind());
    auto* cmd = command_runner_.current_command();
    if (domain != UniversalMessage_Domain_DOMAIN_INFOTAINMENT || !cmd || cmd->is_completed ||
        cmd->domain != tk::BleDomain::Infotainment || !ble_connected() ||
        (cmd->state != tk::CommandState::WaitingInfoAuth && cmd->state != tk::CommandState::AwaitingResponse) ||
        msg.to_destination.which_sub_destination != UniversalMessage_Destination_routing_address_tag ||
        msg.to_destination.sub_destination.routing_address.size != ordinary_routing_address_.size() ||
        std::memcmp(msg.to_destination.sub_destination.routing_address.bytes,
                    ordinary_routing_address_.data(), ordinary_routing_address_.size()) != 0) return false;
    const uint32_t now = pdTICKS_TO_MS(xTaskGetTickCount());
    if ((cmd->timeout_ms && now - cmd->enqueued_at_ms >= cmd->timeout_ms) ||
        now - cmd->phase_started_at_ms >= (cmd->state == tk::CommandState::WaitingInfoAuth
            ? tk::CommandRunner::kDefaultStepTimeoutMs : tk::CommandRunner::kDefaultResponseTimeoutMs)) return false;
    uint8_t expected[16]; size_t size = sizeof expected;
    return msg.request_uuid.size == sizeof expected &&
        client_->get_last_request_uuid(domain, expected, &size) && size == sizeof expected &&
        std::memcmp(msg.request_uuid.bytes, expected, size) == 0 &&
        (cmd->state == tk::CommandState::WaitingInfoAuth ||
         command_runner_.dispatcher().match_response(tk::BleDomain::Infotainment,
                                                      msg.request_uuid.bytes, msg.request_uuid.size).routed);
}

bool VehicleController::authenticate_fault_reply_(UniversalMessage_RoutableMessage& msg) {
    if (!response_matches_current_(msg) ||
        (msg.which_payload != 0 && msg.which_payload != UniversalMessage_RoutableMessage_protobuf_message_as_bytes_tag)) return false;
    const auto domain = msg.from_destination.sub_destination.domain;
    auto* peer = client_->get_peer(domain);
    size_t hash_size = 0;
    const auto* hash = client_->get_last_request_hash(domain, &hash_size);
    if (!peer || !peer->is_initialized() || !hash || !hash_size) return false;
    const auto& signature = msg.sub_sigData.signature_data.sig_type.AES_GCM_Response_data;
    // The message is mutable and discarded after this error path. Use the existing bounded
    // payload storage in place; no second RoutableMessage, heap buffer or plaintext callback.
    auto& bytes = msg.payload.protobuf_message_as_bytes;
    uint8_t empty = 0;
    const size_t length = msg.which_payload == 0 ? 0 : bytes.size;
    uint8_t* data = length ? bytes.bytes : &empty;
    size_t output_size = 0;
    if (peer->decrypt_response(data, length, signature.nonce, signature.tag, hash, hash_size,
            msg.flags, msg.signedMessageStatus.signed_message_fault, signature.counter,
            data, length ? sizeof(bytes.bytes) : 1, &output_size) != 0 || output_size != length ||
        !peer->validate_response_counter(signature.counter)) return false;
    auto* cmd = command_runner_.current_command();
    if (cmd && cmd->state == tk::CommandState::AwaitingResponse) {
        const auto routed = command_runner_.dispatcher().dispatch(cmd->domain,
            msg.request_uuid.size ? msg.request_uuid.bytes : nullptr, msg.request_uuid.size, true, signature.counter);
        if (!routed.routed) return false;
    }
    return true;
}

void VehicleController::handle_signed_message_fault_(const UniversalMessage_RoutableMessage& msg,
                                                       bool authenticated) {
    auto* cmd = command_runner_.current_command();
    if (!cmd || !response_matches_current_(msg)) return;
    const auto domain = msg.from_destination.sub_destination.domain;
    const auto decision = tk::classify_message_fault(msg.signedMessageStatus.signed_message_fault);
    // A prerequisite's valid tag is not proof about any earlier submitted command payload.
    const bool payload_rejection = authenticated && cmd->state == tk::CommandState::AwaitingResponse &&
        ((domain == UniversalMessage_Domain_DOMAIN_INFOTAINMENT && cmd->domain == tk::BleDomain::Infotainment) ||
         (domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY && cmd->domain == tk::BleDomain::VehicleSecurity &&
          (vcsec_reply_context_.kind() == tk::VcsecReplyKind::Action ||
           vcsec_reply_context_.kind() == tk::VcsecReplyKind::Status)));
    if (authenticated && decision.repair_session) {
        invalidate_session_runtime_locked_(domain);
        if (auto* peer = client_->get_peer(domain)) peer->reset();
        if (domain == UniversalMessage_Domain_DOMAIN_INFOTAINMENT) command_runner_.info_session().reset();
        else command_runner_.vcsec_session().reset();
    }
    ESP_LOGW(TAG, "Vehicle fault %u domain %d: %s", unsigned(msg.signedMessageStatus.signed_message_fault),
             int(domain), decision.reason);
    on_vehicle_message_(msg);  // Advisory only: never identity or durable-session mutation.
    command_runner_.notify_message_fault(decision, payload_rejection, pdTICKS_TO_MS(xTaskGetTickCount()));
    retire_vcsec_contexts_();
}

void VehicleController::handle_session_info_frame_(const UniversalMessage_RoutableMessage& msg) {
    UniversalMessage_Domain domain = UniversalMessage_Domain_DOMAIN_BROADCAST;
    if (msg.has_from_destination &&
        msg.from_destination.which_sub_destination == UniversalMessage_Destination_domain_tag) {
        domain = msg.from_destination.sub_destination.domain;
    } else if (auto* cmd = command_runner_.current_command()) {
        domain = (cmd->domain == tk::BleDomain::VehicleSecurity)
            ? UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY : UniversalMessage_Domain_DOMAIN_INFOTAINMENT;
    }
    if (domain != UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY &&
        domain != UniversalMessage_Domain_DOMAIN_INFOTAINMENT) {
        ESP_LOGE(TAG, "Unknown domain for session info");
        return;
    }

    Signatures_SessionInfo session_info = Signatures_SessionInfo_init_default;
    int res = client_->parse_payload_session_info(
        const_cast<UniversalMessage_RoutableMessage_session_info_t*>(&msg.payload.session_info), &session_info);
    if (res != 0) {
        ESP_LOGE(TAG, "Failed to parse session info payload (%d)", res);
        return;
    }

    const auto session_domain = (domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY)
        ? tk::BleDomain::VehicleSecurity : tk::BleDomain::Infotainment;
    const bool is_waiting_auth = command_runner_.is_awaiting_session_auth(session_domain);

    pb_byte_t request_uuid[16] = {0};
    size_t request_uuid_len = sizeof(request_uuid);
    if (!client_->get_last_request_uuid(domain, request_uuid, &request_uuid_len)) {
        ESP_LOGE(TAG, "Missing request UUID for session info verification");
        return;
    }

    if (!tk::is_session_info_uuid_matching(msg.request_uuid.bytes, msg.request_uuid.size,
                                           request_uuid, request_uuid_len)) {
        ESP_LOGW(TAG, "Dropping mismatched SessionInfo: request UUID does not match outstanding request");
        return;
    }

    if (msg.which_sub_sigData != UniversalMessage_RoutableMessage_signature_data_tag ||
        msg.sub_sigData.signature_data.which_sig_type != Signatures_SignatureData_session_info_tag_tag) {
        ESP_LOGW(TAG, "Missing session info HMAC tag");
        if (is_waiting_auth) {
            command_runner_.complete_current_command(false, "authentication failed", false);
        } else {
            ESP_LOGW(TAG, "Dropping tagless SessionInfo: current command not in waiting-auth state");
        }
        return;
    }
    const auto& tag = msg.sub_sigData.signature_data.sig_type.session_info_tag.tag;
    if (tag.size == 0) {
        ESP_LOGW(TAG, "Empty session info HMAC tag");
        if (is_waiting_auth) {
            command_runner_.complete_current_command(false, "authentication failed", false);
        } else {
            ESP_LOGW(TAG, "Dropping empty-tag SessionInfo: current command not in waiting-auth state");
        }
        return;
    }

    if (!client_->verify_session_info_tag(domain, session_info, msg.payload.session_info,
                                          request_uuid, request_uuid_len, tag.bytes, tag.size)) {
        ESP_LOGE(TAG, "Session info HMAC verification failed");
        if (is_waiting_auth) {
            command_runner_.complete_current_command(false, "authentication failed", false);
        } else {
            ESP_LOGW(TAG, "Dropping mismatched/unauthenticated SessionInfo: current command not in waiting-auth state");
        }
        return;
    }

    if (session_info.status != Signatures_Session_Info_Status_SESSION_INFO_STATUS_OK) {
        ESP_LOGW(TAG, "Session info status not OK: %d", static_cast<int>(session_info.status));
        if (is_waiting_auth) {
            std::string err = (session_info.status == Signatures_Session_Info_Status_SESSION_INFO_STATUS_KEY_NOT_ON_WHITELIST)
                ? "key not on whitelist - pairing required"
                : "authentication failed";
            command_runner_.complete_current_command(false, err, false);
        } else {
            ESP_LOGW(TAG, "Dropping non-OK SessionInfo: current command not in waiting-auth state");
        }
        return;
    }

    establish_verified_session_locked_(domain, session_info, msg.payload.session_info);
}

void VehicleController::establish_verified_session_locked_(UniversalMessage_Domain domain,
        Signatures_SessionInfo& session_info,
        const UniversalMessage_RoutableMessage_session_info_t& payload) {
    auto* peer = client_->get_peer(domain);
    if (!peer || !peer->accepts_session_key(session_info.publicKey.bytes, session_info.publicKey.size)) return;
    const uint32_t session_identity = identity_epoch_.load(std::memory_order_acquire);
    invalidate_session_runtime_locked_(domain);
    if (peer->update_session(&session_info) == 0 && peer->is_initialized()) {
        ESP_LOGI(TAG, "Session updated for domain %d", static_cast<int>(domain));
        auto tk_domain = (domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY)
            ? tk::BleDomain::VehicleSecurity : tk::BleDomain::Infotainment;
        auto& tracker = (tk_domain == tk::BleDomain::VehicleSecurity)
            ? command_runner_.vcsec_session() : command_runner_.info_session();
        std::array<uint8_t, 16> epoch_arr{};
        std::memcpy(epoch_arr.data(), session_info.epoch, 16);
        tracker.set_established(epoch_arr, session_info.counter, session_info.clock_time);

        auto* cmd = command_runner_.current_command();
        if (cmd) {
            if (domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY &&
                cmd->state == tk::CommandState::WaitingVcsecAuth) {
                cmd->state = tk::CommandState::Idle;
            } else if (domain == UniversalMessage_Domain_DOMAIN_INFOTAINMENT &&
                       cmd->state == tk::CommandState::WaitingInfoAuth) {
                cmd->state = tk::CommandState::Idle;
            }
        }
        if (!save_session_runtime_locked_(domain, payload, session_identity)) {
            ESP_LOGW(TAG, "Session persistence unconfirmed for domain %d; RAM session retained", int(domain));
        }

    } else {
        publish_session_runtime_locked_(domain, tk::SessionSaveState::Unknown, session_identity);
    }
}

// VCSEC_ROUTING_SCOPE_BEGIN
namespace {
class ScopedClientRoutingAddress {
public:
    ScopedClientRoutingAddress(TeslaBLE::Client& client, const tk::BleUuid& selected,
                               const tk::BleUuid& ordinary) : client_(client), ordinary_(ordinary) {
        client_.set_connection_id(selected.data());
    }
    ~ScopedClientRoutingAddress() { client_.set_connection_id(ordinary_.data()); }
    ScopedClientRoutingAddress(const ScopedClientRoutingAddress&) = delete;
    ScopedClientRoutingAddress& operator=(const ScopedClientRoutingAddress&) = delete;
private:
    TeslaBLE::Client& client_;
    const tk::BleUuid& ordinary_;
};
}  // namespace
// VCSEC_ROUTING_SCOPE_END

void VehicleController::retire_vcsec_contexts_() noexcept {
    vcsec_reply_context_.retire();
}

bool VehicleController::initialize_routing_address_() {
    if (ordinary_routing_address_ready_) return true;
    if (!client_ || TeslaBLE::CryptoUtils::generate_random_bytes(
            ordinary_routing_address_.data(), ordinary_routing_address_.size()) != 0 ||
        tk::is_zero_uuid(ordinary_routing_address_)) return false;
    client_->set_connection_id(ordinary_routing_address_.data());
    previous_vcsec_reply_address_ = ordinary_routing_address_;
    ordinary_routing_address_ready_ = true;
    return true;
}

int VehicleController::build_vcsec_attempt_(tk::VcsecReplyKind kind, uint8_t* buffer, size_t* length) {
    retire_vcsec_contexts_();
    auto* command = command_runner_.current_command();
    if (!command || !buffer || !length || !initialize_routing_address_()) return -1;
    if (++vcsec_attempt_counter_ == 0) ++vcsec_attempt_counter_;
    tk::BleUuid selected{};
    if (TeslaBLE::CryptoUtils::generate_random_bytes(selected.data(), selected.size()) != 0 ||
        !tk::vcsec_reply_address_is_fresh(selected, previous_vcsec_reply_address_) ||
        selected == ordinary_routing_address_) return -1;
    previous_vcsec_reply_address_ = selected;
    const ScopedClientRoutingAddress restore(*client_, selected, ordinary_routing_address_);
    int result = -1;
    if (kind == tk::VcsecReplyKind::SessionInfo) {
        result = client_->build_session_info_request_message(
            UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY, buffer, length);
    } else if (kind == tk::VcsecReplyKind::SleepProbe) {
        result = client_->build_vcsec_information_request_message(
            VCSEC_InformationRequestType_INFORMATION_REQUEST_TYPE_GET_STATUS, buffer, length);
    } else if (kind == tk::VcsecReplyKind::WakePrerequisite) {
        result = client_->build_vcsec_action_message(
            VCSEC_RKEAction_E_RKE_ACTION_WAKE_VEHICLE, buffer, length);
    } else {
        auto& builder = command_builders_[command->id % tk::CommandRunner::kMaxQueueSize];
        if (builder) result = builder(client_.get(), buffer, length);
    }
    if (result != 0) return result;
    tk::VcsecRequestMetadata metadata;
    if (!tk::capture_vcsec_request(buffer, *length, metadata)) return -1;
    auto& context = vcsec_reply_context_;
    if (!context.prepare(metadata, selected, command_generation_.load(), command->id,
                         vcsec_attempt_counter_, kind)) return -1;
    if (kind == tk::VcsecReplyKind::Action || kind == tk::VcsecReplyKind::Status) command->uuid = metadata.uuid;
    return 0;
}

bool VehicleController::vcsec_response_matches_(const UniversalMessage_RoutableMessage& msg,
                                               tk::VcsecReplyKind kind) {
    const bool authentication = kind == tk::VcsecReplyKind::SessionInfo;
    const bool sleep_probe = kind == tk::VcsecReplyKind::SleepProbe;
    const bool wake = kind == tk::VcsecReplyKind::WakePrerequisite;
    auto& context = vcsec_reply_context_;
    if (context.kind() != kind) return false;
    auto* command = command_runner_.current_command();
    if (!command) {
        context.retire();
        return false;
    }
    const tk::VcsecAttemptState state{
        command_generation_.load(), command->id, vcsec_attempt_counter_,
        kind,
        !command->is_completed && ble_connected() &&
            (authentication ? command->state == tk::CommandState::WaitingVcsecAuth
                : sleep_probe ? command->domain == tk::BleDomain::Infotainment && command->state == tk::CommandState::CheckingSleep
                : wake ? command->domain == tk::BleDomain::Infotainment && command->state == tk::CommandState::WaitingWake
                            : command->domain == tk::BleDomain::VehicleSecurity &&
                              command->state == tk::CommandState::AwaitingResponse),
        static_cast<uint32_t>(pdTICKS_TO_MS(xTaskGetTickCount())), command->enqueued_at_ms,
        command->timeout_ms, authentication || sleep_probe || wake ? command->phase_started_at_ms : command->last_tx_ms,
        authentication || sleep_probe || wake ? tk::CommandRunner::kDefaultStepTimeoutMs
                       : tk::CommandRunner::kDefaultResponseTimeoutMs};
    return context.matches(state,
        msg.has_to_destination && msg.has_from_destination &&
            msg.from_destination.which_sub_destination == UniversalMessage_Destination_domain_tag &&
            msg.from_destination.sub_destination.domain == UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY &&
            msg.to_destination.which_sub_destination == UniversalMessage_Destination_routing_address_tag
                ? msg.to_destination.sub_destination.routing_address.bytes : nullptr,
        msg.to_destination.which_sub_destination == UniversalMessage_Destination_routing_address_tag
                ? msg.to_destination.sub_destination.routing_address.size : 0,
        msg.request_uuid.size ? msg.request_uuid.bytes : nullptr, msg.request_uuid.size);
}

bool VehicleController::deliver_vcsec_response_(const UniversalMessage_RoutableMessage& msg,
                                               bool success, const char* error, bool authenticated_rejection) {
    const auto kind = vcsec_reply_context_.kind();
    if ((kind != tk::VcsecReplyKind::Action && kind != tk::VcsecReplyKind::Status) ||
        !vcsec_response_matches_(msg, kind) ||
        (msg.has_signedMessageStatus &&
         (msg.signedMessageStatus.operation_status != UniversalMessage_OperationStatus_E_OPERATIONSTATUS_OK ||
          msg.signedMessageStatus.signed_message_fault != UniversalMessage_MessageFault_E_MESSAGEFAULT_ERROR_NONE))) {
        return false;
    }
    return command_runner_.handle_response(tk::BleDomain::VehicleSecurity,
        msg.request_uuid.size ? msg.request_uuid.bytes : nullptr, msg.request_uuid.size,
        msg.which_sub_sigData == UniversalMessage_RoutableMessage_signature_data_tag &&
            msg.sub_sigData.signature_data.which_sig_type == Signatures_SignatureData_AES_GCM_Response_data_tag,
        msg.which_sub_sigData == UniversalMessage_RoutableMessage_signature_data_tag &&
            msg.sub_sigData.signature_data.which_sig_type == Signatures_SignatureData_AES_GCM_Response_data_tag
                ? msg.sub_sigData.signature_data.sig_type.AES_GCM_Response_data.counter : 0,
        success, error, authenticated_rejection).routed;
}

void VehicleController::handle_empty_vcsec_reply_(const UniversalMessage_RoutableMessage& msg) {
    if (!vcsec_response_matches_(msg, vcsec_reply_context_.kind()) || vcsec_reply_context_.kind() != tk::VcsecReplyKind::Action) return;
    if (msg.has_signedMessageStatus &&
        (msg.signedMessageStatus.operation_status != UniversalMessage_OperationStatus_E_OPERATIONSTATUS_OK ||
         msg.signedMessageStatus.signed_message_fault != UniversalMessage_MessageFault_E_MESSAGEFAULT_ERROR_NONE)) return;
    if (msg.which_sub_sigData != 0) {
        if (msg.which_sub_sigData != UniversalMessage_RoutableMessage_signature_data_tag ||
            msg.sub_sigData.signature_data.which_sig_type != Signatures_SignatureData_AES_GCM_Response_data_tag) {
            return;
        }
        auto* peer = client_->get_peer(UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY);
        size_t hash_size = 0;
        const auto* hash = client_->get_last_request_hash(UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY, &hash_size);
        const auto& signature = msg.sub_sigData.signature_data.sig_type.AES_GCM_Response_data;
        const uint8_t ciphertext = 0;
        uint8_t output = 0;
        size_t output_size = 0;
        if (!peer || !peer->is_initialized() || !hash || !hash_size ||
            peer->decrypt_response(&ciphertext, 0, signature.nonce, signature.tag, hash, hash_size,
                msg.flags, msg.has_signedMessageStatus ? msg.signedMessageStatus.signed_message_fault
                    : UniversalMessage_MessageFault_E_MESSAGEFAULT_ERROR_NONE,
                signature.counter, &output, 1, &output_size) != 0 || output_size != 0 ||
            !peer->validate_response_counter(signature.counter)) return;
    }
    (void)deliver_vcsec_response_(msg, true, "");
}

void VehicleController::handle_vcsec_frame_(const UniversalMessage_RoutableMessage& msg) {
    if (!msg.has_from_destination ||
        msg.from_destination.which_sub_destination != UniversalMessage_Destination_domain_tag ||
        msg.from_destination.sub_destination.domain != UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY) return;
    if (msg.which_payload == 0) {
        handle_empty_vcsec_reply_(msg);
        return;
    }
    if (msg.which_payload != UniversalMessage_RoutableMessage_protobuf_message_as_bytes_tag) return;
    const Signatures_SignatureData* sig_data = nullptr;
    if (msg.which_sub_sigData != 0) {
        if (msg.which_sub_sigData != UniversalMessage_RoutableMessage_signature_data_tag ||
            msg.sub_sigData.signature_data.which_sig_type != Signatures_SignatureData_AES_GCM_Response_data_tag) {
            ESP_LOGW(TAG, "Dropping VCSEC response with unsupported signature type");
            return;
        }
        sig_data = &msg.sub_sigData.signature_data;
    }
    UniversalMessage_MessageFault_E fault = UniversalMessage_MessageFault_E_MESSAGEFAULT_ERROR_NONE;
    if (msg.has_signedMessageStatus) {
        fault = msg.signedMessageStatus.signed_message_fault;
    }
    const UniversalMessage_RoutableMessage_protobuf_message_as_bytes_t* payload =
        &msg.payload.protobuf_message_as_bytes;
    UniversalMessage_RoutableMessage_protobuf_message_as_bytes_t decrypt_buffer;
    if (sig_data && sig_data->which_sig_type == Signatures_SignatureData_AES_GCM_Response_data_tag) {
        const auto kind = vcsec_reply_context_.kind();
        if (kind == tk::VcsecReplyKind::SessionInfo || !vcsec_response_matches_(msg, kind)) return;
        auto* session = client_->get_peer(UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY);
        size_t req_hash_len = 0;
        const pb_byte_t* req_hash = client_->get_last_request_hash(
            UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY, &req_hash_len);
        if (tk::vcsec_payload_admission(true, session && session->is_initialized(),
                                       req_hash && req_hash_len > 0) == tk::VcsecPayloadAdmission::Drop) {
            ESP_LOGW(TAG, "Dropping encrypted VCSEC response without decryption context");
            return;
        }
        size_t dec_len = 0;
        int ret = session->decrypt_response(
            payload->bytes, payload->size,
            sig_data->sig_type.AES_GCM_Response_data.nonce,
            sig_data->sig_type.AES_GCM_Response_data.tag,
            req_hash, req_hash_len, msg.flags, fault,
            sig_data->sig_type.AES_GCM_Response_data.counter,  // VCSEC counts its responses
            decrypt_buffer.bytes, sizeof(decrypt_buffer.bytes), &dec_len);
        if (ret == 0) {
            if (!session->validate_response_counter(sig_data->sig_type.AES_GCM_Response_data.counter)) {
                ESP_LOGW(TAG, "Dropping replayed encrypted VCSEC response");
                return;
            }
            decrypt_buffer.size = dec_len;
            payload = &decrypt_buffer;
        } else {
            ESP_LOGE(TAG, "Failed to decrypt VCSEC response (%d)", ret);
            return;
        }
    }


    VCSEC_FromVCSECMessage vcsec_msg = VCSEC_FromVCSECMessage_init_default;
    if (client_->parse_from_vcsec_message(
            const_cast<UniversalMessage_RoutableMessage_protobuf_message_as_bytes_t*>(payload), &vcsec_msg) != 0) return;
    switch (vcsec_msg.which_sub_message) {
        case VCSEC_FromVCSECMessage_commandStatus_tag: {
            if (!vcsec_response_matches_(msg, vcsec_reply_context_.kind())) return;
            const auto decision = tk::evaluate_vcsec_operation_status(
                static_cast<int>(vcsec_msg.sub_message.commandStatus.operationStatus));
            if (decision.action == tk::VcsecOpStatusAction::Wait) {
                ESP_LOGD(TAG, "VCSEC command status WAIT; awaiting final status");
                return;
            }
            // A successful status acknowledgement is not the status sample requested by a poll.
            if (decision.is_ok && vcsec_reply_context_.kind() == tk::VcsecReplyKind::Status) return;
            (void)deliver_vcsec_response_(msg, decision.is_ok, decision.error_message,
                sig_data && sig_data->which_sig_type == Signatures_SignatureData_AES_GCM_Response_data_tag &&
                vcsec_msg.sub_message.commandStatus.operationStatus == VCSEC_OperationStatus_E_OPERATIONSTATUS_ERROR);
            return;
        }
        case VCSEC_FromVCSECMessage_vehicleStatus_tag: {
            const auto& status = vcsec_msg.sub_message.vehicleStatus;
            const tk::SleepState reported = tk::sleep_state_from_vcsec(
                status.vehicleSleepStatus == VCSEC_VehicleSleepStatus_E_VEHICLE_SLEEP_STATUS_AWAKE,
                status.vehicleSleepStatus == VCSEC_VehicleSleepStatus_E_VEHICLE_SLEEP_STATUS_ASLEEP);
            vcsec_sleep_state_.store(static_cast<int>(reported));
            note_vcsec_sleep_(reported);
            if (reported == tk::SleepState::Asleep) {
                command_runner_.notify_vehicle_asleep();
                if (!command_runner_.info_session().is_authenticated()) {
                    invalidate_session_runtime_locked_(UniversalMessage_Domain_DOMAIN_INFOTAINMENT);
                }
            }
            if (tk::vcsec_status_confirms_wake(reported, status.has_closureStatuses)) {
                command_runner_.notify_vehicle_awake(true);
            }
            command_runner_.notify_sleep_status_received(
                reported, vcsec_response_matches_(msg, tk::VcsecReplyKind::SleepProbe));
            // Passive broadcasts still update sleep/wake state. Only the current transmitted
            // attempt can deliver a poll result or finish an action, including an empty UUID.
            if (vcsec_reply_context_.kind() == tk::VcsecReplyKind::Status) {
                if (deliver_vcsec_response_(msg, true, "") && vehicle_status_callback_) {
                    vehicle_status_callback_(status);
                }
            } else {
                (void)deliver_vcsec_response_(msg, true, "");
            }
            return;
        }
        case VCSEC_FromVCSECMessage_nominalError_tag: {
            if (!vcsec_response_matches_(msg, vcsec_reply_context_.kind())) return;
            const auto generic_error = vcsec_msg.sub_message.nominalError.genericError;
            ESP_LOGW(TAG, "VCSEC Nominal Error: %d", static_cast<int>(generic_error));
            const auto decision = tk::classify_vcsec_nominal_error(static_cast<uint32_t>(generic_error));
            (void)deliver_vcsec_response_(msg, false, decision.reason,
                sig_data && sig_data->which_sig_type == Signatures_SignatureData_AES_GCM_Response_data_tag &&
                decision.known);
            return;
        }
        default:
            // The reference accepts valid non-error, non-CommandStatus action replies. This
            // includes a decoded empty protobuf; it never satisfies a status poll or auth step.
            if (vcsec_reply_context_.kind() == tk::VcsecReplyKind::Action) {
                (void)deliver_vcsec_response_(msg, true, "");
            }
            return;
    }
}

void VehicleController::handle_carserver_frame_(const UniversalMessage_RoutableMessage& msg) {
    if (msg.which_payload != UniversalMessage_RoutableMessage_protobuf_message_as_bytes_tag) return;
    if (msg.which_sub_sigData != 0 &&
        (msg.which_sub_sigData != UniversalMessage_RoutableMessage_signature_data_tag ||
         msg.sub_sigData.signature_data.which_sig_type != Signatures_SignatureData_AES_GCM_Response_data_tag)) {
        return;
    }
    if (!command_runner_.dispatcher().match_response_or_record_rejection(
            tk::BleDomain::Infotainment,
            msg.request_uuid.size > 0 ? msg.request_uuid.bytes : nullptr, msg.request_uuid.size)) {
        ESP_LOGD(TAG, "CarServer response has no matching request");
        return;
    }
    const Signatures_SignatureData* sig_data = nullptr;
    if (msg.which_sub_sigData == UniversalMessage_RoutableMessage_signature_data_tag) {
        sig_data = &msg.sub_sigData.signature_data;
    }
    UniversalMessage_MessageFault_E fault = UniversalMessage_MessageFault_E_MESSAGEFAULT_ERROR_NONE;
    if (msg.has_signedMessageStatus) {
        fault = msg.signedMessageStatus.signed_message_fault;
    }
    CarServer_Response response = CarServer_Response_init_default;
    const bool has_response_counter = sig_data &&
        sig_data->which_sig_type == Signatures_SignatureData_AES_GCM_Response_data_tag;
    uint32_t response_counter = 0;
    int res = client_->parse_payload_car_server_response(
        const_cast<UniversalMessage_RoutableMessage_protobuf_message_as_bytes_t*>(&msg.payload.protobuf_message_as_bytes),
        const_cast<Signatures_SignatureData*>(sig_data), msg.which_sub_sigData, fault, msg.flags, &response,
        &response_counter);
    if (res != 0) {
        ESP_LOGE(TAG, "Failed to parse CarServer response (%d)", res);
        return;
    }
    auto* peer = client_->get_peer(UniversalMessage_Domain_DOMAIN_INFOTAINMENT);
    if (has_response_counter && (!peer || !peer->validate_response_counter(response_counter))) {
        if (!peer) {
            ESP_LOGW(TAG, "Infotainment peer missing for response counter %lu",
                     (unsigned long)response_counter);
        } else {
            ESP_LOGW(TAG, "Duplicate response counter detected: %lu",
                     (unsigned long)response_counter);
        }
        return;
    }

    bool is_success = true;
    std::string err;
    if (response.has_actionStatus) {
        if (response.actionStatus.result == CarServer_OperationStatus_E_OPERATIONSTATUS_OK) {
            is_success = true;
        } else {
            is_success = false;
            err = "Infotainment action failed";
            if (response.actionStatus.has_result_reason &&
                response.actionStatus.result_reason.which_reason == CarServer_ResultReason_plain_text_tag) {
                const char* plain_text = response.actionStatus.result_reason.reason.plain_text;
                if (std::strcmp(plain_text, "already_set") == 0) {
                    err = "already_set";
                } else {
                    err += ": ";
                    err += plain_text;
                }
            }
        }
    }

    // H1: Complete response routing only after authentication and both replay checks.
    const uint8_t* uuid_ptr = (msg.request_uuid.size > 0) ? msg.request_uuid.bytes : nullptr;
    const size_t uuid_len = msg.request_uuid.size;
    auto outcome = command_runner_.handle_response(
        tk::BleDomain::Infotainment,
        uuid_ptr, uuid_len,
        has_response_counter, response_counter,
        is_success, err, has_response_counter && response.has_actionStatus &&
            response.actionStatus.result == CarServer_OperationStatus_E_OPERATIONSTATUS_ERROR);

    if (!outcome.routed) {
        if (outcome.drop_reason == tk::DispatchDropReason::Replay) {
            ESP_LOGW(TAG, "CarServer response dropped as replay (counter=%lu)",
                     (unsigned long)response_counter);
        } else {
            ESP_LOGD(TAG, "CarServer response dropped (reason=%d)",
                     static_cast<int>(outcome.drop_reason));
        }
        return;
    }

    // Successfully routed: deliver vehicleData callbacks
    if (response.which_response_msg == CarServer_Response_vehicleData_tag) {
        const auto& vd = response.response_msg.vehicleData;
        if (vd.has_charge_state)       on_charge_state_(vd.charge_state);
        if (vd.has_climate_state)      on_climate_state_(vd.climate_state);
        if (vd.has_drive_state)        on_drive_state_(vd.drive_state);
        if (vd.has_tire_pressure_state) on_tire_pressure_state_(vd.tire_pressure_state);
        if (vd.has_closures_state)     on_closures_state_(vd.closures_state);
    }
}

void VehicleController::process_rx_frame_(const uint8_t* frame, size_t len) {
    if (!client_) return;

    UniversalMessage_RoutableMessage msg = UniversalMessage_RoutableMessage_init_default;
    if (client_->parse_universal_message(const_cast<uint8_t*>(frame), len, &msg) != 0) {
        struct ParseFailLog {
            [[gnu::noinline]] static void emit(size_t len, size_t buffered) {
                const size_t frame_bytes = len + tk::RxFramer::kHeaderSize;
                const size_t trailing = buffered >= frame_bytes ? buffered - frame_bytes : 0;
                ESP_LOGW(TAG, "Failed to parse universal message (%zu bytes, trailing=%zu)", len, trailing);
            }
        };
        ParseFailLog::emit(len, command_runner_.rx_framer().buffered_bytes());
        return;
    }

    const bool session_info = msg.which_payload == UniversalMessage_RoutableMessage_session_info_tag;
    const bool error_status = msg.has_signedMessageStatus &&
        (msg.signedMessageStatus.signed_message_fault != UniversalMessage_MessageFault_E_MESSAGEFAULT_ERROR_NONE ||
         msg.signedMessageStatus.operation_status != UniversalMessage_OperationStatus_E_OPERATIONSTATUS_OK);
    if ((session_info || error_status) && !response_matches_current_(msg)) {
        if (error_status &&
            !(msg.signedMessageStatus.signed_message_fault == UniversalMessage_MessageFault_E_MESSAGEFAULT_ERROR_NONE &&
              msg.signedMessageStatus.operation_status == UniversalMessage_OperationStatus_E_OPERATIONSTATUS_WAIT)) {
            struct UnmatchedFaultLog {
                [[gnu::noinline]] static void emit(const UniversalMessage_RoutableMessage& m) {
                    const int from_domain = (m.has_from_destination &&
                        m.from_destination.which_sub_destination == UniversalMessage_Destination_domain_tag)
                        ? static_cast<int>(m.from_destination.sub_destination.domain) : -1;
                    const unsigned to_len = (m.has_to_destination &&
                        m.to_destination.which_sub_destination == UniversalMessage_Destination_routing_address_tag)
                        ? static_cast<unsigned>(m.to_destination.sub_destination.routing_address.size) : 0u;
                    ESP_LOGW(TAG, "Dropped unmatched vehicle fault %u op=%u from=%d to_len=%u uuid_len=%u",
                             static_cast<unsigned>(m.signedMessageStatus.signed_message_fault),
                             static_cast<unsigned>(m.signedMessageStatus.operation_status),
                             from_domain, to_len, static_cast<unsigned>(m.request_uuid.size));
                }
            };
            UnmatchedFaultLog::emit(msg);
        }
        return;
    }
    if (error_status) {
        bool authenticated = false;
        if (msg.which_sub_sigData == UniversalMessage_RoutableMessage_signature_data_tag &&
            msg.sub_sigData.signature_data.which_sig_type == Signatures_SignatureData_AES_GCM_Response_data_tag) {
            if (!authenticate_fault_reply_(msg)) return;
            authenticated = true;  // Authenticates fault/AAD, never the outer operation_status.
        }
        if (msg.signedMessageStatus.signed_message_fault == UniversalMessage_MessageFault_E_MESSAGEFAULT_ERROR_NONE &&
            msg.signedMessageStatus.operation_status == UniversalMessage_OperationStatus_E_OPERATIONSTATUS_WAIT) return;
        handle_signed_message_fault_(msg, authenticated);
        if (session_info) handle_session_info_frame_(msg);  // Its separate HMAC still must verify.
        return;
    }
    if (session_info) {
        handle_session_info_frame_(msg);
        return;
    }

    if (msg.from_destination.which_sub_destination == UniversalMessage_Destination_domain_tag) {
        switch (msg.from_destination.sub_destination.domain) {
            case UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY:
                handle_vcsec_frame_(msg);
                break;
            case UniversalMessage_Domain_DOMAIN_INFOTAINMENT:
                handle_carserver_frame_(msg);
                break;
            default:
                break;
        }
    }
}

bool VehicleController::charge_sample_pending_() noexcept {
    portENTER_CRITICAL(&telemetry_pending_mux_);
    const bool pending = (telemetry_pending_mask_ & PendingCharge) != 0;
    portEXIT_CRITICAL(&telemetry_pending_mux_);
    return pending;
}

void VehicleController::drive_command_runner_(uint32_t queued_retry_id) {
    if (!command_identity_ready_()) {
        retire_vcsec_contexts_();
        return;
    }

    auto* cmd = command_runner_.current_command();
    if (cmd && cmd->is_completed && !cmd->on_complete) {
        command_builders_[cmd->id % tk::CommandRunner::kMaxQueueSize] = nullptr;
        command_runner_.pop_current();
        cmd = command_runner_.current_command();
    }

    if (!cmd) {
        retire_vcsec_contexts_();
        return;
    }

    const uint32_t now_ms = static_cast<uint32_t>(pdTICKS_TO_MS(xTaskGetTickCount()));
    const bool connected = ble_connected();
    const auto sleep_state = static_cast<tk::SleepState>(vcsec_sleep_state_.load());
    const bool awake = (sleep_state == tk::SleepState::Awake);
    const bool asleep = (sleep_state == tk::SleepState::Asleep);

    tk::TxAction action = command_runner_.tick(now_ms, connected, awake, asleep);
    if (action == tk::TxAction::SendWake) {
        invalidate_session_runtime_locked_(UniversalMessage_Domain_DOMAIN_INFOTAINMENT);
    }
    const auto kind = vcsec_reply_context_.kind();
    const auto expected_state = kind == tk::VcsecReplyKind::SessionInfo ? tk::CommandState::WaitingVcsecAuth
        : kind == tk::VcsecReplyKind::SleepProbe ? tk::CommandState::CheckingSleep
        : kind == tk::VcsecReplyKind::WakePrerequisite ? tk::CommandState::WaitingWake
        : tk::CommandState::AwaitingResponse;
    if (!connected || cmd->is_completed || cmd->state != expected_state) retire_vcsec_contexts_();

    if (cmd->is_completed && !cmd->on_complete) {
        command_builders_[cmd->id % tk::CommandRunner::kMaxQueueSize] = nullptr;
        command_runner_.pop_current();
        return;
    }

    if (action == tk::TxAction::None) {
        return;
    }

    // A prior response can already have supplied the missing sample in this iteration.
    // Let the normal cache publication and bootstrap decision run before this retry's first write.
    if (action == tk::TxAction::SendCommandPayload && cmd->id == queued_retry_id &&
        !cmd->payload_maybe_sent && charge_sample_pending_()) return;

    // B1: tesla-ble builders already emit the complete wire frame (Client::prepend_length).
    // tk::build_ble_tx_frame() keeps it unchanged and is exercised against the real library by
    // test/test_tesla_ble_harness.cpp; tk::is_well_formed_ble_frame() refuses a malformed frame.
    const int res = tk::build_ble_tx_frame(
        tx_buffer_, tk::RxFramer::kMaxFrameLength, [&](uint8_t* buf, size_t* len) -> int {
            // Raw WhitelistAdd has no routable reply address. Other ordinary builders retain
            // one stable address, while the VCSEC helper restores it after each scoped attempt.
            if (action != tk::TxAction::SendVcsecSessionInfoRequest &&
                action != tk::TxAction::SendVcsecStatusRequest &&
                action != tk::TxAction::SendWake &&
                !(action == tk::TxAction::SendCommandPayload && cmd->domain == tk::BleDomain::VehicleSecurity) &&
                !initialize_routing_address_()) return -1;
            switch (action) {
                case tk::TxAction::SendVcsecSessionInfoRequest:
                    ESP_LOGD(TAG, "Sending VCSEC SessionInfoRequest");
                    return build_vcsec_attempt_(tk::VcsecReplyKind::SessionInfo, buf, len);
                case tk::TxAction::SendVcsecStatusRequest:
                    ESP_LOGD(TAG, "Sending VCSEC StatusRequest");
                    return build_vcsec_attempt_(tk::VcsecReplyKind::SleepProbe, buf, len);
                case tk::TxAction::SendWake:
                    ESP_LOGI(TAG, "Sending VCSEC Wake action");
                    return build_vcsec_attempt_(tk::VcsecReplyKind::WakePrerequisite, buf, len);
                case tk::TxAction::SendInfoSessionInfoRequest:
                    ESP_LOGD(TAG, "Sending Infotainment SessionInfoRequest");
                    return client_->build_session_info_request_message(
                        UniversalMessage_Domain_DOMAIN_INFOTAINMENT, buf, len);
                case tk::TxAction::SendCommandPayload: {
                    if (cmd->domain == tk::BleDomain::VehicleSecurity && cmd->name != "Whitelist Add Key") {
                        return build_vcsec_attempt_(cmd->vcsec_reply_kind, buf, len);
                    }
                    auto& builder = command_builders_[cmd->id % tk::CommandRunner::kMaxQueueSize];
                    if (!builder) {
                        ESP_LOGE(TAG, "Missing builder for command '%s'", cmd->name.c_str());
                        return -1;
                    }
                    ESP_LOGD(TAG, "Building command payload for '%s'", cmd->name.c_str());
                    const int rc = builder(client_.get(), buf, len);
                    if (rc == 0) {
                        UniversalMessage_Domain d = (cmd->domain == tk::BleDomain::VehicleSecurity)
                            ? UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY
                            : UniversalMessage_Domain_DOMAIN_INFOTAINMENT;
                        pb_byte_t req_uuid[16] = {0};
                        size_t req_uuid_len = sizeof(req_uuid);
                        if (client_->get_last_request_uuid(d, req_uuid, &req_uuid_len) && req_uuid_len == 16) {
                            std::memcpy(cmd->uuid.data(), req_uuid, 16);
                        }
                    }
                    return rc;
                }
                default:
                    return -1;
            }
        });

    if (res == 0 && tk::is_well_formed_ble_frame(tx_buffer_)) {
        if (ble_) command_runner_.notify_tx_started(action);
        if (ble_ && ble_->write(tx_buffer_)) {
            if (action == tk::TxAction::SendCommandPayload && cmd->completes_on_transmit) {
                ESP_LOGI(TAG, "Sent payload for '%s' (completes on transmit)", cmd->name.c_str());
            }
            vcsec_reply_context_.transmitted();
            command_runner_.notify_tx_complete(action, now_ms);
            if (cmd->is_completed) retire_vcsec_contexts_();
        } else {
            retire_vcsec_contexts_();
            ESP_LOGW(TAG, "BLE write failed for action %d", static_cast<int>(action));
            command_runner_.notify_tx_failed("BLE write failed", now_ms);
        }
    } else {
        retire_vcsec_contexts_();
        if (res == 0) {
            ESP_LOGE(TAG, "Refusing malformed TX frame for action %d (%u bytes)",
                     static_cast<int>(action), static_cast<unsigned>(tx_buffer_.size()));
        } else {
            ESP_LOGE(TAG, "Failed to build payload for action %d (res=%d)", static_cast<int>(action), res);
        }
        command_runner_.notify_tx_failed("Payload build failed", now_ms, true);
    }
}

void VehicleController::loop_task_fn_(void* arg) {
    tk::stack_watch_sample(tk::StackWatch::Vehicle); // current task at entry
    tk::StackWatchScope f135_task_exit(tk::StackWatch::Vehicle);

  try {
    auto* self = static_cast<VehicleController*>(arg);
    if (!self || !self->await_task_start_()) {
        // Cancellation is acknowledged inside await_task_start_(). No watchdog, mutex, BLE object
        // or vehicle state has been touched, so a second-create OOM unwinds without cross-core kill.
        tk::stack_watch_sample(tk::StackWatch::Vehicle); // no C++ unwind on delete
        vTaskDelete(nullptr);
        return;
    }

    // Subscribe to the Task Watchdog. The independent heap supervisor covers the wedge caused by
    // memory exhaustion; this covers the one it structurally cannot see — a task blocked forever on
    // a semaphore, the BLE stack or a socket, with the heap looking perfectly healthy the whole
    // time. This task is the right subscriber because it is the one that must keep ticking for the
    // device to be doing anything at all.
    //
    // The 60 s watchdog budget is distinct from the normal 50 ms cadence. Foreground commands
    // have a 20 s budget and automatic enrollment a 6 s budget. Feed once per completed loop
    // iteration so stalled BLE work or a blocked dependency does not look like normal polling.
    // A failed subscription is logged and the loop runs on unwatched: losing the watchdog is worse
    // than not having it, but far better than refusing to poll the car.
    tk::TaskWatchdogSubscription watchdog;
    try {
    if (!watchdog.subscribe()) {
        ESP_LOGW(TAG, "vehicle_loop could not subscribe to the task watchdog — a wedged poll will "
                      "no longer reboot the device automatically");
    }
    uint32_t last_poll_ticks    = 0;
    uint32_t last_connect_ticks = 0;
    tk::TelemetryPollState telemetry_poll{};
    bool     prev_window        = false;  // edge-detect the active window
    auto     prev_sleep         = tk::SleepState::Unknown;  // edge-detect VCSEC sleep flag
    tk::WakePollState wake_poll{};         // one-shot charge poll on the VCSEC wake edge (#264)
    tk::ChargePausePollState charge_pause{};
    tk::IterationFaultLog fault_log{};
    while (true) {
        tk::StackWatchScope f135_iteration_exit(tk::StackWatch::Vehicle);
      // Feed the task watchdog FIRST and UNCONDITIONALLY, before anything that can block or throw.
      // Gating it on the work below would make a long-but-legitimate command look like a hang; put
      // after the work, a throw would skip it and turn an already-contained OOM into a reboot.
      watchdog.feed();
      // FreeRTOS retains the historical low mark. The outer iteration scope records it after
      // this round, including contained faults and early continues, after local guards retire.

      // Iteration-boundary containment (issue #204): the poll injections + bookkeeping below
      // call command builders and touch std::string caches that can throw std::bad_alloc.
      // An escape would unwind into the FreeRTOS C task trampoline → std::terminate → reboot,
      // and a reboot loop also re-opens the car-poll window (defeating sleep). Contain it, then
      // fall through to the tail delay so we never spin a tight error loop.
      try {
        // NimBLE callbacks only enqueue fixed POD records. Drain them here, in a normal task with
        // the task-level exception boundary, before pumping the command runner.
        self->ble_->service_pending();
        self->process_ble_host_events_();
        if (self->ble_fault_.exchange(false)) {
            ESP_LOGW(TAG, "BLE deferred processing fault — dropping link to reset BLE state");
            if (self->ble_connected()) self->ble_->disconnect();
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }
        bool runner_failed = false;
        char runner_what[64] = {0};   // bounded copy of e.what(); logged only after the unlock
        {
            // RAII give — drive_command_runner_() releases vehicle_mutex_ on unwind
            // so it can't wedge every later command.
            tk::SemGuard g(self->vehicle_mutex_);
            try {
                if (self->command_identity_ready_()) self->drive_command_runner_(wake_poll.queued_retry_id);
                if (wake_poll.queued_retry_id) {
                    // This read-only poll enters AwaitingResponse only after its payload write succeeds.
                    auto* cmd = self->command_runner_.current_command();
                    const bool sent = cmd && cmd->id == wake_poll.queued_retry_id &&
                                      cmd->state == tk::CommandState::AwaitingResponse;
                    // The bootstrap schedules the next attempt. Disable the runner's inner
                    // response retry so one counted command sends at most one full payload.
                    if (sent) cmd->max_retries = cmd->retry_count;
                    wake_poll.observe_queued_retry(sent,
                        self->command_runner_.contains_command(wake_poll.queued_retry_id),
                        tk::uptime_seconds(static_cast<uint64_t>(esp_timer_get_time())));
                }
            } catch (const std::exception& e) {
                runner_failed = true;
                snprintf(runner_what, sizeof(runner_what), "%s", e.what());
                self->mark_vcsec_unknown_();
                self->ble_fault_.store(true);
            } catch (...) {
                runner_failed = true;
                self->mark_vcsec_unknown_();
                self->ble_fault_.store(true);
            }
        }

        if (runner_failed) {
            ESP_LOGE(TAG, "drive_command_runner_ threw (%s) — resetting BLE link",
                     runner_what[0] ? runner_what : "unknown");
        }

        // Incoming state callbacks only copied nanopb POD into the latest-value mailbox.
        // The vehicle mutex is now released, so parsers may materialize strings and publish caches
        // without creating a nested vehicle_mutex_ -> cache_mutex_ / heap dependency.
        self->process_pending_telemetry_();

        // A parse fault flagged from frame processing: drop the link once,
        // outside the vehicle mutex. Disconnect drives apply_ble_link_state_(false), which clears the
        // RX framer buffer and resets sessions so the next connect re-syncs cleanly —
        // turning a would-be abort()/reboot into a brief reconnect.
        const bool parse_fault = self->ble_fault_.exchange(false);
        if (parse_fault) {
            ESP_LOGW(TAG, "BLE parse fault — dropping link to clear corrupt RX state");
            if (self->ble_connected()) self->ble_->disconnect();
        }

        // While NOT paired we stay completely out of the way: the auto-pair task owns the
        // connection and the single command queue, and a stray charge poll injected into
        // that queue mid-handshake corrupts the pairing exchange (overlapping responses →
        // RX reassembly errors → pairing never completes).
        const bool identity_ready = self->command_identity_ready_();
        // Preserve the outer short-circuit: a failed cached-presence probe may retry NVS,
        // which must remain behind identity admission as well as the pure decision.
        bool paired = identity_ready && tk::session_can_operate(identity_ready, self->has_session(),
                                                               self->session_available());

        // ── VCSEC sleep-flag sampler (feeds link_state()'s asleep debounce) ───────────────
        // The RX path updates vcsec_sleep_state_ from the car's vehicleSleepStatus on
        // every VCSEC poll, including auto_pair_task's idle health probe — the only BLE
        // traffic while parked. Sample that atomic state here and fold it into the debounce clock so link_state() can require a
        // STABLE ASLEEP run before showing "Vehicle asleep". UNKNOWN breaks the run.
        // Log only on a transition so the serial console reveals what the car actually reports
        // (e.g. whether VCSEC ever asserts ASLEEP, or just flaps for COP) without spamming.
        uint32_t now_ticks = xTaskGetTickCount();
        const uint32_t now_s = tk::uptime_seconds(static_cast<uint64_t>(esp_timer_get_time()));
        bool charging_state = false;
        tk::WakeSample sample = tk::WakeSample::Unknown;
        const uint32_t previous_retry_id = wake_poll.queued_retry_id;
        if (paired) {
            const bool conn = self->ble_connected();
            bool stopped = false;
            bool charge_complete = false;
            uint8_t charge_valid_mask = 0;
            uint32_t charge_stamp_s = 0;
            uint32_t charge_gen = 0;
            {
                // Classify and timestamp the same sample without copying its strings.
                tk::MutexGuard g(self->cache_mutex_);
                if (g) {
                    const auto& cs = self->last_known_charge_;
                    charging_state = cs.valid && (cs.charging_state == "Charging" ||
                                                  cs.charging_state == "Starting");
                    stopped = cs.valid && cs.charging_state == "Stopped";
                    charge_complete = tk::charge_state_bootstrap_complete(cs);
                    charge_valid_mask = (tk::charge_battery_level_valid(cs) ? 1u : 0u) |
                                        (tk::charge_limit_soc_valid(cs) ? 2u : 0u) |
                                        (tk::charge_amps_valid(cs) ? 4u : 0u) |
                                        (tk::charge_state_known(cs) ? 8u : 0u);
                    charge_stamp_s = self->last_charge_s_.load();
                    charge_gen = self->charge_state_generation_.load();
                }
            }
            const bool have_charge = charge_gen != 0;

            tk::SleepState st = static_cast<tk::SleepState>(
                self->vcsec_sleep_state_.load());
            if (st != prev_sleep) {
                ESP_LOGI(TAG, "VCSEC sleep flag: %s", self->vcsec_sleep_raw());
                prev_sleep = st;
            }

            self->note_vcsec_sleep_(st);
            if (st == tk::SleepState::Asleep) sample = tk::WakeSample::Asleep;
            else if (st == tk::SleepState::Awake) sample = tk::WakeSample::Awake;

            // Dual-trigger one-shot charge poll (issue #264, #300, #301):
            //   1. Wake edge on ASLEEP→AWAKE after debounced asleep run
            //   2. Bootstrap when paired & connected but the cached ChargeState is missing,
            //      stale, or incomplete (e.g. charging_amps omitted right after an MCU reboot).
            //      Age, generation and completeness — not bare validity — are the key: a car that
            //      drove away and came back reconnects with a *valid* but hours-old reading, and a
            //      newly booted MCU can answer with valid SOC while omitting charging_amps. Use the
            //      ChargeState-specific clock — seconds_since_contact also advances for
            //      climate/drive/tyres/closures and so cannot prove the SOC itself is current.
            const uint32_t charge_age = have_charge ? activity_seconds_() - charge_stamp_s : 0;
            const bool stably_asleep = self->vcsec_stably_asleep_(tk::kAsleepDebounceS);
            const bool prev_saw_incomplete = wake_poll.saw_incomplete_charge;
            const bool prev_incomplete_exhausted = wake_poll.incomplete_exhausted;
            tk::wake_poll_update(wake_poll,
                                 {sample, stably_asleep, conn, have_charge, charge_age, now_s,
                                  charge_complete, charge_gen});
            if (!prev_saw_incomplete && wake_poll.saw_incomplete_charge) {
                log_incomplete_charge_bootstrap(charge_valid_mask, false, 0);
            } else if (!prev_incomplete_exhausted && wake_poll.incomplete_exhausted) {
                log_incomplete_charge_bootstrap(charge_valid_mask, true, wake_poll.incomplete_retries);
            }
            charge_pause.observe(charging_state && have_charge && charge_age < tk::kChargeCacheFreshS,
                                 stopped, stably_asleep, now_s);
        } else {
            // Unpaired: the sampler above does not run, so retire any armed edge and pending
            // request rather than carry them across a pairing reset.
            wake_poll = {};
            charge_pause = {};
        }

        // A complete sample, lost link, stable sleep or pairing reset can retire the
        // tracked ID before its payload was sent. Withdraw that exact read from the FIFO.
        if (previous_retry_id && !wake_poll.queued_retry_id) {
            tk::SemGuard g(self->vehicle_mutex_);
            if (g) self->command_runner_.cancel_queued_background_read(previous_retry_id);
        }

        // ── Active-window gate ──────────────────────────────────────────────────────────
        // The three background blocks below open an INFOTAINMENT session, which keeps the
        // car's main computer awake. Run them ONLY while the car has a reason to be awake,
        // so a parked, idle car can actually reach sleep (no vampire drain). The window is
        // open when EITHER holds:
        //   • an evcc/manual command in the last kActiveWindowS (last_cmd_s_), OR
        //   • the car is charging (cached charging_state — a charging car is awake anyway).
        // We deliberately do NOT open the window merely because the car is observed awake:
        // that is self-perpetuating — our own infotainment polling keeps the MCU awake, which
        // would re-open the window, so the car could never finish its idle→sleep transition.
        // evcc starts charging via a command (→ window opens → charging_state then holds it
        // open for the session), so signals 1+2 cover the cases evcc cares about. When the
        // window closes we stop polling and drop the link once so the MCU idles into sleep.
        // The supervisor's VCSEC health poll keeps running (it never wakes the MCU) as a
        // connection-health check. Idle evcc reads may use the last cache value; during this
        // active window get_charge_state requires a recent ChargeState instead, and
        // get_vehicle_climate (which also calls active_window_now_) refuses an in-window
        // climate snapshot older than tk::kActiveClimateStateMaxAgeS.
        // Gate the charging arm on FRESH contact: charging_state is a RAM cache never invalidated on
        // a link drop, so a car that unplugged and left (or dropped BLE) while cached "Charging"
        // would otherwise hold the window open forever → perpetual scanning. A charging, reachable
        // car answers the ~10 s charge poll, so its contact stays fresh (< kAwakeMaxAgeS). Decision +
        // boundary are host-tested in logic/active_window.hpp; get_charge_state() asks the SAME
        // member so the poll and the cached read can never disagree about the window.
        bool window = self->active_window_now_(charging_state);
        bool defer_idle_drop = false;

        // Falling edge: window just closed → drop the live link or cancel any warm-up connect
        // attempt so the radio goes quiet and the car can sleep.
        if (paired && prev_window && !window) {
            // Foreground commands and the background health probe own this same arbitration.
            // Recheck recency after acquiring it; retain the edge if its owner is still busy.
            tk::SemGuard command_guard(self->command_mutex_, 0);
            if (!command_guard || self->cmd_in_flight_.load()) {
                defer_idle_drop = true;
            } else {
                window = self->active_window_now_(charging_state);
                if (!window) {
                    if (self->ble_connected()) {
                        ESP_LOGI(TAG, "idle: dropping link so car can sleep");
                        self->ble_->disconnect();
                    } else {
                        self->ble_->stop_connecting();
                    }
                }
            }
        }
        // Rising edge: window just opened → refresh the cache promptly (reset throttles).
        if (paired && !prev_window && window) {
            last_poll_ticks = last_connect_ticks = 0;
            telemetry_poll.reset();
        }
        prev_window = window || defer_idle_drop;

        // Warm-up connect (paired + window): non-blocking, idempotent, throttled.
        if (paired && window && !self->ble_connected()
            && (now_ticks - last_connect_ticks > pdMS_TO_TICKS(15000))) {
            last_connect_ticks = now_ticks;
            self->ble_->connect("");
        }

        // Background charge-state refresh (paired + connected). Triggers share one poll:
        //   • the 10 s in-window cadence (recent command or charging) — this infotainment poll
        //     may surface a volatile recovery hint if the vehicle reports an authorization fault; and
        //   • a one-shot on the VCSEC wake edge (issue #264) or cache-invalid bootstrap, fired ONCE
        //     outside the window so a self-woken or rebooted-awake car refreshes its stale/empty SOC
        //     without our opening the window — otherwise evcc keeps acting on the stale reading or
        //     failing on HTTP 503s. While the window is open the 10 s cadence mostly covers it,
        //     but a pending one-shot can still fire between two cadence ticks. The first such
        //     poll may enqueue one Drive companion per episode; ChargeState retries stay charge-only;
        //   • a short ChargeState-only follow-up after a charging stop (#485).
        // All use NO_WAKE_SKIP: a car reported ASLEEP is skipped and no explicit wake command is
        // requested. UNKNOWN/AWAKE can still permit Infotainment/SessionInfo traffic; its physical
        // wake effect requires measurement. The one-shot also refreshes the drive cache so evcc's
        // odometer is current after a drive; it uses the same NO_WAKE_SKIP policy.
        const bool poll_cadence = window && (now_ticks - last_poll_ticks > pdMS_TO_TICKS(10000));
        const bool pause_probe_due = !window && charge_pause.due(sample, now_s);
        const bool wake_pending = wake_poll.pending && !wake_poll.drive_refreshed && !wake_poll.armed_for_incomplete;
        if (tk::charge_poll_due({paired, poll_cadence, self->ble_connected(),
                                 self->cmd_in_flight_.load(), now_s, pause_probe_due}, wake_poll)) {
            uint32_t charge_command_id = 0;
            {
                tk::SemGuard g(self->vehicle_mutex_);
                charge_command_id = self->enqueue_background_poll_(
                    "Charge State Poll", tk::BleDomain::Infotainment,
                    +[](TeslaBLE::Client* client, uint8_t* buff, size_t* len) {
                        return client->build_car_server_get_vehicle_data_message(
                            buff, len, CarServer_GetVehicleData_getChargeState_tag);
                    });
                if (charge_command_id && tk::wake_poll_refreshes_drive(poll_cadence, wake_pending)) {
                    wake_poll.drive_refreshed = self->enqueue_background_poll_(
                        "Drive State Poll", tk::BleDomain::Infotainment, build_drive_state_poll);
                }
            }
            tk::charge_poll_commit(wake_poll, now_s, charge_command_id);
            if (charge_command_id) {
                if (poll_cadence) last_poll_ticks = now_ticks;
                if (pause_probe_due) charge_pause.begin_attempt(now_s);
                ESP_LOGD(TAG, "background charge-state refresh…");
            }
        }

        // Background telemetry refresh: one domain per 30 s, normally climate → drive → tires →
        // closures. Missing/stale climate gets at most two consecutive attempts before the next
        // other domain, so a failed first attempt need not wait a full ~120 s rotation. The normal
        // rotation retains its place across priority retries. These are slow-changing (cabin temp, tyre
        // pressure, odometer), so a relaxed 30 s cadence costs nothing visible while cutting how
        // often the BLE radio is active — each poll on a weak link can desync into a multi-second
        // retry burst that, via WiFi/BT radio coexistence, steals airtime from the HTTP server.
        // The evcc-critical charge poll above stays at 10 s. Climate also feeds evcc's climater
        // (/vehicle_data endpoints=climate_state, freshness-bounded inside the window) and drive
        // feeds evcc's odometer (endpoints=drive_state); tires and closures are web UI / MQTT
        // only. All NO_WAKE_SKIP.
        if (telemetry_poll.due({paired, window, self->ble_connected(), self->cmd_in_flight_.load(),
                                now_ticks, pdMS_TO_TICKS(30000)})) {
            telemetry_poll.begin_attempt(now_ticks);
            self->enqueue_telemetry_round_(telemetry_poll);
        }
        // Publish only after the complete successful iteration, never from entry or its catch.
        if (tk::vehicle_iteration_successful(runner_failed, parse_fault))
            tk::runtime_vehicle_progress_publish(static_cast<uint64_t>(esp_timer_get_time()) / 1000);
      } catch (...) {
          tk::report_iteration_fault(fault_log, static_cast<uint64_t>(esp_timer_get_time()) / 1000,
              [](uint32_t suppressed) { ESP_LOGE(TAG, "iteration fault; %u suppressed", (unsigned)suppressed); });
      }

      vTaskDelay(pdMS_TO_TICKS(50));
    }
    } catch (...) {
        tk::runtime_admission_mark_fatal();
        // Do not delete a task whose watchdog entry might still exist. An uncertain
        // cleanup parks this task without running another poll iteration.
        bool reported = false;
        while (!watchdog.release()) {
            if (!reported) {
                reported = true;
                try { ESP_LOGE(TAG, "vehicle loop parked: watchdog removal unconfirmed"); }
                catch (...) {}
            }
            watchdog.feed(true);
            tk::stack_watch_sample(tk::StackWatch::Vehicle);
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        try { ESP_LOGE(TAG, "vehicle loop boundary threw outside an iteration — stopping task"); }
        catch (...) {}
        tk::stack_watch_sample(tk::StackWatch::Vehicle); // no C++ unwind on delete
        vTaskDelete(nullptr);
    }
  } catch (...) {
      tk::runtime_admission_mark_fatal();
      try { ESP_LOGE(TAG, "vehicle loop boundary threw outside an iteration — stopping task"); }
      catch (...) {}
      tk::stack_watch_sample(tk::StackWatch::Vehicle); // no C++ unwind on delete
      vTaskDelete(nullptr);
  }
}

// ─── Data queries ─────────────────────────────────────────────────────────────

bool VehicleController::seconds_since_charge_state_(uint32_t& out) const {
    for (int attempt = 0; attempt < 3; ++attempt) {
        const uint32_t gen1 = charge_state_generation_.load();
        if (gen1 == 0) return false;
        const uint32_t stamp = last_charge_s_.load();
        const uint32_t gen2 = charge_state_generation_.load();
        if (gen1 == gen2) {
            out = activity_seconds_() - stamp;
            return true;
        }
    }
    return false;
}

bool VehicleController::active_window_now_(bool charging_state) const {
    const uint32_t lc = last_cmd_s_.load();
    const uint32_t now_s = activity_seconds_();
    const bool recent_cmd = tk::command_is_recent(lc, now_s, kActiveWindowS);
    uint32_t charge_age = 0;
    const bool have_charge = seconds_since_charge_state_(charge_age);
    return tk::active_window_open({recent_cmd, charging_state, have_charge, charge_age});
}

bool VehicleController::get_charge_state(ChargeStateResult& out, int /*timeout_ms*/,
                                         const tk::LinkState* observed_link) {
    // Serve the cached reading instantly and never block. evcc polls vehicle_data
    // frequently and times out quickly, so an on-demand connect + poll here would risk a
    // gateway timeout. Freshness is maintained out of band by loop_task while the active
    // window is open (a recent command OR the car charging). In that window, a ChargeState
    // older than kActiveChargeStateMaxAgeS is a broken feedback path and must fail instead
    // of masquerading as live data. Outside it, serving the last value is deliberate: a
    // parked idle car must be allowed to sleep without read-only evcc traffic waking it.
    ChargeStateResult cached;
    uint32_t sample = 0;
    uint32_t generation = 0;
    {
        // Keep the cache and its freshness stamp coherent. The callback updates all
        // three under this same lock; reading them in separate critical sections could
        // pair an old value with the timestamp from a newer response.
        tk::MutexGuard g(cache_mutex_);
        cached = last_known_charge_;
        sample = last_charge_s_.load();
        generation = charge_state_generation_.load();
    }
    if (!cached.valid) return false;

    uint32_t now = activity_seconds_();
    // Same active-window decision as the background poll, plus a guard against stale Charging/
    // Starting values resurfacing as HTTP 200 while the vehicle is still reachable (e.g. after
    // the 60 s charging-arm timeout without a newer ChargeState). Unreachable vehicles remain
    // servable outside the active window because emit_vehicle_charge_state() emits "Unknown"/0 kW.
    const bool charging = cached.charging_state == "Charging" ||
                          cached.charging_state == "Starting";
    const bool active_window = active_window_now_(charging);
    const tk::LinkState effective_link = observed_link ? *observed_link : link_state();
    const bool link_unreachable = effective_link == tk::LinkState::Unreachable;
    // generation is the "have sample" bit so a legitimate callback at FreeRTOS tick 0
    // is not mistaken for "never received".
    const bool have_sample_age = generation != 0;

    uint32_t sample_age_s = have_sample_age
        ? now - sample
        : 0;
    if (!tk::charge_cache_usable(cached.valid, active_window,
                                 have_sample_age, sample_age_s,
                                 charging, link_unreachable)) {
        if (!charge_cache_stale_reported_.exchange(true)) {
            ESP_LOGW(TAG,
                     "charge-state cache stale (%us old, active=%u, charging=%u) — refusing live response",
                     (unsigned)sample_age_s, active_window ? 1u : 0u, charging ? 1u : 0u);
        }
        return false;
    }

    out = std::move(cached);
    return true;
}

bool VehicleController::get_vehicle_climate(tk::VehicleClimateData& out) {
    // Cache-only, like get_charge_state(): evcc's climater polls this, and a read must never poll,
    // connect or wake the car. Only fixed-size snapshots are taken under the lock; the freshness
    // decision runs after it is released.
    tk::VehicleClimateData snapshot{};
    uint32_t sample = 0;
    uint32_t generation = 0;
    bool charging = false;
    {
        tk::SemGuard g(cache_mutex_);
        if (!g) {
            out = {};
            return false;
        }
        snapshot = tk::vehicle_climate_data(last_known_climate_);
        sample = last_climate_s_.load();
        generation = climate_state_generation_.load();
        charging = last_known_charge_.valid &&
                   (last_known_charge_.charging_state == "Charging" ||
                    last_known_charge_.charging_state == "Starting");
    }
    const uint32_t now = activity_seconds_();
    const bool active_window = active_window_now_(charging);
    // generation is the "have sample" bit so a callback at FreeRTOS tick 0 is not "never received".
    const bool have_age = generation != 0;
    const uint32_t age_s = have_age ? now - sample : 0;
    out = snapshot;
    return tk::climate_cache_usable(snapshot.valid, active_window, have_age, age_s);
}

bool VehicleController::get_vehicle_status(VehicleStatusResult& out, tk::ConnectOrigin origin,
                                           int timeout_ms) {
    out = {};
    if (!tk::runtime_admission_vehicle_ready()) return false;
    if (timeout_ms <= 0) return false;
    const uint32_t deadline = deadline_in_(static_cast<uint32_t>(timeout_ms));
    tk::SemGuard cmd_guard(command_mutex_, ticks_until_(deadline));
    if (!cmd_guard) {
        if (origin == tk::ConnectOrigin::Foreground) {
            ESP_LOGW(TAG, "vehicle-status deadline exhausted waiting for another request");
        } else {
            ESP_LOGD(TAG, "background vehicle-status deadline exhausted waiting for another request");
        }
        return false;
    }
    if (!command_identity_ready_()) {
        ESP_LOGE(TAG, "vehicle-status poll refused — runtime key is not verified");
        return false;
    }
    // Mark both HTTP and auto-pair queries in-flight so loop_task doesn't inject a slow
    // telemetry poll ahead of either one on the single BLE FIFO. This arbitration flag is
    // independent of `origin`: only the HTTP request is foreground provenance.
    tk::InFlightGuard inflight(cmd_in_flight_);
    // A VCSEC status poll is the auto-pair / wake probe as well as an HTTP read, so it
    // must be able to bring the BLE link up. With a NO-wake policy it reads status
    // (including ASLEEP) without actually waking the car.
    if (!ensure_connected_until_(capped_deadline_(deadline, 10000), origin)) return false;
    if (remaining_ms_(deadline) <= 0) {
        if (origin == tk::ConnectOrigin::Foreground) {
            ESP_LOGW(TAG, "vehicle-status deadline exhausted after BLE connect");
        } else {
            ESP_LOGD(TAG, "background vehicle-status deadline exhausted after BLE connect");
        }
        return false;
    }

    constexpr size_t kErrorCapacity = 96;
    struct StatusCompletion {
        SemaphoreHandle_t sem{xSemaphoreCreateBinary()};
        tk::StatusCompletionLatch latch{};
        bool success{false};
        std::array<char, kErrorCapacity> error{};
        uint32_t cmd_id{0};
        int32_t lock_state{0};
        int32_t sleep_status{0};
        int32_t user_presence{0};
        ~StatusCompletion() { if (sem) vSemaphoreDelete(sem); }
        StatusCompletion() = default;
        StatusCompletion(const StatusCompletion&) = delete;
        StatusCompletion& operator=(const StatusCompletion&) = delete;
    };
    auto completion = std::make_shared<StatusCompletion>();
    if (!completion->sem) {
        ESP_LOGE(TAG, "vehicle-status poll refused — command completion unavailable");
        return false;
    }
    uint32_t generation = command_generation_.fetch_add(1) + 1;
    if (generation == 0) {
        generation = 1;
        command_generation_.store(generation);
    }

    auto callback = [this, completion, generation](const VCSEC_VehicleStatus& vs) {
        if (command_generation_.load() != generation) return;
        if (!completion->latch.begin_publish()) return;
        completion->lock_state = static_cast<int32_t>(vs.vehicleLockState);
        completion->sleep_status = static_cast<int32_t>(vs.vehicleSleepStatus);
        completion->user_presence = static_cast<int32_t>(vs.userPresence);
        completion->success = true;
        completion->latch.finish_publish();
        xSemaphoreGive(completion->sem);
    };

    try {
        tk::SemGuard g(vehicle_mutex_);
        const uint32_t now_ms = pdTICKS_TO_MS(xTaskGetTickCount());
        const uint32_t timeout_ms = remaining_ms_(deadline);
        if (timeout_ms == 0) return false;
        vehicle_status_callback_ = std::move(callback);
        auto on_complete = [this, completion, generation](bool ok, const std::string& err, tk::CommandFailureInfo) {
            if (ok || command_generation_.load() != generation) return;
            if (!completion->latch.begin_publish()) return;
            const size_t n = std::min(err.size(), completion->error.size() - 1);
            if (n > 0) std::memcpy(completion->error.data(), err.data(), n);
            completion->error[n] = '\0';
            completion->success = false;
            completion->latch.finish_publish();
            xSemaphoreGive(completion->sem);
        };
        completion->cmd_id = command_runner_.enqueue(
            "VCSEC Status Poll", tk::BleDomain::VehicleSecurity, tk::WakePolicy::NoWakeSkip,
            timeout_ms, now_ms, {}, std::move(on_complete), false, 3, tk::VcsecReplyKind::Status);
        if (completion->cmd_id == 0) {
            vehicle_status_callback_ = nullptr;
            return false;
        }
        command_runner_.set_command_effect(completion->cmd_id, tk::CommandEffect::ReadOnly);
        command_builders_[completion->cmd_id % tk::CommandRunner::kMaxQueueSize] =
            +[](TeslaBLE::Client* client, uint8_t* buff, size_t* len) {
                return client->build_vcsec_information_request_message(
                    VCSEC_InformationRequestType_INFORMATION_REQUEST_TYPE_GET_STATUS, buff, len);
            };
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "vehicle-status poll threw (%s) — invalidating command FIFO", e.what());
        invalidate_and_flush_(generation);
        tk::SemGuard g(vehicle_mutex_);
        vehicle_status_callback_ = nullptr;
        return false;
    } catch (...) {
        ESP_LOGE(TAG, "vehicle-status poll threw (unknown) — invalidating command FIFO");
        invalidate_and_flush_(generation);
        tk::SemGuard g(vehicle_mutex_);
        vehicle_status_callback_ = nullptr;
        return false;
    }

    const bool signalled = (xSemaphoreTake(completion->sem, ticks_until_(deadline)) == pdTRUE);
    const bool published = completion->latch.await_outcome(signalled, [&] {
        (void)xSemaphoreTake(completion->sem, portMAX_DELAY);
    });
    const bool ok = published && (command_generation_.load() == generation) && completion->success;
    if (!ok) {
        if (!published) {
            note_completion_timeout_(
                "VCSEC Status Poll",
                origin == tk::ConnectOrigin::Foreground
                    ? tk::CompletionTimeoutPolicy::ForegroundWarn
                    : tk::CompletionTimeoutPolicy::ExpectedSilent);
            invalidate_and_flush_(generation);
        } else {
            if (origin == tk::ConnectOrigin::Foreground) {
                ESP_LOGW(TAG, "vehicle-status poll failed before deadline: %s",
                         completion->error[0] == '\0' ? "cancelled (e.g. link lost)" : completion->error.data());
            } else {
                ESP_LOGD(TAG, "vehicle-status poll cancelled before deadline (e.g. link lost): %s",
                         completion->error.data());
            }
        }
    }
    {
        tk::SemGuard g(vehicle_mutex_);
        vehicle_status_callback_ = nullptr;
        auto* cmd = command_runner_.current_command();
        if (cmd && cmd->id == completion->cmd_id) {
            command_builders_[completion->cmd_id % tk::CommandRunner::kMaxQueueSize] = nullptr;
            command_runner_.pop_current();
        }
    }
    if (ok) {
        out.valid = true;
        switch (completion->lock_state) {
            case VCSEC_VehicleLockState_E_VEHICLELOCKSTATE_LOCKED: out.lock_state = "LOCKED"; break;
            case VCSEC_VehicleLockState_E_VEHICLELOCKSTATE_UNLOCKED: out.lock_state = "UNLOCKED"; break;
            default: out.lock_state = "UNKNOWN"; break;
        }
        switch (completion->sleep_status) {
            case VCSEC_VehicleSleepStatus_E_VEHICLE_SLEEP_STATUS_AWAKE: out.sleep_status = "AWAKE"; break;
            case VCSEC_VehicleSleepStatus_E_VEHICLE_SLEEP_STATUS_ASLEEP: out.sleep_status = "ASLEEP"; break;
            default: out.sleep_status = "UNKNOWN"; break;
        }
        switch (completion->user_presence) {
            case VCSEC_UserPresence_E_VEHICLE_USER_PRESENCE_PRESENT: out.user_presence = "PRESENT"; break;
            case VCSEC_UserPresence_E_VEHICLE_USER_PRESENCE_NOT_PRESENT: out.user_presence = "NOT_PRESENT"; break;
            default: out.user_presence = "UNKNOWN"; break;
        }
    }
    if (ok && out.valid) {
        tk::completion_ok_note(completion_timeout_);
        note_reachable_();  // car answered a VCSEC status read ⇒ reachable over BLE right now
        cmd_fail_streak_.store(0);  // a clean round-trip ⇒ link healthy, reset desync backstop
        tk::MutexGuard cache_guard(cache_mutex_);
        last_known_status_ = out;
    }
    return ok && out.valid;
}
