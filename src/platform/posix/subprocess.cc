#include "platform/subprocess.hpp"
#include "platform/process.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace nebula::platform {
namespace {

int decode_wait_status(int status) {
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    if (WIFSIGNALED(status))
        return 128 + WTERMSIG(status);
    return -1;
}

int read_pipe_timeout(int& fd, char* buf, std::size_t max_bytes, int timeout_ms) {
    if (fd < 0 || !buf || max_bytes == 0)
        return -1;
    if (timeout_ms >= 0) {
        pollfd p{fd, POLLIN, 0};
        const int ready = poll(&p, 1, timeout_ms);
        if (ready == 0)
            return 0;
        if (ready < 0)
            return errno == EINTR ? 0 : -1;
        if (!(p.revents & (POLLIN | POLLHUP | POLLERR)))
            return 0;
    }
    while (true) {
        const ssize_t n = read(fd, buf, max_bytes);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            close(fd);
            fd = -1;
            return -1;
        }
        return static_cast<int>(n);
    }
}

} // namespace

struct Subprocess::Impl {
    pid_t pid = -1;
    bool own_tree = true;
    int stdin_fd = -1;
    int stdout_fd = -1;
    int stderr_fd = -1;
    bool reaped = false;
    int exit_code = -1;

    ~Impl() {
        if (stdin_fd >= 0)
            close(stdin_fd);
        if (stdout_fd >= 0)
            close(stdout_fd);
        if (stderr_fd >= 0)
            close(stderr_fd);
        if (pid > 0 && !reaped) {
            if (own_tree)
                kill(-pid, SIGKILL);
            else
                kill(pid, SIGKILL);
            int status = 0;
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            reaped = true;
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

    int in_pipe[2] = {-1, -1};
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    auto cleanup_pipes = [&] {
        for (int* p : {in_pipe, out_pipe, err_pipe}) {
            if (p[0] >= 0)
                close(p[0]);
            if (p[1] >= 0)
                close(p[1]);
        }
    };

    if (options.stdin_pipe && pipe_cloexec(in_pipe) != 0) {
        if (error)
            *error = std::strerror(errno);
        return nullptr;
    }
    if (options.stdout_pipe && pipe_cloexec(out_pipe) != 0) {
        if (error)
            *error = std::strerror(errno);
        cleanup_pipes();
        return nullptr;
    }
    if (options.stderr_pipe && !options.merge_stderr_to_stdout && pipe_cloexec(err_pipe) != 0) {
        if (error)
            *error = std::strerror(errno);
        cleanup_pipes();
        return nullptr;
    }

    std::vector<char*> argv;
    argv.reserve(options.argv.size() + 1);
    for (const auto& arg : options.argv)
        argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);

    const pid_t child = fork();
    if (child < 0) {
        if (error)
            *error = std::strerror(errno);
        cleanup_pipes();
        return nullptr;
    }

    if (child == 0) {
        if (options.own_process_tree)
            setpgid(0, 0);
        if (!options.cwd.empty() && chdir(options.cwd.c_str()) != 0)
            _exit(126);
        if (options.apply_sandbox && !options.apply_sandbox(nullptr))
            _exit(126);
        for (const auto& name : options.unset_env)
            unsetenv(name.c_str());
        for (const auto& [k, v] : options.env)
            setenv(k.c_str(), v.c_str(), 1);

        if (options.stdin_pipe) {
            dup2(in_pipe[0], STDIN_FILENO);
        } else if (options.stdin_null) {
            const int null_fd = open("/dev/null", O_RDONLY);
            if (null_fd >= 0) {
                dup2(null_fd, STDIN_FILENO);
                close(null_fd);
            }
        }
        if (options.stdout_pipe)
            dup2(out_pipe[1], STDOUT_FILENO);
        if (options.merge_stderr_to_stdout && options.stdout_pipe) {
            dup2(out_pipe[1], STDERR_FILENO);
        } else if (options.stderr_pipe) {
            dup2(err_pipe[1], STDERR_FILENO);
        } else if (options.stderr_null) {
            const int null_fd = open("/dev/null", O_WRONLY);
            if (null_fd >= 0) {
                dup2(null_fd, STDERR_FILENO);
                close(null_fd);
            }
        }
        cleanup_pipes();

        if (options.path_search)
            execvp(argv[0], argv.data());
        else
            execv(argv[0], argv.data());
        _exit(127);
    }

    if (in_pipe[0] >= 0)
        close(in_pipe[0]);
    if (out_pipe[1] >= 0)
        close(out_pipe[1]);
    if (err_pipe[1] >= 0)
        close(err_pipe[1]);

    auto impl = std::make_unique<Impl>();
    impl->pid = child;
    impl->own_tree = options.own_process_tree;
    impl->stdin_fd = in_pipe[1];
    impl->stdout_fd = out_pipe[0];
    impl->stderr_fd = err_pipe[0];
    return std::unique_ptr<Subprocess>(new Subprocess(std::move(impl)));
}

bool Subprocess::write_stdin(const char* data, std::size_t size) {
    if (!impl_ || impl_->stdin_fd < 0)
        return false;
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = write_no_sigpipe(impl_->stdin_fd, data + written, size - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return false;
        }
        if (n == 0)
            return false;
        written += static_cast<std::size_t>(n);
    }
    return true;
}

