// Compile the actual enqueue body with the real bounded runner and passive identity/clock inputs.
#include "logic/command_runner.hpp"
#include "logic/telemetry_poll.hpp"
#include "logic/wake_poll.hpp"
#include "logic/uptime.hpp"
#include "logic/charge_control.hpp"
#include "logic/vehicle_data.hpp"
#include "rtos_guard.hpp"
#include <stdexcept>
#include <freertos/task.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

// Symbolic selector adapters test dispatch choice, not nanopb tag values or wire bytes.
enum FixtureSelector { CarServer_GetVehicleData_getClimateState_tag = 1,
    CarServer_GetVehicleData_getDriveState_tag, CarServer_GetVehicleData_getTirePressureState_tag,
    CarServer_GetVehicleData_getClosuresState_tag, CarServer_GetVehicleData_getChargeState_tag };
namespace TeslaBLE {
class Client {
public:
    int selector{};
    int build_car_server_get_vehicle_data_message(uint8_t*, size_t*, int selected) {
        selector = selected;
        return 0;
    }
};
}
namespace {
unsigned checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { std::fprintf(stderr, "background poll: %s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

class BackgroundPollFixture {
public:
    using Builder = std::function<int(TeslaBLE::Client*, uint8_t*, size_t*)>;
    std::atomic<bool> cmd_in_flight_{false};
    bool identity_ready{true};
    tk::CommandRunner command_runner_;
    Builder command_builders_[tk::CommandRunner::kMaxQueueSize];
    SemaphoreHandle_t vehicle_mutex_{xSemaphoreCreateMutex()};
    bool climate_usable{true};
    bool throw_climate{false};
    bool check_locked{false};
    ~BackgroundPollFixture() { vSemaphoreDelete(vehicle_mutex_); }
    bool get_vehicle_climate(tk::VehicleClimateData&) const {
        CHECK(xSemaphoreTake(vehicle_mutex_, 0) == pdTRUE); // snapshot must precede Vehicle ownership
        CHECK(xSemaphoreGive(vehicle_mutex_) == pdTRUE);
        if (throw_climate) throw std::runtime_error("passive cache failure");
        return climate_usable;
    }
    bool command_identity_ready_() const {
        if (check_locked) CHECK(xSemaphoreTake(vehicle_mutex_, 0) == pdFALSE);
        return identity_ready;
    }
    bool ble_connected() const { return true; }
    void enqueue_telemetry_round_(tk::TelemetryPollState& telemetry_poll);
    uint32_t enqueue_background_poll_(const std::string& name, tk::BleDomain domain, Builder builder);
};
uint32_t bootstrap_now_s = 0;
uint64_t esp_timer_get_time() { return uint64_t{bootstrap_now_s} * 1000000; }
#define ESP_LOGD(...) (void)0
#include "background_poll_adapter.generated.hpp"
#undef ESP_LOGD
} // namespace

static void test_actual_telemetry_round() {
    for (bool usable : {true, false}) {
        BackgroundPollFixture f;
        f.climate_usable = usable;
        f.check_locked = true;
        tk::TelemetryPollState poll{};
        TeslaBLE::Client client;
        const int missing[] = {1, 1, 2, 1, 1, 3, 1, 1, 4};
        for (unsigned turn = 0; turn < 9; ++turn) {
            f.enqueue_telemetry_round_(poll);
            CHECK(f.command_runner_.queue_size() == 1);
            const auto* cmd = f.command_runner_.current_command();
            CHECK(cmd && cmd->wake_policy == tk::WakePolicy::NoWakeSkip && cmd->effect == tk::CommandEffect::ReadOnly);
            size_t length = 0;
            CHECK(f.command_builders_[cmd->id % tk::CommandRunner::kMaxQueueSize](&client, nullptr, &length) == 0);
            CHECK(client.selector == (usable ? static_cast<int>(turn % 4 + 1) : missing[turn]));
            f.command_builders_[cmd->id % tk::CommandRunner::kMaxQueueSize] = nullptr;
            f.command_runner_.pop_current();
        }
        const auto prior = poll;
        f.cmd_in_flight_.store(true);
        f.enqueue_telemetry_round_(poll);
        CHECK(f.command_runner_.queue_size() == 0);
        CHECK(poll.rotation == prior.rotation && poll.climate_attempts == prior.climate_attempts);
        f.cmd_in_flight_.store(false);
        f.throw_climate = true;
        bool caught = false;
        try { f.enqueue_telemetry_round_(poll); } catch (const std::runtime_error&) { caught = true; }
        CHECK(caught && f.command_runner_.queue_size() == 0);
        CHECK(poll.rotation == prior.rotation && poll.climate_attempts == prior.climate_attempts);
    }
}

int test_background_poll() {
    test_actual_telemetry_round();
    {
        BackgroundPollFixture fixture;
        tk::WakePollState wake;
        tk::ChargePausePollState pause;
        auto& runner = fixture.command_runner_;
        auto schedule = [&](uint32_t now, bool have_charge) {
            bootstrap_now_s = now;
            tk::wake_poll_update(wake, {tk::WakeSample::Awake, false, true, have_charge,
                                       0, now, false, have_charge ? 1u : 0u});
            run_charge_schedule(&fixture, wake, pause, tk::WakeSample::Awake, now);
        };
        schedule(0, false);
        CHECK(runner.queue_size() == 2 && wake.drive_refreshed);
        runner.pop_current();
        CHECK(runner.current_command()->name == "Drive State Poll");
        runner.pop_current();
        schedule(1, true);
        CHECK(wake.saw_incomplete_charge && runner.queue_size() == 0);
        runner.vcsec_session().set_established({}, 0, 0);
        runner.info_session().set_established({}, 0, 0);
        for (unsigned skip = 0; skip < 4; ++skip) {
            schedule(wake.next_bootstrap_retry_s, true);
            CHECK(runner.queue_size() == 1 && runner.current_command()->name == "Charge State Poll");
            CHECK(wake.queued_retry_id == runner.current_command()->id && wake.incomplete_retries == 0);
            observe_charge_runner(&fixture, wake);
            CHECK(wake.queued_retry_id != 0 && !wake.incomplete_retry_in_flight);
            CHECK(runner.tick(runner.current_command()->enqueued_at_ms, true, false, true) == tk::TxAction::None);
            CHECK(runner.current_command()->is_completed);
            runner.pop_current();
            observe_charge_runner(&fixture, wake);
            CHECK(wake.queued_retry_id == 0 && wake.incomplete_retries == 0);
        }
        for (unsigned sent = 1; sent <= tk::kIncompleteBootstrapMaxRetries; ++sent) {
            schedule(wake.next_bootstrap_retry_s, true);
            CHECK(runner.queue_size() == 1 && runner.current_command()->name == "Charge State Poll");
            uint32_t now_ms = runner.current_command()->enqueued_at_ms;
            auto action = runner.tick(now_ms, true, true);
            CHECK(action == tk::TxAction::SendCommandPayload);
            observe_charge_runner(&fixture, wake);
            CHECK(wake.incomplete_retries == sent - 1);
            runner.notify_tx_complete(action, now_ms);
            observe_charge_runner(&fixture, wake);
            observe_charge_runner(&fixture, wake);
            CHECK(wake.queued_retry_id == 0 && wake.incomplete_retries == sent);
            CHECK(runner.tick(now_ms + tk::CommandRunner::kDefaultResponseTimeoutMs, true, true) == tk::TxAction::None);
            CHECK(runner.current_command()->is_completed);  // no second payload on an unanswered retry
            runner.pop_current();
        }
        schedule(wake.next_bootstrap_retry_s, true);
        CHECK(wake.incomplete_exhausted && runner.queue_size() == 0);
    }
    // A now complete cache (or the end of its episode) can retire an incomplete retry
    // behind a different background command. Neither the head nor its following neighbours
    // may be cancelled; the obsolete retry must produce no payload, including after timeout.
    for (unsigned end = 0; end < 4; ++end) {
        BackgroundPollFixture fixture;
        tk::WakePollState wake;
        tk::ChargePausePollState pause;
        auto& runner = fixture.command_runner_;
        const auto builder = +[](TeslaBLE::Client*, uint8_t*, size_t*) { return 0; };
        const auto first = fixture.enqueue_background_poll_("Climate", tk::BleDomain::Infotainment, builder);
        wake.pending = wake.armed_for_incomplete = true;
        run_charge_schedule(&fixture, wake, pause, tk::WakeSample::Awake, 10);
        const auto tracked = wake.queued_retry_id;
        const auto next = fixture.enqueue_background_poll_("Drive", tk::BleDomain::Infotainment, builder);
        CHECK(first && tracked && next && first != tracked && next != tracked);
        if (end == 0) tk::wake_poll_update(wake, {tk::WakeSample::Awake, false, true, true, 0, 10, true, 2});
        if (end == 1) wake.note_asleep(true);
        if (end == 2) wake.note_disconnected();
        if (end == 3) wake = {}; // pairing reset
        CHECK(!wake.queued_retry_id);
        retire_charge_retry(&fixture, wake, tracked);
        CHECK(runner.current_command()->id == first && !runner.current_command()->is_completed);
        runner.pop_current();
        CHECK(runner.current_command()->id == tracked && runner.current_command()->is_completed);
        CHECK(runner.current_command()->terminal_reason == tk::TerminalReason::Cancelled);
        CHECK(runner.tick(1, true, true) == tk::TxAction::None);
        CHECK(runner.tick(tk::CommandRunner::kDefaultResponseTimeoutMs, true, true) == tk::TxAction::None);
        runner.pop_current();
        CHECK(runner.current_command()->id == next && !runner.current_command()->is_completed);
    }
    {
        tk::CommandRunner runner;
        const auto foreground = runner.enqueue("Foreground", tk::BleDomain::Infotainment,
                                               tk::WakePolicy::NoWakeSkip);
        runner.cancel_queued_background_read(foreground);
        CHECK(!runner.current_command()->is_completed); // Mutating foreground command.
        runner.pop_current();
        const auto read = runner.enqueue("Foreground read", tk::BleDomain::Infotainment, tk::WakePolicy::NoWakeSkip,
            10000, 0, {}, [](bool, const std::string&, tk::CommandFailureInfo) {});
        runner.set_command_effect(read, tk::CommandEffect::ReadOnly);
        runner.cancel_queued_background_read(read);
        CHECK(!runner.current_command()->is_completed); // Caller owns the completion.
        runner.pop_current();
        const auto sent = runner.enqueue("Already sent", tk::BleDomain::Infotainment, tk::WakePolicy::NoWakeSkip);
        runner.set_command_effect(sent, tk::CommandEffect::ReadOnly);
        runner.vcsec_session().set_established({}, 0, 0);
        runner.info_session().set_established({}, 0, 0);
        CHECK(runner.tick(5, true, true) == tk::TxAction::SendCommandPayload);
        runner.notify_tx_complete(tk::TxAction::SendCommandPayload, 5);
        runner.cancel_queued_background_read(sent);
        CHECK(runner.current_command()->state == tk::CommandState::AwaitingResponse);
    }
    BackgroundPollFixture f;
    unsigned builder_calls = 0;
    const auto builder = [&](TeslaBLE::Client*, uint8_t*, size_t*) { ++builder_calls; return 0; };
    // Deterministically stage the race: the scheduler observes idle, then a foreground owner
    // starts before this task acquires Vehicle lock. The actual under-lock seam must recheck.
    const bool scheduler_observed_idle = !f.cmd_in_flight_.load();
    CHECK(scheduler_observed_idle);
    f.cmd_in_flight_.store(true);
    CHECK(!f.enqueue_background_poll_("Charge State Poll", tk::BleDomain::Infotainment, builder));
    CHECK(f.command_runner_.queue_size() == 0);
    for (const auto& slot : f.command_builders_) CHECK(!slot);
    CHECK(builder_calls == 0);

    f.cmd_in_flight_.store(false);
    f.identity_ready = false;
    CHECK(!f.enqueue_background_poll_("Charge State Poll", tk::BleDomain::Infotainment, builder));
    CHECK(f.command_runner_.queue_size() == 0);
    f.identity_ready = true;
    CHECK(f.enqueue_background_poll_("Charge State Poll", tk::BleDomain::Infotainment, builder));
    const auto* cmd = f.command_runner_.current_command();
    CHECK(cmd != nullptr);
    CHECK(cmd->name == "Charge State Poll");
    CHECK(cmd->domain == tk::BleDomain::Infotainment);
    CHECK(cmd->wake_policy == tk::WakePolicy::NoWakeSkip);
    CHECK(cmd->effect == tk::CommandEffect::ReadOnly);
    CHECK(cmd->timeout_ms == 10000);
    CHECK(cmd->enqueued_at_ms == static_cast<uint32_t>(pdTICKS_TO_MS(xTaskGetTickCount())));
    CHECK(static_cast<bool>(f.command_builders_[cmd->id % tk::CommandRunner::kMaxQueueSize]));
    CHECK(builder_calls == 0);
    for (size_t i = 1; i < tk::CommandRunner::kMaxQueueSize; ++i)
        CHECK(f.enqueue_background_poll_("Drive State Poll", tk::BleDomain::Infotainment, builder));
    CHECK(!f.enqueue_background_poll_("Full", tk::BleDomain::Infotainment, builder));
    CHECK(f.command_runner_.queue_size() == tk::CommandRunner::kMaxQueueSize);
    CHECK(builder_calls == 0);

    // [#516 #4] Production scheduling + enqueue_background_poll_: a foreground command taking
    // ownership after charge_poll_due() or a full queue must NOT consume wake/bootstrap pending,
    // cadence timestamps, or pause-probe attempts, and must preserve WakePolicy::NoWakeSkip.
    {
        BackgroundPollFixture g;
        tk::WakePollState wake{};
        tk::ChargePausePollState pause{};
        uint32_t last_poll_ticks = 0;
        const uint32_t now_s = 100;
        const uint32_t now_ticks = 20000;
        tk::wake_poll_update(wake, {tk::WakeSample::Awake, false, true, false, 0, now_s});
        CHECK(wake.pending);
        pause.observe(true, false, false, now_s - 40);
        pause.observe(false, true, false, now_s - tk::kChargePauseIntervalS);
        const bool pause_due = pause.due(tk::WakeSample::Awake, now_s);
        CHECK(pause_due);
        const bool poll_cadence = false;
        const bool wake_pending = wake.pending;

        // 1. Foreground command arrives between charge_poll_due() and acquiring vehicle_mutex_.
        CHECK(tk::charge_poll_due({true, poll_cadence, true, g.cmd_in_flight_.load(), now_s, pause_due}, wake));
        g.cmd_in_flight_.store(true);
        uint32_t enqueued = g.enqueue_background_poll_("Charge State Poll", tk::BleDomain::Infotainment, builder);
        CHECK(!enqueued);
        tk::charge_poll_commit(wake, now_s, enqueued);
        if (enqueued) {
            if (poll_cadence) last_poll_ticks = now_ticks;
            if (pause_due) pause.begin_attempt(now_s);
        }
        CHECK(g.command_runner_.queue_size() == 0);
        CHECK(wake.pending == true && wake.next_bootstrap_retry_s == now_s + tk::kBootstrapInitialBackoffS);
        CHECK(last_poll_ticks == 0);
        CHECK(pause.due(tk::WakeSample::Awake, now_s) == true);

        // 2. Full queue also rejects without consuming pending request or pause-probe budget.
        g.cmd_in_flight_.store(false);
        for (size_t i = 0; i < tk::CommandRunner::kMaxQueueSize; ++i)
            CHECK(g.enqueue_background_poll_("Filler", tk::BleDomain::Infotainment, builder));
        CHECK(tk::charge_poll_due({true, true, true, g.cmd_in_flight_.load(), now_s + 1, pause_due}, wake));
        enqueued = g.enqueue_background_poll_("Charge State Poll", tk::BleDomain::Infotainment, builder);
        CHECK(!enqueued);
        tk::charge_poll_commit(wake, now_s + 1, enqueued);
        if (enqueued) {
            last_poll_ticks = now_ticks;
            if (pause_due) pause.begin_attempt(now_s + 1);
        }
        CHECK(wake.pending == true && wake.next_bootstrap_retry_s == now_s + tk::kBootstrapInitialBackoffS);
        CHECK(last_poll_ticks == 0 && pause.due(tk::WakeSample::Awake, now_s + 1) == true);

        // 3. Once queue drains and foreground is idle, next iteration enqueues both Charge + Drive
        //    with WakePolicy::NoWakeSkip and commits wake/pause bookkeeping.
        while (g.command_runner_.current_command()) g.command_runner_.pop_current();
        CHECK(tk::charge_poll_due({true, poll_cadence, true, g.cmd_in_flight_.load(), now_s + 2, pause_due}, wake));
        enqueued = g.enqueue_background_poll_("Charge State Poll", tk::BleDomain::Infotainment, builder);
        CHECK(enqueued);
        if (enqueued && tk::wake_poll_refreshes_drive(poll_cadence, wake_pending)) {
            CHECK(g.enqueue_background_poll_("Drive State Poll", tk::BleDomain::Infotainment, builder));
        }
        tk::charge_poll_commit(wake, now_s + 2, enqueued);
        if (enqueued && pause_due) pause.begin_attempt(now_s + 2);
        CHECK(g.command_runner_.queue_size() == 2);
        const auto* first_cmd = g.command_runner_.current_command();
        CHECK(first_cmd && first_cmd->name == "Charge State Poll" && first_cmd->wake_policy == tk::WakePolicy::NoWakeSkip);
        g.command_runner_.pop_current();
        const auto* second_cmd = g.command_runner_.current_command();
        CHECK(second_cmd && second_cmd->name == "Drive State Poll" && second_cmd->wake_policy == tk::WakePolicy::NoWakeSkip);
        CHECK(wake.pending == false && wake.bootstrap_backoff_s == tk::kBootstrapInitialBackoffS);
        CHECK(wake.next_bootstrap_retry_s == now_s + 2 + tk::kBootstrapInitialBackoffS);
        CHECK(pause.due(tk::WakeSample::Awake, now_s + 2) == false);
    }

    std::printf("OK %u actual background enqueue checks passed\n", checks);
    return static_cast<int>(checks);
}
