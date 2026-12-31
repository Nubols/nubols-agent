#include "remote/anthropic_source.hpp"
#include "remote/openai_source.hpp"
#include "remote/provider_discovery.hpp"
#include "remote/provider_error.hpp"
#include "remote/provider_headers.hpp"
#include "remote/provider_protocol.hpp"
#include "remote/responses_source.hpp"
#include "runtime/execution/run_context.hpp"
#include "session/session.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

json fixture_request() {
    return {
        {"system", "Base instructions.\n---\n\nYou are concise."},
        {"tools", json::array({{
                      {"name", "read file"},
                      {"description", "Read a file"},
                      {"parameters", {{"type", "object"}}},
                  }})},
        {"messages", json::array({
                         {{"role", "user"}, {"content", "Inspect it"}},
                         {{"role", "tool_use"}, {"id", "call_1"}, {"name", "read file"}, {"args", {{"path", "a.txt"}}}},
                         {{"role", "tool_result"}, {"id", "call_1"}, {"result", {{"content", "ok"}}}},
                     })},
    };
}

void request_contracts() {
    const json request = fixture_request();
    remote::ToolNameMap names;

    const json chat = build_openai_chat_completions_request(request, {{"model", "glm-5.3"}, {"max_tokens", 1024}}, &names);
    require(chat["model"] == "glm-5.3" && chat["stream"] == true, "Chat Completions request selects the routed model and streaming");
    require(chat["messages"][0]["role"] == "system" && chat["messages"][0]["content"] == request["system"],
            "Chat Completions sends the whole system prompt");
    require(chat["tools"][0]["type"] == "function" && names.api_to_internal.at("read_file") == "read file",
            "Chat Completions emits native tools with reversible safe names");

    const json summary_request = {{"system", "Summarize without tools."},
                                  {"tools", json::array()},
                                  {"max_tokens", 512},
                                  {"messages", json::array({{{"role", "user"}, {"content", "Transcript"}}})}};
    const auto summary_chat = build_openai_chat_completions_request(summary_request, {{"max_tokens", 16384}});
    const auto summary_messages = build_anthropic_messages_request(summary_request, {{"max_tokens", 16384}});
    require(summary_chat["messages"][0]["content"] == "Summarize without tools." && summary_chat["max_tokens"] == 512 &&
                summary_messages["system"] == "Summarize without tools." && summary_messages["max_tokens"] == 512,
            "standalone summary instructions and output allowances survive native conversion");

    const json responses = build_openai_responses_request(request, {{"model", "gpt-5.6-luna"}, {"reasoning_effort", "high"}}, &names);
    require(responses["model"] == "gpt-5.6-luna" && responses["input"][2]["type"] == "function_call",
            "Responses emits native function call items");
    require(!responses.contains("prompt_cache_key"), "Generic Responses requests do not leak Codex cache metadata");
    const json codex_responses = build_openai_responses_request(request, {{"model", "gpt-5.6-luna"}}, nullptr, "nubols:test");
    require(codex_responses["prompt_cache_key"] == "nubols:test", "Codex can add cache metadata without changing the wire adapter");

    const json anthropic = build_anthropic_messages_request(request, {{"model", "minimax-m3"}, {"max_tokens", 2048}}, &names);
    require(anthropic["model"] == "minimax-m3" && anthropic["system"] == request["system"],
            "Messages emits the routed model and the whole system prompt");
    require(anthropic["messages"][1]["content"][0]["type"] == "tool_use" &&
                anthropic["messages"][2]["content"][0]["type"] == "tool_result",
            "Messages preserves native tool use and result blocks");
}

