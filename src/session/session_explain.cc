#include "session/session_explain.hpp"

#include "config/agent_md.hpp"
#include "config/config.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"

#include <cstdlib>
#include <filesystem>

namespace {

SessionValueExplanation value_from(const std::string& value, const std::string& source) {
    return {value, source};
}

json value_json(const SessionValueExplanation& value) {
    return {{"value", value.value}, {"source", value.source}};
}

std::vector<std::string> json_string_vector(const json& value) {
    std::vector<std::string> out;
    if (!value.is_array())
        return out;
    for (const auto& item : value) {
        if (item.is_string())
            out.push_back(item.get<std::string>());
    }
    return out;
}

Session persisted_session_snapshot(const std::string& chat_name) {
    Session snapshot;
    snapshot.chat_name = chat_name;

    json runtime = load_session_runtime(chat_name);
    snapshot.provider = runtime.value("provider", "");
    snapshot.url = runtime.value("url", "");
    snapshot.model = runtime.value("model", "");
    if (snapshot.model == "default") {
        snapshot.provider.clear();
        snapshot.url.clear();
        snapshot.model.clear();
    }
    snapshot.reasoning_effort = runtime.value("reasoning_effort", "");
    snapshot.security_mode = load_session_security_mode(chat_name);
    snapshot.inherited_security = snapshot.security_mode == SecurityMode::Default;
    snapshot.workspace_root = nebula_workspace_root();
    snapshot.cwd = load_session_cwd(chat_name);
    snapshot.cwd_updated_at_ms = load_session_cwd_updated_at_ms(chat_name);

    json filters = load_session_filters(chat_name);
    if (filters.contains("skills"))
        snapshot.selected_skills = json_string_vector(filters["skills"]);
    if (filters.contains("mcps"))
        snapshot.selected_mcps = json_string_vector(filters["mcps"]);

    auto [agent_name, agent_md] = load_session_agent(chat_name);
    if (!agent_name.empty())
        snapshot.agent = load_agent_file(agent_name, snapshot.cwd);
    else if (!agent_md.empty())
        snapshot.agent = parse_agent_md(agent_md);
    else {
        snapshot.agent = load_default_agent_file(snapshot.cwd);
        snapshot.default_profile = snapshot.agent.has_value();
    }

    if (snapshot.inherited_security)
        snapshot.security_mode =
            snapshot.agent ? snapshot.agent->security_mode.value_or(default_security_mode()) : default_security_mode();

    snapshot.meta = load_session_meta(chat_name);
    return snapshot;
}

} // namespace

SessionExplanation explain_session(const std::string& chat_name, bool include_tools) {
    SessionExplanation out;
    out.chat = chat_name;

    auto live = SessionManager::instance().get(chat_name);
    Session persisted;
    const Session* sess = live ? &*live : nullptr;
    out.live = live.has_value();
    if (!sess) {
        persisted = persisted_session_snapshot(chat_name);
        sess = &persisted;
    }

    out.provider = value_from(sess->effective_provider(), sess->provider.empty() ? "config" : "session");
    out.url = value_from(sess->effective_url(), sess->url.empty() ? "config" : "session");

    // "config" keeps meaning the inherited default, now the Default agent's.
    std::string model_source = "config";
    std::string model = config_get_model();
    const char* env_model = std::getenv("NUBOLS_MODEL");
    if (sess->default_profile && sess->agent && sess->agent->model && !(env_model && *env_model))
        model = *sess->agent->model;
    if (!sess->model.empty()) {
        model_source = "session";
        model = sess->model;
    } else if (sess->agent && sess->agent->model && !sess->default_profile) {
        model_source = "agent";
        model = *sess->agent->model;
    }
    if (out.provider.value == "openai-chatgpt" && model.rfind("codex/", 0) == 0)
        model.erase(0, 6);
    out.model = value_from(model, model_source);

    if (!sess->reasoning_effort.empty()) {
        out.reasoning_effort = value_from(sess->reasoning_effort, "session");
    } else if (sess->agent && sess->agent->reasoning_effort && !sess->default_profile) {
        out.reasoning_effort = value_from(*sess->agent->reasoning_effort, "agent");
    } else {
        out.reasoning_effort = value_from(sess->effective_reasoning_effort(), "config");
    }

    out.security_mode = security_mode_name(sess->security_mode);
    out.workspace_root = sess->workspace_root.empty() ? nebula_workspace_root() : sess->workspace_root;
    // Resolve persisted state on every read. The selected directory may have
    // been deleted after the session entered the in-memory cache.
    out.cwd = load_session_cwd(chat_name);
    out.cwd_updated_at_ms = sess->cwd_updated_at_ms;

    if (sess->agent && !sess->default_profile) {
        out.has_agent = true;
        out.agent = sess->agent->name.empty() ? "inline" : sess->agent->name;
        out.agent_source = sess->agent->name.empty() ? "inline" : "session";
    }

    if (sess->selected_skills) {
        out.has_skill_filter = true;
        out.selected_skills = *sess->selected_skills;
    }
    if (sess->selected_mcps) {
        out.has_mcp_filter = true;
        out.selected_mcps = *sess->selected_mcps;
    }

    out.kind = sess->meta.kind;
    out.parent_chat = sess->meta.parent_chat;
    out.purpose = sess->meta.purpose;
    out.status = sess->meta.status;
    out.terminal = sess->meta.terminal;
    out.hooks_paused = !load_config().value("hooks_enabled", true) || (!chat_name.empty() && load_session_hooks_paused(chat_name));
    if (include_tools)
        out.tools_count = sess->effective_tools_json().size();
    return out;
}

json session_explanation_json(const SessionExplanation& e) {
    json out = {{"chat", e.chat},
                {"live", e.live},
                {"provider", e.provider.value},
                {"url", e.url.value},
                {"model", e.model.value},
                {"reasoning_effort", e.reasoning_effort.value},
                {"security_mode", e.security_mode},
                {"workspace_root", e.workspace_root},
                {"cwd", e.cwd},
                {"cwd_updated_at_ms", e.cwd_updated_at_ms},
                {"tools_count", e.tools_count},
                {"hooks_paused", e.hooks_paused},
                {"sources",
                 {{"provider", value_json(e.provider)},
                  {"url", value_json(e.url)},
                  {"model", value_json(e.model)},
                  {"reasoning_effort", value_json(e.reasoning_effort)}}}};

    out["agent"] = e.has_agent ? json(e.agent) : json(nullptr);
    if (!e.agent_source.empty())
        out["agent_source"] = e.agent_source;

    if (e.has_skill_filter)
        out["selected_skills"] = e.selected_skills;
    if (e.has_mcp_filter)
        out["selected_mcps"] = e.selected_mcps;

    json meta = json::object();
    if (!e.kind.empty())
        meta["kind"] = e.kind;
    if (!e.parent_chat.empty())
        meta["parent_chat"] = e.parent_chat;
    if (!e.purpose.empty())
        meta["purpose"] = e.purpose;
    if (!e.status.empty())
        meta["status"] = e.status;
    if (e.terminal)
        meta["terminal"] = true;
    if (!meta.empty())
        out["meta"] = meta;

    return out;
}
