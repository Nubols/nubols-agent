#pragma once

#include "client/runtime_client.hpp"

#include <functional>
#include <optional>

namespace tui {

// The runtime this TUI shows. main connects it once, before the TUI starts.
void connect_runtime(nebula::client::Endpoint endpoint);
const nebula::client::RuntimeClient& runtime();

// A request that waits for the chat's turn to end. When stopped() turns
// true, as Ctrl+C does, it gives up and returns nothing. A refusal returns {"error": text} instead of throwing.
std::optional<nlohmann::json> wait_for_chat(const std::string& method, const std::string& path, const nlohmann::json& body,
                                            const std::function<bool()>& stopped);

} // namespace tui
