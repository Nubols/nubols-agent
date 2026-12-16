#pragma once
#include "json.hpp"
#include <atomic>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace nebula::runtime {
struct CommandOutput {
    std::string kind; // text, field, heading, list, context, usage, session
    std::string label;
    std::vector<std::string> values;
};
struct CommandOutcome {
    std::vector<CommandOutput> output;
    nlohmann::json data = nlohmann::json::object();
    std::string user_message;
    bool run_agent = false;
    bool history_changed = false; // caller persists with its captured revision
};
// Expands a prompt command template as OpenCode does: $ARGUMENTS is the whole
// argument string; $1, $2.. are quote-grouped words, the highest one taking
// the rest; with no placeholder, arguments are appended after a blank line.
// Then each !`command` block is replaced by run_shell(command), which returns
// false (with error set) to abort.
std::string expand_command_template(const std::string& prompt, const std::string& args,
                                    const std::function<bool(const std::string&, std::string&, std::string&)>& run_shell,
                                    std::string& error);
// Same API allowlist as before; terminal-only builtins remain excluded.
nlohmann::json command_catalog(const std::string& cwd = "");
bool is_command_line(const std::string& line);
// Inspect a built-in snapshot without taking a turn lease or recording a
// message. A shadowing custom command must never execute here.
std::optional<CommandOutcome> inspect_session_command(const std::string& chat, const std::string& line);
// Caller owns the conversation lock and chooses how to present output or inject
// user_message. No terminal IO or process-wide output capture.
CommandOutcome dispatch_session_command(const std::string& chat, const std::string& line, nlohmann::json& messages,
                                        std::atomic<bool>* stop_flag = nullptr, std::function<bool()> cancel_poll = {});
} // namespace nebula::runtime
