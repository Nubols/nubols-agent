#pragma once

#include "cli/options.hpp"
#include "client/runtime_client.hpp"

#include <memory>
#include <optional>
#include <string>

// The runtime a terminal starts for itself, in a process of its own. If
// either process dies the other one notices and ends cleanly.
class PrivateRuntime {
public:
    // On POSIX, forks (call before this process has threads); on Windows,
    // spawns a child `nubols --internal-private-runtime` subprocess.
    explicit PrivateRuntime(const CliOptions& cli);
    // Tells it to stop, saving what was running, and waits for it.
    ~PrivateRuntime();
    PrivateRuntime(const PrivateRuntime&) = delete;
    PrivateRuntime& operator=(const PrivateRuntime&) = delete;

    struct Ready {
        nebula::client::Endpoint endpoint;
        std::string workspace;
        std::string warning; // for the user, "" when all is well
    };
    // Nothing when it could not start; it has said why.
    std::optional<Ready> wait_until_ready();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
