// Starting the shared runtime outside the desktop app's package.
//
// Installed from the Microsoft Store, the app is a Windows package: what it and
// everything it starts write to AppData and to the registry goes to a copy only
// the package sees, so a program an agent installs would be missing everywhere
// else. No way of creating a process leaves that; a process the desktop itself
// starts was never in it. So Explorer is asked to start this same program as a
// relay, which starts the runtime and says which process it is.
#include "outside_package.hpp"

#include "command_line.hpp"
#include "platform/process.hpp"

#include <winsock2.h>

#include <windows.h>

#include <exdisp.h>
#include <shldisp.h>
#include <shlobj.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace nebula::platform {
namespace {
namespace fs = std::filesystem;
constexpr const char* kEntry = "--internal-start-outside";
constexpr const char* kWanted = "NUBOLS_START_OUTSIDE";
constexpr DWORD kAnswerLimitMs = 10000;

template <typename T>
struct Com {
    T* it = nullptr;
    Com() = default;
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    ~Com() {
        if (it)
            it->Release();
    }
    T* operator->() const {
        return it;
    }
    void** out() {
        return reinterpret_cast<void**>(&it);
    }
};

struct Text {
    BSTR it;
    explicit Text(const std::wstring& text)
        : it(SysAllocStringLen(text.data(), static_cast<UINT>(text.size()))) {}
    Text(const Text&) = delete;
    Text& operator=(const Text&) = delete;
    ~Text() {
        SysFreeString(it);
    }
};

// The desktop's own ShellExecute: the program starts as Explorer's child.
bool ask_explorer(const std::wstring& program, const std::wstring& arguments) {
    Com<IShellWindows> windows;
    Com<IDispatch> desktop, background, application;
    Com<IServiceProvider> services;
    Com<IShellBrowser> browser;
    Com<IShellView> view;
    Com<IShellFolderViewDual> folder;
    Com<IShellDispatch2> shell;
    VARIANT where{}, none{};
    where.vt = VT_I4;
    where.lVal = CSIDL_DESKTOP;
    long window = 0;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_IShellWindows, windows.out())) ||
        windows->FindWindowSW(&where, &none, SWC_DESKTOP, &window, SWFO_NEEDDISPATCH, &desktop.it) != S_OK || !desktop.it ||
        FAILED(desktop->QueryInterface(IID_IServiceProvider, services.out())) ||
        FAILED(services->QueryService(SID_STopLevelBrowser, IID_IShellBrowser, browser.out())) ||
        FAILED(browser->QueryActiveShellView(&view.it)) ||
        FAILED(view->GetItemObject(SVGIO_BACKGROUND, IID_IDispatch, background.out())) ||
        FAILED(background->QueryInterface(IID_IShellFolderViewDual, folder.out())) ||
        FAILED(folder->get_Application(&application.it)) || FAILED(application->QueryInterface(IID_IShellDispatch2, shell.out())))
        return false;
    const Text file(program), parameters(arguments), verb(L"open");
    VARIANT params{}, directory{}, operation{}, show{};
    params.vt = operation.vt = VT_BSTR;
    params.bstrVal = parameters.it;
    operation.bstrVal = verb.it;
    show.vt = VT_I4;
    show.lVal = SW_HIDE;
    return SUCCEEDED(shell->ShellExecute(file.it, params, directory, operation, show));
}

fs::path wide(const std::string& path) {
    return fs::path(utf8_to_wide(path));
}

// NUL-terminated fields: no path, argument or variable contains one.
void add(std::string& fields, const std::string& value) {
    fields.append(value).push_back('\0');
}

std::vector<std::string> read_fields(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    const std::string all((std::istreambuf_iterator<char>(input)), {});
    std::vector<std::string> fields;
    for (std::size_t start = 0, end; (end = all.find('\0', start)) != std::string::npos; start = end + 1)
        fields.push_back(all.substr(start, end - start));
    return fields;
}

