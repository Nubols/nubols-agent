#include "session/session_manager.hpp"
#include "agent/prompt.hpp"
#include "agent/subagent.hpp"
#include "config/config.hpp"
#include "config/mcp.hpp"
#include "config/rules.hpp"
#include "config/skills.hpp"
#include "remote/model_catalog.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/tool_catalog.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/hook_order.hpp"
#include "runtime/execution/run_registry.hpp"
#include "session/session.hpp"
#include "tools/registry.hpp"
#include "util/allocator.hpp"

#include <algorithm>
#include <filesystem>
#include <unordered_set>

SecurityMode default_security_mode() {
    const auto profile = load_default_agent_file();
    return profile && profile->security_mode ? *profile->security_mode : SecurityMode::Default;
}

// ── Session ───────────────────────────────────────────────────────────────────

static std::vector<std::string> json_string_vector(const json& value) {
    std::vector<std::string> out;
    if (!value.is_array())
        return out;
    for (auto& item : value)
        if (item.is_string())
            out.push_back(item.get<std::string>());
    return out;
}

static bool session_mcp_enabled(const Session& sess, const std::string& name) {
    if (sess.security_mode == SecurityMode::Sandbox) {
        auto catalog = mcp_catalog(sess.cwd);
        auto entry = catalog.find(name);
        if (entry != catalog.end() && entry->second.config.contains("command"))
            return false;
    }
    if (sess.selected_mcps)
        return std::find(sess.selected_mcps->begin(), sess.selected_mcps->end(), name) != sess.selected_mcps->end();
    if (sess.agent) {
        if (sess.default_profile && !sess.agent->mcp)
            return !is_mcp_server_excluded_by_default(name, sess.cwd);
        if (!sess.agent->mcp)
            return false;
        return std::find(sess.agent->mcp->begin(), sess.agent->mcp->end(), name) != sess.agent->mcp->end();
    }
    return !is_mcp_server_excluded_by_default(name, sess.cwd);
}

std::vector<std::string> enabled_mcp_servers(const Session& session) {
    std::vector<std::string> names;
    for (const auto& [name, _] : mcp_catalog(session.cwd))
        if (session_mcp_enabled(session, name))
            names.push_back(name);
    return names;
}

bool default_profile_offers(const std::string& tool, const nebula::Json& config) {
    if (tool == "update_subagent" || ToolRegistry::instance().requires_explicit_enable(tool))
        return false;
    // Subagents multiply token use, and send_message wakes other sessions, so
    // each group is off unless its setting is on.
    if (tool == "create_subagent" || tool == "list_subagents" || tool == "control_subagent")
        return config.value("subagents_enabled", false);
    if (tool == "send_message" || tool == "list_sessions")
        return config.value("send_message_enabled", false);
    return true;
}

std::string Session::check_permission(const std::string& tool_name) const {
    if (agent) {
        const auto it = agent->permissions.find(tool_name);
        if (it != agent->permissions.end() && it->second == "deny")
            return "deny";
    }
    if (security_mode == SecurityMode::Full)
        return "allow";
    if (!agent || (default_profile && agent->permissions.empty()))
        return "";
    auto it = agent->permissions.find(tool_name);
    return it == agent->permissions.end() ? "" : it->second;
}

// The Default agent's model uses config.json's provider/url endpoint when one
// is set (custom endpoints such as Ollama); named agents route by model id.
static std::string inherited_default_model(const Session& session) {
    if (const char* env = std::getenv("NUBOLS_MODEL"); env && *env)
        return env;
    return session.default_profile && session.agent && session.agent->model ? *session.agent->model : config_get_model();
}

std::string Session::effective_provider() const {
    if (provider.empty() && model.empty() && agent && agent->model && !default_profile)
        return resolve_runtime_model(*agent->model).provider;
    if (provider.empty() && model.empty()) {
        // A default model with no configured provider takes the provider its
        // id names ("opencode-go/...").
        const auto default_model = inherited_default_model(*this);
        if (load_config().value("provider", "").empty() && !default_model.empty())
            if (const auto route = resolve_runtime_model(default_model); !route.provider.empty())
                return route.provider;
    }
    const auto configured = provider.empty() ? load_config().value("provider", "") : provider;
    return configured == "codex" ? "openai-chatgpt" : configured;
}

std::string Session::effective_url() const {
    if (effective_provider() == "openai-chatgpt")
        return "https://api.openai.com/v1/responses";
    if (url.empty() && model.empty() && agent && agent->model && !default_profile)
        return resolve_runtime_model(*agent->model).url;
    if (url.empty() && model.empty()) {
        const auto cfg = load_config();
        const auto default_model = inherited_default_model(*this);
        if (cfg.value("provider", "").empty() && cfg.value("url", "").empty() && !default_model.empty())
            if (const auto route = resolve_runtime_model(default_model); !route.url.empty())
                return route.url;
    }
    return url.empty() ? config_get_url() : url;
}

