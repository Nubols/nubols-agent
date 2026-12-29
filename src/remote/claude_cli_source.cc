#include "remote/claude_cli_source.hpp"
#include "runtime/usage/plan_limits.hpp"

#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "platform/subprocess.hpp"
#include "remote/provider_process.hpp"
#include "remote/tool_protocol.hpp"

#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/input_images.hpp"
#include "runtime/runtime_info.hpp"
#include "session/session_manager.hpp"
#include "util/debug_log.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

namespace {
using json = nebula::Json;
using namespace std::chrono_literals;

struct Connection {
    std::string executable;
    std::string status;
    std::string billing;
    std::string identity;
};

std::string executable_path() {
    const auto usable = [](const std::filesystem::path& path) {
        std::error_code error;
        return std::filesystem::is_regular_file(path, error);
    };
    if (const auto* override = std::getenv("NUBOLS_CLAUDE_CODE"); override && *override)
        return usable(override) ? override : "";
    std::istringstream path(std::getenv("PATH") ? std::getenv("PATH") : "");
    std::string dir;
    while (std::getline(path, dir, ':'))
        if (!dir.empty() && usable(std::filesystem::path(dir) / "claude"))
            return (std::filesystem::path(dir) / "claude").string();
    if (const auto* home = std::getenv("HOME")) {
        auto local = std::filesystem::path(home) / ".local/bin/claude";
        if (usable(local))
            return local.string();
    }
    return {};
}

Connection connection(const std::atomic<bool>* stop_flag = nullptr) {
    const auto executable = executable_path();
    if (executable.empty())
        return {{}, "missing", {}, {}};
    const auto status =
        json::parse(remote::run_provider_process({executable, "auth", "status", "--json"}, "", 5s, stop_flag, true), nullptr, false);
    if (!status.is_object() || !status.contains("loggedIn") || !status["loggedIn"].is_boolean())
        return {executable, "error", {}, {}};
    if (status["loggedIn"] != true)
        return {executable, "signed_out", {}, {}};
    const auto method = status.value("authMethod", json{});
    const auto billing = method == "claude.ai" ? "subscription" : "unknown";
    // Retain only an in-process comparison key. Returning or saving identity is unnecessary.
    const auto identity = json::array({executable, method, status.value("email", json{}), status.value("orgId", json{}),
                                       status.value("subscriptionType", json{})})
                              .dump();
    return {executable, "connected", billing, identity};
}

// /models and status probes reuse a recent check (30s when connected, 5s
// otherwise). Turns still check fresh, and /auth claude clears the cache.
std::mutex recent_mutex;
std::chrono::steady_clock::time_point recent_expires;

Connection recent_connection() {
    static Connection last;
    auto& mutex = recent_mutex;
    auto& expires = recent_expires;
    const std::lock_guard lock(mutex);
    if (std::chrono::steady_clock::now() < expires)
        return last;
    if (g_stop.load())
        return {{}, "error", {}, {}};
    last = connection(&g_stop);
    expires = std::chrono::steady_clock::now() + (last.status == "connected" ? 30s : 5s);
    return last;
}

// The picker reports "Haiku" plus "Haiku 5.5 · Fastest for quick answers";
// show "Claude Haiku 5.5", and mark context options such as [1m] as "(1M)".
std::string model_label(const std::string& name, const std::string& description, const std::string& id) {
    std::string label = name;
    const auto head = description.substr(0, description.find(" \xC2\xB7 "));
    if (!name.empty() && head.size() > name.size() && head.size() <= 40 && head.rfind(name + " ", 0) == 0 &&
        head.find_first_of("0123456789", name.size()) != std::string::npos)
        label = head;
    label = "Claude " + label;
    const auto open = id.find('[');
    if (open != std::string::npos && id.back() == ']' && id.size() > open + 2) {
        auto option = id.substr(open + 1, id.size() - open - 2);
        for (auto& ch : option)
            ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
        label += " (" + option + ")";
    }
    return label;
}

void observe_connection(const Connection& status) {
    if (status.status == "connected")
        nebula::runtime::retain_plan_account("claude-agent", status.identity);
}

// Subscription plan windows from Claude Code's rate-limit events, kept per account.
void observe_limits(const json& event, const Connection& status) {
    if (status.billing != "subscription" || event.value("type", json{}) != "rate_limit_event")
        return;
    const auto info = event.value("rate_limit_info", json{});
    if (!info.is_object())
        return;
    const auto unified = info.value("unifiedWindows", json{});
    std::vector<nebula::runtime::PlanWindow> windows;
    for (const auto& [id, minutes] : {std::pair{"five_hour", 300}, std::pair{"seven_day", 10080}}) {
        const json window = unified.is_object() && unified.contains(id) ? unified[id]
                            : info.value("rateLimitType", json{}) == id ? info
                                                                        : json{};
        if (!window.is_object())
            continue;
        const auto reset = window.value("resetsAt", json{});
        if (!reset.is_number_integer())
            continue;
        nebula::runtime::PlanWindow value{id, std::nullopt, reset.get<long long>(), minutes};
        const auto utilization = window.value("utilization", json{});
        if (utilization.is_number()) {
            const auto fraction = utilization.get<double>();
            if (std::isfinite(fraction) && fraction >= 0 && fraction <= 1)
                value.used_percent = fraction * 100.0;
        }
        windows.push_back(std::move(value));
    }
    nebula::runtime::record_plan_windows("claude-agent", windows, status.identity);
}

std::vector<std::string> safe_cli_flags(const Connection& status) {
    return {status.executable,
            "--print",
            "--output-format",
            "stream-json",
            "--verbose",
            "--restricted",
            "--safe-mode",
            "--strict-mcp-config",
            "--mcp-config",
            "{\"mcpServers\":{}}",
            "--tools",
            "",
            "--disallowedTools",
            "mcp__*",
            "--settings",
            "{\"disableAllHooks\":true}",
            "--no-session-persistence"};
}

std::vector<RuntimeModelInfo> discover_models(const Connection& status) {
    auto options = safe_cli_flags(status);
    options.insert(options.end(), {"--input-format", "stream-json"});
    // The CLI's stream-json initialization returns the model picker without a user message.
    constexpr auto initialize = R"({"type":"control_request","request_id":"nubols-models","request":{"subtype":"initialize"}})";
    std::istringstream output(remote::run_provider_process(std::move(options), std::string(initialize) + "\n", 5s, nullptr));
    std::string line;
    while (std::getline(output, line)) {
        const auto event = json::parse(line, nullptr, false);
        if (!event.is_object() || event.value("type", json{}) != "control_response")
            continue;
        const auto envelope = event.value("response", json{});
        if (!envelope.is_object() || envelope.value("request_id", json{}) != "nubols-models" ||
            envelope.value("subtype", json{}) != "success")
            continue;
        const auto data = envelope.value("response", json{});
        if (!data.is_object())
            break;
        const auto catalog = data.value("models", json::array());
        if (!catalog.is_array())
            break;
        std::vector<RuntimeModelInfo> result;
        std::set<std::string> seen;
        for (const auto& item : catalog) {
            if (!item.is_object())
                continue;
            const auto resolved = item.value("resolvedModel", json{});
            const auto selector = item.value("value", json{});
            if (!selector.is_string() || selector == "default")
                continue;
            const auto selected = selector.get<std::string>();
            auto id = resolved.is_string() ? resolved.get<std::string>() : selected;
            const auto option = selected.find('[');
            if (option != std::string::npos && id.find('[') == std::string::npos)
                id += selected.substr(option);
            if (id.empty() || id.front() == '-' || id.find_first_of(" \r\n\t") != std::string::npos || !seen.insert(id).second)
                continue;
            auto route = infer_provider_model_route("claude-agent", id);
            const auto name = item.value("displayName", json{});
            const auto description = item.value("description", json{});
            const auto details = description.is_string() ? description.get<std::string>() : std::string{};
            if (name.is_string())
                route->display_name = model_label(name.get<std::string>(), details, id);
            route->description = details;
            result.push_back(std::move(*route));
        }
        return result;
    }
    return {};
}

// ── Claude Code with Nubols' tools ─────────────────────────────────────────
//
// Claude Code runs as one long-lived process per chat. Nubols' tools are
// offered to it as an in-process MCP server named "nubols", so the model calls
// them with its own native tool calling, as mcp__nubols__<tool>. Claude Code
// then asks Nubols to run each call (an mcp_message control request) and
// waits. Nubols ends the model step there, runs the call through its own loop
// (approvals, terminals, history) and answers it on the next request, after
// which Claude continues the same turn. Claude Code's own tools, settings,
// hooks, memory and compaction are all off: Nubols provides those.

constexpr const char* kServer = "nubols";
constexpr const char* kToolPrefix = "mcp__nubols__";
constexpr size_t kDescriptionLimit = 2048; // Claude Code cuts MCP tool descriptions here
constexpr auto kQuietLimit = 10min;        // no output at all while waiting for the model
constexpr auto kIdleSession = 30min;       // an unused chat's process is stopped after this
constexpr size_t kMaximumSessions = 4;

bool plain_tool_name(const std::string& name, size_t limit) {
    if (name.empty() || name.size() > limit)
        return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char ch) {
        return std::isalnum(ch) || ch == '_' || ch == '-';
    });
}

