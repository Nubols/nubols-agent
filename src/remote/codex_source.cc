#include "remote/codex_source.hpp"
#include "auth/codex_auth.hpp"
#include "config/config.hpp"
#include "platform/tls.hpp"
#include "remote/codex_stream_parser.hpp"
#include "remote/model_catalog.hpp"
#include "remote/provider_headers.hpp"
#include "remote/responses_source.hpp"
#include "remote/stream_transfer.hpp"
#include "remote/tool_protocol.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/input_images.hpp"
#include "session/session_manager.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <ctime>
#include <curl/curl.h>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <queue>
#include <sstream>
#include <thread>

namespace {

json content_block(const std::string& type, const std::string& text) {
    return json::array({{{"type", type}, {"text", text}}});
}

json convert_input(const json& messages, const remote::ToolNameMap& names, const json& settings) {
    json input = json::array();
    int call_seq = 0;
    std::string last_call_id;
    for (auto& msg : messages) {
        std::string role = msg.value("role", "");
        std::string text = msg.value("content", "");
        if (role == "event") {
            role = "user";
            text = remote::event_content_for_model(msg);
        }

        // Opaque provider state is replayed only to the same provider/model, never as text.
        const auto state = msg.value("responses_state", json::object());
        if ((role == "assistant" || role == "tool_use") && settings.value("provider", "") == "openai-chatgpt" && state.is_object() &&
            state.value("model", "") == settings.value("model", "") && state.value("provider", "") == settings.value("provider", "") &&
            state.contains("items") && state["items"].is_array()) {
            for (const auto& item : state["items"])
                if (item.is_object() && item.value("type", "") == "reasoning" && item.contains("encrypted_content") &&
                    item["encrypted_content"].is_string())
                    input.push_back(item);
        }
        if (role == "user") {
            auto content = content_block("input_text", text);
            for (const auto& image : nebula::runtime::input_images(msg.value("role", "") == "user" ? text : "")) {
                content.push_back({{"type", "input_text"}, {"text", image.label}});
                content.push_back({{"type", "input_image"}, {"image_url", "data:" + image.media_type + ";base64," + image.base64}});
            }
            input.push_back({{"role", "user"}, {"content", std::move(content)}});
        } else if (role == "assistant") {
            input.push_back({{"role", "assistant"}, {"content", content_block("output_text", text)}});
        } else if (role == "tool_use") {
            std::string internal = msg.value("name", "");
            auto mapped = names.internal_to_api.find(internal);
            std::string api_name = mapped != names.internal_to_api.end() ? mapped->second : internal;
            last_call_id = msg.value("id", "");
            if (last_call_id.empty())
                last_call_id = "call_" + std::to_string(++call_seq);
            std::string item_id = msg.value("item_id", "");
            if (item_id.empty())
                item_id = "fc_" + std::to_string(call_seq);
            input.push_back({{"type", "function_call"},
                             {"id", item_id},
                             {"call_id", last_call_id},
                             {"name", api_name},
                             {"arguments", msg.value("args", json::object()).dump()}});
        } else if (role == "tool_result") {
            std::string call_id = msg.value("id", "");
            if (call_id.empty())
                call_id = last_call_id;
            input.push_back(
                {{"type", "function_call_output"}, {"call_id", call_id}, {"output", msg.value("result", json::object()).dump()}});
        } else if (role == "thinking") {
            continue;
        }
    }
    return input;
}

json convert_tools(const json& tools, remote::ToolNameMap& names) {
    json out = json::array();
    names = remote::ToolNameMap{};
    std::map<std::string, std::string> used;

    for (auto& t : tools) {
        std::string internal = t.value("name", "");
        std::string api_name = remote::safe_tool_name(internal, used);
        names.internal_to_api[internal] = api_name;
        names.api_to_internal[api_name] = internal;
        out.push_back({{"type", "function"},
                       {"name", api_name},
                       {"description", t.value("description", "")},
                       {"parameters", t.value("parameters", json::object())}});
    }
    return out;
}

struct BuiltCodexRequest {
    json req;
    remote::ToolNameMap names;
};

json build_openai_responses_request_impl(const json& agent_req, const json& cfg, remote::ToolNameMap* output_names,
                                         const std::string& prompt_cache_key) {
    remote::ToolNameMap names;
    json native_tools = convert_tools(agent_req.value("tools", json::array()), names);
    json req = {{"model", cfg.value("model", "gpt-5.5")},
                {"input", convert_input(agent_req.value("messages", json::array()), names, cfg)},
                {"store", false},
                {"reasoning", {{"effort", cfg.value("reasoning_effort", "medium")}}},
                {"tools", native_tools},
                {"tool_choice", "auto"},
                {"parallel_tool_calls", true},
                {"stream", true}};
    if (!hide_thinking(cfg))
        req["reasoning"]["summary"] = cfg.value("reasoning_summary", "auto");
    const std::string system = agent_req.value("system", "");
    if (!system.empty())
        req["input"].insert(req["input"].begin(), json{{"role", "developer"}, {"content", content_block("input_text", system)}});
    if (cfg.value("provider", "") == "openai-chatgpt")
        req["include"] = json::array({"reasoning.encrypted_content"});
    if (agent_req.contains("max_tokens"))
        req["max_output_tokens"] = agent_req["max_tokens"];
    if (!prompt_cache_key.empty())
        req["prompt_cache_key"] = prompt_cache_key;
    if (output_names)
        *output_names = names;
    return req;
}

BuiltCodexRequest build_responses_request(const json& agent_req, bool chatgpt_request, const std::string& provider) {
    json cfg = config_with_default_agent();
    const std::string& sname = current_run_session_name();
    if (!sname.empty()) {
        auto sess = SessionManager::instance().get(sname);
        if (sess && sess->agent) {
            const AgentDef& ag = *sess->agent;
            if (ag.reasoning_effort)
                cfg["reasoning_effort"] = *ag.reasoning_effort;
        }
        if (sess) {
            cfg["model"] = sess->effective_model();
            cfg["reasoning_effort"] = sess->effective_reasoning_effort();
        }
    }

    remote::ToolNameMap names;
    cfg["provider"] = provider;
    json req = chatgpt_request ? build_chatgpt_responses_request(agent_req, cfg, &names, provider_session_affinity(sname))
                               : build_openai_responses_request_impl(agent_req, cfg, &names, "");
    return {std::move(req), std::move(names)};
}

} // namespace

