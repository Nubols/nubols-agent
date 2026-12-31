#include "config/mcp.hpp"
#include "config/env.hpp"
#include "platform/subprocess.hpp"
#include "platform/terminal.hpp"
#include "platform/tls.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/mcp_auth.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/wsl_side.hpp"
#include "session/session.hpp"
#include "tools/registry.hpp"
#include "util/json_io.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>

#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <vector>

#include <curl/curl.h>
#include <thread>
#include <unordered_set>

// ── Abstract MCP session ──────────────────────────────────────────────────────

struct MCPSession {
    std::string name;
    std::string error;
    int next_id = 1;
    bool transport_failed = false;
    std::mutex rpc_mtx;

    virtual ~MCPSession() = default;

    virtual std::optional<json> rpc(const std::string& method, const json& params = json::object(), bool expect_response = true) = 0;
};

struct McpRuntime {
    std::shared_ptr<MCPSession> session;
    McpServerInfo info;
    std::unordered_set<std::string> tools;
    std::vector<Tool> definitions;
};

struct McpState {
    std::string cwd;
    mutable std::shared_mutex state_mtx;
    std::mutex load_mtx;
    std::map<std::string, McpCatalogEntry> catalog;
    std::map<std::string, McpRuntime> runtime;
    std::uint64_t next_generation = 0, revision = 0, used = 0;
};
struct McpManager::Impl {
    std::mutex mutex;
    std::map<std::string, std::shared_ptr<McpState>> scopes;
    std::uint64_t clock = 0;
    std::shared_ptr<McpState> get(const std::string& cwd);
};
McpManager::McpManager()
    : impl_(std::make_unique<Impl>()) {}
McpManager::~McpManager() = default;
McpManager& McpManager::instance() {
    static McpManager manager;
    return manager;
}
std::map<std::string, McpCatalogEntry> McpManager::catalog(const std::string& cwd) const {
    const auto state = impl_->get(cwd);
    std::shared_lock<std::shared_mutex> lock(state->state_mtx);
    return state->catalog;
}
std::map<std::string, McpServerInfo> McpManager::stats(const std::string& cwd) const {
    const auto state = impl_->get(cwd);
    std::shared_lock<std::shared_mutex> lock(state->state_mtx);
    std::map<std::string, McpServerInfo> result;
    for (const auto& [name, runtime] : state->runtime)
        result.emplace(name, runtime.info);
    return result;
}
bool McpManager::is_excluded_by_default(const std::string& name, const std::string& cwd) const {
    const auto state = impl_->get(cwd);
    std::shared_lock<std::shared_mutex> lock(state->state_mtx);
    auto it = state->catalog.find(name);
    return it != state->catalog.end() && it->second.excluded_by_default;
}
bool McpManager::is_loaded(const std::string& name, const std::string& cwd) const {
    const auto state = impl_->get(cwd);
    std::shared_lock<std::shared_mutex> lock(state->state_mtx);
    auto it = state->runtime.find(name);
    return it != state->runtime.end() && it->second.session && it->second.info.state == "loaded";
}

// ── Shared helpers ────────────────────────────────────────────────────────────

