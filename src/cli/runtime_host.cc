#include "cli/runtime_host.hpp"
#include "agent/tool_executor.hpp"
#include "config/config.hpp"
#include "config/ext_commands.hpp"
#include "config/hooks.hpp"
#include "config/mcp.hpp"
#include "config/skills.hpp"
#include "hooks/hooks_runner.hpp"
#include "http/frontend_events.hpp"
#include "http/frontend_view.hpp"
#include "http/hook_sources.hpp"
#include "http/http_server.hpp"
#include "http/private_listener.hpp"
#include "http/security.hpp"
#include "platform/process.hpp"
#include "remote/model_registry.hpp"
#include "runtime/configuration/model_picker.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/paths.hpp"
#include "runtime/runtime_info.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/bash.hpp"
#include "tools/builtins.hpp"
#include "tui/background_view.hpp"
#include "tui/colors.hpp"
#include "tui/session_print.hpp"
#include "util/debug_log.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace {
void request_stop(int) {
    if (g_stop.load())
        std::_Exit(1);
    g_stop.store(true);
}

struct RuntimeThreads {
    std::thread hook_worker;
    std::thread http_thread;
};

// Everything both kinds of runtime need before they answer requests.
void load_runtime(const CliOptions& cli) {
    nebula::runtime::set_ready(false);
    nebula::runtime::configure_paths({cli.workspace_root, cli.nebula_dir});
    configure_model_registry((nebula::runtime::nebula_root() / "cache").string());
    // Long-running TUI and server processes keep model limits current.
    enable_model_registry_refresh(load_config().value("model_registry_fetch", true));
    // The server always keeps a log (rotated at 10 MB): a hang or a lost
    // message on a remote workspace can't be diagnosed after a restart otherwise.
    if (cli.debug || cli.server_mode) {
        const auto log_path =
            cli.debug ? nebula::runtime::nebula_root() / "nubols-debug.log" : nebula::runtime::nebula_root() / "logs" / "server.log";
        std::error_code ignored;
        std::filesystem::create_directories(log_path.parent_path(), ignored);
        nebula::debug::initialize(log_path);
        std::cerr << "[debug] logging to " << log_path << "\n";
        nebula::debug::write("runtime.bootstrap.started", {{"mode", cli.server_mode ? "server" : "tui"},
                                                           {"workspace", nebula::runtime::workspace_root().string()},
                                                           {"nebula_dir", nebula::runtime::nebula_root().string()}});
    }
    register_builtin_tools();
}

// Settings from before agent profiles are ignored: say so.
std::string ignored_settings_warning() {
    const auto warning = config_leftover_agent_settings_message();
    if (!warning.empty())
        nebula::debug::write("config.ignored_agent_settings", {{"warning", warning}});
    return warning;
}

