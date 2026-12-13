#pragma once

#include <atomic>
#include <string>

namespace tui {

// Runs the user's `!command` in the runtime and shows it on this terminal
// until it ends. The runtime saves its output in the chat's history. False
// when it did not run; the reason is on the screen.
bool run_shell_command(const std::string& chat, const std::string& command, std::atomic<bool>& stop);
// Claude Code's own sign-in, shown the same way.
bool show_claude_login(std::atomic<bool>& stop);
// Antigravity's own sign-in (`agy acp --login`), shown the same way.
bool show_antigravity_login(std::atomic<bool>& stop);

} // namespace tui
