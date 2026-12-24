#pragma once

#include "util/json.hpp"
#include <functional>
#include <optional>
#include <string>

struct PendingInputSnapshot {
    nebula::Json entries;
    std::string revision;
};

// Serialize a read/modify/write with chat rename and deletion. The mutation
// returns true to commit. A missing chat has no snapshot.
std::optional<PendingInputSnapshot> pending_input_snapshot(const std::string& chat,
                                                           const std::function<bool(PendingInputSnapshot&)>& mutate = {});
