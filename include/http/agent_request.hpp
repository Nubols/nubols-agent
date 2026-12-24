#pragma once

#include "config/agent_md.hpp"
#include "util/json.hpp"

#include <optional>

using json = nebula::Json;

std::optional<AgentDef> resolve_agent_from_request(const json& body, const std::string& cwd = "");
