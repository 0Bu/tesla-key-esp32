#pragma once

#include "vcsec_response.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

#include "ble_dispatcher.hpp"
#include "command_result.hpp"
#include "command_fault.hpp"
#include "rx_framing.hpp"
#include "session_state.hpp"

// Pure, hardware-free Command FIFO & Request Runner shared by firmware and the host mock build.
// Single source of truth for BLE request orchestration according to normative reference:
// - teslamotors/vehicle-command internal/dispatcher/dispatcher.go
// - teslamotors/vehicle-command internal/authentication/signer.go
// - docs/adr/0005-tesla-ble-seam.md
//
// Key Characteristics:
// - Integrates RxFramer, BleDispatcher, and SessionTracker into a deterministic command FIFO.
// - Strict FreeRTOS/heap friendliness: bounded static queue capacity (kMaxQueueSize = 8), zero unbounded allocations.
// - Multi-phase prerequisite coordination:
//     VCSEC Auth -> SleepProbe (if Unknown / wake retry) -> Wake (if asleep or Infotainment unwoken fallback) -> Infotainment Auth -> Command Transmission.
// - Wake-up policy enforcement:
//     NoWakeSkip: Skips if vehicle is asleep without sending wake or command.
//     NoWakeFail: Fails if vehicle is asleep without sending wake or command.
//     WakeIfNeeded: Automatically coordinates wake-up sequence before infotainment commands.
// - Outcome classification:
//     Preserves exact already_set compatibility and applies explicit request-context charging no-ops.
// - Retry and timeout arbitration:
//     Tracks per-command deadline, phase duration, and response timeout with bounded exponential backoff.
namespace tk {

enum class WakePolicy : uint8_t {
    NoWakeSkip = 0,
    NoWakeFail = 1,
    WakeIfNeeded = 2,
};

enum class SleepState : uint8_t {
    Unknown = 0,
    Asleep = 1,
    Awake = 2,
};

// VCSEC VehicleSleepStatus_E is three-valued: UNKNOWN(0), AWAKE(1), ASLEEP(2). A frame reporting
// UNKNOWN proves neither state, so it must not be folded into Awake (upstream tesla-ble v5.2.0
// treats every value except ASLEEP as awake; ADR-0005 R1 requires an explicit AWAKE).
inline constexpr SleepState sleep_state_from_vcsec(bool reported_awake,
                                                   bool reported_asleep) noexcept {
    return reported_asleep ? SleepState::Asleep
                           : (reported_awake ? SleepState::Awake : SleepState::Unknown);
}

// Does a VCSEC VehicleStatus confirm the wake a queued command is waiting for? Only an explicit
// AWAKE, or a status carrying closureStatuses (upstream's wake-progress signal), does. An UNKNOWN
// frame must not release the wait early.
inline constexpr bool vcsec_status_confirms_wake(SleepState reported,
                                                 bool has_closure_statuses) noexcept {
    return reported == SleepState::Awake || has_closure_statuses;
}

// ASLEEP debounce clock. `since` is the tick at which the CURRENT uninterrupted run of explicit
// ASLEEP reports began (0 = no run). Only an explicit ASLEEP starts or continues a run (keeping its
// original start tick); AWAKE and UNKNOWN both end it, because an unknown interval is not evidence
// that the car stayed asleep through it. The clock is fed the reported SleepState itself, never a
// pre-reduced bool, so a call site has no way to skip UNKNOWN and let a run silently span a gap.
inline constexpr uint32_t next_asleep_since(uint32_t since, SleepState reported,
                                            uint32_t now) noexcept {
    if (reported != SleepState::Asleep) return 0;
    const uint32_t tick = now != 0 ? now : 1u;
    return since != 0 ? since : tick;
}

// Is sleep PROVEN? Both halves are required: the car's CURRENT raw report must still be ASLEEP
// (a run left over from before an UNKNOWN/AWAKE flip is not proof) and that run must have held for
// `debounce_s`. `now - since` is unsigned, so a tick-counter wrap between the two stays correct.
inline constexpr bool vcsec_asleep_proven(SleepState current, uint32_t since, uint32_t now,
                                          uint32_t tick_hz, uint32_t debounce_s) noexcept {
    if (current != SleepState::Asleep || since == 0 || tick_hz == 0) return false;
    return (now - since) / tick_hz >= debounce_s;
}

enum class CommandState : uint8_t {
    Idle = 0,
    EnsuringVcsec,
    WaitingVcsecAuth,
    CheckingSleep,
    EnsuringAwake,
    WaitingWake,
    EnsuringInfotainment,
    WaitingInfoAuth,
    Ready,
    AwaitingResponse,
    Completed,
    Failed,
    Skipped,
};

enum class CommandPhase : uint8_t {
    Queued = 0,
    EnsuringVcsecSession,
    CheckingSleep,
    EnsuringAwake,
    EnsuringInfotainmentSession,
    SendingRequest,
    AwaitingResponse,
    Terminal,
};

enum class TerminalReason : uint8_t {
    None = 0,
    Success,
    AlreadySet,
    VehicleAsleep,
    ResponseTimeout,
    StepTimeout,
    DeadlineExceeded,
    MaxRetriesExceeded,
    AuthenticationFailed,
    BleDisconnected,
    ReplayDetected,
    Cancelled,
};

enum class TxAction : uint8_t {
    None = 0,
    SendVcsecSessionInfoRequest,
    SendVcsecStatusRequest,
    SendWake,
    SendInfoSessionInfoRequest,
    SendCommandPayload,
};

// Pure decision helpers for incoming telemetry and frame filtering

// Evaluates whether an incoming SessionInfo response UUID matches the outstanding request UUID.
// An empty/omitted response UUID (0 bytes) is valid and matches. A non-empty UUID must match
// the expected request UUID exactly in length and byte content.
inline bool is_session_info_uuid_matching(const uint8_t* msg_uuid, size_t msg_uuid_len,
                                          const uint8_t* expected_uuid, size_t expected_uuid_len) noexcept {
    if (msg_uuid_len == 0) return true;
    if (msg_uuid_len != expected_uuid_len) return false;
    if (msg_uuid == nullptr || expected_uuid == nullptr) return false;
    return std::memcmp(msg_uuid, expected_uuid, msg_uuid_len) == 0;
}

// Evaluates whether an active command is currently awaiting authentication for the given domain.
// Used to prevent unauthenticated/mismatched SessionInfo failure frames from failing commands
// that are not in the waiting-auth phase for that domain.
inline bool is_command_awaiting_session_auth(bool has_active_command, bool is_completed,
                                             CommandState cmd_state, BleDomain session_domain) noexcept {
    if (!has_active_command || is_completed) return false;
    if (session_domain == BleDomain::VehicleSecurity) {
        return cmd_state == CommandState::WaitingVcsecAuth;
    }
    if (session_domain == BleDomain::Infotainment) {
        return cmd_state == CommandState::WaitingInfoAuth;
    }
    return false;
}

// Evaluates whether a signed message fault domain matches an in-flight command.
// Signed message faults do not carry request UUIDs and are filtered by domain.
// Broadcast faults match any command; VehicleSecurity faults match VCSEC commands
// or commands awaiting VCSEC auth; Infotainment faults match Infotainment commands
// in their Infotainment execution phases (WaitingInfoAuth, Ready, AwaitingResponse)
// and must NOT match during prerequisite VCSEC auth or Wake phases.
inline bool is_fault_domain_matching(BleDomain fault_domain, BleDomain cmd_domain, CommandState cmd_state) noexcept {
    if (fault_domain == BleDomain::Broadcast) {
        return true;
    }
    if (fault_domain == BleDomain::VehicleSecurity) {
        return (cmd_domain == BleDomain::VehicleSecurity) ||
               (cmd_state == CommandState::WaitingVcsecAuth);
    }
    if (fault_domain == BleDomain::Infotainment) {
        return (cmd_domain == BleDomain::Infotainment) &&
               (cmd_state == CommandState::WaitingInfoAuth ||
                cmd_state == CommandState::Ready ||
                cmd_state == CommandState::AwaitingResponse);
    }
    return false;
}

enum class VcsecOpStatusAction : uint8_t {
    Wait,
    CompleteOk,
    Error,
};

struct VcsecOpStatusDecision {
    VcsecOpStatusAction action{VcsecOpStatusAction::Error};
    bool is_ok{false};
    const char* error_message{""};
};

// Maps VCSEC command status operationStatus (OK=0, WAIT=1, ERROR=2) to action and error text.
inline VcsecOpStatusDecision evaluate_vcsec_operation_status(int op_status_val) noexcept {
    if (op_status_val == 1) { // VCSEC_OperationStatus_E_OPERATIONSTATUS_WAIT
        return {VcsecOpStatusAction::Wait, false, ""};
    }
    if (op_status_val == 0) { // VCSEC_OperationStatus_E_OPERATIONSTATUS_OK
        return {VcsecOpStatusAction::CompleteOk, true, ""};
    }
    return {VcsecOpStatusAction::Error, false, "VCSEC command failed with error status"};
}


// Represents an outstanding command in the FIFO
struct CommandRequest {
    uint32_t id{0};
    std::string name{};
    BleDomain domain{BleDomain::VehicleSecurity};
    WakePolicy wake_policy{WakePolicy::WakeIfNeeded};
    VcsecReplyKind vcsec_reply_kind{VcsecReplyKind::Action};
    CommandOutcomePolicy outcome_policy{CommandOutcomePolicy::AlreadySetOnly};
    BleUuid uuid{};
    uint32_t dispatcher_request_id{0};

