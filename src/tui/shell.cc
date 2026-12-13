#include "tui/shell.hpp"
#include "tui/display_lock.hpp"
#include "tui/remote_terminal.hpp"
#include "tui/runtime.hpp"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <iostream>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace tui {
namespace {
struct TerminalGuard {
    termios saved{};
    bool active = false;
    std::string tail, alternate;
    void observe(const char* data, size_t count) {
        const std::string text = tail + std::string(data, count);
        for (size_t i = 0; i < text.size(); ++i) {
            for (const char* mode : {"1049", "1047", "47"}) {
                const std::string prefix = std::string("\033[?") + mode;
                if (text.compare(i, prefix.size(), prefix) == 0 && i + prefix.size() < text.size()) {
                    const char action = text[i + prefix.size()];
                    if (action == 'h')
                        alternate = prefix + "l";
                    else if (action == 'l')
                        alternate.clear();
                }
            }
        }
        tail = text.substr(text.size() > 16 ? text.size() - 16 : 0);
    }
    explicit TerminalGuard(const termios& initial)
        : saved(initial) {
        auto raw = saved;
        cfmakeraw(&raw);
        active = tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0;
    }
    ~TerminalGuard() {
        if (active)
            tcsetattr(STDIN_FILENO, TCSANOW, &saved);
        std::cout << alternate << "\033[>4;0m\033[?7h\033[?25h\033[?2004l\033[?1000l\033[?1006l\033[0m\r\n" << std::flush;
    }
};

// Starts a command in the runtime on a terminal like this one and shows it
// until it ends. `start` sends the request; `stop_it` ends the command early.
bool show_command(nlohmann::json request, const std::function<nlohmann::json(const nlohmann::json&)>& start,
                  const std::function<void(const nlohmann::json&)>& stop_it, std::atomic<bool>& stop) {
    using nebula::client::RuntimeError;
    std::lock_guard<std::recursive_mutex> display(display_mutex());
    termios original{};
    if (tcgetattr(STDIN_FILENO, &original) != 0) {
        std::cout << "Cannot read terminal settings\n";
        return false;
    }
    winsize dimensions{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &dimensions);
    if (dimensions.ws_row && dimensions.ws_col)
        request.update({{"rows", dimensions.ws_row}, {"columns", dimensions.ws_col}});
    if (const char* term = std::getenv("TERM"); term && *term)
        request["term"] = term;
    nlohmann::json started;
    try {
        started = start(request);
    } catch (const RuntimeError& error) {
        std::cout << error.what() << "\n";
        return false;
    }
    std::cout << std::flush;
    TerminalGuard screen(original);
    std::mutex mutex;
    // Its output arrives on another thread; only this one writes to the screen.
    int output[2];
    if (pipe(output) != 0) {
        std::cout << "Cannot show the command\n";
        return true;
    }
    for (const int end : output)
        fcntl(end, F_SETFD, FD_CLOEXEC);
    RemoteTerminal terminal(started.at("chat"), started.at("terminal"), mutex);
    terminal.play([write_end = output[1]](const std::string& bytes) {
        if (bytes.empty()) {
            close(write_end);
            return;
        }
        for (size_t written = 0; written < bytes.size();) {
            const ssize_t count = write(write_end, bytes.data() + written, bytes.size() - written);
            if (count < 0 && errno != EINTR)
                return;
            written += count > 0 ? static_cast<size_t>(count) : 0;
        }
    });
    bool cancelled = false;
    auto cancel = [&] {
        if (cancelled)
            return;
        cancelled = true;
        try {
            stop_it(started);
        } catch (const RuntimeError&) {
            // It has just ended.
        }
    };
    if (!screen.active)
        cancel();
    while (true) {
        if (stop.load())
            cancel();
        winsize next{};
        ioctl(STDOUT_FILENO, TIOCGWINSZ, &next);
        if (next.ws_col != dimensions.ws_col || next.ws_row != dimensions.ws_row) {
            terminal.resize(next.ws_row, next.ws_col);
            dimensions = next;
        }
        // Nothing more is read from the keyboard once it is being cancelled.
        pollfd fds[] = {{output[0], POLLIN, 0}, {cancelled ? -1 : STDIN_FILENO, POLLIN, 0}};
        if (poll(fds, 2, 50) <= 0)
            continue;
        char buffer[16 * 1024];
        if (fds[0].revents) {
            const ssize_t count = read(output[0], buffer, sizeof(buffer));
            if (count <= 0)
                break; // it ended
            screen.observe(buffer, static_cast<size_t>(count));
            std::cout.write(buffer, count);
            std::cout.flush();
        }
        if (fds[1].revents) {
            const ssize_t count = read(STDIN_FILENO, buffer, sizeof(buffer));
            if (count <= 0)
                cancel();
            else
                terminal.write(std::string(buffer, static_cast<size_t>(count)));
        }
    }
    close(output[0]);
    return true;
}
} // namespace

using nebula::client::route;

bool run_shell_command(const std::string& chat, const std::string& command, std::atomic<bool>& stop) {
    return show_command(
        {{"command", command}},
        [&](const nlohmann::json& request) {
            auto started = runtime().post(route({"chat", chat, "shell"}), request);
            started["chat"] = chat;
            return started;
        },
        [](const nlohmann::json& started) {
            runtime().post(route({"runs", started.at("run_id"), "cancel"}));
        },
        stop);
}

bool show_claude_login(std::atomic<bool>& stop) {
    return show_command(
        nlohmann::json::object(),
        [](const nlohmann::json& request) {
            return runtime().post("/auth/claude", request);
        },
        [](const nlohmann::json& started) {
            runtime().post(route({"chat", started.at("chat"), "terminals", started.at("terminal"), "stop"}));
        },
        stop);
}

bool show_antigravity_login(std::atomic<bool>& stop) {
    return show_command(
        nlohmann::json::object(),
        [](const nlohmann::json& request) {
            return runtime().post("/auth/antigravity", request);
        },
        [](const nlohmann::json& started) {
            runtime().post(route({"chat", started.at("chat"), "terminals", started.at("terminal"), "stop"}));
        },
        stop);
}
} // namespace tui
