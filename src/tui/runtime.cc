#include "tui/runtime.hpp"
#include "platform/terminal.hpp"

namespace tui {
void connect_runtime(nebula::client::Endpoint endpoint) {
    runtime_connections[active].client = std::make_shared<nebula::client::RuntimeClient>(std::move(endpoint));
}

const nebula::client::RuntimeClient& runtime() {
    return *runtime_connections.at(active).client;
}

std::optional<nlohmann::json> wait_for_chat(const std::string& method, const std::string& path, const nlohmann::json& body,
                                            const std::function<bool()>& stopped) {
    // The continuous editor leaves ISIG disabled between prompts, and no
    // editor reads Ctrl+C now: let the terminal deliver SIGINT meanwhile,
    // without flushing queued input.
    nebula::platform::InterruptScope interrupts;
    try {
        return runtime().request(method, path, body, stopped);
    } catch (const nebula::client::RuntimeError& error) {
        if (stopped())
            return std::nullopt;
        if (error.status == 0)
            throw;
        return nlohmann::json{{"error", error.what()}};
    }
}

} // namespace tui
