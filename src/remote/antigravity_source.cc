#include "remote/antigravity_source.hpp"
#include "remote/tool_protocol.hpp"

#include "config/mcp.hpp"
#include "httplib.h"
#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "platform/subprocess.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/input_images.hpp"
#include "runtime/paths.hpp"
#include "runtime/runtime_info.hpp"
#include "runtime/usage/plan_limits.hpp"
#include "security/security_mode.hpp"
#include "session/session_manager.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>

namespace {
using json = nebula::Json;
using namespace std::chrono_literals;

constexpr auto kStartupLimit = 90s;
constexpr auto kQuietLimit = 10min;
constexpr auto kIdleSession = 30min;
constexpr auto kIdleStandby = 10min;

// Tests shorten how long an unused process may stay.
std::chrono::seconds idle_limit(std::chrono::seconds usual) {
    const char* value = std::getenv("NUBOLS_ANTIGRAVITY_IDLE_SECONDS");
    return value && *value ? std::chrono::seconds(std::max(1, std::atoi(value))) : usual;
}
constexpr size_t kMaximumSessions = 4;

std::string executable_path() {
    const auto usable = [](const std::filesystem::path& path) {
        std::error_code error;
        return std::filesystem::is_regular_file(path, error);
    };
    if (const auto* override = std::getenv("NUBOLS_ANTIGRAVITY_CLI"); override && *override)
        return usable(override) ? override : "";
    std::istringstream path(std::getenv("PATH") ? std::getenv("PATH") : "");
    std::string dir;
    while (std::getline(path, dir, ':'))
        if (!dir.empty() && usable(std::filesystem::path(dir) / "agy"))
            return (std::filesystem::path(dir) / "agy").string();
    if (const auto* home = std::getenv("HOME")) {
        auto local = std::filesystem::path(home) / ".local/bin/agy";
        if (usable(local))
            return local.string();
    }
    return {};
}

std::string ascii_lower(std::string text) {
    for (char& ch : text)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}

std::string bare_model(const std::string& model) {
    constexpr const char* prefix = "antigravity/";
    return model.rfind(prefix, 0) == 0 ? model.substr(12) : model;
}

bool is_auth_error(const json& error) {
    if (!error.is_object())
        return false;
    const int code = error.value("code", 0);
    if (code == -32000)
        return true;
    const std::string msg = ascii_lower(error.value("message", ""));
    return msg.find("auth") != std::string::npos || msg.find("sign in") != std::string::npos ||
           msg.find("login") != std::string::npos || msg.find("logged in") != std::string::npos;
}

class AcpProcess {
public:
    ~AcpProcess() {
        stop();
    }

    bool start(const std::string& executable, SecurityMode security_mode) {
        nebula::platform::SubprocessOptions opts;
        opts.argv = {executable, "acp", "--stdio"};
        if (security_mode == SecurityMode::Sandbox)
            opts.argv.push_back("--sandbox");
        else if (security_mode == SecurityMode::Full)
            opts.argv.push_back("--dangerously-skip-permissions");
        opts.path_search = false;
        opts.stdin_pipe = true;
        opts.stdout_pipe = true;
        opts.stderr_null = true;
        opts.own_process_tree = true;
        proc_ = nebula::platform::Subprocess::spawn(opts);
        if (!proc_)
            return false;
        reader_ = std::thread([this] {
            read_lines();
        });
        return true;
    }

    bool send(const json& message) {
        const std::lock_guard lock(write_mutex_);
        if (!proc_)
            return false;
        const std::string line = message.dump() + "\n";
        return proc_->write_stdin(line.data(), line.size());
    }

    std::optional<json> next(std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        ready_.wait_for(lock, timeout, [this] {
            return !lines_.empty() || ended_;
        });
        if (lines_.empty())
            return std::nullopt;
        auto line = std::move(lines_.front());
        lines_.pop_front();
        return line;
    }

    bool ended() {
        const std::lock_guard lock(mutex_);
        return ended_ && lines_.empty();
    }

    int next_id() {
        return ++request_id_;
    }

    void stop() {
        {
            const std::lock_guard lock(write_mutex_);
            if (proc_)
                proc_->close_stdin();
        }
        if (proc_)
            proc_->terminate(1000);
        if (reader_.joinable())
            reader_.join();
        proc_.reset();
    }

private:
    void read_lines() {
        std::string partial;
        char buffer[16384];
        while (proc_) {
            const int count = proc_->read_stdout(buffer, sizeof(buffer), -1);
            if (count <= 0)
                break;
            partial.append(buffer, static_cast<size_t>(count));
            size_t pos = 0;
            while (true) {
                const size_t nl = partial.find('\n', pos);
                if (nl == std::string::npos)
                    break;
                std::string raw = partial.substr(pos, nl - pos);
                pos = nl + 1;
                if (!raw.empty() && raw.back() == '\r')
                    raw.pop_back();
                if (raw.empty() || raw.front() != '{')
                    continue;
                auto parsed = json::parse(raw, nullptr, false);
                if (!parsed.is_object())
                    continue;
                {
                    const std::lock_guard lock(mutex_);
                    lines_.push_back(std::move(parsed));
                }
                ready_.notify_one();
            }
            if (pos > 0)
                partial.erase(0, pos);
        }
        {
            const std::lock_guard lock(mutex_);
            ended_ = true;
        }
        ready_.notify_all();
    }

    std::unique_ptr<nebula::platform::Subprocess> proc_;
    int request_id_ = 0;
    std::mutex write_mutex_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<json> lines_;
    bool ended_ = false;
    std::thread reader_;
};

std::optional<json> rpc_call(AcpProcess& proc, const std::string& method, const json& params, std::chrono::milliseconds limit,
                             std::atomic<bool>* stop_flag = nullptr, json* out_error = nullptr) {
    const int id = proc.next_id();
    if (!proc.send({{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}}))
        return std::nullopt;
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (stop_flag && stop_flag->load())
            return std::nullopt;
        const auto msg = proc.next(25ms);
        if (!msg) {
            if (proc.ended())
                return std::nullopt;
            continue;
        }
        if (msg->contains("id") && (*msg)["id"] == id) {
            if (msg->contains("error")) {
                if (out_error)
                    *out_error = (*msg)["error"];
                return std::nullopt;
            }
            return msg->value("result", json::object());
        }
    }
    return std::nullopt;
}

std::pair<std::string, std::string> split_effort_suffix(const std::string& name) {
    if (name.size() < 4 || name.back() != ')')
        return {name, ""};
    const size_t open = name.rfind(" (");
    if (open == std::string::npos)
        return {name, ""};
    const std::string token = ascii_lower(name.substr(open + 2, name.size() - open - 3));
    if (token == "none" || token == "minimal" || token == "low" || token == "medium" || token == "high" || token == "xhigh" ||
        token == "max")
        return {name.substr(0, open), token};
    return {name, ""};
}

int effort_rank(const std::string& effort) {
    static const std::vector<std::string> order = {"none", "minimal", "low", "medium", "high", "xhigh", "max"};
    const auto it = std::find(order.begin(), order.end(), effort);
    return it == order.end() ? 99 : static_cast<int>(it - order.begin());
}

