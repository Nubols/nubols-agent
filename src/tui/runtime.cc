#include "tui/runtime.hpp"

#include <termios.h>
#include <unistd.h>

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

std::optional<nlohmann::json> wait_for_chat(const std::string& method, const std::string& path, const nlohmann::json& body,
                                            const std::function<bool()>& stopped) {
    // The continuous editor leaves ISIG disabled between prompts, and no
    // editor reads Ctrl+C now: let the terminal deliver SIGINT meanwhile,
    // without flushing queued input.
    struct InterruptScope {
        termios saved{};
        bool changed = false;
        InterruptScope() {
            if (tcgetattr(STDIN_FILENO, &saved) != 0)
                return;
            auto waiting = saved;
            waiting.c_lflag |= ISIG | NOFLSH;
            changed = tcsetattr(STDIN_FILENO, TCSANOW, &waiting) == 0;
        }
        ~InterruptScope() {
            if (changed)
                tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        }
    } interrupts;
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
