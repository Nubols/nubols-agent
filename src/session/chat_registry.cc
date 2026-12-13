#include "session/chat_registry.hpp"
#include "config/agent_md.hpp"
#include "config/hooks.hpp"
#include "runtime/execution/run_registry.hpp"
#include "session/chat_title.hpp"
#include "session/session.hpp"
#include "session/session_explain.hpp"
#include "session/session_manager.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>

static void fill_agent(ChatEntry& entry) {
    auto live = SessionManager::instance().get(entry.name);
    if (live && live->agent) {
        entry.agent = live->agent->name;
        entry.description = live->agent->description;
        return;
    }

    auto [agent_name, _md] = load_session_agent(entry.name);
    if (agent_name.empty())
        return;
    entry.agent = agent_name;
    auto maybe = load_agent_file(agent_name, load_session_cwd(entry.name));
    if (maybe && !maybe->description.empty())
        entry.description = maybe->description;
}

static std::optional<AgentDef> load_entry_agent(const ChatEntry& entry) {
    if (auto live = SessionManager::instance().get(entry.name)) {
        if (live->agent)
            return live->agent;
    }

    auto [agent_name, agent_md] = load_session_agent(entry.name);
    if (!agent_name.empty())
        return load_agent_file(agent_name, load_session_cwd(entry.name));
    if (!agent_md.empty())
        return parse_agent_md(agent_md);
    return std::nullopt;
}

static bool entry_has_hooks(const ChatEntry& entry, std::map<std::string, bool>& default_hooks_by_cwd) {
    auto agent = load_entry_agent(entry);
    if (agent && agent->hooks)
        return !agent->hooks->empty();
    const std::string cwd = load_session_cwd(entry.name);
    auto [it, added] = default_hooks_by_cwd.try_emplace(cwd, false);
    if (added) {
        const auto config = load_hooks(cwd);
        it->second = std::any_of(config.hooks.begin(), config.hooks.end(), [](const Hook& hook) {
            return hook.default_session;
        });
    }
    return it->second;
}

static void fill_meta(ChatEntry& entry) {
    SessionMeta meta;
    if (auto live = SessionManager::instance().get(entry.name))
        meta = live->meta;
    else
        meta = load_session_meta(entry.name);
    entry.kind = meta.kind;
    entry.parent_chat = meta.parent_chat;
    entry.purpose = meta.purpose;
    entry.status = meta.status;
    entry.summary = meta.summary;
    if (!meta.display_name.empty())
        entry.display_name = meta.display_name;
    entry.terminal = meta.terminal;
    if (entry.kind.empty())
        entry.kind = "chat";
    entry.depth = entry.parent_chat.empty() ? 0 : 1;
}

static void append_saved_chat_entries(std::vector<ChatEntry>& out, std::set<std::string>& seen, const std::string& active,
                                      std::map<std::string, bool>& default_hooks_by_cwd) {
    for (const auto& name : list_chats()) {
        ChatEntry entry;
        entry.name = name;
        entry.display_name = name;
        entry.saved = true;
        entry.transient = false;
        entry.active = name == active;
        entry.hooks_paused = load_session_hooks_paused(name);
        entry.pinned_at_ms = load_session_pinned_at(name);
        fill_agent(entry);
        fill_meta(entry);
        entry.has_hooks = entry_has_hooks(entry, default_hooks_by_cwd);
        out.push_back(entry);
        seen.insert(name);
    }
}

static void append_live_chat_entries(std::vector<ChatEntry>& out, std::set<std::string>& seen, const std::string& active,
                                     std::map<std::string, bool>& default_hooks_by_cwd) {
    for (const auto& name : SessionManager::instance().list()) {
        if (seen.count(name))
            continue;
        if (is_transient_chat(name) && name != active)
            continue;
        ChatEntry entry;
        entry.name = name;
        entry.display_name = is_transient_chat(name) ? "New chat" : name;
        entry.saved = chat_exists(name);
        entry.transient = is_transient_chat(name);
        entry.active = name == active;
        entry.hooks_paused = load_session_hooks_paused(name);
        entry.pinned_at_ms = load_session_pinned_at(name);
        fill_agent(entry);
        fill_meta(entry);
        entry.has_hooks = entry_has_hooks(entry, default_hooks_by_cwd);
        out.insert(out.begin(), entry);
        seen.insert(name);
    }
}

