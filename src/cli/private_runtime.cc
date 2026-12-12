#include "cli/private_runtime.hpp"
#include "cli/runtime_host.hpp"
#include "json.hpp"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
// Long enough for running turns to save and commands to stop.
constexpr auto kStopTimeout = std::chrono::seconds(15);
} // namespace

PrivateRuntime::PrivateRuntime(const CliOptions& cli) {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0)
        throw std::runtime_error("Cannot start the runtime");
    for (const int end : ends)
        fcntl(end, F_SETFD, FD_CLOEXEC);
    std::cout.flush();
    child_ = fork();
    if (child_ < 0) {
        close(ends[0]);
        close(ends[1]);
        throw std::runtime_error("Cannot start the runtime");
    }
    if (child_ == 0) {
        close(ends[0]);
        // The terminal and its Ctrl+C belong to the TUI. Errors still show.
        setsid();
        if (const int none = open("/dev/null", O_RDWR); none >= 0) {
            dup2(none, STDIN_FILENO);
            dup2(none, STDOUT_FILENO);
            if (none > STDERR_FILENO)
                close(none);
        }
        std::exit(run_private_runtime(cli, ends[1]));
    }
    close(ends[1]);
    link_ = ends[0];
}

PrivateRuntime::~PrivateRuntime() {
    // Without this it would take the closed link for a crash.
    const char goodbye = 'q';
    signal(SIGPIPE, SIG_IGN); // it may have ended already
    (void)!write(link_, &goodbye, 1);
    const auto deadline = std::chrono::steady_clock::now() + kStopTimeout;
    int status = 0;
    pid_t ended = 0;
    while ((ended = waitpid(child_, &status, WNOHANG)) == 0 || (ended < 0 && errno == EINTR)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            kill(child_, SIGKILL);
            waitpid(child_, &status, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    close(link_);
    std::error_code ignored;
    if (!directory_.empty())
        std::filesystem::remove_all(directory_, ignored);
}

std::optional<PrivateRuntime::Ready> PrivateRuntime::wait_until_ready() {
    std::string line;
    for (char ch = 0; ch != '\n';) {
        const ssize_t count = read(link_, &ch, 1);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return std::nullopt;
        line += ch;
    }
    const auto ready = nlohmann::json::parse(line, nullptr, false);
    if (!ready.is_object())
        return std::nullopt;
    const std::string socket = ready.at("socket");
    directory_ = std::filesystem::path(socket).parent_path().string();
    return Ready{{socket, "", 0, ready.at("token")}, ready.at("workspace"), ready.at("warning")};
}
