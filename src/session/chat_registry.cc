#include "session/chat_registry.hpp"
#include "config/agent_md.hpp"
#include "config/hooks.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/wsl_side.hpp"
#include "session/chat_title.hpp"
#include "session/session.hpp"
#include "session/session_explain.hpp"
#include "session/session_manager.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>

namespace {

struct ListingCache {
    std::map<std::pair<std::string, std::string>, std::string> resolved_cwds;
    std::map<std::string, bool> default_hooks_by_cwd;
    std::map<std::string, bool> dir_available;
    std::map<std::string, std::string> project_roots;
    std::map<std::string, SessionSummary> summaries;
    std::map<std::string, SessionLocation> locations;

    const SessionSummary& summary(const std::string& name) {
        auto [it, added] = summaries.try_emplace(name);
        if (added)
            it->second = load_session_summary(name);
        return it->second;
    }

    const std::string& resolved_cwd(const SessionSummary& s) {
        auto [it, added] = resolved_cwds.try_emplace({s.raw_cwd, s.workspace_root});
        if (added)
            it->second = resolve_session_cwd_string(s.raw_cwd, s.workspace_root);
        return it->second;
    }

    bool has_default_hooks(const std::string& cwd) {
        auto [it, added] = default_hooks_by_cwd.try_emplace(cwd, false);
        if (added) {
            const auto config = load_hooks(cwd);
            it->second = std::any_of(config.hooks.begin(), config.hooks.end(), [](const Hook& hook) {
                return hook.default_session;
            });
        }
        return it->second;
    }

    const SessionLocation& location(const std::string& name) {
        auto [it, added] = locations.try_emplace(name);
        if (!added)
            return it->second;
        const auto& s = summary(name);
        SessionLocation loc;
        std::filesystem::path cwd = s.raw_cwd;
        if (cwd.empty())
            return it->second = std::move(loc);
        if (cwd.is_relative() && !nebula::runtime::wsl::parse_folder(s.raw_cwd)) {
            const std::filesystem::path workspace = s.workspace_root;
            if (!workspace.is_absolute())
                return it->second = std::move(loc);
            cwd = workspace / cwd;
        }
        loc.cwd = cwd.lexically_normal().string();
        loc.project_root = s.project_root;
        if (loc.project_root.empty()) {
            auto [pit, padded] = project_roots.try_emplace(loc.cwd);
            if (padded)
                pit->second = discover_project_root(loc.cwd);
            loc.project_root = pit->second;
        }
        loc.known = true;
        auto [dit, dadded] = dir_available.try_emplace(loc.cwd, false);
        if (dadded) {
            std::error_code ec;
            dit->second = nebula::runtime::wsl::out_of_reach(loc.cwd) || std::filesystem::is_directory(loc.cwd, ec);
        }
        loc.available = dit->second;
        return it->second = std::move(loc);
    }
};

ChatEntry build_chat_entry(const std::string& name, bool saved, bool transient, const std::string& active, ListingCache& cache) {
    ChatEntry entry;
    entry.name = name;
    entry.display_name = transient ? "New chat" : name;
    entry.saved = saved;
    entry.transient = transient;
    entry.active = name == active;

    const auto& s = cache.summary(name);
    entry.hooks_paused = s.hooks_paused;
    entry.pinned_at_ms = s.pinned_at_ms;
    entry.unread = s.unread;

    if (!transient)
        entry.wsl = nebula::runtime::wsl::place(s.raw_cwd);
    // One that runs in WSL is only known here from its files.
    const std::optional<Session> live = entry.wsl.empty() ? SessionManager::instance().get(name) : std::nullopt;
    std::optional<AgentDef> agent;
    if (live && live->agent) {
        agent = live->agent;
        entry.agent = agent->name;
        entry.description = agent->description;
    } else if (!s.agent.empty()) {
        entry.agent = s.agent;
        agent = load_agent_file(s.agent, cache.resolved_cwd(s));
        if (agent && !agent->description.empty())
            entry.description = agent->description;
    } else if (!s.agent_md.empty()) {
        agent = parse_agent_md(s.agent_md);
    }

    const SessionMeta& meta = live ? live->meta : s.meta;
    entry.kind = meta.kind.empty() ? "chat" : meta.kind;
    entry.parent_chat = meta.parent_chat;
    entry.purpose = meta.purpose;
    entry.status = meta.status;
    entry.summary = meta.summary;
    if (!meta.display_name.empty())
        entry.display_name = meta.display_name;
    entry.terminal = meta.terminal;
    entry.depth = entry.parent_chat.empty() ? 0 : 1;

    if (agent) {
        entry.agent_icon = agent->icon;
        entry.agent_color = agent->color;
    }
    if (agent && agent->hooks)
        entry.has_hooks = !agent->hooks->empty();
    else
        entry.has_hooks = cache.has_default_hooks(cache.resolved_cwd(s));
    return entry;
}

} // namespace