std::string Session::effective_model() const {
    std::string resolved = !model.empty()                                ? model
                           : (agent && agent->model && !default_profile) ? *agent->model
                                                                         : inherited_default_model(*this);
    const auto provider = effective_provider();
    if (provider == "openai-chatgpt" && resolved.rfind("codex/", 0) == 0)
        resolved.erase(0, 6);
    const std::string prefix = provider + "/";
    if (!prefix.empty() && resolved.rfind(prefix, 0) == 0)
        resolved = resolved.substr(prefix.size());
    return resolved;
}

std::string Session::effective_reasoning_effort() const {
    if (!reasoning_effort.empty())
        return reasoning_effort;
    if (agent && agent->reasoning_effort)
        return *agent->reasoning_effort;
    const auto profile = nebula::runtime::capabilities(cwd)->default_agent;
    return profile && profile->reasoning_effort ? *profile->reasoning_effort : "medium";
}

std::string Session::effective_system_prompt(std::vector<nebula::runtime::CapabilityRule>* resolved_rules) const {
    std::string prompt;
    for (const auto& part : system_prompt_parts(resolved_rules))
        prompt += part.separator + part.text;
    return prompt;
}

std::vector<SystemPromptPart> Session::system_prompt_parts(std::vector<nebula::runtime::CapabilityRule>* resolved_rules) const {
    const bool own_instructions = agent && !agent->base_instructions;
    std::vector<SystemPromptPart> parts;
    parts.push_back(
        {"instructions", own_instructions ? agent->name : "Nubols", own_instructions ? agent->source_file : "", "",
         build_hard_prompt(own_instructions ? std::optional<std::string>{agent->prompt} : std::nullopt, effective_model())});
    const auto working_directory = load_session_cwd(chat_name);
    std::string hard =
        "## Working directory\n\nThis session's current working directory is " + working_directory +
        ". Resolve relative file paths and commands here. The application's storage directory is not the session project.";

    if (security_mode == SecurityMode::Sandbox) {
        hard += "\n\n## Security mode\n\nSandbox mode is active. You may read files anywhere, "
                "but filesystem writes are restricted to the workspace: `" +
                workspace_root + "`. Do not attempt to bypass this boundary.";
    } else if (security_mode == SecurityMode::Full) {
        hard += "\n\n## Security mode\n\nFull access mode is active. Tool permission prompts "
                "are disabled and filesystem access is unrestricted.";
    } else {
        hard += "\n\n## Security mode\n\nDefault mode is active. Agent-configured tool "
                "permissions and command approvals apply; filesystem access is otherwise unrestricted.";
    }

    parts.push_back({"session", "Session", "", "\n\n", std::move(hard)});

    std::string skills_section, mcp_section;
    // Skills section rules:
    //   no agent (default session) → all skills
    //   agent, no skills filter    → no skills  (must opt in)
    //   agent, skills: [list]      → listed skills only
    {
        const auto skill_map = all_skills(cwd);
        std::string section;
        auto emit = [&](const std::string& name, const SkillDef& s) {
            if (section.empty())
                section = "## Available Skills\n\nUse the `load_skill` tool to activate a skill by name.\n\n";
            section += "- **" + name + "**: " + s.description + "\n";
        };

        if (selected_skills) {
            for (auto& name : *selected_skills) {
                auto it = skill_map.find(name);
                if (it != skill_map.end())
                    emit(name, it->second);
            }
        } else if (!agent || (default_profile && !agent->skills)) {
            for (auto& [name, s] : skill_map)
                emit(name, s);
        } else if (agent->skills) {
            for (auto& name : *agent->skills) {
                auto it = skill_map.find(name);
                if (it != skill_map.end())
                    emit(name, it->second);
            }
        }

        skills_section = std::move(section);
    }

    // MCP servers section (on-demand via load_mcp):
    //   no agent (default session) → all catalog MCPs
    //   agent, no mcp filter        → no MCPs
    //   agent, mcp: [list]          → listed MCPs only
    {
        auto catalog = mcp_catalog(cwd);
        std::string section;
        auto emit = [&](const std::string& name, const McpCatalogEntry& entry) {
            if (section.empty())
                section = "## Available MCP Servers\n\n"
                          "Use the `load_mcp` tool to connect and enable an MCP server's tools.\n\n";
            section += "- **" + name + "**: " + entry.description;
            if (std::find(loaded_mcps.begin(), loaded_mcps.end(), name) != loaded_mcps.end())
                section += " _(loaded)_";
            section += "\n";
        };

        if (selected_mcps) {
            for (auto& name : *selected_mcps) {
                auto it = catalog.find(name);
                if (it != catalog.end())
                    emit(name, it->second);
            }
        } else if (!agent || (default_profile && !agent->mcp)) {
            for (auto& [name, entry] : catalog)
                if (!entry.excluded_by_default)
                    emit(name, entry);
        } else if (agent->mcp) {
            for (auto& name : *agent->mcp) {
                auto it = catalog.find(name);
                if (it != catalog.end())
                    emit(name, it->second);
            }
        }

        mcp_section = std::move(section);
    }

    const auto fixed = parts.size();
    const auto add = [&](std::string kind, std::string name, std::string path, const char* separator, std::string text) {
        parts.push_back(
            {std::move(kind), std::move(name), std::move(path), parts.size() == fixed ? "\n---\n\n" : separator, std::move(text)});
    };
    if (!mcp_section.empty())
        add("mcps", "MCP servers", "", "\n\n", std::move(mcp_section));
    if (!skills_section.empty())
        add("skills", "Skills", "", "\n\n", std::move(skills_section));
    auto rules = nebula::runtime::effective_rules(*this);
    for (std::size_t i = 0; i < rules.size(); ++i)
        add(rules[i].source.kind == "agents" ? "agent" : rules[i].source.kind, rules[i].source.name, rules[i].source.path,
            i == 0 ? "\n\n" : "\n\n---\n\n", nebula::runtime::render_rules({rules[i]}));
    if (resolved_rules)
        *resolved_rules = std::move(rules);
    return parts;
}

