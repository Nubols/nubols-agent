#pragma once

#include "config/agent_md.hpp"
#include "session/session_manager.hpp"
#include "util/json.hpp"

#include <string>

using json = nebula::Json;

json agent_definition_json(const AgentDef& agent, bool include_agent_name = true);
json agents_index_json();
json session_state_json(const std::string& chat_name, bool with_request_log = true);
json session_agent_json(const std::string& chat_name);
