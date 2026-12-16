#include "cli/options.hpp"
#include "platform/sandbox.hpp"
#include "security/security_mode.hpp"

#include <charconv>
#include <iomanip>
#include <ostream>
#include <string>
#include <vector>

namespace {

struct CliFlag {
    std::string usage;
    std::string description;
};

struct CliSection {
    std::string title;
    std::vector<CliFlag> flags;
};

const std::vector<CliSection>& cli_sections() {
    static const std::vector<CliSection> sections = {
        {"Modes",
         {
             {"connect <target>", "Use user@server, https://host, cloud or a saved name (--name, --continue, SSH --workspace)"},
             {"connections", "List saved connections, rename old new, or remove name"},
             {"--serve", "Run the HTTP API and hooks without the interactive TUI"},
             {"--client", "Start the TUI without spawning a local runtime (Cloud, SSH, or HTTPS)"},
             {"--batch <request|->", "Run a task without the TUI; - reads the request from stdin"},
             {"--continue", "Choose a saved chat from this project (Ctrl+Q toggles all chats)"},
             {"doctor", "Check the installation, providers, sandbox and model catalog (--output json)"},
             {"update", "Update this installation (nubols update --help for options)"},
         }},
        {"Batch-only options (require --batch)",
         {
             {"--timeout <seconds>", "Whole job deadline (default: 1800 seconds)"},
             {"--max-requests <count>", "Whole job provider request cap (default: 100)"},
             {"--max-cost <usd>", "Whole job estimated API spend cap in dollars (default: none)"},
             {"--yes", "Approve permission requests for this invocation"},
             {"--output <text|json|jsonl>", "Batch output format (default: text)"},
         }},
        {"Shared options",
         {
             {"--security <mode>", "Select default, sandbox, or full security (TUI and batch)"},
             {"--agent <name>", "Start with a named agent profile"},
             {"--configurer", "Start with the configurer agent and enable agent setup tools"},
             {"--debug", "Write structured diagnostics to .nubols/nubols-debug.log"},
             {"--workspace <path>", "Set the workspace root (default: current directory)"},
             {"--cwd <path>", "Alias for --workspace; set initial chat directory"},
             {"--runtime <target>", "Start on a runtime (local, cloud, user@server, https://host, or saved name)"},
             {"--nubols-dir <path>", "Set the persistent .nubols directory"},
             {"-h, --help", "Show this help message and exit"},
             {"--version", "Show release version, build revision, and installation info as JSON"},
         }},
    };
    return sections;
}

std::string basename(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

} // namespace

CliOptions parse_cli_options(int argc, char** argv) {
    CliOptions options;
    // Determine the requested wire format before validation can return early.
    // Skip option values so a prompt containing "--output" is never a flag.
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--output" && i + 1 < argc) {
            const std::string format = argv[++i];
            if (format == "text" || format == "json" || format == "jsonl") {
                options.batch_output_set = true;
                options.batch_output = format == "json"    ? BatchOutputFormat::Json
                                       : format == "jsonl" ? BatchOutputFormat::Jsonl
                                                           : BatchOutputFormat::Text;
            }
        } else if (arg == "--batch" || arg == "--timeout" || arg == "--max-requests" || arg == "--max-cost" || arg == "--security" ||
                   arg == "--agent" || arg == "--workspace" || arg == "--cwd" || arg == "--runtime" || arg == "--nubols-dir") {
            if (i + 1 < argc && std::string(argv[i + 1]).rfind("--", 0) != 0)
                ++i;
        }
    }

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];

        if (arg == "-h" || arg == "--help") {
            options.help = true;
        } else if (arg == "--version") {
            options.version = true;
        } else if (arg == "--doctor" || (arg == "doctor" && i == 1)) {
            options.doctor = true;
        } else if (arg == "--serve") {
            options.server_mode = true;
        } else if (arg == "--client") {
            options.client_mode = true;
        } else if (arg == "--batch") {
            if (options.batch_mode || i + 1 >= argc || std::string(argv[i + 1]).rfind("--", 0) == 0) {
                options.error = "--batch requires one request (or - for stdin)";
                return options;
            }
            options.batch_mode = true;
            options.batch_prompt = argv[++i];
            if (options.batch_prompt.empty()) {
                options.error = "--batch request must not be empty";
                return options;
            }
        } else if (arg == "--timeout" || arg == "--max-requests") {
            int value = 0;
            if (i + 1 < argc) {
                const std::string text = argv[++i];
                const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
                if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
                    value = 0;
            }
            if (value <= 0) {
                options.error = arg + " requires a positive integer";
                return options;
            }
            options.batch_limits_set = true;
            if (arg == "--timeout")
                options.batch_timeout = value;
            else
                options.batch_max_requests = value;
        } else if (arg == "--max-cost") {
            double value = 0;
            if (i + 1 < argc) {
                const std::string text = argv[++i];
                const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
                if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || !(value > 0) || value > 1e6)
                    value = 0;
            }
            if (value <= 0) {
                options.error = "--max-cost requires a positive dollar amount, for example 0.50";
                return options;
            }
            options.batch_limits_set = true;
            options.batch_max_cost = value;
        } else if (arg == "--output") {
            if (i + 1 >= argc) {
                options.error = "--output requires text, json, or jsonl";
                return options;
            }
            const std::string format = argv[++i];
            options.batch_output_set = true;
            if (format == "json")
                options.batch_output = BatchOutputFormat::Json;
            else if (format == "jsonl")
                options.batch_output = BatchOutputFormat::Jsonl;
            else if (format == "text")
                options.batch_output = BatchOutputFormat::Text;
            else {
                options.error = "--output requires text, json, or jsonl";
                return options;
            }
        } else if (arg == "--yes") {
            options.auto_approve = true;
        } else if (arg == "--security") {
            if (i + 1 >= argc || !parse_security_mode(argv[i + 1])) {
                options.error = "--security requires default, sandbox, or full";
                return options;
            }
            options.security_mode = security_mode_name(*parse_security_mode(argv[++i]));
            if (!nebula::platform::sandbox_supported() && options.security_mode == "sandbox") {
                options.error = "--security sandbox is not available on this operating system; use default or full";
                return options;
            }
        } else if (arg == "--continue") {
            options.continue_chat = true;
        } else if (arg == "--configurer") {
            options.configurer = true;
        } else if (arg == "--debug") {
            options.debug = true;
        } else if (arg == "--agent") {
            if (i + 1 >= argc) {
                options.error = "--agent requires a name";
                return options;
            }
            options.agent_name = argv[++i];
        } else if (arg == "--workspace" || arg == "--cwd" || arg == "--runtime" || arg == "--nubols-dir") {
            if (i + 1 >= argc) {
                options.error = arg + (arg == "--runtime" ? " requires a target" : " requires a path");
                return options;
            }
            const std::string value = argv[++i];
            if (arg == "--workspace" || arg == "--cwd")
                options.workspace_root = value;
            else if (arg == "--runtime")
                options.runtime_target = value;
            else
                options.nebula_dir = value;
        } else {
            options.error = "unknown option: " + arg;
            return options;
        }
    }

    if (options.doctor && (options.batch_mode || options.server_mode || options.continue_chat || options.client_mode))
        options.error = "doctor cannot be combined with --batch, --serve, --client or --continue";
    else if (options.doctor && options.batch_output == BatchOutputFormat::Jsonl)
        options.error = "doctor supports --output text or json";
    else if (options.doctor)
        ;
    else if (options.client_mode && (options.batch_mode || options.server_mode))
        options.error = "--client cannot be combined with --batch or --serve";
    else if (options.batch_mode && (options.server_mode || options.continue_chat))
        options.error = "--batch cannot be combined with --serve or --continue";
    else if (options.batch_limits_set && !options.batch_mode)
        options.error = "--timeout, --max-requests and --max-cost require --batch";
    else if (options.batch_output_set && !options.batch_mode)
        options.error = "--output requires --batch";
    else if (options.auto_approve && !options.batch_mode)
        options.error = "--yes requires --batch";
    else if (options.server_mode && !options.security_mode.empty())
        options.error = "--security is a session option; set HTTP session security through the API";
    return options;
}

void print_cli_help(std::ostream& out, const std::string& program_name) {
    out << "Usage: " << basename(program_name) << " [options]\n\n"
        << "Nubols CLI. Starts an interactive TUI by default, or runs as an HTTP\n"
        << "server with --serve or a non-interactive task with --batch.\nThe TUI requires a terminal.\n";

    for (const auto& section : cli_sections()) {
        out << "\n" << section.title << ":\n";
        for (const auto& flag : section.flags)
            out << "  " << std::left << std::setw(27) << flag.usage << flag.description << "\n";
    }
}
