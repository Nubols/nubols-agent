#pragma once

#include "json.hpp"
#include "tui/queued_input.hpp"

#include <deque>
#include <stdexcept>
#include <string>

namespace tui {

// The chat on screen, "" when none. Safe from any thread.
std::string open_chat();
// Puts a chat on screen. The runtime then sends it the hooks meant for the open chat.
// Names this terminal to the runtime among other frontends.
const std::string& frontend_client();
void show_chat(const std::string& chat);
// The same, when the runtime already knows: it renamed the open chat.
void follow_open_chat(const std::string& chat);

// A chat the runtime keeps only in memory until its first message.
bool unsaved_chat(const std::string& chat);
// The folder new chats on the local runtime start in (where this terminal opened).
void set_local_folder(const std::string& folder);
// That folder, or "" on a runtime of this terminal's own.
const std::string& local_folder();
std::string new_unsaved_chat();

// Its header and settings (GET /frontend/chats/:name). `agent` is "saved", "session" or "none".
nlohmann::json chat_info(const std::string& chat, const std::string& agent = "saved");

// What the screen knows of the open chat's history.
struct ChatView {
    nlohmann::json messages = nlohmann::json::array();
    std::string revision = "transient"; // the history these messages are
    std::string summary;                // of older messages, when they were compacted
    nlohmann::json turn;                // what the next turn adds: {"message": text}, {"event": event} or {}

    void load(const std::string& chat);
    void clear();
    void add_message(const std::string& text);
    void add_event(const nlohmann::json& event);
};

// The chat's saved history is newer than the one on screen.
struct HistoryConflict : std::runtime_error {
    HistoryConflict()
        : std::runtime_error("Chat history changed in another writer; reload before saving") {}
};

void save_queued_input(const std::string& chat, const std::deque<QueuedInput>& queued);
std::deque<QueuedInput> load_queued_input(const std::string& chat);

// Prompts typed before, for the arrow keys.
void load_recall();
void add_recall(const std::string& text);

} // namespace tui