std::string slug_from_name(const std::string& name) {
    std::string out;
    bool dash = false;
    for (unsigned char ch : name) {
        if (std::isalnum(ch)) {
            out.push_back(static_cast<char>(std::tolower(ch)));
            dash = false;
        } else if (!out.empty() && !dash) {
            out.push_back('-');
            dash = true;
        }
    }
    while (!out.empty() && out.back() == '-')
        out.pop_back();
    return out;
}

using VariantMap = std::map<std::string, std::map<std::string, std::string>>;

struct ParsedModels {
    std::vector<RuntimeModelInfo> models;
    VariantMap variants; // bare base slug -> (effort -> raw ACP modelId)
};

ParsedModels parse_acp_models(const json& session_result) {
    ParsedModels parsed;
    std::vector<std::string> thinking_efforts;
    if (session_result.contains("configOptions") && session_result["configOptions"].is_array()) {
        for (const auto& opt : session_result["configOptions"]) {
            if (!opt.is_object())
                continue;
            const std::string id = ascii_lower(opt.value("id", ""));
            const std::string cat = ascii_lower(opt.value("category", ""));
            if (id.find("thought") != std::string::npos || id.find("thinking") != std::string::npos ||
                id.find("effort") != std::string::npos || cat == "thought_level") {
                if (opt.contains("options") && opt["options"].is_array()) {
                    for (const auto& entry : opt["options"]) {
                        if (entry.is_object() && entry.contains("value") && entry["value"].is_string())
                            thinking_efforts.push_back(entry["value"].get<std::string>());
                    }
                }
            }
        }
    }
    std::map<std::string, size_t> grouped_index;
    auto add_model = [&](const std::string& raw_id, const std::string& raw_name, const std::string& desc) {
        if (raw_id.empty())
            return;
        const std::string display = raw_name.empty() ? raw_id : raw_name;
        const auto [base_name, effort] = split_effort_suffix(display);
        if (!effort.empty()) {
            const std::string base_slug = slug_from_name(base_name);
            if (!base_slug.empty()) {
                parsed.variants[base_slug][effort] = raw_id;
                auto it = grouped_index.find(base_slug);
                if (it == grouped_index.end()) {
                    grouped_index[base_slug] = parsed.models.size();
                    parsed.models.push_back(RuntimeModelInfo{"antigravity/" + base_slug,
                                                             base_name,
                                                             desc.empty() ? "Antigravity" : desc,
                                                             "antigravity",
                                                             "",
                                                             ProviderProtocol::InternalSse,
                                                             {effort}});
                } else {
                    auto& efforts = parsed.models[it->second].reasoning_efforts;
                    if (std::find(efforts.begin(), efforts.end(), effort) == efforts.end())
                        efforts.push_back(effort);
                }
                return;
            }
        }
        parsed.models.push_back(RuntimeModelInfo{"antigravity/" + raw_id, display, desc.empty() ? "Antigravity" : desc, "antigravity",
                                                 "", ProviderProtocol::InternalSse, thinking_efforts});
    };
    if (session_result.contains("models") && session_result["models"].is_object()) {
        const auto& models = session_result["models"];
        if (models.contains("availableModels") && models["availableModels"].is_array()) {
            for (const auto& entry : models["availableModels"]) {
                if (!entry.is_object())
                    continue;
                add_model(entry.value("modelId", entry.value("id", "")), entry.value("name", ""), entry.value("description", ""));
            }
        }
    }
    if (parsed.models.empty() && session_result.contains("configOptions") && session_result["configOptions"].is_array()) {
        for (const auto& opt : session_result["configOptions"]) {
            if (!opt.is_object())
                continue;
            if (opt.value("id", "") != "model" && opt.value("category", "") != "model")
                continue;
            if (opt.contains("options") && opt["options"].is_array()) {
                for (const auto& entry : opt["options"]) {
                    if (!entry.is_object())
                        continue;
                    add_model(entry.value("value", ""), entry.value("name", ""), entry.value("description", ""));
                }
            }
        }
    }
    for (auto& model : parsed.models) {
        std::sort(model.reasoning_efforts.begin(), model.reasoning_efforts.end(), [](const std::string& a, const std::string& b) {
            return effort_rank(a) < effort_rank(b);
        });
    }
    return parsed;
}

struct CachedStatus {
    json status;
    std::vector<RuntimeModelInfo> models;
    VariantMap variants;
    std::chrono::steady_clock::time_point expires{};
};

std::mutex status_mutex;
CachedStatus cached_status;
unsigned status_generation = 0; // raised when the sign-in may have changed; guarded by status_mutex

std::string resolve_acp_model_id(const std::string& model, const std::string& effort, const VariantMap& session_variants) {
    auto lookup = [&](const VariantMap& map) -> std::string {
        const auto it = map.find(model);
        if (it == map.end() || it->second.empty())
            return {};
        const auto& by_effort = it->second;
        if (!effort.empty()) {
            if (const auto exact = by_effort.find(ascii_lower(effort)); exact != by_effort.end())
                return exact->second;
        }
        for (const char* preferred : {"medium", "high", "low"}) {
            if (const auto found = by_effort.find(preferred); found != by_effort.end())
                return found->second;
        }
        return by_effort.begin()->second;
    };
    if (const std::string resolved = lookup(session_variants); !resolved.empty())
        return resolved;
    const std::lock_guard lock(status_mutex);
    if (const std::string resolved = lookup(cached_status.variants); !resolved.empty())
        return resolved;
    return model;
}

bool init_supports_system_prompt_append(const json& init) {
    if (!init.is_object() || !init.contains("agentCapabilities") || !init["agentCapabilities"].is_object())
        return false;
    const auto& caps = init["agentCapabilities"];
    return caps.contains("_meta") && caps["_meta"].is_object() && caps["_meta"].contains("antigravity") &&
           caps["_meta"]["antigravity"].is_object() && caps["_meta"]["antigravity"].contains("systemPrompt") &&
           caps["_meta"]["antigravity"]["systemPrompt"].is_object() &&
           caps["_meta"]["antigravity"]["systemPrompt"].value("append", false);
}

struct StandbyProcess {
    std::unique_ptr<AcpProcess> proc;
    std::string executable;
    SecurityMode security_mode = SecurityMode::Default;
    bool supports_system_prompt_append = false;
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
};

std::mutex standby_mutex;
StandbyProcess standby_process;

void stash_standby_process(StandbyProcess candidate) {
    const std::lock_guard lock(standby_mutex);
    std::swap(standby_process, candidate);
}

std::optional<StandbyProcess> take_standby_process(const std::string& exe, SecurityMode mode) {
    const std::lock_guard lock(standby_mutex);
    if (!standby_process.proc || standby_process.proc->ended() || standby_process.executable != exe ||
        standby_process.security_mode != mode)
        return std::nullopt;
    StandbyProcess out = std::move(standby_process);
    standby_process = {};
    return out;
}

void clear_standby_process() {
    const std::lock_guard lock(standby_mutex);
    standby_process = {};
}

bool has_standby_process(const std::string& exe, SecurityMode mode) {
    const std::lock_guard lock(standby_mutex);
    return standby_process.proc && !standby_process.proc->ended() && standby_process.executable == exe &&
           standby_process.security_mode == mode;
}

std::atomic<bool> prewarm_running{false};
// Set when an Antigravity turn is likely soon: the next check then keeps its
// process for it. Any other check closes the process, which holds ~270 MB.
std::atomic<bool> standby_wanted{false};

