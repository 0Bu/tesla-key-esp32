// Pairing lifecycle: the supervisor task, key generation/fingerprinting,
// session/cache invalidation, the VIN-change reset, the non-waking VCSEC health probe
// (advisory connection-health hint) and automatic same-key whitelist-add. Part of the VehicleController
// implementation split — see vehicle_ctrl_internal.hpp.

#include "vehicle_ctrl.hpp"
#include "logic/key_rotation.hpp"
#include "logic/identity_recovery.hpp"
#include <esp_system.h>
#include "runtime_admission.hpp"
#include "vehicle_ctrl_internal.hpp"
#include "stack_watch.hpp"
#include "ota_update.hpp"
#include "time_sync.hpp"
#include <esp_log.h>
#include <esp_timer.h>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <exception>

// protobuf generated headers (from tesla-ble) — VCSEC only: this TU never builds
// infotainment (CarServer) messages; Keys_Role comes via keys.pb.h.
#include <vcsec.pb.h>
#include <keys.pb.h>

// Mbed TLS PK parses the stored PEM key; PSA Crypto derives the public-key fingerprint from it.
#include <mbedtls/pk.h>
#include <psa/crypto.h>

static const char* TAG = "vehicle_ctrl";

namespace {

struct SecureByteWipe {
    std::vector<uint8_t>& buf;
    explicit SecureByteWipe(std::vector<uint8_t>& b) noexcept : buf(b) {}
    ~SecureByteWipe() noexcept { wipe(); }
    void wipe() noexcept {
        if (!buf.empty()) {
            volatile uint8_t* p = buf.data();
            for (size_t i = 0; i < buf.size(); ++i) p[i] = 0;
        }
    }
    SecureByteWipe(const SecureByteWipe&) = delete;
    SecureByteWipe& operator=(const SecureByteWipe&) = delete;
};

}  // namespace

// Actual shell: no key/config/session writes, no Client/BLE call and no image confirmation.
// The existing command mutex owns the identity transaction, not a leaf cache. Acquire order is
// ConfigRestart -> command mutex; storage reads are permitted here, never under Vehicle/leaf locks.
template <typename Recheck>
static bool automatic_identity_reload_once(tk::IdentityReloadOnce& once,
        NvsStorageAdapter* storage, SemaphoreHandle_t command_mutex, Recheck recheck) noexcept {
    if (once.reserved() || !storage || !command_mutex) return false;
    bool claimed = false;
    try {
        OtaConfigRestartGuard owner;
        if (!owner.try_begin()) return false;
        {
            tk::SemGuard command(command_mutex, pdMS_TO_TICKS(100));
            if (!command) return false;
            auto admission = recheck(); // fresh cached identity facts under their transaction owner
            admission.ready = tk::runtime_admission_vehicle_ready();
            const auto image = ota_config_image_state(owner); // raw SDK query under this real lease
            admission.stable = image == tk::ConfigImageResult::Valid ||
                               image == tk::ConfigImageResult::Undefined;
            bool present = false;
            admission.journal_readable = storage->probe_blob(tk::kKeyRotationMarker, present);
            admission.journal_present = present;
            // Every fallible identity/SDK/journal check is complete. The old Ready snapshot
            // is advisory only; this exact-state CAS is the final restart linearization.
            if (!tk::identity_reload_allowed(admission)) return false;
            if (!tk::runtime_admission_try_claim_identity_reload()) return false;
            owner.seal(); // noexcept, immediately after the claim and before command unlock
            claimed = true;
            // An impossible/reentrant local reservation failure must retain ownership and
            // park without an effect; never release a globally consumed restart admission.
            if (!once.reserve(admission)) return true;
        } // no command/Vehicle/leaf lock across logging, delay or restart
        try { ESP_LOGE(TAG, "automatic first-key commit is ambiguous; reloading identity once"); }
        catch (...) {}
        try {
            vTaskDelay(pdMS_TO_TICKS(300));
            tk::stack_watch_sample(tk::StackWatch::AutoPair);
            esp_restart();
        } catch (...) {}
        return true; // caller parks after any sealed attempt, including a throw/return
    } catch (...) {
        return claimed || once.reserved(); // a post-claim failure parks; sealed owner is retained
    }
}

