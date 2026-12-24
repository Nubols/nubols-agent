#include "remote/anthropic_source.hpp"
#include "platform/tls.hpp"
#include "remote/added_providers.hpp"
#include "remote/provider_headers.hpp"
#include "remote/stream_transfer.hpp"

#include "config/config.hpp"
#include "remote/model_catalog.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/input_images.hpp"
#include "session/session_manager.hpp"

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <queue>
#include <set>
#include <thread>
#include <utility>
#include <vector>

namespace {

bool claude_55(const std::string& model) {
    return model == "claude-opus-5-5" || model == "claude-sonnet-5-5" || model == "claude-haiku-5-5";
}

bool starts_with(const std::string& text, const char* prefix) {
    return text.rfind(prefix, 0) == 0;
}

// The effort levels each Claude model accepts, from the API's model table.
// Models that are not listed (Sonnet 4.5, Haiku 4.5 and older) reject effort.
std::vector<std::string> claude_effort_levels(const std::string& model) {
    for (const char* prefix : {"claude-fable-", "claude-mythos-", "claude-opus-5", "claude-sonnet-5", "claude-haiku-5",
                               "claude-opus-4-7", "claude-opus-4-8"})
        if (starts_with(model, prefix))
            return {"low", "medium", "high", "xhigh", "max"};
    if (starts_with(model, "claude-opus-4-6") || starts_with(model, "claude-sonnet-4-6"))
        return {"low", "medium", "high", "max"};
    if (starts_with(model, "claude-opus-4-5"))
        return {"low", "medium", "high"};
    return {};
}

// The chosen effort, or the nearest level the model accepts: "none" and
// "minimal" become low, and a level above the model's range becomes its top.
std::string claude_effort(const std::string& model, const std::string& chosen) {
    const auto levels = claude_effort_levels(model);
    if (levels.empty())
        return "";
    if (std::find(levels.begin(), levels.end(), chosen) != levels.end())
        return chosen;
    if (chosen == "none" || chosen == "minimal")
        return "low";
    if (chosen == "xhigh")
        return std::find(levels.begin(), levels.end(), "max") != levels.end() ? "high" : levels.back();
    if (chosen == "max")
        return levels.back();
    return "medium";
}

// Opus 4.6-4.8 and Sonnet 4.6 run without thinking unless the request turns
// adaptive thinking on; on later models it is on by default (and on some
// cannot be turned off), so the request leaves it out.
bool claude_needs_adaptive_thinking(const std::string& model) {
    return starts_with(model, "claude-opus-4-6") || starts_with(model, "claude-opus-4-7") || starts_with(model, "claude-opus-4-8") ||
           starts_with(model, "claude-sonnet-4-6");
}

void append_content(json& messages, const std::string& role, json block) {
    if (!messages.empty() && messages.back().value("role", "") == role && messages.back().contains("content") &&
        messages.back()["content"].is_array()) {
        messages.back()["content"].push_back(std::move(block));
        return;
    }
    messages.push_back({{"role", role}, {"content", json::array({std::move(block)})}});
}

std::string soft_system_prompt(const std::string& system) {
    static const std::string separator = "\n---\n\n";
    const auto position = system.find(separator);
    return position == std::string::npos ? system : system.substr(position + separator.size());
}

json effective_settings() {
    json settings = config_with_default_agent();
    const std::string& session_name = current_run_session_name();
    if (session_name.empty())
        return settings;
    auto session = SessionManager::instance().get(session_name);
    if (!session)
        return settings;
    settings["model"] = session->effective_model();
    settings["reasoning_effort"] = session->effective_reasoning_effort();
    if (session->agent) {
        const AgentDef& agent = *session->agent;
        if (agent.temperature)
            settings["temperature"] = *agent.temperature;
        if (agent.max_tokens)
            settings["max_tokens"] = *agent.max_tokens;
        if (agent.thinking)
            settings["thinking"] = *agent.thinking;
    }
    return settings;
}

bool retryable_status(long status) {
    return status == 408 || status == 409 || status == 425 || status == 429 || status == 500 || status == 502 || status == 503 ||
           status == 504;
}

std::string error_detail(const std::string& raw) {
    json body = json::parse(raw, nullptr, false);
    if (body.is_discarded())
        return raw;
    if (body.contains("error")) {
        if (body["error"].is_string())
            return body["error"].get<std::string>();
        if (body["error"].is_object())
            return body["error"].value("message", body["error"].dump());
    }
    return body.value("message", raw);
}

class AnthropicCurlSource final : public EventSource {
    std::queue<Event> events;
    std::mutex mutex;
    std::condition_variable condition;
    bool done = false;
    AnthropicStreamParser parser;
    std::string raw_body;
    std::thread worker;
    std::atomic<bool>* stop_flag;

public:
    AnthropicCurlSource(std::string url, const json& request, remote::ToolNameMap names, std::string api_key,
                        ProviderAuthType auth_type, std::atomic<bool>* stop, std::vector<std::string> provider_headers)
        : parser(std::move(names))
        , stop_flag(stop) {
        if (claude_55(request.value("model", "")) && !request["messages"].empty() &&
            request["messages"].back().value("role", "") == "assistant") {
            events.push(Event::error_event("This Claude model requires a final user message. Assistant prefill is unsupported."));
            done = true;
            return;
        }
        auto payload = request.dump();
        worker = std::thread([this, url = std::move(url), payload = std::move(payload), api_key = std::move(api_key), auth_type,
                              provider_headers = std::move(provider_headers)] {
            CURL* curl = curl_easy_init();
            nebula::platform::configure_curl_tls(curl);
            if (!curl) {
                std::lock_guard lock(mutex);
                events.push(Event::error_event("curl: failed to initialize request", true));
                done = true;
                condition.notify_one();
                return;
            }

            struct curl_slist* headers = nullptr;
            headers = curl_slist_append(headers, "Content-Type: application/json");
            headers = curl_slist_append(headers, "anthropic-version: 2023-06-01");
            if (!api_key.empty()) {
                const std::string key_header =
                    auth_type == ProviderAuthType::Bearer ? "Authorization: Bearer " + api_key : "x-api-key: " + api_key;
                headers = curl_slist_append(headers, key_header.c_str());
            }
            for (const auto& header : provider_headers)
                headers = curl_slist_append(headers, header.c_str());

            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 180L);
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
            curl_easy_setopt(
                curl, CURLOPT_XFERINFOFUNCTION, +[](void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                    auto* self = static_cast<AnthropicCurlSource*>(data);
                    return self->stop_flag && self->stop_flag->load() ? 1 : 0;
                });
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);
            curl_easy_setopt(
                curl, CURLOPT_WRITEFUNCTION, +[](char* data, size_t size, size_t count, void* context) -> size_t {
                    auto* self = static_cast<AnthropicCurlSource*>(context);
                    const size_t length = size * count;
                    if (self->stop_flag && self->stop_flag->load())
                        return 0;
                    const std::string chunk(data, length);
                    constexpr std::size_t max_body = 64 * 1024;
                    if (self->raw_body.size() < max_body)
                        self->raw_body.append(chunk, 0, max_body - self->raw_body.size());
                    auto parsed = self->parser.feed(chunk);
                    if (!parsed.empty()) {
                        std::lock_guard lock(self->mutex);
                        for (auto& event : parsed)
                            self->events.push(std::move(event));
                        self->condition.notify_one();
                    }
                    return length;
                });
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, this);

