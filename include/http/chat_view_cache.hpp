#pragma once

#include "platform/fs.hpp"

#include <algorithm>
#include <list>
#include <mutex>
#include <optional>
#include <string>

namespace nebula::http {

// The last answers for a chat's latest page and outline, kept until its
// history file changes. Building one reads and hashes the whole history, so
// going back to a long chat took as long as opening it. Holds the finished
// responses, not the parsed history, which is many times larger.
class ChatViewCache {
public:
    explicit ChatViewCache(size_t max_bytes = 8 * 1024 * 1024)
        : max_bytes_(max_bytes) {}

    std::optional<std::string> get(const std::string& key, const platform::FileStamp& stamp) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = find(key);
        if (found == entries_.end())
            return std::nullopt;
        if (!(found->stamp == stamp)) {
            erase(found);
            return std::nullopt;
        }
        entries_.splice(entries_.begin(), entries_, found);
        return found->body;
    }

    void put(const std::string& key, const platform::FileStamp& stamp, std::string body) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = find(key);
        if (found != entries_.end())
            erase(found);
        if (body.size() > max_bytes_ / 4)
            return;
        bytes_ += body.size();
        entries_.push_front({key, stamp, std::move(body)});
        while (bytes_ > max_bytes_)
            erase(std::prev(entries_.end()));
    }

private:
    struct Entry {
        std::string key;
        platform::FileStamp stamp;
        std::string body;
    };
    using Entries = std::list<Entry>;

    Entries::iterator find(const std::string& key) {
        return std::find_if(entries_.begin(), entries_.end(), [&](const Entry& entry) {
            return entry.key == key;
        });
    }
    void erase(Entries::iterator entry) {
        bytes_ -= entry->body.size();
        entries_.erase(entry);
    }

    std::mutex mutex_;
    Entries entries_;
    size_t bytes_ = 0;
    size_t max_bytes_;
};

} // namespace nebula::http
