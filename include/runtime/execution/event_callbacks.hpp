#pragma once

#include "agent/callbacks.hpp"
#include "runtime/execution/event_channel.hpp"

#include <chrono>
#include <memory>

inline RunCallbacks make_event_run_callbacks(const std::shared_ptr<EventChannel>& pipe,
                                             std::function<void(const SessionEvent&)> observe = {}) {
    auto publish = [pipe, observe = std::move(observe)](json event) {
        if (pipe) {
            auto payload = pipe->push(std::move(event));
            if (observe)
                observe(*payload);
        } else if (observe) {
            // An adapter that already buffers output need not retain a second
            // replay history when no transport subscribes to this run.
            const SessionEvent payload(std::move(event));
            observe(payload);
        }
    };
    RunCallbacks cbs;
    cbs.on_text = [publish](const std::string& text) {
        publish({{"type", "text"}, {"content", text}});
    };
    cbs.on_thinking = [publish](const std::string& text) {
        publish({{"type", "thinking"}, {"content", text}});
    };
    cbs.on_tool_call_event = [publish](const ToolCallbackEvent& event) {
        // The start time lets a client that joins later show how long it has run.
        publish(
            {{"type", "tool_call"},
             {"id", event.id},
             {"item_id", event.item_id},
             {"name", event.name},
             {"args", event.args},
             {"created_at_ms",
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()}});
    };
    cbs.on_tool_result_event = [publish](const ToolCallbackEvent& event) {
        publish({{"type", "tool_result"},
                 {"id", event.id},
                 {"item_id", event.item_id},
                 {"name", event.name},
                 {"result", event.result},
                 {"args", event.args}});
    };
    cbs.on_notice = [publish](const json& message) {
        publish({{"type", "notice"}, {"message", message}});
    };
    cbs.on_steer = [publish](const json& message) {
        publish({{"type", "steered"}, {"message", message}});
    };
    return cbs;
}

// Existing local viewers consume every event. Shared streams can mark only
// the additional callbacks as live detail without changing common events.
inline RunCallbacks make_live_run_callbacks(const std::shared_ptr<EventChannel>& pipe,
                                            const std::function<void(const SessionEvent&)>& observe = {},
                                            SessionEvent::Detail detail = SessionEvent::Detail::Standard) {
    auto callbacks = make_event_run_callbacks(pipe, observe);
    auto publish = [pipe, observe, detail](json event) {
        auto payload = pipe->push(std::move(event), detail);
        if (observe)
            observe(*payload);
    };
    callbacks.on_request_start = [publish] {
        publish({{"type", "request_start"}});
    };
    callbacks.on_request_end = [publish, detail](bool pending, const std::string& text) {
        publish({{"type", "request_end"},
                 {detail == SessionEvent::Detail::Live ? "has_pending_tools" : "ok", pending},
                 {"content", text}});
    };
    callbacks.on_retry = [publish](int attempt, int total, const std::string& error) {
        publish({{"type", "retry"}, {"attempt", attempt}, {"total", total}, {"error", error}});
    };
    callbacks.on_error = [publish](const std::string& error, const std::string& provider_setup) {
        json event = {{"type", "error"}, {"content", error}};
        if (!provider_setup.empty())
            event["provider_setup"] = provider_setup;
        publish(std::move(event));
    };
    callbacks.on_tool_start = [publish](const std::string& name) {
        publish({{"type", "tool_start"}, {"name", name}});
    };
    callbacks.on_tool_output = [publish](const std::string& name, const std::string& id, const std::string& text) {
        publish({{"type", "tool_output"}, {"name", name}, {"id", id}, {"content", text}});
    };
    return callbacks;
}
