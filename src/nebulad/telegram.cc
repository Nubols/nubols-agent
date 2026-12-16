#include "config/hooks.hpp"
#include "nebulad/template.hpp"
#include "nebulad/work_queue.hpp"
#include "platform/tls.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/hook_sources.hpp"

#include "hooks/hooks_runner.hpp"
#include <atomic>
#include <chrono>
#include <curl/curl.h>
#include <thread>

extern std::atomic<bool> g_stop;

static size_t write_cb(char* ptr, size_t sz, size_t n, void* ud) {
    auto& body = *static_cast<std::string*>(ud);
    if (sz * n > 1024 * 1024 - body.size())
        return 0;
    body.append(ptr, sz * n);
    return sz * n;
}

static std::string tg_get(const std::string& token, const std::string& method, const std::string& query,
                          nebula::runtime::HookSourceState* state) {
    std::string url = "https://api.telegram.org/bot" + token + "/" + method;
    if (!query.empty())
        url += "?" + query;

    CURL* curl = curl_easy_init();
    nebula::platform::configure_curl_tls(curl);
    if (!curl)
        return "";
    std::string body;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 35L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, state);
    curl_easy_setopt(
        curl, CURLOPT_XFERINFOFUNCTION, +[](void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return g_stop || static_cast<nebula::runtime::HookSourceState*>(data)->stopped ? 1 : 0;
        });
    curl_easy_perform(curl);
    curl_easy_cleanup(curl);
    return body;
}

void run_telegram_source(std::shared_ptr<nebula::runtime::HookSourceState> state, const TelegramFetch& fetch) {
    long long offset = 0;
    const auto backoff = [&] {
        for (int i = 0; i < 50 && !g_stop && !state->stopped; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    };

    while (!g_stop && !state->stopped) {
        const auto token = state->snapshot().telegram_token;
        std::string query = "timeout=30&allowed_updates=[\"message\"]";
        if (offset > 0)
            query += "&offset=" + std::to_string(offset);

        std::string raw = fetch ? fetch(token, query, *state) : tg_get(token, "getUpdates", query, state.get());
        if (raw.empty()) {
            backoff();
            continue;
        }
        if (g_stop || state->stopped)
            break;
        const auto hooks = state->snapshot().hooks;

        json resp;
        try {
            resp = json::parse(raw);
        } catch (...) {
            backoff();
            continue;
        }
        if (!resp.is_object() || !resp.value("ok", false) || !resp.contains("result") || !resp["result"].is_array()) {
            backoff();
            continue;
        }

        for (auto& update : resp["result"]) {
            long long uid = update.value("update_id", 0LL);
            if (uid >= offset)
                offset = uid + 1;

            if (!update.contains("message"))
                continue;
            json& msg = update["message"];

            auto vars = flatten_json(msg);
            vars["text"] = msg.value("text", "");
            vars["from.first_name"] = msg.contains("from") ? msg["from"].value("first_name", "") : "";
            vars["from.username"] = msg.contains("from") ? msg["from"].value("username", "") : "";

            for (auto& hook : hooks) {
                if (hook.event != "telegram")
                    continue;
                if (!hook.filter.empty()) {
                    bool ok = true;
                    for (auto& [k, v] : hook.filter.items()) {
                        auto it = vars.find(k);
                        std::string exp = v.is_string() ? v.get<std::string>() : v.dump();
                        if (it == vars.end() || it->second != exp) {
                            ok = false;
                            break;
                        }
                    }
                    if (!ok)
                        continue;
                }
                bool fire_default = hook.default_session || hook.name.empty();
                if (!push_work(hook.name, fire_default, render_template(hook.prompt, vars), "telegram", hook.source_id))
                    continue;
                emit_diagnostic({{"source", "telegram"}, {"message", "message" + (hook.name.empty() ? "" : "  hook:" + hook.name)}});
            }
        }
    }
}