    CommandState state{CommandState::Idle};
    CommandPhase phase{CommandPhase::Queued};
    CommandFailureInfo failure{};

    uint32_t enqueued_at_ms{0};
    uint32_t phase_started_at_ms{0};
    uint32_t last_tx_ms{0};
    uint32_t timeout_ms{20000};

    uint32_t retry_count{0};
    uint32_t max_retries{3};
    uint32_t next_retry_delay_ms{0};

    std::string error_message{};
    TerminalReason terminal_reason{TerminalReason::None};
    CommandEffect effect{CommandEffect::Mutating};

    bool is_completed : 1;
    bool is_success : 1;
    bool is_already_set : 1;
    // Set once this command's wake was confirmed while actively waiting for a wake (VCSEC reported awake,
    // or a VehicleStatus with closureStatuses answered). Cleared on retry if the vehicle is asleep,
    // so an asleep vehicle is re-evaluated and properly woken with SendWake.
    bool wake_confirmed : 1;
    bool sleep_status_probed : 1;
    bool probe_sleep_on_retry : 1;
    bool wake_sent : 1;
    bool force_wake_on_retry : 1;
    bool wake_sent_while_vcsec_awake : 1;
    // True for commands whose transmission over BLE constitutes completion (e.g. Wake).
    // Prerequisite transmissions (like SessionInfoRequest) do NOT complete the command.
    bool completes_on_transmit : 1;
    bool payload_maybe_sent : 1;

