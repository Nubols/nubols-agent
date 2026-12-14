#include "config/hooks.hpp"
#include "hooks/hooks_runner.hpp"
#include "nebulad/work_queue.hpp"
#include "platform/process.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/hook_sources.hpp"
#include <map>

#include <atomic>
#include <chrono>
#include <ctime>
#include <stdexcept>
#include <thread>

extern std::atomic<bool> g_stop;

static int parse_interval(const std::string& s) {
    if (s.empty())
        return 0;
    try {
        size_t idx;
        int n = std::stoi(s, &idx);
        if (idx >= s.size())
            return n;
        switch (s[idx]) {
        case 's':
            return n;
        case 'm':
            return n * 60;
        case 'h':
            return n * 3600;
        case 'd':
            return n * 86400;
        }
    } catch (...) {
    }
    return 0;
}

// Parse "HH:MM" → {hour, minute}. Returns {-1,-1} on failure.
static std::pair<int, int> parse_at(const std::string& s) {
    if (s.size() != 5 || s[2] != ':')
        return {-1, -1};
    try {
        int h = std::stoi(s.substr(0, 2));
        int m = std::stoi(s.substr(3, 2));
        if (h < 0 || h > 23 || m < 0 || m > 59)
            return {-1, -1};
        return {h, m};
    } catch (...) {
        return {-1, -1};
    }
}

static void fire(const Hook& h) {
    bool fire_default = h.default_session || h.name.empty();
    if (!push_work(h.name, fire_default, h.prompt, "cron", h.source_id))
        return;
    emit_diagnostic(
        {{"source", "cron"},
         {"message", (!h.every.empty() ? "every=" + h.every : "at=" + h.at) + (h.name.empty() ? "" : "  hook:" + h.name)}});
}

void run_cron_source(const std::shared_ptr<nebula::runtime::HookSourceState>& source) {
    struct State {
        std::chrono::steady_clock::time_point next;
        int last_day = -1;
    };
    std::map<std::string, State> states;
    while (!g_stop && !source->stopped) {
        const auto now = std::chrono::steady_clock::now();
        const auto current = source->snapshot();
        std::map<std::string, State> active;
        std::time_t wall = std::time(nullptr);
        std::tm local = nebula::platform::local_time(wall);
        for (const auto& hook : current.hooks) {
            const auto key = hook.source_file + "#" + hook.name + "#" + hook.every + "#" + hook.at;
            const int interval = parse_interval(hook.every);
            auto found = states.find(key);
            State state = found == states.end() ? State{now + std::chrono::seconds(interval), -1} : found->second;
            bool due = false;
            if (interval > 0 && now >= state.next) {
                state.next = now + std::chrono::seconds(interval);
                due = true;
            }
            if (!hook.at.empty()) {
                const auto [hour, minute] = parse_at(hook.at);
                const int day = local.tm_year * 366 + local.tm_yday;
                if (hour == local.tm_hour && minute == local.tm_min && state.last_day != day) {
                    state.last_day = day;
                    due = true;
                }
            }
            if (due && !source->stopped && !g_stop)
                fire(hook);
            active.emplace(key, state);
        }
        states.swap(active);
        for (int i = 0; i < 10 && !g_stop && !source->stopped; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}
