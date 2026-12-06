// Command dispatch: the BLE connect helper, the shared result callback (incl. the
// advisory recovery-hint / desync-backstop heuristics), the generic VCSEC/Infotainment command
// runners, and every user-facing command (wake/charge/limit/port/lock/climate/…).
// Part of the VehicleController implementation split — see vehicle_ctrl_internal.hpp.

#include "vehicle_ctrl.hpp"
#include "vehicle_ctrl_internal.hpp"
#include <esp_log.h>
#include <esp_timer.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <exception>
#include <utility>

// protobuf generated headers (from tesla-ble)
#include <vcsec.pb.h>
#include <car_server.pb.h>

static const char* TAG = "vehicle_ctrl";

// ─── Connectivity ─────────────────────────────────────────────────────────────

bool VehicleController::ensure_connected_until_(uint32_t deadline, tk::ConnectOrigin origin) {
    if (!ble_) return false;
    if (ble_->is_connected()) {
        // The telemetry loop may have established this link outside this helper. It is still
        // proof that the previous failure run ended; otherwise a later independent outage can
        // inherit the old streak and have its first occurrence suppressed.
        tk::connect_ok_note(connect_fail_);
        return true;
    }
    const int timeout_ms = remaining_ms_(deadline);
    if (timeout_ms <= 0) return false;
    // This is the ONE place a connect attempt is started and bounded, so it is also where
    // the UI's "Searching…" countdown is armed: the attempt gives up exactly at this
    // deadline. Armed for the whole attempt and cleared on every exit path, so the Bluetooth
    // row counts this phase down instead of showing an unbounded animation.
    //
    // The loop exits on that SAME deadline rather than on an accumulated sleep count. Summing
    // nominal 200 ms sleeps under-counts real time — each iteration costs at least its sleep
    // plus tick rounding and preemption (WiFi/BLE coexistence readily adds more), and
    // connect() itself was never counted at all — so the attempt used to outlive the deadline
    // the UI was showing and park the row on "timing out…" for the difference. One clock for
    // the wait and the countdown, the same rule idle_until_next_health_poll_ follows.
    connect_deadline_.store(deadline);
    const int64_t attempt_start_us = esp_timer_get_time();
    ble_->connect("");
    while (!ble_->is_connected() &&
           (int32_t)(deadline - xTaskGetTickCount()) > 0) {
        TickType_t left = ticks_until_(deadline);
        TickType_t step = pdMS_TO_TICKS(200);
        vTaskDelay(left < step ? left : step);
    }
    if (!ble_->is_connected()) {
        ble_->stop_connecting();  // drop the intent so the device returns to idle scanning
        connect_deadline_.store(0);
        // Say what actually happened, and only as often as it is worth saying. The old line
        // ("connection timeout after 10000ms", ERROR, every attempt) asserted a timed-out
        // connect even when the scan never matched the car at all, and a car parked elsewhere
        // therefore emitted 7117 ERROR lines a week — see logic/connect_outcome.hpp for the
        // measurement and the rate-limit rule. Use only adverts from THIS attempt here; the
        // public target_connectable() intentionally retains 90 s of history for a stable UI
        // and would otherwise mislabel a car that has just driven away.
        // target_connectable_since() snapshots fixed advert metadata and compares the cached
        // target name without allocating. Retain exception containment at this diagnostic seam;
        // -1 also represents an unavailable scan snapshot and avoids a false BLE-limit alarm.
        int connectable = -1;
        try {
            connectable = ble_->target_connectable_since(attempt_start_us);
        } catch (...) {
        }
        const tk::ConnectFail kind = tk::connect_fail_from_connectable(connectable);
        // Origin is explicit rather than inferred from cmd_in_flight_: the background health
        // probe raises that flag too so loop_task cannot inject telemetry into the same FIFO.
        // Foreground requests remain unthrottled; unattended probes use the slow heartbeat.
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL;
        switch (tk::connect_fail_note(connect_fail_, kind, origin, now_ms)) {
            case tk::ConnectLog::Error:
                ESP_LOGE(TAG, "BLE connect gave up after %dms: %s (attempt %u of this run)",
                         timeout_ms, tk::connect_fail_text(kind), (unsigned) connect_fail_.streak);
                break;
            case tk::ConnectLog::Warn:
                ESP_LOGW(TAG, "BLE connect gave up after %dms: %s (attempt %u of this run; "
                              "repeating every %llu min while unchanged)",
                         timeout_ms, tk::connect_fail_text(kind), (unsigned) connect_fail_.streak,
                         (unsigned long long)(tk::kConnectFailRepeatMs / 60000ULL));
                break;
            case tk::ConnectLog::Suppress:
                // Same cause as the last attempt and not a heartbeat tick. Production builds
                // compile at maximum INFO and therefore emit no line here; only a diagnostic
                // build compiled with maximum DEBUG can expose individual attempts. /status
                // still carries the BLE scan verdict in either build.
                ESP_LOGD(TAG, "BLE connect gave up after %dms: %s (attempt %u)",
                         timeout_ms, tk::connect_fail_text(kind), (unsigned) connect_fail_.streak);
                break;
        }
        return false;
    }
    connect_deadline_.store(0);
    tk::connect_ok_note(connect_fail_);   // a link closes the run; the next failure reports as new
    return true;
}

