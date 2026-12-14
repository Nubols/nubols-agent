#include "platform/ssh_tunnel.hpp"
#include "json.hpp"

#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace nebula::platform {
namespace {
using namespace std::chrono_literals;
using nlohmann::json;

// Only this fixed command crosses the remote shell. Send paths as JSON on
// stdin so spaces and shell syntax are literal parts of the directory name.
constexpr auto kStart =
    R"(PATH="$PATH:$HOME/.local/bin:$HOME/.nubols/bin"; export PATH; if command -v nubols >/dev/null; then exec nubols --ssh-runtime; else echo NUBOLS_MISSING; exit 127; fi)";

std::string read_line(int fd, int seconds) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    std::string line;
    while (line.size() < 16384) {
        auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        pollfd input{fd, POLLIN, 0};
        if (remaining.count() <= 0 || poll(&input, 1, static_cast<int>(remaining.count())) <= 0)
            throw std::runtime_error("Timed out waiting for the SSH runtime");
        char ch;
        if (read(fd, &ch, 1) != 1)
            throw std::runtime_error("SSH connection closed. Check SSH access and the remote Nubols version.");
        if (ch == '\n')
            return line;
        line += ch;
    }
    throw std::runtime_error("Oversized SSH runtime response");
}

void send_line(int fd, const json& value) {
    auto data = value.dump() + "\n";
    size_t sent = 0;
    while (sent < data.size()) {
        auto n = write(fd, data.data() + sent, data.size() - sent);
        if (n <= 0)
            throw std::runtime_error("SSH connection closed");
        sent += n;
    }
}
} // namespace

struct SshTunnel::Impl {
    std::string dir = "/tmp/nubols-ssh-XXXXXX";
    int link = -1;
    pid_t pid = -1;

    Impl() {
        if (!mkdtemp(dir.data()))
            throw std::runtime_error("Cannot create private SSH directory");
    }
    ~Impl() {
        if (link >= 0) {
            (void)!write(link, "q", 1);
            close(link);
        }
        if (pid > 0) {
            const auto deadline = std::chrono::steady_clock::now() + 16s;
            while (waitpid(pid, nullptr, WNOHANG) == 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    kill(pid, SIGKILL);
                    waitpid(pid, nullptr, 0);
                    break;
                }
                std::this_thread::sleep_for(20ms);
            }
        }
        std::error_code ignored;
        std::filesystem::remove_all(dir, ignored);
    }
};

SshTunnel::SshTunnel()
    : impl_(std::make_unique<Impl>()) {}

SshTunnel::~SshTunnel() = default;

PrivateRuntime::Ready SshTunnel::start(const std::string& target, const std::string& workspace,
                                       const std::string& api_version) {
    std::signal(SIGPIPE, SIG_IGN);
    const auto control = impl_->dir + "/control";
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0)
        throw std::runtime_error("Cannot open SSH channel");
    impl_->link = ends[0];
    // An editor or clipboard helper must not keep the runtime alive.
    if (fcntl(impl_->link, F_SETFD, FD_CLOEXEC) < 0) {
        close(ends[1]);
        throw std::runtime_error("Cannot protect SSH channel");
    }
    impl_->pid = fork();
    if (impl_->pid == 0) {
        // Interrupting a turn must leave the tunnel open.
        std::signal(SIGINT, SIG_IGN);
        close(impl_->link);
        if (dup2(ends[1], STDIN_FILENO) < 0 || dup2(ends[1], STDOUT_FILENO) < 0)
            _exit(1);
        close(ends[1]);
        execlp("ssh", "ssh", "-T", "-M", "-S", control.c_str(), "-o", "ControlPersist=no", "-o", "ForwardAgent=no", "-o",
               "ForwardX11=no", "-o", "ServerAliveInterval=15", "--", target.c_str(), kStart, nullptr);
        _exit(127);
    }
    close(ends[1]);
    if (impl_->pid < 0)
        throw std::runtime_error("Cannot start SSH");
    send_line(impl_->link, {{"workspace", workspace}, {"api_version", api_version}});
    auto line = read_line(impl_->link, 120);
    if (line == "NUBOLS_MISSING")
        throw std::runtime_error("Nubols is missing on " + target +
                                 ". Install it there and retry:\n  curl -fsSL https://nubols.com/install.sh | bash\n  "
                                 "https://github.com/Nubols/nubols-agent");
    auto response = json::parse(line, nullptr, false);
    if (!response.is_object() || response.value("api_version", "") != api_version)
        throw std::runtime_error("Incompatible SSH runtime. Update Nubols on both machines.");
    std::string remote = response.at("socket");
    // Forward only the private socket created by PrivateListener.
    const std::string prefix = "/tmp/nubols-";
    const std::string suffix = "/runtime.sock";
    if (remote.compare(0, prefix.size(), prefix) != 0 || remote.size() != prefix.size() + 6 + suffix.size() ||
        remote.substr(prefix.size() + 6) != suffix ||
        remote.substr(prefix.size(), 6).find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") !=
            std::string::npos)
        throw std::runtime_error("Invalid remote runtime socket");
    const auto local = impl_->dir + "/runtime.sock";
    const auto forward = local + ":" + remote;
    const pid_t child = fork();
    if (child == 0) {
        close(impl_->link);
        execlp("ssh", "ssh", "-S", control.c_str(), "-O", "forward", "-L", forward.c_str(), "--", target.c_str(), nullptr);
        _exit(127);
    }
    int status = 0;
    if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error("SSH could not forward the private runtime socket. Check stream-local forwarding.");
    return {{local, "", 0, response.at("token")}, response.at("workspace"), response.at("warning")};
}

} // namespace nebula::platform
