#pragma once

// Steering: a message the user sends while a turn runs joins that turn at
// once, without stopping any work:
//
//   - a streaming model answer is cut (the partial text is kept) and the next
//     request carries the message;
//   - a running bash command moves to a background terminal, which notifies
//     the agent when it finishes;
//   - other tools (reads, searches) are quick: the turn takes the message as
//     soon as they return.
//
// Owners call announce_steering when they hand a message over; the agent loop
// and bash watch steering_pending.
//
// Messages wait in their owner's queue (the hook worker's chat queue) until a
// turn takes them; one no turn takes simply runs as the chat's next turn.
// Owners register a source once; the agent loop only sees this leaf.

#include "util/json.hpp"

#include <functional>
#include <string>
#include <vector>

namespace nebula::runtime {

// Removes and returns the chat's steered messages as transcript "user"
// messages (content = the user's text, harness = the steering note).
using SteeringSource = std::function<std::vector<nebula::Json>(const std::string& chat)>;

void add_steering_source(SteeringSource source);

// Every steered message waiting for this chat, oldest first. Each is taken
// exactly once. Clears the chat's pending signal.
std::vector<nebula::Json> take_steering_messages(const std::string& chat);

// A message was handed to the chat's running turn.
void announce_steering(const std::string& chat);

// True from announce_steering until the turn takes the messages.
bool steering_pending(const std::string& chat);

} // namespace nebula::runtime
