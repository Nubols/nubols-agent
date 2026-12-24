#pragma once

// Operating-system terminal backend: interactive PTY (POSIX openpty / Win32
// ConPTY) and non-interactive command execution (POSIX command_owner / Win32
// Job-Object subprocess). Implemented in src/platform/posix/pty.cc and
// src/platform/windows/pty.cc.

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <string>

namespace nebula::platform {

struct TerminalLaunchSpec {
    std::string command;
    std::string working_directory;
    std::function<bool(std::string*)> apply_sandbox;
    bool interactive = false;
    bool one_shot = false;
    // The user's own shell: their pager and rc file, and this PATH when set.
    bool user_shell = false;
    std::string path;
    std::string term = "xterm-256color";
    unsigned short rows = 40;
    unsigned short columns = 160;
};

class TerminalBackend {
public:
    static std::unique_ptr<TerminalBackend> start(const TerminalLaunchSpec& spec, std::string* error);
    virtual ~TerminalBackend() = default;

    // Streams output via `on_bytes` until the process exits or `stop_requested`
    // triggers shutdown, then returns the process exit code.
    virtual int run_loop(std::atomic<bool>& stop_requested, const std::function<void(const char*, std::size_t)>& on_bytes) = 0;

    virtual bool write_input(const std::string& bytes) = 0;
    virtual void resize(unsigned short rows, unsigned short columns) = 0;
    virtual bool program_in_foreground() const = 0;
};

} // namespace nebula::platform