// ─── Callback factory ─────────────────────────────────────────────────────────

std::string VehicleController::last_command_error() const {
    if (!result_mutex_) return last_error_;
    tk::SemGuard g(result_mutex_);
    return last_error_;
}

void VehicleController::set_last_command_error(const std::string& err) {
    if (!result_mutex_) {
        last_error_ = err;
        return;
    }
    tk::SemGuard g(result_mutex_);
    last_error_ = err;
}

void VehicleController::publish_command_outcome_(const CommandOutcome& outcome) {
    std::string error = outcome.success ? std::string{} : outcome.error;
    if (!outcome.success && tk::execution_uncertain(outcome.failure) &&
        error.find(tk::uncertain_command_reason()) != 0) {
        error.insert(0, "; ");
        error.insert(0, tk::uncertain_command_reason());
    }
    if (!result_mutex_) { last_error_.swap(error); return; }
    tk::SemGuard g(result_mutex_);
    last_error_.swap(error);  // No allocation or destruction under the result leaf lock.
}

std::shared_ptr<VehicleController::CommandCompletion>
VehicleController::begin_completion_(uint32_t& generation) {
    auto completion = std::make_shared<CommandCompletion>();
    generation = command_generation_.fetch_add(1) + 1;
    if (generation == 0) {
        generation = 1;
        command_generation_.store(generation);
    }
    return completion;
}

void VehicleController::invalidate_and_flush_(uint32_t generation) noexcept {
    // Invalidate first so any in-flight or late completions are recognized as stale.
    if (command_generation_.load() == generation) {
        uint32_t next = generation + 1;
        command_generation_.store(next ? next : 1);
    }
    {
        tk::SemGuard g(vehicle_mutex_);
        retire_vcsec_contexts_();
        try {
            command_runner_.clear();
        } catch (...) {
            // Cancellation can allocate its diagnostic before releasing the head. Do not let
            // persistent OOM retain that slot or any request behind it.
            ble_fault_.store(true);
        }
        while (command_runner_.current_command()) command_runner_.pop_current();
        command_builders_.fill(nullptr);
        request_framer_reset_();
        command_runner_.dispatcher().reset();
        mark_vcsec_unknown_();
    }
    try {
        if (ble_) ble_->disconnect();
    } catch (...) {
        ble_fault_.store(true);
    }
}

void VehicleController::note_completion_timeout_(
        const char* name, tk::CompletionTimeoutPolicy timeout_policy) {
    // Callers hold command_mutex_, so the health-timeout state is serialized with every
    // command path. The logging consequence is identical for the generic command runner and the
    // direct vehicle-status callback path; keeping it here prevents either from bypassing policy.
    const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL;
    switch (tk::completion_timeout_note(completion_timeout_, timeout_policy, now_ms)) {
        case tk::CompletionTimeoutLog::Warn:
            if (timeout_policy == tk::CompletionTimeoutPolicy::ForegroundWarn) {
                ESP_LOGW(TAG, "'%s' timed out — invalidating request and flushing command FIFO",
                         name);
            } else {
                ESP_LOGW(TAG, "background health '%s' timed out — invalidating request and "
                              "flushing command FIFO (attempt %u of this run; repeating every %u min)",
                         name, (unsigned)completion_timeout_.streak,
                         (unsigned)(tk::kCompletionTimeoutRepeatMs / 60000ULL));
            }
            break;
        case tk::CompletionTimeoutLog::Suppress:
            ESP_LOGD(TAG, "background '%s' timed out — invalidating request and flushing command FIFO",
                     name);
            break;
    }
}

VehicleController::CommandOutcome VehicleController::await_completion_(
        const std::shared_ptr<CommandCompletion>& completion,
        uint32_t generation, uint32_t deadline, const char* name,
        tk::CompletionTimeoutPolicy timeout_policy) {
    bool invalidated = false;
    try {
        CommandOutcome out;
        if (!completion || !completion->sem) {
            out.error = "command completion unavailable";
            return out;
        }
        const bool signalled =
            xSemaphoreTake(completion->sem, ticks_until_(deadline)) == pdTRUE;
        if (signalled && command_generation_.load() == generation) {
            tk::completion_ok_note(completion_timeout_);
            out.completed = completion->completed;
            out.success   = completion->success;
            out.no_op     = completion->no_op;
            out.failure   = completion->failure;
            out.error     = completion->error.data();
            if (!out.error.empty()) ESP_LOGW(TAG, "command failed: %s", out.error.c_str());
            if (completion->drop_link) {
                ESP_LOGW(TAG, "telemetry desync: %d consecutive BLE failures — dropping link to resync",
                         kCmdFailDropStreak);
            }
            if (completion->callback_fault) {
                ESP_LOGE(TAG, "result callback failed — command result may be partial");
            }
            return out;
        }

        // Copy only POD under Vehicle lock before invalidation discards queue evidence.
        out.failure = tk::uncertain_command_failure();
        {
            tk::SemGuard g(vehicle_mutex_, pdMS_TO_TICKS(50));
            if (g && command_generation_.load() == generation)
                out.failure = command_runner_.pending_failure_info(completion->command_id);
        }
        invalidate_and_flush_(generation);
        invalidated = true;
        note_completion_timeout_(name, timeout_policy);
        if (tk::execution_uncertain(out.failure)) out.error = tk::uncertain_command_reason();
        else out.error = "command completion deadline exhausted";
        return out;
    } catch (...) {
        // Result strings are fallible too. Release ownership before the outer HTTP/task
        // boundary handles the failure; even a completed command must not strand the FIFO.
        if (!invalidated) invalidate_and_flush_(generation);
        throw;
    }
}

