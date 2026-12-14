#include "platform/terminal.hpp"
#include "platform/terminal_c.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <io.h>

namespace nebula::platform {
namespace {

bool is_console_handle(DWORD std_id) {
    const HANDLE h = GetStdHandle(std_id);
    if (h == INVALID_HANDLE_VALUE || h == nullptr)
        return false;
    DWORD mode = 0;
    return GetConsoleMode(h, &mode) != 0;
}

HANDLE std_handle_for_fd(int fd) {
    if (fd == 0)
        return GetStdHandle(STD_INPUT_HANDLE);
    if (fd == 1)
        return GetStdHandle(STD_OUTPUT_HANDLE);
    if (fd == 2)
        return GetStdHandle(STD_ERROR_HANDLE);
    return reinterpret_cast<HANDLE>(_get_osfhandle(fd));
}

} // namespace

bool is_stdin_tty() {
    return is_console_handle(STD_INPUT_HANDLE);
}

bool is_stdout_tty() {
    return is_console_handle(STD_OUTPUT_HANDLE);
}

bool is_stderr_tty() {
    return is_console_handle(STD_ERROR_HANDLE);
}

bool enable_virtual_terminal() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out != INVALID_HANDLE_VALUE && out != nullptr) {
        DWORD mode = 0;
        if (GetConsoleMode(out, &mode)) {
            mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN;
            SetConsoleMode(out, mode);
        }
    }
    return true;
}

TerminalSize terminal_size() {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (out != INVALID_HANDLE_VALUE && out != nullptr && GetConsoleScreenBufferInfo(out, &info)) {
        const int cols = info.srWindow.Right - info.srWindow.Left + 1;
        const int rows = info.srWindow.Bottom - info.srWindow.Top + 1;
        return {cols > 0 ? cols : 80, rows > 0 ? rows : 24};
    }
    return {80, 24};
}

struct RawModeGuard::Impl {
    HANDLE in = INVALID_HANDLE_VALUE;
    DWORD saved = 0;
    bool active = false;
    ~Impl() {
        restore();
    }
    void restore() {
        if (active && in != INVALID_HANDLE_VALUE) {
            SetConsoleMode(in, saved);
            active = false;
        }
    }
};

RawModeGuard::RawModeGuard(RawModeKind /*kind*/)
    : impl_(std::make_unique<Impl>()) {
    enable_virtual_terminal();
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (in == INVALID_HANDLE_VALUE || in == nullptr)
        return;
    DWORD mode = 0;
    if (!GetConsoleMode(in, &mode))
        return;
    impl_->in = in;
    impl_->saved = mode;
    DWORD raw = mode;
    raw &= ~static_cast<DWORD>(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT);
    raw |= ENABLE_VIRTUAL_TERMINAL_INPUT;
    if (SetConsoleMode(in, raw))
        impl_->active = true;
}

RawModeGuard::~RawModeGuard() = default;

bool RawModeGuard::active() const {
    return impl_ && impl_->active;
}

void RawModeGuard::restore() {
    if (impl_)
        impl_->restore();
}

struct InterruptScope::Impl {
    HANDLE in = INVALID_HANDLE_VALUE;
    DWORD saved = 0;
    bool changed = false;
    ~Impl() {
        if (changed && in != INVALID_HANDLE_VALUE)
            SetConsoleMode(in, saved);
    }
};

InterruptScope::InterruptScope()
    : impl_(std::make_unique<Impl>()) {
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (in == INVALID_HANDLE_VALUE || in == nullptr)
        return;
    DWORD mode = 0;
    if (!GetConsoleMode(in, &mode))
        return;
    impl_->in = in;
    impl_->saved = mode;
    if (SetConsoleMode(in, mode | ENABLE_PROCESSED_INPUT))
        impl_->changed = true;
}

InterruptScope::~InterruptScope() = default;

int wait_stdin_readable(int timeout_ms) {
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (in == INVALID_HANDLE_VALUE || in == nullptr)
        return -1;
    const DWORD wait = WaitForSingleObject(in, timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms));
    if (wait == WAIT_OBJECT_0)
        return 1;
    if (wait == WAIT_TIMEOUT)
        return 0;
    return -1;
}

