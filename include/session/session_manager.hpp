#pragma once
#include "config/agent_md.hpp"
#include "runtime/execution/event_channel.hpp"
#include "runtime/execution/run_context.hpp"
#include "security/security_mode.hpp"
#include "session/session.hpp"
#include "util/json.hpp"
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

using json = nebula::Json;

// A running session: a chat name paired with an optional agent configuration.
// The session derives its effective runtime parameters (url, tools, prompt)
// from the agent definition overriding the base config where specified.
namespace nebula::runtime {
struct CapabilityRule;
struct PendingTitle;
} // namespace nebula::runtime
SecurityMode default_security_mode();

// One piece of the system prompt. The prompt is every separator and text joined.
struct SystemPromptPart {
    std::string kind; // instructions, session, mcps, skills, or a rule's source kind (project, rules, agent)
    std::string name;
    std::string path; // the file it comes from, if any
    std::string separator;
    std::string text;
};

struct Session {
    std::string chat_name;
    // In-memory work follows this session and expires when the session is removed.
    std::shared_ptr<nebula::runtime::PendingTitle> pending_title;
    std::optional<AgentDef> agent;
    bool default_profile = false;
    std::string provider;
    std::string url;
    std::string model;
    std::string reasoning_effort;
    std::optional<bool> auto_compact;
    std::optional<bool> token_budget_enabled;
    std::optional<bool> scroll_chat_on_turn_end;
    std::optional<bool> conversation_screen;
    std::optional<long long> token_budget_tokens;
    std::optional<long long> auto_compact_tokens;
    SecurityMode security_mode = SecurityMode::Default;
    bool inherited_security = true;
    std::string workspace_root;
    std::string cwd;
    long long cwd_updated_at_ms = 0;
    std::optional<std::vector<std::string>> selected_skills;
    std::optional<std::vector<std::string>> selected_mcps;
    std::vector<std::string> loaded_mcps;
    std::vector<std::string> rule_directories; // lazily visited file scopes, bounded at 32
    SessionMeta meta;

    std::string effective_provider() const;
    std::string effective_url() const;
    std::string effective_model() const;
    std::string effective_reasoning_effort() const;
    std::string effective_system_prompt(std::vector<nebula::runtime::CapabilityRule>* resolved_rules = nullptr) const;
    // The same prompt in the pieces it is made of, in order.
    std::vector<SystemPromptPart> system_prompt_parts(std::vector<nebula::runtime::CapabilityRule>* resolved_rules = nullptr) const;
    json effective_tools_json() const;

    // Returns "allow", "deny", or "ask" for the given tool name.
    // Returns "" if the agent has no permission entry for that tool.
    std::string check_permission(const std::string& tool_name) const;
};

// Whether a chat on the Default agent gets this native tool when the agent has
// no tool list of its own.
bool default_profile_offers(const std::string& tool, const nebula::Json& config);

// The servers this session may use: its own selection, else its agent's, else
// the catalog defaults. Sandbox mode leaves out local stdio servers.
std::vector<std::string> enabled_mcp_servers(const Session& session);

// Singleton. Manages all live sessions keyed by chat name. Thread-safe.
class SessionManager {
public:
    static SessionManager& instance();

    // Returns a snapshot of the session for chat_name, creating it when absent.
    // If the session is newly created, agent is applied; otherwise agent is ignored.
    // Callers never receive references into the manager's internal container.
    Session get_or_create(const std::string& chat_name, std::optional<AgentDef> agent = std::nullopt, bool warm_mcps_async = false);

    // Returns a stable value snapshot, or nullopt if the session does not exist.
    std::optional<Session> get(const std::string& chat_name) const;

    // Mutates an existing live session while holding the manager lock. The
    // callback must not perform blocking I/O or call SessionManager recursively.
    bool update(const std::string& chat_name, const std::function<void(Session&)>& mutate);

    // Replace or set the agent for a session (creates the session if needed).
    void set_agent(const std::string& chat_name, AgentDef def);

    // Refresh every live session inheriting a saved agent profile. Explicit
    // per-session security selections remain authoritative.
    void refresh_agent_profile(const std::string& name, const AgentDef& def, bool default_profile);

    // Replace per-chat runtime overrides such as provider/model.
    void set_runtime(const std::string& chat_name, const std::string& provider, const std::string& url, const std::string& model,
                     const std::string& reasoning_effort = "");

    // Returns what to keep for the session: nothing if it follows its agent.
    std::optional<SecurityMode> set_security_mode(const std::string& chat_name, SecurityMode mode);
    void set_cwd(const std::string& chat_name, const std::string& cwd);

    void set_filters(const std::string& chat_name, std::optional<std::vector<std::string>> skills,
                     std::optional<std::vector<std::string>> mcps);

    void mark_mcp_loaded(const std::string& chat_name, const std::string& mcp_name);

    void set_meta(const std::string& chat_name, const SessionMeta& meta);

    // List all live session chat names, sorted.
    std::vector<std::string> list() const;

    // Chat names of sessions that have declared hook_name in their hooks list.
    std::vector<std::string> sessions_for_hook(const std::string& hook_name) const;

    // Remove a session (called when a chat is deleted).
    void remove(const std::string& chat_name);

    // Discard an abandoned, unused transient chat; preserve runs and background owners.
    bool release_unused_transient(const std::string& chat_name);

    // Rename a live session key while preserving runtime overrides, agent, and event bus.
    void rename(const std::string& from, const std::string& to);

    // Neutral replay channel for a session. Created on first call.
    // Hook-triggered turns push events here; GET /chat/:name/events streams them.
    std::shared_ptr<EventChannel> event_bus(const std::string& chat_name, const std::atomic<bool>* retired = nullptr);

    // Closes and removes the event bus for a session (e.g. on chat deletion).
    void close_event_bus(const std::string& chat_name);

    // Closes all event buses — called on shutdown to unblock blocked pop() calls.
    void close_all_event_buses();
    json resource_snapshot() const;

private:
    static constexpr size_t kMaxIdleSessions = 16;

    // I/O is serialized separately from the live-session mutex. Only changed
    // persisted fields refresh, preserving unsaved overrides when disk is stable.
    void refresh_persisted_settings(const std::string& chat_name) const;
    void evict_idle_sessions(const std::string& keep_chat);
    mutable std::mutex settings_mtx_;
    mutable std::unordered_map<std::string, SessionSettingsSnapshot> observed_settings_;

    // Serializes slow first-load construction without holding mtx_ across disk,
    // configuration, or MCP initialization work.
    std::mutex create_mtx_;
    mutable std::mutex mtx_;
    mutable std::unordered_map<std::string, Session> sessions_;
    mutable std::unordered_map<std::string, uint64_t> last_access_seq_;
    mutable uint64_t access_seq_ = 0;
    std::unordered_map<std::string, std::shared_ptr<EventChannel>> event_buses_;
};
