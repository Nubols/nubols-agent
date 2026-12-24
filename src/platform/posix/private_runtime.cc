#include "cli/private_runtime.hpp"
#include "cli/runtime_host.hpp"
#include "util/json.hpp"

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

struct PrivateRuntime::Impl {
    pid_t child = -1;
    int link = -1;
    std::string directory;
};

PrivateRuntime::PrivateRuntime(const CliOptions& cli)
    : impl_(std::make_unique<Impl>()) {
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0)
        throw std::runtime_error("Cannot start the runtime");
    for (const int end : ends)
        fcntl(end, F_SETFD, FD_CLOEXEC);
    std::cout.flush();
    impl_->child = fork();
    if (impl_->child < 0) {
        close(ends[0]);
        close(ends[1]);
        throw std::runtime_error("Cannot start the runtime");
    }
    if (impl_->child == 0) {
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
    impl_->link = ends[0];
}

PrivateRuntime::~PrivateRuntime() {
    if (!impl_)
        return;
    // Without this it would take the closed link for a crash.
    const char goodbye = 'q';
    std::signal(SIGPIPE, SIG_IGN); // it may have ended already
    (void)!write(impl_->link, &goodbye, 1);
    const auto deadline = std::chrono::steady_clock::now() + kStopTimeout;
    int status = 0;
    pid_t ended = 0;
    while ((ended = waitpid(impl_->child, &status, WNOHANG)) == 0 || (ended < 0 && errno == EINTR)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            kill(impl_->child, SIGKILL);
            waitpid(impl_->child, &status, 0);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    close(impl_->link);
    std::error_code ignored;
    if (!impl_->directory.empty())
        std::filesystem::remove_all(impl_->directory, ignored);
}

std::optional<PrivateRuntime::Ready> PrivateRuntime::wait_until_ready() {
    std::string line;
    for (char ch = 0; ch != '\n';) {
        const ssize_t count = read(impl_->link, &ch, 1);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            return std::nullopt;
        line += ch;
    }
    const auto ready = nebula::Json::parse(line, nullptr, false);
    if (!ready.is_object())
        return std::nullopt;
    const std::string socket = ready.value("socket", "");
    const std::string host = ready.value("host", "");
    const int port = ready.value("port", 0);
    if (!socket.empty())
        impl_->directory = std::filesystem::path(socket).parent_path().string();
    return Ready{{socket, host, port, ready.at("token")}, ready.at("workspace"), ready.at("warning")};
}
