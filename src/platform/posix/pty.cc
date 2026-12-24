#include "platform/pty.hpp"
#include "platform/command_owner.hpp"
#include "platform/process.hpp"

#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>
#include <unistd.h>

namespace nebula::platform {
namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kReaperDeadline = std::chrono::seconds(3);

[[noreturn]] void exec_in_child(const TerminalLaunchSpec& spec, const char* shell_flags, const char* term) {
    if (!spec.working_directory.empty() && chdir(spec.working_directory.c_str()) != 0) {
        const std::string message = "cannot enter session directory: " + spec.working_directory + "\n";
        (void)!write(STDERR_FILENO, message.data(), message.size());
        _exit(126);
    }
    if (spec.apply_sandbox) {
        std::string error;
        if (!spec.apply_sandbox(&error)) {
            const std::string message = "sandbox setup failed: " + error + "\n";
            (void)!write(STDERR_FILENO, message.data(), message.size());
            _exit(126);
        }
    }
    if (spec.one_shot) {
        // Keep -lc (non-interactive) so heavy ~/.bashrc hooks (nvm, conda, etc.)
        // don't add latency, while enabling standard color aliases on the PTY.
        // The newline ensures bash parses the command after alias expansion is active.
        const std::string wrapped =
            "shopt -s expand_aliases 2>/dev/null\n"
            "alias ls='ls --color=auto' grep='grep --color=auto' egrep='egrep --color=auto' fgrep='fgrep --color=auto' 2>/dev/null\n" +
            spec.command;
        execlp("env", "env", term, "COLORTERM=truecolor", "bash", "-lc", wrapped.c_str(), static_cast<char*>(nullptr));
    }
    // Nothing should stop to page output nobody is looking at. `env` sets
    // these without allocating in this forked child.
    if (spec.command.empty() && spec.user_shell)
        execlp("env", "env", spec.path.empty() ? "COLORTERM=truecolor" : spec.path.c_str(), "COLORTERM=truecolor", term, "bash", "-i",
               static_cast<char*>(nullptr));
    if (spec.command.empty())
        execlp("env", "env", "PAGER=cat", "GIT_PAGER=cat", term, "bash", "--login", "-i", static_cast<char*>(nullptr));
    else
        execlp("env", "env", "PAGER=cat", "GIT_PAGER=cat", term, "bash", shell_flags, spec.command.c_str(),
               static_cast<char*>(nullptr));
    _exit(127);
}

class PosixPtyBackend final : public TerminalBackend {
public:
    PosixPtyBackend(int master, pid_t child)
        : master_(master)
        , child_(child) {}

    ~PosixPtyBackend() override {
        if (master_ >= 0)
            close(master_);
    }

    int run_loop(std::atomic<bool>& stop_requested, const std::function<void(const char*, std::size_t)>& on_bytes) override {
        std::array<char, 4096> buffer{};
        int status = 0;
        bool exited = false;
        auto stop_sent = Clock::time_point{};
        while (!exited) {
            pollfd ready{master_, POLLIN, 0};
            if (poll(&ready, 1, 50) > 0 && (ready.revents & (POLLIN | POLLHUP | POLLERR))) {
                const ssize_t count = read(master_, buffer.data(), buffer.size());
                if (count > 0)
                    on_bytes(buffer.data(), static_cast<std::size_t>(count));
                else
                    std::this_thread::sleep_for(std::chrono::milliseconds(20)); // hung up, not yet reaped
            }
            const pid_t waited = waitpid(child_, &status, WNOHANG);
            exited = waited == child_ || (waited < 0 && errno == ECHILD);
            if (!exited && stop_requested.load()) {
                const auto now = Clock::now();
                if (stop_sent == Clock::time_point{}) {
                    stop_sent = now;
                    kill(-child_, SIGHUP);
                    kill(-child_, SIGTERM);
                } else if (now - stop_sent >= std::chrono::milliseconds(500)) {
                    kill(-child_, SIGKILL);
                }
            }
        }
        // Output written just before exiting.
        for (int quiet = 0; quiet < 3;) {
            pollfd ready{master_, POLLIN, 0};
            if (poll(&ready, 1, 30) <= 0) {
                ++quiet;
                continue;
            }
            const ssize_t count = read(master_, buffer.data(), buffer.size());
            if (count <= 0)
                break;
            on_bytes(buffer.data(), static_cast<std::size_t>(count));
        }
        kill(-child_, SIGHUP); // what the program left behind in its session
        return WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1;
    }