// Claude Code accepts tool names of up to 64 characters from [A-Za-z0-9_-].
std::string short_tool_name(const std::string& name) {
    const size_t limit = 64 - std::strlen(kToolPrefix);
    if (plain_tool_name(name, limit))
        return name;
    std::string cleaned;
    for (const unsigned char ch : name)
        cleaned += std::isalnum(ch) || ch == '_' || ch == '-' ? static_cast<char>(ch) : '_';
    char hash[17];
    std::snprintf(hash, sizeof(hash), "%016llx", static_cast<unsigned long long>(std::hash<std::string>{}(name)));
    return cleaned.substr(0, limit - 11) + "_" + std::string(hash).substr(0, 10);
}

// The JSON a Nubols tool result becomes for Claude.
// `note`: the harness's status line for the step, a second text block of
// its last result (see the continuation in stream()).
json mcp_result(const json& result, const std::string& note = "") {
    const std::string text = result.is_string() ? result.get<std::string>() : result.dump();
    json content = json::array({{{"type", "text"}, {"text", text}}});
    if (!note.empty())
        content.push_back({{"type", "text"}, {"text", note}});
    return {{"content", std::move(content)}, {"isError", result.is_object() && result.contains("error")}};
}

// Identifies a message regardless of when it was stored.
size_t message_key(const json& message) {
    json copy = message;
    if (copy.is_object())
        for (const auto* field : {"created_at_ms", "completed_at_ms", "item_id", "request_id"})
            copy.erase(field);
    return std::hash<std::string>{}(copy.dump());
}

std::string message_text(const json& message) {
    if (message.value("role", "") == "event")
        return remote::event_content_for_model(message);
    if (message.contains("content") && message["content"].is_string())
        return message["content"].get<std::string>();
    std::string text;
    if (message.contains("content") && message["content"].is_array())
        for (const auto& part : message["content"])
            if (part.is_object() && part.value("type", "") == "text")
                text += part.value("text", "");
    return text;
}

