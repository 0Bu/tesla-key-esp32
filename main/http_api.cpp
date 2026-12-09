// evcc-facing HTTP API — the TeslaBleHttpProxy-compatible routes:
//   POST /api/1/vehicles/{VIN}/command/{CMD}
//   GET  /api/1/vehicles/{VIN}/vehicle_data
//   GET  /api/1/vehicles/{VIN}/body_controller_state
//   GET  /api/proxy/1/version
// Dispatched from handle_all in http_server.cpp (inside its try/catch OOM guard).

#include "http_handlers.hpp"
#include "logic/json_syntax.hpp"
#include "json_input_validation.hpp"
#include "logic/command_result.hpp"   // outcome text shared with the MCP tools/call path
#include "logic/vehicle_data.hpp"
#include "platform.hpp"
#include "status_json_emitter.hpp"  // shared cJSON visitor — same seam /status uses
#include <esp_log.h>
#include <esp_app_desc.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <cstdlib>
#include <string>

static const char* TAG = "http_server";

// Derived from PROJECT_VER (project root version.txt) so the reported version,
// the built firmware filename, and the web-installer manifest never drift apart.
static const char* fw_version() {
    static char buf[40] = {0};
    if (buf[0] == '\0') {
        snprintf(buf, sizeof(buf), "%s-esp32", esp_app_get_description()->version);
    }
    return buf;
}

static constexpr const char* kVehiclePrefix = "/api/1/vehicles/";

static const char* uri_path_end(const char* uri) {
    const char* query = uri ? strchr(uri, '?') : nullptr;
    return query ? query : (uri ? uri + strlen(uri) : nullptr);
}

// Parse exactly /api/1/vehicles/{VIN}/command/{CMD}. The central classifier already admits only
// this route shape; this second full anchor keeps the handler safe if it is ever called directly
// and prevents a matching substring inside an unrelated path.
static bool parse_uri(const char* uri, char* vin_out, size_t vin_sz,
                      char* cmd_out, size_t cmd_sz) {
    if (!uri || strncmp(uri, kVehiclePrefix, strlen(kVehiclePrefix)) != 0) return false;
    const char* path_end = uri_path_end(uri);
    const char* vin_start = uri + strlen(kVehiclePrefix);
    const char* command = strchr(vin_start, '/');
    static constexpr const char* kCommand = "/command/";
    if (!command || command >= path_end ||
        strncmp(command, kCommand, strlen(kCommand)) != 0) return false;
    size_t vin_len = command - vin_start;
    if (vin_len == 0 || vin_len >= vin_sz) return false;
    strncpy(vin_out, vin_start, vin_len);
    vin_out[vin_len] = '\0';
    const char* cmd_start = command + strlen(kCommand);
    size_t cmd_len = static_cast<size_t>(path_end - cmd_start);
    if (cmd_len == 0 || cmd_len >= cmd_sz) return false;
    if (memchr(cmd_start, '/', cmd_len) != nullptr) return false;
    strncpy(cmd_out, cmd_start, cmd_len);
    cmd_out[cmd_len] = '\0';
    return true;
}

// Parse exactly /api/1/vehicles/{VIN}{suffix}, allowing only a trailing query string.
static bool parse_vin_route(const char* uri, const char* suffix,
                            char* vin_out, size_t vin_sz) {
    if (!uri || !suffix ||
        strncmp(uri, kVehiclePrefix, strlen(kVehiclePrefix)) != 0) return false;
    const char* path_end = uri_path_end(uri);
    const char* vin_start = uri + strlen(kVehiclePrefix);
    const char* slash = strchr(vin_start, '/');
    if (!slash || slash >= path_end) return false;
    size_t vin_len = static_cast<size_t>(slash - vin_start);
    if (vin_len == 0 || vin_len >= vin_sz) return false;
    const size_t suffix_len = strlen(suffix);
    if (static_cast<size_t>(path_end - slash) != suffix_len ||
        strncmp(slash, suffix, suffix_len) != 0) return false;
    strncpy(vin_out, vin_start, vin_len);
    vin_out[vin_len] = '\0';
    return true;
}

static bool request_vin_matches(const char* vin) {
    return g_vehicle && vin && g_vehicle->vin() == vin;
}

