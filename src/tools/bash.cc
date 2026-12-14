#include "tools/bash.hpp"
#include "config/config.hpp"
#include "runtime/execution/approval.hpp"
#include "runtime/execution/command_owner.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/steering.hpp"
#include "security/security_mode.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/command_output.hpp"
#include "tools/registry.hpp"
#include "tools/terminals.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include "util/glob.hpp"
#include <mutex>
#include <poll.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

// ---- Safety config ----

static const std::vector<std::string> kDefaultSafe = {
    "ls", "cat",  "pwd",    "echo",  "which", "find",       "grep",    "head",     "tail",
    "wc", "date", "whoami", "uname", "ps",    "git status", "git log", "git diff", "git branch",
};

static const std::vector<std::string> kDefaultUnsafe = {
    "rm",    "sudo", "dd",      "mkfs",     "chmod",  "chown",  "mv",       "curl",      "wget",       "ssh",       "scp",
    "rsync", "kill", "killall", "shutdown", "reboot", "passwd", "git push", "git reset", "git rebase", "git clean",
};

static bool pat_matches(const std::string& cmd, const std::string& pattern) {
    if (cmd.size() < pattern.size())
        return false;
    if (cmd.substr(0, pattern.size()) != pattern)
        return false;
    return cmd.size() == pattern.size() || cmd[pattern.size()] == ' ';
}

static bool matches_prefix(const std::string& cmd, const std::vector<std::string>& list) {
    return std::any_of(list.begin(), list.end(), [&](const std::string& p) {
        return pat_matches(cmd, p);
    });
}

static std::string trim_command(std::string cmd) {
    auto non_space = [](unsigned char ch) {
        return !std::isspace(ch);
    };
    cmd.erase(cmd.begin(), std::find_if(cmd.begin(), cmd.end(), non_space));
    cmd.erase(std::find_if(cmd.rbegin(), cmd.rend(), non_space).base(), cmd.end());
    return cmd;
}

static bool matches_glob(const std::string& cmd, const std::vector<std::string>& patterns) {
    return std::any_of(patterns.begin(), patterns.end(), [&](const std::string& pattern) {
        return nebula::util::glob_match(pattern, cmd, false);
    });
}

static bool contains_shell_control(const std::string& cmd) {
    bool single = false;
    bool dbl = false;
    bool escape = false;
    for (std::size_t i = 0; i < cmd.size(); ++i) {
        const char ch = cmd[i];
        if (escape) {
            escape = false;
            continue;
        }
        if (ch == '\\' && !single) {
            escape = true;
            continue;
        }
        if (ch == '\'' && !dbl) {
            single = !single;
            continue;
        }
        if (ch == '"' && !single) {
            dbl = !dbl;
            continue;
        }
        if (single)
            continue;
        if (ch == '`' || ch == '\n' || ch == '\r')
            return true;
        if (ch == '$' && i + 1 < cmd.size() && cmd[i + 1] == '(')
            return true;
        if (!dbl && (ch == ';' || ch == '|' || ch == '&' || ch == '<' || ch == '>'))
            return true;
    }
    return single || dbl || escape;
}

static std::vector<std::string> json_to_vec(const json& arr) {
    std::vector<std::string> v;
    for (auto& item : arr)
        v.push_back(item.get<std::string>());
    return v;
}

enum class CommandSafety { Safe, Unsafe, Ask, Blocked };

static CommandSafety check_command(const std::string& cmd) {
    json cfg = load_config();
    auto user_unsafe = json_to_vec(cfg.value("unsafe_commands", json::array()));
    auto user_safe = json_to_vec(cfg.value("safe_commands", json::array()));
    const std::string trimmed = trim_command(cmd);

    if (matches_glob(trimmed, user_unsafe))
        return CommandSafety::Blocked;
    if (contains_shell_control(trimmed))
        return CommandSafety::Ask;
    if (matches_glob(trimmed, user_safe))
        return CommandSafety::Safe;
    if (matches_prefix(trimmed, kDefaultUnsafe))
        return CommandSafety::Unsafe;
    if (matches_prefix(trimmed, kDefaultSafe))
        return CommandSafety::Safe;
    return CommandSafety::Ask;
}

void add_safe_pattern(const std::string& pattern) {
    update_config([&](json& cfg) {
        if (!cfg.contains("safe_commands") || !cfg["safe_commands"].is_array())
            cfg["safe_commands"] = json::array();
        cfg["safe_commands"].push_back(pattern);
    });
}