// Pairing supervisor: probe first, then submit the existing key automatically when a session
// is verifiably absent or a connection-recovery hint persists. Never replace identity.
void VehicleController::auto_pair_task_fn_(void* arg) {
    tk::stack_watch_sample(tk::StackWatch::AutoPair); // current task at entry
    tk::StackWatchScope f135_task_exit(tk::StackWatch::AutoPair);

  try {
    auto* self = static_cast<VehicleController*>(arg);
    if (!self || !self->await_task_start_()) {
        // The start-cancel path is intentionally resource-free and always self-deletes.
        tk::stack_watch_sample(tk::StackWatch::AutoPair); // no C++ unwind on delete
        vTaskDelete(nullptr);
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(4000));  // let WiFi/BLE come up first
    bool warned_no_vin = false;
    tk::PeriodicLogState unpaired_notice;
    tk::PeriodicLogState recovery_notice;
    tk::AutoEnrollmentState enrollment;
    tk::IdentityReloadOnce identity_reload;
    while (true) {
        tk::StackWatchScope f135_iteration_exit(tk::StackWatch::AutoPair);
      // Pairing/crypto is allocation-rich. The outer iteration scope records its historical
      // low mark after local guards retire, including contained faults and early continues.
      // Iteration-boundary containment (issue #204): enroll_existing_key_()/generate_key()/health_probe_() run
      // tesla-ble crypto + std::string work that can throw std::bad_alloc. An escape would unwind
      // into the FreeRTOS C task trampoline → std::terminate → reboot (and a reboot loop re-opens
      // the poll window). Contain it, pause, and start the next supervision round.
      try {
        // No vehicle to target: without a plausible 17-char VIN we must not connect or enrol —
        // that risks whitelisting our key onto an arbitrary nearby Tesla. Idle quietly instead
        // of spinning a connect→10 s-timeout loop; /scan still lists nearby cars. Logged once.
        // Re-checked each cycle so read-only status probes start once a VIN is saved (the web
        // UI's POST /set_vin reboots into a configured state, but this stays robust regardless).
        if (!self->has_plausible_vin()) {
            if (!warned_no_vin) {
                ESP_LOGW(TAG, "auto-pair: no VIN configured — pairing probes disabled. Set a VIN via the "
                              "setup AP or POST /set_vin to enable automatic pairing.");
                warned_no_vin = true;
            }
            // Keep a fresh, LISTING-ONLY view of nearby Teslas for the web UI (nearby() sorts
            // by RSSI). start_discovery never connects/enrols — want_connect_ stays false — so
            // this only populates /status ble.devices and can't whitelist our key onto an
            // arbitrary car. Re-armed each cycle once the ~12 s scan window lapses.
            if (self->ble_ && !self->ble_->is_scanning()) self->ble_scan(12000);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        warned_no_vin = false;  // a VIN is present again — re-arm the one-shot log

        // /set_vin owns a cross-namespace transaction whose controller half is complete before
        // the HTTP task rolls back/finalises its config journal and reboots. Never let this
        // supervisor slip into that short hand-off window: even a no-key retry here could commit
        // an unrelated identity and make the request-local VIN classification meaningless.
        if (self->vin_transition_pending_.load()) {
            self->believed_paired_.store(false);
            ESP_LOGW(TAG, "auto-pair: VIN transition awaiting reboot — pairing/signing disabled");
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        // regenerate_key() returned without confirming whether its NVS commit landed. Only a
        // reboot can reconstruct client state from storage and classify the durable fingerprint.
        if (self->key_reload_required_.load()) {
            self->key_runtime_safe_.store(false);
            self->believed_paired_.store(false);
            if (automatic_identity_reload_once(identity_reload, self->storage_, self->command_mutex_, [&] {
                    return tk::IdentityReloadAdmission{
                        false,
                        self->automatic_key_action_.load() == tk::AutomaticKeyAction::AutomaticCommitReload,
                        self->key_reload_required_.load(), self->vin_transition_pending_.load(),
                        self->pairing_cleanup_pending_.load(), self->key_rotation_recovered_at_boot_};
                })) {
                for (;;) vTaskDelay(pdMS_TO_TICKS(10000)); // no retry after a sealed effect
            }
            ESP_LOGE(TAG, "auto-pair: saved identity needs reload; automatic restart is not admitted");
            vTaskDelay(pdMS_TO_TICKS(30000));
            continue;
        }

        // A key commit succeeded but old sessions could not be erased. Retry ONLY the
        // idempotent cleanup under the FIFO transaction lock; generating another key here
        // would churn NVS and change the fingerprint every supervision cycle.
        if (self->pairing_cleanup_pending_.load()) {
            self->believed_paired_ = false;
            bool cleaned = false;
            {
                tk::SemGuard cmd_guard(self->command_mutex_);
                cleaned = self->finish_key_rotation_cleanup_();
            }
            if (!cleaned) {
                ESP_LOGE(TAG, "auto-pair: persisted new key, but pairing cleanup still fails — retrying in 30 s");
                vTaskDelay(pdMS_TO_TICKS(30000));
                continue;
            }
            ESP_LOGI(TAG, "auto-pair: deferred pairing cleanup completed");
            continue;
        }

        // Probe the durable key with a real tri-state result before ANY automatic mutation.
        // An NVS error is not first-boot absence: gate all signing and wait for reboot/recovery.
        bool stored_key_present = false;
        const bool key_probe_ok = self->storage_ &&
                                  self->storage_->probe_blob(tk::nvs_contract::kPrivateKey,
                                                             stored_key_present);
        const bool recovery_hint = self->pairing_recovery_hint_.load();
        const tk::AutomaticKeyAction key_action = tk::decide_automatic_key_action(
            key_probe_ok, stored_key_present, self->key_runtime_safe_.load(), recovery_hint);
        self->automatic_key_action_.store(key_action);
        if (key_action == tk::AutomaticKeyAction::StorageUnavailable) {
            self->key_runtime_safe_.store(false);
            self->believed_paired_.store(false);
            ESP_LOGE(TAG, "auto-pair: private-key storage probe failed — pairing/signing disabled; retrying in 30 s");
            vTaskDelay(pdMS_TO_TICKS(30000));
            continue;
        }
        if (key_action == tk::AutomaticKeyAction::RebootRequired) {
            self->key_runtime_safe_.store(false);
            self->believed_paired_.store(false);
            ESP_LOGE(TAG, "auto-pair: runtime and persisted key state disagree — reboot required; pairing disabled");
            vTaskDelay(pdMS_TO_TICKS(30000));
            continue;
        }
        if (key_action == tk::AutomaticKeyAction::RecoveryRequired) {
            // Remote status/error evidence is only a volatile recovery hint. Keep the durable
            // key and sessions intact. A bounded same-key enrollment attempt can follow a
            // failed status probe; the hint never authorizes local identity replacement.
            self->repair_notice_.store(true);
            if (tk::periodic_log_due(
                    recovery_notice,
                    static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL,
                    tk::kAutoPairNoticeRepeatMs)) {
                ESP_LOGW(TAG, "auto-pair: checking vehicle authorization — preserving key and sessions");
            }
        }
        if (key_action == tk::AutomaticKeyAction::Generate) {
            self->believed_paired_.store(false);  // no session exists for the new first-boot key
            ESP_LOGW(TAG, "auto-pair: verified first-boot key absence — generating a storage-backed key");
            if (!self->generate_key()) {
                // If the key committed but cleanup did not, the dedicated branch above retries
                // cleanup only; otherwise runtime identity stays fail-closed until retry/reboot.
                ESP_LOGE(TAG, "auto-pair: key generation/rotation failed or cleanup incomplete — pairing remains disabled");
                vTaskDelay(pdMS_TO_TICKS(30000));
                continue;
            }
            continue;
        }

        if ((self->has_session() || self->session_available()) && !recovery_hint) {
            // Keep the send deadline across healthy/hint oscillation; clearing a transient
            // hint must not restart the enrollment cadence with an immediate transmission.
            // Re-entering enrolment after a real paired state is a state change and should
            // announce its instructions immediately rather than inherit the old hourly clock.
            tk::periodic_log_reset(unpaired_notice);
            // Keep the message observer armed. A stored session does not prove the vehicle
            // still accepts it, and an error hint never mutates the stored identity.
            self->believed_paired_ = true;
            // With a stored session, periodically run a VCSEC GET_STATUS health poll (~30 s) even
            // without evcc traffic. This GET_STATUS probe does not request a wake or open
            // Infotainment. Three
            // outcomes, distinguished so /diag clearly says what happened:
            //   • successful response → clear only the volatile hint; session validity is unproven
            //   • auth rejection     → retain a volatile recovery hint
            //   • neither (no reply) → car unreachable (asleep / out of range / weak link)
            // Deliberately do NOT clear retry_deadline_ here. health_probe_ runs through
            // send_vcsec_, which first takes command_mutex_ and therefore BLOCKS until any
            // in-flight evcc/manual command finishes — clearing first left that whole wait
            // with no phase armed at all, so the Bluetooth row dropped its countdown and
            // showed a bare label for as long as the mutex was held. Leaving the (by now
            // expired) deadline in place reads as "retrying… right now", which is exactly
            // what is happening, and ensure_connected_ overrides it with the attempt's own
            // countdown the moment the probe actually gets to run (Connecting outranks
            // Waiting). idle_until_next_health_poll_ re-arms it for the next cycle.
            int  streak_before = self->auth_fail_streak_;
            const bool hint_before = self->pairing_recovery_hint_.load();
            bool ok            = self->health_probe_();

            if (ok) {
                ESP_LOGD(TAG, "auto-pair: health response received — stored session validity remains unverified");
                // Only a successful health response clears a recovery hint. Merely
                // finding a persisted session is insufficient evidence.
                self->pairing_recovery_hint_.store(false);
                self->auth_fail_streak_.store(0);
                self->repair_notice_.store(false);
                tk::periodic_log_reset(recovery_notice);
                self->idle_until_next_health_poll_();
            } else if (self->auth_fail_streak_ > streak_before ||
                       (!hint_before && self->pairing_recovery_hint_.load())) {
                // A rejected or ambiguous response is only a hint. Never issue an immediate
                // confirmation burst or mutate identity; retry at the bounded normal cadence.
                self->repair_notice_.store(true);
                if (tk::periodic_log_due(
                        recovery_notice,
                        static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL,
                        tk::kAutoPairNoticeRepeatMs)) {
                    ESP_LOGW(TAG, "auto-pair: vehicle authorization could not be verified (auth hint %d/2) — preserving key; retrying at the normal interval",
                             self->pairing_recovery_hint_.load() ? 2 : (int)self->auth_fail_streak_);
                }
                self->idle_until_next_health_poll_();
            } else {
                // No answer is inconclusive, never evidence to replace identity. Keep the
                // pairing and retry. The connection layer already emits the first
                // failure and its hourly heartbeat; keep this per-probe summary at DEBUG so
                // the supervisor cannot recreate the warning storm above that rate limiter.
                ESP_LOGD(TAG, "auto-pair: car not reachable over BLE — can't verify key right now, will retry");
                if (recovery_hint) self->repair_notice_.store(true);
                self->idle_until_next_health_poll_();
            }
            continue;
        }

        // A bounded status probe may establish a session for an already-enrolled key. Do this
        // before each scheduled enrollment, including after an unconfirmed transmission.
        self->believed_paired_ = false;
        // Leaving the paired steady state also retires its retry countdown. The idle wait
        // deliberately leaves its deadline armed-but-expired so the row reads "retrying…"
        // across the next read-only status probe.
        self->retry_deadline_.store(0);

        // Read-only probe for an existing whitelist entry. It cannot enrol or rotate a key.
        const bool status_received = self->poll_existing_key_();
        const auto session = self->enrollment_session_snapshot_(pdMS_TO_TICKS(50));
        if (session.observed() && session.present() && (!recovery_hint || status_received)) {
            if (status_received) {
                // As in health_probe_, this only clears an advisory connection hint. A
                // plaintext response is not evidence of authenticated vehicle acceptance.
                self->pairing_recovery_hint_.store(false);
                self->repair_notice_.store(false);
            }
            ESP_LOGD(TAG, "auto-pair: durable or runtime session available");
            self->idle_until_next_health_poll_();
            continue;
        }

        // Keep setup guidance visible on the state transition and as an hourly reminder.
        const bool announce_unpaired = tk::periodic_log_due(
            unpaired_notice, static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL,
            tk::kAutoPairNoticeRepeatMs);
        self->repair_notice_.store(true);
        if (announce_unpaired) {
            ESP_LOGI(TAG, "auto-pair: pairing automatically with the existing key; place the NFC card on the reader and approve on the touchscreen");
        } else {
            ESP_LOGD(TAG, "auto-pair: waiting for automatic pairing with the existing key");
        }
        const uint64_t now_ms = static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL;
        if (tk::auto_enrollment_due(enrollment, now_ms, session,
                self->pairing_recovery_hint_.load(), stored_key_present && self->key_runtime_safe_.load(),
                ota_identity_mutation_allowed(tk::IdentityMutationEntry::AutomaticEnrollment))) {
            tk::auto_enrollment_started(enrollment, now_ms);
            self->enroll_existing_key_();
        }
        self->idle_until_next_health_poll_();
      } catch (const std::exception& e) {
          ESP_LOGE(TAG, "auto-pair iteration threw (%s) — pausing, will retry", e.what());
          vTaskDelay(pdMS_TO_TICKS(2000));
      } catch (...) {
          ESP_LOGE(TAG, "auto-pair iteration threw (unknown) — pausing, will retry");
          vTaskDelay(pdMS_TO_TICKS(2000));
      }
    }
  } catch (...) {
      ESP_LOGE(TAG, "auto-pair task boundary threw outside an iteration — stopping task");
      tk::stack_watch_sample(tk::StackWatch::AutoPair); // no C++ unwind on delete
      vTaskDelete(nullptr);
  }
}

// ─── Key management ───────────────────────────────────────────────────────────

VehicleController::KeyGenerationResult VehicleController::generate_key_result(
        bool allow_replace) {
    KeyGenerationResult result;
    tk::MutexGuard cmd_guard(command_mutex_);
    if (vin_transition_pending_.load()) {
        ESP_LOGE(TAG, "key generation refused — VIN transaction is awaiting reboot");
        result.transition_blocked = true;
        return result;
    }
    if (key_reload_required_.load()) {
        ESP_LOGE(TAG, "key generation refused — previous key commit outcome requires reboot");
        result.rotation = tk::KeyRotationResult::CommitUnknown;
        return result;
    }
    bool key_exists = false;
    bool probe_ok = true;
    if (!allow_replace) {
        probe_ok = storage_ && storage_->probe_blob(tk::nvs_contract::kPrivateKey, key_exists);
    }
    switch (tk::decide_key_generation_preflight(allow_replace, probe_ok, key_exists)) {
        case tk::KeyGenerationPreflight::ProbeFailed:
            ESP_LOGE(TAG, "key generation refused — private-key storage could not be read");
            result.key_probe_failed = true;
            return result;
        case tk::KeyGenerationPreflight::ExistingKeyRefused:
            result.existing_key_refused = true;
            return result;
        case tk::KeyGenerationPreflight::Proceed:
            break;
    }
    result.rotation = generate_key_locked_();
    return result;
}

bool VehicleController::generate_key() {
    // Re-sample identity state AFTER taking the transaction lock. Automatic generation is
    // allowed only for verified first-boot absence; a stale remote hint cannot authorize it.
    // Acquire OTA exclusion first, matching the HTTP/first-boot lock order (OTA gate then
    // command_mutex_). An active OTA check/download returns immediately; once held, no OTA worker
    // can start and reboot while the key journal is in flight.
    OtaIdentityMutationGuard identity_guard(tk::IdentityMutationEntry::AutomaticKey);
    if (!identity_guard) {
        ESP_LOGW(TAG, "automatic key rotation blocked during OTA verification/update");
        return false;
    }
    tk::MutexGuard cmd_guard(command_mutex_);
    if (vin_transition_pending_.load() || key_reload_required_.load() ||
        pairing_cleanup_pending_.load()) {
        ESP_LOGE(TAG, "automatic key generation refused — identity recovery is pending");
        return false;
    }

    bool key_exists = false;
    const bool probe_ok = storage_ &&
                          storage_->probe_blob(tk::nvs_contract::kPrivateKey, key_exists);
    const bool pairing_recovery_hint = pairing_recovery_hint_.load();
    const tk::AutomaticKeyAction action = tk::decide_automatic_key_action(
        probe_ok, key_exists, key_runtime_safe_.load(), pairing_recovery_hint);
    if (action != tk::AutomaticKeyAction::Generate) {
        key_runtime_safe_.store(action == tk::AutomaticKeyAction::Continue);
        ESP_LOGE(TAG, "automatic key generation refused after locked identity recheck (action=%d)",
                 static_cast<int>(action));
        return false;
    }

    // This scope begins only after the locked first-key-absence recheck and owns the existing
    // AutomaticKey lease. Publish origin on unwind too: cache/log allocation can throw after the
    // ambiguous commit already set reload_required. No new persistent identity state is created.
    struct AutomaticCommitOrigin {
        std::atomic<bool>& reload;
        std::atomic<tk::AutomaticKeyAction>& action;
        ~AutomaticCommitOrigin() noexcept {
            if (reload.load()) action.store(tk::AutomaticKeyAction::AutomaticCommitReload);
        }
    } origin{key_reload_required_, automatic_key_action_};
    return tk::key_rotation_runtime_safe(generate_key_locked_());
}

tk::KeyRotationResult VehicleController::generate_key_locked_() {
    if (!client_ || !storage_) {
        ESP_LOGE(TAG, "key generation unavailable — controller/storage not initialized");
        return tk::KeyRotationResult::NotCommitted;
    }
    if (key_reload_required_.load()) {
        ESP_LOGE(TAG, "key generation refused — durable identity must be reloaded first");
        return tk::KeyRotationResult::CommitUnknown;
    }
    if (pairing_cleanup_pending_.load()) {
        ESP_LOGE(TAG, "key generation refused — previous committed rotation still needs cleanup");
        return tk::KeyRotationResult::CleanupPending;
    }

    // Allocate the marker payload before changing any runtime gate. If allocation itself throws,
    // no journal/key state has changed.
    std::vector<uint8_t> marker_payload;
    try {
        marker_payload.assign(1, 1);
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "key rotation marker allocation threw (%s) — private key left unchanged", e.what());
        return tk::KeyRotationResult::NotCommitted;
    } catch (...) {
        ESP_LOGE(TAG, "key rotation marker allocation threw (unknown) — private key left unchanged");
        return tk::KeyRotationResult::NotCommitted;
    }
    const bool runtime_was_safe = key_runtime_safe_.load();
    // Block every signer before tesla-ble mutates its in-memory key. Background polling reads
    // this gate too; foreground runners are additionally serialized by command_mutex_. It is
    // restored only after both durable key commit and obsolete-session cleanup succeed.
    key_runtime_safe_.store(false);
    bool marker_saved = false;
    try {
        marker_saved = storage_->save(tk::kKeyRotationMarker, marker_payload);
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "key rotation journal write threw (%s)", e.what());
    } catch (...) {
        ESP_LOGE(TAG, "key rotation journal write threw (unknown)");
    }
    if (!marker_saved) {
        // The private key has not been touched, but a failed nvs_commit is ambiguous: the marker
        // may nevertheless be visible. Restore the previous runtime gate only after a tri-state
        // probe proves ABSENCE; present/unreadable stays fail-closed until retry/reboot.
        bool marker_exists = false;
        const bool probe_ok = storage_->probe_blob(tk::kKeyRotationMarker, marker_exists);
        if (probe_ok && !marker_exists) {
            key_runtime_safe_.store(runtime_was_safe);
            ESP_LOGE(TAG, "key rotation journal was not persisted — private key left unchanged");
        } else {
            ESP_LOGE(TAG, "key rotation journal write outcome is ambiguous — signing remains disabled");
        }
        return tk::KeyRotationResult::NotCommitted;
    }

    bool generated = false;
    try {
        tk::SemGuard g(vehicle_mutex_);   // RAII: regenerate_key_native_() (crypto/NVS) can throw
        generated = regenerate_key_native_();
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "key generation threw (%s) — durable commit not confirmed", e.what());
    } catch (...) {
        ESP_LOGE(TAG, "key generation threw (unknown) — durable commit not confirmed");
    }
    // Key rotation is a transaction boundary.  The pinned tesla-ble implementation now
    // reports both crypto generation and the private-key NVS commit.  Do not destroy the
    // previous key's still-usable sessions unless that commit succeeded: on NVS-full the
    // previous firmware unpaired the device and returned HTTP success even though the new
    // key existed only in RAM.
    if (!generated) {
        // A failed nvs_commit is not proof that the new blob stayed uncommitted. tesla-ble may
        // restore the old RAM key while flash already contains the new one, so neither runtime
        // fingerprint can classify durable identity. Keep key_rotate (and, for /set_vin,
        // vin_txn) armed and require boot to reload the authoritative fingerprint.
        key_reload_required_.store(true);
        // Drop the cached fingerprint with it. The cache is a fast path for /status, seeded at
        // init() and refreshed after a COMMITTED rotation; holding it here would keep serving the
        // pre-rotation value while flash may already carry the new key — the one state in which
        // the cached answer is knowably unreliable. Clearing it sends key_fingerprint() back to
        // the storage-backed path, which reports whatever is durably there.
        {
            tk::MutexGuard cache_guard(cache_mutex_);
            key_fingerprint_cache_.clear();
        }
        ESP_LOGE(TAG, "key generation/persistence outcome is ambiguous — runtime key is untrusted; reboot required");
        invalidate_and_flush_(command_generation_.load());
        // Keep key_rotate armed. A reboot erases every potentially mismatched session before it
        // initializes the vehicle client, regardless of whether the failed commit left the old or new key.
        return tk::KeyRotationResult::CommitUnknown;
    }
    pairing_cleanup_pending_.store(true);
    {
        tk::MutexGuard cache_guard(cache_mutex_);
        key_fingerprint_cache_.clear();
    }
    try {
        std::string new_fp = compute_key_fingerprint_();
        tk::MutexGuard cache_guard(cache_mutex_);
        key_fingerprint_cache_ = std::move(new_fp);
    } catch (const std::exception& e) {
        ESP_LOGW(TAG, "key fingerprint refresh threw (%s) — leaving cache empty", e.what());
    } catch (...) {
        ESP_LOGW(TAG, "key fingerprint refresh threw (unknown) — leaving cache empty");
    }
    // Only an acquired NTP authority followed by a bounded time sample may stamp THIS key.
    // Failed/no stamp retires the previous key's date before the existing journal cleanup.
    if (storage_) {
        try {
            const bool authoritative = clock_is_authoritative();
            const time_t now = authoritative ? time(nullptr) : 0;
            const auto date = tk::stamp_or_retire_key_date(
                authoritative && tk::historical_date_valid(now, clock_plausibility_ceiling()),
                [&] { return storage_->save_str(tk::nvs_contract::kKeyCreated,
                                                 std::to_string((long long)now)); },
                [&] { return storage_->remove(tk::nvs_contract::kKeyCreated); });
            if (date == tk::KeyCreatedDateResult::Stamped) {
                key_created_untrusted_.store(false);
            } else if (date == tk::KeyCreatedDateResult::Untrusted) {
                key_created_untrusted_.store(true);
                ESP_LOGW(TAG, "previous key creation date could not be retired; journal remains armed");
            }
        } catch (const std::exception& e) {
            key_created_untrusted_.store(true);
            ESP_LOGW(TAG, "key creation date update threw (%s); journal remains armed", e.what());
        } catch (...) {
            key_created_untrusted_.store(true);
            ESP_LOGW(TAG, "key creation date update threw (unknown); journal remains armed");
        }
    }
    // A new key invalidates any existing pairing: the stored session belonged to the
    // previous key/whitelist entry, so a fresh enrolment + handshake is required.
    // Wipe the session and cached data so has_session() flips to false. The UI then offers
    // the automatic same-key enrollment flow after the identity transaction completes.
    bool cleanup_complete = false;
    try {
        cleanup_complete = finish_key_rotation_cleanup_();
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "key-rotation cleanup threw (%s) — journal remains armed", e.what());
    } catch (...) {
        ESP_LOGE(TAG, "key-rotation cleanup threw (unknown) — journal remains armed");
    }
    if (!cleanup_complete) {
        // regenerate_key() has already committed the NEW key at this point. Returning false
        // reports only that the now-obsolete sessions were not durably erased; it must not be
        // interpreted as permission to restore/use the previous identity. /set_vin consumes
        // this request-local CleanupPending enum while still bound to its staged journal.
        ESP_LOGE(TAG, "new key persisted, but pairing cleanup is incomplete");
        return tk::KeyRotationResult::CleanupPending;
    }
    ESP_LOGI(TAG, "new key generated");
    return tk::KeyRotationResult::Complete;
}

