#include "agent/prompt.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "session/session_manager.hpp"
#include <algorithm>
#include <filesystem>
#include <set>

namespace nebula::runtime {
std::vector<CapabilityRule> effective_rules(const Session& session) {
    const auto snapshot = capabilities(session.cwd);
    // Used in place of Nubols' instructions, the body opens the prompt instead (effective_system_prompt).
    const bool replaces_base = session.agent && !session.agent->base_instructions;
    std::vector<CapabilityRule> result;
    std::set<std::string> seen;
    for (const auto& rule : snapshot->rules)
        if (rule.source.kind == "project") {
            seen.insert(rule.source.path);
            if (!rule.content.empty())
                result.push_back(rule);
        }
    std::vector<CapabilityRule> scoped;
    for (const auto& directory : session.rule_directories)
        for (const auto& rule : capabilities(directory)->rules)
            if (rule.source.kind == "project" && seen.insert(rule.source.path).second && !rule.content.empty())
                scoped.push_back(rule);
    std::sort(scoped.begin(), scoped.end(), [](const auto& a, const auto& b) {
        const auto depth = [](const std::string& path) {
            return std::count(path.begin(), path.end(), '/');
        };
        const auto ad = depth(a.source.scope), bd = depth(b.source.scope);
        return ad == bd ? a.source.path < b.source.path : ad < bd;
    });
    result.insert(result.end(), scoped.begin(), scoped.end());
    for (const auto& rule : snapshot->rules) {
        if (rule.source.kind == "project")
            continue;
        if (rule.source.kind == "rules" && session.agent) {
            const auto& filter = session.agent->rules;
            if (filter && std::find(filter->begin(), filter->end(), rule.source.name) == filter->end())
                continue;
            // Default with its instructions edited is still Default: it keeps the rule files.
            if (!filter && !session.agent->prompt.empty() && !(replaces_base && session.default_profile))
                continue;
        }
        if (!rule.content.empty())
            result.push_back(rule);
    }
    if (session.agent && !session.agent->prompt.empty() && !replaces_base) {
        CapabilitySource source{
            "agent", session.agent->name, session.agent->source_file.empty() ? "(inline)" : session.agent->source_file, "session", {}};
        for (const auto& candidate : snapshot->sources)
            if (candidate.path == session.agent->source_file)
                source = candidate;
        result.push_back({std::move(source), render_instructions(session.agent->prompt, session.effective_model())});
    }
    return result;
}
void observe_rule_directory(const std::string& session_name, const std::string& directory) {
    if (session_name.empty())
        return;
    std::error_code error;
    const auto resolved = std::filesystem::weakly_canonical(directory, error);
    if (error)
        return;
    SessionManager::instance().update(session_name, [&](Session& session) {
        const auto value = resolved.string();
        if (value == capability_cwd(session.cwd))
            return;
        auto& scopes = session.rule_directories;
        const auto found = std::find(scopes.begin(), scopes.end(), value);
        if (found != scopes.end())
            scopes.erase(found);
        if (scopes.size() >= 32)
            scopes.erase(scopes.begin());
        scopes.push_back(value);
    });
}
std::string render_rules(const std::vector<CapabilityRule>& rules) {
    std::string prompt;
    for (const auto& rule : rules) {
        if (!prompt.empty())
            prompt += "\n\n---\n\n";
        prompt += "## Instructions from " + rule.source.path + "\n";
        if (rule.source.kind == "project")
            prompt += "Scope: " + rule.source.scope + " and its descendants.\n";
        prompt += rule.content;
    }
    return prompt;
}
} // namespace nebula::runtime
