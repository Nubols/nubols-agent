#include "cli/connect.hpp"
#include "cli/private_runtime.hpp"
#include "cli/shared_runtime.hpp"
#include "client/connections.hpp"
#include "client/https.hpp"
#include "linenoise.h"
#include "platform/ssh_tunnel.hpp"
#include "platform/terminal.hpp"
#include "runtime/runtime_info.hpp"
#include "tui/app.hpp"
#include "tui/chat.hpp"
#include "tui/colors.hpp"
#include "tui/runtime.hpp"
#include "tui/selector.hpp"
#include "tui/terminal_capture.hpp"
#include <cstdlib>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using namespace std::chrono_literals;
using Tunnel = nebula::platform::SshTunnel;
} // namespace

int serve_terminal() {
    if (nebula::platform::is_stdin_tty() || nebula::platform::is_stdout_tty())
        return 2;
    std::string line;
    if (!std::getline(std::cin, line))
        return 2;
    const auto request = json::parse(line, nullptr, false);
    if (!request.is_object() || request.value("api_version", "") != nebula::runtime::kApiVersion) {
        std::cout << json{{"api_version", nebula::runtime::kApiVersion}}.dump() << "\n" << std::flush;
        return 2;
    }
    if (!request.contains("workspace") || !request["workspace"].is_string())
        return 2;
    CliOptions cli;
    cli.workspace_root = request.at("workspace");
    if (!cli.workspace_root.empty() && !std::filesystem::is_directory(cli.workspace_root))
        throw std::runtime_error("Remote workspace directory does not exist");
    PrivateRuntime runtime(cli);
    auto ready = runtime.wait_until_ready();
    if (!ready)
        return 1;
    std::cout << json{{"api_version", nebula::runtime::kApiVersion},
                      {"socket", ready->endpoint.socket_path},
                      {"host", ready->endpoint.host},
                      {"port", ready->endpoint.port},
                      {"token", ready->endpoint.token},
                      {"workspace", ready->workspace},
                      {"warning", ready->warning}}
                     .dump()
              << "\n"
              << std::flush;
    char ch = 0;
    std::cin.get(ch);
    return 0;
}

