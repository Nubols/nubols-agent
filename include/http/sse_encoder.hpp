#pragma once
#include "runtime/execution/event_channel.hpp"
#include "util/tool_display.hpp"
#include <algorithm>
#include <vector>

inline std::string sse(const json& ev) {
    const auto type = ev.value("type", "");
    if (type == "tool_call" || type == "tool_result") {
        json wire = ev;
        wire["display"] = tool_display_metadata(ev.value("name", ""), ev.value("args", json::object()));
        if (type == "tool_result")
            wire.erase("args");
        return "data: " + wire.dump() + "\n\n";
    }
    return "data: " + ev.dump() + "\n\n";
}

// Wire details stay in the HTTP adapter, including heartbeats and the legacy
// completion sentinel. A closed channel produces no more frames.
inline std::string sse(const EventChannel::Read& read) {
    if (read.state == EventChannel::Read::State::Closed)
        return {};
    if (read.state == EventChannel::Read::State::Timeout)
        return ": heartbeat\n\n";
    const auto& event = *read.event;
    if (event.kind() != SessionEvent::Kind::Json) {
        const char* type = event.kind() == SessionEvent::Kind::Text ? "text" : "thinking";
        // Avoid JSON string copies and a chain of temporary SSE strings for
        // ordinary ASCII chunks. Non-ASCII still uses the JSON library's UTF-8
        // validation and escaping, preserving its error behavior.
        const auto& text = event.text();
        std::string wire;
        wire.reserve(text.size() + 64);
        wire = "data: {\"content\":";
        if (std::any_of(text.begin(), text.end(), [](unsigned char c) {
                return c >= 128;
            })) {
            wire += json(text).dump();
        } else {
            static constexpr char hex[] = "0123456789abcdef";
            wire += '"';
            for (unsigned char c : text) {
                switch (c) {
                case '"':
                    wire += "\\\"";
                    break;
                case '\\':
                    wire += "\\\\";
                    break;
                case '\b':
                    wire += "\\b";
                    break;
                case '\f':
                    wire += "\\f";
                    break;
                case '\n':
                    wire += "\\n";
                    break;
                case '\r':
                    wire += "\\r";
                    break;
                case '\t':
                    wire += "\\t";
                    break;
                default:
                    if (c < 32) {
                        wire += "\\u00";
                        wire += hex[c >> 4];
                        wire += hex[c & 15];
                    } else
                        wire += static_cast<char>(c);
                }
            }
            wire += '"';
        }
        wire += ",\"type\":\"";
        wire += type;
        wire += "\"}\n\n";
        return wire;
    }
    if (event.data().value("type", "") == "stream_end")
        return "data: [DONE]\n\n";
    return sse(event.data());
}

// Select the detail level per reader, including reconnects. A filtered event
// is neither a heartbeat nor the end of the stream.
inline std::string next_chat_frame(EventChannel& channel, EventChannel::Reader& reader, bool live,
                                   std::chrono::milliseconds timeout = std::chrono::seconds(2)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        auto read = channel.pop(reader, timeout);
        if (!read.event || read.event->detail == SessionEvent::Detail::Standard)
            return sse(read);
        const auto& event = read.event->data();
        if (event.value("type", "") == "run_error") {
            json wire = {{"type", live ? "error" : "text"}, {"content", event.at(live ? "plain" : "markdown")}};
            if (const auto provider = event.value("provider_setup", ""); !provider.empty())
                wire["provider_setup"] = provider;
            return sse(wire);
        }
        if (live) {
            try {
                return sse(event);
            } catch (const json::type_error&) {
                // A tool can split UTF-8 across chunks. Preserve the bytes so
                // the viewer can join them before decoding.
                if (event.value("type", "") != "tool_output")
                    throw;
                const auto& text = event.at("content").get_ref<const std::string&>();
                json wire = event;
                wire.erase("content");
                wire["content_bytes"] = std::vector<unsigned char>(text.begin(), text.end());
                return sse(wire);
            }
        }
        timeout = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (timeout.count() < 0)
            return ": heartbeat\n\n";
    }
}
