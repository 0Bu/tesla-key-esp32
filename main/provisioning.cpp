#include "stack_watch.hpp"
#include "provisioning.hpp"
#include "ota_update.hpp"      // request-owned setup save/restart lease
#include "logic/http_body.hpp" // http_body_read() — reassemble a multi-segment POST body

#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <exception>
#include <memory>
#include <new>
#include <string>
#include <string_view>

#include <unistd.h>

#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_netif_defaults.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_timer.h"
#if defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag_vfs.h"
#include "hal/usb_serial_jtag_ll.h"
#elif defined(CONFIG_ESP_CONSOLE_UART) && CONFIG_ESP_CONSOLE_UART
#include "driver/uart.h"
#include "driver/uart_vfs.h"
#endif
#include "lwip/sockets.h"
#include "logic/vin.hpp"
#include "logic/effect_reply.hpp"
#include <type_traits>
#include "logic/captive.hpp"
#include "logic/device_hostname.hpp"
#include "logic/improv_serial.hpp"
#include "logic/setup_portal.hpp"
#include "logic/wifi_credentials.hpp"
#include "config_blob.hpp"
#include "net.hpp"
#include "platform.hpp"
#include "boot_fatal.hpp"
#include "task_config.hpp"

static const char* TAG = "provisioning";
static const char* AP_SSID = "tesla-key-esp32-setup";

static NvsStorageAdapter* g_cfg = nullptr;

static void provisioning_boot_require(esp_err_t err, const char* component) {
    if (err == ESP_OK) return;
    ESP_LOGE(TAG, "%s failed: %s", component, esp_err_to_name(err));
    boot_fatal(component);
}

// ─── HTML form ──────────────────────────────────────────────────────────────

// Captive-portal setup page — embedded pre-gzipped (main/www/setup.html → setup.html.gz at
// build time, EMBED_FILES; see main/CMakeLists.txt). Served with Content-Encoding: gzip;
// length is end-start (a binary blob, not a NUL-terminated C string).
extern const uint8_t setup_html_gz_start[] asm("_binary_setup_html_gz_start");
extern const uint8_t setup_html_gz_end[]   asm("_binary_setup_html_gz_end");

// ─── x-www-form-urlencoded parsing ───────────────────────────────────────────

static bool url_decode(std::string_view in, std::string& out) {
    out.clear();
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        char c = in[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%') {
            if (i + 2 >= in.size()) return false;
            auto hex = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return -1;
            };
            const int high = hex(in[i + 1]);
            const int low = hex(in[i + 2]);
            if (high < 0 || low < 0) return false;
            const char decoded = static_cast<char>(high * 16 + low);
            if (decoded == '\0') return false;
            out += decoded;
            i += 2;
        } else {
            if (c == '\0') return false;
            out += c;
        }
    }
    return true;
}

static bool form_field(std::string_view body, std::string_view key, std::string& out) {
    out.clear();
    size_t pos = body.find(key);
    while (pos != std::string_view::npos) {
        const size_t equals = pos + key.size();
        // Require an exact field boundary and '=' after the complete key; a substring such as
        // `old_ssid=` must never be accepted as the requested `ssid=` field.
        if ((pos == 0 || body[pos - 1] == '&') &&
            equals < body.size() && body[equals] == '=') {
            const size_t start = equals + 1;
            const size_t end = body.find('&', start);
            return url_decode(body.substr(start, end == std::string_view::npos
                                                     ? std::string_view::npos
                                                     : end - start),
                              out);
        }
        pos = body.find(key, pos + 1);
    }
    return true;  // An omitted field remains the empty value and is validated by its caller.
}

// ─── HTTP handlers ────────────────────────────────────────────────────────────

static esp_err_t form_get(httpd_req_t* req) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::CaptiveHttp);

  try {
    // The portal only auto-pops if the joining OS's connectivity probe gets the answer THAT OS
    // keys on — iOS asks for captive.apple.com/hotspot-detect.html, Android for /generate_204,
    // Windows for /connecttest.txt. Answering all of them with 200 + the page (what this did
    // before) is a heuristic: iOS infers a portal from the unexpected body, Android may simply
    // leave the network "no internet" and never open anything. A 302 + Location is the one answer
    // all three understand, so the probe paths get that and the browser that follows it gets the
    // page. The decision is the host-tested logic/captive.hpp; the portal address is written in
    // one place there for both the DNS answer and this Location header.
    if (tk::captive_reply_for(req->uri, /*setup_mode=*/true) == tk::CaptiveReply::Redirect) {
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", tk::CAPTIVE_PORTAL_URI);
        // A redirect's body is empty, so no Content-Encoding here: these paths are walked by
        // minimal HTTP clients rather than browsers, and handing one a gzip header with nothing to
        // decode is how a probe ends up undecided instead of redirected.
        return httpd_resp_send(req, nullptr, 0);
    }
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    const size_t len = setup_html_gz_end - setup_html_gz_start;
    return httpd_resp_send(req, (const char*)setup_html_gz_start, len);
  } catch (...) {
    // This is an httpd C callback. A future throwing helper must degrade to a valid handler
    // return rather than unwinding through the server task.
    return ESP_ERR_NO_MEM;
  }
}

struct PortalSaveContext {
    OtaConfigRestartGuard restart{};
    tk::EffectReplyState effect{};
};
static_assert(std::is_nothrow_default_constructible<PortalSaveContext>::value &&
              std::is_nothrow_destructible<PortalSaveContext>::value,
              "portal context must not throw outside its callback catch");

static esp_err_t portal_save_send(httpd_req_t* req, PortalSaveContext& context,
                                  const char* status, const char* type, const char* body) noexcept {
    if (context.effect.terminal) return ESP_FAIL;
    context.effect.terminal = true;
    try {
        esp_err_t result = httpd_resp_set_status(req, status);
        if (result != ESP_OK) return result;
        result = httpd_resp_set_type(req, type);
        if (result != ESP_OK) return result;
        return httpd_resp_sendstr(req, body);
    } catch (...) { return ESP_FAIL; }
}

