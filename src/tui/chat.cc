#include "tui/chat.hpp"
#include "tui/runtime.hpp"

#include <mutex>

extern "C" {
#include "linenoise.h"
}

namespace tui {

using json = nlohmann::json;
using nebula::client::route;
using nebula::client::RuntimeError;

namespace {
std::mutex open_mutex;
std::string open_name;
} // namespace

std::string open_chat() {
    std::lock_guard<std::mutex> lock(open_mutex);
    return open_name;
}

void follow_open_chat(const std::string& chat) {
    std::lock_guard<std::mutex> lock(open_mutex);
    open_name = chat;
}

void show_chat(const std::string& chat) {
    runtime().put("/frontend/focus", {{"chat", chat}});
    follow_open_chat(chat);
}

bool unsaved_chat(const std::string& chat) {
    return chat.rfind("__nebula_untitled_", 0) == 0;
}

std::string new_unsaved_chat() {
    return runtime().post("/chats/transient").at("chat");
}

json chat_info(const std::string& chat, const std::string& agent) {
    return runtime().get(route({"frontend", "chats", chat}), {{"agent", agent}});
}

void ChatView::load(const std::string& chat) {
    auto saved = runtime().get(route({"frontend", "chats", chat, "history"}));
    messages = std::move(saved.at("messages"));
    revision = saved.at("history_revision");
    summary = saved.at("summary");
    turn = nullptr;
}

void ChatView::clear() {
    *this = ChatView{};
}

void ChatView::add_message(const std::string& text) {
    messages.push_back({{"role", "user"}, {"content", text}});
    turn = {{"message", text}};
}

void ChatView::add_event(const json& event) {
    messages.push_back(event);
    turn = {{"event", event}};
}

void save_queued_input(const std::string& chat, const std::deque<QueuedInput>& queued) {
    json pending = json::array();
    for (const auto& input : queued) {
        if (input.is_hook())
            pending.push_back({{"event", input.event}});
        else
            pending.push_back(input.text);
    }
    try {
        runtime().put(route({"frontend", "chats", chat, "pending"}), {{"entries", pending}});
    } catch (const RuntimeError&) {
        // The screen still has them; only a restart would lose them.
    }
}

std::deque<QueuedInput> load_queued_input(const std::string& chat) {
    std::deque<QueuedInput> result;
    const auto saved = runtime().get(route({"frontend", "chats", chat, "pending"}));
    for (const auto& entry : saved.at("entries")) {
        if (entry.is_object() && entry.contains("event") && entry["event"].is_object())
            result.push_back(QueuedInput::hook(entry["event"]));
        else if (entry.is_string())
            result.push_back({entry.get<std::string>()});
        else if (entry.is_object() && entry.contains("text") && entry["text"].is_string())
            result.push_back({entry["text"].get<std::string>()}); // older files marked steered messages
    }
    return result;
}

void load_recall() {
    const auto saved = runtime().get("/frontend/recall");
    for (const auto& entry : saved.at("entries"))
        linenoiseHistoryAdd(entry.get<std::string>().c_str());
}

void add_recall(const std::string& text) {
    if (text.empty())
        return;
    linenoiseHistoryAdd(text.c_str());
    try {
        runtime().post("/frontend/recall", {{"entry", text}});
    } catch (const RuntimeError&) {
        // Still in this session's history.
    }
}

} // namespace tui
