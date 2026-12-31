#include "platform/process.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
// winsock2.h before windows.h, and that before shellapi.h, which depends on it.
#include <winsock2.h>

#include <windows.h>

#include <shellapi.h>

#include "command_line.hpp"
#include "outside_package.hpp"

#include <csignal>
#include <ctime>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace nebula::platform {

namespace {
// Processes started here, to read how they ended.
std::mutex g_detached_mutex;
std::map<DWORD, HANDLE> g_detached;
} // namespace

long long spawn_detached(const std::vector<std::string>& argv, const std::string& cwd, const std::string& error_log) {
    if (argv.empty())
        return -1;
    // Where that fails, such as with no desktop running, one inside still works.
    if (const HANDLE outside = start_outside_wanted() ? start_outside(argv, cwd, error_log) : nullptr) {
        const DWORD pid = GetProcessId(outside);
        std::lock_guard<std::mutex> lock(g_detached_mutex);
        g_detached[pid] = outside;
        return static_cast<long long>(pid);
    }
    SECURITY_ATTRIBUTES inherited{};
    inherited.nLength = sizeof(inherited);
    inherited.bInheritHandle = TRUE;
    constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    const HANDLE none =
        CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, share, &inherited, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (none == INVALID_HANDLE_VALUE)
        return -1;
    const HANDLE errors = CreateFileW(utf8_to_wide(error_log).c_str(), FILE_APPEND_DATA | SYNCHRONIZE, share, &inherited, OPEN_ALWAYS,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);

    // Only these two reach the new process: with another of this one's pipes
    // open in it, whoever reads that pipe would never see it end.
    HANDLE passed[] = {none, errors};
    const SIZE_T count = errors == INVALID_HANDLE_VALUE ? 1 : 2;
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<unsigned char> storage(size);
    const auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    PROCESS_INFORMATION started{};
    BOOL created = FALSE;
    if (InitializeProcThreadAttributeList(attributes, 1, 0, &size)) {
        if (UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, passed, count * sizeof(HANDLE), nullptr,
                                      nullptr)) {
            STARTUPINFOEXW info{};
            info.StartupInfo.cb = sizeof(info);
            info.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            info.StartupInfo.hStdInput = none;
            info.StartupInfo.hStdOutput = none;
            info.StartupInfo.hStdError = count == 2 ? errors : none;
            info.lpAttributeList = attributes;
            const std::wstring program = utf8_to_wide(argv[0]);
            const std::wstring directory = utf8_to_wide(cwd);
            // A console of its own without a window: Ctrl+C in this one does not
            // reach it, and the commands it runs open no windows either.
            constexpr DWORD flags =
                CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
            // Out of a job that would end it with whoever started it, where that is allowed.
            for (const DWORD job : {static_cast<DWORD>(CREATE_BREAKAWAY_FROM_JOB), DWORD{0}}) {
                std::wstring command = build_command_line(argv);
                created = CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE, flags | job, nullptr,
                                         directory.empty() ? nullptr : directory.c_str(), &info.StartupInfo, &started);
                if (created || GetLastError() != ERROR_ACCESS_DENIED)
                    break;
            }
        }
        DeleteProcThreadAttributeList(attributes);
    }
    CloseHandle(none);
    if (errors != INVALID_HANDLE_VALUE)
        CloseHandle(errors);
    if (!created)
        return -1;
    CloseHandle(started.hThread);
    std::lock_guard<std::mutex> lock(g_detached_mutex);
    g_detached[started.dwProcessId] = started.hProcess;
    return static_cast<long long>(started.dwProcessId);
}

int detached_exit_status(long long pid) {
    std::lock_guard<std::mutex> lock(g_detached_mutex);
    const auto found = g_detached.find(static_cast<DWORD>(pid));
    if (found == g_detached.end())
        return 128;
    if (WaitForSingleObject(found->second, 0) != WAIT_OBJECT_0)
        return -1;
    DWORD status = 128;
    GetExitCodeProcess(found->second, &status);
    CloseHandle(found->second);
    g_detached.erase(found);
    // A crash ends with a code above INT_MAX, which would read as still running.
    return status > 255 ? 128 : static_cast<int>(status);
}

long long hold_loopback_request(int port, const std::string& request) {
    static const bool ready = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    if (!ready)
        return -1;
    const SOCKET held = WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (held == INVALID_SOCKET)
        return -1;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<u_short>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool sent = connect(held, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    for (std::size_t done = 0; sent && done < request.size();) {
        const int count = send(held, request.data() + done, static_cast<int>(request.size() - done), 0);
        sent = count > 0;
        done += sent ? static_cast<std::size_t>(count) : 0;
    }
    if (!sent) {
        closesocket(held);
        return -1;
    }
    return static_cast<long long>(held);
}

void release_held_request(long long handle) {
    if (handle >= 0)
        closesocket(static_cast<SOCKET>(handle));
}

bool shares_local_runtime() {
    return true;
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

std::vector<std::string> wsl_distributions() {
    // Where wsl.exe keeps them.
    static constexpr wchar_t kRoot[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss";
    const auto value = [](const std::wstring& key, const wchar_t* name) {
        wchar_t text[512];
        DWORD size = sizeof text;
        return RegGetValueW(HKEY_CURRENT_USER, key.c_str(), name, RRF_RT_REG_SZ, nullptr, text, &size) == ERROR_SUCCESS
                   ? std::wstring(text)
                   : std::wstring();
    };
    HKEY root = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRoot, 0, KEY_READ, &root) != ERROR_SUCCESS)
        return {};
    const std::wstring first = value(kRoot, L"DefaultDistribution");
    std::vector<std::string> names;
    wchar_t id[256];
    DWORD size = 256;
    for (DWORD index = 0; RegEnumKeyExW(root, index, id, &size, nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS; ++index) {
        const std::string name = wide_to_utf8(value(std::wstring(kRoot) + L"\\" + id, L"DistributionName"));
        if (!name.empty())
            names.insert(id == first ? names.begin() : names.end(), name);
        size = 256;
    }
    RegCloseKey(root);
    return names;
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
