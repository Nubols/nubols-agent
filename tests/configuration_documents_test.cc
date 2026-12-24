#include "config/config.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/configuration_documents.hpp"
#include "runtime/paths.hpp"
#include "tools/files.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
using namespace nebula::runtime;
void require(bool ok, const char* why) {
    if (!ok) {
        std::cerr << why << "\n";
        std::exit(1);
    }
}
int main() {
    char pattern[] = "/tmp/nubols-documents-XXXXXX";
    require(mkdtemp(pattern), "temporary directory");
    const std::filesystem::path root = pattern;
    setenv("HOME", pattern, 1);
    std::filesystem::create_directories(root / ".nubols");
    std::filesystem::current_path(root);
    auto missing = read_configuration_document("rules", "test");
    require(!missing.exists && missing.revision == "missing", "missing revision");
    auto first = save_configuration_document("rules", "test", "First", missing.revision);
    require(read_configuration_document("rules", "test").content == "First", "read matches saved content");
    int successes = 0, conflicts = 0;
    pid_t children[2];
    for (int i = 0; i < 2; ++i) {
        children[i] = fork();
        require(children[i] >= 0, "fork");
        if (!children[i]) {
            try {
                save_configuration_document("rules", "test", i ? "Second" : "Third", first.revision);
                _exit(0);
            } catch (const DocumentError& error) {
                _exit(error.failure == DocumentFailure::Conflict ? 2 : 3);
            }
        }
    }
    for (auto child : children) {
        int status;
        require(waitpid(child, &status, 0) == child && WIFEXITED(status), "child exited");
        successes += WEXITSTATUS(status) == 0;
        conflicts += WEXITSTATUS(status) == 2;
    }
    require(successes == 1 && conflicts == 1, "only one competing stale editor may save");
    const auto current = read_configuration_document("rules", "test");
    try {
        save_configuration_document("rules", "test", "Lost update", first.revision);
        require(false, "stale save accepted");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Conflict, "conflict status");
    }
    require(read_configuration_document("rules", "test").content == current.content, "conflict preserves winner");
    try {
        save_configuration_document("rules", "test", "Missing revision", "");
        require(false, "revision required");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Precondition, "precondition status");
    }
    try {
        save_configuration_document("skills", "bad", "No frontmatter", "missing");
        require(false, "invalid skill accepted");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Invalid, "skill validator");
    }
    require(!read_configuration_document("skills", "bad").exists, "validation does not write");
    save_configuration_document("commands", "hello", "Say hello to $ARGUMENTS\n", "missing");
    require(std::filesystem::exists(root / ".nubols/commands/hello.md") &&
                access((root / ".nubols/commands/hello.md").c_str(), X_OK) != 0,
            "commands are saved as Markdown prompt files");
    std::filesystem::create_directories(root / ".nubols/skills/package");
    std::ofstream(root / ".nubols/skills/package/SKILL.md") << "---\nname: package\ndescription: original\n---\nOld";
    std::ofstream(root / ".nubols/skills/package/asset.txt") << "Keep";
    const auto packaged = read_configuration_document("skills", "package");
    save_configuration_document("skills", "package", "---\nname: package\ndescription: changed\n---\nNew", packaged.revision);
    require(std::filesystem::exists(root / ".nubols/skills/package/asset.txt"), "package assets preserved");

    using json = nebula::Json;
    std::ofstream(root / ".nubols/hooks.json") << R"({"port":9999,"extension":"keep","hooks":[]})";
    // Four separate processes create/update different entries in one JSON file.
    // Per-entry revisions must not conflict with unrelated updates.
    std::vector<pid_t> writers;
    for (int writer = 0; writer < 4; ++writer) {
        const auto child = fork();
        require(child >= 0, "fork hook writer");
        if (!child) {
            try {
                const auto name = "writer-" + std::to_string(writer);
                auto expected = read_configuration_entry("hooks", name).revision;
                for (int iteration = 0; iteration < 10; ++iteration) {
                    const auto result = save_configuration_entry(
                        "hooks", name, {{"event", "webhook"}, {"path", "/test"}, {"prompt", std::to_string(iteration)}}, expected);
                    expected = result.revision;
                }
                _exit(0);
            } catch (...) {
                _exit(1);
            }
        }
        writers.push_back(child);
    }
    for (auto child : writers) {
        int status;
        require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                "independent hook writers succeeded");
    }
    for (int writer = 0; writer < 4; ++writer)
        require(read_configuration_entry("hooks", "writer-" + std::to_string(writer)).value["prompt"] == "9",
                "all concurrent hook updates preserved");
    json hook_doc;
    hook_doc = json::parse(std::ifstream(root / ".nubols/hooks.json"));
    require(hook_doc["port"] == 9999 && hook_doc["extension"] == "keep", "document extension fields preserved");
    const auto hook = read_configuration_entry("hooks", "writer-0");
    const auto changed =
        save_configuration_entry("hooks", "writer-0", {{"prompt", "Changed"}, {"secret", "literal-secret"}}, hook.revision);
    try {
        save_configuration_entry("hooks", "writer-0", {{"prompt", "Stale"}}, hook.revision);
        require(false, "stale hook accepted");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Conflict, "hook conflict");
    }
    const auto retained = save_configuration_entry("hooks", "writer-0", {{"prompt", "Fresh"}}, changed.revision);
    require(retained.value["secret"] == "literal-secret", "omitted hook secret preserved");
    const auto telegram_a = read_configuration_entry("hooks", "telegram-a");
    const auto telegram_b = read_configuration_entry("hooks", "telegram-b");
    save_configuration_entry("hooks", "telegram-a",
                             {{"event", "telegram"},
                              {"prompt", "A"},
                              {"telegram_token", "new-token"},
                              {"expected_shared_revision", telegram_a.shared_revision}},
                             "missing");
    try {
        save_configuration_entry("hooks", "telegram-b",
                                 {{"event", "telegram"},
                                  {"prompt", "B"},
                                  {"telegram_token", "stale-token"},
                                  {"expected_shared_revision", telegram_b.shared_revision}},
                                 "missing");
        require(false, "stale shared token accepted through creation");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Conflict, "shared token conflict");
    }
    require(!read_configuration_entry("hooks", "telegram-b").exists, "shared conflict creates no entry");
    const auto mcp = save_configuration_entry("mcps", "example",
                                              {{"transport", "stdio"},
                                               {"command", json::array({"cat"})},
                                               {"env", {{"TOKEN", "literal"}}},
                                               {"oauth", {{"client_id", "kept"}}},
                                               {"excluded_by_default", true}},
                                              "missing");
    const auto mcp_edit = save_configuration_entry("mcps", "example", {{"description", "Changed"}}, mcp.revision);
    require(mcp_edit.value["env"]["TOKEN"] == "literal" && mcp_edit.value["oauth"]["client_id"] == "kept",
            "MCP credentials and extension configuration preserved");
    require(mcp_edit.value["excluded_by_default"] == true, "MCP excluded metadata preserved");
    try {
        save_configuration_entry("mcps", "bad", {{"transport", "stdio"}, {"command", json::array({1})}}, "missing");
        require(false, "invalid command accepted");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Invalid, "MCP validation");
    }
    try {
        delete_configuration_entry("mcps", "example", mcp.revision);
        require(false, "stale MCP delete accepted");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Conflict, "MCP delete conflict");
    }
    require(delete_configuration_entry("mcps", "example", mcp_edit.revision), "MCP deleted");
    json mcp_doc = json::parse(std::ifstream(root / ".nubols/mcp.json"));
    require(mcp_doc["excluded"].empty(), "MCP deletion removes excluded membership");
    std::ofstream(root / ".nubols/mcp.json") << "{broken";
    try {
        save_configuration_entry("mcps", "recover", {{"url", "https://example.test"}}, "missing");
        require(false, "malformed document overwritten");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Invalid, "existing malformed document rejected");
    }
    std::string malformed;
    std::ifstream(root / ".nubols/mcp.json") >> malformed;
    require(malformed == "{broken", "malformed document left intact");

    const auto config_path = root / ".nubols/config.json";
    require(commit_configuration_file(config_path.string(), std::nullopt, R"({"test_setting":1})"),
            "configuration file-tool creation delegates to service");
    require(load_config()["test_setting"] == 1, "created config visible");
    require(commit_configuration_file(config_path.string(), std::string(R"({"test_setting":1})"), R"({"test_setting":2})"),
            "configuration edit accepted");
    require(load_config()["test_setting"] == 2, "config cache refreshed");
    try {
        commit_configuration_file(config_path.string(), std::string(R"({"test_setting":1})"), R"({"test_setting":3})");
        require(false, "stale file-tool config edit accepted");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Conflict, "file-tool conflict");
    }
    const auto rules_path = root / ".nubols/rules/test.md";
    const auto rule_before_tool = read_configuration_document("rules", "test");
    save_configuration_document("rules", "test", "Changed by HTTP", rule_before_tool.revision);
    try {
        commit_configuration_file(rules_path.string(), rule_before_tool.content, "Stale tool write");
        require(false, "tool overwrote HTTP change");
    } catch (const DocumentError& error) {
        require(error.failure == DocumentFailure::Conflict, "HTTP/tool conflict");
    }
    require(read_configuration_document("rules", "test").content == "Changed by HTTP", "HTTP change retained");
    const auto bad_skill_path = root / ".nubols/skills/tool-bad.md";
    const auto bad_skill = handle_edit_file({{"path", bad_skill_path.string()}, {"new_text", "No frontmatter"}});
    require(bad_skill.contains("error") && !std::filesystem::exists(bad_skill_path),
            "EditFile validates configuration before writing");
    const auto good_skill =
        handle_edit_file({{"path", bad_skill_path.string()}, {"new_text", "---\nname: tool-bad\ndescription: Valid\n---\nBody"}});
    require(good_skill.value("ok", false), "EditFile configuration creation succeeds");
    const auto shared_file = root / "shared.txt";
    {
        std::ofstream output(shared_file);
        for (int writer = 0; writer < 4; ++writer)
            output << "field-" << writer << "=0\n";
    }
    writers.clear();
    for (int writer = 0; writer < 4; ++writer) {
        const auto child = fork();
        require(child >= 0, "fork file-tool writer");
        if (!child) {
            for (int iteration = 0; iteration < 20; ++iteration) {
                const auto field = "field-" + std::to_string(writer) + "=";
                const auto result = handle_edit_file({{"path", shared_file.string()},
                                                      {"old_text", field + std::to_string(iteration) + "\n"},
                                                      {"new_text", field + std::to_string(iteration + 1) + "\n"}});
                if (!result.value("ok", false))
                    _exit(1);
            }
            _exit(0);
        }
        writers.push_back(child);
    }
    for (auto child : writers) {
        int status;
        require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
                "concurrent file-tool edits succeeded");
    }
    std::ifstream shared(shared_file);
    std::string shared_content((std::istreambuf_iterator<char>(shared)), std::istreambuf_iterator<char>());
    for (int writer = 0; writer < 4; ++writer)
        require(shared_content.find("field-" + std::to_string(writer) + "=20\n") != std::string::npos,
                "disjoint concurrent file-tool updates retained");
    // The Default agent is an ordinary profile: its settings stay in agents/default.md.
    const auto default_doc = read_configuration_document("agents", "Default");
    const auto saved_default = save_configuration_document(
        "agents", "Default", "---\nreasoning_effort: high\nsecurity_mode: full\n---\nBe brief.\n", default_doc.revision);
    const auto global = load_config();
    require(!global.contains("reasoning_effort") && !global.contains("security_mode") &&
                saved_default.path.find("/agents/default.md") != std::string::npos,
            "saving the Default agent writes agents/default.md, not config.json");
    const auto shared_default = capabilities(root.string())->default_agent;
    require(shared_default && shared_default->reasoning_effort == "high" && shared_default->security_mode == SecurityMode::Full &&
                shared_default->prompt.find("Be brief.") != std::string::npos,
            "the Default agent file supplies effort, security and prompt");
    std::filesystem::remove_all(root);
    std::cout << "configuration document persistence tests passed\n";
}
