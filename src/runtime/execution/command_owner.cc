#include "runtime/execution/command_owner.hpp"
#include "platform/process.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <vector>

namespace {
std::mutex owners_mutex;
std::vector<CommandOwner> owners;
volatile sig_atomic_t owner_stopped = 0;
bool fresh_entry_installed = false;
void owner_signal(int) {
    owner_stopped = 1;
}
char* append_number(char* target, unsigned long value) {
    char reversed[32];
    unsigned count = 0;
    do {
        reversed[count++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value);
    while (count)
        *target++ = reversed[--count];
    *target = '\0';
    return target;
}

// This code runs after fork in a multithreaded runtime. No runtime locks,
// containers, streams, heap allocation, or callbacks are used in the owner.
void close_except(int first, int second) {
    nebula::platform::close_descriptors_except(first, second);
}
long long monotonic_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<long long>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}
pid_t owned_shell = 0;
void signal_children(int sig) {
    nebula::platform::signal_command_tree(owned_shell, sig);
}
[[noreturn]] void own_command(pid_t shell, int status_fd, int lifetime_fd) {
    owned_shell = shell;
    close_except(status_fd, lifetime_fd);
    close(STDIN_FILENO);
    close(STDOUT_FILENO);
    close(STDERR_FILENO);
    long long stopping_at = -1;
    bool shell_reported = false;
    while (true) {
        if (owner_stopped && stopping_at < 0)
            stopping_at = monotonic_ms();
        if (stopping_at >= 0)
            signal_children(monotonic_ms() - stopping_at >= 500 ? SIGKILL : SIGTERM);
        int status = 0;
        pid_t child;
        while ((child = waitpid(-1, &status, WNOHANG)) > 0) {
            if (child == shell && !shell_reported) {
                ssize_t sent;
                do {
                    sent = write(status_fd, &status, sizeof(status));
                } while (sent < 0 && errno == EINTR);
                close(status_fd);
                status_fd = -1;
                shell_reported = true;
            }
        }
        if (child < 0 && errno == ECHILD)
            _exit(shell_reported ? 0 : 126);
        pollfd lease{lifetime_fd, POLLIN | POLLHUP, 0};
        const int ready = poll(&lease, 1, 20);
        if (ready > 0 && (lease.revents & (POLLIN | POLLHUP | POLLERR))) {
            // The runtime never writes data: EOF means cancellation/shutdown
            // or unexpected owner death. No signal-handler cleanup required.
            if (stopping_at < 0)
                stopping_at = monotonic_ms();
            close(lifetime_fd);
            lifetime_fd = -1; // poll's 20 ms timeout now paces escalation
        }
    }
}
void close_owner(CommandOwner& owner) {
    if (owner.lifetime_fd >= 0)
        close(owner.lifetime_fd);
    if (owner.status_fd >= 0)
        close(owner.status_fd);
    owner.lifetime_fd = owner.status_fd = -1;
}
} // namespace

int command_owner_entry(int argc, char** argv) {
    fresh_entry_installed = true; // called before runtime threads exist
    if (argc < 2 || std::strcmp(argv[1], "--internal-command-owner") != 0)
        return -1;
    if (argc != 5)
        return 126;
    char* end = nullptr;
    const long shell = std::strtol(argv[2], &end, 10);
    if (!end || *end || shell <= 0 || shell > 2147483647L)
        return 126;
    const long status_fd = std::strtol(argv[3], &end, 10);
    if (!end || *end || status_fd < 3 || status_fd > 2147483647L)
        return 126;
    const long lifetime_fd = std::strtol(argv[4], &end, 10);
    if (!end || *end || lifetime_fd < 3 || lifetime_fd > 2147483647L || lifetime_fd == status_fd)
        return 126;
    if (fcntl(static_cast<int>(status_fd), F_GETFD) < 0 || fcntl(static_cast<int>(lifetime_fd), F_GETFD) < 0)
        return 126;
    owner_stopped = 0;
    signal(SIGTERM, owner_signal);
    signal(SIGINT, owner_signal);
    signal(SIGHUP, owner_signal);
    signal(SIGPIPE, SIG_IGN);
    own_command(static_cast<pid_t>(shell), static_cast<int>(status_fd), static_cast<int>(lifetime_fd));
}

