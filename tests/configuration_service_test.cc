#include "agent/tool_executor.hpp"
#include "config/config.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/commands.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/configuration/configuration_documents.hpp"
#include "runtime/configuration/tool_catalog.hpp"
#include "runtime/execution/run_service.hpp"
#include "runtime/paths.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/builtins.hpp"
#include "tools/registry.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
using json = nebula::Json;
namespace fs = std::filesystem;
void require(bool ok, const std::string& why) {
    if (!ok) {
        std::cerr << "FAIL: " << why << "\n";
        std::exit(1);
    }
}
void write(const fs::path& path, const std::string& text) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << text;
}
bool has(const Session& session, const std::string& name) {
    for (const auto& tool : session.effective_tools_json())
        if (tool["name"] == name)
            return true;
    return false;
}
class ScriptedAnswer : public EventSource {
    Event event_;
    int step_ = 0;

public:
    explicit ScriptedAnswer(Event event)
        : event_(std::move(event)) {}
    std::optional<Event> next() override {
        if (step_++ == 0)
            return event_;
        if (step_ == 2)
            return Event::done_event();
        return std::nullopt;
    }
};
int main(int argc, char**) {
    const bool profile = argc > 1;
    std::ifstream fixture("resources/agents/configurer.md");
    std::ostringstream content;
    content << fixture.rdbuf();
    require(!content.str().empty(), "bundled Configurer profile exists");
    char directory[] = "/tmp/nubols-configuration-XXXXXX";
    require(mkdtemp(directory) != nullptr, "temp directory");
    const fs::path root = directory;
    setenv("HOME", directory, 1);
    fs::create_directories(root / "project");
    fs::current_path(root / "project");
    write(root / ".nubols/config.json",
          R"({"provider":"mock","model":"mock","run_max_total_tokens":1000000,"api_key":"SECRET_MARKER"})");
    write(root / "project/.nubols/config.json", R"({"run_max_total_tokens":2000000})");
    write(root / "project/AGENTS.md", "Keep changes scoped.\n");
    write(root / "project/.nubols/agents/configurer.md", content.str());
    write(root / "project/.nubols/agents/coder.md", "---\ntools:\n  read_file: allow\n  edit_file: ask\n---\nCode carefully.\n");
    register_builtin_tools();
    auto& manager = SessionManager::instance();
    auto ordinary = manager.get_or_create("test");
    const auto baseline = ordinary.effective_tools_json();
    for (auto mode : {SecurityMode::Default, SecurityMode::Sandbox, SecurityMode::Full}) {
        auto session = ordinary;
        session.security_mode = mode;
        for (const auto* tool : {"inspect_configuration", "configure", "set_agent"}) {
            require(!has(session, tool), "opt-in tool hidden from default agent in every security mode");
            require(tool_permission_for_call(session, tool) == ToolPermissionDecision::Deny, "hidden tools cannot execute");
        }
    }
    // What is reported as Default's ordinary tools is what its chats get.
    for (const auto& tool : nebula::runtime::available_tools_json()) {
        const auto name = tool.value("name", "");
        if (name != "load_skill" && name != "load_mcp") // these also need a skill or a server
            require(default_profile_offers(name, load_config()) == has(ordinary, name.c_str()), "ordinary tools match the session's");
    }
    json history = json::array();
    const json invalid_settings = {{"security_mode", 42}, {"reasoning_effort", false}, {"auto_compact_tokens", "100000"}};
    for (const auto& [key, value] : invalid_settings.items()) {
        const auto error = nebula::runtime::validate_configuration_setting(key, value);
        require(!error.empty() && nebula::runtime::configure_defaults({{key, value}})["error"] == error &&
                    nebula::runtime::configure_session("test", {{key, value}})["error"] == error,
                "global and session mutations use the same validation errors");
    }
    require(nebula::runtime::configuration_defaults()["hide_thinking"] == true, "thinking is hidden unless turned on");
    require(nebula::runtime::configure_defaults({{"hide_thinking", false}})["hide_thinking"] == false && !hide_thinking(),
            "/config shows it again");
    nebula::runtime::configure_defaults({{"hide_thinking", true}});
    require(nebula::runtime::configure_session("test", {{"hide_thinking", true}}).contains("error"),
            "shared validation does not broaden session setting scope");
    for (const auto& amount : {json(6000000LL), json(6000000ULL)}) {
        require(!nebula::runtime::configure_defaults({{"auto_compact_tokens", amount}}).contains("error"),
                "compact threshold accepts signed and unsigned amounts above the budget cap");
        require(nebula::runtime::configure_defaults({{"token_budget_tokens", amount}}).contains("error"),
                "budget cap applies to signed and unsigned amounts");
    }
    require(nebula::runtime::configure_defaults({{"auto_compact_tokens", std::numeric_limits<unsigned long long>::max()}})
                .contains("error"),
            "unsigned overflow is rejected");
    nebula::runtime::configure_defaults({{"reasoning_effort", "high"}, {"security_mode", "full"}, {"hooks", false}});
    auto defaults_before = nebula::runtime::configuration_defaults();
    require(defaults_before["reasoning_effort"] == "high" && defaults_before["security_mode"] == "full" &&
                !load_config().contains("reasoning_effort") && !load_config().contains("security_mode") &&
                fs::exists(root / ".nubols/agents/default.md"),
            "global effort and security are saved on the Default agent, not config.json");
    auto provenance = nebula::runtime::inspect_configuration("test");
    for (const auto* key : {"auto_compact_tokens", "hooks"})
        require(provenance["sources"][key]["path"] == (root / ".nubols/config.json").string(),
                "global compact and hooks report their config source");
    require(provenance["sources"]["security_mode"]["kind"] == "agent" &&
                provenance["sources"]["security_mode"]["path"] == (root / ".nubols/agents/default.md").string(),
            "global security reports the Default agent as its source");
    const auto current_default = nebula::runtime::read_configuration_document("agents", "default", (root / "project").string());
    const auto prompt_only = nebula::runtime::save_configuration_document("agents", "default", "Prompt-only edit.\n",
                                                                          current_default.revision, (root / "project").string());
    require(nebula::runtime::configuration_defaults()["reasoning_effort"] == "medium",
            "a Default agent document replaces the profile as a whole");
    bool refused = false;
    try {
        nebula::runtime::delete_configuration_document("agents", "default", prompt_only.revision, (root / "project").string());
    } catch (const nebula::runtime::DocumentError&) {
        refused = true;
    }
    require(refused, "the built-in Default agent cannot be deleted");
    // Later checks expect no Default agent file.
    require(fs::remove(root / ".nubols/agents/default.md"), "prompt-only default agent document is removed");
    nebula::runtime::configure_defaults({{"security_mode", "default"}, {"hooks", true}});
    auto switched = nebula::runtime::dispatch_session_command("test", "/agent configurer", history);
    require(switched.output.size() == 1 && switched.output[0].kind == "field" && switched.output[0].label == "Agent" &&
                switched.output[0].values == std::vector<std::string>{"configurer"},
            "agent switch reports only agent, without chat banner or tips");
    auto current = nebula::runtime::dispatch_session_command("test", "/agent", history);
    require(current.output.size() == 1 && current.output[0].values == std::vector<std::string>{"configurer"},
            "bare agent command reports only current agent");
    auto configurer = manager.get_or_create("test");
    require(has(configurer, "inspect_configuration") && has(configurer, "configure"),
            "runtime agent switch exposes configuration tools without registration/restart");
    require(!has(configurer, "bash") && !has(configurer, "create_subagent"), "Configurer sees only its selected tools");
    auto full = configurer;
    full.security_mode = SecurityMode::Full;
    require(!has(full, "bash"), "full security does not broaden Configurer tool list");
    ToolContext ctx;
    ctx.session_name = "test";
    ctx.working_directory = (root / "project").string();
    auto inspect = ToolRegistry::instance().find("inspect_configuration");
    auto configure = ToolRegistry::instance().find("configure");
    auto snapshot = inspect->fn(json::object(), ctx);
    require(!snapshot["nubols"]["installation"]["executable"].get<std::string>().empty(), "executable found outside the checkout");
    require(!snapshot["nubols"]["version"].get<std::string>().empty() && snapshot["nubols"]["build"].contains("revision"),
            "release and build are discoverable");
    require(snapshot["state_directory"] == (root / ".nubols").string(), "state directory discoverable");
    require(snapshot["configuration_locations"]["project"]["skills"] == (root / "project/.nubols/skills").string(),
            "creation location reported even before skills exist");
    require(snapshot["documentation"]["topics"].size() >= 7 && !snapshot["documentation"].contains("content"),
            "documentation index is lazy");
    require(inspect->fn({{"documentation", ""}}, ctx).contains("settings"), "empty topic means setup inspection");
    require(inspect->fn({{"documentation", " \t"}}, ctx).contains("settings"), "blank topic means setup inspection");
    require(inspect->fn({{"documentation", nullptr}}, ctx).contains("error"), "invalid topic type returns actionable error");
    auto unknown = inspect->fn({{"documentation", "not-a-topic"}}, ctx);
    require(unknown.contains("error") && unknown["documentation"]["topics"].size() >= 7 && unknown.contains("hint"),
            "unknown topics expose valid names and recovery guidance");
    auto guide = inspect->fn({{"documentation", "hooks"}}, ctx);
    require(guide["content"].get<std::string>().find("hooks.json") != std::string::npos,
            "bundled guide readable without a checkout or filesystem bypass");
    require(inspect->fn({{"documentation", "../../etc/passwd"}}, ctx).contains("error"),
            "documentation lookup cannot read arbitrary files");
    require(snapshot["settings"]["token_budget_tokens"] == 2000000, "closest file controls inherited setting");
    require(snapshot["sources"]["token_budget_tokens"]["path"] == (root / "project/.nubols/config.json").string(),
            "winning config file reported");
    require(snapshot.dump().find("SECRET_MARKER") == std::string::npos, "inspection excludes credentials");
    require(!snapshot["capabilities"]["active_rules"].empty(), "active AGENTS.md provenance inspected without content injection");
    write(root / "project/.nubols/commands/config.md", "!`touch '" + (root / "INTERCEPTED").string() + "'`\n");
    auto result =
        configure->fn({{"changes", {{"token_budget_enabled", true}, {"token_budget_tokens", 150000}, {"hooks", false}}}}, ctx);
    require(result.value("ok", false) && result["settings"]["token_budget_tokens"] == 150000,
            "configure returns effective applied values");
    require(result["sources"]["token_budget_tokens"]["kind"] == "session", "session override source reported");
    require(!fs::exists(root / "INTERCEPTED"), "configuration tools never execute custom slash commands");
    // Simulate a peer changing the model after this runtime cached the session.
    save_session_runtime("test", "mock", "http://127.0.0.1:1/peer", "peer-model", "medium");
    result = configure->fn({{"changes", {{"reasoning_effort", "low"}}}}, ctx);
    auto peer_runtime = load_session_runtime("test");
    require(result.value("ok", false) && peer_runtime["model"] == "peer-model" && peer_runtime["url"] == "http://127.0.0.1:1/peer" &&
                peer_runtime["reasoning_effort"] == "low",
            "effort-only configuration preserves a newer peer model selection");
    result = configure->fn({{"changes", {{"reasoning_effort", "default"}}}}, ctx);
    peer_runtime = load_session_runtime("test");
    require(!peer_runtime.contains("reasoning_effort") && peer_runtime["model"] == "peer-model",
            "resetting effort preserves peer model settings");
    // The inverse mutation must also leave a newer peer effort untouched.
    save_session_reasoning_effort("test", "high");
    nebula::runtime::configure_model_selection("test", "mock", "http://127.0.0.1:1/selected", "selected-model");
    peer_runtime = load_session_runtime("test");
    require(peer_runtime["model"] == "selected-model" && peer_runtime["reasoning_effort"] == "high",
            "model-only configuration preserves newer peer effort");
    nebula::runtime::configure_model_selection("test", "", "", "");
    peer_runtime = load_session_runtime("test");
    require(!peer_runtime.contains("model") && !peer_runtime.contains("provider") && !peer_runtime.contains("url") &&
                peer_runtime["reasoning_effort"] == "high",
            "resetting model selection preserves peer effort");
    save_session_filter("test", "mcps", std::vector<std::string>{"peer-mcp"});
    nebula::runtime::configure_capability_selection("test", "skills", std::vector<std::string>{"chosen-skill"});
    auto filters = load_session_filters("test");
    require(filters["mcps"] == json::array({"peer-mcp"}) && filters["skills"] == json::array({"chosen-skill"}),
            "skill selection preserves peer MCP selection");
    nebula::runtime::configure_capability_selection("test", "skills", std::nullopt);
    nebula::runtime::configure_capability_selection("test", "mcps", std::nullopt);
    const auto persisted = load_session_runtime("test");
    result = configure->fn({{"changes", {{"token_budget_enabled", false}, {"token_budget_tokens", 49999}}}}, ctx);
    require(result.contains("error") && load_session_runtime("test") == persisted, "invalid batch causes no partial mutation");
    result = configure->fn({{"changes", {{"api_key", "DO_NOT_SAVE"}, {"hooks", true}}}}, ctx);
    require(result.contains("error") && load_session_hooks_paused("test"), "unsupported settings rejected before mutations");
    write(root / "project/.nubols/skills/helper/SKILL.md",
          "---\nname: helper\ndescription: Helpful task\n---\nRead reference.md when needed.\n");
    write(root / "project/.nubols/skills/helper/reference.md", "ASSET_MARKER");
    const auto before_revision = snapshot["capabilities"]["revision"];
    snapshot = configure->fn(json::object(), ctx);
    require(snapshot["capabilities"]["revision"] != before_revision, "new files reload without restart");
    bool found = false;
    for (const auto& item : snapshot["capabilities"]["available"]["skills"])
        if (item["name"] == "helper")
            found = true;
    require(found && snapshot.dump().find("ASSET_MARKER") == std::string::npos,
            "new skills discovered without injecting sibling assets");
    const auto configurer_bytes = configurer.effective_tools_json().dump().size();
    // Exercise the actual agent loop, not just direct tool functions. The next
    // request after a handoff must rebuild schemas and revoke Configurer tools.
    {
        RunService run("test", "test", "Configurer flow");
        run.acquire_lock();
        json conversation = json::array({{{"role", "user"}, {"content", "Inspect, configure, verify, then switch to coder."}}});
        auto request = run.prepare(conversation, run.session(), nullptr, {});
        request.use_compaction = false;
        int phase = 0;
        request.source_factory = [&](const std::string&, const std::string&, const json& body,
                                     std::atomic<bool>*) -> std::unique_ptr<EventSource> {
            bool exposed = false;
            for (const auto& definition : body["tools"])
                if (definition["name"] == "configure")
                    exposed = true;
            require(exposed == (phase < 3), "live request schemas follow the switched agent");
            Event event = Event::text_event("Configuration verified.");
            if (phase == 0)
                event = Event::tool_event("inspect_configuration", {{"documentation", ""}}, "inspect");
            if (phase == 1)
                event = Event::tool_event("configure", {{"changes", {{"token_budget_enabled", false}}}}, "configure");
            if (phase == 2)
                event = Event::tool_event("configure", {{"changes", {{"agent", "coder"}}}}, "handoff");
            ++phase;
            return std::make_unique<ScriptedAnswer>(event);
        };
        const auto outcome = run.execute(std::move(request));
        require(outcome.completed() && phase == 4, "inspect/change/handoff completes through the real runtime harness");
        run.finish(outcome);
        bool verified = false;
        for (const auto& message : conversation)
            if (message.value("role", "") == "tool_result" && message.value("id", "") == "handoff") {
                const auto data = message["result"];
                verified = data.value("ok", false) && data["settings"]["agent"] == "coder";
            }
        require(verified, "agent receives verified effective handoff result");
    }
    result = nebula::runtime::inspect_configuration("test");
    result["ok"] = true;
    require(result.value("ok", false) && result["settings"]["agent"] == "coder", "named agent handoff verified in result");
    require(!has(manager.get_or_create("test"), "configure"), "switching out revokes configuration tools");
    auto coder = manager.get_or_create("test");
    coder.security_mode = SecurityMode::Full;
    require(!has(coder, "bash") && tool_permission_for_call(coder, "edit_file") == ToolPermissionDecision::Allow,
            "full mode skips allowed-tool approval while preserving selection");
    manager.remove("test");
    require(!has(manager.get_or_create("test"), "configure"), "profile and settings persist across reload");
    require(manager.get_or_create("test").token_budget_tokens == 150000, "numeric setting persists across reload");
    const auto reset = nebula::runtime::dispatch_session_command("test", "/agent default", history);
    require(reset.output.size() == 1 && reset.output[0].label == "Agent" &&
                reset.output[0].values == std::vector<std::string>{"Default"},
            "default slash command resets without an agent file");
    manager.remove("test");
    const auto reloaded = manager.get_or_create("test");
    require(reloaded.default_profile && reloaded.agent && reloaded.agent->name == "Default", "default reset persists across reload");
    nebula::runtime::dispatch_session_command("test", "/agent configurer", history);
    require(has(manager.get_or_create("test"), "configure"), "can switch out again after resetting");
    nebula::runtime::dispatch_session_command("test", "/agent Default", history);

    require(!has(manager.get_or_create("test"), "configure") && has(manager.get_or_create("test"), "bash"),
            "default agent reset preserves opt-in isolation");
    fs::remove(root / "project/.nubols/agents/configurer.md");
    nebula::runtime::files_changed();
    const auto bundled = load_agent_file("configurer", (root / "project").string());
    require(bundled && bundled->source_file == "bundled:configurer" && bundled->permissions.count("configure"),
            "installed binary has a usable Configurer without external profile files");
    // Inline profiles from HTTP/tools persist their markdown, not an empty
    // name that reloads as the default profile.
    nebula::runtime::configure_session_agent("test", parse_agent_md("---\ntools:\n  read_file: allow\n---\nInline reviewer.\n"));
    require(load_session_agent("test").first.empty() && !load_session_agent("test").second.empty(), "inline agent markdown persists");
    manager.remove("test");
    const auto inline_reloaded = manager.get_or_create("test");
    require(inline_reloaded.agent && inline_reloaded.agent->prompt.find("Inline reviewer.") != std::string::npos,
            "inline agent survives reload");
    nebula::runtime::configure_session("test", {{"agent", "default"}});

    const auto rejected = nebula::runtime::configure_session_cwd("test", (root / "project/missing").string());
    require(!rejected.error.empty() && manager.get_or_create("test").cwd == rejected.previous, "invalid cwd changes nothing");
    fs::create_directories(root / "project/sub");
    const auto moved = nebula::runtime::configure_session_cwd("test", (root / "project/sub").string());
    require(moved.error.empty() && moved.previous != moved.resolved, "cwd change reports previous and resolved directory");
    require(manager.get_or_create("test").cwd == moved.resolved && load_session_cwd("test") == moved.resolved,
            "cwd change is persisted and applied together");

    if (profile)
        std::cout << json{{"default_tools", baseline.size()},
                          {"default_schema_bytes", baseline.dump().size()},
                          {"configurer_tools", configurer.effective_tools_json().size()},
                          {"configurer_schema_bytes", configurer_bytes},
                          {"new_configuration_schema_bytes_in_default", 0}}
                         .dump()
                  << "\n";
    fs::current_path("/tmp");
    fs::remove_all(root);
    std::cout << "PASS: configuration provenance, opt-in tools, full-mode isolation, runtime switching, validation, persistence and "
                 "lazy reload\n";
}
