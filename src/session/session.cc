#include "session/session.hpp"
#include "runtime/execution/job_budget.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/paths.hpp"
#include "runtime/usage/usage.hpp"
#include "runtime/wsl_side.hpp"
#include "session/history_file.hpp"
#include "session/pending_input.hpp"
#include "util/file_lock.hpp"
#include "util/json_io.hpp"

#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "util/crypto.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>

namespace fs = std::filesystem;

static std::map<std::string, json>& transient_usage_states();
static std::mutex& transient_state_mutex();
static json load_transient_messages(const std::string& chat_name);
static std::map<std::string, std::string>& transient_opencode_ids() {
    static std::map<std::string, std::string> ids;
    return ids;
}

// ---- Per-chat mutex ----

namespace {
struct ChatMutexRegistry {
    std::mutex mtx;
    std::map<std::string, std::weak_ptr<std::mutex>> entries;
};
std::shared_ptr<ChatMutexRegistry> chat_mutex_registry() {
    static auto registry = std::make_shared<ChatMutexRegistry>();
    return registry;
}
} // namespace

static std::shared_ptr<std::mutex> registry_mutex(const std::shared_ptr<ChatMutexRegistry>& registry, const std::string& name) {
    std::lock_guard<std::mutex> lock(registry->mtx);
    auto& entry = registry->entries[name];
    auto ptr = entry.lock();
    if (!ptr) {
        ptr = std::shared_ptr<std::mutex>(new std::mutex, [registry, name](std::mutex* mutex) {
            delete mutex;
            std::lock_guard<std::mutex> guard(registry->mtx);
            auto it = registry->entries.find(name);
            // A concurrent lookup may already have installed a new owner.
            if (it != registry->entries.end() && it->second.expired())
                registry->entries.erase(it);
        });
        entry = ptr;
    }
    return ptr;
}

std::shared_ptr<std::mutex> chat_mutex(const std::string& name) {
    return registry_mutex(chat_mutex_registry(), name);
}

size_t chat_mutex_registry_size() {
    auto registry = chat_mutex_registry();
    std::lock_guard<std::mutex> lock(registry->mtx);
    return registry->entries.size();
}

// ---- Paths ----

bool is_transient_chat(const std::string& name) {
    return name.rfind("__nebula_untitled_", 0) == 0;
}

std::string new_transient_chat_id() {
    static std::mutex mtx;
    static unsigned long seq = 0;
    std::lock_guard<std::mutex> lock(mtx);
    return "__nebula_untitled_" + std::to_string(nebula::platform::process_id()) + "_" + std::to_string(++seq);
}

std::string nebula_dir() {
    return nebula::runtime::nebula_root().string();
}

std::string nebula_workspace_root() {
    return nebula::runtime::workspace_root().string();
}

std::vector<std::string> find_nebula_dirs() {
    return nebula::runtime::capability_directories();
}

static std::string chats_dir() {
    std::string dir = nebula_dir() + "/chats";
    std::error_code ec;
    if (fs::create_directories(dir, ec))
        nebula::platform::restrict_dir_permissions(dir);
    return dir;
}

static std::string chat_path(const std::string& name) {
    return chats_dir() + "/" + name + ".json";
}

static std::string state_path() {
    return nebula_dir() + "/state.json";
}

static std::string& runtime_active_chat() {
    static std::string active;
    return active;
}

static thread_local std::string scoped_active_chat;

static std::mutex& active_chat_mutex() {
    static std::mutex mtx;
    return mtx;
}

// ---- State helpers ----

static json load_state() {
    return nebula::json_io::load_object(state_path());
}

static void save_state(const json& state) {
    nebula::json_io::atomic_write_json(state_path(), state);
}

// ---- Chat storage ----

long long message_timestamp_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

static std::string usage_event_id() {
    unsigned char bytes[16];
    if (nebula::util::random_bytes(bytes, sizeof(bytes))) {
        static const char hex[] = "0123456789abcdef";
        std::string out;
        out.reserve(sizeof(bytes) * 2);
        for (unsigned char byte : bytes) {
            out.push_back(hex[byte >> 4]);
            out.push_back(hex[byte & 0x0f]);
        }
        return out;
    }

    static std::mutex fallback_mtx;
    static unsigned long long fallback_seq = 0;
    std::lock_guard<std::mutex> lock(fallback_mtx);
    return std::to_string(nebula::platform::process_id()) + "-" + std::to_string(message_timestamp_ms()) + "-" +
           std::to_string(++fallback_seq);
}

std::vector<std::string> list_chats() {
    namespace fs = std::filesystem;
    std::vector<std::pair<fs::file_time_type, std::string>> entries;
    for (auto& entry : fs::directory_iterator(chats_dir())) {
        if (entry.path().extension() != ".json")
            continue;
        entries.push_back({fs::last_write_time(entry.path()), entry.path().stem().string()});
    }
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first)
            return a.first > b.first;
        return a.second < b.second;
    });

    std::vector<std::string> names;
    names.reserve(entries.size());
    for (auto& [_, name] : entries)
        names.push_back(name);
    return names;
}

bool chat_exists(const std::string& name) {
    if (is_transient_chat(name))
        return false;
    std::error_code ec;
    return fs::is_regular_file(chat_path(name), ec);
}

json durable_chat_messages(const json& messages) {
    json durable = json::array();
    if (!messages.is_array())
        return durable;
    for (const auto& message : messages) {
        if (message.is_object() && message.value("role", "") == "thinking")
            continue;
        durable.push_back(message);
    }
    return durable;
}

namespace {
std::string history_lock_target(const std::string& name) {
    const fs::path path(chat_path(name));
    return (path.parent_path() / ("." + path.filename().string())).string();
}
std::string file_revision(const std::string& path) {
    if (!fs::exists(path))
        return "missing";
    const auto digest = nebula::util::sha256_file(path);
    if (!digest)
        throw std::runtime_error("Cannot calculate chat history revision");
    static const char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(digest->size() * 2);
    for (unsigned char byte : *digest) {
        result += hex[byte >> 4];
        result += hex[byte & 15];
    }
    return result;
}
std::string history_revision(const std::string& name) {
    nebula::platform::FileStamp stamp;
    return nebula::platform::stat_file_stamp(chat_path(name), stamp) ? nebula::history::revision(stamp) : "missing";
}
// For callers that hold the chat's storage lock.
json read_chat_unlocked(const std::string& name) {
    return is_transient_chat(name) ? load_transient_messages(name) : nebula::history::read(chat_path(name));
}
// Replaces what the compaction summary stands for. What later requests still
// need stays: the user's latest message, and the subagent reports already seen.
bool sent_as_summary(const json& compact, std::size_t position) {
    const int end = compact.value("end_index", -1);
    return compact.is_object() && compact.value("start_index", -1) == 0 && end >= 0 && !compact.value("summary", "").empty() &&
           position <= static_cast<std::size_t>(end) && static_cast<int>(position) != compact.value("kept_user_index", -1);
}
bool is_user_request(const json& message) {
    return message.is_object() && message.value("role", "") == "user" && !message.value("command_input", false);
}
std::string pending_path(const std::string& name) {
    return nebula_dir() + "/pending/" + name + ".json";
}
} // namespace

std::optional<PendingInputSnapshot> pending_input_snapshot(const std::string& chat,
                                                           const std::function<bool(PendingInputSnapshot&)>& mutate) {
    if (chat.empty() || chat == "." || chat == ".." || chat.find_first_of("/\\") != std::string::npos ||
        chat.find('\0') != std::string::npos || is_transient_chat(chat) || !chat_exists(chat))
        return std::nullopt;
    nebula::persistence::FileLock transaction(history_lock_target(chat));
    if (!chat_exists(chat))
        return std::nullopt;
    const auto path = pending_path(chat);
    PendingInputSnapshot state{json::array(), file_revision(path)};
    if (state.revision != "missing") {
        // A backup may contain already consumed messages. Never replay it.
        std::ifstream input(path);
        state.entries = json::parse(input, nullptr, false);
        if (!state.entries.is_array())
            throw std::runtime_error("Cannot read pending input");
    }
    if (mutate && mutate(state)) {
        if (!nebula::json_io::atomic_write_json(path, state.entries))
            throw std::runtime_error("Cannot save pending input");
        state.revision = file_revision(path);
    }
    return state;
}
static void save_chat_unlocked(const std::string& name, const json& messages, nebula::history::Cursor* cursor = nullptr) {
    if (is_transient_chat(name))
        return;
    ensure_session_location(name);
    nebula::history::Cursor scanned;
    nebula::history::write(chat_path(name), messages, cursor ? *cursor : scanned);
}

json load_chat(const std::string& name) {
    if (is_transient_chat(name))
        return load_transient_messages(name);
    if (!chat_exists(name))
        return json::array();
    nebula::persistence::FileLock transaction(history_lock_target(name));
    return read_chat_unlocked(name);
}

bool each_saved_message(const std::string& name, const std::function<bool(const std::string&)>& message) {
    if (is_transient_chat(name) || !chat_exists(name))
        return false;
    nebula::persistence::FileLock transaction(history_lock_target(name));
    std::ifstream input(chat_path(name), std::ios::binary);
    return input && nebula::history::each_message(input, [&](std::uint64_t, const std::string& text) {
                        return message(text);
                    }).has_value();
}

bool chat_history_empty(const std::string& name) {
    nebula::platform::FileStamp stamp;
    // Longer than an empty list with some space around it.
    if (chat_history_stamp(name, stamp) && stamp.size > 16)
        return false;
    return load_chat(name).empty();
}