// Parse one REST integer argument against the shared command registry. Optional values keep
// the TeslaBleHttpProxy-compatible default, but an api_required value (charging_amps) must be
// present and parseable. Any supplied value must be an in-range integer: silently truncating or
// clamping executes a different command than the controller requested while reporting success.
static bool json_int_arg(const cJSON* obj, const tk::CmdArg& arg,
                         int& out, const char*& problem) {
    const cJSON* j = obj ? cJSON_GetObjectItemCaseSensitive(obj, arg.api_key) : nullptr;
    if (!j) {
        out = arg.api_default;
        if (arg.api_required) {
            problem = "missing required argument";
            return false;
        }
        return true;
    }

    double d;
    if (!tk::json_command_number(j, d)) {
        problem = "invalid argument";
        return false;
    }
    if (!std::isfinite(d) || std::trunc(d) != d) {
        problem = "integer required";
        return false;
    }
    if (!tk::strict_rest_int(d, arg, out)) {
        problem = "argument out of range";
        return false;
    }
    return true;
}

static bool json_bool_arg(const cJSON* obj, const tk::CmdArg& arg,
                          bool& out, const char*& problem) {
    const cJSON* j = obj ? cJSON_GetObjectItemCaseSensitive(obj, arg.api_key) : nullptr;
    if (!j) {
        out = (arg.api_default != 0);
        if (arg.api_required) {
            problem = "missing required argument";
            return false;
        }
        return true;
    }
    if (!cJSON_IsBool(j)) {
        problem = "invalid argument";
        return false;
    }
    out = cJSON_IsTrue(j);
    return true;
}

// ─── POST /api/1/vehicles/{VIN}/command/{CMD} ─────────────────────────────────

bool is_command_route(const char* uri) {
    char vin[64], cmd[64];
    return parse_uri(uri, vin, sizeof(vin), cmd, sizeof(cmd));
}

[[gnu::noinline]] static esp_err_t send_command_result(GuardedReq rq, bool ok,
                                                       const char* cmd, const char* vin,
                                                       const std::string& err, tk::CommandNoOp no_op) {
    // The runner already normalizes accepted no-ops for the current command. The shared
    // diagnostic text cannot promote a failed command to an HTTP success.
    const char* reason = !ok && tk::is_nominal_already_set(err)
        ? tk::uncertain_command_reason() : tk::command_result_text(ok, err);
    if (ok && no_op != tk::CommandNoOp::None) reason = tk::command_noop_text(no_op);
    return send_effect_json(rq, ok ? 200 : 502,
                            make_response(ok, cmd, vin, reason,
                                          ok ? tk::command_noop_code(no_op) : nullptr));
}

