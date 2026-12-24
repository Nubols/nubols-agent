#include "http/security.hpp"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

class TempHome {
public:
    TempHome() {
        char pattern[] = "/tmp/nubols-http-security-test-XXXXXX";
        char* created = mkdtemp(pattern);
        require(created != nullptr, "create temporary HOME");
        path_ = created;
        require(setenv("HOME", path_.c_str(), 1) == 0, "set temporary HOME");
        unsetenv("NUBOLS_HTTP_BIND");
        unsetenv("NUBOLS_HTTP_TOKEN");
        unsetenv("NUBOLS_HTTP_ALLOWED_ORIGINS");
        std::filesystem::current_path(path_);
    }

    ~TempHome() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }

    const std::filesystem::path& path() const {
        return path_;
    }

private:
    std::filesystem::path path_;
};

// A browser's DELETE has no body and no Content-Length. The next request on the
// connection must be answered at once, not taken for that body.
void request_after_delete() {
    httplib::Server server;
    server.Delete("/file", [](const httplib::Request&, httplib::Response& res) {
        res.status = 204;
    });
    server.Post("/file", [](const httplib::Request& req, httplib::Response& res) {
        res.set_content("got " + req.body, "text/plain");
    });
    const int port = server.bind_to_any_port("127.0.0.1");
    std::thread listening([&] {
        server.listen_after_bind();
    });
    server.wait_until_ready();
    const int client = socket(AF_INET, SOCK_STREAM, 0);
    timeval limit{2, 0};
    setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    require(connect(client, reinterpret_cast<sockaddr*>(&address), sizeof address) == 0, "connect to the test server");
    const auto exchange = [&](const std::string& request, const std::string& until) {
        require(send(client, request.data(), request.size(), 0) == static_cast<ssize_t>(request.size()), "send a request");
        std::string answer;
        char bytes[1024];
        while (answer.find(until) == std::string::npos) {
            const auto count = recv(client, bytes, sizeof bytes, 0);
            if (count <= 0)
                break;
            answer.append(bytes, static_cast<size_t>(count));
        }
        return answer.find(until) != std::string::npos;
    };
    for (int round = 0; round < 2; ++round) {
        require(exchange("DELETE /file HTTP/1.1\r\nHost: x\r\n\r\n", "\r\n\r\n"), "a DELETE without a body is answered");
        require(exchange("POST /file HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello", "got hello"),
                "the request after a DELETE is answered at once");
    }
    close(client);
    server.stop();
    listening.join();
}

} // namespace