pid_t fork_command_owner(CommandOwner& owner, int output_read, int output_write) {
    // Reap completed owners on admission so repeated Bash calls do not accumulate
    // zombies, file descriptors, or ownership records during long conversations.
    {
        std::lock_guard<std::mutex> guard(owners_mutex);
        owners.erase(std::remove_if(owners.begin(), owners.end(),
                                    [](auto& prior) {
                                        int status = 0;
                                        const auto waited = waitpid(prior.pid, &status, WNOHANG);
                                        if (waited != prior.pid && !(waited < 0 && errno == ECHILD))
                                            return false;
                                        close_owner(prior);
                                        return true;
                                    }),
                     owners.end());
    }
    int lifetime[2], status[2];
    if (nebula::platform::pipe_cloexec(lifetime) != 0)
        return -1;
    if (nebula::platform::pipe_cloexec(status, O_NONBLOCK) != 0) {
        close(lifetime[0]);
        close(lifetime[1]);
        return -1;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        close(lifetime[0]);
        close(lifetime[1]);
        close(status[0]);
        close(status[1]);
        return -1;
    }
    if (pid == 0) {
        close(lifetime[1]);
        close(status[0]);
        // A session of its own, without the user's terminal: a background
        // process group that touches its terminal is suspended by the kernel,
        // this owner included, and the command's end is never reported.
        if (setsid() < 0 || !nebula::platform::own_descendants())
            _exit(126);
        owner_stopped = 0;
        signal(SIGTERM, owner_signal);
        signal(SIGINT, owner_signal);
        signal(SIGHUP, owner_signal);
        signal(SIGPIPE, SIG_IGN);
        // Close all inherited runtime descriptors except the three needed for
        // the shell and the owner. In particular, no other job lease survives.
        const pid_t shell = fork();
        if (shell < 0)
            _exit(126);
        if (shell == 0) {
            close(lifetime[0]);
            close(status[1]);
            nebula::platform::prepare_command_shell();
            signal(SIGTERM, SIG_DFL);
            signal(SIGINT, SIG_DFL);
            signal(SIGHUP, SIG_DFL);
            signal(SIGPIPE, SIG_DFL);
            // Inherited leases/sockets must not survive even before exec (or
            // on kernels without CLOSE_RANGE_CLOEXEC support).
            close_except(output_read, output_write);
            return 0;
        }
        nebula::platform::track_command(shell);
        close(output_read);
        close(output_write);
        close_except(status[1], lifetime[0]);
        if (fresh_entry_installed && nebula::platform::reexec_path()) {
            // Re-exec after establishing subreaper ownership (preserved by
            // exec). This releases copied session heaps/thread stacks. No
            // extra helper artifact or dependency is needed for installation.
            char shell_arg[32], status_arg[32], lifetime_arg[32];
            append_number(shell_arg, static_cast<unsigned long>(shell));
            append_number(status_arg, static_cast<unsigned long>(status[1]));
            append_number(lifetime_arg, static_cast<unsigned long>(lifetime[0]));
            fcntl(status[1], F_SETFD, 0);
            fcntl(lifetime[0], F_SETFD, 0);
            // Ignored dispositions survive exec; cleanup is driven by the pipe
            // even if a terminal signal arrives before the entry is installed.
            signal(SIGTERM, SIG_IGN);
            signal(SIGINT, SIG_IGN);
            signal(SIGHUP, SIG_IGN);
            execl(nebula::platform::reexec_path(), "nubols-command-owner", "--internal-command-owner", shell_arg, status_arg,
                  lifetime_arg, static_cast<char*>(nullptr));
            signal(SIGTERM, owner_signal);
            signal(SIGINT, owner_signal);
            signal(SIGHUP, owner_signal);
        }
        own_command(shell, status[1], lifetime[0]);
    }
    close(lifetime[0]);
    close(status[1]);
    owner = {pid, lifetime[1], status[0]};
    return pid;
}
bool command_owner_status(CommandOwner& owner, int& status) {
    const auto count = read(owner.status_fd, &status, sizeof(status));
    if (count == static_cast<ssize_t>(sizeof(status)))
        return true;
    if (count == 0) {
        status = 126 << 8;
        return true;
    } // owner setup failure
    return false;
}
void stop_command_owner(CommandOwner& owner) {
    if (owner.lifetime_fd >= 0) {
        close(owner.lifetime_fd);
        owner.lifetime_fd = -1;
    }
}
void retain_command_owner(CommandOwner owner) {
    if (owner.status_fd >= 0)
        close(owner.status_fd);
    owner.status_fd = -1;
    std::lock_guard<std::mutex> guard(owners_mutex);
    owners.push_back(owner);
}
void shutdown_command_owner(CommandOwner& owner) {
    stop_command_owner(owner);
    int status = 0;
    while (waitpid(owner.pid, &status, 0) < 0 && errno == EINTR) {
    }
    close_owner(owner);
}
void shutdown_command_owners() {
    std::vector<CommandOwner> pending;
    {
        std::lock_guard<std::mutex> guard(owners_mutex);
        pending.swap(owners);
    }
    for (auto& owner : pending)
        stop_command_owner(owner);
    for (auto& owner : pending) {
        shutdown_command_owner(owner);
    }
}