// Claude's documented streaming-input format accepts text and image blocks.
void append_user_content(json& content, const json& message) {
    const auto text = message_text(message);
    if (!text.empty())
        content.push_back({{"type", "text"}, {"text", text}});
    if (message.value("role", "") == "user")
        for (const auto& image : nebula::runtime::input_images(text)) {
            content.push_back({{"type", "text"}, {"text", image.label}});
            content.push_back(
                {{"type", "image"}, {"source", {{"type", "base64"}, {"media_type", image.media_type}, {"data", image.base64}}}});
        }
}

// Rehydrate images alongside their original user message, including after a
// provider switch or a system-prompt refresh starts a new Claude process.
json render_history(const json& messages) {
    json content = json::array();
    if (messages.size() == 1 && messages[0].value("role", "") == "user") {
        append_user_content(content, messages[0]);
        return content;
    }
    auto text = [&](const std::string& value) {
        content.push_back({{"type", "text"}, {"text", value}});
    };
    text("The conversation so far, as Nubols recorded it. Earlier tool calls are summarized; when you need "
         "a tool now, call it with your tools.\n\n");
    for (const auto& message : messages) {
        if (!message.is_object())
            continue;
        const auto role = message.value("role", "");
        if (role == "user" || role == "event") {
            text("<user>\n");
            append_user_content(content, message);
            text("\n</user>\n\n");
        } else if (role == "assistant") {
            const auto value = message_text(message);
            if (!value.empty())
                text("<assistant>\n" + value + "\n</assistant>\n\n");
        } else if (role == "tool_use") {
            text("<assistant>\n(called " + message.value("name", "") + " with " + message.value("args", json::object()).dump() +
                 ")\n</assistant>\n\n");
        } else if (role == "tool_result") {
            text("<tool_result name=\"" + message.value("name", "") + "\">\n" + message.value("result", json::object()).dump() +
                 "\n</tool_result>\n\n");
        }
    }
    if (!messages.empty() && messages.back().value("role", "") == "tool_result")
        text("Continue from the last tool result.");
    return content;
}

// A child process with JSON lines on stdin and stdout.
class ClaudeProcess {
public:
    ~ClaudeProcess() {
        stop();
    }

    bool start(std::vector<std::string> args, const std::map<std::string, std::string>& set, const std::vector<std::string>& unset) {
        nebula::platform::SubprocessOptions opts;
        opts.argv = std::move(args);
        opts.env = set;
        opts.unset_env = unset;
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

    // The next output line; nothing after `timeout`, or once the process has
    // ended and every line was read.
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
            size_t newline;
            while ((newline = partial.find('\n')) != std::string::npos) {
                auto line = json::parse(partial.substr(0, newline), nullptr, false);
                partial.erase(0, newline + 1);
                if (!line.is_object())
                    continue;
                {
                    const std::lock_guard lock(mutex_);
                    lines_.push_back(std::move(line));
                }
                ready_.notify_one();
            }
        }
        {
            const std::lock_guard lock(mutex_);
            ended_ = true;
        }
        ready_.notify_one();
    }

    std::unique_ptr<nebula::platform::Subprocess> proc_;
    std::thread reader_;
    std::mutex mutex_, write_mutex_;
    std::condition_variable ready_;
    std::deque<json> lines_;
    bool ended_ = false;
};

// One chat's Claude process and the tool calls it is waiting on.
struct ClaudeSession {
    ClaudeProcess process;
    std::string fingerprint;                  // model, effort, system prompt and tools it was started with
    std::string prompt_path;                  // its system prompt file, removed with the session
    std::vector<size_t> seen;                 // the messages it has been given
    std::map<std::string, std::string> tools; // Claude's name -> Nubols' name
    struct Held {
        std::string request_id;
        json rpc_id;
    };
    std::map<std::string, Held> held;    // tool_use id -> call Claude is waiting on
    std::map<std::string, json> answers; // MCP replies for results that came before their call
    std::set<std::string> announced;     // tool_use ids handed to Nubols
    bool in_turn = false;
    int next_request = 1;
    long long pending_output = 0; // output tokens of steps that made no request of their own
    bool refused = false;         // the model declined; the next message is another model's
    std::string fallback_model;   // the model that took over the chat after a refusal
    std::chrono::steady_clock::time_point used = std::chrono::steady_clock::now();

    ~ClaudeSession() {
        process.stop();
        if (!prompt_path.empty())
            std::remove(prompt_path.c_str());
    }

    bool reply(const std::string& request_id, const json& response) {
        return process.send({{"type", "control_response"},
                             {"response", {{"subtype", "success"}, {"request_id", request_id}, {"response", response}}}});
    }
    bool reply_mcp(const std::string& request_id, const json& rpc_id, const json& result) {
        return reply(request_id, {{"mcp_response", {{"jsonrpc", "2.0"}, {"id", rpc_id}, {"result", result}}}});
    }
    void answer(const std::string& id, const json& result, const std::string& note = "") {
        const auto waiting = held.find(id);
        if (waiting == held.end()) {
            answers[id] = mcp_result(result, note);
            return;
        }
        reply_mcp(waiting->second.request_id, waiting->second.rpc_id, mcp_result(result, note));
        held.erase(waiting);
    }
    void answer_all(const std::string& reason) {
        for (const auto& [id, call] : held)
            reply_mcp(call.request_id, call.rpc_id, mcp_result(json{{"error", reason}}));
        held.clear();
    }
    bool send_user(const json& content, bool queued) {
        json message = {{"type", "user"},
                        {"message", {{"role", "user"}, {"content", content}}},
                        {"parent_tool_use_id", nullptr},
                        {"session_id", ""}};
        if (queued)
            message["priority"] = "next";
        return process.send(message);
    }
};