static esp_err_t portal_save_result(httpd_req_t* req, PortalSaveContext& context) noexcept {
    if (!context.effect.success())
        return portal_save_send(req, context, "500 Internal Server Error", "text/plain",
            "configuration write outcome unknown; no restart requested");
    if (context.effect.terminal) return ESP_FAIL;
    context.effect.terminal = true;
    try {
        esp_err_t result = httpd_resp_set_status(req, "200 OK");
        if (result != ESP_OK) return result;
        result = httpd_resp_set_type(req, "text/html");
        if (result != ESP_OK) return result;
        static constexpr char prefix[] =
            "<!doctype html><meta charset=utf-8><body style='font-family:system-ui'>"
            "<h2>Saved &#9989;</h2>";
        result = httpd_resp_send_chunk(req, prefix, sizeof(prefix) - 1);
        if (result != ESP_OK) return result;
        const bool warning = tk::config_image_warning(context.effect.image);
        result = httpd_resp_sendstr_chunk(req, warning ? "<p id=firmware-warning>" : "<p>");
        if (result != ESP_OK) return result;
        const char* message = warning
            ? tk::config_commit_reason(context.effect.image)
            : "Configuration saved for the next boot. Rebooting to connect to your WiFi.";
        result = httpd_resp_send_chunk(req, message, std::strlen(message));
        if (result != ESP_OK) return result;
        result = httpd_resp_sendstr_chunk(req, "</p>");
        if (result != ESP_OK) return result;
        return httpd_resp_send_chunk(req, nullptr, 0);
    } catch (...) { return ESP_FAIL; }
}

static void portal_save_continue(PortalSaveContext& context) noexcept {
    if (context.effect.take_continuation() != tk::ReplyContinuation::SuccessfulConfigRestart ||
        !context.restart.owns_gate()) return;
    try {
        vTaskDelay(pdMS_TO_TICKS(1000));
        tk::stack_watch_sample(tk::StackWatch::CaptiveHttp); // before terminal effect
        esp_restart();
    } catch (...) { /* never retry or unwind into the httpd C callback */ }
}

static esp_err_t save_post_impl(httpd_req_t* req, PortalSaveContext& context) {
    static constexpr size_t kSaveBodyMaxBytes = 1024;
    const size_t raw_len = req->content_len;
    if (raw_len == 0) {
        (void)portal_save_send(req, context, "400 Bad Request", "text/plain", "empty form");
        return ESP_FAIL;
    }

    // Fixed stack storage: the full 1024-byte wire limit plus one mandatory terminator byte.
    // A 1025-byte Content-Length is rejected before recv, so the terminator never leaves the array.
    std::array<char, kSaveBodyMaxBytes + 1> body{};
    if (!tk::http_body_fits_buffer(raw_len, body.size())) {
        (void)portal_save_send(req, context, "400 Bad Request", "text/plain", "oversized form");
        return ESP_FAIL;
    }
    const int len = static_cast<int>(raw_len);
    // Reassemble the whole body: httpd_req_recv may return only the first TCP segment, so a single
    // recv could persist a truncated ssid/pass/vin. Loop until content_len (absolute deadline) —
    // logic/http_body.hpp. The reader writes the terminator only after all `len` bytes arrive.
    int got = tk::http_body_read(body.data(), body.size(), len,
        [req](char* dst, size_t want) -> tk::BodyChunk {
            int r = httpd_req_recv(req, dst, want);
            if (r == HTTPD_SOCK_ERR_TIMEOUT) return { tk::BodyRecv::Timeout, 0 };
            if (r <= 0)                      return { tk::BodyRecv::Error,   0 };
            return { tk::BodyRecv::Data, static_cast<size_t>(r) };
        }, []() -> uint64_t { return static_cast<uint64_t>(esp_timer_get_time()) / 1000ULL; });
    if (got < 0 || got != len) {
        // Prevent IDF's request cleanup from draining a slow residual body.
        (void)shutdown(httpd_req_to_sockfd(req), SHUT_RD);
        (void)portal_save_send(req, context, "400 Bad Request", "text/plain", "recv failed");
        return ESP_FAIL;
    }
    if (tk::http_body_has_embedded_nul(body.data(), static_cast<size_t>(got))) {
        (void)portal_save_send(req, context, "400 Bad Request", "text/plain", "invalid NUL in form");
        return ESP_FAIL;
    }
    const std::string_view body_view(body.data(), static_cast<size_t>(got));

    std::string ssid;
    std::string pass;
    std::string vin;
    if (!form_field(body_view, "ssid", ssid) ||
        !form_field(body_view, "pass", pass) ||
        !form_field(body_view, "vin", vin)) {
        (void)portal_save_send(req, context, "400 Bad Request", "text/plain", "invalid form encoding");
        return ESP_FAIL;
    }

    const tk::WifiCredentialError wifi_error = tk::wifi_credentials_error(ssid, pass);
    if (wifi_error != tk::WifiCredentialError::None) {
        std::string message = "<p>";
        message += tk::wifi_credentials_reason(wifi_error);
        message += ". <a href=/>Back</a>.</p>";
        return portal_save_send(req, context, "200 OK", "text/html", message.c_str());
    }

    // Normalise + validate like /set_vin (trim, uppercase, tk::vin_is_plausible) — the
    // setup page's JS filters too, but a POST without it could otherwise persist a
    // 17-char-but-implausible VIN that silently disables pairing at boot.
    size_t vs = vin.find_first_not_of(" \t\r\n");
    size_t ve = vin.find_last_not_of(" \t\r\n");
    vin = (vs == std::string::npos) ? std::string{} : vin.substr(vs, ve - vs + 1);
    for (char& c : vin) c = (char)std::toupper((unsigned char)c);

    if (!vin.empty() && !tk::vin_is_plausible(vin)) {
        return portal_save_send(req, context, "200 OK", "text/html",
            "<p>VIN must be 17 valid characters. <a href=/>Back</a>.</p>");
    }

    tk::ConfigBlob cfg;
    if (!tk::cfg_load_for_update(*g_cfg, cfg)) {
        // The legacy mirrors cannot vouch for the stored VIN or service settings, and the
        // portal must not rewrite an identity from them. Leave the stored data alone.
        return portal_save_send(req, context, "503 Service Unavailable", "text/html",
            "<p>The stored configuration is unreadable, so nothing was changed. The device must "
            "be recovered over USB instead of being overwritten from stale data. "
            "<a href=/>Back</a>.</p>");
    }
    // The captive portal runs before VehicleController exists, so it cannot transactionally
    // rotate the private key and sessions. It may set the first VIN or retain the current one,
    // but changing an established vehicle identity here would bind the old key/session to a new
    // car. Use /set_vin on the running firmware for that destructive, confirmed transaction.
    if (!cfg.vin.empty() && !vin.empty() && vin != cfg.vin) {
        return portal_save_send(req, context, "409 Conflict", "text/html",
            "<p>An existing VIN cannot be changed from recovery setup because key rotation is "
            "not available yet. Reconnect using the saved VIN, then change it in the device UI. "
            "<a href=/>Back</a>.</p>");
    }

    if (!vin.empty() && vin != cfg.vin) {
        // Safe Mode can reach setup before finishing an armed identity transaction. A first
        // VIN saved here could later be rolled back by that journal. Network-only saves remain
        // available; only proven journal absence permits a new identity value.
        std::string journal;
        const auto journal_state = g_cfg->load_str_state(tk::nvs_contract::kVinTransition, journal);
        if (journal_state != tk::NvsStringLoadState::Missing) {
            return portal_save_send(req, context,
                journal_state == tk::NvsStringLoadState::Error ? "503 Service Unavailable" : "409 Conflict",
                "text/html", "<p>VIN recovery is pending or unreadable, so the VIN was not changed. "
                "Leave VIN blank to save network settings, then finish identity recovery. "
                "<a href=/>Back</a>.</p>");
        }
    }

    if (!context.restart.try_begin())
        return portal_save_send(req, context, "409 Conflict", "text/plain", tk::kConfigRestartBusyReason);

    // Persist the whole form as ONE atomic entry, and reboot only if that write succeeds.
    //
    // This used to be three independent NVS writes (ssid, pass, vin). Checking each return value —
    // which it did — reports a tear but cannot undo the writes that already landed, and a power cut
    // between two of them reports nothing at all: the device then comes up with a new SSID beside
    // the old password, joins nothing, and can only be fixed over USB. One CRC-checked blob is
    // all-or-nothing across both failure modes (logic/config_store.hpp).
    // Commit the typed credentials AND retire any rollback state left over from an earlier
    // /set_wifi attempt: a stale armed backup would otherwise let a later failure of THESE fresh
    // credentials restore an unrelated older network (logic/config_store.hpp).
    tk::config_apply_setup_wifi(cfg, ssid, pass);
    if (!vin.empty()) cfg.vin = vin;
    // No rollback backup from HERE: the form replaces the stored pair outright. First-time setup
    // has nothing to fall back to, and arming one would mean a failed first attempt "restores" an
    // empty configuration — this same portal, one reboot later. In the retrying portal the stored
    // pair is still retried until the form is saved; saving is the explicit choice to replace it.

    context.effect.attempting(tk::RequestEffect::Configuration);
    if (!tk::cfg_save(*g_cfg, cfg)) return portal_save_result(req, context);
    context.effect.succeeded();
    context.effect.continuation = tk::ReplyContinuation::SuccessfulConfigRestart;
    // The setup portal never confirms an image. Preserve the queried state before any log/reply.
    context.effect.image = ota_config_image_state(context.restart);
    ESP_LOGI(TAG, "setup configuration saved; automatic restart requested");
    return portal_save_result(req, context);
}

