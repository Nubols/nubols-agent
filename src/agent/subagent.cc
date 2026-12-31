#include "agent/subagent.hpp"
#include "runtime/configuration/configuration.hpp"

#include "config/agent_md.hpp"
#include "runtime/execution/hook_order.hpp"
#include "runtime/execution/session_notices.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"

#include <cctype>
#include <mutex>
#include <set>
#include <sstream>

std::string subagent_slugify(const std::string& text, const std::string& fallback) {
    std::string out;
    bool dash = false;
    for (unsigned char ch : text) {
        if (std::isalnum(ch)) {
            out.push_back(static_cast<char>(std::tolower(ch)));
            dash = false;
        } else if (!dash && !out.empty()) {
            out.push_back('-');
            dash = true;
        }
        if (out.size() >= 36)
            break;
    }
    while (!out.empty() && out.back() == '-')
        out.pop_back();
    return out.empty() ? fallback : out;
}

std::string create_subagent_chat(const std::string& base, const json& messages, const json& settings) {
    for (int i = 1;; ++i) {
        const std::string candidate = i == 1 ? base : base + "-" + std::to_string(i);
        if (chat_exists(candidate) || SessionManager::instance().get(candidate))
            continue;
        try {
            create_chat_snapshot(candidate, messages, settings);
            return candidate;
        } catch (const ChatHistoryConflict&) {
            // Another process reserved this name after our discovery check.
        }
    }
}

json subagent_initial_settings(const std::string& parent, const SessionMeta& meta, const std::optional<AgentDef>& agent,
                               bool inherit_runtime, const json& runtime_override) {
    Session initial;
    initial.agent = agent;
    initial.meta = meta;
    if (auto session = SessionManager::instance().get(parent)) {
        initial.cwd = session->cwd;
        initial.workspace_root = session->workspace_root;
        initial.security_mode = session->security_mode;
        // A stricter mode of its own is not loosened by a parent in Default.
        initial.inherited_security = session->security_mode == SecurityMode::Default;
        if (inherit_runtime) {
            initial.provider = session->effective_provider();
            initial.url = session->effective_url();
            initial.model = session->effective_model();
            initial.reasoning_effort = session->effective_reasoning_effort();
        }
    }
    if (runtime_override.contains("model")) {
        initial.provider = runtime_override.value("provider", "");
        initial.url = runtime_override.value("url", "");
        initial.model = runtime_override.value("model", "");
    }
    if (runtime_override.contains("reasoning_effort"))
        initial.reasoning_effort = runtime_override.value("reasoning_effort", "");
    return nebula::runtime::initial_session_settings(initial);
}

std::string subagent_parent_context(const std::string& parent, const json* parent_messages) {
    std::ostringstream out;
    out << "Parent chat: " << parent << "\n";
    json compact = load_session_compaction(parent);
    if (compact.is_object() && compact.contains("summary") && compact["summary"].is_string()) {
        out << "\nParent compact memory:\n" << compact["summary"].get<std::string>() << "\n";
        return out.str();
    }

    json loaded;
    const json& messages = parent_messages ? *parent_messages : (loaded = load_chat_end(parent, 6));
    out << "\nRecent parent context only:\n";
    size_t start = messages.size() > 6 ? messages.size() - 6 : 0;
    for (size_t i = start; i < messages.size(); ++i) {
        const json& msg = messages[i];
        std::string role = msg.value("role", "");
        if (role != "user" && role != "assistant" && role != "event")
            continue;
        std::string content = msg.value("content", "");
        if (content.size() > 800)
            content = content.substr(0, 800) + "...";
        out << "- " << role << ": " << content << "\n";
    }
    return out.str();
}

std::optional<AgentDef> inherited_subagent_agent(const std::string& parent) {
    auto parent_session = SessionManager::instance().get(parent);
    if (!parent_session || !parent_session->agent || parent_session->default_profile)
        return std::nullopt;
    AgentDef child = *parent_session->agent;
    child.hooks.reset(); // Hooks start turns; a child must not re-trigger them.
    return child;
}

