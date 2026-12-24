#pragma once

#include "tui/chat.hpp"
#include "util/json.hpp"

#include <functional>
#include <string>
#include <vector>

using json = nebula::Json;

enum class CommandResult {
    Continue, // return to the input prompt
    Exit,     // quit the REPL
    RunAgent, // the chat view holds the turn to start now
};

struct Command {
    std::string name;
    std::string description;
    std::function<CommandResult(tui::ChatView& view, const std::string& args)> fn;
    bool user_defined = false;
};

void register_command(const Command& cmd);

// Registers built-in slash commands. Call once during application startup.
void register_builtin_commands();

// Startup picker shares the chat-list presentation and viewport.
std::string choose_continue_chat();

// Parses and dispatches a /command line.
CommandResult dispatch_command(const std::string& line, tui::ChatView& view);

// Safe navigation/inspection commands can run against a saved snapshot mid-turn.
bool command_available_while_running(const std::string& line);
void dispatch_live_command(const std::string& line);

// Returns a hint string for the current input buffer (used by linenoise).
std::string hint_for_input(const std::string& buf);

// Returns full-line command completions for the current input buffer.
std::vector<std::string> command_completions_for_input(const std::string& buf);

// Runs a command in the runtime and shows its result.
CommandResult run_session_command(const std::string& line, tui::ChatView& view, bool show_output = true);
