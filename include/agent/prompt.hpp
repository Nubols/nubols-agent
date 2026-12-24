#pragma once
#include "util/json.hpp"
#include <string>

using json = nebula::Json;

// Builds the hard prompt using all registered tools.
std::string build_hard_prompt();

// Builds the hard prompt from an explicit tools JSON array (for per-session
// filtered tool sets). Each element must have "name", "description", "parameters".
std::string build_hard_prompt(const json& tools);
std::string build_hard_prompt(const json& tools, const std::string& model);

// Returns build_hard_prompt() + separator + soft_prompt from
// .nubols/rules/*.md. If no rule files exist the separator
// is omitted.
std::string build_system_prompt();
