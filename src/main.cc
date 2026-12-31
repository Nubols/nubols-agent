#include "cli/batch.hpp"
#include "cli/batch_output.hpp"
#include "cli/connect.hpp"
#include "cli/doctor.hpp"
#include "cli/options.hpp"
#include "cli/runtime_host.hpp"
#include "cli/shared_runtime.hpp"
#include "cli/update.hpp"
#include "platform/process.hpp"
#include "platform/terminal.hpp"
#include "runtime/execution/command_owner.hpp"
#include "runtime/runtime_info.hpp"
#include "util/allocator.hpp"

#include <exception>
#include <iostream>
#include <string>
#include <vector>

static int run_cli(int argc, char** argv) {
    const int owner_entry = command_owner_entry(argc, argv);
    if (owner_entry >= 0)
        return owner_entry;
    const int outside_entry = nebula::platform::start_outside_entry(argc, argv);
    if (outside_entry >= 0)
        return outside_entry;
    if (argc >= 2 && std::string(argv[1]) == "--internal-private-runtime") {
        std::vector<char*> shifted;
        shifted.reserve(static_cast<std::size_t>(argc));
        shifted.push_back(argv[0]);
        for (int i = 2; i < argc; ++i)
            shifted.push_back(argv[i]);
        nebula::configure_allocator();
        const CliOptions cli = parse_cli_options(static_cast<int>(shifted.size()), shifted.data());
        return run_private_runtime(cli, -1);
    }
    // The shared local runtime, and the command a host attaches to it with.
    if (argc >= 2 && (std::string(argv[1]) == "--internal-shared-runtime" || std::string(argv[1]) == "--local-runtime")) {
        const bool host = std::string(argv[1]) == "--internal-shared-runtime";
        std::vector<char*> shifted;
        shifted.reserve(static_cast<std::size_t>(argc));
        shifted.push_back(argv[0]);
        for (int i = 2; i < argc; ++i)
            shifted.push_back(argv[i]);
        nebula::configure_allocator();
        const CliOptions cli = parse_cli_options(static_cast<int>(shifted.size()), shifted.data());
        if (!cli.error.empty()) {
            std::cerr << "nubols: " << cli.error << "\n";
            return 2;
        }
        return host ? run_shared_runtime(cli) : attach_local_runtime(cli);
    }
    nebula::platform::enable_virtual_terminal();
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
            if (!output.finish(2, nebula::Json::object()))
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

    if (!cli.server_mode && !cli.batch_mode && !nebula::platform::is_stdin_tty()) {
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
        if (!cli.runtime_target.empty() && cli.runtime_target != "local") {
            std::vector<std::string> storage = {"nubols", "connect", cli.runtime_target};
            if (!cli.workspace_root.empty()) {
                storage.push_back("--workspace");
                storage.push_back(cli.workspace_root);
            }
            if (cli.continue_chat)
                storage.push_back("--continue");
            std::vector<char*> cargs;
            cargs.reserve(storage.size());
            for (auto& s : storage)
                cargs.push_back(s.data());
            return connect_terminal(static_cast<int>(cargs.size()), cargs.data());
        }
        if (cli.client_mode)
            return client_terminal(cli);
        return local_terminal(cli);
    } catch (const std::exception& error) {
        std::cerr << "nubols: " << error.what() << "\n";
        return 1;
    }
}

int main(int argc, char** argv) {
    return run_cli(argc, argv);
}
