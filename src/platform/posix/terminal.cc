#include "platform/terminal.hpp"
#include "platform/fs.hpp"
#include "platform/terminal_c.h"

#include <cerrno>
#include <csignal>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace nebula::platform {

bool is_stdin_tty() {
    return isatty(STDIN_FILENO) != 0;
}

bool is_stdout_tty() {
    return isatty(STDOUT_FILENO) != 0;
}

bool is_stderr_tty() {
    return isatty(STDERR_FILENO) != 0;
}

bool enable_virtual_terminal() {
    return true;
}

TerminalSize terminal_size() {
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0) {
        return {ws.ws_col > 0 ? static_cast<int>(ws.ws_col) : 80, ws.ws_row > 0 ? static_cast<int>(ws.ws_row) : 24};
    }
    return {80, 24};
}

struct RawModeGuard::Impl {
    termios saved{};
    bool active = false;
    ~Impl() {
        restore();
    }
    void restore() {
        if (active) {
            tcsetattr(STDIN_FILENO, TCSANOW, &saved);
            active = false;
        }
    }
};

RawModeGuard::RawModeGuard(RawModeKind kind)
    : impl_(std::make_unique<Impl>()) {
    if (!is_stdin_tty() || tcgetattr(STDIN_FILENO, &impl_->saved) != 0)
        return;
    termios raw = impl_->saved;
    if (kind == RawModeKind::FullRaw) {
        cfmakeraw(&raw);
    } else {
        raw.c_lflag &= ~static_cast<tcflag_t>(ICANON | ECHO | ISIG);
        raw.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
    }
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0)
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
    termios saved{};
    bool changed = false;
    ~Impl() {
        if (changed)
            tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    }
};

InterruptScope::InterruptScope()
    : impl_(std::make_unique<Impl>()) {
    if (tcgetattr(STDIN_FILENO, &impl_->saved) != 0)
        return;
    termios waiting = impl_->saved;
    waiting.c_lflag |= ISIG | NOFLSH;
    impl_->changed = tcsetattr(STDIN_FILENO, TCSANOW, &waiting) == 0;
}

InterruptScope::~InterruptScope() = default;

int wait_stdin_readable(int timeout_ms) {
    pollfd p{STDIN_FILENO, POLLIN, 0};
    const int ready = poll(&p, 1, timeout_ms);
    if (ready == 0)
        return 0;
    if (ready < 0)
        return errno == EINTR ? 0 : -1;
    if (p.revents & POLLIN)
        return 1;
    if (p.revents & (POLLHUP | POLLERR | POLLNVAL))
        return -1;
    return 0;
}

bool stdin_hung_up() {
    pollfd p{STDIN_FILENO, POLLIN, 0};
    return poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR | POLLNVAL));
}

int read_stdin_timeout(char* buf, std::size_t max_bytes, int timeout_ms) {
    if (!buf || max_bytes == 0)
        return 0;
    if (timeout_ms >= 0) {
        pollfd p{STDIN_FILENO, POLLIN, 0};
        const int ready = poll(&p, 1, timeout_ms);
        if (ready == 0)
            return 0;
        if (ready < 0)
            return errno == EINTR ? 0 : -1;
        if (!(p.revents & (POLLIN | POLLHUP)))
            return 0;
    }
    while (true) {
        const ssize_t n = read(STDIN_FILENO, buf, max_bytes);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        return static_cast<int>(n);
    }
}

namespace {
void (*g_interrupt_cb)(void) = nullptr;
void handle_interrupt_signal(int) {
    if (g_interrupt_cb)
        g_interrupt_cb();
}
} // namespace

void install_interrupt_handler(void (*handler)(void)) {
    g_interrupt_cb = handler;
    struct sigaction sa {};
    sa.sa_handler = handle_interrupt_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

bool write_stdout_all(const char* data, std::size_t size) {
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = write(STDOUT_FILENO, data + written, size - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        written += static_cast<std::size_t>(n);
    }
    return true;
}

} // namespace nebula::platform

namespace {
termios g_c_orig{};
bool g_c_raw = false;
struct sigaction g_prev_winch {};
bool g_winch_installed = false;
void (*g_resize_cb)(void) = nullptr;

void handle_winch_signal(int) {
    if (g_resize_cb)
        g_resize_cb();
}
} // namespace

extern "C" {

int nubols_term_is_tty(int fd) {
    return isatty(fd) != 0 ? 1 : 0;
}

int nubols_term_columns(int ifd, int ofd) {
    winsize ws{};
    if (ioctl(ofd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
        return static_cast<int>(ws.ws_col);
    if (ifd != ofd && ioctl(ifd, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
        return static_cast<int>(ws.ws_col);
    return 80;
}

int nubols_term_enable_raw(int fd) {
    if (!isatty(STDIN_FILENO))
        return -1;
    if (tcgetattr(fd, &g_c_orig) == -1)
        return -1;
    termios raw = g_c_orig;
    raw.c_iflag &= ~static_cast<tcflag_t>(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag |= OPOST | ONLCR;
    raw.c_cflag |= CS8;
    raw.c_lflag &= ~static_cast<tcflag_t>(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(fd, TCSANOW, &raw) < 0)
        return -1;
    g_c_raw = true;
    return 0;
}

void nubols_term_disable_raw(int fd) {
    if (g_c_raw && tcsetattr(fd, TCSANOW, &g_c_orig) != -1)
        g_c_raw = false;
}

int nubols_term_wait_readable(int fd, int timeout_ms) {
    pollfd p{fd, POLLIN, 0};
    const int ready = poll(&p, 1, timeout_ms);
    if (ready == 0)
        return 0;
    if (ready < 0)
        return errno == EINTR ? -2 : -1;
    if (p.revents & POLLIN)
        return 1;
    if (p.revents & (POLLHUP | POLLERR | POLLNVAL))
        return -1;
    return 0;
}

int nubols_term_read(int fd, void* data, size_t size) {
    const ssize_t n = read(fd, data, size);
    return static_cast<int>(n);
}

int nubols_term_write(int fd, const void* data, size_t size) {
    const ssize_t n = write(fd, data, size);
    return static_cast<int>(n);
}

void nubols_term_install_resize_handler(void (*callback)(void)) {
    g_resize_cb = callback;
    if (g_winch_installed)
        return;
    struct sigaction sa {};
    sa.sa_handler = handle_winch_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(SIGWINCH, &sa, &g_prev_winch) == 0)
        g_winch_installed = true;
}

void nubols_term_remove_resize_handler(void) {
    if (!g_winch_installed)
        return;
    sigaction(SIGWINCH, &g_prev_winch, nullptr);
    g_winch_installed = false;
    g_resize_cb = nullptr;
}

void nubols_term_restrict_file(const char* path) {
    if (path && *path)
        (void)nebula::platform::restrict_file_permissions(path);
}

} // extern "C"
