#include "runtime/configuration/configuration.hpp"
#include "agent/context.hpp"
#include "auth/api_key_store.hpp"
#include "auth/firecrawl_auth.hpp"
#include "auth/opencode_auth.hpp"
#include "config/config.hpp"
#include "config/mcp.hpp"
#include "platform/sandbox.hpp"
#include "remote/model_catalog.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/configuration_documents.hpp"
#include "runtime/documentation.hpp"
#include "runtime/execution/session_notices.hpp"
#include "runtime/runtime_info.hpp"
#include "session/ask_first.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/terminals.hpp"
#include <cstdlib>
#include <limits>
#include <map>
#include <stdexcept>

namespace nebula::runtime {
using json = nebula::Json;
json configuration_defaults() {
    const auto cfg = load_config();
    // Model, effort and security are the Default agent's (agents/default.md).
    const auto profile = capabilities()->default_agent.value_or(AgentDef{});
    return {{"model", config_get_model()},
            {"reasoning_effort", profile.reasoning_effort.value_or("medium")},
            {"security_mode", security_mode_name(profile.security_mode.value_or(SecurityMode::Default))},
            {"hide_thinking", cfg.value("hide_thinking", false)},
            {"subagents", cfg.value("subagents_enabled", false)},
            {"send_message", cfg.value("send_message_enabled", false)},
            {"auto_compact", cfg.value("auto_summarize", true)},
            {"hooks", cfg.value("hooks_enabled", true)},
            {"conversation_screen", cfg.value("conversation_screen", false)},
            {"scroll_chat_on_turn_end", cfg.value("scroll_chat_on_turn_end", false)},
            {"token_budget_enabled", cfg.value("run_token_budget_enabled", false)},
            {"token_budget_tokens", cfg.value("run_max_total_tokens", 1000000LL)},
            {"auto_compact_tokens", cfg.value("auto_compact_tokens", 250000LL)}};
}

std::string validate_configuration_setting(const std::string& key, const json& value) {
    if (key == "auto_compact" || key == "hooks" || key == "token_budget_enabled" || key == "scroll_chat_on_turn_end" ||
        key == "conversation_screen" || key == "hide_thinking" || key == "subagents" || key == "send_message") {
        if (!value.is_boolean())
            return key + " must be a boolean";
    } else if (key == "token_budget_tokens" || key == "auto_compact_tokens") {
        if (!value.is_number_integer() ||
            (value.is_number_unsigned() &&
             value.get<unsigned long long>() > static_cast<unsigned long long>(std::numeric_limits<long long>::max())))
            return key + " must be an integer in range";
        const auto amount = value.get<long long>();
        if (amount < (key == "token_budget_tokens" ? 50000 : 100000) || (key == "token_budget_tokens" && amount > 5000000))
            return key + " is out of range";
    } else if (key == "security_mode") {
        const auto mode = value.is_string() ? parse_security_mode(value.get<std::string>()) : std::nullopt;
        if (!mode)
            return "Invalid security_mode";
        if (*mode == SecurityMode::Sandbox && !nebula::platform::sandbox_supported())
            return "Sandbox mode is not available on this operating system; use default or full";
    } else if (key == "reasoning_effort") {
        if (!value.is_string() || (value != "default" && !valid_reasoning_effort(value.get<std::string>())))
            return "Invalid reasoning_effort";
    } else if (key == "model") {
        if (!value.is_string() || value.get<std::string>().empty())
            return "model must be a non-empty string";
    } else
        return "Unsupported setting: " + key;
    return "";
}

std::string save_default_model_endpoint(const std::string& model) {
    // The endpoint stays in config.json; the model belongs to the Default agent.
    const auto route = resolve_runtime_model(model);
    update_config([&](json& cfg) {
        cfg["provider"] = route.provider;
        cfg["url"] = route.url;
        cfg.erase("protocol");
    });
    return route.slug;
}

json configure_defaults(const json& changes) {
    if (!changes.is_object())
        return {{"error", "changes must be an object"}};
    const std::map<std::string, std::string> flags = {{"auto_compact", "auto_summarize"},
                                                      {"hooks", "hooks_enabled"},
                                                      {"token_budget_enabled", "run_token_budget_enabled"},
                                                      {"conversation_screen", "conversation_screen"},
                                                      {"scroll_chat_on_turn_end", "scroll_chat_on_turn_end"},
                                                      {"hide_thinking", "hide_thinking"},
                                                      {"subagents", "subagents_enabled"},
                                                      {"send_message", "send_message_enabled"}};
    json patch = json::object();
    json profile = json::object();
    for (const auto& [key, value] : changes.items()) {
        if (const auto error = validate_configuration_setting(key, value); !error.empty())
            return {{"error", error}};
        if (const auto flag = flags.find(key); flag != flags.end()) {
            patch[flag->second] = value;
        } else if (key == "token_budget_tokens" || key == "auto_compact_tokens") {
            patch[key == "token_budget_tokens" ? "run_max_total_tokens" : key] = value;
        } else if (key == "reasoning_effort" || key == "security_mode") {
            profile[key] = value;
        } else if (key == "model") {
            if (value == "default")
                return {{"error", "Select a concrete default model"}};
            profile["model"] = value;
        } else
            return {{"error", "Unsupported global setting: " + key}};
    }
    if (!patch.empty())
        update_config([&](json& cfg) {
            for (const auto& [key, value] : patch.items())
                cfg[key] = value;
        });
    if (profile.contains("model"))
        profile["model"] = save_default_model_endpoint(profile["model"].get<std::string>());
    if (!profile.empty()) {
        try {
            update_default_agent([&](AgentDef& agent) {
                if (profile.contains("model"))
                    agent.model = profile["model"].get<std::string>();
                if (profile.contains("reasoning_effort")) {
                    if (profile["reasoning_effort"] == "default")
                        agent.reasoning_effort.reset();
                    else
                        agent.reasoning_effort = profile["reasoning_effort"].get<std::string>();
                }
                if (profile.contains("security_mode"))
                    agent.security_mode = *parse_security_mode(profile["security_mode"].get<std::string>());
            });
        } catch (const std::exception& error) {
            return {{"error", error.what()}};
        }
    }
    // A global setting applies to every chat: values chats kept for
    // themselves (older /config versions saved them per chat) are dropped.
    std::vector<std::string> per_chat;
    for (const auto* key : {"auto_compact", "conversation_screen", "scroll_chat_on_turn_end", "token_budget_enabled",
                            "token_budget_tokens", "auto_compact_tokens"})
        if (changes.contains(key))
            per_chat.emplace_back(key);
    if (changes.contains("hooks"))
        per_chat.emplace_back("hooks_paused");
    if (!per_chat.empty())
        for (const auto& chat : list_chats()) {
            clear_session_numeric_settings(chat, per_chat);
            SessionManager::instance().update(chat, [&](Session& session) {
                for (const auto& key : per_chat) {
                    if (key == "auto_compact")
                        session.auto_compact.reset();
                    else if (key == "conversation_screen")
                        session.conversation_screen.reset();
                    else if (key == "scroll_chat_on_turn_end")
                        session.scroll_chat_on_turn_end.reset();
                    else if (key == "token_budget_enabled")
                        session.token_budget_enabled.reset();
                    else if (key == "token_budget_tokens")
                        session.token_budget_tokens.reset();
                    else if (key == "auto_compact_tokens")
                        session.auto_compact_tokens.reset();
                }
            });
        }
    return configuration_defaults();
}

json configuration_values(const std::string& chat, const json& messages) {
    const auto session = SessionManager::instance().get_or_create(chat);
    const auto cfg = load_config();
    const auto context = context_snapshot(chat, messages);
    return {{"hide_thinking", cfg.value("hide_thinking", false)},
            {"auto_compact", context.value("auto_summarize", true)},
            {"hooks", cfg.value("hooks_enabled", true) && !load_session_hooks_paused(chat)},
            {"conversation_screen", session.conversation_screen.value_or(cfg.value("conversation_screen", false))},
            {"scroll_chat_on_turn_end", session.scroll_chat_on_turn_end.value_or(cfg.value("scroll_chat_on_turn_end", false))},
            {"token_budget_enabled", session.token_budget_enabled.value_or(cfg.value("run_token_budget_enabled", false))},
            {"token_budget_tokens", session.token_budget_tokens.value_or(cfg.value("run_max_total_tokens", 1000000LL))},
            {"auto_compact_tokens", session.auto_compact_tokens.value_or(context.value("auto_compact_threshold", 250000LL))}};
}
namespace {
json default_agent_source(const Session& session) {
    const auto profile = capabilities(session.cwd)->default_agent;
    return {{"kind", "agent"}, {"path", profile ? profile->source_file : ""}};
}
json file_source(const std::string& key) {
    const auto path = config_value_source(key);
    return {{"kind", path.empty() ? "default" : "config"}, {"path", path}};
}
json session_source(const Session& session) {
    return {{"kind", "session"},
            {"path",
             is_transient_chat(session.chat_name) ? "(unsaved session)" : nebula_dir() + "/chats/" + session.chat_name + ".session"}};
}
std::string revision_hex(const std::string& bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string result;
    for (unsigned char byte : bytes) {
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}
json agent_source(const Session& session) {
    return {{"kind", "agent"}, {"path", session.agent ? session.agent->source_file : ""}};
}
} // namespace
json inspect_configuration(const std::string& chat) {
    if (chat.empty())
        return {{"error", "No active session"}};
    const auto session = SessionManager::instance().get_or_create(chat);
    const auto catalog = capabilities(session.cwd);
    json values = configuration_values(chat, json::array());
    values["agent"] = session.agent && !session.default_profile ? session.agent->name : "default";
    values["security_mode"] = security_mode_name(session.security_mode);
    values["reasoning_effort"] = session.effective_reasoning_effort();
    json sources = json::object();
    for (const auto& entry : std::vector<std::pair<std::string, std::string>>{{"auto_compact", "auto_summarize"},
                                                                              {"conversation_screen", "conversation_screen"},
                                                                              {"scroll_chat_on_turn_end", "scroll_chat_on_turn_end"},
                                                                              {"token_budget_enabled", "run_token_budget_enabled"},
                                                                              {"token_budget_tokens", "run_max_total_tokens"},
                                                                              {"auto_compact_tokens", "auto_compact_tokens"}})
        sources[entry.first] = file_source(entry.second);
    sources["reasoning_effort"] = default_agent_source(session);
    if (session.agent && session.agent->auto_summarize)
        sources["auto_compact"] = agent_source(session);
    if (session.agent && session.agent->context_limit && config_value_source("auto_compact_tokens").empty())
        sources["auto_compact_tokens"] = agent_source(session);
    if (session.agent && session.agent->reasoning_effort)
        sources["reasoning_effort"] = agent_source(session);
    if (session.auto_compact)
        sources["auto_compact"] = session_source(session);
    if (session.conversation_screen)
        sources["conversation_screen"] = session_source(session);
    if (session.scroll_chat_on_turn_end)
        sources["scroll_chat_on_turn_end"] = session_source(session);
    if (session.token_budget_enabled)
        sources["token_budget_enabled"] = session_source(session);
    if (session.token_budget_tokens)
        sources["token_budget_tokens"] = session_source(session);
    if (session.auto_compact_tokens)
        sources["auto_compact_tokens"] = session_source(session);
    if (!session.reasoning_effort.empty())
        sources["reasoning_effort"] = session_source(session);
    sources["agent"] = session.agent ? agent_source(session) : json{{"kind", "default"}, {"path", ""}};
    sources["security_mode"] = !session.inherited_security                     ? session_source(session)
                               : session.agent && session.agent->security_mode ? agent_source(session)
                                                                               : default_agent_source(session);
    sources["hooks"] = load_config().value("hooks_enabled", true) && load_session_hooks_paused(chat) ? session_source(session)
                                                                                                     : file_source("hooks_enabled");
    json available = {{"agents", json::array()},
                      {"skills", json::array()},
                      {"mcps", json::array()},
                      {"commands", json::array()},
                      {"hooks", json::array()}};
    for (const auto& source : catalog->sources) {
        const auto field = source.kind == "mcp" ? "mcps" : source.kind;
        if (available.contains(field))
            available[field].push_back(
                {{"name", source.name}, {"path", source.path}, {"scope", source.scope}, {"overridden", source.overridden}});
    }
    json rules = json::array(), diagnostics = json::array(), tools = json::array();
    for (const auto& rule : effective_rules(session))
        rules.push_back({{"kind", rule.source.kind},
                         {"path", rule.source.path},
                         {"scope", rule.source.scope},
                         {"revision", revision_hex(rule.revision)}});
    for (const auto& diagnostic : catalog->diagnostics)
        diagnostics.push_back({{"path", diagnostic.path}, {"line", diagnostic.line}, {"message", diagnostic.message}});
    auto locations = json::object();
    for (const auto& [scope, root] : std::vector<std::pair<std::string, std::string>>{
             {"global", nebula_dir()}, {"project", capability_cwd(session.cwd) + "/.nubols"}}) {
        locations[scope] = {{"root", root},
                            {"config", root + "/config.json"},
                            {"agents", root + "/agents"},
                            {"skills", root + "/skills"},
                            {"commands", root + "/commands"},
                            {"rules", root + "/rules"},
                            {"mcps", root + "/mcp.json"},
                            {"hooks", root + "/hooks.json"}};
    }
    locations["capability_search_order"] = capability_directories(session.cwd);
    locations["precedence"] =
        "global, inherited ancestors, project; session overrides settings; listed paths need not exist and do not grant write access";
    locations["project_rules"] = capability_cwd(session.cwd) + "/AGENTS.md";
    const auto definitions = session.effective_tools_json();
    for (const auto& tool : definitions)
        tools.push_back(tool["name"]);
    const auto provider_source = !session.provider.empty() ? session_source(session)
                                 : session.model.empty() && session.agent && session.agent->model && !session.default_profile
                                     ? agent_source(session)
                                     : file_source("provider");
    json model_source = !session.model.empty()                  ? session_source(session)
                        : session.agent && session.agent->model ? agent_source(session)
                                                                : default_agent_source(session);
    if (session.model.empty() && (!session.agent || !session.agent->model))
        if (const auto env = std::getenv("NUBOLS_MODEL"); env && *env)
            model_source = {{"kind", "environment"}, {"path", "NUBOLS_MODEL"}};
    return {{"nubols", version_json()},
            {"documentation", documentation_index()},
            {"state_directory", nebula_dir()},
            {"configuration_locations", locations},
            {"settings", values},
            {"sources", sources},
            {"runtime",
             {{"cwd", session.cwd},
              {"workspace_root", session.workspace_root},
              {"provider", session.effective_provider()},
              {"model", session.effective_model()},
              {"provider_source", provider_source},
              {"model_source", model_source}}},
            {"capabilities",
             {{"revision", catalog->revision}, {"available", available}, {"active_rules", rules}, {"diagnostics", diagnostics}}},
            {"effective_tools", tools},
            {"tool_schema_bytes", definitions.dump().size()},
            {"reload",
             {{"capabilities", "checked on inspection and the next request"},
              {"settings", "next model request; security/turn limits apply on the next turn"}}}};
}
json configure_session(const std::string& chat, const json& changes) {
    if (chat.empty())
        return {{"error", "No active session"}};
    if (!changes.is_object())
        return {{"error", "changes must be an object"}};
    const auto session = SessionManager::instance().get_or_create(chat);
    const auto catalog = capabilities(session.cwd);
    std::optional<AgentDef> agent;
    // Validate the entire request before saving or applying any field.
    for (const auto& [key, value] : changes.items()) {
        if (key == "agent") {
            if (!value.is_string() || value.get<std::string>().empty())
                return {{"error", "agent must be a nonempty name"}};
            const auto name = value.get<std::string>();
            if (name == "default")
                agent = catalog->default_agent.value_or(AgentDef{});
            else {
                const auto found = catalog->agents.find(name);
                if (found == catalog->agents.end())
                    return {{"error", "Agent not found: " + name}};
                agent = found->second;
            }
        } else {
            if (key == "model" || key == "hide_thinking")
                return {{"error", "Unsupported setting: " + key}};
            if (const auto error = validate_configuration_setting(key, value); !error.empty())
                return {{"error", error}};
        }
    }
    json numeric = changes;
    for (const auto* key : {"hooks", "agent", "security_mode", "reasoning_effort"})
        numeric.erase(key);
    if (!numeric.empty()) {
        save_session_numeric_settings(chat, numeric);
        SessionManager::instance().update(chat, [&](Session& current) {
            if (numeric.contains("auto_compact"))
                current.auto_compact = numeric["auto_compact"].get<bool>();
            if (numeric.contains("conversation_screen"))
                current.conversation_screen = numeric["conversation_screen"].get<bool>();
            if (numeric.contains("scroll_chat_on_turn_end"))
                current.scroll_chat_on_turn_end = numeric["scroll_chat_on_turn_end"].get<bool>();
            if (numeric.contains("token_budget_enabled"))
                current.token_budget_enabled = numeric["token_budget_enabled"].get<bool>();
            if (numeric.contains("token_budget_tokens"))
                current.token_budget_tokens = numeric["token_budget_tokens"].get<long long>();
            if (numeric.contains("auto_compact_tokens"))
                current.auto_compact_tokens = numeric["auto_compact_tokens"].get<long long>();
        });
        if (numeric.contains("conversation_screen"))
            update_config([&](json& config) {
                config["conversation_screen"] = numeric["conversation_screen"];
            });
    }
    if (changes.contains("hooks"))
        save_session_hooks_paused(chat, !changes["hooks"].get<bool>());
    if (agent) {
        SessionManager::instance().set_agent(chat, *agent);
        if (changes["agent"] == "default")
            SessionManager::instance().update(chat, [&](Session& current) {
                current.agent = catalog->default_agent;
                current.default_profile = catalog->default_agent.has_value();
            });
        save_session_agent(chat, changes["agent"] == "default" ? "" : changes["agent"].get<std::string>(), "");
    }
    if (changes.contains("security_mode"))
        configure_security_mode(chat, *parse_security_mode(changes["security_mode"].get<std::string>()));
    if (changes.contains("reasoning_effort")) {
        const auto effort = changes["reasoning_effort"] == "default" ? "" : changes["reasoning_effort"].get<std::string>();
        save_session_reasoning_effort(chat, effort);
        SessionManager::instance().update(chat, [&](Session& current) {
            current.reasoning_effort = effort;
        });
    }
    auto result = inspect_configuration(chat);
    result["ok"] = true;
    result["applied"] = changes;
    return result;
}
std::string publish_transient_session(const std::string& from, const std::string& to, const json& messages) {
    auto& sessions = SessionManager::instance();
    if (!is_transient_chat(from) || to.empty() || is_transient_chat(to))
        throw std::invalid_argument("invalid transient publication");
    const auto session = sessions.get_or_create(from);
    const auto revision = create_chat_snapshot(to, messages, initial_session_settings(session), from);
    sessions.rename(from, to);
    terminals::rename_chat(from, to);
    nebula::session::move_ask_first(from, to);
    rename_session_notices(from, to);
    discard_transient_session_state(from);
    return revision;
}

json initial_session_settings(const Session& session) {
    json settings = json::object();
    for (const auto& [key, value] : std::vector<std::pair<const char*, std::string>>{{"provider", session.provider},
                                                                                     {"url", session.url},
                                                                                     {"model", session.model},
                                                                                     {"reasoning_effort", session.reasoning_effort}})
        if (!value.empty())
            settings[key] = value;
    auto optional = [&](const char* key, const auto& value) {
        if (value)
            settings[key] = *value;
    };
    optional("auto_compact", session.auto_compact);
    optional("conversation_screen", session.conversation_screen);
    optional("scroll_chat_on_turn_end", session.scroll_chat_on_turn_end);
    optional("token_budget_enabled", session.token_budget_enabled);
    optional("token_budget_tokens", session.token_budget_tokens);
    optional("auto_compact_tokens", session.auto_compact_tokens);
    optional("skills", session.selected_skills);
    optional("mcps", session.selected_mcps);
    if (!session.loaded_mcps.empty())
        settings["loaded_mcps"] = session.loaded_mcps;
    if (!session.inherited_security)
        settings["security_mode"] = security_mode_name(session.security_mode);
    if (!session.cwd.empty()) {
        settings["cwd"] = session.cwd;
        settings["cwd_updated_at_ms"] = session.cwd_updated_at_ms;
        settings["project_root"] = discover_project_root(session.cwd);
    }
    settings["workspace_root"] = session.workspace_root.empty() ? nebula_workspace_root() : session.workspace_root;
    if (session.agent && !session.default_profile) {
        if (!session.agent->name.empty())
            settings["agent"] = session.agent->name;
        else
            settings["agent_md"] = serialize_agent_md(*session.agent);
    }
    for (const auto& [key, value] : std::vector<std::pair<const char*, std::string>>{{"kind", session.meta.kind},
                                                                                     {"parent_chat", session.meta.parent_chat},
                                                                                     {"purpose", session.meta.purpose},
                                                                                     {"status", session.meta.status},
                                                                                     {"summary", session.meta.summary},
                                                                                     {"display_name", session.meta.display_name},
                                                                                     {"completion_id", session.meta.completion_id}})
        if (!value.empty())
            settings[key] = value;
    if (session.meta.terminal)
        settings["terminal"] = true;
    return settings;
}

void configure_capability_selection(const std::string& chat, const std::string& kind,
                                    const std::optional<std::vector<std::string>>& selected) {
    if (chat.empty() || (kind != "skills" && kind != "mcps"))
        throw std::invalid_argument("Invalid session capability selector");
    auto& manager = SessionManager::instance();
    manager.get_or_create(chat);
    save_session_filter(chat, kind, selected);
    manager.update(chat, [&](Session& session) {
        if (kind == "skills")
            session.selected_skills = selected;
        else
            session.selected_mcps = selected;
    });
    if (kind != "mcps")
        return;
    // Connect the chosen servers now, so the next request already has their tools.
    const auto session = manager.get_or_create(chat);
    const auto loaded = enabled_mcp_servers(session);
    for (const auto& name : loaded)
        (void)ensure_mcp_server(name, session.cwd);
    manager.update(chat, [&](Session& live) {
        live.loaded_mcps = loaded;
    });
    save_session_loaded_mcps(chat, loaded);
}

void configure_session_agent(const std::string& chat, AgentDef agent, const std::string& markdown) {
    if (chat.empty())
        throw std::invalid_argument("Agent selection requires a session");
    const std::string name = agent.name;
    const std::string inline_markdown = name.empty() ? (markdown.empty() ? serialize_agent_md(agent) : markdown) : "";
    SessionManager::instance().set_agent(chat, std::move(agent));
    save_session_agent(chat, name, inline_markdown);
}

void configure_security_mode(const std::string& chat, SecurityMode mode) {
    SessionManager::instance().get_or_create(chat);
    save_session_security_mode(chat, SessionManager::instance().set_security_mode(chat, mode));
}

SessionCwdChange configure_session_cwd(const std::string& chat, const std::string& path) {
    SessionCwdChange change;
    change.previous = load_session_cwd(chat);
    if (!save_session_cwd(chat, path, change.resolved, change.error)) {
        if (change.error.empty())
            change.error = "Cannot change session directory";
        return change;
    }
    auto& manager = SessionManager::instance();
    manager.get_or_create(chat);
    manager.set_cwd(chat, change.resolved);
    return change;
}

void configure_model_selection(const std::string& chat, const std::string& provider, const std::string& url,
                               const std::string& model) {
    if (chat.empty())
        throw std::invalid_argument("Model selection requires a session");
    auto& manager = SessionManager::instance();
    manager.get_or_create(chat);
    save_session_model_selection(chat, provider, url, model);
    manager.update(chat, [&](Session& current) {
        current.provider = provider;
        current.url = url;
        current.model = model;
    });
}

std::string saved_key_source(const std::string& id) {
    const bool firecrawl = id == "firecrawl";
    const auto active = firecrawl ? firecrawl_api_key() : config_get_api_key(id);
    if (active.empty())
        return {};
    const auto stored = firecrawl ? firecrawl_stored_api_key() : id == "opencode-go" ? opencode_api_key() : stored_api_key(id);
    if (!stored.empty())
        return "saved with /auth";
    const std::string variable = firecrawl             ? "NUBOLS_FIRECRAWL_API_KEY"
                                 : id == "opencode-go" ? "NUBOLS_OPENCODE_GO_API_KEY"
                                                       : "NUBOLS_OPENROUTER_API_KEY";
    if (const char* value = std::getenv(variable.c_str()); value && *value)
        return "from " + variable;
    if (id == "opencode-go" && std::getenv("NUBOLS_OPENCODE_GO_KEY_FILE"))
        return "from NUBOLS_OPENCODE_GO_KEY_FILE or configuration";
    return "from configuration";
}

} // namespace nebula::runtime
