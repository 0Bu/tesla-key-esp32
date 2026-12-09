#include "stack_watch.hpp"
#include "ble_client.hpp"
#include "diag_log.hpp"
#include "rtos_guard.hpp"
#include "logic/connect_outcome.hpp"
#include "runtime_fault_log.hpp"
#include <esp_log.h>
#include <esp_timer.h>
#include "sdkconfig.h"
#include <array>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <exception>

#include "freertos/task.h"

#include "host/ble_hs.h"
#include "host/ble_uuid.h"
#include <vin_utils.h>

// These BLE headers re-introduce NimBLE's min()/max() macros (see ble_client.hpp);
// drop them again before the std::min use further down.
#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif

static const char* TAG = "ble_client";

// Singleton storage
static BleClient* g_instance = nullptr;
BleClient* ble_client_instance() { return g_instance; }
bool ble_host_synced() noexcept {
    BleClient* instance = g_instance;
    return instance && instance->host_synced();
}
std::uint32_t ble_host_reset_count() noexcept {
    BleClient* instance = g_instance;
    return instance ? instance->host_reset_count() : 0;
}

// ─── Static NimBLE callbacks ─────────────────────────────────────────────────

static void nimble_host_task(void*) {
    tk::stack_watch_sample(tk::StackWatch::NimbleHost); // current task at entry
    tk::StackWatchScope f135_task_exit(tk::StackWatch::NimbleHost);

    nimble_port_run();
    tk::stack_watch_sample(tk::StackWatch::NimbleHost); // SDK deinit can self-delete without unwind
    nimble_port_freertos_deinit();
}

static void on_sync_cb() {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::NimbleHost);

    try {
        if (g_instance) g_instance->on_sync();
    } catch (...) {
        if (g_instance) g_instance->report_callback_fault(false, "sync");
    }
}

static void on_reset_cb(int reason) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::NimbleHost);

    // Required host-down/sticky reset publication precedes fallible diagnostics.
    try {
        if (g_instance) g_instance->on_reset();
    } catch (...) {
        if (g_instance) g_instance->report_callback_fault(false, "reset");
    }
    try {
        ESP_LOGW(TAG, "NimBLE host reset, reason=%d", reason);
    } catch (...) {
        if (g_instance) g_instance->report_callback_fault(false, "reset diagnostic");
    }
}

static int gap_event_cb(ble_gap_event* event, void* arg) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::NimbleHost);

    auto* client = static_cast<BleClient*>(arg);
    return client->on_gap_event(event);
}

static int svc_disc_cb(uint16_t conn_handle, const ble_gatt_error* error,
                       const ble_gatt_svc* svc, void* arg) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::NimbleHost);

    // The callback argument is an opaque connection-generation token, not an object pointer.
    // BleClient is already a singleton in this adapter; carrying the token through each async
    // GATT procedure lets a delayed callback be rejected even when NimBLE rapidly reuses the
    // same 16-bit connection handle for a replacement link.
    auto* client = ble_client_instance();
    if (!client) return 0;
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    return client->on_svc_disc(conn_handle, generation, error, svc);
}

static int chr_disc_cb(uint16_t conn_handle, const ble_gatt_error* error,
                       const ble_gatt_chr* chr, void* arg) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::NimbleHost);

    auto* client = ble_client_instance();
    if (!client) return 0;
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    return client->on_chr_disc(conn_handle, generation, error, chr);
}

static int dsc_disc_cb(uint16_t conn_handle, const ble_gatt_error* error,
                       uint16_t chr_val_handle, const ble_gatt_dsc* dsc, void* arg) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::NimbleHost);

    auto* client = ble_client_instance();
    if (!client) return 0;
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    return client->on_dsc_disc(conn_handle, error, chr_val_handle, dsc, generation);
}

static int subscribe_write_cb(uint16_t conn_handle, const ble_gatt_error* error,
                              ble_gatt_attr*, void* arg) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::NimbleHost);

    auto* client = ble_client_instance();
    if (!client) return 0;
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    return client->on_subscribe_write(conn_handle, error, generation);
}

static int mtu_exchange_cb(uint16_t conn_handle, const ble_gatt_error* error, uint16_t mtu,
                           void* arg) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::NimbleHost);

    auto* client = ble_client_instance();
    if (!client) return 0;
    const uint32_t generation = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
    return client->on_mtu_exchange(conn_handle, error, mtu, generation);
}

// ─── BleClient ───────────────────────────────────────────────────────────────

static void scan_timeout_cb(void* arg) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::BleScanTimer);

    try {
        static_cast<BleClient*>(arg)->on_scan_timeout();
    } catch (...) {
        static_cast<BleClient*>(arg)->report_callback_fault(true, "scan timeout");
    }
}

void BleClient::report_callback_fault(bool timer_context, const char* site) noexcept {
    try {
        auto& faults = timer_context ? timer_callback_faults_ : host_callback_faults_;
        tk::report_iteration_fault(faults,
            static_cast<std::uint64_t>(esp_timer_get_time()) / 1000u,
            [site](std::uint32_t suppressed) {
                ESP_LOGW(TAG, "BLE %s callback failed (suppressed=%u)", site,
                         static_cast<unsigned>(suppressed));
            });
    } catch (...) {}
}

BleClient::BleClient() {
    g_instance = this;
    write_mutex_  = xSemaphoreCreateMutex();
    scan_mutex_   = xSemaphoreCreateMutex();
    client_mutex_ = xSemaphoreCreateMutex();
    intent_mutex_ = xSemaphoreCreateMutex();
    esp_timer_create_args_t ta{};
    ta.callback = scan_timeout_cb;
    ta.arg      = this;
    ta.name     = "ble_scan";
    if (esp_timer_create(&ta, &scan_timer_) != ESP_OK) {
        ESP_LOGE(TAG, "failed to create BLE scan timer");
        scan_timer_ = nullptr;
    }
}

void BleClient::set_target_vin(const std::string& vin) {
    target_name_.fill('\0');
    if (vin.empty()) return;
    // Startup-only allocation, before NimBLE is admitted. Host callbacks consume only the fixed
    // result below and never call tesla-ble's allocating VIN-name helper.
    const std::string name = TeslaBLE::get_vin_advertisement_name(vin);
    if (name.size() != target_name_.size() - 1) return;
    std::memcpy(target_name_.data(), name.data(), name.size());
}

// Start or extend a time-limited discovery scan (lists nearby Teslas, does not connect).
bool BleClient::start_discovery(int ms) {
    if (ms <= 0 || !intent_mutex_ || !scan_timer_) return false;
    tk::SemGuard intent(intent_mutex_);
    if (!intent) return false;
    // A command-owned scan keeps want_connect asserted until CCCD-ready. A manual /scan must
    // never consume that intent or turn its unbounded connect scan into a timed listing scan.
    if (!tk::ble::manual_discovery_may_start(disconnecting_.load(), want_connect_.load(),
                                             has_gap_link_(), connecting_.load())) return false;
    // Manual discovery does not own want_connect_ and therefore never writes it. connect() uses
    // the same mutex; if it arrives after this decision, its fresh intent survives the timer.
    if (!scanning_.load() && !start_scan_locked_()) return false;
    // Sample now_us BEFORE arming the timer so its real expiration time is strictly >= deadline_us.
    // Publish the new deadline before stopping/re-arming scan_timer_ so a contended stale
    // on_scan_timeout() will not arm a competing 10 ms retry.
    const int64_t now_us = esp_timer_get_time();
    const int64_t duration_us = static_cast<int64_t>(ms) * 1000;
    discovery_deadline_us_.store(now_us + duration_us);
    const esp_err_t stop_err = esp_timer_stop(scan_timer_);
    if (stop_err != ESP_OK && stop_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGD(TAG, "discovery scan timer stop failed (%d)", (int)stop_err);
    }
    esp_err_t start_err = esp_timer_start_once(scan_timer_, duration_us);
    if (start_err == ESP_ERR_INVALID_STATE) {
        // Close the sub-microsecond window where a stale callback re-armed the 10 ms retry
        // right before discovery_deadline_us_ was updated.
        (void)esp_timer_stop(scan_timer_);
        start_err = esp_timer_start_once(scan_timer_, duration_us);
    }
    if (start_err != ESP_OK) {
        ESP_LOGD(TAG, "discovery scan timer start failed (%d) — canceling scan", (int)start_err);
        discovery_deadline_us_.store(0);
        if (!cancel_scan_locked_()) {
            cancel_scan_pending_.store(true);
        }
        return false;
    }
    cancel_scan_pending_.store(false);
    ESP_LOGD(TAG, "discovery scan started for %d ms", ms);
    return true;
}