VehicleController::ResultCb VehicleController::make_result_cb_(
        const std::shared_ptr<CommandCompletion>& completion,
        uint32_t generation, bool auth_fail_is_health_probe, bool response_expected) {
    return [this, completion, generation, auth_fail_is_health_probe, response_expected](
            bool success, const std::string& msg, tk::CommandFailureInfo info) {
      // A timeout flush synchronously invokes queued callbacks. Generation is deliberately
      // checked before any state mutation, so such callbacks cannot complete a later request.
      if (command_generation_.load() != generation) return;
      try {
        completion->completed = true;
        completion->success = success;
        completion->no_op = success ? info.no_op : tk::CommandNoOp::None;
        completion->failure = success ? tk::CommandFailureInfo{}
            : tk::CommandFailureInfo{info.severity, info.outcome};
        if (completion->success && response_expected) {
            // A successful response breaks a consecutive-error streak. A TX-only completion
            // proves only local submission, so it cannot stamp reachability or reset that streak.
            // Only the supervisor's
            // successful health response clears the volatile recovery hint itself.
            auth_fail_streak_ = 0;
            cmd_fail_streak_.store(0);  // link is answering cleanly → reset the desync backstop
            // It also proves the car is reachable over BLE right now (this fires for the
            // idle VCSEC health poll too), which keeps link_state() out of "Unreachable"
            // while the car merely sleeps nearby. NO_WAKE polls don't update note_contact_.
            note_reachable_();
        }
        if (!success) {
            // The runner owns msg until this synchronous callback returns. Copy only the
            // bounded visible result before signalling; no intermediate error allocation.
            const char* visible = tk::execution_uncertain(completion->failure)
                ? tk::uncertain_command_reason() : msg.c_str();
            const size_t error_size = std::min(std::strlen(visible), completion->error.size() - 1);
            std::memcpy(completion->error.data(), visible, error_size);
            completion->error[error_size] = '\0';
            // Soft-desync backstop: when the link is churning (buffer-recovery storm) or
            // timing out, drop the link after kCmdFailDropStreak consecutive transport faults.
            // Explicit responses from the car (role refusals, auth failures, whitelist status,
            // or nominal command rejections) prove the BLE link is answering cleanly, so they
            // reset the streak rather than dropping the connection under legitimate negative tests.
            // A local "vehicle asleep" skip/fail exchanged nothing over BLE: it neither counts
            // as a transport fault nor as contact (tk::classify_command_failure).
            switch (tk::classify_command_failure(msg)) {
                case tk::CommandFailureOrigin::VehicleResponse:
                    cmd_fail_streak_.store(0);
                    note_reachable_();
                    break;
                case tk::CommandFailureOrigin::LocalPolicy:
                    break;
                case tk::CommandFailureOrigin::TransportOrTimeout:
                    if (cmd_fail_streak_.fetch_add(1) + 1 >= kCmdFailDropStreak) {
                        cmd_fail_streak_.store(0);
                        if (believed_paired_.load() && !ble_fault_.exchange(true)) {
                            completion->drop_link = true;
                        }
                    }
                    break;
            }
            // These response strings are only recovery hints. A text match cannot establish
            // that the vehicle deleted a key. The supervisor can retry enrollment with the
            // same stored key and bounded backoff, but never rotate identity or erase sessions.
            // A successful health response clears only this advisory connection hint.
            if (msg.find("whitelist") != msg.npos) {
                if (believed_paired_.load()) {
                    pairing_recovery_hint_.store(true, std::memory_order_release);
                    repair_notice_.store(true, std::memory_order_release);
                    auth_fail_streak_.store(0, std::memory_order_release);
                }
            } else if (auth_fail_is_health_probe &&
                       msg.find("authentication failed") != msg.npos) {
                if (auth_fail_streak_.fetch_add(1, std::memory_order_acq_rel) + 1 >= 2) {
                    pairing_recovery_hint_.store(true, std::memory_order_release);
                    repair_notice_.store(true, std::memory_order_release);
                    auth_fail_streak_.store(0, std::memory_order_release);
                }
            }
        }
      } catch (...) {
          completion->completed = true;
          completion->success = false;
          completion->no_op = tk::CommandNoOp::None;
          completion->callback_fault = true;
          completion->failure = tk::uncertain_command_failure();
          const char* reason = tk::uncertain_command_reason();
          const size_t size = std::min(std::strlen(reason), completion->error.size() - 1);
          std::memcpy(completion->error.data(), reason, size);
          completion->error[size] = '\0';
      }
      if (command_generation_.load() == generation && completion->sem) {
          xSemaphoreGive(completion->sem);
      }
    };
}