static bool mcp_cancelled() {
    const auto* run = current_run_context();
    return run && run->stop_flag && run->stop_flag->load();
}
static bool mcp_lock(std::unique_lock<std::mutex>& lock) {
    while (!mcp_cancelled()) {
        if (lock.try_lock())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

static json extract_result(const json& mcp_result) {
    if (!mcp_result.contains("content") || !mcp_result["content"].is_array())
        return mcp_result;
    std::string text;
    for (auto& block : mcp_result["content"])
        if (block.value("type", "") == "text")
            text += block.value("text", "");
    return {{"output", text}};
}

static std::string default_mcp_description(const json& cfg) {
    if (cfg.contains("description") && cfg["description"].is_string())
        return cfg["description"].get<std::string>();
    if (cfg.contains("url"))
        return "HTTP MCP server";
    if (cfg.contains("command"))
        return "stdio MCP server";
    return "MCP server";
}

// ── Transport 1: stdio ────────────────────────────────────────────────────────

struct MCPProcess : MCPSession {
    std::unique_ptr<nebula::platform::Subprocess> proc;
    std::string read_buf;

    MCPProcess() = default;
    MCPProcess(const MCPProcess&) = delete;
    MCPProcess& operator=(const MCPProcess&) = delete;

    ~MCPProcess() override {
        if (proc) {
            proc->close_stdin();
            proc->terminate(150);
        }
    }

    using Deadline = std::chrono::steady_clock::time_point;
    bool write_msg(const json& msg, Deadline deadline) {
        if (mcp_cancelled()) {
            transport_failed = true;
            error = "MCP stdio request cancelled";
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            transport_failed = true;
            error = "MCP stdio request timed out";
            return false;
        }
        const std::string line = msg.dump() + "\n";
        if (!proc || !proc->write_stdin(line.data(), line.size())) {
            transport_failed = true;
            error = "MCP stdio connection closed while writing";
            return false;
        }
        return true;
    }
    std::string read_line(Deadline deadline) {
        while (true) {
            if (mcp_cancelled()) {
                transport_failed = true;
                error = "MCP stdio request cancelled";
                return {};
            }
            auto pos = read_buf.find('\n');
            if (pos != std::string::npos) {
                std::string line = read_buf.substr(0, pos);
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                read_buf = read_buf.substr(pos + 1);
                return line;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                transport_failed = true;
                error = "MCP stdio request timed out";
                return {};
            }
            char buf[1024];
            const int n = proc ? proc->read_stdout(buf, sizeof(buf), 20) : -1;
            if (n == 0)
                continue;
            if (n < 0) {
                transport_failed = true;
                error = "MCP stdio connection closed while reading";
                std::string line = read_buf;
                read_buf.clear();
                return line;
            }
            read_buf.append(buf, static_cast<size_t>(n));
            if (read_buf.size() > 1024 * 1024) {
                transport_failed = true;
                error = "MCP stdio response exceeds 1 MiB";
                return {};
            }
        }
    }

    std::optional<json> rpc(const std::string& method, const json& params, bool expect_response) override {
        if (transport_failed)
            return std::nullopt;
        json msg = {{"jsonrpc", "2.0"}, {"method", method}};
        int id = -1;
        if (expect_response) {
            id = next_id++;
            msg["id"] = id;
        }
        if (!params.empty())
            msg["params"] = params;
        error.clear();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        if (!write_msg(msg, deadline))
            return std::nullopt;
        if (!expect_response)
            return std::nullopt;

        for (int i = 0; i < 32; ++i) {
            std::string line = read_line(deadline);
            if (line.empty())
                return std::nullopt;
            json resp = json::parse(line, nullptr, false);
            if (resp.is_discarded() || !resp.contains("id"))
                continue;
            if (resp["id"].get<int>() != id)
                continue;
            if (resp.contains("error")) {
                emit_diagnostic(
                    {{"source", "mcp:" + name}, {"severity", "error"}, {"message", resp["error"].dump()}, {"error", resp["error"]}});
                return std::nullopt;
            }
            return resp.value("result", json::object());
        }
        return std::nullopt;
    }
};

static std::unique_ptr<MCPProcess> spawn_stdio(const std::string& name, const json& cfg, const std::string& cwd, std::string& error) {
    nebula::platform::SubprocessOptions opts;
    for (auto& a : cfg["command"])
        opts.argv.push_back(a.get<std::string>());
    opts.cwd = cwd;
    opts.stdin_pipe = true;
    opts.stdout_pipe = true;
    // Background protocol servers must not repaint an interactive terminal.
    // Preserve redirected stderr for headless callers and log collection.
    opts.stderr_null = nebula::platform::is_stderr_tty();
    opts.own_process_tree = true;
    if (cfg.contains("env") && cfg["env"].is_object())
        for (auto& [k, v] : cfg["env"].items())
            opts.env[k] = expand_env_vars(v.get<std::string>());
    // On the other side of Windows and WSL when only that one has the program.
    auto launch = nebula::runtime::wsl::launch(std::move(opts.argv), cwd, std::move(opts.env));
    if (!launch.error.empty()) {
        error = launch.error;
        return nullptr;
    }
    opts.argv = std::move(launch.argv);
    opts.env = std::move(launch.env);

    auto child = nebula::platform::Subprocess::spawn(opts);
    if (!child)
        return nullptr;

    auto proc = std::make_unique<MCPProcess>();
    proc->name = name;
    proc->proc = std::move(child);
    return proc;
}

// ── Transport 2: HTTP ─────────────────────────────────────────────────────────

struct MCPHttpSession : MCPSession {
    std::string url;
    std::vector<std::string> header_list;
    json auth_config;

    MCPHttpSession() = default;
    MCPHttpSession(const MCPHttpSession&) = delete;
    MCPHttpSession& operator=(const MCPHttpSession&) = delete;

    std::string http_post(const std::string& body) {
        error.clear();
        const bool explicit_auth = std::any_of(header_list.begin(), header_list.end(), [](std::string header) {
            std::transform(header.begin(), header.end(), header.begin(), [](unsigned char c) {
                return std::tolower(c);
            });
            return header.rfind("authorization:", 0) == 0;
        });
        auto post = [&](const std::string& token, long& status, std::string& challenge) {
            CURL* curl = curl_easy_init();
            nebula::platform::configure_curl_tls(curl);
            if (!curl)
                return std::string{};
            std::string response;
            curl_slist* headers = nullptr;
            headers = curl_slist_append(headers, "Content-Type: application/json");
            headers = curl_slist_append(headers, "Accept: application/json, text/event-stream");
            for (const auto& header : header_list)
                headers = curl_slist_append(headers, header.c_str());
            if (!token.empty())
                headers = curl_slist_append(headers, ("Authorization: Bearer " + token).c_str());
            curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
            curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
            curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 30000L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 5000L);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
            curl_easy_setopt(
                curl, CURLOPT_WRITEFUNCTION, +[](char* ptr, size_t size, size_t count, void* data) -> size_t {
                    auto* text = static_cast<std::string*>(data);
                    const auto n = size * count;
                    if (text->size() + n > 1024 * 1024)
                        return 0;
                    text->append(ptr, n);
                    return n;
                });
            curl_easy_setopt(curl, CURLOPT_HEADERDATA, &challenge);
            curl_easy_setopt(
                curl, CURLOPT_HEADERFUNCTION, +[](char* ptr, size_t size, size_t count, void* data) -> size_t {
                    const auto n = size * count;
                    std::string line(ptr, n);
                    std::string key = line.substr(0, line.find(':'));
                    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
                        return std::tolower(c);
                    });
                    if (key == "www-authenticate")
                        *static_cast<std::string*>(data) = line.substr(line.find(':') + 1);
                    return n;
                });
            const auto* run = current_run_context();
            if (run && run->stop_flag) {
                curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
                curl_easy_setopt(curl, CURLOPT_XFERINFODATA, run->stop_flag);
                curl_easy_setopt(
                    curl, CURLOPT_XFERINFOFUNCTION, +[](void* data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
                        return static_cast<std::atomic<bool>*>(data)->load() ? 1 : 0;
                    });
            }
            const auto result = curl_easy_perform(curl);
            curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            if (result != CURLE_OK) {
                error = "MCP HTTP request failed";
                return std::string{};
            }
            return response;
        };
        try {
            // Unauthenticated HTTP transports remain supported; OAuth requires HTTPS or loopback.
            bool oauth_transport = true;
            try {
                (void)nebula::runtime::canonical_mcp_resource(url);
            } catch (...) {
                oauth_transport = false;
            }
            auto token = explicit_auth || !oauth_transport ? "" : nebula::runtime::mcp_access_token(auth_config);
            long status = 0;
            std::string challenge;
            auto response = post(token, status, challenge);
            if (status == 401 && !explicit_auth && oauth_transport && !token.empty()) {
                token = nebula::runtime::mcp_access_token(auth_config, true, token);
                if (!token.empty()) {
                    challenge.clear();
                    response = post(token, status, challenge);
                }
            }
            if (status == 401 || (status == 403 && challenge.find("insufficient_scope") != std::string::npos)) {
                if (oauth_transport)
                    nebula::runtime::note_mcp_authorization(name, auth_config, status, challenge);
                error = "MCP authorization required: " + name;
                return "";
            }
            if (status < 200 || status >= 300) {
                error = "MCP HTTP status " + std::to_string(status);
                return "";
            }
            return response;
        } catch (const std::exception& failure) {
            error = failure.what();
            return "";
        }
    }

    static std::optional<json> parse_response(const std::string& raw, int id) {
        json resp = json::parse(raw, nullptr, false);
        if (!resp.is_discarded()) {
            if (resp.contains("error"))
                return std::nullopt;
            return resp.value("result", json::object());
        }

        std::istringstream ss(raw);
        std::string line;
        while (std::getline(ss, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.rfind("data: ", 0) != 0)
                continue;
            std::string data = line.substr(6);
            if (data == "[DONE]")
                break;
            resp = json::parse(data, nullptr, false);
            if (resp.is_discarded() || !resp.contains("id"))
                continue;
            if (resp["id"].get<int>() != id)
                continue;
            if (resp.contains("error"))
                return std::nullopt;
            return resp.value("result", json::object());
        }
        return std::nullopt;
    }

    std::optional<json> rpc(const std::string& method, const json& params, bool expect_response) override {
        json msg = {{"jsonrpc", "2.0"}, {"method", method}};
        int id = -1;
        if (expect_response) {
            id = next_id++;
            msg["id"] = id;
        }
        if (!params.empty())
            msg["params"] = params;

        std::string raw = http_post(msg.dump());
        if (!expect_response || raw.empty())
            return std::nullopt;
        return parse_response(raw, id);
    }
};