void BleClient::on_scan_timeout() {
    if (!intent_mutex_) return;
    tk::SemGuard intent(intent_mutex_, 0);
    if (!intent) {
        // The timer-service callback must not wait behind a task. Retry via the timer without
        // mutating cancel_scan_pending_ outside intent_mutex_: if start_discovery() already
        // published a future deadline or re-armed scan_timer_, do not arm a competing 10 ms retry.
        if (tk::ble::manual_discovery_deadline_pending(
                discovery_deadline_us_.load(), esp_timer_get_time())) {
            return;
        }
        const esp_err_t retry_err = scan_timer_ ? esp_timer_start_once(scan_timer_, 10 * 1000)
                                                : ESP_ERR_INVALID_STATE;
        if (retry_err != ESP_OK && retry_err != ESP_ERR_INVALID_STATE) {
            cancel_scan_pending_.store(true);
        }
        return;
    }
    const int64_t deadline_us = discovery_deadline_us_.load();
    const int64_t now_us = esp_timer_get_time();
    if (tk::ble::manual_discovery_deadline_pending(deadline_us, now_us)) {
        // A stale callback already dequeued by esp_timer raced a start_discovery() extension.
        // If the new timer is armed, esp_timer_start_once returns ESP_ERR_INVALID_STATE and leaves
        // it untouched; if not armed, re-arm for the remaining window so the scan still terminates.
        if (scan_timer_) {
            const int64_t remaining_us = deadline_us - now_us;
            (void)esp_timer_start_once(scan_timer_, remaining_us > 0 ? remaining_us : 1);
        }
        return;
    }
    // Only end a pure discovery scan — never abort an in-flight connect attempt.
    if (tk::ble::manual_discovery_timeout_may_cancel(
            scanning_.load(), want_connect_.load(), connecting_.load(), has_gap_link_(),
            deadline_us, now_us)) {
        if (cancel_scan_locked_()) {
            cancel_scan_pending_.store(false);
            ESP_LOGD(TAG, "discovery scan window ended");
        } else {
            // Transient cancel error leaves the BLE_HS_FOREVER scan active; keep retrying via
            // both the timer (covers no-VIN / idle boards) and service_pending().
            cancel_scan_pending_.store(true);
            if (scan_timer_) (void)esp_timer_start_once(scan_timer_, 100 * 1000);
        }
    } else {
        discovery_deadline_us_.store(0);
        cancel_scan_pending_.store(false);
    }
}

bool BleClient::start() {
    if (!write_mutex_ || !scan_mutex_ || !client_mutex_ || !intent_mutex_ || !scan_timer_) {
        ESP_LOGE(TAG, "BLE resource allocation failed");
        return false;
    }
    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        // ESSENTIAL: with no NimBLE host there is no BLE proxy. Report failure so app_main can
        // halt boot rather than run a controller that can never connect (issue #204).
        ESP_LOGE(TAG, "nimble_port_init failed: %d", (int)err);
        return false;
    }

    ble_hs_cfg.sync_cb  = on_sync_cb;
    ble_hs_cfg.reset_cb = on_reset_cb;

    if (!start_gate_.begin()) {
        ESP_LOGE(TAG, "NimBLE start acknowledgement gate is not idle");
        return false;
    }

    // The ATT MTU this client offers when it starts the exchange after the CCCD subscription
    // (on_subscribe_write). Without a GATT server it cannot accept a vehicle-initiated exchange.
    // The offer bounds the largest notification (MTU - 3), which must fit the fixed RX slot and
    // deferred-queue cell; a larger one would trip the fail-closed slot guard on every connection.
    static_assert(CONFIG_BT_NIMBLE_ATT_PREFERRED_MTU == tk::kBleMaxWritePayload + 3,
                  "preferred ATT MTU must match the 244-byte RX slot");
    ble_att_set_preferred_mtu(static_cast<uint16_t>(tk::kBleMaxWritePayload + 3));

    // This device is BLE *central only* (it scans, connects, writes, subscribes).
    // It never advertises or exposes a GATT server, so the GAP/GATT *server*
    // services (ble_svc_gap/ble_svc_gatt) and the local device name are
    // intentionally not initialised. ESP-IDF 5.5 no longer compiles those
    // service sources when the peripheral role is disabled, so referencing them
    // would fail to link.

    // ESP-IDF's wrapper (v5.5, unchanged in v6.1) ignores the hidden xTaskCreatePinnedToCore()
    // result and returns void.
    // Therefore the wrapper returning is not an essential-service success signal. Wait for the
    // host's real sync callback, with a bounded boot delay; a missing host task otherwise lets
    // app_main publish RuntimeAdmission::Ready and later spend OTA rollback on a partial image.
    nimble_port_freertos_init(nimble_host_task);
    constexpr TickType_t kSyncTimeout = pdMS_TO_TICKS(5000);
    constexpr TickType_t kPoll = pdMS_TO_TICKS(10);
    const TickType_t started = xTaskGetTickCount();
    for (;;) {
        switch (start_gate_.action()) {
            case tk::NimbleStartAction::Ready:
                return true;
            case tk::NimbleStartAction::Fail:
                return false;
            case tk::NimbleStartAction::Wait:
                break;
        }
        if (xTaskGetTickCount() - started >= kSyncTimeout) {
            if (start_gate_.mark_timed_out()) {
                ESP_LOGE(TAG, "NimBLE host did not acknowledge sync within 5000 ms");
                return false;
            }
            // A callback won the exact deadline race; consume its terminal state instead of
            // overwriting it with timeout.
            continue;
        }
        vTaskDelay(kPoll);
    }
}

void BleClient::on_sync() {
    host_synced_ = true;
    const bool admitted = start_gate_.acknowledge_sync();
    if (!admitted && start_gate_.state() == tk::NimbleStartState::TimedOut) {
        ESP_LOGW(TAG, "NimBLE synced after the boot acknowledgement timeout; runtime stays closed");
    }
    ESP_LOGI(TAG, "NimBLE synced");
    if (want_connect_.load()) ensure_scanning_(0);
    // Idle: radio quiet. Discovery scanning is started manually for a limited window
    // (start_discovery), and a connect scan is started on demand by connect().
}

void BleClient::on_reset() {
    // Sticky boot evidence for the OTA health gate. Saturate instead of wrapping: even though
    // UINT32_MAX resets in one boot are physically implausible, wrapping to zero would turn a
    // fail-closed predicate back into an allow after enough fault callbacks.
    std::uint32_t resets = host_reset_count_.load(std::memory_order_acquire);
    while (resets != UINT32_MAX &&
           !host_reset_count_.compare_exchange_weak(
               resets, resets + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
    }
    uint32_t published_generation = 0;
    {
        // Host-reset publication is fail-closed and must never wedge the NimBLE host behind a
        // task-owned lifecycle transaction. If contended, cancel the old intent rather than
        // guessing that a multi-step task mutation is safe to preserve. link_mux_ serializes
        // handle/generation retirement against concurrent zombie-handle cleanup in service_pending().
        tk::SemGuard intent(intent_mutex_, 0);
        if (!intent) want_connect_.store(false);
        const tk::ble::ConnectLifecycle lifecycle =
            tk::ble::connect_lifecycle_after_host_reset(want_connect_.load());
        portENTER_CRITICAL(&link_mux_);
        disconnecting_.store(true);
        // Odd generation means "handles changing". Publish that before any other host-reset
        // bookkeeping so a command task cannot snapshot the old handles as a new stable link.
        connection_generation_.fetch_add(1);
        // Host went down; ble_gap_* calls are unsafe again until it re-syncs.
        host_synced_ = false;
        scanning_    = false;
        connecting_.store(lifecycle.connecting);
        connect_started_us_.store(0);
        cancel_connect_pending_.store(false);
        cancel_scan_pending_.store(false);
        discovery_deadline_us_.store(0);
        terminate_enotconn_streak_.store(0);
        last_scan_err_rc_.store(0);
        last_scan_err_log_us_.store(0);
        conn_handle_.store(BLE_HS_CONN_HANDLE_NONE);
        pending_terminate_handle_.store(BLE_HS_CONN_HANDLE_NONE);
        write_handle_.store(0);
        ready_generation_.store(tk::ble::kNoReadyGeneration);
        write_payload_size_.store(tk::kBleDefaultWritePayload);
        notify_val_handle_.store(0);
        cccd_handle_.store(0);
        conn_rssi_valid_.store(false);
        disconnecting_.store(false);
        published_generation = connection_generation_.fetch_add(1) + 1;  // even: stable
        portEXIT_CRITICAL(&link_mux_);
    }
    if (on_connected_) {
        (void)on_connected_(connected_context_, false, BLE_HS_CONN_HANDLE_NONE,
                            published_generation);
    }
}

bool BleClient::start_scan_locked_() {
    // intent_mutex_ is the linearization point for both callers and cancel paths. In particular,
    // two concurrent connect()/manual-discovery requests cannot both observe scanning=false and
    // race two ble_gap_disc() calls.
    const bool was_running = scanning_.load();
    if (was_running) return true;
    // The NimBLE host must have synced before any ble_gap_* call; before that the call
    // dereferences uninitialised host state — a benign error on ESP-IDF 5.4 but a
    // LoadProhibited crash on 5.5. Skip silently: ensure_scanning_() is retried by
    // auto_pair / loop / connect, so the scan starts as soon as the host is up.
    if (!host_synced_ || disconnecting_.load()) return false;
    ble_gap_disc_params params{};
    params.passive         = 0;
    // No duplicate filtering: we want repeated adverts so the listed RSSI stays fresh.
    params.filter_duplicates = 0;
    params.itvl            = 0x0010; // 10ms
    params.window          = 0x0010;

    int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER,
                           &params, gap_event_cb, this);
    const tk::ble::ScanStartResult result =
        rc == 0 ? tk::ble::ScanStartResult::Started
                : (rc == BLE_HS_EALREADY ? tk::ble::ScanStartResult::AlreadyRunning
                                         : tk::ble::ScanStartResult::Failed);
    const bool running = tk::ble::scan_running_after_start(was_running, result);
    scanning_.store(running);
    if (result == tk::ble::ScanStartResult::Failed) {
        if (rc == BLE_HS_EBUSY) {
            cancel_connect_pending_.store(true);
        }
        const int64_t now_us = esp_timer_get_time();
        if (tk::ble::scan_error_log_due(rc, last_scan_err_rc_.load(),
                                        last_scan_err_log_us_.load(), now_us)) {
            last_scan_err_rc_.store(rc);
            last_scan_err_log_us_.store(now_us);
            ESP_LOGW(TAG, "BLE scan start failed (rc=%d)", rc);
        } else {
            ESP_LOGD(TAG, "scan start failed: %d", rc);
        }
    } else if (result == tk::ble::ScanStartResult::Started) {
        cancel_scan_pending_.store(false);
        last_scan_err_rc_.store(0);
        ESP_LOGD(TAG, "scanning for Tesla BLE...");
    } else {
        // EALREADY is not a failure: NimBLE returns it only when discovery is already active.
        // Publishing true repairs a stale local snapshot instead of orphaning the live scan.
        cancel_scan_pending_.store(false);
        last_scan_err_rc_.store(0);
        ESP_LOGD(TAG, "Tesla BLE scan already active");
    }
    return running;
}

