#include "tui/terminal_attach.hpp"
#include "tui/colors.hpp"
#include "tui/display_lock.hpp"
#include "tui/live_screen.hpp"
#include "tui/remote_terminal.hpp"
#include "tui/runtime.hpp"
#include "tui/terminal_capture.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <optional>
#include <poll.h>
#include <sstream>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

namespace tui {
namespace {

using nebula::client::route;
using nebula::client::RuntimeError;
using json = nlohmann::json;

json terminals_of(const std::string& chat) {
    return runtime().get(route({"chat", chat, "terminals"})).value("items", json::array());
}

std::string exit_text(const json& terminal) {
    return std::to_string(terminal.value("exit_code", -1));
}

// Esc twice returns; retain Ctrl-Q and Ctrl-] as compatibility aliases.
constexpr std::size_t kReplayBytes = 64 * 1024;

void write_all(const std::string& text) {
    std::size_t offset = 0;
    while (offset < text.size()) {
        const ssize_t written = ::write(STDOUT_FILENO, text.data() + offset, text.size() - offset);
        if (written < 0 && errno == EINTR)
            continue;
        if (written <= 0)
            return;
        offset += static_cast<std::size_t>(written);
    }
}

// Command terminals come from a pipe: bare newlines need a carriage return
// once the user's terminal is raw.
std::string for_screen(const char* data, std::size_t size, bool interactive) {
    if (interactive)
        return std::string(data, size);
    std::string out;
    out.reserve(size + size / 16);
    for (std::size_t i = 0; i < size; ++i) {
        if (data[i] == '\n')
            out += '\r';
        out += data[i];
    }
    return out;
}

winsize screen_size() {
    winsize size{};
    ioctl(STDOUT_FILENO, TIOCGWINSZ, &size);
    return size;
}

void list(const std::string& chat) {
    const auto items = terminals_of(chat);
    if (items.empty()) {
        std::cout << c(kGray)
                  << "No terminals in this chat. Open one with /terminal <name> new [command]; the agent opens "
                     "them with its terminal tool, and long bash commands move to one."
                  << c(kReset) << "\n";
        return;
    }
    for (const auto& terminal : items) {
        const auto command = terminal.value("command", "");
        const bool exited = terminal.contains("exit_code");
        const int code = exited ? terminal.value("exit_code", -1) : 0;
        const char* state_color = !exited ? kBlue : (code == 0 ? kSuccess : kOff);
        std::cout << "  " << c(kWhite) << terminal.value("name", "") << c(kReset) << "  " << c(state_color)
                  << (exited ? "exited " + exit_text(terminal) : std::string("running")) << c(kGray)
                  << (terminal.value("interactive", true) ? "" : " · read-only") << (command.empty() ? " · shell" : " · " + command)
                  << c(kReset) << "\n";
    }
    std::cout << c(kGray)
              << "Take one over with /terminal <name> (Esc twice returns), open one with /terminal <name> new "
                 "[command], stop one with /terminal <name> kill."
              << c(kReset) << "\n";
}

void attach(const std::string& chat, const std::string& name, bool interactive) {
    termios saved{};
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO) || tcgetattr(STDIN_FILENO, &saved) != 0) {
        std::cout << "Taking over a terminal needs an interactive terminal.\n";
        return;
    }
    std::lock_guard<std::recursive_mutex> display(display_mutex());
    std::cout << std::flush;
    termios raw = saved;
    cfmakeraw(&raw);
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    std::mutex screen_mutex;
    RemoteTerminal terminal(chat, name, screen_mutex);
    winsize size = screen_size();
    if (interactive)
        terminal.resize(size.ws_row, size.ws_col);

