#pragma once

#include "agent/runner.hpp"

#include <functional>
#include <string>

// A chat is unread once a reply ends in it while no frontend shows it, until
// one opens it. Kept with the session, so every client of the runtime agrees.
namespace nebula::runtime {

// Whether a terminal shows the chat right now. Clients that do not say what
// they show (the app) mark it read themselves.
void set_chat_shown_check(std::function<bool(const std::string&)> check);
// Call after the reply is saved and before its run finishes: clients list the
// chats again when a run finishes.
void note_reply(const std::string& chat, const TurnResult& outcome);
void mark_chat_read(const std::string& chat);

} // namespace nebula::runtime
