#pragma once

#include "util/json.hpp"

#include <map>
#include <string>

using json = nebula::Json;

namespace remote {

struct ToolNameMap {
    std::map<std::string, std::string> api_to_internal;
    std::map<std::string, std::string> internal_to_api;
};

std::string safe_tool_name(const std::string& original, std::map<std::string, std::string>& used);

std::string internal_tool_name(const ToolNameMap& names, const std::string& api_name);

std::string event_content_for_model(const json& msg);

} // namespace remote
