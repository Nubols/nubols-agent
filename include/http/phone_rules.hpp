#pragma once

#include "util/json.hpp"

#include <optional>
#include <string>
#include <vector>

// What a phone may do on the shared runtime. Everything not named here is
// refused, so a route added later is closed to phones until someone opens it.
namespace nebula::http {

enum class PhoneLevel {
    View, // reads sessions
    Ask,  // also writes in them; the agent's actions wait for approval on the computer
    Full, // also approves, runs commands and opens files, as at the computer
};

std::string phone_level_name(PhoneLevel level);
std::optional<PhoneLevel> parse_phone_level(const std::string& name);

struct PhoneGrant {
    PhoneLevel level = PhoneLevel::Ask;
    std::optional<std::vector<std::string>> chats; // every session when unset
    // Opens shells, which run anything whatever the level and sessions say.
    bool terminal = false;

    bool may_see(const std::string& chat) const;
    // Runs anything on the computer, so it could edit its settings' files
    // anyway: it changes agents, capabilities, providers and defaults.
    bool may_configure() const {
        return terminal || level == PhoneLevel::Full;
    }
};

// The session a path is about, or "".
std::string phone_path_chat(const std::string& path);
// A shell or its output, which only a phone with a terminal may use.
bool phone_path_terminal(const std::string& method, const std::string& path);
// A message to a session: what it starts may act.
bool phone_path_writes(const std::string& method, const std::string& path);
// Why a phone may not, or "". `chat` is the request's ?chat=.
std::string phone_refusal(const PhoneGrant& grant, const std::string& method, const std::string& path, const std::string& chat);
std::string phone_body_refusal(const PhoneGrant& grant, const std::string& method, const std::string& path, const std::string& body);
// Its answer lists sessions.
bool lists_chats(const std::string& path);
// Takes the sessions a phone may not see out of a list. False: show nothing.
bool filter_phone_chats(const PhoneGrant& grant, nebula::Json& body);

} // namespace nebula::http