CachedStatus probe_status() {
    if (g_stop.load())
        return {{{"status", "error"}, {"authenticated", false}}, {}, {}, {}};
    const std::string exe = executable_path();
    if (exe.empty())
        return {{{"status", "missing"}, {"authenticated", false}}, {}, {}, std::chrono::steady_clock::now() + 30s};
    auto proc = std::make_unique<AcpProcess>();
    const std::string cwd = nebula::runtime::workspace_root().string();
    const auto negative_expiry = [] {
        return std::chrono::steady_clock::now() + 5s;
    };
    if (!proc->start(exe, SecurityMode::Default))
        return {{{"status", "error"}, {"authenticated", false}}, {}, {}, negative_expiry()};
    json err;
    const auto init = rpc_call(*proc, "initialize",
                               {{"protocolVersion", 1},
                                {"clientCapabilities", json::object()},
                                {"clientInfo", {{"name", "nubols"}, {"version", nebula::runtime::kVersion}}}},
                               kStartupLimit, &g_stop, &err);
    if (!init)
        return {{{"status", is_auth_error(err) ? "signed_out" : "error"}, {"authenticated", false}}, {}, {}, negative_expiry()};
    err = nullptr;
    const auto session = rpc_call(*proc, "session/new", {{"cwd", cwd}, {"mcpServers", json::array()}}, kStartupLimit, &g_stop, &err);
    if (!session) {
        if (is_auth_error(err))
            return {{{"status", "signed_out"}, {"authenticated", false}}, {}, {}, negative_expiry()};
        return {{{"status", "error"}, {"authenticated", false}}, {}, {}, negative_expiry()};
    }
    auto parsed = parse_acp_models(*session);
    // Keep the initialized process warm so the first chat turn skips the ~1.7s
    // language-server cold start and only pays a ~35ms session/new.
    if (standby_wanted.exchange(false))
        stash_standby_process(StandbyProcess{std::move(proc), exe, SecurityMode::Default, init_supports_system_prompt_append(*init)});
    return {{{"status", "connected"}, {"authenticated", true}, {"executable", exe}},
            std::move(parsed.models),
            std::move(parsed.variants),
            std::chrono::steady_clock::now() + 5min};
}

std::optional<json> recent_status() {
    const std::lock_guard lock(status_mutex);
    if (std::chrono::steady_clock::now() < cached_status.expires && cached_status.status.is_object())
        return cached_status.status;
    return std::nullopt;
}

// Each check starts a whole agy process, so callers that arrive during one
// wait for its answer instead of starting their own.
json check_status(const std::function<bool()>& needed) {
    static std::mutex probe_mutex;
    const std::lock_guard probing(probe_mutex);
    if (!needed())
        if (auto status = recent_status())
            return *status;
    unsigned generation = 0;
    {
        const std::lock_guard lock(status_mutex);
        generation = status_generation;
    }
    auto fresh = probe_status();
    auto status = fresh.status;
    const std::lock_guard lock(status_mutex);
    // A sign-in that changed meanwhile makes this answer too old to keep.
    if (generation == status_generation)
        cached_status = std::move(fresh);
    return status;
}

std::mutex g_tool_runner_mutex;
AntigravityToolRunner g_tool_runner;

bool is_antigravity_native_tool(const std::string& name) {
    static const std::set<std::string> kNative = {
        "bash", "read_file", "edit_file", "search_files", "list_files", "web_fetch", "web_search",
    };
    return kNative.count(name) > 0;
}

// Collect active Nubols-specific tools (such as list_sessions, send_message,
// subagent/terminal/skill/agent tools) that agy acp does not provide natively.
// External MCP tools (containing "__") are already forwarded in mcpServers.
json extract_nubols_mcp_tools(const json& request) {
    json out = json::array();
    if (!request.contains("tools") || !request["tools"].is_array())
        return out;
    for (const auto& tool : request["tools"]) {
        if (!tool.is_object())
            continue;
        const std::string name = tool.value("name", "");
        if (name.empty() || is_antigravity_native_tool(name) || name.find("__") != std::string::npos)
            continue;
        json schema =
            tool.contains("input_schema") && tool["input_schema"].is_object()
                ? tool["input_schema"]
                : (tool.contains("parameters") && tool["parameters"].is_object() ? tool["parameters"] : json{{"type", "object"}});
        out.push_back({{"name", name}, {"description", tool.value("description", "")}, {"inputSchema", std::move(schema)}});
    }
    return out;
}

std::string random_hex_token() {
    static constexpr char kHex[] = "0123456789abcdef";
    std::random_device rd;
    std::string token;
    token.reserve(32);
    for (int i = 0; i < 4; ++i) {
        const uint32_t v = rd();
        for (int shift = 24; shift >= 0; shift -= 8) {
            token.push_back(kHex[(v >> (shift + 4)) & 0xf]);
            token.push_back(kHex[(v >> shift) & 0xf]);
        }
    }
    return token;
}

// Lightweight loopback HTTP MCP server exposing Nubols' active tools to agy acp.
class NubolsMcpBridge {
public:
    ~NubolsMcpBridge() {
        stop();
    }

    bool start() {
        if (running_)
            return true;
        token_ = random_hex_token();
        server_.Post("/mcp", [this](const httplib::Request& req, httplib::Response& res) {
            handle_post(req, res);
        });
        server_.Get("/mcp", [](const httplib::Request&, httplib::Response& res) {
            res.status = 405;
        });
        server_.Delete("/mcp", [](const httplib::Request&, httplib::Response& res) {
            res.status = 200;
        });
        port_ = server_.bind_to_any_port("127.0.0.1");
        if (port_ <= 0)
            return false;
        running_ = true;
        thread_ = std::thread([this] {
            server_.listen_after_bind();
        });
        return true;
    }

    void stop() {
        if (!running_)
            return;
        running_ = false;
        server_.stop();
        if (thread_.joinable())
            thread_.join();
        port_ = 0;
    }

    void update_turn(json tools, std::optional<RunContext> ctx) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        tools_ = std::move(tools);
        allowed_names_.clear();
        for (const auto& t : tools_)
            if (t.is_object() && t.contains("name") && t["name"].is_string())
                allowed_names_.insert(t["name"].get<std::string>());
        run_context_ = std::move(ctx);
    }

    json acp_server_entry() const {
        return {
            {"type", "http"},
            {"name", "nubols"},
            {"url", "http://127.0.0.1:" + std::to_string(port_) + "/mcp"},
            {"headers", json::array({{{"name", "Authorization"}, {"value", "Bearer " + token_}}})},
        };
    }