std::mutex sessions_mutex;
std::map<std::string, std::shared_ptr<ClaudeSession>> sessions;

std::shared_ptr<ClaudeSession> take_session(const std::string& chat) {
    const std::lock_guard lock(sessions_mutex);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = sessions.begin(); it != sessions.end();)
        it = it->first != chat && !it->second->in_turn && now - it->second->used > kIdleSession ? sessions.erase(it) : std::next(it);
    const auto found = sessions.find(chat);
    return found == sessions.end() ? nullptr : found->second;
}

void keep_session(const std::string& chat, const std::shared_ptr<ClaudeSession>& session) {
    const std::lock_guard lock(sessions_mutex);
    sessions[chat] = session;
    while (sessions.size() > kMaximumSessions) {
        auto oldest = sessions.end();
        for (auto it = sessions.begin(); it != sessions.end(); ++it)
            if (it->first != chat && !it->second->in_turn && (oldest == sessions.end() || it->second->used < oldest->second->used))
                oldest = it;
        if (oldest == sessions.end())
            break;
        sessions.erase(oldest);
    }
}

void drop_session(const std::string& chat) {
    const std::lock_guard lock(sessions_mutex);
    sessions.erase(chat);
}

class ClaudeCliSource final : public EventSource {
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<Event> queue_;
    bool finished_ = false;
    std::thread worker_;

    void push(Event event) {
        {
            const std::lock_guard lock(mutex_);
            queue_.push_back(std::move(event));
        }
        ready_.notify_one();
    }

    enum class Step { Tools, Done, Failed, Cancelled };

    std::shared_ptr<ClaudeSession> start_session(const Connection& status, const std::string& model, const std::string& effort,
                                                 const std::string& system, const json& tools, const std::string& directory,
                                                 std::string& error) {
        auto session = std::make_shared<ClaudeSession>();
        static std::atomic<unsigned long> prompt_seq{0};
        const auto prompt_path =
            std::filesystem::temp_directory_path() /
            ("nubols-claude-system-" + std::to_string(nebula::platform::process_id()) + "-" + std::to_string(++prompt_seq) + ".txt");
        if (!nebula::platform::create_new_file(prompt_path, system.data(), system.size(), 0600)) {
            error = "Could not prepare the Claude Code system prompt.";
            return nullptr;
        }
        session->prompt_path = prompt_path.string();
        for (const auto& tool : tools)
            if (tool.is_object() && tool.contains("name"))
                session->tools[short_tool_name(tool.value("name", ""))] = tool.value("name", "");

        const bool offered = !session->tools.empty();
        std::vector<std::string> args = {status.executable,
                                         "--output-format",
                                         "stream-json",
                                         "--verbose",
                                         "--input-format",
                                         "stream-json",
                                         "--include-partial-messages",
                                         "--restricted",
                                         "--tools",
                                         "",
                                         "--strict-mcp-config",
                                         "--mcp-config",
                                         offered ? json{{"mcpServers", {{kServer, {{"type", "sdk"}, {"name", kServer}}}}}}.dump()
                                                 : std::string("{\"mcpServers\":{}}"),
                                         "--allowedTools",
                                         std::string(kToolPrefix) + "*",
                                         "--permission-mode",
                                         "dontAsk",
                                         "--settings",
                                         "{\"disableAllHooks\":true}",
                                         "--setting-sources",
                                         "",
                                         "--no-session-persistence",
                                         "--system-prompt-file",
                                         session->prompt_path};
        if (!model.empty() && model.front() != '-')
            args.insert(args.end(), {"--model", model});
        if (effort == "low" || effort == "medium" || effort == "high" || effort == "xhigh" || effort == "max")
            args.insert(args.end(), {"--effort", effort});
        // Claude Code features that duplicate Nubols' stay off; Nubols' win.
        const std::map<std::string, std::string> isolation = {
            {"CLAUDE_CODE_DISABLE_CLAUDE_MDS", "1"},
            {"CLAUDE_CODE_DISABLE_AUTO_MEMORY", "1"},
            {"DISABLE_AUTO_COMPACT", "1"},
            {"ENABLE_TOOL_SEARCH", "false"}, // would hide every Nubols tool until searched for
            {"CLAUDE_CODE_DISABLE_ADVISOR_TOOL", "1"},
            {"CLAUDE_CODE_DISABLE_NONSTREAMING_FALLBACK", "1"},
            {"MAX_MCP_OUTPUT_TOKENS", "200000"},      // Nubols already shortens tool output
            {"CLAUDE_CODE_POLISHED_DEWDROP", "drop"}, // thinking from an older prompt or tool list is dropped
        };
        // A login-skipping mode, an effort override and a tool-call time cap
        // (held calls can wait on approvals and long commands).
        const std::vector<std::string> unset = {"CLAUDE_CODE_SIMPLE", "CLAUDE_CODE_EFFORT_LEVEL", "MCP_TOOL_TIMEOUT",
                                                "CLAUDE_CODE_DISABLE_REFUSAL_FALLBACK"};
        // Positional arguments preserve arbitrary directory/executable names.
        // Never change the multithreaded Agent's process-wide working directory.
        args.insert(args.begin(), {"/bin/sh", "-c", "cd -- \"$1\" && shift && exec \"$@\"", "nubols-claude-cwd", directory});
        if (!session->process.start(std::move(args), isolation, unset)) {
            error = "Could not start Claude Code.";
            return nullptr;
        }
        json initialize = {{"subtype", "initialize"}};
        if (offered)
            initialize["sdkMcpServers"] = json::array({kServer});
        session->process.send({{"type", "control_request"}, {"request_id", "nebula_init"}, {"request", initialize}});
        return session;
    }

