#pragma once

#include "util/json.hpp"

#include <atomic>
#include <string>

using json = nebula::Json;

struct Session;

struct TitleResult {
    std::string name;
    json usage = json::object();
    json request_identity = json::object();
    std::string status = "missing_usage";
    std::string error;
};

std::string new_chat_name();
std::string sanitize_chat_title(std::string title);
std::string display_chat_title(const std::string& name);
// A title the user typed (Rename, /rename): one line, spaces collapsed, at
// most 120 bytes. Empty when nothing is left.
std::string user_chat_title(const std::string& text);
std::string local_chat_title(const std::string& first_user_message);
TitleResult generate_chat_title(const Session& session, const json& messages, std::atomic<bool>* stop = nullptr);