private:
    void handle_post(const httplib::Request& req, httplib::Response& res) {
        if (req.get_header_value("Authorization") != "Bearer " + token_) {
            res.status = 401;
            res.set_content(R"({"error":"unauthorized"})", "application/json");
            return;
        }
        const json body = json::parse(req.body, nullptr, false);
        if (!body.is_object()) {
            res.status = 400;
            res.set_content(R"({"jsonrpc":"2.0","error":{"code":-32700,"message":"Invalid JSON"},"id":null})", "application/json");
            return;
        }
        if (!body.contains("id")) {
            res.status = 202;
            return;
        }
        const json& id = body["id"];
        const std::string method = body.value("method", "");
        if (method == "initialize") {
            const auto params = body.value("params", json::object());
            const std::string proto = params.value("protocolVersion", "2025-03-26");
            res.set_content(json{{"jsonrpc", "2.0"},
                                 {"id", id},
                                 {"result",
                                  {{"protocolVersion", proto},
                                   {"capabilities", {{"tools", json::object()}}},
                                   {"serverInfo", {{"name", "nubols"}, {"version", nebula::runtime::kVersion}}}}}}
                                .dump(),
                            "application/json");
            return;
        }
        if (method == "ping") {
            res.set_content(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", json::object()}}.dump(), "application/json");
            return;
        }
        if (method == "tools/list") {
            json tools_copy;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                tools_copy = tools_;
            }
            res.set_content(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"tools", std::move(tools_copy)}}}}.dump(),
                            "application/json");
            return;
        }
        if (method == "tools/call") {
            const auto params = body.value("params", json::object());
            const std::string name = params.value("name", "");
            const json args = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : json::object();
            bool allowed = false;
            std::optional<RunContext> ctx;
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                allowed = allowed_names_.count(name) > 0;
                ctx = run_context_;
            }
            if (!allowed) {
                res.set_content(
                    json{{"jsonrpc", "2.0"},
                         {"id", id},
                         {"result",
                          {{"content", json::array({{{"type", "text"}, {"text", "Tool not active: " + name}}})}, {"isError", true}}}}
                        .dump(),
                    "application/json");
                return;
            }
            AntigravityToolRunner runner;
            {
                std::lock_guard<std::mutex> lock(g_tool_runner_mutex);
                runner = g_tool_runner;
            }
            json result;
            if (!runner) {
                result = {{"error", "Tool runner unavailable"}};
            } else if (ctx) {
                RunContextScope scope(*ctx);
                result = runner(name, args);
            } else {
                result = runner(name, args);
            }
            const bool is_error = result.is_object() && result.contains("error") && result["error"].is_string() &&
                                  !result["error"].get<std::string>().empty();
            res.set_content(
                json{{"jsonrpc", "2.0"},
                     {"id", id},
                     {"result", {{"content", json::array({{{"type", "text"}, {"text", result.dump()}}})}, {"isError", is_error}}}}
                    .dump(),
                "application/json");
            return;
        }
        res.set_content(json{{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", -32601}, {"message", "Method not found"}}}}.dump(),
                        "application/json");
    }

    httplib::Server server_;
    std::thread thread_;
    std::string token_;
    int port_ = 0;
    bool running_ = false;
    std::mutex state_mutex_;
    json tools_ = json::array();
    std::set<std::string> allowed_names_;
    std::optional<RunContext> run_context_;
};

struct WarmSession {
    std::unique_ptr<AcpProcess> proc;
    std::unique_ptr<NubolsMcpBridge> mcp_bridge;
    std::string executable;
    SecurityMode security_mode = SecurityMode::Default;
    bool supports_system_prompt_append = false;
    std::string cwd;
    std::string mcp_fingerprint;
    std::string session_id;
    std::string current_model;
    std::string thinking_config_id;
    VariantMap variants;
    std::chrono::steady_clock::time_point last_used{};
    std::mutex turn_mutex;
};

json build_acp_mcp_servers(const std::string& cwd, const std::optional<Session>& session) {
    json servers = json::array();
    init_mcp_catalog(cwd);
    const auto catalog = mcp_catalog(cwd);
    for (const auto& [name, entry] : catalog) {
        if (session && session->selected_mcps) {
            const auto& sel = *session->selected_mcps;
            if (std::find(sel.begin(), sel.end(), name) == sel.end())
                continue;
        } else if (entry.excluded_by_default) {
            continue;
        }
        const auto& cfg = entry.config;
        if (!cfg.is_object())
            continue;
        if (cfg.contains("command") && cfg["command"].is_array() && !cfg["command"].empty() && cfg["command"][0].is_string()) {
            json args = json::array();
            for (size_t i = 1; i < cfg["command"].size(); ++i)
                if (cfg["command"][i].is_string())
                    args.push_back(cfg["command"][i]);
            json env_list = json::array();
            if (cfg.contains("env") && cfg["env"].is_object()) {
                for (const auto& [k, v] : cfg["env"].items())
                    if (v.is_string())
                        env_list.push_back({{"name", k}, {"value", v}});
            }
            servers.push_back(
                {{"name", name}, {"command", cfg["command"][0]}, {"args", std::move(args)}, {"env", std::move(env_list)}});
        } else if (cfg.contains("url") && cfg["url"].is_string() && !cfg["url"].get<std::string>().empty()) {
            json header_list = json::array();
            if (cfg.contains("headers") && cfg["headers"].is_object()) {
                for (const auto& [k, v] : cfg["headers"].items())
                    if (v.is_string())
                        header_list.push_back({{"name", k}, {"value", v}});
            }
            servers.push_back({{"type", "http"}, {"name", name}, {"url", cfg["url"]}, {"headers", std::move(header_list)}});
        }
    }
    return servers;
}

std::mutex sessions_mutex;
std::map<std::string, std::shared_ptr<WarmSession>> warm_sessions;

std::shared_ptr<WarmSession> get_warm_session(const std::string& key) {
    const std::lock_guard lock(sessions_mutex);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = warm_sessions.begin(); it != warm_sessions.end();) {
        if (it->first != key && (now - it->second->last_used > kIdleSession || !it->second->proc || it->second->proc->ended()))
            it = warm_sessions.erase(it);
        else
            ++it;
    }
    auto it = warm_sessions.find(key);
    if (it != warm_sessions.end()) {
        it->second->last_used = now;
        return it->second;
    }
    if (warm_sessions.size() >= kMaximumSessions) {
        auto oldest = warm_sessions.begin();
        for (auto cur = warm_sessions.begin(); cur != warm_sessions.end(); ++cur)
            if (cur->second->last_used < oldest->second->last_used)
                oldest = cur;
        warm_sessions.erase(oldest);
    }
    auto entry = std::make_shared<WarmSession>();
    entry->last_used = now;
    warm_sessions[key] = entry;
    return entry;
}

bool has_warm_session(const std::string& key) {
    const std::lock_guard lock(sessions_mutex);
    const auto found = warm_sessions.find(key);
    // A running turn holds its own reference and may be replacing the process.
    return found != warm_sessions.end() && (found->second.use_count() > 1 || (found->second->proc && !found->second->proc->ended()));
}

void drop_warm_session(const std::string& key) {
    const std::lock_guard lock(sessions_mutex);
    warm_sessions.erase(key);
}

void clear_warm_sessions() {
    const std::lock_guard lock(sessions_mutex);
    warm_sessions.clear();
}

void append_prompt_images(json& blocks, const std::string& text) {
    for (const auto& image : nebula::runtime::input_images(text)) {
        blocks.push_back({{"type", "text"}, {"text", image.label}});
        blocks.push_back({{"type", "image"}, {"data", image.base64}, {"mimeType", image.media_type}});
    }
}