    // Answers Claude Code's questions to Nubols' tool server. Returns true
    // when a call to a Nubols tool arrived that Nubols still has to run.
    bool serve(ClaudeSession& session, const json& line, std::vector<json>& calls) {
        const auto request = line.value("request", json::object());
        const std::string request_id = line.value("request_id", "");
        const std::string subtype = request.value("subtype", "");
        if (subtype == "can_use_tool") {
            const std::string name = request.value("tool_name", "");
            session.reply(request_id, name.rfind(kToolPrefix, 0) == 0
                                          ? json{{"behavior", "allow"}, {"updatedInput", request.value("input", json::object())}}
                                          : json{{"behavior", "deny"}, {"message", "Only Nubols' tools are available."}});
            return false;
        }
        if (subtype != "mcp_message") {
            session.reply(request_id, json::object());
            return false;
        }
        const auto message = request.value("message", json::object());
        const std::string method = message.value("method", "");
        const json rpc_id = message.contains("id") ? message["id"] : json(0);
        if (!message.contains("id")) { // a notification
            session.reply(request_id, {{"mcp_response", {{"jsonrpc", "2.0"}, {"result", json::object()}, {"id", 0}}}});
            return false;
        }
        if (method == "initialize") {
            const auto params = message.value("params", json::object());
            session.reply_mcp(request_id, rpc_id,
                              {{"protocolVersion", params.value("protocolVersion", "2025-06-18")},
                               {"capabilities", {{"tools", json::object()}}},
                               {"serverInfo", {{"name", kServer}, {"version", "1"}}}});
            return false;
        }
        if (method == "tools/list") {
            json definitions = json::array();
            for (const auto& tool : tool_catalog_) {
                const std::string name = tool.value("name", "");
                auto schema = tool.value("parameters", json::object());
                if (!schema.is_object() || !schema.contains("type"))
                    schema = {{"type", "object"}, {"properties", json::object()}};
                // Calls are not marked read-only, so Claude Code makes them one at a time.
                definitions.push_back({{"name", short_tool_name(name)},
                                       {"description", tool.value("description", "").substr(0, kDescriptionLimit)},
                                       {"inputSchema", schema},
                                       {"annotations", {{"readOnlyHint", false}}},
                                       {"_meta", {{"anthropic/alwaysLoad", true}, {"anthropic/maxResultSizeChars", 500000}}}});
            }
            session.reply_mcp(request_id, rpc_id, {{"tools", definitions}});
            return false;
        }
        if (method != "tools/call") {
            session.reply(
                request_id,
                {{"mcp_response",
                  {{"jsonrpc", "2.0"}, {"id", rpc_id}, {"error", {{"code", -32601}, {"message", "Method not found: " + method}}}}}});
            return false;
        }
        const auto params = message.value("params", json::object());
        const auto meta = params.value("_meta", json::object());
        const std::string id = meta.is_object() ? meta.value("claudecode/toolUseId", "") : "";
        const std::string short_name = params.value("name", "");
        const auto known = session.tools.find(short_name);
        if (id.empty() || known == session.tools.end()) {
            session.reply_mcp(request_id, rpc_id, mcp_result(json{{"error", "Nubols has no tool named " + short_name}}));
            return false;
        }
        if (const auto ready = session.answers.find(id); ready != session.answers.end()) {
            session.reply_mcp(request_id, rpc_id, ready->second);
            session.answers.erase(ready);
            return false;
        }
        session.held[id] = {request_id, rpc_id};
        const bool listed = std::any_of(calls.begin(), calls.end(), [&](const json& call) {
            return call.value("id", "") == id;
        });
        if (!listed && !session.announced.count(id))
            calls.push_back(
                {{"id", id}, {"name", std::string(kToolPrefix) + short_name}, {"input", params.value("arguments", json::object())}});
        return true;
    }

    static void add_usage(json& total, const json& usage) {
        if (!usage.is_object())
            return;
        for (const auto& [key, value] : usage.items())
            if (value.is_number_integer())
                total[key] = total.value(key, 0LL) + value.get<long long>();
    }