    // Mouse reporting keeps wheel events distinct from real arrow keys even
    // in terminals that turn alternate-screen wheel input into cursor keys.
    constexpr const char* mouse_on = "\033[?1000h\033[?1006h";
    bool reviewing = false;
    LiveViewport viewport;
    std::vector<std::string> history_rows;
    unsigned application_mouse = 0;
    bool restore_mouse = false;
    std::string mode_pending;
    auto observe_mouse_modes = [&](const char* data, size_t count) {
        const std::string output = mode_pending + std::string(data, count);
        mode_pending.clear();
        size_t position = 0;
        while ((position = output.find("\033[", position)) != std::string::npos) {
            size_t end = position + 2;
            while (end < output.size() && !(output[end] >= '@' && output[end] <= '~'))
                ++end;
            if (end == output.size()) {
                if (output.size() - position < 64)
                    mode_pending = output.substr(position);
                break;
            }
            if (output[position + 2] == '?' && (output[end] == 'h' || output[end] == 'l')) {
                const std::string parameters = output.substr(position + 3, end - position - 3);
                const char* parameter = parameters.c_str();
                while (*parameter) {
                    char* next = nullptr;
                    const auto value = std::strtoul(parameter, &next, 10);
                    if (next == parameter)
                        break;
                    const unsigned bit = value == 1000 ? 1 : value == 1002 ? 2 : value == 1003 ? 4 : 0;
                    if (bit) {
                        if (output[end] == 'h')
                            application_mouse |= bit;
                        else {
                            application_mouse &= ~bit;
                            restore_mouse = true;
                        }
                    }
                    if (*next != ';')
                        break;
                    parameter = next + 1;
                }
            }
            position = end + 1;
        }
        // A split ESC can introduce a mode sequence in the next output chunk.
        if (!output.empty() && output.back() == '\033')
            mode_pending = "\033";
    };
    auto heading = [&] {
        return std::string(c(kGray)) + "── " + name + " · Esc twice to return" + (reviewing ? " · scrollback" : "") +
               (interactive ? "" : " · read-only, Ctrl-C stops it") + " ──" + c(kReset) + "\r\n";
    };
    auto replay_live = [&] {
        reviewing = false;
        viewport.follow();
        std::string replay = terminal.raw();
        if (replay.size() > kReplayBytes) {
            replay.erase(0, replay.size() - kReplayBytes);
            const auto newline = replay.find('\n');
            if (newline != std::string::npos)
                replay.erase(0, newline + 1);
        }
        write_all("\033[0m\033[?7h\033[?25h\033[H\033[2J" + heading());
        observe_mouse_modes(replay.data(), replay.size());
        write_all(for_screen(replay.data(), replay.size(), interactive));
        if (!application_mouse || !terminal.running())
            write_all(mouse_on);
    };
    auto scroll = [&](int direction) {
        if (!reviewing) {
            if (direction > 0)
                return;
            LiveDocument document;
            document.feed(capture_terminal_history(terminal.raw()));
            history_rows = document.rows(size.ws_col ? size.ws_col : 80);
            viewport.follow();
        }
        const size_t capacity = size.ws_row > 1 ? size.ws_row - 1 : 1;
        viewport.update(history_rows.size(), capacity);
        viewport.move(direction, 3);
        if (viewport.following()) {
            replay_live();
            return;
        }
        reviewing = true;
        write_all("\033[?7l\033[?25l\033[H\033[2J" + heading());
        for (size_t row = viewport.begin(); row < viewport.end(); ++row) {
            write_all(history_rows[row] + "\033[K");
            if (row + 1 < viewport.end())
                write_all("\r\n");
        }
    };
    // Its output shows only once the first replay is on the screen, which the
    // lock makes one step with starting to follow.
    bool shown = false;
    terminal.follow([&](const std::string& bytes) {
        if (!shown)
            return;
        observe_mouse_modes(bytes.data(), bytes.size());
        if (!reviewing)
            write_all(for_screen(bytes.data(), bytes.size(), interactive));
    });
    write_all("\033[?1049h\033[?1007l");
    {
        std::lock_guard<std::mutex> lock(screen_mutex);
        replay_live();
        shown = true;
    }
    std::string pending;
    auto input_time = std::chrono::steady_clock::now();
    bool detach_requested = false;
    auto forward = [&](const std::string& typed) {
        if (typed.empty())
            return;
        if (reviewing)
            replay_live();
        if (interactive)
            terminal.write(typed);
        else if (typed.find('\x03') != std::string::npos) {
            try {
                runtime().post(route({"chat", chat, "terminals", name, "stop"}), {{"notify", true}});
            } catch (const RuntimeError&) {
            }
        }
    };
    auto consume_input = [&](bool flush) {
        size_t position = 0;
        std::string typed;
        while (position < pending.size()) {
            const auto rest = pending.size() - position;
            const char key = pending[position];
            if (key == '\x11' || key == '\x1d' || (key == '\033' && rest > 1 && pending[position + 1] == '\033')) {
                detach_requested = true;
                break;
            }
            if (key == '\033') {
                if (rest == 1 && !flush)
                    break;
                if (rest > 1 && pending[position + 1] == '[') {
                    if (rest == 2 && !flush)
                        break;
                    size_t end = position + 2;
                    while (end < pending.size() && !(pending[end] >= '@' && pending[end] <= '~'))
                        ++end;
                    if (end == pending.size() && !flush && rest < 64)
                        break;
                    if (rest > 2 && pending[position + 2] == '<') {
                        if (end < pending.size()) {
                            // Programs requesting their own mouse input keep it.
                            if (application_mouse && terminal.running() && !reviewing) {
                                typed += pending.substr(position, end - position + 1);
                                position = end + 1;
                                continue;
                            }
                            unsigned button = 0, x = 0, y = 0;
                            const auto report = pending.substr(position + 3, end - position - 3);
                            if (pending[end] == 'M' && std::sscanf(report.c_str(), "%u;%u;%u", &button, &x, &y) == 3 &&
                                (button & 64) && !(button & 128) && (button & 3) < 2) {
                                forward(typed);
                                typed.clear();
                                scroll((button & 1) ? 1 : -1);
                            }
                            position = end + 1;
                        } else
                            position = pending.size();
                        continue;
                    }
                    if (end < pending.size()) {
                        typed += pending.substr(position, end - position + 1);
                        position = end + 1;
                        continue;
                    }
                }
            }
            typed += key;
            ++position;
        }
        forward(typed);
        pending.erase(0, position);
    };