static std::unique_ptr<MCPHttpSession> connect_http(const std::string& name, const json& cfg) {
    auto sess = std::make_unique<MCPHttpSession>();
    sess->name = name;
    sess->auth_config = cfg;
    sess->url = cfg.value("url", "");
    if (sess->url.empty())
        return nullptr;

    if (cfg.contains("headers") && cfg["headers"].is_object())
        for (auto& [k, v] : cfg["headers"].items())
            sess->header_list.push_back(k + ": " + expand_env_vars(v.get<std::string>()));

    return sess;
}

// ── Tool filter ───────────────────────────────────────────────────────────────

static std::unordered_set<std::string> json_string_set(const json& cfg, const std::string& key) {
    std::unordered_set<std::string> s;
    if (!cfg.contains(key) || !cfg[key].is_array())
        return s;
    for (auto& v : cfg[key])
        if (v.is_string())
            s.insert(v.get<std::string>());
    return s;
}

static bool tool_allowed(const std::string& mcp_name, const std::unordered_set<std::string>& include,
                         const std::unordered_set<std::string>& exclude) {
    if (!include.empty())
        return include.count(mcp_name) > 0;
    if (!exclude.empty())
        return exclude.count(mcp_name) == 0;
    return true;
}

struct McpToolDefinition {
    std::string name;
    std::string description;
    json schema;
};

