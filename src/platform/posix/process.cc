#include "platform/process.hpp"

#include <arpa/inet.h>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

// POSIX calls shared by Linux and macOS.
namespace nebula::platform {

long long spawn_detached(const std::vector<std::string>& argv, const std::string& cwd, const std::string& error_log) {
    if (argv.empty())
        return -1;
    // Everything the child needs is prepared before fork: after it, only
    // async-signal-safe calls.
    std::vector<char*> args;
    for (const auto& arg : argv)
        args.push_back(const_cast<char*>(arg.c_str()));
    args.push_back(nullptr);
    const pid_t child = fork();
    if (child != 0)
        return child < 0 ? -1 : static_cast<long long>(child);
    setsid();
    const int none = open("/dev/null", O_RDWR);
    const int errors = open(error_log.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (none >= 0) {
        dup2(none, STDIN_FILENO);
        dup2(none, STDOUT_FILENO);
    }
    dup2(errors >= 0 ? errors : none, STDERR_FILENO);
    for (int fd = STDERR_FILENO + 1; fd < 1024; ++fd)
        close(fd);
    if (chdir(cwd.c_str()) != 0)
        _exit(1);
    execv(args[0], args.data());
    _exit(127);
}

long long hold_loopback_request(int port, const std::string& request) {
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        close(fd);
        return -1;
    }
    for (std::size_t sent = 0; sent < request.size();) {
        const ssize_t count = write_no_sigpipe(fd, request.data() + sent, request.size() - sent);
        if (count <= 0) {
            close(fd);
            return -1;
        }
        sent += static_cast<std::size_t>(count);
    }
    return fd;
}

void release_held_request(long long handle) {
    if (handle >= 0)
        close(static_cast<int>(handle));
}

bool shares_local_runtime() {
    return true;
}

int start_outside_entry(int, char**) {
    return -1; // only Windows has such packages
}

int detached_exit_status(long long pid) {
    int status = 0;
    if (waitpid(static_cast<pid_t>(pid), &status, WNOHANG) != static_cast<pid_t>(pid))
        return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128;
}

long long process_id() {
    return static_cast<long long>(getpid());
}

std::tm utc_time(std::time_t time) {
    std::tm utc{};
    gmtime_r(&time, &utc);
    return utc;
}

std::tm local_time(std::time_t time) {
    std::tm local{};
    localtime_r(&time, &local);
    return local;
}

void install_stop_signals(void (*handler)(int)) {
    struct sigaction action {};
    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    std::signal(SIGPIPE, SIG_IGN);
}

bool write_owner_message(int owner, const std::string& data) {
    return write_no_sigpipe(owner, data.data(), data.size()) == static_cast<ssize_t>(data.size());
}

OwnerLinkEvent wait_for_owner(int owner, const std::atomic<bool>& stop) {
    while (!stop.load()) {
        pollfd link{owner, POLLIN, 0};
        const int ready = poll(&link, 1, 100);
        if (ready <= 0)
            continue;
        char goodbye = 0;
        if (read(owner, &goodbye, 1) == 1)
            return OwnerLinkEvent::Goodbye;
        return OwnerLinkEvent::Died;
    }
    return OwnerLinkEvent::Interrupted;
}

bool open_url(const std::string& url) {
#ifdef __APPLE__
    const std::string cmd = "open '" + url + "' </dev/null >/dev/null 2>&1 &";
#else
    const std::string cmd =
        "(xdg-open '" + url + "' || powershell.exe -NoProfile -Command \"Start-Process '" + url + "'\") </dev/null >/dev/null 2>&1 &";
#endif
    return std::system(cmd.c_str()) == 0;
}

} // namespace nebula::platform
