#include "agent/subagent.hpp"
#include "config/config.hpp"
#include "hooks/hooks_runner.hpp"
#include "runtime/execution/event_callbacks.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/run_service.hpp"
#include "runtime/execution/steering.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/harness_messages.hpp"
#include "session/session.hpp"
#include "tools/presentation.hpp"
#include "tui/background_view.hpp"
#include "tui/colors.hpp"
#include "tui/commands.hpp"
#include "tui/display_lock.hpp"
#include "tui/live_screen.hpp"
#include "tui/prompt_marker.hpp"
#include "tui/selector.hpp"
#include "tui/stream_pacer.hpp"
#include "tui/terminal_attach.hpp"
#include "tui/terminal_capture.hpp"
#include "tui/transcript.hpp"
#include "tui/turn_renderer.hpp"
#include "util/json_io.hpp"

#include <algorithm>
#include <cerrno>
#include <deque>
#include <future>
#include <iostream>
#include <map>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <unistd.h>
extern "C" {
#include "linenoise.h"
}
namespace tui {
namespace {
std::string pending_path(const std::string& chat) {
    return nebula_dir() + "/pending/" + chat + ".json";
}

// Capture a redraw so the terminal receives output and composer as one frame.
std::string capture_output(const std::function<void()>& render) {
    std::lock_guard<std::recursive_mutex> display(display_mutex());
    std::ostringstream buffer;
    auto* original = std::cout.rdbuf(buffer.rdbuf());
    try {
        render();
    } catch (...) {
        std::cout.rdbuf(original);
        throw;
    }
    std::cout.rdbuf(original);
    return buffer.str();
}
void silent_editor_output(const char*, size_t) {}
int page_direction = 0, wheel_direction = 0;
void live_page(int direction) {
    page_direction = direction;
}
void live_wheel(int direction) {
    wheel_direction = direction;
}

void write_screen(const std::string& output) {
    std::lock_guard<std::recursive_mutex> display(display_mutex());
    std::cout.flush();
    observe_terminal_output(output.data(), output.size());
    size_t written = 0;
    while (written < output.size()) {
        const auto count = write(STDOUT_FILENO, output.data() + written, output.size() - written);
        if (count < 0 && errno == EINTR)
            continue;
        if (count <= 0)
            break;
        written += static_cast<size_t>(count);
    }
}
std::atomic<bool> persistent_screen{false};
LiveViewport conversation_viewport;

struct LiveScreenScope {
    bool active = false;
    LiveScreenScope() {
        linenoiseSetOutputCallback(silent_editor_output);
        page_direction = wheel_direction = 0;
        linenoiseSetPageCallback(live_page);
        linenoiseSetWheelCallback(live_wheel);
        enter();
    }
    void enter() {
        pause_terminal_capture(true);
        if (!active)
            write_screen(std::string("\033[?2026h") + (persistent_screen ? "" : "\033[?1049h") +
                         "\033[?1000h\033[?1006h\033[?7l\033[?25l");
        active = true;
    }
    void leave(bool keep_synchronized = false) {
        if (active)
            write_screen("\033[?2026h\033[?1000l\033[?1006l\033[0m\033[?7h\033[?25h" +
                         std::string(persistent_screen ? "" : "\033[?1049l") + std::string(keep_synchronized ? "" : "\033[?2026l"));
        active = false;
        pause_terminal_capture(false);
    }
    ~LiveScreenScope() {
        leave();
        linenoiseSetPageCallback(nullptr);
        linenoiseSetWheelCallback(nullptr);
        linenoiseSetOutputCallback(nullptr);
    }
};

// Previews occupy one physical row each, regardless of pasted newlines or width.
std::string queue_preview(const std::string& text, size_t columns) {
    std::string result;
    size_t width = 0;
    for (size_t i = 0; i < text.size();) {
        const unsigned char ch = text[i];
        const size_t length = std::min(text.size() - i, size_t(ch < 128 ? 1 : ch < 224 ? 2 : ch < 240 ? 3 : 4));
        const std::string glyph = ch < 32 || ch == 127 ? " " : text.substr(i, length);
        const size_t cells = linenoiseDisplayWidth(glyph.data(), glyph.size());
        if (width + cells > columns)
            return result + "…";
        result += glyph;
        width += cells;
        i += length;
    }
    return result;
}

// Ctrl+S hands a message to the chat's running turn, which takes it before
// its next model request (runtime/execution/steering). One it never takes
// comes back when the turn ends.
std::mutex steer_mutex;
std::map<std::string, std::vector<std::string>> steered_messages;

std::vector<json> take_steered(const std::string& chat) {
    std::vector<json> out;
    std::lock_guard<std::mutex> lock(steer_mutex);
    const auto found = steered_messages.find(chat);
    if (found == steered_messages.end())
        return out;
    for (const auto& text : found->second)
        out.push_back({{"role", "user"},
                       {"content", text},
                       {"harness", nebula::harness::steering_note()},
                       {"steered", true},
                       {"created_at_ms", message_timestamp_ms()}});
    steered_messages.erase(found);
    return out;
}

void hand_to_running_turn(const std::string& chat, const std::string& text) {
    static std::once_flag registered;
    std::call_once(registered, [] {
        nebula::runtime::add_steering_source(take_steered);
    });
    {
        std::lock_guard<std::mutex> lock(steer_mutex);
        steered_messages[chat].push_back(text);
    }
    nebula::runtime::announce_steering(chat);
}

std::vector<std::string> take_back_from_running_turn(const std::string& chat) {
    std::lock_guard<std::mutex> lock(steer_mutex);
    const auto found = steered_messages.find(chat);
    if (found == steered_messages.end())
        return {};
    auto texts = std::move(found->second);
    steered_messages.erase(found);
    return texts;
}

} // namespace
void save_queued_input(const std::string& chat, const std::deque<QueuedInput>& queued) {
    json pending = json::array();
    for (const auto& input : queued) {
        if (input.is_hook())
            pending.push_back({{"event", input.event}});
        else
            pending.push_back(input.text);
    }
    nebula::json_io::atomic_write_json(pending_path(chat), pending);
}
std::deque<QueuedInput> load_queued_input(const std::string& chat) {
    std::deque<QueuedInput> result;
    for (const auto& entry : nebula::json_io::load_array(pending_path(chat))) {
        if (entry.is_object() && entry.contains("event") && entry["event"].is_object())
            result.push_back(QueuedInput::hook(entry["event"]));
        else if (entry.is_string())
            result.push_back({entry.get<std::string>()});
        else if (entry.is_object() && entry.contains("text") && entry["text"].is_string())
            result.push_back({entry["text"].get<std::string>()}); // older files marked steered messages
    }
    return result;
}

bool conversation_screen_enabled() {
    return persistent_screen.load();
}

void set_conversation_screen(bool enabled) {
    if (enabled == persistent_screen.load())
        return;
    const auto snapshot = enabled ? TerminalSnapshot{} : terminal_snapshot();
    pause_terminal_capture(true);
    write_screen(enabled ? "\033[?1049h" : "\033[?1000l\033[?1006l\033[?7h\033[?25h\033[?1049l");
    if (!enabled)
        write_screen("\r\n" + snapshot.history);
    pause_terminal_capture(false);
    persistent_screen.store(enabled);
    set_background_conversation_screen(enabled);
    conversation_viewport = LiveViewport{};
}

char* read_conversation_input() {
    auto snapshot = terminal_snapshot();
    LiveDocument context;
    context.feed(snapshot.history);
    bool older_loaded = false;
    LiveScreenScope screen;
    char buffer[65536];
    linenoiseState editor{};
    const std::string marker = prompt_marker();
    if (linenoiseEditStart(&editor, STDIN_FILENO, STDOUT_FILENO, buffer, sizeof(buffer), marker.c_str()) != 0)
        return nullptr;
    int columns = 0, height = 0;
    size_t body_width = 0;
    std::vector<std::string> body;
    bool dirty = true;
    char* result = nullptr;
    while (!g_stop.load()) {
        const auto messages = capture_output([&] {
            flush_background_messages(nullptr);
            flush_pending_hook_renders(active_chat());
        });
        if (!messages.empty()) {
            pause_terminal_capture(false);
            observe_terminal_output(messages.data(), messages.size());
            pause_terminal_capture(true);
            context.feed(messages);
            body_width = 0;
            dirty = true;
        }
        winsize size{};
        ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
        const int next_columns = std::max(2, size.ws_col ? int(size.ws_col) : 80);
        const int next_height = std::max(2, size.ws_row ? int(size.ws_row) : 24);
        if (columns != next_columns || height != next_height || linenoiseTakeResize())
            dirty = true;
        columns = next_columns;
        height = next_height;
        editor.cols = columns;
        const size_t width = std::max(2, columns - 1);
        if (body_width != width) {
            body = context.rows(width + 1);
            if (context.trailing_empty() && !body.empty())
                body.pop_back();
            body_width = width;
        }
        LiveDocument draft;
        draft.feed(prompt_marker() + c(kUser) + live_plain(std::string(editor.buf, editor.pos)));
        const auto cursor = draft.cursor(width);
        draft.feed(live_plain(std::string(editor.buf + editor.pos, editor.len - editor.pos)));
        if (linenoiseCtrlCPending())
            draft.feed(std::string(c(kGray)) + "  [Press Ctrl+C again to exit]");
        auto input = draft.rows(width);
        while (input.size() <= cursor.first)
            input.push_back("");
        const size_t capacity = std::max(1, height / 3);
        const size_t start = cursor.first >= capacity ? cursor.first - capacity + 1 : 0;
        const size_t count = std::min(capacity, input.size() - start);
        // The captured transcript already includes the normal composer gap.
        const size_t available = size_t(height) - count;
        const size_t input_row = std::max(body.size(), available);
        conversation_viewport.update(input_row + count, size_t(height));
        if (dirty) {
            std::string output = "\033[?2026h\033[?7l\033[?25l\033[H\033[2J";
            const size_t begin = conversation_viewport.begin(), end = conversation_viewport.end();
            for (size_t i = begin; i < end; ++i) {
                const auto line = i < body.size() ? body[i] : i >= input_row ? input[start + i - input_row] : "";
                output += "\033[" + std::to_string(i - begin + 1) + ";1H" + line + "\033[0m";
            }
            const size_t cursor_row = input_row + cursor.first - start;
            if (begin <= cursor_row && cursor_row < end)
                output += "\033[" + std::to_string(cursor_row - begin + 1) + ";" + std::to_string(cursor.second + 1) + "H\033[?25h";
            output += "\033[?2026l";
            write_screen(output);
            dirty = false;
        }
        if (foreground_event_waiting(active_chat())) {
            // A hook or notice arrived for this chat: it runs first, and the
            // unfinished line comes back at the next prompt.
            linenoiseSetInitialText(std::string(editor.buf, editor.len).c_str());
            result = linenoiseInterrupted;
            break;
        }
        pollfd fd{STDIN_FILENO, POLLIN, 0};
        if (!linenoisePendingInput() && poll(&fd, 1, 100) <= 0)
            continue;
        if (fd.revents & (POLLHUP | POLLERR))
            break;
        const size_t previous_len = editor.len, previous_pos = editor.pos;
        result = linenoiseEditFeed(&editor);
        dirty = true;
        if (page_direction || wheel_direction) {
            const int direction = page_direction ? page_direction : wheel_direction;
            if (direction < 0 && !older_loaded && !snapshot.earlier.empty()) {
                context = LiveDocument{};
                context.feed(snapshot.earlier + snapshot.history);
                older_loaded = true;
                body_width = 0;
            }
            conversation_viewport.move(direction, page_direction ? size_t(std::max(1, height / 2)) : size_t(3));
            page_direction = wheel_direction = 0;
        } else if (editor.len != previous_len || editor.pos != previous_pos)
            conversation_viewport.follow();
        if (result != linenoiseEditMore)
            break;
        result = nullptr;
    }
    linenoiseEditStop(&editor);
    write_screen("\r");
    return result;
}

// What a running tool is doing, for its status line. A terminal call that
// waits says what it waits for, instead of looking like a running command.
static std::string running_tool_status(const std::string& name, const json& args, long long seconds) {
    const std::string elapsed = " · " + std::to_string(seconds) + "s";
    if (name == "terminal" && args.is_object()) {
        const std::string action = args.value("action", "");
        const std::string terminal = args.value("name", "");
        const bool timed = args.contains("timeout") && args["timeout"].is_number() && args["timeout"].get<double>() > 0;
        const bool until = args.contains("until") && args["until"].is_string() && !args["until"].get<std::string>().empty();
        if (action == "read" && timed)
            return (until ? "Waiting for '" + terminal + "' to print what it expects" : "Waiting for '" + terminal + "' to finish") +
                   elapsed;
        if (action == "send" || action == "start")
            return "Waiting for '" + (terminal.empty() ? std::string("the terminal") : terminal) + "' to reply" + elapsed;
    }
    return "Running" + elapsed;
}

namespace {
std::string start_tui_run(const Session& session, json messages, const std::string& revision,
                          const std::shared_ptr<EventChannel>& pipe) {
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    auto run = std::make_shared<RunService>(session.chat_name, "tui", "User message", "", cancel);
    run->expect_history_revision(revision);
    const auto id = run->id();
    if (!TaskSupervisor::instance().start(
            "tui:" + session.chat_name, [run, cancel, session, messages = std::move(messages), pipe]() mutable {
                TurnResult outcome{TurnStatus::Cancelled, "cancelled", ""};
                try {
                    if (run->acquire_lock_until([&] {
                            return cancel->load() || g_stop.load();
                        })) {
                        if (session.meta.kind == "subagent") {
                            const auto meta = update_session_meta(session.chat_name, [](SessionMeta& current) {
                                current.terminal = false;
                                current.status = "working";
                                current.completion_id.clear();
                            });
                            if (meta)
                                SessionManager::instance().set_meta(session.chat_name, *meta);
                        }
                        RunService::RequestOptions options;
                        options.checkpoints = true;
                        options.snapshot_defaults = false;
                        auto request = run->prepare(messages, session, cancel.get(), make_live_run_callbacks(pipe), options);
                        request.on_compaction_start = [pipe] {
                            pipe->push({{"type", "compaction_start"}});
                        };
                        pipe->push({{"type", "live_run_start"}, {"run_id", run->id()}, {"history_size", messages.size()}});
                        outcome = run->execute(std::move(request));
                        run->save(messages);
                    }
                } catch (const std::exception& error) {
                    outcome = {TurnStatus::Failed, "runtime_error", error.what()};
                    pipe->push({{"type", "error"}, {"content", error.what()}});
                }
                if (session.meta.kind == "subagent") {
                    bool transitioned = false;
                    const auto meta = update_session_meta(session.chat_name, [&](SessionMeta& current) {
                        if (!current.terminal) {
                            transitioned = true;
                            for (auto it = messages.rbegin(); it != messages.rend(); ++it)
                                if (it->value("role", "") == "assistant" && it->contains("content") && (*it)["content"].is_string()) {
                                    current.summary = (*it)["content"].get<std::string>().substr(0, 2000);
                                    break;
                                }
                            finish_subagent_meta(current, outcome.completed(), cancel->load(), outcome.error, outcome.error_code);
                        }
                    });
                    if (meta) {
                        SessionManager::instance().set_meta(session.chat_name, *meta);
                        if (transitioned)
                            notify_subagent_parent(session.chat_name, *meta);
                    }
                }
                pipe->push({{"type", "tui_run_end"},
                            {"run_id", run->id()},
                            {"status", outcome.status == TurnStatus::Cancelled ? "cancelled"
                                       : outcome.completed()                   ? "done"
                                                                               : "failed"},
                            {"error", outcome.error}});
                pipe->complete_turn();
                run->finish(outcome);
            })) {
        pipe->push({{"type", "tui_run_end"}, {"run_id", id}, {"status", "failed"}, {"error", "Runtime is shutting down."}});
        run->finish("failed");
    }
    return id;
}

TurnResult view_live_run(const Session& session, const std::string& run_id, const std::shared_ptr<EventChannel>& pipe,
                         const std::shared_ptr<EventChannel::Reader>& reader, json& messages, std::deque<QueuedInput>& queued,
                         std::string& history_revision, bool attached) {
    // One owner of terminal output; the worker publishes presentation callbacks.
    std::mutex event_mutex, input_mutex;
    std::vector<std::string> sending_steers; // steered, not yet shown in the transcript (input_mutex)
    struct RenderEvent {
        std::function<void()> render;
        std::string text;
        bool reasoning = false;
        size_t offset = 0;
    };
    std::deque<RenderEvent> events;
    auto publish = [&](std::function<void()> event) {
        std::lock_guard<std::mutex> lock(event_mutex);
        events.push_back({std::move(event), {}, false, 0});
    };
    auto persist_input = [&] {
        save_queued_input(session.chat_name, queued);
    };
    TurnStreamRenderer renderer;
    bool thinking = true;
    std::string thinking_label = "Thinking";
    std::string preparing_tool;
    auto thinking_since = std::chrono::steady_clock::now();
    RunCallbacks callbacks;
    bool cancel_requested = false;
    auto request_cancel = [&] {
        cancel_requested = true;
        RunRegistry::instance().cancel(run_id);
    };
    g_cancel.store(false);
    auto compaction_started = [&] {
        publish([&] {
            thinking = true;
            thinking_since = std::chrono::steady_clock::now();
        });
    };
    callbacks.on_request_start = [&] {
        publish([&] {
            preparing_tool.clear();
            thinking_label = "Thinking";
            thinking = true;
            thinking_since = std::chrono::steady_clock::now();
        });
    };
    callbacks.on_retry = [&](int attempt, int total, const std::string& error) {
        publish([&, attempt, total, error] {
            thinking = true;
            thinking_label = "Retrying request (" + std::to_string(attempt) + "/" + std::to_string(total) + ")";
            if (error.find("Timeout") != std::string::npos || error.find("timeout") != std::string::npos)
                thinking_label += " — transport timed out";
        });
    };
    // Set when a steer echo closed the answer's line before the cut request ended.
    bool steer_closed_line = false;
    callbacks.on_request_end = [&](bool, const std::string& text) {
        publish([&, text] {
            thinking = false;
            thinking_label = "Thinking";
            renderer.finish(false, steer_closed_line ? "\n" : text);
            steer_closed_line = false;
        });
    };
    auto publish_text = [&](std::string text, bool reasoning) {
        if (text.empty())
            return;
        // Complete reasoning headings used to receive a presentation newline.
        if (reasoning && text.size() > 4 && text.rfind("**", 0) == 0 && text.compare(text.size() - 2, 2, "**") == 0 &&
            text.find('\n') == std::string::npos)
            text += '\n';
        std::lock_guard<std::mutex> lock(event_mutex);
        events.push_back({{}, std::move(text), reasoning, 0});
    };
    callbacks.on_text = [&](const std::string& text) {
        publish_text(text, false);
    };
    callbacks.on_tool_start = [&](const std::string& name) {
        publish([&, name] {
            preparing_tool = tool_display_label(name);
            thinking = true;
            thinking_label = "Thinking";
            thinking_since = std::chrono::steady_clock::now();
        });
    };
    callbacks.on_thinking = [&](const std::string& text) {
        publish_text(text, true);
    };
    callbacks.on_error = [&](const std::string& text) {
        publish([&, text] {
            thinking = false;
            renderer.error(text);
        });
    };
    // Accessed only by queued render events on the UI thread.
    bool dirty = true;
    std::optional<ToolCallbackEvent> pending_tool;
    std::map<std::string, bool> previewed_edits;
    LiveDocument active_tool_output;
    std::string tool_approval;
    auto tool_started = std::chrono::steady_clock::now();
    long long tool_seconds = -1;
    bool tool_waiting = false;
    std::string dismissed_approval;
    std::map<std::string, bool> tool_carriage_return;
    std::map<std::string, std::string> tool_partial;
    callbacks.on_tool_call_event = [&](const ToolCallbackEvent& call) {
        publish([&, call] {
            dirty = true;
            pending_tool = call;
            tool_approval.clear();
            thinking = false;
            active_tool_output = LiveDocument{};
            tool_started = std::chrono::steady_clock::now();
            tool_seconds = -1;
        });
    };
    callbacks.on_tool_output = [&](const std::string&, const std::string& id, const std::string& text) {
        publish([&, id, text] {
            std::string clean;
            auto& partial = tool_partial[id];
            partial += text;
            std::size_t end = 0;
            for (; end < partial.size();) {
                const auto ch = static_cast<unsigned char>(partial[end]);
                const auto length = std::size_t(ch < 128 ? 1 : ch < 224 ? 2 : ch < 240 ? 3 : 4);
                if (end + length > partial.size())
                    break;
                if (ch == '\r')
                    clean += '\n';
                else if (ch == '\n') {
                    if (!tool_carriage_return[id])
                        clean += '\n';
                } else if (ch == '\t' || ch >= 32)
                    clean += partial.substr(end, length);
                tool_carriage_return[id] = ch == '\r';
                end += length;
            }
            partial.erase(0, end);
            if (clean.empty())
                return;
            active_tool_output.feed(std::string(c(kGray)) + clean);
            dirty = true;
        });
    };
    callbacks.on_notice = [&](const json& message) {
        publish([&, message] {
            render_notice_message(message);
        });
    };
    // Ctrl+S echoes a steered message at once; when the turn takes it, the
    // steered event finds it already shown.
    std::deque<std::string> echoed_steers;
    // Sent while a tool runs: shown under its finished row, which the live
    // area is still drawing (a steered bash command moves aside within ms).
    std::vector<std::string> steers_after_tool;
    auto echo_steer = [&](const std::string& text) {
        {
            std::lock_guard<std::mutex> lock(input_mutex);
            const auto sending = std::find(sending_steers.begin(), sending_steers.end(), text);
            if (sending != sending_steers.end())
                sending_steers.erase(sending);
        }
        renderer.finish(false, "");
        std::cout << "\r\n";
        render_user_message(text);
        dirty = true;
    };
    callbacks.on_steer = [&](const json& message) {
        publish([&, message] {
            const std::string text = message.value("content", "");
            steer_closed_line = false; // the turn took it: later requests close their own lines
            const auto shown = std::find(echoed_steers.begin(), echoed_steers.end(), text);
            if (shown != echoed_steers.end()) {
                echoed_steers.erase(shown);
                return;
            }
            echo_steer(text);
        });
    };
    callbacks.on_tool_result_event = [&](const ToolCallbackEvent& call) {
        publish([&, call] {
            render_tool_call_result(call.name, call.args, call.result, false, tool_approval, previewed_edits[call.id]);
            for (const auto& text : steers_after_tool)
                echo_steer(text);
            steers_after_tool.clear();
            tool_approval.clear();
            previewed_edits.erase(call.id);
            pending_tool.reset();
            active_tool_output = LiveDocument{};
            tool_partial.erase(call.id);
            tool_carriage_return.erase(call.id);
        });
    };

    if (!persistent_screen)
        align_terminal_cursor(linenoiseQueryCursorRow(80));
    const auto previous_screen = terminal_snapshot();
    LiveDocument context;
    if (!previous_screen.history.empty())
        context.feed(previous_screen.visible);
    else
        context.feed(capture_output([&] {
            render_recent_messages(messages, messages.size());
        }));
    // Only older saved messages that weren't part of the native resume recap
    // are added on demand. Current errors and command output stay in the view.
    std::string saved_history = previous_screen.earlier + previous_screen.history;
    bool history_loaded = false;
    char buffer[65536];
    linenoiseState editor{};
    set_prompt_mode(session.security_mode);
    const std::string prompt = prompt_marker();
    LiveScreenScope screen;
    if (linenoiseEditStart(&editor, STDIN_FILENO, STDOUT_FILENO, buffer, sizeof(buffer), prompt.c_str()) != 0) {
        return {TurnStatus::Failed, "terminal_input", "Could not open the live composer."};
    }
    tui::push_hook_render_suppression();
    struct HookGuard {
        ~HookGuard() {
            tui::pop_hook_render_suppression();
        }
    } hook_guard;
    LiveDocument document;
    LiveViewport viewport = persistent_screen ? conversation_viewport : LiveViewport{};
    size_t body_capacity = 0, body_total = 0, tail_rows = 1, transient_rows = 0;
    std::vector<std::string> context_rows;
    size_t context_width = 0, response_width = 0;
    std::vector<std::string> response_rows;
    auto load_history = [&] {
        if (history_loaded)
            return;
        context = LiveDocument{};
        context.feed(saved_history);
        std::string{}.swap(saved_history);
        history_loaded = true;
        context_width = 0;
    };
    std::string input_hint;
    auto hint_until = std::chrono::steady_clock::time_point{};
    auto dimensions = [] {
        winsize size{};
        ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
        return std::pair<int, int>{std::max(2, size.ws_col ? int(size.ws_col) : 80), std::max(2, size.ws_row ? int(size.ws_row) : 24)};
    };
    auto queue_lines = [&] {
        std::vector<std::string> lines;
        const auto [cols, rows] = dimensions();
        std::lock_guard<std::mutex> lock(input_mutex);
        if (queued.empty() && sending_steers.empty())
            return lines;
        const size_t capacity = std::max(1, std::min(5, rows / 3 + 1));
        lines.push_back(queue_preview(queued.empty() ? std::string("Sending into the running turn…")
                                                     : "[Ctrl + S] to steer · [Ctrl + Y] to unqueue · " +
                                                           std::to_string(queued.size()) + " queued",
                                      cols - 2));
        // A steered message keeps its row until it shows in the transcript, so
        // the screen does not drop and rise again around it.
        for (size_t i = 0; i < sending_steers.size() && lines.size() < capacity; ++i)
            lines.push_back(queue_preview("  ↳ sending: " + sending_steers[i], cols - 2));
        for (size_t i = 0; i < queued.size() && lines.size() < capacity; ++i)
            lines.push_back(queue_preview("  " + std::to_string(i + 1) + ". " + queued[i].text, cols - 2));
        if (queued.size() + 1 > capacity && capacity > 2)
            lines.back() = queue_preview("  ↓ " + std::to_string(queued.size() - capacity + 2) + " more", cols - 2);
        return lines;
    };
    auto prepare_body = [&](size_t width) {
        if (context_width != width) {
            context_rows = context.rows(width + 1);
            if (context.trailing_empty() && !context_rows.empty())
                context_rows.pop_back();
            context_width = width;
        }
        if (response_width != width) {
            response_rows = document.rows(width);
            if (!response_rows.empty() &&
                (document.trailing_empty() || (response_rows.size() == 1 && response_rows.front() == "\033[0m")))
                response_rows.pop_back();
            response_width = width;
        }
        return context_rows.size() + response_rows.size();
    };
    auto append_body = [&](std::vector<std::string>& rows, size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i)
            rows.push_back(i < context_rows.size() ? context_rows[i] : response_rows[i - context_rows.size()]);
    };
    // Every row is addressed explicitly. Autowrap stays disabled for the entire
    // live screen, so a resize cannot create soft-wrapped transcript fragments.
    auto paint = [&](const std::vector<std::string>& rows, size_t cursor_row, size_t cursor_col, bool cursor_visible = true) {
        std::string output = "\033[?2026h\033[?7l\033[?25l\033[H\033[2J";
        for (size_t i = 0; i < rows.size(); ++i)
            output += "\033[" + std::to_string(i + 1) + ";1H" + rows[i] + "\033[0m";
        if (cursor_visible)
            output += "\033[" + std::to_string(cursor_row + 1) + ";" + std::to_string(cursor_col + 1) + "H\033[?25h";
        output += "\033[?2026l";
        write_screen(output);
    };
    auto redraw = [&](int frame) {
        const auto [columns, height] = dimensions();
        const size_t width = std::max(2, columns - 1);
        LiveDocument draft;
        draft.feed(prompt_marker() + c(kUser) + live_plain(std::string(editor.buf, editor.pos)));
        const auto [draft_row, draft_col] = draft.cursor(width);
        draft.feed(live_plain(std::string(editor.buf + editor.pos, editor.len - editor.pos)));
        auto input = draft.rows(width);
        const auto [end_row, end_col] = draft.cursor(width);
        if (!input_hint.empty() && end_row < input.size() && end_col + 2 < width) {
            // This is presentation only: do not append hint text to the draft,
            // move its cursor, or wrap the hint into a new composer row.
            input[end_row] += std::string(c(kGray)) + "  " + queue_preview(input_hint, width - end_col - 3) + c(kReset);
        }
        while (input.size() <= draft_row)
            input.push_back("");
        const size_t input_capacity = std::max(1, height / 3);
        const size_t input_start = draft_row >= input_capacity ? draft_row - input_capacity + 1 : 0;
        const size_t input_count = std::min(input_capacity, input.size() - input_start);
        std::vector<std::string> footer{""};
        for (const auto& line : queue_lines())
            footer.push_back(std::string(c(kGray)) + line + c(kReset));
        std::string thinking_row;
        if (frame >= 0) {
            static const char* frames[] = {"✵", "✴", "✸", "✹", "✸", "✴"};
            const auto animation = std::string(frames[frame % 6]) + " " + thinking_label + std::string(frame / 2 % 3 + 1, '.');
            thinking_row = preparing_tool.empty() ? std::string(c(kBlue)) + animation + c(kReset)
                                                  : std::string(c(kBlue)) + "[tool] " + c(kWhite) + preparing_tool + "(" + c(kBlue) +
                                                        animation + c(kWhite) + ")" + c(kReset);
        }
        // Always leave space for the input, even in a very short terminal.
        const size_t footer_capacity = size_t(height) - input_count;
        if (footer.size() > footer_capacity)
            footer.resize(footer_capacity);
        const size_t available = size_t(height) - footer.size() - input_count;
        const size_t transcript_rows = prepare_body(width);
        std::vector<std::string> transient;
        if (pending_tool) {
            LiveDocument header;
            const std::string status = cancel_requested ? "Cancelling"
                                       : tool_waiting   ? "Awaiting permission"
                                                        : running_tool_status(pending_tool->name, pending_tool->args, tool_seconds);
            header.feed(capture_output([&] {
                render_tool_call_pending(pending_tool->name, pending_tool->args, status);
            }));
            transient = header.rows(width);
            // Long arguments remain on one terminal row.
            if (transient.size() > 1)
                transient.resize(1);
            LiveDocument detail;
            detail.feed(tool_approval);
            auto details = detail.rows(width);
            if (detail.trailing_empty() && !details.empty())
                details.pop_back();
            if (!tool_approval.empty())
                transient.insert(transient.end(), details.begin(), details.end());
            auto preview = active_tool_output.rows(std::max(size_t(2), width - 2));
            if (active_tool_output.trailing_empty() && !preview.empty())
                preview.pop_back();
            if (preview.size() > 4)
                transient.push_back(std::string(c(kGray)) + "  …" + c(kReset));
            const size_t start = preview.size() > 4 ? preview.size() - 4 : 0;
            for (size_t i = start; i < preview.size(); ++i)
                transient.push_back(std::string(c(kGray)) + "  " + preview[i] + c(kReset));
        } else if (!thinking_row.empty())
            transient.push_back(thinking_row);
        // The composer is part of the scrollable document, not a fixed footer.
        transient_rows = transient.size();
        const size_t footer_row = std::max(transcript_rows + transient_rows, available);
        const size_t input_row = footer_row + footer.size();
        tail_rows = footer.size() + input_count;
        body_total = input_row + input_count;
        body_capacity = size_t(height);
        viewport.update(body_total, body_capacity);
        const size_t begin = viewport.begin(), end = viewport.end();
        std::vector<std::string> rows;
        rows.reserve(end - begin);
        for (size_t i = begin; i < end; ++i) {
            if (i < transcript_rows)
                append_body(rows, i, i + 1);
            else if (i < transcript_rows + transient.size())
                rows.push_back(transient[i - transcript_rows]);
            else if (i < footer_row)
                rows.push_back("");
            else if (i < input_row)
                rows.push_back(footer[i - footer_row]);
            else
                rows.push_back(input[input_start + i - input_row]);
        }
        const size_t cursor_row = input_row + draft_row - input_start;
        const bool visible = begin <= cursor_row && cursor_row < end;
        paint(rows, visible ? cursor_row - begin : 0, draft_col, visible);
        dirty = false;
    };
    auto last_typing = std::chrono::steady_clock::now();
    std::vector<std::string> previous_queue;
    auto previous_dimensions = dimensions();
    int spinner_frame = -2;
    std::deque<RenderEvent> presentation;
    bool flush_backlog = false; // reveal received text at once (a steer echo follows it)
    size_t backlog = 0;
    StreamPacer pacer;
    auto previous_tick = std::chrono::steady_clock::now();
    std::optional<TurnResult> finished_result;
    const bool scroll_on_end = session.scroll_chat_on_turn_end.value_or(load_config().value("scroll_chat_on_turn_end", false));
    bool detached = false;
    bool stream_ended = false;
    TurnResult outcome{TurnStatus::Completed, "", ""};
    while (true) {
        if (g_cancel.load() || g_stop.load())
            request_cancel();
        for (;;) {
            const auto next = pipe->pop(*reader, std::chrono::milliseconds(0));
            if (next.state != EventChannel::Read::State::Event)
                break;
            const auto& event = *next.event;
            if (event.kind() == SessionEvent::Kind::Text) {
                callbacks.on_text(event.text());
                continue;
            }
            if (event.kind() == SessionEvent::Kind::Thinking) {
                callbacks.on_thinking(event.text());
                continue;
            }
            const auto& data = event.data();
            const auto type = data.value("type", "");
            if (attached && (type == "live_run_start" || type == "background_start") && data.contains("history_size")) {
                const auto count = std::min(messages.size(), data.value("history_size", messages.size()));
                json initial = json::array();
                for (size_t i = 0; i < count; ++i)
                    initial.push_back(messages[i]);
                context = LiveDocument{};
                context.feed(capture_output([&] {
                    render_recent_messages(initial, initial.size());
                }));
                context_width = 0;
            } else if (type == "request_start")
                callbacks.on_request_start();
            else if (type == "request_end")
                callbacks.on_request_end(data.value("ok", true), data.value("content", ""));
            else if (type == "retry")
                callbacks.on_retry(data.value("attempt", 0), data.value("total", 0), data.value("error", ""));
            else if (type == "error")
                callbacks.on_error(data.value("content", ""));
            else if (type == "tool_start")
                callbacks.on_tool_start(data.value("name", ""));
            else if (type == "compaction_start")
                compaction_started();
            else if (type == "notice")
                callbacks.on_notice(data.at("message"));
            else if (type == "steered")
                callbacks.on_steer(data.at("message"));
            else if (type == "tool_output")
                callbacks.on_tool_output(data.value("name", ""), data.value("id", ""), data.value("content", ""));
            else if (type == "tool_call" || type == "tool_result") {
                ToolCallbackEvent call;
                call.name = data.value("name", "");
                call.id = data.value("id", "");
                call.item_id = data.value("item_id", "");
                call.args = data.value("args", json::object());
                call.result = data.value("result", json::object());
                if (type == "tool_call")
                    callbacks.on_tool_call_event(call);
                else
                    callbacks.on_tool_result_event(call);
            } else if (type == "tui_run_end" && data.value("run_id", "") == run_id) {
                stream_ended = true;
                const auto status = data.value("status", "done");
                outcome = {status == "cancelled" ? TurnStatus::Cancelled
                           : status == "failed"  ? TurnStatus::Failed
                                                 : TurnStatus::Completed,
                           "", data.value("error", "")};
            }
        }
        bool running = false;
        for (const auto& info : RunRegistry::instance().snapshot())
            if (info.run_id == run_id)
                running = true;
        const bool worker_done = stream_ended || !running;
        std::deque<RenderEvent> ready;
        {
            std::lock_guard<std::mutex> lock(event_mutex);
            ready.swap(events);
        }
        for (auto& event : ready) {
            backlog += character_count(event.text);
            presentation.push_back(std::move(event));
        }
        std::optional<RunInfo> approval;
        for (const auto& info : RunRegistry::instance().snapshot())
            if (info.run_id == run_id && info.status == "needs_input")
                approval = info;
        const auto now = std::chrono::steady_clock::now();
        if (!input_hint.empty() && now >= hint_until) {
            input_hint.clear();
            dirty = true;
        }
        if (linenoiseTakeResize() || dimensions() != previous_dimensions)
            dirty = true;
        const double seconds = std::chrono::duration<double>(now - previous_tick).count();
        previous_tick = now;
        size_t characters = cancel_requested || flush_backlog ? backlog : pacer.advance(backlog, seconds);
        flush_backlog = false;
        const auto output = capture_output([&] {
            while (!presentation.empty()) {
                auto& event = presentation.front();
                if (event.render) {
                    event.render();
                    presentation.pop_front();
                    continue;
                }
                if (!characters)
                    break;
                thinking = false;
                const size_t end = character_prefix(event.text, event.offset, characters);
                const auto fragment = event.text.substr(event.offset, end - event.offset);
                const size_t consumed = character_count(fragment);
                if (event.reasoning)
                    renderer.thinking(fragment);
                else
                    renderer.text(fragment);
                event.offset = end;
                characters -= consumed;
                backlog -= consumed;
                if (event.offset == event.text.size())
                    presentation.pop_front();
            }
        });
        if (!output.empty()) {
            document.feed(output);
            response_width = 0;
            dirty = true;
        }
        if (pending_tool && approval)
            tool_started = now;
        const auto running_seconds = pending_tool ? std::chrono::duration_cast<std::chrono::seconds>(now - tool_started).count() : -1;
        if (running_seconds != tool_seconds || tool_waiting != approval.has_value())
            dirty = true;
        tool_seconds = running_seconds;
        tool_waiting = approval.has_value();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - thinking_since).count();
        const int frame = !approval && thinking && elapsed >= 150 ? int(elapsed / 300) : -1;
        const auto previews = queue_lines();
        if (frame != spinner_frame || previews != previous_queue)
            dirty = true;
        if (dirty)
            redraw(frame);
        spinner_frame = frame;
        previous_queue = previews;
        previous_dimensions = dimensions();
        pollfd pending{STDIN_FILENO, POLLIN, 0};
        if (approval && approval->input_prompt != dismissed_approval && presentation.empty() && !editor.bracketed_paste &&
            now - last_typing >= std::chrono::seconds(2) && !linenoisePendingInput() && poll(&pending, 1, 0) == 0 &&
            !cancel_requested) {
            const std::string saved_draft(editor.buf, editor.len);
            const size_t position = editor.pos;
            tool_approval += capture_output([&] {
                render_tool_approval_context(approval->input_prompt, pending_tool ? pending_tool->name : "",
                                             pending_tool ? pending_tool->args : json::object());
            });
            response_width = 0;
            if (pending_tool && pending_tool->name == "edit_file")
                previewed_edits[pending_tool->id] = true;
            linenoiseEditStop(&editor);
            // The shared picker owns input while approval is focused. Disable
            // mouse reporting so wheel coordinates cannot select a numbered row.
            write_screen("\033[?1000l\033[?1006l");
            const auto [columns, height] = dimensions();
            const size_t width = std::max(2, columns - 1);
            const size_t total = prepare_body(width);
            std::vector<std::string> view;
            LiveDocument tool;
            tool.feed(capture_output([&] {
                          if (pending_tool)
                              render_tool_call_pending(pending_tool->name, pending_tool->args, "Awaiting permission");
                      }) +
                      "\r\n" + tool_approval);
            auto tool_rows = tool.rows(width);
            if (tool.trailing_empty() && !tool_rows.empty())
                tool_rows.pop_back();
            const size_t reserve = std::min(size_t(height), approval->input_options.size() + 3);
            const size_t capacity = size_t(height) - reserve;
            const size_t history_count = std::min(total, capacity > tool_rows.size() ? capacity - tool_rows.size() : 0);
            append_body(view, total - history_count, total);
            const size_t tool_start = tool_rows.size() > capacity ? tool_rows.size() - capacity : 0;
            view.insert(view.end(), tool_rows.begin() + tool_start, tool_rows.end());
            const size_t visible = view.size();
            paint(view, visible, 0);
            const int choice = select("", approval->input_options, false, true, [&] {
                if (g_stop.load())
                    request_cancel();
                return cancel_requested;
            });
            if (choice < 0) {
                dismissed_approval = approval->input_prompt;
                input_hint = "Approval pending. Reopen this chat with /chats to answer.";
                hint_until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            } else
                tool_approval += std::string(c(kGray)) + "  " + std::to_string(choice + 1) + ". " + approval->input_options[choice] +
                                 c(kReset) + "\r\n";
            response_width = 0;
            if (choice >= 0)
                RunRegistry::instance().respond_input(run_id, choice);
            write_screen("\033[?1000h\033[?1006h");
            linenoiseSetInitialText(saved_draft.c_str());
            linenoiseEditStart(&editor, STDIN_FILENO, STDOUT_FILENO, buffer, sizeof(buffer), prompt.c_str());
            editor.pos = std::min(position, editor.len);
            dirty = true;
            last_typing = std::chrono::steady_clock::now();
            previous_tick = last_typing;
            continue;
        }
        // Hooks for this chat join the queue as they arrive, after anything
        // the user queued before them.
        while (auto event = take_foreground_event(session.chat_name)) {
            std::lock_guard<std::mutex> lock(input_mutex);
            queued.push_back(QueuedInput::hook(*event));
            persist_input();
            dirty = true;
        }
        if (worker_done && presentation.empty()) {
            if (!finished_result) {
                finished_result = outcome;
                if (cancel_requested)
                    finished_result->status = TurnStatus::Cancelled;
                if (finished_result->status == TurnStatus::Failed && finished_result->error_code == "runtime_error") {
                    document.feed(capture_output([&] {
                        renderer.finish(false, "");
                        renderer.error(finished_result->error);
                    }));
                    response_width = 0;
                }
                thinking = false;
                preparing_tool.clear();
                dirty = true;
            }
            // Preserve a reviewer's live viewport while idle. The turn itself
            // is already finished; Enter/Cancel hands input back to the app.
            if (scroll_on_end || viewport.following() || !queued.empty() || g_stop.load() || cancel_requested)
                break;
        }
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (!linenoisePendingInput() && poll(&input, 1, backlog ? 8 : 50) <= 0) {
            if (g_stop.load()) {
                if (finished_result)
                    break;
                request_cancel();
            }
            continue;
        }
        if (input.revents & (POLLHUP | POLLERR)) {
            if (finished_result)
                break;
            request_cancel();
            continue;
        }
        if (!(input.revents & POLLIN) && !linenoisePendingInput())
            continue;
        char next;
        if (linenoiseReadInput(&next, 1) != 1)
            continue;
        last_typing = std::chrono::steady_clock::now();
        if (next == 25 && !editor.bracketed_paste) {
            viewport.follow();
            std::lock_guard<std::mutex> lock(input_mutex);
            // Only the user's own messages come back for editing; queued hooks stay.
            const auto own = std::find_if(queued.rbegin(), queued.rend(), [](const QueuedInput& item) {
                return !item.is_hook();
            });
            if (own != queued.rend()) {
                if (editor.len)
                    input_hint = "Send or clear your draft before unqueuing.";
                else if (own->text.size() > editor.buflen)
                    input_hint = "Message is too long to edit here.";
                else {
                    const auto& text = own->text;
                    std::copy(text.begin(), text.end(), editor.buf);
                    editor.len = editor.pos = text.size();
                    editor.buf[editor.len] = '\0';
                    editor.in_completion = 0;
                    queued.erase(std::next(own).base());
                    persist_input();
                    input_hint.clear();
                }
                hint_until = last_typing + std::chrono::seconds(3);
                dirty = true;
            }
            continue;
        }
        input_hint.clear();
        if (next == 19 && !editor.bracketed_paste) {
            viewport.follow();
            std::lock_guard<std::mutex> lock(input_mutex);
            // Steering hands the user's first queued message to the running
            // turn, as Steer does on the web: nothing is stopped.
            const auto own = std::find_if(queued.begin(), queued.end(), [](const QueuedInput& item) {
                // Local commands (/…) and shell input (!…) run after the turn.
                return !item.is_hook() && !item.text.empty() && item.text[0] != '/' && item.text[0] != '!';
            });
            if (own != queued.end()) {
                const std::string text = own->text;
                queued.erase(own);
                sending_steers.push_back(text);
                persist_input();
                // Shown now, after the text already received; the turn cuts its
                // answer or moves a running command aside to take it.
                flush_backlog = true;
                publish([&, text] {
                    echoed_steers.push_back(text);
                    if (pending_tool) {
                        steers_after_tool.push_back(text);
                        return;
                    }
                    echo_steer(text);
                    steer_closed_line = true;
                });
                hand_to_running_turn(session.chat_name, text);
            }
            dirty = true;
            continue;
        }
        if (next == 3 && !editor.bracketed_paste) {
            if (finished_result)
                break;
            request_cancel();
            continue;
        }
        const bool external_editor = next == 7 && !editor.bracketed_paste;
        if (external_editor)
            screen.leave();
        const size_t previous_len = editor.len, previous_pos = editor.pos;
        char* line = linenoiseEditFeedChar(&editor, next);
        if (external_editor)
            screen.enter();
        dirty = true;
        if (page_direction || wheel_direction) {
            const int direction = page_direction ? page_direction : wheel_direction;
            if (direction < 0)
                load_history();
            const auto [columns, height] = dimensions();
            body_total = std::max(prepare_body(std::max(2, columns - 1)) + transient_rows,
                                  size_t(height) - std::min(size_t(height), tail_rows)) +
                         tail_rows;
            viewport.update(body_total, body_capacity);
            viewport.move(direction, page_direction ? size_t(std::max(1, height / 2)) : size_t(3));
            page_direction = wheel_direction = 0;
        } else {
            if (editor.len != previous_len || editor.pos != previous_pos)
                viewport.follow();
            last_typing = std::chrono::steady_clock::now();
        }
        if (line == linenoiseEditMore)
            continue;
        if (!line) {
            if (finished_result)
                break;
            request_cancel();
            continue;
        }
        const std::string input_text = line;
        linenoiseFree(line);
        linenoiseEditStop(&editor);
        if (!input_text.empty() && input_text[0] == '/' && input_text != "/stop" && input_text.rfind("/queue ", 0) != 0) {
            if (command_available_while_running(input_text)) {
                screen.leave();
                linenoiseSetOutputCallback(nullptr);
                auto snapshot = load_chat_snapshot(session.chat_name);
                const auto first_space = input_text.find(' ');
                const auto command = input_text.substr(0, first_space);
                bool hold_output = command != "/chats";
                if (command == "/terminal" || command == "/terminals") {
                    const auto arguments = first_space == std::string::npos ? "" : input_text.substr(first_space + 1);
                    hold_output = !terminal_command(session.chat_name, arguments);
                } else {
                    dispatch_live_command(input_text, snapshot.messages, snapshot.revision);
                }
                if (active_chat() != session.chat_name) {
                    detached = true;
                    editor.len = editor.pos = 0;
                    editor.buf[0] = '\0';
                    break;
                }
                if (command == "/chats")
                    dismissed_approval.clear();
                if (hold_output) {
                    std::cout << c(kGray) << "[press any key to return]" << c(kReset) << std::flush;
                    char ignored;
                    (void)linenoiseReadInput(&ignored, 1);
                }
                linenoiseSetOutputCallback(silent_editor_output);
                screen.enter();
            } else {
                std::lock_guard<std::mutex> lock(input_mutex);
                queued.push_back({input_text});
                persist_input();
                input_hint = "Command deferred until this turn finishes.";
                hint_until = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            }
            dirty = true;
            linenoiseEditStart(&editor, STDIN_FILENO, STDOUT_FILENO, buffer, sizeof(buffer), prompt.c_str());
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(input_mutex);
            if (input_text == "/stop" && !finished_result)
                request_cancel();
            else if (!input_text.empty()) {
                queued.push_back({input_text.rfind("/queue ", 0) == 0 ? input_text.substr(7) : input_text});
                persist_input();
            }
        }
        linenoiseHistoryAdd(input_text.c_str());
        linenoiseHistorySave((nebula_dir() + "/history").c_str());
        linenoiseEditStart(&editor, STDIN_FILENO, STDOUT_FILENO, buffer, sizeof(buffer), prompt.c_str());
    }
    if (persistent_screen)
        conversation_viewport = viewport;
    const auto result = finished_result ? *finished_result : outcome;
    // Steered messages the turn ended before taking run next as plain
    // messages; after leaving the chat, the runtime queue hands them on.
    const auto unclaimed = take_back_from_running_turn(session.chat_name);
    if (!detached) {
        for (auto it = unclaimed.rbegin(); it != unclaimed.rend(); ++it)
            queued.push_front({*it});
        if (!unclaimed.empty())
            persist_input();
        auto snapshot = load_chat_snapshot(session.chat_name);
        messages = std::move(snapshot.messages);
        history_revision = std::move(snapshot.revision);
    } else {
        for (const auto& text : unclaimed)
            steer_queued_message(session.chat_name, enqueue_user_message(session.chat_name, text));
        // User messages continue in the runtime queue after we leave. Deferred
        // local commands stay persisted until this chat is viewed again.
        for (auto it = queued.begin(); it != queued.end();) {
            if (!it->is_hook() && !it->text.empty() && it->text[0] != '/') {
                enqueue_user_message(session.chat_name, it->text);
                it = queued.erase(it);
            } else
                ++it;
        }
    }
    const std::string draft(editor.buf, editor.len);
    linenoiseEditStop(&editor);
    screen.leave(true);
    linenoiseSetOutputCallback(nullptr);
    // Native mode needs a scrollback commit. Persistent mode already displays
    // the response: replaying it at the bottom scrolls that frame away before
    // the idle composer can paint. Update only the logical transcript there.
    const auto commit = [&](const std::string& text) {
        if (persistent_screen)
            observe_terminal_output(text.data(), text.size());
        else
            write_screen(text);
    };
    if (!detached)
        commit(document.committed(cancel_requested));
    if (!detached && cancel_requested)
        commit(std::string(c(kGray)) + "[Stopped - partial response saved]" + c(kReset) + "\r\n");
    // The idle composer already has its separation row, matching the existing
    // app contract; queued turns add their own separation before the user echo.
    if (!detached && queued.empty())
        commit("\r\n");
    if (!detached && queued.empty() && !persistent_screen) {
        linenoiseSetOutputCallback(nullptr);
        editor.cols = dimensions().first;
        editor.oldrows = 0;
        editor.oldrpos = 1;
        linenoiseShow(&editor);
        if (editor.oldrpos > 1)
            write_screen("\033[" + std::to_string(editor.oldrpos - 1) + "A");
        // Leave the visible cursor after the prompt. The next linenoise redraw
        // starts with its own carriage return; rewinding here flashes before >.
    }
    {
        std::lock_guard<std::mutex> lock(input_mutex);
        if (!draft.empty())
            linenoiseSetInitialText(draft.c_str());
        linenoiseSetInitialPaste(editor.bracketed_paste);
        save_queued_input(session.chat_name, queued);
    }
    write_screen("\033[?2026l");
    return result;
}
} // namespace

TurnResult run_responsive_turn(const Session& session, json& messages, std::deque<QueuedInput>& queued,
                               std::string& history_revision) {
    auto pipe = SessionManager::instance().event_bus(session.chat_name);
    auto reader = pipe->subscribe(true);
    const auto id = start_tui_run(session, messages, history_revision, pipe);
    return view_live_run(session, id, pipe, reader, messages, queued, history_revision, false);
}

TurnResult watch_responsive_run(const Session& session, const std::string& run_id, json& messages, std::deque<QueuedInput>& queued,
                                std::string& history_revision) {
    auto pipe = SessionManager::instance().event_bus(session.chat_name);
    auto reader = pipe->subscribe(true);
    return view_live_run(session, run_id, pipe, reader, messages, queued, history_revision, true);
}
} // namespace tui