int main() {
    request_after_delete();
    TempHome home;
    unsetenv("NUBOLS_HTTP_PORT");
    require(load_http_port() == 7777, "default runtime port is retained");
    setenv("NUBOLS_HTTP_PORT", "43125", 1);
    require(load_http_port() == 43125, "host port override is per process");
    for (const char* value : {"", "0", "65536", "12x", "-1"}) {
        setenv("NUBOLS_HTTP_PORT", value, 1);
        bool rejected = false;
        try {
            load_http_port();
        } catch (const std::exception&) {
            rejected = true;
        }
        require(rejected, "invalid runtime port override is rejected");
    }
    unsetenv("NUBOLS_HTTP_PORT");
    HttpSecurityConfig generated = load_http_security_config();
    require(generated.bind_address == "127.0.0.1", "HTTP binds to loopback by default");
    require(generated.bearer_token.size() == 64, "missing HTTP token generates 256 bits of key material");
    const auto token_path = home.path() / ".nubols" / "http-token";
    require(std::filesystem::exists(token_path), "generated token is persisted");
    const auto permissions = std::filesystem::status(token_path).permissions();
    using perms = std::filesystem::perms;
    require((permissions & (perms::group_all | perms::others_all)) == perms::none, "generated token is owner-only");

    HttpSecurityConfig invalid;
    invalid.bearer_token = "token";
    invalid.allowed_origins = {"*"};
    require(http_security_error(invalid).has_value(), "wildcard CORS configuration is rejected");

    HttpSecurityConfig exposed;
    exposed.bind_address = "0.0.0.0";
    exposed.bearer_token = "short-token";
    require(http_security_error(exposed).has_value(), "a short token is refused beyond loopback");
    exposed.bearer_token = std::string(43, 'k');
    require(!http_security_error(exposed).has_value(), "a long token is accepted beyond loopback");
    exposed.bind_address = "127.0.0.1";
    exposed.bearer_token = "t";
    require(!http_security_error(exposed).has_value(), "loopback keeps accepting a short development token");

    HttpSecurityConfig security;
    security.bearer_token = "test-token";
    security.allowed_origins = {"https://app.example"};

    httplib::Server server;
    install_http_security(server, security);
    server.Get("/", [](const httplib::Request&, httplib::Response& response) {
        response.set_content("ok", "text/plain");
    });
    server.Get("/control", [](const httplib::Request&, httplib::Response& response) {
        response.set_content("secret", "text/plain");
    });
    server.Get("/health/live", [](const httplib::Request&, httplib::Response& response) {
        response.set_content("live", "text/plain");
    });
    server.Get("/health/ready", [](const httplib::Request&, httplib::Response& response) {
        response.set_content("ready", "text/plain");
    });
    server.Get("/version", [](const httplib::Request&, httplib::Response& response) {
        response.set_content("version", "text/plain");
    });

    const int port = server.bind_to_any_port("127.0.0.1");
    require(port > 0, "bind isolated HTTP security test server");
    std::thread worker([&server] {
        server.listen_after_bind();
    });
    httplib::Client client("127.0.0.1", port);

    auto health = client.Get("/");
    require(health && health->status == 200, "health endpoint remains public");
    auto live = client.Get("/health/live");
    require(live && live->status == 200, "liveness endpoint remains public");
    auto ready = client.Get("/health/ready");
    require(ready && ready->status == 200, "readiness endpoint remains public");

    auto protected_version = client.Get("/version");
    require(protected_version && protected_version->status == 401, "runtime discovery requires the local bearer token");

    auto missing = client.Get("/control");
    require(missing && missing->status == 401, "control endpoint rejects missing credentials");
    require(missing->get_header_value("WWW-Authenticate") == "Bearer", "authentication challenge identifies bearer scheme");

    auto wrong = client.Get("/control", {{"Authorization", "Bearer wrong"}});
    require(wrong && wrong->status == 401, "control endpoint rejects wrong bearer token");

    httplib::Headers allowed_headers = {{"Authorization", "Bearer test-token"}, {"Origin", "https://app.example"}};
    auto allowed = client.Get("/control", allowed_headers);
    require(allowed && allowed->status == 200 && allowed->body == "secret", "valid bearer token reaches control endpoint");
    require(allowed->get_header_value("Access-Control-Allow-Origin") == "https://app.example",
            "configured origin receives an exact CORS response");

    auto disallowed = client.Get("/control", {{"Authorization", "Bearer test-token"}, {"Origin", "https://evil.example"}});
    require(disallowed && disallowed->status == 200, "CORS policy does not replace bearer authentication");
    require(!disallowed->has_header("Access-Control-Allow-Origin"), "unconfigured origin receives no CORS access");

    auto preflight = client.Options("/control", {{"Origin", "https://app.example"}, {"Access-Control-Request-Method", "GET"}});
    require(preflight && preflight->status == 204, "configured origin passes preflight without bearer token");
    require(preflight->get_header_value_count("Access-Control-Allow-Origin") == 1, "preflight emits one allow-origin header");
    require(preflight->get_header_value_count("Access-Control-Allow-Headers") == 1, "preflight emits one allow-headers header");
    require(preflight->get_header_value_count("Access-Control-Allow-Methods") == 1, "preflight emits one allow-methods header");
    require(preflight->get_header_value("Access-Control-Allow-Headers").find("Authorization") != std::string::npos,
            "preflight permits the bearer header");
    require(preflight->get_header_value("Access-Control-Allow-Headers").find("If-Match") != std::string::npos,
            "preflight permits the revision header a delete carries");
    for (const char* method : {"PUT", "PATCH", "DELETE"})
        require(preflight->get_header_value("Access-Control-Allow-Methods").find(method) != std::string::npos,
                "preflight permits every method the interface uses");

    auto rejected_preflight =
        client.Options("/control", {{"Origin", "https://evil.example"}, {"Access-Control-Request-Method", "GET"}});
    require(rejected_preflight && rejected_preflight->status == 403, "unconfigured origin fails preflight");

    server.stop();
    worker.join();
    std::cout << "PASS: HTTP authentication, binding, and CORS policy\n";
    return 0;
}