bool VehicleController::regenerate_key_native_() {
    if (!client_ || !storage_) return false;
    // The transaction itself is tk::regenerate_private_key() (logic/key_rotation.hpp), which the
    // real-library host harness runs too; this shell only binds NVS and reports the outcome.
    const tk::KeyRegenerationResult result = tk::regenerate_private_key(
        *client_, [this](const std::vector<uint8_t>& new_key) {
            return storage_->save(tk::nvs_contract::kPrivateKey, new_key);
        });
    switch (result) {
        case tk::KeyRegenerationResult::Committed:
            return true;
        case tk::KeyRegenerationResult::ExportExistingFailed:
            ESP_LOGE(TAG, "Failed to export existing private key - aborting re-key");
            break;
        case tk::KeyRegenerationResult::CreateFailed:
            ESP_LOGE(TAG, "Failed to create new private key");
            break;
        case tk::KeyRegenerationResult::ExportNewFailed:
            ESP_LOGE(TAG, "Failed to export new private key");
            break;
        case tk::KeyRegenerationResult::PersistFailed:
            ESP_LOGE(TAG, "Failed to persist new private key");
            break;
        case tk::KeyRegenerationResult::RollbackFailed:
            ESP_LOGE(TAG, "Failed to restore previous in-memory private key after regeneration failure");
            break;
    }
    return false;
}