void cache_contracts() {
    auto history = fixture_request();
    const json settings = {{"model", "gpt-6.2-sol"}};
    const auto first = build_chatgpt_responses_request(history, settings, nullptr, "session-affinity");
    require(!first.contains("instructions") && first["input"][1]["role"] == "developer" &&
                first["input"][1]["content"][0]["text"] == history["system"],
            "ChatGPT instructions follow tools in a cacheable initial developer message");
    require(first["prompt_cache_key"] == "session-affinity" && first["store"] == false && first["stream"] == true &&
                first["include"] == json::array({"reasoning.encrypted_content"}) && !first.contains("tools") &&
                !first.contains("previous_response_id"),
            "ChatGPT preserves affinity and encrypted reasoning without stored server conversations");
    history["messages"].push_back({{"role", "assistant"}, {"content", "Done"}});
    history["messages"].push_back({{"role", "user"}, {"content", "Continue"}});
    const auto next = build_chatgpt_responses_request(history, settings, nullptr, "session-affinity");
    for (size_t i = 0; i < first["input"].size(); ++i)
        require(first["input"][i].dump() == next["input"][i].dump(), "appending turns preserves the exact serialized prefix");
    require(first["prompt_cache_key"] == next["prompt_cache_key"], "routing stays stable between turns");
    require(build_chatgpt_responses_request(history, settings, nullptr, std::string(100, 'a'))["prompt_cache_key"]
                    .get<std::string>()
                    .size() <= 64,
            "cache keys stay within the API limit");
    const json reasoning = {
        {"id", "rs_test"}, {"type", "reasoning"}, {"summary", json::array()}, {"encrypted_content", "opaque-test-state"}};
    history["messages"][1]["responses_state"] = {
        {"model", "gpt-6.2-sol"}, {"provider", "openai-chatgpt"}, {"items", json::array({reasoning})}};
    const auto replay = build_chatgpt_responses_request(history, settings);
    save_chat("cache-replay", history["messages"]);
    auto reopened = history;
    reopened["messages"] = load_chat("cache-replay");
    require(build_chatgpt_responses_request(reopened, settings) == replay,
            "saving and reopening a chat preserves the exact continuation request");
    require(replay["input"][3] == reasoning && replay["input"][4]["type"] == "function_call",
            "encrypted reasoning retains its position before the tool call");
    require(!replay["reasoning"].contains("summary"), "no thinking summary is asked for unless thinking is shown");
    auto shown = settings;
    shown["hide_thinking"] = false;
    require(build_chatgpt_responses_request(history, shown)["reasoning"]["summary"] == "auto" &&
                build_openai_responses_request(history, shown)["reasoning"]["summary"] == "auto",
            "showing thinking always asks for its summary");
    const auto switched = build_chatgpt_responses_request(history, {{"model", "other-model"}});
    require(switched.dump().find("opaque-test-state") == std::string::npos &&
                build_openai_chat_completions_request(history, settings).dump().find("opaque-test-state") == std::string::npos,
            "opaque Responses state never crosses models or becomes chat-completions text");

    const auto native =
        build_anthropic_messages_request(fixture_request(), {{"model", "claude-sonnet-5-5"}, {"provider", "anthropic"}});
    require(native["tools"].back()["cache_control"]["type"] == "ephemeral" &&
                native["system"][0]["cache_control"]["type"] == "ephemeral" &&
                native["messages"].back()["content"].back()["cache_control"]["type"] == "ephemeral",
            "native Anthropic marks tools, system and conversation tail within its breakpoint budget");
    const auto gateway = build_anthropic_messages_request(fixture_request(), {{"model", "claude-sonnet-5-5"}, {"provider", "custom"}});
    const auto custom_endpoint = build_anthropic_messages_request(
        fixture_request(),
        {{"model", "claude-sonnet-5-5"}, {"provider", "anthropic"}, {"url", "https://gateway.example/v1/messages"}});
    require(custom_endpoint.dump().find("cache_control") == std::string::npos,
            "custom Anthropic endpoints keep their existing request shape");
    require(gateway.dump().find("cache_control") == std::string::npos,
            "unverified compatible gateways do not receive unsupported cache fields");
}

