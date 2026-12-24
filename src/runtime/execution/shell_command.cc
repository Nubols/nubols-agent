#include "runtime/execution/shell_command.hpp"
#include "remote/antigravity_source.hpp"
#include "remote/claude_cli_source.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/run_service.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/usage/plan_limits.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"

#include <chrono>
#include <deque>
#include <mutex>
#include <sstream>

using json = nlohmann::json;

namespace nebula::runtime {
namespace {

constexpr std::size_t kKeptRuns = 16;
std::mutex runs_mutex;
std::deque<std::shared_ptr<ShellRun>> runs;

void keep(const std::shared_ptr<ShellRun>& run) {
    std::lock_guard<std::mutex> lock(runs_mutex);
    runs.push_back(run);
    while (runs.size() > kKeptRuns && !runs.front()->terminal->running())
        runs.pop_front();
}

std::string plain_output(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\033' && i + 1 < text.size()) {
            const char kind = text[++i];
            if (kind == '[') {
                while (++i < text.size())
                    if (text[i] >= '@' && text[i] <= '~')
                        break;
            } else if (kind == ']') {
                while (++i < text.size()) {
                    if (text[i] == '\a')
                        break;
                    if (text[i] == '\033' && i + 1 < text.size() && text[i + 1] == '\\') {
                        ++i;
                        break;
                    }
                }
            }
        } else if (text[i] != '\r')
            out += text[i];
    }
    return out;
}
std::string shell_context_content(const std::string& cmd, const json& result) {
    std::string out = "I ran this shell command:\n\n```bash\n" + cmd + "\n```\n\n";
    if (result.value("skipped", false)) {
        out += "The command was skipped.";
        return out;
    }
    if (result.contains("error") && result["error"].is_string()) {
        out += "Error:\n\n```\n" + result["error"].get<std::string>() + "\n```";
        return out;
    }
    int exit_code = result.contains("exit_code") && result["exit_code"].is_number_integer() ? result["exit_code"].get<int>() : 0;
    std::string output = result.value("output", "");
    std::istringstream in(output);
    std::string preview;
    std::string line;
    int lines = 0;
    bool truncated = false;
    while (std::getline(in, line)) {
        if (lines >= 5) {
            truncated = true;
            break;
        }
        preview += line + "\n";
        ++lines;
    }
    out += "Exit code: " + std::to_string(exit_code) + "\n\n";
    out += "First " + std::to_string(lines) + " output line" + (lines == 1 ? "" : "s") + ":\n\n";
    out += "```\n" + preview;
    if (truncated)
        out += "... <output truncated; rerun the command if full output is needed>\n";
    out += "```";
    return out;
}

} // namespace

json shell_message(const std::string& cmd, const json& result) {
    json msg = {
        {"role", "shell"},
        {"cmd", cmd},
        {"exit_code", result.contains("exit_code") && result["exit_code"].is_number_integer() ? result["exit_code"].get<int>() : -1},
        {"output", result.value("output", "")},
        {"context", shell_context_content(cmd, result)}};
    if (result.contains("error"))
        msg["error"] = result["error"];
    return msg;
}

std::shared_ptr<ShellRun> find_shell_command(const std::string& chat, const std::string& id) {
    std::lock_guard<std::mutex> lock(runs_mutex);
    for (const auto& run : runs)
        if (run->id == id && run->chat == chat)
            return run;
    return nullptr;
}

std::shared_ptr<ShellRun> start_shell_command(const ShellRequest& request, std::string* error) {
    auto busy = [&] {
        const auto active = RunRegistry::instance().snapshot();
        return std::any_of(active.begin(), active.end(), [&](const auto& run) {
            return run.chat_name == request.chat;
        });
    };
    if (busy()) {
        *error = "busy";
        return nullptr;
    }
    struct Started {
        std::shared_ptr<ShellRun> run;
        std::string error;
    };
    auto started = std::make_shared<std::promise<Started>>();
    auto ready = started->get_future();
    // One thread owns the chat lock from before the command starts until its
    // entry is saved, so no turn can begin in between.
    const bool accepted = TaskSupervisor::instance().start("shell:" + request.chat, [request, started] {
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        auto finished = std::make_shared<std::promise<json>>();
        bool answered = false;
        auto answer = [&](std::shared_ptr<ShellRun> run, const std::string& problem) {
            answered = true;
            started->set_value({std::move(run), problem});
        };
        try {
            RunService service(request.chat, "shell", "!" + request.command, "", cancel);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            if (!service.acquire_lock_until([&] {
                    return g_stop.load() || std::chrono::steady_clock::now() > deadline;
                })) {
                service.finish("cancelled");
                return answer(nullptr, "busy");
            }
            const auto session = service.session();
            TerminalSpec spec;
            spec.chat = request.chat;
            spec.command = request.command;
            spec.working_directory = session.cwd.empty() ? session.workspace_root : session.cwd;
            spec.workspace_root = spec.working_directory;
            spec.security_mode = session.security_mode;
            spec.notify = false;
            spec.one_shot = true;
            spec.rows = request.rows;
            spec.columns = request.columns;
            if (!request.term.empty())
                spec.term = request.term;
            std::string problem;
            const auto terminal = terminals::open(spec, &problem);
            if (!terminal) {
                service.finish("failed");
                return answer(nullptr, problem);
            }
            auto run = std::make_shared<ShellRun>();
            run->id = "~" + std::to_string(terminal->serial());
            run->chat = request.chat;
            run->run_id = service.id();
            run->terminal = terminal;
            run->result = finished->get_future();
            keep(run);
            answer(run, "");
            while (terminal->running()) {
                terminal->wait({}, std::chrono::milliseconds(100), std::nullopt, cancel.get());
                if (cancel->load() || g_stop.load()) {
                    terminal->stop();
                    terminal->wait({}, std::chrono::seconds(3), std::nullopt, nullptr);
                }
            }
            const bool cancelled = cancel->load() || g_stop.load();
            bool truncated = false;
            const auto output = terminal->head(&truncated);
            json result = {{"exit_code", cancelled ? 130 : terminal->exit_code().value_or(-1)},
                           {"output", plain_output(output)},
                           {"output_truncated", truncated},
                           {"cancelled", cancelled}};
            // Terminal programs may print bytes that are not text.
            result = json::parse(result.dump(-1, ' ', false, json::error_handler_t::replace));
            const auto entry = shell_message(request.command, result);
            if (is_transient_chat(request.chat)) {
                append_transient_message(request.chat, entry);
                result["history_revision"] = "transient";
            } else {
                auto messages = service.load_history();
                messages.push_back(entry);
                service.save(messages);
                result["history_revision"] = service.history_revision();
            }
            finished->set_value(std::move(result));
            service.finish(cancelled ? "cancelled" : "done");
        } catch (const std::exception& problem) {
            if (!answered)
                answer(nullptr, problem.what());
            else
                finished->set_value({{"error", problem.what()}, {"exit_code", -1}});
        }
    });
    if (!accepted) {
        *error = "the runtime is stopping";
        return nullptr;
    }
    auto result = ready.get();
    *error = result.error;
    return result.run;
}

