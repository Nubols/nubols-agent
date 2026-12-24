#include "remote/openai_source.hpp"
#include "config/config.hpp"
#include "platform/tls.hpp"
#include "remote/event_source.hpp"
#include "remote/model_catalog.hpp"
#include "remote/provider_error.hpp"
#include "remote/provider_headers.hpp"
#include "remote/stream_transfer.hpp"
#include "remote/tool_protocol.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/input_images.hpp"
#include "session/session_manager.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <curl/curl.h>
#include <iostream>
#include <map>
#include <mutex>
#include <queue>
#include <sstream>
#include <thread>

// ── Request conversion ────────────────────────────────────────────────────────

// Convert our internal tools array to OpenAI function-calling format.
static json convert_tools(const json& tools, remote::ToolNameMap& names) {
    json out = json::array();
    names = remote::ToolNameMap{};
    std::map<std::string, std::string> used;
    for (auto& t : tools) {
        std::string internal = t.value("name", "");
        std::string api_name = remote::safe_tool_name(internal, used);
        names.internal_to_api[internal] = api_name;
        names.api_to_internal[api_name] = internal;
        out.push_back({{"type", "function"},
                       {"function",
                        {{"name", api_name},
                         {"description", t.value("description", "")},
                         {"parameters", t.value("parameters", json::object())}}}});
    }
    return out;
}

// Convert our internal messages to OpenAI format.
// tool_use  → assistant message with tool_calls[]
// tool_result → tool message with tool_call_id
static json convert_messages(const json& messages, const std::string& system, const remote::ToolNameMap& names) {
    json out = json::array();
    if (!system.empty())
        out.push_back({{"role", "system"}, {"content", system}});

    int call_seq = 0;
    std::string last_call_id;

    for (auto& msg : messages) {
        std::string role = msg.value("role", "");

        if (role == "user") {
            const std::string text = msg.value("content", "");
            const auto images = nebula::runtime::input_images(text);
            json content = text;
            if (!images.empty()) {
                content = json::array({{{"type", "text"}, {"text", text}}});
                for (const auto& image : images) {
                    content.push_back({{"type", "text"}, {"text", image.label}});
                    content.push_back(
                        {{"type", "image_url"}, {"image_url", {{"url", "data:" + image.media_type + ";base64," + image.base64}}}});
                }
            }
            out.push_back({{"role", "user"}, {"content", std::move(content)}});
        } else if (role == "event") {
            out.push_back({{"role", "user"}, {"content", remote::event_content_for_model(msg)}});
        } else if (role == "assistant") {
            out.push_back({{"role", "assistant"}, {"content", msg.value("content", "")}});
        } else if (role == "tool_use") {
            last_call_id = msg.value("id", "");
            if (last_call_id.empty())
                last_call_id = "call_" + std::to_string(++call_seq);
            json args = msg.value("args", json::object());
            std::string internal = msg.value("name", "");
            auto mapped = names.internal_to_api.find(internal);
            std::string api_name = mapped != names.internal_to_api.end() ? mapped->second : internal;
            out.push_back({{"role", "assistant"},
                           {"content", nullptr},
                           {"tool_calls", json::array({{{"id", last_call_id},
                                                        {"type", "function"},
                                                        {"function", {{"name", api_name}, {"arguments", args.dump()}}}}})}});
        } else if (role == "tool_result") {
            json result = msg.value("result", json::object());
            std::string call_id = msg.value("id", "");
            if (call_id.empty())
                call_id = last_call_id;
            out.push_back({{"role", "tool"}, {"tool_call_id", call_id}, {"content", result.dump()}});
        }
    }
    return out;
}

json build_openai_chat_completions_request(const json& agent_req, const json& cfg, remote::ToolNameMap* output_names) {
    const std::string model = cfg.value("model", "");
    json req = {{"model", model},
                {"stream", true},
                {"temperature", cfg.value("temperature", 1.0)},
                {"top_p", cfg.value("top_p", 0.95)},
                {"max_tokens", agent_req.value("max_tokens", cfg.value("max_tokens", 16384))}};

    // The hard-prompt section contains a text-based tool protocol
    // ("output JSON {\"tool\":{...}}") that conflicts with native tool_calls.
    // Strip it; keep only the soft instructions after the separator.
    std::string system = agent_req.value("system", "");
    {
        static const std::string sep = "\n---\n\n";
        auto pos = system.find(sep);
        if (pos != std::string::npos)
            system = system.substr(pos + sep.size());
    }
    // Tools
    remote::ToolNameMap names;
    if (agent_req.contains("tools") && !agent_req["tools"].empty()) {
        req["tools"] = convert_tools(agent_req["tools"], names);
        req["tool_choice"] = "auto";
    }

    req["messages"] = convert_messages(agent_req.value("messages", json::array()), system, names);
    req["stream_options"] = {{"include_usage", true}};
    // OpenRouter reports what each request cost (usage.cost, USD) when asked.
    if (cfg.value("url", std::string()).find("openrouter.ai") != std::string::npos)
        req["usage"] = {{"include", true}};

    // Send thinking control only when "thinking" is explicitly present in config.
    // Two formats are supported via "thinking_param":
    //   "chat_template_kwargs" (default) — Qwen3 and most NVIDIA NIM models
    //   "enable_thinking"                — Nemotron and some other NVIDIA models
    if (cfg.contains("thinking")) {
        bool thinking = cfg["thinking"].get<bool>();
        std::string param = cfg.value("thinking_param", "chat_template_kwargs");

        if (param == "enable_thinking") {
            req["enable_thinking"] = thinking;
        } else {
            req["chat_template_kwargs"] = {{"thinking", thinking}};
            if (thinking)
                req["chat_template_kwargs"]["reasoning_effort"] = cfg.value("reasoning_effort", "high");
        }
    }

    if (output_names)
        *output_names = names;
    return req;
}