namespace {
using namespace nebula::client;

std::string https_host(const std::string& address) {
    auto host = address.substr(8);
    auto colon = host.find(':');
    if (colon != std::string::npos) {
        unsigned port = 0;
        auto end = host.data() + host.size();
        auto parsed = std::from_chars(host.data() + colon + 1, end, port);
        if (parsed.ec != std::errc{} || parsed.ptr != end || !port || port > 65535)
            throw std::runtime_error("Invalid HTTPS port");
        host.resize(colon);
    }
    if (host.empty() || host.front() == '-' || host.front() == '.' || host.size() > 253 ||
        host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != std::string::npos)
        throw std::runtime_error("Use https://host or https://host:port without credentials, paths or query parameters");
    return host;
}

Endpoint authenticate(const std::string& address) {
    std::cout << "Connecting to " << address << "\n" << std::flush;
    linenoiseMaskModeEnable();
    char* input = linenoise("Runtime token: ");
    linenoiseMaskModeDisable();
    std::cout << "\n";
    if (!input || input == linenoiseInterrupted)
        throw std::runtime_error("Connection cancelled");
    std::string token(input);
    linenoiseFree(input);
    if (token.empty() || std::any_of(token.begin(), token.end(), [](unsigned char c) {
            return c <= 32 || c >= 127;
        }))
        throw std::runtime_error("Invalid runtime token");
    return {"", "", 0, token, address};
}

Endpoint cloud_login(bool announce_commands) {
    const auto* configured = std::getenv("NUBOLS_CLOUD_URL");
    const std::string origin = configured && *configured ? configured : "https://nubols.com";
    if (origin.compare(0, 8, "https://") != 0)
        throw std::runtime_error("Cloud requires HTTPS");
    https_host(origin);
    Endpoint login{"", "", 0, "", origin + "/api/workspaces/device"};
    const auto response = https_request(login, "POST", "/start", json{{"client", "terminal"}}.dump(), "application/json", {});
    const auto challenge = json::parse(response.body, nullptr, false);
    if (response.status != 200 || !challenge.is_object() || !challenge["device_code"].is_string() ||
        !challenge["user_code"].is_string())
        throw std::runtime_error("Cloud sign-in unavailable. Try again later.");
    const auto code = challenge.at("user_code").get<std::string>();
    if (code.size() != 9 || code[4] != '-' || code.find_first_not_of("ABCDEFGHJKLMNPQRSTUVWXYZ23456789-") != std::string::npos)
        throw std::runtime_error("Invalid device code");
    const char* gray = tui::c(tui::kGray);
    const char* white = tui::c(tui::kWhite);
    const char* reset = tui::c(tui::kReset);
    const auto body = json{{"device_code", challenge.at("device_code")}}.dump();
    std::string workspace, token;
    int poll_ms = 3000;
    auto next_allowed = std::chrono::steady_clock::now();
    tui::BrowserAuthOptions auth_opts;
    auth_opts.title = "Nubols Cloud sign-in";
    auth_opts.url = origin + "/app#connect";
    auth_opts.code = code;
    auth_opts.wait_label = "Waiting for approval";
    auth_opts.poll_interval_ms = 1000;
    auth_opts.timeout_seconds = 300;
    const auto status = tui::wait_for_browser_auth(auth_opts, [&]() -> tui::BrowserAuthPoll {
        const auto now = std::chrono::steady_clock::now();
        if (now < next_allowed)
            return tui::BrowserAuthPoll::Pending;
        next_allowed = now + std::chrono::milliseconds(poll_ms);
        const auto result = https_request(login, "POST", "/token", body, "application/json", {});
        const auto data = json::parse(result.body, nullptr, false);
        if (!data.is_object())
            return tui::BrowserAuthPoll::Failed;
        if (result.status == 429) {
            poll_ms += 5000;
            next_allowed = std::chrono::steady_clock::now() + std::chrono::milliseconds(poll_ms);
            return tui::BrowserAuthPoll::Pending;
        }
        if (result.status == 400 && data.value("error", "") == "authorization_pending")
            return tui::BrowserAuthPoll::Pending;
        if (result.status != 200)
            return tui::BrowserAuthPoll::Failed;
        workspace = data.value("workspace_id", "");
        token = data.value("access_token", "");
        if (workspace.empty() ||
            workspace.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos ||
            token.compare(0, 14, "nubols_device_") != 0)
            return tui::BrowserAuthPoll::Failed;
        return tui::BrowserAuthPoll::Done;
    });
    if (status == tui::BrowserAuthStatus::Done) {
        const std::string runtime_url = origin + "/api/workspaces/" + workspace + "/runtime";
        save_cloud_session({origin, workspace, token, runtime_url, true});
        if (announce_commands) {
            std::cout << white << "Cloud" << gray << " connected, Open a new chat on this runtime with " << white << "/new" << gray
                      << " or switch to a chat with " << white << "/chats" << reset << "\n";
        }
        return {"", "", 0, token, runtime_url};
    }
    if (status == tui::BrowserAuthStatus::Cancelled)
        throw std::runtime_error("Cloud sign-in cancelled.");
    throw std::runtime_error("Cloud sign-in expired or was refused. Run nubols connect cloud to retry.");
}

void check_endpoint(const Endpoint& endpoint) {
    try {
        const auto info = RuntimeClient(endpoint).get("/runtime/capabilities");
        if (info.value("name", "") != "nubols" || info.value("api_version", "") != nebula::runtime::kApiVersion)
            throw std::runtime_error("Incompatible Runtime API. Update Nubols on both machines.");
        if (!info.contains("features") || !info["features"].is_object() || !info["features"].value("terminal_frontend", false))
            throw std::runtime_error("This runtime does not support terminal connections yet. Update or restart it.");
    } catch (const RuntimeError& e) {
        if (e.status == 401 || e.status == 403)
            throw std::runtime_error("The runtime refused the token");
        if (e.status != 0)
            throw std::runtime_error("Runtime check failed (HTTP " + std::to_string(e.status) + ")");
        throw;
    }
}

std::optional<Endpoint> try_saved_cloud(bool auto_only) {
    const auto saved = load_cloud_session();
    if (!saved || (auto_only && !saved->auto_connect))
        return std::nullopt;
    const auto* configured = std::getenv("NUBOLS_CLOUD_URL");
    const std::string origin = configured && *configured ? configured : "https://nubols.com";
    if (!saved->origin.empty() && saved->origin != origin)
        return std::nullopt;
    Endpoint ep{"", "", 0, saved->token, saved->url};
    try {
        check_endpoint(ep);
        return ep;
    } catch (const RuntimeError& e) {
        if (e.status == 401 || e.status == 403)
            clear_cloud_session();
        return std::nullopt;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}
} // namespace

int manage_connections(int argc, char** argv) {
    const std::string action = argc > 2 ? argv[2] : "list";
    if (action == "list" && argc <= 3) {
        const auto entries = connections();
        if (entries.empty())
            std::cout << "No saved connections. Use nubols connect user@server or nubols connect https://host.\n";
        for (const auto& item : entries) {
            std::cout << item.name << "  " << item.address;
            if (!item.workspace.empty())
                std::cout << "  " << json(item.workspace).dump();
            std::cout << "\n";
        }
    } else if (action == "rename" && argc == 5)
        rename_connection(argv[3], argv[4]);
    else if (action == "remove" && argc == 4)
        remove_connection(argv[3]);
    else
        throw std::runtime_error("Usage: nubols connections [list | rename old new | remove name]");
    return 0;
}

namespace {
struct Terminal {
    std::unique_ptr<PrivateRuntime> local;
    // The shared local runtime, held while this terminal uses it.
    std::unique_ptr<SharedRuntimeLease> shared;
    std::map<std::string, std::unique_ptr<Tunnel>> tunnels;
    CliOptions cli_defaults;
    tui::Options start;
    void open_local(const CliOptions& cli) {
        cli_defaults = cli;
        std::string warning;
        if (share_local_runtime()) {
            // Other terminals and the desktop app may already use it.
            auto endpoint = ensure_shared_runtime(cli);
            shared = std::make_unique<SharedRuntimeLease>(endpoint);
            std::error_code ec;
            auto folder =
                cli.workspace_root.empty() ? std::filesystem::current_path(ec) : std::filesystem::absolute(cli.workspace_root, ec);
            if (!cli.workspace_root.empty())
                std::filesystem::current_path(folder, ec);
            tui::set_local_folder(folder.lexically_normal().string());
            tui::active = "local";
            tui::connect_runtime(std::move(endpoint));
        } else {
            local = std::make_unique<PrivateRuntime>(cli);
            auto ready = local->wait_until_ready();
            if (!ready)
                throw std::runtime_error("Cannot start local runtime");
            std::error_code ec;
            std::filesystem::current_path(ready->workspace, ec);
            tui::active = "local";
            tui::connect_runtime(ready->endpoint);
            warning = ready->warning;
        }
        // Restore saved Cloud connection silently if previously connected.
        if (auto cloud_ep = try_saved_cloud(true)) {
            tui::active = "cloud";
            tui::connect_runtime(std::move(*cloud_ep));
            tui::runtime_connections.at("cloud").address = "cloud";
            tui::active = "local";
        }
        start = {cli.agent_name, cli.security_mode, cli.continue_chat, warning};
    }
    int open_remote_target(const std::string& target, const std::string& workspace = {}, const std::string& name = {},
                           bool continue_chat = false, bool background = false) {
        std::vector<std::string> storage = {"nubols", "connect", target};
        if (!workspace.empty()) {
            storage.push_back("--workspace");
            storage.push_back(workspace);
        }
        if (!name.empty()) {
            storage.push_back("--name");
            storage.push_back(name);
        }
        if (continue_chat)
            storage.push_back("--continue");
        std::vector<char*> args;
        args.reserve(storage.size());
        for (auto& s : storage)
            args.push_back(s.data());
        return open_remote(static_cast<int>(args.size()), args.data(), background);
    }
    bool choose_initial_runtime(const CliOptions& cli) {
        cli_defaults = cli;
        auto read_line_prompt = [](const char* prompt) -> std::optional<std::string> {
            char* raw = linenoise(prompt);
            if (!raw)
                return std::nullopt;
            std::string value(raw);
            linenoiseFree(raw);
            return value;
        };
        for (;;) {
            std::vector<tui::LiveSelectRow> rows;
            std::vector<std::string> actions;
            auto add = [&](std::string action, std::string title, const std::string& desc) {
                tui::LiveSelectRow row;
                row.title = std::move(title);
                row.suffix = std::string(26 > row.title.size() ? 26 - row.title.size() : 2, ' ') + desc;
                rows.push_back(std::move(row));
                actions.push_back(std::move(action));
            };
            add("local", "Start Local runtime", "Run Nubols on this computer");
            add("cloud", "Connect to Nubols Cloud", "Sign in with a browser device code");
            add("ssh", "Connect via SSH", "user@server over SSH");
            add("https", "Connect via HTTPS", "https://host with a runtime token");
            for (const auto& entry : nebula::client::connections())
                add("saved:" + entry.name, entry.name, entry.address + (entry.workspace.empty() ? "" : "  " + entry.workspace));
            const int picked = tui::select_rows("No runtime connected", rows, false, {}, nullptr, {}, "Enter select · Esc quit");
            if (picked < 0)
                return false;
            const std::string& act = actions[static_cast<size_t>(picked)];
            try {
                if (act == "local") {
                    open_local(cli);
                    return true;
                }
                if (act == "cloud") {
                    if (open_remote_target("cloud", cli.workspace_root, {}, cli.continue_chat) == 0)
                        return true;
                } else if (act == "ssh") {
                    const auto target = read_line_prompt("SSH target (user@server): ");
                    if (!target || target->empty())
                        continue;
                    const auto ws = read_line_prompt("Workspace path (optional): ");
                    const auto nm = read_line_prompt("Connection name (optional): ");
                    if (open_remote_target(*target, ws.value_or(""), nm.value_or("")) == 0)
                        return true;
                } else if (act == "https") {
                    const auto url = read_line_prompt("HTTPS URL (https://host): ");
                    if (!url || url->empty())
                        continue;
                    const auto nm = read_line_prompt("Connection name (optional): ");
                    if (open_remote_target(*url, {}, nm.value_or("")) == 0)
                        return true;
                } else if (act.rfind("saved:", 0) == 0) {
                    if (open_remote_target(act.substr(6), {}, {}, cli.continue_chat) == 0)
                        return true;
                }
            } catch (const std::exception& e) {
                std::cerr << "nubols: " << e.what() << "\n";
            }
        }
    }
    int open_remote(int argc, char** argv, bool background = false);
    int run();
};

int Terminal::open_remote(int argc, char** argv, bool background) {
    Connection entry{"", argc > 2 ? argv[2] : "", ""};
    bool resume = false;
    const bool saved = connection_name(entry.address);
    if (saved) {
        auto found = find_connection(entry.address);
        if (!found)
            throw std::runtime_error("Unknown connection. Run nubols connections to list saved names.");
        entry = *found;
    }
    for (int i = 3; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--continue")
            resume = true;
        else if ((arg == "--workspace" || arg == "--cwd") && i + 1 < argc)
            entry.workspace = argv[++i];
        else if (arg == "--name" && !saved && i + 1 < argc)
            entry.name = argv[++i];
        else
            throw std::runtime_error("Invalid connect options. Use --name NAME, --continue or --workspace PATH for SSH.");
    }
    if (entry.address == "cloud" && !saved && nebula::platform::is_stdin_tty()) {
        if (!entry.name.empty())
            throw std::runtime_error("Usage: nubols connect cloud [--continue] [--workspace path]");
        Endpoint endpoint;
        if (auto cached = try_saved_cloud(false)) {
            endpoint = std::move(*cached);
            set_cloud_auto_connect(true);
            if (background) {
                const char* gray = tui::c(tui::kGray);
                const char* white = tui::c(tui::kWhite);
                const char* reset = tui::c(tui::kReset);
                std::cout << white << "Cloud" << gray << " connected, Open a new chat on this runtime with " << white << "/new" << gray
                          << " or switch to a chat with " << white << "/chats" << reset << "\n";
            }
        } else {
            endpoint = cloud_login(background);
            check_endpoint(endpoint);
        }
        tui::active = "cloud";
        tui::connect_runtime(std::move(endpoint));
        tui::runtime_connections.at(tui::active).address = "cloud";
        start = {"", "", resume, "", "cloud", true, !entry.workspace.empty(), entry.workspace};
        return 0;
    }
    const auto& target = entry.address;
    const bool https = target.compare(0, 8, "https://") == 0;
    const auto at = target.find('@');
    const bool ssh =
        at != std::string::npos && at > 0 && at + 1 < target.size() && target.size() <= 255 && target.front() != '-' &&
        target[at + 1] != '-' && target.rfind('@') == at &&
        target.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789@._-") == std::string::npos;
    if ((!https && !ssh) || !nebula::platform::is_stdin_tty()) {
        std::cerr
            << "Usage in a terminal: nubols connect <user@server|https://host|name> [--workspace path] [--continue] [--name name]\n";
        return 2;
    }
    if (https && !entry.workspace.empty())
        throw std::runtime_error("Use /cwd after connecting to an HTTPS runtime");
    const auto host = https ? https_host(target) : target.substr(at + 1);
    if (entry.name.empty())
        entry.name = host;
    if (!connection_name(entry.name))
        throw std::runtime_error("Choose a connection name with --name (letters, digits, dot, dash or underscore)");
    if (std::any_of(entry.workspace.begin(), entry.workspace.end(), [](unsigned char c) {
            return c < 32 || c == 127;
        }))
        throw std::runtime_error("Invalid workspace path");
    bool remember = !saved;
    if (!saved) {
        if (auto previous = find_connection(entry.name)) {
            if (previous->address != target || previous->workspace != entry.workspace)
                throw std::runtime_error("Connection name already used. Choose another with --name.");
            remember = false;
        }
    }
    std::unique_ptr<Tunnel> tunnel;
    PrivateRuntime::Ready ready;
    if (https)
        ready.endpoint = authenticate(target);
    else {
        tunnel = std::make_unique<Tunnel>();
        ready = tunnel->start(target, entry.workspace, nebula::runtime::kApiVersion);
    }
    check_endpoint(ready.endpoint);
    if (remember) {
        try {
            save_connection(entry);
            std::cout << "Saved connection " << entry.name << ".\n";
        } catch (const std::exception& error) {
            std::cerr << "Could not remember this connection: " << error.what() << "\n";
        }
    }
    tui::active = entry.name;
    if (tunnel)
        tunnels.emplace(entry.name, std::move(tunnel));
    tui::connect_runtime(ready.endpoint);
    tui::runtime_connections.at(entry.name).address = target;
    start = {"", "", resume, ready.warning, target};
    return 0;
}

int Terminal::run() {
    tui::TerminalCapture capture;
    tui::on_disconnect_runtime = [&](const std::string& id) {
        if (id == "cloud")
            set_cloud_auto_connect(false);
        tui::runtime_connections.erase(id);
        tunnels.erase(id);
        if (id == "local") {
            local.reset();
            shared.reset();
        }
    };
    tui::on_reconnect_cloud = [&]() -> bool {
        auto cached = try_saved_cloud(false);
        if (!cached)
            return false;
        set_cloud_auto_connect(true);
        const std::string prev = tui::active;
        tui::active = "cloud";
        tui::connect_runtime(std::move(*cached));
        tui::runtime_connections.at("cloud").address = "cloud";
        tui::active = prev;
        return true;
    };
    // A Cloud sign-in that could not connect is not retried until it changes.
    std::string unreachable_cloud;
    tui::on_follow_saved = [&] {
        const auto saved = load_cloud_session();
        const bool wanted = saved && saved->auto_connect;
        const bool connected = tui::runtime_connections.count("cloud") > 0;
        if (wanted && !connected && saved->token != unreachable_cloud) {
            auto endpoint = try_saved_cloud(true);
            if (!endpoint) {
                unreachable_cloud = saved->token;
                return;
            }
            const std::string previous = tui::active;
            tui::active = "cloud";
            tui::connect_runtime(std::move(*endpoint));
            tui::runtime_connections.at("cloud").address = "cloud";
            tui::active = previous;
        } else if (!wanted && connected && tui::active != "cloud") {
            // Disconnected elsewhere. The runtime in use stays until the user leaves it.
            tui::runtime_connections.erase("cloud");
            tunnels.erase("cloud");
        }
    };
    struct ClearHooks {
        ~ClearHooks() {
            tui::on_disconnect_runtime = nullptr;
            tui::on_reconnect_cloud = nullptr;
            tui::on_follow_saved = nullptr;
        }
    } clear_hooks;
    for (;;) {
        const int result = tui::run(start);
        if (result || tui::next_connection.empty())
            return result;
        auto next = std::exchange(tui::next_connection, {});
        auto drop = std::exchange(tui::disconnect, {});
        auto workspace = std::exchange(tui::next_connection_workspace, {});
        auto name = std::exchange(tui::next_connection_name, {});
        const bool keep = std::exchange(tui::keep_active, false);
        const bool force_new = std::exchange(tui::new_chat_on_switch, false);
        auto new_cwd = std::exchange(tui::new_chat_cwd, {});
        const auto previous = tui::active;
        start = {};
        try {
            if (next == "__none__") {
                // Disconnecting the last remaining runtime drops into the setup picker below.
            } else if (tui::runtime_connections.count(next)) {
                tui::active = next;
            } else if (next == "local") {
                open_local(cli_defaults);
            } else {
                open_remote_target(next, workspace, name, false, keep);
            }
            if (keep && tui::runtime_connections.count(previous))
                tui::active = previous;
            if (!drop.empty()) {
                if (drop == "cloud")
                    set_cloud_auto_connect(false);
                tui::runtime_connections.erase(drop);
                tunnels.erase(drop);
                if (drop == "local") {
                    local.reset();
                    shared.reset();
                }
            }
        } catch (const std::exception& e) {
            std::cerr << "nubols: " << e.what() << "\n";
        }
        if (tui::runtime_connections.empty()) {
            if (!choose_initial_runtime(cli_defaults))
                return 0;
        }
        auto& current = tui::runtime_connections.at(tui::active);
        start.remote = current.address;
        start.show_banner = false;
        start.force_new_chat = force_new;
        if (!new_cwd.empty())
            start.initial_cwd = std::move(new_cwd);
        if (force_new)
            current.chat.clear();
        if (!tui::selected_chat.empty()) {
            current.chat = std::exchange(tui::selected_chat, {});
            start.show_resume_context = true;
        }
    }
}
} // namespace

int local_terminal(const CliOptions& cli) {
    Terminal terminal;
    terminal.open_local(cli);
    return terminal.run();
}

int client_terminal(const CliOptions& cli) {
    Terminal terminal;
    terminal.cli_defaults = cli;
    if (auto cloud_ep = try_saved_cloud(true)) {
        tui::active = "cloud";
        tui::connect_runtime(std::move(*cloud_ep));
        tui::runtime_connections.at("cloud").address = "cloud";
        terminal.start = {cli.agent_name, cli.security_mode,           cli.continue_chat, "", "cloud",
                          true,           !cli.workspace_root.empty(), cli.workspace_root};
        return terminal.run();
    }
    if (!terminal.choose_initial_runtime(cli))
        return 0;
    return terminal.run();
}

int connect_terminal(int argc, char** argv) {
    Terminal terminal;
    const int result = terminal.open_remote(argc, argv);
    return result ? result : terminal.run();
}