static void sort_chat_entries(std::vector<ChatEntry>& entries) {
    std::stable_sort(entries.begin(), entries.end(), [](const ChatEntry& a, const ChatEntry& b) {
        if (a.active != b.active)
            return a.active && !b.active;
        if (a.transient != b.transient)
            return a.transient && !b.transient;
        if (a.parent_chat.empty() != b.parent_chat.empty())
            return a.parent_chat.empty();
        if (!a.parent_chat.empty() || !b.parent_chat.empty()) {
            if (a.parent_chat != b.parent_chat)
                return a.parent_chat < b.parent_chat;
        }
        return false;
    });
}

std::vector<ChatEntry> nest_chat_entries(const std::vector<ChatEntry>& entries, bool prioritize_active) {
    std::vector<ChatEntry> nested;
    std::set<std::string> emitted;
    auto emit_children = [&](const std::string& parent) {
        std::vector<ChatEntry> children;
        for (const auto& child : entries) {
            if (child.parent_chat != parent || emitted.count(child.name))
                continue;
            children.push_back(child);
        }
        for (size_t i = 0; i < children.size(); ++i) {
            children[i].last_child = i + 1 == children.size();
            children[i].has_next_sibling = !children[i].last_child;
            nested.push_back(children[i]);
            emitted.insert(children[i].name);
        }
    };
    std::string active_root;
    for (const auto& entry : entries) {
        if (!entry.active)
            continue;
        active_root = entry.parent_chat.empty() ? entry.name : entry.parent_chat;
        break;
    }

    auto emit_parent = [&](const ChatEntry& entry) {
        if (!entry.parent_chat.empty() || emitted.count(entry.name))
            return;
        nested.push_back(entry);
        emitted.insert(entry.name);
        emit_children(entry.name);
    };

    if (prioritize_active && !active_root.empty()) {
        for (const auto& entry : entries) {
            if (entry.name == active_root) {
                emit_parent(entry);
                break;
            }
        }
    }

    for (const auto& entry : entries) {
        if (!entry.parent_chat.empty())
            continue;
        emit_parent(entry);
    }
    for (const auto& entry : entries) {
        if (emitted.count(entry.name))
            continue;
        nested.push_back(entry);
        emitted.insert(entry.name);
    }
    return nested;
}

static std::map<std::string, RunInfo> active_run_map() {
    std::map<std::string, RunInfo> active_runs;
    for (const auto& run : RunRegistry::instance().snapshot()) {
        auto it = active_runs.find(run.chat_name);
        if (it == active_runs.end() || run.started_at_ms < it->second.started_at_ms)
            active_runs[run.chat_name] = run;
    }
    return active_runs;
}

static json run_info_json(const RunInfo& info) {
    return {{"id", info.run_id},
            {"parent", info.parent_run_id.empty() ? json(nullptr) : json(info.parent_run_id)},
            {"source", info.source},
            {"label", info.label},
            {"status", info.status},
            {"input_prompt", info.input_prompt},
            {"input_options", info.input_options},
            {"started_at_ms", info.started_at_ms},
            {"updated_at_ms", info.updated_at_ms},
            {"cancellable", info.cancellable}};
}

static json value_source_json(const SessionValueExplanation& value) {
    return {{"value", value.value}, {"source", value.source}};
}

