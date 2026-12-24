#pragma once
#include "config/agent_md.hpp"
#include "config/ext_commands.hpp"
#include "config/hooks.hpp"
#include "config/skills.hpp"
#include "runtime/paths.hpp"
#include "util/json.hpp"
#include <cstdint>
#include <memory>
#include <vector>

struct Session;
namespace nebula::runtime {
struct CapabilitySource {
    std::string kind, name, path, scope;
    std::vector<std::string> overridden;
};
struct CapabilityDiagnostic {
    std::string path, message;
    size_t line = 0;
};
// The same validator is used by discovery and configuration editing.
bool validate_skill_content(const std::string& path, const std::string& content, SkillDef& skill,
                            std::vector<CapabilityDiagnostic>& diagnostics);
bool valid_mcp_definition(const nebula::Json& definition);
struct CapabilityRule {
    CapabilitySource source;
    std::string content;
    std::string revision = "";
};
struct CapabilitySnapshot {
    std::string cwd;
    HooksConfig hooks;
    std::map<std::string, nebula::Json> raw_hooks;
    std::uint64_t revision = 0;
    std::map<std::string, nebula::Json> mcp_servers;
    std::vector<std::string> excluded_mcps;
    std::map<std::string, SkillDef> skills;
    std::map<std::string, AgentDef> agents;
    std::optional<AgentDef> default_agent;
    std::map<std::string, ExtCommand> commands;
    std::map<std::string, std::string> rule_texts; // rules/*.md by name
    std::vector<CapabilityRule> rules;
    std::vector<CapabilitySource> sources;
    std::vector<CapabilityDiagnostic> diagnostics;
};
// Explicit cwd wins, then the active run cwd, then the configured workspace.
// Scans entries and fingerprints definition contents; reparses only on change.
// Readers retain their immutable snapshot across subsequent reloads.
std::shared_ptr<const CapabilitySnapshot> capabilities(const std::string& cwd = "");
std::vector<CapabilityRule> effective_rules(const Session& session);
std::string render_rules(const std::vector<CapabilityRule>& rules);
void observe_rule_directory(const std::string& session_name, const std::string& directory);
} // namespace nebula::runtime