bool BleClient::cancel_scan_locked_() {
    const bool was_running = scanning_.load();
    if (!was_running) return true;

    const int rc = ble_gap_disc_cancel();
    const tk::ble::ScanCancelResult result =
        rc == 0 ? tk::ble::ScanCancelResult::Canceled
                : (rc == BLE_HS_EALREADY ? tk::ble::ScanCancelResult::AlreadyStopped
                                         : tk::ble::ScanCancelResult::Failed);
    const bool running = tk::ble::scan_running_after_cancel(was_running, result);
    scanning_.store(running);
    if (!running) {
        discovery_deadline_us_.store(0);
    } else if (result == tk::ble::ScanCancelResult::Failed) {
        // Unexpected host errors do not prove that the controller stopped scanning. Preserve the
        // published state so a later timeout/deadline/connect attempt can retry cancellation.
        ESP_LOGD(TAG, "scan cancel failed: %d", rc);
    }
    return !running;
}

bool BleClient::cancel_connect_locked_() {
    const bool was_connecting = connecting_.load();
    const int rc = ble_gap_conn_cancel();
    const tk::ble::ConnectCancelResult result =
        rc == 0 ? tk::ble::ConnectCancelResult::Canceled
                : ((rc == BLE_HS_EALREADY || rc == BLE_HS_ENOTCONN)
                       ? tk::ble::ConnectCancelResult::AlreadyStopped
                       : tk::ble::ConnectCancelResult::Failed);
    connecting_.store(tk::ble::connecting_after_cancel(was_connecting, result));
    if (!connecting_.load()) {
        connect_started_us_.store(0);
        cancel_connect_pending_.store(false);
    } else if (!cancel_connect_pending_.exchange(true)) {
        ESP_LOGW(TAG, "BLE connect cancel failed (rc=%d)", rc);
    } else {
        ESP_LOGD(TAG, "BLE connect cancel failed (rc=%d)", rc);
    }
    return !connecting_.load();
}

// Start a discovery scan if we are idle (not connected and not mid-connect).
void BleClient::ensure_scanning_(TickType_t timeout) {
    if (!intent_mutex_) return;
    tk::SemGuard intent(intent_mutex_, timeout);
    if (!intent) {
        scan_pending_.store(true);
        return;
    }
    ensure_scanning_locked_();
}

void BleClient::service_pending() {
    const uint16_t orphan = pending_terminate_handle_.load();
    if (orphan != BLE_HS_CONN_HANDLE_NONE) {
        const int rc = ble_gap_terminate(orphan, BLE_ERR_REM_USER_CONN_TERM);
        if (rc == 0 || rc == BLE_HS_ENOTCONN || rc == BLE_HS_EALREADY) {
            uint16_t expected = orphan;
            pending_terminate_handle_.compare_exchange_strong(expected, BLE_HS_CONN_HANDLE_NONE);
        }
    }
    const uint32_t pending = terminate_pending_generation_.exchange(tk::ble::kNoReadyGeneration);
    if (pending != tk::ble::kNoReadyGeneration) terminate_published_link_(pending);
    if (disconnecting_.load() && conn_handle_.load() != BLE_HS_CONN_HANDLE_NONE &&
        tk::ble::zombie_terminate_should_retire(terminate_enotconn_streak_.load())) {
        bool retired = false;
        uint32_t retired_generation = 0;
        {
            tk::SemGuard intent(intent_mutex_, 0);
            if (intent) {
                portENTER_CRITICAL(&link_mux_);
                const uint32_t generation = connection_generation_.load();
                if (disconnecting_.load() && !(generation & 1U) &&
                    conn_handle_.load() != BLE_HS_CONN_HANDLE_NONE &&
                    tk::ble::zombie_terminate_should_retire(terminate_enotconn_streak_.load())) {
                    connection_generation_.fetch_add(1);
                    conn_handle_.store(BLE_HS_CONN_HANDLE_NONE);
                    write_handle_.store(0);
                    ready_generation_.store(tk::ble::kNoReadyGeneration);
                    write_payload_size_.store(tk::kBleDefaultWritePayload);
                    notify_val_handle_.store(0);
                    cccd_handle_.store(0);
                    connecting_.store(false);
                    connect_started_us_.store(0);
                    cancel_connect_pending_.store(false);
                    cancel_scan_pending_.store(false);
                    discovery_deadline_us_.store(0);
                    scanning_.store(false);
                    conn_rssi_valid_.store(false);
                    disconnecting_.store(false);
                    terminate_enotconn_streak_.store(0);
                    terminate_pending_generation_.store(tk::ble::kNoReadyGeneration);
                    retired_generation = connection_generation_.fetch_add(1) + 1;
                    retired = true;
                }
                portEXIT_CRITICAL(&link_mux_);
            }
        }
        if (retired) {
            ESP_LOGW(TAG, "retiring stale BLE handle after repeated ENOTCONN");
            if (on_connected_) {
                (void)on_connected_(connected_context_, false, BLE_HS_CONN_HANDLE_NONE,
                                    retired_generation);
            }
            if (want_connect_.load()) ensure_scanning_(0);
        }
    }
    const bool timed_out = tk::ble::connecting_timed_out(
        connecting_.load(), connect_started_us_.load(), esp_timer_get_time());
    if (cancel_connect_pending_.load() || timed_out) {
        tk::SemGuard intent(intent_mutex_, 0);
        if (intent) {
            const bool timed_out_locked = tk::ble::connecting_timed_out(
                connecting_.load(), connect_started_us_.load(), esp_timer_get_time());
            if (cancel_connect_pending_.load() || timed_out_locked) {
                if (timed_out_locked) {
                    ESP_LOGW(TAG, "BLE connect timed out without GAP completion — canceling");
                }
                (void)cancel_connect_locked_();
                if (timed_out_locked && connecting_.load()) {
                    connecting_.store(false);
                    connect_started_us_.store(0);
                    cancel_connect_pending_.store(false);
                }
                if (want_connect_.load()) ensure_scanning_locked_();
            }
        }
    }
    if (cancel_scan_pending_.load()) {
        tk::SemGuard intent(intent_mutex_, 0);
        if (intent && cancel_scan_pending_.load()) {
            if (!tk::ble::manual_discovery_timeout_may_cancel(
                    scanning_.load(), want_connect_.load(), connecting_.load(), has_gap_link_(),
                    discovery_deadline_us_.load(), esp_timer_get_time())) {
                cancel_scan_pending_.store(false);
            } else if (cancel_scan_locked_()) {
                cancel_scan_pending_.store(false);
                if (scan_timer_) (void)esp_timer_stop(scan_timer_);
                ESP_LOGD(TAG, "deferred discovery scan cancel completed");
            }
        }
    }
    if (disc_complete_pending_.load()) {
        tk::SemGuard intent(intent_mutex_, 0);
        if (intent && disc_complete_pending_.exchange(false)) {
            if (!ble_gap_disc_active()) {
                scanning_.store(false);
                discovery_deadline_us_.store(0);
            }
            if (tk::ble::disc_complete_should_restart(
                    want_connect_.load(), disconnecting_.load(), has_gap_link_(),
                    connecting_.load())) {
                scan_pending_.store(false);
                ensure_scanning_locked_();
            }
        }
    }
    if (scan_pending_.exchange(false) && want_connect_.load()) ensure_scanning_(0);
    if (disconnecting_.load() && !has_gap_link_()) {
        tk::SemGuard intent(intent_mutex_, 0);
        if (intent) {
            bool repaired = false;
            portENTER_CRITICAL(&link_mux_);
            const uint32_t generation = connection_generation_.load();
            if (disconnecting_.load() && !(generation & 1U) &&
                conn_handle_.load() == BLE_HS_CONN_HANDLE_NONE) {
                // A retirement may have bypassed a task-held lifecycle lock. Repair its stale flag
                // only with no live handle, then service any newer intent that arrived in that gap.
                disconnecting_.store(false);
                repaired = true;
            }
            portEXIT_CRITICAL(&link_mux_);
            if (repaired) ensure_scanning_locked_();
        }
    }
}

void BleClient::disconnect_from_callback_() noexcept {
    const uint32_t generation = connection_generation_.load();
    // Every field touched here is atomic. Close readiness and cancel the old intent directly:
    // taking intent_mutex_ would add no protection when a zero-wait attempt loses, while even a
    // successful attempt would make this host callback larger for the same fail-closed result.
    // A command that starts after these stores is a fresh intent; the delayed GAP disconnect path
    // already preserves and restarts that generation after retiring the old handle.
    ready_generation_.store(tk::ble::kNoReadyGeneration);
    disconnecting_.store(true);
    want_connect_.store(false);
    connecting_.store(false);
    terminate_published_link_(generation);
}

