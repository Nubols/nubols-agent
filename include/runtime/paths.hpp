#pragma once

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

namespace nebula::runtime {

struct PathOverrides {
    std::string workspace_root;
    std::string nebula_dir;
};

// Resolves explicit arguments, then NUBOLS_* environment variables, then
// standalone-compatible defaults. Relative overrides are resolved against the
// process CWD before the workspace root is installed as the process CWD.
void configure_paths(const PathOverrides& overrides = {});

std::filesystem::path workspace_root();
std::filesystem::path nebula_root();
// What only this runtime uses and another one must not: its address, logs and
// work files. The same folder, except in WSL, where nebula_root is Windows'.
std::filesystem::path state_root();
// The .nubols directory these options name, before configure_paths: the
// override, then NUBOLS_DIR, then ~/.nubols.
std::filesystem::path resolve_nebula_dir(const std::string& override_dir = "");

// One message asks for the same definitions dozens of times, and each look at
// them costs time, most of all from WSL. What a server read at `when` serves for
// a moment, until files_changed(): each request and each tool call that ends.
using ReadTime = std::chrono::steady_clock::time_point;
bool still_fresh(ReadTime when);
void files_changed();

std::string capability_cwd(const std::string& cwd = "");
std::vector<std::string> capability_directories(const std::string& cwd = "");

} // namespace nebula::runtime
