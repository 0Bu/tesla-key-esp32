#pragma once
// One-shot charge-state poll on the VCSEC ASLEEP→AWAKE wake edge and stale-cache bootstrap (issues #264, #300, #301, #308).
// Pure, IDF-free, host-tested (test/test_logic.cpp).
//
// Problem this closes. While parked and asleep the firmware stops all infotainment polling so the
// car can sleep (see logic/active_window.hpp): the poll window opens only on a recent command or a
// cached Charging/Starting state. Plugging in the charge cable wakes the car's MCU but sends us no
// command and does not (yet) show as cached charging, so the ESP never re-reads the pack — evcc
// keeps serving a stale SOC and, when that stale value sits above minSoc, never sends the command
// that would have opened the window. The data that should trigger the action is itself the stale
// data. See the issue for the full circular-dependency writeup.
//
// Further variants of this deadlock share one shape: the car is AWAKE and reachable, but the
// wake-edge detector never sees an ASLEEP→AWAKE transition, so nothing refreshes the cache.
//   • Device power-cycle / reboot: last_known_charge_ starts invalid, and if the car is already
//     awake (or wakes before a stable asleep run can accumulate) no edge ever arrives. evcc gets
//     HTTP 503 ("stale or unavailable"), treats the read as failed, and never sends a command.
//   • The car drives away and comes back (the common daily case): the pre-drive wake already
//     consumed the arm, BLE drops on departure — which forces the sleep mirror to UNKNOWN — and the
//     reconnect on arrival reads AWAKE. That is an UNKNOWN→AWAKE transition, which never fires, and
//     the car stays awake while plugged in so no fresh stable-asleep run can re-arm it. The cache is
//     *valid*, so a bootstrap keyed on validity alone does not fire either: the pre-drive SOC
//     survives indefinitely (observed: 83% cached vs 18% actual, 8 h after the last contact).
// Validity is therefore the wrong bootstrap key — AGE is. A cache older than kChargeCacheFreshS
// cannot describe a car that has since been driven, so treat it like no cache at all.
//
// The fix: dual triggers for one shared one-shot poll.
//   1. Wake edge: on an ASLEEP→AWAKE transition after a debounced asleep run, fire exactly one
//      charge_state_poll(NO_WAKE_SKIP).
//   2. Stale-cache bootstrap: when paired and BLE-connected but last_known_charge_ is missing or
//      older than kChargeCacheFreshS (!cache_fresh), arm the same one-shot. When the car is AWAKE,
//      it fires once to refresh the cache and break the deadlock. If a poll fails/times out,
//      exponential backoff retries without hammering an unresponsive MCU (issue #301).
//   3. Awake-episode quiescence latch: once a fresh charge cache is acquired or held during an
//      awake episode, the episode latch (episode_fresh) prevents further bootstrap re-arming
//      while the car remains continuously connected and awake (issue #308). Active-window polling
//      and other BLE traffic remain possible.
//
// Both use the same NO_WAKE_SKIP poll: a car reported ASLEEP is skipped, and the device never
// asks for a wake. UNKNOWN/AWAKE can still produce Infotainment or SessionInfo traffic; its physical
// wake effect requires measurement and is not proven by NO_WAKE_SKIP. A successful poll refreshes
// the SOC cache. Charging/Starting opens the existing charging window for session polling;
// otherwise the poll does not open that window.
//
// Why arming requires a *debounced* asleep run for the wake-edge trigger:
// A single ASLEEP reading is not proof of sleep: the VCSEC flag flaps AWAKE↔ASLEEP (~60 s) while
// Cabin-Overheat-Protection cycles the A/C, and it reads UNKNOWN at boot and across a BLE reconnect.
// Arming only after the flag has held ASLEEP for the shared kAsleepDebounceS (the same debounce
// link_state() trusts before it shows "asleep") filters both: a COP blip never accumulates a stable
// run, so it never arms, and an UNKNOWN→AWAKE while the cache is still fresh never fires either.
// One poll per wake episode — after firing we re-arm only on a fresh stable-asleep run.
#include <algorithm>
#include <cstdint>

#include "logic/link_state.hpp"   // kAwakeMaxAgeS — the shared fresh-infotainment threshold

