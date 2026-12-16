#pragma once

#include "json.hpp"
#include "tools/terminals.hpp"

#include <future>
#include <memory>
#include <string>

// The user's `!command`: runs in the chat's folder and security mode on a
// terminal of its own, then joins the chat's history without starting a turn.
namespace nebula::runtime {

struct ShellRequest {
    std::string chat;
    std::string command;
    std::string term;
    unsigned short rows = 40, columns = 160;
};

struct ShellRun {
    std::string id; // "~<n>", which no listed terminal can be called
    std::string chat;
    std::string run_id;
    std::shared_ptr<Terminal> terminal;
    // {"exit_code","output","output_truncated","cancelled","history_revision"},
    // ready once the command ended and its history entry is saved.
    std::shared_future<nlohmann::json> result;
};

// Nonempty error: nothing ran. "busy" when the chat has a running turn.
std::shared_ptr<ShellRun> start_shell_command(const ShellRequest& request, std::string* error);
std::shared_ptr<ShellRun> find_shell_command(const std::string& chat, const std::string& id);

// `claude auth login` on a terminal, outside any chat: `chat` is "~auth".
// The result has "exit_code" and the new sign-in "status".
std::shared_ptr<ShellRun> start_claude_login(const ShellRequest& request, std::string* error);
// `agy acp --login` on a terminal, outside any chat: `chat` is "~auth".
std::shared_ptr<ShellRun> start_antigravity_login(const ShellRequest& request, std::string* error);

// The history entry for a finished command; `context` is what the model sees.
nlohmann::json shell_message(const std::string& command, const nlohmann::json& result);

} // namespace nebula::runtime