// ─── Generic command runners ──────────────────────────────────────────────────

bool VehicleController::send_vcsec_(const std::string& name, Builder builder,
                                     WakePolicy wp, int timeout_ms,
                                     tk::ConnectOrigin origin, bool auth_fail_is_health_probe,
                                     tk::CompletionTimeoutPolicy timeout_policy,
                                     bool completes_on_transmit, tk::CommandEffect effect,
                                     tk::VcsecReplyKind kind) {
    const uint32_t deadline = timeout_ms > 0
        ? deadline_in_(static_cast<uint32_t>(timeout_ms)) : xTaskGetTickCount();
    return send_vcsec_outcome_(name, std::move(builder), wp, deadline, origin,
        auth_fail_is_health_probe, timeout_policy, completes_on_transmit, effect, kind).success;
}

VehicleController::CommandOutcome VehicleController::send_vcsec_outcome_(
        const std::string& name, Builder builder, WakePolicy wp, uint32_t deadline,
        tk::ConnectOrigin origin, bool auth_fail_is_health_probe,
        tk::CompletionTimeoutPolicy timeout_policy, bool completes_on_transmit,
        tk::CommandEffect effect, tk::VcsecReplyKind kind) {
    const bool foreground = origin == tk::ConnectOrigin::Foreground;
    CommandOutcome out;
    if (remaining_ms_(deadline) <= 0) {
        out.error = "command deadline exhausted";
        if (foreground) publish_command_outcome_(out);
        return out;
    }
    tk::SemGuard cmd_guard(command_mutex_, ticks_until_(deadline));
    if (!cmd_guard) {
        out.error = "command deadline exhausted waiting for another request";
        if (foreground) publish_command_outcome_(out);
        return out;
    }
    tk::InFlightGuard inflight(cmd_in_flight_);
    // Real commands open the active window so loop_task resumes polling; the background
    // health poll passes Background (else the window never expires and the
    // car never gets to idle/sleep).
    if (foreground) last_cmd_ticks_.store(xTaskGetTickCount());
    out = send_vcsec_locked_(name, std::move(builder), wp, deadline,
                             origin, auth_fail_is_health_probe, timeout_policy,
                             completes_on_transmit, 3, effect, kind);
    if (foreground) publish_command_outcome_(out);
    return out;
}

VehicleController::CommandOutcome VehicleController::send_vcsec_locked_(
        const std::string& name, Builder builder, WakePolicy wp,
        uint32_t deadline, tk::ConnectOrigin origin, bool auth_fail_is_health_probe,
        tk::CompletionTimeoutPolicy timeout_policy,
        bool completes_on_transmit, uint32_t max_retries,
        tk::CommandEffect effect, tk::VcsecReplyKind kind) {
    CommandOutcome out;
    if (!command_identity_ready_()) {
        out.error = "runtime key is not verified; reboot or regenerate required";
        return out;
    }
    if (remaining_ms_(deadline) <= 0) {
        out.error = "command deadline exhausted";
        return out;
    }
    if (!ensure_connected_until_(capped_deadline_(deadline, 10000), origin)) {
        out.error = "vehicle not reachable";
        return out;
    }
    if (remaining_ms_(deadline) <= 0) {
        out.error = "command deadline exhausted";
        return out;
    }

    uint32_t generation = 0;
    std::shared_ptr<CommandCompletion> completion = begin_completion_(generation);
    if (!completion->sem) {
        out.error = "command completion unavailable";
        return out;
    }

    uint32_t cmd_id = 0;
    try {
        tk::SemGuard g(vehicle_mutex_);
        const uint32_t now_ms = static_cast<uint32_t>(pdTICKS_TO_MS(xTaskGetTickCount()));
        const uint32_t timeout_ms = remaining_ms_(deadline);

        if (timeout_ms == 0) {
            out.error = "command deadline exhausted";
            return out;
        }

        auto cb = make_result_cb_(completion, generation, auth_fail_is_health_probe, !completes_on_transmit);
        auto on_done = std::move(cb);
        cmd_id = command_runner_.enqueue(
            name, tk::BleDomain::VehicleSecurity, wp, timeout_ms, now_ms, {}, std::move(on_done),
            completes_on_transmit, max_retries, kind);
        completion->command_id = cmd_id;
        if (cmd_id == 0) {
            out.error = "command queue full";
            return out;
        }
        command_runner_.set_command_effect(cmd_id, effect);
        command_builders_[cmd_id % tk::CommandRunner::kMaxQueueSize] = std::move(builder);
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "'%s' enqueue threw (%s) — invalidating command FIFO", name.c_str(), e.what());
        // The builder/library may have queued work before throwing. Treat it exactly like a
        // timeout: invalidate first, then synchronously flush, so no partial request survives.
        invalidate_and_flush_(generation);
        out.error = "command enqueue failed";
        return out;
    } catch (...) {
        ESP_LOGE(TAG, "'%s' enqueue threw (unknown) — invalidating command FIFO", name.c_str());
        invalidate_and_flush_(generation);
        out.error = "command enqueue failed";
        return out;
    }
    out = await_completion_(completion, generation, deadline, name.c_str(), timeout_policy);
    {
        tk::SemGuard g(vehicle_mutex_);
        auto* cmd = command_runner_.current_command();
        if (cmd && cmd->id == cmd_id) {
            command_builders_[cmd_id % tk::CommandRunner::kMaxQueueSize] = nullptr;
            command_runner_.pop_current();
        }
    }
    return out;
}