void add_unsafe_pattern(const std::string& pattern) {
    update_config([&](json& cfg) {
        if (!cfg.contains("unsafe_commands") || !cfg["unsafe_commands"].is_array())
            cfg["unsafe_commands"] = json::array();
        cfg["unsafe_commands"].push_back(pattern);
    });
}

// ---- Execution ----

namespace {

// The UI's live view of a running command; the model gets the shortened result.
constexpr std::size_t kMaximumStreamBytes = 16 * 1024;
constexpr int kDefaultTimeoutSeconds = 120;
constexpr int kMaximumTimeoutSeconds = 1800;

struct ExecOptions {
    int timeout_seconds = kDefaultTimeoutSeconds;
    bool background = false;    // start in a background terminal right away
    bool may_background = true; // false: stop at the time limit (user shell commands)
    std::string description;    // shown with its terminal if it moves to the background
};

json finished_json(Terminal& terminal, const std::string& note = "", int exit_code = -2) {
    const auto result = terminals::command_result(terminal);
    // Commands may emit binary data, or the preview may end inside a UTF-8
    // character. Keep the raw log intact and make only the JSON preview safe.
    const std::string text = result.output + note;
    json value = {{"output", json::parse(json(text).dump(-1, ' ', false, json::error_handler_t::replace))},
                  {"exit_code", exit_code == -2 ? result.exit_code : exit_code}};
    if (!result.log_path.empty())
        value["log_path"] = result.log_path;
    if (result.output_truncated)
        value["output_truncated"] = true;
    return value;
}

json exec_cmd(const std::string& cmd, const ToolContext& context, const ExecOptions& options) {
    TerminalSpec spec;
    spec.chat = context.session_name;
    spec.command = cmd;
    spec.description = options.description;
    spec.working_directory = context.working_directory;
    spec.workspace_root = context.workspace_root;
    spec.security_mode = context.security_mode;
    std::string error;
    const auto terminal = terminals::start_command(spec, &error);
    if (!terminal)
        return {{"output", error}, {"exit_code", 125}, {"monitor_failed", true}};

    // The live view is fed from this thread, not the terminal's: an adapter
    // callback that throws then unwinds here, and the terminal's destructor
    // stops and reaps the command.
    struct LiveOutput {
        std::mutex mutex;
        std::string pending;
        std::size_t streamed = 0;
    } live;
    struct Unobserve {
        Terminal& terminal;
        int id = 0;
        ~Unobserve() {
            if (id)
                terminal.remove_observer(id);
        }
    } observer{*terminal};
    if (context.output_fn)
        observer.id = terminal->add_observer([&live](const char* data, std::size_t size) {
            std::lock_guard<std::mutex> lock(live.mutex);
            const std::size_t room = kMaximumStreamBytes - std::min(kMaximumStreamBytes, live.streamed);
            live.pending.append(data, std::min(size, room));
            live.streamed += std::min(size, room);
        });
    auto flush = [&] {
        if (!context.output_fn)
            return;
        std::string chunk;
        {
            std::lock_guard<std::mutex> lock(live.mutex);
            chunk.swap(live.pending);
        }
        if (!chunk.empty())
            context.output_fn(chunk);
    };
    // A background start still waits a moment, so a typo fails here, not in a notice.
    const auto limit = options.background ? std::chrono::seconds(1) : std::chrono::seconds(options.timeout_seconds);
    const auto deadline = std::chrono::steady_clock::now() + limit;
    Terminal::Waited waited;
    // A message the user steers into this turn moves the command to the
    // background, so the agent can answer now; the terminal notice follows.
    bool steerable = options.may_background && !options.background && !context.session_name.empty();
    bool steered = false;
    auto wait_for_command = [&] {
        while (true) {
            const auto left = deadline - std::chrono::steady_clock::now();
            waited =
                terminal->wait({},
                               std::chrono::duration_cast<std::chrono::milliseconds>(std::max<std::chrono::steady_clock::duration>(
                                   std::chrono::milliseconds(1),
                                   std::min<std::chrono::steady_clock::duration>(std::chrono::milliseconds(100), left))),
                               std::nullopt, context.stop_flag);
            flush();
            if (waited.exited || waited.cancelled)
                return;
            if (steerable && nebula::runtime::steering_pending(context.session_name)) {
                steered = true;
                return;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                waited.timed_out = true;
                return;
            }
        }
    };
    wait_for_command();
    // No room for another background terminal: keep waiting as before.
    if (steered && !terminals::move_to_background(terminal, "")) {
        steered = false;
        steerable = false;
        wait_for_command();
    }
    if (observer.id) {
        terminal->remove_observer(observer.id);
        observer.id = 0;
    }
    flush();

    if (waited.exited)
        return finished_json(*terminal);
    if (waited.cancelled) {
        terminal->stop();
        terminal->wait({}, std::chrono::seconds(4), std::nullopt, nullptr);
        json value = finished_json(*terminal, "\n[command cancelled]\n", 130);
        value["cancelled"] = true;
        return value;
    }
    const std::string elapsed = terminals::duration_text(std::chrono::seconds(options.timeout_seconds));
    if (steered || (options.may_background && terminals::move_to_background(terminal, ""))) {
        if (!terminal->running()) { // finished while it was being moved
            terminal->claim_report();
            terminals::forget(terminal);
            return finished_json(*terminal);
        }
        const auto partial = terminals::command_result(*terminal);
        const std::string name = terminal->name();
        json value = {{"output", json::parse(json(partial.output).dump(-1, ' ', false, json::error_handler_t::replace))},
                      {"running", true},
                      {"terminal", name}};
        if (!partial.log_path.empty())
            value["log_path"] = partial.log_path;
        value["note"] =
            (options.background ? "Started in background terminal '" + name + "'."
             : steered
                 ? "The user sent a message while this ran, so it was moved to background terminal '" + name + "'. It was not stopped."
                 : "Still running after " + elapsed + ", so it was moved to background terminal '" + name + "'. It was not stopped.") +
            " Do not wait for it: you will get one notice with its exit code and last lines when it finishes. "
            "Tell the user it is running and end your turn, or continue with other work. To see progress: "
            "terminal read. To stop it: terminal close.";
        if (const auto hint = terminals::takeover_hint(name); !hint.empty())
            value["note"] = value["note"].get<std::string>() + " " + hint;
        return value;
    }
    terminal->stop();
    terminal->wait({}, std::chrono::seconds(4), std::nullopt, nullptr);
    const std::string why = options.may_background && !context.session_name.empty()
                                ? " (this chat already has " + std::to_string(terminals::kMaximumRunning) +
                                      " running terminals; close one to let long commands continue in the background)"
                                : "";
    json value = finished_json(*terminal, "\n[command stopped after " + elapsed + why + "]\n", 124);
    value["timed_out"] = true;
    return value;
}

} // namespace

