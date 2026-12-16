#include "config/config.hpp"
#include "config/ext_commands.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/commands.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/builtins.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
using json = nlohmann::json;
namespace fs = std::filesystem;
static void require(bool value, const char* message) {
    if (!value) {
        std::cerr << "FAIL: " << message << "\n";
        std::exit(1);
    }
}
static void write(const fs::path& path, const std::string& body) {
    fs::create_directories(path.parent_path());
    std::ofstream(path) << body;
}
static std::string expand(const std::string& prompt, const std::string& args) {
    std::string error;
    return nebula::runtime::expand_command_template(
        prompt, args,
        [](const std::string&, std::string&, std::string&) {
            return true;
        },
        error);
}
int main() {
    char pattern[] = "/tmp/nubols-command-service-XXXXXX";
    char* dir = mkdtemp(pattern);
    require(dir != nullptr, "temporary workspace");
    const fs::path root(dir);
    setenv("HOME", dir, 1);
    fs::create_directories(root / "project");
    fs::current_path(root / "project");

    // Placeholders follow OpenCode: $ARGUMENTS, quote-grouped $N (the last takes the rest), else appended.
    require(expand("Make $ARGUMENTS.", "Account Settings") == "Make Account Settings.", "$ARGUMENTS is the whole string");
    require(expand("Check $1. Focus on $2.", "src/auth.ts \"error handling\"") == "Check src/auth.ts. Focus on error handling.",
            "quotes group a positional argument");
    require(expand("Compare $1 with $2.", "api stable branch") == "Compare api with stable branch.",
            "the last placeholder takes the rest");
    require(expand("Use $1 and $3.", "one") == "Use one and .", "missing positions are empty");
    require(expand("Explain this code clearly.", "src/cache.ts") == "Explain this code clearly.\n\nsrc/cache.ts",
            "arguments are appended without placeholders");
    require(expand("Explain.", "") == "Explain.", "nothing is appended without arguments");

    write(root / ".nubols/commands/demo.md", "global $ARGUMENTS");
    write(root / "project/.nubols/commands/demo.md", "---\ndescription: Review a file\n---\nReview $1 for $2.\n");
    write(root / "project/.nubols/commands/team/review.md", "Team review of $ARGUMENTS");
    write(root / "project/.nubols/commands/status.md", "Status:\n!`printf 'on %s' \"$1\" && printf ' warn' >&2`\nDone.");
    write(root / "project/.nubols/commands/broken.md", "---\ntemplate: nope\n---\nbody");
    write(root / "project/.nubols/commands/legacy", "#!/bin/sh\nprintf old\n");
    fs::permissions(root / "project/.nubols/commands/legacy", fs::perms::owner_all);
    load_ext_commands();
    const auto commands = all_ext_commands();
    bool script_reported = false;
    for (const auto& diagnostic : nebula::runtime::capabilities()->diagnostics)
        script_reported |= diagnostic.path.find("legacy") != std::string::npos;
    require(!script_reported, "a script beside the commands is not a command and not an error");
    require(commands.at("demo").path == (root / "project/.nubols/commands/demo.md").string(), "workspace command overrides global");
    require(commands.at("demo").description == "Review a file", "description comes from frontmatter");
    require(commands.count("team/review"), "subfolders give slash-separated names");
    require(!commands.count("legacy") && !commands.count("broken"), "scripts and invalid files are not commands");

    json messages = json::array({{{"role", "user"}, {"content", "seed"}}});
    auto before = messages;
    auto result = nebula::runtime::dispatch_session_command("test", "/demo main.cc 'memory leaks'", messages);
    require(result.run_agent && result.user_message == "Review main.cc for memory leaks.", "template becomes the prompt");
    require(messages == before, "caller controls injection of the prompt");
    require(nebula::runtime::dispatch_session_command("test", "/team/review the parser", messages).user_message ==
                "Team review of the parser",
            "nested command runs");
    // Arguments expand before shell blocks; the block becomes stdout plus stderr.
    require(nebula::runtime::dispatch_session_command("test", "/status prod", messages).user_message == "Status:\non prod warn\nDone.",
            "shell block output is inserted");
    require(!nebula::runtime::is_command_line("/auth codex") && !nebula::runtime::is_command_line("/models") &&
                !nebula::runtime::is_command_line("/exit") && nebula::runtime::is_command_line("/cwd") &&
                nebula::runtime::is_command_line("/demo") && !nebula::runtime::is_command_line("/demo\nother"),
            "API allowlist unchanged");
    auto cwd = nebula::runtime::dispatch_session_command("test", "/cwd", messages);
    require(cwd.output.front().kind == "field" && cwd.output.front().values.front() == (root / "project").string(),
            "cwd returns structured fields");
    const auto effort = nebula::runtime::dispatch_session_command("test", "/effort", messages);
    require(effort.data["choices"].size() == 5 && effort.data.contains("current") && effort.output.front().label == "Effort",
            "effort without a level lists the levels and the current one");
    const auto security = nebula::runtime::dispatch_session_command("test", "/security", messages);
    require(security.data["current"] == "default" && security.data["choices"].size() == 3,
            "security without a mode lists the modes and the current one");
    const auto unknown = nebula::runtime::dispatch_session_command("test", "/effort loud", messages);
    require(unknown.output.front().label.rfind("Unknown effort: loud\n", 0) == 0, "an unknown effort names the value");
    auto limits = nebula::runtime::dispatch_session_command("test", "/config", messages);
    require(!limits.data.value("conversation_screen", true), "conversation screen defaults to disabled");
    const auto screen = nebula::runtime::dispatch_session_command("test", "/config conversation-screen on", messages);
    require(screen.data.value("conversation_screen", false), "conversation screen toggle is applied");
    require(load_config().value("conversation_screen", false) && !load_session_runtime("test").contains("conversation_screen"),
            "conversation screen toggle is a global default");
    nebula::runtime::dispatch_session_command("test", "/config conversation-screen off", messages);
    require(!limits.data.value("scroll_chat_on_turn_end", true), "turn-end scrolling defaults to disabled");
    require(!limits.data.value("token_budget_enabled", true), "token budget defaults to disabled");
    limits = nebula::runtime::dispatch_session_command(
        "test", "/config token-budget on budget-tokens 50000 compact-tokens 100000 scroll-chat-on-turn-end on", messages);
    require(limits.data["token_budget_enabled"] == true && limits.data["token_budget_tokens"] == 50000 &&
                limits.data["auto_compact_tokens"] == 100000,
            "numeric config updates runtime values");
    SessionManager::instance().remove("test");
    limits = nebula::runtime::dispatch_session_command("test", "/config", messages);
    require(limits.data["token_budget_tokens"] == 50000 && limits.data["token_budget_enabled"] == true &&
                limits.data["scroll_chat_on_turn_end"] == true,
            "numeric config survives session reload");
    nebula::runtime::dispatch_session_command("test", "/config budget-tokens 49999", messages);
    require(load_config()["run_max_total_tokens"] == 50000, "out of range budget does not mutate settings");
    nebula::runtime::dispatch_session_command("test", "/config compact-tokens 99000 token-budget off", messages);
    require(load_config()["run_token_budget_enabled"] == true, "invalid multi-setting request is atomic");
    // agent: switches the session's profile before the prompt; subagent: true delegates it instead.
    write(root / "project/.nubols/agents/reviewer.md", "---\ntools:\n  read_file: allow\n---\nYou review code.\n");
    write(root / "project/.nubols/commands/audit.md", "---\nagent: reviewer\n---\nAudit $ARGUMENTS\n");
    write(root / "project/.nubols/commands/delegate.md", "---\nsubagent: true\n---\nInvestigate $ARGUMENTS\n");
    load_ext_commands();
    SessionManager::instance().get_or_create("test");
    auto audit = nebula::runtime::dispatch_session_command("test", "/audit parser.cc", messages);
    require(audit.run_agent && audit.user_message == "Audit parser.cc", "agent command still runs its prompt");
    require(SessionManager::instance().get("test")->agent && SessionManager::instance().get("test")->agent->name == "reviewer",
            "agent: selects the profile for the session");
    register_builtin_tools();
    auto delegated = nebula::runtime::dispatch_session_command("test", "/delegate the cache", messages);
    require(!delegated.run_agent && delegated.data.contains("subagent") && delegated.data["subagent"].value("ok", false),
            "subagent: true creates a subagent instead of a turn in the session");
    const std::string child = delegated.data["subagent"].value("chat", "");
    require(load_chat(child).dump().find("Investigate the cache") != std::string::npos, "the subagent receives the expanded prompt");
    write(root / "project/.nubols/commands/context.md", "override");
    load_ext_commands();
    require(nebula::runtime::dispatch_session_command("test", "/context", messages).user_message == "override",
            "custom command may override builtin");
    require(!nebula::runtime::inspect_session_command("test", "/context"), "inspection rejects a shadowed builtin");
    require(!nebula::runtime::inspect_session_command("test", "/status"), "inspection cannot run a shell template");
    require(!nebula::runtime::inspect_session_command("test", "/delegate task"), "inspection cannot start a subagent");
    // The delegated worker can still persist its result after the assertions.
    // Stop and join owned work before removing the fixture's files.
    g_stop.store(true);
    for (const auto& run : RunRegistry::instance().snapshot())
        RunRegistry::instance().cancel(run.run_id);
    TaskSupervisor::instance().shutdown(std::chrono::seconds(2));
    fs::current_path("/tmp");
    fs::remove_all(root);
    std::cout << "PASS: prompt commands, placeholders, shell blocks, nested names, precedence and API allowlist\n";
}
