#pragma once
#include "security/security_mode.hpp"
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

// Parsed representation of an agent.md file.
// Frontmatter fields (YAML between "---" delimiters) override the base config
// for the owning session. The body replaces the rules as the system prompt.
struct AgentDef {
    // ── Config overrides (nullopt = inherit from base config) ─────────────────
    std::optional<std::string> model;
    std::optional<double> temperature;
    std::optional<int> max_tokens;
    std::optional<bool> thinking;
    std::optional<std::string> reasoning_effort;
    std::optional<int> context_limit;
    std::optional<bool> auto_summarize;
    std::optional<SecurityMode> security_mode;

    // ── Subset selectors (nullopt = inherit all from base config) ─────────────
    std::optional<std::vector<std::string>> mcp;
    std::optional<std::vector<std::string>> rules;
    std::optional<std::vector<std::string>> skills;
    std::optional<std::vector<std::string>> commands;
    std::optional<std::vector<std::string>> hooks;

    // ── Per-tool permissions: tool_name → "allow" | "deny" | "ask" ───────────
    std::unordered_map<std::string, std::string> permissions;

    // ── System prompt body (replaces rules) ───────────────────────
    std::string prompt;
    // Nubols' own instructions come before the body. false: the body is used in their place.
    bool base_instructions = true;

    // ── Metadata ──────────────────────────────────────────────────────────────
    std::string name;            // stem of the .md file; empty if parsed inline
    std::string description;     // shown in GET /sessions
    std::string icon;            // icon name for the apps; empty for the usual one
    std::string color;           // color name of that icon; empty for none
    std::string source_file;     // runtime provenance; empty for inline profiles
    std::string source_revision; // content fingerprint, never serialized
};

// Parse raw markdown content (YAML frontmatter delimited by "---" + body).
AgentDef parse_agent_md(const std::string& content);

// Serialize every supported field into canonical agent markdown.
std::string serialize_agent_md(const AgentDef& agent);

// Load .nubols/agents/<name>.md from the directory hierarchy.
// Returns nullopt if not found in any layer.
std::optional<AgentDef> load_agent_file(const std::string& name, const std::string& cwd = "");

// List all agent names (file stems) available across the hierarchy.
std::vector<std::string> list_agents(const std::string& cwd = "");

// The default profile is distinct from a named agent so default hook routing
// and default-session behavior remain intact.
std::optional<AgentDef> load_default_agent_file(const std::string& cwd = "");