json Session::effective_tools_json() const {
    // A catalog reload invalidates changed MCP generations. Re-establish them
    // lazily when a session next resolves its tools; unchanged generations are
    // a cheap synchronized lookup inside ensure_mcp_server().
    for (const auto& name : loaded_mcps)
        (void)ensure_mcp_server(name, cwd);

    json all = nebula::runtime::available_tools_json(cwd);

    // Agent session: include only what is explicitly enabled.
    //   Native tools:  permission must be "allow" or "ask" in the tools/permission map.
    //                  If the map is absent, no native tools are included.
    //   MCP tools:     server must be listed in agent->mcp.
    //                  If mcp is absent, no MCP tools are included.
    //   load_skill:    auto-included when agent->skills is non-empty (no tools entry needed).
    json filtered = json::array();
    const bool unrestricted = !agent || (default_profile && agent->permissions.empty());
    const auto config = load_config();
    for (auto& tool : all) {
        std::string name = tool.value("name", "");
        bool is_mcp = name.size() >= 5 && name.substr(0, 4) == "mcp:";

        if (!is_mcp && ToolRegistry::instance().requires_explicit_enable(name)) {
            if (!agent)
                continue;
            const auto permission = agent->permissions.find(name);
            if (permission == agent->permissions.end() || (permission->second != "allow" && permission->second != "ask"))
                continue;
        }

        if (unrestricted && !is_mcp && name != "update_subagent" && !default_profile_offers(name, config))
            continue;

        if (name == "update_subagent") {
            if (meta.kind == "subagent")
                filtered.push_back(tool);
            continue;
        }
        // send_message and list_sessions come together: the setting turns on
        // both, and an agent that lists one gets the other.
        if (name == "send_message" || name == "list_sessions") {
            if (meta.kind == "subagent")
                continue;
            if (!unrestricted) {
                auto permission = agent->permissions.find(name);
                if (permission == agent->permissions.end())
                    permission = agent->permissions.find(name == "list_sessions" ? "send_message" : "list_sessions");
                if (permission == agent->permissions.end() || permission->second == "deny")
                    continue;
                filtered.push_back(tool);
                continue;
            }
        }
        if (name == "create_subagent" || name == "list_subagents" || name == "control_subagent") {
            if (meta.kind == "subagent")
                continue;
        }

        if (is_mcp) {
            std::string after = name.substr(4);
            std::string server = after.substr(0, after.find('/'));
            if (security_mode == SecurityMode::Sandbox) {
                auto catalog = mcp_catalog(cwd);
                auto entry = catalog.find(server);
                if (entry != catalog.end() && entry->second.config.contains("command"))
                    continue;
            }
            if (std::find(loaded_mcps.begin(), loaded_mcps.end(), server) == loaded_mcps.end())
                continue;
            if (selected_mcps) {
                if (std::find(selected_mcps->begin(), selected_mcps->end(), server) == selected_mcps->end())
                    continue;
            } else if (agent && !(default_profile && !agent->mcp)) {
                if (!agent->mcp)
                    continue;
                if (std::find(agent->mcp->begin(), agent->mcp->end(), server) == agent->mcp->end())
                    continue;
            }
        } else if (name == "load_skill") {
            if (selected_skills) {
                if (selected_skills->empty())
                    continue;
            } else if (agent && !default_profile && (!agent->skills || agent->skills->empty())) {
                continue;
            }
        } else if (name == "load_mcp") {
            if (selected_mcps) {
                if (selected_mcps->empty())
                    continue;
            } else if (agent && !default_profile && (!agent->mcp || agent->mcp->empty())) {
                continue;
            } else if (!agent && mcp_catalog(cwd).empty()) {
                continue;
            }
        } else {
            if (!agent || (default_profile && agent->permissions.empty())) {
                filtered.push_back(tool);
                continue;
            }
            auto it = agent->permissions.find(name);
            if (it == agent->permissions.end())
                continue; // not listed → excluded
            if (it->second == "deny")
                continue; // explicitly denied
        }
        filtered.push_back(tool);
    }
    return filtered;
}

