#include "platform/process.hpp"

#include <csignal>
#include <cstdlib>
#include <poll.h>
#include <unistd.h>

// POSIX calls shared by Linux and macOS.
namespace nebula::platform {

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
