#pragma once

#include "config/agent_md.hpp"
#include "runtime/execution/run_registry.hpp"
#include "session/session.hpp"
#include "util/json.hpp"

#include <optional>
#include <string>

using json = nebula::Json;

std::string subagent_slugify(const std::string& text, const std::string& fallback);
// Atomically reserve a unique name and persist the initial child history.
std::string create_subagent_chat(const std::string& base, const json& messages, const json& settings = json::object());
// agent is the child's profile; nullopt makes a standard session.
// runtime_override ({provider, url, model, reasoning_effort}, each optional)
// replaces the inherited or profile runtime: the parent picked the child's model.
json subagent_initial_settings(const std::string& parent, const SessionMeta& meta, const std::optional<AgentDef>& agent,
                               bool inherit_runtime, const json& runtime_override = json::object());

std::string subagent_parent_context(const std::string& parent, const json* parent_messages = nullptr);

// The profile of a subagent created without an explicit agent: none (a
// standard session) when the parent has none, else the parent's own profile,
// so delegating never widens a restricted parent's tools.
std::optional<AgentDef> inherited_subagent_agent(const std::string& parent);

// known_context: what the parent already found (files, line ranges, decisions),
// so the child starts from it instead of re-reading.
json build_subagent_initial_messages(const std::string& parent, const std::string& task, const json* parent_messages = nullptr,
                                     const std::string& known_context = "");

// A subagent the user starts from a saved chat. It gets the parent's recent
// context and is saved but not running. Nonempty error: nothing was created.
struct UserSubagent {
    std::string chat;
    std::string agent;
    std::string error;
};
UserSubagent create_user_subagent(const std::string& parent, const std::string& task, const std::string& agent_name = "");

bool is_subagent_terminal_state(const std::string& state);
void stamp_subagent_completion(SessionMeta& meta);
bool subagent_completion_observed(const json& messages, const std::string& source, const std::string& prompt);
// A run stopped by a budget (error_code "*_budget") is "paused": the parent can
// resume it with control_subagent action=continue.
void finish_subagent_meta(SessionMeta& meta, bool completed, bool cancelled, const std::string& error,
                          const std::string& error_code = "");
std::string subagent_terminal_prompt(const std::string& chat, const SessionMeta& meta);
// One key per completion: "subagent:<chat>#<completion id>".
std::string subagent_notice_key(const std::string& chat, const SessionMeta& meta);
// Tells the parent once, like a finished terminal: before its next model
// request when it is mid-turn, or as a new turn when it is idle.
void notify_subagent_parent(const std::string& chat, const SessionMeta& meta);
// Preserve delegation relationships and pending completions when a parent is renamed.
void rename_subagent_parent(const std::string& from, const std::string& to);
std::optional<RunInfo> latest_run_for_chat(const std::string& chat);