std::vector<nebula::runtime::PlanWindow> codex_plan_windows(const std::map<std::string, std::string>& headers, long long now) {
    std::vector<nebula::runtime::PlanWindow> windows;
    const auto number = [&](const std::string& name) -> std::optional<double> {
        const auto found = headers.find(name);
        if (found == headers.end())
            return std::nullopt;
        try {
            size_t used = 0;
            const double value = std::stod(found->second, &used);
            return used == found->second.size() && std::isfinite(value) ? std::optional<double>(value) : std::nullopt;
        } catch (...) {
            return std::nullopt;
        }
    };
    for (const std::string window : {"primary", "secondary"}) {
        const std::string prefix = "x-codex-" + window + "-";
        const auto minutes = number(prefix + "window-minutes");
        auto reset = number(prefix + "reset-at");
        if (!reset) {
            if (const auto after = number(prefix + "reset-after-seconds"))
                reset = static_cast<double>(now) + *after;
        }
        if (!minutes || *minutes <= 0 || !reset)
            continue;
        nebula::runtime::PlanWindow value;
        value.window_minutes = static_cast<int>(*minutes);
        value.id = nebula::runtime::plan_window_id(value.window_minutes);
        value.resets_at = static_cast<long long>(*reset);
        value.used_percent = number(prefix + "used-percent");
        windows.push_back(std::move(value));
    }
    return windows;
}

namespace {

class CodexCurlSource : public EventSource {
    std::map<std::string, std::string> response_headers;
    std::queue<Event> events;
    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;
    CodexStreamParser parser;
    std::string raw_body;
    std::thread worker;
    std::atomic<bool>* stop_flag;

public:
    CodexCurlSource(const std::string& url, const std::string& payload, remote::ToolNameMap names, const std::string& token,
                    std::atomic<bool>* stop_flag, const std::string& provider)
        : parser(std::move(names), provider == "openai-chatgpt")
        , stop_flag(stop_flag) {
        const auto provider_headers = provider_request_headers(provider, current_run_session_name());
        worker = std::thread([this, url, payload, token, provider_headers, stop_flag, provider] {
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
            hdrs = curl_slist_append(hdrs, "User-Agent: nubols/0.1");
            std::string auth = "Authorization: Bearer " + token;
            hdrs = curl_slist_append(hdrs, auth.c_str());
            for (const auto& header : provider_headers)
                hdrs = curl_slist_append(hdrs, header.c_str());

            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, hdrs);
            curl_easy_setopt(
                curl, CURLOPT_WRITEFUNCTION, +[](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
                    auto* self = static_cast<CodexCurlSource*>(userdata);
                    size_t len = size * nmemb;
                    if (self->stop_flag && self->stop_flag->load())
                        return 0;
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
                    return len;
                });
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, this);
            // ChatGPT-plan responses carry the plan's usage windows as headers.
            curl_easy_setopt(
                curl, CURLOPT_HEADERFUNCTION, +[](char* ptr, size_t size, size_t nmemb, void* userdata) -> size_t {
                    auto* self = static_cast<CodexCurlSource*>(userdata);
                    const std::string line(ptr, size * nmemb);
                    const auto colon = line.find(':');
                    if (colon == std::string::npos)
                        return size * nmemb;
                    std::string name = line.substr(0, colon);
                    for (auto& ch : name)
                        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                    if (name.rfind("x-codex-", 0) == 0) {
                        const auto value = line.substr(colon + 1);
                        const auto first = value.find_first_not_of(" \t");
                        const auto last = value.find_last_not_of(" \t\r\n");
                        self->response_headers[name] = first == std::string::npos ? "" : value.substr(first, last - first + 1);
                    }
                    return size * nmemb;
                });
            curl_easy_setopt(curl, CURLOPT_HEADERDATA, this);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
            curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 180L);
            curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
            curl_easy_setopt(
                curl, CURLOPT_XFERINFOFUNCTION, +[](void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                    auto* self = static_cast<CodexCurlSource*>(p);
                    return (self->stop_flag && self->stop_flag->load()) ? 1 : 0;
                });
            curl_easy_setopt(curl, CURLOPT_XFERINFODATA, this);

