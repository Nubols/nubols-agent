#pragma once
#include "http/admission.hpp"
#include <memory>
#include <string>
namespace httplib {
class Server;
}
namespace nebula::http {
// Route groups split out of setup_http_api; registration only, as in configuration_routes.
void setup_workspace_routes(httplib::Server& server); // /files/*, /workspace/*
void setup_auth_routes(httplib::Server& server);      // /auth/*
void setup_provider_routes(httplib::Server& server);  // /providers/*
// /chat/:name turns, their replay stream and /chat/:name/events.
void setup_chat_turn_routes(httplib::Server& server, const std::shared_ptr<StreamSlots>& stream_slots);
// The chat's terminals and the user's `!commands`: list, open, stream, type, resize, stop.
void setup_terminal_routes(httplib::Server& server, const std::shared_ptr<StreamSlots>& stream_slots);
// /frontend/*: what a frontend that shows one chat at a time, such as the terminal, needs besides the rest.
void setup_frontend_routes(httplib::Server& server, const std::shared_ptr<StreamSlots>& stream_slots);
// Optional "rows" and "columns" of a terminal; false when they are not usable.
bool read_terminal_size(const nebula::Json& body, unsigned short& rows, unsigned short& columns);
// Stop the chat's running turn, whatever started it (a send, a queued message,
// a hook, a notice), as Ctrl+C does in the TUI / stop every registered run of
// the chat and answer its pending questions (delete route).
bool cancel_chat_turn(const std::string& chat);
bool cancel_registered_runs(const std::string& chat);
} // namespace nebula::http