static bool handshake(MCPSession& sess, bool is_http, const json& cfg, McpServerInfo& info,
                      std::vector<McpToolDefinition>& definitions) {
    auto init = sess.rpc("initialize", {{"protocolVersion", "2024-11-05"},
                                        {"capabilities", json::object()},
                                        {"clientInfo", {{"name", "nubols"}, {"version", "0.1"}}}});
    if (!init)
        return false;

    if (!is_http)
        sess.rpc("notifications/initialized", json::object(), false);

    auto tools_resp = sess.rpc("tools/list");
    if (!tools_resp || !tools_resp->contains("tools"))
        return false;

    auto include = json_string_set(cfg, "include");
    auto exclude = json_string_set(cfg, "exclude");

    int count = 0, skipped = 0;
    for (auto& tool : (*tools_resp)["tools"]) {
        std::string mcp_name = tool.value("name", "");
        if (!tool_allowed(mcp_name, include, exclude)) {
            ++skipped;
            continue;
        }
        definitions.push_back(
            {mcp_name, "[MCP:" + sess.name + "] " + tool.value("description", ""), tool.value("inputSchema", json::object())});
        ++count;
    }

    info.tools = count;
    info.filtered = skipped;
    return true;
}

// ── Catalog + on-demand loading ───────────────────────────────────────────────