// ── SessionManager ────────────────────────────────────────────────────────────

SessionManager& SessionManager::instance() {
    static SessionManager inst;
    return inst;
}

Session SessionManager::get_or_create(const std::string& chat_name, std::optional<AgentDef> agent, bool warm_mcps_async) {
    if (auto existing = get(chat_name))
        return *existing;

    std::lock_guard<std::mutex> create_lock(create_mtx_);
    if (auto existing = get(chat_name))
        return *existing;

    if (!is_transient_chat(chat_name)) {
        std::lock_guard<std::mutex> settings_lock(settings_mtx_);
        observed_settings_[chat_name] = load_session_settings_snapshot(chat_name);
    }
    Session session;
    session.chat_name = chat_name;
    session.agent = std::move(agent);
    json runtime = load_session_runtime(chat_name);
    session.provider = runtime.value("provider", "");
    session.url = runtime.value("url", "");
    session.model = runtime.value("model", "");
    // Older web clients could persist the API sentinel as a literal model.
    // Recover those sessions as inherited defaults without requiring deletion.
    if (session.model == "default") {
        session.provider.clear();
        session.url.clear();
        session.model.clear();
    }
    session.reasoning_effort = runtime.value("reasoning_effort", "");
    if (runtime.contains("auto_compact"))
        session.auto_compact = runtime["auto_compact"].get<bool>();
    if (runtime.contains("conversation_screen"))
        session.conversation_screen = runtime["conversation_screen"].get<bool>();
    if (runtime.contains("scroll_chat_on_turn_end"))
        session.scroll_chat_on_turn_end = runtime["scroll_chat_on_turn_end"].get<bool>();
    if (runtime.contains("token_budget_enabled"))
        session.token_budget_enabled = runtime["token_budget_enabled"].get<bool>();
    if (runtime.contains("token_budget_tokens"))
        session.token_budget_tokens = runtime["token_budget_tokens"].get<long long>();
    if (runtime.contains("auto_compact_tokens"))
        session.auto_compact_tokens = runtime["auto_compact_tokens"].get<long long>();
    const auto chosen_security = load_session_security_mode(chat_name);
    session.security_mode = chosen_security.value_or(SecurityMode::Default);
    session.inherited_security = !chosen_security;
    session.workspace_root = nebula_workspace_root();
    session.cwd = load_session_cwd(chat_name);
    session.cwd_updated_at_ms = load_session_cwd_updated_at_ms(chat_name);
    if (!session.agent) {
        const auto [saved_name, saved_md] = load_session_agent(chat_name);
        if (!saved_name.empty()) {
            session.agent = load_agent_file(saved_name, session.cwd);
            session.default_profile = !session.agent; // its file was deleted
        } else if (!saved_md.empty())
            session.agent = parse_agent_md(saved_md);
        else
            session.default_profile = true;
        if (session.default_profile)
            session.agent = nebula::runtime::capabilities(session.cwd)->default_agent;
    }
    if (session.inherited_security)
        session.security_mode =
            session.agent ? session.agent->security_mode.value_or(default_security_mode()) : default_security_mode();
    json filters = load_session_filters(chat_name);
    if (filters.contains("skills"))
        session.selected_skills = json_string_vector(filters["skills"]);
    if (filters.contains("mcps"))
        session.selected_mcps = json_string_vector(filters["mcps"]);
    session.loaded_mcps = load_session_loaded_mcps(chat_name);
    session.loaded_mcps.erase(std::remove_if(session.loaded_mcps.begin(), session.loaded_mcps.end(),
                                             [&](const std::string& mcp_name) {
                                                 return !session_mcp_enabled(session, mcp_name);
                                             }),
                              session.loaded_mcps.end());
    for (const auto& mcp_name : enabled_mcp_servers(session)) {
        if (std::find(session.loaded_mcps.begin(), session.loaded_mcps.end(), mcp_name) == session.loaded_mcps.end())
            session.loaded_mcps.push_back(mcp_name);
    }
    if (!warm_mcps_async) {
        for (const auto& mcp_name : session.loaded_mcps)
            ensure_mcp_server(mcp_name, session.cwd);
    }
    session.meta = load_session_meta(chat_name);

    Session result;
    bool check_eviction = false;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        auto [it, inserted] = sessions_.emplace(chat_name, session);
        last_access_seq_[chat_name] = ++access_seq_;
        check_eviction = inserted && sessions_.size() > kMaxIdleSessions;
        result = it->second;
    }
    if (check_eviction)
        evict_idle_sessions(chat_name);
    return result;
}

