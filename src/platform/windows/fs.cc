#include "platform/fs.hpp"
#include "platform/process.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <atomic>
#include <cstdlib>
#include <sstream>
#include <system_error>
#include <thread>

namespace fs = std::filesystem;

namespace nebula::platform {
namespace {

std::atomic<unsigned long> g_tmp_counter{0};

std::wstring utf8_to_wide(const std::string& input) {
    if (input.empty())
        return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0);
    if (needed <= 0)
        return {};
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), out.data(), needed);
    return out;
}

bool write_all_handle(HANDLE handle, const char* ptr, std::size_t left) {
    while (left > 0) {
        const DWORD chunk = left > 0x7fffffffULL ? 0x7fffffffUL : static_cast<DWORD>(left);
        DWORD written = 0;
        if (!WriteFile(handle, ptr, chunk, &written, nullptr) || written == 0)
            return false;
        ptr += written;
        left -= written;
    }
    return true;
}

} // namespace

HostInfo host_info() {
    SYSTEM_INFO sys{};
    GetNativeSystemInfo(&sys);
    const char* arch = "unknown";
    switch (sys.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64:
        arch = "x86_64";
        break;
    case PROCESSOR_ARCHITECTURE_ARM64:
        arch = "arm64";
        break;
    case PROCESSOR_ARCHITECTURE_INTEL:
        arch = "x86";
        break;
    default:
        break;
    }
    return {"Windows", arch};
}

std::string home_dir() {
    if (const char* profile = std::getenv("USERPROFILE"); profile && *profile)
        return profile;
    const char* drive = std::getenv("HOMEDRIVE");
    const char* path = std::getenv("HOMEPATH");
    if (drive && *drive && path && *path)
        return std::string(drive) + path;
    if (const char* home = std::getenv("HOME"); home && *home)
        return home;
    return "";
}

fs::path config_dir() {
    if (const char* appdata = std::getenv("APPDATA"); appdata && *appdata)
        return fs::path(appdata) / "nubols";
    const std::string home = home_dir();
    if (home.empty())
        return {};
    return fs::path(home) / ".config/nubols";
}

bool create_new_file(const fs::path& path, const char* data, std::size_t size, int /*permissions*/) {
    std::error_code ec;
    if (!path.parent_path().empty())
        fs::create_directories(path.parent_path(), ec);
    const std::wstring wpath = utf8_to_wide(path.string());
    const HANDLE handle = CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    const bool ok = write_all_handle(handle, data, size);
    const bool closed = CloseHandle(handle) != 0;
    if (!ok || !closed) {
        fs::remove(path, ec);
        return false;
    }
    return true;
}

struct ExclusiveFileLock::Impl {
    HANDLE handle = INVALID_HANDLE_VALUE;
    ~Impl() {
        if (handle != INVALID_HANDLE_VALUE)
            CloseHandle(handle);
    }
};