    // User completion callback
    std::function<void(bool success, const std::string& err, CommandFailureInfo)> on_complete{nullptr};

    CommandRequest() noexcept
        : is_completed(false),
          is_success(false),
          is_already_set(false),
          wake_confirmed(false),
          sleep_status_probed(false),
          probe_sleep_on_retry(false),
          wake_sent(false),
          force_wake_on_retry(false),
          wake_sent_while_vcsec_awake(false),
          completes_on_transmit(false),
          payload_maybe_sent(false) {}
};

class CommandRunner {
public:
    static constexpr size_t kMaxQueueSize = 8;
    static constexpr uint32_t kDefaultStepTimeoutMs = 5000;
    static constexpr uint32_t kDefaultResponseTimeoutMs = 7000;
    static constexpr uint32_t kDefaultCommandTimeoutMs = 20000;
    static constexpr uint32_t kInitialRetryDelayMs = 1000;
    static constexpr uint32_t kMaxRetryDelayMs = 5000;
    static constexpr uint32_t kDefaultRxInterChunkTimeoutMs = 3000;

    // VehicleController indexes its builder array by command ID modulo the FIFO capacity.
    // Preserve the next slot across rollover while keeping zero reserved for rejection.
    static constexpr uint32_t next_command_id(uint32_t id) noexcept {
        return id == UINT32_MAX ? (UINT32_MAX % kMaxQueueSize) + 1u : id + 1u;
    }

    CommandRunner() noexcept = default;

    // Reset all internal state, dispatcher, sessions, and active commands.
    // framer is optionally reset (defaults to true for standalone use/tests; pass false when
    // reset from non-loop tasks so RxFramer remains strictly single-owner on vehicle_loop).
    void reset(bool reset_framer = true) {
        if (reset_framer) {
            rx_framer_.reset();
        }
        dispatcher_.reset();
        vcsec_session_.reset();
        info_session_.reset();
        clear();
    }

    // Queue management
    [[nodiscard]] size_t queue_size() const noexcept { return queue_count_; }
    [[nodiscard]] bool is_queue_full() const noexcept { return queue_count_ >= kMaxQueueSize; }
    [[nodiscard]] bool has_active_command() const noexcept { return queue_count_ > 0; }

    CommandRequest* current_command() noexcept {
        if (queue_count_ == 0) return nullptr;
        return &queue_[queue_head_];
    }

    const CommandRequest* current_command() const noexcept {
        if (queue_count_ == 0) return nullptr;
        return &queue_[queue_head_];
    }

    // Enqueue a new command. Returns command ID > 0 on success, or 0 if queue is full.
    uint32_t enqueue(std::string_view name, BleDomain domain, WakePolicy wake_policy,
                     uint32_t timeout_ms = kDefaultCommandTimeoutMs, uint32_t now_ms = 0,
                     const BleUuid& uuid = {},
                     std::function<void(bool, const std::string&, CommandFailureInfo)> on_complete = nullptr,
                     bool completes_on_transmit = false, uint32_t max_retries = 3,
                     VcsecReplyKind vcsec_reply_kind = VcsecReplyKind::Action) {
        if (queue_count_ >= kMaxQueueSize) {
            return 0; // Queue full
        }

        const size_t tail = (queue_head_ + queue_count_) % kMaxQueueSize;
        CommandRequest& cmd = queue_[tail];
        cmd = CommandRequest{};
        cmd.name = std::string(name);
        cmd.domain = domain;
        cmd.wake_policy = wake_policy;
        cmd.uuid = uuid;
        cmd.enqueued_at_ms = now_ms;
        cmd.phase_started_at_ms = now_ms;
        cmd.timeout_ms = timeout_ms;
        cmd.on_complete = std::move(on_complete);
        cmd.state = CommandState::Idle;
        cmd.phase = CommandPhase::Queued;
        cmd.completes_on_transmit = completes_on_transmit;
        cmd.max_retries = max_retries;
        cmd.vcsec_reply_kind = vcsec_reply_kind;

        // Commit the ID and FIFO slot together after all fallible work, including the name copy.
        cmd.id = next_cmd_id_;
        next_cmd_id_ = next_command_id(cmd.id);
        queue_count_++;
        return cmd.id;
    }

    // Configure effect and local outcome policy before dispatch, under the owner lock.
    bool set_command_effect(uint32_t id, CommandEffect effect,
                            CommandOutcomePolicy outcome_policy = CommandOutcomePolicy::AlreadySetOnly) noexcept {
        for (size_t i = 0; i < queue_count_; ++i) {
            auto& cmd = queue_[(queue_head_ + i) % kMaxQueueSize];
            if (cmd.id == id && cmd.state == CommandState::Idle && !cmd.payload_maybe_sent) {
                cmd.effect = effect;
                cmd.outcome_policy = outcome_policy;
                return true;
            }
        }
        return false;
    }
    bool contains_command(uint32_t id) const noexcept {
        for (size_t i = 0; i < queue_count_; ++i) {
            if (queue_[(queue_head_ + i) % kMaxQueueSize].id == id) return true;
        }
        return false;
    }

