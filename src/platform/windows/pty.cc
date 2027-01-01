#include "platform/pty.hpp"
#include "platform/fs.hpp"
#include "platform/subprocess.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nebula::platform {
namespace {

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

std::wstring quote_arg(const std::wstring& arg) {
    if (arg.empty())
        return L"\"\"";
    if (arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        return arg;
    std::wstring out = L"\"";
    for (std::size_t i = 0; i < arg.size();) {
        std::size_t backslashes = 0;
        while (i < arg.size() && arg[i] == L'\\') {
            ++backslashes;
            ++i;
        }
        if (i == arg.size()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (arg[i] == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(arg[i]);
        }
        ++i;
    }
    out.push_back(L'"');
    return out;
}

std::wstring build_command_line(const std::vector<std::string>& argv) {
    std::wstring line;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        if (i > 0)
            line.push_back(L' ');
        line += quote_arg(utf8_to_wide(argv[i]));
    }
    return line;
}

std::vector<std::string> interactive_shell_argv(const TerminalLaunchSpec& spec) {
    if (!spec.command.empty()) {
        auto argv = shell_command_argv(spec.command);
        if (!spec.one_shot && !argv.empty() &&
            (argv[0].find("pwsh") != std::string::npos || argv[0].find("powershell") != std::string::npos)) {
            // Keep shell open after the command finishes, matching POSIX behavior.
            argv.insert(argv.begin() + 1, "-NoExit");
        }
        return argv;
    }
    if (const char* override_shell = std::getenv("NUBOLS_SHELL"); override_shell && *override_shell)
        return {override_shell};
    if (executable_on_path("pwsh.exe") || executable_on_path("pwsh"))
        return {"pwsh.exe", "-NoLogo"};
    return {"powershell.exe", "-NoLogo"};
}

// Non-interactive command backend using Win32 Job-Object Subprocess.
class WinCommandBackend final : public TerminalBackend {
public:
    explicit WinCommandBackend(std::unique_ptr<Subprocess> proc)
        : proc_(std::move(proc)) {}

    int run_loop(std::atomic<bool>& stop_requested, const std::function<void(const char*, std::size_t)>& on_bytes) override {
        std::array<char, 4096> buffer{};
        bool stopped = false;
        int code = -1;
        while (true) {
            const int n = proc_->read_stdout(buffer.data(), buffer.size(), 50);
            if (n > 0) {
                on_bytes(buffer.data(), static_cast<std::size_t>(n));
                continue;
            }
            if (stop_requested.load() && !stopped) {
                stopped = true;
                proc_->terminate(200);
            }
            if (proc_->exited(&code))
                break;
            if (n < 0)
                break;
        }
        // Drain any remaining buffered bytes.
        for (;;) {
            const int n = proc_->read_stdout(buffer.data(), buffer.size(), 20);
            if (n <= 0)
                break;
            on_bytes(buffer.data(), static_cast<std::size_t>(n));
        }
        code = proc_->wait();
        return stopped ? 130 : code;
    }

    bool write_input(const std::string&) override {
        return false;
    }
    void resize(unsigned short, unsigned short) override {}
    bool program_in_foreground() const override {
        return false;
    }

private:
    std::unique_ptr<Subprocess> proc_;
};

// Interactive terminal backend using Windows 10+ ConPTY (CreatePseudoConsole).
class WinConPtyBackend final : public TerminalBackend {
public:
    WinConPtyBackend(HPCON hpc, HANDLE in_write, HANDLE out_read, HANDLE process, HANDLE job)
        : hpc_(hpc)
        , in_write_(in_write)
        , out_read_(out_read)
        , process_(process)
        , job_(job) {}

    ~WinConPtyBackend() override {
        if (hpc_)
            ClosePseudoConsole(hpc_);
        if (in_write_ && in_write_ != INVALID_HANDLE_VALUE)
            CloseHandle(in_write_);
        if (out_read_ && out_read_ != INVALID_HANDLE_VALUE)
            CloseHandle(out_read_);
        if (process_ && process_ != INVALID_HANDLE_VALUE)
            CloseHandle(process_);
        if (job_ && job_ != INVALID_HANDLE_VALUE)
            CloseHandle(job_);
    }

    int run_loop(std::atomic<bool>& stop_requested, const std::function<void(const char*, std::size_t)>& on_bytes) override {
        std::array<char, 4096> buffer{};
        bool stopped = false;
        while (true) {
            DWORD avail = 0;
            if (PeekNamedPipe(out_read_, nullptr, 0, nullptr, &avail, nullptr) && avail > 0) {
                DWORD got = 0;
                const DWORD to_read = avail < buffer.size() ? avail : static_cast<DWORD>(buffer.size());
                if (ReadFile(out_read_, buffer.data(), to_read, &got, nullptr) && got > 0) {
                    on_bytes(buffer.data(), static_cast<std::size_t>(got));
                    continue;
                }
            }
            if (WaitForSingleObject(process_, 0) == WAIT_OBJECT_0)
                break;
            if (stop_requested.load() && !stopped) {
                stopped = true;
                if (job_)
                    TerminateJobObject(job_, 130);
                else
                    TerminateProcess(process_, 130);
            }
            Sleep(20);
        }
        // Close pseudo console to flush and unblock any final output bytes.
        {
            std::lock_guard<std::mutex> lock(io_mutex_);
            if (hpc_) {
                ClosePseudoConsole(hpc_);
                hpc_ = nullptr;
            }
        }
        for (int i = 0; i < 10; ++i) {
            DWORD avail = 0;
            if (!PeekNamedPipe(out_read_, nullptr, 0, nullptr, &avail, nullptr) || avail == 0)
                break;
            DWORD got = 0;
            const DWORD to_read = avail < buffer.size() ? avail : static_cast<DWORD>(buffer.size());
            if (!ReadFile(out_read_, buffer.data(), to_read, &got, nullptr) || got == 0)
                break;
            on_bytes(buffer.data(), static_cast<std::size_t>(got));
        }
        DWORD exit_code = 0;
        if (!GetExitCodeProcess(process_, &exit_code))
            return stopped ? 130 : -1;
        return stopped ? 130 : static_cast<int>(exit_code);
    }

    bool write_input(const std::string& bytes) override {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (!in_write_ || in_write_ == INVALID_HANDLE_VALUE)
            return false;
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            DWORD written = 0;
            if (!WriteFile(in_write_, bytes.data() + offset, static_cast<DWORD>(bytes.size() - offset), &written, nullptr) ||
                written == 0)
                return false;
            offset += written;
        }
        return true;
    }

    void resize(unsigned short rows, unsigned short columns) override {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (!hpc_ || rows == 0 || columns == 0)
            return;
        COORD size{static_cast<SHORT>(columns), static_cast<SHORT>(rows)};
        ResizePseudoConsole(hpc_, size);
    }

    bool program_in_foreground() const override {
        return false;
    }

private:
    mutable std::mutex io_mutex_;
    HPCON hpc_ = nullptr;
    HANDLE in_write_ = INVALID_HANDLE_VALUE;
    HANDLE out_read_ = INVALID_HANDLE_VALUE;
    HANDLE process_ = INVALID_HANDLE_VALUE;
    HANDLE job_ = INVALID_HANDLE_VALUE;
};

} // namespace

