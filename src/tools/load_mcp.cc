#include "config/mcp.hpp"
#include "runtime/execution/run_context.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"

#include <algorithm>

void register_load_mcp_tool() {
    register_tool(
        {"load_mcp",
         "Connect to an MCP server by name. Enables its tools for this session.",
         {{"type", "object"},
          {"properties", {{"name", {{"type", "string"}, {"description", "MCP server name as listed in the system prompt"}}}}},
          {"required", json::array({"name"})}},
         [](const json& args, const ToolContext& context) -> json {
             std::string name = args.value("name", "");
             if (name.empty())
                 return {{"error", "name is required"}};

             const std::string& session_name = context.session_name;
             auto sess = session_name.empty() ? std::optional<Session>{} : SessionManager::instance().get(session_name);
             // Default without an mcp: selector keeps the ordinary catalog; a
             // named agent without one has no MCP servers.
             bool has_agent = sess && sess->agent;
             bool has_filter = has_agent && sess->agent->mcp;
             if (has_agent && !has_filter && !sess->default_profile)
                 return {{"error", "no MCP servers configured for this session"}};
             if (sess && sess->selected_mcps) {
                 auto& allowed = *sess->selected_mcps;
                 if (std::find(allowed.begin(), allowed.end(), name) == allowed.end())
                     return {{"error", "MCP server not available in this session: " + name}};
             } else if (has_filter) {
                 auto& allowed = *sess->agent->mcp;
                 if (std::find(allowed.begin(), allowed.end(), name) == allowed.end())
                     return {{"error", "MCP server not available in this session: " + name}};
             }

             const auto catalog = mcp_catalog(context.working_directory);
             auto catalog_entry = catalog.find(name);
             if (catalog_entry == catalog.end())
                 return {{"error", "MCP server not found: " + name}};
             if (context.security_mode == SecurityMode::Sandbox && catalog_entry->second.config.contains("command"))
                 return {{"error", "local stdio MCP servers are unavailable in sandbox mode"}};

             McpLoadResult result = ensure_mcp_server(name, context.working_directory);
             if (!result.ok)
                 return {{"error", result.error.empty() ? "failed to load MCP" : result.error}};

             if (!session_name.empty()) {
                 add_session_loaded_mcp(session_name, name);
                 SessionManager::instance().mark_mcp_loaded(session_name, name);
             }

             return {{"loaded", true},
                     {"name", name},
                     {"tools", result.tools},
                     {"message", "MCP server '" + name + "' loaded with " + std::to_string(result.tools) + " tool" +
                                     (result.tools == 1 ? "" : "s") + "."}};
         }});
}
