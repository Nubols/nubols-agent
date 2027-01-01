#include "platform/subprocess.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "command_line.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace nebula::platform {
namespace {

// This process' environment with some variables set or left out. Windows
// ignores the case of their names.
std::wstring environment_block(const std::map<std::string, std::string>& set, const std::vector<std::string>& unset) {
    std::vector<std::wstring> replaced;
    for (const auto& [name, value] : set)
        replaced.push_back(utf8_to_wide(name));
    for (const auto& name : unset)
        replaced.push_back(utf8_to_wide(name));
    std::wstring block;
    if (wchar_t* current = GetEnvironmentStringsW()) {
        for (const wchar_t* entry = current; *entry; entry += wcslen(entry) + 1) {
            const std::wstring text(entry);
            const std::wstring name = text.substr(0, text.find(L'=', 1));
            if (std::none_of(replaced.begin(), replaced.end(), [&](const std::wstring& other) {
                    return _wcsicmp(name.c_str(), other.c_str()) == 0;
                }))
                block.append(text).push_back(L'\0');
        }
        FreeEnvironmentStringsW(current);
    }
    for (const auto& [name, value] : set)
        block.append(utf8_to_wide(name) + L"=" + utf8_to_wide(value)).push_back(L'\0');
    block.push_back(L'\0');
    return block;
}

int read_pipe_timeout(HANDLE& pipe, char* buf, std::size_t max_bytes, int timeout_ms) {
    if (pipe == INVALID_HANDLE_VALUE || !buf || max_bytes == 0)
        return -1;
    const bool infinite = timeout_ms < 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(infinite ? 0 : timeout_ms);
    while (true) {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr)) {
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
            return -1;
        }
        if (available > 0) {
            const DWORD want = available < max_bytes ? available : static_cast<DWORD>(max_bytes);
            DWORD got = 0;
            if (!ReadFile(pipe, buf, want, &got, nullptr) || got == 0) {
                CloseHandle(pipe);
                pipe = INVALID_HANDLE_VALUE;
                return -1;
            }
            return static_cast<int>(got);
        }
        if (!infinite && std::chrono::steady_clock::now() >= deadline)
            return 0;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

} // namespace

struct Subprocess::Impl {
    HANDLE process = INVALID_HANDLE_VALUE;
    HANDLE job = nullptr;
    DWORD pid = 0;
    HANDLE stdin_write = INVALID_HANDLE_VALUE;
    HANDLE stdout_read = INVALID_HANDLE_VALUE;
    HANDLE stderr_read = INVALID_HANDLE_VALUE;
    bool reaped = false;
    int exit_code = -1;

    ~Impl() {
        if (stdin_write != INVALID_HANDLE_VALUE)
            CloseHandle(stdin_write);
        if (stdout_read != INVALID_HANDLE_VALUE)
            CloseHandle(stdout_read);
        if (stderr_read != INVALID_HANDLE_VALUE)
            CloseHandle(stderr_read);
        if (job) {
            if (!reaped)
                TerminateJobObject(job, 1);
            CloseHandle(job);
        } else if (process != INVALID_HANDLE_VALUE && !reaped) {
            TerminateProcess(process, 1);
        }
        if (process != INVALID_HANDLE_VALUE) {
            WaitForSingleObject(process, 1000);
            CloseHandle(process);
        }
    }
};

