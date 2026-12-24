#include "util/debug_log.hpp"

#include <cctype>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <thread>

#include "platform/process.hpp"

namespace fs = std::filesystem;
using json = nebula::Json;

namespace nebula::debug {
namespace {

std::mutex g_mutex;
std::ofstream g_stream;
fs::path g_path;
constexpr std::uintmax_t kMaxLogBytes = 10 * 1024 * 1024;

std::string lowercase(std::string value) {
    for (char& ch : value)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

bool sensitive_key(const std::string& key) {
    const std::string lower = lowercase(key);
    for (const char* marker : {"authorization", "api_key", "apikey", "password", "secret", "token", "cookie", "credential"}) {
        if (lower.find(marker) != std::string::npos)
            return true;
    }
    return false;
}

json redact(const json& value) {
    if (value.is_object()) {
        json clean = json::object();
        for (auto it = value.begin(); it != value.end(); ++it)
            clean[it.key()] = sensitive_key(it.key()) ? json("[redacted]") : redact(it.value());
        return clean;
    }
    if (value.is_array()) {
        json clean = json::array();
        for (const auto& item : value)
            clean.push_back(redact(item));
        return clean;
    }
    return value;
}

std::string utc_timestamp() {
    const auto now = std::chrono::system_clock::now();
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t raw = std::chrono::system_clock::to_time_t(now);
    const std::tm utc = nebula::platform::utc_time(raw);
    std::ostringstream out;
    out << std::put_time(&utc, "%Y-%m-%dT%H:%M:%S") << '.' << std::setw(3) << std::setfill('0') << millis.count() << 'Z';
    return out.str();
}

long long current_pid() {
    return nebula::platform::process_id();
}

void protect_file(const fs::path& file) {
    std::error_code ec;
    fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, ec);
}

void rotate_if_needed() {
    if (g_path.empty())
        return;
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(g_path, ec);
    if (ec || size < kMaxLogBytes)
        return;

    g_stream.close();
    fs::path backup = g_path;
    backup += ".1";
    fs::remove(backup, ec);
    ec.clear();
    fs::rename(g_path, backup, ec);
    if (ec) {
        g_stream.open(g_path, std::ios::out | std::ios::app);
        return;
    }
    g_stream.open(g_path, std::ios::out | std::ios::trunc);
    if (!g_stream) {
        g_stream.clear();
        g_stream.open(g_path, std::ios::out | std::ios::app);
    }
    protect_file(g_path);
}

} // namespace

void initialize(const fs::path& path_value) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_stream.is_open())
        g_stream.close();

    std::error_code ec;
    if (!path_value.parent_path().empty())
        fs::create_directories(path_value.parent_path(), ec);
    if (ec)
        throw std::runtime_error("cannot create debug log directory: " + ec.message());

    g_stream.open(path_value, std::ios::out | std::ios::app);
    if (!g_stream)
        throw std::runtime_error("cannot open debug log: " + path_value.string());
    g_path = fs::absolute(path_value);
    protect_file(g_path);
    rotate_if_needed();
}

void shutdown() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_stream.is_open()) {
        g_stream.flush();
        g_stream.close();
    }
    g_path.clear();
}

bool enabled() noexcept {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_stream.is_open();
}

fs::path path() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_path;
}

void write(const std::string& event, const json& fields) noexcept {
    try {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_stream.is_open())
            return;
        rotate_if_needed();
        if (!g_stream.is_open())
            return;

        json record = {{"timestamp", utc_timestamp()}, {"event", event}, {"pid", current_pid()}};
        std::ostringstream thread_id;
        thread_id << std::this_thread::get_id();
        record["thread"] = thread_id.str();
        if (fields.is_object()) {
            for (auto it = fields.begin(); it != fields.end(); ++it)
                record[it.key()] = sensitive_key(it.key()) ? json("[redacted]") : redact(it.value());
        } else {
            record["data"] = redact(fields);
        }
        g_stream << record.dump() << '\n';
        g_stream.flush();
    } catch (...) {
        // Diagnostics must never alter runtime behavior.
    }
}

} // namespace nebula::debug
