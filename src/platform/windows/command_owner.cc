#include "platform/command_owner.hpp"

// Windows tracks process trees natively via Win32 Job Objects inside
// src/platform/windows/subprocess.cc and src/platform/windows/pty.cc, so the
// POSIX forked command-owner helper is a no-op here.

int command_owner_entry(int, char**) {
    return -1;
}

pid_t fork_command_owner(CommandOwner&, int, int) {
    return -1;
}

bool command_owner_status(CommandOwner&, int&) {
    return false;
}

void stop_command_owner(CommandOwner&) {}

void retain_command_owner(CommandOwner) {}

void shutdown_command_owner(CommandOwner&) {}

void shutdown_command_owners() {}
