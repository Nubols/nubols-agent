#pragma once

// Operating-system filesystem, file-locking, permission, and host-identity
// primitives. Implemented in src/platform/posix/fs.cc and
// src/platform/windows/fs.cc; no other code checks the OS.

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace nebula::platform {

struct HostInfo {
    std::string os;           // e.g. "Linux", "Darwin", "Windows"
    std::string architecture; // e.g. "x86_64", "arm64"
};

HostInfo host_info();

// User home directory ($HOME on POSIX; %USERPROFILE% / %HOMEDRIVE%%HOMEPATH% on Windows).
std::string home_dir();

// Per-user config directory ($HOME/.config/nubols on POSIX; %APPDATA%\nubols on Windows).
std::filesystem::path config_dir();

// Create a brand-new file exclusively (fails if `path` already exists) and write `data`.
bool create_new_file(const std::filesystem::path& path, const char* data, std::size_t size, int permissions = 0600);

// Exclusive lock on a stable sidecar `<target>.lock` file. Never unlinks the
// lock file on release so atomic replacement of `target` stays serialized.
class ExclusiveFileLock {
public:
    ExclusiveFileLock(const std::string& target, std::chrono::milliseconds timeout, const std::function<bool()>& stopped);
    ~ExclusiveFileLock();
    bool owns_lock() const;

    ExclusiveFileLock(const ExclusiveFileLock&) = delete;
    ExclusiveFileLock& operator=(const ExclusiveFileLock&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Stream content into a sibling temporary file, flush to disk, run optional
// `before_rename` hook (e.g. backup), and atomically replace `path`.
// `permissions` is a POSIX file mode (e.g. 0600) or -1 for default (0600).
bool atomic_write_file(const std::string& path,
                       const std::function<bool(const std::function<bool(const char*, std::size_t)>&)>& writer, int permissions = -1,
                       const std::function<void()>& before_rename = {});

// Cut an existing file at `offset`, write what follows and flush it to disk.
// Everything before `offset` stays as it is, even if this is interrupted.
bool rewrite_file_end(const std::string& path, std::uint64_t offset,
                      const std::function<bool(const std::function<bool(const char*, std::size_t)>&)>& writer);

// Set restrictive owner-only permissions on a file (0600) or directory (0700).
bool restrict_file_permissions(const std::filesystem::path& path);
bool restrict_dir_permissions(const std::filesystem::path& path);

// Returns true if `program` exists as an executable on PATH.
bool executable_on_path(const std::string& program);

// Full path of the command-line program `name` (no extension), from PATH or
// ~/.local/bin; empty when it is not installed.
std::string find_program(const std::string& name);

// `name` as the shell would find it on PATH, with its folder; one that already
// has a folder stays as it is. Empty when there is none. `own_only` leaves out
// the Windows programs WSL adds to PATH.
std::string find_command(const std::string& name, bool own_only = false);

// File identity/modification stamp for cache invalidation (portable across Linux, macOS, Windows).
struct FileStamp {
    std::uint64_t dev = 0;
    std::uint64_t ino = 0;
    std::uint64_t size = 0;
    std::int64_t mtime_sec = 0;
    std::int64_t mtime_nsec = 0;
    bool operator==(const FileStamp& o) const {
        return dev == o.dev && ino == o.ino && size == o.size && mtime_sec == o.mtime_sec && mtime_nsec == o.mtime_nsec;
    }
};
bool stat_file_stamp(const std::string& path, FileStamp& out);

enum class RegularReadResult { Ok, Missing, Invalid, Io };
RegularReadResult read_regular_file(const std::filesystem::path& path, std::size_t max_bytes, std::string& out);

// Create a private owner-only directory for a Unix domain socket (POSIX).
// Returns false on platforms without Unix-socket IPC (Windows uses loopback TCP).
bool create_private_socket_dir(std::string& dir_out);

// AF_UNIX on POSIX, 0 on platforms where Unix-socket HTTP listeners are unused.
int unix_socket_address_family();

} // namespace nebula::platform
