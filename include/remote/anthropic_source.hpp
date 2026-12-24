#pragma once

#include "remote/event_source.hpp"
#include "remote/tool_protocol.hpp"
#include "util/json.hpp"

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

using json = nebula::Json;

class AnthropicStreamParser {
    struct Block {
        std::string type;
        std::string id;
        std::string name;
        std::string input_json;
        bool emitted = false;
        json raw;
    };

    remote::ToolNameMap names;
    std::string line_buffer;
    std::string event_name;
    std::map<int, Block> blocks;
    bool done_sent = false;
    json usage = json::object();

    std::vector<Event> process_event(const std::string& name, const json& data);

public:
    explicit AnthropicStreamParser(remote::ToolNameMap names = {});
    std::vector<Event> feed(const std::string& chunk);
    std::vector<Event> finalize();
};

std::unique_ptr<EventSource> make_anthropic_messages_source(const std::string& url, const json& agent_request,
                                                            std::atomic<bool>* stop_flag, const std::string& provider);

// Protocol-level request builder exposed for deterministic contract tests.
json build_anthropic_messages_request(const json& agent_request, const json& settings, remote::ToolNameMap* names = nullptr);
