#pragma once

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

std::string capability_cwd(const std::string& cwd = "");
std::vector<std::string> capability_directories(const std::string& cwd = "");

} // namespace nebula::runtime