json load_chat_end(const std::string& name, std::size_t count) {
    if (is_transient_chat(name) || !chat_exists(name)) {
        json messages = load_chat(name);
        if (messages.size() > count)
            messages.erase(messages.begin(), messages.end() - static_cast<std::ptrdiff_t>(count));
        return messages;
    }
    nebula::persistence::FileLock transaction(history_lock_target(name));
    return nebula::history::read_last(chat_path(name), count);
}

ChatHistorySnapshot load_live_chat_snapshot(const std::string& name) {
    if (is_transient_chat(name))
        return load_chat_snapshot(name);
    const json compact = load_session_compaction(name);
    nebula::persistence::FileLock transaction(history_lock_target(name));
    auto cursor = std::make_shared<nebula::history::Cursor>();
    json messages = json::array();
    json latest_request;
    std::size_t latest_position = 0;
    *cursor = nebula::history::scan(chat_path(name), [&](std::size_t position, const std::string& text) {
        if (!sent_as_summary(compact, position) || text.find("\"list_subagents\"") != std::string::npos) {
            messages.push_back(json::parse(text));
            return;
        }
        messages.push_back(nebula::history::omitted_message());
        if (text.find("\"user\"") == std::string::npos)
            return;
        if (json message = json::parse(text); is_user_request(message)) {
            latest_request = std::move(message);
            latest_position = position;
        }
    });
    if (!latest_request.is_null())
        messages[latest_position] = std::move(latest_request);
    // A summary of more messages than there are is not used, and a damaged file
    // may be recovered from its copy.
    if ((cursor->known && !cursor->complete) || compact.value("end_index", -1) >= static_cast<int>(messages.size()))
        messages = read_chat_unlocked(name);
    return {std::move(messages), history_revision(name), std::move(cursor)};
}

void omit_summarized_messages(const std::string& name, json& messages) {
    const json compact = load_session_compaction(name);
    if (is_transient_chat(name) || !messages.is_array() || compact.value("end_index", -1) >= static_cast<int>(messages.size()))
        return;
    std::size_t latest = messages.size();
    while (latest > 0 && !is_user_request(messages[latest - 1]))
        --latest;
    for (std::size_t i = 0; i < messages.size(); ++i)
        if (sent_as_summary(compact, i) && i + 1 != latest && messages[i].value("name", "") != "list_subagents")
            messages[i] = nebula::history::omitted_message();
}

json with_omitted_messages(const std::string& name, json messages) {
    json saved;
    for (std::size_t i = 0; i < messages.size(); ++i) {
        if (!nebula::history::is_omitted(messages[i]))
            continue;
        if (saved.is_null())
            saved = load_chat(name);
        if (i >= saved.size())
            throw ChatHistoryConflict();
        messages[i] = saved[i];
    }
    return messages;
}

void save_chat(const std::string& name, const json& messages) {
    if (is_transient_chat(name))
        return;
    nebula::persistence::FileLock transaction(history_lock_target(name));
    save_chat_unlocked(name, messages);
}
void update_chat(const std::string& name, const std::function<void(json&)>& mutate) {
    if (is_transient_chat(name))
        throw std::invalid_argument("Cannot update transient chat storage");
    nebula::persistence::FileLock transaction(history_lock_target(name));
    auto messages = read_chat_unlocked(name);
    mutate(messages);
    // A passive no-op must not turn an unsaved session into an empty chat.
    if (messages.empty() && !chat_exists(name))
        return;
    save_chat_unlocked(name, messages);
}
void read_chat_history(const std::string& name, const std::function<void(const std::string& path)>& read) {
    if (is_transient_chat(name))
        return;
    nebula::persistence::FileLock transaction(history_lock_target(name));
    read(chat_path(name));
}
bool chat_history_stamp(const std::string& name, nebula::platform::FileStamp& out) {
    return !is_transient_chat(name) && nebula::platform::stat_file_stamp(chat_path(name), out);
}
std::string chat_history_revision(const std::string& name) {
    return is_transient_chat(name) ? "transient" : history_revision(name);
}
ChatHistorySnapshot load_chat_snapshot(const std::string& name) {
    if (is_transient_chat(name))
        return {load_transient_messages(name), "transient", nullptr};
    nebula::persistence::FileLock transaction(history_lock_target(name));
    return {read_chat_unlocked(name), history_revision(name), nullptr};
}
std::string save_chat_snapshot(const std::string& name, const json& messages, const std::string& expected_revision,
                               nebula::history::Cursor* cursor) {
    if (is_transient_chat(name))
        return "transient";
    if (expected_revision.empty())
        throw std::invalid_argument("Chat history revision is required");
    nebula::persistence::FileLock transaction(history_lock_target(name));
    if (history_revision(name) != expected_revision)
        throw ChatHistoryConflict();
    save_chat_unlocked(name, messages, cursor);
    return history_revision(name);
}

static std::string session_path(const std::string& name) {
    return chats_dir() + "/" + name + ".session";
}

static std::shared_ptr<std::mutex> session_doc_mutex(const std::string& name) {
    static auto registry = std::make_shared<ChatMutexRegistry>();
    return registry_mutex(registry, name);
}

using SessionDocStamp = nebula::platform::FileStamp;

struct SessionDocCache {
    std::mutex mutex;
    std::unordered_map<std::string, std::pair<SessionDocStamp, std::shared_ptr<const json>>> entries;
};

static SessionDocCache& session_doc_cache() {
    static SessionDocCache cache;
    return cache;
}

static bool stat_session_stamp(const std::string& path, SessionDocStamp& out) {
    return nebula::platform::stat_file_stamp(path, out);
}

// A folder that both Windows and WSL use keeps Windows' names for folders.
static json with_paths(json doc, std::string (*name)(const std::string&)) {
    if (nebula::runtime::wsl::joined() && doc.is_object())
        for (const char* key : {"cwd", "workspace_root", "project_root"})
            if (doc.contains(key) && doc[key].is_string())
                doc[key] = name(doc[key].get<std::string>());
    return doc;
}
// A full path, also of a folder in WSL seen from Windows.
static bool full_path(const std::string& path) {
    return fs::path(path).is_absolute() || nebula::runtime::wsl::parse_folder(path);
}

static std::shared_ptr<const json> load_session_doc_shared_raw(const std::string& chat_name) {
    static const auto kEmpty = std::make_shared<const json>(json::object());
    if (is_transient_chat(chat_name))
        return kEmpty;
    const std::string path = session_path(chat_name);
    SessionDocStamp stamp;
    if (!stat_session_stamp(path, stamp)) {
        auto& cache = session_doc_cache();
        std::lock_guard<std::mutex> lock(cache.mutex);
        cache.entries.erase(path);
        return kEmpty;
    }
    auto& cache = session_doc_cache();
    {
        std::lock_guard<std::mutex> lock(cache.mutex);
        auto it = cache.entries.find(path);
        if (it != cache.entries.end() && it->second.first == stamp)
            return it->second.second;
    }
    auto doc = std::make_shared<const json>(with_paths(nebula::json_io::load_object(path), nebula::runtime::wsl::own_path));
    SessionDocStamp after;
    if (stat_session_stamp(path, after) && after == stamp) {
        std::lock_guard<std::mutex> lock(cache.mutex);
        if (cache.entries.size() >= 512 && !cache.entries.count(path))
            cache.entries.erase(cache.entries.begin());
        cache.entries[path] = {stamp, doc};
    }
    return doc;
}

static json load_session_doc_raw(const std::string& chat_name) {
    return *load_session_doc_shared_raw(chat_name);
}

static void save_session_doc_raw(const std::string& chat_name, const json& doc) {
    if (is_transient_chat(chat_name))
        return;
    std::string path = session_path(chat_name);
    if (doc.empty()) {
        std::filesystem::remove(path);
        std::filesystem::remove(path + ".bak");
        auto& cache = session_doc_cache();
        std::lock_guard<std::mutex> lock(cache.mutex);
        cache.entries.erase(path);
        return;
    }
    if (!nebula::json_io::atomic_write_json(path, with_paths(doc, nebula::runtime::wsl::saved_path)))
        throw std::runtime_error("failed to save session settings");
    SessionDocStamp stamp;
    auto& cache = session_doc_cache();
    std::lock_guard<std::mutex> lock(cache.mutex);
    if (stat_session_stamp(path, stamp)) {
        if (cache.entries.size() >= 512 && !cache.entries.count(path))
            cache.entries.erase(cache.entries.begin());
        cache.entries[path] = {stamp, std::make_shared<const json>(doc)};
    } else {
        cache.entries.erase(path);
    }
}

static std::shared_ptr<const json> load_session_doc(const std::string& chat_name) {
    auto owner = session_doc_mutex(chat_name);
    std::lock_guard<std::mutex> lock(*owner);
    return load_session_doc_shared_raw(chat_name);
}

std::string session_settings_revision(const std::string& chat_name) {
    if (is_transient_chat(chat_name))
        return "transient";
    nebula::platform::FileStamp info{};
    if (!nebula::platform::stat_file_stamp(session_path(chat_name), info))
        return "missing";
    return std::to_string(info.dev) + ":" + std::to_string(info.ino) + ":" + std::to_string(info.size) + ":" +
           std::to_string(info.mtime_sec) + ":" + std::to_string(info.mtime_nsec);
}

