#include "runtime/runtime_info.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

void require(bool condition, const std::string& message) {
    if (condition)
        return;
    std::cerr << "FAIL: " << message << "\n";
    std::exit(1);
}

} // namespace

int main() {
    const json version = nebula::runtime::version_json();
    require(version.at("name") == "nubols", "version identifies Nubols");
    require(version.at("version").is_string() && !version.at("version").get<std::string>().empty(), "runtime version is present");
    require(version.at("api_version") == "1", "API version is stable");

    require(version.at("build").at("dirty").is_boolean(), "dirty build is separate from release version");
    require(!version.at("installation").at("executable").get<std::string>().empty(), "running executable is discoverable");
    require(!version.at("installation").at("architecture").get<std::string>().empty(), "platform is discoverable");

    const json capabilities = nebula::runtime::capabilities_json();
    require(capabilities.at("api_version") == version.at("api_version"), "capabilities report the same API version");
    require(!capabilities.at("host").at("os").get<std::string>().empty(), "where commands run is discoverable");
#ifdef __linux__
    setenv("WSL_DISTRO_NAME", "Ubuntu", 1);
    require(nebula::runtime::capabilities_json().at("host").at("wsl") == "Ubuntu", "a WSL distribution is named");
    unsetenv("WSL_DISTRO_NAME");
    require(!nebula::runtime::capabilities_json().at("host").contains("wsl"), "plain Linux names no distribution");
#endif
    const json& features = capabilities.at("features");
    require(features.at("pasted_images") == true && features.at("sign_in_terminal") == true, "paste and sign-in are discoverable");
    require(features.at("terminal_streams") == true, "terminal streams are discoverable");
    require(features.at("user_subagents") == true, "user subagents are discoverable");
    require(features.at("composer_queue") == true, "the composer queue is discoverable");
    require(features.at("chat_capability_selection") == true, "chat capability selection is discoverable");
    require(features.at("filename_titles") == true, "filename titles are discoverable");
    require(features.at("history_transcript") == true, "history transcript is discoverable");
    require(features.at("revision_checked_sends") == true, "revision checked sends are discoverable");
    require(features.at("live_turn_events") == true, "live turn events are discoverable");
    require(features.at("chat_selection") == true, "chat selection is discoverable");
    require(features.at("terminal_frontend") == true, "attached terminals are discoverable");
    require(features.at("chat_navigation") == true, "brief lists, latest forks and strict deletes are discoverable");
    require(features.at("chat_streaming") == "sse", "SSE streaming is discoverable");
    require(features.at("transient_chats") == true, "transient chat publication is discoverable");
    require(features.at("workspace_changes") == true, "workspace change tracking is discoverable");
    require(features.at("explicit_workspace_paths") == true, "explicit workspace paths are discoverable");
    require(features.at("provider_device_auth") == true, "headless provider authentication is discoverable");
    require(features.at("structured_commands") == true, "command snapshots are discoverable");
    require(features.at("session_cwd") == true, "session CWD is discoverable");

    require(setenv("NUBOLS_RUNTIME_METADATA", R"({"kind":"managed_workspace","resources":{"memory_limit_bytes":2147483648}})", 1) == 0,
            "set external runtime metadata");
    const json managed_capabilities = nebula::runtime::capabilities_json();
    require(managed_capabilities.at("runtime_metadata").at("kind") == "managed_workspace" &&
                managed_capabilities.at("runtime_metadata").at("resources").at("memory_limit_bytes") == 2147483648LL,
            "opaque host metadata is exposed without runtime interpretation");
    require(setenv("NUBOLS_RUNTIME_METADATA", "not-json", 1) == 0, "set malformed external runtime metadata");
    require(!nebula::runtime::capabilities_json().contains("runtime_metadata"), "malformed host metadata is ignored");
    unsetenv("NUBOLS_RUNTIME_METADATA");

    nebula::runtime::set_ready(false);
    require(nebula::runtime::liveness_json().at("live") == true, "liveness is independent from readiness");
    require(nebula::runtime::readiness_json().at("ready") == false, "runtime starts not ready");

    nebula::runtime::set_ready(true);
    require(nebula::runtime::ready(), "runtime readiness can be published");
    require(nebula::runtime::readiness_json().at("status") == "ready", "ready response reports ready status");

    nebula::runtime::set_ready(false);
    require(!nebula::runtime::ready(), "runtime readiness can be withdrawn");

    std::cout << "PASS: runtime discovery and health state\n";
    return 0;
}
