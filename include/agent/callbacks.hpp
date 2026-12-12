#pragma once
#include "json.hpp"
#include <functional>
#include <string>
#include <vector>

struct ToolCallbackEvent {
    std::string name;
    std::string id;
    std::string item_id;
    nlohmann::json args = nlohmann::json::object();
    nlohmann::json result = nlohmann::json::object();
};

// Presentation belongs to callers; absent callbacks produce no output.
struct RunCallbacks {
    std::function<void()> on_request_start;
    // Next attempt number (1-based), total attempts, and the transient error.
    std::function<void(int, int, const std::string&)> on_retry;
    std::function<void(bool, const std::string&)> on_request_end;
    std::function<void(const std::string&)> on_error;
    // Shared streams can have both terminal and Markdown readers.
    std::function<void(const std::string& plain, const std::string& markdown)> on_error_event;
    std::function<void(const std::string&, const std::string&, const std::string&)> on_tool_output;
    std::function<void(const std::string&)> on_text;
    std::function<void(const std::string&)> on_thinking;
    std::function<void(const std::string&)> on_tool_start;
    // Fires just before a tool executes — lets the caller show a pending state.
    std::function<void(const std::string& name, const nlohmann::json& args)> on_tool_call;
    // Fires after execution with the full result object.
    std::function<void(const std::string& name, const nlohmann::json& result)> on_tool_result;
    // Full-fidelity events used by transports that need stable call identity.
    // When set, the executor uses these instead of the legacy callbacks above.
    std::function<void(const ToolCallbackEvent&)> on_tool_call_event;
    std::function<void(const ToolCallbackEvent&)> on_tool_result_event;
    // General user-input prompt. Blocks until the user picks an option.
    // Returns the chosen index (0-based), or -1 if cancelled/timed out.
    // When null, the run registry handles input.
    std::function<int(const std::string& prompt, const std::vector<std::string>& options)> on_user_input;
    // An automatic notice (a background terminal finished) was added to the
    // transcript during the turn; the message is the stored event.
    std::function<void(const nlohmann::json& message)> on_notice;
    // A message the user sent while this turn ran joined it before the next
    // model request; the message is the stored user message.
    std::function<void(const nlohmann::json& message)> on_steer;
};