json build_prompt_blocks(const json& request, bool include_history) {
    json blocks = json::array();
    if (!request.contains("messages") || !request["messages"].is_array())
        return blocks;
    const auto& messages = request["messages"];
    auto extract_text = [](const json& msg) -> std::string {
        if (msg.value("role", "") == "event")
            return remote::event_content_for_model(msg);
        if (!msg.contains("content"))
            return {};
        if (msg["content"].is_string())
            return msg["content"].get<std::string>();
        if (msg["content"].is_array()) {
            std::string out;
            for (const auto& part : msg["content"])
                if (part.is_object() && part.value("type", "") == "text" && part["text"].is_string())
                    out += part["text"].get<std::string>();
            return out;
        }
        return {};
    };
    if (!include_history) {
        // Send every user/event message added since the last assistant turn so
        // hooks, session notices, and passive events all reach ACP in order.
        size_t start = 0;
        for (size_t i = messages.size(); i > 0; --i) {
            if (messages[i - 1].is_object() && messages[i - 1].value("role", "") == "assistant") {
                start = i;
                break;
            }
        }
        size_t count = 0;
        for (size_t i = start; i < messages.size(); ++i) {
            const auto& msg = messages[i];
            if (!msg.is_object())
                continue;
            const std::string role = msg.value("role", "");
            if (role != "user" && role != "event")
                continue;
            const std::string text = extract_text(msg);
            if (text.empty())
                continue;
            blocks.push_back({{"type", "text"}, {"text", (count++ > 0 ? "\n\n" : "") + text}});
            if (role == "user")
                append_prompt_images(blocks, text);
        }
        if (blocks.empty()) {
            for (auto it = messages.rbegin(); it != messages.rend(); ++it) {
                if (it->is_object() && (it->value("role", "") == "user" || it->value("role", "") == "event")) {
                    const std::string text = extract_text(*it);
                    blocks.push_back({{"type", "text"}, {"text", text}});
                    if (it->value("role", "") == "user")
                        append_prompt_images(blocks, text);
                    return blocks;
                }
            }
        }
        return blocks;
    }
    size_t count = 0;
    for (const auto& msg : messages) {
        if (!msg.is_object())
            continue;
        const std::string role = msg.value("role", "");
        if (role == "tool_use") {
            const std::string name = msg.value("name", "tool");
            std::string args = msg.contains("args") ? msg["args"].dump() : "{}";
            if (args.size() > 300)
                args = args.substr(0, 300) + "...";
            std::string chunk = (count++ > 0 ? "\n\n" : "") + std::string("[Tool call: ") + name + "(" + args + ")]";
            blocks.push_back({{"type", "text"}, {"text", std::move(chunk)}});
            continue;
        }
        if (role == "tool_result") {
            const std::string name = msg.value("name", "tool");
            std::string res = msg.contains("result") ? msg["result"].dump() : "{}";
            if (res.size() > 500)
                res = res.substr(0, 500) + "...";
            std::string chunk = (count++ > 0 ? "\n\n" : "") + std::string("[Tool result: ") + name + " -> " + res + "]";
            blocks.push_back({{"type", "text"}, {"text", std::move(chunk)}});
            continue;
        }
        if (role != "user" && role != "event" && role != "assistant")
            continue;
        const std::string text = extract_text(msg);
        if (text.empty())
            continue;
        std::string chunk = (count++ > 0 ? "\n\n" : "") + std::string(role == "assistant" ? "Assistant: " : "User: ") + text;
        blocks.push_back({{"type", "text"}, {"text", std::move(chunk)}});
        if (role == "user")
            append_prompt_images(blocks, text);
    }
    if (blocks.empty())
        blocks.push_back({{"type", "text"}, {"text", ""}});
    return blocks;
}

class AntigravityEventSource final : public EventSource {
public:
    AntigravityEventSource(const json& request, const std::string& model, std::atomic<bool>* stop_flag)
        : request_(request)
        , model_(bare_model(model))
        , stop_flag_(stop_flag) {}

