#include "runtime/usage/plan_limits.hpp"
#include "runtime/paths.hpp"
#include "util/json_io.hpp"

#include <cmath>
#include <ctime>
#include <functional>
#include <mutex>

namespace nebula::runtime {
namespace {

std::mutex limits_mutex;

std::string limits_path() {
    return (nebula_root() / "cache" / "plan-limits.json").string();
}

// {provider: {id: window}}
nebula::Json load_limits() {
    auto data = json_io::load_object(limits_path());
    return data.is_object() ? data : nebula::Json::object();
}

void save_limits(const nebula::Json& data) {
    std::error_code ignored;
    std::filesystem::create_directories(nebula_root() / "cache", ignored);
    json_io::atomic_write_json(limits_path(), data, 2, 0600);
}

bool expired(const nebula::Json& window, long long now) {
    const auto reset = window.value("resetsAt", nebula::Json{});
    return !reset.is_number_integer() || reset.get<long long>() <= now;
}

// A window that reset since it was reported is unused until the next request.
// It stays listed, so the plan does not lose it until its provider answers.
bool start_over(nebula::Json& window, long long now) {
    constexpr long long kForgetAfter = 7 * 24 * 3600;
    const auto reset = window.value("resetsAt", nebula::Json{});
    const long long minutes = window.value("windowMinutes", 0);
    if (!reset.is_number_integer() || minutes <= 0 || now - reset.get<long long>() > kForgetAfter)
        return false;
    window["resetsAt"] = now + minutes * 60;
    window["reportedAt"] = now;
    if (window.contains("usedPercent"))
        window["usedPercent"] = 0.0;
    return true;
}

} // namespace

std::string plan_window_id(int window_minutes) {
    if (window_minutes == 300)
        return "five_hour";
    if (window_minutes == 10080)
        return "seven_day";
    return std::to_string(window_minutes) + "m";
}

void record_plan_windows(const std::string& provider, const std::vector<PlanWindow>& windows, const std::string& account) {
    if (provider.empty() || windows.empty())
        return;
    const auto now = static_cast<long long>(std::time(nullptr));
    const std::lock_guard lock(limits_mutex);
    auto data = load_limits();
    auto& entries = data[provider];
    const auto account_key = account.empty() ? std::string{} : std::to_string(std::hash<std::string>{}(account));
    if (!entries.is_object() || (!account_key.empty() && entries.value("account", std::string{}) != account_key))
        entries = nebula::Json::object();
    if (!account_key.empty())
        entries["account"] = account_key;
    for (const auto& window : windows) {
        if (window.id.empty() || window.resets_at <= now)
            continue;
        nebula::Json value = {{"id", window.id}, {"resetsAt", window.resets_at}, {"reportedAt", now}};
        if (window.used_percent && std::isfinite(*window.used_percent))
            value["usedPercent"] = std::fmin(100.0, std::fmax(0.0, *window.used_percent));
        if (window.window_minutes > 0)
            value["windowMinutes"] = window.window_minutes;
        if (!window.group.empty())
            value["group"] = window.group;
        entries[window.id] = std::move(value);
    }
    for (auto it = entries.begin(); it != entries.end();)
        it = it.value().is_object() && expired(it.value(), now) ? entries.erase(it) : std::next(it);
    save_limits(data);
}

void retain_plan_account(const std::string& provider, const std::string& account) {
    if (account.empty())
        return;
    const auto account_key = std::to_string(std::hash<std::string>{}(account));
    const std::lock_guard lock(limits_mutex);
    auto data = load_limits();
    if (data.contains(provider) && data[provider].value("account", std::string{}) != account_key) {
        data.erase(provider);
        save_limits(data);
    }
}

void forget_plan_windows(const std::string& provider) {
    const std::lock_guard lock(limits_mutex);
    auto data = load_limits();
    if (data.erase(provider))
        save_limits(data);
}

nebula::Json plan_windows() {
    const auto now = static_cast<long long>(std::time(nullptr));
    nebula::Json result = nebula::Json::array();
    const std::lock_guard lock(limits_mutex);
    const auto data = load_limits();
    for (const auto& [provider, entries] : data.items()) {
        if (!entries.is_object())
            continue;
        for (const auto& [id, window] : entries.items()) {
            if (!window.is_object())
                continue;
            auto value = window;
            if (expired(window, now) && !start_over(value, now))
                continue;
            value["provider"] = provider;
            result.push_back(std::move(value));
        }
    }
    return result;
}

nebula::Json plan_windows(const std::string& provider) {
    nebula::Json result = nebula::Json::array();
    for (auto window : plan_windows()) {
        if (window.value("provider", "") != provider)
            continue;
        window.erase("provider");
        window.erase("reportedAt");
        result.push_back(std::move(window));
    }
    return result;
}

} // namespace nebula::runtime
