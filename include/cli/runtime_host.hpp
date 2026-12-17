#pragma once

#include "cli/options.hpp"

// Runs the runtime in this process until it is told to stop.

// Ctrl+C and SIGTERM stop it cleanly; a second one ends it at once.
void stop_on_signals();

// `nubols --serve`: answers on the configured port.
int run_server(const CliOptions& cli);

// For one terminal on this computer, over a private socket. Writes where it
// listens to `owner` once it is ready. Stops when the owner sends a byte; ends
// at once when the owner dies.
int run_private_runtime(const CliOptions& cli, int owner);
// The local runtime frontends share (see cli/shared_runtime.hpp). Returns
// kSharedRuntimeAlreadyRunning when another holds its directory.
int run_shared_runtime(const CliOptions& cli);
constexpr int kSharedRuntimeAlreadyRunning = 3;