void anthropic_stream_contract() {
    remote::ToolNameMap names;
    names.api_to_internal["read_file"] = "read file";
    AnthropicStreamParser parser(names);
    const auto opus = build_anthropic_messages_request(
        {{"messages", json::array({{{"role", "user"}, {"content", "test"}}})}},
        {{"model", "claude-opus-5-5"}, {"reasoning_effort", "xhigh"}, {"temperature", .7}, {"thinking", false}});
    require(!opus.contains("temperature") && !opus.contains("thinking") && opus["output_config"]["effort"] == "xhigh",
            "Opus 5.5 uses adaptive thinking and rejects obsolete request knobs");
    const auto request_for = [](const std::string& model, const std::string& effort, json extra = json::object()) {
        json settings = {{"model", model}, {"reasoning_effort", effort}};
        settings.update(extra);
        return build_anthropic_messages_request({{"messages", json::array({{{"role", "user"}, {"content", "test"}}})}}, settings);
    };
    for (const char* model : {"claude-sonnet-5-5", "claude-haiku-5-5", "claude-fable-5-2", "claude-opus-5", "claude-opus-4-8"})
        require(request_for(model, "low")["output_config"]["effort"] == "low", std::string("the picked effort reaches ") + model);
    require(request_for("claude-opus-4-6", "xhigh")["output_config"]["effort"] == "high" &&
                request_for("claude-opus-4-5", "max")["output_config"]["effort"] == "high" &&
                request_for("claude-sonnet-5-5", "none")["output_config"]["effort"] == "low",
            "an effort a model does not take becomes the nearest one it does");
    require(!request_for("claude-haiku-4-5", "high").contains("output_config") &&
                !request_for("claude-sonnet-4-5", "high").contains("output_config"),
            "models that reject effort do not receive it");
    const auto opus_48 = request_for("claude-opus-4-8", "high", {{"temperature", .5}});
    require(opus_48["thinking"]["type"] == "adaptive" && !opus_48.contains("temperature"),
            "Opus 4.8 gets adaptive thinking and no temperature");
    require(!request_for("claude-opus-4-7", "high", {{"thinking", false}}).contains("thinking"),
            "an agent that turns thinking off keeps it off on models where off is the default");
    require(!request_for("claude-sonnet-5-5", "high").contains("thinking") &&
                !request_for("claude-fable-5-2", "high", {{"temperature", .5}}).contains("temperature"),
            "later models keep their default thinking and get no temperature");
    require(request_for("claude-haiku-4-5", "high", {{"temperature", .5}})["temperature"] == .5,
            "older models without thinking keep their temperature");
    const auto emit = [](AnthropicStreamParser& wire, const json& event) {
        return wire.feed("data: " + event.dump() + "\n\n");
    };
    AnthropicStreamParser opus_wire;
    emit(opus_wire, {{"type", "message_start"}, {"message", {{"usage", {{"input_tokens", 20}, {"cache_read_input_tokens", 80}}}}}});
    emit(opus_wire, {{"type", "content_block_start"},
                     {"index", 0},
                     {"content_block", {{"type", "thinking"}, {"thinking", ""}, {"signature", ""}}}});
    emit(opus_wire, {{"type", "content_block_delta"},
                     {"index", 0},
                     {"delta", {{"type", "signature_delta"}, {"signature", "signed-provider-state"}}}});
    emit(opus_wire, {{"type", "content_block_stop"}, {"index", 0}});
    for (const auto& [position, id] : {std::pair{1, "toolu_a"}, {2, "toolu_b"}}) {
        emit(opus_wire, {{"type", "content_block_start"},
                         {"index", position},
                         {"content_block", {{"type", "tool_use"}, {"id", id}, {"name", "read"}, {"input", json::object()}}}});
        emit(opus_wire, {{"type", "content_block_stop"}, {"index", position}});
    }
    const auto final_usage =
        emit(opus_wire, {{"type", "message_delta"}, {"usage", {{"output_tokens", 4}, {"input_tokens", nullptr}}}});
    require(final_usage[0].usage == json{{"input_tokens", 20}, {"cache_read_input_tokens", 80}, {"output_tokens", 4}},
            "Anthropic cumulative output-only events retain prompt and cached counters");
    const auto completed = emit(opus_wire, {{"type", "message_stop"}});
    require(completed[0].type == EventType::AnthropicAssistant && completed[0].tool_id == "toolu_a",
            "Exact assistant blocks are available for tool continuations");
    auto continuation = json::array({{{"role", "user"}, {"content", "test"}}});
    for (const auto* id : {"toolu_a", "toolu_b"}) {
        continuation.push_back({{"role", "tool_use"}, {"name", "read"}, {"id", id}});
        continuation.push_back({{"role", "tool_result"}, {"id", id}});
    }
    const auto replayed = build_anthropic_messages_request(
        {{"messages", continuation}, {"anthropic_replay", {{completed[0].tool_id, completed[0].protocol_data}}}},
        {{"model", "claude-opus-5-5"}});
    require(replayed["messages"].size() == 3 && replayed["messages"][1]["content"] == completed[0].protocol_data &&
                replayed["messages"][1]["content"][0]["signature"] == "signed-provider-state" &&
                replayed["messages"][2]["content"].size() == 2,
            "Tool continuations echo signed thinking intact and group parallel tool results");
    // The step's text, saved just before its calls, is already in the replay:
    // it is not sent again, and never ahead of the signed thinking.
    auto with_text = continuation;
    with_text.insert(with_text.begin() + 1, json{{"role", "assistant"}, {"content", "Let me read both."}});
    const auto replayed_with_text = build_anthropic_messages_request(
        {{"messages", with_text}, {"anthropic_replay", {{completed[0].tool_id, completed[0].protocol_data}}}},
        {{"model", "claude-opus-5-5"}});
    require(replayed_with_text["messages"] == replayed["messages"],
            "A step's saved text before replayed calls is not sent twice or before the thinking");
    // Without a replay, the text and the calls form one assistant message.
    const auto plain = build_anthropic_messages_request({{"messages", with_text}}, {{"model", "claude-opus-5-5"}});
    require(plain["messages"][1]["role"] == "assistant" && plain["messages"][1]["content"][0]["text"] == "Let me read both." &&
                plain["messages"][1]["content"][1]["type"] == "tool_use",
            "A step's text and its tool calls are one assistant message");
    AnthropicStreamParser refusal;
    const auto refusal_events = emit(refusal, {{"type", "message_delta"}, {"delta", {{"stop_reason", "refusal"}}}});
    require(refusal_events.size() == 1 && refusal_events[0].type == EventType::Error && !refusal_events[0].retryable,
            "A provider refusal is a terminal request error");
    const std::string stream =
        "event: message_start\n"
        "data: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":12}}}\n\n"
        "event: content_block_delta\n"
        "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"hello\"}}\n\n"
        "event: content_block_start\n"
        "data: "
        "{\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"toolu_1\",\"name\":\"read_"
        "file\",\"input\":{}}}\n\n"
        "event: content_block_delta\n"
        "data: "
        "{\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":"
        "\\\"a.txt\\\"}\"}}\n\n"
        "event: content_block_stop\n"
        "data: {\"type\":\"content_block_stop\",\"index\":1}\n\n"
        "event: message_stop\n"
        "data: {\"type\":\"message_stop\"}\n\n";
    const auto events = parser.feed(stream);
    bool saw_usage = false;
    bool saw_text = false;
    bool saw_tool = false;
    bool saw_start = false;
    bool saw_done = false;
    for (const Event& event : events) {
        if (event.type == EventType::ToolCallStart)
            saw_start = event.tool_name == "read file";
        if (event.type == EventType::ToolCall)
            require(saw_start, "tool progress is emitted before complete arguments");
        saw_usage = saw_usage || event.type == EventType::Usage;
        saw_text = saw_text || (event.type == EventType::Text && event.text == "hello");
        saw_tool = saw_tool || (event.type == EventType::ToolCall && event.tool_name == "read file" &&
                                event.tool_args.value("path", "") == "a.txt");
        saw_done = saw_done || event.type == EventType::Done;
    }
    require(saw_usage && saw_text && saw_tool && saw_done && saw_start,
            "Messages streaming maps usage, text, tools, and completion events");
}

