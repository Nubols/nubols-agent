#include "agent/runner.hpp"
#include "config/config.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/commands.hpp"
#include "runtime/paths.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"
#include <filesystem>
#include <fstream>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

void register_edit_file_tool();

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

class VectorSource : public EventSource {
public:
    explicit VectorSource(std::vector<Event> events)
        : events_(std::move(events)) {}

    std::optional<Event> next() override {
        if (cursor_ >= events_.size())
            return std::nullopt;
        return events_[cursor_++];
    }

private:
    std::vector<Event> events_;
    std::size_t cursor_ = 0;
};

RunCallbacks buffered_callbacks(std::string& text, int& tool_calls, int& tool_results) {
    RunCallbacks callbacks;
    callbacks.on_text = [&text](const std::string& chunk) {
        text += chunk;
    };
    callbacks.on_thinking = [](const std::string&) {};
    callbacks.on_tool_call = [&tool_calls](const std::string&, const json&) {
        ++tool_calls;
    };
    callbacks.on_tool_result = [&tool_results](const std::string&, const json&) {
        ++tool_results;
    };
    return callbacks;
}

} // namespace

int main() {
    {
        // Never read or write the developer's own ~/.nubols (its config can
        // hide thinking, for example).
        char isolated[] = "/tmp/nubols-agent-loop-XXXXXX";
        const char* home = mkdtemp(isolated);
        require(home != nullptr, "create an isolated home");
        setenv("HOME", home, 1);
        unsetenv("NUBOLS_DIR");
        nebula::runtime::configure_paths({home, std::string(home) + "/.nubols"});
    }
    std::atomic<int> executions{0};
    register_tool({"loop_probe", "Test the request/tool/request loop", {{"type", "object"}}, [&executions](const json& args) {
                       ++executions;
                       return json{{"echo", args.value("value", 0)}, {"log_path", "/tmp/probe-" + std::to_string(executions.load())}};
                   }});

    json messages = json::array({{{"role", "user"}, {"content", "run tool"}}});
    std::vector<json> requests;
    int source_calls = 0;
    ProviderSourceFactory factory = [&source_calls, &requests](const std::string&, const std::string&, const json& request,
                                                               std::atomic<bool>*) -> std::unique_ptr<EventSource> {
        requests.push_back(request);
        ++source_calls;
        if (source_calls == 1) {
            Event state;
            state.type = EventType::ResponsesReasoning;
            state.protocol_data = {{"type", "reasoning"}, {"summary", json::array()}, {"encrypted_content", "opaque-runner-state"}};
            return std::make_unique<VectorSource>(std::vector<Event>{
                state, Event::thinking_event("**Inspecting the tool request**"), Event::thinking_event("**Preparing the tool call**"),
                Event::tool_event("loop_probe", {{"value", 7}}, "call-1", "item-1"),
                Event::usage_event({{"prompt_tokens", 3}, {"completion_tokens", 1}}), Event::done_event()});
        }
        return std::make_unique<VectorSource>(std::vector<Event>{
            Event::text_event("finished"), Event::usage_event({{"prompt_tokens", 5}, {"completion_tokens", 2}}), Event::done_event()});
    };

    std::string streamed_text;
    // Thinking is hidden unless /config turns that off.
    update_config([](json& config) {
        config["hide_thinking"] = false;
    });
    std::string streamed_thinking;
    int thinking_chunks = 0;
    int tool_calls = 0;
    int tool_results = 0;
    std::atomic<bool> stop{false};
    TurnRequest request(messages);
    request.stop_flag = &stop;
    request.callbacks = buffered_callbacks(streamed_text, tool_calls, tool_results);
    request.callbacks.on_thinking = [&streamed_thinking, &thinking_chunks](const std::string& chunk) {
        streamed_thinking += chunk;
        ++thinking_chunks;
    };
    request.use_compaction = false;
    request.source_factory = factory;

    TurnResult result = run_turn(std::move(request));
    require(result.status == TurnStatus::Completed, "tool loop completes normally");
    require(source_calls == 2, "tool result triggers a second provider request");
    require(executions.load() == 1, "tool executes exactly once");
    require(tool_calls == 1 && tool_results == 1, "tool callbacks bracket the execution");
    require(streamed_text == "finished", "final assistant text is streamed");
    require(streamed_thinking == "**Inspecting the tool request****Preparing the tool call**",
            "thinking remains available to live presentation callbacks");
    require(thinking_chunks == 2, "complete reasoning headers are streamed and line-separated");
    require(requests.size() == 2, "both provider requests are observable");
    require(requests[1]["messages"].size() == 3, "second request includes user, tool-use, and tool-result messages");
    require(requests[1]["messages"][1]["responses_state"]["items"][0]["encrypted_content"] == "opaque-runner-state" &&
                durable_chat_messages(messages)[1].contains("responses_state"),
            "runner retains encrypted continuation through tool execution and durable history");
    require(messages.size() == 4 && messages.back().value("role", "") == "assistant",
            "completed loop appends the final assistant message");
    for (const auto& message : messages)
        require(message.value("role", "") != "thinking", "thinking is never appended to durable turn history");
    for (const auto& provider_request : requests)
        for (const auto& message : provider_request["messages"])
            require(message.value("role", "") != "thinking", "thinking is never sent back to the provider");

    // Checkpoints bracket side effects, and budgets terminate tool loops.
    for (const std::string kind : {"requests", "tokens", "repeated"}) {
        json history = json::array({{{"role", "user"}, {"content", "loop"}}});
        int calls = 0;
        std::vector<json> checkpoints;
        TurnRequest bounded(history);
        bounded.max_requests = kind == "requests" ? 1 : 20;
        bounded.max_total_tokens = kind == "tokens" ? 1 : 0;
        bounded.max_repeated_results = kind == "repeated" ? 2 : 0;
        bounded.checkpoint = [&](const json& state) {
            checkpoints.push_back(state);
        };
        bounded.source_factory = [&](const std::string&, const std::string&, const json&, std::atomic<bool>*) {
            ++calls;
            return std::make_unique<VectorSource>(
                std::vector<Event>{Event::tool_event("loop_probe", {{"value", 7}}, "bounded-" + std::to_string(calls)),
                                   Event::usage_event({{"prompt_tokens", 3}, {"completion_tokens", 1}})});
        };
        const auto outcome = run_turn(std::move(bounded));
        require(outcome.status == TurnStatus::Failed, "budgets stop runaway turns");
        require(outcome.error_code == (kind == "requests" ? "request_budget"
                                       : kind == "tokens" ? "token_budget"
                                                          : "no_progress"),
                "budget reason is structured");
        require(calls == (kind == "repeated" ? 2 : 1), "no extra model request after budget exhaustion");
        const json& saved = checkpoints.back();
        require(checkpoints.front().size() == 1 && saved.size() >= 2 && saved[saved.size() - 2].value("role", "") == "tool_result",
                "user input and tool results are checkpointed");
        require(saved.back().value("role", "") == "event" && saved.back().value("event", "") == "run_error" &&
                    saved.back().value("error_code", "") == outcome.error_code,
                "the budget stop is saved as the run's error");
    }

    {
        // The call before the repeat pause carries a note in its result.
        json history = json::array({{{"role", "user"}, {"content", "loop"}}});
        TurnRequest repeat(history);
        repeat.max_requests = 0;
        repeat.max_total_tokens = 0;
        repeat.max_repeated_results = 3;
        std::vector<bool> noted;
        repeat.source_factory = [&](const std::string&, const std::string&, const json& request, std::atomic<bool>*) {
            noted.push_back(request["messages"].dump().find("One more identical result pauses the run") != std::string::npos);
            return std::make_unique<VectorSource>(
                std::vector<Event>{Event::tool_event("loop_probe", {{"value", 1}}, "same-" + std::to_string(noted.size()))});
        };
        const auto outcome = run_turn(std::move(repeat));
        require(outcome.error_code == "no_progress", "identical results still pause the run");
        require(noted == std::vector<bool>({false, false, true}), "the request before the pause carries the repeat note");
    }

    {
        // A run near its budget gets one model-only note to save work and report.
        json history = json::array({{{"role", "user"}, {"content", "loop"}}});
        std::vector<int> warned;
        json last_checkpoint;
        TurnRequest near(history);
        near.max_requests = 5;
        near.max_total_tokens = 0;
        near.checkpoint = [&](const json& state) {
            last_checkpoint = state;
        };
        int calls = 0;
        bool limits_shown = false;
        near.source_factory = [&](const std::string&, const std::string&, const json& request, std::atomic<bool>*) {
            ++calls;
            if (calls == 1)
                limits_shown = request["messages"].front().dump().find("This run has limits: 5 model requests") != std::string::npos;
            if (request["messages"].dump().find("will pause at the limit") != std::string::npos)
                warned.push_back(calls);
            return std::make_unique<VectorSource>(
                std::vector<Event>{Event::tool_event("loop_probe", {{"value", calls}}, "near-" + std::to_string(calls))});
        };
        const auto outcome = run_turn(std::move(near));
        require(outcome.error_code == "request_budget" && calls == 5, "the near-limit run still stops at its budget");
        require(warned == std::vector<int>{5}, "the limit note is sent once, at 80% of the budget");
        require(last_checkpoint.dump().find("will pause at the limit") == std::string::npos, "the limit note is never stored");
        require(limits_shown, "the first request shows the run's limits with the user's message");
        require(last_checkpoint.front().value("harness", "").find("This run has limits:") != std::string::npos &&
                    last_checkpoint.front().value("content", "") == "loop",
                "the limits are stored as a harness note, leaving the user's text as written");
    }

    {
        const auto chat = new_transient_chat_id();
        SessionManager::instance().get_or_create(chat);
        SessionManager::instance().update(chat, [](Session& session) {
            session.auto_compact = false;
        });
        auto exercise = [&](bool enabled) {
            SessionManager::instance().update(chat, [&](Session& session) {
                if (enabled) {
                    session.token_budget_enabled = true;
                    session.token_budget_tokens = 50000;
                }
            });
            json history = json::array({{{"role", "user"}, {"content", "budget test"}}});
            TurnRequest request(history);
            request.session_name = chat;
            request.checkpoint = [](const json&) {};
            int calls = 0;
            request.source_factory = [&](const auto&, const auto&, const auto&, auto*) {
                ++calls;
                return std::make_unique<VectorSource>(
                    calls == 1 ? std::vector<Event>{Event::tool_event("loop_probe", {{"value", 91}}, "budget-probe"),
                                                    Event::usage_event({{"prompt_tokens", 2000000}, {"completion_tokens", 1}})}
                               : std::vector<Event>{Event::text_event("Finished"), Event::done_event()});
            };
            const auto outcome = run_turn(std::move(request));
            require(enabled ? outcome.error_code == "token_budget" && calls == 1 : outcome.completed() && calls == 2,
                    "default has no token stop; enabling the per-session budget stops before another request");
        };
        exercise(false);
        exercise(true);
        SessionManager::instance().remove(chat);
        discard_transient_session_state(chat);
    }

    {
        // After a step that ran tools, the model gets a stored status line.
        const auto chat = new_transient_chat_id();
        SessionManager::instance().get_or_create(chat);
        json history = json::array({{{"role", "user"}, {"content", "status test"}}});
        json saved;
        TurnRequest request(history);
        request.session_name = chat;
        request.checkpoint = [&](const json& state) {
            saved = state;
        };
        std::string second_request;
        int calls = 0;
        request.source_factory = [&](const auto&, const auto&, const json& body, auto*) {
            ++calls;
            if (calls == 2)
                second_request = body["messages"].dump();
            return std::make_unique<VectorSource>(
                calls == 1 ? std::vector<Event>{Event::tool_event("loop_probe", {{"value", 5}}, "status-probe"),
                                                Event::usage_event(
                                                    {{"input_tokens", 1200}, {"cache_read_input_tokens", 800}, {"output_tokens", 40}})}
                           : std::vector<Event>{Event::text_event("Done"), Event::done_event()});
        };
        const auto outcome = run_turn(std::move(request));
        require(outcome.completed() && calls == 2, "the status run completes");
        require(second_request.find("[status] step 1 | context 2,000 tokens") != std::string::npos &&
                    second_request.find("this run 2,000 in (800 cached), 40 out") != std::string::npos &&
                    second_request.find("elapsed") != std::string::npos,
                "the request after a tool step carries the status line");
        bool stored = false;
        for (const auto& message : saved)
            stored = stored || (message.value("event", "") == "status" && message.value("silent", false));
        require(stored, "the status line is stored as a silent event");
        SessionManager::instance().remove(chat);
        discard_transient_session_state(chat);
    }

    json timed_history = json::array();
    TurnRequest timed(timed_history);
    timed.max_seconds = 1;
    timed.source_factory = [](const std::string&, const std::string&, const json&, std::atomic<bool>* cancelled) {
        while (!cancelled->load())
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return std::make_unique<VectorSource>(std::vector<Event>{});
    };
    require(run_turn(std::move(timed)).error_code == "time_budget",
            "deadline interrupts a pending provider request and returns a failure");

    json retry_messages = json::array({{{"role", "user"}, {"content", "retry"}}});
    int retry_source_calls = 0;
    std::string retry_text;
    int retry_tool_calls = 0;
    int retry_tool_results = 0;
    int retry_notice = 0;
    TurnRequest retry_request(retry_messages);
    retry_request.stop_flag = &stop;
    retry_request.callbacks = buffered_callbacks(retry_text, retry_tool_calls, retry_tool_results);
    retry_request.callbacks.on_retry = [&](int attempt, int total, const std::string& error) {
        require(attempt == 2 && total == 4 && !error.empty(), "retry notice describes the next bounded attempt");
        ++retry_notice;
    };
    retry_request.use_compaction = false;
    retry_request.source_factory = [&retry_source_calls](const std::string&, const std::string&, const json&,
                                                         std::atomic<bool>*) -> std::unique_ptr<EventSource> {
        ++retry_source_calls;
        if (retry_source_calls == 1) {
            return std::make_unique<VectorSource>(std::vector<Event>{Event::error_event("curl: Couldn't resolve host name")});
        }
        return std::make_unique<VectorSource>(std::vector<Event>{Event::text_event("recovered"), Event::done_event()});
    };
    TurnResult retry_result = run_turn(std::move(retry_request));
    require(retry_result.status == TurnStatus::Completed, "transient provider failure recovers within the same turn");
    require(retry_notice == 1, "transient failures notify the presentation layer");
    require(retry_source_calls == 2, "clean provider transport failure retries the request once");
    require(retry_text == "recovered", "recovered request hides the transient transport error");

    json exhausted_messages = json::array({{{"role", "user"}, {"content", "retry"}}});
    int exhausted_source_calls = 0;
    std::string exhausted_text;
    int exhausted_tool_calls = 0;
    int exhausted_tool_results = 0;
    TurnRequest exhausted_request(exhausted_messages);
    exhausted_request.stop_flag = &stop;
    exhausted_request.callbacks = buffered_callbacks(exhausted_text, exhausted_tool_calls, exhausted_tool_results);
    exhausted_request.use_compaction = false;
    exhausted_request.source_factory = [&exhausted_source_calls](const std::string&, const std::string&, const json&,
                                                                 std::atomic<bool>*) -> std::unique_ptr<EventSource> {
        ++exhausted_source_calls;
        return std::make_unique<VectorSource>(std::vector<Event>{Event::error_event("curl: Couldn't resolve host name")});
    };
    TurnResult exhausted_result = run_turn(std::move(exhausted_request));
    require(exhausted_result.status == TurnStatus::Failed && exhausted_result.error_code == "provider_error",
            "exhausted provider retries end the turn cleanly");
    require(exhausted_source_calls == 4, "provider transport retry count is bounded");
    require(exhausted_text == "[error] curl: Couldn't resolve host name\n", "exhausted retries surface one final provider error");

    json rate_limited_messages = json::array({{{"role", "user"}, {"content", "rate limited"}}});
    int rate_limited_calls = 0;
    std::string rate_limited_text;
    int rate_limited_tool_calls = 0;
    int rate_limited_tool_results = 0;
    TurnRequest rate_limited_request(rate_limited_messages);
    rate_limited_request.stop_flag = &stop;
    rate_limited_request.callbacks = buffered_callbacks(rate_limited_text, rate_limited_tool_calls, rate_limited_tool_results);
    rate_limited_request.use_compaction = false;
    rate_limited_request.source_factory = [&rate_limited_calls](const std::string&, const std::string&, const json&,
                                                                std::atomic<bool>*) -> std::unique_ptr<EventSource> {
        ++rate_limited_calls;
        if (rate_limited_calls == 1) {
            return std::make_unique<VectorSource>(std::vector<Event>{Event::error_event("provider busy", true, 1, 429)});
        }
        return std::make_unique<VectorSource>(std::vector<Event>{Event::text_event("available"), Event::done_event()});
    };
    TurnResult rate_limited_result = run_turn(std::move(rate_limited_request));
    require(rate_limited_result.status == TurnStatus::Completed, "typed transient provider errors recover");
    require(rate_limited_calls == 2 && rate_limited_text == "available",
            "typed retry metadata is honored without exposing the transient error");

    for (const std::string code : {"usage_limit_reached", "insufficient_quota", "billing_hard_limit_reached"}) {
        json quota_messages = json::array({{{"role", "user"}, {"content", "quota"}}});
        int attempts = 0;
        TurnRequest quota_request(quota_messages);
        quota_request.stop_flag = &stop;
        quota_request.use_compaction = false;
        quota_request.source_factory = [&](const std::string&, const std::string&, const json&,
                                           std::atomic<bool>*) -> std::unique_ptr<EventSource> {
            ++attempts;
            return std::make_unique<VectorSource>(
                std::vector<Event>{Event::error_event("HTTP 429: {\"error\":{\"type\":\"" + code + "\"}}", true, 1, 429)});
        };
        require(run_turn(std::move(quota_request)).status == TurnStatus::Failed && attempts == 1,
                "exhausted account quota must not retry, even with transient metadata");
    }

    json empty_messages = json::array({{{"role", "user"}, {"content", "empty response"}}});
    int empty_calls = 0;
    std::string empty_text;
    int empty_tool_calls = 0;
    int empty_tool_results = 0;
    TurnRequest empty_request(empty_messages);
    empty_request.stop_flag = &stop;
    empty_request.callbacks = buffered_callbacks(empty_text, empty_tool_calls, empty_tool_results);
    empty_request.use_compaction = false;
    empty_request.source_factory = [&empty_calls](const std::string&, const std::string&, const json&,
                                                  std::atomic<bool>*) -> std::unique_ptr<EventSource> {
        ++empty_calls;
        if (empty_calls == 1)
            return std::make_unique<VectorSource>(std::vector<Event>{});
        return std::make_unique<VectorSource>(std::vector<Event>{Event::text_event("not empty"), Event::done_event()});
    };
    TurnResult empty_result = run_turn(std::move(empty_request));
    require(empty_result.status == TurnStatus::Completed, "empty completion recovers");
    require(empty_calls == 2 && empty_text == "not empty", "empty successful streams are retried");

    json reasoning_error_messages = json::array({{{"role", "user"}, {"content", "partial reasoning"}}});
    int reasoning_error_calls = 0;
    std::string reasoning_error_text;
    std::string reasoning_error_thinking;
    int reasoning_error_tool_calls = 0;
    int reasoning_error_tool_results = 0;
    TurnRequest reasoning_error_request(reasoning_error_messages);
    reasoning_error_request.stop_flag = &stop;
    reasoning_error_request.callbacks =
        buffered_callbacks(reasoning_error_text, reasoning_error_tool_calls, reasoning_error_tool_results);
    reasoning_error_request.callbacks.on_thinking = [&reasoning_error_thinking](const std::string& chunk) {
        reasoning_error_thinking += chunk;
    };
    reasoning_error_request.use_compaction = false;
    reasoning_error_request.source_factory = [&reasoning_error_calls](const std::string&, const std::string&, const json&,
                                                                      std::atomic<bool>*) -> std::unique_ptr<EventSource> {
        ++reasoning_error_calls;
        return std::make_unique<VectorSource>(
            std::vector<Event>{Event::thinking_event("started"), Event::error_event("HTTP 503: upstream failed", true, 1, 503)});
    };
    TurnResult reasoning_error_result = run_turn(std::move(reasoning_error_request));
    require(reasoning_error_result.status == TurnStatus::Failed, "partial reasoning failure ends cleanly");
    require(reasoning_error_calls == 1, "a request is never replayed after visible reasoning");
    require(reasoning_error_thinking == "started", "partial reasoning remains visible");
    require(reasoning_error_text == "[error] HTTP 503: upstream failed\n",
            "partial reasoning failure surfaces the provider error once");

    json cancelled_messages = json::array();
    std::atomic<bool> cancelled{true};
    std::string cancelled_text;
    int cancelled_calls = 0;
    int cancelled_results = 0;
    bool cancellation_forwarded = false;
    TurnRequest cancelled_request(cancelled_messages);
    cancelled_request.stop_flag = &cancelled;
    cancelled_request.callbacks = buffered_callbacks(cancelled_text, cancelled_calls, cancelled_results);
    cancelled_request.use_compaction = false;
    cancelled_request.source_factory = [&cancelled, &cancellation_forwarded](const std::string&, const std::string&, const json&,
                                                                             std::atomic<bool>* provider_stop) {
        cancellation_forwarded = provider_stop == &cancelled;
        return std::make_unique<VectorSource>(std::vector<Event>{Event::text_event("partial"), Event::done_event()});
    };
    TurnResult cancelled_result = run_turn(std::move(cancelled_request));
    require(cancelled_result.status == TurnStatus::Cancelled, "pre-cancelled turn returns a typed cancelled status");
    require(!cancellation_forwarded && cancelled_messages.empty(), "pre-cancelled turns do not open a provider request");

    json ended_messages = json::array();
    std::atomic<bool> ended_stop{false};
    std::string ended_text;
    int ended_calls = 0;
    int ended_results = 0;
    TurnRequest ended_request(ended_messages);
    ended_request.stop_flag = &ended_stop;
    ended_request.callbacks = buffered_callbacks(ended_text, ended_calls, ended_results);
    ended_request.use_compaction = false;
    ended_request.source_factory = [](const std::string&, const std::string&, const json&, std::atomic<bool>*) {
        return std::make_unique<VectorSource>(std::vector<Event>{Event::end_event(), Event::done_event()});
    };
    TurnResult ended_result = run_turn(std::move(ended_request));
    require(ended_result.status == TurnStatus::Ended, "provider end signal returns a typed ended status");

    {
        namespace fs = std::filesystem;
        char temporary[] = "/tmp/nubols-scoped-rules-XXXXXX";
        const auto directory = mkdtemp(temporary);
        require(directory, "create scoped rules fixture");
        const fs::path root(directory);
        setenv("HOME", directory, 1);
        nebula::runtime::configure_paths({root.string(), (root / "state").string()});
        fs::create_directories(root / "nested");
        fs::create_directories(root / "sibling");
        std::ofstream(root / "state/config.json") << R"({"provider":"mock","model":"fixture","auto_summarize":false})";
        std::ofstream(root / "AGENTS.md") << "ROOT RULE";
        std::ofstream(root / "nested/AGENTS.md") << "NESTED EDIT RULE";
        std::ofstream(root / "sibling/AGENTS.md") << "UNRELATED SIBLING RULE";
        std::ofstream(root / "nested/file.txt") << "before";
        auto content = [&] {
            std::ifstream file(root / "nested/file.txt");
            return std::string(std::istreambuf_iterator<char>(file), {});
        };
        auto& sessions = SessionManager::instance();
        sessions.get_or_create("scoped-rules");
        sessions.set_cwd("scoped-rules", root.string());
        std::string resolved_cwd, cwd_error;
        require(save_session_cwd("scoped-rules", root.string(), resolved_cwd, cwd_error), "persist scoped fixture cwd");
        sessions.set_security_mode("scoped-rules", SecurityMode::Full);
        register_edit_file_tool();
        const auto previous_executions = executions.load();
        json history = json::array({{{"role", "user"}, {"content", "edit nested file"}}});
        TurnRequest turn(history);
        turn.session_name = "scoped-rules";
        turn.use_compaction = false;
        turn.checkpoint = [](const json&) {};
        int calls = 0;
        turn.source_factory = [&](const auto&, const auto&, const json& request, auto*) -> std::unique_ptr<EventSource> {
            ++calls;
            require(request.dump().find("UNRELATED SIBLING RULE") == std::string::npos,
                    "unvisited sibling instructions remain outside prompt");
            if (calls == 1) {
                require(request.dump().find("NESTED EDIT RULE") == std::string::npos, "nested rules discovered on demand");
                return std::make_unique<VectorSource>(std::vector<Event>{
                    Event::tool_event("edit_file", {{"path", "nested/file.txt"}, {"old_text", "before"}, {"new_text", "after"}},
                                      "deferred-edit"),
                    Event::tool_event("loop_probe", {{"value", 1}}, "deferred-rest"), Event::done_event()});
            }
            require(request.dump().find("NESTED EDIT RULE") != std::string::npos,
                    "next actual provider request receives scoped rules");
            if (calls == 2) {
                require(content() == "before" && executions == previous_executions,
                        "entire pending batch defers before any side effect");
                return std::make_unique<VectorSource>(std::vector<Event>{
                    Event::tool_event("edit_file", {{"path", "nested/file.txt"}, {"old_text", "before"}, {"new_text", "after"}},
                                      "approved-edit"),
                    Event::done_event()});
            }
            require(content() == "after", "edit executes only after rules were supplied to the model");
            return std::make_unique<VectorSource>(std::vector<Event>{Event::text_event("done"), Event::done_event()});
        };
        require(run_turn(std::move(turn)).completed() && calls == 3, "scoped rule discovery resumes cleanly");
        int deferred = 0;
        for (const auto& message : history)
            if (message.value("role", "") == "tool_result" && message["result"].value("deferred", false))
                ++deferred;
        require(deferred == 2, "each deferred tool retains its protocol result");
        json command_messages = json::array();
        const auto inspection = nebula::runtime::dispatch_session_command("scoped-rules", "/rules", command_messages);
        require(inspection.data["rules"].size() == 2 && inspection.data["rules"][1]["source"] == (root / "nested/AGENTS.md").string(),
                "rules inspection shows precisely the project scopes used for the request");
        TurnRequest edit_again(history);
        edit_again.session_name = "scoped-rules";
        edit_again.use_compaction = false;
        edit_again.checkpoint = [](const json&) {};
        int updates = 0;
        edit_again.source_factory = [&](const auto&, const auto&, const json& request, auto*) -> std::unique_ptr<EventSource> {
            ++updates;
            if (updates == 1)
                std::ofstream(root / "nested/AGENTS.md") << "REVISED EDIT RULE";
            if (updates == 2) {
                require(request.dump().find("REVISED EDIT RULE") != std::string::npos && content() == "after",
                        "mid-stream rule edit causes replan before modifying the file");
            }
            if (updates <= 2)
                return std::make_unique<VectorSource>(std::vector<Event>{
                    Event::tool_event("edit_file", {{"path", "nested/file.txt"}, {"old_text", "after"}, {"new_text", "final"}},
                                      "update-" + std::to_string(updates)),
                    Event::done_event()});
            return std::make_unique<VectorSource>(std::vector<Event>{Event::done_event(), Event::text_event("updated")});
        };
        require(run_turn(std::move(edit_again)).completed() && content() == "final" && updates == 3,
                "live scoped edits are detected and retried");
        TurnRequest remove_rule(history);
        remove_rule.session_name = "scoped-rules";
        remove_rule.use_compaction = false;
        remove_rule.checkpoint = [](const json&) {};
        int removals = 0;
        remove_rule.source_factory = [&](const auto&, const auto&, const json& request, auto*) -> std::unique_ptr<EventSource> {
            ++removals;
            if (removals == 1)
                fs::remove(root / "nested/AGENTS.md");
            if (removals == 2)
                require(request.dump().find("REVISED EDIT RULE") == std::string::npos && content() == "final",
                        "deleted scoped instructions trigger a fresh request before the edit");
            if (removals <= 2)
                return std::make_unique<VectorSource>(std::vector<Event>{
                    Event::tool_event("edit_file", {{"path", "nested/file.txt"}, {"old_text", "final"}, {"new_text", "clean"}},
                                      "remove-" + std::to_string(removals)),
                    Event::done_event()});
            return std::make_unique<VectorSource>(std::vector<Event>{Event::text_event("clean"), Event::done_event()});
        };
        require(run_turn(std::move(remove_rule)).completed() && removals == 3 && content() == "clean",
                "scoped rule deletion is observed");
        sessions.set_cwd("scoped-rules", (root / "sibling").string());
        require(sessions.get("scoped-rules")->rule_directories.empty(), "cwd change drops previous file scopes");
        fs::remove_all(root);
    }
    std::cout << "PASS: injected agent loop and scoped-rule replanning\n";
    return 0;
}