struct BuiltOpenAIRequest {
    json req;
    remote::ToolNameMap names;
};

static BuiltOpenAIRequest build_openai_request(const json& agent_req) {
    json cfg = config_with_default_agent();

    // Apply agent-level overrides from the current session on top of base config.
    const std::string& sname = current_run_session_name();
    if (!sname.empty()) {
        auto sess = SessionManager::instance().get(sname);
        if (sess && sess->agent) {
            const AgentDef& ag = *sess->agent;
            if (ag.temperature)
                cfg["temperature"] = *ag.temperature;
            if (ag.max_tokens)
                cfg["max_tokens"] = *ag.max_tokens;
            if (ag.thinking)
                cfg["thinking"] = *ag.thinking;
            if (ag.reasoning_effort)
                cfg["reasoning_effort"] = *ag.reasoning_effort;
        }
        if (sess) {
            cfg["model"] = sess->effective_model();
            cfg["url"] = sess->effective_url();
            cfg["reasoning_effort"] = sess->effective_reasoning_effort();
        }
    }

    remote::ToolNameMap names;
    json req = build_openai_chat_completions_request(agent_req, cfg, &names);
    return {std::move(req), std::move(names)};
}

// ── OpenAI SSE parser ─────────────────────────────────────────────────────────

static bool retryable_http_status(long status) {
    return status == 408 || status == 409 || status == 425 || status == 429 || status == 500 || status == 502 || status == 503 ||
           status == 504;
}