namespace tk {

// How recent last_known_charge_ must be for the bootstrap trigger to consider it trustworthy.
// Deliberately the same threshold link_state() calls "Awake": below it we hold genuinely live
// data, above it the reading is a leftover that a drive could have invalidated. The bootstrap is
// armed at most once per BLE connection or wake episode, so a tight threshold costs at most one extra
// NO_WAKE_SKIP poll while making the post-drive case impossible to miss.
inline constexpr uint32_t kChargeCacheFreshS = kAwakeMaxAgeS;

// Backoff parameters for bootstrap retries when CarServer fails / times out (issue #301)
// or returns a fresh but incomplete ChargeState (e.g. omitting charging_amps right after an
// MCU reboot). Incomplete bootstrap retries are capped per awake episode (30/60/120 s = 3.5 min)
// so a vehicle that genuinely omits a field can still reach sleep cleanly. After the final retry
// dispatches, wait kIncompleteRetryResponseWaitS (exceeding the 10 s background poll timeout) or
// until a new ChargeState generation arrives before declaring retries exhausted.
inline constexpr uint32_t kBootstrapInitialBackoffS = 30;
inline constexpr uint32_t kBootstrapMaxBackoffS = 300;
inline constexpr uint8_t  kIncompleteBootstrapMaxRetries = 3;
inline constexpr uint32_t kIncompleteRetryResponseWaitS = 15;

// The three things the VCSEC sleep flag can report to the sampler each cycle.
enum class WakeSample : uint8_t { Unknown, Asleep, Awake };

// A short EVSE pause can leave a fresh Stopped cache and an awake car with no command to
// reopen the normal poll window. Keep this budget across a BLE reconnect (#485).
inline constexpr uint32_t kChargePauseWindowS = 300;
inline constexpr uint32_t kChargePauseIntervalS = 30;

struct ChargePausePollState {
    void observe(bool fresh_charging, bool stopped, bool stably_asleep, uint32_t now_s) {
        if (!stopped || stably_asleep) {
            tracking_ = false;
        } else if (was_charging_) {
            tracking_ = true;
            stopped_at_s_ = last_attempt_s_ = now_s;
        } else if (tracking_ && now_s - stopped_at_s_ >= kChargePauseWindowS) {
            tracking_ = false;
        }
        was_charging_ = fresh_charging && !stably_asleep;
    }

    bool due(WakeSample sleep, uint32_t now_s) const {
        return tracking_ && sleep == WakeSample::Awake &&
               now_s - stopped_at_s_ < kChargePauseWindowS &&
               now_s - last_attempt_s_ >= kChargePauseIntervalS;
    }

    void begin_attempt(uint32_t now_s) { last_attempt_s_ = now_s; }

private:
    uint32_t stopped_at_s_ = 0;
    uint32_t last_attempt_s_ = 0;
    bool was_charging_ = false;
    bool tracking_ = false;
};

// State the vehicle loop carries across iterations. Zero-initialized is the correct
// "just booted, nothing observed yet, not armed" starting point.
struct WakePollState {
    uint32_t queued_retry_id = 0;           // scheduler withdraws this unsent FIFO entry on episode reset/completion
    bool drive_refreshed = false;           // one companion Drive request per awake/connected episode
    bool armed = false;                      // debounced-asleep or bootstrap arm; next AWAKE fires one poll
    bool pending = false;                    // latched fire request until connected & queue-idle
    bool bootstrap_dispatched = false;       // bootstrap one-shot has already armed for this connection
    bool episode_fresh = false;              // fresh complete charge cache acquired/held (or incomplete retries exhausted) for this awake episode (issue #308)
    bool saw_incomplete_charge = false;      // observed a newly arrived fresh-but-incomplete ChargeState in this episode
    bool incomplete_exhausted = false;       // bounded incomplete retries finished without a complete ChargeState
    bool armed_for_incomplete = false;       // currently armed/pending request belongs to an incomplete-bootstrap retry
    bool incomplete_retry_in_flight = false; // an incomplete-bootstrap retry has been dispatched and awaits reply/timeout
    uint8_t incomplete_retries = 0;          // bounded retries dispatched after observing an incomplete ChargeState
    uint32_t bootstrap_backoff_s = 0;        // current backoff interval in seconds
    uint32_t next_bootstrap_retry_s = 0;     // earliest now_s for next retry attempt (or final-retry response deadline)
    uint32_t observed_charge_gen = 0;        // ChargeState generation already accounted for by this episode

