#include "client/connections.hpp"
#include "json.hpp"
#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>

#include <unistd.h>

namespace nebula::client {
namespace fs = std::filesystem;
namespace {
fs::path location() {
    const char* home = std::getenv("HOME");
    if (!home || !fs::path(home).is_absolute())
        throw std::runtime_error("Cannot locate the connection list");
    return fs::path(home) / ".config/nubols/connections";
}

fs::path file(const std::string& name) {
    if (!connection_name(name))
        throw std::runtime_error("Invalid connection name");
    return location() / (name + ".json");
}
} // namespace

bool connection_name(const std::string& name) {
    return !name.empty() && name.size() <= 253 && name.front() != '-' && name.front() != '.' && name != "cloud" && name != "local" &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == std::string::npos;
}

std::optional<Connection> find_connection(const std::string& name) {
    const auto path = file(name);
    if (!fs::exists(path))
        return std::nullopt;
    std::ifstream input(path);
    auto data = nlohmann::json::parse(input, nullptr, false);
    if (!data.is_object() || !data["address"].is_string() || !data["workspace"].is_string())
        throw std::runtime_error("Cannot read saved connection " + name);
    for (const char* key : {"address", "workspace"}) {
        const auto& text = data[key].get_ref<const std::string&>();
        if (std::any_of(text.begin(), text.end(), [](unsigned char ch) {
                return ch < 32 || ch == 127;
            }))
            throw std::runtime_error("Invalid saved connection " + name);
    }
    return Connection{name, data["address"], data["workspace"]};
}

std::vector<Connection> connections() {
    std::vector<Connection> out;
    if (!fs::exists(location()))
        return out;
    for (const auto& item : fs::directory_iterator(location())) {
        const auto name = item.path().stem().string();
        if (item.path().extension() == ".json" && connection_name(name))
            if (auto entry = find_connection(name))
                out.push_back(*entry);
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.name < b.name;
    });
    return out;
}

void save_connection(const Connection& entry) {
    const auto path = file(entry.name);
    fs::create_directories(path.parent_path());
    const auto bytes = nlohmann::json{{"address", entry.address}, {"workspace", entry.workspace}}.dump() + "\n";
    std::string tmp = (path.parent_path() / ".new-XXXXXX").string();
    const int fd = mkstemp(tmp.data());
    if (fd < 0)
        throw std::runtime_error("Cannot create connection file");
    const auto written = write(fd, bytes.data(), bytes.size());
    const int result = close(fd);
    const bool saved = result == 0 && written == static_cast<ssize_t>(bytes.size()) && link(tmp.c_str(), path.c_str()) == 0;
    unlink(tmp.c_str());
    if (!saved)
        throw std::runtime_error("Cannot save connection. Choose an unused name with --name.");
}

void rename_connection(const std::string& name, const std::string& replacement) {
    const auto source = file(name), dest = file(replacement);
    if (link(source.c_str(), dest.c_str()) != 0)
        throw std::runtime_error("Cannot rename connection. Check the names and choose an unused destination.");
    if (unlink(source.c_str()) != 0)
        throw std::runtime_error("Connection copied but original could not be removed");
}
void remove_connection(const std::string& name) {
    if (unlink(file(name).c_str()) != 0)
        throw std::runtime_error("Cannot remove connection " + name);
}

static fs::path cloud_file() {
    return location().parent_path() / "cloud.json";
}

std::optional<CloudSession> load_cloud_session() {
    try {
        const auto path = cloud_file();
        if (!fs::exists(path))
            return std::nullopt;
        std::ifstream input(path);
        auto data = nlohmann::json::parse(input, nullptr, false);
        if (!data.is_object() || !data.value("token", std::string{}).size() || !data.value("url", std::string{}).size())
            return std::nullopt;
        CloudSession s;
        s.origin = data.value("origin", std::string{});
        s.workspace_id = data.value("workspace_id", std::string{});
        s.token = data.value("token", std::string{});
        s.url = data.value("url", std::string{});
        s.auto_connect = data.value("auto_connect", true);
        return s;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

void save_cloud_session(const CloudSession& session) {
    const auto path = cloud_file();
    fs::create_directories(path.parent_path());
    const auto bytes = nlohmann::json{{"origin", session.origin},
                                      {"workspace_id", session.workspace_id},
                                      {"token", session.token},
                                      {"url", session.url},
                                      {"auto_connect", session.auto_connect}}
                           .dump() +
                       "\n";
    std::string tmp = (path.parent_path() / ".cloud-XXXXXX").string();
    const int fd = mkstemp(tmp.data());
    if (fd < 0)
        return;
    const auto written = write(fd, bytes.data(), bytes.size());
    const int closed = close(fd);
    if (closed == 0 && written == static_cast<ssize_t>(bytes.size()))
        (void)rename(tmp.c_str(), path.c_str());
    else
        unlink(tmp.c_str());
}

void set_cloud_auto_connect(bool enabled) {
    auto existing = load_cloud_session();
    if (!existing)
        return;
    existing->auto_connect = enabled;
    save_cloud_session(*existing);
}

void clear_cloud_session() {
    try {
        unlink(cloud_file().c_str());
    } catch (const std::exception&) {
    }
}
} // namespace nebula::client