SessionSettingsSnapshot load_session_settings_snapshot(const std::string& chat_name) {
    auto owner = session_doc_mutex(chat_name);
    std::lock_guard<std::mutex> lock(*owner);
    // Observe before reading: a replacement during the read triggers another
    // refresh next time, rather than labelling old values with a newer identity.
    SessionSettingsSnapshot result{json::object(), session_settings_revision(chat_name)};
    const auto doc = load_session_doc_raw(chat_name);
    for (const auto* key :
         {"provider", "url", "model", "reasoning_effort", "auto_compact", "conversation_screen", "scroll_chat_on_turn_end",
          "token_budget_enabled", "token_budget_tokens", "auto_compact_tokens", "security_mode", "cwd", "workspace_root",
          "cwd_updated_at_ms", "skills", "mcps", "loaded_mcps", "agent", "agent_md"})
        if (doc.contains(key))
            result.values[key] = doc[key];
    return result;
}

static std::string random_session_id() {
    unsigned char bytes[16];
    if (nebula::util::random_bytes(bytes, sizeof(bytes))) {
        static const char hex[] = "0123456789abcdef";
        std::string out = "ses_";
        out.reserve(4 + sizeof(bytes) * 2);
        for (unsigned char byte : bytes) {
            out.push_back(hex[byte >> 4]);
            out.push_back(hex[byte & 0x0f]);
        }
        return out;
    }

    static std::mutex fallback_mutex;
    static unsigned long long fallback_sequence = 0;
    std::lock_guard<std::mutex> lock(fallback_mutex);
    return "ses_" + std::to_string(nebula::platform::process_id()) + "-" + std::to_string(message_timestamp_ms()) + "-" +
           std::to_string(++fallback_sequence);
}

static void update_session_doc(const std::string& chat_name, const std::function<void(json&)>& fn) {
    if (is_transient_chat(chat_name))
        return;
    auto owner = session_doc_mutex(chat_name);
    std::lock_guard<std::mutex> lock(*owner);
    nebula::persistence::FileLock transaction(session_path(chat_name));
    json doc = load_session_doc_raw(chat_name);
    if (doc.empty()) {
        doc["cwd"] = nebula_workspace_root();
        doc["workspace_root"] = nebula_workspace_root();
        doc["project_root"] = discover_project_root(nebula_workspace_root());
    }
    fn(doc);
    save_session_doc_raw(chat_name, doc);
}

std::string load_or_create_session_opencode_id(const std::string& chat_name) {
    // Transient TUI chats have no session document. Keep their ID stable for
    // the lifetime of the process, and let promotion to a named chat create a
    // persisted ID under the new name.
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        auto& id = transient_opencode_ids()[chat_name];
        if (id.empty())
            id = random_session_id();
        return id;
    }

    std::string id;
    update_session_doc(chat_name, [&](json& session) {
        id = session.value("opencode_session_id", "");
        if (id.empty()) {
            id = random_session_id();
            session["opencode_session_id"] = id;
        }
    });
    return id;
}

void transfer_session_opencode_id(const std::string& from_chat, const std::string& to_chat) {
    if (!is_transient_chat(from_chat) || is_transient_chat(to_chat))
        return;

    const std::string id = load_or_create_session_opencode_id(from_chat);
    update_session_doc(to_chat, [&](json& session) {
        if (session.value("opencode_session_id", "").empty())
            session["opencode_session_id"] = id;
    });
}

namespace {
// Match history -> session-document lock order used by history saves. Sort both
// source/destination names so opposite renames cannot deadlock each other.
class ChatStorageLocks {
public:
    explicit ChatStorageLocks(std::vector<std::string> names)
        : names_(std::move(names)) {
        std::sort(names_.begin(), names_.end());
        names_.erase(std::unique(names_.begin(), names_.end()), names_.end());
        for (const auto& name : names_)
            histories_.push_back(std::make_unique<nebula::persistence::FileLock>(history_lock_target(name)));
    }
    void lock_settings() {
        for (const auto& name : names_) {
            owners_.push_back(session_doc_mutex(name));
            settings_mutexes_.emplace_back(*owners_.back());
            settings_files_.push_back(std::make_unique<nebula::persistence::FileLock>(session_path(name)));
        }
    }

private:
    std::vector<std::string> names_;
    std::vector<std::unique_ptr<nebula::persistence::FileLock>> histories_;
    std::vector<std::shared_ptr<std::mutex>> owners_;
    std::vector<std::unique_lock<std::mutex>> settings_mutexes_;
    std::vector<std::unique_ptr<nebula::persistence::FileLock>> settings_files_;
};
std::vector<std::string> chat_storage_paths(const std::string& name) {
    return {chat_path(name), chat_path(name) + ".bak", session_path(name), session_path(name) + ".bak"};
}
// A fork copies settings and history only. Pending input belongs to the original.
std::vector<std::string> owned_chat_paths(const std::string& name) {
    auto paths = chat_storage_paths(name);
    paths.push_back(pending_path(name));
    paths.push_back(pending_path(name) + ".bak");
    return paths;
}
} // namespace

bool chat_namespace_exists(const std::string& name) {
    if (is_transient_chat(name))
        return false;
    for (const auto& path : owned_chat_paths(name)) {
        std::error_code ec;
        const auto status = fs::symlink_status(path, ec);
        if (ec && ec != std::errc::no_such_file_or_directory)
            throw std::system_error(ec, "inspect chat namespace");
        if (fs::exists(status))
            return true;
    }
    return false;
}

std::string command_log_directory() {
    return (nebula::runtime::state_root() / "logs" / "commands").string();
}

void sweep_command_logs(int days) {
    std::error_code ec;
    const auto cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24) * days;
    for (fs::directory_iterator it(command_log_directory(), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_error;
        if (it->is_regular_file(entry_error) && it->last_write_time(entry_error) < cutoff && !entry_error)
            fs::remove(it->path(), entry_error);
    }
}

// Deletes the command logs a removed chat's tool results point to. A fork
// copies those references, so a log another saved chat mentions is kept.
static void remove_command_logs(const json& messages) {
    const fs::path directory = fs::path(command_log_directory()).lexically_normal();
    std::vector<fs::path> logs;
    for (const auto& message : messages) {
        if (!message.is_object() || message.value("role", "") != "tool_result" || !message.contains("result") ||
            !message["result"].is_object())
            continue;
        const std::string path = message["result"].value("log_path", "");
        const fs::path log = fs::path(path).lexically_normal();
        if (!path.empty() && log.parent_path() == directory)
            logs.push_back(log);
    }
    if (logs.empty())
        return;
    std::error_code ec;
    for (fs::directory_iterator it(chats_dir(), ec), end; !ec && it != end && !logs.empty(); it.increment(ec)) {
        if (it->path().extension() != ".json")
            continue;
        std::ifstream input(it->path(), std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        logs.erase(std::remove_if(logs.begin(), logs.end(),
                                  [&](const fs::path& log) {
                                      return text.find(log.filename().string()) != std::string::npos;
                                  }),
                   logs.end());
    }
    for (const auto& log : logs) {
        std::error_code ignored;
        fs::remove(log, ignored);
    }
}

bool delete_chat(const std::string& name) {
    if (is_transient_chat(name))
        return false;
    ChatStorageLocks transaction({name});
    transaction.lock_settings();
    // Preserve only compact usage metadata; conversation text is still deleted.
    const json settings = nebula::json_io::load_object(session_path(name));
    const auto modern = settings.value("llm_request_log", json::array());
    const auto records = modern.empty() ? settings.value("usage_log", json::array()) : modern;
    if (records.is_array()) {
        size_t index = 0;
        for (auto record : records) {
            if (!record.is_object()) {
                ++index;
                continue;
            }
            if (!record.contains("event_id"))
                record["event_id"] =
                    "legacy_" + name + "_" + std::to_string(index) + "_" + std::to_string(record.value("created_at", 0LL));
            if (!nebula::runtime::record_usage_event(name, record))
                return false;
            ++index;
        }
    }
    const json messages = read_chat_unlocked(name);
    if (!std::filesystem::remove(chat_path(name)))
        return false;
    remove_command_logs(messages);
    // Never leave recovery files capable of resurrecting a deleted chat.
    std::filesystem::remove(chat_path(name) + ".bak");
    std::filesystem::remove(session_path(name));
    std::filesystem::remove(session_path(name) + ".bak");
    std::filesystem::remove(pending_path(name));
    std::filesystem::remove(pending_path(name) + ".bak");
    return true;
}

bool rename_chat(const std::string& from, const std::string& to) {
    if (is_transient_chat(to) || from == to)
        return false;
    if (is_transient_chat(from)) {
        try {
            create_chat_snapshot(to, json::array(), json::object(), from);
        } catch (const ChatHistoryConflict&) {
            return false;
        }
        return true;
    }

    ChatStorageLocks transaction({from, to});
    transaction.lock_settings();
    if (!chat_exists(from))
        return false;
    const auto sources = owned_chat_paths(from);
    const auto targets = owned_chat_paths(to);
    if (chat_namespace_exists(to))
        return false;

    std::vector<size_t> moved;
    try {
        for (size_t i = 0; i < sources.size(); ++i) {
            if (!std::filesystem::exists(sources[i]))
                continue;
            std::filesystem::rename(sources[i], targets[i]);
            moved.push_back(i);
        }
    } catch (...) {
        for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
            std::error_code ignored;
            std::filesystem::rename(targets[*it], sources[*it], ignored);
        }
        throw;
    }
    nebula::runtime::rename_usage_session(from, to, load_session_doc_raw(to).value("usage_days", json::array()));
    return true;
}

// ---- Active chat ----

