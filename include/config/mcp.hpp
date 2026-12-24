#pragma once
#include "tools/registry.hpp"
#include "util/json.hpp"
#include <cstdint>
#include <map>
#include <memory>
#include <string>
struct McpState;

using json = nebula::Json;

// Loads mcp.json from every .nubols/ directory in the hierarchy
// (global → workspace, workspace name wins) into an in-memory catalog.
// MCP servers are not spawned until ensure_mcp_server() or load_mcp tool.
//
// mcp.json format:
// {
//   "excluded": ["github"],
//   "servers": [
//     { "name": "example",
//       "description": "Optional human-readable summary",
//       "command": ["python3", ".nubols/servers/example_mcp.py"] },
//     { "name": "github",
//       "url": "https://api.githubcopilot.com/mcp/",
//       "headers": { "Authorization": "Bearer $GITHUB_TOKEN" },
//       "include": [ "search_repositories" ] }
//   ]
// }

struct McpCatalogEntry {
    std::string description;
    json config;
    bool excluded_by_default = false;
    std::uint64_t generation = 0;
};

struct McpServerInfo {
    int tools = 0;
    int filtered = 0;
    std::string state = "loaded";
    std::uint64_t generation = 0;
    std::string error;
};

struct McpLoadResult {
    bool ok = false;
    std::string error;
    int tools = 0;
};

class McpManager {
public:
    static McpManager& instance();
    ~McpManager();

    void reload_catalog(const std::string& cwd = "");
    std::map<std::string, McpCatalogEntry> catalog(const std::string& cwd = "") const;
    std::map<std::string, McpServerInfo> stats(const std::string& cwd = "") const;
    bool is_excluded_by_default(const std::string& name, const std::string& cwd = "") const;
    bool is_loaded(const std::string& name, const std::string& cwd = "") const;
    McpLoadResult ensure_server(const std::string& name, const std::string& cwd = "");
    json call_tool(const std::string& server_name, const std::string& tool_name, const json& args, const std::string& cwd = "");
    json definitions(const std::string& cwd = "") const;
    std::optional<Tool> find_tool(const std::string& name, const std::string& cwd = "") const;

private:
    McpManager();
    McpManager(const McpManager&) = delete;
    McpManager& operator=(const McpManager&) = delete;

    McpLoadResult ensure_server(const std::shared_ptr<McpState>& state, const std::string& name);
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

void init_mcp_catalog(const std::string& cwd = "");

std::map<std::string, McpCatalogEntry> mcp_catalog(const std::string& cwd = "");
bool is_mcp_server_excluded_by_default(const std::string& name, const std::string& cwd = "");

// Spawns/connects to an MCP server (if not already running) and registers its
// tools in its cwd-specific catalog under "mcp:<server>/<tool>".
McpLoadResult ensure_mcp_server(const std::string& name, const std::string& cwd = "");

bool is_mcp_server_loaded(const std::string& name, const std::string& cwd = "");

// Runtime state for servers that have been loaded or attempted.
std::map<std::string, McpServerInfo> mcp_stats(const std::string& cwd = "");