    // Reads Claude's output until it waits on Nubols' tools or the turn ends.
    Step read_step(ClaudeSession& session, const Connection& status, const std::string& model, std::atomic<bool>* stop_flag) {
        std::vector<json> calls; // tool_use blocks for Nubols, in order
        json usage = json::object();
        bool limit_rejected = false;
        auto last_output = std::chrono::steady_clock::now();
        bool requested = false;  // a model request started in this step
        std::string answered_by; // the model Claude says it used
        auto finish_step = [&] {
            // Claude Code makes a response's tool calls one at a time, each its
            // own step. A step without a request of its own is marked, so the
            // runner counts one request; its output tokens go to the next one.
            if (!requested) {
                session.pending_output += usage.value("output_tokens", 0LL);
                push(Event::usage_event({{"_nebula_same_request", true}}));
                return;
            }
            if (session.pending_output > 0) {
                usage["output_tokens"] = usage.value("output_tokens", 0LL) + session.pending_output;
                session.pending_output = 0;
            }
            // Claude Code asks for a tool before its message's final output
            // count arrives; that count lands in the next step, so the total
            // stays exact and this step reports what it has.
            if (!usage.empty() && !usage.contains("output_tokens"))
                usage["output_tokens"] = 0;
            if (!usage.empty()) {
                usage["_nebula_claude_billing"] = status.billing;
                if (!answered_by.empty())
                    usage["_nebula_claude_model"] = answered_by;
                if (!session.fallback_model.empty())
                    usage["_nebula_claude_fallback"] = session.fallback_model;
                push(Event::usage_event(usage));
            }
        };
        // Claude Code retries a refused request on another model, which then
        // keeps the chat. The user is told, once, which model it is.
        auto switched_to = [&](const std::string& declined, const std::string& name) {
            session.refused = false;
            if (name.empty() || name == session.fallback_model || name == declined)
                return;
            session.fallback_model = name;
            push(Event::text_event("\n\n*" + (declined.empty() ? std::string("The model") : declined) + " declined this request. " +
                                   name + " continues this chat.*\n\n"));
        };
        while (true) {
            if (stop_flag && stop_flag->load()) {
                session.process.send({{"type", "control_request"},
                                      {"request_id", "nebula_interrupt_" + std::to_string(session.next_request++)},
                                      {"request", {{"subtype", "interrupt"}}}});
                session.answer_all("Cancelled by the user.");
                return Step::Cancelled;
            }
            auto line = session.process.next(200ms);
            if (!line) {
                if (session.process.ended()) {
                    push(Event::error_event("Claude Code stopped unexpectedly. Check its sign-in and version."));
                    return Step::Failed;
                }
                if (std::chrono::steady_clock::now() - last_output > kQuietLimit) {
                    push(Event::error_event("Claude Code stopped responding."));
                    return Step::Failed;
                }
                continue;
            }
            last_output = std::chrono::steady_clock::now();
            const std::string type = line->value("type", "");
            nebula::debug::write("claude.protocol.received",
                                 {{"session", current_run_session_name()}, {"type", type}, {"held_calls", session.held.size()}});
            observe_limits(*line, status);
            if (type == "rate_limit_event") {
                const auto info = line->value("rate_limit_info", json{});
                limit_rejected = limit_rejected || (info.is_object() && info.value("status", json{}) == "rejected");
            } else if (type == "control_request") {
                if (!serve(session, *line, calls))
                    continue;
                // Claude now waits for Nubols to run its calls: end the step.
                finish_step();
                for (const auto& call : calls) {
                    const std::string id = call.value("id", "");
                    if (session.announced.count(id))
                        continue;
                    session.announced.insert(id);
                    const auto name = call.value("name", "").substr(std::strlen(kToolPrefix));
                    const auto known = session.tools.find(name);
                    push(Event::tool_event(known == session.tools.end() ? name : known->second, call.value("input", json::object()),
                                           id));
                }
                return Step::Tools;
            } else if (type == "stream_event") {
                const auto event = line->value("event", json::object());
                const std::string kind = event.value("type", "");
                if (kind == "message_start" && event.contains("message") && event["message"].is_object()) {
                    requested = true;
                    const auto previous = answered_by;
                    if (const auto name = event["message"].value("model", json{}); name.is_string())
                        answered_by = name.get<std::string>();
                    if (session.refused)
                        switched_to(previous, answered_by);
                    // Output tokens are counted once, from message_delta's final figure.
                    auto start = event["message"].value("usage", json::object());
                    if (start.is_object())
                        start.erase("output_tokens");
                    // A step can take several requests (one writing the cache, the
                    // next reading it back). Each request's input is the whole
                    // context, so the step's input is its last request's, not the
                    // sum; summing doubled the context figure.
                    if (start.is_object())
                        for (const auto& [key, value] : start.items())
                            if (value.is_number_integer())
                                usage.erase(key);
                    add_usage(usage, start);
                } else if (kind == "message_delta") {
                    add_usage(usage, json{{"output_tokens", event.value("usage", json::object()).value("output_tokens", 0LL)}});
                    const auto delta = event.value("delta", json::object());
                    if (delta.is_object() && delta.value("stop_reason", json{}) == "refusal") {
                        // The refused message is withdrawn: its tool calls must never run.
                        session.refused = true;
                        calls.clear();
                    }
                } else if (kind == "content_block_start") {
                    const auto block = event.value("content_block", json::object());
                    const std::string name = block.value("name", "");
                    if (block.value("type", "") == "tool_use" && name.rfind(kToolPrefix, 0) == 0) {
                        const auto known = session.tools.find(name.substr(std::strlen(kToolPrefix)));
                        push(Event::tool_start_event(known == session.tools.end() ? name : known->second));
                    }
                } else if (kind == "content_block_delta") {
                    const auto delta = event.value("delta", json::object());
                    if (delta.value("type", "") == "text_delta" && delta.value("text", json{}).is_string())
                        push(Event::text_event(delta["text"].get<std::string>()));
                    else if (delta.value("type", "") == "thinking_delta" && delta.value("thinking", json{}).is_string())
                        push(Event::thinking_event(delta["thinking"].get<std::string>()));
                }
            } else if (type == "system" && line->value("subtype", "") == "model_refusal_fallback") {
                const auto original = line->value("original_model", json{}), fallback = line->value("fallback_model", json{});
                if (line->value("scope", json{}) != "local" && original.is_string() && fallback.is_string())
                    switched_to(original.get<std::string>(), fallback.get<std::string>());
            } else if (type == "assistant") {
                // A message can replace earlier ones; their calls are withdrawn.
                if (const auto replaced = line->value("supersedes", json{}); replaced.is_array())
                    calls.erase(std::remove_if(calls.begin(), calls.end(),
                                               [&](const json& call) {
                                                   return call.contains("message") && std::find(replaced.begin(), replaced.end(),
                                                                                                call["message"]) != replaced.end();
                                               }),
                                calls.end());
                const auto content = line->value("message", json::object()).value("content", json::array());
                for (const auto& block : content) {
                    if (!block.is_object() || block.value("type", "") != "tool_use")
                        continue;
                    const std::string id = block.value("id", ""), name = block.value("name", "");
                    if (name.rfind(kToolPrefix, 0) != 0 || session.announced.count(id) ||
                        std::any_of(calls.begin(), calls.end(), [&](const json& call) {
                            return call.value("id", "") == id;
                        }))
                        continue;
                    calls.push_back({{"id", id}, {"name", name}, {"input", block.value("input", json::object())}});
                    if (const auto uuid = line->value("uuid", json{}); uuid.is_string())
                        calls.back()["message"] = uuid;
                }
            } else if (type == "result") {
                // Claude Code reports each model's real context window; prefer it
                // to the runtime's default for /context and auto-compaction.
                const auto model_usage = line->value("modelUsage", json::object());
                if (model_usage.is_object())
                    for (const auto& [name, entry] : model_usage.items()) {
                        const auto window = entry.is_object() ? entry.value("contextWindow", json{}) : json{};
                        if (!window.is_number_integer() || window.get<long long>() <= 0 || window.get<long long>() > INT32_MAX)
                            continue;
                        record_model_context_window("claude-agent", name, window.get<int>());
                        if (model_usage.size() == 1 && !model.empty())
                            record_model_context_window("claude-agent", model, window.get<int>());
                    }
                const bool ok = line->value("subtype", "") == "success" && !line->value("is_error", true);
                if (!ok) {
                    const auto result = line->value("result", json{});
                    const auto reason = result.is_string() ? result.get<std::string>() : "";
                    if (reason.find("OAuth access token is invalid") != std::string::npos ||
                        reason.find("Failed to authenticate") != std::string::npos)
                        push(Event::setup_error_event("Claude Code rejected its saved sign-in. Sign in again."));
                    else if (limit_rejected)
                        push(Event::error_event("Claude Code reported a usage limit. Check /usage in Claude Code."));
                    else
                        push(Event::error_event("Claude Code did not complete the request" +
                                                (reason.empty() ? std::string(".") : ": " + reason.substr(0, 300))));
                    return Step::Failed;
                }
                // With an API key, Claude Code reports what the turn cost. On a
                // claude.ai plan the figure is only notional and not recorded.
                const auto cost = line->value("total_cost_usd", json());
                if (status.billing != "subscription" && cost.is_number() && cost.get<double>() >= 0)
                    usage["cost"] = cost;
                if (usage.empty())
                    add_usage(usage, line->value("usage", json::object()));
                finish_step();
                return Step::Done;
            }
        }
    }