static esp_err_t save_post(httpd_req_t* req) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::CaptiveHttp);

    PortalSaveContext context{};
    esp_err_t result = ESP_FAIL;
    try {
        result = save_post_impl(req, context);
    } catch (...) {
        // Keep the owner and committed outcome alive through outer catch and continuation.
        result = context.effect.needs_effect_reply()
            ? portal_save_result(req, context)
            : portal_save_send(req, context, "503 Service Unavailable", "text/plain", "out of memory");
    }
    portal_save_continue(context);
    return result;
}

// ─── Captive-portal DNS ───────────────────────────────────────────────────────
// Answers every A query with the portal address so phones (incl. iOS Captive Network
// Assistant) detect a captive portal and auto-open the setup form. The reply is built by the
// host-tested tk::build_captive_dns_reply(); malformed or unsupported queries are dropped.
// The task stops within about a second once s_dns_stop is set (the receive timeout re-checks it).

static std::atomic<bool> s_dns_stop{false};
static std::atomic<bool> s_dns_running{false};

static void dns_task(void*) {
    tk::stack_watch_sample(tk::StackWatch::CaptiveDns); // current task at entry
    tk::StackWatchScope f135_task_exit(tk::StackWatch::CaptiveDns);

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        ESP_LOGW(TAG, "DNS socket failed");
        s_dns_running.store(false);
        tk::stack_watch_sample(tk::StackWatch::CaptiveDns); // no C++ unwind on delete
        vTaskDelete(nullptr);
        return;
    }

    sockaddr_in addr{};
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons(53);
    if (bind(sock, (sockaddr*)&addr, sizeof(addr)) < 0) {
        ESP_LOGW(TAG, "DNS bind failed");
        close(sock);
        s_dns_running.store(false);
        tk::stack_watch_sample(tk::StackWatch::CaptiveDns); // no C++ unwind on delete
        vTaskDelete(nullptr);
        return;
    }
    timeval timeout{};
    timeout.tv_sec = 1;
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0) {
        // Without the timeout the task could not see the stop flag and would outlive the portal,
        // answering LAN DNS queries with the portal address. The form stays reachable by address.
        ESP_LOGW(TAG, "DNS receive timeout not set — captive DNS off");
        close(sock);
        s_dns_running.store(false);
        tk::stack_watch_sample(tk::StackWatch::CaptiveDns); // no C++ unwind on delete
        vTaskDelete(nullptr);
        return;
    }

    // Both buffers live on this task's stack (4096 B): the task exists only while the portal runs,
    // so a static reply would cost internal DRAM for the whole uptime.
    uint8_t buf[512];
    uint8_t reply[tk::kCaptiveDnsReplyMax];
    while (!s_dns_stop.load()) {
        tk::StackWatchScope f135_iteration_exit(tk::StackWatch::CaptiveDns);
        sockaddr_in src{};
        socklen_t srclen = sizeof(src);
        const int n = recvfrom(sock, buf, sizeof(buf), 0, (sockaddr*)&src, &srclen);
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            vTaskDelay(pdMS_TO_TICKS(100));  // a persistent socket error must not spin this task
            continue;
        }
        if (n <= 0) continue;  // receive timeout: re-check the stop flag
        const size_t len = tk::build_captive_dns_reply(buf, static_cast<size_t>(n), reply, sizeof(reply));
        if (len) sendto(sock, reply, len, 0, (sockaddr*)&src, srclen);
    }
    close(sock);
    s_dns_running.store(false);
    tk::stack_watch_sample(tk::StackWatch::CaptiveDns); // no C++ unwind on delete
    vTaskDelete(nullptr);
}