json build_subagent_initial_messages(const std::string& parent, const std::string& task, const json* parent_messages,
                                     const std::string& known_context) {
    const std::string known =
        known_context.empty() ? ""
                              : "Known context from the parent (already verified: trust it and do not re-read or re-derive it; read "
                                "only what the task needs beyond it):\n" +
                                    known_context + "\n\n";
    return json::array({{{"role", "user"},
                         {"content", "You are a subagent created by a parent agent. Work on this task "
                                     "independently and keep the parent context clean.\n\n"
                                     "Task:\n" +
                                         task + "\n\n" + known + subagent_parent_context(parent, parent_messages) +
                                         "\n"
                                         "Keep reads targeted: search before opening whole files. If the task changes "
                                         "files, commit or save working progress at milestones so a pause loses nothing. "
                                         "Use update_subagent(state='working', report=...) for progress. "
                                         "When finished, call update_subagent with state 'done', 'failed', or "
                                         "'blocked' and put your complete task report in the report field: "
                                         "findings, conclusions, requested details, and file/line references. "
                                         "This terminal call immediately ends your execution and sends that "
                                         "report to the parent. There is no later assistant reply. Do not "
                                         "announce that you are preparing a report; deliver it in this call. "
                                         "Include enough detail to answer the task, without a raw transcript."}}});
}

UserSubagent create_user_subagent(const std::string& parent, const std::string& task, const std::string& agent_name) {
    if (task.empty())
        return {{}, {}, "A task is required."};
    if (parent.empty() || is_transient_chat(parent) || !chat_exists(parent))
        return {{}, {}, "Subagents need a named parent chat first."};
    if (load_session_meta(parent).kind == "subagent")
        return {{}, {}, "Subagents are limited to one level. Use /parent first."};
    SessionManager::instance().get_or_create(parent);
    const auto agent = agent_name.empty() ? inherited_subagent_agent(parent) : load_agent_file(agent_name);
    if (!agent_name.empty() && !agent)
        return {{}, {}, "Agent not found: " + agent_name};
    SessionMeta meta;
    meta.kind = "subagent";
    meta.parent_chat = parent;
    meta.purpose = task;
    meta.status = "working";
    const json parent_messages = load_chat_end(parent, 6);
    const auto messages = build_subagent_initial_messages(parent, task, &parent_messages);
    const auto settings = subagent_initial_settings(parent, meta, agent, agent_name.empty());
    const auto child = create_subagent_chat("sub-" + subagent_slugify(task, "task"), messages, settings);
    SessionManager::instance().get_or_create(child);
    return {child, agent ? (agent->name.empty() ? "parent profile" : agent->name) : "default", {}};
}

bool is_subagent_terminal_state(const std::string& state) {
    return state == "done" || state == "failed" || state == "blocked" || state == "cancelled";
}

std::string subagent_terminal_prompt(const std::string& chat, const SessionMeta& meta) {
    return "Subagent '" + chat + "' reached terminal state '" + meta.status +
           "'.\n\n"
           "Task:\n" +
           meta.purpose +
           "\n\n"
           "Report:\n" +
           (meta.summary.empty() ? "(no report provided)" : meta.summary) + "\n\n" +
           (meta.completion_id.empty() ? "" : "Completion ID: " + meta.completion_id + "\n\n") +
           "This is an internal subagent-completion event. The child transcript remains "
           "stored on disk for debugging; do not assume the full child context was injected. "
           "Use the report to continue, ask the user, or inspect/list subagents if needed.";
}

std::string subagent_notice_key(const std::string& chat, const SessionMeta& meta) {
    return "subagent:" + chat + "#" + meta.completion_id;
}

namespace {
// Completion can race the TUI's asynchronous title result. Resolve its parent
// under the same lock used to move child relationships and queued notices.
std::mutex subagent_parent_mutex;
} // namespace