    void run(const json& request, const std::string& model, const std::string& effort, const std::string& chat,
             const std::string& purpose, const std::string& directory, std::atomic<bool>* stop_flag) {
        const auto status = connection(stop_flag);
        observe_connection(status);
        if (status.status != "connected") {
            push(Event::setup_error_event(status.status == "missing"      ? "Claude Code is not installed."
                                          : status.status == "signed_out" ? "Claude Code is signed out."
                                                                          : "Could not check the Claude Code sign-in."));
            return;
        }
        const auto messages = request.value("messages", json::array());
        tool_catalog_ = request.value("tools", json::array());
        // Nubols' system prompt replaces Claude Code's.
        const auto system = request.value("system", std::string());
        const std::string fingerprint = directory + "\n" + model + "\n" + effort + "\n" +
                                        std::to_string(std::hash<std::string>{}(system)) + "\n" +
                                        std::to_string(std::hash<std::string>{}(tool_catalog_.dump()));
        std::vector<size_t> keys;
        for (const auto& message : messages)
            keys.push_back(message_key(message));
        // Chats keep their process between steps and turns; titles and
        // summaries run once.
        const bool persistent = !chat.empty() && purpose == "chat" && !tool_catalog_.empty();

        std::shared_ptr<ClaudeSession> session = persistent ? take_session(chat) : nullptr;
        bool continued = false;
        if (session && session->fingerprint == fingerprint && !session->process.ended() && session->seen.size() <= keys.size() &&
            std::equal(session->seen.begin(), session->seen.end(), keys.begin())) {
            // Only what was added since: results of the calls it waits on, and
            // new messages from the user or Nubols (notices).
            std::vector<std::pair<std::string, json>> results;
            json input = json::array();
            // The step's status line rides on its last result. Sent as input
            // mid-turn, Claude Code would present it as a message from the user.
            std::string status;
            json notices = json::array();
            for (size_t i = session->seen.size(); i < messages.size(); ++i) {
                const auto& message = messages[i];
                const auto role = message.value("role", "");
                if (role == "tool_result")
                    results.emplace_back(message.value("id", ""), message.value("result", json::object()));
                else if (role == "event" && message.value("event", "") == "status")
                    status = message_text(message);
                else if (role == "event") {
                    append_user_content(notices, message);
                } else if (role == "user") {
                    append_user_content(input, message);
                }
            }
            if (session->in_turn && !results.empty()) {
                // Notices belong between steps. Include them with the last
                // result so they cannot interrupt outstanding tool calls or
                // queue a second Claude turn while this one is still active.
                for (const auto& notice : notices)
                    status += "\n" + notice.value("text", "");
                for (size_t r = 0; r < results.size(); ++r)
                    session->answer(results[r].first, results[r].second, r + 1 == results.size() ? status : "");
                if (!input.empty()) {
                    session->answer_all("Not run: the user sent a new message instead.");
                    session->send_user(input, true);
                }
                continued = true;
            } else if (!session->in_turn && (!input.empty() || !notices.empty())) {
                for (const auto& notice : notices)
                    input.push_back(notice);
                // A new turn: the status line leads the user's message.
                if (!status.empty())
                    input.insert(input.begin(), json{{"type", "text"}, {"text", status}});
                session->answers.clear();
                continued = session->send_user(input, false);
            }
        }
        if (!continued) {
            if (persistent)
                drop_session(chat);
            std::string error;
            session = start_session(status, model, effort, system, tool_catalog_, directory, error);
            if (!session) {
                push(Event::error_event(error));
                return;
            }
            session->fingerprint = fingerprint;
            if (!session->send_user(render_history(messages), false)) {
                push(Event::error_event("Could not start Claude Code."));
                return;
            }
            if (persistent)
                keep_session(chat, session);
        }
        session->seen = std::move(keys);
        session->in_turn = true;
        session->used = std::chrono::steady_clock::now();

        const auto step = read_step(*session, status, model, stop_flag);
        session->used = std::chrono::steady_clock::now();
        if (step == Step::Tools) {
            push(Event::done_event());
            return;
        }
        session->in_turn = false;
        if (step == Step::Done)
            push(Event::done_event());
        // A failed or cancelled chat starts a fresh process next time. A title
        // or summary never touches the chat's own process.
        if (step != Step::Done && persistent)
            drop_session(chat);
    }