bool VehicleController::finish_key_rotation_cleanup_() {
    if (!clear_session_and_cache_()) return false;
    if (!storage_) {
        ESP_LOGE(TAG, "pairing sessions erased, but key-rotation journal is still pending");
        return false;
    }
    // An old key's date must not be able to reappear after a reboot, so an untrusted key_created
    // is erased before the durable journal, and the marker LAST (tk::retire_key_rotation_journal,
    // covered by the host tests). If either erase fails, pairing_cleanup_pending_ keeps every
    // signer gated and the supervisor/next boot repeats the idempotent erases.
    const bool was_untrusted = key_created_untrusted_.load();
    bool date_untrusted = was_untrusted;
    const tk::KeyRotationJournalRetire retired =
        tk::retire_key_rotation_journal(*storage_, date_untrusted);
    if (was_untrusted && !date_untrusted) key_created_untrusted_.store(false);
    if (retired == tk::KeyRotationJournalRetire::DatePending) {
        ESP_LOGE(TAG, "key-rotation date cleanup still pending");
        return false;
    }
    if (retired == tk::KeyRotationJournalRetire::JournalPending) {
        ESP_LOGE(TAG, "pairing sessions erased, but key-rotation journal is still pending");
        return false;
    }
    pairing_cleanup_pending_.store(false);
    key_reload_required_.store(false);
    key_runtime_safe_.store(true);
    pairing_recovery_hint_.store(false);  // explicit key rotation resolved the volatile hint
    auth_fail_streak_.store(0);
    return true;
}