bool VehicleController::send_infotainment_(const std::string& name, Builder builder,
                                            int timeout_ms, WakePolicy wp, tk::CommandOutcomePolicy policy,
                                            tk::CommandNoOp* no_op) {
    if (no_op) *no_op = tk::CommandNoOp::None;
    CommandOutcome out;
    if (timeout_ms <= 0) {
        out.error = "command deadline exhausted";
        publish_command_outcome_(out);
        return false;
    }
    const uint32_t deadline = deadline_in_(static_cast<uint32_t>(timeout_ms));
    tk::SemGuard cmd_guard(command_mutex_, ticks_until_(deadline));
    if (!cmd_guard) {
        out.error = "command deadline exhausted waiting for another request";
        publish_command_outcome_(out);
        return false;
    }
    tk::InFlightGuard inflight(cmd_in_flight_);
    last_cmd_ticks_.store(xTaskGetTickCount());
    out = send_infotainment_locked_(name, std::move(builder), deadline, wp, tk::CommandEffect::Mutating, policy);
    if (no_op && out.success) *no_op = out.no_op;
    publish_command_outcome_(out);
    return out.success;
}

VehicleController::CommandOutcome VehicleController::send_infotainment_locked_(
        const std::string& name, Builder builder, uint32_t deadline,
        WakePolicy wp, tk::CommandEffect effect, tk::CommandOutcomePolicy policy) {
    CommandOutcome out;
    if (!command_identity_ready_()) {
        out.error = "runtime key is not verified; reboot or regenerate required";
        return out;
    }
    if (remaining_ms_(deadline) <= 0) {
        out.error = "command deadline exhausted";
        return out;
    }
    if (!ensure_connected_until_(capped_deadline_(deadline, 10000),
                                 tk::ConnectOrigin::Foreground)) {
        out.error = "vehicle not reachable";
        return out;
    }
    if (remaining_ms_(deadline) <= 0) {
        out.error = "command deadline exhausted";
        return out;
    }

    uint32_t generation = 0;
    std::shared_ptr<CommandCompletion> completion = begin_completion_(generation);
    if (!completion->sem) {
        out.error = "command completion unavailable";
        return out;
    }

    uint32_t cmd_id = 0;
    try {
        tk::SemGuard g(vehicle_mutex_);
        const uint32_t now_ms = static_cast<uint32_t>(pdTICKS_TO_MS(xTaskGetTickCount()));
        const uint32_t timeout_ms = remaining_ms_(deadline);

        if (timeout_ms == 0) {
            out.error = "command deadline exhausted";
            return out;
        }

        auto cb = make_result_cb_(completion, generation);
        auto on_done = std::move(cb);
        cmd_id = command_runner_.enqueue(
            name, tk::BleDomain::Infotainment, wp, timeout_ms, now_ms, {}, std::move(on_done));
        completion->command_id = cmd_id;
        if (cmd_id == 0) {
            out.error = "command queue full";
            return out;
        }
        command_runner_.set_command_effect(cmd_id, effect, policy);
        command_builders_[cmd_id % tk::CommandRunner::kMaxQueueSize] = std::move(builder);
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "'%s' enqueue threw (%s) — invalidating command FIFO", name.c_str(), e.what());
        invalidate_and_flush_(generation);
        out.error = "command enqueue failed";
        return out;
    } catch (...) {
        ESP_LOGE(TAG, "'%s' enqueue threw (unknown) — invalidating command FIFO", name.c_str());
        invalidate_and_flush_(generation);
        out.error = "command enqueue failed";
        return out;
    }
    out = await_completion_(completion, generation, deadline, name.c_str(),
                            tk::CompletionTimeoutPolicy::ForegroundWarn);
    {
        tk::SemGuard g(vehicle_mutex_);
        auto* cmd = command_runner_.current_command();
        if (cmd && cmd->id == cmd_id) {
            command_builders_[cmd_id % tk::CommandRunner::kMaxQueueSize] = nullptr;
            command_runner_.pop_current();
        }
    }
    return out;
}