            CURLcode rc = remote::perform_stream(curl, stop_flag);
            char* requested = nullptr;
            curl_easy_getinfo(curl, CURLINFO_EFFECTIVE_URL, &requested);
            long status = 0;
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
            curl_off_t retry_after_seconds = 0; // 64 bits, as curl writes it; long has 32 on Windows
#if LIBCURL_VERSION_NUM >= 0x074200
            curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &retry_after_seconds);
#endif

            if (provider == "openai-chatgpt" && status == 401)
                chatgpt_reject_access_token(token);
            if (provider == "openai-chatgpt")
                nebula::runtime::record_plan_windows("codex", codex_plan_windows(response_headers, std::time(nullptr)));
            if (!(stop_flag && stop_flag->load())) {
                std::lock_guard lock(mtx);
                if (rc != CURLE_OK) {
                    events.push(Event::error_event(connection_error(requested ? requested : "", rc), true));
                } else if (status >= 400) {
                    const bool retryable = status == 408 || status == 409 || status == 425 || status == 429 || status == 500 ||
                                           status == 502 || status == 503 || status == 504;
                    events.push(Event::error_event("HTTP " + std::to_string(status) + ": " + raw_body, retryable,
                                                   std::max<curl_off_t>(0, retry_after_seconds) * 1000LL, static_cast<int>(status)));
                } else {
                    for (auto& ev : parser.finalize())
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

    ~CodexCurlSource() override {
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

} // namespace

json build_openai_responses_request(const json& agent_request, const json& settings, remote::ToolNameMap* names,
                                    const std::string& prompt_cache_key) {
    return build_openai_responses_request_impl(agent_request, settings, names, prompt_cache_key);
}

json build_chatgpt_responses_request(const json& agent_request, const json& settings, remote::ToolNameMap* names,
                                     const std::string& affinity) {
    json cfg = settings;
    cfg["provider"] = "openai-chatgpt";
    // The persisted affinity ID is short and stable across turns, renames and child chats.
    json request = build_openai_responses_request_impl(agent_request, cfg, names, affinity.substr(0, 64));
    if (!request["tools"].empty()) {
        json tools = std::move(request["tools"]);
        auto& input = request["input"];
        input.insert(input.begin(), json{{"type", "additional_tools"}, {"role", "developer"}, {"tools", std::move(tools)}});
    }
    for (const auto* field : {"tools", "tool_choice", "parallel_tool_calls", "max_output_tokens"})
        request.erase(field);
    return request;
}

std::unique_ptr<EventSource> make_chatgpt_source(const json& agent_request, std::atomic<bool>* stop_flag) {
    std::string err;
    std::string token = chatgpt_access_token(&err);
    if (token.empty()) {
        class ErrorSource : public EventSource {
            bool used = false;
            std::string err;

        public:
            explicit ErrorSource(std::string e)
                : err(std::move(e)) {}
            std::optional<Event> next() override {
                if (used)
                    return std::nullopt;
                used = true;
                return Event::setup_error_event(err);
            }
        };
        return std::make_unique<ErrorSource>(err);
    }

    BuiltCodexRequest built = build_responses_request(agent_request, true, "openai-chatgpt");
    return std::make_unique<CodexCurlSource>("https://api.openai.com/v1/responses", built.req.dump(), std::move(built.names), token,
                                             stop_flag, "openai-chatgpt");
}

std::unique_ptr<EventSource> make_responses_source(const std::string& url, const json& agent_request, std::atomic<bool>* stop_flag,
                                                   const std::string& provider, std::string token) {
    BuiltCodexRequest built = build_responses_request(agent_request, false, provider);
    if (provider == "azure" && config_get_protocol().empty())
        built.req.erase("reasoning");
    if (token.empty())
        token = config_get_api_key(provider);
    return std::make_unique<CodexCurlSource>(url, built.req.dump(), std::move(built.names), token, stop_flag, provider);
}