    // Retire one obsolete scheduler-owned read without disturbing the current head or
    // shifting FIFO/builders. Normal draining will pop the terminal entry when it reaches head.
    void cancel_queued_background_read(uint32_t id) {
        for (size_t i = 0; i < queue_count_; ++i) {
            auto& cmd = queue_[(queue_head_ + i) % kMaxQueueSize];
            if (cmd.id != id) continue;
            if (cmd.effect == CommandEffect::ReadOnly && cmd.wake_policy == WakePolicy::NoWakeSkip &&
                !cmd.on_complete && cmd.state != CommandState::AwaitingResponse)
                finish_command_(&cmd, false, nullptr, TerminalReason::Cancelled);
            return;
        }
    }

    CommandFailureInfo failure_info(uint32_t id) const noexcept {
        for (size_t i = 0; i < queue_count_; ++i) {
            const auto& cmd = queue_[(queue_head_ + i) % kMaxQueueSize];
            if (cmd.id == id) return cmd.failure;
        }
        return uncertain_command_failure();
    }
    CommandFailureInfo pending_failure_info(uint32_t id) const noexcept {
        for (size_t i = 0; i < queue_count_; ++i) {
            const auto& cmd = queue_[(queue_head_ + i) % kMaxQueueSize];
            if (cmd.id == id) return cmd.is_completed ? (cmd.is_success ? uncertain_command_failure() : cmd.failure)
                : cmd.payload_maybe_sent ? uncertain_command_failure()
                : CommandFailureInfo{CommandError::Severity::Temporary, CommandError::Outcome::DefinitelyFailed};
        }
        return uncertain_command_failure();
    }

    // Pop the front command from the FIFO
    void pop_current() noexcept {
        if (queue_count_ == 0) return;
        CommandRequest& cmd = queue_[queue_head_];
        if (cmd.dispatcher_request_id != 0) {
            dispatcher_.unregister_request(cmd.dispatcher_request_id);
            cmd.dispatcher_request_id = 0;
        }
        cmd = CommandRequest{};
        queue_head_ = (queue_head_ + 1) % kMaxQueueSize;
        queue_count_--;
    }

    // Cancel all commands in the queue
    void clear() {
        while (queue_count_ > 0) {
            cancel_current(TerminalReason::Cancelled);
            pop_current();
        }
        queue_head_ = 0;
        queue_count_ = 0;
    }

    // Cancel currently active command
    void cancel_current(TerminalReason reason = TerminalReason::Cancelled) {
        CommandRequest* cmd = current_command();
        if (!cmd) return;
        finish_command_(cmd, false, "command cancelled", reason);
    }

    // Complete currently active command with outcome
    void complete_current_command(bool success, const std::string& err = "", bool already_set = false) {
        CommandRequest* cmd = current_command();
        if (!cmd) return;
        if (already_set || is_nominal_already_set(err)) {
            cmd->is_already_set = true;
            finish_command_(cmd, true, "command executed successfully", TerminalReason::AlreadySet,
                            {CommandError::Severity::Temporary, CommandError::Outcome::DefinitelyFailed,
                             CommandNoOp::AlreadySet});
        } else if (success) {
            finish_command_(cmd, true, "", TerminalReason::Success);
        } else {
            finish_command_(cmd, false, err.empty() ? "command rejected by vehicle" : err.c_str(),
                            TerminalReason::AuthenticationFailed);
        }
    }

    // Subcomponent accessors
    RxFramer& rx_framer() noexcept { return rx_framer_; }
    const RxFramer& rx_framer() const noexcept { return rx_framer_; }

    BleDispatcher& dispatcher() noexcept { return dispatcher_; }
    const BleDispatcher& dispatcher() const noexcept { return dispatcher_; }

    SessionTracker& vcsec_session() noexcept { return vcsec_session_; }
    const SessionTracker& vcsec_session() const noexcept { return vcsec_session_; }

    SessionTracker& info_session() noexcept { return info_session_; }
    const SessionTracker& info_session() const noexcept { return info_session_; }

    // Authentication and fault routing queries
    [[nodiscard]] bool is_awaiting_session_auth(BleDomain session_domain) const noexcept {
        const CommandRequest* cmd = current_command();
        return cmd && is_command_awaiting_session_auth(true, cmd->is_completed, cmd->state, session_domain);
    }

    [[nodiscard]] bool should_notify_signed_message_fault(BleDomain fault_domain) const noexcept {
        const CommandRequest* cmd = current_command();
        return cmd && !cmd->is_completed && is_fault_domain_matching(fault_domain, cmd->domain, cmd->state);
    }

