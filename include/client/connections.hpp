#pragma once

#include <optional>
#include <string>
#include <vector>

namespace nebula::client {
struct Connection {
    std::string name;
    std::string address;
    std::string workspace;
};

struct CloudSession {
    std::string origin;
    std::string workspace_id;
    std::string token;
    std::string url;
    bool auto_connect = true;
};

bool connection_name(const std::string& name);
std::optional<Connection> find_connection(const std::string& name);
std::vector<Connection> connections();
void save_connection(const Connection& entry);
void rename_connection(const std::string& name, const std::string& replacement);
void remove_connection(const std::string& name);

std::optional<CloudSession> load_cloud_session();
void save_cloud_session(const CloudSession& session);
void set_cloud_auto_connect(bool enabled);
void clear_cloud_session();
} // namespace nebula::client
