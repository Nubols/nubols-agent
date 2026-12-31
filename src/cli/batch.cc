#include "cli/batch.hpp"
#include "agent/provider_setup.hpp"
#include "agent/subagent.hpp"
#include "cli/batch_output.hpp"
#include "config/agent_md.hpp"
#include "config/ext_commands.hpp"
#include "config/mcp.hpp"
#include "config/skills.hpp"
#include "remote/model_registry.hpp"
#include "runtime/execution/approval.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/job_budget.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_service.hpp"
#include "runtime/execution/session_notices.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/paths.hpp"
#include "tools/bash.hpp"
#include "tools/builtins.hpp"
#include "tools/terminals.hpp"
#include "util/debug_log.hpp"
#include <iomanip>

#include <chrono>
#include <deque>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace {
constexpr size_t max_prompt_bytes = 1024 * 1024;
struct Notice {
    std::string prompt, source;
};
struct BatchState {
    std::mutex mutex;
    std::deque<Notice> notices;
    std::atomic<bool> blocked{false}, failed{false};
    std::shared_ptr<BatchOutput> output;
    std::atomic<bool> denied{false};
    bool text_written = false;
    bool last_newline = false;
};
std::string read_prompt(const CliOptions& options) {
    std::string prompt = options.batch_prompt;
    if (prompt == "-") {
        prompt.clear();
        char buffer[4096];
        while (std::cin.read(buffer, sizeof(buffer)) || std::cin.gcount()) {
            prompt.append(buffer, static_cast<size_t>(std::cin.gcount()));
            if (prompt.size() > max_prompt_bytes)
                throw std::invalid_argument("batch request exceeds 1 MiB");
        }
        if (std::cin.bad())
            throw std::invalid_argument("cannot read batch request from stdin");
    }
    if (prompt.size() > max_prompt_bytes)
        throw std::invalid_argument("batch request exceeds 1 MiB");
    if (prompt.find_first_not_of(" \t\r\n") == std::string::npos)
        throw std::invalid_argument("batch request must not be empty");
    return prompt;
}
void shutdown_batch() noexcept {
    g_stop = true;
    try {
        for (const auto& run : RunRegistry::instance().snapshot())
            RunRegistry::instance().cancel(run.run_id);
        SessionManager::instance().close_all_event_buses();
        TaskSupervisor::instance().shutdown(std::chrono::seconds(3));
        shutdown_bash_processes();
    } catch (...) {
    }
    set_session_prompt_sink({});
    set_background_observer_factory({});
    set_diagnostic_sink({});
    nebula::debug::shutdown();
}
} // namespace

