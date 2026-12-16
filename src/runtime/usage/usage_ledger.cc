#include "platform/process.hpp"
#include "runtime/usage/usage.hpp"
#include "session/session.hpp"
#include "util/file_lock.hpp"
#include "util/json_io.hpp"
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <stdexcept>
namespace nebula::runtime {
namespace {
namespace fs = std::filesystem;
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
} // namespace
bool record_usage_event(const std::string& session, const json& event) {
    try {
        const std::string id = event.value("event_id", "");
        if (id.empty())
            return false;
        const long long timestamp = event.value("started_at", event.value("created_at", 0LL));
        if (!timestamp)
            return true; // Undated legacy reports cannot be assigned to a day.
        const auto directory = usage_directory();
        persistence::FileLock lock((directory / "ledger").string());
        const long long cleared = read_statistics(directory / "metadata.json").value("cleared_at_ms", 0LL);
        if (cleared && event.value("created_at_ms", event.value("created_at", 0LL) * 1000) <= cleared)
            return true;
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
        const auto file = directory / (date(timestamp) + ".json");
        json day = read_statistics(file);
        if (!event.contains("display_name") && day.contains(id) && day[id].contains("display_name"))
            compact["display_name"] = day[id]["display_name"];
        if (day.contains(id) && day[id] == compact)
            return true;
        day[id] = std::move(compact);
        return json_io::atomic_write_json(file.string(), day, 2, 0600);
    } catch (...) {
        return false;
    }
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
}
json usage_ledger_snapshot() {
    const auto directory = usage_directory();
    persistence::FileLock lock((directory / "ledger").string());
    const auto cleared = read_statistics(directory / "metadata.json").value("cleared_at_ms", 0LL);
    json records = json::object();
    for (const auto& item : fs::directory_iterator(directory)) {
        if (day_file(item.path()))
            records.update(read_statistics(item.path()));
    }
    return {{"records", records}, {"cleared_at_ms", cleared}};
}
} // namespace nebula::runtime