void SessionManager::evict_idle_sessions(const std::string& keep_chat) {
    const std::string active = active_chat();
    std::unordered_set<std::string> busy;
    for (const auto& run : RunRegistry::instance().snapshot())
        busy.insert(run.chat_name);

    size_t evicted = 0;
    {
        std::lock_guard<std::mutex> settings_lock(settings_mtx_);
        std::lock_guard<std::mutex> lock(mtx_);
        if (sessions_.size() <= kMaxIdleSessions)
            return;

        std::unordered_set<std::string> parents;
        for (const auto& [name, s] : sessions_) {
            if (!s.meta.parent_chat.empty())
                parents.insert(s.meta.parent_chat);
        }

        std::vector<std::pair<uint64_t, std::string>> candidates;
        for (const auto& [name, s] : sessions_) {
            if (name == keep_chat || name == active || is_transient_chat(name))
                continue;
            if (busy.count(name) || parents.count(name) || event_buses_.count(name))
                continue;
            if (s.agent && s.agent->hooks && !s.agent->hooks->empty())
                continue;
            const auto seq_it = last_access_seq_.find(name);
            candidates.push_back({seq_it == last_access_seq_.end() ? 0 : seq_it->second, name});
        }
        if (candidates.empty())
            return;

        std::sort(candidates.begin(), candidates.end());
        const size_t excess = sessions_.size() - kMaxIdleSessions;
        const size_t to_evict = std::min(excess, candidates.size());
        for (size_t i = 0; i < to_evict; ++i) {
            const auto& name = candidates[i].second;
            sessions_.erase(name);
            last_access_seq_.erase(name);
            observed_settings_.erase(name);
            ++evicted;
        }
    }
    if (evicted > 0)
        nebula::trim_process_memory();
}

void SessionManager::refresh_persisted_settings(const std::string& chat_name) const {
    if (is_transient_chat(chat_name))
        return;
    // No disk operations while holding the live-session lock.
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (!sessions_.count(chat_name))
            return;
    }
    std::lock_guard<std::mutex> settings_lock(settings_mtx_);
    auto previous = observed_settings_.find(chat_name);
    const auto identity = session_settings_revision(chat_name);
    if (previous != observed_settings_.end() && previous->second.revision == identity)
        return;
    auto fresh = load_session_settings_snapshot(chat_name);
    if (previous == observed_settings_.end()) {
        observed_settings_[chat_name] = std::move(fresh);
        return;
    }
    Session original;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        const auto found = sessions_.find(chat_name);
        if (found == sessions_.end())
            return;
        original = found->second;
    }
    const auto& values = fresh.values;
    auto changed = [&](const char* key) {
        return previous->second.values.value(key, json()) != values.value(key, json());
    };
    Session candidate = original;
    for (const auto& item :
         std::vector<std::pair<const char*, std::string Session::*>>{{"provider", &Session::provider},
                                                                     {"url", &Session::url},
                                                                     {"model", &Session::model},
                                                                     {"reasoning_effort", &Session::reasoning_effort}})
        if (changed(item.first))
            candidate.*item.second = values.value(item.first, "");
    if (candidate.model == "default") {
        candidate.model.clear();
        candidate.provider.clear();
        candidate.url.clear();
    }
    auto boolean = [&](const char* key, std::optional<bool>& field) {
        if (changed(key))
            field = values.contains(key) ? std::optional<bool>(values.at(key).get<bool>()) : std::nullopt;
    };
    boolean("auto_compact", candidate.auto_compact);
    boolean("conversation_screen", candidate.conversation_screen);
    boolean("scroll_chat_on_turn_end", candidate.scroll_chat_on_turn_end);
    boolean("token_budget_enabled", candidate.token_budget_enabled);
    auto numeric = [&](const char* key, std::optional<long long>& field) {
        if (changed(key))
            field = values.contains(key) ? std::optional<long long>(values.at(key).get<long long>()) : std::nullopt;
    };
    numeric("token_budget_tokens", candidate.token_budget_tokens);
    numeric("auto_compact_tokens", candidate.auto_compact_tokens);
    if (changed("skills"))
        candidate.selected_skills = values.contains("skills")
                                        ? std::optional<std::vector<std::string>>(json_string_vector(values.at("skills")))
                                        : std::nullopt;
    if (changed("mcps"))
        candidate.selected_mcps =
            values.contains("mcps") ? std::optional<std::vector<std::string>>(json_string_vector(values.at("mcps"))) : std::nullopt;
    if (changed("loaded_mcps"))
        candidate.loaded_mcps =
            values.contains("loaded_mcps") ? json_string_vector(values.at("loaded_mcps")) : std::vector<std::string>{};
    if (changed("cwd") || changed("workspace_root")) {
        auto cwd = std::filesystem::path(values.value("cwd", "."));
        if (cwd.is_relative())
            cwd = std::filesystem::path(values.value("workspace_root", nebula_workspace_root())) / cwd;
        candidate.cwd = std::filesystem::is_directory(cwd) ? cwd.lexically_normal().string() : nebula_workspace_root();
        candidate.rule_directories.clear();
    }
    if (changed("cwd_updated_at_ms"))
        candidate.cwd_updated_at_ms = values.value("cwd_updated_at_ms", 0LL);
    const bool agent_changed = changed("agent") || changed("agent_md");
    if (agent_changed) {
        const auto name = values.value("agent", "");
        const auto markdown = values.value("agent_md", "");
        candidate.agent = !name.empty()       ? load_agent_file(name, candidate.cwd)
                          : !markdown.empty() ? std::optional<AgentDef>{parse_agent_md(markdown)}
                                              : std::nullopt;
        candidate.default_profile = !candidate.agent; // none chosen, or its file was deleted
        if (candidate.default_profile)
            candidate.agent = nebula::runtime::capabilities(candidate.cwd)->default_agent;
    }
    if (changed("security_mode")) {
        const auto security = parse_security_mode(values.value("security_mode", "default"));
        if (!security)
            throw std::runtime_error("Invalid saved security mode");
        candidate.inherited_security = !values.contains("security_mode");
        candidate.security_mode = *security;
    }
    if ((changed("security_mode") || agent_changed) && candidate.inherited_security)
        candidate.security_mode =
            candidate.agent ? candidate.agent->security_mode.value_or(default_security_mode()) : default_security_mode();
    {
        std::lock_guard<std::mutex> lock(mtx_);
        auto live = sessions_.find(chat_name);
        if (live == sessions_.end()) {
            observed_settings_.erase(chat_name);
            return;
        }
        // Respect mutations that happened while the fresh settings were loading.
        auto merge = [&](auto Session::*field) {
            if (live->second.*field == original.*field)
                live->second.*field = candidate.*field;
        };
        if (live->second.provider == original.provider && live->second.url == original.url && live->second.model == original.model) {
            live->second.provider = candidate.provider;
            live->second.url = candidate.url;
            live->second.model = candidate.model;
        }
        merge(&Session::reasoning_effort);
        merge(&Session::auto_compact);
        merge(&Session::conversation_screen);
        merge(&Session::scroll_chat_on_turn_end);
        merge(&Session::token_budget_enabled);
        merge(&Session::token_budget_tokens);
        merge(&Session::auto_compact_tokens);
        merge(&Session::selected_skills);
        merge(&Session::selected_mcps);
        merge(&Session::loaded_mcps);
        if (live->second.cwd == original.cwd) {
            merge(&Session::cwd);
            merge(&Session::cwd_updated_at_ms);
            if (candidate.cwd != original.cwd)
                live->second.rule_directories.clear();
        }
        const auto same_agent = [](const auto& a, const auto& b) {
            return (!a && !b) || (a && b && serialize_agent_md(*a) == serialize_agent_md(*b) && a->name == b->name &&
                                  a->source_revision == b->source_revision);
        };
        const bool profile_unchanged =
            live->second.default_profile == original.default_profile && same_agent(live->second.agent, original.agent);
        if (agent_changed && profile_unchanged) {
            live->second.agent = candidate.agent;
            live->second.default_profile = candidate.default_profile;
        }
        if (!agent_changed || profile_unchanged) {
            merge(&Session::inherited_security);
            merge(&Session::security_mode);
        }
    }
    previous->second = std::move(fresh);
}