    inline void note_asleep(bool stably_asleep) {
        if (pending) {
            pending = false;
            armed = true;  // Wait for a new explicit AWAKE sample before queueing.
        }
        if (stably_asleep) {
            queued_retry_id = 0;
            drive_refreshed = false;
            armed = true;
            pending = false;
            episode_fresh = false;
            bootstrap_dispatched = false;
            saw_incomplete_charge = false;
            incomplete_exhausted = false;
            armed_for_incomplete = false;
            incomplete_retry_in_flight = false;
            incomplete_retries = 0;
            bootstrap_backoff_s = 0;
            next_bootstrap_retry_s = 0;
            observed_charge_gen = 0;
        }
    }

    inline void note_awake() {
        if (armed) {
            armed = false;
            pending = true;
        }
    }

    inline void note_bootstrap(bool ble_connected, bool cache_fresh, uint32_t now_s = 0,
                               bool cache_fresh_incomplete = false,
                               uint32_t charge_generation = 0) {
        if (!ble_connected) {
            return;
        }
        if (cache_fresh) {
            queued_retry_id = 0;
            episode_fresh = true;
            if (armed_for_incomplete) {
                armed = false;
                pending = false;
                armed_for_incomplete = false;
            }
            saw_incomplete_charge = false;
            incomplete_retry_in_flight = false;
            bootstrap_backoff_s = 0;
            next_bootstrap_retry_s = 0;
            observed_charge_gen = charge_generation;
            return;
        }
        if (queued_retry_id) return;
        if (episode_fresh) {
            // Once a fresh complete cache is acquired (or bounded incomplete retries are
            // exhausted) for this awake episode, stay quiescent while continuously connected
            // and awake (issue #308) — unless a newly arrived ChargeState overwrote the cache
            // with an incomplete snapshot while this episode still has retry budget remaining
            // (e.g. an Infotainment MCU reboot while VCSEC keeps BLE connected and AWAKE).
            if (!incomplete_exhausted && incomplete_retries < kIncompleteBootstrapMaxRetries &&
                cache_fresh_incomplete &&
                charge_generation != 0 && charge_generation != observed_charge_gen) {
                episode_fresh = false;
                bootstrap_dispatched = true;
                saw_incomplete_charge = true;
                incomplete_retry_in_flight = false;
                armed_for_incomplete = false;
                observed_charge_gen = charge_generation;
                bootstrap_backoff_s = kBootstrapInitialBackoffS;
                next_bootstrap_retry_s = now_s + bootstrap_backoff_s;
            }
            return;
        }
        if (!bootstrap_dispatched) {
            bootstrap_dispatched = true;
            armed = true;
            armed_for_incomplete = false;
            observed_charge_gen = charge_generation;
            bootstrap_backoff_s = kBootstrapInitialBackoffS;
            next_bootstrap_retry_s = now_s + bootstrap_backoff_s;
            return;
        }
        if (armed || pending) {
            // Keep the generation baseline current until the armed/pending poll actually
            // dispatches, so a concurrent sample before dispatch cannot masquerade as its reply.
            observed_charge_gen = charge_generation;
            return;
        }
        const bool has_new_sample =
            (charge_generation != 0)
                ? (charge_generation != observed_charge_gen)
                : (cache_fresh_incomplete && !saw_incomplete_charge && !incomplete_retry_in_flight);
        if (incomplete_retry_in_flight) {
            if (has_new_sample) {
                observed_charge_gen = charge_generation;
                incomplete_retry_in_flight = false;
            } else if (incomplete_retries >= kIncompleteBootstrapMaxRetries) {
                if (now_s - next_bootstrap_retry_s < (uint32_t{1} << 31)) {
                    incomplete_retry_in_flight = false;
                } else {
                    return;
                }
            }
        }
        if (cache_fresh_incomplete && has_new_sample && !saw_incomplete_charge) {
            // A newly received ChargeState arrived without required evcc control fields (e.g.
            // charging_amps omitted immediately after a vehicle MCU reboot). Schedule bounded
            // retries starting from kBootstrapInitialBackoffS instead of latching quiescence.
            saw_incomplete_charge = true;
            observed_charge_gen = charge_generation;
            bootstrap_backoff_s = kBootstrapInitialBackoffS;
            next_bootstrap_retry_s = now_s + bootstrap_backoff_s;
            return;
        }
        if (saw_incomplete_charge && incomplete_retries >= kIncompleteBootstrapMaxRetries) {
            incomplete_exhausted = true;
            episode_fresh = true;
            saw_incomplete_charge = false;
            incomplete_retry_in_flight = false;
            bootstrap_backoff_s = 0;
            next_bootstrap_retry_s = 0;
            return;
        }
        // Retry intervals are at most 300 seconds, below half the uint32 clock range.
        if (now_s - next_bootstrap_retry_s < (uint32_t{1} << 31)) {
            armed = true;
            armed_for_incomplete = saw_incomplete_charge;
            incomplete_retry_in_flight = false;
            observed_charge_gen = charge_generation;
            bootstrap_backoff_s = (bootstrap_backoff_s == 0)
                ? kBootstrapInitialBackoffS
                : std::min(bootstrap_backoff_s * 2, kBootstrapMaxBackoffS);
            next_bootstrap_retry_s = now_s + bootstrap_backoff_s;
        }
    }

