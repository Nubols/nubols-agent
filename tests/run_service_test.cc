#include "config/config.hpp"
#include "runtime/execution/job_budget.hpp"
#include "runtime/execution/run_service.hpp"
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <thread>
using namespace std::chrono_literals;
static void require(bool value, const char* message) {
    if (!value) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}
class Answer : public EventSource {
    int step = 0;

public:
    std::optional<Event> next() override {
        if (step++ == 0)
            return Event::text_event("saved response");
        if (step == 2)
            return Event::done_event();
        return std::nullopt;
    }
};
class ReportAnswer : public EventSource {
    int step = 0;

public:
    std::optional<Event> next() override {
        switch (step++) {
        case 0:
            return Event::thinking_event("private reasoning");
        case 1:
            return Event::text_event("parent-facing report");
        case 2:
            return Event::usage_event({{"prompt_tokens", 10}, {"completion_tokens", 3}});
        case 3:
            return Event::done_event();
        default:
            return std::nullopt;
        }
    }
};
int main() {
    char path[] = "/tmp/nubols-run-service-XXXXXX";
    char* dir = mkdtemp(path);
    require(dir, "temporary home");
    setenv("HOME", dir, 1);
    const auto original = std::filesystem::current_path();
    std::filesystem::current_path(dir);
    const auto mutex = chat_mutex("queued");
    std::unique_lock<std::mutex> foreground(*mutex);
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    std::promise<std::string> registered;
    auto worker = std::async(std::launch::async, [&] {
        RunService run("queued", "http", "User message", "", cancel);
        registered.set_value(run.id());
        run.acquire_lock(mutex);
        require(cancel->load(), "queued cancellation arrives before acquiring session");
        run.finish(TurnResult{TurnStatus::Cancelled});
    });
    const auto id = registered.get_future().get();
    require(RunRegistry::instance().cancel(id), "run is cancellable while waiting for chat lock");
    require(worker.wait_for(10ms) == std::future_status::timeout, "service respects captured mutex");
    foreground.unlock();
    worker.get();
    // A queued background worker must stop while the foreground lock is STILL
    // held, rather than depending on the foreground owner to finish shutdown.
    foreground.lock();
    std::atomic<bool> stopping{false};
    auto queued = std::async(std::launch::async, [&] {
        RunService run("queued", "subagent", "Queued shutdown");
        const bool acquired = run.acquire_lock_until(
            [&] {
                return stopping.load();
            },
            mutex);
        require(!acquired, "shutdown does not enter locked session");
        run.finish("cancelled");
    });
    require(queued.wait_for(30ms) == std::future_status::timeout, "worker queued behind foreground");
    stopping = true;
    require(queued.wait_for(200ms) == std::future_status::ready, "queued shutdown is bounded with lock held");
    queued.get();
    auto cancelled_lock = ChatLock(mutex, [&] {
        return stopping.load();
    });
    require(!cancelled_lock.owns_lock(), "hook lock rejects shutdown before waiting");
    foreground.unlock();

    require(RunRegistry::instance().snapshot().empty(), "completed run registration is removed");
    {
        ChatLock lock("borrowed");
        Session session = RunService::acquire_session("borrowed");
        RunService run("borrowed", "tui", "User message");
        // Preparing/executing against a borrowed lock must not reacquire it.
        json history = run.load_history();
        history.push_back({{"role", "user"}, {"content", "test"}});
        RunService::RequestOptions options;
        options.checkpoints = true;
        options.snapshot_defaults = false;
        auto request = run.prepare(history, session, nullptr, {}, options);
        require(request.system_prompt.empty() && request.tools_json.empty(), "TUI skips unused fallback snapshots");
        request.use_compaction = false;
        request.source_factory = [](const std::string&, const std::string&, const json&, std::atomic<bool>*) {
            return std::make_unique<Answer>();
        };
        auto outcome = run.execute(std::move(request));
        require(outcome.completed(), "borrowed session executes");
        require(load_chat("borrowed") == durable_chat_messages(history), "step checkpoint persists final assistant response");
        run.finish(outcome);
    }
    {
        RunService run("adopted", "hook", "Event");
        run.adopt_lock(ChatLock("adopted"));
        auto mutex2 = chat_mutex("adopted");
        auto blocked = std::async(std::launch::async, [&] {
            bool acquired = mutex2->try_lock();
            if (acquired)
                mutex2->unlock();
            return acquired;
        });
        require(!blocked.get(), "adopted lock remains held");
        Session session = run.session();
        session.selected_skills = std::vector<std::string>{};
        session.selected_mcps = std::vector<std::string>{"example"};
        json history = run.load_history();
        history.push_back({{"role", "event"}, {"content", "hook"}});
        auto request = run.prepare(history, session, nullptr, {});
        require(bool(request.checkpoint), "captured background history uses revision-aware checkpoints");
        run.save_initial_state(session, history);
        require(load_chat("adopted") == history, "hook history saved");
        bool initialization_rejected = false;
        try {
            run.save_initial_state(session, history);
        } catch (const std::logic_error&) {
            initialization_rejected = true;
        }
        require(initialization_rejected, "initialization cannot overwrite an established settings snapshot");
        auto filters = load_session_filters("adopted");
        require(filters.contains("skills") && filters["skills"].empty() && filters.at("mcps") == json(*session.selected_mcps),
                "explicit empty filters and selected MCPs survive shared persistence");
        Session wrong = session;
        wrong.chat_name = "other";
        bool rejected = false;
        try {
            (void)run.prepare(history, wrong, nullptr, {});
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        require(rejected, "service rejects mismatched chat snapshot");
        run.finish(TurnResult{TurnStatus::Failed});
    }
    {
        const json history = load_chat("borrowed");
        save_session_usage("borrowed", {{"prompt_tokens", 123}, {"completion_tokens", 2}}, history.size());
        const json before = load_session_usage("borrowed");
        ChatLock caller_lock("borrowed");
        bool called = false;
        auto report = RunService::report_subagent(
            "borrowed", "parent", "inspect code", history,
            [&](const std::string&, const std::string&, const json& request, std::atomic<bool>*) {
                called = true;
                const auto* context = current_run_context();
                require(context && context->usage_purpose == "subagent_report" && !context->update_context_usage &&
                            !context->use_compaction,
                        "report retains separate accounting and no context/compaction side effects");
                require(request.value("tools", json::array()).empty(), "report has no tools");
                const auto wire = request.dump();
                require(wire.find("parent-facing reports") != std::string::npos && wire.find("inspect code") != std::string::npos &&
                            wire.find("saved response") != std::string::npos,
                        "provider gets report-only system prompt, purpose and child transcript");
                require(!context->run_id.empty(), "report uses registered runtime lifecycle");
                return std::make_unique<ReportAnswer>();
            });
        require(called && report.outcome.completed() && report.text == "parent-facing report",
                "report returns visible text without hidden reasoning");
        const auto after = load_session_usage("borrowed");
        require(load_chat("borrowed") == history && after.at("usage") == before.at("usage") &&
                    after.at("message_count") == before.at("message_count"),
                "report scratch messages and usage do not overwrite child history/context");
        require(after.at("cumulative_usage").at("requests").get<int>() ==
                        before.at("cumulative_usage").at("requests").get<int>() + 1 &&
                    session_request_log("borrowed").back().at("purpose") == "subagent_report",
                "report still records its request and separate cumulative usage");
    }
    {
        std::atomic<bool> stop{false};
        auto budget = std::make_shared<JobBudget>(10, 1, stop);
        RunContext context;
        context.job_budget = budget;
        RunContextScope scope(std::move(context));
        int calls = 0;
        auto source = [&](const std::string&, const std::string&, const json&, std::atomic<bool>*) {
            ++calls;
            return std::make_unique<ReportAnswer>();
        };
        auto first = RunService::report_subagent("borrowed", "parent", "report", json::array(), source);
        require(first.outcome.completed() && calls == 1, "subagent reports inherit the job budget");
        auto second = RunService::report_subagent("borrowed", "parent", "report", json::array(), source);
        require(!second.outcome.completed() && calls == 1 && budget->reason() == "request_budget",
                "reports cannot exceed the shared budget");
        const auto usage = budget->summary();
        require(usage["requests"] == 1 && usage["tokens"] == 13 && usage["missing_usage_requests"] == 0,
                "report usage counts exactly once, denied requests are not billed");
    }
    {
        const auto previous = load_config();
        save_config({{"auto_summarize", true}, {"context_limit", 12000}, {"max_tokens", 2048}});
        std::atomic<bool> stop{false};
        auto budget = std::make_shared<JobBudget>(10, 1, stop);
        RunService run("compact-budget", "batch", "Compaction budget");
        run.acquire_lock();
        auto session = run.session();
        json history = json::array({{{"role", "user"}, {"content", std::string(120000, 'a')}},
                                    {{"role", "assistant"}, {"content", "ack"}},
                                    {{"role", "user"}, {"content", "next"}},
                                    {{"role", "assistant"}, {"content", "ack"}},
                                    {{"role", "user"}, {"content", "continue"}}});
        auto request = run.prepare(history, session, &stop, {});
        request.job_budget = budget;
        request.use_session_overrides = false;
        int calls = 0;
        request.source_factory = [&](const std::string&, const std::string&, const json&, std::atomic<bool>*) {
            ++calls;
            return std::make_unique<ReportAnswer>();
        };
        const auto result = run.execute(std::move(request));
        require(!result.completed() && calls == 1 && budget->reason() == "request_budget",
                "compaction fragments consume the shared cap before the main request");
        require(budget->summary()["requests"] == 1 && budget->summary()["tokens"] == 13,
                "compaction measured tokens included exactly once");
        run.finish(result);
        save_config(previous);
    }

    {
        RunService run("versioned-history", "http", "Versioned checkpoints");
        run.acquire_lock();
        auto history = run.load_history();
        history.push_back({{"role", "user"}, {"content", "Initial"}});
        std::atomic<bool> stop{false};
        auto request = run.prepare(history, run.session(), &stop, {});
        request.use_session_overrides = false;
        request.source_factory = [](const std::string&, const std::string&, const json&, std::atomic<bool>*) {
            return std::make_unique<Answer>();
        };
        const auto result = run.execute(std::move(request));
        require(result.completed(), "versioned turn completes");
        run.save(history); // Checkpoints must advance the retained revision.
        {
            RunService next("versioned-history", "batch", "Next delegation round");
            next.expect_history_revision(run.history_revision());
            history.push_back({{"role", "user"}, {"content", "Next round"}});
            next.save(history);
            require(next.history_revision() == load_chat_snapshot("versioned-history").revision,
                    "next run retains the updated checkpoint revision");
            run.expect_history_revision(next.history_revision());
            next.finish("done");
        }
        auto peer = load_chat_snapshot("versioned-history");
        peer.messages.push_back({{"role", "user"}, {"content", "Concurrent"}});
        save_chat_snapshot("versioned-history", peer.messages, peer.revision);
        bool conflict = false;
        try {
            run.save(history);
        } catch (const ChatHistoryConflict&) {
            conflict = true;
        }
        require(conflict, "runtime save rejects a concurrent peer update");
        require(load_chat("versioned-history").back()["content"] == "Concurrent", "runtime conflict retains peer history");
        run.finish(result);
    }
    {
        RunService run("unversioned", "test", "Missing revision");
        bool rejected = false;
        try {
            run.save(json::array());
        } catch (const std::logic_error&) {
            rejected = true;
        }
        require(rejected && !chat_exists("unversioned"), "unversioned runtime saves cannot bypass stale-write protection");
        auto history = json::array();
        rejected = false;
        try {
            (void)run.prepare(history, run.session(), nullptr, {}, RunService::RequestOptions{true, false});
        } catch (const std::logic_error&) {
            rejected = true;
        }
        require(rejected, "persistent checkpoints require a revision before execution");
        run.finish("done");
    }
    const auto missing_report = RunService::report_subagent("absent", "parent", "", json::array());
    require(missing_report.outcome.error_code == "missing_session" && missing_report.text.empty(),
            "missing report session returns data without creating a session");
    require(RunRegistry::instance().snapshot().empty(), "owned and borrowed lifecycles leave no live runs");
    std::filesystem::current_path(original);
    std::filesystem::remove_all(dir);
    std::cout << "PASS: queued cancellation, captured/adopted/borrowed locks, checkpoints and session persistence\n";
}
