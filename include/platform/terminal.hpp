#pragma once

// Operating-system terminal / console primitives. Implemented in
// src/platform/posix/terminal.cc and src/platform/windows/terminal.cc;
// no other code includes <termios.h>, <sys/ioctl.h>, or Win32 console headers.

#include <cstddef>
#include <memory>

namespace nebula::platform {

struct TerminalSize {
    int cols = 80;
    int rows = 24;
};

bool is_stdin_tty();
bool is_stdout_tty();
bool is_stderr_tty();

// Enable UTF-8 + ANSI virtual terminal processing (no-op returning true on POSIX).
bool enable_virtual_terminal();

TerminalSize terminal_size();

enum class RawModeKind {
    Menu,    // non-canonical, no echo, no ISIG (for selectors & interactive menus)
    FullRaw, // cfmakeraw equivalent (for raw PTY attach)
};

class RawModeGuard {
public:
    explicit RawModeGuard(RawModeKind kind = RawModeKind::Menu);
    ~RawModeGuard();
    bool active() const;
    void restore();

    RawModeGuard(const RawModeGuard&) = delete;
    RawModeGuard& operator=(const RawModeGuard&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Temporarily re-enables terminal Ctrl+C signal delivery (ISIG | NOFLSH on POSIX,
// ENABLE_PROCESSED_INPUT on Windows) while waiting without an active line editor.
class InterruptScope {
public:
    InterruptScope();
    ~InterruptScope();

    InterruptScope(const InterruptScope&) = delete;
    InterruptScope& operator=(const InterruptScope&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Wait up to `timeout_ms` for stdin to have input available without reading it.
// Returns 1 if input is ready, 0 on timeout, -1 on EOF/hangup/error.
int wait_stdin_readable(int timeout_ms);

// True once the terminal or pipe behind stdin is gone (a closed window).
// An empty read alone does not mean this: raw terminals return no bytes too.
bool stdin_hung_up();

// Read up to `max_bytes` from stdin within `timeout_ms` (< 0 waits indefinitely).
// Returns > 0 bytes read, 0 on timeout, -1 on EOF or error.
int read_stdin_timeout(char* buf, std::size_t max_bytes, int timeout_ms);

// Install a process-wide Ctrl+C / termination handler (SIGINT+SIGTERM & ignore
// SIGPIPE on POSIX; SetConsoleCtrlHandler on Windows).
void install_interrupt_handler(void (*handler)(void));

// Write all `size` bytes to stdout, retrying on EINTR / short writes.
bool write_stdout_all(const char* data, std::size_t size);

} // namespace nebula::platform
