#include "config/skills.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/event_callbacks.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tui/background_view.hpp"
#include "tui/chat.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
static void require(bool value, const char* message) {
    if (!value) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}
int main() {
    char path[] = "/tmp/nubols-background-view-XXXXXX";
    char* home = mkdtemp(path);
    require(home, "temporary home");
    setenv("HOME", home, 1);
    const auto cwd = std::filesystem::current_path();
    std::filesystem::current_path(home);
    std::ostringstream output;
    auto* previous = std::cout.rdbuf(output.rdbuf());
    tui::follow_open_chat("selected");
    auto start = [](int id, const char* chat, const char* source, const char* hook, const char* content) {
        tui::show_background_event(
            {{"type", "background_start"}, {"id", id}, {"chat", chat}, {"source", source}, {"hook", hook}, {"content", content}});
    };
    auto tell = [](int id, const json& event) {
        tui::show_background_event({{"type", "background_event"}, {"id", id}, {"event", event}});
    };
    auto end = [](int id) {
        tui::show_background_event({{"type", "background_end"}, {"id", id}});
    };
    auto run_hook = [&](int id) {
        start(id, "selected", "hook", "hook", "event");
        tell(id, {{"type", "text"}, {"content", "response"}});
        end(id);
    };
    tui::push_hook_render_suppression();
    start(1, "selected", "hook", "first", "event one");
    start(2, "selected", "hook", "second", "event two");
    tell(1, {{"type", "text"}, {"content", "response one"}});
    tell(2, {{"type", "text"}, {"content", "response two"}});
    end(1);
    end(2);
    require(output.str().empty(), "suppression defers all hook output");
    tui::pop_hook_render_suppression();
    tui::flush_pending_hook_renders("selected");
    const auto first = output.str().find("response one");
    require(first != std::string::npos && first < output.str().find("response two"), "deferred completion order preserved");
    output.str("");
    tui::push_hook_render_suppression();
    run_hook(3);
    tui::show_background_event({{"type", "chat_removed"}, {"chat", "selected"}});
    tui::pop_hook_render_suppression();
    tui::flush_pending_hook_renders("selected");
    require(output.str().empty(), "session removal discards deferred output");
    end(99);
    require(output.str().empty(), "the end of unknown work shows nothing");
    tui::follow_open_chat("child");
    start(4, "child", "subagent", "", "");
    tell(4, {{"type", "thinking"}, {"content", "reasoning"}});
    tell(4, {{"type", "text"}, {"content", "first " + std::string(300000, 'x')}});
    tell(4, {{"type", "text"}, {"content", " final"}});
    require(output.str().empty(), "subagent output waits for its completion");
    end(4);
    require(output.str().find("first ") != std::string::npos && output.str().find(" final") != std::string::npos &&
                output.str().find("reasoning") != std::string::npos,
            "completion view shows the full text and reasoning");
    output.str("");
    start(5, "hidden", "subagent", "", "");
    tell(5, {{"type", "text"}, {"content", "unseen"}});
    end(5);
    require(output.str().empty(), "a chat that is not open shows nothing");
    tui::show_background_event({{"type", "chat_event"}, {"chat", "child"}, {"message", {{"content", "one"}}}});
    tui::rename_foreground_events("child", "renamed");
    tui::show_background_event({{"type", "chat_event"}, {"chat", "child"}, {"message", {{"content", "two"}}}});
    require(tui::take_foreground_event("renamed")->at("content") == "one" &&
                tui::take_foreground_event("renamed")->at("content") == "two" && !tui::foreground_event_waiting("renamed"),
            "events sent before and after a rename reach the open chat in order");
    auto channel = std::make_shared<EventChannel>();
    auto headless = observe_background_run({"child", "subagent", "", "", nullptr, channel});
    require(!headless.on_event && !headless.on_complete, "headless runs allocate no presentation observer");
    json observed;
    set_diagnostic_sink([&](const json& event) {
        observed = event;
    });
    emit_diagnostic({{"source", "cron"}, {"message", "invalid interval"}});
    require(observed.at("type") == "diagnostic" && observed.at("source") == "cron", "diagnostics remain structured before rendering");
    const auto skills = std::filesystem::path(home) / ".nubols" / "skills";
    std::filesystem::create_directories(skills);
    std::ofstream(skills / "bad.md") << "no frontmatter";
    std::ofstream(skills / "incomplete.md") << "---\nname: incomplete\n---\nbody";
    json skill_errors = json::array();
    set_diagnostic_sink([&](const json& event) {
        skill_errors.push_back(event);
    });
    load_skills();
    require(skill_errors.size() == 2 && all_skills().empty(), "invalid skills are rejected with both structured startup diagnostics");
    for (const auto& event : skill_errors)
        require(event.at("source") == "skill" && event.at("severity") == "error" && event.contains("path") &&
                    event.contains("message"),
                "skill diagnostic retains message and path fields");
    set_session_prompt_sink([](const std::string& chat, const std::string& prompt, const std::string& source) {
        return chat == "parent" && prompt == "completed" && source == "subagent:child";
    });
    require(emit_session_prompt("parent", "completed", "subagent:child"),
            "background completion routes parent prompt through host adapter");
    set_diagnostic_sink({});
    set_session_prompt_sink({});
    std::cout.rdbuf(previous);
    std::filesystem::current_path(cwd);
    std::filesystem::remove_all(home);
    std::cout << "PASS: deferred ordering, suppression, deletion, subagent output, renamed chats, headless observers and neutral "
                 "diagnostics\n";
}