    std::optional<Event> next() override {
        if (!pending_.empty()) {
            auto ev = std::move(pending_.front());
            pending_.pop_front();
            return ev;
        }
        if (finished_)
            return std::nullopt;
        if (!started_) {
            started_ = true;
            if (!begin_turn()) {
                finished_ = true;
                if (!pending_.empty()) {
                    auto ev = std::move(pending_.front());
                    pending_.pop_front();
                    return ev;
                }
                return Event::error_event("Antigravity turn failed to start");
            }
        }
        return pump();
    }

private:
    bool begin_turn() {
        const std::string exe = executable_path();
        if (exe.empty()) {
            pending_.push_back(Event::error_event("Antigravity CLI (agy) not found on PATH. Run /auth antigravity."));
            return false;
        }
        const auto* ctx = current_run_context();
        chat_key_ = current_run_session_name();
        if (chat_key_.empty())
            chat_key_ = "__default__";
        std::string cwd =
            (ctx && !ctx->working_directory.empty()) ? ctx->working_directory : nebula::runtime::workspace_root().string();
        std::string effort = request_.value("reasoning_effort", "");
        security_mode_ = ctx ? ctx->security_mode : SecurityMode::Default;
        const auto session = SessionManager::instance().get(chat_key_);
        if (session) {
            if ((!ctx || ctx->working_directory.empty()) && !session->cwd.empty())
                cwd = session->cwd;
            if (effort.empty())
                effort = session->effective_reasoning_effort();
            if (!ctx)
                security_mode_ = session->security_mode;
        }
        json mcp_servers = build_acp_mcp_servers(cwd, session);
        const json nubols_tools = extract_nubols_mcp_tools(request_);
        const std::string mcp_fingerprint = mcp_servers.dump() + "\n" + nubols_tools.dump();

        warm_ = get_warm_session(chat_key_);
        lock_ = std::unique_lock<std::mutex>(warm_->turn_mutex);
        if (!nubols_tools.empty()) {
            if (!warm_->mcp_bridge)
                warm_->mcp_bridge = std::make_unique<NubolsMcpBridge>();
            if (warm_->mcp_bridge->start()) {
                std::optional<RunContext> captured_ctx;
                if (ctx)
                    captured_ctx = *ctx;
                warm_->mcp_bridge->update_turn(nubols_tools, std::move(captured_ctx));
                mcp_servers.push_back(warm_->mcp_bridge->acp_server_entry());
            }
        }
        const bool need_process =
            !warm_->proc || warm_->proc->ended() || warm_->executable != exe || warm_->security_mode != security_mode_;
        if (need_process) {
            warm_->session_id.clear();
            warm_->current_model.clear();
            warm_->thinking_config_id.clear();
            warm_->variants.clear();
            if (auto standby = take_standby_process(exe, security_mode_)) {
                warm_->proc = std::move(standby->proc);
                warm_->executable = exe;
                warm_->security_mode = security_mode_;
                warm_->supports_system_prompt_append = standby->supports_system_prompt_append;
            } else {
                warm_->proc = std::make_unique<AcpProcess>();
                if (!warm_->proc->start(exe, security_mode_)) {
                    drop_warm_session(chat_key_);
                    pending_.push_back(Event::error_event("Could not start agy acp process."));
                    return false;
                }
                json err;
                const auto init = rpc_call(*warm_->proc, "initialize",
                                           {{"protocolVersion", 1},
                                            {"clientCapabilities", json::object()},
                                            {"clientInfo", {{"name", "nubols"}, {"version", nebula::runtime::kVersion}}}},
                                           kStartupLimit, stop_flag_, &err);
                if (!init) {
                    drop_warm_session(chat_key_);
                    pending_.push_back(Event::error_event(is_auth_error(err) ? "Sign in with /auth antigravity first."
                                                                             : "Antigravity ACP initialize failed."));
                    return false;
                }
                warm_->executable = exe;
                warm_->security_mode = security_mode_;
                warm_->supports_system_prompt_append = init_supports_system_prompt_append(*init);
            }
        }
        bool fresh_session = false;
        if (warm_->session_id.empty() || warm_->cwd != cwd || warm_->mcp_fingerprint != mcp_fingerprint) {
            fresh_session = true;
            json err;
            json session_params = {{"cwd", cwd}, {"mcpServers", mcp_servers}};
            if (warm_->supports_system_prompt_append) {
                session_params["_meta"] = {
                    {"antigravity",
                     {{"systemPrompt",
                       {{"append",
                         "You are running inside Nubols over ACP. Ask clarifying questions directly in plain text instead of "
                         "calling ask_question. Do not call update_steps or swarm, as this host does not render checklist or "
                         "swarm UIs. For Nubols session/workspace tools (such as list_sessions, send_message, terminal, "
                         "load_skill, set_agent, configuration), always call them via the 'nubols' MCP server rather than "
                         "Antigravity's built-in subagent send_message tool."}}}}}};
            }
            const auto created = rpc_call(*warm_->proc, "session/new", session_params, kStartupLimit, stop_flag_, &err);
            if (!created || !created->contains("sessionId") || !(*created)["sessionId"].is_string()) {
                drop_warm_session(chat_key_);
                pending_.push_back(Event::error_event(is_auth_error(err) ? "Sign in with /auth antigravity first."
                                                                         : "Antigravity ACP session/new failed."));
                return false;
            }
            warm_->cwd = cwd;
            warm_->mcp_fingerprint = mcp_fingerprint;
            warm_->session_id = (*created)["sessionId"].get<std::string>();
            warm_->variants = parse_acp_models(*created).variants;
            warm_->current_model.clear();
            warm_->thinking_config_id.clear();
            if (created->contains("models") && (*created)["models"].is_object())
                warm_->current_model = (*created)["models"].value("currentModelId", "");
            if (created->contains("configOptions") && (*created)["configOptions"].is_array()) {
                for (const auto& opt : (*created)["configOptions"]) {
                    if (!opt.is_object())
                        continue;
                    const std::string id = ascii_lower(opt.value("id", ""));
                    const std::string cat = ascii_lower(opt.value("category", ""));
                    if (id.find("thought") != std::string::npos || id.find("thinking") != std::string::npos ||
                        id.find("effort") != std::string::npos || cat == "thought_level")
                        warm_->thinking_config_id = opt.value("id", "");
                }
            }
        }
        const std::string acp_model = resolve_acp_model_id(model_, effort, warm_->variants);
        const bool effort_encoded_in_model = acp_model != model_;
        if (!acp_model.empty() && acp_model != warm_->current_model) {
            if (rpc_call(*warm_->proc, "session/set_model", {{"sessionId", warm_->session_id}, {"modelId", acp_model}}, 15s,
                         stop_flag_))
                warm_->current_model = acp_model;
        }
        if (!effort_encoded_in_model && !effort.empty() && !warm_->thinking_config_id.empty()) {
            rpc_call(*warm_->proc, "session/set_config_option",
                     {{"sessionId", warm_->session_id}, {"configId", warm_->thinking_config_id}, {"value", effort}}, 15s, stop_flag_);
        }
        const json prompt_blocks = build_prompt_blocks(request_, fresh_session);
        prompt_id_ = warm_->proc->next_id();
        if (!warm_->proc->send({{"jsonrpc", "2.0"},
                                {"id", prompt_id_},
                                {"method", "session/prompt"},
                                {"params", {{"sessionId", warm_->session_id}, {"prompt", prompt_blocks}}}})) {
            drop_warm_session(chat_key_);
            pending_.push_back(Event::error_event("Antigravity ACP connection closed."));
            return false;
        }
        last_activity_ = std::chrono::steady_clock::now();
        return true;
    }