ExclusiveFileLock::ExclusiveFileLock(const std::string& target, std::chrono::milliseconds timeout,
                                     const std::function<bool()>& stopped)
    : impl_(std::make_unique<Impl>()) {
    if (stopped && stopped())
        return;
    const auto absolute = fs::absolute(target).lexically_normal();
    fs::create_directories(absolute.parent_path());
    const auto path = (fs::weakly_canonical(absolute.parent_path()) / (absolute.filename().string() + ".lock")).string();
    const std::wstring wpath = utf8_to_wide(path);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        if (stopped && stopped())
            return;
        // Shared with nobody: whoever has the file open owns the lock. Unlike
        // LockFileEx, a runtime in WSL that uses this folder respects it too.
        impl_->handle =
            CreateFileW(wpath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (impl_->handle != INVALID_HANDLE_VALUE) {
            if (stopped && stopped()) {
                CloseHandle(impl_->handle);
                impl_->handle = INVALID_HANDLE_VALUE;
            }
            return;
        }
        if (const DWORD error = GetLastError(); error != ERROR_SHARING_VIOLATION)
            throw std::system_error(static_cast<int>(error), std::system_category(), "open persistence lock");
        if (timeout.count() >= 0 && std::chrono::steady_clock::now() >= deadline)
            throw std::system_error(ETIMEDOUT, std::generic_category(), "persistence lock timeout");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}

ExclusiveFileLock::~ExclusiveFileLock() = default;

bool ExclusiveFileLock::owns_lock() const {
    return impl_ && impl_->handle != INVALID_HANDLE_VALUE;
}

bool atomic_write_file(const std::string& path,
                       const std::function<bool(const std::function<bool(const char*, std::size_t)>&)>& writer, int /*permissions*/,
                       const std::function<void()>& before_rename) {
    const fs::path target(path);
    std::error_code ec;
    if (!target.parent_path().empty())
        fs::create_directories(target.parent_path(), ec);

    const std::string tmp = path + ".tmp." + std::to_string(process_id()) + "." + std::to_string(++g_tmp_counter);
    const std::wstring wtmp = utf8_to_wide(tmp);
    const std::wstring wdst = utf8_to_wide(path);
    const HANDLE handle = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;

    bool ok = false;
    try {
        ok = writer([handle](const char* data, std::size_t size) {
            return write_all_handle(handle, data, size);
        });
    } catch (...) {
        CloseHandle(handle);
        fs::remove(tmp, ec);
        throw;
    }
    if (ok && !FlushFileBuffers(handle))
        ok = false;
    if (!CloseHandle(handle))
        ok = false;
    if (!ok) {
        fs::remove(tmp, ec);
        return false;
    }

    if (before_rename)
        before_rename();

    // Another program that reads the file is in the way for a moment.
    bool moved = false;
    for (int i = 0; !moved && i < 200; ++i) {
        moved = MoveFileExW(wtmp.c_str(), wdst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
        const DWORD error = moved ? 0 : GetLastError();
        if (!moved && error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED)
            break;
        if (!moved)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!moved) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool rewrite_file_end(const std::string& path, std::uint64_t offset,
                      const std::function<bool(const std::function<bool(const char*, std::size_t)>&)>& writer) {
    const HANDLE handle = CreateFileW(utf8_to_wide(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    bool ok = SetFilePointerEx(handle, position, nullptr, FILE_BEGIN) && SetEndOfFile(handle);
    try {
        ok = ok && writer([handle](const char* data, std::size_t size) {
                 return write_all_handle(handle, data, size);
             });
    } catch (...) {
        CloseHandle(handle);
        throw;
    }
    if (ok && !FlushFileBuffers(handle))
        ok = false;
    if (!CloseHandle(handle))
        ok = false;
    return ok;
}

bool restrict_file_permissions(const fs::path& /*path*/) {
    // Windows user profile folders inherit per-user ACLs by default.
    return true;
}

bool restrict_dir_permissions(const fs::path& /*path*/) {
    return true;
}

bool executable_on_path(const std::string& program) {
    if (program.empty())
        return false;
    const std::wstring wprog = utf8_to_wide(program);
    wchar_t found[MAX_PATH];
    if (SearchPathW(nullptr, wprog.c_str(), L".exe", MAX_PATH, found, nullptr) > 0)
        return true;
    return SearchPathW(nullptr, wprog.c_str(), nullptr, MAX_PATH, found, nullptr) > 0;
}

std::string find_command(const std::string& name, bool /*own_only*/) {
    if (name.empty() || name.find_first_of("/\\") != std::string::npos)
        return name;
    std::istringstream path(std::getenv("PATH") ? std::getenv("PATH") : "");
    std::error_code error;
    for (std::string dir; std::getline(path, dir, ';');)
        // npx and many others are .cmd files.
        for (const char* ending : {"", ".exe", ".com", ".cmd", ".bat"}) {
            const fs::path file = fs::path(dir) / (name + ending);
            if (!dir.empty() && (*ending || fs::path(name).has_extension()) && fs::is_regular_file(file, error))
                return file.string();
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
    while (std::getline(path, dir, ';'))
        if (!dir.empty() && usable(fs::path(dir) / (name + ".exe")))
            return (fs::path(dir) / (name + ".exe")).string();
    const fs::path local = fs::path(home_dir()) / ".local/bin" / (name + ".exe");
    if (usable(local))
        return local.string();
    // Some installers, such as Antigravity's, use a folder of their own. PATH
    // has it only in programs started after the installation.
    const char* data = std::getenv("LOCALAPPDATA");
    const fs::path own = data && *data ? fs::path(data) / name / "bin" / (name + ".exe") : fs::path();
    return !own.empty() && usable(own) ? own.string() : "";
}

bool stat_file_stamp(const std::string& path, FileStamp& out) {
    const std::wstring wpath = utf8_to_wide(path);
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(wpath.c_str(), GetFileExInfoStandard, &data))
        return false;
    const std::uint64_t size = (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    const std::uint64_t ft =
        (static_cast<std::uint64_t>(data.ftLastWriteTime.dwHighDateTime) << 32) | data.ftLastWriteTime.dwLowDateTime;
    // FILETIME is 100-ns intervals since 1601-01-01.
    out = {0, 0, size, static_cast<std::int64_t>(ft / 10000000ULL), static_cast<std::int64_t>((ft % 10000000ULL) * 100ULL)};
    return true;
}

RegularReadResult read_regular_file(const fs::path& path, std::size_t max_bytes, std::string& out) {
    out.clear();
    const std::wstring wpath = utf8_to_wide(path.string());
    const DWORD attrs = GetFileAttributesW(wpath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        const DWORD err = GetLastError();
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) ? RegularReadResult::Missing : RegularReadResult::Io;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        return RegularReadResult::Invalid;
    const HANDLE h = CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return RegularReadResult::Io;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || size.QuadPart < 0 || static_cast<std::size_t>(size.QuadPart) > max_bytes) {
        CloseHandle(h);
        return RegularReadResult::Invalid;
    }
    char buffer[8192];
    for (;;) {
        DWORD got = 0;
        if (!ReadFile(h, buffer, sizeof(buffer), &got, nullptr)) {
            CloseHandle(h);
            return RegularReadResult::Io;
        }
        if (got == 0)
            break;
        if (out.size() + got > max_bytes) {
            CloseHandle(h);
            return RegularReadResult::Io;
        }
        out.append(buffer, got);
    }
    CloseHandle(h);
    return RegularReadResult::Ok;
}

bool create_private_socket_dir(std::string& /*dir_out*/) {
    return false;
}

int unix_socket_address_family() {
    return 0;
}

} // namespace nebula::platform
