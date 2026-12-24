#include "http/frontend_view.hpp"
#include "auth/codex_auth.hpp"
#include "config/config.hpp"
#include "config/hooks.hpp"
#include "config/mcp.hpp"
#include "platform/sandbox.hpp"
#include "remote/added_providers.hpp"
#include "remote/antigravity_source.hpp"
#include "remote/claude_cli_source.hpp"
#include "remote/model_catalog.hpp"
#include "remote/model_registry.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/run_context.hpp"
#include "session/chat_title.hpp"
#include "session/session.hpp"
#include "session/session_explain.hpp"
#include "session/session_manager.hpp"

#include <algorithm>
#include <cctype>

namespace {
// "medium" -> "Medium".
std::string capitalized(std::string text) {
    if (!text.empty() && text[0] >= 'a' && text[0] <= 'z')
        text[0] = static_cast<char>(text[0] - 'a' + 'A');
    return text;
}

// The model as /models names it; for one it has not listed yet, its id with
// each part capitalized ("gpt-6-luna" -> "GPT-6-Luna").
std::string model_title(const std::string& model) {
    if (auto name = remembered_model_name(model); !name.empty())
        return name;
    const auto slash = model.rfind('/');
    const std::string id = slash == std::string::npos ? model : model.substr(slash + 1);
    std::string out, part;
    auto flush = [&] {
        static const char* acronyms[] = {"gpt", "glm", "llm", "ai", "oss", "vl"};
        const bool acronym = std::find(std::begin(acronyms), std::end(acronyms), part) != std::end(acronyms);
        if (acronym)
            for (auto& ch : part)
                ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        out += acronym ? part : capitalized(part);
        part.clear();
    };
    for (const char ch : id) {
        if (ch == '-' || ch == '_' || ch == ' ') {
            flush();
            out += ch;
        } else {
            part += ch;
        }
    }
    flush();
    return out;
}

// A provider is set up the way the runtime API counts it, without network
// calls: a ChatGPT sign-in, a key for a built-in provider, or a signed-in
// Claude Code. (Ollama needs a running server, so it is not counted here.)
bool any_provider_configured() {
    if (chatgpt_has_credentials())
        return true;
    for (const auto& provider : built_in_providers())
        if (provider.id != "ollama" && provider.id != "openai-chatgpt" && !config_get_api_key(provider.id).empty())
            return true;
    if (!added_providers().empty())
        return true;
    return claude_cli_status().value("authenticated", false) || antigravity_cached_authenticated();
}

bool contains(const std::vector<std::string>& names, const std::string& name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

json servers_json(const std::optional<Session>& session, const std::optional<AgentDef>& agent, bool every_server) {
    json out = json::array();
    const auto stats = mcp_stats();
    for (const auto& [server, entry] : mcp_catalog()) {
        if (!every_server) {
            if (session && session->selected_mcps) {
                if (!contains(*session->selected_mcps, server))
                    continue;
            } else if (agent) {
                if (!agent->mcp || !contains(*agent->mcp, server))
                    continue;
            } else if (entry.excluded_by_default) {
                continue;
            }
        }
        std::string detail = entry.description;
        const bool generic = detail == "HTTP MCP server" || detail == "stdio MCP server" || detail == "MCP server";
        if (generic && is_mcp_server_loaded(server)) {
            const auto found = stats.find(server);
            const int tools = found == stats.end() ? 0 : found->second.tools;
            const int filtered = found == stats.end() ? 0 : found->second.filtered;
            detail = std::to_string(tools) + " tool" + (tools == 1 ? "" : "s");
            if (filtered > 0)
                detail += ", " + std::to_string(filtered) + " filtered";
        }
        out.push_back({{"name", server}, {"detail", detail}});
    }
    return out;
}

// The hooks the chat's agent claims, or without one those for every chat.
json hooks_json(const std::optional<AgentDef>& agent) {
    json out = json::array();
    for (const auto& hook : load_hooks().hooks) {
        if (agent ? !agent->hooks || !contains(*agent->hooks, hook.name) : !hook.default_session)
            continue;
        std::string detail;
        if (hook.event == "webhook")
            detail = hook.path;
        else if (hook.event == "cron") {
            if (!hook.every.empty())
                detail = "every=" + hook.every;
            if (!hook.at.empty())
                detail += std::string(detail.empty() ? "" : "  ") + "at=" + hook.at;
        } else if (hook.event == "file")
            detail = hook.watch_path;
        else if (hook.event == "telegram")
            detail = "bot";
        out.push_back({{"event", hook.event}, {"name", hook.name}, {"detail", detail}});
    }
    return out;
}
} // namespace

json frontend_chat_json(const std::string& chat, const std::string& profile, bool every_server) {
    // The chat's own project decides its MCP servers and hooks.
    RunContext context;
    context.session_name = chat;
    context.working_directory = load_session_cwd(chat);
    RunContextScope scope(std::move(context));
    const auto config = load_config();
    const auto explanation = explain_session(chat, /*include_tools=*/false);
    const bool saved = !chat.empty() && !is_transient_chat(chat);
    const auto session = chat.empty() ? std::nullopt : SessionManager::instance().get(chat);

    std::optional<AgentDef> agent;
    if (profile == "session") {
        if (session)
            agent = session->agent;
    } else if (profile != "none") {
        const auto [name, definition] = load_session_agent(chat);
        if (!name.empty())
            agent = load_agent_file(name, load_session_cwd(chat));
        else if (!definition.empty())
            agent = parse_agent_md(definition);
    }

    std::string model = explanation.model.value.empty() ? config_get_model() : explanation.model.value;
    if (explanation.provider.value == "antigravity" || model.rfind("antigravity/", 0) == 0)
        antigravity_prewarm(chat);
    const std::string effort =
        explanation.reasoning_effort.value.empty() ? config.value("reasoning_effort", "medium") : explanation.reasoning_effort.value;
    const std::string chosen_effort = chat.empty() ? "" : load_session_runtime(chat).value("reasoning_effort", "");
    std::string inherited_effort = nebula::runtime::configuration_defaults().value("reasoning_effort", "medium");
    if (auto inherited = session) {
        inherited->reasoning_effort.clear();
        inherited_effort = inherited->effective_reasoning_effort();
    }
    const auto meta = saved ? load_session_meta(chat) : SessionMeta{};
    auto setting = [&](const char* name, const std::optional<bool>& chosen) {
        return chosen.value_or(config.value(name, false));
    };
    return {{"chat", chat},
            {"saved", saved},
            {"title", display_chat_title(meta.display_name.empty() ? chat : meta.display_name)},
            {"kind", meta.kind},
            {"parent_chat", meta.parent_chat},
            {"agent", agent ? json(agent->name) : json(nullptr)},
            {"default_profile", session && session->default_profile},
            {"model", model},
            {"model_title", model_title(model)},
            {"reasoning_effort", capitalized(effort)},
            {"effort", {{"chosen", chosen_effort}, {"inherited", inherited_effort}}},
            {"security_mode", explanation.security_mode},
            {"security_mode_title", capitalized(explanation.security_mode)},
            {"sandbox_supported", nebula::platform::sandbox_supported()},
            {"provider_configured", !model.empty() || any_provider_configured()},
            {"cwd", !saved && session && !session->cwd.empty() ? session->cwd : explanation.cwd},
            {"hide_thinking", config.value("hide_thinking", false)},
            {"conversation_screen", setting("conversation_screen", session ? session->conversation_screen : std::nullopt)},
            {"scroll_chat_on_turn_end", setting("scroll_chat_on_turn_end", session ? session->scroll_chat_on_turn_end : std::nullopt)},
            {"mcps", servers_json(saved ? session : std::nullopt, agent, every_server)},
            {"hooks", hooks_json(agent)},
            {"hooks_paused", !config.value("hooks_enabled", true) || (!chat.empty() && load_session_hooks_paused(chat))}};
}