void BleClient::ensure_scanning_locked_() {
    if (!tk::ble::connect_scan_should_start(want_connect_.load(), disconnecting_.load(),
                                            has_gap_link_(), connecting_.load(),
                                            scanning_.load())) return;
    start_scan_locked_();
}

// Upsert a discovered Tesla into the nearby list (called from the host task).
void BleClient::note_scan_(const ble_gap_disc_desc& d, const ble_hs_adv_fields& f) {
    if (!scan_mutex_) return;
    // try-lock: never block the host task. The registry is a fixed array, so mutation under this
    // host-task lock cannot allocate or throw.
    tk::SemGuard g(scan_mutex_, 0);
    if (!g) return;
    ScanEntry* e = nullptr;
    for (size_t i = 0; i < scan_count_; ++i) {
        auto& s = scan_[i];
        if (memcmp(s.addr, d.addr.val, 6) == 0) { e = &s; break; }
    }
    if (!e) {
        if (scan_count_ < scan_.size()) {
            e = &scan_[scan_count_++];
            *e = ScanEntry{};
            memcpy(e->addr, d.addr.val, 6);
            e->name[0] = '\0';
            e->connectable = true;   // UI fallback until a primary advert proves otherwise
            e->connectable_us = 0;   // fallback is never valid for attempt classification
        } else {
            // Replace the stalest entry.
            e = &scan_[0];
            for (size_t i = 0; i < scan_count_; ++i) {
                auto& s = scan_[i];
                if (s.last_us < e->last_us) e = &s;
            }
            memcpy(e->addr, d.addr.val, 6);
            e->name[0] = '\0';
            e->connectable = true;
            e->connectable_us = 0;
        }
    }
    const int64_t now_us = esp_timer_get_time();
    e->rssi    = d.rssi;
    e->last_us = now_us;
    // The primary advert normally arrived before this named SCAN_RSP. Carry its separately
    // timestamped bit into the Tesla entry; an old/default bit still fails the per-attempt gate.
    for (const auto& observation : connectable_observations_) {
        if (observation.seen_us > e->connectable_us &&
            memcmp(observation.addr, d.addr.val, 6) == 0) {
            e->connectable = observation.connectable;
            e->connectable_us = observation.seen_us;
            break;
        }
    }
    // If THIS report is a primary advert (not a scan response), it tells us the connectability
    // directly. SCAN_RSP carries no connectability, so leave the prior value untouched.
    switch (d.event_type) {
        case BLE_HCI_ADV_RPT_EVTYPE_ADV_IND:
        case BLE_HCI_ADV_RPT_EVTYPE_DIR_IND:
            e->connectable = true;
            e->connectable_us = now_us;
            break;
        case BLE_HCI_ADV_RPT_EVTYPE_SCAN_IND:
        case BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND:
            e->connectable = false;
            e->connectable_us = now_us;
            break;
        default: break;  // SCAN_RSP — connectability unknown from this PDU
    }
    if (f.name != nullptr && f.name_len > 0) {
        size_t n = f.name_len < sizeof(e->name) - 1 ? f.name_len : sizeof(e->name) - 1;
        memcpy(e->name, f.name, n);
        e->name[n] = '\0';
    }
}

std::vector<TeslaScan> BleClient::nearby() const {
    std::vector<TeslaScan> out;
    if (!scan_mutex_) return out;
    const int64_t now = esp_timer_get_time();
    std::array<ScanEntry, 12> snapshot{};
    size_t count = 0;
    {
        // Copy only the fixed-size records under the host-task mutex. String allocations and
        // sorting happen after release, so a slow /scan response cannot starve advert updates.
        tk::SemGuard g(scan_mutex_, pdMS_TO_TICKS(50));
        if (!g) return out;
        count = std::min(snapshot.size(), scan_count_);
        std::copy_n(scan_.begin(), count, snapshot.begin());
    }
    for (size_t i = 0; i < count; ++i) {
        const auto& s = snapshot[i];
        if (now - s.last_us > 15LL * 1000 * 1000) continue;  // drop entries older than 15s
        char addr[18];
        snprintf(addr, sizeof(addr), "%02x:%02x:%02x:%02x:%02x:%02x",
                 s.addr[5], s.addr[4], s.addr[3], s.addr[2], s.addr[1], s.addr[0]);
        out.push_back(TeslaScan{addr, s.name, s.rssi, s.connectable});
    }
    std::sort(out.begin(), out.end(),
              [](const TeslaScan& a, const TeslaScan& b) { return a.rssi > b.rssi; });
    return out;
}

void BleClient::note_connectable_(const ble_addr_t& addr, bool connectable) {
    const int64_t now_us = esp_timer_get_time();
    // Both note_connectable_ and note_scan_ run on the single NimBLE host task, so this pending
    // cache needs no mutex and cannot lose the first primary advert merely because an HTTP reader
    // briefly owns scan_mutex_. Reuse the matching slot or evict the oldest fixed-size record.
    ConnectableObservation* pending = &connectable_observations_[0];
    for (auto& observation : connectable_observations_) {
        if (memcmp(observation.addr, addr.val, 6) == 0) {
            pending = &observation;
            break;
        }
        if (observation.seen_us < pending->seen_us) pending = &observation;
    }
    memcpy(pending->addr, addr.val, 6);
    pending->seen_us = now_us;
    pending->connectable = connectable;

    if (!scan_mutex_) return;
    tk::SemGuard g(scan_mutex_, 0);  // try-lock: never block the host task
    if (!g) return;
    // Also refresh an already identified Tesla entry immediately. Unknown addresses remain only
    // in the host-task cache until the matching named SCAN_RSP creates their ScanEntry.
    for (size_t i = 0; i < scan_count_; ++i) {
        auto& s = scan_[i];
        if (memcmp(s.addr, addr.val, 6) == 0) {
            s.connectable = connectable;
            s.connectable_us = now_us;
            break;
        }
    }
}

int BleClient::target_connectable() const {
    return target_connectable_since(esp_timer_get_time() - 90LL * 1000 * 1000);
}

int BleClient::target_connectable_since(int64_t since_us) const {
    if (!scan_mutex_ || target_name_[0] == '\0') return -1;
    int result = -1;
    std::array<ScanEntry, 12> snapshot{};
    size_t count = 0;
    {
        tk::SemGuard g(scan_mutex_, pdMS_TO_TICKS(50));
        if (!g) return -1;
        count = std::min(snapshot.size(), scan_count_);
        std::copy_n(scan_.begin(), count, snapshot.begin());
    }
    bool found = false;
    int64_t best_connectable_us = 0;
    int64_t best_last_us = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& s = snapshot[i];
        if (s.name[0] == '\0') continue;
        const bool matches = std::strcmp(s.name, target_name_.data()) == 0;
        const int verdict = tk::connectable_verdict_in_attempt(
            matches, s.connectable, s.last_us, s.connectable_us, since_us);
        if (verdict < 0) continue;
        if (!found || s.connectable_us > best_connectable_us ||
            (s.connectable_us == best_connectable_us && s.last_us > best_last_us)) {
            found = true;
            best_connectable_us = s.connectable_us;
            best_last_us = s.last_us;
            result = verdict;
        }
    }
    return result;
}

std::string BleClient::peer_addr_str() const {
    if (!client_mutex_) return "";
    std::array<char, 18> snapshot{};
    {
        tk::SemGuard g(client_mutex_, pdMS_TO_TICKS(50));
        if (!g) return "";
        snapshot = peer_addr_;
    }
    // Materialize only after releasing the shared mutex.
    return std::string(snapshot.data());
}

uint32_t BleClient::connect_fail_recent() const {
    int64_t last = last_connect_attempt_us_.load();
    if (last == 0) return 0;
    // Stale: no attempt in the last 90 s ⇒ the car is no longer in range / we stopped trying,
    // so this is "out of range", not "failing to connect". 90 s spans the slowest attempt cadence
    // — a PAIRED device retries only ~every 30-40 s via the health probe (vs ~10 s while bringing
    // up an unpaired one), so the signal stays stable across that gap. Resets the moment a
    // connect succeeds (connect_fail_count_ → 0).
    if (esp_timer_get_time() - last > 90LL * 1000 * 1000) return 0;
    return connect_fail_count_.load();
}

bool BleClient::has_gap_link_() const {
    if (disconnecting_.load()) return false;
    const uint32_t generation_before = connection_generation_.load();
    const uint16_t conn_handle = conn_handle_.load();
    const uint32_t generation_after = connection_generation_.load();
    return tk::ble::gap_link_available(disconnecting_.load(), generation_before,
                                       generation_after,
                                       conn_handle != BLE_HS_CONN_HANDLE_NONE);
}

bool BleClient::connected_rssi(int8_t& out) const {
    if (disconnecting_.load()) return false;
    const uint32_t generation = connection_generation_.load();
    if (generation & 1U) return false;
    const uint16_t conn_handle = conn_handle_.load();
    if (disconnecting_.load() || conn_handle == BLE_HS_CONN_HANDLE_NONE ||
        connection_generation_.load() != generation) return false;
    // Prefer a fresh live read; refresh the cache when it succeeds. 127 is NimBLE's
    // "RSSI unknown" sentinel, so treat it as a failed read.
    int8_t live = 0;
    if (ble_gap_conn_rssi(conn_handle, &live) == 0 && live != 127) {
        if (disconnecting_.load() || connection_generation_.load() != generation) return false;
        conn_rssi_.store(live);
        conn_rssi_valid_.store(true);
        if (disconnecting_.load() || connection_generation_.load() != generation) {
            // Disconnect may have cleared the cache between the check and the stores above.
            // Never let this old-link sample resurrect as the next link's fallback RSSI.
            conn_rssi_valid_.store(false);
            return false;
        }
        out = live;
        return true;
    }
    // Live read failed (common while the controller is busy pairing) — fall back to the
    // last-known value (seeded from the connect-time advert) so the UI still shows signal.
    if (!disconnecting_.load() && connection_generation_.load() == generation &&
        conn_rssi_valid_.load()) {
        out = conn_rssi_.load();
        return true;
    }
    return false;
}

