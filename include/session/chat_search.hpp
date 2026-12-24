#pragma once
#include "util/json.hpp"
#include <string>

// Workspace-local, rebuildable transcript index. Pagination follows ranking.
nebula::Json search_chats(const std::string& query, int limit = 20, int offset = 0);