std::string fork_latest_chat(const std::string& source) {
    const auto snapshot = load_chat_snapshot(source);
    auto role = [&](size_t index) {
        return snapshot.messages[index].value("role", "");
    };
    size_t end = snapshot.messages.size();
    while (end > 0 && role(end - 1) != "assistant" && role(end - 1) != "tool_result")
        --end;
    if (end == 0)
        throw std::invalid_argument("No assistant message to fork yet.");
    while (end < snapshot.messages.size() && (role(end) == "tool_use" || role(end) == "tool_result"))
        ++end;
    return fork_chat(source, end - 1, snapshot.revision);
}

std::string fork_chat(const std::string& source, size_t through_message, const std::string& expected_revision) {
    if (source.empty() || source == "." || source == ".." || source.find_first_of("/\\") != std::string::npos ||
        source.find('\0') != std::string::npos || is_transient_chat(source))
        throw std::invalid_argument("A saved chat is required to fork");
    for (unsigned int suffix = 1; suffix < 10000; ++suffix) {
        const std::string target = source + " fork" + (suffix == 1 ? "" : " " + std::to_string(suffix));
        ChatStorageLocks transaction({source, target});
        transaction.lock_settings();
        if (!chat_exists(source))
            throw std::invalid_argument("Source chat does not exist");
        if (!expected_revision.empty() && history_revision(source) != expected_revision)
            throw ChatHistoryConflict();
        if (chat_namespace_exists(target) || fs::exists(fs::symlink_status(fs::path(chats_dir()) / target)))
            continue;
        json messages = read_chat_unlocked(source);
        if (through_message >= messages.size() || (messages[through_message].value("role", "") != "assistant" &&
                                                   messages[through_message].value("role", "") != "tool_result"))
            throw std::invalid_argument("Fork point must be an assistant message");
        const bool shortened = through_message + 1 < messages.size();
        messages.erase(messages.begin() + through_message + 1, messages.end());
        json settings = load_session_doc_raw(source);
        const auto saved_title = settings.value("display_name", "");
        const std::string title = saved_title.empty() ? source : saved_title;
        settings["display_name"] = title + " fork" + (suffix == 1 ? "" : " " + std::to_string(suffix));
        // What the source spent stays the source's.
        for (const auto& entry : settings.value("llm_request_log", json::array()))
            add_request_totals(settings["request_totals"], entry);
        for (const auto* key : {"llm_request_log", "usage_log", "usage_days"})
            settings.erase(key);
        settings.erase("opencode_session_id"); // Provider routing identity belongs to the new session.
        for (const auto* key : {"status", "terminal", "completion_id"})
            settings.erase(key);
        if (shortened)
            settings.erase("compact");
        const auto sources = chat_storage_paths(source);
        const auto targets = chat_storage_paths(target);
        const auto source_folder = fs::path(chats_dir()) / source;
        const auto target_folder = fs::path(chats_dir()) / target;
        // Session-local attachment references must follow their copied assets;
        // project files and the runtime's shared attachment pool keep their paths.
        const std::string footer_marker = "\n\nAttached files:\n";
        for (auto& message : messages) {
            if (message.value("role", "") != "user" || !message.contains("content") || !message["content"].is_string())
                continue;
            const std::string content = message["content"];
            const auto marker = content.rfind(footer_marker);
            if (marker == std::string::npos)
                continue;
            std::istringstream input(content.substr(marker + footer_marker.size()));
            std::string line, rewritten = content.substr(0, marker + footer_marker.size());
            bool first = true;
            while (std::getline(input, line)) {
                if (!first)
                    rewritten += '\n';
                first = false;
                const auto tab = line.find('\t');
                const auto prefix = !line.empty() && line.front() == '[' && tab != std::string::npos ? tab + 1 : 0;
                const fs::path path(line.substr(prefix));
                const auto relative = path.lexically_normal().lexically_relative(source_folder.lexically_normal());
                if (path.is_absolute() && !relative.empty() && *relative.begin() != "..")
                    line = line.substr(0, prefix) + (target_folder / relative).lexically_normal().string();
                rewritten += line;
            }
            if (!content.empty() && content.back() == '\n')
                rewritten += '\n';
            message["content"] = rewritten;
        }
        try {
            // Publish the trimmed history only after its settings and assets
            // are complete; readers must never see a full source transcript.
            for (size_t i = 2; i < sources.size(); ++i) {
                if (fs::exists(sources[i]))
                    fs::copy_file(sources[i], targets[i]);
            }
            if (fs::exists(source_folder))
                fs::copy(source_folder, target_folder, fs::copy_options::recursive | fs::copy_options::copy_symlinks);
            if (!nebula::json_io::atomic_write_json(session_path(target), settings))
                throw std::runtime_error("Failed to copy session settings");
            fs::remove(session_path(target) + ".bak");
            if (!nebula::json_io::atomic_write_json(session_path(target) + ".bak", settings))
                throw std::runtime_error("Failed to copy session recovery settings");
            if (!nebula::json_io::atomic_write_json(chat_path(target), messages))
                throw std::runtime_error("Failed to publish fork history");
            // Recovery must not resurrect conversation after the selected fork point.
            fs::remove(chat_path(target) + ".bak");
            if (!nebula::json_io::atomic_write_json(chat_path(target) + ".bak", messages))
                throw std::runtime_error("Failed to publish fork recovery history");
            return target;
        } catch (...) {
            for (const auto& path : targets) {
                std::error_code ignored;
                fs::remove(path, ignored);
            }
            std::error_code ignored;
            fs::remove_all(target_folder, ignored);
            throw;
        }
    }
    throw std::runtime_error("Could not allocate a fork session name");
}

ChatHistorySnapshot pop_last_user_turn(const std::string& name, const std::string& expected_content, const json& expected_identity) {
    ChatStorageLocks transaction({name});
    transaction.lock_settings();
    json messages = read_chat_unlocked(name);
    size_t user = messages.size();
    while (user > 0) {
        --user;
        if (messages[user].value("role", "") == "user")
            break;
    }
    if (messages.empty() || messages[user].value("role", "") != "user" || messages[user].value("command_input", false) ||
        messages[user].value("content", "") != expected_content)
        throw ChatHistoryConflict();
    if ((expected_identity.contains("index") && expected_identity["index"] != user) ||
        (expected_identity.contains("created_at_ms") &&
         expected_identity["created_at_ms"] != messages[user].value("created_at_ms", json(nullptr))) ||
        (expected_identity.contains("request_id") &&
         expected_identity["request_id"] != messages[user].value("request_id", json(nullptr))))
        throw ChatHistoryConflict();
    for (size_t i = user + 1; i < messages.size(); ++i) {
        const auto role = messages[i].value("role", "");
        if (role == "tool_use" || role == "tool_result" || (messages[i].contains("tool_calls") && !messages[i]["tool_calls"].empty()))
            throw std::invalid_argument("Cannot edit a message after a tool has been called");
    }
    messages.erase(messages.begin() + user, messages.end());
    return {messages, history_revision(name), nullptr};
}

std::string active_chat() {
    if (!scoped_active_chat.empty())
        return scoped_active_chat;
    std::lock_guard<std::mutex> lock(active_chat_mutex());
    const std::string& runtime_active = runtime_active_chat();
    if (!runtime_active.empty())
        return runtime_active;
    return load_state().value("active_chat", "");
}

bool has_scoped_active_chat() {
    return !scoped_active_chat.empty();
}

ScopedActiveChat::ScopedActiveChat(std::string name)
    : previous_(std::move(scoped_active_chat)) {
    scoped_active_chat = std::move(name);
}

ScopedActiveChat::~ScopedActiveChat() {
    scoped_active_chat = std::move(previous_);
}

namespace {
std::mutex& rename_listener_mutex() {
    static std::mutex mutex;
    return mutex;
}
std::function<void(const std::string&, const std::string&)>& rename_listener() {
    static std::function<void(const std::string&, const std::string&)> listener;
    return listener;
}
} // namespace

void set_chat_rename_listener(std::function<void(const std::string& from, const std::string& to)> listener) {
    std::lock_guard<std::mutex> lock(rename_listener_mutex());
    rename_listener() = std::move(listener);
}

void follow_chat_rename(const std::string& from, const std::string& to) {
    if (active_chat() == from)
        set_active_chat(to);
    std::function<void(const std::string&, const std::string&)> listener;
    {
        std::lock_guard<std::mutex> lock(rename_listener_mutex());
        listener = rename_listener();
    }
    if (listener)
        listener(from, to);
}

void set_active_chat(const std::string& name) {
    std::lock_guard<std::mutex> lock(active_chat_mutex());
    std::string& runtime_active = runtime_active_chat();
    runtime_active = name;
    if (is_transient_chat(name)) {
        json s = load_state();
        s.erase("active_chat");
        save_state(s);
        return;
    }
    json s = load_state();
    s["active_chat"] = name;
    save_state(s);
}

void clear_active_chat() {
    std::lock_guard<std::mutex> lock(active_chat_mutex());
    runtime_active_chat().clear();
    json s = load_state();
    s.erase("active_chat");
    save_state(s);
}

// ---- Session agent persistence ----

void save_session_agent(const std::string& chat_name, const std::string& agent_name, const std::string& agent_md_raw) {
    update_session_doc(chat_name, [&](json& s) {
        if (agent_name.empty() && agent_md_raw.empty()) {
            s.erase("agent");
            s.erase("agent_md");
        } else {
            if (!agent_name.empty())
                s["agent"] = agent_name;
            else
                s.erase("agent");
            if (!agent_md_raw.empty())
                s["agent_md"] = agent_md_raw;
            else
                s.erase("agent_md");
        }
    });
}

