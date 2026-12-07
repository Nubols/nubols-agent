#include "tui/app.hpp"
#include "http/hook_sources.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/input_images.hpp"
#include "tui/background_view.hpp"
#include "tui/input_images.hpp"
#include "tui/prompt_marker.hpp"
#include "tui/shell.hpp"

#include "agent/prompt.hpp"
#include "agent/tool_executor.hpp"
#include "config/ext_commands.hpp"
#include "config/mcp.hpp"
#include "config/skills.hpp"
#include "http/http_server.hpp"
#include "remote/codex_source.hpp"
#include "remote/curl_source.hpp"
#include "remote/event_source.hpp"
#include "remote/openai_source.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/session_notices.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/paths.hpp"
#include "runtime/runtime_info.hpp"
#include "session/chat_title.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/bash.hpp"
#include "tools/builtins.hpp"
#include "tools/terminals.hpp"
#include "tui/colors.hpp"
#include "tui/commands.hpp"
#include "tui/selector.hpp"
#include "tui/session_lock.hpp"
#include "tui/session_print.hpp"
#include "tui/transcript.hpp"
#include "tui/turn_renderer.hpp"
#include "util/debug_log.hpp"

#include <cctype>
#include <csignal>
#include <ctime>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "remote/model_registry.hpp"

extern "C" {
#include "linenoise.h"
}

static std::atomic<bool> g_turn_active{false};

static void handle_sigint(int) {
    if (g_turn_active.load())
        g_cancel.store(true);
    else if (g_stop.load())
        std::_Exit(1);
    else
        g_stop.store(true);
}