    char buffer[1024];
    bool exited_shown = false;
    while (!detach_requested) {
        std::optional<std::string> exited;
        if (!exited_shown) {
            std::lock_guard<std::mutex> lock(screen_mutex);
            if (!terminal.running())
                exited = exit_text(terminal.exit());
        }
        if (exited) {
            write_all("\r\n" + std::string(c(kGray)) + "── " + name + " exited with " + *exited + " · Esc twice to return ──" +
                      c(kReset) + "\r\n");
            exited_shown = true;
        }
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (poll(&input, 1, 100) <= 0) {
            {
                std::lock_guard<std::mutex> lock(screen_mutex);
                if (restore_mouse && !application_mouse && mode_pending.empty()) {
                    write_all(mouse_on);
                    restore_mouse = false;
                }
            }
            if (!pending.empty() && std::chrono::steady_clock::now() - input_time >= std::chrono::milliseconds(250)) {
                std::lock_guard<std::mutex> lock(screen_mutex);
                consume_input(true);
            }
            const winsize now = screen_size();
            if (interactive && (now.ws_row != size.ws_row || now.ws_col != size.ws_col)) {
                size = now;
                terminal.resize(size.ws_row, size.ws_col);
            }
            continue;
        }
        const ssize_t count = read(STDIN_FILENO, buffer, sizeof(buffer));
        if (count <= 0)
            break;
        const std::string bytes(buffer, static_cast<std::size_t>(count));
        // Finished terminals still allow history browsing; ordinary keys return.
        if (exited_shown && bytes[0] != '\033')
            break;
        input_time = std::chrono::steady_clock::now();
        pending += bytes;
        std::lock_guard<std::mutex> lock(screen_mutex);
        consume_input(false);
    }
    terminal.stop();
    if (interactive)
        terminal.resize(40, 160); // the size the agent reads at
    tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    // Back to the conversation's screen (the program's own modes are reset first).
    write_all("\033[>4;0m\033[?1000l\033[?1006l\033[0m\033[?7h\033[?25h\033[?2004l\033[?1049l");
}

} // namespace

bool terminal_command(const std::string& chat, const std::string& args) {
    std::istringstream words(args);
    std::string name, action;
    words >> name >> action;
    std::string rest;
    std::getline(words, rest);
    while (!rest.empty() && rest.front() == ' ')
        rest.erase(0, 1);
    if (name.empty()) {
        list(chat);
        return false;
    }
    json terminal;
    for (const auto& item : terminals_of(chat))
        if (item.value("name", "") == name)
            terminal = item;
    const bool running = terminal.is_object() && terminal.value("running", false);
    if (action == "new") {
        if (running) {
            std::cout << "'" << name << "' is already running; take it over with /terminal " << name << ".\n";
            return false;
        }
        try {
            runtime().post(route({"chat", chat, "terminals"}), {{"name", name}, {"command", rest}});
        } catch (const RuntimeError& error) {
            std::cout << "Cannot open a terminal: " << error.what() << "\n";
            return false;
        }
        attach(chat, name, true);
        return true;
    }
    if (!terminal.is_object()) {
        std::cout << "No terminal named '" << name << "'.\n"
                  << "Open one with /terminal <name> new [command]; the agent opens them with its terminal tool, "
                     "and long bash commands move to one. (Or list your terminals with /terminals)\n";
        return false;
    }
    if (action == "kill" || action == "stop" || action == "close") {
        if (!running) {
            std::cout << "'" << name << "' already exited with " << exit_text(terminal) << ".\n";
            return false;
        }
        // Stopped on purpose: no notice starts a turn. The agent sees the
        // exit the next time it reads or lists the terminal.
        runtime().post(route({"chat", chat, "terminals", name, "stop"}));
        std::cout << c(kGray) << "Stopped '" << name << "'." << c(kReset) << "\n";
        return false;
    }
    if (!action.empty()) {
        std::cout << "Unknown action '" << action << "'. Use /terminal " << name << " [new [command] | kill].\n";
        return false;
    }
    attach(chat, name, terminal.value("interactive", true));
    return true;
}

} // namespace tui
