#include "agent/prompt.hpp"
#include "agent/subagent.hpp"
#include "agent/tool_executor.hpp"
#include "config/builtin_agents.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/execution/run_registry.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/bash.hpp"
#include "tools/builtins.hpp"
#include "tools/registry.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <signal.h>
#include <string>
#include <thread>
#include <vector>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

class TempHome {
public:
    TempHome() {
        const char* original_home = std::getenv("HOME");
        require(original_home != nullptr && *original_home != '\0', "original HOME is available");
        std::string pattern = std::string(original_home) + "/.nubols-tool-policy-test-XXXXXX";
        char* created = mkdtemp(pattern.data());
        require(created != nullptr, "create temporary HOME");
        path_ = created;
        require(setenv("HOME", path_.c_str(), 1) == 0, "set temporary HOME");
        std::filesystem::current_path(path_);
    }

    ~TempHome() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

PendingToolCall call_for(const std::string& name) {
    return {name, "call-1", "item-1", json::object()};
}

json last_tool_result(const json& messages) {
    require(!messages.empty(), "tool execution appends messages");
    const json& message = messages.back();
    require(message.value("role", "") == "tool_result", "last execution message is a tool result");
    return message.value("result", json::object());
}

} // namespace

int main() {
    TempHome home;
    register_builtin_tools();
    std::atomic<int> executions{0};
    register_tool({"policy_probe", "Test-only policy probe", {{"type", "object"}}, [&executions](const json&) {
                       ++executions;
                       return json{{"ok", true}};
                   }});
    register_tool({"throwing_probe", "Test-only throwing tool", {{"type", "object"}}, [](const json&) -> json {
                       throw std::runtime_error("probe failure");
                   }});
    register_tool({"argument_probe",
                   "Test required argument feedback",
                   {{"type", "object"}, {"properties", {{"item", {{"type", "string"}}}}}, {"required", {"item"}}},
                   [&executions](const json&) {
                       ++executions;
                       return json{{"ok", true}};
                   }});

    Session default_session;
    default_session.chat_name = "default";
    require(tool_permission_for_call(default_session, "policy_probe") == ToolPermissionDecision::Allow,
            "default sessions can use registered native tools");

    AgentDef agent;
    agent.name = "restricted";
    agent.permissions["policy_probe"] = "allow";
    agent.permissions["edit_file"] = "ask";
    agent.permissions["read_file"] = "deny";
    agent.permissions["bash"] = "ask";
    Session restricted;
    restricted.chat_name = "restricted";
    restricted.agent = agent;

    require(tool_permission_for_call(restricted, "policy_probe") == ToolPermissionDecision::Allow, "allow permission is executable");
    require(tool_permission_for_call(restricted, "edit_file") == ToolPermissionDecision::Ask, "ask permission requires input");
    require(tool_permission_for_call(restricted, "read_file") == ToolPermissionDecision::Deny, "deny permission cannot execute");
    require(tool_permission_for_call(restricted, "write_file") == ToolPermissionDecision::Deny,
            "unadvertised native tools cannot execute");
    require(tool_permission_for_call(restricted, "bash") == ToolPermissionDecision::Allow,
            "available bash calls defer to command-level policy");
    require(tool_permission_for_call(restricted, "create_subagent") == ToolPermissionDecision::Deny,
            "configured agents must explicitly enable parent subagent tools");
    Session sandboxed = restricted;
    sandboxed.security_mode = SecurityMode::Sandbox;
    require(tool_permission_for_call(sandboxed, "edit_file") == ToolPermissionDecision::Ask,
            "sandbox mode preserves configured agent approvals");
    require(tool_permission_for_call(sandboxed, "read_file") == ToolPermissionDecision::Deny,
            "sandbox mode preserves configured agent denials");
    Session full_access = restricted;
    full_access.security_mode = SecurityMode::Full;
    require(tool_permission_for_call(full_access, "read_file") == ToolPermissionDecision::Deny,
            "full access preserves configured agent denials");
    require(tool_permission_for_call(full_access, "create_subagent") == ToolPermissionDecision::Deny,
            "full access preserves the configured agent tool list");
    AgentDef delegating_agent = agent;
    delegating_agent.permissions["create_subagent"] = "allow";
    Session delegating = restricted;
    delegating.agent = delegating_agent;
    require(tool_permission_for_call(delegating, "create_subagent") == ToolPermissionDecision::Allow,
            "configured agents can explicitly enable parent subagent tools");
    Session child = restricted;
    child.meta.kind = "subagent";
    require(tool_permission_for_call(child, "update_subagent") == ToolPermissionDecision::Allow,
            "subagent completion tool remains intrinsic to child sessions");

    SessionManager& sessions = SessionManager::instance();
    sessions.get_or_create("policy", agent);
    std::atomic<bool> stop{false};
    RunContext context;
    context.session_name = "policy";
    context.stop_flag = &stop;
    RunContextScope context_scope(std::move(context));

    RunCallbacks callbacks;
    callbacks.on_tool_call = [](const std::string&, const json&) {};
    callbacks.on_tool_result = [](const std::string&, const json&) {};

    AgentDef denied = agent;
    denied.permissions["policy_probe"] = "deny";
    sessions.set_agent("policy", denied);
    json denied_messages = json::array();
    ToolExecutionResult denied_result =
        execute_tool_call(call_for("policy_probe"), denied_messages, callbacks, "policy", "", &stop, context_scope);
    require(denied_result.return_to_caller, "denied call stops the current turn");
    require(executions.load() == 0, "denied tool function is not invoked");
    require(last_tool_result(denied_messages).value("error", "") == "Tool is not available in this session",
            "denied call records an unavailable result");

    AgentDef asking = agent;
    asking.permissions["policy_probe"] = "ask";
    sessions.set_agent("policy", asking);
    RunCallbacks declining = callbacks;
    declining.on_user_input = [](const std::string&, const std::vector<std::string>&) {
        return 2;
    };
    json declined_messages = json::array();
    ToolExecutionResult declined_result =
        execute_tool_call(call_for("policy_probe"), declined_messages, declining, "policy", "", &stop, context_scope);
    require(declined_result.return_to_caller, "declined call stops the current turn");
    require(executions.load() == 0, "declined tool function is not invoked");
    require(last_tool_result(declined_messages).value("error", "") == "What should Nubols do instead?",
            "declined call records a distinct result");

    sessions.set_agent("policy", agent);
    json allowed_messages = json::array();
    ToolExecutionResult allowed_result =
        execute_tool_call(call_for("policy_probe"), allowed_messages, callbacks, "policy", "", &stop, context_scope);
    require(!allowed_result.return_to_caller, "allowed call continues the agent loop");
    require(executions.load() == 1, "allowed tool function is invoked once");
    require(last_tool_result(allowed_messages).value("ok", false), "allowed call records the tool result");

    json throwing_messages = json::array();
    ToolExecutionResult throwing_result =
        execute_tool_call(call_for("throwing_probe"), throwing_messages, callbacks, "unrestricted", "", &stop, context_scope);
    require(!throwing_result.return_to_caller, "throwing tool returns an error to the model instead of unwinding");
    require(last_tool_result(throwing_messages).value("error", "").find("probe failure") != std::string::npos,
            "tool exception is reported as a structured error");

    sessions.get_or_create("unrestricted");
    json missing_argument_messages = json::array();
    execute_tool_call(call_for("argument_probe"), missing_argument_messages, callbacks, "unrestricted", "", &stop, context_scope);
    require(last_tool_result(missing_argument_messages).value("error", "") == "arg 'item' is required" && executions.load() == 1,
            "missing required arguments return a precise schema hint without execution");
    PendingToolCall wrong_type = call_for("argument_probe");
    wrong_type.args = {{"item", 42}};
    json wrong_type_messages = json::array();
    execute_tool_call(wrong_type, wrong_type_messages, callbacks, "unrestricted", "", &stop, context_scope);
    require(last_tool_result(wrong_type_messages).value("error", "") == "arg 'item' must be a string" && executions.load() == 1,
            "wrongly typed required arguments are rejected before execution");
    json missing_bash_messages = json::array();
    execute_tool_call(call_for("bash"), missing_bash_messages, callbacks, "unrestricted", "", &stop, context_scope);
    require(last_tool_result(missing_bash_messages).value("error", "") == "arg 'cmd' is required",
            "bash tells the model which argument its schema requires");
    PendingToolCall unlabelled_bash = call_for("bash");
    unlabelled_bash.args = {{"cmd", "true"}};
    json unlabelled_messages = json::array();
    execute_tool_call(unlabelled_bash, unlabelled_messages, callbacks, "unrestricted", "", &stop, context_scope);
    require(last_tool_result(unlabelled_messages).value("error", "").find("description") == std::string::npos,
            "a bash call without its description still runs; the description only labels it");
    const json bash_schema = ToolRegistry::instance().find("bash")->schema;
    require(bash_schema["properties"].contains("description") &&
                std::find(bash_schema["required"].begin(), bash_schema["required"].end(), json("description")) !=
                    bash_schema["required"].end(),
            "bash asks for a plain-words description of each command");
    PendingToolCall alias_call = call_for("bash");
    alias_call.args = {{"command", "pwd"}};
    json alias_messages = json::array();
    execute_tool_call(alias_call, alias_messages, callbacks, "unrestricted", "", &stop, context_scope);
    require(last_tool_result(alias_messages).value("exit_code", -1) == 0,
            "bash command alias remains valid through shared argument validation");
    json unknown_messages = json::array();
    ToolExecutionResult unknown_result =
        execute_tool_call(call_for("missing_tool"), unknown_messages, callbacks, "unrestricted", "", &stop, context_scope);
    require(!unknown_result.return_to_caller, "unknown tool result returns to the model");
    require(last_tool_result(unknown_messages).value("error", "") == "unknown tool: missing_tool",
            "unknown tools have a distinct result");

    std::vector<std::thread> registry_writers;
    for (int worker = 0; worker < 4; ++worker) {
        registry_writers.emplace_back([worker] {
            for (int i = 0; i < 100; ++i) {
                const std::string name = "concurrent_tool_" + std::to_string(worker) + "_" + std::to_string(i);
                register_tool({name, "concurrent test", {{"type", "object"}}, [](const json&) {
                                   return json{{"ok", true}};
                               }});
                require(ToolRegistry::instance().find(name).has_value(), "concurrently registered tool can be found");
            }
        });
    }
    for (auto& thread : registry_writers)
        thread.join();
    require(ToolRegistry::instance().definitions().size() >= 400, "registry snapshot includes concurrent registrations");

    const std::filesystem::path agents_dir = std::filesystem::path(nebula_dir()) / "agents";
    std::filesystem::create_directories(agents_dir);
    {
        std::ofstream agent_file(agents_dir / "named.md");
        agent_file << "---\ndescription: Named test agent\n---\n\nTest prompt\n";
    }
    auto set_agent_tool = ToolRegistry::instance().find("set_agent");
    require(set_agent_tool.has_value(), "set_agent tool is registered explicitly");
    ToolContext set_agent_context;
    set_agent_context.session_name = "policy";
    json set_agent_result = set_agent_tool->fn({{"agent", "named"}}, set_agent_context);
    require(set_agent_result.value("agent", "") == "named", "set_agent reports the named agent before moving its definition");

    auto bash_tool = ToolRegistry::instance().find("bash");
    require(bash_tool.has_value(), "bash is registered through the built-in entry point");
    const auto no_input = bash_tool->fn({{"cmd", "pwd && ls -la"}}, ToolContext{});
    require(no_input.value("error", "").find("requires approval") != std::string::npos,
            "Bash without an input adapter returns an approval error instead of opening terminal UI");
    std::string approval_prompt;
    ToolContext approval_context;
    approval_context.input_fn = [&approval_prompt](const std::string& prompt, const std::vector<std::string>&) {
        approval_prompt = prompt;
        return 2;
    };
    bash_tool->fn({{"cmd", "pwd && ls -la"}}, approval_context);
    require(approval_prompt == "Allow tool: Bash\n\nRun command: pwd && ls -la",
            "HTTP bash approval keeps a separate title and command body");
    {
        const auto run_id = RunRegistry::instance().start("approval-test", "http", "approval test");
        ToolContext turn_context;
        turn_context.run_id = run_id;
        turn_context.auto_accept = std::make_shared<std::atomic<bool>>(false);
        int approvals = 0;
        turn_context.input_fn = [&](const auto&, const auto& options) {
            ++approvals;
            require(options.size() == 3 && options[1] == "Yes, and auto-accept for this turn",
                    "TUI approval offers turn-scoped auto accept");
            return 1;
        };
        require(bash_tool->fn({{"cmd", "printf first && printf approval"}}, turn_context).value("exit_code", -1) == 0,
                "first approved command runs");
        require(bash_tool->fn({{"cmd", "printf second && printf approval"}}, turn_context).value("exit_code", -1) == 0 &&
                    approvals == 1,
                "later commands in the same turn run without prompts");
        turn_context.auto_accept = std::make_shared<std::atomic<bool>>(false);
        bash_tool->fn({{"cmd", "printf next && printf turn"}}, turn_context);
        require(approvals == 2, "a fresh turn does not reuse approvals");
        RunRegistry::instance().finish(run_id, "done");
    }
    {
        ToolContext failing_renderer;
        failing_renderer.security_mode = SecurityMode::Full;
        failing_renderer.output_fn = [](const std::string&) {
            throw std::runtime_error("fixture renderer failure");
        };
        bool threw = false;
        try {
            bash_tool->fn({{"cmd", "echo $$ > exception-shell.pid; echo ready; sleep 60"}}, failing_renderer);
        } catch (const std::runtime_error&) {
            threw = true;
        }
        require(threw, "adapter failure propagates");
        std::ifstream pid_file("exception-shell.pid");
        int pid = 0;
        pid_file >> pid;
        require(pid > 1 && kill(pid, 0) != 0 && errno == ESRCH, "adapter exception terminates and reaps command");
        std::filesystem::remove("exception-shell.pid");
        shutdown_bash_processes();
    }
    ToolContext full_bash_context;
    full_bash_context.security_mode = SecurityMode::Full;
    json alias_bash = bash_tool->fn({{"command", "printf alias-ok"}}, full_bash_context);
    require(alias_bash.value("exit_code", -1) == 0 && alias_bash.value("output", "") == "alias-ok",
            "bash accepts the model's command alias through the same execution path");
    json conflicting_bash = bash_tool->fn({{"cmd", "printf first"}, {"command", "printf second"}}, full_bash_context);
    require(conflicting_bash.value("error", "").find("conflicting") != std::string::npos, "bash rejects ambiguous command arguments");
    json invalid_bash = bash_tool->fn({{"command", 42}}, full_bash_context);
    require(invalid_bash.value("error", "") == "arg 'cmd' is required", "bash rejects non-string command arguments without throwing");
    add_unsafe_pattern("echo *");
    json blocked_bash = bash_tool->fn({{"cmd", "echo blocked"}}, ToolContext{});
    require(blocked_bash.value("error", "").find("blocked") != std::string::npos, "unsafe command globs block matching commands");
    add_safe_pattern("printf *");
    const std::filesystem::path compound_marker = home.path() / "compound-marker";
    json compound_bash = bash_tool->fn({{"cmd", "printf safe; touch " + compound_marker.string()}}, ToolContext{});
    require(compound_bash.contains("error") && !std::filesystem::exists(compound_marker),
            "safe command prefixes do not approve compound shell commands");

    const auto sandbox_workspace = home.path() / "sandbox-workspace";
    const auto sandbox_outside = home.path() / "sandbox-outside.txt";
    const auto sandbox_package_root = home.path() / ".local" / "share" / "mamba";
    std::filesystem::create_directories(sandbox_workspace);
    std::filesystem::create_directories(sandbox_package_root);
    AgentDef bash_agent;
    bash_agent.permissions["bash"] = "allow";
    sessions.get_or_create("sandbox-bash", bash_agent);
    sessions.set_security_mode("sandbox-bash", SecurityMode::Sandbox);
    ToolContext sandbox_context;
    sandbox_context.session_name = "sandbox-bash";
    sandbox_context.workspace_root = sandbox_workspace.string();
    sandbox_context.working_directory = sandbox_workspace.string();
    sandbox_context.security_mode = SecurityMode::Sandbox;
    json blocked_write = bash_tool->fn({{"cmd", "touch '" + sandbox_outside.string() + "'"}}, sandbox_context);
    require(blocked_write.value("exit_code", 0) != 0 && !std::filesystem::exists(sandbox_outside),
            "sandboxed bash cannot write outside the workspace");
    const auto sandbox_inside = sandbox_workspace / "inside.txt";
    json allowed_write = bash_tool->fn({{"cmd", "touch '" + sandbox_inside.string() + "'"}}, sandbox_context);
    require(allowed_write.value("exit_code", -1) == 0 && std::filesystem::exists(sandbox_inside),
            "sandboxed bash can write inside the workspace");
    json dev_null_write = bash_tool->fn({{"cmd", "printf git-ready > /dev/null"}}, sandbox_context);
    require(dev_null_write.value("exit_code", -1) == 0, "sandboxed bash can write to /dev/null");
    json git_version = bash_tool->fn({{"cmd", "git --version"}}, sandbox_context);
    require(git_version.value("exit_code", -1) == 0 && git_version.value("output", "").find("git version") != std::string::npos,
            "git --version works in the sandbox");
    json git_init = bash_tool->fn({{"cmd", "git init git-sandbox-test"}}, sandbox_context);
    require(git_init.value("exit_code", -1) == 0 && std::filesystem::exists(sandbox_workspace / "git-sandbox-test" / ".git"),
            "git init works in the sandbox");
    json package_write =
        bash_tool->fn({{"cmd", "touch '" + (sandbox_package_root / "package-cache-marker").string() + "'"}}, sandbox_context);
    require(package_write.value("exit_code", -1) == 0 && std::filesystem::exists(sandbox_package_root / "package-cache-marker"),
            "sandboxed bash can write only to the persistent package prefix");
    std::filesystem::remove_all(sandbox_package_root);
    std::filesystem::create_directory_symlink(home.path(), sandbox_package_root);
    json package_symlink_escape =
        bash_tool->fn({{"cmd", "touch '" + (sandbox_package_root / "package-symlink-escape").string() + "'"}}, sandbox_context);
    require(package_symlink_escape.value("exit_code", 0) != 0 && !std::filesystem::exists(home.path() / "package-symlink-escape"),
            "sandbox rejects a package prefix redirected through a symlink");

    const auto full_outside = home.path() / "full-outside.txt";
    ToolContext full_context;
    full_context.security_mode = SecurityMode::Full;
    full_context.workspace_root = sandbox_workspace.string();
    json full_write = bash_tool->fn({{"cmd", "touch '" + full_outside.string() + "'"}}, full_context);
    require(full_write.value("exit_code", -1) == 0 && std::filesystem::exists(full_outside),
            "full access bash bypasses approvals and workspace restrictions");

    const auto project_directory = sandbox_workspace / "python-scripting";
    std::filesystem::create_directories(project_directory);
    ToolContext project_bash_context;
    project_bash_context.security_mode = SecurityMode::Full;
    project_bash_context.workspace_root = project_directory.string();
    project_bash_context.working_directory = project_directory.string();
    json project_pwd = bash_tool->fn({{"cmd", "pwd"}}, project_bash_context);
    require(project_pwd.value("exit_code", -1) == 0 && project_pwd.value("output", "") == project_directory.string() + "\n",
            "bash starts in the session working directory");
    json project_relative_write = bash_tool->fn({{"cmd", "touch relative-from-bash.txt"}}, project_bash_context);
    require(project_relative_write.value("exit_code", -1) == 0 &&
                std::filesystem::exists(project_directory / "relative-from-bash.txt"),
            "bash resolves relative paths from the session working directory");

    std::atomic<bool> stop_bash{false};
    ToolContext cancelled_bash_context = full_context;
    cancelled_bash_context.working_directory = sandbox_workspace.string();
    cancelled_bash_context.stop_flag = &stop_bash;
    const auto detached_pid_file = sandbox_workspace / "cancelled-descendant.pid";
    std::thread cancel_bash([&stop_bash]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        stop_bash.store(true, std::memory_order_release);
    });
    const auto cancellation_started = std::chrono::steady_clock::now();
    json cancelled_bash = bash_tool->fn({{"cmd", "setsid sh -c 'trap \"\" TERM; sleep 30' & "
                                                 "echo $! > cancelled-descendant.pid; wait"}},
                                        cancelled_bash_context);
    cancel_bash.join();
    const auto cancellation_elapsed = std::chrono::steady_clock::now() - cancellation_started;
    require(cancelled_bash.value("cancelled", false) && cancelled_bash.value("exit_code", 0) == 130,
            "stop cancels an active bash command");
    require(cancellation_elapsed < std::chrono::seconds(3), "bash cancellation releases the caller promptly");
    std::ifstream detached_pid_input(detached_pid_file);
    pid_t detached_pid = -1;
    detached_pid_input >> detached_pid;
    require(detached_pid > 0, "cancellation test recorded its setsid descendant");
    bool descendant_gone = false;
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (kill(detached_pid, 0) != 0 && errno == ESRCH) {
            descendant_gone = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    require(descendant_gone, "bash cancellation kills descendants that created a new session");

    auto control_tool = ToolRegistry::instance().find("control_subagent");
    require(control_tool.has_value(), "subagent control tool is registered");

    const auto parent_project = home.path() / "same-project";
    std::filesystem::create_directories(parent_project);
    SessionManager::instance().get_or_create("parent-project");
    std::string resolved_project;
    std::string cwd_error;
    require(save_session_cwd("parent-project", parent_project.string(), resolved_project, cwd_error), "set parent project cwd");
    SessionManager::instance().set_cwd("parent-project", resolved_project);
    SessionManager::instance().set_runtime("parent-project", "openai", "http://127.0.0.1:12345/v1/chat/completions", "parent-override",
                                           "low");
    require(!inherited_subagent_agent("parent-project"),
            "a parent without a profile creates a standard (no-profile) subagent session");
    sessions.set_agent("restricted-parent", denied);
    const auto restricted_child = inherited_subagent_agent("restricted-parent");
    require(restricted_child && restricted_child->permissions == denied.permissions && !restricted_child->hooks,
            "a restricted parent passes its own profile on, without hooks, so tools never widen");
    auto create_tool = ToolRegistry::instance().find("create_subagent");
    require(create_tool.has_value(), "create_subagent tool is registered");
    ToolContext create_context;
    create_context.session_name = "parent-project";
    json created_child = create_tool->fn({{"name", "same project"}, {"task", "inspect files"}, {"start", false}}, create_context);
    require(created_child.value("ok", false), "create inactive child session");
    const std::string child_project = created_child.value("chat", "");
    require(!child_project.empty() && load_session_cwd(child_project) == resolved_project,
            "subagent inherits and persists the parent project cwd");

    const auto child_runtime = SessionManager::instance().get(child_project);
    require(child_runtime && child_runtime->effective_provider() == "openai" &&
                child_runtime->effective_model() == "parent-override" &&
                child_runtime->effective_url() == "http://127.0.0.1:12345/v1/chat/completions" &&
                child_runtime->effective_reasoning_effort() == "low",
            "child inherits complete parent runtime overrides");
    require(child_runtime && child_runtime->default_profile, "an implicit subagent runs as a standard session");
    SessionManager::instance().remove(child_project);
    const auto reopened_child = SessionManager::instance().get_or_create(child_project);
    require(reopened_child.effective_model() == "parent-override" &&
                reopened_child.effective_url() == "http://127.0.0.1:12345/v1/chat/completions",
            "child runtime inheritance survives reopening");
    json picked = create_tool->fn({{"name", "cheap search"},
                                   {"task", "find callers"},
                                   {"model", "claude-agent/claude-haiku-4-5"},
                                   {"reasoning_effort", "high"},
                                   {"context", "Callers live in src/tools/*.cc (checked lines 1-40)."},
                                   {"start", false}},
                                  create_context);
    const auto picked_runtime = SessionManager::instance().get(picked.value("chat", ""));
    require(picked_runtime && picked_runtime->effective_provider() == "claude-agent" &&
                picked_runtime->effective_model() == "claude-haiku-4-5" && picked_runtime->effective_reasoning_effort() == "high",
            "the parent can pick a subagent's model and effort");
    require(load_chat(picked.value("chat", ""))[0].value("content", "").find("Known context from the parent") != std::string::npos,
            "the parent's known context reaches the child prompt");
    require(create_tool->fn({{"name", "bad"}, {"task", "x"}, {"model", "no-such-model"}, {"start", false}}, create_context)
                .contains("error"),
            "an unknown subagent model is refused");
    require(create_tool->fn({{"name", "bad"}, {"task", "x"}, {"reasoning_effort", "huge"}, {"start", false}}, create_context)
                .contains("error"),
            "an invalid subagent effort is refused");

    SessionMeta child_meta;
    child_meta.kind = "subagent";
    child_meta.parent_chat = "parent-control";
    child_meta.purpose = "test control";
    child_meta.status = "working";
    save_session_meta("child-control", child_meta);
    ToolContext parent_context;
    parent_context.session_name = "parent-control";

    SessionManager::instance().get_or_create("child-control");
    auto list_tool = ToolRegistry::instance().find("list_subagents");
    require(list_tool.has_value(), "list_subagents is registered");
    const auto implicit_parent = list_tool->fn({{"parent", ""}}, parent_context);
    require(implicit_parent.value("parent", "") == "parent-control" && implicit_parent["subagents"].size() == 1,
            "empty optional parent defaults to the active session");
    child_meta.summary = "Running checks";
    child_meta.status = "exploring";
    finish_subagent_meta(child_meta, false, true, "");
    require(child_meta.status == "cancelled" && child_meta.terminal && is_subagent_terminal_state("cancelled") &&
                child_meta.summary.find("cancelled") != std::string::npos &&
                child_meta.summary.find("Last progress: Running checks") != std::string::npos,
            "cancelled child has a terminal cancellation summary and labelled last progress");
    SessionMeta paused_meta;
    paused_meta.summary = "Edited three files";
    finish_subagent_meta(paused_meta, false, false, "Run paused: time budget reached.", "time_budget");
    require(paused_meta.status == "paused" && paused_meta.terminal &&
                paused_meta.summary.find("action=continue") != std::string::npos &&
                paused_meta.summary.find("Last progress: Edited three files") != std::string::npos,
            "a budget stop is a resumable pause, not a failure");
    SessionMeta timed_out_meta;
    finish_subagent_meta(timed_out_meta, false, true, "Run paused: it reached its time limit of 30 minutes.", "time_budget");
    require(timed_out_meta.status == "paused" && timed_out_meta.summary.find("time limit") != std::string::npos &&
                timed_out_meta.summary.find("cancelled") == std::string::npos,
            "a time limit stop is reported as a pause even though it set the stop flag");
    SessionMeta failed_meta;
    finish_subagent_meta(failed_meta, false, false, "provider error", "provider_error");
    require(failed_meta.status == "failed", "other errors still fail");
    save_session_meta("child-control", child_meta);
    const auto final_list = list_tool->fn(json::object(), parent_context);
    require(final_list["subagents"][0].value("report", "") == child_meta.summary, "subagent listing exposes the complete report");
    require(final_list["subagents"][0].contains("tool_calls"), "subagent listing shows the child's tool-call count");
    const auto child_prompt = build_subagent_initial_messages("parent-control", "Investigate and cite files")[0].value("content", "");
    require(child_prompt.find("immediately ends your execution") != std::string::npos &&
                child_prompt.find("file/line references") != std::string::npos,
            "child prompt requires the final deliverable before terminating");
    const auto notice = subagent_terminal_prompt("child-control", child_meta);
    json observed_history = json::array({{{"role", "tool_result"}, {"name", "list_subagents"}, {"result", final_list}}});
    require(subagent_completion_observed(observed_history, "subagent:child-control", notice),
            "polled exact terminal completion is already consumed");
    require(!subagent_completion_observed(json::array(), "subagent:child-control", notice),
            "unobserved completion still wakes the parent");
    stamp_subagent_completion(child_meta);
    require(!subagent_completion_observed(observed_history, "subagent:child-control",
                                          subagent_terminal_prompt("child-control", child_meta)),
            "new completion with identical summary is not suppressed");
    require(load_session_meta("child-control").completion_id == final_list["subagents"][0].value("completion_id", ""),
            "completion identity survives storage");
    child_meta.terminal = false;
    child_meta.status = "working";
    child_meta.completion_id.clear();
    save_session_meta("child-control", child_meta);
    require(control_tool->fn({{"chat", "child-control"}, {"action", "continue"}}, parent_context).value("error", "") ==
                "subagent is still running",
            "continue refuses a child that is still running");

    auto child_cancel = std::make_shared<std::atomic<bool>>(false);
    std::string cancel_run = RunRegistry::instance().start("child-control", "subagent", "test", "", child_cancel);
    json cancelled = control_tool->fn({{"chat", "child-control"}, {"action", "cancel"}}, parent_context);
    require(cancelled.value("state", "") == "cancelling" && child_cancel->load(),
            "control_subagent cancels an owned active child run");
    RunRegistry::instance().finish(cancel_run, "cancelled");
    const auto runs_after_cancel = RunRegistry::instance().snapshot();
    require(std::none_of(runs_after_cancel.begin(), runs_after_cancel.end(),
                         [&](const RunInfo& run) {
                             return run.run_id == cancel_run;
                         }),
            "cancelled runs leave no resumable runtime entry");

    std::string input_run = RunRegistry::instance().start("child-control", "subagent", "test input");
    RunRegistry::instance().set_input(input_run, "Continue?", {"Yes", "No"});
    json responded = control_tool->fn({{"chat", "child-control"}, {"action", "respond_input"}, {"choice", 1}}, parent_context);
    require(responded.value("selected", "") == "No", "control_subagent responds to waiting child input by option index");
    RunRegistry::instance().finish(input_run, "done");

    require(!ToolRegistry::instance().find("add"), "obsolete add tool is absent");
    require(!ToolRegistry::instance().find("echo"), "obsolete echo tool is absent");
    require(!ToolRegistry::instance().find("write_file"), "blind write_file tool is replaced by edit_file");

    require(setenv("NUBOLS_SYSTEM_CONTEXT",
                   "Memory reservation: 512 MiB\nMemory hard limit: 2 GiB\n"
                   "micromamba install -y -n base PACKAGE\n"
                   "host expose NAME PORT",
                   1) == 0,
            "set external system context");
    json definitions = ToolRegistry::instance().definitions();
    const std::string prompt = build_hard_prompt(bundled_instructions(), "test-model");
    require(prompt.find("## Available Tools") == std::string::npos && prompt.find("### bash") == std::string::npos,
            "tools reach providers natively; the system prompt does not repeat them");
    require(prompt.find("Ask the user to run /agent configurer") != std::string::npos &&
                prompt.find("do not ask the user to switch again") != std::string::npos,
            "system prompt routes configuration to Configurer without recursive switching");
    require(prompt.find("Current model: test-model.") != std::string::npos && prompt.find("{{") == std::string::npos &&
                std::string(bundled_instructions()).find("{{date}}") == std::string::npos,
            "the shipped instructions name the model and leave out the date, which would miss the cache every day");
    require(prompt.find("Prefer the most specific native tool available") != std::string::npos,
            "system prompt prefers purpose-built native tools");
    require(prompt.find("Do not use Bash or Python merely to re-inspect data") != std::string::npos,
            "system prompt prevents redundant shell inspection");
    require(prompt.find("smallest unique old_text") != std::string::npos, "system prompt requires minimal exact edits");
    require(prompt.find("question can be asked with a simple command") == std::string::npos,
            "system prompt no longer encourages command-first behavior");
    require(prompt.find("## External Runtime Context") != std::string::npos &&
                prompt.find("Memory hard limit: 2 GiB") != std::string::npos &&
                prompt.find("micromamba install -y -n base PACKAGE") != std::string::npos &&
                prompt.find("host expose NAME PORT") != std::string::npos,
            "opaque host context is appended to every hard prompt");
    unsetenv("NUBOLS_SYSTEM_CONTEXT");

    auto edit_definition = std::find_if(definitions.begin(), definitions.end(), [](const json& definition) {
        return definition.value("name", "") == "edit_file";
    });
    require(edit_definition != definitions.end() &&
                edit_definition->value("description", "").find("smallest unique exact text span") != std::string::npos,
            "edit tool description tells the model to preserve unrelated bytes");

    for (std::size_t i = 1; i < definitions.size(); ++i)
        require(definitions[i - 1].value("name", "") <= definitions[i].value("name", ""),
                "tool definitions have deterministic name order");

    register_builtin_tools();
    require(ToolRegistry::instance().find("set_agent").has_value(),
            "registration retains opt-in tools for switching agents without restart");
    require(tool_permission_for_call(Session{}, "set_agent") == ToolPermissionDecision::Deny,
            "unrestricted default sessions cannot execute configuration tools");

    {
        sessions.set_agent("policy", asking);
        const auto run_id = RunRegistry::instance().start("policy", "http", "cross-tool approval");
        context_scope.context().auto_accept->store(false);
        int approvals = 0;
        RunCallbacks accepting = callbacks;
        accepting.on_user_input = [&](const auto&, const auto& options) {
            ++approvals;
            require(options.size() == 3, "generic permission uses turn approval choices");
            return 1;
        };
        json history = json::array();
        execute_tool_call(call_for("policy_probe"), history, accepting, "policy", run_id, &stop, context_scope);
        execute_tool_call(call_for("policy_probe"), history, accepting, "policy", run_id, &stop, context_scope);
        require(approvals == 1, "generic permission prompts share the same turn-local approval flag");
        sessions.set_agent("policy", denied);
        const auto denied_with_approval =
            execute_tool_call(call_for("policy_probe"), history, accepting, "policy", run_id, &stop, context_scope);
        require(denied_with_approval.return_to_caller && last_tool_result(history).contains("error"),
                "turn approval does not expose explicitly denied tools");
        context_scope.context().auto_accept->store(false);
        RunRegistry::instance().finish(run_id, "done");
    }
    std::cout << "PASS: tool permissions and registry\n";
    return 0;
}
