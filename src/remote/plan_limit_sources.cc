#include "remote/plan_limit_sources.hpp"

#include "auth/codex_auth.hpp"
#include "auth/opencode_auth.hpp"
#include "platform/subprocess.hpp"
#include "platform/tls.hpp"
#include "remote/antigravity_source.hpp"

#include <condition_variable>
#include <cstdio>
#include <ctime>
#include <curl/curl.h>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

using nebula::runtime::PlanWindow;
using nlohmann::json;

namespace {

constexpr int kDay = 24 * 60;

std::optional<double> number(const json& object, const char* key) {
    if (!object.is_object() || !object.contains(key) || !object[key].is_number())
        return std::nullopt;
    return object[key].get<double>();
}

std::string text(const json& object, const char* key) {
    return object.is_object() && object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : std::string{};
}

const json& child(const json& object, const char* key) {
    static const json none;
    return object.is_object() && object.contains(key) ? object[key] : none;
}

// "2026-12-27T14:13:28Z", with or without fractions of a second; 0 when it is not one.
long long utc_seconds(const std::string& value) {
    int year = 0, month = 0, day = 0, hour = 0, minute = 0, second = 0;
    if (value.empty() || value.back() != 'Z' ||
        std::sscanf(value.c_str(), "%4d-%2d-%2dT%2d:%2d:%2d", &year, &month, &day, &hour, &minute, &second) != 6 || month < 1 ||
        month > 12)
        return 0;
    // Days since 1970 in the Gregorian calendar, counting years from March.
    const long long y = month <= 2 ? year - 1 : year;
    const long long era = y / 400, of_era = y - era * 400;
    const long long of_year = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const long long days = era * 146097 + of_era * 365 + of_era / 4 - of_era / 100 + of_year - 719468;
    return days * 86400 + hour * 3600 + minute * 60 + second;
}

PlanWindow window(int minutes, std::optional<double> used, long long resets_at, const std::string& group = {}) {
    PlanWindow result;
    result.id = nebula::runtime::plan_window_id(minutes);
    if (!group.empty())
        result.id = group + ":" + result.id;
    result.group = group;
    result.window_minutes = minutes;
    result.used_percent = used;
    result.resets_at = resets_at;
    return result;
}

size_t append(char* data, size_t size, size_t count, void* output) {
    static_cast<std::string*>(output)->append(data, size * count);
    return size * count;
}

json get_json(const char* url, const std::string& token, const std::string& extra_header = {}) {
    CURL* curl = curl_easy_init();
    if (!curl)
        return nullptr;
    nebula::platform::configure_curl_tls(curl);
    std::string body;
    curl_slist* headers = curl_slist_append(nullptr, ("Authorization: Bearer " + token).c_str());
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "User-Agent: nubols");
    if (!extra_header.empty())
        headers = curl_slist_append(headers, extra_header.c_str());
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, append);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
    const auto result = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return result == CURLE_OK && status == 200 ? json::parse(body, nullptr, false) : json();
}

void refresh_chatgpt() {
    const auto session = codex_cli_session();
    if (!session)
        return;
    const auto account = session->account_id.empty() ? std::string{} : "ChatGPT-Account-Id: " + session->account_id;
    nebula::runtime::record_plan_windows(
        "codex", chatgpt_usage_windows(get_json("https://chatgpt.com/backend-api/wham/usage", session->access_token, account)));
}

void refresh_opencode() {
    nebula::runtime::record_plan_windows("opencode-go",
                                         opencode_usage_windows(get_json("https://opencode.ai/zen/go/v1/usage", opencode_api_key())));
}

void refresh_antigravity() {
    nebula::platform::SubprocessOptions options;
    options.argv = {antigravity_executable(), "usage", "--json"};
    options.path_search = false;
    options.stdin_null = true;
    options.stdout_pipe = true;
    options.stderr_null = true;
    const auto output = nebula::platform::run_command_capture(options, {}, 15000, 1 << 20);
    if (!output.spawn_failed && output.exit_code == 0)
        nebula::runtime::record_plan_windows(
            "antigravity", antigravity_usage_windows(json::parse(output.stdout_data, nullptr, false), std::time(nullptr)));
}

