#pragma once

#include "runtime/execution/event_channel.hpp"
#include "util/json.hpp"

#include <memory>
#include <string>
#include <vector>

// Turns a person watches as they run, such as the terminal's. They stream on
// the chat's event bus, with approvals left to whoever is watching.
namespace nebula::runtime {

struct InteractiveTurn {
    std::string chat;   // the key it runs under: an unsaved chat gets one now
    std::string run_id; // also identifies the generated title
    bool published = false;
    bool title_pending = false;
    std::shared_ptr<EventChannel> channel;
    std::shared_ptr<EventChannel::Reader> reader; // from before the turn's first event
};

// Adds `message` (a user or event message; null continues the history as it
// is) and starts a turn. A saved chat must still be at `revision`, checked now
// and again once the chat is free: ChatHistoryConflict, or a turn that ends
// with error code "history_conflict".
InteractiveTurn start_interactive_turn(const std::string& chat, const nebula::Json& message, const std::string& revision);

// Hands a message to the chat's running turn, which takes it before its next
// model request. take_back returns those no turn took.
void steer_interactive_turn(const std::string& chat, const std::string& text);
std::vector<std::string> take_back_steered(const std::string& chat);

} // namespace nebula::runtime