std::shared_ptr<McpState> McpManager::Impl::get(const std::string& cwd) {
    const auto snapshot = nebula::runtime::capabilities(cwd);
    std::shared_ptr<McpState> state, retired_scope;
    {
        std::lock_guard<std::mutex> guard(mutex);
        auto found = scopes.find(snapshot->cwd);
        if (found == scopes.end()) {
            // Active operations retain their own state/connection references.
            if (scopes.size() >= 16) {
                auto oldest = std::min_element(scopes.begin(), scopes.end(), [](const auto& a, const auto& b) {
                    return a.second->used < b.second->used;
                });
                retired_scope = std::move(oldest->second);
                scopes.erase(oldest);
            }
            state = std::make_shared<McpState>();
            state->cwd = snapshot->cwd;
            scopes.emplace(snapshot->cwd, state);
        } else
            state = found->second;
        state->used = ++clock;
    }
    retired_scope.reset();
    std::vector<std::shared_ptr<MCPSession>> retired;
    {
        std::unique_lock<std::shared_mutex> lock(state->state_mtx);
        if (snapshot->revision <= state->revision)
            return state;
        std::map<std::string, McpCatalogEntry> catalog;
        for (const auto& [name, config] : snapshot->mcp_servers) {
            auto old = state->catalog.find(name);
            const auto generation =
                old != state->catalog.end() && old->second.config == config ? old->second.generation : ++state->next_generation;
            catalog[name] = {default_mcp_description(config), config,
                             std::find(snapshot->excluded_mcps.begin(), snapshot->excluded_mcps.end(), name) !=
                                 snapshot->excluded_mcps.end(),
                             generation};
        }
        for (auto it = state->runtime.begin(); it != state->runtime.end();) {
            const auto entry = catalog.find(it->first);
            if (entry == catalog.end() || it->second.info.generation != entry->second.generation) {
                if (it->second.session)
                    retired.push_back(std::move(it->second.session));
                if (entry == catalog.end()) {
                    it = state->runtime.erase(it);
                    continue;
                }
                it->second.tools.clear();
                it->second.definitions.clear();
                it->second.info = {0, 0, "stale", entry->second.generation, ""};
            }
            ++it;
        }
        state->catalog = std::move(catalog);
        state->revision = snapshot->revision;
    }
    return state;
}
void McpManager::reload_catalog(const std::string& cwd) {
    (void)impl_->get(cwd);
}

