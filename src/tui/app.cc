#include "tui/app.hpp"
#include "tui/background_view.hpp"
#include "tui/chat.hpp"
#include "tui/colors.hpp"
#include "tui/commands.hpp"
#include "tui/fields.hpp"
#include "tui/input_images.hpp"
#include "tui/interrupt.hpp"
#include "tui/live_runs.hpp"
#include "tui/prompt_marker.hpp"
#include "tui/runtime.hpp"
#include "tui/selector.hpp"
#include "tui/session_print.hpp"
#include "tui/shell.hpp"
#include "tui/transcript.hpp"
#include "tui/turn_renderer.hpp"
#include "util/attached_files.hpp"

#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

extern "C" {
#include "linenoise.h"
}

using nebula::client::route;
using nebula::client::RuntimeError;
using json = nlohmann::json;

namespace {
struct PendingTitle {
    std::string chat, request_id;
};

struct AppState {
    std::string remote;
    std::string chat_name;
    tui::ChatView view;
    std::string agent; // the open chat's profile, "" for the default
    std::vector<PendingTitle> pending_titles;
    std::future<void> prefetch;
    std::deque<tui::QueuedInput> pending_input;
    json cached_info; // avoids redundant /frontend/chats/<chat> RTTs between turns/empty Enters
    bool composer_gap_ready = false;
};

std::atomic<bool> turn_active{false};
} // namespace

static void handle_sigint(int) {
    if (turn_active.load())
        tui::interrupt.store(true);
    else if (tui::quit.load())
        std::_Exit(1);
    else
        tui::quit.store(true);
}

