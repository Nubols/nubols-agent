#include "http/session_json.hpp"
#include "config/builtin_agents.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/configuration/tool_catalog.hpp"

#include "config/config.hpp"
#include "config/mcp.hpp"
#include "config/skills.hpp"
#include "session/session_explain.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"

namespace {

json default_agent_definition_json() {
    const auto defaults = nebula::runtime::configuration_defaults();
    json out = {{"description", "Default session configuration"},
                {"model", defaults["model"]},
                {"reasoning_effort", defaults["reasoning_effort"]},
                {"security_mode", defaults["security_mode"]},
                {"hide_thinking", defaults["hide_thinking"]}};

    json tools = json::object();
    const auto config = load_config();
    for (const auto& tool : nebula::runtime::available_tools_json()) {
        std::string name = tool.value("name", "");
        if (!name.empty() && name.rfind("mcp:", 0) != 0 && default_profile_offers(name, config))
            tools[name] = "allow";
    }
    out["tools"] = tools;

    json mcps = json::array();
    for (const auto& [name, entry] : mcp_catalog()) {
        if (!entry.excluded_by_default)
            mcps.push_back(name);
    }
    out["mcp"] = std::move(mcps);
    json skills = json::array();
    for (const auto& [name, _] : all_skills())
        skills.push_back(name);
    out["skills"] = std::move(skills);
    if (auto configured = load_default_agent_file()) {
        json profile = agent_definition_json(*configured, false);
        profile["prompt"] = configured->prompt;
        out.update(profile);
        out["profile"] = std::move(profile);
        out["prompt"] = configured->prompt;
    }
    // Without a tool list, commands off the safe list ask, except in full mode.
    out["ordinary_tools"] = std::move(tools);
    if (!(out.contains("profile") && out["profile"].contains("tools")) && out["security_mode"] != "full")
        for (const char* name : {"bash", "terminal"})
            if (out["tools"].contains(name))
                out["tools"][name] = "ask";
    if (!out.contains("profile"))
        out["profile"] = json::object();
    out["is_default"] = true;
    return out;
}

} // namespace

json agent_definition_json(const AgentDef& ag, bool include_agent_name) {
    json out = json::object();
    if (include_agent_name && !ag.name.empty())
        out["agent"] = ag.name;
    if (!ag.description.empty())
        out["description"] = ag.description;
    if (!ag.icon.empty())
        out["icon"] = ag.icon;
    if (!ag.color.empty())
        out["color"] = ag.color;
    if (ag.model)
        out["model"] = *ag.model;
    if (ag.temperature)
        out["temperature"] = *ag.temperature;
    if (ag.max_tokens)
        out["max_tokens"] = *ag.max_tokens;
    if (ag.reasoning_effort)
        out["reasoning_effort"] = *ag.reasoning_effort;
    if (ag.thinking)
        out["thinking"] = *ag.thinking;
    if (ag.context_limit)
        out["context_limit"] = *ag.context_limit;
    if (ag.auto_summarize)
        out["auto_summarize"] = *ag.auto_summarize;
    if (ag.security_mode)
        out["security_mode"] = security_mode_name(*ag.security_mode);

    if (!ag.base_instructions)
        out["base_instructions"] = false;
    if (!ag.permissions.empty()) {
        json tools = json::object();
        for (auto& [k, v] : ag.permissions)
            tools[k] = v;
        out["tools"] = tools;
    }
    if (ag.mcp)
        out["mcp"] = *ag.mcp;
    if (ag.skills)
        out["skills"] = *ag.skills;
    if (ag.rules)
        out["rules"] = *ag.rules;
    if (ag.commands)
        out["commands"] = *ag.commands;
    if (ag.hooks)
        out["hooks"] = *ag.hooks;
    return out;
}

json agents_index_json() {
    json arr = json::array();
    for (auto& name : list_agents()) {
        auto maybe = load_agent_file(name);
        if (!maybe)
            continue;
        json entry = {{"name", name}};
        entry.update(agent_definition_json(*maybe, false));
        entry["description"] = maybe->description;
        entry["icon"] = maybe->icon;
        entry["color"] = maybe->color;
        entry["prompt"] = maybe->prompt;
        arr.push_back(entry);
    }
    json default_entry = {{"name", "Default"}, {"icon", ""}, {"color", ""}};
    default_entry.update(default_agent_definition_json());
    // What an editor shows for Default and goes back to.
    default_entry["instructions"] = bundled_instructions();
    return json{{"agents", arr}, {"default", std::move(default_entry)}};
}

json session_state_json(const std::string& chat_name, bool with_request_log) {
    SessionExplanation explanation = explain_session(chat_name);
    json out = session_explanation_json(explanation);

    auto sess = SessionManager::instance().get(chat_name);
    if (sess && sess->agent) {
        out.update(agent_definition_json(*sess->agent));
    }
    // Agent metadata must not overwrite the effective session value. Expose
    // both the resolved effort and whether an explicit session override exists.
    out["reasoning_effort"] = explanation.reasoning_effort.value;
    out["reasoning_effort_source"] = explanation.reasoning_effort.source;
    out["reasoning_effort_override"] = sess && !sess->reasoning_effort.empty() ? json(sess->reasoning_effort) : json(nullptr);
    out["model"] = explanation.model.value;
    out["model_source"] = explanation.model.source;
    std::string persisted_model;
    if (sess)
        persisted_model = sess->model;
    else
        persisted_model = load_session_runtime(chat_name).value("model", "");
    out["model_override"] = !persisted_model.empty() && persisted_model != "default" ? json(persisted_model) : json(nullptr);
    // Agent metadata above must not overwrite the effective security value.
    // Also expose whether the value is an explicit session override so clients
    // can display inheritance without confusing it with the effective mode.
    out["security_mode"] = explanation.security_mode;
    out["hide_thinking"] = load_config().value("hide_thinking", false);
    const SecurityMode persisted_security = load_session_security_mode(chat_name);
    out["security_mode_override"] =
        persisted_security == SecurityMode::Default ? json(nullptr) : json(security_mode_name(persisted_security));
    if (with_request_log)
        out["llm_request_log"] = session_request_log(chat_name);
    return out;
}

json session_agent_json(const std::string& chat_name) {
    json out = {{"chat", chat_name}};
    auto sess = SessionManager::instance().get(chat_name);
    if (sess && sess->agent) {
        out.update(agent_definition_json(*sess->agent));
    } else {
        out["agent"] = nullptr;
    }
    return out;
}
