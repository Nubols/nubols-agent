#pragma once

#include "util/json.hpp"

#include <string>

using json = nebula::Json;

std::string tool_display_label(const std::string& name);
std::string tool_primary_argument(const std::string& name, const json& args);
json tool_display_metadata(const std::string& name, const json& args);
