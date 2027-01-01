#include "agent/tool_executor.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/tool_catalog.hpp"
#include "runtime/paths.hpp"

#include "runtime/execution/approval.hpp"
#include "runtime/execution/run_registry.hpp"
#include "session/ask_first.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "util/debug_log.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <map>
#include <mutex>
#include <vector>

namespace {
struct RunningTool {
    std::string name, session, run_id;
    std::chrono::steady_clock::time_point started;
};
std::mutex running_tools_mutex;
std::map<std::string, RunningTool> running_tools;

struct RunningToolScope {
    std::string key;
    RunningToolScope(const PendingToolCall& call, const std::string& session, const std::string& run_id)
        : key(run_id + "/" + call.id) {
        std::lock_guard<std::mutex> lock(running_tools_mutex);
        running_tools[key] = {call.name, session, run_id, std::chrono::steady_clock::now()};
    }
    ~RunningToolScope() {
        std::lock_guard<std::mutex> lock(running_tools_mutex);
        running_tools.erase(key);
    }
};

std::string tool_status(const std::string& tool_name) {
    return tool_name == "update_subagent" ? "finishing" : "tool:" + tool_name;
}

json declined_result() {
    return {{"error", "What should Nubols do instead?"}, {"declined", true}};
}

json unavailable_result() {
    return {{"error", "Tool is not available in this session"}, {"error_code", "permission_denied"}};
}

std::string required_argument_error(const Tool& tool, const json& args) {
    if (!tool.schema.is_object() || !tool.schema.contains("required") || !tool.schema["required"].is_array())
        return {};
    const json properties = tool.schema.value("properties", json::object());
    for (const auto& required : tool.schema["required"]) {
        if (!required.is_string())
            continue;
        const std::string key = required.get<std::string>();
        // The description only labels the command for the user; never refuse a command for lacking it.
        if (tool.name == "bash" && key == "description")
            continue;
        const bool bash_alias =
            tool.name == "bash" && key == "cmd" && args.is_object() && !args.contains("cmd") && args.contains("command");
        if (!args.is_object() || (!args.contains(key) && !bash_alias))
            return "arg '" + key + "' is required";
        const json& value = args[bash_alias ? "command" : key];
        if (properties.is_object() && properties.contains(key) && properties[key].is_object() && properties[key].contains("type") &&
            properties[key]["type"].is_string() && properties[key]["type"] == "string" && !value.is_string())
            return "arg '" + key + "' must be a string";
    }
    return {};
}

void emit_tool_call(const RunCallbacks& callbacks, const PendingToolCall& call) {
    if (callbacks.on_tool_call_event) {
        callbacks.on_tool_call_event({call.name, call.id, call.item_id, call.args, json::object()});
    } else if (callbacks.on_tool_call) {
        callbacks.on_tool_call(call.name, call.args);
    }
}

void emit_tool_result(const RunCallbacks& callbacks, const PendingToolCall& call, const json& result) {
    if (callbacks.on_tool_result_event) {
        callbacks.on_tool_result_event({call.name, call.id, call.item_id, call.args, result});
    } else if (callbacks.on_tool_result) {
        callbacks.on_tool_result(call.name, result);
    }
}

void append_tool_result(json& messages, const PendingToolCall& call, const json& result) {
    messages.push_back({{"role", "tool_result"},
                        {"name", call.name},
                        {"id", call.id},
                        {"item_id", call.item_id},
                        {"created_at_ms", message_timestamp_ms()},
                        {"completed_at_ms", message_timestamp_ms()},
                        {"result", result}});
}

bool ask_for_tool_permission(const PendingToolCall& call, const RunCallbacks& cbs, const std::string& run_id,
                             std::atomic<bool>* stop_flag) {
    const auto* context = current_run_context();
    if (context && context->auto_accept->load())
        return true;
    const auto& kYesNo = turn_approval_options();
    int choice = -1;
    std::string prompt = "Allow tool: " + call.name + "\nArguments: " + call.args.dump();
    if (call.name == "edit_file") {
        prompt += "\nChange preview:\n- " + call.args.value("old_text", "") + "\n+ " + call.args.value("new_text", "");
    }
    if (const auto* context = current_run_context())
        prompt += "\nDirectory: " + context->working_directory;
    bool external_input = static_cast<bool>(cbs.on_user_input);

    if (external_input)
        RunRegistry::instance().set_input(run_id, prompt, kYesNo);
    if (cbs.on_user_input) {
        choice = cbs.on_user_input(prompt, kYesNo);
    } else {
        choice = RunRegistry::instance().request_input(run_id, prompt, kYesNo, stop_flag);
    }
    if (external_input)
        RunRegistry::instance().clear_input(run_id);
    RunRegistry::instance().set_status(run_id, tool_status(call.name));
    return accept_turn_approval(choice, context ? context->auto_accept : nullptr);
}

// What may run unasked where the owner approves everything else: searching the
// web, and reading the project's own files but not hidden ones, which hold keys.
bool only_looks_around(const PendingToolCall& call, const RunContext& context) {
    if (call.name == "web_search" || call.name == "list_subagents" || call.name == "update_subagent" || call.name == "load_skill")
        return true;
    if (call.name != "read_file" && call.name != "list_files" && call.name != "search_files")
        return false;
    if (!call.args.is_object() || context.working_directory.empty() ||
        (call.args.contains("include_hidden") && call.args["include_hidden"] != false))
        return false;
    const auto path = call.args.find("path");
    if (path != call.args.end() && !path->is_string())
        return false;
    ToolContext where;
    where.working_directory = context.working_directory;
    std::error_code error;
    const auto root = std::filesystem::canonical(context.working_directory, error);
    if (error)
        return false;
    const auto target =
        std::filesystem::weakly_canonical(resolve_tool_path(where, path == call.args.end() ? "." : path->get<std::string>()), error);
    if (error)
        return false;
    const auto inside = target.lexically_relative(root);
    if (inside.empty() || *inside.begin() == "..")
        return false;
    // In the whole path: the project itself may be a hidden folder.
    return std::none_of(target.begin(), target.end(), [](const auto& part) {
        return part.string().front() == '.';
    });
}

} // namespace

