#pragma once

#include "client/runtime_client.hpp"

#include <functional>
#include <map>
#include <optional>

namespace tui {

// Only the UI thread changes connections, after joining the current feed.
struct Connection {
    std::shared_ptr<nebula::client::RuntimeClient> client;
    std::string address;
    std::string chat;
};
inline std::map<std::string, Connection> runtime_connections;
inline std::string active = "local";
inline std::string disconnect;
inline bool keep_active = false;
inline std::string next_connection_workspace;
inline std::string next_connection_name;
inline bool new_chat_on_switch = false;
inline std::string new_chat_cwd;
inline std::string selected_chat;
inline std::function<void(const std::string&)> on_disconnect_runtime;
inline std::function<bool()> on_reconnect_cloud;
// Brings the connected runtimes in line with the saved ones, which other
// frontends (the desktop app, another terminal) may have changed.
inline std::function<void()> on_follow_saved;

void connect_runtime(nebula::client::Endpoint endpoint);
const nebula::client::RuntimeClient& runtime();

// A request that waits for the chat's turn to end. When stopped() turns
// true, as Ctrl+C does, it gives up and returns nothing. A refusal returns {"error": text} instead of throwing.
std::optional<nlohmann::json> wait_for_chat(const std::string& method, const std::string& path, const nlohmann::json& body,
                                            const std::function<bool()>& stopped);

} // namespace tui
