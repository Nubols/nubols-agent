#pragma once

#include "security/security_mode.hpp"
#include "session/history_file.hpp"
#include "util/file_lock.hpp"
#include "util/json.hpp"
#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using json = nebula::Json;

struct SessionMeta {
    std::string kind;
    std::string parent_chat;
    std::string purpose;
    std::string status;
    std::string summary;
    std::string display_name;
    bool terminal = false;
    std::string completion_id;
};

// Global configuration directory. Defaults to ~/.nubols.
std::string nebula_dir();
// Explicit workspace boundary. Defaults to the process launch directory.
std::string nebula_workspace_root();

// Memory-only TUI chat ids used before the LLM has named the chat.
bool is_transient_chat(const std::string& name);
std::string new_transient_chat_id();

// Returns every .nubols/ directory that applies to the cwd, ordered from
// outermost (global ~/.nubols) to innermost. Used for hierarchical merging.
std::vector<std::string> find_nebula_dirs();

// ---- Per-chat mutex ----

std::shared_ptr<std::mutex> chat_mutex(const std::string& name);
size_t chat_mutex_registry_size();

// Keep the mutex alive until after unlocking. Dereferencing a temporary
// shared_ptr in a lock_guard is unsafe with a weak registry.
class ChatLock {
public:
    ChatLock() = default;
    explicit ChatLock(const std::string& name)
        : ChatLock(
              chat_mutex(name),
              [] {
                  return false;
              },
              name) {}
    ChatLock(const std::string& name, const std::function<bool()>& stopped)
        : ChatLock(chat_mutex(name), stopped, name) {}
    explicit ChatLock(std::shared_ptr<std::mutex> mutex)
        : owner_(std::move(mutex))
        , lock_(*owner_) {}
    // Queue without entering session state after cancellation. Existing blocking
    // callers retain their semantics; background callers must check owns_lock().
    ChatLock(std::shared_ptr<std::mutex> mutex, const std::function<bool()>& stopped, const std::string& name = "")
        : owner_(std::move(mutex))
        , lock_(*owner_, std::defer_lock) {
        while (!stopped()) {
            if (lock_.try_lock()) {
                if (stopped()) {
                    lock_.unlock();
                    return;
                }
                if (!name.empty() && !is_transient_chat(name)) {
                    lease_ = std::make_unique<nebula::persistence::FileLock>(nebula_dir() + "/chats/." + name + ".turn",
                                                                             std::chrono::milliseconds(-1), stopped);
                    if (!lease_->owns_lock()) {
                        lease_.reset();
                        lock_.unlock();
                    }
                }
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }
    bool owns_lock() const {
        return lock_.owns_lock();
    }
    ChatLock(ChatLock&&) = default;
    ChatLock& operator=(ChatLock other) {
        owner_.swap(other.owner_);
        lock_.swap(other.lock_);
        lease_.swap(other.lease_);
        return *this;
    }
    ChatLock(const ChatLock&) = delete;
    void unlock() {
        lease_.reset();
        lock_.unlock();
    }

private:
    std::shared_ptr<std::mutex> owner_;
    std::unique_lock<std::mutex> lock_;
    std::unique_ptr<nebula::persistence::FileLock> lease_;
};

// ---- Chat storage ----

struct SessionLocation {
    std::string cwd;
    std::string project_root;
    bool known = false;
    bool available = false;
};
struct SessionSummary {
    bool hooks_paused = false;
    long long pinned_at_ms = 0;
    bool unread = false;
    std::string agent;
    std::string agent_md;
    SessionMeta meta;
    std::string raw_cwd;
    std::string workspace_root;
    std::string project_root;
    std::string provider;
    std::string url;
    std::string model;
    std::string reasoning_effort;
    std::optional<SecurityMode> security_mode; // none: its agent's
    long long cwd_updated_at_ms = 0;
    std::optional<std::vector<std::string>> selected_skills;
    std::optional<std::vector<std::string>> selected_mcps;
};
SessionSummary load_session_summary(const std::string& chat_name);
std::string resolve_session_cwd_string(const std::string& raw_cwd, const std::string& workspace_root);
std::string discover_project_root(const std::string& cwd);
SessionLocation session_location(const std::string& name);
// Records where a chat with no saved folder works: `folder` when given (the
// frontend's own, on a shared runtime), else this runtime's workspace.
void ensure_session_location(const std::string& name, const std::string& folder = "");
bool session_belongs_to_project(const SessionLocation& location, const std::string& project);
std::vector<std::string> list_chats();
bool chat_exists(const std::string& name);
// Advisory discovery only; creation/rename recheck under both storage locks.
bool chat_namespace_exists(const std::string& name);
// Removes transient provider-thinking records from a message history.
json durable_chat_messages(const json& messages);
json load_chat(const std::string& name);
// Hands over the text of each saved message, one at a time. False when the
// history is not a file, is damaged, or `message` returned false; use
// load_chat() then, which recovers what it can.
bool each_saved_message(const std::string& name, const std::function<bool(const std::string& text)>& message);
// Whether no message was saved yet, without reading a long history.
bool chat_history_empty(const std::string& name);
// The last `count` messages.
json load_chat_end(const std::string& name, std::size_t count);
void save_chat(const std::string& name, const json& messages);
struct ChatHistorySnapshot {
    json messages;
    std::string revision;
    // Lets the next save write only what changed without reading the file.
    std::shared_ptr<nebula::history::Cursor> cursor;
};
class ChatHistoryConflict : public std::runtime_error {
public:
    ChatHistoryConflict()
        : std::runtime_error("Chat history changed in another writer; reload before saving") {}
};
// Capture and retain this revision with the mutable history. Snapshot metadata
// never enters the message array or the provider context.
ChatHistorySnapshot load_chat_snapshot(const std::string& name);
// The same history for a turn: messages the compaction summary stands for are
// left on disk (nebula::history::is_omitted) and keep their positions.
ChatHistorySnapshot load_live_chat_snapshot(const std::string& name);
// Drops from memory what a new summary stands for. Only for saved messages.
void omit_summarized_messages(const std::string& name, json& messages);
// Reads back the messages that were left on disk.
json with_omitted_messages(const std::string& name, json messages);
// Calls `read` with the saved history file while no one saves it: Windows cannot
// replace a file that is being read. Not called for a transient chat.
void read_chat_history(const std::string& name, const std::function<void(const std::string& path)>& read);
// Identifies the saved history file without reading it. False when there is none.
bool chat_history_stamp(const std::string& name, nebula::platform::FileStamp& out);
// The revision a snapshot would have, without reading the history.
std::string chat_history_revision(const std::string& name);
std::string save_chat_snapshot(const std::string& name, const json& messages, const std::string& expected_revision,
                               nebula::history::Cursor* cursor = nullptr);
// Reserve the complete chat namespace and publish history plus initial settings
// under both storage locks. Existing histories/settings/backups cause conflict.
// Transient state is copied before publication; the adapter retires it on success.
std::string create_chat_snapshot(const std::string& name, const json& messages, const json& initial_settings = json::object(),
                                 const std::string& transient_source = "");

// Apply a small mutation to fresh history under its persistence lock.
// The callback must not call history storage functions or perform external work.
void update_chat(const std::string& name, const std::function<void(json&)>& mutate);
bool delete_chat(const std::string& name);
// Where the bash tool keeps the full output of long commands. A chat's logs
// are deleted with it, unless another chat (a fork) still refers to them.
std::string command_log_directory();
// Removes command logs older than `days`: those of chats never saved.
void sweep_command_logs(int days = 30);
bool rename_chat(const std::string& from, const std::string& to);
// Fork snapshots durable history/settings under storage locks without stopping
// an ongoing source turn. The TUI owns ChatLock while switching active context.
// It publishes an independent namespace;
// through_message is the inclusive durable history index of an assistant reply.
// Forks through the latest reply, with the tool results that follow it. Throws
// std::invalid_argument when there is none yet.
std::string fork_latest_chat(const std::string& source);
std::string fork_chat(const std::string& source, size_t through_message, const std::string& expected_revision = "");
// Remove the latest user turn and its assistant work. Tool activity makes the
// operation invalid. Caller owns ChatLock and saves the proposed prefix together
// with the replacement user message in one atomic history checkpoint.
ChatHistorySnapshot pop_last_user_turn(const std::string& name, const std::string& expected_content,
                                       const json& expected_identity = json::object());
long long message_timestamp_ms();

// ---- Active chat ----

std::string active_chat();
void set_active_chat(const std::string& name);
void clear_active_chat();
// A transient chat took its name: whatever showed it follows (the open chat,
// and the listener, which frontends use).
void follow_chat_rename(const std::string& from, const std::string& to);
void set_chat_rename_listener(std::function<void(const std::string& from, const std::string& to)> listener);
bool has_scoped_active_chat();

// Selects a chat for command code on the current thread without changing the
// TUI's process-wide active session.
class ScopedActiveChat {
public:
    explicit ScopedActiveChat(std::string name);
    ~ScopedActiveChat();
    ScopedActiveChat(const ScopedActiveChat&) = delete;
    ScopedActiveChat& operator=(const ScopedActiveChat&) = delete;

private:
    std::string previous_;
};

// ---- Session agent persistence ----

// Persists which agent a TUI chat was started with so --continue can restore it.
// Pass agent_name if loaded by name, agent_md_raw if set inline.
// Both empty → clears any saved agent for the chat.
void save_session_agent(const std::string& chat_name, const std::string& agent_name, const std::string& agent_md_raw);

// Returns {agent_name, agent_md_raw}. Both empty if nothing was saved.
std::pair<std::string, std::string> load_session_agent(const std::string& chat_name);

// Per-chat runtime overrides. Config remains the default; these values are
// used only for the selected chat/session.
void save_session_runtime(const std::string& chat_name, const std::string& provider, const std::string& url, const std::string& model,
                          const std::string& reasoning_effort = "");

// Change model selection without rewriting a cached effort override.
void save_session_model_selection(const std::string& chat_name, const std::string& provider, const std::string& url,
                                  const std::string& model);
// Change effort without rewriting a cached provider/model selection.
void save_session_reasoning_effort(const std::string& chat_name, const std::string& effort);
json load_session_runtime(const std::string& chat_name);

// Small settings projection, excluding history/usage ledgers. The file identity
// changes on atomic replacement; unchanged checks avoid parsing the ledger.
struct SessionSettingsSnapshot {
    json values;
    std::string revision;
};
std::string session_settings_revision(const std::string& chat_name);
SessionSettingsSnapshot load_session_settings_snapshot(const std::string& chat_name);

// Returns the stable provider session identifier used for OpenCode Go
// routing/prompt caching, creating and persisting it on first use.
std::string load_or_create_session_opencode_id(const std::string& chat_name);
void transfer_session_opencode_id(const std::string& from_chat, const std::string& to_chat);

// A session CWD is persisted relative to the configured workspace root when
// possible, or as an absolute path for an external project. It must resolve to
// an existing directory.
bool save_session_cwd(const std::string& chat_name, const std::string& requested_path, std::string& resolved_path, std::string& error);
std::string load_session_cwd(const std::string& chat_name);
long long load_session_cwd_updated_at_ms(const std::string& chat_name);
// History-only notification for a user-requested CWD change. Appending it to
// a chat does not enqueue or invoke an agent turn.
json passive_session_cwd_event(const std::string& previous_cwd, const std::string& current_cwd);
// Tells the model the directory changed. Changes with nothing else in between
// share one notice, from the first directory to the latest; a notice that ends
// where it started is removed.
void append_session_cwd_event(json& messages, const std::string& previous_cwd, const std::string& current_cwd);

// None: the session follows its agent's mode. Default is a choice like the others.
void save_session_security_mode(const std::string& chat_name, std::optional<SecurityMode> mode);
std::optional<SecurityMode> load_session_security_mode(const std::string& chat_name);

void save_session_filters(const std::string& chat_name, const std::vector<std::string>& skills, const std::vector<std::string>& mcps,
                          bool has_skill_filter, bool has_mcp_filter);

// Patch one selector; changing skills must not rewrite a cached MCP selection.
void save_session_filter(const std::string& chat_name, const std::string& kind,
                         const std::optional<std::vector<std::string>>& selected);
void add_session_loaded_mcp(const std::string& chat_name, const std::string& name);

json load_session_filters(const std::string& chat_name);

void save_session_loaded_mcps(const std::string& chat_name, const std::vector<std::string>& loaded_mcps);

std::vector<std::string> load_session_loaded_mcps(const std::string& chat_name);

void save_session_auto_compact(const std::string& chat_name, bool enabled);
void save_session_numeric_settings(const std::string& chat_name, const json& settings);
// Drops a chat's own values for these settings, so it follows the global ones.
void clear_session_numeric_settings(const std::string& chat_name, const std::vector<std::string>& keys);
void save_session_hooks_paused(const std::string& chat_name, bool paused);
bool load_session_hooks_paused(const std::string& chat_name);
// A pinned chat lists first in its project, most recently pinned first.
// load_session_pinned_at returns 0 for a chat that is not pinned.
void save_session_pinned(const std::string& chat_name, bool pinned);
long long load_session_pinned_at(const std::string& chat_name);
// See runtime/execution/unread_chats.hpp.
void save_session_unread(const std::string& chat_name, bool unread);
bool load_session_unread(const std::string& chat_name);

// Last exact token usage returned by the provider for this chat. This is tied
// to the message count after that turn, so /context can tell when it is stale.
void save_session_usage(const std::string& chat_name, const json& usage, size_t message_count);

void record_session_usage(const std::string& chat_name, const json& usage, const std::string& purpose, bool update_context,
                          size_t message_count = 0, const json& request_identity = json::object());

void record_llm_request(const std::string& chat_name, const std::string& purpose, const std::string& status, const json& usage,
                        bool update_context, size_t message_count = 0, const std::string& error = "",
                        const json& request_identity = json::object());

void transfer_session_usage(const std::string& from_chat, const std::string& to_chat);

// Every model request of the chat, from the daily usage files.
json session_request_log(const std::string& chat_name);
// Counts one request record in the totals that /context shows.
void add_request_totals(json& totals, const json& entry);
json load_session_usage(const std::string& chat_name);

// Compact state is a projection over the full chat transcript. chat.json keeps
// every message; this session field tells request construction which span has
// been replaced by an AI-written summary.
void save_session_compaction(const std::string& chat_name, const json& compact);
json load_session_compaction(const std::string& chat_name);
// True when the summary itself changed, not just which old command outputs
// are cleared (compaction state also records that).
bool compaction_summary_changed(const json& before, const json& after);
void transfer_session_compaction(const std::string& from_chat, const std::string& to_chat);

void save_session_meta(const std::string& chat_name, const SessionMeta& meta);
SessionMeta load_session_meta(const std::string& chat_name);
// Mutate freshly read metadata while holding history/settings locks. Missing
// named chats return nullopt rather than resurrecting deleted/renamed settings.
// The callback must not perform I/O or reenter session storage.
std::optional<SessionMeta> update_session_meta(const std::string& chat_name, const std::function<void(SessionMeta&)>& mutate);

void transfer_session_meta(const std::string& from_chat, const std::string& to_chat);

// ---- Naming ----

std::string derive_chat_name(const json& messages);

// Clear ephemeral metadata for an unused transient session only.
// What an unsaved chat holds before its first message (the user's `!commands`).
// Publishing the chat carries it over; load_chat returns it until then.
void append_transient_message(const std::string& chat_name, const json& message);
void discard_transient_session_state(const std::string& chat_name);
