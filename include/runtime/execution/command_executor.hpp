#pragma once
#include <atomic>
#include <functional>
#include <string>
struct CommandExecution {
    std::string output;
    int exit_code = 0;
    std::string error;
    std::string stderr_output;
    bool cancelled = false;
    bool timed_out = false;
    bool truncated = false;
};
struct CommandOptions {
    std::string cwd;
    std::atomic<bool>* stop_flag = nullptr;
    std::function<bool()> cancel_poll;
    int timeout_ms = 60000;
    size_t max_output_bytes = 256 * 1024;
    std::string sandbox_root; // when set, writes are confined here with Landlock
};
CommandExecution execute_command_script(const std::string& path, const std::string& args, const std::string& stdin_data,
                                        const CommandOptions& options = {});

// Runs `script` with bash, or with PowerShell on Windows.
CommandExecution execute_shell_command(const std::string& script, const CommandOptions& options = {});