static json chat_entry_json(const ChatEntry& chat, const std::map<std::string, RunInfo>& active_runs, bool details = true) {
    json entry = {{"chat", chat.name},
                  {"name", chat.name},
                  {"display_name", chat.display_name},
                  {"title", display_chat_title(chat.display_name)},
                  {"saved", chat.saved},
                  {"transient", chat.transient},
                  {"active", chat.active},
                  {"hooks_paused", chat.hooks_paused},
                  {"pinned_at_ms", chat.pinned_at_ms},
                  {"has_hooks", chat.has_hooks},
                  {"kind", chat.kind.empty() ? "chat" : chat.kind},
                  {"parent_chat", chat.parent_chat.empty() ? json(nullptr) : json(chat.parent_chat)},
                  {"purpose", chat.purpose},
                  {"status", chat.status},
                  {"summary", chat.summary},
                  {"terminal", chat.terminal},
                  {"depth", chat.depth},
                  {"last_child", chat.last_child},
                  {"has_next_sibling", chat.has_next_sibling}};
    if (details) {
        const SessionExplanation explanation = explain_session(chat.name);
        entry.update({{"provider", explanation.provider.value},
                      {"model", explanation.model.value},
                      {"reasoning_effort", explanation.reasoning_effort.value},
                      {"workspace_root", explanation.workspace_root},
                      {"cwd", explanation.cwd},
                      {"cwd_updated_at_ms", explanation.cwd_updated_at_ms},
                      {"tools_count", explanation.tools_count},
                      {"sources",
                       {{"provider", value_source_json(explanation.provider)},
                        {"model", value_source_json(explanation.model)},
                        {"reasoning_effort", value_source_json(explanation.reasoning_effort)}}}});
    }
    if (!chat.agent.empty())
        entry["agent"] = chat.agent;
    if (!chat.description.empty())
        entry["description"] = chat.description;

    auto run = active_runs.find(chat.name);
    entry["run"] = run == active_runs.end() ? json(nullptr) : run_info_json(run->second);
    return entry;
}

static std::vector<ChatEntry> collect_chats(const std::string& active, bool nest = true) {
    std::vector<ChatEntry> out;
    std::set<std::string> seen;
    std::map<std::string, bool> default_hooks_by_cwd;
    append_saved_chat_entries(out, seen, active, default_hooks_by_cwd);
    append_live_chat_entries(out, seen, active, default_hooks_by_cwd);
    sort_chat_entries(out);
    return nest ? nest_chat_entries(out) : out;
}

std::vector<ChatEntry> chat_registry_snapshot() {
    return collect_chats(active_chat());
}

std::vector<ChatEntry> select_chats(const ChatSelection& options) {
    auto entries = collect_chats(options.current, false);
    std::map<std::string, SessionLocation> locations;
    auto location = [&](const std::string& name) -> const SessionLocation& {
        auto [it, added] = locations.try_emplace(name);
        if (added)
            it->second = session_location(name);
        return it->second;
    };
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const ChatEntry& entry) {
                                     if (!entry.saved)
                                         return options.saved_only;
                                     // A child is selected with its parent, even if its own cwd differs.
                                     return !options.project.empty() &&
                                            !session_belongs_to_project(
                                                location(entry.parent_chat.empty() ? entry.name : entry.parent_chat), options.project);
                                 }),
                  entries.end());
    if (options.recent_first) {
        std::map<std::string, size_t> rank;
        for (const auto& name : list_chats())
            rank.emplace(name, rank.size());
        auto order = [&](const std::string& name) {
            const auto it = rank.find(name);
            return it == rank.end() ? rank.size() : it->second;
        };
        std::stable_sort(entries.begin(), entries.end(), [&](const auto& a, const auto& b) {
            return order(a.name) < order(b.name);
        });
    }
    for (auto& entry : entries) {
        if (!entry.saved)
            continue;
        const auto& saved = location(entry.name);
        entry.directory_known = saved.known;
        entry.directory_available = saved.available;
    }
    return nest_chat_entries(entries, !options.recent_first);
}

json chat_selection_json(const ChatSelection& options, bool details) {
    json entries = json::array();
    const auto runs = active_run_map();
    for (const auto& chat : select_chats(options)) {
        auto row = chat_entry_json(chat, runs, details);
        if (chat.saved) {
            row["directory_known"] = chat.directory_known;
            row["directory_available"] = chat.directory_available;
        }
        entries.push_back(std::move(row));
    }
    return {{"chats", std::move(entries)}, {"project", options.project}};
}

json chat_registry_json() {
    json arr = json::array();
    auto active_runs = active_run_map();

    for (const auto& chat : chat_registry_snapshot())
        arr.push_back(chat_entry_json(chat, active_runs));
    return json{{"chats", arr}, {"runs", RunRegistry::instance().snapshot_json()["runs"]}};
}
