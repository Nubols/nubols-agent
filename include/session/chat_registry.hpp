#pragma once

#include "util/json.hpp"

#include <string>
#include <vector>

using json = nebula::Json;

struct ChatEntry {
    std::string name;
    std::string display_name;
    bool saved = false;
    bool transient = false;
    bool active = false;
    bool directory_known = false;
    bool directory_available = false;
    bool hooks_paused = false;
    long long pinned_at_ms = 0;
    bool unread = false;
    bool has_hooks = false;
    int depth = 0;
    bool last_child = true;
    bool has_next_sibling = false;
    std::string agent;
    std::string wsl;        // the distribution it runs in, for a runtime on Windows
    std::string agent_icon; // the icon and color that agent chose, if any
    std::string agent_color;
    std::string description;
    std::string kind;
    std::string parent_chat;
    std::string purpose;
    std::string status;
    std::string summary;
    bool terminal = false;
};

struct ChatSelection {
    std::string current;
    std::string project;
    bool saved_only = false;
    bool recent_first = false;
};
std::vector<ChatEntry> select_chats(const ChatSelection& options);
// Without details a row has only what a chat list shows, which is much cheaper
// for a list that refreshes itself.
json chat_selection_json(const ChatSelection& options, bool details = true);
std::vector<ChatEntry> chat_registry_snapshot();
json chat_registry_json();

// Groups children beneath their parent and recomputes visible tree branches.
std::vector<ChatEntry> nest_chat_entries(const std::vector<ChatEntry>& entries, bool prioritize_active = true);