// ─── Portal lifecycle ─────────────────────────────────────────────────────────

struct SetupPortal {
    esp_netif_t*   ap_netif = nullptr;
    httpd_handle_t server   = nullptr;
};

// Bring up the setup AP, its HTTP form and captive DNS.
//
// keep_station: the WiFi driver already runs the station from net_start_wifi(), with its netif and
// event handlers. The portal then joins it as APSTA, so the stored credentials can be retried in
// the background, instead of tearing the station down for an AP-only portal.
// When keep_station is false but the station driver is already running (e.g., an unpersisted
// WiFi rollback handing over to the terminal portal), disarm the station and switch the running
// driver directly to WIFI_MODE_AP instead of calling esp_wifi_init() again (ESP_ERR_INVALID_STATE).
static SetupPortal portal_open(NvsStorageAdapter& config_store, bool keep_station) {
    g_cfg = &config_store;
    SetupPortal portal;
    const bool driver_running = keep_station || tk::net_wifi_station_started();
    const tk::PortalWifiPlan wifi_plan = tk::portal_wifi_open_plan(keep_station, driver_running);
    if (wifi_plan == tk::PortalWifiPlan::SwitchRunningDriverToAp) {
        tk::net_wifi_disarm_station();
        const esp_err_t stop_err = esp_wifi_stop();
        if (stop_err != ESP_OK && stop_err != ESP_ERR_WIFI_NOT_STARTED) {
            provisioning_boot_require(stop_err, "setup WiFi stop");
        }
    }

    tk::net_init();
    const esp_netif_config_t ap_config = ESP_NETIF_DEFAULT_WIFI_AP();
    portal.ap_netif = esp_netif_new(&ap_config);
    if (!portal.ap_netif) boot_fatal("setup AP network interface");
    provisioning_boot_require(esp_netif_attach_wifi_ap(portal.ap_netif), "setup AP network interface");
    provisioning_boot_require(esp_wifi_set_default_wifi_ap_handlers(), "setup AP network interface");

    if (wifi_plan == tk::PortalWifiPlan::InitAndStartAp) {
        wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
        provisioning_boot_require(esp_wifi_init(&cfg), "setup WiFi driver initialization");
    }

    wifi_config_t ap{};
    strncpy((char*)ap.ap.ssid, AP_SSID, sizeof(ap.ap.ssid) - 1);
    ap.ap.ssid_len       = strlen(AP_SSID);
    ap.ap.channel        = 1;
    ap.ap.max_connection = 4;
    ap.ap.authmode       = WIFI_AUTH_OPEN;   // open network for easy setup

    // The portal is the sole WiFi setup path; with stored credentials the station stays beside it.
    provisioning_boot_require(
        esp_wifi_set_mode(wifi_plan == tk::PortalWifiPlan::AddApToRunningStation
                              ? WIFI_MODE_APSTA
                              : WIFI_MODE_AP),
        "setup AP mode");
    provisioning_boot_require(esp_wifi_set_config(WIFI_IF_AP, &ap), "setup AP configuration");
    if (wifi_plan != tk::PortalWifiPlan::AddApToRunningStation) {
        provisioning_boot_require(esp_wifi_start(), "setup AP start");
    }

    ESP_LOGI(TAG, "Setup AP up. Join WiFi '%s' and open %s", AP_SSID, tk::CAPTIVE_PORTAL_URI);

    httpd_config_t hcfg   = HTTPD_DEFAULT_CONFIG();
    // Save parsing, atomic config persistence and logging share this task. Reserve headroom
    // beyond the SDK's 4096-byte default; the CaptiveHttp runtime mark remains separate evidence.
    hcfg.stack_size = 6144;
    hcfg.recv_wait_timeout = tk::BODY_RECV_TIMEOUT_SECONDS;
    hcfg.uri_match_fn     = httpd_uri_match_wildcard;
    hcfg.max_uri_handlers = 4;
    if (httpd_start(&portal.server, &hcfg) != ESP_OK) {
        boot_fatal("setup HTTP server");
    }

    httpd_uri_t save = { .uri = "/save", .method = HTTP_POST,
                         .handler = save_post, .user_ctx = nullptr };
    // Wildcard GET → form (also serves captive-portal probe requests)
    httpd_uri_t form = { .uri = "/*", .method = HTTP_GET,
                         .handler = form_get, .user_ctx = nullptr };
    if (httpd_register_uri_handler(portal.server, &save) != ESP_OK ||
        httpd_register_uri_handler(portal.server, &form) != ESP_OK) {
        ESP_LOGE(TAG, "setup portal handler registration failed; halting setup mode");
        httpd_stop(portal.server);
        boot_fatal("setup HTTP handlers");
    }

    // Redirect phones only after the entire HTTP surface is ready. Otherwise an orphaned DNS
    // task could keep pointing clients at a portal that failed to start.
    s_dns_stop.store(false);
    s_dns_running.store(true);
    if (xTaskCreate(dns_task, "captive_dns", 4096, nullptr, tk::kPrioCaptiveDns, nullptr) != pdPASS) {
        s_dns_running.store(false);
        ESP_LOGW(TAG, "captive DNS task not started — portal still reachable at %s", tk::CAPTIVE_PORTAL_IP);
    }
    return portal;
}