// Tear down the current pairing without touching the private key. Used by
// generate_key() (re-key) and reset_for_new_vehicle() (VIN change). Must NOT be
// called while holding vehicle_mutex_ (it takes it to reset the in-memory peers).
bool VehicleController::clear_session_and_cache_() {
    bool cleanup_ok = true;
    session_runtime_bits_.store(0, std::memory_order_release);
    // RAM sessions can remain valid after persistence failed and the link disconnected.
    // Identity cleanup must invalidate them even when no durable session or ready link exists.
    // Disconnect unconditionally to abort discovery and its delayed ready callback as well.
    if (ble_) ble_->disconnect();
    command_generation_.fetch_add(1);
    try {
        tk::SemGuard g(vehicle_mutex_);
        if (!g) {
            ESP_LOGE(TAG, "pairing in-memory reset unavailable — vehicle lock was not acquired");
            cleanup_ok = false;
        } else {
            retire_vcsec_contexts_();
            command_runner_.reset(/*reset_framer=*/false);
            request_framer_reset_();
            command_builders_.fill(nullptr);
            if (client_) {
                if (auto* p = client_->get_peer(UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY)) {
                    p->reset();
                }
                if (auto* p = client_->get_peer(UniversalMessage_Domain_DOMAIN_INFOTAINMENT)) {
                    p->reset();
                }
            }
        }
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "pairing in-memory reset threw (%s)", e.what());
        cleanup_ok = false;
    } catch (...) {
        ESP_LOGE(TAG, "pairing in-memory reset threw (unknown)");
        cleanup_ok = false;
    }

    // Erase the persisted sessions so has_session() is false until a fresh handshake.
    if (storage_) {
        // A failed erase leaves durable pairing evidence for the old key. The next boot can
        // still report the device as paired even if fresh authentication fails.
        const bool v = storage_->remove(tk::nvs_contract::kSessionVcsec);
        const bool i = storage_->remove(tk::nvs_contract::kSessionInfotainment);
        const bool p = storage_->remove(tk::nvs_contract::kPairedAt);  // re-pair re-stamps date
        if (!v || !i || !p) {
            ESP_LOGE(TAG, "session erase incomplete (vcsec=%d info=%d paired_at=%d) — "
                          "flash may still hold a stale session across the next boot",
                     (int)v, (int)i, (int)p);
            cleanup_ok = false;
        }
    } else {
        ESP_LOGE(TAG, "session erase unavailable — no storage adapter");
        cleanup_ok = false;
    }

    // Invalidate the identity epoch and discard any unconsumed pending telemetry snapshots so a
    // concurrent or delayed telemetry parse cannot revive defunct readings into active caches.
    identity_epoch_.fetch_add(1, std::memory_order_acq_rel);
    portENTER_CRITICAL(&telemetry_pending_mux_);
    telemetry_pending_mask_ = 0;
    telemetry_pending_charge_ = {};
    telemetry_pending_climate_ = {};
    telemetry_pending_drive_ = {};
    telemetry_pending_tires_ = {};
    telemetry_pending_closures_ = {};
    charging_amps_feedback_ = {};
    portEXIT_CRITICAL(&telemetry_pending_mux_);

    // Drop cached readings so /status and vehicle_data never serve old SOC/charge data
    // (or stale telemetry) from a defunct pairing. Under cache_mutex_ since the HTTP task
    // may be copying these concurrently.
    {
        tk::MutexGuard cache_guard(cache_mutex_);
        last_known_charge_   = {};
        last_known_status_   = {};
        last_known_climate_  = {};
        last_known_drive_    = {};
        last_known_tires_    = {};
        last_known_closures_ = {};
        last_contact_s_.store(0);    // no live data anymore → "asleep" card has nothing to show
        // Clear generation before ticks so lock-free readers observe generation 0 first.
        charge_state_generation_.store(0);
        last_charge_s_.store(0);
        last_climate_s_.store(0);
        climate_state_generation_.store(0);
        charge_cache_stale_reported_.store(false);
        last_reachable_s_.store(0);  // and no proven reachability → link_state() back to Unknown
        mark_vcsec_unknown_();  // forget the old pairing's debounced sleep run
    }
    ESP_LOGI(TAG, "pairing/session cleanup %s", cleanup_ok ? "complete" : "incomplete");
    return cleanup_ok;
}