Subprocess::Subprocess(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

Subprocess::~Subprocess() = default;

std::unique_ptr<Subprocess> Subprocess::spawn(const SubprocessOptions& options, std::string* error) {
    if (options.argv.empty()) {
        if (error)
            *error = "empty command";
        return nullptr;
    }
    // Refused, never run without it.
    if (options.apply_sandbox && !options.apply_sandbox(error))
        return nullptr;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE in_r = INVALID_HANDLE_VALUE, in_w = INVALID_HANDLE_VALUE;
    HANDLE out_r = INVALID_HANDLE_VALUE, out_w = INVALID_HANDLE_VALUE;
    HANDLE err_r = INVALID_HANDLE_VALUE, err_w = INVALID_HANDLE_VALUE;
    HANDLE null_in = INVALID_HANDLE_VALUE, null_err = INVALID_HANDLE_VALUE;

    auto close_all = [&] {
        for (HANDLE h : {in_r, in_w, out_r, out_w, err_r, err_w, null_in, null_err})
            if (h != INVALID_HANDLE_VALUE)
                CloseHandle(h);
    };

    if (options.stdin_pipe) {
        if (!CreatePipe(&in_r, &in_w, &sa, 0) || !SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0)) {
            close_all();
            return nullptr;
        }
    } else if (options.stdin_null) {
        null_in =
            CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    if (options.stdout_pipe) {
        if (!CreatePipe(&out_r, &out_w, &sa, 0) || !SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0)) {
            close_all();
            return nullptr;
        }
    }

    if (options.stderr_pipe && !options.merge_stderr_to_stdout) {
        if (!CreatePipe(&err_r, &err_w, &sa, 0) || !SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0)) {
            close_all();
            return nullptr;
        }
    } else if (options.stderr_null) {
        null_err =
            CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    const bool redirect_any =
        options.stdin_pipe || options.stdin_null || options.stdout_pipe || options.stderr_pipe || options.stderr_null;
    if (redirect_any) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = options.stdin_pipe ? in_r : (options.stdin_null ? null_in : GetStdHandle(STD_INPUT_HANDLE));
        si.hStdOutput = options.stdout_pipe ? out_w : GetStdHandle(STD_OUTPUT_HANDLE);
        si.hStdError = (options.merge_stderr_to_stdout && options.stdout_pipe) ? out_w
                       : options.stderr_pipe                                   ? err_w
                       : options.stderr_null                                   ? null_err
                                                                               : GetStdHandle(STD_ERROR_HANDLE);
    }

    std::wstring cmd = build_command_line(options.argv);
    std::wstring app = options.path_search ? std::wstring{} : utf8_to_wide(options.argv[0]);
    std::wstring cwd = utf8_to_wide(options.cwd);

    DWORD flags = CREATE_UNICODE_ENVIRONMENT;
    if (options.own_process_tree)
        flags |= CREATE_SUSPENDED | CREATE_NEW_PROCESS_GROUP;

    std::wstring environment;
    if (!options.env.empty() || !options.unset_env.empty())
        environment = environment_block(options.env, options.unset_env);

    // Another program started at the same moment must not keep this one's
    // pipes open, so only its own three handles are passed on.
    STARTUPINFOEXW startup{};
    startup.StartupInfo = si;
    std::vector<HANDLE> passed;
    std::vector<char> attributes;
    if ((options.stdin_pipe || options.stdin_null) && options.stdout_pipe &&
        (options.stderr_pipe || options.stderr_null || options.merge_stderr_to_stdout)) {
        for (HANDLE handle : {si.hStdInput, si.hStdOutput, si.hStdError})
            if (std::find(passed.begin(), passed.end(), handle) == passed.end())
                passed.push_back(handle);
        SIZE_T size = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
        attributes.resize(size);
        auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
        if (InitializeProcThreadAttributeList(list, 1, 0, &size)) {
            startup.lpAttributeList = list;
            if (UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, passed.data(), passed.size() * sizeof(HANDLE),
                                          nullptr, nullptr)) {
                startup.StartupInfo.cb = sizeof(startup);
                flags |= EXTENDED_STARTUPINFO_PRESENT;
            }
        }
    }

    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(app.empty() ? nullptr : app.c_str(), cmd.data(), nullptr, nullptr, redirect_any ? TRUE : FALSE,
                                        flags, environment.empty() ? nullptr : environment.data(), cwd.empty() ? nullptr : cwd.c_str(),
                                        &startup.StartupInfo, &pi);
    const DWORD create_error = GetLastError();
    if (startup.lpAttributeList)
        DeleteProcThreadAttributeList(startup.lpAttributeList);

    for (HANDLE h : {in_r, out_w, err_w, null_in, null_err})
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);

    if (!created) {
        if (error)
            *error = "CreateProcessW failed (" + std::to_string(create_error) + ")";
        for (HANDLE h : {in_w, out_r, err_r})
            if (h != INVALID_HANDLE_VALUE)
                CloseHandle(h);
        return nullptr;
    }

    HANDLE job = nullptr;
    if (options.own_process_tree) {
        job = CreateJobObjectW(nullptr, nullptr);
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION limit{};
            limit.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limit, sizeof(limit));
            AssignProcessToJobObject(job, pi.hProcess);
        }
        ResumeThread(pi.hThread);
    }
    CloseHandle(pi.hThread);

    auto impl = std::make_unique<Impl>();
    impl->process = pi.hProcess;
    impl->job = job;
    impl->pid = pi.dwProcessId;
    impl->stdin_write = in_w;
    impl->stdout_read = out_r;
    impl->stderr_read = err_r;
    return std::unique_ptr<Subprocess>(new Subprocess(std::move(impl)));
}