            const CURLcode result = remote::perform_stream(curl, stop_flag);
            char* requested = nullptr;
            curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &requested);
            long status = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
            long retry_after_seconds = 0;
#if LIBCURL_VERSION_NUM >= 0x074200
            curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &retry_after_seconds);
#endif
            if (!(stop_flag && stop_flag->load())) {
                std::lock_guard lock(mutex);
                if (result != CURLE_OK) {
                    events.push(Event::error_event(connection_error(requested ? requested : "", result), true));
                } else if (status >= 400) {
                    // The chat shows the provider's own JSON error when there is one.
                    const bool json_body = json::parse(raw_body, nullptr, false).is_object();
                    events.push(Event::error_event(
                        "HTTP " + std::to_string(status) + ": " + (json_body ? raw_body : error_detail(raw_body)),
                        retryable_status(status), std::max(0L, retry_after_seconds) * 1000LL, static_cast<int>(status)));
                } else {
                    for (auto& event : parser.finalize())
                        events.push(std::move(event));
                }
            }
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            std::lock_guard lock(mutex);
            done = true;
            condition.notify_one();
        });
    }

    ~AnthropicCurlSource() override {
        if (worker.joinable())
            worker.join();
    }

    std::optional<Event> next() override {
        std::unique_lock lock(mutex);
        while (events.empty() && !done && !(stop_flag && stop_flag->load()))
            condition.wait_for(lock, std::chrono::milliseconds(100));
        if (events.empty())
            return std::nullopt;
        Event event = std::move(events.front());
        events.pop();
        return event;
    }
};

} // namespace