std::unique_ptr<TerminalBackend> TerminalBackend::start(const TerminalLaunchSpec& spec, std::string* error) {
    // Refused, never run without it.
    if (spec.apply_sandbox && !spec.apply_sandbox(error))
        return nullptr;
    if (!spec.interactive) {
        SubprocessOptions opts;
        opts.argv = shell_command_argv(spec.command);
        opts.cwd = spec.working_directory;
        opts.stdin_null = true;
        opts.stdout_pipe = true;
        opts.merge_stderr_to_stdout = true;
        opts.own_process_tree = true;
        opts.env["PAGER"] = "cat";
        opts.env["GIT_PAGER"] = "cat";
        opts.env["TERM"] = "dumb";
        auto proc = Subprocess::spawn(opts, error);
        if (!proc)
            return nullptr;
        return std::make_unique<WinCommandBackend>(std::move(proc));
    }

    HANDLE pty_in_read = INVALID_HANDLE_VALUE, pty_in_write = INVALID_HANDLE_VALUE;
    HANDLE pty_out_read = INVALID_HANDLE_VALUE, pty_out_write = INVALID_HANDLE_VALUE;
    if (!CreatePipe(&pty_in_read, &pty_in_write, nullptr, 0) || !CreatePipe(&pty_out_read, &pty_out_write, nullptr, 0)) {
        if (pty_in_read != INVALID_HANDLE_VALUE)
            CloseHandle(pty_in_read);
        if (pty_in_write != INVALID_HANDLE_VALUE)
            CloseHandle(pty_in_write);
        if (pty_out_read != INVALID_HANDLE_VALUE)
            CloseHandle(pty_out_read);
        if (pty_out_write != INVALID_HANDLE_VALUE)
            CloseHandle(pty_out_write);
        if (error)
            *error = "cannot create console pipes";
        return nullptr;
    }

    COORD size{static_cast<SHORT>(spec.columns ? spec.columns : 160), static_cast<SHORT>(spec.rows ? spec.rows : 40)};
    HPCON hpc = nullptr;
    if (FAILED(CreatePseudoConsole(size, pty_in_read, pty_out_write, 0, &hpc))) {
        CloseHandle(pty_in_read);
        CloseHandle(pty_in_write);
        CloseHandle(pty_out_read);
        CloseHandle(pty_out_write);
        if (error)
            *error = "cannot create pseudo console";
        return nullptr;
    }
    // ConPTY duplicated these ends internally.
    CloseHandle(pty_in_read);
    CloseHandle(pty_out_write);

    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
    std::vector<char> attr_buf(attr_size);
    auto* attr_list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
    if (!InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attr_list, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof(hpc), nullptr, nullptr)) {
        ClosePseudoConsole(hpc);
        CloseHandle(pty_in_write);
        CloseHandle(pty_out_read);
        if (error)
            *error = "cannot configure pseudo console attributes";
        return nullptr;
    }

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    // Without this, a program started by a runtime whose own output goes to a log
    // inherits that log, and the terminal stays empty.
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.lpAttributeList = attr_list;

    std::wstring cmdline = build_command_line(interactive_shell_argv(spec));
    std::wstring cwd_w = spec.working_directory.empty() ? L"" : utf8_to_wide(spec.working_directory);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, FALSE, EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED,
                                   nullptr, cwd_w.empty() ? nullptr : cwd_w.c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attr_list);
    if (!ok) {
        ClosePseudoConsole(hpc);
        CloseHandle(pty_in_write);
        CloseHandle(pty_out_read);
        if (error)
            *error = "cannot start interactive shell";
        return nullptr;
    }

    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
        AssignProcessToJobObject(job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    return std::make_unique<WinConPtyBackend>(hpc, pty_in_write, pty_out_read, pi.hProcess, job);
}

} // namespace nebula::platform
