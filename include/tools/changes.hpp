#pragma once

#include "tools/registry.hpp"
#include "util/json.hpp"

#include <string>

using json = nebula::Json;

json record_workspace_edit(const std::string& path, bool before_exists, const std::string& before_content,
                           const std::string& after_content, const ToolContext& context);

// An empty workspace root searches this runtime's registered project ledgers.
json list_workspace_changes(const std::string& workspace_root, const std::string& session_name = "");
json show_workspace_change(const std::string& workspace_root, const std::string& change_id);
json mutate_workspace_change(const std::string& workspace_root, const std::string& change_id, const std::string& action);
// One file's net diff across several of its changes: from the state before
// `from_id` to the state after `to_id`, with three lines of context.
json combined_workspace_patch(const std::string& workspace_root, const std::string& from_id, const std::string& to_id);

// Creates a history-only notification for a user-initiated workspace change.
// Persisting this record does not enqueue or run an agent turn.
json passive_workspace_change_event(const std::string& change_id, const std::string& action, const json& change);
// Keep only the currently relevant passive revert in the model's history.
void sync_workspace_change_event(json& messages, const std::string& change_id, const std::string& action, const json& change);

void register_workspace_changes_tool();
