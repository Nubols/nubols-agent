#include "runtime/paths.hpp"
#include "platform/fs.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/wsl_side.hpp"
#include <algorithm>
#include <atomic>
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

fs::path state_root() {
    const std::string own = env_value("NUBOLS_STATE_DIR");
    return own.empty() ? nebula_root() : fs::path(own);
}

namespace {
std::atomic<ReadTime> last_change{ReadTime{}}; // never, outside a server
}
bool still_fresh(ReadTime when) {
    const ReadTime change = last_change;
    return change != ReadTime{} && when > change && std::chrono::steady_clock::now() - when < std::chrono::milliseconds(250);
}
void files_changed() {
    last_change = std::chrono::steady_clock::now();
}

std::string capability_cwd(const std::string& cwd) {
    auto path = cwd;
    if (path.empty()) {
        const auto* run = current_run_context();
        path = run && !run->working_directory.empty() ? run->working_directory : workspace_root().string();
    }
    if (wsl::out_of_reach(path))
        return path;
    return fs::absolute(path).lexically_normal().string();
}
// The search for a project's own files ends at a home folder, whose .nubols is
// not a project's. A computer with WSL has two, and both sides stop at both.
static bool is_home(const fs::path& path) {
    const std::string home = nebula::platform::home_dir();
    if (!home.empty() && path == fs::path(home).lexically_normal())
        return true;
    if (wsl::joined())
        return path == workspace_root().lexically_normal();
    const auto inside = wsl::parse_folder(path.string());
    return inside && (inside->path == "/root" || fs::path(inside->path).parent_path() == "/home");
}
std::vector<std::string> capability_directories(const std::string& cwd) {
    if (wsl::out_of_reach(cwd))
        return {nebula_root().string()};
    std::vector<fs::path> ancestors;
    for (auto p = fs::path(capability_cwd(cwd));; p = p.parent_path()) {
        if (is_home(p))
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
