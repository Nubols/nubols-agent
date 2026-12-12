#pragma once

#include "cli/options.hpp"
#include "config/agent_md.hpp"
#include "config/config.hpp"
#include "config/hooks.hpp"
#include "hooks/hooks_runner.hpp"
#include "http/security.hpp"
#include "json.hpp"
#include "tui/queued_input.hpp"

#include "httplib.h"

#include <atomic>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;

struct AppState {
    std::vector<std::string> pending_titles;
    bool composer_gap_ready = false;
    std::deque<tui::QueuedInput> pending_input;
    int api_port = 7777;
    HttpSecurityConfig http_security;
    std::string chat_name;
    json messages = json::array();
    std::string history_revision = "transient";
    std::optional<AgentDef> tui_agent;
    HooksConfig hooks_cfg;
    std::unique_ptr<httplib::Server> server;
};

struct RuntimeThreads {
    std::thread hook_worker;
    std::thread http_thread;
};

void install_signal_handlers();
void bootstrap_app(const CliOptions& cli, AppState& app);
RuntimeThreads start_runtime(AppState& app);
void run_tui(AppState& app);
void run_server();
void shutdown_runtime(AppState& app, RuntimeThreads& threads) noexcept;
