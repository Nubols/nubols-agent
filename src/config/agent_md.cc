#include "config/agent_md.hpp"
#include "config/config.hpp"
#include "config/frontmatter.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "session/session.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
using frontmatter::indent_of;
using frontmatter::split_frontmatter;
using frontmatter::trim;

// ── YAML-like frontmatter parser ──────────────────────────────────────────────
//
// Handles:
//   key: value          — scalar (string, bool, number)
//   permission:         — nested object (2-space indented key: value pairs)
//     bash: allow
//   mcp:                — list (2-space indented "- item" entries)
//     - github

AgentDef parse_agent_md(const std::string& content) {
    AgentDef def;

    auto [fm_text, body, has_fm] = split_frontmatter(content);
    (void)has_fm; // agent_md silently falls back to body-only when absent

    def.prompt = trim(body);

    std::istringstream ss(fm_text);
    std::string line;

    // Which top-level key we're currently under (for nested blocks/lists).
    std::string current_key;

    auto is_list_key = [](const std::string& k) {
        return k == "mcp" || k == "rules" || k == "skills" || k == "commands" || k == "hooks";
    };

    auto get_list = [&](const std::string& k) -> std::vector<std::string>& {
        if (k == "mcp") {
            if (!def.mcp)
                def.mcp.emplace();
            return *def.mcp;
        }
        if (k == "rules") {
            if (!def.rules)
                def.rules.emplace();
            return *def.rules;
        }
        if (k == "skills") {
            if (!def.skills)
                def.skills.emplace();
            return *def.skills;
        }
        if (k == "commands") {
            if (!def.commands)
                def.commands.emplace();
            return *def.commands;
        }
        if (k == "hooks") {
            if (!def.hooks)
                def.hooks.emplace();
            return *def.hooks;
        }
        static std::vector<std::string> dummy;
        return dummy;
    };

    while (std::getline(ss, line)) {
        if (trim(line).empty())
            continue;

        int ind = indent_of(line);
        std::string tline = trim(line);

        // ── Indented line — belongs to current_key block ──────────────────────
        if (ind > 0 && !current_key.empty()) {
            if (current_key == "tools" || current_key == "permission") {
                // key: value pair
                size_t colon = tline.find(':');
                if (colon != std::string::npos) {
                    std::string k = trim(tline.substr(0, colon));
                    std::string v = trim(tline.substr(colon + 1));
                    if (!k.empty() && !v.empty())
                        def.permissions[k] = v;
                }
            } else if (is_list_key(current_key) && tline[0] == '-') {
                std::string val = trim(tline.substr(1));
                if (!val.empty())
                    get_list(current_key).push_back(val);
            }
            continue;
        }

        // ── Top-level key: value ──────────────────────────────────────────────
        size_t colon = tline.find(':');
        if (colon == std::string::npos)
            continue;

        std::string key = trim(tline.substr(0, colon));
        std::string val = trim(tline.substr(colon + 1));
        current_key = key;

        if (val.empty()) {
            // Preserve an explicitly empty selector ("skills:") rather than
            // collapsing it into the omitted/inherit state.
            if (is_list_key(key))
                (void)get_list(key);
            continue;
        }

        if (is_list_key(key) && val == "[]") {
            (void)get_list(key);
            continue;
        }

        // "default" is the session API sentinel for clearing an override, not
        // a provider model slug. In an agent profile it means inherit config.
        if (key == "model" && val != "default")
            def.model = val;
        else if (key == "description")
            def.description = val;
        else if (key == "icon")
            def.icon = val;
        else if (key == "color")
            def.color = val;
        else if (key == "reasoning_effort")
            def.reasoning_effort = val;
        else if (key == "thinking")
            def.thinking = (val == "true");
        else if (key == "auto_summarize")
            def.auto_summarize = (val == "true");
        else if (key == "base_instructions")
            def.base_instructions = val != "false";
        else if (key == "security_mode")
            def.security_mode = parse_security_mode(val);
        else if (key == "temperature") {
            try {
                def.temperature = std::stod(val);
            } catch (...) {
            }
        } else if (key == "max_tokens") {
            try {
                def.max_tokens = std::stoi(val);
            } catch (...) {
            }
        } else if (key == "context_limit") {
            try {
                def.context_limit = std::stoi(val);
            } catch (...) {
            }
        }
    }

    return def;
}