void serve_until_stopped() {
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

void shutdown_runtime(httplib::Server* server, RuntimeThreads& threads) noexcept {
    nebula::runtime::set_ready(false);
    g_stop = true;
    stop_model_registry_refresh();
    nebula::runtime::stop_model_prefetch();
    try {
        for (const auto& run : RunRegistry::instance().snapshot())
            RunRegistry::instance().cancel(run.run_id);
    } catch (...) {
    }
    try {
        SessionManager::instance().close_all_event_buses();
        nebula::http::close_frontend_events();
    } catch (...) {
    }
    try {
        if (server)
            server->stop();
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

// Owns the process from start to finish, and reports what ends it early.
int run_host(const std::function<void()>& body) {
    try {
        body();
        nebula::debug::write("runtime.shutdown", {{"status", "success"}});
        nebula::debug::shutdown();
        return 0;
    } catch (const std::exception& error) {
        nebula::debug::write("runtime.fatal", {{"error", error.what()}});
        nebula::debug::shutdown();
        std::cerr << "nubols: " << error.what() << "\n";
        return 1;
    }
}

void print_line(const std::string& line) {
    static std::mutex mutex;
    std::lock_guard<std::mutex> lock(mutex);
    std::cout << line << "\n" << std::flush;
}

json custom_banner() {
    std::ifstream file(nebula_dir() + "/banner.txt");
    if (!file.good())
        return nullptr;
    std::ostringstream text;
    text << file.rdbuf();
    return text.str();
}
} // namespace

void stop_on_signals() {
    nebula::platform::install_stop_signals(request_stop);
}

int run_server(const CliOptions& cli) {
    stop_on_signals();
    return run_host([&] {
        load_runtime(cli);
        set_diagnostic_sink([](const json& event) {
            print_line(tui::diagnostic_line(event));
        });
        load_skills();
        load_ext_commands();
        init_mcp_catalog();
        print_banner(custom_banner());

        const int port = load_http_port();
        const auto security = load_http_security_config();
        httplib::Server server;
        setup_http_api(server, security);
        set_serve_mode(true);
        set_session_prompt_sink(push_session_event);
        const auto hooks = load_hooks();
        // A host can wait for readiness without introducing cloud logic into
        // the standalone runtime.
        nebula::runtime::set_ready(true);
        nebula::debug::write("runtime.ready", {{"mode", "server"}, {"http_enabled", true}, {"port", port}});
        print_server_info(frontend_chat_json("", "none", true), port);

        if (const auto warning = ignored_settings_warning(); !warning.empty())
            std::cerr << "nubols: warning: " << warning << "\n";
        if (config_get_model().empty())
            std::cerr << "nubols: warning: no model is set. Set model: on the Default agent (" << nebula_dir()
                      << "/agents/default.md) or pick one in the model picker.\n";

        configure_webhook_source(hooks, &server);
        RuntimeThreads threads;
        try {
            threads.hook_worker = std::thread(hook_worker_run);
            threads.http_thread = std::thread([&] {
                nebula::debug::write("http.listening", {{"address", security.bind_address}, {"port", port}});
                print_line(std::string(tui::c(tui::kSlate)) + "[http]" + tui::c(tui::kReset) + tui::c(tui::kGray) + " listening on " +
                           tui::c(tui::kReset) + security.bind_address + ":" + std::to_string(port));
                server.listen(security.bind_address, port);
            });
            serve_until_stopped();
        } catch (...) {
            // RuntimeThreads owns joinable threads: join them before the error
            // leaves, or std::thread ends the process.
            shutdown_runtime(&server, threads);
            throw;
        }
        shutdown_runtime(&server, threads);
    });
}

int run_private_runtime(const CliOptions& cli, int owner) {
    stop_on_signals();
    return run_host([&] {
        load_runtime(cli);
        nebula::http::install_frontend_events("When you tell the user about this terminal, mention they can watch or take it over "
                                              "with /terminal {name} (Esc twice returns).");
        load_skills();
        load_ext_commands();
        init_mcp_catalog();
        set_serve_mode(false);
        set_session_prompt_sink(push_session_event);
        configure_webhook_source(load_hooks(), nullptr);
        // Warm /models now so the picker opens instantly; NUBOLS_MODELS_PREFETCH=0 skips it.
        if (const char* prefetch = std::getenv("NUBOLS_MODELS_PREFETCH"); !(prefetch && std::string(prefetch) == "0"))
            nebula::runtime::prefetch_models();
        RuntimeThreads threads;
        threads.hook_worker = std::thread(hook_worker_run);
        try {
            auto listener = std::make_unique<nebula::http::PrivateListener>();
            nebula::runtime::set_ready(true);
            nebula::debug::write("runtime.ready", {{"mode", "tui"}, {"http_enabled", false}, {"port", nullptr}});
            const std::string ready = json{{"socket", listener->socket_path()},
                                           {"host", listener->host()},
                                           {"port", listener->port()},
                                           {"token", listener->token()},
                                           {"workspace", nebula::runtime::workspace_root().string()},
                                           {"warning", ignored_settings_warning()}}
                                          .dump() +
                                      "\n";
            if (!nebula::platform::write_owner_message(owner, ready))
                g_stop = true;
            if (!g_stop) {
                const auto event = nebula::platform::wait_for_owner(owner, g_stop);
                if (event == nebula::platform::OwnerLinkEvent::Goodbye) {
                    g_stop = true;
                } else if (event == nebula::platform::OwnerLinkEvent::Died) {
                    // The terminal's process died, and another may already show the
                    // same chat. End as if this were one process: what is saved
                    // stays, nothing is written late, and commands stop with us.
                    if (!listener->socket_path().empty()) {
                        std::error_code ignored;
                        std::filesystem::remove_all(std::filesystem::path(listener->socket_path()).parent_path(), ignored);
                    }
                    nebula::debug::write("runtime.shutdown", {{"status", "owner_died"}});
                    std::_Exit(1);
                }
            }
            shutdown_runtime(nullptr, threads);
        } catch (...) {
            shutdown_runtime(nullptr, threads);
            throw;
        }
    });
}