    void handle_permission(const json& msg, bool force_cancel = false) {
        const json& id = msg.at("id");
        const auto& params = msg.value("params", json::object());
        struct PermOption {
            std::string id;
            std::string kind;
            std::string label;
        };
        std::vector<PermOption> options;
        std::string allow_once_id;
        std::string first_allow_id;
        std::string first_reject_id;
        if (params.contains("options") && params["options"].is_array()) {
            for (const auto& opt : params["options"]) {
                if (!opt.is_object())
                    continue;
                const std::string opt_id = opt.value("optionId", "");
                if (opt_id.empty())
                    continue;
                const std::string kind = opt.value("kind", "");
                const std::string name = opt.value("name", "");
                options.push_back({opt_id, kind, name.empty() ? (kind.empty() ? opt_id : kind) : name});
                if (kind == "allow_once" && allow_once_id.empty())
                    allow_once_id = opt_id;
                if (kind.rfind("allow", 0) == 0 && first_allow_id.empty())
                    first_allow_id = opt_id;
                if (kind.rfind("reject", 0) == 0 && first_reject_id.empty())
                    first_reject_id = opt_id;
            }
        }
        const auto* ctx = current_run_context();
        std::string chosen;
        if (force_cancel || (stop_flag_ && stop_flag_->load())) {
            chosen = first_reject_id;
        } else if (security_mode_ == SecurityMode::Full || (ctx && ctx->auto_accept && ctx->auto_accept->load())) {
            chosen = !allow_once_id.empty() ? allow_once_id : first_allow_id;
        } else if (const auto& input_fn = current_run_input_fn(); input_fn && !options.empty()) {
            std::string prompt = "Allow Antigravity action";
            if (params.contains("toolCall") && params["toolCall"].is_object()) {
                const auto& tc = params["toolCall"];
                const std::string title = tc.value("title", "");
                if (!title.empty())
                    prompt = "Allow Antigravity tool: " + title;
                if (tc.contains("rawInput") && tc["rawInput"].is_object() && !tc["rawInput"].empty()) {
                    const auto& raw = tc["rawInput"];
                    if (raw.contains("CommandLine") && raw["CommandLine"].is_string())
                        prompt += "\nCommand: " + raw["CommandLine"].get<std::string>();
                    else if (raw.contains("command") && raw["command"].is_string())
                        prompt += "\nCommand: " + raw["command"].get<std::string>();
                    else
                        prompt += "\nArguments: " + raw.dump();
                }
            }
            std::vector<std::string> labels;
            labels.reserve(options.size() + 1);
            const bool offer_allow_all = ctx && ctx->auto_accept && (!allow_once_id.empty() || !first_allow_id.empty());
            size_t allow_all_index = options.size() + 1;
            bool inserted_allow_all = false;
            for (const auto& opt : options) {
                labels.push_back(opt.label);
                if (offer_allow_all && !inserted_allow_all && opt.kind.rfind("allow", 0) == 0) {
                    allow_all_index = labels.size();
                    labels.push_back("Yes, and auto-accept for this turn");
                    inserted_allow_all = true;
                }
            }
            if (offer_allow_all && !inserted_allow_all) {
                allow_all_index = labels.size();
                labels.push_back("Yes, and auto-accept for this turn");
            }
            const int choice = input_fn(prompt, labels);
            if (ctx && !ctx->run_id.empty())
                RunRegistry::instance().set_status(ctx->run_id, "running");
            if (choice >= 0) {
                const auto idx = static_cast<size_t>(choice);
                if (offer_allow_all && idx == allow_all_index) {
                    ctx->auto_accept->store(true);
                    chosen = !allow_once_id.empty() ? allow_once_id : first_allow_id;
                } else {
                    const size_t opt_idx = (offer_allow_all && idx > allow_all_index) ? idx - 1 : idx;
                    if (opt_idx < options.size())
                        chosen = options[opt_idx].id;
                }
            }
        }
        json outcome = chosen.empty() ? json{{"outcome", "cancelled"}} : json{{"outcome", "selected"}, {"optionId", chosen}};
        warm_->proc->send({{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"outcome", outcome}}}});
    }

    // Antigravity counts cached input apart from inputTokens, and reports a
    // turn's tokens added up over its steps. `used` is what the context holds.
    void push_usage(const json& response) {
        const json result = response.value("result", json::object());
        const json reported = result.is_object() ? result.value("usage", json::object()) : json::object();
        if (!reported.is_object())
            return;
        const auto count = [&](const char* key) {
            const auto it = reported.find(key);
            return it != reported.end() && it->is_number_integer() ? std::max(0LL, it->get<long long>()) : 0LL;
        };
        const long long cached = count("cachedReadTokens");
        const long long input = count("inputTokens") + cached + count("cachedWriteTokens");
        const long long output = count("outputTokens");
        if (input + output == 0)
            return;
        json usage = {{"prompt_tokens", input},
                      {"completion_tokens", output},
                      {"total_tokens", input + output},
                      {"prompt_tokens_details", {{"cached_tokens", cached}}}};
        if (context_used_ > 0)
            usage["_nebula_context_tokens"] = context_used_;
        pending_.push_back(Event::usage_event(std::move(usage)));
    }

    void drain_cancelled_turn() {
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto msg = warm_->proc->next(100ms);
            if (!msg) {
                if (warm_->proc->ended()) {
                    drop_warm_session(chat_key_);
                    return;
                }
                continue;
            }
            if (msg->contains("id") && (*msg)["id"] == prompt_id_) {
                push_usage(*msg);
                return;
            }
            if (msg->value("method", "") == "session/request_permission" && msg->contains("id"))
                handle_permission(*msg, true);
        }
        drop_warm_session(chat_key_);
    }

    std::optional<Event> pump() {
        while (true) {
            if (!pending_.empty()) {
                auto ev = std::move(pending_.front());
                pending_.pop_front();
                return ev;
            }
            if (stop_flag_ && stop_flag_->load()) {
                if (!cancelled_) {
                    cancelled_ = true;
                    warm_->proc->send(
                        {{"jsonrpc", "2.0"}, {"method", "session/cancel"}, {"params", {{"sessionId", warm_->session_id}}}});
                    drain_cancelled_turn();
                }
                finished_ = true;
                for (const auto& [cid, info] : active_tools_)
                    pending_.push_back(Event::external_tool_result(info.first, info.second, {{"error", "Stopped by user"}}, cid));
                active_tools_.clear();
                pending_.push_back(Event::done_event());
                auto ev = std::move(pending_.front());
                pending_.pop_front();
                return ev;
            }
            if (std::chrono::steady_clock::now() - last_activity_ > kQuietLimit) {
                drop_warm_session(chat_key_);
                finished_ = true;
                return Event::error_event("Antigravity timed out waiting for a response.");
            }
            const auto msg = warm_->proc->next(100ms);
            if (!msg) {
                if (warm_->proc->ended()) {
                    drop_warm_session(chat_key_);
                    finished_ = true;
                    return Event::error_event("Antigravity process exited unexpectedly.");
                }
                continue;
            }
            last_activity_ = std::chrono::steady_clock::now();
            if (msg->contains("id") && (*msg)["id"] == prompt_id_) {
                warm_->last_used = std::chrono::steady_clock::now();
                finished_ = true;
                if (msg->contains("error")) {
                    const auto& err = (*msg)["error"];
                    return Event::error_event(err.is_object() ? err.value("message", "Antigravity request failed.")
                                                              : "Antigravity request failed.");
                }
                push_usage(*msg);
                for (const auto& [cid, info] : active_tools_) {
                    json res = {{"ok", true}};
                    if (info.first == "bash")
                        res["exit_code"] = 0;
                    pending_.push_back(Event::external_tool_result(info.first, info.second, std::move(res), cid));
                }
                active_tools_.clear();
                pending_.push_back(Event::done_event());
                auto ev = std::move(pending_.front());
                pending_.pop_front();
                return ev;
            }
            const std::string method = msg->value("method", "");
            if (method == "session/request_permission" && msg->contains("id")) {
                handle_permission(*msg);
                continue;
            }
            if (method == "session/update" && msg->contains("params") && (*msg)["params"].is_object()) {
                const auto& params = (*msg)["params"];
                const auto& update = params.contains("update") && params["update"].is_object() ? params["update"] : params;
                const std::string kind = update.value("sessionUpdate", update.value("type", ""));
                if (kind == "agent_message_chunk" && update.contains("content") && update["content"].is_object()) {
                    const std::string text = update["content"].value("text", "");
                    if (!text.empty())
                        return Event::text_event(text);
                } else if (kind == "agent_thought_chunk" && update.contains("content") && update["content"].is_object()) {
                    const std::string text = update["content"].value("text", "");
                    if (!text.empty())
                        return Event::thinking_event(text);
                } else if (kind == "usage_update" && update.contains("used") && update["used"].is_number_integer()) {
                    context_used_ = update["used"].get<long long>();
                } else if (kind == "tool_call") {
                    const std::string call_id = update.value("toolCallId", "");
                    const std::string title = update.value("title", "");
                    const std::string tool_kind = ascii_lower(update.value("kind", ""));
                    json args = update.contains("rawInput") && update["rawInput"].is_object() ? update["rawInput"] : json::object();

                    auto extract_path = [&]() -> std::string {
                        for (const char* k : {"path", "Path", "file_path", "TargetFile", "AbsolutePath"})
                            if (args.contains(k) && args[k].is_string() && !args[k].get<std::string>().empty())
                                return args[k].get<std::string>();
                        if (update.contains("locations") && update["locations"].is_array()) {
                            for (const auto& loc : update["locations"])
                                if (loc.is_object() && loc.contains("path") && loc["path"].is_string() &&
                                    !loc["path"].get<std::string>().empty())
                                    return loc["path"].get<std::string>();
                        }
                        std::string t = title;
                        for (const char* prefix : {"Read ", "File ", "Edit ", "Write ", "View ", "Open "}) {
                            if (t.rfind(prefix, 0) == 0) {
                                t.erase(0, std::strlen(prefix));
                                break;
                            }
                        }
                        return t;
                    };

                    std::string tool_name;
                    const std::string lower_title = ascii_lower(title);
                    if (lower_title.rfind("mcp tool ", 0) == 0 && title.size() > 9) {
                        tool_name = title.substr(9);
                        if (args.contains("Arguments") && args["Arguments"].is_object())
                            args = args["Arguments"];
                    } else if (tool_kind == "read") {
                        tool_name = "read_file";
                        if (!args.contains("path")) {
                            const std::string p = extract_path();
                            if (!p.empty())
                                args["path"] = p;
                        }
                    } else if (tool_kind == "edit" || tool_kind == "delete" || tool_kind == "move") {
                        tool_name = "edit_file";
                        if (!args.contains("path")) {
                            const std::string p = extract_path();
                            if (!p.empty())
                                args["path"] = p;
                        }
                    } else if (tool_kind == "search") {
                        const bool is_web = lower_title.find("web") != std::string::npos ||
                                            (args.contains("query") && !args.contains("path") && !args.contains("pattern"));
                        tool_name = is_web ? "web_search" : "search_files";
                        if (!args.contains("query") && args.contains("Query") && args["Query"].is_string())
                            args["query"] = args["Query"];
                        if (!args.contains("pattern") && args.contains("Pattern") && args["Pattern"].is_string())
                            args["pattern"] = args["Pattern"];
                    } else if (tool_kind == "fetch") {
                        tool_name = "web_fetch";
                        if (!args.contains("url") && args.contains("Url") && args["Url"].is_string())
                            args["url"] = args["Url"];
                    } else if (tool_kind == "execute") {
                        tool_name = "bash";
                    } else if (!title.empty()) {
                        tool_name = title;
                    } else if (!tool_kind.empty()) {
                        tool_name = tool_kind;
                    } else {
                        tool_name = "tool";
                    }

                    if (tool_name == "bash" && !args.contains("cmd")) {
                        if (args.contains("CommandLine") && args["CommandLine"].is_string())
                            args["cmd"] = args["CommandLine"];
                        else if (args.contains("command") && args["command"].is_string())
                            args["cmd"] = args["command"];
                        else if (!title.empty())
                            args["cmd"] = title;
                    }
                    if (!call_id.empty())
                        active_tools_[call_id] = {tool_name, args};
                    return Event::external_tool_call(tool_name, args, call_id);
                } else if (kind == "tool_call_update") {
                    const std::string status = update.value("status", "");
                    if (status == "completed" || status == "failed") {
                        const std::string call_id = update.value("toolCallId", "");
                        std::string tool_name = update.value("title", "tool");
                        json args = json::object();
                        if (const auto it = active_tools_.find(call_id); it != active_tools_.end()) {
                            tool_name = it->second.first;
                            args = it->second.second;
                            active_tools_.erase(it);
                        }
                        json result = json::object();
                        if (status == "failed")
                            result["error"] = "failed";
                        else
                            result["ok"] = true;
                        if (tool_name == "bash")
                            result["exit_code"] = status == "failed" ? 1 : 0;
                        std::string output;
                        if (update.contains("content") && update["content"].is_array()) {
                            for (const auto& item : update["content"]) {
                                if (item.is_object() && item.contains("content") && item["content"].is_object() &&
                                    item["content"].contains("text") && item["content"]["text"].is_string())
                                    output += item["content"]["text"].get<std::string>();
                                else if (item.is_object() && item.contains("text") && item["text"].is_string())
                                    output += item["text"].get<std::string>();
                            }
                        } else if (update.contains("rawOutput") && update["rawOutput"].is_string()) {
                            output = update["rawOutput"].get<std::string>();
                        }
                        if (!output.empty()) {
                            if (tool_name == "read_file") {
                                result["content"] = output;
                            } else {
                                const json parsed = json::parse(output, nullptr, false);
                                if (parsed.is_object()) {
                                    for (const auto& [k, v] : parsed.items())
                                        result[k] = v;
                                } else {
                                    result["output"] = output;
                                }
                            }
                        }
                        return Event::external_tool_result(tool_name, args, result, call_id);
                    }
                }
            }
        }
    }

    json request_;
    std::string model_;
    std::atomic<bool>* stop_flag_ = nullptr;
    SecurityMode security_mode_ = SecurityMode::Default;
    std::string chat_key_;
    std::shared_ptr<WarmSession> warm_;
    std::unique_lock<std::mutex> lock_;
    int prompt_id_ = 0;
    bool started_ = false;
    bool finished_ = false;
    long long context_used_ = 0; // tokens in Antigravity's context, from its usage updates
    bool cancelled_ = false;
    std::chrono::steady_clock::time_point last_activity_{};
    std::map<std::string, std::pair<std::string, json>> active_tools_;
    std::deque<Event> pending_;
};
} // namespace

