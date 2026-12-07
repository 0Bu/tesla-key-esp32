#pragma once

#include <cmath>
#include <cstring>

#include "command_registry.hpp"

// Pure, hardware-free core of the MCP endpoint (POST /mcp — see main/mcp_server.cpp):
// protocol-version negotiation, JSON-RPC method routing, and the integer-argument
// validation. The tool registry itself lives in logic/command_registry.hpp — ONE table
// shared with the REST /command dispatch (http_api.cpp), so the two surfaces can never
// disagree about names or argument bounds. Everything IDF/cJSON-coupled stays in
// mcp_server.cpp; keeping the decisions here lets the host mock build (test/) verify
// them without a board.
namespace tk {

// JSON-RPC 2.0 error codes used by the endpoint.
inline constexpr int kJsonRpcParseError     = -32700;
inline constexpr int kJsonRpcInvalidRequest = -32600;
inline constexpr int kJsonRpcMethodNotFound = -32601;
inline constexpr int kJsonRpcInvalidParams  = -32602;
inline constexpr int kJsonRpcInternalError  = -32603;

// MCP protocol revision this server speaks (Streamable HTTP transport, stateless,
// JSON responses only — no SSE, no sessions, no JSON-RPC batching). Newest first: index 0 is the
// answer when the client requests an unknown or older revision (2025-03-26 required JSON-RPC
// batching, which 2025-06-18 removed and which conflicts with bounded single-effect ESP32 replies).
inline constexpr const char* kMcpSupportedVersions[] = { "2025-06-18" };

inline bool mcp_protocol_version_supported(const char* value) {
    if (!value) return false;
    for (const char* v : kMcpSupportedVersions)
        if (std::strcmp(value, v) == 0) return true;
    return false;
}

inline const char* mcp_negotiate_version(const char* requested) {
    if (requested) {
        for (const char* v : kMcpSupportedVersions)
            if (std::strcmp(requested, v) == 0) return v;
    }
    return kMcpSupportedVersions[0];
}

// JSON-RPC method routing. Notification covers every "notifications/*" method — a
// notification carries no id and gets HTTP 202 with no body instead of a JSON-RPC reply.
enum class McpMethod {
    Initialize,
    ToolsList,
    ToolsCall,
    Ping,
    Notification,
    Unknown,
};

inline McpMethod mcp_method_from(const char* m) {
    if (!m) return McpMethod::Unknown;
    if (std::strcmp(m, "initialize") == 0) return McpMethod::Initialize;
    if (std::strcmp(m, "tools/list") == 0) return McpMethod::ToolsList;
    if (std::strcmp(m, "tools/call") == 0) return McpMethod::ToolsCall;
    if (std::strcmp(m, "ping")       == 0) return McpMethod::Ping;
    if (std::strncmp(m, "notifications/", std::strlen("notifications/")) == 0)
        return McpMethod::Notification;
    return McpMethod::Unknown;
}

// The MCP tool registry was here (enum McpTool + kMcpTools). It is now the MCP-visible
// half of tk::kCommands in logic/command_registry.hpp: rows with a non-null mcp_name are
// the selected Charging-Manager subset plus the cached get_vehicle_state. Expected
// role-denied commands carry mcp_name == nullptr and never reach tools/list; exposure
// alone does not prove per-vehicle acceptance. Descriptions stay terse — tools/list is the largest
// response and cJSON prints it into ONE contiguous heap block (see AGENTS.md).

// MCP advertises these arguments as JSON Schema `integer`. Accepting a fractional cJSON
// number and silently truncating it executes a different command than the client requested;
// silently clamping an out-of-range number has the same problem. Accepting NaN/Infinity
// (reachable through numeric strings and permissive parsers) can also reach an undefined int
// cast. Keep numeric-string compatibility in mcp_server.cpp, but validate before conversion.
inline bool mcp_integer_value(double d, int lo, int hi, int& out) {
    if (!std::isfinite(d) || std::trunc(d) != d ||
        d < static_cast<double>(lo) || d > static_cast<double>(hi)) {
        return false;
    }
    out = static_cast<int>(d);
    return true;
}

inline bool mcp_integer_syntax(double d) {
    return std::isfinite(d) && std::trunc(d) == d;
}

// The only numeric boolean spellings accepted by the MCP compatibility layer are exactly 0
// and 1. Values such as -1, 2, NaN and Infinity are not booleans and must be rejected.
inline bool mcp_bool_value(double d, bool& out) {
    if (!std::isfinite(d) || (d != 0.0 && d != 1.0)) return false;
    out = (d == 1.0);
    return true;
}

}  // namespace tk