// ─── Commands ─────────────────────────────────────────────────────────────────

bool VehicleController::wake_up(int timeout_ms) {
    CommandOutcome final_outcome;
    if (timeout_ms <= 0) {
        final_outcome.error = "command deadline exhausted";
        publish_command_outcome_(final_outcome);
        return false;
    }
    const uint32_t deadline = deadline_in_(static_cast<uint32_t>(timeout_ms));
    // "Awake" that matters here is the INFOTAINMENT computer — it serves SOC/charge/climate —
    // NOT the always-on VCSEC body controller. A parked, reachable car answers a VCSEC status
    // poll with sleep_status="AWAKE" even while its infotainment sleeps; that is exactly why
    // link_state()==Awake never trusts the VCSEC AWAKE flag (only the debounced ASLEEP one —
    // see its doc / AGENTS.md) and requires live infotainment telemetry. The previous code
    // used that VCSEC "AWAKE" BOTH to short-circuit ("already awake") AND to confirm the wake,
    // so on a nearby-sleeping car it returned success in ~0.4 s WITHOUT ever sending the wake:
    // the car never woke and the web-UI spinner just timed out. Trust live telemetry instead.
    if (link_state() == LinkState::Awake) {
        final_outcome.completed = true;
        final_outcome.success = true;
        publish_command_outcome_(final_outcome);
        return true;  // fresh infotainment data (<60 s) ⇒ awake
    }

    // Keep the send result owned by this call. A definite pre-transmission failure returns
    // immediately; possible submission still allows telemetry confirmation within the same
    // deadline, without another wake frame. Local TX completion alone does not prove Awake.
    CommandOutcome sent;
    if (remaining_ms_(deadline) > 0) {
        sent = send_vcsec_outcome_("Wake", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
            return c->build_vcsec_action_message(VCSEC_RKEAction_E_RKE_ACTION_WAKE_VEHICLE, b, l);
        }, WakePolicy::NoWakeFail, capped_deadline_(deadline, 9000), tk::ConnectOrigin::Foreground, false,
           tk::CompletionTimeoutPolicy::ForegroundWarn, true /* completes_on_transmit */,
           tk::CommandEffect::Mutating, tk::VcsecReplyKind::Action);
    } else {
        sent.error = "command deadline exhausted";
    }
    if (!tk::wake_confirmation_required(sent.success, sent.failure)) {
        publish_command_outcome_(sent);
        return false;
    }

    // Confirm the infotainment actually woke by waiting for live charge telemetry: loop_task
    // polls the now-open window (NO_WAKE_SKIP) and the first response stamps note_contact_,
    // flipping link_state() to Awake. That — not VCSEC — is the honest signal, and it is the
    // very state the web UI's wake spinner waits on, so the two agree. timeout_ms budgets a
    // cold infotainment boot; even a false "not yet" self-heals (the window stays open, so the
    // browser's /status poll picks up Awake moments later).
    while (ticks_until_(deadline) > 0) {
        TickType_t left = ticks_until_(deadline);
        TickType_t step = pdMS_TO_TICKS(500);
        vTaskDelay(left < step ? left : step);
        if (link_state() == LinkState::Awake) {
            final_outcome.completed = true;
            final_outcome.success = true;
            publish_command_outcome_(final_outcome);
            return true;
        }
    }
    if (!sent.success) {
        // Preserve the call's original uncertain failure; another request may have changed
        // the shared public error while this caller waited for telemetry.
        final_outcome = std::move(sent);
    } else {
        final_outcome.failure = tk::uncertain_command_failure();
        final_outcome.error = "wake confirmation timed out";
    }
    publish_command_outcome_(final_outcome);
    return false;
}

bool VehicleController::charge_start(int timeout_ms, tk::CommandNoOp* no_op) {
    return send_infotainment_("Start Charging", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        bool enable = true;
        return c->build_car_server_vehicle_action_message(
            b, l, CarServer_VehicleAction_chargingStartStopAction_tag, &enable);
    }, timeout_ms, WakePolicy::WakeIfNeeded, tk::CommandOutcomePolicy::ChargeStart, no_op);
}

bool VehicleController::charge_stop(int timeout_ms, tk::CommandNoOp* no_op) {
    return send_infotainment_("Stop Charging", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        bool enable = false;
        return c->build_car_server_vehicle_action_message(
            b, l, CarServer_VehicleAction_chargingStartStopAction_tag, &enable);
    }, timeout_ms, WakePolicy::WakeIfNeeded, tk::CommandOutcomePolicy::ChargeStop, no_op);
}