std::pair<std::string, std::string> load_session_agent(const std::string& chat_name) {
    if (is_transient_chat(chat_name))
        return {"", ""};
    const auto sp = load_session_doc(chat_name);
    const json& s = *sp;
    return {s.value("agent", ""), s.value("agent_md", "")};
}

void save_session_runtime(const std::string& chat_name, const std::string& provider, const std::string& url, const std::string& model,
                          const std::string& reasoning_effort) {
    update_session_doc(chat_name, [&](json& s) {
        if (provider.empty())
            s.erase("provider");
        else
            s["provider"] = provider;
        if (url.empty())
            s.erase("url");
        else
            s["url"] = url;
        if (model.empty())
            s.erase("model");
        else
            s["model"] = model;
        if (reasoning_effort.empty())
            s.erase("reasoning_effort");
        else
            s["reasoning_effort"] = reasoning_effort;
    });
}

void save_session_model_selection(const std::string& chat_name, const std::string& provider, const std::string& url,
                                  const std::string& model) {
    update_session_doc(chat_name, [&](json& session) {
        for (const auto& [key, value] :
             std::vector<std::pair<std::string, std::string>>{{"provider", provider}, {"url", url}, {"model", model}}) {
            if (value.empty())
                session.erase(key);
            else
                session[key] = value;
        }
    });
}

void save_session_reasoning_effort(const std::string& chat_name, const std::string& effort) {
    update_session_doc(chat_name, [&](json& session) {
        if (effort.empty())
            session.erase("reasoning_effort");
        else
            session["reasoning_effort"] = effort;
    });
}

json load_session_runtime(const std::string& chat_name) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        const auto it = transient_usage_states().find(chat_name);
        json out = json::object();
        if (it != transient_usage_states().end())
            for (const auto* key : {"auto_compact", "token_budget_enabled", "token_budget_tokens", "auto_compact_tokens",
                                    "scroll_chat_on_turn_end", "conversation_screen"})
                if (it->second.contains(key))
                    out[key] = it->second[key];
        return out;
    }
    const auto sp = load_session_doc(chat_name);
    const json& s = *sp;

    json out = json::object();
    for (auto key : {"provider", "url", "model", "reasoning_effort"}) {
        if (s.contains(key) && s[key].is_string())
            out[key] = s[key];
    }
    if (s.contains("auto_compact") && s["auto_compact"].is_boolean())
        out["auto_compact"] = s["auto_compact"];
    for (const auto* key :
         {"token_budget_enabled", "token_budget_tokens", "auto_compact_tokens", "scroll_chat_on_turn_end", "conversation_screen"})
        if (s.contains(key))
            out[key] = s[key];
    return out;
}

void save_session_numeric_settings(const std::string& chat_name, const json& settings) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        transient_usage_states()[chat_name].update(settings);
    } else
        update_session_doc(chat_name, [&](json& doc) {
            doc.update(settings);
        });
}

void clear_session_numeric_settings(const std::string& chat_name, const std::vector<std::string>& keys) {
    auto drop = [&](json& doc) {
        for (const auto& key : keys)
            doc.erase(key);
    };
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        auto found = transient_usage_states().find(chat_name);
        if (found != transient_usage_states().end())
            drop(found->second);
    } else
        update_session_doc(chat_name, drop);
}

void save_session_auto_compact(const std::string& chat_name, bool enabled) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        transient_usage_states()[chat_name]["auto_compact"] = enabled;
        return;
    }
    update_session_doc(chat_name, [&](json& doc) {
        doc["auto_compact"] = enabled;
    });
}

namespace {

bool resolve_cwd(const std::string& requested_path, std::string& resolved_path, std::string& relative_path, std::string& error) {
    if (nebula::runtime::wsl::out_of_reach(requested_path)) {
        resolved_path = relative_path = requested_path;
        return true;
    }
    std::error_code ec;
    const fs::path root = fs::canonical(nebula_workspace_root(), ec);
    if (ec) {
        error = "workspace root is unavailable: " + ec.message();
        return false;
    }

    fs::path requested = requested_path.empty() ? fs::path(".") : fs::path(requested_path);
    if (requested.is_relative())
        requested = root / requested;
    const fs::path candidate = fs::canonical(requested, ec);
    if (ec || !fs::is_directory(candidate)) {
        error = "session directory does not exist: " + requested.string();
        return false;
    }

    resolved_path = candidate.string();
    const fs::path relative = candidate.lexically_relative(root);
    const bool inside_workspace = !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
    relative_path = inside_workspace ? (relative == "." ? "." : relative.generic_string()) : candidate.string();
    return true;
}

} // namespace

bool save_session_cwd(const std::string& chat_name, const std::string& requested_path, std::string& resolved_path,
                      std::string& error) {
    std::string relative_path;
    if (!resolve_cwd(requested_path, resolved_path, relative_path, error))
        return false;
    update_session_doc(chat_name, [&](json& session) {
        session["cwd"] = resolved_path;
        session["workspace_root"] = nebula_workspace_root();
        session["project_root"] = discover_project_root(resolved_path);
        session["cwd_updated_at_ms"] =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    });
    return true;
}

std::string discover_project_root(const std::string& cwd) {
    if (nebula::runtime::wsl::out_of_reach(cwd))
        return cwd;
    std::error_code ec;
    fs::path start = fs::weakly_canonical(fs::absolute(cwd), ec);
    if (ec)
        start = fs::path(cwd).lexically_normal();
    for (fs::path dir = start; !dir.empty(); dir = dir.parent_path()) {
        if (fs::exists(dir / ".git", ec) || fs::is_directory(dir / ".nubols", ec))
            return dir.string();
        if (dir == dir.parent_path())
            break;
    }
    return start.string();
}

SessionLocation session_location(const std::string& name) {
    const auto sp = load_session_doc(name);
    const json& doc = *sp;
    SessionLocation location;
    fs::path cwd = doc.value("cwd", ".");
    if (cwd.empty())
        return location;
    if (!full_path(cwd.string())) {
        const fs::path workspace = doc.value("workspace_root", "");
        if (!full_path(workspace.string()))
            return location;
        cwd = workspace / cwd;
    }
    location.cwd = cwd.lexically_normal().string();
    location.project_root = doc.value("project_root", "");
    if (location.project_root.empty())
        location.project_root = discover_project_root(location.cwd);
    location.known = true;
    std::error_code ec;
    location.available = nebula::runtime::wsl::out_of_reach(location.cwd) || fs::is_directory(cwd, ec);
    return location;
}

bool session_belongs_to_project(const SessionLocation& location, const std::string& project) {
    if (!location.known)
        return false;
    const auto relative = fs::path(location.cwd).lexically_relative(fs::path(project));
    return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
}

void ensure_session_location(const std::string& name, const std::string& folder) {
    if (is_transient_chat(name))
        return;
    const auto sp = load_session_doc(name);
    const json& saved = *sp;
    if (saved.contains("project_root") && full_path(saved.value("cwd", "")))
        return;
    std::error_code ec;
    const bool own =
        !folder.empty() && fs::path(folder).is_absolute() && fs::is_directory(folder, ec) && !session_location(name).known;
    const std::string cwd = own ? fs::path(folder).lexically_normal().string() : load_session_cwd(name);
    update_session_doc(name, [&](json& doc) {
        // A new record starts with this runtime's folder, which `folder` replaces.
        if (own || !doc.contains("project_root") || !full_path(doc.value("cwd", ""))) {
            doc["cwd"] = cwd;
            doc["project_root"] = discover_project_root(cwd);
            doc["workspace_root"] = nebula_workspace_root();
        }
    });
}

std::string resolve_session_cwd_string(const std::string& raw_cwd, const std::string& workspace_root) {
    std::string stored = raw_cwd.empty() ? "." : raw_cwd;
    if (!full_path(stored) && !workspace_root.empty())
        stored = (fs::path(workspace_root) / stored).string();
    std::string resolved;
    std::string relative;
    std::string error;
    if (resolve_cwd(stored, resolved, relative, error))
        return resolved;
    return nebula_workspace_root();
}

std::string load_session_cwd(const std::string& chat_name) {
    const auto sp = load_session_doc(chat_name);
    const json& session = *sp;
    return resolve_session_cwd_string(session.value("cwd", "."), session.value("workspace_root", ""));
}

long long load_session_cwd_updated_at_ms(const std::string& chat_name) {
    if (is_transient_chat(chat_name))
        return 0;
    return load_session_doc(chat_name)->value("cwd_updated_at_ms", 0LL);
}

json passive_session_cwd_event(const std::string& previous_cwd, const std::string& current_cwd) {
    return {{"role", "event"},
            {"hook", "workspace"},
            {"trigger", "cwd_changed"},
            {"source", "user"},
            {"passive", true},
            {"previous_cwd", previous_cwd},
            {"cwd", current_cwd},
            {"content", "The user changed this session's working directory from " + previous_cwd + " to " + current_cwd +
                            ". Use the new directory for Bash and file tools. Relative paths "
                            "from the previous directory may now refer to different files; "
                            "re-read files before relying on earlier contents."}};
}