std::string antigravity_executable() {
    return executable_path();
}

void antigravity_forget_status() {
    {
        const std::lock_guard lock(status_mutex);
        cached_status = {};
        ++status_generation;
    }
    clear_standby_process();
    clear_warm_sessions();
}

void antigravity_prewarm(const std::string& chat) {
    const std::string exe = executable_path();
    if (exe.empty() || has_standby_process(exe, SecurityMode::Default) || (!chat.empty() && has_warm_session(chat)))
        return;
    bool expected = false;
    if (!prewarm_running.compare_exchange_strong(expected, true))
        return;
    standby_wanted = true;
    std::thread([exe] {
        try {
            check_status([&] {
                return !has_standby_process(exe, SecurityMode::Default);
            });
        } catch (...) {
        }
        standby_wanted = false;
        prewarm_running = false;
    }).detach();
}

void antigravity_close_idle() {
    const auto now = std::chrono::steady_clock::now();
    // Closing waits for the process to exit, so it happens after the locks.
    StandbyProcess standby;
    std::vector<std::shared_ptr<WarmSession>> idle;
    {
        const std::lock_guard lock(standby_mutex);
        if (standby_process.proc && (now - standby_process.since > idle_limit(kIdleStandby) || standby_process.proc->ended()))
            std::swap(standby, standby_process);
    }
    const std::lock_guard lock(sessions_mutex);
    for (auto it = warm_sessions.begin(); it != warm_sessions.end();) {
        // A running turn holds its own reference.
        if (it->second.use_count() == 1 && now - it->second->last_used > idle_limit(kIdleSession)) {
            idle.push_back(std::move(it->second));
            it = warm_sessions.erase(it);
        } else {
            ++it;
        }
    }
}

nebula::Json antigravity_status() {
    if (auto status = recent_status())
        return *status;
    auto status = check_status([] {
        return false;
    });
    if (status.value("status", "") == "signed_out")
        nebula::runtime::forget_plan_windows("antigravity");
    return status;
}

bool antigravity_cached_authenticated() {
    const std::lock_guard lock(status_mutex);
    return std::chrono::steady_clock::now() < cached_status.expires && cached_status.status.is_object() &&
           cached_status.status.value("authenticated", false);
}

std::vector<RuntimeModelInfo> antigravity_models(const nebula::Json& status) {
    if (!status.is_object() || !status.value("authenticated", false))
        return {};
    const std::lock_guard lock(status_mutex);
    return cached_status.models;
}

void set_antigravity_tool_runner(AntigravityToolRunner runner) {
    std::lock_guard<std::mutex> lock(g_tool_runner_mutex);
    g_tool_runner = std::move(runner);
}

std::unique_ptr<EventSource> make_antigravity_source(const nebula::Json& request, const std::string& model,
                                                     std::atomic<bool>* stop_flag) {
    return std::make_unique<AntigravityEventSource>(request, model, stop_flag);
}