bool VehicleController::set_charging_amps(int amps, int timeout_ms) {
    CommandOutcome outcome;
    if (timeout_ms <= 0) {
        outcome.error = "command deadline exhausted";
        publish_command_outcome_(outcome);
        return false;
    }
    if (amps < 0 || amps > 48) {
        ESP_LOGE(TAG, "Set Charging Amps rejected: %d is outside 0-48", amps);
        outcome.error = "charging amps out of range (0-48)";
        publish_command_outcome_(outcome);
        return false;
    }
    // One deadline covers waiting for command_mutex_, connecting, the action ACK, both
    // readbacks and the retry gap. No sub-step receives a fresh timeout budget.
    const uint32_t deadline = deadline_in_(static_cast<uint32_t>(timeout_ms));
    const int32_t amps32 = static_cast<int32_t>(amps);
    ESP_LOGI(TAG, "set charging amps requested: %d A", amps);

    // Keep the action ACK and the independent ChargeState readback in one serialized
    // transaction. cmd_in_flight_ prevents the background task from adding a telemetry
    // poll to the native command FIFO while we verify the safety-critical current limit.
    tk::SemGuard cmd_guard(command_mutex_, ticks_until_(deadline));
    if (!cmd_guard) {
        outcome.error = "command deadline exhausted waiting for another request";
        publish_command_outcome_(outcome);
        return false;
    }
    tk::InFlightGuard inflight(cmd_in_flight_);
    last_cmd_ticks_.store(xTaskGetTickCount());

    outcome = send_infotainment_locked_(
            "Set Charging Amps",
            [amps32](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
                return c->build_car_server_vehicle_action_message(
                    b, l, CarServer_VehicleAction_setChargingAmpsAction_tag, &amps32);
            },
            deadline, WakePolicy::WakeIfNeeded);
    if (!outcome.success) {
        publish_command_outcome_(outcome);
        return false;
    }

    tk::ChargingAmpsVerificationState verification{};
    CommandOutcome poll_outcome;
    for (int attempt = 1; attempt <= 2; ++attempt) {
        int left_ms = remaining_ms_(deadline);
        if (left_ms <= 0) break;

        const ChargingAmpsFeedback feedback_before = charging_amps_feedback_snapshot_();
        poll_outcome = send_infotainment_locked_(
            "Verify Charging Amps",
            +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
                return c->build_car_server_get_vehicle_data_message(
                    b, l, CarServer_GetVehicleData_getChargeState_tag);
            },
            deadline, WakePolicy::WakeIfNeeded, tk::CommandEffect::ReadOnly);
        bool poll_ok = poll_outcome.success;

        const ChargingAmpsFeedback feedback_after = charging_amps_feedback_snapshot_();
        if (poll_ok && feedback_after.generation != feedback_before.generation) {
            const tk::ChargingAmpsReadback readback = tk::verify_charging_amps(
                amps, true, feedback_after.has_charging_amps, feedback_after.charging_amps);
            tk::note_charging_amps_readback(verification, readback, feedback_after.charging_amps);
            if (readback == tk::ChargingAmpsReadback::Verified) {
                ESP_LOGI(TAG,
                         "set charging amps verified: requested=%d A applied=%d A request=%d A actual=%d A",
                         amps, feedback_after.charging_amps,
                         feedback_after.has_current_request ? feedback_after.current_request : -1,
                         feedback_after.has_actual_current ? feedback_after.actual_current : -1);
                CommandOutcome verified;
                verified.completed = true;
                verified.success = true;
                publish_command_outcome_(verified);
                return true;
            }
            if (readback == tk::ChargingAmpsReadback::Mismatch) {
                ESP_LOGW(TAG,
                         "set charging amps readback mismatch (attempt %d/2): "
                         "requested=%d A applied=%d A request=%d A actual=%d A",
                         attempt, amps, feedback_after.charging_amps,
                         feedback_after.has_current_request ? feedback_after.current_request : -1,
                         feedback_after.has_actual_current ? feedback_after.actual_current : -1);
            } else {
                ESP_LOGW(TAG,
                         "set charging amps readback missing charging_amps (attempt %d/2)",
                         attempt);
            }
        } else if (poll_ok) {
            ESP_LOGW(TAG, "set charging amps verification returned no fresh ChargeState (attempt %d/2)",
                     attempt);
        }

        if (attempt < 2 && remaining_ms_(deadline) > 250) vTaskDelay(pdMS_TO_TICKS(250));
    }

    char reason[112];
    if (verification.saw_mismatch) {
        snprintf(reason, sizeof(reason),
                 "charging amps not applied: requested %d A, vehicle reports %d A",
                 amps, verification.mismatch_amps);
        outcome.completed = true;
        outcome.failure = {tk::CommandError::Severity::Temporary,
                           tk::CommandError::Outcome::DefinitelyFailed};
    } else {
        if (poll_outcome.error.empty()) {
            snprintf(reason, sizeof(reason),
                     "charging amps not verified: no fresh vehicle readback for %d A", amps);
        } else {
            snprintf(reason, sizeof(reason),
                     "charging amps not verified: %s", poll_outcome.error.c_str());
        }
        outcome.completed = poll_outcome.completed;
        outcome.failure = tk::uncertain_command_failure();
    }
    outcome.success = false;
    outcome.error = reason;
    publish_command_outcome_(outcome);
    ESP_LOGE(TAG, "%s", reason);
    return false;
}

