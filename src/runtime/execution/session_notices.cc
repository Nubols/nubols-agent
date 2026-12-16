#include "runtime/execution/session_notices.hpp"
#include "runtime/execution/background_events.hpp"

#include <algorithm>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <vector>

namespace {
struct Pending {
    std::string chat;
    std::string key;
    json message;
};
std::mutex mutex;
std::vector<Pending> pending;
std::set<std::string> settled;         // delivered or seen; never sent again
std::deque<std::string> settled_order; // bounds the set in long-running servers
constexpr std::size_t kSettledKept = 4096;

std::function<void(const std::string&)>& settled_listener() {
    static std::function<void(const std::string&)> listener;
    return listener;
}

// Keys settled under the lock, announced after it is released.
void announce(const std::vector<std::string>& keys) {
    std::function<void(const std::string&)> listener;
    {
        std::lock_guard<std::mutex> lock(mutex);
        listener = settled_listener();
    }
    if (listener)
        for (const auto& key : keys)
            listener(key);
}

void settle_locked(const std::string& key, std::vector<std::string>* newly = nullptr) {
    if (!settled.insert(key).second)
        return;
    if (newly)
        newly->push_back(key);
    settled_order.push_back(key);
    if (settled_order.size() > kSettledKept) {
        settled.erase(settled_order.front());
        settled_order.pop_front();
    }
}
} // namespace

bool is_session_notice_source(const std::string& source) {
    return source.rfind("terminal:", 0) == 0 || source.rfind("message:", 0) == 0 ||
           (source.rfind("subagent:", 0) == 0 && source.find('#') != std::string::npos);
}

void post_session_notice(const std::string& chat, json message) {
    const std::string key = message.value("source", "");
    const std::string content = message.value("content", "");
    if (chat.empty() || key.empty())
        return;
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (settled.count(key))
            return;
        pending.push_back({chat, key, std::move(message)});
    }
    // Idle chats get a turn; a running turn takes the notice first, and this
    // prompt is then discarded as already delivered.
    emit_session_prompt(chat, content, key);
}

std::vector<json> take_session_notices(const std::string& chat) {
    std::vector<json> out;
    std::vector<std::string> newly;
    {
        std::lock_guard<std::mutex> lock(mutex);
        auto it = pending.begin();
        while (it != pending.end()) {
            if (it->chat != chat) {
                ++it;
                continue;
            }
            if (!settled.count(it->key)) {
                settle_locked(it->key, &newly);
                out.push_back(std::move(it->message));
            }
            it = pending.erase(it);
        }
    }
    announce(newly);
    return out;
}

std::optional<json> claim_session_notice(const std::string& key) {
    std::optional<json> out;
    std::vector<std::string> newly;
    {
        std::lock_guard<std::mutex> lock(mutex);
        const auto it = std::find_if(pending.begin(), pending.end(), [&](const Pending& item) {
            return item.key == key;
        });
        if (it == pending.end())
            return std::nullopt;
        if (!settled.count(key)) {
            settle_locked(key, &newly);
            out = std::move(it->message);
        }
        pending.erase(it);
    }
    announce(newly);
    return out;
}

void settle_session_notice(const std::string& key) {
    std::vector<std::string> newly;
    {
        std::lock_guard<std::mutex> lock(mutex);
        settle_locked(key, &newly);
        pending.erase(std::remove_if(pending.begin(), pending.end(),
                                     [&](const Pending& item) {
                                         return item.key == key;
                                     }),
                      pending.end());
    }
    announce(newly);
}

bool is_session_notice_settled(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex);
    return settled.count(key) > 0;
}

void set_session_notice_settled_listener(std::function<void(const std::string& key)> listener) {
    std::lock_guard<std::mutex> lock(mutex);
    settled_listener() = std::move(listener);
}

void rename_session_notices(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto& item : pending)
        if (item.chat == from)
            item.chat = to;
}

void drop_session_notices(const std::string& chat) {
    std::lock_guard<std::mutex> lock(mutex);
    pending.erase(std::remove_if(pending.begin(), pending.end(),
                                 [&](const Pending& item) {
                                     return item.chat == chat;
                                 }),
                  pending.end());
}