void append_session_cwd_event(json& messages, const std::string& previous_cwd, const std::string& current_cwd) {
    std::string from = previous_cwd;
    if (!messages.empty() && messages.back().is_object() && messages.back().value("role", "") == "event" &&
        messages.back().value("trigger", "") == "cwd_changed") {
        from = messages.back().value("previous_cwd", previous_cwd);
        messages.erase(messages.size() - 1);
    }
    if (from != current_cwd)
        messages.push_back(passive_session_cwd_event(from, current_cwd));
}

void save_session_security_mode(const std::string& chat_name, std::optional<SecurityMode> mode) {
    update_session_doc(chat_name, [&](json& s) {
        if (mode)
            s["security_mode"] = security_mode_name(*mode);
        else
            s.erase("security_mode");
    });
}

std::optional<SecurityMode> load_session_security_mode(const std::string& chat_name) {
    if (is_transient_chat(chat_name))
        return std::nullopt;
    return parse_security_mode(load_session_doc(chat_name)->value("security_mode", ""));
}

static json string_array(const std::vector<std::string>& values) {
    json out = json::array();
    for (const auto& v : values)
        out.push_back(v);
    return out;
}

void save_session_filters(const std::string& chat_name, const std::vector<std::string>& skills, const std::vector<std::string>& mcps,
                          bool has_skill_filter, bool has_mcp_filter) {
    update_session_doc(chat_name, [&](json& s) {
        if (has_skill_filter)
            s["skills"] = string_array(skills);
        else
            s.erase("skills");
        if (has_mcp_filter)
            s["mcps"] = string_array(mcps);
        else
            s.erase("mcps");
    });
}

void save_session_filter(const std::string& chat_name, const std::string& kind,
                         const std::optional<std::vector<std::string>>& selected) {
    if (kind != "skills" && kind != "mcps")
        throw std::invalid_argument("Invalid capability selector");
    update_session_doc(chat_name, [&](json& doc) {
        if (selected)
            doc[kind] = string_array(*selected);
        else
            doc.erase(kind);
    });
}

void add_session_loaded_mcp(const std::string& chat_name, const std::string& name) {
    if (name.empty())
        throw std::invalid_argument("MCP name is required");
    update_session_doc(chat_name, [&](json& doc) {
        auto& loaded = doc["loaded_mcps"];
        if (loaded.is_null())
            loaded = json::array();
        if (!loaded.is_array())
            throw std::runtime_error("Invalid saved MCP list");
        if (std::find(loaded.begin(), loaded.end(), json(name)) == loaded.end())
            loaded.push_back(name);
    });
}

json load_session_filters(const std::string& chat_name) {
    if (is_transient_chat(chat_name))
        return json::object();
    const auto sp = load_session_doc(chat_name);
    const json& s = *sp;

    json out = json::object();
    for (auto key : {"skills", "mcps"}) {
        if (s.contains(key) && s[key].is_array())
            out[key] = s[key];
    }
    return out;
}

void save_session_loaded_mcps(const std::string& chat_name, const std::vector<std::string>& loaded_mcps) {
    update_session_doc(chat_name, [&](json& s) {
        if (loaded_mcps.empty())
            s.erase("loaded_mcps");
        else
            s["loaded_mcps"] = string_array(loaded_mcps);
    });
}

std::vector<std::string> load_session_loaded_mcps(const std::string& chat_name) {
    if (is_transient_chat(chat_name))
        return {};
    const auto sp = load_session_doc(chat_name);
    const json& s = *sp;
    std::vector<std::string> out;
    if (!s.contains("loaded_mcps") || !s["loaded_mcps"].is_array())
        return out;
    for (auto& item : s["loaded_mcps"])
        if (item.is_string())
            out.push_back(item.get<std::string>());
    return out;
}

void save_session_hooks_paused(const std::string& chat_name, bool paused) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        transient_usage_states()[chat_name]["hooks_paused"] = paused;
        return;
    }
    update_session_doc(chat_name, [&](json& s) {
        if (paused)
            s["hooks_paused"] = true;
        else
            s.erase("hooks_paused");
    });
}

void save_session_pinned(const std::string& chat_name, bool pinned) {
    const long long at = pinned ? message_timestamp_ms() : 0;
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        if (at)
            transient_usage_states()[chat_name]["pinned_at_ms"] = at;
        else
            transient_usage_states()[chat_name].erase("pinned_at_ms");
        return;
    }
    update_session_doc(chat_name, [&](json& s) {
        if (at)
            s["pinned_at_ms"] = at;
        else
            s.erase("pinned_at_ms");
    });
}

long long load_session_pinned_at(const std::string& chat_name) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        const auto it = transient_usage_states().find(chat_name);
        return it == transient_usage_states().end() ? 0 : it->second.value("pinned_at_ms", 0LL);
    }
    return load_session_doc(chat_name)->value("pinned_at_ms", 0LL);
}

void save_session_unread(const std::string& chat_name, bool unread) {
    update_session_doc(chat_name, [&](json& s) {
        if (unread)
            s["unread"] = true;
        else
            s.erase("unread");
    });
}

bool load_session_unread(const std::string& chat_name) {
    return !is_transient_chat(chat_name) && load_session_doc(chat_name)->value("unread", false);
}

bool load_session_hooks_paused(const std::string& chat_name) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        const auto it = transient_usage_states().find(chat_name);
        return it != transient_usage_states().end() && it->second.value("hooks_paused", false);
    }
    return load_session_doc(chat_name)->value("hooks_paused", false);
}

static long long usage_token_value(const json& usage, std::initializer_list<const char*> keys) {
    for (auto key : keys) {
        if (usage.contains(key) && usage[key].is_number_integer())
            return usage[key].get<long long>();
    }
    return 0;
}

static std::map<std::string, json>& transient_usage_states() {
    static std::map<std::string, json> states;
    return states;
}

static std::map<std::string, json>& transient_compaction_states() {
    static std::map<std::string, json> states;
    return states;
}

static std::map<std::string, json>& transient_messages() {
    static std::map<std::string, json> messages;
    return messages;
}

static json load_transient_messages(const std::string& chat_name) {
    std::lock_guard<std::mutex> lock(transient_state_mutex());
    const auto found = transient_messages().find(chat_name);
    return found == transient_messages().end() ? json::array() : found->second;
}

void append_transient_message(const std::string& chat_name, const json& message) {
    if (!is_transient_chat(chat_name))
        throw std::invalid_argument("Expected an unsaved chat");
    std::lock_guard<std::mutex> lock(transient_state_mutex());
    auto& messages = transient_messages()[chat_name];
    if (messages.is_null())
        messages = json::array();
    messages.push_back(message);
}

static std::map<std::string, SessionMeta>& transient_meta_states() {
    static std::map<std::string, SessionMeta> states;
    return states;
}

static std::mutex& transient_state_mutex() {
    static std::mutex mtx;
    return mtx;
}

std::string create_chat_snapshot(const std::string& name, const json& messages, const json& initial_settings,
                                 const std::string& transient_source) {
    if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\") != std::string::npos ||
        name.find('\0') != std::string::npos || is_transient_chat(name) || !initial_settings.is_object())
        throw std::invalid_argument("Invalid initial chat state");
    json settings = initial_settings;
    // Keep transient -> storage lock ordering used by transfer operations.
    if (!transient_source.empty()) {
        if (!is_transient_chat(transient_source))
            throw std::invalid_argument("Expected transient source");
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        const auto usage = transient_usage_states().find(transient_source);
        if (usage != transient_usage_states().end())
            settings.update(usage->second);
        const auto compact = transient_compaction_states().find(transient_source);
        if (compact != transient_compaction_states().end())
            settings["compact"] = compact->second;
        const auto id = transient_opencode_ids().find(transient_source);
        if (id != transient_opencode_ids().end())
            settings["opencode_session_id"] = id->second;
        const auto meta = transient_meta_states().find(transient_source);
        if (meta != transient_meta_states().end()) {
            const auto& value = meta->second;
            settings.update({{"kind", value.kind},
                             {"parent_chat", value.parent_chat},
                             {"purpose", value.purpose},
                             {"status", value.status},
                             {"summary", value.summary},
                             {"display_name", value.display_name},
                             {"terminal", value.terminal},
                             {"completion_id", value.completion_id}});
        }
    }
    if (!settings.contains("cwd"))
        settings["cwd"] = nebula_workspace_root();
    if (!settings.contains("workspace_root"))
        settings["workspace_root"] = nebula_workspace_root();
    if (!settings.contains("project_root"))
        settings["project_root"] = discover_project_root(settings.at("cwd").get<std::string>());
    ChatStorageLocks transaction({name});
    transaction.lock_settings();
    if (chat_namespace_exists(name))
        throw ChatHistoryConflict();
    try {
        save_session_doc_raw(name, settings);
        // Do not call save_chat_unlocked: its location initialization would
        // reenter the settings lock. Location is already part of this document.
        if (!nebula::json_io::atomic_write_json(chat_path(name), durable_chat_messages(messages)))
            throw std::runtime_error("Failed to create chat history");
        return history_revision(name);
    } catch (...) {
        // Only our own newly reserved files can exist while these locks are held.
        for (const auto& path : chat_storage_paths(name)) {
            std::error_code ignored;
            fs::remove(path, ignored);
        }
        throw;
    }
}