void Subprocess::close_stdin() {
    if (impl_ && impl_->stdin_fd >= 0) {
        close(impl_->stdin_fd);
        impl_->stdin_fd = -1;
    }
}

int Subprocess::read_stdout(char* buf, std::size_t max_bytes, int timeout_ms) {
    return impl_ ? read_pipe_timeout(impl_->stdout_fd, buf, max_bytes, timeout_ms) : -1;
}

int Subprocess::read_stderr(char* buf, std::size_t max_bytes, int timeout_ms) {
    return impl_ ? read_pipe_timeout(impl_->stderr_fd, buf, max_bytes, timeout_ms) : -1;
}

bool Subprocess::exited(int* exit_code) {
    if (!impl_ || impl_->pid <= 0)
        return true;
    if (impl_->reaped) {
        if (exit_code)
            *exit_code = impl_->exit_code;
        return true;
    }
    int status = 0;
    const pid_t w = waitpid(impl_->pid, &status, WNOHANG);
    if (w == impl_->pid) {
        impl_->reaped = true;
        impl_->exit_code = decode_wait_status(status);
        if (exit_code)
            *exit_code = impl_->exit_code;
        return true;
    }
    return false;
}

int Subprocess::wait() {
    if (!impl_ || impl_->pid <= 0)
        return -1;
    if (impl_->reaped)
        return impl_->exit_code;
    int status = 0;
    while (waitpid(impl_->pid, &status, 0) < 0 && errno == EINTR) {
    }
    impl_->reaped = true;
    impl_->exit_code = decode_wait_status(status);
    return impl_->exit_code;
}

void Subprocess::terminate(int grace_ms) {
    if (!impl_ || impl_->pid <= 0 || impl_->reaped)
        return;
    const pid_t target = impl_->own_tree ? -impl_->pid : impl_->pid;
    if (grace_ms > 0) {
        kill(target, SIGTERM);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(grace_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (exited())
                return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    kill(target, SIGKILL);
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
    const char* shell = std::getenv("NUBOLS_SHELL");
    return {(shell && *shell) ? std::string(shell) : std::string("/bin/sh"), "-c", command};
}

std::string shell_program_command(const std::vector<std::string>& argv) {
    std::string command = "exec";
    for (const auto& argument : argv) {
        command += " '";
        for (const char c : argument)
            command += c == '\'' ? std::string("'\\''") : std::string(1, c);
        command += '\'';
    }
    return command;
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
