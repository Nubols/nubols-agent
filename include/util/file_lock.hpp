#pragma once
#include "platform/fs.hpp"
#include <chrono>
#include <functional>
#include <string>

namespace nebula::persistence {
// Stable sidecar inode: never unlink it on release. Atomic replacement changes
// the data inode, so locking the data file itself would not serialize writers.
// Hold this across the entire fresh read / mutation / atomic replacement.
class FileLock {
public:
    explicit FileLock(const std::string& target, std::chrono::milliseconds timeout = std::chrono::seconds(5),
                      const std::function<bool()>& stopped = {})
        : lock_(target, timeout, stopped) {}
    bool owns_lock() const {
        return lock_.owns_lock();
    }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
    nebula::platform::ExclusiveFileLock lock_;
};
} // namespace nebula::persistence