    bool write_input(const std::string& bytes) override {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (master_ < 0)
            return false;
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const ssize_t written = ::write(master_, bytes.data() + offset, bytes.size() - offset);
            if (written < 0 && (errno == EINTR || errno == EAGAIN)) {
                pollfd ready{master_, POLLOUT, 0};
                poll(&ready, 1, 100);
                continue;
            }
            if (written <= 0)
                return false;
            offset += static_cast<std::size_t>(written);
        }
        return true;
    }

    void resize(unsigned short rows, unsigned short columns) override {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (master_ < 0 || rows == 0 || columns == 0)
            return;
        winsize size{};
        size.ws_row = rows;
        size.ws_col = columns;
        ioctl(master_, TIOCSWINSZ, &size);
    }

    bool program_in_foreground() const override {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (master_ < 0)
            return false;
        const pid_t foreground = tcgetpgrp(master_);
        return foreground > 0 && foreground != child_;
    }

private:
    mutable std::mutex io_mutex_;
    int master_ = -1;
    pid_t child_ = -1;
};

class PosixCommandBackend final : public TerminalBackend {
public:
    PosixCommandBackend(CommandOwner owner, pid_t owner_pid, int pipe_fd)
        : owner_(owner)
        , owner_pid_(owner_pid)
        , pipe_(pipe_fd) {}

    ~PosixCommandBackend() override {
        if (pipe_ >= 0)
            close(pipe_);
    }

    int run_loop(std::atomic<bool>& stop_requested, const std::function<void(const char*, std::size_t)>& on_bytes) override {
        std::array<char, 4096> buffer{};
        auto drain = [&] {
            for (int batches = 0; batches < 16; ++batches) {
                const ssize_t count = read(pipe_, buffer.data(), buffer.size());
                if (count > 0) {
                    on_bytes(buffer.data(), static_cast<std::size_t>(count));
                    continue;
                }
                if (count < 0 && errno == EINTR)
                    continue;
                break;
            }
        };
        auto termination_started = Clock::time_point{};
        bool child_exited = false, owner_exited = false, stopped = false;
        int status = 0;
        while (true) {
            drain();
            if (!child_exited)
                child_exited = command_owner_status(owner_, status);
            if (!owner_exited) {
                int owner_status = 0;
                const auto waited = waitpid(owner_pid_, &owner_status, WNOHANG);
                owner_exited = waited == owner_pid_ || (waited < 0 && errno == ECHILD);
            }
            const auto now = Clock::now();
            if (termination_started == Clock::time_point{}) {
                if (child_exited)
                    break;
                if (stop_requested.load()) {
                    stopped = true;
                    termination_started = now;
                    stop_command_owner(owner_);
                }
            } else if (owner_exited || now - termination_started >= kReaperDeadline) {
                break;
            }
            pollfd descriptor{pipe_, POLLIN | POLLHUP, 0};
            const int polled = poll(&descriptor, 1, 50);
            if (polled > 0 && (descriptor.revents & POLLHUP) && !(descriptor.revents & POLLIN))
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (!owner_exited) {
            retain_command_owner(owner_); // still reaping leftovers; runtime shutdown joins it
        } else {
            if (owner_.lifetime_fd >= 0)
                close(owner_.lifetime_fd);
            if (owner_.status_fd >= 0)
                close(owner_.status_fd);
        }
        drain();
        close(pipe_);
        pipe_ = -1;
        int code = -1;
        if (stopped)
            code = 130;
        else if (child_exited && WIFEXITED(status))
            code = WEXITSTATUS(status);
        else if (child_exited && WIFSIGNALED(status))
            code = 128 + WTERMSIG(status);
        return code;
    }

    bool write_input(const std::string&) override {
        return false;
    }
    void resize(unsigned short, unsigned short) override {}
    bool program_in_foreground() const override {
        return false;
    }

private:
    CommandOwner owner_{};
    pid_t owner_pid_ = -1;
    int pipe_ = -1;
};

} // namespace