void routing_and_discovery_contracts() {
    require(resolve_provider_protocol("opencode-go", "opencode-go/minimax-m3", "", "") == ProviderProtocol::AnthropicMessages,
            "model routes override provider-level assumptions");
    require(resolve_provider_protocol("custom", "model", "https://example.test/v1/responses", "") == ProviderProtocol::OpenAIResponses,
            "explicit endpoint suffixes remain a compatibility fallback");
    require(parse_provider_protocol("converse") == ProviderProtocol::BedrockConverse,
            "future protocol names parse without being silently treated as chat");

    std::string warning;
    const auto discovered = parse_provider_models("opencode-go",
                                                  {{"data", json::array({
                                                                {{"id", "gpt-5.6-luna"}},
                                                                {{"id", "minimax-m3"}},
                                                                {{"id", "unrouted-future-model"}},
                                                            })}},
                                                  &warning);
    require(discovered.size() == 3 && warning.empty(), "discovery exposes new models through provider endpoint-family inference");
    require(discovered[2].protocol == ProviderProtocol::OpenAIChatCompletions,
            "new OpenCode Go models use the provider's documented default endpoint family");
}

void opencode_session_header_contract() {
    require(provider_request_headers("openai", "chat").empty(), "OpenCode Go headers do not leak to other providers");

    RunContext context;
    context.session_name = new_transient_chat_id();
    RunContextScope scope(std::move(context));
    const auto first = provider_request_headers("opencode-go", current_run_session_name());
    const auto second = provider_request_headers("opencode-go", current_run_session_name());
    require(first.size() == 2 && first[0] == "User-Agent: nubols-agent/0.1" && first[1].rfind("x-opencode-session: ses_", 0) == 0,
            "OpenCode Go requests include attribution and a session header");
    require(second == first, "OpenCode Go keeps one stable session header within a conversation");
    const auto headers = provider_request_headers("openai-chatgpt", current_run_session_name());
    require(headers.size() == 2 && headers[0].rfind("session-id: ses_", 0) == 0 &&
                headers == provider_request_headers("openai-chatgpt", current_run_session_name()),
            "ChatGPT keeps stable session routing headers without leaking them to generic providers");
    save_chat("cache-parent", json::array({{{"role", "user"}, {"content", "parent"}}}));
    save_session_meta("cache-parent", {});
    SessionMeta child;
    child.parent_chat = "cache-parent";
    save_session_meta("cache-child", child);
    require(provider_session_affinity("cache-parent") == provider_session_affinity("cache-child"),
            "child chats share parent affinity");
    require(provider_request_headers("openai-chatgpt", "cache-child")[1] !=
                provider_request_headers("openai-chatgpt", "cache-parent")[1],
            "child chats retain a distinct thread identity");
    child.parent_chat = "deleted-cache-parent";
    save_session_meta("cache-orphan", child);
    require(provider_session_affinity("cache-orphan") == load_or_create_session_opencode_id("cache-orphan") &&
                !chat_exists("deleted-cache-parent"),
            "orphan routing does not recreate a deleted parent");
}

} // namespace

int main() {
    char temporary[] = "/tmp/nubols-provider-cache-XXXXXX";
    const char* home = mkdtemp(temporary);
    require(home != nullptr, "isolated provider contract home");
    setenv("HOME", home, 1);
    std::filesystem::current_path(home);
    require(monthly_quota_message("Monthly usage limit reached. Resets in 8 days. Enable usage from your balance.") ==
                "429: monthly quota exhausted; resets in 8 days",
            "monthly quota errors retain the actual reset interval");
    require(monthly_quota_message("Monthly quota exhausted; resets in 2 hours") == "429: monthly quota exhausted; resets in 2 hours",
            "reset timing is not hardcoded");
    require(monthly_quota_message("Monthly usage limit reached.") == "429: monthly quota exhausted",
            "missing reset timing is not invented");
    require(!monthly_quota_message("Too many requests; try again later"), "transient rate limits are not monthly quota errors");
    request_contracts();
    cache_contracts();
    anthropic_stream_contract();
    routing_and_discovery_contracts();
    opencode_session_header_contract();
    std::filesystem::remove_all(home);
    std::cout << "PASS: provider protocol contracts\n";
    return 0;
}
