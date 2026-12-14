#pragma once

// Operating-system SSH runtime tunnel (forwards the remote private runtime
// socket over an SSH connection). Implemented in src/platform/posix/ssh_tunnel.cc
// and src/platform/windows/ssh_tunnel.cc.

#include "cli/private_runtime.hpp"

#include <memory>
#include <string>

namespace nebula::platform {

class SshTunnel {
public:
    SshTunnel();
    ~SshTunnel();
    SshTunnel(const SshTunnel&) = delete;
    SshTunnel& operator=(const SshTunnel&) = delete;

    PrivateRuntime::Ready start(const std::string& target, const std::string& workspace, const std::string& api_version);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nebula::platform