bool VehicleController::set_charge_limit(int percent, int timeout_ms) {
    // Never silently execute a different limit than the caller requested. Public command parsers
    // already validate this range; keep the controller boundary strict as defense in depth.
    if (percent < 50 || percent > 100) {
        ESP_LOGE(TAG, "Set Charge Limit rejected: %d is outside 50-100", percent);
        CommandOutcome out;
        out.error = "charge limit out of range (50-100)";
        publish_command_outcome_(out);
        return false;
    }
    int32_t pct32 = (int32_t)percent;
    return send_infotainment_("Set Charge Limit", [pct32](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        return c->build_car_server_vehicle_action_message(
            b, l, CarServer_VehicleAction_chargingSetLimitAction_tag, &pct32);
    }, timeout_ms);
}

bool VehicleController::charge_port_open(int timeout_ms) {
    return send_vcsec_("Open Charge Port", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        VCSEC_ClosureMoveRequest req = VCSEC_ClosureMoveRequest_init_zero;
        req.chargePort = VCSEC_ClosureMoveType_E_CLOSURE_MOVE_TYPE_OPEN;
        return c->build_vcsec_closure_message(&req, b, l);
    }, WakePolicy::WakeIfNeeded, timeout_ms);
}

bool VehicleController::charge_port_close(int timeout_ms) {
    return send_vcsec_("Close Charge Port", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        VCSEC_ClosureMoveRequest req = VCSEC_ClosureMoveRequest_init_zero;
        req.chargePort = VCSEC_ClosureMoveType_E_CLOSURE_MOVE_TYPE_CLOSE;
        return c->build_vcsec_closure_message(&req, b, l);
    }, WakePolicy::WakeIfNeeded, timeout_ms);
}

bool VehicleController::door_lock(int timeout_ms) {
    return send_vcsec_("Lock", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        return c->build_vcsec_action_message(VCSEC_RKEAction_E_RKE_ACTION_LOCK, b, l);
    }, WakePolicy::WakeIfNeeded, timeout_ms);
}

bool VehicleController::door_unlock(int timeout_ms) {
    return send_vcsec_("Unlock", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        return c->build_vcsec_action_message(VCSEC_RKEAction_E_RKE_ACTION_UNLOCK, b, l);
    }, WakePolicy::WakeIfNeeded, timeout_ms);
}

bool VehicleController::flash_lights(int timeout_ms) {
    return send_infotainment_("Flash Lights", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        return c->build_car_server_vehicle_action_message(
            b, l, CarServer_VehicleAction_vehicleControlFlashLightsAction_tag, nullptr);
    }, timeout_ms);
}

bool VehicleController::honk_horn(int timeout_ms) {
    return send_infotainment_("Honk Horn", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        return c->build_car_server_vehicle_action_message(
            b, l, CarServer_VehicleAction_vehicleControlHonkHornAction_tag, nullptr);
    }, timeout_ms);
}

bool VehicleController::set_sentry_mode(bool enable, int timeout_ms) {
    return send_infotainment_(enable ? "Sentry On" : "Sentry Off",
        [enable](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
            return c->build_car_server_vehicle_action_message(
                b, l, CarServer_VehicleAction_vehicleControlSetSentryModeAction_tag, &enable);
        }, timeout_ms);
}

bool VehicleController::climate_start(int timeout_ms) {
    return send_infotainment_("Climate On", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        bool enable = true;
        return c->build_car_server_vehicle_action_message(
            b, l, CarServer_VehicleAction_hvacAutoAction_tag, &enable);
    }, timeout_ms);
}

bool VehicleController::climate_stop(int timeout_ms) {
    return send_infotainment_("Climate Off", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        bool enable = false;
        return c->build_car_server_vehicle_action_message(
            b, l, CarServer_VehicleAction_hvacAutoAction_tag, &enable);
    }, timeout_ms);
}

bool VehicleController::set_scheduled_charging(bool enable, int start_minutes, int timeout_ms) {
    if (start_minutes < 0 || start_minutes > 1439) {
        ESP_LOGE(TAG, "Scheduled Charging rejected: %d is outside 0-1439", start_minutes);
        CommandOutcome out;
        out.error = "scheduled charging start_minutes out of range (0-1439)";
        publish_command_outcome_(out);
        return false;
    }
    return send_infotainment_(enable ? "Scheduled Charging On" : "Scheduled Charging Off",
        [enable, start_minutes](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
            CarServer_ScheduledChargingAction act = CarServer_ScheduledChargingAction_init_zero;
            act.enabled       = enable;
            act.charging_time = start_minutes;  // minutes after local midnight
            return c->build_car_server_vehicle_action_message(
                b, l, CarServer_VehicleAction_scheduledChargingAction_tag, &act);
        }, timeout_ms);
}
