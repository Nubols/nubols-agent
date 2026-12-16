#include "platform/ssh_tunnel.hpp"

#include <stdexcept>

namespace nebula::platform {

struct SshTunnel::Impl {};

SshTunnel::SshTunnel()
    : impl_(std::make_unique<Impl>()) {}

SshTunnel::~SshTunnel() = default;

PrivateRuntime::Ready SshTunnel::start(const std::string& /*target*/, const std::string& /*workspace*/,
                                       const std::string& /*api_version*/) {
    throw std::runtime_error(
        "SSH stream-local socket forwarding is not supported on native Windows; connect with HTTPS or Nubols Cloud");
}

} // namespace nebula::platform