std::vector<std::pair<std::string, std::function<void()>>> connected_sources() {
    std::vector<std::pair<std::string, std::function<void()>>> sources;
    if (chatgpt_has_credentials() && codex_cli_session())
        sources.emplace_back("codex", refresh_chatgpt);
    if (opencode_has_credentials())
        sources.emplace_back("opencode-go", refresh_opencode);
    if (!antigravity_executable().empty())
        sources.emplace_back("antigravity", refresh_antigravity);
    return sources;
}

struct Refresh {
    std::mutex mutex;
    std::condition_variable done;
    int running = 0;
    std::map<std::string, std::chrono::steady_clock::time_point> asked;
};

// Never destroyed: a late answer may arrive while the process exits.
Refresh& refresh_state() {
    static auto* state = new Refresh;
    return *state;
}

} // namespace

std::vector<PlanWindow> chatgpt_usage_windows(const json& response) {
    std::vector<PlanWindow> windows;
    const auto add = [&](const json& limit, const std::string& group) {
        for (const char* key : {"primary_window", "secondary_window"}) {
            const auto& value = child(limit, key);
            const auto seconds = number(value, "limit_window_seconds");
            const auto reset = number(value, "reset_at");
            if (seconds && *seconds >= 60 && *seconds < 1e9 && reset)
                windows.push_back(
                    window(static_cast<int>(*seconds / 60), number(value, "used_percent"), static_cast<long long>(*reset), group));
        }
    };
    add(child(response, "rate_limit"), {});
    const auto& additional = child(response, "additional_rate_limits");
    if (additional.is_array())
        for (const auto& limit : additional)
            if (const auto name = text(limit, "limit_name"); !name.empty())
                add(child(limit, "rate_limit"), name);
    return windows;
}

std::vector<PlanWindow> opencode_usage_windows(const json& response) {
    std::vector<PlanWindow> windows;
    const auto& usage = child(response, "usage");
    for (const auto& [key, minutes] : {std::pair{"rolling", 300}, std::pair{"weekly", 7 * kDay}, std::pair{"monthly", 30 * kDay}}) {
        const auto& meter = child(usage, key);
        const auto used = number(meter, "percent");
        const auto reset = utc_seconds(text(meter, "resetsAt"));
        if (used && reset)
            windows.push_back(window(minutes, used, reset));
    }
    return windows;
}

std::vector<PlanWindow> antigravity_usage_windows(const json& response, long long now) {
    std::vector<PlanWindow> windows;
    const auto& groups = child(child(child(response, "command"), "data"), "groups");
    if (!groups.is_array())
        return windows;
    for (const auto& group : groups) {
        const auto& buckets = child(group, "buckets");
        if (!buckets.is_array())
            continue;
        for (const auto& bucket : buckets) {
            const auto length = text(bucket, "window");
            const int minutes = length == "5h" ? 300 : length == "weekly" ? 7 * kDay : 0;
            const auto remaining = number(bucket, "remaining_fraction");
            if (!minutes || !remaining)
                continue;
            // An untouched window has no reset time: it would start with the next request.
            const auto reset = utc_seconds(text(bucket, "reset_time"));
            windows.push_back(window(minutes, (1 - *remaining) * 100, reset ? reset : now + minutes * 60LL, text(group, "name")));
        }
    }
    return windows;
}

std::vector<std::string> plan_limit_providers() {
    std::vector<std::string> providers;
    for (const auto& source : connected_sources())
        providers.push_back(source.first);
    return providers;
}

void refresh_plan_limits(std::chrono::milliseconds wait) {
    auto sources = connected_sources();
    auto& state = refresh_state();
    std::unique_lock lock(state.mutex);
    const auto now = std::chrono::steady_clock::now();
    for (auto& [provider, refresh] : sources) {
        const auto asked = state.asked.find(provider);
        if (asked != state.asked.end() &&
            now - asked->second < std::chrono::seconds(nebula::runtime::plan_windows(provider).empty() ? 10 : 60))
            continue;
        state.asked[provider] = now;
        ++state.running;
        std::thread([&state, refresh = std::move(refresh)] {
            try {
                refresh();
            } catch (...) { // the last known windows stay
            }
            const std::lock_guard finished(state.mutex);
            --state.running;
            state.done.notify_all();
        }).detach();
    }
    state.done.wait_for(lock, wait, [&] {
        return state.running == 0;
    });
}