// BleAdapter::connect — called by Vehicle when it wants us to connect.
// Sets a connect intent; the running discovery scan connects to the next advert matching the
// configured target VIN. (The address argument is unused: we match by the VIN-derived name,
// robust to Tesla's rotating BLE addresses; correctness is enforced by the VIN/session layer.
// With no target VIN configured the scan still lists but never connects — see on_gap_event.)
void BleClient::connect(const std::string& address) {
    (void)address;
    if (!intent_mutex_) return;
    // A cold command waits through this discovery phase. Once GAP is up, GATT discovery owns
    // the connection; assert (or refresh) the intent but do not start another scan merely because
    // command readiness is still false. This also lets a fresh request adopt a same-target link
    // whose previous owner canceled while GAP/GATT completion was in flight.
    bool has_gap_link = false;
    {
        tk::SemGuard intent(intent_mutex_);
        if (!intent || is_connected()) return;
        want_connect_.store(true);
        cancel_scan_pending_.store(false);
        discovery_deadline_us_.store(0);
        has_gap_link = has_gap_link_();
    }
    if (has_gap_link) return;
    ensure_scanning_();
}

// Drop a pending connect intent and return to idle scanning/listing.
void BleClient::stop_connecting() {
    if (!intent_mutex_) return;
    bool drop_gap_link = false;
    uint32_t generation = 0;
    {
        tk::SemGuard intent(intent_mutex_);
        if (!intent) return;
        want_connect_.store(false);
        discovery_deadline_us_.store(0);
        drop_gap_link = has_gap_link_();
        if (drop_gap_link) {
            generation = connection_generation_.load();
            // A command deadline owns the whole GAP+GATT attempt. Invalidate immediately so its
            // delayed callbacks cannot call on_connected(true) or publish a ready generation.
            disconnecting_.store(true);
            ready_generation_.store(tk::ble::kNoReadyGeneration);
        } else if (connecting_.load()) {
            (void)cancel_connect_locked_();
        } else if (scanning_.load()) {
            // No idle scanning: cancel the connect scan if it is still running.
            if (!cancel_scan_locked_()) {
                cancel_scan_pending_.store(true);
            } else {
                cancel_scan_pending_.store(false);
            }
        }
    }
    if (drop_gap_link) terminate_published_link_(generation);
}

void BleClient::disconnect() {
    uint32_t generation = 0;
    // ble_gap_terminate is asynchronous. Make the software link unavailable before issuing it,
    // otherwise a following request can reuse the doomed handle until GAP_DISCONNECT arrives.
    if (intent_mutex_) {
        tk::SemGuard intent(intent_mutex_);
        if (intent) {
            generation = connection_generation_.load();
            disconnecting_.store(true);
            ready_generation_.store(tk::ble::kNoReadyGeneration);
            want_connect_.store(false);
        }
    } else {
        generation = connection_generation_.load();
        disconnecting_.store(true);
        ready_generation_.store(tk::ble::kNoReadyGeneration);
        want_connect_.store(false);
    }
    terminate_published_link_(generation);
}

