#include "config/agent_md.hpp"
#include "config/rules.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/commands.hpp"
#include "runtime/execution/run_context.hpp"
#include "session/session_manager.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
namespace fs = std::filesystem;
static void check(bool ok, const char* text) {
    if (!ok) {
        std::cerr << text << "\n";
        std::exit(1);
    }
}
static void write(const fs::path& p, const std::string& text) {
    fs::create_directories(p.parent_path());
    std::ofstream(p) << text;
}
int main() {
    char temp[] = "/tmp/nubols-capabilities-XXXXXX";
    const auto path = mkdtemp(temp);
    check(path, "mkdtemp");
    fs::path root(path);
    setenv("HOME", path, 1);
    fs::create_directories(root / "one");
    fs::create_directories(root / "two");
    fs::current_path(root / "one");
    write(root / ".nubols/agents/example.md", "global");
    write(root / "one/.nubols/agents/example.md", "workspace");
    write(root / "one/.nubols/rules/style.md", "first rules");
    auto first = nebula::runtime::capabilities();
    check(first->agents.at("example").prompt == "workspace", "workspace overrides global agent");
    check(nebula::runtime::capabilities() == first, "unchanged snapshot reused");
    bool overridden = false;
    for (const auto& s : first->sources)
        if (s.kind == "agents" && s.name == "example")
            overridden = s.overridden.size() == 1;
    check(overridden, "overridden source retained");
    write(root / "one/.nubols/skills/review/SKILL.md",
          "---\r\nname: review\r\ndescription: Review files\r\n---\r\nRead references/detail.md\n");
    write(root / "one/.nubols/skills/review/references/detail.md", "not prompt content");
    auto second = nebula::runtime::capabilities();
    check(second != first && second->skills.count("review"), "new directory detected and CRLF skill parsed");
    check(first->skills.empty(), "previous snapshot remains immutable");
    check(second->skills.at("review").body.find("not prompt content") == std::string::npos, "references remain on disk");
    write(root / "one/.nubols/skills/bad.md", "---\nname: bad\nname: duplicate\ndescription: bad\n---\nbody");
    auto invalid = nebula::runtime::capabilities();
    check(invalid->diagnostics.size() == 1 && invalid->diagnostics[0].line == 3 && !invalid->skills.count("bad"),
          "malformed skill diagnostic has location");
    write(root / "one/.nubols/skills/bad.md", "---\nname: bad\ndescription: \"unclosed\n---\nbody");
    invalid = nebula::runtime::capabilities();
    check(invalid->diagnostics.size() == 1 && invalid->diagnostics[0].line == 3 &&
              invalid->diagnostics[0].message.find("unterminated") != std::string::npos,
          "unclosed quote rejected at exact field line");
    write(root / "one/.nubols/skills/bad.md", "---\nname: bad\ndescription: [not, a, string]\n---\nbody");
    invalid = nebula::runtime::capabilities();
    check(!invalid->skills.count("bad") && invalid->diagnostics[0].line == 3, "collection cannot masquerade as skill description");
    write(root / "one/.nubols/skills/bad.md", "---\nname: bad\ndescription: 'Review ''quoted'' text' # comment\n---\nbody");
    invalid = nebula::runtime::capabilities();
    check(invalid->diagnostics.empty() && invalid->skills.at("bad").description == "Review 'quoted' text",
          "quoted scalars and trailing comments parsed");
    write(root / "one/.nubols/rules/style.md", "changed rules");
    check(load_rules() == "changed rules", "rules reload on edit");
    write(root / "one/.nubols/instructions/old.md", "old folder");
    check(load_rules() == "changed rules", "the former instructions/ folder is not read");
    write(root / "one/.nubols/rules/style.md", "renamed rules");
    fs::remove(root / "one/.nubols/agents/example.md");
    check(load_agent_file("example")->prompt == "global", "deletion falls back to inherited agent");
    write(root / "two/.nubols/agents/example.md", "other workspace");
    std::thread reader([&] {
        RunContext run;
        run.working_directory = (root / "two").string();
        RunContextScope scope(std::move(run));
        check(load_agent_file("example")->prompt == "other workspace", "run cwd isolates discovery");
    });
    reader.join();
    check(load_agent_file("example")->prompt == "global", "other run does not affect caller catalog");
    write(root / "AGENTS.md", "outer project rules");
    write(root / "one/AGENTS.md", "inner project rules");
    write(root / "one/nested/AGENTS.md", "nested project rules");
    Session session;
    session.cwd = (root / "one").string();
    auto rules = nebula::runtime::effective_rules(session);
    check(rules.size() == 3 && rules[0].content == "outer project rules" && rules[1].content == "inner project rules",
          "ancestor rules ordered before local rules");
    check(nebula::runtime::render_rules(rules).find("nested project rules") == std::string::npos,
          "nested rules stay out of parent cwd");
    session.cwd = (root / "one/nested").string();
    rules = nebula::runtime::effective_rules(session);
    check(rules.size() == 4 && rules[2].content == "nested project rules", "nested cwd loads its scoped rules");
    AgentDef agent;
    agent.name = "inline";
    agent.prompt = "agent rules";
    session.agent = agent;
    rules = nebula::runtime::effective_rules(session);
    check(rules.size() == 4 && rules.back().content == "agent rules", "agent body replaces rule files, keeps project rules");
    session.agent->rules = std::vector<std::string>{"style"};
    rules = nebula::runtime::effective_rules(session);
    check(rules.size() == 5 && rules[3].content == "renamed rules", "agent-selected rules precede agent body");
    const auto rendered = nebula::runtime::render_rules(rules);
    check(session.effective_system_prompt().find(rendered) != std::string::npos, "prompt uses the resolved inspection rules verbatim");
    {
        std::string kinds;
        for (const auto& part : session.system_prompt_parts())
            if (part.kind != "skills" && part.kind != "mcps")
                kinds += part.kind + " ";
        check(kinds == "instructions session project project project rules agent ", "each rule is its own part of the prompt");
    }
    {
        const auto has = [&](const Session& value, const std::string& text) {
            return value.effective_system_prompt().find(text) != std::string::npos;
        };
        Session own = session;
        own.model = "test-model";
        own.agent = parse_agent_md("---\nbase_instructions: false\n---\n\nOnly {{model}} on {{date}}, {{other}} {{.\n");
        check(serialize_agent_md(*own.agent).find("base_instructions: false\n") != std::string::npos, "the choice survives a save");
        check(own.effective_system_prompt().rfind("Only test-model on 20", 0) == 0 && has(own, ", {{other}} {{.\n"),
              "an agent's own instructions open the prompt with date and model filled in");
        check(!has(own, "You are Nubols") && has(own, "## Working directory") && has(own, "## Security mode") &&
                  has(own, "nested project rules"),
              "they replace Nubols' instructions, not the session's context or project rules");
        check(!has(own, "renamed rules"), "a named agent's body still replaces rule files");
        own.default_profile = true;
        check(has(own, "renamed rules"), "Default keeps the rule files when its instructions are edited");
        own.agent->base_instructions = true;
        check(has(own, "You are Nubols") && has(own, "Only test-model on 20"), "otherwise the body follows Nubols' instructions");
    }
    auto live = SessionManager::instance().get_or_create("rules-test");
    SessionManager::instance().set_cwd("rules-test", session.cwd);
    json messages = json::array();
    const auto view = nebula::runtime::dispatch_session_command("rules-test", "/rules", messages);
    check(view.data["rules"].size() == 4 && view.data["rules"][2]["source"] == (root / "one/nested/AGENTS.md").string(),
          "rules command exposes ordered sources and scopes");
    (void)live;
    auto& manager = SessionManager::instance();
    write(root / "one/.nubols/agents/live.md", "---\nmodel: old-model\nhooks:\n  - old-hook\n---\nold body");
    manager.get_or_create("profile-reload", load_agent_file("live", (root / "one").string()));
    manager.set_cwd("profile-reload", (root / "one").string());
    const auto before = manager.get("profile-reload");
    const auto previous_stamp = fs::last_write_time(root / "one/.nubols/agents/live.md");
    write(root / "one/.nubols/agents/live.md", "---\nmodel: new-model\nhooks:\n  - new-hook\n---\nnew body");
    fs::last_write_time(root / "one/.nubols/agents/live.md", previous_stamp);
    const auto after = manager.get("profile-reload");
    check(before->agent->prompt == "old body" && after->agent->prompt == "new body" && after->agent->model == "new-model",
          "file profile updates without changing prior snapshot");
    check(manager.sessions_for_hook("old-hook").empty() &&
              manager.sessions_for_hook("new-hook") == std::vector<std::string>{"profile-reload"},
          "hook routing uses refreshed profile");
    fs::remove(root / "one/.nubols/agents/live.md");
    check(manager.get("profile-reload")->agent->prompt == "new body", "removed named profile retains latest validated settings");
    manager.set_cwd("profile-reload", (root / "two").string());
    write(root / "two/.nubols/agents/live.md", "second cwd body");
    check(manager.get("profile-reload")->agent->prompt == "second cwd body", "profile follows session cwd");
    AgentDef inline_profile;
    inline_profile.name = "live";
    inline_profile.prompt = "explicit inline body";
    manager.set_agent("profile-reload", inline_profile);
    check(manager.get("profile-reload")->agent->prompt == "explicit inline body", "inline name collision stays inline");
    manager.get_or_create("default-reload");
    manager.set_cwd("default-reload", (root / "one").string());
    write(root / "one/.nubols/agents/default.md", "---\nsecurity_mode: full\n---\ndefault live body");
    check(manager.get("default-reload")->agent->prompt == "default live body", "new default profile detected after session creation");
    manager.set_security_mode("default-reload", SecurityMode::Sandbox);
    write(root / "one/.nubols/agents/default.md", "changed default body");
    check(manager.get("default-reload")->security_mode == SecurityMode::Sandbox, "explicit security mode survives profile refresh");
    fs::remove(root / "one/.nubols/agents/default.md");
    check(manager.get("default-reload")->agent->source_file == "bundled:default",
          "removed default profile restores the built-in Default");

    write(root / ".nubols/hooks.json", R"({"hooks":[{"name":"tick","event":"cron","every":"1m","prompt":"outer"}]})");
    write(root / "one/.nubols/hooks.json", R"({"telegram_token":"${NUBOLS_TEST_HOOK_TOKEN}","hooks":[
        {"name":"tick","event":"cron","every":"2m","prompt":"inner"},
        {"name":"bad","event":"cron","every":"999999999d","prompt":"bad"},
        {"name":"bad-type","event":4,"prompt":"bad"}]})");
    setenv("NUBOLS_TEST_HOOK_TOKEN", "private-value", 1);
    const auto hook_snapshot = nebula::runtime::capabilities((root / "one").string());
    check(hook_snapshot->hooks.hooks.size() == 1 && hook_snapshot->hooks.hooks[0].prompt == "inner",
          "closer named hook overrides inherited definition and malformed entries are excluded");
    check(hook_snapshot->diagnostics.size() == 2, "invalid hook entries identify their source and array position");
    bool hook_override = false;
    for (const auto& source : hook_snapshot->sources)
        if (source.kind == "hooks" && source.name == "tick")
            hook_override = source.path == (root / "one/.nubols/hooks.json").string() && source.overridden.size() == 1;
    check(hook_override, "hook provenance retains overridden definition");
    check(hook_snapshot->hooks.telegram_token == "${NUBOLS_TEST_HOOK_TOKEN}" &&
              load_hooks((root / "one").string()).telegram_token == "private-value",
          "catalog retains token reference, loader resolves environment");
    write(root / "one/.nubols/hooks.json", R"({"hooks":[{"name":"tick","event":"cron","every":"3m","prompt":"edited"}]})");
    check(load_hooks((root / "one").string()).hooks[0].prompt == "edited" && hook_snapshot->hooks.hooks[0].prompt == "inner",
          "hook edits refresh without mutating prior snapshot");
    fs::remove(root / "one/.nubols/hooks.json");
    check(load_hooks((root / "one").string()).hooks[0].prompt == "outer", "hook deletion restores ancestor definition");
    check(load_hooks((root / "two").string()).hooks[0].prompt == "outer", "hook discovery is cwd scoped");
    fs::current_path(root.parent_path());
    fs::remove_all(root);
    std::cout << "PASS: cwd catalogs, precedence, reload, immutable snapshots and skill diagnostics\n";
}
