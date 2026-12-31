#include "runtime/runtime_info.hpp"
#include "build_version.hpp"
#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "platform/sandbox.hpp"
#include "runtime/paths.hpp"
#include "runtime/wsl_side.hpp"
#include "util/json_io.hpp"
#include <algorithm>
#include <filesystem>

#include <atomic>
#include <cstdlib>
#include <string>
#include <utility>

namespace nebula::runtime {
const char* const kVersion = NUBOLS_BUILD_VERSION;
namespace {

std::atomic<bool> g_ready{false};

} // namespace

json version_json() {
    const std::filesystem::path executable = nebula::platform::executable_path();
    const bool error = executable.empty();
    const auto host = nebula::platform::host_info();
    return {{"name", kName},
            {"version", kVersion},
            {"api_version", kApiVersion},
            {"build", {{"revision", NUBOLS_BUILD_REVISION}, {"dirty", NUBOLS_BUILD_DIRTY}}},
            {"installation",
             {{"executable", error ? "" : executable.string()},
              {"directory", error ? "" : executable.parent_path().string()},
              {"os", host.os},
              {"architecture", host.architecture}}}};
}

// Where the commands of this runtime run; `wsl` names the distribution.
static json host_json() {
    json host = {{"os", nebula::platform::os_name()}};
    if (const char* distro = std::getenv("WSL_DISTRO_NAME"); distro && *distro && host["os"] == "linux")
        host["wsl"] = distro;
    // Folders in these run in them (http/wsl_bridge.hpp).
    if (const auto setup = wsl::setup(); !setup.program.empty()) {
        host["mode"] = setup.mode; // where sessions run
        if (auto names = nebula::platform::wsl_distributions(); !names.empty()) {
            // The chosen one is the one plain Linux paths mean.
            std::stable_partition(names.begin(), names.end(), [&](const std::string& name) {
                return name == setup.distro;
            });
            host["distributions"] = names;
        }
    }
    return host;
}

json capabilities_json() {
    json result = {{"name", kName},
                   {"version", kVersion},
                   {"api_version", kApiVersion},
                   {"host", host_json()},
                   {"features",
                    {{"agents", true},
                     {"asks_first_header", true},
                     {"sandbox", !nebula::platform::sandbox_mechanism().empty()},
                     {"capability_management", true},
                     {"chat_capability_selection", true},
                     {"chat_selection", true},
                     {"chat_navigation", true},
                     {"terminal_frontend", true},
                     {"chat_streaming", "sse"},
                     {"composer_queue", true},
                     {"filename_titles", true},
                     {"history_transcript", true},
                     {"revision_checked_sends", true},
                     {"live_turn_events", true},
                     {"explicit_workspace_paths", true},
                     {"model_selection", true},
                     {"provider_device_auth", true},
                     {"pending_input", true},
                     {"reasoning_effort", true},
                     {"run_cancellation", true},
                     {"security_modes", true},
                     {"session_cwd", true},
                     {"structured_commands", true},
                     {"system_prompt_transparency", true},
                     {"pasted_images", true},
                     {"sign_in_terminal", true},
                     {"terminal_streams", true},
                     {"transient_chats", true},
                     {"user_subagents", true},
                     {"workspace_changes", true},
                     {"workspace_raw", true},
                     {"workspace_rename", true},
                     {"workspace_revert", true}}}};
    json metadata = external_metadata_json();
    if (!metadata.empty())
        result["runtime_metadata"] = std::move(metadata);
    return result;
}

json external_metadata_json() {
    const char* raw = std::getenv("NUBOLS_RUNTIME_METADATA");
    if (!raw || !*raw)
        return json::object();
    json parsed = json::parse(raw, nullptr, false);
    return parsed.is_object() ? parsed : json::object();
}

std::string external_system_context() {
    const char* raw = std::getenv("NUBOLS_SYSTEM_CONTEXT");
    if (!raw || !*raw)
        return "";
    constexpr std::size_t maximum_size = 16 * 1024;
    std::string context(raw);
    if (context.size() > maximum_size)
        return "";
    return context;
}

bool ready() {
    return g_ready.load(std::memory_order_acquire);
}

void set_ready(bool value) {
    g_ready.store(value, std::memory_order_release);
}

json liveness_json() {
    return {{"status", "ok"}, {"live", true}};
}

json readiness_json() {
    const bool is_ready = ready();
    return {{"status", is_ready ? "ready" : "starting"}, {"ready", is_ready}};
}

} // namespace nebula::runtime
