#pragma once
#include "http/admission.hpp"
#include <memory>
#include <string>
namespace httplib {
class Server;
}
namespace nebula::http {
// Route groups split out of setup_http_api; registration only, as in configuration_routes.
void setup_workspace_routes(httplib::Server& server);  // /files/*, /workspace/*
void setup_auth_routes(httplib::Server& server);       // /auth/*
// /chat/:name turns, their replay stream and /chat/:name/events.
void setup_chat_turn_routes(httplib::Server& server, std::shared_ptr<StreamSlots> stream_slots);
// Cancel the chat's HTTP turn / every registered run of the chat (also used by cancel and delete routes).
bool cancel_http_turn(const std::string& chat);
bool cancel_registered_runs(const std::string& chat);
} // namespace nebula::http
