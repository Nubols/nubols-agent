#pragma once

// Automatic notices: something a chat started has finished (a background
// terminal, a subagent). Each notice is delivered exactly once:
//
//   - a running turn takes it before its next model request;
//   - an idle chat gets a new turn through the session prompt sink;
//   - nothing is sent when the agent already saw the outcome another way
//     (a terminal read, a subagent listing): the caller settles the key.
//
// A notice is an `event` message for the transcript whose "source" is its
// key: "terminal:<serial>", "subagent:<chat>#<completion id>" or, for a
// message another session sent (send_message), "message:<sender>#<serial>".

#include "util/json.hpp"
#include <functional>
#include <optional>
#include <string>
#include <vector>

using json = nebula::Json;

bool is_session_notice_source(const std::string& source);
void post_session_notice(const std::string& chat, json message);
// Notices for the chat not yet delivered, now marked delivered.
std::vector<json> take_session_notices(const std::string& chat);
// The notice for a key if it was not delivered yet, now marked delivered.
std::optional<json> claim_session_notice(const std::string& key);
// The outcome reached the agent another way: never deliver this key.
void settle_session_notice(const std::string& key);
bool is_session_notice_settled(const std::string& key);
void rename_session_notices(const std::string& from, const std::string& to);
void drop_session_notices(const std::string& chat);
// Called (outside the notice lock) with each key once it is delivered or
// settled, so a queue that shows the notice as waiting can drop it.
void set_session_notice_settled_listener(std::function<void(const std::string& key)> listener);
