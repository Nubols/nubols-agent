#include "tui/runtime.hpp"

namespace tui {
namespace {
std::unique_ptr<nebula::client::RuntimeClient> connected;
} // namespace

void connect_runtime(nebula::client::Endpoint endpoint) {
    connected = std::make_unique<nebula::client::RuntimeClient>(std::move(endpoint));
}

const nebula::client::RuntimeClient& runtime() {
    if (!connected)
        throw std::logic_error("The TUI has no runtime connection");
    return *connected;
}

} // namespace tui
