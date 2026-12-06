#pragma once

#include <atomic>
#include <cstdint>

// Pure, hardware-free logic shared by firmware and host mock build (test/, no ESP-IDF/FreeRTOS/
// NimBLE/NVS/cJSON). Single source of truth — vehicle_telemetry.cpp delegates here. See test/README.md.
namespace tk {

// One-shot publication latch separating callback writes from waiter timeout observation.
// A producer calls begin_publish(), writes bounded non-atomic outcome/error fields while holding
// exclusive ownership (Recording), calls finish_publish() (release), and then signals its wake
// primitive unconditionally.
// The waiter calls await_outcome(signalled, wait_for_publish):
//  - If signalled is true, the producer already finished publishing before signalling.
//  - If signalled is false (timeout), the waiter attempts Pending -> TimedOut.
//    * If that CAS wins, any subsequent producer begin_publish() fails and touches no payload.
//    * If a producer already entered Recording, wait_for_publish() blocks until the producer's
//      unconditional wake signal arrives, establishing a happens-before edge for all payload reads.
//    * If the producer already reached Published, acquire semantics already synchronize its writes.
struct StatusCompletionLatch {
    enum class Phase : uint8_t {
        Pending   = 0,
        Recording = 1,
        Published = 2,
        TimedOut  = 3,
    };

    std::atomic<Phase> phase{Phase::Pending};

    bool begin_publish() noexcept {
        Phase expected = Phase::Pending;
        return phase.compare_exchange_strong(
            expected, Phase::Recording, std::memory_order_acq_rel, std::memory_order_acquire);
    }

    void finish_publish() noexcept {
        phase.store(Phase::Published, std::memory_order_release);
    }

    template <typename WaitFn>
    bool await_outcome(bool signalled, WaitFn&& wait_for_publish) noexcept(noexcept(wait_for_publish())) {
        if (signalled) {
            return phase.load(std::memory_order_acquire) == Phase::Published;
        }
        Phase expected = Phase::Pending;
        if (phase.compare_exchange_strong(
                expected, Phase::TimedOut, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return false;
        }
        if (expected == Phase::Recording) {
            wait_for_publish();
        }
        return phase.load(std::memory_order_acquire) == Phase::Published;
    }
};

}  // namespace tk
