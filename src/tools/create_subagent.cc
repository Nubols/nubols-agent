#include "agent/subagent.hpp"
#include "config/agent_md.hpp"
#include "remote/model_catalog.hpp"
#include "runtime/execution/run_service.hpp"
#include "session/ask_first.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"

static json run(const json& args, const ToolContext& context) {
    std::string name = args.value("name", "");
    std::string task = args.value("task", "");
    if (name.empty())
        return {{"error", "name is required"}};
    if (task.empty())
        return {{"error", "task is required"}};

    std::string parent = context.session_name;
    if (parent.empty())
        return {{"error", "no active parent session"}};

    SessionMeta parent_meta = load_session_meta(parent);
    if (parent_meta.kind == "subagent")
        return {{"error", "subagents are limited to one level"}};

    bool explicit_agent = args.contains("agent") && args["agent"].is_string() && !args["agent"].get<std::string>().empty();
    std::string agent_name = explicit_agent ? args.value("agent", "") : "";
    std::optional<AgentDef> agent;
    if (explicit_agent) {
        agent = load_agent_file(agent_name);
        if (!agent)
            return {{"error", "agent not found: " + agent_name}};
    } else {
        agent = inherited_subagent_agent(parent);
    }

    // The parent may pick the child's model and effort; unset copies its own.
    json runtime_override = json::object();
    if (const std::string model = args.value("model", ""); !model.empty()) {
        const auto route = find_runtime_model(model);
        if (!route)
            return {{"error", "unknown model: " + model +
                                  ". Use a provider-prefixed model id from the model list, "
                                  "such as the parent's own provider (e.g. claude-agent/<model>), or omit model."}};
        runtime_override["provider"] = route->provider;
        runtime_override["url"] = route->url;
        runtime_override["model"] = route->slug;
    }
    if (const std::string effort = args.value("reasoning_effort", ""); !effort.empty()) {
        if (!valid_reasoning_effort(effort))
            return {{"error", "invalid reasoning_effort: " + effort}};
        runtime_override["reasoning_effort"] = effort;
    }

    json messages = build_subagent_initial_messages(parent, task, nullptr, args.value("context", ""));
    SessionMeta meta;
    meta.kind = "subagent";
    meta.parent_chat = parent;
    meta.purpose = task;
    meta.status = "working";

    const auto settings = subagent_initial_settings(parent, meta, agent, !explicit_agent, runtime_override);
    const auto child = create_subagent_chat("sub-" + subagent_slugify(name, "task"), messages, settings);
    SessionManager::instance().get_or_create(child);
    if (nebula::session::asks_first(parent))
        nebula::session::set_ask_first(child, true);

    bool auto_start = args.value("start", true);
    if (auto_start)
        RunService::start_subagent(child);

    return {{"ok", true},
            {"chat", child},
            {"parent", parent},
            {"agent", agent ? (agent->name.empty() ? "parent profile" : agent->name) : "default"},
            {"started", auto_start}};
}

void register_create_subagent_tool() {
    register_tool(
        {"create_subagent",
         "Create a one-level subagent for a delegated task. The subagent "
         "gets a small parent context packet, has its own chat history, and runs "
         "asynchronously without adding its full transcript to the parent. Use a "
         "short explicit name when delegating so results are easy to track. "
         "Delegate independent or parallel work, or reading-heavy work whose result is a short report. Do the work "
         "yourself when it is a large, tightly connected change you would review line by line anyway, or when you "
         "already hold most of the context: a child starts without your context and re-reads what it is not given. "
         "Pass what you already know in context, and prefer control_subagent continue over re-delegating a task.",
         {{"type", "object"},
          {"properties",
           {{"name", {{"type", "string"}, {"description", "Short human-readable child name. It will be sanitized and deduplicated."}}},
            {"task", {{"type", "string"}, {"description", "Task delegated to the subagent."}}},
            {"agent",
             {{"type", "string"},
              {"description", "Optional existing agent profile name. Omit it for a standard session with the parent's model, "
                              "effort and security mode (a parent running a named profile passes that profile on); do not "
                              "invent a profile name."}}},
            {"context",
             {{"type", "string"},
              {"description", "What you already know that the child should not re-derive: file paths with line ranges, "
                              "findings, decisions and constraints."}}},
            {"model",
             {{"type", "string"},
              {"description", "Optional provider-prefixed model id (e.g. a cheaper model for searches). Omit to use "
                              "the parent's model."}}},
            {"reasoning_effort",
             {{"type", "string"},
              {"description", "Optional effort: a value the model supports (e.g. low, medium, high, max)."
                              " Omit to use the parent's."}}},
            {"start", {{"type", "boolean"}, {"description", "Whether to start the subagent immediately. Defaults to true."}}}}},
          {"required", json::array({"name", "task"})}},
         run});
}
