#pragma once

#include <atomic>
#include <future>
#include <string>

namespace tui {

struct Options {
    std::string agent;         // "" for the default
    std::string security_mode; // "" for the agent's own
    bool continue_chat = false;
    std::string warning; // shown once at the start
    std::string remote = {};
    bool show_banner = true;
    bool force_new_chat = false;
    std::string initial_cwd = {};
    bool show_resume_context = false;
};

// A selection from /connect, consumed after the event feed closes.
inline std::string next_connection;

// A runtime switch can fork a new private runtime. Join both editor lookups
// before leaving the current session, even on an exception.
inline std::atomic<bool> closing{false};
inline std::future<void> command_lookup;

// Shows the runtime connect_runtime chose until the user leaves. Returns the
// process's exit code.
int run(const Options& options);

} // namespace tui