VehicleController::NewVehicleResetResult VehicleController::reset_for_new_vehicle(
        const VinTransitionStager& stage) {
    NewVehicleResetResult result;
    tk::MutexGuard cmd_guard(command_mutex_);

    if (tk::vin_transition_recovery_blocks_staging(
            key_reload_required_.load(), pairing_cleanup_pending_.load())) {
        // CleanupPending belongs to the PREVIOUS rotation. Returning it from
        // generate_key_locked_ after staging would falsely classify this VIN request as having
        // committed a new key. Reject before its callback can write vin_txn or ConfigBlob.
        result.state = tk::VinTransitionApply::IdentityRecoveryPending;
        ESP_LOGE(TAG, "VIN transition refused — key identity recovery/cleanup is pending");
        return result;
    }

    // Bind the fingerprint and every following state transition to this exact request. The old
    // HTTP flow released the mutex between fingerprint capture and rotation, letting auto-rekey
    // change the durable key and causing the request to misclassify its own failure.
    bool key_present = false;
    const bool key_probe_ok = storage_ &&
                              storage_->probe_blob(tk::nvs_contract::kPrivateKey, key_present);
    if (key_probe_ok && key_present) result.previous_key_id = key_fingerprint();
    const bool identity_verified = tk::private_key_identity_verified(
        key_probe_ok, key_present, !result.previous_key_id.empty());
    if (!identity_verified) {
        ESP_LOGE(TAG, "VIN transition refused — existing key identity could not be verified");
        result.state = tk::decide_vin_transition_apply(
            false, false, tk::KeyRotationResult::NotCommitted);
        return result;
    }

    // This gate stays asserted until the mandatory reboot. Even a successful rotation leaves
    // this VehicleController instance bound to its old VIN, so no signing or automatic generation is valid
    // in the controller→HTTP journal hand-off window.
    vin_transition_pending_.store(true);
    bool staged = false;
    try {
        staged = stage && stage(result.previous_key_id);
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "VIN transition staging threw (%s)", e.what());
    } catch (...) {
        ESP_LOGE(TAG, "VIN transition staging threw (unknown)");
    }
    if (!staged) {
        result.state = tk::decide_vin_transition_apply(
            true, false, tk::KeyRotationResult::NotCommitted);
        return result;
    }

    tk::KeyRotationResult rotation = tk::KeyRotationResult::CommitUnknown;
    try {
        rotation = generate_key_locked_();
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "VIN transition key rotation threw (%s) — classifying as ambiguous", e.what());
    } catch (...) {
        ESP_LOGE(TAG, "VIN transition key rotation threw (unknown) — classifying as ambiguous");
    }
    result.state = tk::decide_vin_transition_apply(true, true, rotation);
    if (tk::key_rotation_committed(rotation)) {
        // The discovered BLE MAC belongs to the previous car; boot recovery can retry this via
        // vin_txn if the cross-namespace erase does not commit here.
        bool mac_removed = false;
        try {
            mac_removed = config_store_ &&
                          config_store_->remove(tk::nvs_contract::kBleMac);
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "old vehicle's BLE MAC cleanup threw (%s) — VIN journal remains armed", e.what());
        } catch (...) {
            ESP_LOGE(TAG, "old vehicle's BLE MAC cleanup threw (unknown) — VIN journal remains armed");
        }
        if (!mac_removed) {
            ESP_LOGE(TAG, "old vehicle's BLE MAC cleanup incomplete — VIN journal remains armed");
            result.state = tk::VinTransitionApply::RecoverCommittedIdentity;
        }
    }

    ESP_LOGI(TAG, "reset for new vehicle classified as %d", static_cast<int>(result.state));
    return result;
}