    inline void note_disconnected() {
        queued_retry_id = 0;
        drive_refreshed = false;
        pending = false;
        armed = false;
        bootstrap_dispatched = false;
        episode_fresh = false;
        saw_incomplete_charge = false;
        incomplete_exhausted = false;
        armed_for_incomplete = false;
        incomplete_retry_in_flight = false;
        incomplete_retries = 0;
        bootstrap_backoff_s = 0;
        next_bootstrap_retry_s = 0;
        observed_charge_gen = 0;
    }

    void observe_queued_retry(bool transmitted, bool still_queued, uint32_t now_s) noexcept {
        if (!queued_retry_id) return;
        if (transmitted) {
            ++incomplete_retries;
            incomplete_retry_in_flight = true;
            const uint32_t wait_s = incomplete_retries >= kIncompleteBootstrapMaxRetries
                ? kIncompleteRetryResponseWaitS : bootstrap_backoff_s;
            next_bootstrap_retry_s = now_s + wait_s;
        } else if (still_queued) {
            return;
        } else {
            // Local skip, cancellation or expiry before payload submission. Retry on a later
            // awake sample with backoff, even during persistent local/transport failure.
            bootstrap_backoff_s = kBootstrapInitialBackoffS;
            next_bootstrap_retry_s = now_s + bootstrap_backoff_s;
        }
        queued_retry_id = 0;
    }

