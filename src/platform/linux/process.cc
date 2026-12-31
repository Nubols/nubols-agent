#include "platform/process.hpp"

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace nebula::platform {
namespace {

char* append_literal(char* target, const char* text) {
    while (*text)
        *target++ = *text++;
    *target = '\0';
    return target;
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

} // namespace

const char* os_name() {
    return "linux";
}

std::vector<std::string> wsl_distributions() {
    return {};
}

std::string executable_path() {
    char buffer[4096];
    const auto length = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    return length > 0 ? std::string(buffer, static_cast<size_t>(length)) : "";
}

int pipe_cloexec(int fds[2], int extra_flags) {
    return pipe2(fds, O_CLOEXEC | extra_flags);
}

ssize_t write_no_sigpipe(int fd, const void* data, size_t size) {
    // Block SIGPIPE in this thread only, then discard one raised by this write.
    sigset_t pipe_signal, previous;
    sigemptyset(&pipe_signal);
    sigaddset(&pipe_signal, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_signal, &previous);
    const auto written = write(fd, data, size);
    const int saved = errno;
    if (written < 0 && saved == EPIPE) {
        const timespec now{0, 0};
        sigtimedwait(&pipe_signal, nullptr, &now);
    }
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    errno = saved;
    return written;
}

bool own_descendants() {
    // Orphaned grandchildren, including ones that call setsid, are re-parented
    // to the owner instead of init, so the owner can find and stop them.
    return prctl(PR_SET_CHILD_SUBREAPER, 1) == 0;
}

void prepare_command_shell() {}

void track_command(pid_t) {}

void signal_command_tree(pid_t, int sig) {
    // Direct children cannot have their PIDs reused before this owner reaps
    // them; as a subreaper it is the parent of every orphaned descendant.
    char path[96];
    const auto self = static_cast<unsigned long>(getpid());
    char* next = append_literal(path, "/proc/");
    next = append_number(next, self);
    next = append_literal(next, "/task/");
    next = append_number(next, self);
    append_literal(next, "/children");
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return;
    char buffer[4096];
    long child = 0;
    ssize_t count;
    while ((count = read(fd, buffer, sizeof(buffer))) > 0) {
        for (ssize_t i = 0; i < count; ++i) {
            if (buffer[i] >= '0' && buffer[i] <= '9')
                child = child * 10 + buffer[i] - '0';
            else {
                if (child > 0)
                    kill(static_cast<pid_t>(child), sig);
                child = 0;
            }
        }
    }
    if (child > 0)
        kill(static_cast<pid_t>(child), sig);
    close(fd);
}

void close_descriptors_except(int first, int second) {
    if (first > second) {
        const int temp = first;
        first = second;
        second = temp;
    }
#ifdef SYS_close_range
    bool closed = true;
    if (first > 3 && syscall(SYS_close_range, 3u, static_cast<unsigned>(first - 1), 0u) < 0)
        closed = false;
    if (second > first + 1 && syscall(SYS_close_range, static_cast<unsigned>(first + 1), static_cast<unsigned>(second - 1), 0u) < 0)
        closed = false;
    if (syscall(SYS_close_range, static_cast<unsigned>(second + 1), ~0u, 0u) < 0)
        closed = false;
    if (closed)
        return;
#endif
    const long maximum = sysconf(_SC_OPEN_MAX);
    for (int fd = 3; fd < maximum; ++fd)
        if (fd != first && fd != second)
            close(fd);
}

const char* reexec_path() {
    return "/proc/self/exe";
}

} // namespace nebula::platform