McpLoadResult McpManager::ensure_server(const std::string& name, const std::string& cwd) {
    return ensure_server(impl_->get(cwd), name);
}
McpLoadResult McpManager::ensure_server(const std::shared_ptr<McpState>& state, const std::string& name) {
    std::unique_lock<std::mutex> load_lock(state->load_mtx, std::defer_lock);
    if (!mcp_lock(load_lock))
        return {false, "MCP request cancelled", 0};

    json cfg;
    std::uint64_t generation = 0;
    {
        std::unique_lock<std::shared_mutex> lock(state->state_mtx);
        auto catalog_it = state->catalog.find(name);
        if (catalog_it == state->catalog.end())
            return {false, "MCP server not found: " + name, 0};
        generation = catalog_it->second.generation;
        auto runtime_it = state->runtime.find(name);
        if (runtime_it != state->runtime.end() && runtime_it->second.session && runtime_it->second.info.state == "loaded" &&
            runtime_it->second.info.generation == generation) {
            return {true, "", runtime_it->second.info.tools};
        }
        cfg = catalog_it->second.config;

        auto& runtime = state->runtime[name];
        runtime.info.state = "reconnecting";
        runtime.info.generation = generation;
        runtime.info.error.clear();
    }

    auto fail = [&](const std::string& error) {
        std::shared_ptr<MCPSession> retired_session;
        {
            std::unique_lock<std::shared_mutex> lock(state->state_mtx);
            auto catalog_it = state->catalog.find(name);
            auto runtime_it = state->runtime.find(name);
            if (catalog_it != state->catalog.end() && runtime_it != state->runtime.end() &&
                catalog_it->second.generation == generation) {
                retired_session = std::move(runtime_it->second.session);
                runtime_it->second.tools.clear();
                runtime_it->second.definitions.clear();
                runtime_it->second.info.tools = 0;
                runtime_it->second.info.filtered = 0;
                runtime_it->second.info.state =
                    error.find("MCP authorization") != std::string::npos ? "authorization_required" : "failed";
                runtime_it->second.info.error = error;
            }
        }
        retired_session.reset();
        return McpLoadResult{false, error, 0};
    };

    bool is_http = cfg.contains("url");
    bool is_stdio = cfg.contains("command");

    std::shared_ptr<MCPSession> sess;
    if (is_http) {
        auto h = connect_http(name, cfg);
        if (!h)
            return fail("bad HTTP config for MCP: " + name);
        sess = std::move(h);
    } else if (is_stdio) {
        std::string problem;
        auto p = spawn_stdio(name, cfg, state->cwd, problem);
        if (!p)
            return fail("failed to spawn MCP: " + name + (problem.empty() ? "" : ": " + problem));
        sess = std::move(p);
    } else {
        return fail("MCP server '" + name + "' needs 'command' or 'url'");
    }

    McpServerInfo server_info;
    server_info.generation = generation;
    std::vector<McpToolDefinition> definitions;
    if (!handshake(*sess, is_http, cfg, server_info, definitions))
        return fail(sess->error.empty() ? "MCP handshake failed: " + name : sess->error);

    std::shared_ptr<MCPSession> retired_session;
    {
        std::unique_lock<std::shared_mutex> lock(state->state_mtx);
        auto catalog_it = state->catalog.find(name);
        if (catalog_it == state->catalog.end() || catalog_it->second.generation != generation) {
            return {false, "MCP configuration changed while connecting: " + name, 0};
        }
        auto& runtime = state->runtime[name];
        retired_session = std::move(runtime.session);
        runtime.session = sess;
        runtime.tools.clear();
        for (const auto& definition : definitions)
            runtime.tools.insert(definition.name);
        server_info.state = "loaded";
        server_info.error.clear();
        runtime.info = server_info;
    }
    retired_session.reset();

    std::vector<Tool> tools;
    tools.reserve(definitions.size());
    for (auto& definition : definitions) {
        const std::string tool_name = definition.name;
        tools.emplace_back("mcp:" + name + "/" + tool_name, std::move(definition.description), std::move(definition.schema),
                           [name, tool_name, cwd = state->cwd](const json& args) {
                               return McpManager::instance().call_tool(name, tool_name, args, cwd);
                           });
    }
    {
        std::unique_lock<std::shared_mutex> lock(state->state_mtx);
        auto catalog = state->catalog.find(name);
        auto runtime = state->runtime.find(name);
        if (catalog == state->catalog.end() || runtime == state->runtime.end() || catalog->second.generation != generation ||
            runtime->second.info.state != "loaded")
            return {false, "MCP configuration changed while publishing: " + name, 0};
        runtime->second.definitions = std::move(tools);
    }
    return {true, "", server_info.tools};
}

