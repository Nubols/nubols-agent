#include "auth/api_key_store.hpp"
#include "auth/codex_auth.hpp"
#include "auth/firecrawl_auth.hpp"
#include "auth/opencode_auth.hpp"
#include "config/config.hpp"
#include "http/http_server.hpp"
#include "http/response.hpp"
#include "http/route_groups.hpp"
#include "remote/antigravity_source.hpp"
#include "remote/claude_cli_source.hpp"
#include "remote/provider_discovery.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/shell_command.hpp"

using nebula::http::set_cors;

// Adds where the key in use comes from, when there is one.
static std::string with_source(json status, const std::string& id) {
    if (const auto source = nebula::runtime::saved_key_source(id); !source.empty())
        status["source"] = source;
    return status.dump();
}

void nebula::http::setup_auth_routes(httplib::Server& svr) {
    // The local runtime listens for the browser callback and keeps credentials here.
    svr.Get("/auth/chatgpt", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_header("Cache-Control", "no-store");
        res.set_content(json{{"authenticated", chatgpt_has_credentials()}}.dump(), "application/json");
    });
    svr.Post("/auth/chatgpt", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        res.set_header("Cache-Control", "no-store");
        // "notify" also reports the result as a diagnostic, for a terminal.
        const auto body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
        const auto flow = chatgpt_browser_login_start(body.is_object() && body.value("notify", json(false)) == json(true));
        if (flow.authorization_url.empty()) {
            res.status = 409;
            res.set_content(json{{"error", flow.message}}.dump(), "application/json");
            return;
        }
        res.set_content(
            json{{"flow_id", flow.flow_id}, {"authorization_url", flow.authorization_url}, {"callback_supported", true}}.dump(),
            "application/json");
    });
    svr.Post(R"(/auth/chatgpt/([^/]+)/callback)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        res.set_header("Cache-Control", "no-store");
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("callback_url") || !body["callback_url"].is_string()) {
            res.status = 400;
            res.set_content(R"({"error":"A callback URL is required"})", "application/json");
            return;
        }
        const auto result = chatgpt_browser_login_callback(req.matches[1], body["callback_url"].get<std::string>());
        res.status = result.ok ? 202 : 400;
        res.set_content(json{{result.ok ? "message" : "error", result.message}}.dump(), "application/json");
    });
    svr.Delete("/auth/chatgpt", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        if (!chatgpt_sign_out()) {
            res.status = 500;
            res.set_content(R"({"error":"Could not remove the stored ChatGPT sign-in"})", "application/json");
            return;
        }
        res.status = 204;
    });
    svr.Get(R"(/auth/chatgpt/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        res.set_header("Cache-Control", "no-store");
        const auto status = chatgpt_browser_login_status(req.matches[1]);
        res.set_content(json{{"status", status.status}, {"message", status.message}}.dump(), "application/json");
    });
    svr.Delete(R"(/auth/chatgpt/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        chatgpt_browser_login_cancel(req.matches[1]);
        res.status = 204;
    });

    svr.Get("/auth/claude", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        if (req.has_param("refresh") && req.get_param_value("refresh") == "1")
            claude_cli_forget_status();
        res.set_header("Cache-Control", "no-store");
        res.set_content(claude_cli_status().dump(), "application/json");
    });

    // Claude Code owns its login, which needs a terminal.
    svr.Post("/auth/claude", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
        nebula::runtime::ShellRequest request;
        if (!body.is_object() || !read_terminal_size(body, request.rows, request.columns) ||
            (body.contains("term") && !body["term"].is_string())) {
            res.status = 400;
            res.set_content(R"({"error":"expected rows, columns and term"})", "application/json");
            return;
        }
        request.term = body.value("term", "");
        std::string error;
        const auto login = nebula::runtime::start_claude_login(request, &error);
        if (!login) {
            res.status = 409;
            res.set_content(json{{"error", error}}.dump(), "application/json");
            return;
        }
        res.status = 201;
        res.set_content(json{{"chat", login->chat}, {"terminal", login->id}}.dump(), "application/json");
    });

    svr.Get("/auth/antigravity", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        if (req.has_param("refresh") && req.get_param_value("refresh") == "1")
            antigravity_forget_status();
        res.set_header("Cache-Control", "no-store");
        res.set_content(antigravity_status().dump(), "application/json");
    });

    svr.Post("/auth/antigravity", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
        nebula::runtime::ShellRequest request;
        if (!body.is_object() || !read_terminal_size(body, request.rows, request.columns) ||
            (body.contains("term") && !body["term"].is_string())) {
            res.status = 400;
            res.set_content(R"({"error":"expected rows, columns and term"})", "application/json");
            return;
        }
        request.term = body.value("term", "");
        std::string error;
        const auto login = nebula::runtime::start_antigravity_login(request, &error);
        if (!login) {
            res.status = 409;
            res.set_content(json{{"error", error}}.dump(), "application/json");
            return;
        }
        res.status = 201;
        res.set_content(json{{"chat", login->chat}, {"terminal", login->id}}.dump(), "application/json");
    });

    // The OpenCode Go key is persisted by the runtime beneath NUBOLS_DIR/oauth.
    svr.Get("/auth/opencode", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(with_source({{"authenticated", opencode_has_credentials()}}, "opencode-go"), "application/json");
    });
    svr.Post("/auth/opencode", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        json body;
        try {
            body = json::parse(req.body);
        } catch (...) {
            res.status = 400;
            res.set_content("bad json", "text/plain");
            return;
        }
        const std::string api_key = body.value("api_key", "");
        if (api_key.empty()) {
            res.status = 400;
            res.set_content("api_key is required", "text/plain");
            return;
        }
        if (!opencode_save_api_key(api_key)) {
            res.status = 500;
            res.set_content(json{{"error", "could not save the OpenCode Go API key"}}.dump(), "application/json");
            return;
        }
        res.set_content(json{{"authenticated", true}}.dump(), "application/json");
    });
    svr.Delete("/auth/opencode", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        opencode_clear_credentials();
        res.status = 204;
    });

    // The Firecrawl key for web tools is persisted like the OpenCode Go key.
    svr.Get("/auth/firecrawl", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(with_source({{"authenticated", !firecrawl_api_key().empty()}, {"stored", !firecrawl_stored_api_key().empty()}},
                                    "firecrawl"),
                        "application/json");
    });
    svr.Post("/auth/firecrawl", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const json body = json::parse(req.body, nullptr, false);
        const std::string api_key = body.is_object() ? body.value("api_key", "") : "";
        if (api_key.empty()) {
            res.status = 400;
            res.set_content("api_key is required", "text/plain");
            return;
        }
        if (!firecrawl_save_api_key(api_key)) {
            res.status = 500;
            res.set_content(json{{"error", "could not save the Firecrawl API key"}}.dump(), "application/json");
            return;
        }
        res.set_content(json{{"authenticated", true}, {"stored", true}}.dump(), "application/json");
    });
    svr.Delete("/auth/firecrawl", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        firecrawl_clear_credentials();
        res.status = 204;
    });

    // OpenRouter keys use the shared store; Ollama has no sign-in, only reachability.
    svr.Get("/auth/openrouter", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        res.set_content(with_source({{"authenticated", !config_get_api_key("openrouter").empty()},
                                     {"stored", !stored_api_key("openrouter").empty()}},
                                    "openrouter"),
                        "application/json");
    });
    svr.Post("/auth/openrouter", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const json body = json::parse(req.body, nullptr, false);
        const std::string api_key = body.is_object() ? body.value("api_key", "") : "";
        if (api_key.empty()) {
            res.status = 400;
            res.set_content("api_key is required", "text/plain");
            return;
        }
        if (!save_api_key("openrouter", api_key)) {
            res.status = 500;
            res.set_content(json{{"error", "could not save the OpenRouter API key"}}.dump(), "application/json");
            return;
        }
        res.set_content(json{{"authenticated", true}, {"stored", true}}.dump(), "application/json");
    });
    svr.Delete("/auth/openrouter", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        clear_api_key("openrouter");
        res.status = 204;
    });
    svr.Get("/auth/ollama", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        std::string problem;
        const auto models = discover_provider_models("ollama", &problem);
        json out = {{"available", !models.empty()}, {"base_url", ollama_base_url()}, {"models", models.size()}};
        if (!problem.empty())
            out["error"] = problem;
        res.set_content(out.dump(), "application/json");
    });
}
