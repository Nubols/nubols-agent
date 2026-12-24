#include "platform/process.hpp"
#include "runtime/usage/usage.hpp"
#include "session/session.hpp"
#include "util/allocator.hpp"
#include "util/file_lock.hpp"
#include "util/json_io.hpp"
#include <algorithm>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
namespace nebula::runtime {
namespace {
namespace fs = std::filesystem;
struct CachedDayFile {
    fs::file_time_type mtime{};
    std::uintmax_t size = 0;
    std::shared_ptr<const json> data; // Shared, never copied: a busy month is tens of MB
};
std::mutex g_day_cache_mutex;
std::unordered_map<std::string, CachedDayFile> g_day_cache;

fs::path usage_directory() {
    const fs::path path = fs::path(nebula_dir()) / "usage";
    fs::create_directories(path);
    fs::permissions(path, fs::perms::owner_all, fs::perm_options::replace);
    return path;
}
json read_statistics(const fs::path& path) {
    if (!fs::exists(path))
        return json::object();
    std::ifstream input(path);
    const json value = json::parse(input, nullptr, false);
    if (!value.is_object())
        throw std::runtime_error("Invalid local usage statistics");
    return value;
}
std::shared_ptr<const json> read_day_cached(const fs::path& path) {
    static const auto empty = std::make_shared<const json>(json::object());
    std::error_code ec;
    const auto mtime = fs::last_write_time(path, ec);
    if (ec)
        return empty;
    const auto size = fs::file_size(path, ec);
    if (ec)
        return empty;
    const std::string key = path.string();
    {
        std::lock_guard<std::mutex> lock(g_day_cache_mutex);
        const auto it = g_day_cache.find(key);
        if (it != g_day_cache.end() && it->second.mtime == mtime && it->second.size == size)
            return it->second.data;
    }
    auto parsed = std::make_shared<const json>(read_statistics(path));
    nebula::note_heavy_load();
    {
        std::lock_guard<std::mutex> lock(g_day_cache_mutex);
        g_day_cache[key] = CachedDayFile{mtime, size, parsed};
    }
    return parsed;
}
void invalidate_day_cache(const fs::path& path) {
    std::lock_guard<std::mutex> lock(g_day_cache_mutex);
    g_day_cache.erase(path.string());
}
void clear_day_cache() {
    std::lock_guard<std::mutex> lock(g_day_cache_mutex);
    g_day_cache.clear();
}
bool day_file(const fs::path& path) {
    const std::string name = path.filename().string();
    return name.size() == 15 && name[4] == '-' && name[7] == '-' && name.substr(10) == ".json";
}
std::string date(long long timestamp) {
    time_t t = timestamp;
    tm local = nebula::platform::local_time(t);
    char result[16];
    std::strftime(result, sizeof(result), "%Y-%m-%d", &local);
    return result;
}
json compact_usage_event(const std::string& session, const json& event) {
    json compact = {{"session_id", session}, {"display_name", event.value("display_name", session)}};
    for (const char* key : {"event_id", "started_at", "created_at", "created_at_ms", "purpose", "status", "provider", "model",
                            "billing_kind", "pricing_snapshot", "price_estimate", "tokens"})
        if (event.contains(key))
            compact[key] = event[key];
    if (!compact.contains("tokens"))
        compact.update(request_usage_details(compact, event.value("usage", json::object())));
    const json raw = event.value("usage", json::object());
    long long reasoning = raw.value("reasoning_tokens", 0LL);
    for (const char* key : {"output_tokens_details", "completion_tokens_details"})
        if (raw.contains(key) && raw[key].is_object())
            reasoning = raw[key].value("reasoning_tokens", reasoning);
    compact["tokens"]["reasoning"] = reasoning;
    return compact;
}
} // namespace
std::string usage_day(const json& event) {
    const long long timestamp = event.value("started_at", event.value("created_at", 0LL));
    return timestamp ? date(timestamp) : "";
}
json session_usage_events(const std::string& session, const json& days) {
    json events = json::array();
    if (!days.is_array() || days.empty())
        return events;
    const auto directory = usage_directory();
    persistence::FileLock lock((directory / "ledger").string());
    for (const auto& day : days) {
        const auto records = read_day_cached(directory / (day.get<std::string>() + ".json"));
        for (auto it = records->begin(); it != records->end(); ++it) {
            if (it.value().value("session_id", "") != session || it.key().rfind("legacy_", 0) == 0)
                continue;
            json event = it.value();
            const json tokens = event.value("tokens", json::object());
            if (tokens.value("measured", false))
                event["usage"] = {{"prompt_tokens", tokens.value("input", 0LL)},
                                  {"completion_tokens", tokens.value("output", 0LL)},
                                  {"total_tokens", tokens.value("total", 0LL)},
                                  {"cached_tokens", tokens.value("cached", 0LL)},
                                  {"reasoning_tokens", tokens.value("reasoning", 0LL)}};
            events.push_back(std::move(event));
        }
    }
    std::stable_sort(events.begin(), events.end(), [](const json& a, const json& b) {
        return a.value("created_at_ms", 0LL) < b.value("created_at_ms", 0LL);
    });
    return events;
}
void rename_usage_session(const std::string& from, const std::string& to, const json& days) {
    if (!days.is_array() || days.empty())
        return;
    try {
        const auto directory = usage_directory();
        persistence::FileLock lock((directory / "ledger").string());
        for (const auto& day : days) {
            const auto file = directory / (day.get<std::string>() + ".json");
            json records = *read_day_cached(file);
            bool changed = false;
            for (auto& record : records) {
                if (record.value("session_id", "") != from)
                    continue;
                record["session_id"] = to;
                if (record.value("display_name", "") == from)
                    record["display_name"] = to;
                changed = true;
            }
            if (changed && json_io::atomic_write_json(file.string(), records, 2, 0600))
                invalidate_day_cache(file);
        }
    } catch (const std::exception& error) {
        json_io::report_damage("usage records of " + to + " keep its former name: " + error.what());
    }
}
bool record_usage_events_batch(const std::vector<std::pair<std::string, json>>& events) {
    if (events.empty())
        return true;
    try {
        const auto directory = usage_directory();
        persistence::FileLock lock((directory / "ledger").string());
        const long long cleared = read_statistics(directory / "metadata.json").value("cleared_at_ms", 0LL);
        std::map<std::string, std::vector<std::pair<std::string, json>>> by_day;
        for (const auto& [session, event] : events) {
            const std::string id = event.value("event_id", "");
            if (id.empty())
                return false;
            const long long timestamp = event.value("started_at", event.value("created_at", 0LL));
            if (!timestamp)
                continue; // Undated legacy reports cannot be assigned to a day.
            if (cleared && event.value("created_at_ms", event.value("created_at", 0LL) * 1000) <= cleared)
                continue;
            by_day[date(timestamp)].emplace_back(session, event);
        }
        for (const auto& [day_key, day_events] : by_day) {
            const auto file = directory / (day_key + ".json");
            json day = *read_day_cached(file);
            bool modified = false;
            for (const auto& [session, event] : day_events) {
                const std::string id = event.value("event_id", "");
                json compact = compact_usage_event(session, event);
                if (!event.contains("display_name") && day.contains(id) && day[id].contains("display_name"))
                    compact["display_name"] = day[id]["display_name"];
                if (day.contains(id) && day[id] == compact)
                    continue;
                day[id] = std::move(compact);
                modified = true;
            }
            if (modified) {
                if (!json_io::atomic_write_json(file.string(), day, 2, 0600))
                    return false;
                invalidate_day_cache(file);
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}
bool record_usage_event(const std::string& session, const json& event) {
    const std::string id = event.value("event_id", "");
    if (id.empty())
        return false;
    const long long timestamp = event.value("started_at", event.value("created_at", 0LL));
    if (!timestamp)
        return true; // Undated legacy reports cannot be assigned to a day.
    return record_usage_events_batch({{session, event}});
}

void clear_usage_statistics() {
    const auto directory = usage_directory();
    persistence::FileLock lock((directory / "ledger").string());
    const auto now =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (!json_io::atomic_write_json((directory / "metadata.json").string(), {{"cleared_at_ms", now}}, 2, 0600))
        throw std::runtime_error("Cannot clear local usage statistics");
    for (const auto& item : fs::directory_iterator(directory)) {
        if (!day_file(item.path()))
            continue;
        fs::remove(item.path());
        fs::remove(item.path().string() + ".bak");
    }
    clear_day_cache();
}
UsageLedger usage_ledger_snapshot(int days, long long now) {
    const auto directory = usage_directory();
    persistence::FileLock lock((directory / "ledger").string());
    const auto cleared = read_statistics(directory / "metadata.json").value("cleared_at_ms", 0LL);
    std::string min_day;
    if (days > 0) {
        const long long reference = now > 0 ? now : static_cast<long long>(std::time(nullptr));
        // Include a 1-day margin on the filename filter so timezone boundaries never drop valid records.
        min_day = date(std::max(0LL, reference - static_cast<long long>(days + 1) * 86400LL));
    }
    UsageLedger ledger;
    ledger.cleared_at_ms = cleared;
    for (const auto& item : fs::directory_iterator(directory)) {
        if (!day_file(item.path()))
            continue;
        if (!min_day.empty()) {
            const std::string stem = item.path().filename().string().substr(0, 10);
            if (stem < min_day)
                continue;
        }
        ledger.days.push_back(read_day_cached(item.path()));
    }
    return ledger;
}
} // namespace nebula::runtime
