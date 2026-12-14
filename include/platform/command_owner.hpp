#pragma once
#include <sys/types.h>

// Runtime mains call before bootstrapping: -1 means normal startup. This also
// installs the private re-exec entry so owners do not pin a runtime heap copy.
int command_owner_entry(int argc, char** argv);

// One Linux subreaper per Bash job. The command shell's status is distinct
// from the owner's lifetime: orphaned background descendants stay owned.
struct CommandOwner {
    pid_t pid = -1;
    int lifetime_fd = -1;
    int status_fd = -1;
};
// Returns 0 in the command child, the owner PID in the runtime, -1 on failure.
pid_t fork_command_owner(CommandOwner& owner, int output_read, int output_write);
bool command_owner_status(CommandOwner& owner, int& status);
void stop_command_owner(CommandOwner& owner);
void retain_command_owner(CommandOwner owner);
void shutdown_command_owner(CommandOwner& owner);
// Call after command workers have joined. Closes all leases before joining.
void shutdown_command_owners();