bool Subprocess::write_stdin(const char* data, std::size_t size) {
    if (!impl_ || impl_->stdin_write == INVALID_HANDLE_VALUE)
        return false;
    std::size_t written = 0;
    while (written < size) {
        DWORD chunk = 0;
        if (!WriteFile(impl_->stdin_write, data + written, static_cast<DWORD>(size - written), &chunk, nullptr) || chunk == 0)
            return false;
        written += chunk;
    }
    return true;
}

void Subprocess::close_stdin() {
    if (impl_ && impl_->stdin_write != INVALID_HANDLE_VALUE) {
        CloseHandle(impl_->stdin_write);
        impl_->stdin_write = INVALID_HANDLE_VALUE;
    }
}

int Subprocess::read_stdout(char* buf, std::size_t max_bytes, int timeout_ms) {
    return impl_ ? read_pipe_timeout(impl_->stdout_read, buf, max_bytes, timeout_ms) : -1;
}

int Subprocess::read_stderr(char* buf, std::size_t max_bytes, int timeout_ms) {
    return impl_ ? read_pipe_timeout(impl_->stderr_read, buf, max_bytes, timeout_ms) : -1;
}

bool Subprocess::exited(int* exit_code) {
    if (!impl_ || impl_->process == INVALID_HANDLE_VALUE)
        return true;
    if (impl_->reaped) {
        if (exit_code)
            *exit_code = impl_->exit_code;
        return true;
    }
    if (WaitForSingleObject(impl_->process, 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        GetExitCodeProcess(impl_->process, &code);
        impl_->reaped = true;
        impl_->exit_code = static_cast<int>(code);
        if (exit_code)
            *exit_code = impl_->exit_code;
        return true;
    }
    return false;
}

int Subprocess::wait() {
    if (!impl_ || impl_->process == INVALID_HANDLE_VALUE)
        return -1;
    if (impl_->reaped)
        return impl_->exit_code;
    WaitForSingleObject(impl_->process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(impl_->process, &code);
    impl_->reaped = true;
    impl_->exit_code = static_cast<int>(code);
    return impl_->exit_code;
}

void Subprocess::terminate(int /*grace_ms*/) {
    if (!impl_ || impl_->reaped)
        return;
    if (impl_->job)
        TerminateJobObject(impl_->job, 1);
    else if (impl_->process != INVALID_HANDLE_VALUE)
        TerminateProcess(impl_->process, 1);
    wait();
}

long long Subprocess::pid() const {
    return impl_ ? static_cast<long long>(impl_->pid) : -1;
}

CommandOutput run_command_capture(const SubprocessOptions& base_options, const std::string& stdin_data, int timeout_ms,
                                  std::size_t max_output_bytes, const std::function<bool()>& cancelled,
                                  const std::function<void(const char*, std::size_t)>& on_stdout) {
    CommandOutput out;
    if (cancelled && cancelled()) {
        out.cancelled = true;
        return out;
    }
    SubprocessOptions options = base_options;
    options.stdout_pipe = true;
    if (!stdin_data.empty()) {
        options.stdin_pipe = true;
        options.stdin_null = false;
    }
    auto proc = Subprocess::spawn(options);
    if (!proc) {
        out.spawn_failed = true;
        return out;
    }

    std::thread stdin_writer;
    if (options.stdin_pipe) {
        if (stdin_data.size() <= 4096) {
            if (!stdin_data.empty())
                proc->write_stdin(stdin_data.data(), stdin_data.size());
            proc->close_stdin();
        } else {
            stdin_writer = std::thread([&proc, &stdin_data] {
                proc->write_stdin(stdin_data.data(), stdin_data.size());
                proc->close_stdin();
            });
        }
    }

    // A separate stderr pipe is drained too: unread, it loses the output and a
    // command that fills it blocks forever. The size limit covers both streams.
    bool stdout_open = true;
    bool stderr_open = options.stderr_pipe && !options.merge_stderr_to_stdout && !options.stderr_null;
    const auto keep = [&](std::string& into, const char* data, int n) {
        const std::size_t used = out.stdout_data.size() + out.stderr_data.size();
        if (max_output_bytes > 0 && used + static_cast<std::size_t>(n) > max_output_bytes) {
            // Keeps output up to exactly the limit.
            into.append(data, max_output_bytes - used);
            out.truncated = true;
            proc->terminate(0);
            return false;
        }
        into.append(data, static_cast<std::size_t>(n));
        return true;
    };
    const bool has_deadline = timeout_ms >= 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(has_deadline ? timeout_ms : 0);
    char buf[8192];
    while (stdout_open || stderr_open) {
        if (cancelled && cancelled()) {
            out.cancelled = true;
            proc->terminate(0);
            break;
        }
        int slice_ms = 50;
        if (has_deadline) {
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
            if (left <= 0) {
                out.timed_out = true;
                proc->terminate(0);
                break;
            }
            if (left < slice_ms)
                slice_ms = static_cast<int>(left);
        }
        // Waits on stdout while it is open; stderr is emptied without waiting.
        if (stdout_open) {
            const int n = proc->read_stdout(buf, sizeof(buf), slice_ms);
            if (n > 0) {
                if (!keep(out.stdout_data, buf, n))
                    break;
                if (on_stdout)
                    on_stdout(buf, static_cast<std::size_t>(n));
            } else if (n < 0) {
                stdout_open = false;
            }
        }
        bool stopped = false;
        while (stderr_open) {
            const int n = proc->read_stderr(buf, sizeof(buf), stdout_open ? 0 : slice_ms);
            if (n < 0)
                stderr_open = false;
            if (n <= 0)
                break;
            if (!keep(out.stderr_data, buf, n)) {
                stopped = true;
                break;
            }
            if (!stdout_open)
                break;
        }
        if (stopped)
            break;
    }

    if (stdin_writer.joinable())
        stdin_writer.join();
    out.exit_code = proc->wait();
    return out;
}

std::vector<std::string> shell_command_argv(const std::string& command) {
    if (const char* custom = std::getenv("NUBOLS_SHELL"); custom && *custom)
        return {custom, "-NoProfile", "-Command", command};
    wchar_t found[MAX_PATH];
    const bool has_pwsh = SearchPathW(nullptr, L"pwsh.exe", nullptr, MAX_PATH, found, nullptr) > 0;
    return {has_pwsh ? "pwsh.exe" : "powershell.exe", "-NoProfile", "-Command", command};
}

std::string shell_program_command(const std::vector<std::string>& argv) {
    std::string command = "&"; // PowerShell has no exec
    for (const auto& argument : argv) {
        command += " '";
        for (const char c : argument)
            command += c == '\'' ? std::string("''") : std::string(1, c);
        command += '\'';
    }
    return command + "; exit $LASTEXITCODE";
}

int run_interactive_command(const std::vector<std::string>& argv, const std::string& cwd) {
    SubprocessOptions opts;
    opts.argv = argv;
    opts.cwd = cwd;
    opts.own_process_tree = false;
    auto proc = Subprocess::spawn(opts);
    return proc ? proc->wait() : -1;
}

} // namespace nebula::platform
