#include "cli/batch.hpp"
#include "cli/batch_output.hpp"
#include "cli/connect.hpp"
#include "cli/doctor.hpp"
#include "cli/options.hpp"
#include "cli/private_runtime.hpp"
#include "cli/runtime_host.hpp"
#include "cli/update.hpp"
#include "platform/process.hpp"
#include "runtime/execution/command_owner.hpp"
#include "runtime/runtime_info.hpp"
#include "tui/app.hpp"
#include "tui/runtime.hpp"
#include "tui/terminal_capture.hpp"
#include "util/allocator.hpp"

#include <exception>
#include <iostream>
#include <string>
#include <unistd.h>

static int run_cli(int argc, char** argv) {
    const int owner_entry = command_owner_entry(argc, argv);
    if (owner_entry >= 0)
        return owner_entry;
    if (argc >= 2 && std::string(argv[1]) == "update")
        return run_update(argc, argv);
    nebula::configure_allocator();
    if (argc >= 2 &&
        (std::string(argv[1]) == "connect" || std::string(argv[1]) == "connections" || std::string(argv[1]) == "--ssh-runtime")) {
        try {
            if (std::string(argv[1]) == "connections")
                return manage_connections(argc, argv);
            return std::string(argv[1]) == "connect" ? connect_terminal(argc, argv) : serve_terminal();
        } catch (const std::exception& error) {
            std::cerr << "nubols: " << error.what() << "\n";
            return 1;
        }
    }
    CliOptions cli = parse_cli_options(argc, argv);
    if (cli.help) {
        print_cli_help(std::cout, argv[0]);
        return 0;
    }
    if (!cli.error.empty()) {
        std::cerr << "nubols: " << cli.error << "\n\n";
        print_cli_help(std::cerr, argv[0]);
        if (cli.batch_output_set && cli.batch_output != BatchOutputFormat::Text) {
            BatchOutput output(cli.batch_output);
            output.error(cli.error, "invalid_request");
            if (!output.finish(2, nlohmann::json::object()))
                return 1;
        }
        return 2;
    }
    if (cli.version) {
        std::cout << nebula::runtime::version_json().dump(2) << "\n";
        return 0;
    }
    if (cli.doctor)
        return run_doctor(cli);
    if (cli.configurer && cli.agent_name.empty())
        cli.agent_name = "configurer";

    if (!cli.server_mode && !cli.batch_mode && !isatty(STDIN_FILENO)) {
        std::cerr << "nubols: the TUI requires a terminal; use --serve to start the HTTP runtime or --batch to run a task\n";
        return 2;
    }

    if (cli.batch_mode || cli.server_mode) {
        if (cli.server_mode)
            return run_server(cli);
        stop_on_signals();
        try {
            return run_batch(cli);
        } catch (const std::exception& error) {
            std::cerr << "nubols: " << error.what() << "\n";
            return 1;
        }
    }

    try {
        // The TUI only shows and sends: its runtime is another process, which
        // it reaches through the Runtime API like any other client.
        PrivateRuntime runtime(cli);
        const auto ready = runtime.wait_until_ready();
        if (!ready)
            return 1;
        (void)!chdir(ready->workspace.c_str());
        tui::TerminalCapture capture;
        tui::connect_runtime(ready->endpoint);
        return tui::run({cli.agent_name, cli.security_mode, cli.continue_chat, ready->warning});
    } catch (const std::exception& error) {
        std::cerr << "nubols: " << error.what() << "\n";
        return 1;
    }
}

int main(int argc, char** argv) {
    const auto result = run_cli(argc, argv);
    if (result != 0 || tui::next_connection.empty())
        return result;
    // Leave all terminal modes and close the previous runtime before starting the next one.
    const std::string binary = nebula::platform::executable_path();
    if (tui::next_connection == "local")
        execl(binary.c_str(), "nubols", nullptr);
    else
        execl(binary.c_str(), "nubols", "connect", tui::next_connection.c_str(), nullptr);
    std::cerr << "nubols: cannot switch runtime. Start nubols again.\n";
    return 1;
}