    // Standalone tick: evaluates timeouts, retries, prerequisite progression, and next TX action.
    // sleep status model: is_awake indicates confirmed awake; is_asleep indicates confirmed asleep.
    // If both are false, the vehicle sleep state is Unknown (e.g. at boot/reconnect).
    TxAction tick(uint32_t now_ms, bool is_connected, bool is_awake, bool is_asleep = false) {
        CommandRequest* cmd = current_command();
        if (!cmd) return TxAction::None;

        // If completed/failed/skipped, awaiting caller to pop or read outcome
        if (cmd->is_completed) {
            return TxAction::None;
        }

        // 1. Overall deadline check
        if (cmd->timeout_ms > 0 && (now_ms - cmd->enqueued_at_ms) >= cmd->timeout_ms) {
            finish_command_(cmd, false,
                            !is_connected ? "connection lost; command deadline exhausted"
                                          : "command deadline exhausted",
                            TerminalReason::DeadlineExceeded);
            return TxAction::None;
        }

        // 2. Connection check
        if (!is_connected) {
            return TxAction::None;
        }

        // All retry paths share a real, wrap-safe delay before prerequisites or a new build.
        if (cmd->next_retry_delay_ms && cmd->state != CommandState::AwaitingResponse) {
            if (now_ms - cmd->phase_started_at_ms < cmd->next_retry_delay_ms) return TxAction::None;
            cmd->next_retry_delay_ms = 0;
        }

        // 3. Response timeout and retry handling for AwaitingResponse
        if (cmd->state == CommandState::AwaitingResponse) {
            const uint32_t elapsed = now_ms - cmd->last_tx_ms;
            if (elapsed >= kDefaultResponseTimeoutMs) {
                if (cmd->effect == CommandEffect::Mutating && cmd->payload_maybe_sent) {
                    finish_command_(cmd, false, uncertain_command_reason(), TerminalReason::ResponseTimeout);
                    return TxAction::None;
                }
                if (cmd->retry_count < cmd->max_retries) {
                    cmd->retry_count++;
                    const uint32_t shift = std::min<uint32_t>(cmd->retry_count - 1, 10);
                    cmd->next_retry_delay_ms = std::min(kMaxRetryDelayMs,
                        kInitialRetryDelayMs * (1U << shift));
                    cmd->state = CommandState::Ready;
                    cmd->phase = CommandPhase::SendingRequest;
                    cmd->phase_started_at_ms = now_ms;
                    if (cmd->dispatcher_request_id != 0) {
                        dispatcher_.unregister_request(cmd->dispatcher_request_id);
                        cmd->dispatcher_request_id = 0;
                    }
                    return TxAction::None;
                } else {
                    finish_command_(cmd, false, "command response timeout; max retries exceeded",
                                    TerminalReason::MaxRetriesExceeded);
                    return TxAction::None;
                }
            }
            return TxAction::None; // Still waiting for response
        }

        // 4. If currently waiting for wake and the vehicle is confirmed awake, advance immediately
        // (unless a fallback wake while VCSEC already reported AWAKE is holding its brief settle window)
        if (is_awake) {
            if (cmd->state == CommandState::CheckingSleep) {
                cmd->state = CommandState::Idle;
                cmd->phase_started_at_ms = now_ms;
            } else if (cmd->state == CommandState::WaitingWake || cmd->phase == CommandPhase::EnsuringAwake) {
                if (!cmd->wake_sent_while_vcsec_awake ||
                    (now_ms - cmd->phase_started_at_ms) >= kInitialRetryDelayMs) {
                    cmd->wake_sent_while_vcsec_awake = false;
                    cmd->wake_confirmed = true;
                    cmd->state = CommandState::Idle;
                    cmd->phase_started_at_ms = now_ms;
                }
            }
        }

        // 5. Step timeouts for authentication / sleep probe / wake phases
        if (cmd->state == CommandState::WaitingVcsecAuth ||
            cmd->state == CommandState::CheckingSleep ||
            cmd->state == CommandState::WaitingWake ||
            cmd->state == CommandState::WaitingInfoAuth) {
            const uint32_t elapsed = now_ms - cmd->phase_started_at_ms;
            if (elapsed >= kDefaultStepTimeoutMs) {
                if (cmd->effect == CommandEffect::Mutating && cmd->payload_maybe_sent) {
                    finish_command_(cmd, false, uncertain_command_reason(), TerminalReason::StepTimeout);
                    return TxAction::None;
                }
                if (cmd->retry_count < cmd->max_retries) {
                    const bool timed_out_wake = (cmd->state == CommandState::WaitingWake);
                    const bool timed_out_info_auth_unwoken =
                        (cmd->state == CommandState::WaitingInfoAuth &&
                         cmd->wake_policy == WakePolicy::WakeIfNeeded && !cmd->wake_sent);
                    cmd->retry_count++;
                    cmd->next_retry_delay_ms = kInitialRetryDelayMs;
                    cmd->wake_confirmed = false;
                    cmd->probe_sleep_on_retry = timed_out_wake;
                    cmd->force_wake_on_retry = timed_out_info_auth_unwoken;
                    cmd->wake_sent_while_vcsec_awake = false;
                    cmd->state = CommandState::Idle; // Reset to idle to retry prerequisites
                    cmd->phase = CommandPhase::Queued;
                    cmd->phase_started_at_ms = now_ms;
                    return TxAction::None;
                } else {
                    finish_command_(cmd, false, "authentication / wake timeout; max retries exceeded",
                                    TerminalReason::StepTimeout);
                    return TxAction::None;
                }
            } else {
                return TxAction::None; // Still waiting for step
            }
        }

        auto emit_payload = [&](CommandRequest* req) -> TxAction {
            if (req->next_retry_delay_ms > 0) {
                if (now_ms - req->phase_started_at_ms < req->next_retry_delay_ms) {
                    return TxAction::None;
                }
                req->next_retry_delay_ms = 0;
            }
            req->state = CommandState::Ready;
            req->phase = CommandPhase::SendingRequest;
            req->phase_started_at_ms = now_ms;
            return TxAction::SendCommandPayload;
        };

        // 6. Prerequisite Progression & Wake-up Policy Coordination
        if (cmd->domain == BleDomain::VehicleSecurity) {
            // Pairing "Whitelist Add Key" starts with untrusted key, so session auth is bypassed
            if (cmd->name == "Whitelist Add Key") {
                return emit_payload(cmd);
            }

            // VCSEC commands require an authenticated VCSEC session (including Wake,
            // which is an encrypted RKE action).
            if (!vcsec_session_.is_authenticated()) {
                cmd->state = CommandState::WaitingVcsecAuth;
                cmd->phase = CommandPhase::EnsuringVcsecSession;
                cmd->phase_started_at_ms = now_ms;
                return TxAction::SendVcsecSessionInfoRequest;
            }

            // VCSEC commands do not require Infotainment to be awake; a BLE connection
            // alone does not guarantee a response. Health polls can run while the vehicle sleeps.
            return emit_payload(cmd);
        }

        if (cmd->domain == BleDomain::Infotainment) {
            // Prerequisite 1: VCSEC session (required to encrypt SendWake and for general vehicle security)
            if (!vcsec_session_.is_authenticated()) {
                cmd->state = CommandState::WaitingVcsecAuth;
                cmd->phase = CommandPhase::EnsuringVcsecSession;
                cmd->phase_started_at_ms = now_ms;
                return TxAction::SendVcsecSessionInfoRequest;
            }

            // Prerequisite 2a: when sleep state is Unknown (fresh link) or after a WaitingWake step
            // timeout (missed wake broadcast or already-awake car), probe VCSEC GET_STATUS once
            // before sending (or re-sending) RKE_ACTION_WAKE_VEHICLE.
            if (!cmd->wake_confirmed && cmd->wake_policy == WakePolicy::WakeIfNeeded &&
                !cmd->force_wake_on_retry && !is_awake &&
                (cmd->probe_sleep_on_retry || (!is_asleep && !cmd->sleep_status_probed))) {
                cmd->probe_sleep_on_retry = false;
                cmd->sleep_status_probed = true;
                cmd->state = CommandState::CheckingSleep;
                cmd->phase = CommandPhase::CheckingSleep;
                cmd->phase_started_at_ms = now_ms;
                return TxAction::SendVcsecStatusRequest;
            }

            // Prerequisite 2b: fallback wake after WaitingInfoAuth timeout on a WakeIfNeeded command
            // that has not sent Wake yet (VCSEC reported AWAKE while Infotainment is still asleep).
            // When VCSEC already reports AWAKE, hold WaitingWake for one kInitialRetryDelayMs settle
            // window so VCSEC session repair remains addressable and Infotainment gets a wake head start.
            if (!cmd->wake_confirmed && cmd->wake_policy == WakePolicy::WakeIfNeeded &&
                cmd->force_wake_on_retry) {
                cmd->force_wake_on_retry = false;
                cmd->wake_sent_while_vcsec_awake = is_awake;
                info_session_.invalidate();
                cmd->state = CommandState::WaitingWake;
                cmd->phase = CommandPhase::EnsuringAwake;
                cmd->phase_started_at_ms = now_ms;
                return TxAction::SendWake;
            }

            // Prerequisite 2: local wake policy (an explicit adaptation recorded in ADR-0005).
            // Once VCSEC session is established, emit Wake if the vehicle is confirmed asleep or remains Unknown.
            // A confirmed wake is remembered for this attempt, but re-evaluated if vehicle is asleep on retry.
            if (!cmd->wake_confirmed && is_asleep) {
                switch (cmd->wake_policy) {
                    case WakePolicy::NoWakeSkip:
                        finish_command_(cmd, false, "vehicle asleep", TerminalReason::VehicleAsleep);
                        cmd->state = CommandState::Skipped;
                        return TxAction::None;
                    case WakePolicy::NoWakeFail:
                        finish_command_(cmd, false, "vehicle asleep", TerminalReason::VehicleAsleep);
                        cmd->state = CommandState::Failed;
                        return TxAction::None;
                    case WakePolicy::WakeIfNeeded:
                        info_session_.invalidate();
                        cmd->state = CommandState::WaitingWake;
                        cmd->phase = CommandPhase::EnsuringAwake;
                        cmd->phase_started_at_ms = now_ms;
                        return TxAction::SendWake;
                }
            } else if (!cmd->wake_confirmed && !is_awake && cmd->wake_policy == WakePolicy::WakeIfNeeded) {
                // Sleep status is Unknown; WakeIfNeeded policy coordinates wake sequence
                info_session_.invalidate();
                cmd->state = CommandState::WaitingWake;
                cmd->phase = CommandPhase::EnsuringAwake;
                cmd->phase_started_at_ms = now_ms;
                return TxAction::SendWake;
            }

            // Prerequisite 3: Infotainment session (only once vehicle is awake)
            if (!info_session_.is_authenticated()) {
                cmd->state = CommandState::WaitingInfoAuth;
                cmd->phase = CommandPhase::EnsuringInfotainmentSession;
                cmd->phase_started_at_ms = now_ms;
                return TxAction::SendInfoSessionInfoRequest;
            }

            // All prerequisites met -> Ready to send infotainment payload
            return emit_payload(cmd);
        }

        return TxAction::None;
    }

