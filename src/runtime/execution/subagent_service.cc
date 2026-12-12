#include "agent/subagent.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/event_callbacks.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/execution/run_service.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include <sstream>

namespace {
void persist_subagent_completion(const std::string& child, bool completed, bool cancelled, const std::string& error,
                                 const std::string& error_code = "") {
    bool completed_transition = false;
    const auto meta = update_session_meta(child, [&](SessionMeta& current) {
        if (current.kind != "subagent" || current.terminal)
            return;
        finish_subagent_meta(current, completed, cancelled, error, error_code);
        completed_transition = true;
    });
    if (!meta || !completed_transition)
        return;
    SessionManager::instance().set_meta(child, *meta);
    if (!meta->parent_chat.empty() && !g_stop.load())
        notify_subagent_parent(child, *meta);
}
} // namespace

void RunService::start_subagent(const std::string& child, const std::string& message) {
    const auto* context = current_run_context();
    auto budget = context ? context->job_budget : nullptr;
    TaskSupervisor::instance().start("subagent:" + child, [child, budget, message]() {
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        RunService run(child, "subagent", "Subagent task", "", cancel);
        if (!run.acquire_lock_until([] {
                return g_stop.load();
            })) {
            // No session lock: leave persisted state untouched. The run is
            // cancelled and the session remains available for restart recovery.
            run.finish("cancelled");
            return;
        }
        if (cancel->load() || g_stop.load()) {
            persist_subagent_completion(child, false, true, "");
            run.finish("cancelled");
            return;
        }
        Session session = run.session();
        json messages = run.load_history();
        if (!message.empty())
            messages.push_back({{"role", "user"}, {"content", message}, {"created_at_ms", message_timestamp_ms()}});
        auto bus = SessionManager::instance().event_bus(child);
        bus->push({{"type", "background_start"},
                   {"source", "subagent"},
                   {"label", "Subagent task"},
                   {"run_id", run.id()},
                   {"history_size", messages.size()}});
        auto observer = observe_background_run({child, "subagent", "", "", nullptr, bus});
        RunCallbacks cbs = make_live_run_callbacks(bus, observer.on_event);
        cbs.on_user_input = observer.on_user_input;

        TurnRequest request = run.prepare(messages, session, cancel.get(), std::move(cbs));
        request.job_budget = budget;
        const TurnResult outcome = run.execute(std::move(request));
        bool ok = outcome.completed();

        run.save(messages);
        bus->push({{"type", "background_end"}, {"source", "subagent"}});
        bus->complete_turn();
        if (observer.on_complete)
            observer.on_complete();
        persist_subagent_completion(child, ok, cancel->load() || outcome.status == TurnStatus::Cancelled, outcome.error,
                                    outcome.error_code);
        run.finish(outcome, cancel->load());
    });
}

RunService::SubagentReport RunService::report_subagent(const std::string& child, const std::string& parent, const std::string& purpose,
                                                       const json& child_messages, ProviderSourceFactory source) {
    auto sess = SessionManager::instance().get(child);
    if (!sess)
        return {{TurnStatus::Failed, "missing_session", "Subagent session is unavailable."}, {}};
    SubagentReport result;
    std::ostringstream transcript;
    for (size_t i = 0; i < child_messages.size(); ++i) {
        const json& msg = child_messages[i];
        transcript << "[" << i << "] " << msg.value("role", "");
        if (msg.contains("name"))
            transcript << " " << msg.value("name", "");
        transcript << ": ";
        if (msg.contains("content") && msg["content"].is_string())
            transcript << msg["content"].get<std::string>();
        else if (msg.contains("result"))
            transcript << msg["result"].dump();
        else if (msg.contains("args"))
            transcript << msg["args"].dump();
        transcript << "\n\n";
    }

    json report_messages = json::array({{{"role", "user"},
                                         {"content", "Write the final report from this subagent to its parent chat.\n"
                                                     "Parent chat: " +
                                                         parent +
                                                         "\n"
                                                         "Subagent: " +
                                                         child +
                                                         "\n"
                                                         "Purpose: " +
                                                         purpose +
                                                         "\n\n"
                                                         "The report must be concise and operational. Include: Findings, "
                                                         "Files/commands/tools used, Recommendations, TODOs, Open questions, "
                                                         "and Confidence/Caveats. Do not include hidden reasoning.\n\n"
                                                         "Subagent transcript:\n" +
                                                         transcript.str()}}});

    RunCallbacks cbs;
    cbs.on_text = [&](const std::string& text) {
        result.text += text;
    };
    cbs.on_thinking = [](const std::string&) {};
    cbs.on_tool_call = [](const std::string&, const json&) {};
    cbs.on_tool_result = [](const std::string&, const json&) {};
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    RunService run(child, "report", "Subagent report", "", cancel);
    // The command caller holds the child lock. Report generation returns data,
    // without acquiring another lock or saving report-only scratch history.
    auto request = run.prepare(report_messages, *sess, cancel.get(), std::move(cbs), RequestOptions{false, false});
    request.system_prompt = "You write concise parent-facing reports from isolated subagent work.";
    request.usage_purpose = "subagent_report";
    request.use_session_overrides = false;
    request.update_context_usage = false;
    request.use_compaction = false;
    request.source_factory = std::move(source);
    result.outcome = run.execute(std::move(request));
    run.finish(result.outcome);
    return result;
}

RunService::SubagentReport RunService::report_to_parent(const std::string& child, const std::string& note,
                                                        const json& child_messages) {
    const auto meta = load_session_meta(child);
    if (meta.kind != "subagent" || meta.parent_chat.empty())
        return {{TurnStatus::Failed, "not_a_subagent", "Current chat is not a subagent."}, {}};
    auto result =
        report_subagent(child, meta.parent_chat, meta.purpose + (note.empty() ? "" : "\nExtra report note: " + note), child_messages);
    if (!result.outcome.completed() || result.text.empty())
        return result;
    update_chat(meta.parent_chat, [&](json& parent_messages) {
        parent_messages.push_back({{"role", "assistant"}, {"content", "[subagent report: " + child + "]\n\n" + result.text}});
    });
    const auto updated = update_session_meta(child, [&](SessionMeta& current) {
        current.status = "done";
        current.summary = result.text;
        current.terminal = true;
    });
    if (updated)
        SessionManager::instance().set_meta(child, *updated);
    return result;
}