// Idle between two VCSEC health polls. The countdown the web UI shows and the wait it
// counts down come from the SAME constant here, so the row can never promise a retry at a
// time the loop doesn't actually retry. The wait is fixed even when a volatile recovery hint
// is set, so an inconclusive health result cannot create a tight probe loop.
//
// Deliberately leaves the deadline ARMED on the way out. Clearing it here (or, equivalently,
// just before the probe) opened a phase-less window: the probe runs through send_vcsec_,
// which takes command_mutex_ FIRST and blocks behind any in-flight evcc/manual command, and
// the round-trip that follows is unbounded too — with nothing armed the Bluetooth row lost
// its countdown and fell back to a bare label for all of it. An armed-but-expired deadline
// reports 0 s, which the UI reads as "retrying… right now" — exactly what is happening — and
// ensure_connected_ overrides it with the attempt's own countdown the moment the probe gets
// to run (Connecting outranks Waiting). The next call re-arms it for the next cycle, so from
// the first wait onward there is always exactly one phase to show.
void VehicleController::idle_until_next_health_poll_() {
    constexpr uint32_t kIdleMs = 30000;
    constexpr uint32_t kStepMs = 500;
    retry_deadline_.store(deadline_in_(kIdleMs));
    for (uint32_t w = 0; w < kIdleMs / kStepMs; w++) vTaskDelay(pdMS_TO_TICKS(kStepMs));
}

bool VehicleController::health_probe_(int timeout_ms) {
    // A plaintext VCSEC GET_STATUS is a non-waking health probe. Its result can update the
    // volatile recovery hint, but cannot prove that a key was deleted or authorize identity
    // replacement. A successful response clears only the hint; plaintext VehicleStatus can
    // also complete this request and does not prove that the stored session remains usable.
    // VCSEC GET_STATUS bypasses Infotainment wake-policy decisions; neither NoWakeFail nor
    // NoWakeSkip adds a wake or suppresses this VCSEC sleep/status sampling.
    return send_vcsec_("VCSEC Health Poll", +[](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
        return c->build_vcsec_information_request_message(
            VCSEC_InformationRequestType_INFORMATION_REQUEST_TYPE_GET_STATUS, b, l);
    }, WakePolicy::NoWakeFail, timeout_ms, tk::ConnectOrigin::Background,
       /*auth_fail_is_health_probe=*/true,
       tk::CompletionTimeoutPolicy::BackgroundHealth, false,
       tk::CommandEffect::ReadOnly, tk::VcsecReplyKind::Status);
}

time_t VehicleController::key_created_at() {
    if (!storage_ || key_created_untrusted_.load()) return 0;
    std::string text;
    int64_t seconds = 0;
    if (!storage_->load_str(tk::nvs_contract::kKeyCreated, text) ||
        !tk::clock_parse_date(text, clock_plausibility_ceiling(), seconds)) return 0;
    // Old plausible records have no stored provenance; do not rewrite or infer their source.
    return static_cast<time_t>(seconds);
}

time_t VehicleController::paired_at() {
    if (!storage_ || !has_session()) return 0;
    std::string text;
    int64_t seconds = 0;
    const tk::NvsStringLoadState state =
        storage_->load_str_state(tk::nvs_contract::kPairedAt, text);
    if (state == tk::NvsStringLoadState::Error) {
        // Distinguish a transient NVS read/OOM failure from an absent key so a valid stored
        // timestamp is never overwritten with the current wall clock.
        return 0;
    }
    if (state == tk::NvsStringLoadState::Present) {
        if (tk::clock_parse_date(text, clock_plausibility_ceiling(), seconds))
            return static_cast<time_t>(seconds);
        return 0;
    }
    // First status observation of a stored session at NTP time, not the Tesla pairing event.
    // Acquire authority BEFORE sampling time: the reverse ordering could persist a browser
    // sample taken just before the first NTP commit. Storage is outside the clock gate.
    if (!clock_is_authoritative()) return 0;
    const time_t now = time(nullptr);
    if (!tk::historical_date_valid(now, clock_plausibility_ceiling())) return 0;
    if (!storage_->save_str(tk::nvs_contract::kPairedAt, std::to_string((long long)now)))
        ESP_LOGW(TAG, "session first-observed date not confirmed; a later status may retry");
    return now;
}

bool VehicleController::has_key() {
    // Existence probe only — never read the key blob into a vector just to test presence.
    return storage_ && storage_->blob_exists(tk::nvs_contract::kPrivateKey);
}

bool VehicleController::has_session() {
    // Existence probe only — see has_key(). The adapter caches this declared session key after
    // the first successful probe and updates it on save/remove, so repeated status sampling
    // and the 50 ms vehicle loop avoid repeated NVS reads.
    return storage_ && storage_->blob_exists(tk::nvs_contract::kSessionVcsec);
}

__attribute__((noinline)) std::string VehicleController::compute_key_fingerprint_() {
    if (!storage_) return "";
    std::vector<uint8_t> pem;
    SecureByteWipe pem_wipe{pem};
    if (!storage_->load(tk::nvs_contract::kPrivateKey, pem) || pem.empty()) return "";
    // mbedtls expects the PEM buffer to be NUL-terminated and the length to include it.
    // Ensure pem capacity is reserved (pem.reserve(kPemSize)) before pem.push_back('\0')
    // so reallocation does not orphan an unwiped memory block.
    if (pem.back() != '\0') {
        std::vector<uint8_t> padded;
        SecureByteWipe padded_wipe{padded};
        padded.reserve(pem.size() + 1);
        padded.assign(pem.begin(), pem.end());
        pem_wipe.wipe();
        pem = std::move(padded);
        pem.push_back('\0');
    }

    // Mbed TLS 4 keeps PK only for encodings: the parsed key moves into a short-lived volatile
    // PSA key, whose export is the uncompressed P-256 point (0x04 || X || Y) that tesla-ble's
    // generate_key_id() hashes too. ESP-IDF initialises PSA Crypto during startup.
    struct PkContextGuard {
        mbedtls_pk_context ctx;
        PkContextGuard() noexcept { mbedtls_pk_init(&ctx); }
        ~PkContextGuard() noexcept { mbedtls_pk_free(&ctx); }
        PkContextGuard(const PkContextGuard&) = delete;
        PkContextGuard& operator=(const PkContextGuard&) = delete;
    } pk_guard;
    struct PsaKeyIdGuard {
        mbedtls_svc_key_id_t id = MBEDTLS_SVC_KEY_ID_INIT;
        PsaKeyIdGuard() noexcept = default;
        ~PsaKeyIdGuard() noexcept { psa_destroy_key(id); } // PSA_SUCCESS no-op for the null id
        PsaKeyIdGuard(const PsaKeyIdGuard&) = delete;
        PsaKeyIdGuard& operator=(const PsaKeyIdGuard&) = delete;
    } key_guard;
    std::string fp;

    if (mbedtls_pk_parse_key(&pk_guard.ctx, pem.data(), pem.size(), nullptr, 0) == 0) {
        struct PsaAttributesGuard {
            psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
            PsaAttributesGuard() noexcept = default;
            ~PsaAttributesGuard() noexcept { psa_reset_key_attributes(&attrs); }
            PsaAttributesGuard(const PsaAttributesGuard&) = delete;
            PsaAttributesGuard& operator=(const PsaAttributesGuard&) = delete;
        } attributes_guard;
        if (mbedtls_pk_get_psa_attributes(&pk_guard.ctx, PSA_KEY_USAGE_DERIVE,
                                          &attributes_guard.attrs) == 0 &&
            psa_get_key_type(&attributes_guard.attrs) ==
                PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1) &&
            psa_get_key_bits(&attributes_guard.attrs) == 256 &&
            mbedtls_pk_import_into_psa(&pk_guard.ctx, &attributes_guard.attrs, &key_guard.id) == 0) {
            uint8_t pub[65];
            size_t  publen = 0;
            if (psa_export_public_key(key_guard.id, pub, sizeof(pub), &publen) == PSA_SUCCESS) {
                // Tesla key id = first 4 bytes of SHA-1 over the uncompressed public point.
                uint8_t sha[20];
                size_t  shalen = 0;
                if (psa_hash_compute(PSA_ALG_SHA_1, pub, publen, sha, sizeof(sha), &shalen) ==
                        PSA_SUCCESS &&
                    shalen == sizeof(sha)) {
                    const auto formatted = tk::key_fingerprint_text(sha, sizeof(sha));
                    fp = formatted.data();
                }
            }
        }
    }

    return fp;
}

