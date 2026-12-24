#include "config/mcp.hpp"
#include "httplib.h"
#include "runtime/configuration/credential_store.hpp"
#include "runtime/configuration/mcp_auth.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/paths.hpp"
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
using json = nebula::Json;
namespace fs = std::filesystem;
using namespace nebula::runtime;
void check(bool ok, const char* message) {
    if (!ok) {
        std::cerr << "FAIL: " << message << "\n";
        std::exit(1);
    }
}
template <class Fn>
void rejects(Fn fn, const char* message) {
    bool failed = false;
    try {
        fn();
    } catch (const std::exception&) {
        failed = true;
    }
    check(failed, message);
}
int main(int argc, char** argv) {
    if (argc == 4 && std::string(argv[1]) == "--token-child") {
        configure_paths({argv[2], (fs::path(argv[2]) / ".nubols").string()});
        try {
            return mcp_access_token(json{{"url", argv[3]}}, true, "access-secret") == "refreshed-secret" ? 0 : 1;
        } catch (...) {
            return 2;
        }
    }
    char temp[] = "/tmp/nubols-mcp-auth-XXXXXX";
    const char* dir = mkdtemp(temp);
    check(dir, "mkdtemp");
    fs::path root(dir);
    configure_paths({root.string(), (root / ".nubols").string()});
    httplib::Server server;
    server.new_task_queue = [] {
        return new httplib::ThreadPool(1);
    };
    const int port = server.bind_to_any_port("127.0.0.1");
    check(port > 0, "bind fake provider");
    const auto origin = "http://127.0.0.1:" + std::to_string(port);
    json issued;
    std::string expected_challenge;
    std::atomic<bool> mismatch{false}, expired{false}, metadata_pkce{true}, reject_access{false};
    std::atomic<int> registrations{0}, refreshes{0};
    server.Get("/.well-known/oauth-protected-resource/mcp", [&](const auto&, auto& res) {
        res.set_content(json{{"resource", mismatch ? origin + "/other" : origin + "/mcp"},
                             {"authorization_servers", json::array({origin + "/issuer"})},
                             {"scopes_supported", json::array({"read", "write"})}}
                            .dump(),
                        "application/json");
    });
    server.Get("/.well-known/oauth-authorization-server/issuer", [&](const auto&, auto& res) {
        res.set_content(json{{"issuer", origin + "/issuer"},
                             {"authorization_endpoint", origin + "/authorize"},
                             {"token_endpoint", origin + "/token"},
                             {"registration_endpoint", origin + "/register"},
                             {"code_challenge_methods_supported", json::array({metadata_pkce ? "S256" : "plain"})}}
                            .dump(),
                        "application/json");
    });
    server.Post("/register", [&](const auto& req, auto& res) {
        issued = json::parse(req.body);
        ++registrations;
        res.set_content(json{{"client_id", "registered-client"}, {"token_endpoint_auth_method", "none"}}.dump(), "application/json");
    });
    server.Post("/token", [&](const auto& req, auto& res) {
        check(req.get_param_value("resource") == origin + "/mcp", "token resource indicator");
        check(req.get_param_value("client_id") == "registered-client" || req.get_param_value("client_id") == "static-client",
              "client identity");
        if (req.get_param_value("grant_type") == "refresh_token") {
            ++refreshes;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (expired) {
                res.status = 400;
                res.set_content(R"({"error":"invalid_grant"})", "application/json");
                return;
            }
            check(req.get_param_value("refresh_token") == "refresh-secret", "refresh rotation");
            res.set_content(
                R"({"access_token":"refreshed-secret","refresh_token":"rotated-secret","token_type":"Bearer","expires_in":3600})",
                "application/json");
        } else {
            const auto verifier = req.get_param_value("code_verifier");
            check(verifier.size() >= 43, "PKCE verifier length");
            unsigned char hash[32];
            SHA256(reinterpret_cast<const unsigned char*>(verifier.data()), verifier.size(), hash);
            std::string challenge(44, '\0');
            EVP_EncodeBlock(reinterpret_cast<unsigned char*>(challenge.data()), hash, 32);
            for (char& ch : challenge) {
                if (ch == '+')
                    ch = '-';
                if (ch == '/')
                    ch = '_';
            }
            while (!challenge.empty() && challenge.back() == '=')
                challenge.pop_back();
            check(challenge == expected_challenge, "PKCE S256 proof");
            res.set_content(
                R"({"access_token":"access-secret","refresh_token":"refresh-secret","token_type":"Bearer","expires_in":3600})",
                "application/json");
        }
    });
    server.Post("/mcp", [&](const auto& req, auto& res) {
        const auto header = req.get_header_value("Authorization");
        if (header != "Bearer refreshed-secret" && (header != "Bearer access-secret" || reject_access.load())) {
            res.status = 401;
            res.set_header("WWW-Authenticate",
                           "Bearer resource_metadata=\"" + origin + "/.well-known/oauth-protected-resource/mcp\",scope=\"read\"");
            res.set_content("{}", "application/json");
            return;
        }
        const auto rpc = json::parse(req.body);
        json result = json::object();
        if (rpc["method"] == "tools/list")
            result["tools"] = json::array({{{"name", "ping"}, {"description", "Ping"}, {"inputSchema", {{"type", "object"}}}}});
        else if (rpc["method"] == "tools/call")
            result["content"] = json::array({{{"type", "text"}, {"text", "pong"}}});
        res.set_content(json{{"jsonrpc", "2.0"}, {"id", rpc.at("id")}, {"result", result}}.dump(), "application/json");
    });
    server.Get("/authorize", [&](const auto& req, auto& res) {
        check(req.get_param_value("resource") == origin + "/mcp", "authorization resource indicator");
        check(req.get_param_value("scope") == "read", "challenge scopes override metadata scopes");
        expected_challenge = req.get_param_value("code_challenge");
        res.set_content("ok", "text/plain");
    });
    std::thread serving([&] {
        server.listen_after_bind();
    });
    auto cleanup = [&] {
        server.stop();
        serving.join();
        fs::current_path(root.parent_path());
        fs::remove_all(root);
    };
    try {
        json config{{"url", origin + "/mcp"}};
        check(mcp_access_token(config).empty(), "no credentials means no bearer token");
        std::ofstream(root / ".nubols/mcp.json") << json{{"servers", json::array({{{"name", "fixture"}, {"url", origin + "/mcp"}}})}};
        init_mcp_catalog();
        const auto unauthorized = ensure_mcp_server("fixture");
        check(!unauthorized.ok && mcp_stats().at("fixture").state == "authorization_required",
              "protected MCP reports login requirement");

        const auto event = begin_mcp_authorization("fixture", config, origin + "/callback", "Bearer scope=\"read\"");
        const auto authorization = event.at("authorization_url").get<std::string>();
        httplib::Client client(origin);
        auto response = client.Get(authorization.substr(origin.size()));
        check(response && response->status == 200, "authorization request");
        check(event.dump().find("secret") == std::string::npos && registrations == 1,
              "event excludes secrets, registration performed");
        check(complete_mcp_authorization(event.at("state"), "code")["status"] == "authorized", "code exchanged");
        rejects(
            [&] {
                complete_mcp_authorization(event.at("state"), "code");
            },
            "state cannot be replayed");
        check(mcp_access_token(config) == "access-secret", "stored credential reused");
        check(ensure_mcp_server("fixture").ok, "login reconnects and discovers tools");
        reject_access.store(true);
        check(McpManager::instance().call_tool("fixture", "ping", json::object())["output"] == "pong",
              "401 refresh retries MCP tool call");
        check(mcp_access_token(config) == "refreshed-secret" && refreshes == 1, "forced refresh uses rotation once");
        for (const auto& entry : fs::directory_iterator(root / ".nubols/oauth/mcp")) {
            struct stat st {};
            stat(entry.path().c_str(), &st);
            check((st.st_mode & 0777) == 0600, "private token storage");
        }

        const auto stale_flow = begin_mcp_authorization("fixture", config, origin + "/callback");
        // Reset only the test fixture to an expired grant. Both independent
        // processes must reread under the lock and share one rotated token.
        for (const auto& entry : fs::directory_iterator(root / ".nubols/oauth/mcp")) {
            if (entry.path().extension() != ".json")
                continue;
            CredentialTransaction transaction(entry.path().string());
            auto record = transaction.read();
            record["access_token"] = "access-secret";
            record["refresh_token"] = "refresh-secret";
            record["expires_at"] = 1;
            record["refresh_generation"] = 1;
            transaction.save(record);
        }
        const auto endpoint = origin + "/mcp";
        pid_t readers[2];
        for (auto& child : readers) {
            child = fork();
            check(child >= 0, "fork independent token reader");
            if (!child) {
                execl("/proc/self/exe", "/proc/self/exe", "--token-child", dir, endpoint.c_str(), nullptr);
                _exit(127);
            }
        }
        for (auto child : readers) {
            int status;
            check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                  "independent process obtains refreshed token");
        }
        check(refreshes == 2, "concurrent processes perform only one additional refresh");
        rejects(
            [&] {
                complete_mcp_authorization(stale_flow.at("state"), "code");
            },
            "pending authorization cannot overwrite refreshed credentials");
        check(mcp_access_token(config) == "refreshed-secret", "newer grant survives stale authorization");

        json static_config{{"url", origin + "/mcp"}, {"oauth", {{"client_id", "static-client"}}}};
        const auto second = begin_mcp_authorization("static", static_config, origin + "/callback");
        cancel_mcp_authorization(second.at("state"));
        check(registrations == 1, "preregistered client skips registration");
        rejects(
            [&] {
                complete_mcp_authorization(second.at("state"), "code");
            },
            "cancelled state rejected");
        mismatch = true;
        rejects(
            [&] {
                begin_mcp_authorization("bad", config, origin + "/callback");
            },
            "resource metadata audience mismatch rejected");
        mismatch = false;
        metadata_pkce = false;
        rejects(
            [&] {
                begin_mcp_authorization("bad", config, origin + "/callback");
            },
            "PKCE downgrade rejected");
        metadata_pkce = true;
        rejects(
            [&] {
                canonical_mcp_resource("http://remote.example/mcp");
            },
            "remote plain HTTP rejected");
        rejects(
            [&] {
                canonical_mcp_resource("https://example.com/mcp#fragment");
            },
            "fragment rejected");
        expired = true;
        rejects(
            [&] {
                mcp_access_token(config, true);
            },
            "revoked refresh token requires new authorization");
        check(mcp_access_token(config).empty(), "revoked credentials removed");
        const auto changed_callback = begin_mcp_authorization("fixture", config, origin + "/other-callback");
        check(registrations == 2, "new loopback callback re-registers dynamic client");
        cancel_mcp_authorization(changed_callback.at("state"));

        cleanup();
    } catch (const std::exception& error) {
        std::cerr << error.what() << "\n";
        cleanup();
        return 1;
    }
    std::cout << "PASS: MCP discovery, resource binding, PKCE, registration, storage, refresh and cancellation\n";
}