// Stop advertising the setup AP: captive DNS, the form's HTTP server, then the AP interface. The
// station keeps running for background retries; an AP-only driver is stopped and released.
// Returns false while the AP is still up; the caller reports it with tk::portal_close_failed() and
// retries after the backoff (idempotent).
static bool portal_close_ap(SetupPortal& portal, bool keep_station) {
    s_dns_stop.store(true);
    for (int i = 0; i < 30 && s_dns_running.load(); ++i) vTaskDelay(pdMS_TO_TICKS(100));
    if (portal.server) {
        const esp_err_t stop_err = httpd_stop(portal.server);
        if (stop_err != ESP_OK) {
            // A failed stop can leave the server running. Retain its handle and retry through
            // the existing close backoff before allowing the normal port-80 server to start.
            ESP_LOGW(TAG, "setup HTTP server not stopped: %s", esp_err_to_name(stop_err));
            return false;
        }
        portal.server = nullptr;
    }
    if (keep_station) {
        const esp_err_t mode_err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (mode_err != ESP_OK) {
            // Retain the netif until the AP has stopped.
            ESP_LOGW(TAG, "setup AP not switched off: %s", esp_err_to_name(mode_err));
            return false;
        }
    } else {
        // This AP owns the whole WiFi driver. Keep Ethernet's event loop/netif substrate alive,
        // but release the radio and its heap before normal wired boot continues.
        const esp_err_t stop_wifi = esp_wifi_stop();
        if (stop_wifi != ESP_OK && stop_wifi != ESP_ERR_WIFI_NOT_STARTED) {
            ESP_LOGW(TAG, "setup WiFi not stopped: %s", esp_err_to_name(stop_wifi));
            return false;
        }
        const esp_err_t deinit_wifi = esp_wifi_deinit();
        if (deinit_wifi != ESP_OK) {
            ESP_LOGW(TAG, "setup WiFi not released: %s", esp_err_to_name(deinit_wifi));
            return false;
        }
    }
    // The mode switch posts WIFI_EVENT_AP_STOP; its default handler stops the DHCP server through
    // this netif. Give the event task (higher priority) the chance to run it before the netif is
    // destroyed, so the DHCP server is not left running on a freed interface.
    vTaskDelay(pdMS_TO_TICKS(200));
    if (portal.ap_netif) {
        esp_netif_destroy_default_wifi(portal.ap_netif);
        portal.ap_netif = nullptr;
    }
    return true;
}

static uint32_t portal_ap_clients() {
    wifi_sta_list_t stations{};
    return esp_wifi_ap_get_sta_list(&stations) == ESP_OK ? static_cast<uint32_t>(stations.num) : 0;
}

// ─── Improv Wi-Fi Serial (first-time setup over USB only) ────────────────────
// Runs strictly inside terminal provisioning_run() on the idle main task when no WiFi
// credentials are stored in NVS. Normal operation never allocates this state, installs no
// extra task, and incurs zero runtime heap overhead.

struct ImprovSession {
    tk::ImprovParser parser{};
    uint8_t          tx_buf[tk::kImprovMaxPacketBytes] = {};
    uint8_t          rx_buf[64] = {};
    wifi_config_t    sta_cfg{};
    char             ssid_buf[33] = {};
    char             pass_buf[65] = {};
    char             url_buf[64]  = {};
    esp_netif_t*     sta_netif = nullptr;
    bool             sta_ready = false;
    std::atomic<int> sta_got_ip{0};
    std::atomic<int> sta_disconnects{0};
    std::atomic<int> sta_last_reason{0};
};

static void improv_zero_mem(void* ptr, size_t len) noexcept {
    volatile uint8_t* p = static_cast<volatile uint8_t*>(ptr);
    for (size_t i = 0; i < len; ++i) p[i] = 0;
}

static void improv_console_init() noexcept {
#if defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    // Keep binary TX intact (no \n -> \r\n expansion). RX bypasses VFS via usb_serial_jtag_ll
    // because ESP-IDF's non-driver VFS read() returns EWOULDBLOCK unconditionally under O_NONBLOCK.
    usb_serial_jtag_vfs_set_tx_line_endings(ESP_LINE_ENDINGS_LF);
#elif defined(CONFIG_ESP_CONSOLE_UART) && CONFIG_ESP_CONSOLE_UART
    const auto console_uart = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
    if (!uart_is_driver_installed(console_uart)) {
        if (uart_driver_install(console_uart, 512, 0, 0, nullptr, 0) == ESP_OK) {
            uart_vfs_dev_use_driver(CONFIG_ESP_CONSOLE_UART_NUM);
        }
    }
    (void)uart_vfs_dev_port_set_tx_line_endings(CONFIG_ESP_CONSOLE_UART_NUM, ESP_LINE_ENDINGS_LF);
#endif
}

static ssize_t improv_read_rx(uint8_t* dst, size_t cap) noexcept {
#if defined(CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG) && CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    return static_cast<ssize_t>(usb_serial_jtag_ll_read_rxfifo(dst, static_cast<uint32_t>(cap)));
#elif defined(CONFIG_ESP_CONSOLE_UART) && CONFIG_ESP_CONSOLE_UART
    const auto console_uart = static_cast<uart_port_t>(CONFIG_ESP_CONSOLE_UART_NUM);
    if (!uart_is_driver_installed(console_uart)) return 0;
    return static_cast<ssize_t>(uart_read_bytes(console_uart, dst, cap, 0));
#else
    (void)dst;
    (void)cap;
    return 0;
#endif
}

