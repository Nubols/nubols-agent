#pragma once

#include "cli/options.hpp"
#include "client/runtime_client.hpp"

#include <filesystem>
#include <memory>
#include <string>

// The local runtime every frontend on this computer shares: terminals and the
// desktop app watch the same sessions. The first one to need it starts it, as
// a process of its own; each holds a lease while it uses it, and it ends a
// while after the last lease ends and its last turn finishes.
//
// It is found through runtime.json in its .nubols directory (owner-only),
// which names a loopback port and the token for this run. A lock beside it
// makes sure only one runs per directory.

// Where the shared runtime for these options keeps its state.
std::filesystem::path shared_runtime_root(const CliOptions& cli);

// The shared runtime, started if none answers. Throws when it cannot start.
nebula::client::Endpoint ensure_shared_runtime(const CliOptions& cli);

// Keeps the shared runtime alive while it exists: one open connection, no
// thread. Throws when the runtime does not take it.
class SharedRuntimeLease {
public:
    explicit SharedRuntimeLease(const nebula::client::Endpoint& endpoint);
    ~SharedRuntimeLease();
    SharedRuntimeLease(const SharedRuntimeLease&) = delete;
    SharedRuntimeLease& operator=(const SharedRuntimeLease&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// `nubols --local-runtime`: for a host such as the desktop app. Starts or finds
// the shared runtime, prints its endpoint as one JSON line, and holds a lease
// until standard input closes.
int attach_local_runtime(const CliOptions& cli);

// Whether a terminal shares the local runtime (NUBOLS_PRIVATE_RUNTIME=1 keeps
// one of its own, as before).
bool share_local_runtime();