    bool take_pending(uint32_t now_s, uint32_t command_id) noexcept {
        if (!pending || !command_id) return false;
        pending = false;
        if (armed_for_incomplete) {
            armed_for_incomplete = false;
            queued_retry_id = command_id;
        } else {
            if (bootstrap_backoff_s == 0) bootstrap_backoff_s = kBootstrapInitialBackoffS;
            next_bootstrap_retry_s = now_s + bootstrap_backoff_s;
        }
        return true;
    }
};

struct WakePollInputs {
    WakeSample sample;                     // this cycle's VCSEC sleep reading
    bool       vcsec_stably_asleep;        // the current ASLEEP run has held >= kAsleepDebounceS
    bool       ble_connected = true;       // whether BLE link is connected
    // Raw charge-cache facts, threshold applied here rather than by the caller — the same split
    // WindowInputs uses for have_contact/contact_age_s, so the decision stays host-testable.
    bool       have_charge_cache = true;   // a ChargeState has been received since boot / re-pair
    uint32_t   charge_cache_age_s = 0;     // seconds since that ChargeState (valid iff have_charge_cache)
    uint32_t   now_s = 0;                  // monotonic uptime seconds for retry backoff (#301)
    bool       charge_cache_complete = true; // all reachable-null evcc control fields are valid
    uint32_t   charge_generation = 0;      // monotonic ChargeState publication counter (0 = none/unspecified)
};

// A cached ChargeState that is young enough to belong to this awake episode.
inline constexpr bool charge_cache_young(const WakePollInputs& in) {
    return in.have_charge_cache && in.charge_cache_age_s < kChargeCacheFreshS;
}

// A cached ChargeState we are willing to trust for episode quiescence: present, young enough
// that the car cannot have been driven since, and complete (no omitted/invalid evcc control
// fields such as charging_amps right after a vehicle MCU reboot).
inline constexpr bool charge_cache_fresh(const WakePollInputs& in) {
    return charge_cache_young(in) && in.charge_cache_complete;
}

// A fresh ChargeState arrived during this episode, but omitted or invalidated a control field.
inline constexpr bool charge_cache_fresh_incomplete(const WakePollInputs& in) {
    return charge_cache_young(in) && !in.charge_cache_complete;
}

// Update the WakePollState from this cycle's telemetry sample.
inline void wake_poll_update(WakePollState& st, const WakePollInputs& in) {
    if (!in.ble_connected) {
        st.note_disconnected();
        return;
    }
    st.note_bootstrap(in.ble_connected, charge_cache_fresh(in), in.now_s,
                      charge_cache_fresh_incomplete(in), in.charge_generation);
    switch (in.sample) {
        case WakeSample::Asleep:
            st.note_asleep(in.vcsec_stably_asleep);
            break;
        case WakeSample::Awake:
            st.note_awake();
            break;
        case WakeSample::Unknown:
        default:
            break;
    }
}

struct ChargePollGateInputs {
    bool paired = false;
    bool poll_cadence = false;
    bool ble_connected = false;
    bool cmd_in_flight = false;
    uint32_t now_s = 0;
    bool pause_probe_due = false;
};

// Pure pre-enqueue check: decides whether the vehicle loop should attempt a background
// charge-state poll this iteration WITHOUT consuming st.pending or advancing backoff timing.
// The poll is due if the device is paired, connected, queue-idle (!cmd_in_flight), and EITHER:
//   • poll_cadence is true (10 s periodic refresh within the active window), OR
//   • a wake-edge or bootstrap poll request is latched in st.pending (issue #264), OR
//   • a bounded charge-pause probe is due (issue #485).
inline bool charge_poll_due(const ChargePollGateInputs& in, const WakePollState& st) noexcept {
    return in.paired && (in.poll_cadence || st.pending || in.pause_probe_due) &&
           in.ble_connected && !in.cmd_in_flight;
}

// Commit wake/bootstrap request consumption and backoff timing ONLY after queue insertion
// actually succeeded. If a foreground command took ownership while waiting for the Vehicle mutex
// or the command queue was full, enqueued is false and st.pending / retry timing stay intact.
inline void charge_poll_commit(WakePollState& st, uint32_t now_s, uint32_t command_id) noexcept {
    st.take_pending(now_s, command_id);
}

// Single-step helper combining admission and immediate transmission for tests that assume
// immediate queue acceptance. Production scheduling calls charge_poll_due() before locking and
// charge_poll_commit(..., command_id) after enqueue_background_poll_() returns.
inline bool charge_poll_should_fire(const ChargePollGateInputs& in, WakePollState& st) {
    if (charge_poll_due(in, st)) {
        charge_poll_commit(st, in.now_s, 1);
        st.observe_queued_retry(true, true, in.now_s);  // simulated immediate transport success
        return true;
    }
    return false;
}

// Snapshot wake_pending before the dispatch gate consumes it. A pause probe on its own only
// needs ChargeState; the wake/bootstrap path still refreshes the odometer once after a drive.
inline bool wake_poll_refreshes_drive(bool poll_cadence, bool wake_pending) noexcept {
    return !poll_cadence && wake_pending;
}

// Advance the one-shot state machine by one sample; return true iff a charge poll should fire
// immediately, assuming channel is idle and connected.
// Composes wake_poll_update and charge_poll_should_fire so test coverage aligns with the
// production loop call-site.
inline bool wake_edge_should_poll(WakePollState& st, const WakePollInputs& in) {
    wake_poll_update(st, in);
    return charge_poll_should_fire({true, false, in.ble_connected, false, in.now_s}, st);
}

}  // namespace tk
