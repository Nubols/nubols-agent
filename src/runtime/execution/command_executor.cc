#include "runtime/execution/command_executor.hpp"
#include "platform/process.hpp"
#include "platform/sandbox.hpp"
#include "platform/subprocess.hpp"
#include "security/security_mode.hpp"
#include <cctype>
#include <string>
#include <vector>

static bool parse_args(const std::string& args, std::vector<std::string>& out, std::string& error) {
    std::string cur;
    bool single = false;
    bool dbl = false;
    bool escape = false;
    bool started = false;

    auto finish = [&] {
        if (started) {
            out.push_back(cur);
            cur.clear();
            started = false;
        }
    };

    for (char ch : args) {
        if (escape) {
            cur += ch;
            escape = false;
            continue;
        }
        if (ch == '\\' && !single) {
            started = true;
            escape = true;
            continue;
        }
        if (ch == '\'' && !dbl) {
            started = true;
            single = !single;
            continue;
        }
        if (ch == '"' && !single) {
            started = true;
            dbl = !dbl;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(ch)) && !single && !dbl) {
            finish();
            continue;
        }
        started = true;
        cur += ch;
    }

    if (escape)
        cur += '\\';
    if (single || dbl) {
        error = "unterminated quote in command args";
        return false;
    }
    finish();
    return true;
}

static CommandExecution execute(std::vector<std::string> argv, bool path_search, const std::string& stdin_data,
                                const CommandOptions& options) {
    CommandExecution result;
    if (options.timeout_ms <= 0 || options.max_output_bytes == 0) {
        result.error = "command limits must be positive";
        result.exit_code = -1;
        return result;
    }

    nebula::platform::SubprocessOptions sub;
    sub.argv = std::move(argv);
    sub.path_search = path_search;
    sub.cwd = options.cwd;
    if (!options.sandbox_root.empty()) {
        if (!nebula::platform::sandbox_supported()) {
            nebula::platform::restrict_writes({}, &result.error);
            result.exit_code = -1;
            return result;
        }
        const std::string root = options.sandbox_root;
        sub.apply_sandbox = [root](std::string* err) {
            return apply_workspace_sandbox(root, err);
        };
    }
    sub.stdin_pipe = !stdin_data.empty();
    sub.stdin_null = stdin_data.empty();
    sub.stdout_pipe = true;
    sub.stderr_pipe = true;
    sub.own_process_tree = true;

    auto cancelled = [&]() -> bool {
        return (options.stop_flag && options.stop_flag->load()) || (options.cancel_poll && options.cancel_poll());
    };

    auto out = nebula::platform::run_command_capture(sub, stdin_data, options.timeout_ms, options.max_output_bytes, cancelled);
    if (out.spawn_failed) {
        result.error = "cannot start command";
        result.exit_code = -1;
        return result;
    }
    result.exit_code = out.exit_code;
    result.output = std::move(out.stdout_data);
    result.stderr_output = std::move(out.stderr_data);
    result.timed_out = out.timed_out;
    result.cancelled = out.cancelled;
    result.truncated = out.truncated;
    if (result.cancelled)
        result.error = "command cancelled";
    else if (result.timed_out)
        result.error = "command timed out";
    else if (result.truncated)
        result.error = "command output limit exceeded";
    return result;
}

CommandExecution execute_command_script(const std::string& path, const std::string& args, const std::string& stdin_data,
                                        const CommandOptions& options) {
    std::vector<std::string> argv{path};
    CommandExecution result;
    if (!parse_args(args, argv, result.error)) {
        result.exit_code = -1;
        return result;
    }
    return execute(std::move(argv), false, stdin_data, options);
}

CommandExecution execute_shell_command(const std::string& script, const CommandOptions& options) {
    if (std::string(nebula::platform::os_name()) == "windows")
        return execute(nebula::platform::shell_command_argv(script), true, "", options);
    return execute({"/bin/bash", "-c", script}, false, "", options);
}