static std::string lowercase(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

static bool retryable_provider_message(const std::string& message) {
    const std::string lower = lowercase(message);
    for (const char* marker : {"try again", "retry", "rate limit", "too many request", "temporarily unavailable",
                               "service unavailable", "overloaded", "capacity", "timeout", "timed out", "upstream error", "busy"}) {
        if (lower.find(marker) != std::string::npos)
            return true;
    }
    return false;
}

static std::string error_detail(const json& body) {
    if (!body.is_object())
        return {};
    if (body.contains("detail") && body["detail"].is_string())
        return body["detail"].get<std::string>();
    if (body.contains("message") && body["message"].is_string())
        return body["message"].get<std::string>();
    if (body.contains("error")) {
        if (body["error"].is_string())
            return body["error"].get<std::string>();
        if (body["error"].is_object()) {
            const auto& error = body["error"];
            if (error.contains("message") && error["message"].is_string())
                return error["message"].get<std::string>();
            if (error.contains("detail") && error["detail"].is_string())
                return error["detail"].get<std::string>();
        }
    }
    return {};
}

class OpenAIStreamParser {
    struct ToolAccum {
        std::string id;
        std::string name;
        std::string args; // accumulated JSON argument string
        bool announced = false;
    };

    std::string line_buf;
    remote::ToolNameMap names;
    std::map<int, ToolAccum> pending; // tool_call index → accumulated state
    bool completion_seen = false;

    std::vector<Event> process_line(const std::string& line) {
        if (line.empty() || line[0] == ':')
            return {};
        if (line.rfind("data:", 0) != 0)
            return {};

        std::string data = line.substr(5);
        if (!data.empty() && data.front() == ' ')
            data.erase(data.begin());
        if (data == "[DONE]") {
            completion_seen = true;
            std::vector<Event> evs;
            // Flush any accumulated tool calls that didn't get finish_reason.
            for (auto& [_, tc] : pending) {
                json args = json::parse(tc.args, nullptr, false);
                if (args.is_discarded())
                    args = json::object();
                evs.push_back(Event::tool_event(remote::internal_tool_name(names, tc.name), args, tc.id));
            }
            pending.clear();
            evs.push_back(Event::done_event());
            return evs;
        }

        json chunk = json::parse(data, nullptr, false);
        if (chunk.is_discarded())
            return {Event::error_event("Invalid JSON in provider stream", true)};

        if (chunk.contains("error")) {
            std::string detail = error_detail(chunk);
            if (detail.empty())
                detail = chunk.dump();
            return {Event::error_event(detail, retryable_provider_message(detail))};
        }

        std::vector<Event> evs;
        if (chunk.contains("usage") && chunk["usage"].is_object())
            evs.push_back(Event::usage_event(chunk["usage"]));

        if (!chunk.contains("choices"))
            return evs;
        if (chunk["choices"].empty())
            return evs;

        auto& choice = chunk["choices"][0];
        if (!choice.contains("delta"))
            return evs;
        auto& delta = choice["delta"];

        // Reasoning / thinking
        for (auto& key : {"reasoning", "reasoning_content"}) {
            if (delta.contains(key) && delta[key].is_string()) {
                std::string t = delta[key].get<std::string>();
                if (!t.empty()) {
                    evs.push_back(Event::thinking_event(t));
                    break;
                }
            }
        }

        // Text content
        if (delta.contains("content") && delta["content"].is_string()) {
            std::string c = delta["content"].get<std::string>();
            if (!c.empty())
                evs.push_back(Event::text_event(c));
        }

        // Tool calls — accumulate across chunks
        if (delta.contains("tool_calls") && delta["tool_calls"].is_array()) {
            for (auto& tc : delta["tool_calls"]) {
                int idx = tc.value("index", 0);
                auto& acc = pending[idx];
                if (tc.contains("id") && tc["id"].is_string())
                    acc.id = tc["id"].get<std::string>();
                if (tc.contains("function")) {
                    auto& fn = tc["function"];
                    if (fn.contains("name") && fn["name"].is_string())
                        acc.name = fn["name"].get<std::string>();
                    if (fn.contains("arguments") && fn["arguments"].is_string())
                        acc.args += fn["arguments"].get<std::string>();
                }
                if (!acc.announced && !acc.name.empty()) {
                    evs.push_back(Event::tool_start_event(remote::internal_tool_name(names, acc.name), acc.id));
                    acc.announced = true;
                }
            }
        }

        // finish_reason is explicitly null on every chunk except the last.
        // json::value() throws on null, so guard with is_string() first.
        std::string fin = (choice.contains("finish_reason") && choice["finish_reason"].is_string())
                              ? choice["finish_reason"].get<std::string>()
                              : "";
        if (fin == "tool_calls") {
            completion_seen = true;
            for (auto& [_, tc] : pending) {
                json args = json::parse(tc.args, nullptr, false);
                if (args.is_discarded())
                    args = json::object();
                evs.push_back(Event::tool_event(remote::internal_tool_name(names, tc.name), args, tc.id));
            }
            pending.clear();
            evs.push_back(Event::done_event());
        } else if (fin == "stop") {
            completion_seen = true;
            evs.push_back(Event::done_event());
        }

        return evs;
    }

public:
    explicit OpenAIStreamParser(remote::ToolNameMap names)
        : names(std::move(names)) {}

    std::vector<Event> feed(const std::string& chunk) {
        std::vector<Event> out;
        line_buf += chunk;
        size_t pos;
        while ((pos = line_buf.find('\n')) != std::string::npos) {
            std::string line = line_buf.substr(0, pos);
            line_buf = line_buf.substr(pos + 1);
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            for (auto& ev : process_line(line))
                out.push_back(std::move(ev));
        }
        return out;
    }

    std::vector<Event> finalize() {
        std::vector<Event> out;
        if (!line_buf.empty()) {
            for (auto& ev : process_line(line_buf))
                out.push_back(std::move(ev));
            line_buf.clear();
        }
        // A clean transport EOF can still be an interrupted provider response.
        // Only protocol completion markers establish a completed generation.
        if (!completion_seen)
            out.push_back(Event::error_event("Provider stream ended before a completion marker", true));
        return out;
    }
};

// ── Curl source ───────────────────────────────────────────────────────────────

class OpenAICurlSource : public EventSource {
    std::queue<Event> events;
    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;
    OpenAIStreamParser parser;
    std::string raw_body; // captured for error reporting
    std::thread worker;
    std::atomic<bool>* stop_flag;

public:
    OpenAICurlSource(const std::string& url, const std::string& payload, remote::ToolNameMap names, const std::string& api_key,
                     std::atomic<bool>* stop_flag, const std::string& provider)
        : parser(std::move(names))
        , stop_flag(stop_flag) {
        const auto provider_headers = provider_request_headers(provider, current_run_session_name());
        worker = std::thread([this, url, payload, api_key, stop_flag, provider_headers]() {
            CURL* curl = curl_easy_init();
            nebula::platform::configure_curl_tls(curl);
            if (!curl) {
                std::lock_guard lock(mtx);
                events.push(Event::error_event("curl: failed to initialize request", true));
                done = true;
                cv.notify_one();
                return;
            }

            struct curl_slist* hdrs = nullptr;
            hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
            if (!api_key.empty()) {
                std::string auth = "Authorization: Bearer " + api_key;
                hdrs = curl_slist_append(hdrs, auth.c_str());
            }
            for (const auto& header : provider_headers)
                hdrs = curl_slist_append(hdrs, header.c_str());

            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, this);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 180L);
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);

            curl_easy_setopt(
                curl, CURLOPT_XFERINFOFUNCTION, +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                    auto* s = static_cast<OpenAICurlSource*>(p);
                    if (s->stop_flag && s->stop_flag->load())
                        return 1;
                    return 0;
                });
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);

            curl_easy_setopt(
                curl, CURLOPT_WRITEFUNCTION, +[](char* ptr, size_t sz, size_t n, void* ud) -> size_t {
                    auto* self = static_cast<OpenAICurlSource*>(ud);
                    size_t len = sz * n;
                    if (self->stop_flag && self->stop_flag->load())
                        return 0;
                    try {
                        std::string chunk(ptr, len);
                        constexpr std::size_t kMaxCapturedBody = 64 * 1024;
                        if (self->raw_body.size() < kMaxCapturedBody) {
                            self->raw_body.append(chunk, 0, kMaxCapturedBody - self->raw_body.size());
                        }
                        auto evs = self->parser.feed(chunk);
                        if (!evs.empty()) {
                            std::lock_guard lock(self->mtx);
                            for (auto& ev : evs)
                                self->events.push(std::move(ev));
                            self->cv.notify_one();
                        }
                    } catch (const std::exception& e) {
                        std::lock_guard lock(self->mtx);
                        self->events.push(Event::error_event(std::string("parse error: ") + e.what()));
                        self->cv.notify_one();
                    }
                    return len;
                });

            CURLcode res = remote::perform_stream(curl, stop_flag);
            char* requested = nullptr;
            curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &requested);
            long retry_after_seconds = 0;