    // Called before crossing the BLE transport boundary, not only after its bool result.
    void notify_tx_started(TxAction action) noexcept {
        auto* cmd = current_command();
        if (cmd && !cmd->is_completed && action == TxAction::SendCommandPayload) cmd->payload_maybe_sent = true;
    }

    // Call after TX action was successfully transmitted over BLE
    void notify_tx_complete(TxAction action, uint32_t now_ms) {
        CommandRequest* cmd = current_command();
        if (!cmd) return;

        notify_tx_started(action);
        cmd->last_tx_ms = now_ms;
        if (action == TxAction::SendWake) {
            cmd->wake_sent = true;
        }
        if (cmd->completes_on_transmit) {
            // Wake action has no commandStatus acknowledgement from Tesla; its payload transmission completes it.
            // A prerequisite transmission (e.g. SessionInfoRequest) must NOT complete the Wake command prematurely.
            if (action == TxAction::SendCommandPayload) {
                finish_command_(cmd, true, "payload transmitted", TerminalReason::Success);
            }
            return;
        }
        if (cmd->state == CommandState::Ready) {
            cmd->state = CommandState::AwaitingResponse;
            cmd->phase = CommandPhase::AwaitingResponse;
            cmd->phase_started_at_ms = now_ms;

            // Register request with dispatcher for response matching and anti-replay
            if (cmd->dispatcher_request_id == 0) {
                cmd->dispatcher_request_id = dispatcher_.register_request(
                    cmd->domain, cmd->uuid, cmd);
            }
        }
    }

