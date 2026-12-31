#include "platform/process.hpp"

#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <unistd.h>

namespace nebula::platform {

const char* os_name() {
    return "macos";
}

std::vector<std::string> wsl_distributions() {
    return {};
}

std::string executable_path() {
    char raw[PATH_MAX];
    uint32_t size = sizeof(raw);
    if (_NSGetExecutablePath(raw, &size) != 0)
        return "";
    char resolved[PATH_MAX];
    return realpath(raw, resolved) ? resolved : raw;
}

int pipe_cloexec(int fds[2], int extra_flags) {
    if (pipe(fds) != 0)
        return -1;
    for (int i = 0; i < 2; ++i)
        if (fcntl(fds[i], F_SETFD, FD_CLOEXEC) != 0 || ((extra_flags & O_NONBLOCK) && fcntl(fds[i], F_SETFL, O_NONBLOCK) != 0)) {
            close(fds[0]);
            close(fds[1]);
            return -1;
        }
    return 0;
}

ssize_t write_no_sigpipe(int fd, const void* data, size_t size) {
    // macOS can turn SIGPIPE off for one descriptor.
    fcntl(fd, F_SETNOSIGPIPE, 1);
    return write(fd, data, size);
}

// macOS has no subreaper: the shell leads its own process group instead, and
// the owner signals that group. Descendants that start their own session
// (setsid) leave the group and are not stopped.
bool own_descendants() {
    return true;
}

void prepare_command_shell() {
    setpgid(0, 0);
}

void track_command(pid_t shell) {
    setpgid(shell, shell); // also from the owner's side, so no signal races the child's own call
}

void signal_command_tree(pid_t shell, int sig) {
    if (shell > 0)
        kill(-shell, sig);
}

void close_descriptors_except(int keep_a, int keep_b) {
    const long maximum = sysconf(_SC_OPEN_MAX);
    for (int fd = 3; fd < maximum && fd < 65536; ++fd)
        if (fd != keep_a && fd != keep_b)
            close(fd);
}

const char* reexec_path() {
    return nullptr;
}

} // namespace nebula::platform
