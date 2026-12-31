#pragma once

#include "util/json.hpp"
#include <functional>
#include <string>
#include <utility>
#include <vector>

using json = nebula::Json;

// ── Config file location ───────────────────────────────────────────────────
//
// Config is loaded by merging every config.json found between ~/.nubols/ and
// the closest .nubols/ ancestor of the current working directory, in
// outermost-to-innermost order (innermost wins for scalars; arrays are
// concatenated across all layers).
//
// ── Supported fields ──────────────────────────────────────────────────────
//
//  url          (string)   Backend endpoint.
//                          Default: "http://localhost:8000/agent"
//                          Env override: NUBOLS_URL
//
//  api_key      (string)   API key sent in the Authorization header.
//                          Default: "" (unauthenticated)
//                          Env override: NUBOLS_API_KEY
//
//  opencode_go_api_key (string)
//                          OpenCode Go API key.
//                          Env override: NUBOLS_OPENCODE_GO_API_KEY
//
//  protocol     (string)   Explicit wire protocol override. Normally inferred
//                          from the selected model route.
//
//  run_token_budget_enabled (bool) Defaults to false; limits cumulative request
//                          tokens within an agent turn when enabled.
//  run_max_total_tokens (integer) Enabled budget size; default 1,000,000.
//                          Session /config may override it (50k..5M).
//
//  safe_commands   (array of string)
//                          Shell command prefixes that are always executed
//                          without asking for confirmation.
//                          Example: ["npm test", "make"]
//
//  port         (int)      HTTP API + webhook server port.
//                          Default: 7777
//
//  http_bind    (string)   HTTP bind address. Default: "127.0.0.1".
//                          Env override: NUBOLS_HTTP_BIND
//
//  http_token   (string)   Bearer token for all non-health HTTP endpoints.
//                          When absent, ~/.nubols/http-token is generated.
//                          Env override: NUBOLS_HTTP_TOKEN
//
//  http_allowed_origins (array of string)
//                          Exact CORS origins. Wildcards are rejected.
//                          Env override: NUBOLS_HTTP_ALLOWED_ORIGINS
//
//  unsafe_commands (array of string)
//                          Shell command prefixes that always require explicit
//                          user confirmation regardless of the safe list.
//                          Example: ["git push", "deploy"]
//
// ── Env var priority ──────────────────────────────────────────────────────
//
//  env var  >  closest .nubols/config.json  >  ...  >  ~/.nubols/config.json
//
// ─────────────────────────────────────────────────────────────────────────

// Returns the merged config object for the current working directory.
// Result is cached; invalidated automatically when any config file changes.
json load_config();

// /config "Hide thinking", on unless turned off: thinking is not shown, and
// thinking summaries, which hold a reply back until they are written, are not asked for.
bool hide_thinking(const json& config = load_config());
// Explicit invalidation after a validated file-tool configuration edit.
void invalidate_config_cache();

// Writes cfg to ~/.nubols/config.json (the global layer only).
// Invalidates the cache so the next load_config() re-reads from disk.
void save_config(const json& cfg);

// Atomically loads the merged config, applies mutate while holding the config
// cache mutex, then writes the result to ~/.nubols/config.json.
void update_config(const std::function<void(json&)>& mutate);

// Agent settings (model, reasoning effort, security mode, generation) belong to
// agent profiles; load_config() never returns them. The Default agent
// (agents/default.md, else the built-in profile) supplies the inherited values.
const std::vector<const char*>& agent_setting_keys();
// load_config() plus the Default agent's model and generation settings, the
// base that provider requests apply session/agent overrides on.
json config_with_default_agent();
// Leftover agent keys in config.json layers and old default-agent.md files
// (key empty), as {path, key}. Reported by startup and `nubols doctor`.
std::vector<std::pair<std::string, std::string>> config_leftover_agent_settings();
// One user-facing warning for the leftovers above; empty when there are none.
std::string config_leftover_agent_settings_message();

// Convenience accessors (also check env vars — see above).
// config_get_model(): NUBOLS_MODEL, else the Default agent's model.
std::string config_get_url();
std::string config_get_model();
std::string config_get_api_key();
std::string config_get_api_key(const std::string& provider);

// The key config_get_api_key(provider) returns and where it came from: "saved
// with /auth", an environment variable name, a key file, or "configuration
// (...)". Both are empty when no key is configured. Never log the key.
struct ApiKeyResolution {
    std::string key;
    std::string source;
};
ApiKeyResolution resolve_api_key(const std::string& provider);
std::string config_get_protocol();

// Winning file layer for a scalar key; values and credentials are never returned.
// Empty means the key uses its built-in default. Environment overrides are
// reported separately by the consumer of that setting.
std::string config_value_source(const std::string& key);
