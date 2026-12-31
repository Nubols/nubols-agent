#include "platform/fs.hpp"
#include "platform/process.hpp"

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sstream>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#ifdef __linux__
#    include <sys/vfs.h>
#endif

namespace fs = std::filesystem;

namespace nebula::platform {
namespace {

std::atomic<unsigned long> g_tmp_counter{0};

// A Windows disk inside WSL, which programs on Windows use at the same time.
bool on_windows_disk(const fs::path& directory) {
#ifdef __linux__
    struct statfs info {};
    return statfs(directory.c_str(), &info) == 0 && static_cast<unsigned long>(info.f_type) == 0x01021997UL; // 9p
#else
    static_cast<void>(directory);
    return false;
#endif
}

bool write_all(int fd, const char* ptr, std::size_t left) {
    while (left > 0) {
        const ssize_t n = write(fd, ptr, left);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        ptr += n;
        left -= static_cast<std::size_t>(n);
    }
    return true;
}

void fsync_parent_dir(const fs::path& target) {
    const fs::path parent = target.parent_path().empty() ? fs::path(".") : target.parent_path();
    const int dfd = open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return;
    fsync(dfd);
    close(dfd);
}

} // namespace

HostInfo host_info() {
    utsname info{};
    if (uname(&info) == 0)
        return {info.sysname, info.machine};
    return {"unknown", "unknown"};
}

std::string home_dir() {
    const char* home = std::getenv("HOME");
    return home && *home ? home : "";
}

fs::path config_dir() {
    const std::string home = home_dir();
    if (home.empty() || !fs::path(home).is_absolute())
        return {};
    return fs::path(home) / ".config/nubols";
}

bool create_new_file(const fs::path& path, const char* data, std::size_t size, int permissions) {
    std::error_code ec;
    if (!path.parent_path().empty())
        fs::create_directories(path.parent_path(), ec);
    const mode_t mode = permissions >= 0 ? static_cast<mode_t>(permissions & 0777) : 0600;
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    if (fd < 0)
        return false;
    const bool ok = write_all(fd, data, size);
    const bool closed = close(fd) == 0;
    if (!ok || !closed) {
        fs::remove(path, ec);
        return false;
    }
    return true;
}

struct ExclusiveFileLock::Impl {
    int fd = -1;
    ~Impl() {
        if (fd >= 0)
            close(fd);
    }
};

ExclusiveFileLock::ExclusiveFileLock(const std::string& target, std::chrono::milliseconds timeout,
                                     const std::function<bool()>& stopped)
    : impl_(std::make_unique<Impl>()) {
    if (stopped && stopped())
        return;
    const auto absolute = fs::absolute(target).lexically_normal();
    fs::create_directories(absolute.parent_path());
    const auto path = fs::weakly_canonical(absolute.parent_path()) / (absolute.filename().string() + ".lock");
    // Windows keeps its own kind of locks: there, whoever has the file open owns
    // it, so waiting for it means closing it again.
    const bool shared_with_windows = on_windows_disk(path.parent_path());
    const auto release = [&] {
        if (impl_->fd >= 0)
            close(impl_->fd);
        impl_->fd = -1;
    };
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        if (stopped && stopped()) {
            release();
            return;
        }
        if (impl_->fd < 0) {
            impl_->fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
            const int error = errno;
            struct stat info {};
            if (impl_->fd < 0 && !(shared_with_windows && (error == EACCES || error == EBUSY || error == ENOENT)))
                throw std::system_error(error, std::generic_category(), "open persistence lock");
            const int inspected = impl_->fd < 0 ? 0 : fstat(impl_->fd, &info);
            if (impl_->fd >= 0 && (inspected != 0 || !S_ISREG(info.st_mode))) {
                const int problem = inspected != 0 ? errno : EINVAL;
                release();
                throw std::system_error(problem, std::generic_category(), "invalid persistence lock");
            }
        }
        if (impl_->fd >= 0 && flock(impl_->fd, LOCK_EX | LOCK_NB) == 0) {
            if (stopped && stopped())
                release();
            return;
        }
        if (impl_->fd >= 0) {
            const int error = errno;
            if (error == EINTR)
                continue;
            if (error != EWOULDBLOCK && error != EAGAIN) {
                release();
                throw std::system_error(error, std::generic_category(), "acquire persistence lock");
            }
            if (shared_with_windows)
                release();
        }
        if (timeout.count() >= 0 && std::chrono::steady_clock::now() >= deadline) {
            release();
            throw std::system_error(ETIMEDOUT, std::generic_category(), "persistence lock timeout");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

ExclusiveFileLock::~ExclusiveFileLock() = default;

bool ExclusiveFileLock::owns_lock() const {
    return impl_ && impl_->fd >= 0;
}

bool atomic_write_file(const std::string& path,
                       const std::function<bool(const std::function<bool(const char*, std::size_t)>&)>& writer, int permissions,
                       const std::function<void()>& before_rename) {
    const fs::path target(path);
    std::error_code ec;
    if (!target.parent_path().empty())
        fs::create_directories(target.parent_path(), ec);

    const std::string tmp = path + ".tmp." + std::to_string(process_id()) + "." + std::to_string(++g_tmp_counter);
    const mode_t mode = permissions >= 0 ? static_cast<mode_t>(permissions & 0777) : 0600;
    const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0)
        return false;

    bool ok = false;
    try {
        ok = writer([fd](const char* data, std::size_t size) {
            return write_all(fd, data, size);
        });
    } catch (...) {
        close(fd);
        fs::remove(tmp, ec);
        throw;
    }
    if (ok && fsync(fd) != 0)
        ok = false;
    if (close(fd) != 0)
        ok = false;
    if (!ok) {
        fs::remove(tmp, ec);
        return false;
    }

    if (before_rename)
        before_rename();

    fs::rename(tmp, path, ec);
    // A program on Windows that reads the file is in the way for a moment.
    if (ec && on_windows_disk(fs::absolute(target).parent_path()))
        for (int i = 0; ec && i < 200; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            fs::rename(tmp, path, ec);
        }
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    fsync_parent_dir(target);
    return true;
}

bool rewrite_file_end(const std::string& path, std::uint64_t offset,
                      const std::function<bool(const std::function<bool(const char*, std::size_t)>&)>& writer) {
    const int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    const auto position = static_cast<off_t>(offset);
    bool ok = ftruncate(fd, position) == 0 && lseek(fd, position, SEEK_SET) == position;
    try {
        ok = ok && writer([fd](const char* data, std::size_t size) {
                 return write_all(fd, data, size);
             });
    } catch (...) {
        close(fd);
        throw;
    }
    if (ok && fsync(fd) != 0)
        ok = false;
    if (close(fd) != 0)
        ok = false;
    return ok;
}

bool restrict_file_permissions(const fs::path& path) {
    return chmod(path.c_str(), 0600) == 0;
}

bool restrict_dir_permissions(const fs::path& path) {
    return chmod(path.c_str(), 0700) == 0;
}

bool executable_on_path(const std::string& program) {
    const char* raw = std::getenv("PATH");
    if (!raw || !*raw || program.empty())
        return false;
    const std::string path(raw);
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = path.find(':', start);
        const std::string dir = path.substr(start, end == std::string::npos ? std::string::npos : end - start);
        if (!dir.empty() && access((fs::path(dir) / program).c_str(), X_OK) == 0)
            return true;
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return false;
}

std::string find_command(const std::string& name, bool own_only) {
    if (name.empty() || name.find('/') != std::string::npos)
        return name;
    std::istringstream path(std::getenv("PATH") ? std::getenv("PATH") : "");
    for (std::string dir; std::getline(path, dir, ':');) {
        const std::string file = dir + "/" + name;
        struct stat info {};
        if (dir.empty() || (own_only && dir.rfind("/mnt/", 0) == 0))
            continue;
        if (stat(file.c_str(), &info) == 0 && S_ISREG(info.st_mode) && access(file.c_str(), X_OK) == 0)
            return file;
    }
    return "";
}

std::string find_program(const std::string& name) {
    const auto usable = [](const fs::path& path) {
        std::error_code error;
        return fs::is_regular_file(path, error);
    };
    std::istringstream path(std::getenv("PATH") ? std::getenv("PATH") : "");
    std::string dir;
    while (std::getline(path, dir, ':'))
        if (!dir.empty() && usable(fs::path(dir) / name))
            return (fs::path(dir) / name).string();
    const fs::path local = fs::path(home_dir()) / ".local/bin" / name;
    return usable(local) ? local.string() : "";
}

bool stat_file_stamp(const std::string& path, FileStamp& out) {
    struct stat info {};
    if (stat(path.c_str(), &info) != 0)
        return false;
#if defined(__APPLE__)
    const std::int64_t sec = static_cast<std::int64_t>(info.st_mtimespec.tv_sec);
    const std::int64_t nsec = static_cast<std::int64_t>(info.st_mtimespec.tv_nsec);
#else
    const std::int64_t sec = static_cast<std::int64_t>(info.st_mtim.tv_sec);
    const std::int64_t nsec = static_cast<std::int64_t>(info.st_mtim.tv_nsec);
#endif
    out = {static_cast<std::uint64_t>(info.st_dev), static_cast<std::uint64_t>(info.st_ino), static_cast<std::uint64_t>(info.st_size),
           sec, nsec};
    return true;
}

RegularReadResult read_regular_file(const fs::path& path, std::size_t max_bytes, std::string& out) {
    out.clear();
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return errno == ENOENT ? RegularReadResult::Missing : RegularReadResult::Io;
    struct stat info {};
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0 || static_cast<std::size_t>(info.st_size) > max_bytes) {
        close(fd);
        return RegularReadResult::Invalid;
    }
    char buffer[8192];
    for (;;) {
        const ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0 || out.size() + static_cast<std::size_t>(count) > max_bytes) {
            close(fd);
            return RegularReadResult::Io;
        }
        if (count == 0)
            break;
        out.append(buffer, static_cast<std::size_t>(count));
    }
    close(fd);
    return RegularReadResult::Ok;
}

bool create_private_socket_dir(std::string& dir_out) {
    std::string tmpl = "/tmp/nubols-XXXXXX";
    if (!mkdtemp(tmpl.data()))
        return false;
    dir_out = std::move(tmpl);
    return true;
}

int unix_socket_address_family() {
    return AF_UNIX;
}

} // namespace nebula::platform
