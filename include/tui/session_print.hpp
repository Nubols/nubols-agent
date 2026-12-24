#pragma once

#include "tui/chat.hpp"
#include "util/json.hpp"

#include <string>

// `text` replaces the built-in banner; null keeps it.
void print_banner(const nebula::Json& text);
// The same, with the banner of the runtime in use.
void print_banner();
// A chat's header, tip, MCP servers and hooks, from its chat_info.
void print_session_info(const nebula::Json& info);
// What a server prints when it starts.
void print_server_info(const nebula::Json& info, int port);
void print_resume_context(const tui::ChatView& view);