json build_anthropic_messages_request(const json& agent_request, const json& settings, remote::ToolNameMap* output_names) {
    remote::ToolNameMap names;
    std::map<std::string, std::string> used_names;
    json tools = json::array();
    for (const json& tool : agent_request.value("tools", json::array())) {
        const std::string internal_name = tool.value("name", "");
        const std::string api_name = remote::safe_tool_name(internal_name, used_names);
        names.internal_to_api[internal_name] = api_name;
        names.api_to_internal[api_name] = internal_name;
        tools.push_back({
            {"name", api_name},
            {"description", tool.value("description", "")},
            {"input_schema", tool.value("parameters", json::object())},
        });
    }

    json messages = json::array();
    int generated_call = 0;
    std::string last_call_id;
    const auto replay = agent_request.value("anthropic_replay", json::object());
    std::set<std::string> replayed_ids;
    for (const json& message : agent_request.value("messages", json::array())) {
        std::string role = message.value("role", "");
        std::string text = message.value("content", "");
        if (role == "event") {
            role = "user";
            text = remote::event_content_for_model(message);
        }
        if (role == "user" || role == "assistant") {
            append_content(messages, role, {{"type", "text"}, {"text", text}});
            if (message.value("role", "") == "user")
                for (const auto& image : nebula::runtime::input_images(text)) {
                    append_content(messages, role, {{"type", "text"}, {"text", image.label}});
                    append_content(messages, role,
                                   {{"type", "image"},
                                    {"source", {{"type", "base64"}, {"media_type", image.media_type}, {"data", image.base64}}}});
                }
        } else if (role == "tool_use") {
            std::string id = message.value("id", "");
            if (id.empty())
                id = "toolu_" + std::to_string(++generated_call);
            last_call_id = id;
            if (replayed_ids.count(id))
                continue;
            if (replay.is_object() && replay.contains(id) && replay[id].is_array()) {
                // The replay is the step's whole original content (its
                // thinking first, its text, its calls). The step's text saved
                // just before it is dropped: kept, it would come before the
                // thinking, which the API refuses, and say the text twice.
                if (!messages.empty() && messages.back().value("role", "") == "assistant" && messages.back()["content"].is_array()) {
                    json& content = messages.back()["content"];
                    while (!content.empty() && content.back().value("type", "") == "text")
                        content.erase(content.size() - 1);
                    if (content.empty())
                        messages.erase(messages.size() - 1);
                }
                messages.push_back({{"role", "assistant"}, {"content", replay[id]}});
                for (const auto& block : replay[id])
                    if (block.value("type", "") == "tool_use")
                        replayed_ids.insert(block.value("id", ""));
                continue;
            }
            const std::string internal_name = message.value("name", "");
            const auto mapped = names.internal_to_api.find(internal_name);
            append_content(messages, "assistant",
                           {
                               {"type", "tool_use"},
                               {"id", id},
                               {"name", mapped == names.internal_to_api.end() ? internal_name : mapped->second},
                               {"input", message.value("args", json::object())},
                           });
        } else if (role == "tool_result") {
            std::string id = message.value("id", "");
            if (id.empty())
                id = last_call_id;
            append_content(messages, "user",
                           {
                               {"type", "tool_result"},
                               {"tool_use_id", id},
                               {"content", message.value("result", json::object()).dump()},
                           });
        }
    }

    json request = {
        {"model", settings.value("model", "")},
        {"max_tokens", agent_request.value("max_tokens", settings.value("max_tokens", 16384))},
        {"messages", std::move(messages)},
        {"stream", true},
    };
    const std::string system = soft_system_prompt(agent_request.value("system", ""));
    if (!system.empty())
        request["system"] = system;
    if (!tools.empty()) {
        request["tools"] = std::move(tools);
        request["tool_choice"] = {{"type", "auto"}};
    }
    if (settings.value("provider", "") == "anthropic" &&
        settings.value("url", "https://api.anthropic.com/v1/messages").rfind("https://api.anthropic.com/", 0) == 0) {
        const json cache = {{"type", "ephemeral"}};
        if (request.contains("tools"))
            request["tools"].back()["cache_control"] = cache;
        if (!system.empty())
            request["system"] = json::array({{{"type", "text"}, {"text", system}, {"cache_control", cache}}});
        // Tool results and user text are cacheable; never annotate signed thinking blocks.
        if (!request["messages"].empty()) {
            auto& tail = request["messages"].back()["content"];
            if (!tail.empty() && tail.back().value("type", "") != "thinking" && tail.back().value("type", "") != "redacted_thinking")
                tail.back()["cache_control"] = cache;
        }
    }
    const auto model = request.value("model", "");
    // The effort the user picked reaches every model that takes one (each
    // model's default differs, so leaving it out would not match the picker).
    const auto configured = settings.value("reasoning_effort", json{});
    const auto effort = claude_effort(model, configured.is_string() ? configured.get<std::string>() : "medium");
    if (!effort.empty())
        request["output_config"] = {{"effort", effort}};
    const auto thinking = settings.value("thinking", json{});
    if (claude_needs_adaptive_thinking(model) && !(thinking.is_boolean() && !thinking.get<bool>()))
        request["thinking"] = {{"type", "adaptive"}};
    // Sampling knobs are rejected from Opus 4.7 on, and do not combine with thinking.
    const auto sampling_removed = claude_effort_levels(model).size() == 5;
    if (!sampling_removed && !request.contains("thinking") && settings.contains("temperature"))
        request["temperature"] = settings["temperature"];
    if (output_names)
        *output_names = std::move(names);
    return request;
}