static void improv_write_raw(const uint8_t* data, size_t len) noexcept {
    if (!data || len == 0) return;
    flockfile(stdout);
    (void)fflush(stdout);
    size_t sent = 0;
    int retries = 0;
    while (sent < len && retries < 20) {
        const ssize_t n = write(STDOUT_FILENO, data + sent, len - sent);
        if (n > 0) {
            sent += static_cast<size_t>(n);
            retries = 0;
            continue;
        }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            ++retries;
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        break;
    }
    funlockfile(stdout);
}

static void improv_send_state(ImprovSession& s, tk::ImprovState state) noexcept {
    const size_t n = tk::improv_encode_state(state, s.tx_buf, sizeof(s.tx_buf));
    improv_write_raw(s.tx_buf, n);
}

static void improv_send_error(ImprovSession& s, tk::ImprovError err) noexcept {
    const size_t n = tk::improv_encode_error(err, s.tx_buf, sizeof(s.tx_buf));
    improv_write_raw(s.tx_buf, n);
}

static void improv_send_rpc_result(ImprovSession& s, tk::ImprovRpc cmd,
                                   const std::string_view* strings, size_t count) noexcept {
    const size_t n = tk::improv_encode_rpc_result(cmd, strings, count, s.tx_buf, sizeof(s.tx_buf));
    improv_write_raw(s.tx_buf, n);
}

static void improv_fail_ready(ImprovSession& s, tk::ImprovError err) noexcept {
    improv_send_error(s, err);
    improv_send_state(s, tk::ImprovState::Ready);
}

static bool improv_ensure_sta(ImprovSession& s) noexcept {
    if (s.sta_ready) return true;
    // On the unpersisted-rollback path into provisioning_run(), net_start_wifi() already created
    // and attached WIFI_STA_DEF; reuse it instead of failing on a duplicate netif key.
    esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    const bool created = (netif == nullptr);
    if (created) {
        const esp_netif_config_t sta_config = ESP_NETIF_DEFAULT_WIFI_STA();
        netif = esp_netif_new(&sta_config);
        if (!netif) return false;
        if (esp_netif_attach_wifi_station(netif) != ESP_OK) {
            esp_netif_destroy_default_wifi(netif);
            return false;
        }
    }
    if (esp_wifi_set_default_wifi_sta_handlers() != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_APSTA) != ESP_OK) {
        if (created) esp_netif_destroy_default_wifi(netif);
        return false;
    }
    s.sta_netif = netif;
    s.sta_ready = true;
    return true;
}

static void improv_sta_event_handler(void* arg, esp_event_base_t base, int32_t id, void* data) {
    tk::StackWatchScope f135_callback_exit(tk::StackWatch::WifiEvent);
    try {
        auto* sess = static_cast<ImprovSession*>(arg);
        if (!sess) return;
        if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
            sess->sta_got_ip.store(1);
        } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
            if (data) {
                const auto* ev = static_cast<const wifi_event_sta_disconnected_t*>(data);
                sess->sta_last_reason.store(static_cast<int>(ev->reason));
            }
            sess->sta_disconnects.fetch_add(1);
        }
    } catch (...) {
        // Event loop C callback: never unwind into ESP-IDF.
    }
}

static bool improv_reason_is_fast_fail(int reason) noexcept {
    return reason == WIFI_REASON_AUTH_FAIL ||
           reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_HANDSHAKE_TIMEOUT ||
           reason == WIFI_REASON_NO_AP_FOUND ||
           reason == WIFI_REASON_MIC_FAILURE;
}

static void improv_handle_device_info(ImprovSession& s) noexcept {
    const esp_app_desc_t* desc = esp_app_get_description();
    const std::string_view ver = (desc && desc->version[0] != '\0') ? desc->version : "unknown";
    const std::string_view fields[4] = {
        tk::kDeviceHostname,
        ver,
        TK_PLATFORM,
        tk::kDeviceHostname,
    };
    improv_send_rpc_result(s, tk::ImprovRpc::GetDeviceInfo, fields, 4);
}

static void improv_scan_fail(ImprovSession& s) noexcept {
    improv_send_error(s, tk::ImprovError::Unknown);
    improv_send_rpc_result(s, tk::ImprovRpc::GetWifiNetworks, nullptr, 0);
}

static void improv_handle_scan(ImprovSession& s) noexcept {
    static constexpr uint16_t kMaxScanAps = 12;
    if (!improv_ensure_sta(s)) {
        improv_scan_fail(s);
        return;
    }

    wifi_scan_config_t scan_cfg{};
    scan_cfg.show_hidden = false;
    if (esp_wifi_scan_start(&scan_cfg, /*block=*/true) != ESP_OK) {
        improv_scan_fail(s);
        return;
    }

    uint16_t count = kMaxScanAps;
    std::unique_ptr<wifi_ap_record_t[]> aps(new (std::nothrow) wifi_ap_record_t[kMaxScanAps]);
    if (!aps || esp_wifi_scan_get_ap_records(&count, aps.get()) != ESP_OK) {
        (void)esp_wifi_clear_ap_list();
        improv_scan_fail(s);
        return;
    }

    char rssi_buf[8];
    for (uint16_t i = 0; i < count; ++i) {
        const char* raw_ssid = reinterpret_cast<const char*>(aps[i].ssid);
        const size_t ssid_len = strnlen(raw_ssid, sizeof(aps[i].ssid));
        if (ssid_len == 0) continue;
        const std::string_view ssid(raw_ssid, ssid_len);
        const std::string_view rssi = tk::improv_format_rssi(aps[i].rssi, rssi_buf, sizeof(rssi_buf));
        const std::string_view auth = (aps[i].authmode == WIFI_AUTH_OPEN) ? "NO" : "YES";
        const std::string_view entry[3] = {ssid, rssi, auth};
        improv_send_rpc_result(s, tk::ImprovRpc::GetWifiNetworks, entry, 3);
    }
    improv_send_rpc_result(s, tk::ImprovRpc::GetWifiNetworks, nullptr, 0);
}

