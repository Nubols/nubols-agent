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

bool connection_name(const std::string& name);
std::optional<Connection> find_connection(const std::string& name);
std::vector<Connection> connections();
void save_connection(const Connection& entry);
void rename_connection(const std::string& name, const std::string& replacement);
void remove_connection(const std::string& name);
} // namespace nebula::client