void BleClient::terminate_published_link_(uint32_t expected_generation) {
    expected_generation += expected_generation & 1U;
    uint32_t pending = terminate_pending_generation_.load();
    for (;;) {
        const uint32_t current = connection_generation_.load();
        if (current + (current & 1U) != expected_generation) return;
        if (pending == expected_generation || terminate_pending_generation_.compare_exchange_weak(
                pending, expected_generation)) break;
    }
    tk::SemGuard intent(intent_mutex_, 0);
    if (!intent) return;
    // A connect/disconnect host callback changes the seqlock only for a very short publish
    // interval. If this request lands inside it, yield until a stable snapshot exists rather
    // than losing the termination request and letting that just-published link escape.
    for (int attempt = 0; attempt < 8; ++attempt) {
        const uint32_t generation = connection_generation_.load();
        if (generation & 1U) {
            taskYIELD();
            continue;
        }
        if (generation != expected_generation) {
            // Retirement or a replacement link invalidates this request. Never terminate a
            // newer command's connection on behalf of an old failed termination.
            terminate_pending_generation_.compare_exchange_strong(expected_generation,
                tk::ble::kNoReadyGeneration);
            if (conn_handle_.load() == BLE_HS_CONN_HANDLE_NONE) disconnecting_.store(false);
            return;
        }
        const uint16_t conn_handle = conn_handle_.load();
        if (connection_generation_.load() != generation) continue;
        // The caller already closed readiness. A retry must never reassert disconnecting after
        // a concurrent retirement cleared it, even if that event bypassed the zero-wait lock.
        if (connection_generation_.load() != generation) continue;
        if (conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            const int rc = ble_gap_terminate(conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            if (rc != 0) {
                if (rc == BLE_HS_ENOTCONN) {
                    terminate_enotconn_streak_.fetch_add(1);
                } else {
                    terminate_enotconn_streak_.store(0);
                }
                return;
            }
            terminate_enotconn_streak_.store(0);
        } else {
            terminate_enotconn_streak_.store(0);
            disconnecting_.store(false);
        }
        terminate_pending_generation_.compare_exchange_strong(expected_generation,
            tk::ble::kNoReadyGeneration);
        return;
    }
    // The vehicle loop retries; readiness remains closed until GAP retirement is observed.
}

bool BleClient::write(const std::vector<uint8_t>& data) {
    tk::SemGuard g(write_mutex_, pdMS_TO_TICKS(500));
    if (!g) return false;

    const uint32_t generation = connection_generation_.load();
    if (disconnecting_.load() || (generation & 1U)) return false;
    const uint16_t conn_handle = conn_handle_.load();
    const uint16_t write_handle = write_handle_.load();
    const uint32_t ready_generation = ready_generation_.load();
    const size_t write_payload_size = write_payload_size_.load();
    if (disconnecting_.load() || conn_handle == BLE_HS_CONN_HANDLE_NONE || write_handle == 0 ||
        ready_generation != generation || connection_generation_.load() != generation) {
        return false;
    }

    for (size_t offset = 0; offset < data.size(); offset += write_payload_size) {
        if (disconnecting_.load() || ready_generation_.load() != generation ||
            connection_generation_.load() != generation) return false;
        size_t chunk = std::min(write_payload_size, data.size() - offset);
        if (!write_chunk_(conn_handle, write_handle, data.data() + offset, chunk)) {
            return false;
        }
        // A GAP disconnect can race the no-response GATT call itself. Checking only before
        // each chunk left the final chunk reporting success even though the host invalidated
        // that connection while it was being submitted.
        if (disconnecting_.load() || ready_generation_.load() != generation ||
            connection_generation_.load() != generation) return false;
        if (offset + chunk < data.size()) {
            vTaskDelay(pdMS_TO_TICKS(10)); // small gap between chunks
        }
    }

    return true;
}

bool BleClient::complete_ready(uint16_t conn_handle, uint32_t generation) noexcept {
    if (!intent_mutex_) return false;
    // The host never waits for this acknowledgement; the ordinary vehicle task may wait for the
    // very short lifecycle publication, but bounds even that wait so corruption cannot wedge it.
    tk::SemGuard intent(intent_mutex_, pdMS_TO_TICKS(100));
    if (!intent || !tk::ble::connect_attempt_may_advance(
                       want_connect_.load(),
                       connection_snapshot_matches_(conn_handle, generation))) {
        return false;
    }
    ready_generation_.store(generation);
    if (!connection_snapshot_matches_(conn_handle, generation)) {
        ready_generation_.store(tk::ble::kNoReadyGeneration);
        return false;
    }
    const tk::ble::ConnectLifecycle ready = tk::ble::connect_lifecycle_after_command_ready();
    connecting_.store(ready.connecting);
    want_connect_.store(ready.want_connect);
    return true;
}

bool BleClient::write_chunk_(uint16_t conn_handle, uint16_t write_handle,
                             const uint8_t* data, size_t len) {
    int rc = ble_gattc_write_no_rsp_flat(conn_handle, write_handle, data, len);
    if (rc != 0) {
        ESP_LOGD(TAG, "BLE write chunk failed: %d", rc);
        return false;
    }
    return true;
}

// ─── GAP event handler ────────────────────────────────────────────────────────

int BleClient::on_gap_event(ble_gap_event* event) {
    // Runs on the NimBLE host task (dispatched from the C gap_event_cb). All host-owned state and
    // RX slots are fixed/bounded, but IDF/library helpers remain third-party C/C++ seams. Contain
    // any unexpected exception here and drop the event rather than unwinding through a C frame
    // into abort/reboot. Vehicle parsing is deferred to vehicle_loop and never occurs here.
    try {
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        // Parse this advert/SCAN_RSP; Tesla identity comes from the name below. The service UUID
        // is not advertised and is discovered through GATT only after the connection succeeds.
        ble_hs_adv_fields fields{};
        int rc = ble_hs_adv_parse_fields(&fields,
                                          event->disc.data,
                                          event->disc.length_data);
        if (rc != 0) break;

        // Record connectability from the PRIMARY advert. Tesla carries the vehicle name only
        // in the SCAN_RSP (handled by note_scan_ below), but connectability lives on the
        // primary advert — which often arrives nameless and would otherwise break out here. A
        // car at its BLE connection limit advertises non-connectable (this is exactly the
        // signal vehicle-command's ErrMaxConnectionsExceeded keys off). note_connectable_ keeps
        // only a small fixed address cache; a record becomes authoritative only when the named
        // SCAN_RSP identifies that address as the configured Tesla.
        switch (event->disc.event_type) {
            case BLE_HCI_ADV_RPT_EVTYPE_ADV_IND:
            case BLE_HCI_ADV_RPT_EVTYPE_DIR_IND:     note_connectable_(event->disc.addr, true);  break;
            case BLE_HCI_ADV_RPT_EVTYPE_SCAN_IND:
            case BLE_HCI_ADV_RPT_EVTYPE_NONCONN_IND: note_connectable_(event->disc.addr, false); break;
            default: break;  // SCAN_RSP
        }

        // Tesla vehicles advertise by NAME ("S<hex>C", derived from the VIN) — the
        // 128-bit service UUID is NOT in the advertisement/scan-response, so we match
        // on the name (carried in the scan response). The service UUID is only used
        // later for GATT discovery once connected.
        if (fields.name == nullptr || fields.name_len == 0) break;
        char adv_name[24]{};
        const size_t adv_name_len = std::min<size_t>(fields.name_len, sizeof(adv_name) - 1);
        std::memcpy(adv_name, fields.name, adv_name_len);
        if (adv_name_len != 18 || !TeslaBLE::is_tesla_vehicle_name(adv_name)) break;

        // Always record the Tesla in the nearby list (with RSSI) for the web UI.
        note_scan_(event->disc, fields);

        // Only connect when a command set a connect intent — otherwise keep scanning
        // and listing.
        if (!want_connect_ || connecting_) break;

        // Connect ONLY to the configured VIN's vehicle. With no VIN configured the target is
        // empty and we never connect/enrol — the device enrols a Charging-Manager key and must
        // not pair onto an arbitrary nearby Tesla. (Listing via note_scan_ above still works.)
        if (target_name_[0] == '\0' || std::strcmp(adv_name, target_name_.data()) != 0) break;

        char addr_str[18];
        snprintf(addr_str, sizeof(addr_str),
                 "%02x:%02x:%02x:%02x:%02x:%02x",
                 event->disc.addr.val[5], event->disc.addr.val[4],
                 event->disc.addr.val[3], event->disc.addr.val[2],
                 event->disc.addr.val[1], event->disc.addr.val[0]);
        // Raw per-attempt detail is DEBUG. The command layer emits the single classified
        // production signal (first occurrence + hourly background heartbeat, or every
        // foreground failure), so retries cannot recreate an INFO/ERROR syslog storm here.
        ESP_LOGD(TAG, "Tesla '%s' found: %s — connecting", adv_name, addr_str);
        {
            // Never block the host task. Both sides are fixed buffers, so the critical section
            // cannot allocate or throw; a missed diagnostic/MAC cache attempt costs one rescan.
            tk::SemGuard g(client_mutex_, 0);
            if (g) {
                std::memcpy(peer_addr_.data(), addr_str, sizeof(addr_str));
            }
        }
        // Seed the link RSSI from this advert so the UI has a real value to show from the
        // moment we connect (incl. while pairing), before the first live read succeeds.
        conn_rssi_.store(event->disc.rssi);
        conn_rssi_valid_.store(true);

        {
            // Serialize the scan-to-connect handoff without ever waiting on the NimBLE host task.
            // A contended task owner leaves the scan live, so a later advert can retry.
            tk::SemGuard intent(intent_mutex_, 0);
            if (!intent) break;
            const tk::ble::ConnectLifecycle starting =
                tk::ble::connect_lifecycle_during_gap_start(want_connect_.load());
            if (!starting.want_connect || connecting_.load()) break;
            connecting_.store(starting.connecting);
            // stop_connecting() owns cancellation. Do not write want_connect_ here or an advert/task
            // race could resurrect a request that just exhausted its absolute deadline.
            if (!want_connect_.load()) {
                connecting_.store(false);
                break;
            }
            if (!cancel_scan_locked_()) {
                // The controller may still be scanning after an unexpected HCI error. Leave the
                // intent armed and let the next advert/deadline retry; never publish a false idle
                // state or attempt a connection while discovery may still own GAP.
                connecting_.store(false);
                break;
            }
            last_connect_attempt_us_.store(esp_timer_get_time()); // marks link "actively trying"
            rc = ble_gap_connect(BLE_OWN_ADDR_PUBLIC,
                                 &event->disc.addr,
                                 10000, nullptr,
                                 gap_event_cb, this);
            if (rc == 0) {
                connect_started_us_.store(esp_timer_get_time());
                cancel_connect_pending_.store(false);
            } else {
                ESP_LOGD(TAG, "connect failed: %d", rc);
                connect_started_us_.store(0);
                ready_generation_.store(tk::ble::kNoReadyGeneration);
                connect_fail_count_.fetch_add(1);
                const tk::ble::ConnectLifecycle lifecycle =
                    tk::ble::connect_lifecycle_after_start_failure(want_connect_.load());
                connecting_.store(lifecycle.connecting);
                if (lifecycle.want_connect) ensure_scanning_locked_();
            }
        }
        break;
    }

    case BLE_GAP_EVENT_CONNECT: {
        if (event->connect.status != 0) {
            ESP_LOGD(TAG, "connect error: %d", event->connect.status);
            connect_started_us_.store(0);
            cancel_connect_pending_.store(false);
            ready_generation_.store(tk::ble::kNoReadyGeneration);
            connect_fail_count_.fetch_add(1);   // advert was heard but the link never came up
            // No link was published, so preserve runtime session state.
            // Keep the intent so an in-flight command retries within its timeout
            // window; ensure_connected_() clears it via stop_connecting() on timeout.
            const tk::ble::ConnectLifecycle retry =
                tk::ble::connect_lifecycle_after_start_failure(want_connect_.load());
            connecting_.store(retry.connecting);
            if (retry.want_connect) ensure_scanning_(0);
            break;
        }
        bool canceled = false;
        uint32_t canceled_generation = 0;
        int svc_rc = 0;
        {
            // Linearize GAP publication with stop_connecting()/disconnect(). If cancellation won,
            // publish the handle only as a doomed link so it can be terminated; never start GATT.
            tk::SemGuard intent(intent_mutex_, 0);
            if (!intent) {
                connecting_.store(false);
                connect_started_us_.store(0);
                cancel_connect_pending_.store(false);
                terminate_enotconn_streak_.store(0);
                scan_pending_.store(true);
                const int term_rc = ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                if (term_rc != 0 && term_rc != BLE_HS_ENOTCONN && term_rc != BLE_HS_EALREADY) {
                    pending_terminate_handle_.store(event->connect.conn_handle);
                }
                break;
            }
            const tk::ble::ConnectLifecycle discovering =
                tk::ble::connect_lifecycle_after_gap_connected(want_connect_.load());
            connecting_.store(discovering.connecting);
            connect_started_us_.store(0);
            cancel_connect_pending_.store(false);
            terminate_enotconn_streak_.store(0);
            // Publish a fresh, internally consistent handle generation. Odd means the host is
            // changing the snapshot; command tasks reject it until the final even generation.
            portENTER_CRITICAL(&link_mux_);
            connection_generation_.fetch_add(1);
            write_handle_.store(0);
            ready_generation_.store(tk::ble::kNoReadyGeneration);
            write_payload_size_.store(tk::kBleDefaultWritePayload);
            uint16_t stale_orphan = event->connect.conn_handle;
            pending_terminate_handle_.compare_exchange_strong(stale_orphan, BLE_HS_CONN_HANDLE_NONE);
            conn_handle_.store(event->connect.conn_handle);
            disconnecting_.store(false);
            connection_generation_.fetch_add(1);
            connect_fail_count_.store(0);   // link is up — clear the "can't connect" signal

            // Reset discovery state for this fresh connection.
            svc_start_handle_  = 0;
            svc_end_handle_    = 0;
            write_handle_.store(0);
            notify_val_handle_.store(0);
            cccd_handle_.store(0);

            const uint32_t generation = connection_generation_.load();
            if (!tk::ble::connect_attempt_may_advance(
                    want_connect_.load(),
                    connection_snapshot_matches_(event->connect.conn_handle, generation))) {
                disconnecting_.store(true);
                ready_generation_.store(tk::ble::kNoReadyGeneration);
                canceled = true;
                canceled_generation = generation;
            }
            portEXIT_CRITICAL(&link_mux_);
            if (!canceled) {
                // Queue service discovery while cancellation is excluded. Once queued, a later
                // stop marks disconnecting before any callback can pass its snapshot gate.
                void* generation_arg =
                    reinterpret_cast<void*>(static_cast<uintptr_t>(generation));
                svc_rc = ble_gattc_disc_svc_by_uuid(event->connect.conn_handle,
                                                     &TESLA_SVC_UUID.u,
                                                     svc_disc_cb, generation_arg);
            }
        }
        if (canceled) {
            ESP_LOGD(TAG, "late GAP connection after canceled intent — dropping handle=%d",
                     event->connect.conn_handle);
            terminate_published_link_(canceled_generation);
        } else if (svc_rc != 0) {
            ESP_LOGD(TAG, "svc discovery failed: %d", svc_rc);
            disconnect_from_callback_();
        } else {
            ESP_LOGD(TAG, "connected, handle=%d", event->connect.conn_handle);
        }
        break;
    }

    case BLE_GAP_EVENT_DISCONNECT: {
        ESP_LOGD(TAG, "disconnected, reason=%d", event->disconnect.reason);
        const uint16_t disconnected_handle = event->disconnect.conn.conn_handle;
        uint16_t expected_orphan = disconnected_handle;
        pending_terminate_handle_.compare_exchange_strong(expected_orphan, BLE_HS_CONN_HANDLE_NONE);
        if (disconnected_handle == BLE_HS_CONN_HANDLE_NONE) {
            if (want_connect_.load()) scan_pending_.store(true);
            break;
        }
        bool retired_here = false;
        bool reconnect = false;
        uint32_t published_generation = 0;
        {
            tk::SemGuard intent(intent_mutex_, 0);
            const tk::ble::DisconnectFollowup followup =
                tk::ble::disconnect_followup(static_cast<bool>(intent), want_connect_.load());
            portENTER_CRITICAL(&link_mux_);
            if (conn_handle_.load() == disconnected_handle) {
                if (followup.defer_reconcile) scan_pending_.store(true);
                // Invalidate first: connection state transitions and command tasks can run synchronously from
                // the callbacks below, and none may adopt the old handles under a fresh generation.
                disconnecting_.store(true);
                connection_generation_.fetch_add(1);
                conn_handle_.store(BLE_HS_CONN_HANDLE_NONE);
                write_handle_.store(0);
                ready_generation_.store(tk::ble::kNoReadyGeneration);
                write_payload_size_.store(tk::kBleDefaultWritePayload);
                notify_val_handle_.store(0);
                cccd_handle_.store(0);
                connecting_        = false;
                connect_started_us_.store(0);
                cancel_connect_pending_.store(false);
                terminate_enotconn_streak_.store(0);
                // A new command may have called connect() after disconnect() initiated termination but
                // before this delayed event arrived. Preserve that fresh intent and restart its scan
                // after the old link snapshot has been retired.
                reconnect = followup.restart_scan_now;
                scanning_ = false;
                conn_rssi_valid_.store(false);   // stale once the link is gone
                disconnecting_.store(false);
                published_generation = connection_generation_.fetch_add(1) + 1;  // even: stable
                retired_here = true;
            }
            portEXIT_CRITICAL(&link_mux_);
        }
        if (!retired_here) {
            if (want_connect_.load()) scan_pending_.store(true);
            break;
        }
        {
            tk::SemGuard g(client_mutex_, 0);
            if (g) peer_addr_.fill('\0');
        }
        if (on_connected_) {
            (void)on_connected_(connected_context_, false, BLE_HS_CONN_HANDLE_NONE,
                                published_generation);
        }
        if (reconnect) ensure_scanning_(0);
        // Otherwise stay idle (no auto-scan); discovery is manual, connect is on demand.
        break;
    }

    case BLE_GAP_EVENT_NOTIFY_RX: {
        const uint32_t generation = connection_generation_.load();
        if (event->notify_rx.attr_handle != notify_val_handle_.load()) break;
        struct os_mbuf* om = event->notify_rx.om;
        if (!om) break;
        const uint16_t pkt_len = OS_MBUF_PKTLEN(om);
        std::array<uint8_t, tk::kBleMaxWritePayload> buf{};
        if (pkt_len == 0 || pkt_len > buf.size()) {
            ESP_LOGW(TAG, "RX notify length %u exceeds fixed host slot — dropping link", pkt_len);
            ready_generation_.store(tk::ble::kNoReadyGeneration);
            want_connect_.store(false);
            disconnecting_.store(true);
            terminate_published_link_(generation);
            break;
        }
        if (!connection_snapshot_matches_(event->notify_rx.conn_handle, generation)) break;
        int rc = os_mbuf_copydata(om, 0, pkt_len, buf.data());
        if (rc == 0) {
            if (diag_verbose()) {
                char hex[3*64+1]; size_t n = std::min<size_t>(pkt_len, 64); size_t p = 0;
                for (size_t i = 0; i < n; i++) p += snprintf(hex+p, sizeof(hex)-p, "%02x ", buf[i]);
                ESP_LOGI(TAG, "RX notify len=%u: %s", pkt_len, hex);
            }
            if (on_rx_data_ &&
                !on_rx_data_(rx_context_, buf.data(), pkt_len, generation)) {
                ESP_LOGW(TAG, "RX defer queue full — dropping link fail-closed");
                ready_generation_.store(tk::ble::kNoReadyGeneration);
                want_connect_.store(false);
                disconnecting_.store(true);
                terminate_published_link_(generation);
            }
        } else {
            ESP_LOGW(TAG, "RX notify copy failed (%d) — dropping link", rc);
            ready_generation_.store(tk::ble::kNoReadyGeneration);
            want_connect_.store(false);
            disconnecting_.store(true);
            terminate_published_link_(generation);
        }
        break;
    }

    case BLE_GAP_EVENT_MTU:
        ESP_LOGD(TAG, "MTU negotiated: %d", event->mtu.value);
        if (event->mtu.conn_handle == conn_handle_.load()) {
            write_payload_size_.store(static_cast<uint16_t>(
                tk::ble_write_payload_for_mtu(event->mtu.value)));
        }
        break;

    case BLE_GAP_EVENT_DISC_COMPLETE: {
        ESP_LOGD(TAG, "scan complete, reason=%d", event->disc_complete.reason);
        tk::SemGuard intent(intent_mutex_, 0);
        const bool should_restart = tk::ble::disc_complete_should_restart(
            want_connect_.load(), disconnecting_.load(), has_gap_link_(),
            connecting_.load());
        if (intent) {
            scanning_.store(false);
            if (should_restart) ensure_scanning_locked_();
        } else {
            disc_complete_pending_.store(true);
            if (should_restart) scan_pending_.store(true);
        }
        break;
    }

    default:
        break;
    }
    return 0;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "on_gap_event exception (dropping event type=%d): %s",
                 event->type, e.what());
        return 0;
    } catch (...) {
        ESP_LOGE(TAG, "on_gap_event unknown exception (dropping event type=%d)", event->type);
        return 0;
    }
}

