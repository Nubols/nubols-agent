#pragma once

// Operating-system subprocess spawning, pipe I/O, and process-tree lifetime.
// Implemented in src/platform/posix/subprocess.cc and
// src/platform/windows/subprocess.cc; no other code calls fork/exec/CreateProcess.

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace nebula::platform {

struct SubprocessOptions {
    std::vector<std::string> argv;
    bool path_search = true;
    std::string cwd;
    std::function<bool(std::string*)> apply_sandbox;
    std::map<std::string, std::string> env;
    std::vector<std::string> unset_env;
    bool stdin_pipe = false;
    bool stdout_pipe = false;
    bool stderr_pipe = false;
    bool merge_stderr_to_stdout = false;
    bool stdin_null = false;
    bool stderr_null = false;
    bool own_process_tree = true;
};

struct CommandOutput {
    int exit_code = -1;
    bool timed_out = false;
    bool cancelled = false;
    bool truncated = false;
    bool spawn_failed = false;
    std::string stdout_data;
    std::string stderr_data;
};

class Subprocess {
public:
    static std::unique_ptr<Subprocess> spawn(const SubprocessOptions& options, std::string* error = nullptr);
    ~Subprocess();

    bool write_stdin(const char* data, std::size_t size);
    void close_stdin();

    // Read up to `max_bytes` from stdout/stderr within `timeout_ms` (< 0 blocks).
    // Returns > 0 bytes read, 0 on timeout, -1 on EOF or error.
    int read_stdout(char* buf, std::size_t max_bytes, int timeout_ms);
    int read_stderr(char* buf, std::size_t max_bytes, int timeout_ms);

    bool exited(int* exit_code = nullptr);
    int wait();
    void terminate(int grace_ms = 200);
    long long pid() const;

    Subprocess(const Subprocess&) = delete;
    Subprocess& operator=(const Subprocess&) = delete;

private:
    struct Impl;
    explicit Subprocess(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Spawn a subprocess, feed optional stdin (safely without pipe deadlock),
// capture stdout (and optional streaming callback), enforce timeout/limit/cancel,
// and reap the child process tree cleanly.
CommandOutput run_command_capture(const SubprocessOptions& options, const std::string& stdin_data = {}, int timeout_ms = -1,
                                  std::size_t max_output_bytes = 0, const std::function<bool()>& cancelled = {},
                                  const std::function<void(const char*, std::size_t)>& on_stdout = {});

// Default shell invocation for running a shell command string:
//   POSIX:   $NUBOLS_SHELL -c <cmd> (default /bin/sh)
//   Windows: $NUBOLS_SHELL or pwsh.exe -> powershell.exe -NoProfile -Command <cmd>
std::vector<std::string> shell_command_argv(const std::string& command);

// The command line that runs one program in that shell and ends with its exit code.
std::string shell_program_command(const std::vector<std::string>& argv);

// Run an interactive command inheriting stdin/stdout/stderr (e.g. $EDITOR).
// Returns exit code or -1 on failure.
int run_interactive_command(const std::vector<std::string>& argv, const std::string& cwd = {});

} // namespace nebula::platform