json McpManager::call_tool(const std::string& server_name, const std::string& tool_name, const json& args, const std::string& cwd) {
    const auto state = impl_->get(cwd);
    McpLoadResult load = ensure_server(state, server_name);
    if (!load.ok)
        return {{"error", load.error}};

    std::shared_ptr<MCPSession> session;
    {
        std::shared_lock<std::shared_mutex> lock(state->state_mtx);
        auto catalog_it = state->catalog.find(server_name);
        auto runtime_it = state->runtime.find(server_name);
        if (catalog_it == state->catalog.end() || runtime_it == state->runtime.end() || !runtime_it->second.session ||
            runtime_it->second.info.state != "loaded" || runtime_it->second.info.generation != catalog_it->second.generation ||
            runtime_it->second.tools.count(tool_name) == 0) {
            return {{"error", "MCP tool is unavailable in the current generation"}};
        }
        session = runtime_it->second.session;
    }

    std::unique_lock<std::mutex> lock(session->rpc_mtx, std::defer_lock);
    if (!mcp_lock(lock))
        return {{"error", "MCP request cancelled"}};
    auto result = session->rpc("tools/call", {{"name", tool_name}, {"arguments", args}});
    if (!result) {
        if (session->transport_failed || session->error.find("MCP authorization") != std::string::npos) {
            std::unique_lock<std::shared_mutex> state_lock(state->state_mtx);
            auto current = state->runtime.find(server_name);
            if (current != state->runtime.end() && current->second.session == session) {
                current->second.info.state = session->transport_failed ? "failed" : "authorization_required";
                current->second.info.error = session->error;
                current->second.definitions.clear();
                current->second.tools.clear();
                current->second.info.tools = 0;
                if (session->transport_failed)
                    current->second.session.reset();
            }
        }
        return {{"error", session->error.empty() ? "MCP call failed" : session->error}};
    }
    return extract_result(*result);
}

json McpManager::definitions(const std::string& cwd) const {
    const auto state = impl_->get(cwd);
    std::shared_lock<std::shared_mutex> lock(state->state_mtx);
    json result = json::array();
    for (const auto& [name, runtime] : state->runtime) {
        (void)name;
        if (runtime.info.state != "loaded")
            continue;
        for (const auto& tool : runtime.definitions)
            result.push_back({{"name", tool.name}, {"description", tool.description}, {"parameters", tool.schema}});
    }
    return result;
}
std::optional<Tool> McpManager::find_tool(const std::string& name, const std::string& cwd) const {
    const auto state = impl_->get(cwd);
    std::shared_lock<std::shared_mutex> lock(state->state_mtx);
    for (const auto& [server, runtime] : state->runtime) {
        (void)server;
        if (runtime.info.state == "loaded")
            for (const auto& tool : runtime.definitions)
                if (tool.name == name)
                    return tool;
    }
    return std::nullopt;
}
void init_mcp_catalog(const std::string& cwd) {
    McpManager::instance().reload_catalog(cwd);
}
std::map<std::string, McpCatalogEntry> mcp_catalog(const std::string& cwd) {
    return McpManager::instance().catalog(cwd);
}
bool is_mcp_server_excluded_by_default(const std::string& name, const std::string& cwd) {
    return McpManager::instance().is_excluded_by_default(name, cwd);
}
McpLoadResult ensure_mcp_server(const std::string& name, const std::string& cwd) {
    return McpManager::instance().ensure_server(name, cwd);
}
bool is_mcp_server_loaded(const std::string& name, const std::string& cwd) {
    return McpManager::instance().is_loaded(name, cwd);
}
std::map<std::string, McpServerInfo> mcp_stats(const std::string& cwd) {
    return McpManager::instance().stats(cwd);
}
