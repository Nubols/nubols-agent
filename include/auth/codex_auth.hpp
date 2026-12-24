#pragma once

#include "util/json.hpp"

#include <optional>
#include <string>
#include <vector>

using json = nebula::Json;

struct CodexModelInfo {
    std::string slug;
    std::string display_name;
    std::string description;
};

struct CodexAuthResult {
    bool ok = false;
    std::string message;
};

struct ChatGptLoginStart {
    std::string flow_id;
    std::string authorization_url;
    std::string message;
};

struct ChatGptLoginStatus {
    std::string status;
    std::string message;
};

ChatGptLoginStart chatgpt_browser_login_start(bool notify_terminal = false);
ChatGptLoginStatus chatgpt_browser_login_status(const std::string& flow_id);
// Accepts only the pending flow's exact loopback callback and OAuth state.
// Parses the URL locally; never fetches a browser-supplied address.
CodexAuthResult chatgpt_browser_login_callback(const std::string& flow_id, const std::string& callback_url);
void chatgpt_browser_login_cancel(const std::string& flow_id);
bool chatgpt_has_credentials();
// Forgets Nubols' ChatGPT sign-in (the plan tokens it stored). Returns false
// when the stored file could not be removed.
bool chatgpt_sign_out();
// The Codex CLI's saved ChatGPT sign-in, when it is for the same account as
// Nubols'. Only read: renewing it here could sign the CLI out.
struct CodexCliSession {
    std::string access_token;
    std::string account_id;
};
std::optional<CodexCliSession> codex_cli_session();
std::string chatgpt_access_token(std::string* error = nullptr);
void chatgpt_reject_access_token(const std::string& token);
std::vector<CodexModelInfo> chatgpt_parse_models(const json& doc);
std::vector<CodexModelInfo> chatgpt_list_models(std::string* error = nullptr);
std::string chatgpt_verify_id_token(const std::string& token, const std::string& client, const std::string& nonce, const json& keys,
                                    long now);