// Persist only usage fields consumed by context and immutable cost accounting.
static json stored_usage(const json& usage) {
    json out = json::object();
    if (!usage.is_object())
        return out;
    // "cost" is the USD amount a provider reported charging (Claude Code with an
    // API key, OpenRouter); it replaces the catalog estimate.
    for (const char* key : {"prompt_tokens", "input_tokens", "completion_tokens", "output_tokens", "total_tokens", "cached_tokens",
                            "cache_read_input_tokens", "cache_creation_input_tokens", "cost"})
        if (usage.contains(key))
            out[key] = usage[key].is_primitive() ? usage[key] : json(nullptr);
    for (const char* key : {"prompt_tokens_details", "input_tokens_details"})
        if (usage.contains(key) && usage[key].is_object() && usage[key].contains("cached_tokens"))
            out[key] = {{"cached_tokens", usage[key]["cached_tokens"].is_primitive() ? usage[key]["cached_tokens"] : json(nullptr)}};
    for (const char* key : {"output_tokens_details", "completion_tokens_details"})
        if (usage.contains(key) && usage[key].is_object() && usage[key].contains("reasoning_tokens") &&
            usage[key]["reasoning_tokens"].is_number_integer())
            out[key] = {{"reasoning_tokens", usage[key]["reasoning_tokens"]}};
    if (usage.contains("cache_creation") && usage["cache_creation"].is_object()) {
        for (const auto* key : {"ephemeral_5m_input_tokens", "ephemeral_1h_input_tokens"})
            if (usage["cache_creation"].contains(key) && usage["cache_creation"][key].is_number_integer())
                out["cache_creation"][key] = usage["cache_creation"][key];
    }
    return out;
}

void discard_transient_session_state(const std::string& chat_name) {
    if (!is_transient_chat(chat_name))
        return;
    std::lock_guard<std::mutex> lock(transient_state_mutex());
    transient_usage_states().erase(chat_name);
    transient_compaction_states().erase(chat_name);
    transient_meta_states().erase(chat_name);
    transient_opencode_ids().erase(chat_name);
    transient_messages().erase(chat_name);
}

static void apply_usage(json& s, const json& usage, bool update_context, size_t message_count, long long context_tokens) {
    if (update_context) {
        // A provider that reports a whole turn at once says separately what its
        // context holds: the turn's sum counts the same messages many times.
        const json context = context_tokens > 0 ? json{{"prompt_tokens", context_tokens}, {"completion_tokens", 0}} : usage;
        s["context_usage"] = {{"message_count", message_count}, {"usage", context}};
    }

    json total = s.value("cumulative_usage", json::object());
    // Includes cache reads and writes so Anthropic-style usage is not undercounted.
    long long prompt = std::max(0LL, nebula::runtime::usage_input_tokens(usage));
    long long completion = usage_token_value(usage, {"completion_tokens", "output_tokens"});
    long long request_total = usage_token_value(usage, {"total_tokens"});
    if (request_total == 0)
        request_total = prompt + completion;

    total["requests"] = total.value("requests", 0) + 1;
    total["prompt_tokens"] = total.value("prompt_tokens", 0LL) + prompt;
    total["completion_tokens"] = total.value("completion_tokens", 0LL) + completion;
    total["total_tokens"] = total.value("total_tokens", 0LL) + request_total;
    total["cached_tokens"] = total.value("cached_tokens", 0LL) + nebula::runtime::usage_cached_tokens(usage);
    s["cumulative_usage"] = total;
}

static void apply_llm_request(json& s, const std::string& purpose, const std::string& status, const json& usage, bool update_context,
                              size_t message_count, const std::string& error, const json& request_identity, bool reported,
                              long long context_tokens) {
    s["usage_storage_version"] = 1;
    json entry = {{"event_id", usage_event_id()},
                  {"created_at_ms",
                   std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()},
                  {"purpose", purpose.empty() ? "unknown" : purpose},
                  {"status", status.empty() ? "unknown" : status},
                  {"created_at", static_cast<long long>(std::time(nullptr))},
                  {"message_count", message_count},
                  {"update_context", update_context},
                  {"has_usage", reported}};
    entry.update(nebula::runtime::request_usage_details(request_identity, usage));
    if (reported)
        entry["usage"] = usage;
    if (!error.empty())
        entry["error"] = error;

    if (!s.contains("llm_request_log") || !s["llm_request_log"].is_array())
        s["llm_request_log"] = json::array();
    s["llm_request_log"].push_back(entry);

    if (reported)
        apply_usage(s, usage, update_context, message_count, context_tokens);
}

// Moves the chat's request records to the daily usage files and keeps their
// totals. While a file cannot be written they stay here and are tried again.
static void settle_request_log(const std::string& chat_name, json& s) {
    const json log = s.value("llm_request_log", json::array());
    std::vector<std::pair<std::string, json>> events;
    std::size_t index = 0;
    for (json entry : log) {
        if (!entry.is_object())
            continue;
        if (!entry.contains("event_id"))
            entry["event_id"] =
                "legacy_" + chat_name + "_" + std::to_string(index) + "_" + std::to_string(entry.value("created_at", 0LL));
        ++index;
        if (const auto title = s.value("display_name", ""); !title.empty())
            entry["display_name"] = title;
        events.emplace_back(chat_name, std::move(entry));
    }
    if (!nebula::runtime::record_usage_events_batch(events))
        return;
    std::set<std::string> days;
    for (const auto& day : s.value("usage_days", json::array()))
        days.insert(day.get<std::string>());
    for (const auto& [_, entry] : events) {
        add_request_totals(s["request_totals"], entry);
        if (const auto day = nebula::runtime::usage_day(entry); !day.empty())
            days.insert(day);
    }
    s["usage_days"] = days;
    s.erase("llm_request_log");
}

void add_request_totals(json& totals, const json& entry) {
    if (!totals.is_object())
        totals = {{"usage_breakdown", json::object()},
                  {"ledger", {{"requests", 0LL}, {"success", 0LL}, {"error", 0LL}, {"cancelled", 0LL}, {"missing_usage", 0LL}}}};
    if (!entry.is_object())
        return;
    if (entry.contains("usage") && entry["usage"].is_object()) {
        const json& usage = entry["usage"];
        const std::string purpose = entry.value("purpose", "");
        auto& row = totals["usage_breakdown"][purpose == "title" || purpose == "compact" ? purpose : "chat"];
        long long tokens = usage_token_value(usage, {"total_tokens"});
        if (tokens <= 0)
            tokens = std::max(0LL, nebula::runtime::usage_input_tokens(usage)) +
                     std::max(0LL, usage_token_value(usage, {"completion_tokens", "output_tokens"}));
        row = {{"requests", (row.is_object() ? row.value("requests", 0LL) : 0LL) + 1},
               {"tokens", (row.is_object() ? row.value("tokens", 0LL) : 0LL) + tokens}};
    }
    auto& ledger = totals["ledger"];
    ledger["requests"] = ledger.value("requests", 0LL) + 1;
    const std::string status = entry.value("status", "");
    std::string bucket;
    if (status == "success" || status == "error" || status == "cancelled")
        bucket = status;
    else if (status == "missing_usage" || !entry.value("has_usage", false))
        bucket = "missing_usage";
    if (!bucket.empty())
        ledger[bucket] = ledger.value(bucket, 0LL) + 1;
}

json session_request_log(const std::string& chat_name) {
    const json usage = load_session_usage(chat_name);
    json log = nebula::runtime::session_usage_events(chat_name, usage.value("usage_days", json::array()));
    for (const auto& entry : usage.value("llm_request_log", json::array()))
        log.push_back(entry);
    return log;
}

void save_session_usage(const std::string& chat_name, const json& usage, size_t message_count) {
    record_session_usage(chat_name, usage, "chat", true, message_count);
}

void record_session_usage(const std::string& chat_name, const json& usage, const std::string& purpose, bool update_context,
                          size_t message_count, const json& request_identity) {
    record_llm_request(chat_name, purpose, "success", usage, update_context, message_count, "", request_identity);
}

void record_llm_request(const std::string& chat_name, const std::string& purpose, const std::string& status, const json& usage,
                        bool update_context, size_t message_count, const std::string& error, const json& request_identity) {
    const bool reported = usage.is_object() && !usage.empty();
    json normalized_usage = stored_usage(usage);
    const long long context_tokens = reported ? usage_token_value(usage, {"_nebula_context_tokens"}) : 0;
    json identity = request_identity;
    if (identity.is_object() && identity.value("provider", "") == "claude-agent" && usage.is_object() &&
        usage.value("_nebula_claude_billing", json{}) == "subscription")
        identity["billing_kind"] = "subscription";
    // With no model chosen, Claude Code uses its own default and says which.
    if (identity.is_object() && identity.value("provider", "") == "claude-agent" && identity.value("model", "").empty() &&
        usage.is_object() && usage.value("_nebula_claude_model", json{}).is_string())
        identity["model"] = usage["_nebula_claude_model"];
    // Job accounting must survive a failure to load or persist session state.
    if (const auto* context = current_run_context(); context && context->job_budget)
        context->job_budget->record(nebula::runtime::request_usage_details(identity, normalized_usage));
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        apply_llm_request(transient_usage_states()[chat_name], purpose, status, normalized_usage, update_context, message_count, error,
                          identity, reported, context_tokens);
        settle_request_log(chat_name, transient_usage_states()[chat_name]);
        return;
    }
    update_session_doc(chat_name, [&](json& s) {
        apply_llm_request(s, purpose, status, normalized_usage, update_context, message_count, error, identity, reported,
                          context_tokens);
        settle_request_log(chat_name, s);
    });
}

