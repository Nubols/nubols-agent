#pragma once

#include "util/json.hpp"

#include <string>

// A chat's header and settings, ready to show: the model by name, who it runs
// as, the MCP servers and hooks it uses. `agent` picks the profile described:
// "saved" (the chat's own), "session" (the one in use, also an inherited one)
// or "none". `every_server` lists MCP servers the chat does not use too.
nebula::Json frontend_chat_json(const std::string& chat, const std::string& agent = "saved", bool every_server = false);