// ---- Confirmation ----

static json skipped() {
    return {{"skipped", true}};
}

// ---- Tool registration ----

// All adapters use the same turn-scoped approval choices.
static bool approve_command(const std::string& prompt, const std::string&, const ToolContext& context) {
    if (context.auto_accept && context.auto_accept->load())
        return true;
    if (!context.input_fn)
        return false;
    const int choice = context.input_fn(prompt, turn_approval_options());
    return accept_turn_approval(choice, context.auto_accept);
}

static json run(const json& args, const ToolContext& context) {
    if (!args.is_object())
        return {{"error", "arg 'cmd' is required"}};
    const bool has_cmd = args.contains("cmd");
    const bool has_command = args.contains("command");
    if (has_cmd && has_command && args["cmd"] != args["command"])
        return {{"error", "conflicting cmd and command arguments"}};
    const char* key = has_cmd ? "cmd" : "command";
    if (!(has_cmd || has_command) || !args[key].is_string())
        return {{"error", "arg 'cmd' is required"}};
    std::string cmd = trim_command(args[key].get<std::string>());
    if (cmd.empty())
        return {{"error", "arg 'cmd' is required"}};
    ExecOptions options;
    if (args.contains("timeout") && args["timeout"].is_number())
        options.timeout_seconds = std::clamp(static_cast<int>(args["timeout"].get<double>()), 1, kMaximumTimeoutSeconds);
    options.background = args.value("background", false);
    if (args.contains("description") && args["description"].is_string())
        options.description = args["description"].get<std::string>();
    options.may_background = !context.session_name.empty();

    // Explicit command denials apply in every mode. Full skips approval
    // prompts and filesystem restrictions, not configured unsafe-command rules.
    const CommandSafety safety = check_command(cmd);
    if (safety == CommandSafety::Blocked)
        return {{"error", "Command blocked by unsafe_commands policy: " + cmd}, {"error_code", "permission_denied"}};

    if (context.security_mode == SecurityMode::Full) {
        return exec_cmd(cmd, context, options);
    }

    // Bash enforces its own permission gate because it has command-specific
    // context. The runner handles generic tool permissions for other tools.
    const std::string& sname = context.session_name;
    if (!sname.empty()) {
        auto session = SessionManager::instance().get(sname);
        if (session) {
            std::string perm = session->check_permission("bash");
            if (perm == "deny")
                return {{"error", "bash is not permitted in this session"}, {"error_code", "permission_denied"}};
            if (perm == "allow") {
                return exec_cmd(cmd, context, options);
            }
            if (perm == "ask") {
                if (!approve_command("Allow tool: Bash\n\nRun command: " + cmd, cmd, context))
                    return skipped();
                return exec_cmd(cmd, context, options);
            }
        }
    }

    if (safety == CommandSafety::Safe) {
        return exec_cmd(cmd, context, options);
    }

    // The adapter supplies approval input; tools never open terminal selectors.
    const InputFn& input_fn = context.input_fn;
    if (input_fn) {
        const std::string label = safety == CommandSafety::Unsafe ? "Unsafe command: " : "Run command: ";
        if (!approve_command("Allow tool: Bash\n\n" + label + cmd, cmd, context))
            return skipped();
        return exec_cmd(cmd, context, options);
    }

    return {{"error", "Command requires approval in non-interactive mode: " + cmd}};
}

