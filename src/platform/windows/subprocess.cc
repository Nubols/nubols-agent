#include "platform/subprocess.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <chrono>
#include <cstdlib>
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

// Quote an argument according to Win32 CommandLineToArgvW rules.
std::wstring quote_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
        return arg;
    std::wstring out;
    out.push_back(L'"');
    for (auto it = arg.begin();; ++it) {
        std::size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        } else if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
    return out;
}

std::wstring build_command_line(const std::vector<std::string>& argv) {
    std::wstring cmd;
    for (std::size_t i = 0; i < argv.size(); ++i) {
        if (i > 0)
            cmd.push_back(L' ');
        cmd += quote_arg(utf8_to_wide(argv[i]));
    }
    return cmd;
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

    PROCESS_INFORMATION pi{};
    const BOOL created = CreateProcessW(app.empty() ? nullptr : app.c_str(), cmd.data(), nullptr, nullptr, redirect_any ? TRUE : FALSE,
                                        flags, nullptr, cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);

    for (HANDLE h : {in_r, out_w, err_w, null_in, null_err})
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);

    if (!created) {
        if (error)
            *error = "CreateProcessW failed (" + std::to_string(GetLastError()) + ")";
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

int run_interactive_command(const std::vector<std::string>& argv, const std::string& cwd) {
    SubprocessOptions opts;
    opts.argv = argv;
    opts.cwd = cwd;
    opts.own_process_tree = false;
    auto proc = Subprocess::spawn(opts);
    return proc ? proc->wait() : -1;
}

} // namespace nebula::platform