void transfer_session_usage(const std::string& from_chat, const std::string& to_chat) {
    std::lock_guard<std::mutex> lock(transient_state_mutex());
    auto& states = transient_usage_states();
    auto it = states.find(from_chat);
    if (it == states.end() || !it->second.is_object() || is_transient_chat(to_chat))
        return;

    update_session_doc(to_chat, [&](json& s) {
        for (const auto* key : {"auto_compact", "hooks_paused", "token_budget_enabled", "token_budget_tokens", "auto_compact_tokens",
                                "scroll_chat_on_turn_end", "conversation_screen"})
            if (it->second.contains(key))
                s[key] = it->second[key];
        if (it->second.contains("context_usage"))
            s["context_usage"] = it->second["context_usage"];
        if (it->second.contains("cumulative_usage"))
            s["cumulative_usage"] = it->second["cumulative_usage"];
        if (it->second.contains("usage_log"))
            s["usage_log"] = it->second["usage_log"];
        for (const auto* key : {"llm_request_log", "request_totals", "usage_days"})
            if (it->second.contains(key))
                s[key] = it->second[key];
    });
    nebula::runtime::rename_usage_session(from_chat, to_chat, it->second.value("usage_days", json::array()));
    states.erase(it);
}

json load_session_usage(const std::string& chat_name) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        auto it = transient_usage_states().find(chat_name);
        if (it == transient_usage_states().end())
            return json::object();
        json out = it->second.contains("context_usage") && it->second["context_usage"].is_object() ? it->second["context_usage"]
                                                                                                   : json::object();
        if (it->second.contains("cumulative_usage") && it->second["cumulative_usage"].is_object())
            out["cumulative_usage"] = it->second["cumulative_usage"];
        if (it->second.contains("usage_log") && it->second["usage_log"].is_array())
            out["usage_log"] = it->second["usage_log"];
        for (const auto* key : {"llm_request_log", "request_totals", "usage_days"})
            if (it->second.contains(key))
                out[key] = it->second[key];
        return out;
    }
    const auto sp = load_session_doc(chat_name);
    const json& s = *sp;
    json out = s.contains("context_usage") && s["context_usage"].is_object() ? s["context_usage"] : json::object();
    if (s.contains("cumulative_usage") && s["cumulative_usage"].is_object())
        out["cumulative_usage"] = s["cumulative_usage"];
    if (s.contains("usage_log") && s["usage_log"].is_array())
        out["usage_log"] = s["usage_log"];
    for (const auto* key : {"llm_request_log", "request_totals", "usage_days"})
        if (s.contains(key))
            out[key] = s[key];
    return out;
}

void save_session_compaction(const std::string& chat_name, const json& compact) {
    if (!compact.is_object())
        return;
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        transient_compaction_states()[chat_name] = compact;
        return;
    }

    update_session_doc(chat_name, [&](json& s) {
        if (compact.empty())
            s.erase("compact");
        else
            s["compact"] = compact;
    });
}

json load_session_compaction(const std::string& chat_name) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        auto it = transient_compaction_states().find(chat_name);
        return it == transient_compaction_states().end() ? json::object() : it->second;
    }

    const auto sp = load_session_doc(chat_name);
    const json& s = *sp;
    if (!s.is_object() || !s.contains("compact") || !s["compact"].is_object())
        return json::object();
    return s["compact"];
}

bool compaction_summary_changed(const json& before, const json& after) {
    const auto summary = [](const json& state) {
        return state.is_object() ? state.value("summary", "") : std::string();
    };
    const auto end = [](const json& state) {
        return state.is_object() ? state.value("end_index", -1) : -1;
    };
    return !summary(after).empty() && (summary(after) != summary(before) || end(after) != end(before));
}

void transfer_session_compaction(const std::string& from_chat, const std::string& to_chat) {
    std::lock_guard<std::mutex> lock(transient_state_mutex());
    auto& states = transient_compaction_states();
    auto it = states.find(from_chat);
    if (it == states.end() || !it->second.is_object() || is_transient_chat(to_chat))
        return;
    save_session_compaction(to_chat, it->second);
    states.erase(it);
}

namespace {
SessionMeta meta_from_document(const json& doc) {
    return {doc.value("kind", ""),    doc.value("parent_chat", ""),  doc.value("purpose", ""),     doc.value("status", ""),
            doc.value("summary", ""), doc.value("display_name", ""), doc.value("terminal", false), doc.value("completion_id", "")};
}
void write_meta_document(json& doc, const SessionMeta& meta) {
    for (const auto& [key, value] : std::vector<std::pair<const char*, std::string>>{{"kind", meta.kind},
                                                                                     {"parent_chat", meta.parent_chat},
                                                                                     {"purpose", meta.purpose},
                                                                                     {"status", meta.status},
                                                                                     {"summary", meta.summary},
                                                                                     {"display_name", meta.display_name},
                                                                                     {"completion_id", meta.completion_id}}) {
        if (value.empty())
            doc.erase(key);
        else
            doc[key] = value;
    }
    if (meta.terminal)
        doc["terminal"] = true;
    else
        doc.erase("terminal");
}
bool same_meta(const SessionMeta& a, const SessionMeta& b) {
    return a.kind == b.kind && a.parent_chat == b.parent_chat && a.purpose == b.purpose && a.status == b.status &&
           a.summary == b.summary && a.display_name == b.display_name && a.terminal == b.terminal &&
           a.completion_id == b.completion_id;
}
} // namespace
void save_session_meta(const std::string& chat_name, const SessionMeta& meta) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        transient_meta_states()[chat_name] = meta;
        return;
    }
    update_session_doc(chat_name, [&](json& doc) {
        write_meta_document(doc, meta);
    });
}
SessionMeta load_session_meta(const std::string& chat_name) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        const auto it = transient_meta_states().find(chat_name);
        return it == transient_meta_states().end() ? SessionMeta{} : it->second;
    }
    return meta_from_document(*load_session_doc(chat_name));
}

SessionSummary load_session_summary(const std::string& chat_name) {
    SessionSummary out;
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        if (const auto it = transient_usage_states().find(chat_name); it != transient_usage_states().end()) {
            out.hooks_paused = it->second.value("hooks_paused", false);
            out.pinned_at_ms = it->second.value("pinned_at_ms", 0LL);
        }
        if (const auto it = transient_meta_states().find(chat_name); it != transient_meta_states().end())
            out.meta = it->second;
        out.raw_cwd = ".";
        return out;
    }
    const auto sp = load_session_doc(chat_name);
    const json& doc = *sp;
    out.hooks_paused = doc.value("hooks_paused", false);
    out.pinned_at_ms = doc.value("pinned_at_ms", 0LL);
    out.unread = doc.value("unread", false);
    out.agent = doc.value("agent", "");
    out.agent_md = doc.value("agent_md", "");
    out.meta = meta_from_document(doc);
    out.raw_cwd = doc.value("cwd", ".");
    out.workspace_root = doc.value("workspace_root", "");
    out.project_root = doc.value("project_root", "");
    out.provider = doc.value("provider", "");
    out.url = doc.value("url", "");
    out.model = doc.value("model", "");
    out.reasoning_effort = doc.value("reasoning_effort", "");
    out.security_mode = parse_security_mode(doc.value("security_mode", ""));
    out.cwd_updated_at_ms = doc.value("cwd_updated_at_ms", 0LL);
    auto read_filter = [&](const char* key) -> std::optional<std::vector<std::string>> {
        if (!doc.contains(key) || !doc[key].is_array())
            return std::nullopt;
        std::vector<std::string> items;
        for (const auto& item : doc[key])
            if (item.is_string())
                items.push_back(item.get<std::string>());
        return items;
    };
    out.selected_skills = read_filter("skills");
    out.selected_mcps = read_filter("mcps");
    return out;
}
std::optional<SessionMeta> update_session_meta(const std::string& chat_name, const std::function<void(SessionMeta&)>& mutate) {
    if (is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> lock(transient_state_mutex());
        const auto found = transient_meta_states().find(chat_name);
        auto meta = found == transient_meta_states().end() ? SessionMeta{} : found->second;
        mutate(meta);
        transient_meta_states()[chat_name] = meta;
        return meta;
    }
    ChatStorageLocks transaction({chat_name});
    transaction.lock_settings();
    if (!chat_exists(chat_name))
        return std::nullopt;
    auto doc = load_session_doc_raw(chat_name);
    auto meta = meta_from_document(doc);
    const auto original = meta;
    mutate(meta);
    if (!same_meta(original, meta)) {
        write_meta_document(doc, meta);
        save_session_doc_raw(chat_name, doc);
    }
    return meta;
}

void transfer_session_meta(const std::string& from_chat, const std::string& to_chat) {
    std::lock_guard<std::mutex> lock(transient_state_mutex());
    auto& states = transient_meta_states();
    auto it = states.find(from_chat);
    if (it == states.end() || is_transient_chat(to_chat))
        return;
    save_session_meta(to_chat, it->second);
    states.erase(it);
}

// ---- Naming ----

std::string derive_chat_name(const json& messages) {
    std::string base = "chat";

    for (auto& msg : messages) {
        std::string role = msg.value("role", "");
        if (role != "user" && role != "event")
            continue;
        std::string content = msg.value("content", "");
        std::string word;
        for (char c : content) {
            if (std::isspace((unsigned char)c))
                break;
            if (std::isalnum((unsigned char)c) || c == '-')
                word += (char)std::tolower((unsigned char)c);
        }
        if (!word.empty()) {
            base = word;
            break;
        }
    }

    if (!chat_namespace_exists(base))
        return base;
    for (int i = 2;; ++i) {
        std::string candidate = base + "_" + std::to_string(i);
        if (!chat_namespace_exists(candidate))
            return candidate;
    }
}