// ─── GATT service discovery ───────────────────────────────────────────────────

// The discovery and subscription callbacks below are NimBLE-host-task entry points just like
// on_gap_event (dispatched from C, no try/catch in the chain). Link/RX delivery itself is now a
// fixed POD enqueue; the boundary remains because NimBLE/diagnostic helpers are third-party code.
// An escaping std::bad_alloc would unwind into C frames → std::terminate → reboot, and a
// reboot loop re-opens the poll window, defeating car-sleep. Contain it per callback; a
// caught throw aborts this connection attempt cleanly (disconnect), the next on-demand
// connect retries discovery from scratch.

bool BleClient::connection_snapshot_matches_(uint16_t conn_handle,
                                              uint32_t generation) const {
    if ((generation & 1U) || disconnecting_.load() ||
        connection_generation_.load() != generation) return false;
    const uint16_t current = conn_handle_.load();
    return current == conn_handle && !disconnecting_.load() &&
           connection_generation_.load() == generation;
}

int BleClient::on_svc_disc(uint16_t conn_handle, uint32_t generation,
                            const ble_gatt_error* error,
                            const ble_gatt_svc* svc) {
    try {
    if (!connection_snapshot_matches_(conn_handle, generation)) return 0;
    if (!error) {
        ESP_LOGD(TAG, "svc disc callback missing error status");
        disconnect_from_callback_();
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        if (svc_start_handle_ == 0) {
            ESP_LOGD(TAG, "Tesla service not found");
            disconnect_from_callback_();
            return 0;
        }
        // Service found — discover characteristics
        void* generation_arg = reinterpret_cast<void*>(static_cast<uintptr_t>(generation));
        int rc = ble_gattc_disc_all_chrs(conn_handle,
                                          svc_start_handle_, svc_end_handle_,
                                          chr_disc_cb, generation_arg);
        if (rc != 0) {
            ESP_LOGD(TAG, "characteristic discovery start failed: %d", rc);
            disconnect_from_callback_();
        }
        return 0;
    }
    if (error->status != 0) {
        ESP_LOGD(TAG, "svc disc error: %d", error->status);
        disconnect_from_callback_();
        return 0;
    }
    // Keep the FIRST valid Tesla service match. NimBLE may invoke this callback an
    // extra time with a sentinel range (0xFFFF-0xFFFF); ignore invalid ranges so they
    // don't clobber the real handles and leave char discovery searching an empty range.
    if (svc && svc_start_handle_ == 0 &&
        svc->start_handle != 0 && svc->start_handle != 0xFFFF &&
        svc->start_handle <= svc->end_handle &&
        ble_uuid_cmp(&svc->uuid.u, &TESLA_SVC_UUID.u) == 0) {
        svc_start_handle_ = svc->start_handle;
        svc_end_handle_   = svc->end_handle;
        ESP_LOGD(TAG, "Tesla service: %d-%d", svc_start_handle_, svc_end_handle_);
    }
    return 0;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "on_svc_disc exception (dropping connection): %s", e.what());
        disconnect_from_callback_();
        return 0;
    } catch (...) {
        ESP_LOGE(TAG, "on_svc_disc unknown exception (dropping connection)");
        disconnect_from_callback_();
        return 0;
    }
}