int read_stdin_timeout(char* buf, std::size_t max_bytes, int timeout_ms) {
    if (!buf || max_bytes == 0)
        return 0;
    const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (in == INVALID_HANDLE_VALUE || in == nullptr)
        return -1;
    if (timeout_ms >= 0) {
        const DWORD wait = WaitForSingleObject(in, static_cast<DWORD>(timeout_ms));
        if (wait == WAIT_TIMEOUT)
            return 0;
        if (wait != WAIT_OBJECT_0)
            return -1;
    }
    DWORD got = 0;
    if (!ReadFile(in, buf, static_cast<DWORD>(max_bytes), &got, nullptr))
        return -1;
    return got > 0 ? static_cast<int>(got) : -1;
}

namespace {
void (*g_interrupt_cb)(void) = nullptr;
BOOL WINAPI handle_console_ctrl(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        if (g_interrupt_cb)
            g_interrupt_cb();
        return TRUE;
    }
    return FALSE;
}
} // namespace

void install_interrupt_handler(void (*handler)(void)) {
    g_interrupt_cb = handler;
    SetConsoleCtrlHandler(handle_console_ctrl, TRUE);
}

bool write_stdout_all(const char* data, std::size_t size) {
    const HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out == INVALID_HANDLE_VALUE || out == nullptr)
        return false;
    std::size_t written = 0;
    while (written < size) {
        DWORD chunk = 0;
        if (!WriteFile(out, data + written, static_cast<DWORD>(size - written), &chunk, nullptr) || chunk == 0)
            return false;
        written += chunk;
    }
    return true;
}

} // namespace nebula::platform

namespace {
DWORD g_c_saved = 0;
bool g_c_raw = false;
} // namespace

extern "C" {

int nubols_term_is_tty(int fd) {
    const HANDLE h = nebula::platform::std_handle_for_fd(fd);
    if (h == INVALID_HANDLE_VALUE || h == nullptr)
        return 0;
    DWORD mode = 0;
    return GetConsoleMode(h, &mode) != 0 ? 1 : 0;
}

int nubols_term_columns(int /*ifd*/, int /*ofd*/) {
    return nebula::platform::terminal_size().cols;
}

int nubols_term_enable_raw(int fd) {
    nebula::platform::enable_virtual_terminal();
    const HANDLE h = nebula::platform::std_handle_for_fd(fd);
    if (h == INVALID_HANDLE_VALUE || h == nullptr)
        return -1;
    DWORD mode = 0;
    if (!GetConsoleMode(h, &mode))
        return -1;
    g_c_saved = mode;
    DWORD raw = mode;
    raw &= ~static_cast<DWORD>(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT);
    raw |= ENABLE_VIRTUAL_TERMINAL_INPUT;
    if (!SetConsoleMode(h, raw))
        return -1;
    g_c_raw = true;
    return 0;
}

void nubols_term_disable_raw(int fd) {
    if (!g_c_raw)
        return;
    const HANDLE h = nebula::platform::std_handle_for_fd(fd);
    if (h != INVALID_HANDLE_VALUE && h != nullptr)
        SetConsoleMode(h, g_c_saved);
    g_c_raw = false;
}

int nubols_term_wait_readable(int fd, int timeout_ms) {
    const HANDLE h = nebula::platform::std_handle_for_fd(fd);
    if (h == INVALID_HANDLE_VALUE || h == nullptr)
        return -1;
    const DWORD wait = WaitForSingleObject(h, timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms));
    if (wait == WAIT_OBJECT_0)
        return 1;
    if (wait == WAIT_TIMEOUT)
        return 0;
    return -1;
}

int nubols_term_read(int fd, void* data, size_t size) {
    const HANDLE h = nebula::platform::std_handle_for_fd(fd);
    if (h == INVALID_HANDLE_VALUE || h == nullptr)
        return -1;
    DWORD got = 0;
    if (!ReadFile(h, data, static_cast<DWORD>(size), &got, nullptr))
        return -1;
    return static_cast<int>(got);
}

int nubols_term_write(int fd, const void* data, size_t size) {
    const HANDLE h = nebula::platform::std_handle_for_fd(fd);
    if (h == INVALID_HANDLE_VALUE || h == nullptr)
        return -1;
    const char* ptr = static_cast<const char*>(data);
    size_t written = 0;
    while (written < size) {
        DWORD chunk = 0;
        if (!WriteFile(h, ptr + written, static_cast<DWORD>(size - written), &chunk, nullptr) || chunk == 0)
            return -1;
        written += chunk;
    }
    return static_cast<int>(written);
}

void nubols_term_install_resize_handler(void (*)(void)) {}

void nubols_term_remove_resize_handler(void) {}

void nubols_term_restrict_file(const char*) {}

} // extern "C"