esp_err_t handle_command(GuardedReq rq) {
    httpd_req_t* req = rq.req();
    char vin[64], cmd[64];
    if (!parse_uri(req->uri, vin, sizeof(vin), cmd, sizeof(cmd))) {
        return send_json(req, 400, make_response(false, "unknown", "?", "invalid URI"));
    }
    if (!request_vin_matches(vin)) {
        return send_json(req, 404, make_response(false, cmd, vin, "vehicle VIN mismatch"));
    }
    const tk::CmdInfo* info = tk::cmd_from_api_name(cmd);
    if (!info) {
        return send_json(req, 404, make_response(false, cmd, vin, "unknown command"));
    }
    ESP_LOGI(TAG, "CMD %s", info->api_name);

    // Parse the body once. Empty is valid for no-argument and legacy-optional commands.
    // evcc's generic boolean setter sends the JSON scalar true for charge_start and wake_up
    // and false for charge_stop; the shared registry policy admits exactly those three
    // compatibility forms while keeping every other non-object body invalid.
    tk::BodyReadResult body = read_body_result(req);
    if (body.status == tk::BodyReadStatus::TooLarge) {
        return send_json(req, tk::body_read_http_status(body.status),
                         make_response(false, cmd, vin, "request body too large"));
    }
    if (body.status == tk::BodyReadStatus::NoMemory) {
        return send_json(req, tk::body_read_http_status(body.status),
                         make_response(false, cmd, vin, "out of memory"));
    }
    if (body.status == tk::BodyReadStatus::ReceiveFailed) {
        return send_json(req, tk::body_read_http_status(body.status),
                         make_response(false, cmd, vin, "request body read failed"));
    }

    std::unique_ptr<char, decltype(&free)> body_owner(body.data, &free);
    tk::JsonOwner json;
    if (body.status == tk::BodyReadStatus::Ok) {
        const auto materialized = tk::json_materialize<cJSON>(
            body.data, req->content_len, [](const char* text) { return cJSON_Parse(text); }, tk::kJsonMaxRequestValues);
        if (materialized.status == tk::JsonMaterializeStatus::Malformed) {
            return send_json(req, 400, make_response(false, cmd, vin, "invalid JSON"));
        }
        if (materialized.status == tk::JsonMaterializeStatus::TooDeep) {
            return send_json(req, 400, make_response(false, cmd, vin, "JSON nesting too deep"));
        }
        if (materialized.status == tk::JsonMaterializeStatus::UnsupportedNul) {
            return send_json(req, 400,
                             make_response(false, cmd, vin, "JSON NUL escape not supported"));
        }
        if (materialized.status == tk::JsonMaterializeStatus::TooManyValues) {
            return send_json(req, 400, make_response(false, cmd, vin, "too many JSON values"));
        }
        if (materialized.status == tk::JsonMaterializeStatus::NoMemory) {
            return send_json(req, 503, make_response(false, cmd, vin, "out of memory"));
        }
        json.reset(materialized.root);
    }
    // cJSON owns its own parsed tree; release the separate <=2 KiB receive buffer before any BLE
    // command or response allocation. Keeping both alive needlessly shrinks the largest contiguous
    // INTERNAL block at the most allocation-heavy point in this request.
    body_owner.reset();
    if (tk::has_duplicate_json_keys(json.get())) {
        return send_json(req, 400, make_response(false, cmd, vin, "duplicate JSON key"));
    }
    tk::RestBodyShape body_shape = tk::RestBodyShape::Empty;
    if (body.status == tk::BodyReadStatus::Ok) {
        if (cJSON_IsObject(json.get())) {
            body_shape = tk::RestBodyShape::Object;
        } else if (cJSON_IsBool(json.get())) {
            body_shape = cJSON_IsTrue(json.get()) ? tk::RestBodyShape::BoolTrue
                                           : tk::RestBodyShape::BoolFalse;
        } else {
            body_shape = tk::RestBodyShape::Other;
        }
    }
    if (!tk::rest_body_allowed(info->kind, body_shape)) {
        return send_json(req, 400, make_response(false, cmd, vin, "invalid JSON object"));
    }

    int  ival[tk::kCmdMaxArgs] = {};
    bool bval[tk::kCmdMaxArgs] = {};
    const char* problem = nullptr;
    const char* problem_key = nullptr;
    for (int i = 0; i < tk::kCmdMaxArgs; ++i) {
        const tk::CmdArg& a = info->args[i];
        if (a.type == tk::CmdArgType::None || !a.api_key) continue;
        if (a.type == tk::CmdArgType::Int) {
            if (!json_int_arg(json.get(), a, ival[i], problem)) {
                problem_key = a.api_key;
                break;
            }
        } else {
            if (!json_bool_arg(json.get(), a, bval[i], problem)) {
                problem_key = a.api_key;
                break;
            }
        }
    }
    if (problem) {
        char reason[96];
        snprintf(reason, sizeof(reason), "%s: %s", problem, problem_key);
        return send_json(req, 400, make_response(false, cmd, vin, reason));
    }

    // All command arguments now live in fixed local arrays. Drop the input-scaled parse tree before
    // the BLE round-trip (up to ~20 s) and before any response/error-string allocation.
    json.reset();
    rq.reply()->state.attempting(tk::RequestEffect::Command);
    tk::CommandNoOp no_op = tk::CommandNoOp::None;
    bool ok = execute_vehicle_command(*g_vehicle, info->kind, ival, bval, &no_op);
    if (ok) rq.reply()->state.succeeded(); // before fallible/global error-text sampling
    // Preserve the available diagnostic text for a rejection or reachability failure.
    // Like MCP tools/call, REST uses the command result text for the diagnostic.
    // The shared last error is sampled after the command completes and is used
    // only to explain the outcome. The request-local result above is the source
    // of truth for the HTTP success status.
    std::string err = g_vehicle->last_command_error();
    return send_command_result(rq, ok, cmd, vin, err, no_op);
}

// ─── GET /api/1/vehicles/{VIN}/vehicle_data ───────────────────────────────────

static esp_err_t send_evcc_vehicle_data_error(httpd_req_t* req, const char* error) {
    esp_err_t result = httpd_resp_set_status(req, "503 Service Unavailable");
    if (result != ESP_OK) return result;
    result = httpd_resp_set_type(req, "text/plain");
    if (result != ESP_OK) return result;
    result = httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (result != ESP_OK) return result;
    return httpd_resp_sendstr(req, error);
}

