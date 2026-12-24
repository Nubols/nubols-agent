#include "cli/private_runtime.hpp"
#include "platform/process.hpp"
#include "platform/subprocess.hpp"
#include "util/json.hpp"

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
constexpr auto kStopTimeout = std::chrono::seconds(15);
} // namespace

struct PrivateRuntime::Impl {
    std::unique_ptr<nebula::platform::Subprocess> child;
};

PrivateRuntime::PrivateRuntime(const CliOptions& cli)
    : impl_(std::make_unique<Impl>()) {
    const std::string exe = nebula::platform::executable_path();
    if (exe.empty())
        throw std::runtime_error("Cannot locate the nubols executable");

    nebula::platform::SubprocessOptions opts;
    opts.path_search = false;
    opts.argv.push_back(exe);
    opts.argv.push_back("--internal-private-runtime");
    if (!cli.workspace_root.empty()) {
        opts.argv.push_back("--workspace");
        opts.argv.push_back(cli.workspace_root);
    }
    if (!cli.nebula_dir.empty()) {
        opts.argv.push_back("--nubols-dir");
        opts.argv.push_back(cli.nebula_dir);
    }
    if (cli.debug)
        opts.argv.push_back("--debug");
    opts.stdin_pipe = true;
    opts.stdout_pipe = true;
    opts.own_process_tree = true;

    std::cout.flush();
    std::string error;
    impl_->child = nebula::platform::Subprocess::spawn(opts, &error);
    if (!impl_->child)
        throw std::runtime_error("Cannot start the runtime" + (error.empty() ? "" : ": " + error));
}

PrivateRuntime::~PrivateRuntime() {
    if (!impl_ || !impl_->child)
        return;
    const char goodbye = 'q';
    impl_->child->write_stdin(&goodbye, 1);
    impl_->child->close_stdin();
    const auto deadline = std::chrono::steady_clock::now() + kStopTimeout;
    while (!impl_->child->exited()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            impl_->child->terminate(100);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    impl_->child->wait();
}

std::optional<PrivateRuntime::Ready> PrivateRuntime::wait_until_ready() {
    if (!impl_ || !impl_->child)
        return std::nullopt;
    std::string line;
    char ch = 0;
    while (line.size() < 65536) {
        const int n = impl_->child->read_stdout(&ch, 1, 30000);
        if (n <= 0)
            return std::nullopt;
        if (ch == '\n')
            break;
        if (ch != '\r')
            line += ch;
    }
    const auto ready = nebula::Json::parse(line, nullptr, false);
    if (!ready.is_object())
        return std::nullopt;
    return Ready{{ready.value("socket", ""), ready.value("host", ""), ready.value("port", 0), ready.at("token")},
                 ready.at("workspace"),
                 ready.at("warning")};
}
