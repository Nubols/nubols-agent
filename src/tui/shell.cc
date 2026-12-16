#include "tui/shell.hpp"
#include "platform/terminal.hpp"
#include "tui/display_lock.hpp"
#include "tui/remote_terminal.hpp"
#include "tui/runtime.hpp"

#include <cstdlib>
#include <functional>
#include <iostream>
#include <mutex>
#include <string>

namespace tui {
namespace {
struct TerminalGuard {
    nebula::platform::RawModeGuard raw{nebula::platform::RawModeKind::FullRaw};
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
    bool active() const {
        return raw.active();
    }
    ~TerminalGuard() {
        raw.restore();
        std::cout << alternate << "\033[>4;0m\033[?7h\033[?25h\033[?2004l\033[?1000l\033[?1006l\033[0m\r\n" << std::flush;
    }
};

// Starts a command in the runtime on a terminal like this one and shows it
// until it ends. `start` sends the request; `stop_it` ends the command early.
bool show_command(nlohmann::json request, const std::function<nlohmann::json(const nlohmann::json&)>& start,
                  const std::function<void(const nlohmann::json&)>& stop_it, std::atomic<bool>& stop) {
    using nebula::client::RuntimeError;
    std::lock_guard<std::recursive_mutex> display(display_mutex());
    if (!nebula::platform::is_stdin_tty()) {
        std::cout << "Cannot read terminal settings\n";
        return false;
    }
    auto dimensions = nebula::platform::terminal_size();
    if (dimensions.rows > 0 && dimensions.cols > 0)
        request.update({{"rows", dimensions.rows}, {"columns", dimensions.cols}});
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
    TerminalGuard screen;
    std::mutex mutex;
    // Output arrives from RemoteTerminal's thread; only this thread writes to stdout.
    std::mutex output_mutex;
    std::string pending_output;
    bool output_closed = false;

    RemoteTerminal terminal(started.at("chat"), started.at("terminal"), mutex);
    terminal.play([&](const std::string& bytes) {
        std::lock_guard<std::mutex> lock(output_mutex);
        if (bytes.empty()) {
            output_closed = true;
            return;
        }
        pending_output += bytes;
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
    if (!screen.active())
        cancel();
    while (true) {
        if (stop.load())
            cancel();
        const auto next = nebula::platform::terminal_size();
        if (next.cols != dimensions.cols || next.rows != dimensions.rows) {
            terminal.resize(next.rows, next.cols);
            dimensions = next;
        }
        std::string chunk;
        bool done = false;
        {
            std::lock_guard<std::mutex> lock(output_mutex);
            chunk.swap(pending_output);
            done = output_closed;
        }
        if (!chunk.empty()) {
            screen.observe(chunk.data(), chunk.size());
            std::cout.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            std::cout.flush();
        }
        if (done)
            break;
        if (!cancelled) {
            char buffer[4096];
            const int count = nebula::platform::read_stdin_timeout(buffer, sizeof(buffer), 20);
            if (count < 0)
                cancel();
            else if (count > 0)
                terminal.write(std::string(buffer, static_cast<size_t>(count)));
        } else {
            nebula::platform::wait_stdin_readable(20);
        }
    }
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