static char* hints_callback(const char* buf, int* color, int* bold) {
    if (linenoiseCtrlCPending()) {
        *color = 90;
        *bold = 0;
        return strdup("  [Press Ctrl+C again to exit]");
    }
    if (!buf)
        return nullptr;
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

static bool do_agent_turn(const Session& session, json& messages, std::deque<tui::QueuedInput>& queued,
                          std::string& history_revision) {
    const TurnResult outcome = tui::run_responsive_turn(session, messages, queued, history_revision);
    bool ok = outcome.completed();

    if (outcome.status == TurnStatus::Failed)
        g_cancel.store(false);
    return ok;
}

static void open_tui_chat(const CliOptions& cli, AppState& app) {
    if (!cli.server_mode) {
        app.chat_name = cli.continue_chat ? choose_continue_chat() : "";
        if (app.chat_name.empty())
            app.chat_name = new_transient_chat_id();
        set_active_chat(app.chat_name);
        auto snapshot = load_chat_snapshot(app.chat_name);
        app.messages = std::move(snapshot.messages);
        app.history_revision = std::move(snapshot.revision);
        app.pending_input = tui::load_queued_input(app.chat_name);
    }
}

static void load_tui_agent(const CliOptions& cli, AppState& app) {
    if (!cli.agent_name.empty()) {
        app.tui_agent = load_agent_file(cli.agent_name, load_session_cwd(app.chat_name));
        if (!app.tui_agent)
            std::cerr << "[warn] agent not found: " << cli.agent_name << "\n";
    } else if (cli.continue_chat && !app.chat_name.empty()) {
        auto [saved_name, saved_md] = load_session_agent(app.chat_name);
        if (!saved_name.empty()) {
            app.tui_agent = load_agent_file(saved_name, load_session_cwd(app.chat_name));
        } else if (!saved_md.empty()) {
            app.tui_agent = parse_agent_md(saved_md);
        }
    }
}

static void register_runtime_tools() {
    register_builtin_tools();
}

static void register_tui_session(const CliOptions& cli, AppState& app) {
    if (!cli.server_mode && !app.chat_name.empty())
        SessionManager::instance().get_or_create(app.chat_name, app.tui_agent);

    if (!cli.server_mode && !app.chat_name.empty() && app.tui_agent) {
        if (!app.tui_agent->name.empty())
            save_session_agent(app.chat_name, app.tui_agent->name, "");
        else
            save_session_agent(app.chat_name, "", app.tui_agent->prompt);
    }
}

void install_signal_handlers() {
    struct sigaction sa {};
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

void bootstrap_app(const CliOptions& cli, AppState& app) {
    nebula::runtime::set_ready(false);
    nebula::runtime::configure_paths({cli.workspace_root, cli.nebula_dir});
    configure_model_registry((nebula::runtime::nebula_root() / "cache").string());
    // Long-running TUI and server processes keep model limits current.
    enable_model_registry_refresh(load_config().value("model_registry_fetch", true));
    // The server always keeps a log (rotated at 10 MB): a hang or a lost
    // message on a remote workspace can't be diagnosed after a restart otherwise.
    if (cli.debug || cli.server_mode) {
        const auto log_path = cli.debug ? nebula::runtime::nebula_root() / "nubols-debug.log"
                                        : nebula::runtime::nebula_root() / "logs" / "server.log";
        std::error_code ignored;
        std::filesystem::create_directories(log_path.parent_path(), ignored);
        nebula::debug::initialize(log_path);
        std::cerr << "[debug] logging to " << log_path << "\n";
        nebula::debug::write("runtime.bootstrap.started", {{"mode", cli.server_mode ? "server" : "tui"},
                                                           {"workspace", nebula::runtime::workspace_root().string()},
                                                           {"nebula_dir", nebula::runtime::nebula_root().string()}});
    }
    open_tui_chat(cli, app);
    load_tui_agent(cli, app);
    register_runtime_tools();
    register_builtin_commands();
    tui::install_background_view(!cli.server_mode);
    load_skills();
    load_ext_commands();
    init_mcp_catalog();
    register_tui_session(cli, app);
    if (!cli.security_mode.empty() && !app.chat_name.empty())
        nebula::runtime::configure_security_mode(app.chat_name, *parse_security_mode(cli.security_mode));
    print_banner();

    if (cli.server_mode) {
        app.api_port = load_http_port();
        app.http_security = load_http_security_config();
        app.server = std::make_unique<httplib::Server>();
        setup_http_api(*app.server, app.http_security);
    }
    set_serve_mode(cli.server_mode);
    set_session_prompt_sink(push_session_event);
    app.hooks_cfg = load_hooks();

    // Both the built-in TUI and --serve mode use this same initialization
    // boundary. A host can wait for readiness without introducing cloud logic
    // into the standalone runtime.
    nebula::runtime::set_ready(true);
    nebula::debug::write("runtime.ready", {{"mode", cli.server_mode ? "server" : "tui"},
                                           {"http_enabled", static_cast<bool>(app.server)},
                                           {"port", app.server ? json(app.api_port) : json(nullptr)},
                                           {"chat", app.chat_name}});

    print_session_info(app.chat_name, app.messages.size(), app.api_port, app.tui_agent, app.hooks_cfg, cli.server_mode);
    if (cli.continue_chat && !cli.server_mode)
        print_resume_context(app.chat_name, app.messages);
}

RuntimeThreads start_runtime(AppState& app) {
    configure_webhook_source(app.hooks_cfg, app.server.get());
    // Warm /models now so the picker opens instantly; NUBOLS_MODELS_PREFETCH=0 skips it.
    if (const char* prefetch = std::getenv("NUBOLS_MODELS_PREFETCH"); !app.server && !(prefetch && std::string(prefetch) == "0"))
        prefetch_models();

    RuntimeThreads threads;
    threads.hook_worker = std::thread(hook_worker_run);
    if (!app.server)
        return threads;
    try {
        threads.http_thread = std::thread([&app] {
            nebula::debug::write("http.listening", {{"address", app.http_security.bind_address}, {"port", app.api_port}});
            tui::bg_print(std::string(tui::c(tui::kSlate)) + "[http]" + tui::c(tui::kReset) + tui::c(tui::kGray) + " listening on " +
                          tui::c(tui::kReset) + app.http_security.bind_address + ":" + std::to_string(app.api_port));
            app.server->listen(app.http_security.bind_address, app.api_port);
        });
    } catch (...) {
        g_stop = true;
        hook_worker_notify();
        if (threads.hook_worker.joinable())
            threads.hook_worker.join();
        throw;
    }
    return threads;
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

static void setup_line_editor() {
    tui::setup_image_input();
    const std::string history_path = nebula_dir() + "/history";
    linenoiseSetContinuousMode(1);
    linenoiseSetIdleCallback(tui::idle_prompt);
    linenoiseSetEditorCallback(edit_draft);
    linenoiseHistorySetMaxLen(500);
    linenoiseHistoryLoad(history_path.c_str());
    linenoiseSetMultiLine(1);
    linenoiseSetCompletionCallback(completion_callback);
    linenoiseSetHintsCallback(hints_callback);
    linenoiseSetFreeHintsCallback(free);
}

static void save_chat_session_state(AppState& app) {
    if (app.chat_name.empty() || is_transient_chat(app.chat_name))
        return;
    app.history_revision = save_chat_snapshot(app.chat_name, app.messages, app.history_revision);
}

static bool read_tui_input(std::string& input, bool& gap_ready, SecurityMode mode) {
    tui::set_prompt_mode(mode);
    if (!gap_ready)
        std::cout << "\r\n" << std::flush;
    gap_ready = true;
    const std::string marker = tui::prompt_marker();
    tui::take_background_lines_printed();
    char* raw = tui::conversation_screen_enabled() ? tui::read_conversation_input() : linenoise(marker.c_str());
    if (raw == linenoiseInterrupted) {
        // A hook or notice arrived for this chat: it runs first, and the
        // unfinished line comes back at the next prompt.
        if (!tui::conversation_screen_enabled())
            linenoiseSetInitialText(linenoiseInterruptedDraft());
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
    if (tui::conversation_screen_enabled())
        std::cout << tui::prompt_marker() << tui::c(tui::kUser) << nebula::runtime::visible_input(input) << tui::c(tui::kReset);

    const std::string history_path = nebula_dir() + "/history";
    linenoiseHistoryAdd(input.c_str());
    linenoiseHistorySave(history_path.c_str());
    std::cout << "\n" << std::flush;
    return true;
}

// Only the UI thread changes its active session name. Background title work
// returns data through a promise and never captures AppState.
static void apply_ready_chat_titles(AppState& app) {
    for (auto it = app.pending_titles.begin(); it != app.pending_titles.end();) {
        bool busy = false;
        for (const auto& run : RunRegistry::instance().snapshot())
            if (run.chat_name == it->chat_name)
                busy = true;
        if (busy) {
            ++it;
            continue;
        }
        if (it->result.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            ++it;
            continue;
        }
        TitleResult title = it->result.get();
        const std::string previous = it->chat_name;
        const size_t message_count = it->message_count;
        it = app.pending_titles.erase(it);
        auto guard = tui::acquire_session_lock(previous, [] {
            return g_stop.load();
        });
        if (!guard.owns_lock())
            return;
        if (!chat_exists(previous) || load_session_meta(previous).kind == "subagent")
            continue; // Deleted, explicitly renamed, or named by its parent.
        record_llm_request(previous, "title", title.status, title.usage, false, message_count, title.error, title.request_identity);
        if (title.status == "fallback" || title.name.empty())
            continue;
        if (!rename_chat(previous, title.name))
            continue;
        SessionManager::instance().rename(previous, title.name);
        terminals::rename_chat(previous, title.name);
        rename_session_notices(previous, title.name);
        tui::rename_foreground_events(previous, title.name);
        transfer_session_usage(previous, title.name);
        transfer_session_compaction(previous, title.name);
        transfer_session_meta(previous, title.name);
        if (app.chat_name == previous) {
            app.chat_name = title.name;
            set_active_chat(app.chat_name);
        }
    }
}

static void start_tui_title_task(AppState& app) {
    // Delegated chats already have the name chosen by their parent.
    if (load_session_meta(app.chat_name).kind == "subagent")
        return;
    auto result = std::make_shared<std::promise<TitleResult>>();
    PendingChatTitle pending{app.chat_name, app.messages.size(), result->get_future()};
    Session snapshot = SessionManager::instance().get_or_create(app.chat_name);
    const auto messages = app.messages;
    if (TaskSupervisor::instance().start("title:" + app.chat_name, [result, snapshot, messages] {
            try {
                result->set_value(generate_chat_title(snapshot, messages, &g_stop));
            } catch (const std::exception& error) {
                TitleResult failed;
                failed.status = "fallback";
                failed.error = error.what();
                result->set_value(std::move(failed));
            }
        }))
        app.pending_titles.push_back(std::move(pending));
}

static void reload_active_tui_chat(AppState& app) {
    const auto current = active_chat();
    if (current.empty())
        return;
    app.chat_name = current;
    auto snapshot = load_chat_snapshot(current);
    app.messages = std::move(snapshot.messages);
    app.history_revision = std::move(snapshot.revision);
    app.pending_input = tui::load_queued_input(current);
    auto [name, md] = load_session_agent(current);
    app.tui_agent = !name.empty() ? load_agent_file(name, load_session_cwd(current))
                    : !md.empty() ? std::optional<AgentDef>(parse_agent_md(md))
                                  : std::nullopt;
    SessionManager::instance().get_or_create(current, app.tui_agent);
}

static bool handle_tui_turn(AppState& app) {
    struct TurnActivity {
        TurnActivity() {
            g_cancel.store(false);
            g_turn_active.store(true);
        }
        ~TurnActivity() {
            g_turn_active.store(false);
        }
    } activity;
    const bool needs_title = is_transient_chat(app.chat_name) && !app.messages.empty();
    if (needs_title) {
        const std::string previous = app.chat_name;
        std::string first_user;
        for (const auto& message : app.messages)
            if (message.value("role", "") == "user") {
                first_user = message.value("content", "");
                break;
            }
        while (true) {
            const auto candidate = local_chat_title(first_user);
            try {
                const auto session = SessionManager::instance().get_or_create(previous);
                const auto revision =
                    create_chat_snapshot(candidate, app.messages, nebula::runtime::initial_session_settings(session), previous);
                app.chat_name = candidate;
                app.history_revision = revision;
                break;
            } catch (const ChatHistoryConflict&) {
                // A peer reserved the candidate after title discovery.
            }
        }
        SessionManager::instance().rename(previous, app.chat_name);
        terminals::rename_chat(previous, app.chat_name);
        rename_session_notices(previous, app.chat_name);
        tui::rename_foreground_events(previous, app.chat_name);
        discard_transient_session_state(previous);
        set_active_chat(app.chat_name);
        save_chat_session_state(app);
        start_tui_title_task(app);
    }
    auto cguard = tui::acquire_session_lock(app.chat_name, [] {
        return g_stop.load() || g_cancel.load();
    });
    if (!cguard.owns_lock()) {
        g_cancel.store(false);
        return true;
    }
    // Detect a stale idle draft before starting provider or tool work.
    save_chat_session_state(app);
    Session session = SessionManager::instance().get_or_create(app.chat_name);
    std::string prev_agent_name = session.agent ? session.agent->name : "";
    app.tui_agent = session.agent;

    // The supervised runtime owns the lease for the actual turn. The viewer
    // can leave without keeping a UI-thread lock or history reference alive.
    cguard.unlock();
    bool turn_ok = do_agent_turn(session, app.messages, app.pending_input, app.history_revision);
    if (active_chat() != session.chat_name) {
        reload_active_tui_chat(app);
        app.composer_gap_ready = false;
        g_cancel.store(false);
        return true;
    }
    // The worker saves its own checkpoints. Reload rather than overwriting a
    // completed turn with the draft that existed when the viewer was opened.
    reload_active_tui_chat(app);
    app.composer_gap_ready = app.pending_input.empty();

    if (g_cancel.load())
        g_cancel.store(false);
    if (!turn_ok)
        return true;

    auto current_session = SessionManager::instance().get(app.chat_name);
    if (current_session && current_session->agent) {
        if (current_session->agent->name != prev_agent_name) {
            app.tui_agent = current_session->agent;
            std::cout << "\n";
            print_session_info(app.chat_name, app.messages.size(), app.api_port, app.tui_agent, app.hooks_cfg);
        }
    }
    return true;
}

static std::string shell_context_content(const std::string& cmd, const json& result) {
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

static json shell_message(const std::string& cmd, const json& result) {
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

static void handle_shell_shortcut(AppState& app, const std::string& cmd) {
    if (cmd.empty()) {
        std::cout << "Usage: !<bash command>\n";
        return;
    }

    const Session shell_session = SessionManager::instance().get_or_create(app.chat_name);
    RunContext context;
    context.session_name = app.chat_name;
    context.security_mode = shell_session.security_mode;
    context.working_directory = shell_session.cwd;
    context.workspace_root = shell_session.cwd.empty() ? shell_session.workspace_root : shell_session.cwd;
    context.usage_purpose = "shell";
    context.update_context_usage = false;
    context.use_compaction = false;
    RunContextScope run_context(std::move(context));

    tui::set_conversation_screen(false);
    linenoiseSetIdleCallback(nullptr);
    tui::flush_background_messages(nullptr);
    linenoiseSetContinuousMode(0);
    json result;
    try {
        result = tui::run_terminal_shell(cmd, shell_session, g_stop);
    } catch (...) {
        linenoiseSetContinuousMode(1);
        throw;
    }
    linenoiseSetContinuousMode(1);
    app.composer_gap_ready = result.value("streamed", false);
    if (result.value("skipped", false))
        return;

    if (result.contains("error") && result["error"].is_string()) {
        std::cout << result["error"].get<std::string>() << "\n";
    } else if (!result.value("streamed", false)) {
        std::string output = result.value("output", "");
        std::cout << output;
        if (!output.empty() && output.back() != '\n')
            std::cout << "\n";
    }
    app.messages.push_back(shell_message(cmd, result));
    save_chat_session_state(app);
}

static void sync_chat_after_command(AppState& app, bool previous_empty) {
    std::string current = active_chat();
    if (current.empty()) {
        app.chat_name = new_transient_chat_id();
        app.history_revision = "transient";
        set_active_chat(app.chat_name);
        SessionManager::instance().get_or_create(app.chat_name, app.tui_agent);
        return;
    }
    if (current != app.chat_name) {
        if (previous_empty)
            SessionManager::instance().release_unused_transient(app.chat_name);
        app.chat_name = current;
        app.pending_input = tui::load_queued_input(current);
        app.tui_agent = std::nullopt;
    }
}

void run_tui(AppState& app) {
    setup_line_editor();
    struct ScreenReset {
        ~ScreenReset() {
            tui::set_conversation_screen(false);
        }
    } screen_reset;
    while (!g_stop) {
        try {
            apply_ready_chat_titles(app);

            const auto session = SessionManager::instance().get(app.chat_name);
            tui::set_conversation_screen(session &&
                                         session->conversation_screen.value_or(load_config().value("conversation_screen", false)));
            // Any running chat (including a child) uses the same live composer.
            std::optional<RunInfo> running;
            for (const auto& run : RunRegistry::instance().snapshot()) {
                if (run.chat_name == app.chat_name && (!running || run.started_at_ms < running->started_at_ms))
                    running = run;
            }
            if (running) {
                g_cancel.store(false);
                g_turn_active.store(true);
                tui::watch_responsive_run(SessionManager::instance().get_or_create(app.chat_name), running->run_id, app.messages,
                                          app.pending_input, app.history_revision);
                g_turn_active.store(false);
                g_cancel.store(false);
                reload_active_tui_chat(app);
                app.composer_gap_ready = false;
                continue;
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
                json event = app.pending_input.front().event;
                app.pending_input.pop_front();
                tui::save_queued_input(app.chat_name, app.pending_input);
                // The idle composer's blank row may already be above us; a
                // queued hook gets one like a user message does.
                tui::render_event(event, !app.composer_gap_ready);
                std::cout << std::flush;
                app.messages.push_back(std::move(event));
                app.composer_gap_ready = false;
                if (!handle_tui_turn(app))
                    break;
                continue;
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
            } else if (!read_tui_input(input, app.composer_gap_ready,
                                       SessionManager::instance().get_or_create(app.chat_name).security_mode)) {
                break; // Input closed (Ctrl+D)
            }
            apply_ready_chat_titles(app);
            if (input.empty())
                continue;
            prefetch_models();

            bool run_agent = false;
            if (input[0] == '!') { // Bash mode
                std::string cmd = input.substr(1);
                while (!cmd.empty() && std::isspace(static_cast<unsigned char>(cmd.front())))
                    cmd.erase(cmd.begin());
                tui::set_conversation_screen(false); // Interactive programs own their terminal buffers.
                handle_shell_shortcut(app, cmd);
                continue;
            } else if (input[0] == '/') { // Command input
                const bool previous_empty = app.messages.empty();
                g_cancel.store(false);
                g_turn_active.store(true);
                CommandResult r = dispatch_command(input, app.messages, app.history_revision);
                g_turn_active.store(false);
                if (r == CommandResult::Exit)
                    break;
                sync_chat_after_command(app, previous_empty);
                if (r == CommandResult::Continue)
                    continue;
                run_agent = true;
            } else { // Normal user input
                app.messages.push_back({{"role", "user"}, {"content", pending ? pending->text : input}});
                if (pending)
                    save_chat_session_state(app);
                run_agent = true;
            }

            if (run_agent && !handle_tui_turn(app))
                break;
        } catch (const ChatHistoryConflict& error) {
            g_turn_active.store(false);
            g_cancel.store(false);
            app.composer_gap_ready = false;
            std::cout << "\n"
                      << tui::c(tui::kGray) << error.what() << ". Newer saved history was kept; reload with /chats before continuing."
                      << tui::c(tui::kReset) << "\n";
        }
    }
    apply_ready_chat_titles(app);
    linenoiseSetContinuousMode(0);
    std::cout << "\nExiting...\n";
}

void run_server() {
    // Once a minute while work runs: what is running and for how long. A tool
    // that should have returned (bash moves to a terminal after its limit)
    // shows up here even if the rest of the server is stuck.
    auto next = std::chrono::steady_clock::now() + std::chrono::minutes(1);
    while (!g_stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (std::chrono::steady_clock::now() < next)
            continue;
        next += std::chrono::minutes(1);
        json runs = json::array();
        for (const auto& run : RunRegistry::instance().snapshot())
            runs.push_back({{"run_id", run.run_id}, {"chat", run.chat_name}, {"status", run.status}});
        json tools = running_tool_calls();
        if (!runs.empty() || !tools.empty())
            nebula::debug::write("server.heartbeat", {{"runs", runs}, {"tools", tools}});
    }
}

void shutdown_runtime(AppState& app, RuntimeThreads& threads) noexcept {
    nebula::runtime::set_ready(false);
    g_stop = true;
    stop_model_registry_refresh();
    stop_model_prefetch();
    try {
        for (const auto& run : RunRegistry::instance().snapshot())
            RunRegistry::instance().cancel(run.run_id);
    } catch (...) {
    }
    try {
        SessionManager::instance().close_all_event_buses();
    } catch (...) {
    }
    try {
        if (app.server)
            app.server->stop();
    } catch (...) {
    }
    try {
        hook_worker_notify();
    } catch (...) {
    }

    auto finish_thread = [](std::thread& thread) noexcept {
        if (!thread.joinable())
            return;
        try {
            thread.join();
        } catch (...) {
            // A failed owner join is an invariant failure; detaching would
            // let the worker access application state during destruction.
            std::terminate();
        }
    };
    finish_thread(threads.hook_worker);
    finish_thread(threads.http_thread);
    try {
        TaskSupervisor::instance().shutdown(std::chrono::seconds(2));
    } catch (...) {
    }
    shutdown_bash_processes();
}
