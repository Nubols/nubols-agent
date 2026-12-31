#pragma once

// Operating-system process primitives. Each OS implements this header in
// src/platform/<os>/process.cc (selected by the Makefile); no other code
// checks the platform. A Windows port adds src/platform/windows/.

#include <atomic>
#include <cstddef>
#include <ctime>
#include <string>
#include <sys/types.h>
#include <vector>

namespace nebula::platform {

// "linux" or "macos".
const char* os_name();

// The WSL distributions installed on this Windows, the default one first,
// without starting WSL; none elsewhere.
std::vector<std::string> wsl_distributions();

// This process's ID.
long long process_id();

// Thread-safe conversion of a time to UTC / local calendar fields.
std::tm utc_time(std::time_t time);
std::tm local_time(std::time_t time);

// Absolute path of the running executable, or "" when unknown.
std::string executable_path();

// Starts `argv` as a process that outlives this one: in a session of its own,
// in `cwd`, with standard input and output on the null device and standard
// error appended to `error_log`; nothing else of this process stays open in
// it. Returns its process ID, or -1 where the platform does not support it.
long long spawn_detached(const std::vector<std::string>& argv, const std::string& cwd, const std::string& error_log);
// The program that starts one outside the desktop app's Windows package: the
// exit status of main when these arguments ask for that, else -1.
int start_outside_entry(int argc, char** argv);
// Its exit status once it has ended (128 when a signal ended it); -1 while it runs.
int detached_exit_status(long long pid);
// Connects to 127.0.0.1:`port`, sends `request` (a whole HTTP request) and
// keeps the connection open without reading it, and without a thread: a hold
// the server sees end when release_held_request closes it or this process
// ends. Returns a handle, or -1.
long long hold_loopback_request(int port, const std::string& request);
void release_held_request(long long handle);
// Whether frontends here share one local runtime (spawn_detached works).
bool shares_local_runtime();

// pipe2(fds, O_CLOEXEC | extra_flags) where atomic, else the two-step equivalent.
int pipe_cloexec(int fds[2], int extra_flags = 0);

// write() that reports a closed reader as EPIPE instead of a process-killing
// SIGPIPE, without changing the process-wide signal disposition.
ssize_t write_no_sigpipe(int fd, const void* data, size_t size);

// Ownership of a command's whole process tree, so stopping a command also
// stops what it started. The owner is a forked helper process: these run after
// fork in a multithreaded program and must be async-signal-safe (no locks or
// allocation).
//
//   owner:  own_descendants(), then fork the shell, then track_command(shell)
//   shell:  prepare_command_shell() before exec
//   owner:  signal_command_tree(shell, sig) to stop it
//
// Linux adopts orphaned descendants as a subreaper and signals each child via
// /proc; macOS puts the shell in its own process group and signals the group.
bool own_descendants();
void prepare_command_shell();
void track_command(pid_t shell);
void signal_command_tree(pid_t shell, int sig);

// Closes every descriptor above 2 except keep_a and keep_b (async-signal-safe).
void close_descriptors_except(int keep_a, int keep_b);

// Path the owner can exec to re-enter this binary with a small heap, or
// nullptr where the owner keeps running in the forked image instead.
const char* reexec_path();

// Install SIGINT/SIGTERM stop handler (and ignore SIGPIPE on POSIX).
void install_stop_signals(void (*handler)(int));

// Private-runtime parent/child lifecycle channel. On POSIX `owner` is the
// socketpair fd; on Windows the child talks to its owner over stdio pipes.
enum class OwnerLinkEvent { Goodbye, Died, Interrupted };
bool write_owner_message(int owner, const std::string& data);
OwnerLinkEvent wait_for_owner(int owner, const std::atomic<bool>& stop);

// Open a URL in the user's default browser (non-blocking, best-effort).
bool open_url(const std::string& url);

} // namespace nebula::platform
