#pragma once
#include "util/json.hpp"

#include <string>

namespace tui {
// What waits to run after the current turn: a message the user typed, or a
// hook (or notice) that arrived for this chat, in arrival order.
struct QueuedInput {
    std::string text;             // the message, or a one-line label for a hook
    nebula::Json event = nullptr; // the hook's event message; null for the user's own text

    bool is_hook() const {
        return event.is_object();
    }
    static QueuedInput hook(const nebula::Json& message) {
        const std::string content = message.value("content", "");
        const std::string name = message.value("hook", "");
        return {"[hook] " + (name.empty() ? content.substr(0, content.find('\n')) : name), message};
    }
};
} // namespace tui