std::optional<Session> SessionManager::get(const std::string& chat_name) const {
    refresh_persisted_settings(chat_name);
    Session session;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        auto it = sessions_.find(chat_name);
        if (it == sessions_.end())
            return std::nullopt;
        last_access_seq_[chat_name] = ++access_seq_;
        session = it->second;
    }
    // Resolve after releasing the session lock. Every caller receives one coherent
    // profile snapshot; inline profiles are never overwritten by file discovery.
    if (session.default_profile || (session.agent && !session.agent->source_file.empty())) {
        const auto original_agent = session.agent;
        const auto catalog = nebula::runtime::capabilities(session.cwd);
        if (session.default_profile) {
            if (catalog->default_agent || !session.agent || !session.agent->source_file.empty())
                session.agent = catalog->default_agent;
        } else {
            auto found = catalog->agents.find(session.agent->name);
            // Retain a selected profile if removed/malformed rather than silently
            // broadening its permissions. Its provenance remains the actual source.
            if (found != catalog->agents.end())
                session.agent = found->second;
        }
        if (session.inherited_security)
            session.security_mode =
                session.agent ? session.agent->security_mode.value_or(default_security_mode()) : default_security_mode();
        // Cache the last resolved profile for deletion/error fallback. Update only
        // if no concurrent switch, cwd change, or newer resolution intervened.
        auto same_profile = [](const std::optional<AgentDef>& a, const std::optional<AgentDef>& b) {
            return (!a && !b) ||
                   (a && b && a->name == b->name && a->source_file == b->source_file && a->source_revision == b->source_revision);
        };
        if (!same_profile(original_agent, session.agent)) {
            std::lock_guard<std::mutex> lock(mtx_);
            auto live = sessions_.find(chat_name);
            if (live != sessions_.end() && live->second.cwd == session.cwd &&
                live->second.default_profile == session.default_profile && same_profile(live->second.agent, original_agent)) {
                live->second.agent = session.agent;
                if (live->second.inherited_security)
                    live->second.security_mode = session.security_mode;
            }
        }
    }
    if (session.inherited_security)
        session.security_mode =
            session.agent ? session.agent->security_mode.value_or(default_security_mode()) : default_security_mode();
    return session;
}