std::shared_ptr<ShellRun> start_claude_login(const ShellRequest& request, std::string* error) {
    const auto status = claude_cli_status().value("status", "");
    if (status != "connected" && status != "signed_out") {
        *error = "Claude Code cannot sign in here (" + status + ")";
        return nullptr;
    }
    std::string executable = "'";
    for (const char c : claude_cli_executable())
        executable += c == '\'' ? std::string("'\\''") : std::string(1, c);
    TerminalSpec spec;
    spec.chat = "~auth";
    spec.command = "exec " + executable + "' auth login";
    spec.working_directory = nebula_workspace_root();
    spec.security_mode = SecurityMode::Full; // the user's own sign-in
    spec.notify = false;
    spec.one_shot = true;
    spec.rows = request.rows;
    spec.columns = request.columns;
    if (!request.term.empty())
        spec.term = request.term;
    const auto terminal = terminals::open(spec, error);
    if (!terminal)
        return nullptr;
    auto finished = std::make_shared<std::promise<json>>();
    auto run = std::make_shared<ShellRun>();
    run->id = "~" + std::to_string(terminal->serial());
    run->chat = spec.chat;
    run->terminal = terminal;
    run->result = finished->get_future();
    const bool accepted = TaskSupervisor::instance().start("claude-login", [terminal, finished] {
        while (terminal->running() && !g_stop.load())
            terminal->wait({}, std::chrono::milliseconds(100), std::nullopt, &g_stop);
        if (terminal->running()) {
            terminal->stop();
            terminal->wait({}, std::chrono::seconds(3), std::nullopt, nullptr);
        }
        claude_cli_forget_status();
        finished->set_value({{"exit_code", terminal->exit_code().value_or(-1)}, {"status", claude_cli_status().value("status", "")}});
    });
    if (!accepted) {
        terminal->stop();
        *error = "the runtime is stopping";
        return nullptr;
    }
    keep(run);
    return run;
}

std::shared_ptr<ShellRun> start_antigravity_login(const ShellRequest& request, std::string* error) {
    const auto status = antigravity_status().value("status", "");
    if (status != "connected" && status != "signed_out") {
        *error = "Antigravity cannot sign in here (" + status + ")";
        return nullptr;
    }
    std::string executable = "'";
    for (const char c : antigravity_executable())
        executable += c == '\'' ? std::string("'\\''") : std::string(1, c);
    TerminalSpec spec;
    spec.chat = "~auth";
    spec.command = "exec " + executable + "' acp --login";
    spec.working_directory = nebula_workspace_root();
    spec.security_mode = SecurityMode::Full; // the user's own sign-in
    spec.notify = false;
    spec.one_shot = true;
    spec.rows = request.rows;
    spec.columns = request.columns;
    if (!request.term.empty())
        spec.term = request.term;
    const auto terminal = terminals::open(spec, error);
    if (!terminal)
        return nullptr;
    auto finished = std::make_shared<std::promise<json>>();
    auto run = std::make_shared<ShellRun>();
    run->id = "~" + std::to_string(terminal->serial());
    run->chat = spec.chat;
    run->terminal = terminal;
    run->result = finished->get_future();
    const bool accepted = TaskSupervisor::instance().start("antigravity-login", [terminal, finished] {
        while (terminal->running() && !g_stop.load())
            terminal->wait({}, std::chrono::milliseconds(100), std::nullopt, &g_stop);
        if (terminal->running()) {
            terminal->stop();
            terminal->wait({}, std::chrono::seconds(3), std::nullopt, nullptr);
        }
        antigravity_forget_status();
        nebula::runtime::forget_plan_windows("antigravity"); // possibly another account's
        finished->set_value({{"exit_code", terminal->exit_code().value_or(-1)}, {"status", antigravity_status().value("status", "")}});
    });
    if (!accepted) {
        terminal->stop();
        *error = "the runtime is stopping";
        return nullptr;
    }
    keep(run);
    return run;
}

} // namespace nebula::runtime
