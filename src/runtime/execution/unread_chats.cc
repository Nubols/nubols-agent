#include "runtime/execution/unread_chats.hpp"
#include "runtime/execution/run_status_bus.hpp"
#include "session/session.hpp"

#include <mutex>

namespace nebula::runtime {
namespace {
std::mutex mutex;
std::function<bool(const std::string&)> shown_check;

bool shown(const std::string& chat) {
    std::function<bool(const std::string&)> check;
    {
        const std::lock_guard<std::mutex> lock(mutex);
        check = shown_check;
    }
    return check && check(chat);
}

void set_unread(const std::string& chat, bool unread) {
    if (is_transient_chat(chat) || load_session_unread(chat) == unread)
        return;
    save_session_unread(chat, unread);
    RunStatusBus::instance().publish({{"type", "chat_unread"}, {"chat", chat}, {"unread", unread}});
}
} // namespace

void set_chat_shown_check(std::function<bool(const std::string&)> check) {
    const std::lock_guard<std::mutex> lock(mutex);
    shown_check = std::move(check);
}

void note_reply(const std::string& chat, const TurnResult& outcome) {
    // Stopped by the user, or a subagent, whose parent reads its reply.
    if (outcome.status == TurnStatus::Cancelled || !chat_exists(chat) || load_session_meta(chat).kind == "subagent" || shown(chat))
        return;
    set_unread(chat, true);
}

void mark_chat_read(const std::string& chat) {
    if (chat_exists(chat))
        set_unread(chat, false);
}

} // namespace nebula::runtime
