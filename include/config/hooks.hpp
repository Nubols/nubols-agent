#pragma once
#include "util/json.hpp"
#include <string>
#include <vector>

using json = nebula::Json;

struct Hook {
    std::string source_file; // definition provenance; internal, never a credential
    std::string source_id;   // source path plus entry identity
    std::string cwd;         // project that resolved this definition
    std::string event;       // "webhook" | "telegram" | "cron" | "file"
    std::string name;        // unique name — used for session routing
    bool default_session;    // also fire in the default (TUI) session
    std::string prompt;      // {{key}} template string

    // webhook
    std::string path;   // e.g. "/webhook/github"
    std::string secret; // optional HMAC-SHA256 secret (env-expanded)

    // telegram (token lives in HooksConfig)

    // cron
    std::string every; // interval: "30s" | "5m" | "1h" | "1d"
    std::string at;    // specific time: "HH:MM" (24-hour, fires once per day)

    // file
    std::string watch_path; // absolute or relative path to watch

    // optional: filter — payload fields that must match for the hook to fire
    json filter = json::object();
};

struct HooksConfig {
    int port = 7777;
    std::string telegram_token;
    std::vector<Hook> hooks;
};

// Loads and merges .nubols/hooks.json from the full hierarchy.
HooksConfig load_hooks(const std::string& cwd = "");
// Validates one definition. Secrets remain literal until adapter loading.
Hook parse_hook_definition(const json& definition);
