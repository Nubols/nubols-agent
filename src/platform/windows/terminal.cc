#include "platform/terminal.hpp"
#include "platform/terminal_c.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <io.h>
#include <mutex>
#include <string>

namespace nebula::platform {
namespace {

std::mutex g_input_mutex;
std::string g_input_buf;
wchar_t g_high_surrogate = 0;
void (*g_resize_cb)(void) = nullptr;

void append_utf8(std::string& out, unsigned int cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0x10FFFF) {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

void translate_key_event(const KEY_EVENT_RECORD& key) {
    if (!key.bKeyDown)
        return;
    const WORD vk = key.wVirtualKeyCode;
    const DWORD mods = key.dwControlKeyState;
    const bool ctrl = (mods & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
    const bool alt = (mods & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) != 0;
    const bool shift = (mods & SHIFT_PRESSED) != 0;
    const wchar_t wch = key.uChar.UnicodeChar;

    // Explicit Shift+Enter / Alt+Enter -> CSI-u / ESC+CR so multiline composer works on all Windows hosts.
    if (vk == VK_RETURN && shift && !ctrl && !alt) {
        g_input_buf += "\x1b[13;2u";
        return;
    }
    if (vk == VK_RETURN && alt && !ctrl) {
        g_input_buf += "\x1b\r";
        return;
    }

    // Pure Ctrl+A..Z (not AltGr, which sets both Ctrl and Alt on international keyboards):
    // always emit the ASCII control byte (0x01..0x1A) even if UnicodeChar holds the letter.
    if (ctrl && !alt && vk >= 'A' && vk <= 'Z') {
        const WORD repeat = key.wRepeatCount > 0 ? key.wRepeatCount : 1;
        const char ctrl_byte = static_cast<char>(vk - 'A' + 1);
        for (WORD r = 0; r < repeat; ++r)
            g_input_buf.push_back(ctrl_byte);
        return;
    }

    // Printable / control character directly provided by ReadConsoleInputW.
    if (wch != 0) {
        if (wch >= 0xD800 && wch <= 0xDBFF) {
            g_high_surrogate = wch;
            return;
        }
        unsigned int cp = static_cast<unsigned int>(wch);
        if (wch >= 0xDC00 && wch <= 0xDFFF && g_high_surrogate != 0) {
            cp = 0x10000u + ((static_cast<unsigned int>(g_high_surrogate - 0xD800) << 10) |
                             static_cast<unsigned int>(wch - 0xDC00));
            g_high_surrogate = 0;
        } else {
            g_high_surrogate = 0;
        }
        const WORD repeat = key.wRepeatCount > 0 ? key.wRepeatCount : 1;
        for (WORD r = 0; r < repeat; ++r) {
            if (alt && !ctrl && cp < 0x80)
                g_input_buf.push_back('\x1b');
            append_utf8(g_input_buf, cp);
        }
        return;
    }

    // Virtual-key translation for navigation and control keys (arrows, Home/End, Esc, Ctrl+key).
    const char* seq = nullptr;
    switch (vk) {
    case VK_ESCAPE:
        seq = "\x1b";
        break;
    case VK_UP:
        seq = ctrl ? "\x1b[1;5A" : "\x1b[A";
        break;
    case VK_DOWN:
        seq = ctrl ? "\x1b[1;5B" : "\x1b[B";
        break;
    case VK_RIGHT:
        seq = ctrl ? "\x1b[1;5C" : "\x1b[C";
        break;
    case VK_LEFT:
        seq = ctrl ? "\x1b[1;5D" : "\x1b[D";
        break;
    case VK_HOME:
        seq = "\x1b[H";
        break;
    case VK_END:
        seq = "\x1b[F";
        break;
    case VK_DELETE:
        seq = "\x1b[3~";
        break;
    case VK_PRIOR:
        seq = "\x1b[5~";
        break;
    case VK_NEXT:
        seq = "\x1b[6~";
        break;
    default:
        if (ctrl && !alt && vk >= 'A' && vk <= 'Z') {
            const char ctrl_byte = static_cast<char>(vk - 'A' + 1);
            g_input_buf.push_back(ctrl_byte);
        }
        return;
    }
    if (seq) {
        const WORD repeat = key.wRepeatCount > 0 ? key.wRepeatCount : 1;
        for (WORD r = 0; r < repeat; ++r)
            g_input_buf += seq;
    }
}

// Drain all currently queued console INPUT_RECORDs into g_input_buf (g_input_mutex held).
bool pump_console_events_locked(HANDLE h) {
    DWORD available = 0;
    if (!GetNumberOfConsoleInputEvents(h, &available))
        return false;
    while (available > 0) {
        INPUT_RECORD records[32];
        const DWORD to_read = available < 32 ? available : 32;
        DWORD got = 0;
        if (!ReadConsoleInputW(h, records, to_read, &got) || got == 0)
            return false;
        for (DWORD i = 0; i < got; ++i) {
            if (records[i].EventType == KEY_EVENT) {
                translate_key_event(records[i].Event.KeyEvent);
            } else if (records[i].EventType == MOUSE_EVENT) {
                const auto& mouse = records[i].Event.MouseEvent;
                if ((mouse.dwEventFlags & MOUSE_WHEELED) != 0) {
                    const short delta = static_cast<short>(HIWORD(mouse.dwButtonState));
                    if (delta > 0)
                        g_input_buf += "\033[<64;1;1M";
                    else if (delta < 0)
                        g_input_buf += "\033[<65;1;1M";
                }
            } else if (records[i].EventType == WINDOW_BUFFER_SIZE_EVENT) {
                if (g_resize_cb)
                    g_resize_cb();
            }
        }
        if (!GetNumberOfConsoleInputEvents(h, &available))
            break;
    }
    return true;
}

bool set_raw_console_mode(HANDLE in) {
    // Do not set ENABLE_VIRTUAL_TERMINAL_INPUT with ReadConsoleInputW: Windows
    // conhost only translates VT sequences for ReadFile/ReadConsole, whereas
    // ReadConsoleInputW delivers clean KEY_EVENT_RECORDs with UnicodeChar + VK codes.
    return SetConsoleMode(in, ENABLE_EXTENDED_FLAGS | ENABLE_WINDOW_INPUT | ENABLE_MOUSE_INPUT) != 0;
}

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
    if (set_raw_console_mode(in))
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

int wait_handle_readable(HANDLE h, int timeout_ms) {
    if (h == INVALID_HANDLE_VALUE || h == nullptr)
        return -1;
    DWORD mode = 0;
    const bool is_console = GetConsoleMode(h, &mode) != 0;
    if (!is_console) {
        const DWORD wait = WaitForSingleObject(h, timeout_ms < 0 ? INFINITE : static_cast<DWORD>(timeout_ms));
        if (wait == WAIT_OBJECT_0)
            return 1;
        if (wait == WAIT_TIMEOUT)
            return 0;
        return -1;
    }
    const auto deadline =
        timeout_ms < 0 ? std::chrono::steady_clock::time_point::max()
                       : std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(g_input_mutex);
            if (!pump_console_events_locked(h))
                return -1;
            if (!g_input_buf.empty())
                return 1;
        }
        DWORD wait_ms = INFINITE;
        if (timeout_ms >= 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return 0;
            const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            wait_ms = rem > 0 ? static_cast<DWORD>(rem) : 1;
        }
        const DWORD wait = WaitForSingleObject(h, wait_ms);
        if (wait == WAIT_TIMEOUT) {
            std::lock_guard<std::mutex> lock(g_input_mutex);
            pump_console_events_locked(h);
            return g_input_buf.empty() ? 0 : 1;
        }
        if (wait != WAIT_OBJECT_0)
            return -1;
    }
}

int read_handle_bytes(HANDLE h, char* buf, std::size_t max_bytes, int timeout_ms) {
    if (!buf || max_bytes == 0)
        return 0;
    if (h == INVALID_HANDLE_VALUE || h == nullptr)
        return -1;
    DWORD mode = 0;
    const bool is_console = GetConsoleMode(h, &mode) != 0;
    if (!is_console) {
        if (timeout_ms >= 0) {
            const DWORD wait = WaitForSingleObject(h, static_cast<DWORD>(timeout_ms));
            if (wait == WAIT_TIMEOUT)
                return 0;
            if (wait != WAIT_OBJECT_0)
                return -1;
        }
        DWORD got = 0;
        if (!ReadFile(h, buf, static_cast<DWORD>(max_bytes), &got, nullptr))
            return -1;
        return got > 0 ? static_cast<int>(got) : -1;
    }
    const int ready = wait_handle_readable(h, timeout_ms);
    if (ready <= 0)
        return ready;
    std::lock_guard<std::mutex> lock(g_input_mutex);
    const std::size_t take = max_bytes < g_input_buf.size() ? max_bytes : g_input_buf.size();
    for (std::size_t i = 0; i < take; ++i)
        buf[i] = g_input_buf[i];
    g_input_buf.erase(0, take);
    return static_cast<int>(take);
}

int wait_stdin_readable(int timeout_ms) {
    return wait_handle_readable(GetStdHandle(STD_INPUT_HANDLE), timeout_ms);
}

bool stdin_hung_up() {
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    if (input == INVALID_HANDLE_VALUE || input == nullptr)
        return true;
    DWORD count = 0;
    switch (GetFileType(input)) {
    case FILE_TYPE_CHAR:
        return !GetNumberOfConsoleInputEvents(input, &count);
    case FILE_TYPE_PIPE:
        return !PeekNamedPipe(input, nullptr, 0, nullptr, &count, nullptr);
    default:
        return false;
    }
}

int read_stdin_timeout(char* buf, std::size_t max_bytes, int timeout_ms) {
    return read_handle_bytes(GetStdHandle(STD_INPUT_HANDLE), buf, max_bytes, timeout_ms);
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
    if (!nebula::platform::set_raw_console_mode(h))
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
    return nebula::platform::wait_handle_readable(nebula::platform::std_handle_for_fd(fd), timeout_ms);
}

int nubols_term_read(int fd, void* data, size_t size) {
    return nebula::platform::read_handle_bytes(nebula::platform::std_handle_for_fd(fd), static_cast<char*>(data), size, -1);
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

void nubols_term_install_resize_handler(void (*handler)(void)) {
    std::lock_guard<std::mutex> lock(nebula::platform::g_input_mutex);
    nebula::platform::g_resize_cb = handler;
}

void nubols_term_remove_resize_handler(void) {
    std::lock_guard<std::mutex> lock(nebula::platform::g_input_mutex);
    nebula::platform::g_resize_cb = nullptr;
}

void nubols_term_restrict_file(const char*) {}

} // extern "C"