static void append_saved_chat_entries(std::vector<ChatEntry>& out, std::set<std::string>& seen,
                                      const std::vector<std::string>& saved_names, const std::string& active, ListingCache& cache) {
    for (const auto& name : saved_names) {
        out.push_back(build_chat_entry(name, true, false, active, cache));
        seen.insert(name);
    }
}

static void append_live_chat_entries(std::vector<ChatEntry>& out, std::set<std::string>& seen, const std::string& active,
                                     ListingCache& cache) {
    for (const auto& name : SessionManager::instance().list()) {
        if (seen.count(name))
            continue;
        const bool transient = is_transient_chat(name);
        if (transient && name != active)
            continue;
        out.insert(out.begin(), build_chat_entry(name, chat_exists(name), transient, active, cache));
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

static json chat_entry_json(const ChatEntry& chat, const std::map<std::string, RunInfo>& active_runs, bool details = true,
                            SessionExplainBatch* explain_batch = nullptr) {
    json entry = {{"chat", chat.name},
                  {"name", chat.name},
                  {"display_name", chat.display_name},
                  {"title", display_chat_title(chat.display_name)},
                  {"saved", chat.saved},
                  {"transient", chat.transient},
                  {"active", chat.active},
                  {"hooks_paused", chat.hooks_paused},
                  {"pinned_at_ms", chat.pinned_at_ms},
                  {"unread", chat.unread},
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
        const SessionExplanation explanation = explain_session(chat.name, true, explain_batch);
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
    if (!chat.wsl.empty())
        entry["wsl"] = chat.wsl;
    if (!chat.agent_icon.empty())
        entry["agent_icon"] = chat.agent_icon;
    if (!chat.agent_color.empty())
        entry["agent_color"] = chat.agent_color;
    if (!chat.description.empty())
        entry["description"] = chat.description;

    auto run = active_runs.find(chat.name);
    entry["run"] = run == active_runs.end() ? json(nullptr) : run_info_json(run->second);
    return entry;
}

static std::vector<ChatEntry> collect_chats(const std::string& active, const std::vector<std::string>& saved_names,
                                            ListingCache& cache, bool nest = true) {
    std::vector<ChatEntry> out;
    out.reserve(saved_names.size() + 4);
    std::set<std::string> seen;
    append_saved_chat_entries(out, seen, saved_names, active, cache);
    append_live_chat_entries(out, seen, active, cache);
    sort_chat_entries(out);
    return nest ? nest_chat_entries(out) : out;
}

std::vector<ChatEntry> chat_registry_snapshot() {
    ListingCache cache;
    return collect_chats(active_chat(), list_chats(), cache);
}

std::vector<ChatEntry> select_chats(const ChatSelection& options) {
    ListingCache cache;
    const auto saved_names = list_chats();
    auto entries = collect_chats(options.current, saved_names, cache, false);
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const ChatEntry& entry) {
                                     if (!entry.saved)
                                         return options.saved_only;
                                     // A child is selected with its parent, even if its own cwd differs.
                                     return !options.project.empty() &&
                                            !session_belongs_to_project(
                                                cache.location(entry.parent_chat.empty() ? entry.name : entry.parent_chat),
                                                options.project);
                                 }),
                  entries.end());
    if (options.recent_first) {
        std::map<std::string, size_t> rank;
        for (const auto& name : saved_names)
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
        const auto& saved = cache.location(entry.name);
        entry.directory_known = saved.known;
        entry.directory_available = saved.available;
    }
    return nest_chat_entries(entries, !options.recent_first);
}

json chat_selection_json(const ChatSelection& options, bool details) {
    json entries = json::array();
    const auto runs = active_run_map();
    auto explain_batch = details ? make_session_explain_batch() : nullptr;
    for (const auto& chat : select_chats(options)) {
        auto row = chat_entry_json(chat, runs, details, explain_batch.get());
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
    auto explain_batch = make_session_explain_batch();

    for (const auto& chat : chat_registry_snapshot())
        arr.push_back(chat_entry_json(chat, active_runs, true, explain_batch.get()));
    return json{{"chats", arr}, {"runs", RunRegistry::instance().snapshot_json()["runs"]}};
}