static void improv_handle_wifi_settings(ImprovSession& s,
                                        NvsStorageAdapter& config_store,
                                        std::string_view raw_ssid,
                                        std::string_view raw_pass) noexcept {
    // Keep restart ownership and commit state outside try so a post-commit failure never releases
    // the gate or returns to setup mode with mutated NVS.
    OtaConfigRestartGuard restart{};
    bool committed = false;
    struct SecretWipeGuard {
        ImprovSession& sess;
        ~SecretWipeGuard() noexcept {
            sess.parser.reset();
            improv_zero_mem(sess.pass_buf, sizeof(sess.pass_buf));
            improv_zero_mem(sess.sta_cfg.sta.password, sizeof(sess.sta_cfg.sta.password));
        }
    } wipe_guard{s};

    try {
        if (tk::wifi_credentials_error(raw_ssid, raw_pass) != tk::WifiCredentialError::None) {
            improv_fail_ready(s, tk::ImprovError::InvalidRpc);
            return;
        }
        // Copy out of the parser buffer before any subsequent read/parse work.
        std::memcpy(s.ssid_buf, raw_ssid.data(), raw_ssid.size());
        s.ssid_buf[raw_ssid.size()] = '\0';
        std::memcpy(s.pass_buf, raw_pass.data(), raw_pass.size());
        s.pass_buf[raw_pass.size()] = '\0';
        const std::string_view ssid(s.ssid_buf, raw_ssid.size());
        const std::string_view pass(s.pass_buf, raw_pass.size());

        improv_send_error(s, tk::ImprovError::None);
        improv_send_state(s, tk::ImprovState::Provisioning);

        if (!improv_ensure_sta(s)) {
            improv_fail_ready(s, tk::ImprovError::Unknown);
            return;
        }

        // Disconnect any lingering STA session before zeroing counters and registering callbacks
        // so asynchronous ASSOC_LEAVE events from an earlier attempt cannot pollute this trial.
        (void)esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(50));
        s.sta_got_ip.store(0);
        s.sta_disconnects.store(0);
        s.sta_last_reason.store(0);

        struct StaAttemptGuard {
            esp_event_handler_instance_t wifi_h = nullptr;
            esp_event_handler_instance_t ip_h   = nullptr;
            bool disconnect_on_exit             = true;
            void detach_events() noexcept {
                if (ip_h) {
                    (void)esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_h);
                    ip_h = nullptr;
                }
                if (wifi_h) {
                    (void)esp_event_handler_instance_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_h);
                    wifi_h = nullptr;
                }
            }
            ~StaAttemptGuard() noexcept {
                detach_events();
                if (disconnect_on_exit) (void)esp_wifi_disconnect();
            }
        } attempt_guard{};

        if (esp_event_handler_instance_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED,
                                                improv_sta_event_handler, &s, &attempt_guard.wifi_h) != ESP_OK ||
            esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                improv_sta_event_handler, &s, &attempt_guard.ip_h) != ESP_OK) {
            improv_fail_ready(s, tk::ImprovError::Unknown);
            return;
        }

        std::memset(&s.sta_cfg, 0, sizeof(s.sta_cfg));
        static_assert(sizeof(s.sta_cfg.sta.ssid) == 32 && sizeof(s.sta_cfg.sta.password) == 64);
        std::memcpy(s.sta_cfg.sta.ssid, ssid.data(), ssid.size());
        std::memcpy(s.sta_cfg.sta.password, pass.data(), pass.size());
        s.sta_cfg.sta.threshold.authmode = pass.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
        s.sta_cfg.sta.scan_method        = WIFI_ALL_CHANNEL_SCAN;
        s.sta_cfg.sta.sort_method        = WIFI_CONNECT_AP_BY_SIGNAL;

        if (esp_wifi_set_config(WIFI_IF_STA, &s.sta_cfg) != ESP_OK ||
            esp_wifi_connect() != ESP_OK) {
            improv_fail_ready(s, tk::ImprovError::UnableToConnect);
            return;
        }

        static constexpr int64_t kConnectTimeoutUs = 15LL * 1000LL * 1000LL;
        const int64_t started_us = esp_timer_get_time();
        int handled_disconnects = 0;
        bool connected = false;
        while ((esp_timer_get_time() - started_us) < kConnectTimeoutUs) {
            tk::stack_watch_sample(tk::StackWatch::Main);
            if (s.sta_got_ip.load() != 0) {
                connected = true;
                break;
            }
            const int disc = s.sta_disconnects.load();
            if (disc > handled_disconnects) {
                handled_disconnects = disc;
                const int reason = s.sta_last_reason.load();
                if (handled_disconnects >= 2 && improv_reason_is_fast_fail(reason)) break;
                if (handled_disconnects >= 3) break;
                vTaskDelay(pdMS_TO_TICKS(400));
                if (s.sta_got_ip.load() != 0) { connected = true; break; }
                const esp_err_t rc = esp_wifi_connect();
                if (rc != ESP_OK && rc != ESP_ERR_WIFI_CONN) break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }

        if (!connected) {
            improv_fail_ready(s, tk::ImprovError::UnableToConnect);
            return;
        }

        if (!restart.try_begin()) {
            improv_fail_ready(s, tk::ImprovError::Unknown);
            return;
        }

        // Load ConfigBlob on heap under the restart gate to keep stack compact and avoid TOCTOU.
        std::unique_ptr<tk::ConfigBlob> cfg(new (std::nothrow) tk::ConfigBlob{});
        if (!cfg || !tk::cfg_load_for_update(config_store, *cfg)) {
            improv_fail_ready(s, tk::ImprovError::Unknown);
            return;
        }

        tk::config_apply_setup_wifi(*cfg, ssid, pass);
        if (!tk::cfg_save(config_store, *cfg)) {
            improv_fail_ready(s, tk::ImprovError::Unknown);
            return;
        }
        restart.seal();
        committed = true;
        attempt_guard.disconnect_on_exit = false;
    } catch (...) {
        if (!committed) {
            improv_fail_ready(s, tk::ImprovError::Unknown);
            return;
        }
    }

    if (!committed) return;
    try {
        static constexpr std::string_view kHttpPrefix  = "http://";
        static constexpr std::string_view kLocalSuffix = ".local";
        constexpr std::string_view host(tk::kDeviceHostname);
        constexpr size_t url_len = kHttpPrefix.size() + host.size() + kLocalSuffix.size();
        static_assert(url_len < sizeof(s.url_buf));
        std::memcpy(s.url_buf, kHttpPrefix.data(), kHttpPrefix.size());
        std::memcpy(s.url_buf + kHttpPrefix.size(), host.data(), host.size());
        std::memcpy(s.url_buf + kHttpPrefix.size() + host.size(), kLocalSuffix.data(), kLocalSuffix.size());
        const std::string_view url_field[1] = {std::string_view(s.url_buf, url_len)};
        improv_send_state(s, tk::ImprovState::Provisioned);
        improv_send_rpc_result(s, tk::ImprovRpc::SendWifiSettings, url_field, 1);
        (void)fsync(STDOUT_FILENO);
        ESP_LOGI(TAG, "Improv Serial WiFi saved; restarting into normal mode");
    } catch (...) {
        // Post-commit reply/logging is best-effort; committed NVS still requires restart.
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    tk::stack_watch_sample(tk::StackWatch::Main);
    esp_restart();
    for (;;) vTaskDelay(pdMS_TO_TICKS(10000));
}

