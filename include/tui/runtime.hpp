#pragma once

#include "client/runtime_client.hpp"

namespace tui {

// The runtime this TUI shows. main connects it once, before the TUI starts.
void connect_runtime(nebula::client::Endpoint endpoint);
const nebula::client::RuntimeClient& runtime();

} // namespace tui
