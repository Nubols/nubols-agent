#pragma once

#include "agent/callbacks.hpp"
#include "runtime/execution/run_context.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"
#include "util/json.hpp"

#include <atomic>
#include <string>

using json = nebula::Json;

struct PendingToolCall {
    std::string name;
    std::string id;
    std::string item_id;
    json args;
    json responses_state = nullptr;
};

struct ToolExecutionResult {
    bool return_to_caller = false;
};

enum class ToolPermissionDecision {
    Allow,
    Ask,
    Deny,
};

ToolPermissionDecision tool_permission_for_call(const Session& session, const std::string& tool_name);

// Tool calls executing right now: name, session, run_id, seconds (for the server log).
json running_tool_calls();

ToolExecutionResult execute_tool_call(const PendingToolCall& call, json& messages, const RunCallbacks& cbs,
                                      const std::string& session_name, const std::string& run_id, std::atomic<bool>* stop_flag,
                                      RunContextScope& run_context);