static void install_signal_handlers() {
    struct sigaction sa {};
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

static char* hints_callback(const char* buf, int* color, int* bold) {
    if (linenoiseCtrlCPending()) {
        *color = 90;
        *bold = 0;
        return strdup("  [Press Ctrl+C again to exit]");
    }
    if (!buf)
        return nullptr;
    if (tui::paste_expand_hint_active(buf)) {
        *color = 90;
        *bold = 0;
        return strdup("  [Copy again to expand]");
    }
    if (buf[0] == '!') {
        *color = 90;
        *bold = 0;
        return strdup("  [Bash mode]");
    }
    std::string hint = hint_for_input(buf);
    if (hint.empty())
        return nullptr;
    *color = 90;
    *bold = 0;
    return strdup(hint.c_str());
}

static void completion_callback(const char* buf, linenoiseCompletions* lc) {
    for (const auto& completion : command_completions_for_input(buf ? buf : ""))
        linenoiseAddCompletion(lc, completion.c_str());
}

static bool finished() {
    return tui::quit.load() || tui::runtime_lost();
}

static char* edit_draft(const char* draft) {
    char filename[] = "/tmp/nubols-draft-XXXXXX";
    const int fd = mkstemp(filename);
    if (fd < 0)
        return nullptr;
    const std::string text = draft ? draft : "";
    size_t offset = 0;
    while (offset < text.size()) {
        const ssize_t count = write(fd, text.data() + offset, text.size() - offset);
        if (count <= 0) {
            close(fd);
            unlink(filename);
            return nullptr;
        }
        offset += static_cast<size_t>(count);
    }
    close(fd);
    const char* editor = std::getenv("VISUAL");
    if (!editor || !*editor)
        editor = std::getenv("EDITOR");
    const std::string command = std::string("exec ") + (editor && *editor ? editor : "vi") + " \"$1\"";
    const bool restore_screen = tui::conversation_screen_enabled();
    if (restore_screen)
        tui::set_conversation_screen(false);
    struct EditorScreenReset {
        bool restore;
        ~EditorScreenReset() {
            if (restore)
                tui::set_conversation_screen(true);
        }
    } editor_screen_reset{restore_screen};
    const pid_t child = fork();
    if (child == 0) {
        execl("/bin/sh", "sh", "-c", command.c_str(), "nubols-editor", filename, nullptr);
        _exit(127);
    }
    int status = 0;
    if (child > 0)
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
    std::ifstream input(filename);
    std::string edited((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    unlink(filename);
    if (child < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || edited.size() >= 65536)
        return nullptr;
    return strdup(edited.c_str());
}

static void watch_idle_prompt(linenoiseState* editor) {
    tui::idle_prompt(editor);
    if (tui::runtime_lost())
        linenoiseInterrupt();
}

static void setup_line_editor() {
    tui::setup_image_input();
    linenoiseSetContinuousMode(1);
    linenoiseSetIdleCallback(watch_idle_prompt);
    linenoiseSetEditorCallback(edit_draft);
    linenoiseHistorySetMaxLen(500);
    linenoiseHistoryClear();
    tui::load_recall();
    linenoiseSetMultiLine(1);
    linenoiseSetCompletionCallback(completion_callback);
    linenoiseSetHintsCallback(hints_callback);
    linenoiseSetFreeHintsCallback(free);
}

static size_t linenoise_rendered_rows(const std::string& text) {
    winsize size{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
    const size_t cols = std::max<size_t>(1, size.ws_col ? static_cast<size_t>(size.ws_col) : 80);
    size_t rows = 0;
    size_t pos = 0;
    bool first = true;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        const std::string line = nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos);
        const size_t width = (first ? 2 : 0) + linenoiseDisplayWidth(line.data(), line.size());
        rows += width == 0 ? 1 : (width + cols - 1) / cols;
        first = false;
        if (nl == std::string::npos)
            break;
        pos = nl + 1;
    }
    return std::max<size_t>(1, rows);
}

static bool read_tui_input(std::string& input, bool& gap_ready, const std::string& mode) {
    tui::set_prompt_mode(mode);
    const bool has_header = !tui::conversation_screen_enabled() && !tui::prompt_header().empty();
    if (!gap_ready) {
        std::cout << "\r\n";
        if (has_header)
            std::cout << tui::prompt_header() << "\r\n";
        std::cout << std::flush;
    }
    gap_ready = true;
    const std::string marker = tui::prompt_marker();
    tui::take_background_lines_printed();
    char* raw = tui::conversation_screen_enabled() ? tui::read_conversation_input() : linenoise(marker.c_str());
    if (raw == linenoiseInterrupted) {
        // A hook or notice arrived for this chat: it runs first, and the
        // unfinished line comes back at the next prompt.
        if (!tui::conversation_screen_enabled())
            linenoiseSetInitialText(linenoiseInterruptedDraft());
        if (has_header && isatty(STDOUT_FILENO))
            std::cout << "\r\033[2K\033[1A\r\033[2K\033[J" << std::flush;
        input.clear();
        // The blank row stays above the cleared composer row, where the
        // cursor waits: what runs next writes there without another gap,
        // unless status lines were printed below that blank row.
        gap_ready = !tui::take_background_lines_printed();
        return true;
    }
    if (!raw)
        return false;
    input = raw;
    linenoiseFree(raw);
    if (input.empty())
        return true;
    gap_ready = false;
    const std::string visible_input = nebula::util::without_attached_files(input);
    if (tui::conversation_screen_enabled()) {
        std::cout << tui::prompt_marker() << tui::c(tui::kUser) << visible_input << tui::c(tui::kReset);
    } else if (has_header && isatty(STDOUT_FILENO)) {
        const size_t up = linenoise_rendered_rows(visible_input);
        std::cout << "\r\033[2K";
        for (size_t i = 0; i < up; ++i)
            std::cout << "\033[1A\r\033[2K";
        std::cout << "\033[J" << tui::prompt_marker() << tui::c(tui::kUser) << visible_input << tui::c(tui::kReset);
    }

    tui::add_recall(input);
    std::cout << "\n" << std::flush;
    return true;
}

static void change_open_chat(AppState& app, const std::string& chat) {
    tui::rename_foreground_events(app.chat_name, chat);
    app.chat_name = chat;
    tui::follow_open_chat(chat);
}

// A new chat's generated title becomes its name between turns, never while
// something runs under the name it has.
static void apply_ready_chat_titles(AppState& app) {
    for (auto it = app.pending_titles.begin(); it != app.pending_titles.end();) {
        if (tui::running(it->chat)) {
            ++it;
            continue;
        }
        const auto answer =
            tui::wait_for_chat("POST", route({"chat", it->chat, "title", "apply"}), {{"request_id", it->request_id}}, [] {
                return tui::quit.load();
            });
        if (!answer)
            return;
        if (answer->value("pending", false)) {
            ++it;
            continue;
        }
        const std::string previous = it->chat, key = answer->value("chat", previous);
        it = app.pending_titles.erase(it);
        if (key == previous)
            continue;
        if (app.chat_name == previous) {
            change_open_chat(app, key);
            tui::show_chat(key);
        } else
            tui::rename_foreground_events(previous, key);
    }
}

// Shows what the runtime saved: it owns the history and may have added to it.
static void reload_open_chat(AppState& app) {
    if (tui::runtime_lost())
        return;
    app.chat_name = tui::open_chat();
    auto pending_future = std::async(std::launch::async, [chat = app.chat_name] {
        return tui::load_queued_input(chat);
    });
    app.view.load(app.chat_name);
    app.pending_input = pending_future.get();
    app.cached_info = nullptr;
}

// Runs the turn app.view holds and shows it.
static void answer(AppState& app, const json& before) {
    struct TurnActivity {
        TurnActivity() {
            tui::interrupt.store(false);
            turn_active.store(true);
        }
        ~TurnActivity() {
            turn_active.store(false);
            tui::interrupt.store(false);
        }
    } activity;
    json turn = app.view.turn.is_object() ? app.view.turn : json::object();
    turn["history_revision"] = app.view.revision;
    tui::ChatEvents events(tui::runtime().stream_post(route({"frontend", "chats", app.chat_name, "turns"}), turn));
    std::optional<json> started;
    try {
        started = events.wait();
    } catch (const RuntimeError& error) {
        if (error.status == 409)
            throw tui::HistoryConflict();
        throw;
    }
    if (!started)
        throw RuntimeError(0, "The runtime did not start the turn");
    if (started->at("published").get<bool>()) {
        change_open_chat(app, started->at("chat"));
        if (started->at("title_pending").get<bool>())
            app.pending_titles.push_back({app.chat_name, started->at("run_id")});
    }
    auto info = before;
    info["chat"] = app.chat_name;
    const auto end = tui::watch_turn(info, started->at("run_id"), events, app.view, app.pending_input);
    if (tui::runtime_lost())
        return;
    if (end.error_code == "history_conflict")
        throw tui::HistoryConflict();
    const bool left = tui::open_chat() != app.chat_name;
    reload_open_chat(app);
    app.composer_gap_ready = !left && app.pending_input.empty();
    if (left || !end.completed())
        return;
    // The agent can switch the chat to another profile.
    const auto after = tui::chat_info(app.chat_name, "session");
    app.cached_info = after;
    const std::string before_agent =
        before.at("agent").is_string() && !before.value("default_profile", false) ? before.at("agent").get<std::string>() : "";
    const std::string after_agent =
        after.at("agent").is_string() && !after.value("default_profile", false) ? after.at("agent").get<std::string>() : "";
    app.agent = after_agent;
    if (!after_agent.empty() && after_agent != before_agent) {
        std::cout << "\n";
        print_session_info(after);
    }
}

static void run_shell_shortcut(AppState& app, const std::string& cmd) {
    if (cmd.empty()) {
        std::cout << "Usage: !<bash command>\n";
        return;
    }

    tui::set_conversation_screen(false);
    linenoiseSetIdleCallback(nullptr);
    tui::flush_background_messages(nullptr);
    linenoiseSetContinuousMode(0);
    bool ran = false;
    try {
        ran = tui::run_shell_command(app.chat_name, cmd, tui::quit);
    } catch (...) {
        linenoiseSetContinuousMode(1);
        linenoiseSetIdleCallback(watch_idle_prompt);
        throw;
    }
    linenoiseSetContinuousMode(1);
    linenoiseSetIdleCallback(watch_idle_prompt);
    app.composer_gap_ready = false;
    if (ran)
        app.view.load(app.chat_name); // the runtime added the command
}

static void sync_chat_after_command(AppState& app, bool previous_empty) {
    const std::string current = tui::open_chat();
    if (current.empty()) {
        // The open chat was deleted: a new one, with the same agent.
        app.chat_name = tui::new_unsaved_chat();
        app.view.clear();
        tui::runtime().post(route({"frontend", "chats", app.chat_name, "open"}),
                            app.agent.empty() ? json::object() : json{{"agent", app.agent}});
        tui::follow_open_chat(app.chat_name);
        return;
    }
    if (current != app.chat_name) {
        if (previous_empty && tui::unsaved_chat(app.chat_name)) {
            try {
                tui::runtime().remove(route({"chat", app.chat_name, "transient"}));
            } catch (const RuntimeError&) {
                // Still in use elsewhere.
            }
        }
        app.chat_name = current;
        app.pending_input = tui::load_queued_input(current);
        app.agent.clear();
    }
}

static void open_first_chat(AppState& app, const tui::Options& options) {
    const std::string continued = options.force_new_chat ? std::string{}
                                  : options.continue_chat ? choose_continue_chat()
                                                          : tui::runtime_connections.at(tui::active).chat;
    app.chat_name = continued.empty() ? tui::new_unsaved_chat() : continued;
    json request = json::object();
    if (!options.agent.empty())
        request["agent"] = options.agent;
    if (!options.security_mode.empty())
        request["security_mode"] = options.security_mode;
    const auto info = tui::runtime().post(route({"frontend", "chats", app.chat_name, "open"}), request);
    tui::follow_open_chat(app.chat_name);
    if (!options.initial_cwd.empty()) {
        try {
            tui::runtime().post(route({"chat", app.chat_name, "command"}), {{"line", "/cwd " + options.initial_cwd}});
        } catch (const std::exception& e) {
            std::cerr << "nubols: could not set directory " << options.initial_cwd << ": " << e.what() << "\n";
        }
    }
    if (!info.at("agent_found").get<bool>())
        std::cerr << "[warn] agent not found: " << options.agent << "\n";
    else if (info.at("agent").is_string())
        app.agent = info.at("agent");
    if (continued.empty()) {
        app.view.clear();
        app.pending_input.clear();
    } else {
        app.view.load(app.chat_name);
        app.pending_input = tui::load_queued_input(app.chat_name);
    }
    if (options.initial_cwd.empty())
        app.cached_info = info;
    if (options.show_banner) {
        if (info.contains("banner"))
            print_banner(info["banner"]);
        else
            print_banner();
        print_session_info(info);
    } else {
        tui::set_thinking_hidden(info.at("hide_thinking"));
    }
    if (options.continue_chat || !continued.empty())
        print_resume_context(app.view);
    if (!options.warning.empty())
        std::cerr << "nubols: warning: " << options.warning << "\n";
}

// One thing: what is running, what waits, or what the user types next. False
// when the user leaves.
static bool step(AppState& app) {
    apply_ready_chat_titles(app);
    const auto info = app.cached_info.is_object() ? std::exchange(app.cached_info, nullptr) : tui::chat_info(app.chat_name, "session");
    const std::string header_agent = !info.value("default_profile", true) && info.contains("agent") && info["agent"].is_string()
                                         ? info["agent"].get<std::string>()
                                         : "";
    const std::string header_model = info.value("model", "").empty() ? "" : info.value("model_title", "");
    const std::string header_effort = header_model.empty() ? "" : info.value("reasoning_effort", "");
    tui::set_prompt_header(app.remote, info.value("cwd", ""), header_agent, header_model, header_effort);
    tui::set_conversation_screen(info.at("conversation_screen"));
    // Any running chat (including a child) uses the same live composer.
    if (const auto run = tui::running(app.chat_name)) {
        tui::interrupt.store(false);
        turn_active.store(true);
        tui::attach_to_run(info, run->id, app.view, app.pending_input);
        turn_active.store(false);
        tui::interrupt.store(false);
        reload_open_chat(app);
        app.composer_gap_ready = false;
        return true;
    }
    // Hooks and notices for this chat share the queue with the user's
    // messages, in arrival order, and run as turns like typed messages:
    // the [hook] header and its input, then the reply.
    bool hooks_arrived = false;
    while (auto event = tui::take_foreground_event(app.chat_name)) {
        app.pending_input.push_back(tui::QueuedInput::hook(*event));
        hooks_arrived = true;
    }
    if (hooks_arrived)
        tui::save_queued_input(app.chat_name, app.pending_input);
    if (!app.pending_input.empty() && app.pending_input.front().is_hook()) {
        const json event = app.pending_input.front().event;
        app.pending_input.pop_front();
        tui::save_queued_input(app.chat_name, app.pending_input);
        // The idle composer's blank row may already be above us; a
        // queued hook gets one like a user message does.
        tui::render_event(event, !app.composer_gap_ready);
        std::cout << std::flush;
        app.view.add_event(event);
        app.composer_gap_ready = false;
        answer(app, info);
        return true;
    }
    std::string input;
    std::optional<tui::QueuedInput> pending;
    if (!app.pending_input.empty()) {
        pending = app.pending_input.front();
        app.pending_input.pop_front();
        input = pending->text;
        std::cout << (app.composer_gap_ready ? "\r\033[2K" : "\r\n");
        tui::render_user_message(input);
        std::cout << std::flush;
        tui::save_queued_input(app.chat_name, app.pending_input);
    } else if (!read_tui_input(input, app.composer_gap_ready, info.at("security_mode"))) {
        return false; // Input closed (Ctrl+D)
    }
    apply_ready_chat_titles(app);
    if (input.empty()) {
        app.cached_info = info;
        return !finished();
    }
    if (!app.prefetch.valid()) {
        app.prefetch = std::async(std::launch::async, [client = tui::runtime_connections.at(tui::active).client] {
            try {
                client->request("POST", "/frontend/models/prefetch", json::object(), [] {
                    return tui::closing.load();
                });
            } catch (const std::exception&) {
            }
        });
    }

    if (input[0] == '!') { // Bash mode
        std::string cmd = input.substr(1);
        while (!cmd.empty() && std::isspace(static_cast<unsigned char>(cmd.front())))
            cmd.erase(cmd.begin());
        tui::set_conversation_screen(false); // Interactive programs own their terminal buffers.
        run_shell_shortcut(app, cmd);
        return true;
    } else if (input[0] == '/') { // Command input
        const bool previous_empty = app.view.messages.empty();
        tui::interrupt.store(false);
        turn_active.store(true);
        const CommandResult r = dispatch_command(input, app.view);
        turn_active.store(false);
        tui::interrupt.store(false);
        if (r == CommandResult::Exit)
            return false;
        sync_chat_after_command(app, previous_empty);
        if (r == CommandResult::Continue)
            return true;
    } else { // Normal user input
        app.view.add_message(input);
    }
    answer(app, info);
    return true;
}

static void recover(AppState& app) {
    turn_active.store(false);
    tui::interrupt.store(false);
    app.composer_gap_ready = false;
    std::cout << "\n";
}

int tui::run(const Options& options) {
    install_signal_handlers();
    AppState app;
    closing = false;
    follow_runtime();
    struct Unfollow {
        ~Unfollow() {
            closing = true;
            if (command_lookup.valid())
                command_lookup.wait();
            unfollow_runtime();
        }
    } unfollow;
    app.remote = options.remote;
    register_builtin_commands();
    open_first_chat(app, options);
    setup_line_editor();
    struct ScreenReset {
        ~ScreenReset() {
            set_conversation_screen(false);
        }
    } screen_reset;
    while (!finished() && next_connection.empty()) {
        try {
            if (!step(app))
                break;
        } catch (const RuntimeError& error) {
            if (finished())
                break;
            recover(app);
            std::cout << c(kError) << error.what() << c(kReset) << "\n";
        } catch (const HistoryConflict& error) {
            recover(app);
            std::cout << c(kGray) << error.what() << ". Newer saved history was kept; reload with /chats before continuing."
                      << c(kReset) << "\n";
        }
    }
    linenoiseSetContinuousMode(0);
    if (runtime_lost()) {
        set_conversation_screen(false);
        if (!options.remote.empty()) {
            std::cout << "\nConnection to " << options.remote << " lost. Reconnect with nubols connect " << options.remote
                      << " --continue.\n";
            return 1;
        }
        std::cout << "\n"
                  << c(kError) << "Nubols stopped unexpectedly." << c(kReset)
                  << " Your chats are saved up to the last step; run nubols --continue to go on.\n";
        return 1;
    }
    try {
        apply_ready_chat_titles(app);
    } catch (const RuntimeError&) {
    }
    std::cout << "\n";
    runtime_connections.at(active).chat = open_chat();
    if (next_connection.empty())
        tui::print_status("Session", "Exiting...");
    return 0;
}
