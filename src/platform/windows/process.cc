#include "platform/process.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
// windows.h first: shellapi.h depends on it.
#include <windows.h>

#include <shellapi.h>

#include <csignal>
#include <ctime>
#include <string>
#include <vector>

namespace nebula::platform {

// Not yet on Windows: terminals there keep a runtime of their own.
long long spawn_detached(const std::vector<std::string>&, const std::string&, const std::string&) {
    return -1;
}

long long hold_loopback_request(int, const std::string&) {
    return -1;
}

void release_held_request(long long) {}

bool shares_local_runtime() {
    return false;
}

int detached_exit_status(long long) {
    return 128;
}

namespace {

std::string wide_to_utf8(const std::wstring& input) {
    if (input.empty())
        return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, input.data(), static_cast<int>(input.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

} // namespace

const char* os_name() {
    return "windows";
}

long long process_id() {
    return static_cast<long long>(GetCurrentProcessId());
}

std::tm utc_time(std::time_t time) {
    std::tm out{};
    gmtime_s(&out, &time);
    return out;
}

std::tm local_time(std::time_t time) {
    std::tm out{};
    localtime_s(&out, &time);
    return out;
}

std::string executable_path() {
    std::vector<wchar_t> buffer(512, L'\0');
    while (buffer.size() <= 32768) {
        const DWORD len = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
        if (len == 0)
            return {};
        if (len < buffer.size() - 1)
            return wide_to_utf8(std::wstring(buffer.data(), len));
        buffer.resize(buffer.size() * 2, L'\0');
    }
    return {};
}

// POSIX fork/pipe helpers below are unused once callers migrate to
// include/platform/subprocess.hpp (Phase 3); kept as safe no-op stubs so
// Phase 1 Windows platform objects compile and link cleanly.
int pipe_cloexec(int[2], int) {
    return -1;
}

ssize_t write_no_sigpipe(int, const void*, size_t) {
    return -1;
}

bool own_descendants() {
    return false;
}

void prepare_command_shell() {}

void track_command(pid_t) {}

void signal_command_tree(pid_t, int) {}

void close_descriptors_except(int, int) {}

const char* reexec_path() {
    return nullptr;
}

void install_stop_signals(void (*handler)(int)) {
    std::signal(SIGINT, handler);
    std::signal(SIGTERM, handler);
}

bool write_owner_message(int /*owner*/, const std::string& data) {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hOut || hOut == INVALID_HANDLE_VALUE)
        return false;
    std::size_t written = 0;
    while (written < data.size()) {
        DWORD chunk = 0;
        if (!WriteFile(hOut, data.data() + written, static_cast<DWORD>(data.size() - written), &chunk, nullptr) || chunk == 0)
            return false;
        written += chunk;
    }
    return true;
}

OwnerLinkEvent wait_for_owner(int /*owner*/, const std::atomic<bool>& stop) {
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    if (!hIn || hIn == INVALID_HANDLE_VALUE)
        return OwnerLinkEvent::Died;
    while (!stop.load()) {
        DWORD avail = 0;
        if (!PeekNamedPipe(hIn, nullptr, 0, nullptr, &avail, nullptr))
            return OwnerLinkEvent::Died;
        if (avail > 0) {
            char goodbye = 0;
            DWORD got = 0;
            if (ReadFile(hIn, &goodbye, 1, &got, nullptr) && got == 1)
                return OwnerLinkEvent::Goodbye;
            return OwnerLinkEvent::Died;
        }
        Sleep(50);
    }
    return OwnerLinkEvent::Interrupted;
}

bool open_url(const std::string& url) {
    if (url.empty())
        return false;
    const int needed = MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), nullptr, 0);
    if (needed <= 0)
        return false;
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()), wide.data(), needed);
    const auto rc = reinterpret_cast<std::intptr_t>(ShellExecuteW(nullptr, L"open", wide.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    return rc > 32;
}

} // namespace nebula::platform