AnthropicStreamParser::AnthropicStreamParser(remote::ToolNameMap tool_names)
    : names(std::move(tool_names)) {}

std::vector<Event> AnthropicStreamParser::process_event(const std::string& name, const json& data) {
    std::vector<Event> output;
    const std::string type = data.value("type", name);
    if (type == "message_start" && data.contains("message") && data["message"].contains("usage")) {
        if (data["message"]["usage"].is_object()) {
            usage = data["message"]["usage"];
            output.push_back(Event::usage_event(usage));
        }
    } else if (type == "content_block_start") {
        const int index = data.value("index", -1);
        const json block = data.value("content_block", json::object());
        if (index >= 0) {
            blocks[index] = {
                block.value("type", ""),
                block.value("id", ""),
                block.value("name", ""),
                block.contains("input") && !block["input"].empty() ? block["input"].dump() : "",
                false,
                block,
            };
        }
        const std::string block_type = block.value("type", "");
        if (block_type == "tool_use")
            output.push_back(
                Event::tool_start_event(remote::internal_tool_name(names, block.value("name", "")), block.value("id", "")));
        else if (block_type == "text" && block.contains("text"))
            output.push_back(Event::text_event(block.value("text", "")));
        else if (block_type == "thinking" && block.contains("thinking"))
            output.push_back(Event::thinking_event(block.value("thinking", "")));
    } else if (type == "content_block_delta") {
        const int index = data.value("index", -1);
        const json delta = data.value("delta", json::object());
        const std::string delta_type = delta.value("type", "");
        auto block = blocks.find(index);
        if (delta_type == "text_delta" || delta_type == "thinking_delta" || delta_type == "signature_delta") {
            const char* field = delta_type == "text_delta" ? "text" : delta_type == "thinking_delta" ? "thinking" : "signature";
            const auto text = delta.value(field, "");
            if (block != blocks.end())
                block->second.raw[field] = block->second.raw.value(field, "") + text;
            if (delta_type == "text_delta")
                output.push_back(Event::text_event(text));
            else if (delta_type == "thinking_delta" && !text.empty())
                output.push_back(Event::thinking_event(text));
        } else if (delta_type == "input_json_delta" && block != blocks.end()) {
            block->second.input_json += delta.value("partial_json", "");
        }
    } else if (type == "content_block_stop") {
        const int index = data.value("index", -1);
        auto found = blocks.find(index);
        if (found != blocks.end() && found->second.type == "tool_use" && !found->second.emitted) {
            json arguments = json::parse(found->second.input_json.empty() ? "{}" : found->second.input_json, nullptr, false);
            if (arguments.is_discarded())
                arguments = json::object();
            found->second.raw["input"] = arguments;
            output.push_back(Event::tool_event(remote::internal_tool_name(names, found->second.name), arguments, found->second.id));
            found->second.emitted = true;
        }
    } else if (type == "message_delta") {
        auto update = data.value("usage", json{});
        if (update.is_object()) {
            // Counters are cumulative. Missing and null fields leave earlier counters intact.
            for (auto it = update.begin(); it != update.end();) {
                if (it->is_null())
                    it = update.erase(it);
                else
                    ++it;
            }
            usage.update(update, true);
            output.push_back(Event::usage_event(usage));
        }
        const auto delta = data.value("delta", json{});
        if (delta.is_object() && delta.value("stop_reason", json{}) == "refusal")
            output.push_back(Event::error_event("Claude declined this request."));
    } else if (type == "message_stop") {
        if (!done_sent) {
            done_sent = true;
            auto contents = json::array();
            std::string first_tool;
            for (const auto& [index, block] : blocks) {
                (void)index;
                contents.push_back(block.raw);
                if (first_tool.empty() && block.type == "tool_use")
                    first_tool = block.id;
            }
            if (!first_tool.empty()) {
                Event replay;
                replay.type = EventType::AnthropicAssistant;
                replay.tool_id = std::move(first_tool);
                replay.protocol_data = std::move(contents);
                output.push_back(std::move(replay));
            }
            output.push_back(Event::done_event());
        }
    } else if (type == "error") {
        const json error = data.value("error", json::object());
        output.push_back(Event::error_event(error.value("message", data.value("message", data.dump()))));
    }
    return output;
}

