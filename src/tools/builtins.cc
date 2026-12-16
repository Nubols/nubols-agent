#include "tools/builtins.hpp"
#include "tools/registry.hpp"

// Private registration functions implemented by each tool translation unit.
void register_bash_tool();
void register_terminal_tool();
void register_load_skill_tool();
void register_load_mcp_tool();
void register_read_file_tool();
void register_edit_file_tool();
void register_search_files_tool();
void register_list_files_tool();
void register_web_fetch_tool();
void register_web_search_tool();
void register_set_agent_tool();
void register_configuration_tools();
void register_update_subagent_tool();
void register_list_subagents_tool();
void register_control_subagent_tool();
void register_create_subagent_tool();
void register_send_message_tool();
void register_list_sessions_tool();
void register_workspace_changes_tool();

void register_builtin_tools() {
    register_bash_tool();
    register_terminal_tool();
    register_read_file_tool();
    register_edit_file_tool();
    register_workspace_changes_tool();
    register_search_files_tool();
    register_list_files_tool();
    register_web_fetch_tool();
    register_web_search_tool();
    register_load_skill_tool();
    register_load_mcp_tool();
    register_create_subagent_tool();
    register_list_subagents_tool();
    register_control_subagent_tool();
    register_update_subagent_tool();
    register_send_message_tool();
    register_list_sessions_tool();
    register_set_agent_tool();
    register_configuration_tools();
}
