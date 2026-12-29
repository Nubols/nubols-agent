#pragma once
#include "util/json.hpp"
#include <string>

using json = nebula::Json;

// Types of events the agent understands
enum class EventType {
    Text,
    Thinking,      // internal reasoning — displayed dimly, never added to history
    ToolCallStart, // Name known; arguments are still streaming. Never executable.
    ToolCall,
    ExternalToolCall,   // Tool executed by an external ACP harness (display only).
    ExternalToolResult, // Completed result from an external ACP harness (display only).
    Usage,
    ResponsesReasoning, // Encrypted continuation state; never rendered as text.
    AnthropicAssistant, // Exact provider blocks for an in-progress tool continuation.
    Done,
    Error,
    End,
};

struct Event {
    EventType type;

    // Optional fields depending on type
    std::string text;

    std::string tool_name;
    std::string tool_id;
    std::string tool_item_id;
    json tool_args;

    std::string error;
    bool retryable = false;
    long long retry_after_ms = 0;
    int http_status = 0;
    // The user has to sign in to the provider, or set it up, before trying again.
    bool needs_setup = false;
    json usage = json::object();
    json protocol_data;

    // ---- Constructors ----
    static Event text_event(const std::string& t) {
        Event e;
        e.type = EventType::Text;
        e.text = t;
        return e;
    }

    static Event thinking_event(const std::string& t) {
        Event e;
        e.type = EventType::Thinking;
        e.text = t;
        return e;
    }

    static Event tool_start_event(const std::string& name, const std::string& id = "") {
        Event e;
        e.type = EventType::ToolCallStart;
        e.tool_name = name;
        e.tool_id = id;
        return e;
    }

    static Event tool_event(const std::string& name, const json& args, const std::string& id = "", const std::string& item_id = "") {
        Event e;
        e.type = EventType::ToolCall;
        e.tool_name = name;
        e.tool_id = id;
        e.tool_item_id = item_id;
        e.tool_args = args;
        return e;
    }

    static Event external_tool_call(const std::string& name, const json& args, const std::string& id = "") {
        Event e;
        e.type = EventType::ExternalToolCall;
        e.tool_name = name;
        e.tool_id = id;
        e.tool_args = args;
        return e;
    }

    static Event external_tool_result(const std::string& name, const json& args, const json& result, const std::string& id = "") {
        Event e;
        e.type = EventType::ExternalToolResult;
        e.tool_name = name;
        e.tool_id = id;
        e.tool_args = args;
        e.protocol_data = result;
        return e;
    }

    static Event usage_event(const json& usage) {
        Event e;
        e.type = EventType::Usage;
        e.usage = usage;
        return e;
    }

    static Event done_event() {
        Event e;
        e.type = EventType::Done;
        return e;
    }

    static Event error_event(const std::string& err, bool can_retry = false, long long retry_delay_ms = 0, int status = 0) {
        Event e;
        e.type = EventType::Error;
        e.error = err;
        e.retryable = can_retry;
        e.retry_after_ms = retry_delay_ms;
        e.http_status = status;
        return e;
    }

    // The text says what is wrong, not where to fix it: apps differ in that.
    static Event setup_error_event(const std::string& err) {
        Event e = error_event(err);
        e.needs_setup = true;
        return e;
    }

    static Event end_event() {
        Event e;
        e.type = EventType::End;
        return e;
    }
};
