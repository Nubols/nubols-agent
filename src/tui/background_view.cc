#include "tui/background_view.hpp"
#include "linenoise.h"
#include "platform/terminal.hpp"
#include "tui/chat.hpp"
#include "tui/colors.hpp"
#include "tui/display_lock.hpp"
#include "tui/transcript.hpp"
#include <algorithm>
#include <atomic>
#include <deque>
#include <iostream>
#include <map>
#include <mutex>
#include <vector>
namespace tui {
static std::atomic<int> g_render_suppression{0};
static std::atomic<bool> conversation_screen{false};
void set_background_conversation_screen(bool enabled) {
    conversation_screen.store(enabled);
}

void push_hook_render_suppression() {
    g_render_suppression.fetch_add(1, std::memory_order_relaxed);
}

void pop_hook_render_suppression() {
    int cur = g_render_suppression.load(std::memory_order_relaxed);
    while (cur > 0 && !g_render_suppression.compare_exchange_weak(cur, cur - 1, std::memory_order_relaxed)) {
    }
}

// ── Background print ──────────────────────────────────────────────────────────

static constexpr const char PROMPT[] = "\033[38;5;244m> \033[0m";

static std::mutex message_mutex;
static std::deque<std::string> pending_messages;

static std::atomic<bool> background_lines_printed{false};

bool take_background_lines_printed() {
    return background_lines_printed.exchange(false);
}

void bg_print(const std::string& msg) {
    std::lock_guard<std::mutex> lock(message_mutex);
    if (pending_messages.size() == 256)
        pending_messages.pop_front();
    pending_messages.push_back(msg);
}

void flush_background_messages(linenoiseState* editor) {
    std::deque<std::string> messages;
    {
        std::lock_guard<std::mutex> lock(message_mutex);
        messages.swap(pending_messages);
    }
    if (messages.empty())
        return;
    std::lock_guard<std::recursive_mutex> lock(tui::display_mutex());
    if (editor)
        linenoiseHide(editor);
    for (const auto& message : messages)
        std::cout << message << "\r\n";
    std::cout << std::flush;
    background_lines_printed = true;
    if (editor) {
        editor->oldrows = 0;
        editor->oldrpos = 1;
        linenoiseShow(editor);
    }
}

struct PendingHookRender {
    std::string target_chat;
    std::string hook_name;
    std::string content;
    bool notice = false;
    std::shared_ptr<BufferedRunOutput> output;
};

static std::mutex g_pending_hook_render_mtx;
static std::vector<PendingHookRender> g_pending_hook_renders;

static void render_hook_output_locked(const std::string& target_chat, const std::string& hook_name, const std::string& content,
                                      bool notice, const BufferedRunOutput& out) {
    if (open_chat() != target_chat)
        return;

    if (nebula::platform::is_stdout_tty())
        std::cout << "\r\033[2K" << std::flush;

    // The event and its input (gray), then the agent's reply in full, as in a
    // turn the user started.
    if (notice)
        tui::render_notice_message(json::parse(content, nullptr, false));
    else
        tui::render_event_message(hook_name, "", content);

    if (!out.thinking.empty())
        tui::render_thinking_message(out.thinking);

    for (const auto& tool : out.tools) {
        if (tool.has_result)
            tui::render_tool_call_result(tool.name, tool.args, tool.result);
        else {
            tui::render_tool_call_pending(tool.name, tool.args);
            std::cout << "\r\n";
        }
    }

    // The agent's reply, as if the user had sent the input.
    if (!out.text.empty())
        tui::render_assistant_message(out.text);

    if (nebula::platform::is_stdout_tty() && !conversation_screen.load())
        std::cout << "\r" << PROMPT << std::flush;
}

static void flush_hook_output(const std::string& target_chat, const std::string& hook_name, const std::string& content, bool notice,
                              const std::shared_ptr<BufferedRunOutput>& out) {
    auto deferred = [&] {
        if (g_render_suppression.load(std::memory_order_relaxed) == 0 && !conversation_screen.load())
            return false;
        std::lock_guard<std::mutex> pending_lock(g_pending_hook_render_mtx);
        g_pending_hook_renders.push_back({target_chat, hook_name, content, notice, out});
        return true;
    };
    if (deferred())
        return;
    std::lock_guard<std::recursive_mutex> display_guard(tui::display_mutex());
    if (!deferred())
        render_hook_output_locked(target_chat, hook_name, content, notice, *out);
}

void flush_pending_hook_renders(const std::string& chat_name) {
    std::vector<PendingHookRender> ready;
    {
        std::lock_guard<std::mutex> lock(g_pending_hook_render_mtx);
        auto it = g_pending_hook_renders.begin();
        while (it != g_pending_hook_renders.end()) {
            if (it->target_chat == chat_name) {
                ready.push_back(std::move(*it));
                it = g_pending_hook_renders.erase(it);
            } else {
                ++it;
            }
        }
    }

    if (ready.empty())
        return;
    std::lock_guard<std::recursive_mutex> display_guard(tui::display_mutex());
    if (g_render_suppression.load(std::memory_order_relaxed) > 0) {
        std::lock_guard<std::mutex> pending_lock(g_pending_hook_render_mtx);
        for (auto& item : ready)
            g_pending_hook_renders.push_back(std::move(item));
        return;
    }
    for (const auto& item : ready)
        render_hook_output_locked(item.target_chat, item.hook_name, item.content, item.notice, *item.output);
}

void discard_pending_hook_renders(const std::string& chat_name) {
    std::lock_guard<std::mutex> lock(g_pending_hook_render_mtx);
    auto it = g_pending_hook_renders.begin();
    while (it != g_pending_hook_renders.end()) {
        if (it->target_chat == chat_name)
            it = g_pending_hook_renders.erase(it);
        else
            ++it;
    }
}

static void flush_subagent_output(const std::string& child, const BufferedRunOutput& out) {
    std::unique_lock<std::recursive_mutex> display_guard(tui::display_mutex(), std::try_to_lock);
    if (!display_guard.owns_lock() || open_chat() != child || g_render_suppression.load(std::memory_order_relaxed) > 0)
        return;

    if (nebula::platform::is_stdout_tty())
        std::cout << "\r\033[2K" << std::flush;

    if (!out.thinking.empty())
        tui::render_thinking_message(out.thinking);

    if (!out.text.empty())
        tui::render_assistant_message(out.text);

    if (nebula::platform::is_stdout_tty())
        std::cout << "\r\033[38;5;244m> \033[0m" << std::flush;
}

static void render_subagent_tool_pending(const std::string& child, const std::string& name, const json& args) {
    if (name == "update_subagent")
        return;
    std::unique_lock<std::recursive_mutex> display_guard(tui::display_mutex(), std::try_to_lock);
    if (!display_guard.owns_lock())
        return;
    if (open_chat() != child || g_render_suppression.load(std::memory_order_relaxed) > 0)
        return;
    if (nebula::platform::is_stdout_tty())
        std::cout << "\r\033[2K" << std::flush;
    tui::render_tool_call_pending(name, args);
}

static void render_subagent_tool_result(const std::string& child, const std::string& name, const json& args, const json& result) {
    if (name == "update_subagent")
        return;
    std::unique_lock<std::recursive_mutex> display_guard(tui::display_mutex(), std::try_to_lock);
    if (!display_guard.owns_lock())
        return;
    if (open_chat() != child || g_render_suppression.load(std::memory_order_relaxed) > 0)
        return;
    tui::render_tool_call_result(name, args, result, true);
}

std::string diagnostic_line(const json& event) {
    const auto source = event.value("source", "hooks");
    const auto action = event.value("action", "");
    if (source == "auth")
        return event.value("message", "");
    if (source == "telegram")
        return "[telegram] " + event.value("message", "");
    const auto color = source == "hooks" ? kGray : source == "inotify" || source == "http" ? kSlate : kCyan;
    std::string line = std::string(c(color)) + "[" + source + "]" + c(kReset) + c(kGray);
    if (!action.empty()) {
        line += " " + action + ": " + c(kReset) + event.value("path", "");
        if (!event.value("hook", "").empty())
            line += std::string(c(kGray)) + "  hook:" + event.value("hook", "");
    } else
        line += " " + event.value("message", "");
    return line + c(kReset);
}
static std::mutex foreground_mutex;
static std::deque<std::pair<std::string, json>> foreground_events;
// Chats renamed here: an event on its way still has the name before.
static std::map<std::string, std::string> renamed_chats;

void rename_foreground_events(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> lock(foreground_mutex);
    for (auto& event : foreground_events)
        if (event.first == from)
            event.first = to;
    renamed_chats[from] = to;
}

static void queue_foreground_event(std::string chat, const json& message) {
    std::lock_guard<std::mutex> lock(foreground_mutex);
    for (auto next = renamed_chats.find(chat); next != renamed_chats.end() && next->second != chat; next = renamed_chats.find(chat))
        chat = next->second;
    foreground_events.emplace_back(chat, message);
}

std::optional<json> take_foreground_event(const std::string& chat) {
    std::lock_guard<std::mutex> lock(foreground_mutex);
    for (auto it = foreground_events.begin(); it != foreground_events.end(); ++it)
        if (it->first == chat) {
            json message = std::move(it->second);
            foreground_events.erase(it);
            return message;
        }
    return std::nullopt;
}

bool foreground_event_waiting(const std::string& chat) {
    std::lock_guard<std::mutex> lock(foreground_mutex);
    return std::any_of(foreground_events.begin(), foreground_events.end(), [&](const auto& item) {
        return item.first == chat;
    });
}

void idle_prompt(linenoiseState* editor) {
    flush_background_messages(editor);
    if (foreground_event_waiting(open_chat()))
        linenoiseInterrupt();
}

namespace {
// Background work the runtime is reporting. Only its event thread uses this.
struct BackgroundRun {
    std::string chat, source, hook, content;
    std::shared_ptr<BufferedRunOutput> output = std::make_shared<BufferedRunOutput>();
};
std::map<unsigned long long, BackgroundRun> background_runs;

void show_background_run(BackgroundRun& run, const json& event) {
    const auto type = event.value("type", "");
    if (run.source != "subagent") {
        buffer_run_event(*run.output, event);
    } else if (type == "tool_call") {
        render_subagent_tool_pending(run.chat, event.value("name", ""), event.value("args", json::object()));
    } else if (type == "tool_result") {
        render_subagent_tool_result(run.chat, event.value("name", ""), event.value("args", json::object()),
                                    event.value("result", json::object()));
    } else if (type == "text" || type == "thinking") {
        buffer_run_event(*run.output, event);
    }
}
} // namespace

void show_background_event(const json& event) {
    const auto type = event.value("type", "");
    if (type == "diagnostic") {
        bg_print(diagnostic_line(event.at("diagnostic")));
    } else if (type == "chat_event") {
        // It becomes a turn of the open chat; other chats run theirs in the background.
        queue_foreground_event(event.value("chat", ""), event.at("message"));
    } else if (type == "chat_removed") {
        discard_pending_hook_renders(event.value("chat", ""));
    } else if (type == "background_start") {
        BackgroundRun run;
        run.chat = event.value("chat", "");
        run.source = event.value("source", "");
        run.hook = event.value("hook", "");
        run.content = event.value("content", "");
        background_runs.emplace(event.value("id", 0ULL), std::move(run));
    } else if (type == "background_event" || type == "background_end") {
        const auto found = background_runs.find(event.value("id", 0ULL));
        if (found == background_runs.end())
            return;
        auto& run = found->second;
        if (type == "background_event") {
            show_background_run(run, event.at("event"));
            return;
        }
        if (run.source == "subagent")
            flush_subagent_output(run.chat, *run.output);
        else
            flush_hook_output(run.chat, run.hook, run.content, run.source == "notice", run.output);
        background_runs.erase(found);
    }
}
// Called only after joining the event feed.
void clear_background_view() {
    pending_messages.clear();
    g_pending_hook_renders.clear();
    foreground_events.clear();
    renamed_chats.clear();
    background_runs.clear();
}
} // namespace tui