// Use the same runtime services as the TUI/HTTP, with a small stdout/stderr
// adapter. No terminal capture, raw mode, banner, hook watchers, or HTTP server.
static int run_batch_impl(const CliOptions& options, const std::shared_ptr<BatchOutput>& output, bool& cancelled_on_error,
                          std::shared_ptr<JobBudget>& budget) {
    std::string prompt;
    try {
        prompt = read_prompt(options);
    } catch (const std::invalid_argument& error) {
        std::cerr << "nubols: " << error.what() << "\n";
        const int code = g_stop ? 130 : 2;
        output->error(error.what(), "invalid_request");
        output->finish(code, json::object());
        return code;
    }
    nebula::runtime::configure_paths({options.workspace_root, options.nebula_dir});
    configure_model_registry((nebula::runtime::nebula_root() / "cache").string());
    if (options.debug)
        nebula::debug::initialize(nebula::runtime::nebula_root() / "nubols-debug.log");
    struct Cleanup {
        bool& cancelled_on_error;
        ~Cleanup() {
            if (std::uncaught_exceptions())
                cancelled_on_error = g_stop.load();
            shutdown_batch();
        }
    } cleanup{cancelled_on_error};
    budget = std::make_shared<JobBudget>(options.batch_timeout, options.batch_max_requests, g_stop, options.batch_max_cost);
    RunContext context;
    context.job_budget = budget;
    context.stop_flag = &g_stop;
    context.working_directory = context.workspace_root = nebula_workspace_root();
    RunContextScope job_context(std::move(context));
    auto state = std::make_shared<BatchState>();
    state->output = output;
    set_diagnostic_sink([state](const json& event) {
        std::lock_guard<std::mutex> guard(state->mutex);
        std::cerr << "nubols: " << event.value("source", "runtime") << ": " << event.value("message", "") << "\n";
        state->output->event("diagnostic", {{"diagnostic", event}});
        if (event.value("source", "").rfind("task:", 0) == 0) {
            state->failed = true;
            state->output->error(event.value("message", "Background task failed"), "background_failure");
        }
    });
    register_builtin_tools();
    load_skills();
    load_ext_commands();
    init_mcp_catalog();

    std::optional<AgentDef> agent;
    if (!options.agent_name.empty()) {
        agent = load_agent_file(options.agent_name);
        if (!agent) {
            std::cerr << "nubols: agent not found: " << options.agent_name << "\n";
            output->error("agent not found: " + options.agent_name, "invalid_agent");
            output->finish(2, budget->summary());
            return 2;
        }
    }
    const std::string chat = "batch-" + std::to_string(message_timestamp_ms()) + "-" + std::to_string(getpid());
    auto& sessions = SessionManager::instance();
    sessions.get_or_create(chat, agent);
    if (!options.security_mode.empty())
        sessions.set_security_mode(chat, *parse_security_mode(options.security_mode));
    const auto session = sessions.get_or_create(chat);
    if (!session.inherited_security || session.security_mode != SecurityMode::Default)
        save_session_security_mode(chat, session.security_mode);
    std::string cwd, error;
    if (!save_session_cwd(chat, session.cwd, cwd, error))
        throw std::runtime_error(error);
    if (agent)
        save_session_agent(chat, agent->name, "");
    output->session(chat, (nebula::runtime::nebula_root() / "chats" / (chat + ".json")).string());
    std::cerr << "Session " << (nebula::runtime::nebula_root() / "chats" / (chat + ".json")).string() << "\n";

    auto input = [state, yes = options.auto_approve](const std::string& question, const std::vector<std::string>& choices) {
        if (yes && choices == turn_approval_options())
            return 1;
        state->blocked = true;
        state->output->permission(question, choices == turn_approval_options());
        std::lock_guard<std::mutex> guard(state->mutex);
        std::cerr << "nubols: input required: " << question << "\n";
        if (choices == turn_approval_options())
            std::cerr << "nubols: use --yes to approve permission requests for this invocation\n";
        return -1;
    };
    set_background_observer_factory([input, state](const BackgroundRunInfo& info) {
        BackgroundRunObserver observer;
        observer.on_user_input = input;
        observer.on_event = [state, child = info.chat](const SessionEvent& event) {
            if (event.kind() != SessionEvent::Kind::Json)
                return;
            state->output->event("runtime_event", {{"source_session_id", child}, {"event", event.data()}});
            if (event.data().value("type", "") == "tool_result" &&
                state->output->tool_result(event.data().value("name", ""), event.data().value("result", json::object()), child))
                state->denied = true;
            if (event.data().value("type", "") != "tool_call")
                return;
            std::lock_guard<std::mutex> guard(state->mutex);
            std::cerr << "[subagent tool] " << event.data().value("name", "") << "\n";
        };
        return observer;
    });
    set_session_prompt_sink([state, chat](const std::string& target, const std::string& text, const std::string& source) {
        if (target != chat)
            return false;
        if (source.rfind("subagent:", 0) == 0) {
            const auto child = source.substr(9, source.find('#') == std::string::npos ? std::string::npos : source.find('#') - 9);
            const auto meta = load_session_meta(child);
            if (meta.status == "failed") {
                state->failed = true;
                state->output->error("Subagent " + child + ": " + meta.summary, "background_failure");
            }
        }
        std::lock_guard<std::mutex> guard(state->mutex);
        state->notices.push_back({text, source});
        return true;
    });
    RunCallbacks callbacks;
    callbacks.on_text = [state](const std::string& text) {
        std::lock_guard<std::mutex> guard(state->mutex);
        if (text.empty())
            return;
        state->output->text(text);
        state->text_written = true;
        state->last_newline = text.back() == '\n';
    };
    callbacks.on_tool_call = [state](const std::string& name, const json&) {
        std::lock_guard<std::mutex> guard(state->mutex);
        state->output->event("tool_call", {{"name", name}});
        std::cerr << "[tool] " << name << "\n";
    };
    callbacks.on_tool_result = [state](const std::string& name, const json& result) {
        if (!state->output->tool_result(name, result))
            return;
        state->denied = true;
        state->failed = true;
        std::lock_guard<std::mutex> guard(state->mutex);
        std::cerr << "nubols: " << result["error"].get<std::string>() << "\n";
    };
    callbacks.on_user_input = input;
    callbacks.on_error = [state](const std::string& error, const std::string& provider_setup) {
        const auto text = provider_setup.empty() ? error : error + " " + provider_setup_hint(provider_setup);
        state->output->error(text);
        std::lock_guard<std::mutex> guard(state->mutex);
        std::cerr << "nubols: " << text << "\n";
    };
    std::string history_revision = load_chat_snapshot(chat).revision;
    json messages = json::array({{{"role", "user"}, {"content", prompt}, {"created_at_ms", message_timestamp_ms()}}});
    int result = 0;
    while (!g_stop && !state->blocked) {
        TurnResult outcome;
        {
            RunService run(chat, "batch", "Batch task", "", std::shared_ptr<std::atomic<bool>>(&g_stop, [](auto*) {}));
            if (!run.acquire_lock_until([] {
                    return g_stop.load();
                })) {
                run.finish("cancelled");
                result = 130;
                break;
            }
            state->output->event("turn_start", {{"run_id", run.id()}});
            run.expect_history_revision(history_revision);
            auto request =
                run.prepare(messages, sessions.get_or_create(chat), &g_stop, callbacks, RunService::RequestOptions{true, true});
            request.job_budget = budget;
            outcome = run.execute(std::move(request));
            run.save(messages);
            history_revision = run.history_revision();
            run.finish(outcome, g_stop.load());
        }
        if (state->blocked) {
            result = 3;
            break;
        }
        if (!outcome.completed()) {
            result = outcome.status == TurnStatus::Cancelled ? 130 : 1;
            if (outcome.status == TurnStatus::Ended)
                std::cerr << "nubols: task ended before completion\n";
            if (outcome.status == TurnStatus::Ended)
                state->output->error("task ended before completion", "incomplete_turn");
            break;
        }
        // Delegation is part of this invocation. Wait for owned children, then
        // feed unseen completion events to the parent through RunService.
        // Background terminals the job started are part of it too: wait for
        // them, then tell the agent how they ended.
        while (!g_stop && !state->blocked && (TaskSupervisor::instance().active_count() || terminals::has_running(chat)))
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (g_stop || state->blocked)
            break;
        std::deque<Notice> notices;
        {
            std::lock_guard<std::mutex> guard(state->mutex);
            notices.swap(state->notices);
        }
        bool pending = false;
        for (const auto& notice : notices) {
            if (is_session_notice_source(notice.source)) {
                if (auto message = claim_session_notice(notice.source)) {
                    messages.push_back(std::move(*message));
                    pending = true;
                }
                continue;
            }
            if (subagent_completion_observed(messages, notice.source, notice.prompt))
                continue;
            messages.push_back({{"role", "event"}, {"source", notice.source}, {"content", notice.prompt}});
            pending = true;
        }
        if (!pending)
            break;
        if (state->text_written && !state->last_newline)
            state->output->separator();
    }
    // Stop owned children and flush their ledgers before the final summary.
    const bool cancelled = g_stop.load();
    shutdown_batch();
    if (!budget->reason().empty()) {
        result = 1;
        const auto reason = budget->reason();
        std::cerr << "nubols: batch job "
                  << (reason == "time_budget"   ? "deadline"
                      : reason == "cost_budget" ? "spend limit"
                                                : "request limit")
                  << " reached\n";
    } else if (state->blocked)
        result = 3;
    else if (cancelled)
        result = 130;
    else if (state->denied)
        result = 3;
    else if (state->failed)
        result = 1;
    if (state->text_written && !state->last_newline)
        state->output->separator();
    const auto usage = budget->summary();
    std::cerr << "Usage " << usage["tokens"] << " measured tokens · " << usage["input"] << " in · " << usage["output"] << " out · "
              << usage["cached"] << " cached\n"
              << "Requests " << usage["requests"] << " · " << usage["missing_usage_requests"] << " with unknown token usage\n";
    std::cerr << "Cost ";
    if (usage["priced_requests"].get<long long>())
        std::cerr << "$" << std::fixed << std::setprecision(6) << usage["estimated_api_cost"].get<double>() << " estimated API cost";
    else if (usage["subscription_requests"].get<long long>() && !usage["unknown_pricing_requests"].get<long long>())
        std::cerr << "Subscription usage (tokens only)";
    else
        std::cerr << "Unknown";
    std::cerr << " · " << usage["priced_requests"] << " priced · " << usage["unknown_pricing_requests"] << " unknown pricing · "
              << usage["subscription_requests"] << " subscription requests (tokens only)\n";
    if (!output->finish(result, usage, budget->reason())) {
        std::cerr << "nubols: cannot write batch output\n";
        return 1;
    }
    return result;
}

int run_batch(const CliOptions& options) {
    auto output = std::make_shared<BatchOutput>(options.batch_output);
    bool cancelled_on_error = false;
    std::shared_ptr<JobBudget> budget;
    try {
        return run_batch_impl(options, output, cancelled_on_error, budget);
    } catch (const std::exception& error) {
        std::cerr << "nubols: " << error.what() << "\n";
        output->error(error.what(), "runtime_failure");
        const int code = cancelled_on_error && (!budget || budget->reason().empty()) ? 130 : 1;
        output->finish(code, budget ? budget->summary() : json::object(),
                       budget && !budget->reason().empty() ? budget->reason() : "runtime_failure");
        return code;
    }
}