    void notify_tx_complete(uint32_t now_ms) {
        CommandRequest* cmd = current_command();
        TxAction action = TxAction::None;
        if (cmd) {
            if (cmd->state == CommandState::Ready) {
                action = TxAction::SendCommandPayload;
            } else if (cmd->state == CommandState::WaitingWake) {
                action = TxAction::SendWake;
            } else if (cmd->state == CommandState::CheckingSleep) {
                action = TxAction::SendVcsecStatusRequest;
            }
        }
        notify_tx_complete(action, now_ms);
    }

    // A false BLE result can follow final-chunk submission. A build failure occurs before
    // notify_tx_started and is definitely unexecuted; it is not a transient transport retry.
    void notify_tx_failed(const char* reason = "BLE write failed", uint32_t now_ms = 0,
                          bool build_failure = false) {
        auto* cmd = current_command();
        if (!cmd || cmd->is_completed) return;
        if (build_failure || (cmd->payload_maybe_sent && cmd->effect == CommandEffect::Mutating) ||
            cmd->retry_count >= cmd->max_retries) {
            finish_command_(cmd, false, reason, TerminalReason::BleDisconnected,
                {build_failure ? CommandError::Severity::Permanent : CommandError::Severity::Temporary,
                 CommandError::Outcome::DefinitelyFailed});
            return;
        }
        schedule_retry_(cmd, now_ms);
    }

    // Notify that vehicle wake status was confirmed
    void notify_vehicle_awake(bool awake) {
        CommandRequest* cmd = current_command();
        if (!cmd) return;
        if (awake) {
            if (cmd->state == CommandState::WaitingWake || cmd->phase == CommandPhase::EnsuringAwake) {
                if (cmd->wake_sent_while_vcsec_awake) {
                    return;
                }
                cmd->wake_confirmed = true;
                // Advance to infotainment session or ready; the wake is not re-sent afterwards
                cmd->state = CommandState::Idle;
            }
        }
    }

    // Resolve an active CheckingSleep prerequisite once VCSEC reports status.
    // Definite AWAKE/ASLEEP advances from any VehicleStatus; UNKNOWN advances only when the
    // reply matched the current SleepProbe attempt so unrelated UNKNOWN frames cannot cut it short.
    void notify_sleep_status_received(SleepState reported, bool matched_probe) noexcept {
        CommandRequest* cmd = current_command();
        if (!cmd || cmd->is_completed || cmd->state != CommandState::CheckingSleep) return;
        if (reported != SleepState::Unknown || matched_probe) {
            cmd->state = CommandState::Idle;
        }
    }

    // Invalidate cached Infotainment readiness when VCSEC reports ASLEEP so the
    // next wake/Infotainment command proves Infotainment is awake via SessionInfo
    // before sending a payload. Preserve an active wake-confirmed command whose
    // fresh Infotainment session arrived while raw VCSEC still reported ASLEEP.
    void notify_vehicle_asleep() noexcept {
        const CommandRequest* cmd = current_command();
        if (cmd && !cmd->is_completed && cmd->wake_confirmed) return;
        info_session_.invalidate();
    }

    // Notify link loss: fail in-flight command immediately
    void notify_link_lost(const char* reason = "connection lost") {
        CommandRequest* cmd = current_command();
        if (!cmd) return;
        finish_command_(cmd, false, reason, TerminalReason::BleDisconnected);
    }

    // Numeric fault classification alone cannot erase post-submission uncertainty. Only
    // the fault-bound GCM tag can prove a current temporary rejection safe to retry.
    void notify_message_fault(MessageFaultDecision decision, bool authenticated, uint32_t now_ms) {
        auto* cmd = current_command();
        if (!cmd || cmd->is_completed) return;
        const auto info = fault_failure_info(decision, authenticated, cmd->payload_maybe_sent);
        const bool retry_allowed = fault_allows_retry(decision, authenticated, cmd->payload_maybe_sent, cmd->effect);
        if (authenticated && decision.known && !decision.possible_success) cmd->payload_maybe_sent = false;
        if (retry_allowed &&
            cmd->retry_count < cmd->max_retries) {
            if (authenticated && !decision.possible_success) cmd->payload_maybe_sent = false;
            schedule_retry_(cmd, now_ms);
            return;
        }
        finish_command_(cmd, false, decision.reason, TerminalReason::AuthenticationFailed, info);
    }
    // Legacy callers cannot assert cryptographic authentication through a bool.
    void notify_signed_message_fault(bool is_session_error,
                                     const char* reason = "signed message authentication failed") {
        auto decision = classify_message_fault(is_session_error ? 15 : 0);
        decision.reason = reason;
        notify_message_fault(decision, false, current_command() ? current_command()->phase_started_at_ms : 0);
    }