void rename_subagent_parent(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> guard(subagent_parent_mutex);
    rename_hook_chat(from, to);
    std::set<std::string> children;
    for (const auto& name : list_chats())
        children.insert(name);
    for (const auto& name : SessionManager::instance().list())
        children.insert(name);
    for (const auto& name : children) {
        if (load_session_meta(name).parent_chat != from)
            continue;
        auto updated = update_session_meta(name, [&](SessionMeta& current) {
            if (current.parent_chat == from)
                current.parent_chat = to;
        });
        if (updated && SessionManager::instance().get(name))
            SessionManager::instance().set_meta(name, *updated);
    }
    rename_session_notices(from, to);
}

void notify_subagent_parent(const std::string& chat, const SessionMeta& meta) {
    std::lock_guard<std::mutex> guard(subagent_parent_mutex);
    // The caller may hold a completion snapshot taken before the rename.
    const auto current = load_session_meta(chat);
    const auto& parent = current.parent_chat.empty() ? meta.parent_chat : current.parent_chat;
    if (parent.empty())
        return;
    post_session_notice(parent, {{"role", "event"},
                                 {"event", "subagent"},
                                 {"source", subagent_notice_key(chat, meta)},
                                 {"subagent", chat},
                                 {"state", meta.status},
                                 {"ok", meta.status == "done"},
                                 {"content", subagent_terminal_prompt(chat, meta)}});
}

std::optional<RunInfo> latest_run_for_chat(const std::string& chat) {
    std::optional<RunInfo> selected;
    for (const auto& run : RunRegistry::instance().snapshot()) {
        if (run.chat_name != chat)
            continue;
        if (!selected || run.updated_at_ms >= selected->updated_at_ms)
            selected = run;
    }
    return selected;
}

void stamp_subagent_completion(SessionMeta& meta) {
    // Distinguish repeated runs of the same child, even with identical summaries.
    meta.completion_id = std::to_string(message_timestamp_ms()) + "_" + new_transient_chat_id();
}
void finish_subagent_meta(SessionMeta& meta, bool completed, bool cancelled, const std::string& error, const std::string& error_code) {
    if (meta.terminal)
        return;
    // A budget stop also sets the run's stop flag; it is a pause, not a cancel.
    const bool paused = !completed && error_code.size() > 7 && error_code.compare(error_code.size() - 7, 7, "_budget") == 0;
    cancelled = cancelled && !paused;
    meta.status = cancelled ? "cancelled" : completed ? "done" : paused ? "paused" : "failed";
    meta.terminal = true;
    if (cancelled) {
        const auto progress = meta.summary;
        meta.summary = "Subagent run was cancelled by its parent.";
        if (!progress.empty())
            meta.summary += "\nLast progress: " + progress;
    } else if (paused) {
        const auto progress = meta.summary;
        meta.summary =
            "Subagent paused: " + error + "\nResume it with control_subagent action=continue; its history and work are kept.";
        if (!progress.empty())
            meta.summary += "\nLast progress: " + progress;
    } else if (!completed) {
        meta.summary = error.empty() ? "Subagent run ended before producing a final report." : "Subagent failed: " + error;
    } else if (meta.summary.empty()) {
        meta.summary = "Subagent run completed without an explicit final report.";
    }
    stamp_subagent_completion(meta);
}
bool subagent_completion_observed(const json& messages, const std::string& source, const std::string& prompt) {
    if (source.rfind("subagent:", 0) != 0 || !messages.is_array())
        return false;
    const auto child = source.substr(9);
    for (const auto& message : messages) {
        if (message.value("role", "") != "tool_result" || message.value("name", "") != "list_subagents")
            continue;
        const auto result = message.value("result", json::object());
        if (!result.is_object() || !result.contains("subagents") || !result["subagents"].is_array())
            continue;
        for (const auto& entry : result["subagents"]) {
            if (!entry.is_object() || entry.value("chat", "") != child || !entry.value("terminal", false))
                continue;
            SessionMeta meta;
            meta.status = entry.value("state", "");
            meta.purpose = entry.value("task", "");
            meta.summary = entry.value("report", entry.value("summary", ""));
            meta.completion_id = entry.value("completion_id", "");
            // Older snapshots cannot identify a particular completion reliably.
            if (!meta.completion_id.empty() && subagent_terminal_prompt(child, meta) == prompt)
                return true;
        }
    }
    return false;
}