void shutdown_bash_processes() {
    terminals::close_all();
    shutdown_command_owners();
}

json run_bash_command(const std::string& cmd, bool confirm) {
    ToolContext context;
    context.session_name = current_run_session_name();
    if (context.session_name.empty())
        context.session_name = active_chat();
    context.input_fn = current_run_input_fn();
    if (const RunContext* run_context = current_run_context()) {
        context.run_id = run_context->run_id;
        context.stop_flag = run_context->stop_flag;
        context.security_mode = run_context->security_mode;
        context.workspace_root = run_context->workspace_root;
        context.working_directory = run_context->working_directory;
    } else if (!context.session_name.empty()) {
        if (auto session = SessionManager::instance().get(context.session_name)) {
            context.security_mode = session->security_mode;
            context.working_directory = session->cwd;
            context.workspace_root = session->cwd.empty() ? session->workspace_root : session->cwd;
        }
    }
    if (context.working_directory.empty())
        context.working_directory = context.workspace_root;
    if (!confirm) {
        ExecOptions options; // the user's own shell command: no background terminal
        options.timeout_seconds = kMaximumTimeoutSeconds;
        options.may_background = false;
        return exec_cmd(cmd, context, options);
    }
    return run(json{{"cmd", cmd}}, context);
}

// The model learns the background-terminal contract from this text, so it
// states when a command moves, when a notice arrives, and how to wait.
static const char* const kBashDescription =
    "Run a shell command and wait for it to finish. Each call is a fresh non-interactive `bash -lc` in the session "
    "directory: cd, exports and `source` last for that call only, so chain them "
    "(`source .venv/bin/activate && pytest`). Nothing can be typed into it; for programs that ask for input or "
    "REPLs, use the terminal tool.\n\n"
    "Output: colour codes and redrawn progress lines are removed. Long output keeps its first 4 KiB and last 12 KiB; "
    "the full text is in log_path (search it with grep or tail instead of rerunning).\n\n"
    "Time limit: `timeout` seconds (default 120, at most 1800). Keep the default; never raise it just to wait for a "
    "long command. A command still running at its limit is NOT stopped: it moves to a background terminal and you "
    "get its output so far and the terminal's name. `background: true` starts it there right away (servers, "
    "watchers, long builds).\n\n"
    "Do not wait for a background command. It keeps running on its own, and when it ends you get one notice with "
    "its exit code and last lines: before your next step if you are still working, or as a new turn if you have "
    "ended yours. So tell the user what is running and end your turn, or carry on with other work. Never wait with "
    "sleep or a terminal read timeout. To wait for outside work (CI, a deploy), start a command that blocks until it "
    "ends, such as `gh run watch`, with `background: true` instead of polling. Look at its progress with terminal read (only output "
    "you have not seen) when "
    "useful; stop it with terminal close.";

void register_bash_tool() {
    register_tool({"bash",
                   kBashDescription,
                   {{"type", "object"},
                    {"properties",
                     {{"cmd", {{"type", "string"}, {"description", "The command line."}}},
                      {"description",
                       {{"type", "string"},
                        {"description", "What the command does, in a few plain words in the user's language, active voice (about 5-10 "
                                        "words; more only for pipelines or obscure flags). The user often reads this instead of the "
                                        "command, so do not repeat its text, flags or paths. Examples: 'Show working tree status', "
                                        "'Run the unit tests', 'Find and delete temporary files'."}}},
                      {"timeout",
                       {{"type", "integer"},
                        {"minimum", 1},
                        {"maximum", 1800},
                        {"description", "Seconds to wait before moving it to a background terminal. Default 120."}}},
                      {"background", {{"type", "boolean"}, {"description", "Start in a background terminal and return at once."}}}}},
                    {"required", {"cmd", "description"}}},
                   run});
}
