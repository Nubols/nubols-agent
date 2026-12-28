#include "session/ask_first.hpp"

#include "session/session.hpp"
#include "util/json_io.hpp"

#include <mutex>
#include <set>

namespace nebula::session {
namespace {
std::mutex g_mutex;

std::string file() {
    return nebula_dir() + "/ask-first.json";
}

// With g_mutex held. Read once: only this process writes it.
std::set<std::string>& chats() {
    static std::set<std::string> loaded = [] {
        std::set<std::string> out;
        const json saved = nebula::json_io::load_object(file());
        if (saved.is_object() && saved.contains("chats") && saved["chats"].is_array())
            for (const auto& chat : saved["chats"])
                if (chat.is_string())
                    out.insert(chat.get<std::string>());
        return out;
    }();
    return loaded;
}

void save() {
    json list = json::array();
    for (const auto& chat : chats())
        list.push_back(chat);
    nebula::json_io::atomic_write_json(file(), {{"chats", list}});
}
} // namespace

void set_ask_first(const std::string& chat, bool on) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (on ? chats().insert(chat).second : chats().erase(chat) > 0)
        save();
}

bool asks_first(const std::string& chat) {
    std::lock_guard<std::mutex> lock(g_mutex);
    return chats().count(chat) > 0;
}

void move_ask_first(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (from == to || !chats().count(from))
        return;
    // The new key first: there is no moment without it.
    chats().insert(to);
    chats().erase(from);
    save();
}

} // namespace nebula::session