std::unique_ptr<TerminalBackend> TerminalBackend::start(const TerminalLaunchSpec& spec, std::string* error) {
    if (spec.interactive) {
        const int master = posix_openpt(O_RDWR | O_NOCTTY);
        char name[256];
        if (master < 0 || grantpt(master) || unlockpt(master) || ptsname_r(master, name, sizeof(name))) {
            if (master >= 0)
                close(master);
            if (error)
                *error = "cannot allocate a terminal";
            return nullptr;
        }
        fcntl(master, F_SETFD, FD_CLOEXEC);
        const int slave = open(name, O_RDWR | O_NOCTTY);
        if (slave < 0) {
            close(master);
            if (error)
                *error = "cannot open a terminal";
            return nullptr;
        }
        winsize size{};
        size.ws_row = spec.rows;
        size.ws_col = spec.columns;
        ioctl(slave, TIOCSWINSZ, &size);
#ifdef IUTF8
        if (termios mode{}; spec.one_shot && tcgetattr(slave, &mode) == 0) {
            mode.c_iflag |= IUTF8;
            tcsetattr(slave, TCSANOW, &mode);
        }
#endif
        TerminalLaunchSpec child_spec = spec;
        const std::string term = "TERM=" + spec.term;
        if (!child_spec.command.empty() && !spec.one_shot)
            child_spec.command = "(" + child_spec.command + "\n)\nexec bash -i";
        const pid_t child = fork();
        if (child < 0) {
            close(slave);
            close(master);
            if (error)
                *error = "cannot start the terminal";
            return nullptr;
        }
        if (child == 0) {
            close(master);
            if (setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) < 0)
                _exit(126);
            dup2(slave, STDIN_FILENO);
            dup2(slave, STDOUT_FILENO);
            dup2(slave, STDERR_FILENO);
            if (slave > STDERR_FILENO)
                close(slave);
            for (const int sig : {SIGINT, SIGTERM, SIGHUP, SIGPIPE, SIGQUIT, SIGCHLD})
                std::signal(sig, SIG_DFL);
            sigset_t none;
            sigemptyset(&none);
            sigprocmask(SIG_SETMASK, &none, nullptr);
            close_descriptors_except(STDERR_FILENO, STDERR_FILENO);
            exec_in_child(child_spec, "-lic", term.c_str());
        }
        close(slave);
        return std::make_unique<PosixPtyBackend>(master, child);
    }

    int output[2];
    if (pipe(output) != 0) {
        if (error)
            *error = "pipe failed";
        return nullptr;
    }
    CommandOwner owner;
    const pid_t pid = fork_command_owner(owner, output[0], output[1]);
    if (pid < 0) {
        close(output[0]);
        close(output[1]);
        if (error)
            *error = "fork failed";
        return nullptr;
    }
    if (pid == 0) {
        close(STDIN_FILENO);
        if (open("/dev/null", O_RDONLY) != STDIN_FILENO)
            _exit(126);
        dup2(output[1], STDOUT_FILENO);
        dup2(output[1], STDERR_FILENO);
        close(output[0]);
        close(output[1]);
        exec_in_child(spec, "-lc", "TERM=dumb");
    }
    close(output[1]);
    const int flags = fcntl(output[0], F_GETFL, 0);
    if (flags < 0 || fcntl(output[0], F_SETFL, flags | O_NONBLOCK) != 0) {
        shutdown_command_owner(owner);
        close(output[0]);
        if (error)
            *error = "cannot monitor command output";
        return nullptr;
    }
    fcntl(output[0], F_SETFD, FD_CLOEXEC);
    return std::make_unique<PosixCommandBackend>(owner, pid, output[0]);
}

} // namespace nebula::platform