// Keep the emitter's stack frame separate from the live cache snapshots.
[[gnu::noinline]] static esp_err_t send_vehicle_data_json(
    httpd_req_t* req, const char* vin, const tk::VehicleDataEndpoints& endpoints,
    const ChargeStateResult& cs, const tk::VehicleClimateData& climate,
    const tk::VehicleDriveData& drive, tk::LinkState link, bool ok) {
    // Fleet API / TeslaBleHttpProxy envelope for successful reads and unclassified failures.
    tk::JsonBuilder json;
    tk::StatusJsonEmitter e(json);
    e.obj_begin("response");
    e.str("vin", vin);
    e.obj_begin("response");
    if (endpoints.charge_state) {
        e.obj_begin("charge_state");
        tk::emit_vehicle_charge_state(cs, link, e);
        e.obj_end();
    }
    if (endpoints.climate_state) {
        e.obj_begin("climate_state");
        tk::emit_vehicle_climate_state(climate, e);
        e.obj_end();
    }
    if (endpoints.drive_state) {
        e.obj_begin("drive_state");
        tk::emit_vehicle_drive_state(drive, e);
        e.obj_end();
    }
    e.obj_end();
    e.boolean("result", ok);
    e.str("reason", ok ? "success" : "stale or unavailable");
    e.obj_end();

    return send_json(req, ok ? 200 : 503, e.release());
}

esp_err_t handle_vehicle_data(GuardedReq rq) {
    httpd_req_t* req = rq.req();
    char vin[64] = {0};
    if (!parse_vin_route(req->uri, "/vehicle_data", vin, sizeof(vin)))
        return send_json(req, 400, make_response(false, "vehicle_data", "?", "invalid URI"));
    if (!request_vin_matches(vin))
        return send_json(req, 404, make_response(false, "vehicle_data", vin, "vehicle VIN mismatch"));
    const char* query = strchr(req->uri, '?');
    const auto endpoints = tk::parse_vehicle_data_endpoints(query ? query + 1 : "");
    static_assert(kQueryBufBytes == 128, "vehicle-data parser and HTTP query bound must agree");
    if (endpoints.empty() || endpoints.has_unsupported)
        return send_json(req, 400, make_response(false, "vehicle_data", vin, "invalid query or endpoint"));

    // Capture link_state() once so get_charge_state()'s Unreachable admission and
    // emit_vehicle_charge_state()'s Unreachable sanitization always judge the exact same snapshot.
    const auto link = g_vehicle->link_state();
    ChargeStateResult cs{};
    const bool cs_ok = endpoints.charge_state && g_vehicle->get_charge_state(cs, 20000, &link);
    tk::VehicleClimateData climate{};
    const bool cl_ok = endpoints.climate_state && g_vehicle->get_vehicle_climate(climate);
    const auto drive = endpoints.drive_state ? g_vehicle->get_cached_vehicle_drive() : tk::VehicleDriveData{};
    const bool dr_ok = tk::vehicle_drive_available(drive);
    const bool ok = tk::vehicle_data_available(endpoints, cs_ok, cl_ok, dr_ok);
    if (!ok) {
        const char* error = tk::evcc_vehicle_data_error(
            endpoints, link, endpoints.charge_state && !cs.valid && !g_vehicle->has_cached_charge_sample(),
            !climate.valid, !drive.valid);
        if (error) return send_evcc_vehicle_data_error(req, error);
    }

    return send_vehicle_data_json(req, vin, endpoints, cs, climate, drive, link, ok);
}

// ─── GET /api/1/vehicles/{VIN}/body_controller_state ─────────────────────────

esp_err_t handle_body_controller(GuardedReq rq) {
    httpd_req_t* req = rq.req();
    char vin[64] = {0};
    if (!parse_vin_route(req->uri, "/body_controller_state", vin, sizeof(vin)))
        return send_json(req, 400, make_response(false, "body_controller_state", "?", "invalid URI"));
    if (!request_vin_matches(vin))
        return send_json(req, 404, make_response(false, "body_controller_state", vin, "vehicle VIN mismatch"));

    VehicleStatusResult vs{};
    bool ok = g_vehicle->get_vehicle_status(vs, tk::ConnectOrigin::Foreground);

    tk::JsonBuilder json;
    cJSON* response = json.object(json.root(), "response");
    json.boolean(response, "result", ok);
    json.string(response, "vin", vin);

    if (ok) {
        cJSON* data = json.object(response, "data");
        json.string(data, "vehicle_lock_state", vs.lock_state.c_str());
        json.string(data, "vehicle_sleep_status", vs.sleep_status.c_str());
        json.string(data, "user_presence", vs.user_presence.c_str());
        json.string(response, "reason", "success");
    } else {
        json.string(response, "reason", "failed to retrieve vehicle status");
    }

    return send_json(req, 200, json.release());
}

// ─── GET /api/proxy/1/version ─────────────────────────────────────────────────

esp_err_t handle_version(GuardedReq rq) {
    httpd_req_t* req = rq.req();
    tk::JsonBuilder json;
    json.string(json.root(), "version", fw_version());
    json.string(json.root(), "platform", TK_PLATFORM);
    return send_json(req, 200, json.release());
}
