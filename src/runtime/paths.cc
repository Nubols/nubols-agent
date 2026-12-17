#include "runtime/paths.hpp"
#include "platform/fs.hpp"
#include "runtime/execution/run_context.hpp"
#include <algorithm>
#include <vector>

#include <cstdlib>
#include <mutex>
#include <stdexcept>

namespace fs = std::filesystem;

namespace nebula::runtime {
namespace {

struct ResolvedPaths {
    fs::path workspace;
    fs::path nubols;
};

std::mutex g_paths_mutex;
ResolvedPaths g_paths;
bool g_configured = false;

std::string env_value(const char* name) {
    const char* value = std::getenv(name);
    return value && *value ? value : "";
}

fs::path absolute_from(const std::string& value, const fs::path& base) {
    fs::path path(value);
    if (path.is_relative())
        path = base / path;
    return fs::weakly_canonical(path);
}

fs::path default_nebula_dir(const fs::path& original_cwd) {
    const std::string home = nebula::platform::home_dir();
    return absolute_from(home.empty() ? ".nubols" : home + "/.nubols", original_cwd);
}

void ensure_directory(const fs::path& path, const char* label) {
    const bool existed = fs::exists(path);
    std::error_code ec;
    fs::create_directories(path, ec);
    if (ec || !fs::is_directory(path))
        throw std::runtime_error(std::string("cannot use Nubols ") + label + " directory: " + path.string());
    if (!existed && !nebula::platform::restrict_dir_permissions(path))
        throw std::runtime_error(std::string("cannot protect Nubols ") + label + " directory: " + path.string());
}

ResolvedPaths standalone_defaults() {
    const fs::path cwd = fs::current_path();
    return {cwd, default_nebula_dir(cwd)};
}

ResolvedPaths paths_snapshot() {
    std::lock_guard<std::mutex> lock(g_paths_mutex);
    if (!g_configured) {
        ResolvedPaths defaults = standalone_defaults();
        ensure_directory(defaults.nubols, ".nubols");
        return defaults;
    }
    return g_paths;
}

} // namespace

void configure_paths(const PathOverrides& overrides) {
    const fs::path original_cwd = fs::current_path();

    const std::string workspace_value =
        !overrides.workspace_root.empty() ? overrides.workspace_root : env_value("NUBOLS_WORKSPACE_ROOT");
    const fs::path workspace = workspace_value.empty() ? original_cwd : absolute_from(workspace_value, original_cwd);
    if (!fs::is_directory(workspace))
        throw std::runtime_error("Nubols workspace root is not a directory: " + workspace.string());

    const std::string nebula_value = !overrides.nebula_dir.empty() ? overrides.nebula_dir : env_value("NUBOLS_DIR");
    const fs::path nubols = nebula_value.empty() ? default_nebula_dir(original_cwd) : absolute_from(nebula_value, original_cwd);

    ensure_directory(nubols, ".nubols");

    fs::current_path(workspace);
    std::lock_guard<std::mutex> lock(g_paths_mutex);
    g_paths = {workspace, nubols};
    g_configured = true;
}

fs::path resolve_nebula_dir(const std::string& override_dir) {
    const fs::path cwd = fs::current_path();
    const std::string value = !override_dir.empty() ? override_dir : env_value("NUBOLS_DIR");
    return value.empty() ? default_nebula_dir(cwd) : absolute_from(value, cwd);
}

fs::path workspace_root() {
    return paths_snapshot().workspace;
}
fs::path nebula_root() {
    return paths_snapshot().nubols;
}

std::string capability_cwd(const std::string& cwd) {
    auto path = cwd;
    if (path.empty()) {
        const auto* run = current_run_context();
        path = run && !run->working_directory.empty() ? run->working_directory : workspace_root().string();
    }
    return fs::absolute(path).lexically_normal().string();
}
std::vector<std::string> capability_directories(const std::string& cwd) {
    std::vector<fs::path> ancestors;
    const std::string home = nebula::platform::home_dir();
    for (auto p = fs::path(capability_cwd(cwd));; p = p.parent_path()) {
        if (!home.empty() && p == fs::path(home).lexically_normal())
            break;
        ancestors.push_back(p / ".nubols");
        if (p == p.parent_path())
            break;
    }
    std::reverse(ancestors.begin(), ancestors.end());
    std::vector<std::string> result{nebula_root().string()};
    for (const auto& p : ancestors) {
        std::error_code ec;
        if (!fs::is_directory(p, ec))
            continue;
        auto path = p.lexically_normal().string();
        if (std::find(result.begin(), result.end(), path) == result.end())
            result.push_back(path);
    }
    return result;
}

} // namespace nebula::runtime
