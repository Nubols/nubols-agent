#include "agent/context.hpp"
#include "remote/model_catalog.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iostream>
#include <optional>

void require(bool value, const char* message) {
    if (!value) {
        std::cerr << "FAIL: " << message << "\n";
        std::exit(1);
    }
}
class Source : public EventSource {
public:
    explicit Source(Event event)
        : event_(std::move(event)) {}
    std::optional<Event> next() override {
        auto out = event_;
        event_.reset();
        return out;
    }

private:
    std::optional<Event> event_;
};
int main() {
    char temporary[] = "/tmp/nubols-compaction-XXXXXX";
    const char* home = mkdtemp(temporary);
    require(home != nullptr, "isolated home");
    setenv("HOME", home, 1);
    std::filesystem::current_path(home);
    auto plain = json::array({{{"role", "assistant"}, {"content", "answer"}}});
    auto opaque = plain;
    opaque[0]["responses_state"] = {{"items", json::array({{{"encrypted_content", std::string(50000, 'x')}}})}};
    require(estimate_request_tokens(plain, "", json::array()) == estimate_request_tokens(opaque, "", json::array()),
            "encrypted bytes are not counted as visible text tokens");
    auto& sessions = SessionManager::instance();
    AgentDef agent;
    agent.context_limit = 8192;
    agent.max_tokens = 1024;
    sessions.get_or_create("compact-test", agent);
    auto appended = json::array({{{"role", "user"}, {"content", "hello"}}, plain[0]});
    auto appended_opaque = appended;
    appended_opaque[1] = opaque[0];
    sessions.get_or_create("cache-metrics", agent);
    save_session_usage("cache-metrics", {{"input_tokens", 100}, {"output_tokens", 10}}, 1);
    require(context_snapshot("cache-metrics", appended)["used"] == context_snapshot("cache-metrics", appended_opaque)["used"],
            "new opaque state after a measured prefix cannot inflate context usage or trigger compaction");

    const json original =
        json::array({{{"role", "user"}, {"content", "Goal: preserve identifiers."}},
                     {{"role", "assistant"}, {"content", std::string(90000, 'x') + "IMPORTANT_TAIL"}},
                     {{"role", "user"}, {"content", "Active task"}},
                     {{"role", "tool_use"}, {"name", "read_file"}, {"id", "active-call"}, {"args", {{"path", "active.cc"}}}},
                     {{"role", "tool_result"}, {"id", "active-call"}, {"result", {{"content", "active contents"}}}}});
    std::string supplied;
    int calls = 0;
    ProviderSourceFactory summary = [&](const std::string&, const std::string&, const json& request, std::atomic<bool>*) {
        ++calls;
        require(request["tools"].empty(), "summarization never advertises tools");
        require(request["system"].get<std::string>().find("Never call tools") != std::string::npos,
                "dedicated summary instructions survive session overrides");
        require(estimate_request_tokens(request["messages"], request["system"], request["tools"]) <= 5632,
                "each summary fragment fits its model window");
        supplied += request["messages"][0]["content"].get<std::string>();
        return std::make_unique<Source>(Event::text_event("Goal: preserve identifiers. Next action: finish Active task."));
    };
    require(compact_session_context("compact-test", "", original, summary), "large transcript compacts");
    require(calls > 1 && supplied.find("IMPORTANT_TAIL") != std::string::npos,
            "long messages are fully supplied, without the old 1200-character truncation");
    const auto saved = load_session_compaction("compact-test");
    require(saved.value("end_index", -1) == 1, "active tool call and result remain together outside summary");
    require(original[1]["content"].get<std::string>().size() > 90000, "original transcript is untouched");
    json extended = original;
    extended.push_back({{"role", "assistant"}, {"content", "Active task done " + std::string(4000, 'd')}});
    extended.push_back({{"role", "user"}, {"content", "Next task"}});
    extended.push_back({{"role", "assistant"}, {"content", "Starting"}});
    supplied.clear();
    require(compact_session_context("compact-test", "", extended, summary), "later compaction extends prefix");
    require(supplied.find("IMPORTANT_TAIL") == std::string::npos && supplied.find("Prior memory:\nGoal:") != std::string::npos,
            "rolling compaction uses prior summary instead of rereading old originals");
    const auto before = load_session_compaction("compact-test");
    extended.push_back({{"role", "user"}, {"content", "Third task"}});
    extended.push_back({{"role", "assistant"}, {"content", "Starting again " + std::string(4000, 's')}});
    int executions = 0;
    register_tool({"forbidden", "Must never run", {{"type", "object"}}, [&](const json&) {
                       ++executions;
                       return json::object();
                   }});
    ProviderSourceFactory hostile = [](const std::string&, const std::string&, const json&, std::atomic<bool>*) {
        return std::make_unique<Source>(Event::tool_event("forbidden", json::object(), "bad"));
    };
    require(!compact_session_context("compact-test", "", extended, hostile) && executions == 0,
            "hallucinated summary tool calls cannot execute");
    require(load_session_compaction("compact-test") == before, "failed summary retains previous state");
    std::atomic<bool> cancelled{true};
    require(!compact_session_context("compact-test", "", extended, summary, &cancelled), "summary honors cancellation");

    sessions.get_or_create("other-chat", agent);
    std::promise<void> entered, release;
    auto released = release.get_future().share();
    ProviderSourceFactory blocked = [&](const std::string&, const std::string&, const json&, std::atomic<bool>*) {
        entered.set_value();
        released.wait();
        return std::make_unique<Source>(Event::text_event("Summary"));
    };
    auto first = std::async(std::launch::async, [&] {
        return compact_session_context("compact-test", "", extended, blocked);
    });
    entered.get_future().wait();
    auto second = std::async(std::launch::async, [&] {
        return compact_session_context("other-chat", "", original, summary);
    });
    const bool independent = second.wait_for(std::chrono::seconds(1)) == std::future_status::ready;
    release.set_value();
    require(first.get() && second.get() && independent, "compacting one chat does not block another");

    AgentDef loop_agent;
    loop_agent.context_limit = 16384;
    loop_agent.max_tokens = 1024;
    loop_agent.permissions["context_probe"] = "allow";
    register_tool({"context_probe", "Return context-heavy data", {{"type", "object"}}, [](const json& args) {
                       return json{{"content", std::string(5000, 'a')}, {"iteration", args.value("iteration", 0)}};
                   }});
    sessions.get_or_create("long-turn", loop_agent);
    json loop_history = json::array({{{"role", "user"}, {"content", "Perform twenty steps."}}});
    int normal_requests = 0, compactions = 0, started = 0, ended = 0;
    TurnRequest loop(loop_history);
    loop.session_name = "long-turn";
    loop.on_compaction_start = [&] {
        ++started;
    };
    loop.on_compaction_end = [&](bool compacted) {
        require(compacted, "the compaction succeeded");
        ++ended;
        // The marker is saved at once, where the context was compacted.
        const json saved = load_chat("long-turn");
        require(!saved.empty() && saved.back().value("event", "") == "compaction", "the marker reaches disk before the next request");
    };
    std::string loop_revision = load_chat_snapshot("long-turn").revision;
    loop.checkpoint = [&](const json& history) {
        loop_revision = save_chat_snapshot("long-turn", history, loop_revision);
    };
    loop.source_factory = [&](const std::string&, const std::string&, const json& request, std::atomic<bool>*) {
        if (request["system"].get<std::string>().find("Never call tools") != std::string::npos) {
            ++compactions;
            return std::make_unique<Source>(Event::text_event("Goal: twenty steps. Keep advancing using iteration numbers."));
        }
        require(estimate_request_tokens(request["messages"], request["system"], request["tools"]) <=
                    static_cast<size_t>(input_context_limit("long-turn")),
                "each normal request fits after compaction");
        ++normal_requests;
        if (normal_requests > 1) {
            // The step's status line (a silent event) follows its tool results.
            const json saved = load_chat("long-turn");
            auto last = saved.rbegin();
            while (last != saved.rend() && (last->value("event", "") == "status" || last->value("event", "") == "compaction"))
                ++last;
            require(last != saved.rend() && last->value("role", "") == "tool_result",
                    "completed effects reach disk before the next request");
        }
        if (normal_requests <= 20)
            return std::make_unique<Source>(
                Event::tool_event("context_probe", {{"iteration", normal_requests}}, "step-" + std::to_string(normal_requests)));
        return std::make_unique<Source>(Event::text_event("Complete"));
    };
    const auto loop_result = run_turn(std::move(loop));
    if (!loop_result.completed() || compactions < 2 || normal_requests != 21)
        std::cerr << "long turn: " << loop_result.error_code << " " << loop_result.error << " normal=" << normal_requests
                  << " compact=" << compactions << "\n";
    require(loop_result.completed() && compactions >= 2 && normal_requests == 21,
            "auto-compaction is checked repeatedly during a single long turn");
    require(started == compactions && ended == compactions, "each compaction reports its start and its end");
    // Summarized messages are left on disk, with every position unchanged.
    require(std::any_of(loop_history.begin(), loop_history.end(), nebula::history::is_omitted),
            "a long turn frees what it summarized");
    const json in_memory = loop_history;
    loop_history = load_chat("long-turn");
    require(loop_history.size() == in_memory.size() && with_omitted_messages("long-turn", in_memory) == loop_history,
            "the whole turn is saved");
    size_t markers = 0;
    for (size_t i = 0; i < loop_history.size(); ++i) {
        if (loop_history[i].value("event", "") != "compaction")
            continue;
        ++markers;
        require(i > 0 && i + 1 < loop_history.size(), "a marker sits inside the turn, not after its reply");
    }
    require(markers == static_cast<size_t>(compactions) && loop_history.back().value("role", "") == "assistant",
            "the transcript marks every compaction and ends with the reply");

    // The summary ends before a recent tail of tokens, even inside one long
    // turn, and the user's latest request stays word for word.
    sessions.get_or_create("tail-test", agent);
    json turn = json::array({{{"role", "user"}, {"content", "Earlier request"}},
                             {{"role", "assistant"}, {"content", "Earlier answer"}},
                             {{"role", "user"}, {"content", "LATEST REQUEST: fix the build"}}});
    for (int i = 0; i < 12; ++i) {
        const std::string id = "step-" + std::to_string(i);
        turn.push_back({{"role", "tool_use"}, {"name", "read_file"}, {"id", id}, {"args", {{"path", id + ".cc"}}}});
        turn.push_back(
            {{"role", "tool_result"}, {"name", "read_file"}, {"id", id}, {"result", {{"content", std::string(1200, 'r')}}}});
    }
    require(compact_session_context("tail-test", "", turn, summary), "a long turn compacts");
    const auto tail_state = load_session_compaction("tail-test");
    const int tail_end = tail_state.value("end_index", -1);
    require(tail_end > 2 && tail_end < static_cast<int>(turn.size()) - 2, "the summary may end inside the current turn");
    require(turn[static_cast<size_t>(tail_end)].value("role", "") == "tool_result", "the summary never splits a tool call");
    require(tail_state.value("kept_user_index", -1) == 2, "the latest request is recorded");
    const json tail_view = effective_messages_for_session("tail-test", turn);
    require(tail_view[0]["content"].get<std::string>().find("LATEST REQUEST: fix the build") != std::string::npos,
            "the latest request follows the summary verbatim");
    require(tail_view.size() == turn.size() - static_cast<size_t>(tail_end), "messages after the summary are sent unchanged");
    size_t tail_tokens = 0;
    for (size_t i = 1; i < tail_view.size(); ++i)
        tail_tokens += (tail_view[i].dump().size() + 3) / 4;
    require(tail_tokens <= static_cast<size_t>(std::clamp(input_context_limit("tail-test") / 8, 256, 15000)),
            "the kept tail fits its token budget");

    // Old command outputs are cleared in one batch, before any summary is
    // needed, and the cleared prefix then stays the same request after request.
    AgentDef roomy;
    roomy.context_limit = 40000;
    roomy.max_tokens = 1024;
    sessions.get_or_create("prune-test", roomy);
    json work = json::array({{{"role", "user"}, {"content", "Run the tests until they pass"}}});
    for (int i = 0; i < 15; ++i) {
        const std::string id = "run-" + std::to_string(i);
        std::string output;
        for (int line = 0; line < 400; ++line)
            output += "test output line " + std::to_string(line) + "\n";
        work.push_back({{"role", "tool_use"}, {"name", "bash"}, {"id", id}, {"args", {{"cmd", "make test"}}}});
        work.push_back({{"role", "tool_result"},
                        {"name", "bash"},
                        {"id", id},
                        {"result", {{"output", output}, {"exit_code", 1}, {"log_path", "/logs/" + id}}}});
    }
    int unexpected = 0;
    ProviderSourceFactory no_summary = [&](const std::string&, const std::string&, const json&, std::atomic<bool>*) {
        ++unexpected;
        return std::make_unique<Source>(Event::text_event("Summary"));
    };
    auto_compact_if_needed("prune-test", work, {}, no_summary);
    const auto pruned = load_session_compaction("prune-test");
    require(unexpected == 0 && !pruned.contains("summary"), "clearing outputs made a summary unnecessary");
    const int through = pruned.value("pruned_through", -1);
    require(through > 0 && through < static_cast<int>(work.size()) - 1, "old outputs are cleared, recent ones kept");
    const json pruned_view = effective_messages_for_session("prune-test", work);
    require(pruned_view.size() == work.size(), "clearing keeps every message");
    require(pruned_view[2]["result"].value("output_cleared", false) &&
                pruned_view[2]["result"]["output"].get<std::string>().find("400 lines") != std::string::npos &&
                pruned_view[2]["result"].value("log_path", "") == "/logs/run-0" && pruned_view[2]["result"].value("exit_code", 0) == 1,
            "a cleared output keeps its exit code, size and log");
    require(pruned_view.back() == work.back(), "the latest output is untouched");
    auto_compact_if_needed("prune-test", work, {}, no_summary);
    require(load_session_compaction("prune-test") == pruned, "a second check changes nothing");
    json more = work;
    more.push_back({{"role", "assistant"}, {"content", "Still failing; looking at the log."}});
    auto_compact_if_needed("prune-test", more, {}, no_summary);
    json grown = effective_messages_for_session("prune-test", more);
    grown.erase(grown.size() - 1);
    require(grown == pruned_view, "a new message leaves the cached prefix byte for byte");
    require(!compaction_summary_changed(json::object(), pruned), "clearing outputs is not reported as a compaction");

    record_model_context_window("custom", "model", 128000);
    sessions.set_runtime("other-chat", "custom", "", "model", "");
    sessions.set_agent("other-chat", AgentDef{});
    require(context_snapshot("other-chat", json::array()).value("limit", 0) == 128000,
            "provider model metadata determines the context window");
    std::filesystem::current_path("/tmp");
    std::filesystem::remove_all(home);
    std::cout << "PASS: isolated bounded rolling compaction, cancellation, and model-aware context\n";
}
