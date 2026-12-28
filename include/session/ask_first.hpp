#pragma once

#include <string>

// Chats where every action waits for the owner's approval, whatever their
// security mode or their agent allows: those a phone that must ask first wrote
// in. It lasts until the owner writes there, so a turn that starts later by
// itself (a hook, a finished command) still asks. Kept in ask-first.json,
// which exists only once there was one.
namespace nebula::session {

void set_ask_first(const std::string& chat, bool on);
bool asks_first(const std::string& chat);
// The chat got another key.
void move_ask_first(const std::string& from, const std::string& to);

} // namespace nebula::session
