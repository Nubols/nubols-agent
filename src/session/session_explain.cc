#include "session/session_explain.hpp"

#include "config/agent_md.hpp"
#include "config/config.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"

#include <cstdlib>
#include <filesystem>
#include <map>
#include <optional>

struct SessionExplainBatch {
    bool initialized = false;
    bool hooks_enabled = true;
    std::string config_model;
    SecurityMode default_sec = SecurityMode::Default;
    std::map<std::pair<std::string, std::string>, std::string> resolved_cwds;
    std::map<std::string, std::optional<AgentDef>> default_agents;
    std::map<std::string, size_t> default_tools_counts;
    std::map<std::string, std::string> default_providers;
    std::map<std::string, std::string> default_urls;
    std::map<std::string, std::string> default_efforts;

    void ensure_config() {
        if (initialized)
            return;
        hooks_enabled = load_config().value("hooks_enabled", true);
        config_model = config_get_model();
        default_sec = default_security_mode();
        initialized = true;
    }

    const std::string& resolve_cwd(const std::string& raw_cwd, const std::string& workspace_root) {
        auto [it, added] = resolved_cwds.try_emplace({raw_cwd, workspace_root});
        if (added)
            it->second = resolve_session_cwd_string(raw_cwd, workspace_root);
        return it->second;
    }

    const std::optional<AgentDef>& default_agent(const std::string& cwd) {
        auto [it, added] = default_agents.try_emplace(cwd);
        if (added)
            it->second = load_default_agent_file(cwd);
        return it->second;
    }
};

std::shared_ptr<SessionExplainBatch> make_session_explain_batch() {
    return std::make_shared<SessionExplainBatch>();
}

namespace {

SessionValueExplanation value_from(const std::string& value, const std::string& source) {
    return {value, source};
}

json value_json(const SessionValueExplanation& value) {
    return {{"value", value.value}, {"source", value.source}};
}

Session persisted_session_snapshot(const std::string& chat_name, const SessionSummary& summary, SessionExplainBatch* batch) {
    Session snapshot;
    snapshot.chat_name = chat_name;

    snapshot.provider = summary.provider;
    snapshot.url = summary.url;
    snapshot.model = summary.model;
    if (snapshot.model == "default") {
        snapshot.provider.clear();
        snapshot.url.clear();
        snapshot.model.clear();
    }
    snapshot.reasoning_effort = summary.reasoning_effort;
    snapshot.security_mode = summary.security_mode;
    snapshot.inherited_security = snapshot.security_mode == SecurityMode::Default;
    snapshot.workspace_root = nebula_workspace_root();
    snapshot.cwd = batch ? batch->resolve_cwd(summary.raw_cwd, summary.workspace_root)
                         : resolve_session_cwd_string(summary.raw_cwd, summary.workspace_root);
    snapshot.cwd_updated_at_ms = summary.cwd_updated_at_ms;
    snapshot.selected_skills = summary.selected_skills;
    snapshot.selected_mcps = summary.selected_mcps;

    if (!summary.agent.empty())
        snapshot.agent = load_agent_file(summary.agent, snapshot.cwd);
    else if (!summary.agent_md.empty())
        snapshot.agent = parse_agent_md(summary.agent_md);
    else {
        snapshot.agent = batch ? batch->default_agent(snapshot.cwd) : load_default_agent_file(snapshot.cwd);
        snapshot.default_profile = snapshot.agent.has_value();
    }

    if (snapshot.inherited_security) {
        const SecurityMode fallback = batch ? batch->default_sec : default_security_mode();
        snapshot.security_mode = snapshot.agent ? snapshot.agent->security_mode.value_or(fallback) : fallback;
    }

    snapshot.meta = summary.meta;
    return snapshot;
}

} // namespace

SessionExplanation explain_session(const std::string& chat_name, bool include_tools, SessionExplainBatch* batch) {
    if (batch)
        batch->ensure_config();

    SessionExplanation out;
    out.chat = chat_name;

    auto live = SessionManager::instance().get(chat_name);
    Session persisted;
    std::optional<SessionSummary> persisted_summary;
    const Session* sess = live ? &*live : nullptr;
    out.live = live.has_value();
    if (!sess) {
        persisted_summary = load_session_summary(chat_name);
        persisted = persisted_session_snapshot(chat_name, *persisted_summary, batch);
        sess = &persisted;
    }

    const bool inherited_model =
        sess->provider.empty() && sess->url.empty() && sess->model.empty() && (!sess->agent || sess->default_profile);

    std::string eff_provider;
    if (batch && inherited_model) {
        auto [it, added] = batch->default_providers.try_emplace(sess->cwd);
        if (added)
            it->second = sess->effective_provider();
        eff_provider = it->second;
    } else {
        eff_provider = sess->effective_provider();
    }
    out.provider = value_from(eff_provider, sess->provider.empty() ? "config" : "session");

    std::string eff_url;
    if (batch && inherited_model) {
        auto [it, added] = batch->default_urls.try_emplace(sess->cwd);
        if (added)
            it->second = sess->effective_url();
        eff_url = it->second;
    } else {
        eff_url = sess->effective_url();
    }
    out.url = value_from(eff_url, sess->url.empty() ? "config" : "session");

    // "config" keeps meaning the inherited default, now the Default agent's.
    std::string model_source = "config";
    std::string model = batch ? batch->config_model : config_get_model();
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
    } else if (batch && (!sess->agent || sess->default_profile)) {
        auto [it, added] = batch->default_efforts.try_emplace(sess->cwd);
        if (added)
            it->second = sess->effective_reasoning_effort();
        out.reasoning_effort = value_from(it->second, "config");
    } else {
        out.reasoning_effort = value_from(sess->effective_reasoning_effort(), "config");
    }

    out.security_mode = security_mode_name(sess->security_mode);
    out.workspace_root = sess->workspace_root.empty() ? nebula_workspace_root() : sess->workspace_root;
    // Resolve persisted state on every read for live sessions (the directory
    // may have been deleted after entering cache); persisted snapshots just resolved it.
    out.cwd = live ? load_session_cwd(chat_name) : sess->cwd;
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
    const bool hooks_enabled = batch ? batch->hooks_enabled : load_config().value("hooks_enabled", true);
    const bool session_paused = persisted_summary ? persisted_summary->hooks_paused
                                                  : (!chat_name.empty() && load_session_hooks_paused(chat_name));
    out.hooks_paused = !hooks_enabled || session_paused;
    if (include_tools) {
        if (batch && (!sess->agent || sess->default_profile) && sess->loaded_mcps.empty()) {
            auto [it, added] = batch->default_tools_counts.try_emplace(sess->cwd, 0);
            if (added)
                it->second = sess->effective_tools_json().size();
            out.tools_count = it->second;
        } else {
            out.tools_count = sess->effective_tools_json().size();
        }
    }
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
