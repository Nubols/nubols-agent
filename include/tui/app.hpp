#pragma once

#include <string>

namespace tui {

struct Options {
    std::string agent;         // "" for the default
    std::string security_mode; // "" for the agent's own
    bool continue_chat = false;
    std::string warning; // shown once at the start
    std::string remote = {};
};

// A selection from /connect, consumed after the current runtime closes.
inline std::string next_connection;

// Shows the runtime connect_runtime chose until the user leaves. Returns the
// process's exit code.
int run(const Options& options);

} // namespace tui