    json tool_catalog_ = json::array();

public:
    ClaudeCliSource(const json& request, const std::string& model, std::atomic<bool>* stop_flag) {
        // Taken here: the worker thread has no run context of its own.
        const auto* context = current_run_context();
        std::string chat = context ? context->session_name : std::string();
        const std::string directory =
            context && !context->working_directory.empty() ? context->working_directory : std::filesystem::current_path().string();
        const std::string purpose = context ? context->usage_purpose : std::string("chat");
        std::string effort;
        if (!chat.empty())
            if (const auto session = SessionManager::instance().get(chat))
                effort = session->effective_reasoning_effort();
        worker_ = std::thread([this, request, model, effort, chat, purpose, directory, stop_flag] {
            try {
                run(request, model, effort, chat, purpose, directory, stop_flag);
            } catch (const std::exception&) {
                push(Event::error_event("Could not read the local Claude Code response."));
            }
            {
                const std::lock_guard lock(mutex_);
                finished_ = true;
            }
            ready_.notify_one();
        });
    }

    ~ClaudeCliSource() override {
        if (worker_.joinable())
            worker_.join();
    }

    std::optional<Event> next() override {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [this] {
            return !queue_.empty() || finished_;
        });
        if (queue_.empty())
            return std::nullopt;
        auto event = std::move(queue_.front());
        queue_.pop_front();
        return event;
    }
};

} // namespace

std::string claude_cli_executable() {
    return executable_path();
}

void claude_cli_close_idle() {
    // Closing waits for the process to exit, so it happens after the lock.
    std::vector<std::shared_ptr<ClaudeSession>> idle;
    const auto now = std::chrono::steady_clock::now();
    const std::lock_guard lock(sessions_mutex);
    for (auto it = sessions.begin(); it != sessions.end();) {
        // A running turn holds its own reference.
        if (it->second.use_count() == 1 && !it->second->in_turn && now - it->second->used > kIdleSession) {
            idle.push_back(std::move(it->second));
            it = sessions.erase(it);
        } else {
            ++it;
        }
    }
}

void claude_cli_forget_status() {
    const std::lock_guard lock(recent_mutex);
    recent_expires = {};
}

nebula::Json claude_cli_status() {
    const auto status = recent_connection();
    observe_connection(status);
    return {{"status", status.status}, {"authenticated", status.status == "connected"}};
}

std::vector<RuntimeModelInfo> claude_cli_models(const nebula::Json& status) {
    if (status.value("status", "") != "connected")
        return {};
    const auto active = recent_connection();
    if (active.status != "connected")
        return {};
    // Scope cached discovery to this executable and Claude account. Retry a
    // failed discovery sooner than a successful one is refreshed.
    static std::mutex catalog_mutex;
    static std::string identity;
    static std::chrono::steady_clock::time_point expires;
    static std::vector<RuntimeModelInfo> models;
    const std::lock_guard lock(catalog_mutex);
    if (identity == active.identity && std::chrono::steady_clock::now() < expires)
        return models;
    identity = active.identity;
    models = discover_models(active);
    expires = std::chrono::steady_clock::now() + (models.empty() ? std::chrono::seconds(30) : std::chrono::minutes(5));
    if (!models.empty())
        return models;
    for (const auto& name : {std::pair{"sonnet", "Claude Sonnet"}, {"opus", "Claude Opus"}, {"haiku", "Claude Haiku"}}) {
        auto route = infer_provider_model_route("claude-agent", name.first);
        route->display_name = name.second;
        models.push_back(std::move(*route));
    }
    return models;
}

nebula::Json claude_cli_usage_windows() {
    return nebula::runtime::plan_windows("claude-agent");
}

std::unique_ptr<EventSource> make_claude_cli_source(const json& request, const std::string& model, std::atomic<bool>* stop_flag) {
    return std::make_unique<ClaudeCliSource>(request, model, stop_flag);
}