static void emit_list(std::ostringstream& out, const char* key, const std::optional<std::vector<std::string>>& values) {
    if (!values)
        return;
    if (values->empty()) {
        out << key << ": []\n";
        return;
    }
    out << key << ":\n";
    for (const auto& value : *values)
        out << "  - " << value << "\n";
}

std::string serialize_agent_md(const AgentDef& def) {
    std::ostringstream out;
    out << "---\n";
    if (!def.description.empty())
        out << "description: " << def.description << "\n";
    if (!def.icon.empty())
        out << "icon: " << def.icon << "\n";
    if (!def.color.empty())
        out << "color: " << def.color << "\n";
    if (def.model)
        out << "model: " << *def.model << "\n";
    if (def.temperature)
        out << "temperature: " << *def.temperature << "\n";
    if (def.max_tokens)
        out << "max_tokens: " << *def.max_tokens << "\n";
    if (def.thinking)
        out << "thinking: " << (*def.thinking ? "true" : "false") << "\n";
    if (def.reasoning_effort)
        out << "reasoning_effort: " << *def.reasoning_effort << "\n";
    if (def.context_limit)
        out << "context_limit: " << *def.context_limit << "\n";
    if (def.auto_summarize)
        out << "auto_summarize: " << (*def.auto_summarize ? "true" : "false") << "\n";
    if (def.security_mode)
        out << "security_mode: " << security_mode_name(*def.security_mode) << "\n";
    if (!def.base_instructions)
        out << "base_instructions: false\n";
    if (!def.permissions.empty()) {
        out << "tools:\n";
        std::vector<std::pair<std::string, std::string>> entries(def.permissions.begin(), def.permissions.end());
        std::sort(entries.begin(), entries.end());
        for (const auto& [name, policy] : entries)
            out << "  " << name << ": " << policy << "\n";
    }
    emit_list(out, "mcp", def.mcp);
    emit_list(out, "rules", def.rules);
    emit_list(out, "skills", def.skills);
    emit_list(out, "commands", def.commands);
    emit_list(out, "hooks", def.hooks);
    out << "---\n\n" << def.prompt;
    if (def.prompt.empty() || def.prompt.back() != '\n')
        out << "\n";
    return out.str();
}

// ── File loading ──────────────────────────────────────────────────────────────

std::optional<AgentDef> load_agent_file(const std::string& name, const std::string& cwd) {
    const auto snapshot = nebula::runtime::capabilities(cwd);
    auto it = snapshot->agents.find(name);
    return it == snapshot->agents.end() ? std::nullopt : std::optional<AgentDef>{it->second};
}
std::vector<std::string> list_agents(const std::string& cwd) {
    std::vector<std::string> names;
    const auto snapshot = nebula::runtime::capabilities(cwd);
    for (const auto& entry : snapshot->agents)
        names.push_back(entry.first);
    return names;
}

std::optional<AgentDef> load_default_agent_file(const std::string& cwd) {
    return nebula::runtime::capabilities(cwd)->default_agent;
}

// Declared in config.hpp; defined here so config.o stays below the capability layer.
std::string config_get_model() {
    if (const char* env = std::getenv("NUBOLS_MODEL"); env && *env)
        return env;
    const auto profile = load_default_agent_file();
    return profile && profile->model ? *profile->model : "";
}

json config_with_default_agent() {
    json settings = load_config();
    if (const auto model = config_get_model(); !model.empty())
        settings["model"] = model;
    if (const auto profile = load_default_agent_file()) {
        if (profile->reasoning_effort)
            settings["reasoning_effort"] = *profile->reasoning_effort;
        if (profile->temperature)
            settings["temperature"] = *profile->temperature;
        if (profile->max_tokens)
            settings["max_tokens"] = *profile->max_tokens;
        if (profile->thinking)
            settings["thinking"] = *profile->thinking;
    }
    return settings;
}
