#pragma once
#include "util/json.hpp"
#include <string>

using json = nebula::Json;

// Public API for the bash tool's safety config.
// Used by commands.cc to let the user manage safe/unsafe patterns.
void add_safe_pattern(const std::string& pattern);
void add_unsafe_pattern(const std::string& pattern);

// Runs the same bash implementation used by the native bash tool.
// Set confirm=false for direct user shell shortcuts such as !cmd.
json run_bash_command(const std::string& cmd, bool confirm = true);

// After owned workers join, terminate background processes left by Bash tools.
void shutdown_bash_processes();