static void improv_poll_once(ImprovSession& s, NvsStorageAdapter& config_store) noexcept {
    // Bound RX work per tick so noisy/floating UART0 RX can never starve IDLE or trip the TWDT.
    static constexpr int kMaxReadsPerTick = 4;
    for (int reads = 0; reads < kMaxReadsPerTick; ++reads) {
        const ssize_t n = improv_read_rx(s.rx_buf, sizeof(s.rx_buf));
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; ++i) {
            tk::ImprovCommand cmd{};
            const tk::ImprovFeedStatus st = s.parser.feed(s.rx_buf[i], cmd);
            switch (st) {
                case tk::ImprovFeedStatus::NeedMore:
                    break;
                case tk::ImprovFeedStatus::ChecksumError:
                case tk::ImprovFeedStatus::InvalidPacket:
                    improv_send_error(s, tk::ImprovError::InvalidRpc);
                    break;
                case tk::ImprovFeedStatus::UnknownCommand:
                    improv_send_error(s, tk::ImprovError::UnknownRpc);
                    break;
                case tk::ImprovFeedStatus::ValidCommand:
                    switch (cmd.command) {
                        case tk::ImprovRpc::GetCurrentState:
                            improv_send_state(s, tk::ImprovState::Ready);
                            break;
                        case tk::ImprovRpc::GetDeviceInfo:
                            improv_handle_device_info(s);
                            break;
                        case tk::ImprovRpc::GetWifiNetworks:
                            improv_handle_scan(s);
                            return;
                        case tk::ImprovRpc::SendWifiSettings:
                            improv_handle_wifi_settings(s, config_store, cmd.ssid, cmd.password);
                            return;
                    }
                    break;
            }
        }
    }
}

// ─── Entry points ───────────────────────────────────────────────────────────

void provisioning_run(NvsStorageAdapter& config_store) {
    portal_open(config_store, /*keep_station=*/false);
    std::unique_ptr<ImprovSession> improv(new (std::nothrow) ImprovSession{});
    if (improv) improv_console_init();
    // Never returns — the device stays in setup mode until the form or Improv Serial reboots it.
    while (true) {
        tk::StackWatchScope f135_portal_wait_exit(tk::StackWatch::Main);
        if (improv) {
            improv_poll_once(*improv, config_store);
            vTaskDelay(pdMS_TO_TICKS(10));
        } else {
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
}

void provisioning_run_with_retry(NvsStorageAdapter& config_store) {
    const bool retry_station = tk::net_wifi_station_started();
    if (!retry_station && !tk::net_eth_started()) {
        // Physical Ethernet detection alone survives failed driver construction. Only a running
        // station or successfully started wired driver can recover without the setup form.
        ESP_LOGW(TAG, "stored WiFi credentials unusable — setup portal without retry");
        provisioning_run(config_store);
    }
    SetupPortal portal = portal_open(config_store, retry_station);
    ESP_LOGW(TAG, "setup portal open; waiting for network recovery");
    // The host-tested logic/setup_portal.hpp defers its attempts under an AP client before the cap;
    // station-event retries remain independent. Close requests at idle/open-time limits use backoff
    // on failure. This loop samples inputs once a second using the 64-bit timer.
    tk::PortalState state{};
    bool ap_open = true;
    const int64_t opened_us = esp_timer_get_time();
    for (;;) {
        tk::StackWatchScope f135_portal_retry_exit(tk::StackWatch::Main);
        vTaskDelay(pdMS_TO_TICKS(1000));
        const uint32_t now_s = static_cast<uint32_t>((esp_timer_get_time() - opened_us) / 1000000);
        const uint32_t clients = ap_open ? portal_ap_clients() : 0;
        switch (tk::portal_step(state, {tk::net_is_up(), ap_open, clients, now_s, retry_station})) {
            case tk::PortalAction::AttemptStation:
                ESP_LOGI(TAG, "retrying the stored WiFi network (attempt %u)", (unsigned)state.attempts);
                tk::net_wifi_retry_station();
                break;
            case tk::PortalAction::CloseAp:
                ESP_LOGW(TAG, "closing the open setup AP (open %u s, idle %u s); retries continue, "
                              "and a power cycle reopens it", (unsigned)now_s,
                         (unsigned)(now_s - state.idle_since_s));
                if (portal_close_ap(portal, retry_station)) ap_open = false;
                else tk::portal_close_failed(state, now_s);
                break;
            case tk::PortalAction::Leave:
                // Fail closed: the boot continues (normal web server, BLE) only once the open AP
                // is down; a failed close is retried with backoff (logic/setup_portal.hpp).
                if (ap_open && !portal_close_ap(portal, retry_station)) {
                    tk::portal_close_failed(state, now_s);
                    break;
                }
                ESP_LOGI(TAG, "network up via %s — leaving the setup portal", tk::net_link_str(tk::net_kind()));
                return;
            case tk::PortalAction::None:
                break;
        }
    }
}
