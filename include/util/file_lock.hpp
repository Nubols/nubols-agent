#pragma once
#include "platform/fs.hpp"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>

namespace nebula::persistence {
// This process's turns for one lock file, first come first served. The lock
// itself is retried by every waiter, so an unlucky one could wait forever.
class LockTurn {
public:
    LockTurn(const std::string& target, std::optional<std::chrono::steady_clock::time_point> deadline,
             const std::function<bool()>& stopped)
        : key_(std::filesystem::absolute(target).lexically_normal().string()) {
        auto& all = shared();
        std::unique_lock<std::mutex> lock(all.mutex);
        auto& queue = all.waiting[key_];
        queue.push_back(this);
        while (queue.front() != this) {
            if (stopped && stopped())
                return; // The lock's own check gives up next.
            const auto now = std::chrono::steady_clock::now();
            if (deadline && now >= *deadline) {
                leave();
                throw std::system_error(ETIMEDOUT, std::generic_category(), "persistence lock timeout");
            }
            auto until = now + std::chrono::milliseconds(stopped ? 10 : 1000);
            if (deadline)
                until = std::min(until, *deadline);
            all.changed.wait_until(lock, until);
        }
    }
    ~LockTurn() {
        const std::lock_guard<std::mutex> lock(shared().mutex);
        leave();
    }
    LockTurn(const LockTurn&) = delete;
    LockTurn& operator=(const LockTurn&) = delete;

private:
    struct Shared {
        std::mutex mutex;
        std::condition_variable changed;
        std::map<std::string, std::deque<const LockTurn*>> waiting;
    };
    static Shared& shared() {
        static auto* all = new Shared; // Never destroyed: threads may still save at exit.
        return *all;
    }
    void leave() {
        auto& all = shared();
        const auto queue = all.waiting.find(key_);
        queue->second.erase(std::find(queue->second.begin(), queue->second.end(), this));
        if (queue->second.empty())
            all.waiting.erase(queue);
        all.changed.notify_all();
    }

    std::string key_;
};

// Stable sidecar inode: never unlink it on release. Atomic replacement changes
// the data inode, so locking the data file itself would not serialize writers.
// Hold this across the entire fresh read / mutation / atomic replacement.
class FileLock {
public:
    explicit FileLock(const std::string& target, std::chrono::milliseconds timeout = std::chrono::seconds(5),
                      const std::function<bool()>& stopped = {})
        : deadline_(timeout.count() < 0 ? std::nullopt : std::optional(std::chrono::steady_clock::now() + timeout))
        , turn_(target, deadline_, stopped)
        , lock_(target, remaining(), stopped) {}
    bool owns_lock() const {
        return lock_.owns_lock();
    }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
    std::chrono::milliseconds remaining() const {
        if (!deadline_)
            return std::chrono::milliseconds(-1);
        return std::max(std::chrono::milliseconds(0),
                        std::chrono::ceil<std::chrono::milliseconds>(*deadline_ - std::chrono::steady_clock::now()));
    }

    std::optional<std::chrono::steady_clock::time_point> deadline_;
    LockTurn turn_; // Ends after the lock below is released.
    nebula::platform::ExclusiveFileLock lock_;
};
} // namespace nebula::persistence