// Seen whole or not at all by the one waiting for it.
bool write_whole(const fs::path& path, const std::string& content) {
    fs::path part = path;
    part += L".part";
    std::ofstream(part, std::ios::binary) << content;
    return MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

// This app's own settings, which a child would inherit and Explorer's has not.
std::vector<std::string> own_variables() {
    std::vector<std::string> own;
    wchar_t* const block = GetEnvironmentStringsW();
    for (const wchar_t* at = block; at && *at; at += wcslen(at) + 1) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, at, -1, nullptr, 0, nullptr, nullptr);
        std::string entry(static_cast<std::size_t>(size > 0 ? size - 1 : 0), '\0');
        WideCharToMultiByte(CP_UTF8, 0, at, -1, entry.data(), size, nullptr, nullptr);
        if (entry.rfind("NUBOLS_", 0) == 0 && entry.rfind(std::string(kWanted) + "=", 0) != 0)
            own.push_back(entry);
    }
    if (block)
        FreeEnvironmentStringsW(block);
    return own;
}

template <typename Done>
bool wait_until(DWORD limit, const Done& done) {
    for (const ULONGLONG end = GetTickCount64() + limit; GetTickCount64() < end; Sleep(10))
        if (done())
            return true;
    return false;
}
} // namespace

bool start_outside_wanted() {
    const char* value = std::getenv(kWanted);
    return value && std::string(value) == "1";
}

void* start_outside(const std::vector<std::string>& argv, const std::string& cwd, const std::string& error_log) {
    std::error_code ec;
    const fs::path order = wide(error_log).parent_path() /
                           (L"start-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    fs::path answer = order;
    answer += L".pid";
    std::string fields;
    add(fields, cwd);
    add(fields, error_log);
    add(fields, std::to_string(argv.size()));
    for (const auto& argument : argv)
        add(fields, argument);
    for (const auto& variable : own_variables())
        add(fields, variable);
    if (!write_whole(order, fields))
        return nullptr;
    const HRESULT ready = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool asked = ask_explorer(utf8_to_wide(executable_path()), utf8_to_wide(kEntry) + L" " + quote_arg(order.wstring()));
    if (SUCCEEDED(ready))
        CoUninitialize();
    HANDLE process = nullptr;
    if (asked && wait_until(kAnswerLimitMs, [&] {
            return fs::exists(answer, ec);
        })) {
        const auto said = read_fields(answer);
        const DWORD pid = said.empty() ? 0 : static_cast<DWORD>(std::strtoul(said[0].c_str(), nullptr, 10));
        if (pid)
            process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    }
    fs::remove(order, ec); // a relay that comes too late finds no order
    fs::remove(answer, ec);
    return process;
}

int start_outside_entry(int argc, char** argv) {
    if (argc != 3 || std::string(argv[1]) != kEntry)
        return -1;
    std::error_code ec;
    const fs::path order = wide(argv[2]);
    const auto fields = read_fields(order);
    if (!fs::remove(order, ec) || fields.size() < 4)
        return 1;
    const std::size_t count = std::strtoul(fields[2].c_str(), nullptr, 10), rest = 3 + count;
    if (!count || rest > fields.size())
        return 1;
    for (std::size_t i = rest; i < fields.size(); ++i) {
        const auto equals = fields[i].find('=');
        SetEnvironmentVariableW(utf8_to_wide(fields[i].substr(0, equals)).c_str(), utf8_to_wide(fields[i].substr(equals + 1)).c_str());
    }
    const auto first = fields.begin() + 3;
    const long long pid = spawn_detached({first, first + static_cast<std::ptrdiff_t>(count)}, fields[0], fields[1]);
    std::string said;
    add(said, std::to_string(pid < 0 ? 0 : pid));
    fs::path answer = order;
    answer += L".pid";
    if (!write_whole(answer, said))
        return 1;
    // While this process holds it, a runtime that ended at once can still be asked how.
    if (!wait_until(kAnswerLimitMs, [&] {
            return !fs::exists(answer, ec);
        }))
        fs::remove(answer, ec);
    return pid < 0 ? 1 : 0;
}

} // namespace nebula::platform
