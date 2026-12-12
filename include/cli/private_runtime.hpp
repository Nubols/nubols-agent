#pragma once

#include "cli/options.hpp"
#include "client/runtime_client.hpp"

#include <optional>
#include <string>
#include <sys/types.h>

// The runtime a terminal starts for itself, in a process of its own. If
// either process dies the other one notices and ends cleanly.
class PrivateRuntime {
public:
    // Forks: call it before this process has threads.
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
    pid_t child_ = -1;
    int link_ = -1;
    std::string directory_; // of its socket, left behind if it crashes
};
