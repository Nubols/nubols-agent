#pragma once
#include "config/agent_md.hpp"
#include "json.hpp"
#include "security/security_mode.hpp"
#include <optional>
#include <string>
#include <vector>
struct Session;
namespace nebula::runtime {
// Neutral shared settings service: no terminal output, slash dispatch, or
// credentials. Invalid requests are rejected before any mutation.
// Serialize only initial runtime state; callers publish it with new-chat history.
nlohmann::json initial_session_settings(const Session& session);

// Publish the initial transcript and settings together. The caller chooses a
// collision-free key, owns the transient chat and handles any naming conflict.
std::string publish_transient_session(const std::string& from, const std::string& to, const nlohmann::json& messages);

// Generate a filename in parallel with the first turn. Apply only at a
// client boundary, while holding the chat lock, so the active key never
// changes underneath a running turn.
bool start_filename_title(const Session& session, const nlohmann::json& messages, const std::string& request_id = "");
bool filename_title_ready(const std::string& chat);
std::optional<std::string> apply_filename_title(const std::string& chat, const std::string& request_id = "");

// Internal model selectors already resolve/validate provider catalog entries.
// This mutation preserves independently edited effort and other settings.
void configure_capability_selection(const std::string& chat, const std::string& kind,
                                    const std::optional<std::vector<std::string>>& selected);

void configure_model_selection(const std::string& chat, const std::string& provider, const std::string& url, const std::string& model);

// Persist and apply a session setting in one step. Adapters call these rather
// than pairing session storage writes with SessionManager updates themselves.

// Named profiles persist by name. Inline profiles persist their markdown
// (`markdown`, or the serialized profile when empty) so they survive reloads.
void configure_session_agent(const std::string& chat, AgentDef agent, const std::string& markdown = "");

void configure_security_mode(const std::string& chat, SecurityMode mode);

struct SessionCwdChange {
    std::string previous;
    std::string resolved;
    std::string error; // nonempty: rejected, nothing changed
};
// Validates, persists and applies the session directory. The caller owns
// ChatLock and records passive_session_cwd_event when previous != resolved.
SessionCwdChange configure_session_cwd(const std::string& chat, const std::string& path);
// Returns an empty string when a shared setting is valid; never mutates state.
std::string validate_configuration_setting(const std::string& key, const nlohmann::json& value);
nlohmann::json configuration_defaults();
// Model, effort and security write the Default agent profile; a model also
// records its provider endpoint in config.json. Other keys write config.json.
nlohmann::json configure_defaults(const nlohmann::json& changes);
// Records the provider and URL a Default model routes to in config.json and
// returns the model id to store on the profile.
std::string save_default_model_endpoint(const std::string& model);
nlohmann::json configuration_values(const std::string& chat, const nlohmann::json& messages);
nlohmann::json inspect_configuration(const std::string& chat);
nlohmann::json configure_session(const std::string& chat, const nlohmann::json& changes);
// Where the key in use for opencode-go, openrouter or firecrawl comes from, in
// words for the user; "" when there is none.
std::string saved_key_source(const std::string& id);
} // namespace nebula::runtime
