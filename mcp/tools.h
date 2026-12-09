#pragma once
#include <nlohmann/json.hpp>

namespace rc {
using json = nlohmann::json;
// Handles one JSON-RPC message; returns null json for notifications.
json HandleRpc(const json& msg);
// Says goodbye to every connected agent (called when the MCP client closes stdin).
void ShutdownTargets();
} // namespace rc