bool SessionManager::update(const std::string& chat_name, const std::function<void(Session&)>& mutate) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = sessions_.find(chat_name);
    if (it == sessions_.end())
        return false;
    mutate(it->second);
    return true;
}

void SessionManager::set_agent(const std::string& chat_name, AgentDef def) {
    refresh_persisted_settings(chat_name);
    const bool inherits_security = !load_session_security_mode(chat_name);
    const auto inherited_mode = def.security_mode.value_or(default_security_mode());
    std::lock_guard<std::mutex> lock(mtx_);
    sessions_[chat_name].chat_name = chat_name;
    sessions_[chat_name].default_profile = false;
    sessions_[chat_name].inherited_security = inherits_security;
    if (inherits_security)
        sessions_[chat_name].security_mode = inherited_mode;
    sessions_[chat_name].agent = std::move(def);
}

void SessionManager::refresh_agent_profile(const std::string& name, const AgentDef& def, bool default_profile) {
    const auto inherited_mode = def.security_mode.value_or(default_security_mode());
    std::unordered_set<std::string> inherited_security;
    for (const auto& chat_name : list()) {
        if (!load_session_security_mode(chat_name))
            inherited_security.insert(chat_name);
    }

    std::lock_guard<std::mutex> lock(mtx_);
    for (auto& [chat_name, session] : sessions_) {
        const bool matches = default_profile ? (session.default_profile || !session.agent)
                                             : (!session.default_profile && session.agent && session.agent->name == name);
        if (!matches)
            continue;

        session.agent = def;
        session.default_profile = default_profile;
        session.inherited_security = inherited_security.count(chat_name) != 0;
        if (inherited_security.find(chat_name) != inherited_security.end())
            session.security_mode = inherited_mode;
    }
}

void SessionManager::set_runtime(const std::string& chat_name, const std::string& provider, const std::string& url,
                                 const std::string& model, const std::string& reasoning_effort) {
    refresh_persisted_settings(chat_name);
    std::lock_guard<std::mutex> lock(mtx_);
    sessions_[chat_name].chat_name = chat_name;
    sessions_[chat_name].provider = provider;
    sessions_[chat_name].url = url;
    sessions_[chat_name].model = model;
    sessions_[chat_name].reasoning_effort = reasoning_effort;
}

std::optional<SecurityMode> SessionManager::set_security_mode(const std::string& chat_name, SecurityMode mode) {
    refresh_persisted_settings(chat_name);
    const auto inherited_mode = default_security_mode();
    std::lock_guard<std::mutex> lock(mtx_);
    Session& session = sessions_[chat_name];
    session.chat_name = chat_name;
    // Default is what an agent without a mode has: with one of those there is nothing to keep.
    session.inherited_security = mode == SecurityMode::Default &&
                                 (session.agent ? session.agent->security_mode.value_or(inherited_mode) : inherited_mode) == mode;
    session.security_mode = mode;
    if (session.workspace_root.empty())
        session.workspace_root = nebula_workspace_root();
    return session.inherited_security ? std::nullopt : std::optional{mode};
}

void SessionManager::set_cwd(const std::string& chat_name, const std::string& cwd) {
    refresh_persisted_settings(chat_name);
    std::lock_guard<std::mutex> lock(mtx_);
    sessions_[chat_name].chat_name = chat_name;
    if (sessions_[chat_name].cwd != cwd)
        sessions_[chat_name].rule_directories.clear();
    sessions_[chat_name].cwd = cwd;
    sessions_[chat_name].cwd_updated_at_ms = load_session_cwd_updated_at_ms(chat_name);
    if (sessions_[chat_name].workspace_root.empty())
        sessions_[chat_name].workspace_root = nebula_workspace_root();
}

void SessionManager::set_filters(const std::string& chat_name, std::optional<std::vector<std::string>> skills,
                                 std::optional<std::vector<std::string>> mcps) {
    refresh_persisted_settings(chat_name);
    std::lock_guard<std::mutex> lock(mtx_);
    sessions_[chat_name].chat_name = chat_name;
    sessions_[chat_name].selected_skills = std::move(skills);
    sessions_[chat_name].selected_mcps = std::move(mcps);
}

void SessionManager::mark_mcp_loaded(const std::string& chat_name, const std::string& mcp_name) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto& loaded = sessions_[chat_name].loaded_mcps;
    if (std::find(loaded.begin(), loaded.end(), mcp_name) == loaded.end())
        loaded.push_back(mcp_name);
}

void SessionManager::set_meta(const std::string& chat_name, const SessionMeta& meta) {
    std::lock_guard<std::mutex> lock(mtx_);
    sessions_[chat_name].chat_name = chat_name;
    sessions_[chat_name].meta = meta;
}

std::vector<std::string> SessionManager::list() const {
    std::lock_guard<std::mutex> lock(mtx_);
    std::vector<std::string> names;
    names.reserve(sessions_.size());
    for (auto& [name, _] : sessions_)
        names.push_back(name);
    std::sort(names.begin(), names.end());
    return names;
}

