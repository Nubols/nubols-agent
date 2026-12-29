#pragma once

#include "agent/runner.hpp"
#include "runtime/execution/event_callbacks.hpp"

// Publish the same lifecycle for direct, queued and hook turns. The final
// boundary follows the history checkpoint so readers can reload immediately.
inline RunCallbacks start_live_turn(const std::shared_ptr<EventChannel>& channel, const std::string& id, size_t history_size) {
    channel->push({{"type", "live_run_start"}, {"run_id", id}, {"history_size", history_size}}, SessionEvent::Detail::Live);
    auto callbacks = make_live_run_callbacks(channel, {}, SessionEvent::Detail::Live);
    callbacks.on_error_event = [channel](const std::string& plain, const std::string& markdown, const std::string& provider_setup) {
        channel->push({{"type", "run_error"}, {"plain", plain}, {"markdown", markdown}, {"provider_setup", provider_setup}},
                      SessionEvent::Detail::Live);
    };
    return callbacks;
}

inline void end_live_turn(EventChannel& channel, const std::string& id, const TurnResult& result) {
    const char* status = result.status == TurnStatus::Cancelled ? "cancelled" : result.completed() ? "done" : "failed";
    channel.push(
        {{"type", "live_run_end"}, {"run_id", id}, {"status", status}, {"error_code", result.error_code}, {"error", result.error}},
        SessionEvent::Detail::Live);
}