ToolPermissionDecision tool_permission_for_call(const Session& session, const std::string& tool_name) {
    bool available = false;
    for (const auto& definition : session.effective_tools_json()) {
        if (definition.value("name", "") == tool_name) {
            available = true;
            break;
        }
    }
    if (!available)
        return ToolPermissionDecision::Deny;

    // Bash and terminals perform their more detailed command-level confirmation internally.
    if (tool_name == "bash" || tool_name == "terminal")
        return ToolPermissionDecision::Allow;

    const std::string permission = session.check_permission(tool_name);
    if (permission == "deny")
        return ToolPermissionDecision::Deny;
    if (permission == "ask")
        return ToolPermissionDecision::Ask;
    return ToolPermissionDecision::Allow;
}

json running_tool_calls() {
    json out = json::array();
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(running_tools_mutex);
    for (const auto& [key, tool] : running_tools)
        out.push_back({{"name", tool.name},
                       {"session", tool.session},
                       {"run_id", tool.run_id},
                       {"seconds", std::chrono::duration_cast<std::chrono::seconds>(now - tool.started).count()}});
    return out;
}

ToolExecutionResult execute_tool_call(const PendingToolCall& call, json& messages, const RunCallbacks& cbs,
                                      const std::string& session_name, const std::string& run_id, std::atomic<bool>* stop_flag,
                                      RunContextScope& run_context) {
    // It may have written a skill or an agent.
    struct Changed {
        ~Changed() {
            nebula::runtime::files_changed();
        }
    } changed;
    nebula::debug::write("tool.started",
                         {{"name", call.name}, {"session", session_name}, {"run_id", run_id}, {"tool_call_id", call.id}});
    RunningToolScope running(call, session_name, run_id);
    RunRegistry::instance().set_status(run_id, "thinking");
    messages.push_back({{"role", "tool_use"},
                        {"name", call.name},
                        {"id", call.id},
                        {"item_id", call.item_id},
                        {"created_at_ms", message_timestamp_ms()},
                        {"args", call.args}});

    if (call.responses_state.is_object())
        messages.back()["responses_state"] = call.responses_state;
    emit_tool_call(cbs, call);

    auto defer_for_rules = [&] {
        const json result{
            {"status", "rules_changed"},
            {"deferred", true},
            {"error",
             "Scoped project rules changed. Review the updated rules in the system prompt and retry any still-needed tools."}};
        emit_tool_result(cbs, call, result);
        append_tool_result(messages, call, result);
        return ToolExecutionResult{};
    };
    if (run_context.context().replan_for_rules)
        return defer_for_rules();
    auto tool = nebula::runtime::find_tool(call.name, run_context.context().working_directory);
    if (!tool) {
        json result = {{"error", "unknown tool: " + call.name}};
        emit_tool_result(cbs, call, result);
        append_tool_result(messages, call, result);
        return {};
    }

    ToolPermissionDecision permission = ToolPermissionDecision::Allow;
    if (auto session = SessionManager::instance().get(session_name)) {
        Session policy_session = *session;
        policy_session.security_mode = run_context.context().security_mode;
        permission = tool_permission_for_call(policy_session, call.name);
    }

    if (permission == ToolPermissionDecision::Deny) {
        json result = unavailable_result();
        append_tool_result(messages, call, result);
        emit_tool_result(cbs, call, result);
        return {true};
    }

    if (const std::string error = required_argument_error(*tool, call.args); !error.empty()) {
        json result = {{"error", error}};
        append_tool_result(messages, call, result);
        emit_tool_result(cbs, call, result);
        return {};
    }

    if (run_context.context().track_project_rules &&
        (call.name == "read_file" || call.name == "edit_file" || call.name == "list_files" || call.name == "search_files")) {
        const auto path_arg = call.args.find("path");
        if (path_arg == call.args.end() || path_arg->is_string()) {
            ToolContext path_context;
            path_context.working_directory = run_context.context().working_directory;
            const auto path = std::filesystem::path(
                resolve_tool_path(path_context, path_arg == call.args.end() ? "." : path_arg->get<std::string>()));
            const auto directory = call.name == "read_file" || call.name == "edit_file" ? path.parent_path() : path;
            // A rule may have been edited while the model answered.
            nebula::runtime::files_changed();
            nebula::runtime::observe_rule_directory(session_name, directory.string());
            if (const auto session = SessionManager::instance().get(session_name)) {
                std::map<std::string, std::string> current_rules;
                for (const auto& rule : nebula::runtime::effective_rules(*session))
                    if (rule.source.kind == "project")
                        current_rules[rule.source.path] = rule.revision;
                if (current_rules != run_context.context().delivered_project_rules) {
                    run_context.context().replan_for_rules = true;
                    return defer_for_rules();
                }
            }
        }
    }

    // Read at each call: a phone may have written here since the turn began.
    const bool ask_first = nebula::session::asks_first(session_name) && !only_looks_around(call, run_context.context());
    if ((ask_first || permission == ToolPermissionDecision::Ask) && !ask_for_tool_permission(call, cbs, run_id, stop_flag)) {
        json result = declined_result();
        append_tool_result(messages, call, result);
        emit_tool_result(cbs, call, result);
        return {true};
    }

    RunRegistry::instance().set_status(run_id, tool_status(call.name));

    json result;
    {
        if (!cbs.on_user_input && !run_id.empty()) {
            run_context.context().input_fn = [run_id, stop_flag, tool_name = call.name, cwd = run_context.context().working_directory](
                                                 const std::string& prompt, const std::vector<std::string>& options) {
                RunRegistry::instance().set_status(run_id, "needs_input");
                int choice = RunRegistry::instance().request_input(run_id, prompt + "\nDirectory: " + cwd, options, stop_flag);
                RunRegistry::instance().set_status(run_id, tool_status(tool_name));
                return choice;
            };
        }

        ToolContext tool_context;
        tool_context.session_name = session_name;
        tool_context.run_id = run_id;
        tool_context.tool_call_id = call.id;
        tool_context.workspace_root = run_context.context().workspace_root;
        tool_context.change_ledger_root = run_context.context().change_ledger_root;
        tool_context.working_directory = run_context.context().working_directory;
        tool_context.security_mode = run_context.context().security_mode;
        tool_context.stop_flag = stop_flag;
        tool_context.input_fn = run_context.context().input_fn;
        // Approved just now: the tool need not ask again about the same call.
        tool_context.auto_accept = ask_first ? std::make_shared<std::atomic<bool>>(true) : run_context.context().auto_accept;
        if (cbs.on_tool_output)
            tool_context.output_fn = [&](const std::string& text) {
                cbs.on_tool_output(call.name, call.id, text);
            };
        try {
            result = tool->fn(call.args, tool_context);
            // Tool results must be serializable before they reach either the
            // TUI or the model request. In particular, nebula::Json rejects
            // strings containing malformed UTF-8 when dump() is called.
            (void)result.dump();
        } catch (const std::exception& error) {
            result = {{"error", "Tool execution failed: " + std::string(error.what())}};
        } catch (...) {
            result = {{"error", "Tool execution failed with an unknown exception"}};
        }

        if (result.value("skipped", false)) {
            result = declined_result();
            append_tool_result(messages, call, result);
            emit_tool_result(cbs, call, result);
            return {true};
        }

        emit_tool_result(cbs, call, result);
    }

    append_tool_result(messages, call, result);
    nebula::debug::write("tool.completed", {{"name", call.name},
                                            {"session", session_name},
                                            {"run_id", run_id},
                                            {"tool_call_id", call.id},
                                            {"error", result.contains("error")}});
    if (call.name == "update_subagent" && result.value("terminal", false))
        return {true};
    return {};
}