std::vector<std::string> SessionManager::sessions_for_hook(const std::string& hook_name) const {
    std::vector<std::string> result;
    for (const auto& chat_name : list()) {
        const auto current = get(chat_name);
        if (!current)
            continue;
        const auto& session = *current;
        if (session.meta.kind == "subagent")
            continue;
        if (!session.agent || !session.agent->hooks)
            continue;
        const auto& h = *session.agent->hooks;
        if (std::find(h.begin(), h.end(), hook_name) != h.end())
            result.push_back(chat_name);
    }
    return result;
}

void SessionManager::remove(const std::string& chat_name) {
    retire_hook_chat(chat_name);
    notify_background_session_removed(chat_name);
    std::lock_guard<std::mutex> settings_lock(settings_mtx_);
    std::lock_guard<std::mutex> lock(mtx_);
    sessions_.erase(chat_name);
    last_access_seq_.erase(chat_name);
    observed_settings_.erase(chat_name);
    auto it = event_buses_.find(chat_name);
    if (it != event_buses_.end()) {
        it->second->finish();
        event_buses_.erase(it);
    }
}

bool SessionManager::release_unused_transient(const std::string& chat_name) {
    if (!is_transient_chat(chat_name))
        return false;
    const auto usage = load_session_usage(chat_name);
    if (usage.contains("request_totals") || !usage.value("llm_request_log", json::array()).empty() ||
        !usage.value("usage_log", json::array()).empty())
        return false;
    for (const auto& run : RunRegistry::instance().snapshot())
        if (run.chat_name == chat_name)
            return false;
    {
        std::lock_guard<std::mutex> lock(mtx_);
        auto found = sessions_.find(chat_name);
        if (found == sessions_.end())
            return false;
        const auto& session = found->second;
        if (session.meta.kind == "subagent" || !session.meta.parent_chat.empty() ||
            (session.agent && session.agent->hooks && !session.agent->hooks->empty()) || event_buses_.count(chat_name))
            return false;
        for (const auto& [name, child] : sessions_)
            if (name != chat_name && child.meta.parent_chat == chat_name)
                return false;
        sessions_.erase(found);
        last_access_seq_.erase(chat_name);
    }
    discard_transient_session_state(chat_name);
    return true;
}

void SessionManager::rename(const std::string& from, const std::string& to) {
    if (from == to)
        return;
    transfer_session_opencode_id(from, to);
    rename_subagent_parent(from, to);
    std::lock_guard<std::mutex> settings_lock(settings_mtx_);
    std::lock_guard<std::mutex> lock(mtx_);
    auto observed = observed_settings_.find(from);
    if (observed != observed_settings_.end()) {
        auto snapshot = std::move(observed->second);
        observed_settings_.erase(observed);
        observed_settings_[to] = std::move(snapshot);
    } else if (is_transient_chat(from)) {
        // The published initial document may include transient numeric/usage
        // state that was never reflected in the in-memory Session snapshot.
        observed_settings_[to] = {json::object(), "unobserved"};
    } else
        observed_settings_.erase(to);

    auto sit = sessions_.find(from);
    if (sit != sessions_.end()) {
        Session moved = std::move(sit->second);
        sessions_.erase(sit);
        moved.chat_name = to;
        sessions_[to] = std::move(moved);
        last_access_seq_.erase(from);
        last_access_seq_[to] = ++access_seq_;
    }

    auto bit = event_buses_.find(from);
    if (bit != event_buses_.end()) {
        event_buses_[to] = std::move(bit->second);
        event_buses_.erase(bit);
    }
}

std::shared_ptr<EventChannel> SessionManager::event_bus(const std::string& chat_name, const std::atomic<bool>* retired) {
    std::lock_guard<std::mutex> lock(mtx_);
    // Checked under the same lock used to erase buses on deletion: queued
    // retired hook work cannot recreate an orphan bus after remove().
    if (retired && retired->load())
        return {};
    auto& bus = event_buses_[chat_name];
    if (!bus)
        bus = std::make_shared<EventChannel>();
    return bus;
}

void SessionManager::close_event_bus(const std::string& chat_name) {
    std::lock_guard<std::mutex> lock(mtx_);
    auto it = event_buses_.find(chat_name);
    if (it != event_buses_.end()) {
        it->second->finish();
        event_buses_.erase(it);
    }
}

void SessionManager::close_all_event_buses() {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto& [_, bus] : event_buses_)
        bus->finish();
    event_buses_.clear();
}

json SessionManager::resource_snapshot() const {
    std::lock_guard<std::mutex> lock(mtx_);
    size_t bytes = 0, events = 0;
    for (const auto& item : event_buses_) {
        bytes += item.second->retained_bytes();
        events += item.second->retained_events();
    }
    return {{"sessions", sessions_.size()},
            {"event_buses", event_buses_.size()},
            {"event_replay_bytes", bytes},
            {"event_replay_events", events}};
}