    // Handle generic incoming command response
    DispatchOutcome handle_response(BleDomain from_domain,
                                    const uint8_t* uuid_bytes, size_t uuid_len,
                                    bool has_counter, uint32_t counter,
                                    bool is_success, const std::string& error_string = "",
                                    bool authenticated_rejection = false) {
        DispatchOutcome outcome = dispatcher_.dispatch(from_domain, uuid_bytes, uuid_len, has_counter, counter);
        if (!outcome.routed) {
            return outcome;
        }

        CommandRequest* cmd = current_command();
        if (!cmd || cmd->dispatcher_request_id != outcome.request_id) {
            // Response belonged to another request or an older invalidated slot
            return outcome;
        }

        if (!is_success && authenticated_rejection) cmd->payload_maybe_sent = false;
        // Local no-op policy is applied only after current-request routing. Expanded charging
        // reasons additionally require an authenticated Infotainment application rejection
        // with counter evidence; a contradictory direct caller tuple cannot assert a no-op.
        if (is_nominal_already_set(error_string) ||
            (!is_success && authenticated_rejection && has_counter && from_domain == BleDomain::Infotainment &&
             is_nominal_charge_outcome(cmd->outcome_policy, error_string))) {
            cmd->is_already_set = true;
            finish_command_(cmd, true, "command executed successfully", TerminalReason::AlreadySet,
                            {CommandError::Severity::Temporary, CommandError::Outcome::DefinitelyFailed,
                             admitted_command_noop(error_string)});
        } else if (is_success) {
            finish_command_(cmd, true, "", TerminalReason::Success);
        } else {
            finish_command_(cmd, false, error_string.empty() ? "command rejected by vehicle" : error_string.c_str(),
                            TerminalReason::AuthenticationFailed,
                            {authenticated_rejection ? CommandError::Severity::Permanent : CommandError::Severity::Temporary,
                             CommandError::Outcome::DefinitelyFailed});
        }

        return outcome;
    }

    // Stream chunk ingestion convenience helper
    template <typename FrameCb, typename DropCb>
    size_t push_rx_chunk(const uint8_t* data, size_t len, uint32_t now_ms,
                         FrameCb&& frame_cb, DropCb&& drop_cb) {
        return rx_framer_.push_chunk(data, len, now_ms,
                                     std::forward<FrameCb>(frame_cb),
                                     std::forward<DropCb>(drop_cb));
    }

private:
    void schedule_retry_(CommandRequest* cmd, uint32_t now_ms) noexcept {
        const bool retry_sleep_probe = (cmd->state == CommandState::CheckingSleep);
        const bool retry_forced_wake =
            (cmd->state == CommandState::WaitingWake && cmd->wake_sent_while_vcsec_awake);
        if (retry_forced_wake) {
            cmd->wake_sent = false;
        }
        ++cmd->retry_count;
        const auto shift = std::min<uint32_t>(cmd->retry_count - 1, 10);
        cmd->next_retry_delay_ms = std::min(kMaxRetryDelayMs, kInitialRetryDelayMs * (1U << shift));
        cmd->wake_confirmed = false;
        cmd->probe_sleep_on_retry = retry_sleep_probe;
        cmd->force_wake_on_retry = retry_forced_wake;
        cmd->wake_sent_while_vcsec_awake = false;
        cmd->phase_started_at_ms = now_ms;
        cmd->state = CommandState::Idle;
        cmd->phase = CommandPhase::Queued;
        if (cmd->dispatcher_request_id) dispatcher_.unregister_request(cmd->dispatcher_request_id);
        cmd->dispatcher_request_id = 0;
    }
    [[gnu::noinline]] void finish_command_(CommandRequest* cmd, bool success, const char* err,
                                          TerminalReason reason,
            CommandFailureInfo info = {CommandError::Severity::Temporary, CommandError::Outcome::DefinitelyFailed}) {
        if (!cmd || cmd->is_completed) return;
        cmd->is_completed = true;
        cmd->is_success = success;
        if (!success && cmd->payload_maybe_sent) info.outcome = CommandError::Outcome::MayHaveSucceeded;
        cmd->failure = info;
        cmd->terminal_reason = reason;
        cmd->state = success ? CommandState::Completed : CommandState::Failed;
        cmd->phase = CommandPhase::Terminal;

        if (cmd->dispatcher_request_id != 0) {
            dispatcher_.unregister_request(cmd->dispatcher_request_id);
            cmd->dispatcher_request_id = 0;
        }

        cmd->error_message = !success && execution_uncertain(info) ? uncertain_command_reason()
                                                                : (err != nullptr ? err : "");
        if (!success && execution_uncertain(info) && err && *err &&
            std::strcmp(err, uncertain_command_reason()) != 0) {
            cmd->error_message += "; ";
            cmd->error_message += err;
        }

        if (cmd->on_complete) {
            cmd->on_complete(success, cmd->error_message, cmd->failure);
        }
    }

    RxFramer rx_framer_{kDefaultRxInterChunkTimeoutMs};
    BleDispatcher dispatcher_;
    SessionTracker vcsec_session_;
    SessionTracker info_session_;

    std::array<CommandRequest, kMaxQueueSize> queue_{};
    size_t queue_head_{0};
    size_t queue_count_{0};
    uint32_t next_cmd_id_{1};
};

}  // namespace tk