std::string VehicleController::key_fingerprint() {
    {
        tk::MutexGuard cache_guard(cache_mutex_);
        if (!key_fingerprint_cache_.empty()) return key_fingerprint_cache_;
    }
    if (!storage_ || !storage_->blob_exists(tk::nvs_contract::kPrivateKey)) {
        return "";
    }
    std::string fp = compute_key_fingerprint_();
    if (!fp.empty()) {
        tk::MutexGuard cache_guard(cache_mutex_);
        key_fingerprint_cache_ = fp;
    }
    return fp;
}

// Keep the string-bearing status result out of the long-lived supervisor frame.
__attribute__((noinline))
bool VehicleController::poll_existing_key_() {
    if (pairing_recovery_hint_.load(std::memory_order_acquire) &&
        !invalidate_vcsec_ram_session_()) {
        return false;
    }
    VehicleStatusResult status;
    return get_vehicle_status(status, tk::ConnectOrigin::Background, 6000);
}

tk::AutoEnrollmentSession VehicleController::enrollment_session_snapshot_(TickType_t wait_ticks) {
    tk::AutoEnrollmentSession snapshot;
    snapshot.storage_readable = storage_ &&
        storage_->probe_blob(tk::nvs_contract::kSessionVcsec, snapshot.stored);
    // Storage I/O above, then a bounded POD snapshot only. Missing ownership/client/peer is
    // unknown, never confirmed absence. No library validators that can log under this lock.
    tk::SemGuard vehicle_guard(vehicle_mutex_, wait_ticks);
    if (!vehicle_guard || !client_) return snapshot;
    const auto runtime = runtime_session_observation_locked_(UniversalMessage_Domain_DOMAIN_VEHICLE_SECURITY);
    snapshot.runtime_readable = runtime.known;
    snapshot.runtime_ready = runtime.usable;
    return snapshot;
}

bool VehicleController::enroll_existing_key_(int timeout_ms) {
    OtaIdentityMutationGuard identity_guard(tk::IdentityMutationEntry::AutomaticEnrollment);
    if (!identity_guard) return false;
    if (!tk::runtime_admission_vehicle_ready()) return false;
    if (timeout_ms <= 0) return false;
    const uint32_t deadline = deadline_in_(static_cast<uint32_t>(timeout_ms));
    tk::SemGuard cmd_guard(command_mutex_, ticks_until_(deadline));
    if (!cmd_guard) {
        ESP_LOGD(TAG, "pair deadline exhausted waiting for another request");
        return false;
    }
    // Check only after taking command_mutex_: a concurrent generate_key() may have changed the
    // identity while this caller waited. Tri-state probes must confirm the stored key and session;
    // command_identity_ready_ proves this Vehicle uses it and cleanup is complete.
    bool key_present = false;
    const bool key_probe_ok = storage_ && storage_->probe_blob(tk::nvs_contract::kPrivateKey, key_present);
    const auto session = enrollment_session_snapshot_(
        std::min<TickType_t>(ticks_until_(deadline), pdMS_TO_TICKS(50)));
    if (!tk::runtime_admission_vehicle_ready() || !has_plausible_vin() ||
        !key_probe_ok || !key_present || !command_identity_ready_() ||
        !tk::auto_enrollment_needed(session, pairing_recovery_hint_.load())) {
        ESP_LOGD(TAG, "automatic enrollment deferred — identity/session admission changed");
        return false;
    }
    tk::InFlightGuard inflight(cmd_in_flight_);

    // This firmware only ever enrolls a Charging Manager key (charging + wake),
    // never an owner key — its sole purpose is the evcc BLE integration. Limiting
    // the role keeps the device's stored key from granting full vehicle access.
    const Keys_Role role = Keys_Role_ROLE_CHARGING_MANAGER;

    CommandOutcome outcome = send_vcsec_locked_(
        "Whitelist Add Key",
        [role](TeslaBLE::Client* c, uint8_t* b, size_t* l) {
            return c->build_white_list_message(
                role, VCSEC_KeyFormFactor_KEY_FORM_FACTOR_CLOUD_KEY, b, l);
        },
        WakePolicy::NoWakeFail, deadline, tk::ConnectOrigin::Background,
        /*auth_fail_is_health_probe=*/false,
        tk::CompletionTimeoutPolicy::ExpectedSilent,
        true /* completes_on_transmit: the vehicle does not acknowledge Whitelist Add */,
        0 /* max_retries: a partial BLE write may already have reached the vehicle */);

    if (!outcome.completed && !outcome.error.empty()) {
        ESP_LOGD(TAG, "Whitelist Add transmission was not confirmed: %s", outcome.error.c_str());
    } else if (!outcome.completed) {
        ESP_LOGD(TAG, "Whitelist Add was not confirmed as transmitted");
    } else if (!outcome.success) {
        ESP_LOGD(TAG, "Whitelist Add transmission failed: %s",
                 outcome.error.empty() ? "vehicle returned failure" : outcome.error.c_str());
    } else {
        ESP_LOGD(TAG, "Whitelist Add transmitted; vehicle approval remains unconfirmed");
    }
    return outcome.completed && outcome.success;
}