std::vector<Event> AnthropicStreamParser::feed(const std::string& chunk) {
    std::vector<Event> output;
    line_buffer += chunk;
    std::size_t newline = 0;
    while ((newline = line_buffer.find('\n')) != std::string::npos) {
        std::string line = line_buffer.substr(0, newline);
        line_buffer.erase(0, newline + 1);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("event: ", 0) == 0) {
            event_name = line.substr(7);
        } else if (line.rfind("data: ", 0) == 0) {
            json data = json::parse(line.substr(6), nullptr, false);
            if (!data.is_discarded())
                for (auto& event : process_event(event_name, data))
                    output.push_back(std::move(event));
            event_name.clear();
        }
    }
    return output;
}

std::vector<Event> AnthropicStreamParser::finalize() {
    std::vector<Event> output;
    if (!line_buffer.empty()) {
        line_buffer.push_back('\n');
        output = feed("");
    }
    if (!done_sent) {
        done_sent = true;
        output.push_back(Event::error_event("Provider stream ended before a completion marker", true));
    }
    return output;
}

std::unique_ptr<EventSource> make_anthropic_messages_source(const std::string& url, const json& agent_request,
                                                            std::atomic<bool>* stop_flag, const std::string& provider) {
    remote::ToolNameMap names;
    auto settings = effective_settings();
    const auto added = find_added_provider(provider);
    settings["provider"] = added && added->type == "anthropic" ? added->type : provider;
    settings["url"] = url;
    const json request = build_anthropic_messages_request(agent_request, settings, &names);
    const ProviderAuthType auth_type = find_provider(provider).value_or(ProviderDefinition{}).auth_type;
    const auto provider_headers = provider_request_headers(provider, current_run_session_name());
    return std::make_unique<AnthropicCurlSource>(url, request, std::move(names), config_get_api_key(provider), auth_type, stop_flag,
                                                 provider_headers);
}