int BleClient::on_chr_disc(uint16_t conn_handle, uint32_t generation,
                            const ble_gatt_error* error,
                            const ble_gatt_chr* chr) {
    try {
    if (!connection_snapshot_matches_(conn_handle, generation)) return 0;
    if (!error) {
        ESP_LOGD(TAG, "chr disc callback missing error status");
        disconnect_from_callback_();
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        const uint16_t write_handle = write_handle_.load();
        const uint16_t notify_handle = notify_val_handle_.load();
        if (write_handle == 0 || notify_handle == 0) {
            ESP_LOGD(TAG, "required characteristics not found (write=%d notify=%d)",
                     write_handle, notify_handle);
            disconnect_from_callback_();
            return 0;
        }
        ESP_LOGD(TAG, "BLE characteristics ready (write=%d notify=%d)",
                 write_handle, notify_handle);
        // Subscribe to notifications
        subscribe_notify_(conn_handle, generation);
        return 0;
    }
    if (error->status != 0) {
        ESP_LOGD(TAG, "characteristic discovery error: %d", error->status);
        disconnect_from_callback_();
        return 0;
    }
    if (!chr) return 0;

    if (ble_uuid_cmp(&chr->uuid.u, &TESLA_WRITE_UUID.u) == 0) {
        write_handle_.store(chr->val_handle);
        ESP_LOGD(TAG, "write chr: %d", chr->val_handle);
    } else if (ble_uuid_cmp(&chr->uuid.u, &TESLA_NOTIFY_UUID.u) == 0) {
        notify_val_handle_.store(chr->val_handle);
        ESP_LOGD(TAG, "notify chr: val=%d", chr->val_handle);
    }
    return 0;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "on_chr_disc exception (dropping connection): %s", e.what());
        disconnect_from_callback_();
        return 0;
    } catch (...) {
        ESP_LOGE(TAG, "on_chr_disc unknown exception (dropping connection)");
        disconnect_from_callback_();
        return 0;
    }
}

void BleClient::subscribe_notify_(uint16_t conn_handle, uint32_t generation) {
    // Discover the CCCD (Client Characteristic Configuration Descriptor, 0x2902) for the notify
    // characteristic instead of assuming it sits at notify_val_handle_ + 1. GATT does not
    // guarantee that layout — an extra descriptor (e.g. a Characteristic User Description) placed
    // between the value and the CCCD, which a future Tesla vehicle-firmware GATT revision could
    // introduce, would shift it. Writing the enable word to the wrong handle would silently break
    // the device's ONLY receive channel: notifications never arrive, so every command then times
    // out as "vehicle not reachable" with no other symptom. Discover, then enable in on_dsc_disc().
    if (!connection_snapshot_matches_(conn_handle, generation)) return;
    cccd_handle_.store(0);
    void* generation_arg = reinterpret_cast<void*>(static_cast<uintptr_t>(generation));
    int rc = ble_gattc_disc_all_dscs(conn_handle, notify_val_handle_.load(), svc_end_handle_,
                                     dsc_disc_cb, generation_arg);
    if (rc != 0) {
        ESP_LOGD(TAG, "CCCD discovery start failed: %d", rc);
        disconnect_from_callback_();
    }
}

int BleClient::on_dsc_disc(uint16_t conn_handle, const ble_gatt_error* error,
                           uint16_t chr_val_handle, const ble_gatt_dsc* dsc,
                           uint32_t generation) {
    try {
    if (!connection_snapshot_matches_(conn_handle, generation) ||
        chr_val_handle != notify_val_handle_.load()) return 0;
    if (!error) {
        ESP_LOGD(TAG, "dsc disc callback missing error status");
        disconnect_from_callback_();
        return 0;
    }
    if (error->status == BLE_HS_EDONE) {
        const uint16_t cccd = cccd_handle_.load();
        if (cccd == 0) {
            ESP_LOGD(TAG, "CCCD (0x2902) not found for notify chr — cannot subscribe");
            disconnect_from_callback_();
            return 0;
        }
        uint8_t value[2] = {0x01, 0x00};   // 0x0001 = enable notifications (BLE_GATT_SUB_NOTIFY)
        void* generation_arg = reinterpret_cast<void*>(static_cast<uintptr_t>(generation));
        int rc = ble_gattc_write_flat(conn_handle, cccd,
                                       value, sizeof(value), subscribe_write_cb,
                                       generation_arg);
        if (rc != 0) {
            ESP_LOGD(TAG, "subscribe notify failed: %d", rc);
            disconnect_from_callback_();
            return 0;
        }
        ESP_LOGD(TAG, "CCCD subscription write queued (handle %d)", cccd);
        return 0;
    }
    if (error->status != 0) {
        ESP_LOGD(TAG, "CCCD discovery error: %d", error->status);
        disconnect_from_callback_();
        return 0;
    }
    if (!dsc) return 0;
    // First 0x2902 at/after the notify value handle is that characteristic's CCCD.
    if (cccd_handle_.load() == 0 && ble_uuid_cmp(&dsc->uuid.u, &CCCD_UUID.u) == 0) {
        cccd_handle_.store(dsc->handle);
        ESP_LOGD(TAG, "found CCCD at handle %d", dsc->handle);
    }
    return 0;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "on_dsc_disc exception (dropping connection): %s", e.what());
        disconnect_from_callback_();
        return 0;
    } catch (...) {
        ESP_LOGE(TAG, "on_dsc_disc unknown exception (dropping connection)");
        disconnect_from_callback_();
        return 0;
    }
}

int BleClient::on_subscribe_write(uint16_t conn_handle, const ble_gatt_error* error,
                                  uint32_t generation) {
    try {
        if (!connection_snapshot_matches_(conn_handle, generation)) return 0;
        if (!error || error->status != 0) {
            ESP_LOGD(TAG, "CCCD subscription write failed: %d", error ? error->status : -1);
            disconnect_from_callback_();
            return 0;
        }
        if (!on_connected_) {
            ESP_LOGE(TAG, "CCCD subscribed but connected callback is unavailable");
            disconnect_from_callback_();
            return 0;
        }

        bool canceled = false;
        {
            // Linearize CCCD completion with deadline cancellation. If stop_connecting() wins,
            // this callback never calls on_connected(true); if completion wins, a later stop sees
            // the published GAP link and invalidates/terminates it before returning.
            tk::SemGuard intent(intent_mutex_, 0);
            if (!intent || !tk::ble::connect_attempt_may_advance(
                               want_connect_.load(),
                               connection_snapshot_matches_(conn_handle, generation))) {
                canceled = true;
            } else {
                // vehicle_loop owns the possibly throwing connection transition. The host only
                // enqueues this fixed event; complete_ready() publishes the token after the
                // consumer reports a successful link state transition.
                if (!on_connected_(connected_context_, true, conn_handle, generation) ||
                    !tk::ble::connect_attempt_may_advance(
                         want_connect_.load(),
                         connection_snapshot_matches_(conn_handle, generation))) {
                    canceled = true;
                }
            }
        }
        if (canceled) {
            ready_generation_.store(tk::ble::kNoReadyGeneration);
            disconnect_from_callback_();
            return 0;
        }
        ESP_LOGD(TAG, "BLE link deferred after CCCD (handle %d, generation %lu)",
                 cccd_handle_.load(), static_cast<unsigned long>(generation));
        // vehicle-command exchanges the ATT MTU right after subscribing (ble.go). At the default
        // MTU of 23 every vehicle response arrives as a run of 20-byte notifications, and a run cut
        // short desynchronizes the length-prefix framer (#437). Writes keep the 20-byte payload
        // until BLE_GAP_EVENT_MTU raises it; a failed start or exchange only keeps that payload
        // and never gates readiness.
        if (!mtu_exchange_disabled_.load()) {
            void* generation_arg = reinterpret_cast<void*>(static_cast<uintptr_t>(generation));
            const int mtu_rc = ble_gattc_exchange_mtu(conn_handle, mtu_exchange_cb, generation_arg);
            if (mtu_rc != 0) {
                ESP_LOGD(TAG, "ATT MTU exchange not started (%d); keeping 20-byte writes", mtu_rc);
            }
        }
        return 0;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "subscribe completion exception (dropping connection): %s", e.what());
        ready_generation_.store(tk::ble::kNoReadyGeneration);
        disconnect_from_callback_();
        return 0;
    } catch (...) {
        ESP_LOGE(TAG, "subscribe completion exception (dropping connection)");
        ready_generation_.store(tk::ble::kNoReadyGeneration);
        disconnect_from_callback_();
        return 0;
    }
}

int BleClient::on_mtu_exchange(uint16_t conn_handle, const ble_gatt_error* error, uint16_t mtu,
                               uint32_t generation) {
    try {
        const int status = error ? error->status : -1;
        if (status == BLE_HS_ETIMEOUT) {
            // NimBLE terminates a link whose GATT procedure times out. A vehicle that never
            // answered the request would otherwise drop every connection after the procedure
            // timeout, so later connections skip the exchange until the next boot.
            mtu_exchange_disabled_.store(true);
            ESP_LOGW(TAG, "ATT MTU exchange timed out; not retried until reboot");
            return 0;
        }
        if (!connection_snapshot_matches_(conn_handle, generation)) return 0;
        // BLE_GAP_EVENT_MTU (on_gap_event) raises the write payload. The negotiated value is
        // logged at INFO only when it differs from the last one, so it stays visible in the
        // Syslog without one line per reconnect.
        if (status != 0) {
            ESP_LOGD(TAG, "ATT MTU exchange failed (%d); keeping 20-byte writes", status);
        } else if (logged_mtu_.exchange(mtu) != mtu) {
            ESP_LOGI(TAG, "ATT MTU %u negotiated", static_cast<unsigned>(mtu));
        }
        return 0;
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "MTU exchange completion exception: %s", e.what());
        return 0;
    } catch (...) {
        ESP_LOGE(TAG, "MTU exchange completion exception");
        return 0;
    }
}
