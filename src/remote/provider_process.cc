#include "remote/provider_process.hpp"

#include "platform/subprocess.hpp"

#include <chrono>

// Arguments are passed directly. The prompt is sent on stdin and stderr is
// kept private because a CLI may print account or credential details there.
// Output is read through a pipe: Claude Code exits successfully without
// writing anything when its stdout is a regular file.
std::string remote::run_provider_process(std::vector<std::string> command, const std::string& input,
                                         std::chrono::steady_clock::duration timeout, const std::atomic<bool>* stop_flag,
                                         bool read_error_output, const std::function<void(const std::string&)>& on_output) {
    if (stop_flag && stop_flag->load())
        return {};
    nebula::platform::SubprocessOptions opts;
    opts.argv = std::move(command);
    opts.stdin_pipe = true;
    opts.stderr_null = true;
    opts.own_process_tree = true;

    const auto timeout_ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count());
    constexpr std::size_t kMaxOutput = 8 * 1024 * 1024;
    const auto out = nebula::platform::run_command_capture(
        opts, input, timeout_ms, kMaxOutput,
        [stop_flag] {
            return stop_flag && stop_flag->load();
        },
        on_output ? std::function<void(const char*, std::size_t)>([&on_output](const char* data, std::size_t size) {
            on_output(std::string(data, size));
        })
                  : std::function<void(const char*, std::size_t)>{});

    if (out.spawn_failed || out.timed_out || out.cancelled || out.truncated)
        return {};
    if ((!read_error_output && out.exit_code != 0) || out.stdout_data.empty())
        return {};
    return out.stdout_data;
}