#if LIBCURL_VERSION_NUM >= 0x074200
            curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &retry_after_seconds);
#endif
            const long long retry_after_ms = std::max(0L, retry_after_seconds) * 1000LL;

            if (stop_flag && stop_flag->load()) {
                // User cancelled — clean exit.
            } else if (res != CURLE_OK) {
                std::string err = connection_error(requested ? requested : "", res);
                std::lock_guard lock(mtx);
                events.push(Event::error_event(err, true));
            } else {
                long http_code = 0;
                curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
                if (http_code >= 400) {
                    // Extract provider-specific messages without losing the
                    // HTTP status needed by the retry policy.
                    json err = json::parse(raw_body, nullptr, false);
                    std::string detail = err.is_discarded() ? std::string{} : error_detail(err);
                    if (detail.empty())
                        detail = raw_body;
                    const auto quota = http_code == 429 ? monthly_quota_message(detail) : std::nullopt;
                    const bool can_retry = !quota && (retryable_http_status(http_code) || retryable_provider_message(detail));
                    std::lock_guard lock(mtx);
                    // The chat shows the provider's own JSON error, after the
                    // quota summary or the HTTP status.
                    const std::string shown = err.is_discarded() ? detail : raw_body;
                    events.push(Event::error_event(quota ? *quota + "\n" + shown : "HTTP " + std::to_string(http_code) + ": " + shown,
                                                   can_retry, retry_after_ms, static_cast<int>(http_code)));
                } else {
                    auto evs = parser.finalize();
                    std::lock_guard lock(mtx);
                    for (auto& ev : evs)
                        events.push(std::move(ev));
                }
            }

            curl_slist_free_all(hdrs);
            curl_easy_cleanup(curl);
            std::lock_guard lock(mtx);
            done = true;
            cv.notify_one();
        });
    }

    ~OpenAICurlSource() override {
        if (worker.joinable())
            worker.join();
    }

    std::optional<Event> next() override {
        std::unique_lock lock(mtx);
        while (events.empty() && !done && !(stop_flag && stop_flag->load()))
            cv.wait_for(lock, std::chrono::milliseconds(100));
        if (!events.empty()) {
            Event ev = events.front();
            events.pop();
            return ev;
        }
        return std::nullopt;
    }
};

// ── Factory ───────────────────────────────────────────────────────────────────

std::unique_ptr<EventSource> make_openai_chat_completions_source(const std::string& url, const json& agent_request,
                                                                 std::atomic<bool>* stop_flag, const std::string& provider,
                                                                 std::string token) {
    BuiltOpenAIRequest built = build_openai_request(agent_request);
    if (token.empty())
        token = config_get_api_key(provider);
    return std::make_unique<OpenAICurlSource>(url, built.req.dump(), std::move(built.names), token, stop_flag, provider);
}
