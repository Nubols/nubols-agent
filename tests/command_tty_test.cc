// Commands the agent runs are cut off from the user's terminal. They used to
// share it from a background process group, so a program that read it or
// changed its settings (sudo, ssh, powershell.exe under WSL) was suspended by
// the kernel together with the process that reports the command's end: the
// command stayed "running" for ever.
#include "tools/terminals.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

// Runs each command as the bash tool does; true when they all end.
static bool run_commands(const std::vector<std::string>& commands, std::chrono::seconds limit) {
    bool ended = true;
    for (const auto& command : commands) {
        TerminalSpec spec;
        spec.chat = "tty-test";
        spec.command = command;
        spec.working_directory = std::filesystem::current_path().string();
        spec.security_mode = SecurityMode::Full;
        std::string error;
        const auto terminal = terminals::start_command(spec, &error);
        if (!terminal) {
            std::cerr << "FAIL: cannot start `" << command << "`: " << error << "\n";
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (terminal->running() && std::chrono::steady_clock::now() < deadline)
            usleep(20000);
        const bool finished = !terminal->running();
        const auto result = terminals::command_result(*terminal);
        std::cerr << (finished ? "ended: " : "FAIL: still running: ") << command << " (exit " << result.exit_code << ") "
                  << result.output << "\n";
        ended = ended && finished;
    }
    return ended;
}

int main(int argc, char** argv) {
    // Arguments replace the built-in commands, to try one by hand.
    std::vector<std::string> commands(argv + 1, argv + argc);
    const auto limit = std::chrono::seconds(commands.empty() ? 5 : 25);
    if (commands.empty())
        commands = {
            "cat; echo read stdin",                                        // reads its input
            "stty -echo < /dev/tty; echo changed settings",                // as password prompts do
            "read -r line < /dev/tty; echo read terminal",                 // reads the terminal itself
            "(stty -echo < /dev/tty; cat) 2>&1 | tee tee.log; echo piped", // the same behind a pipe
        };

    // Play the TUI: a program in the foreground of a terminal of its own.
    const int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0 || grantpt(master) || unlockpt(master)) {
        std::cerr << "FAIL: cannot allocate a terminal\n";
        return 1;
    }
    const std::string name = ptsname(master);
    const pid_t child = fork();
    if (child == 0) {
        const int slave = setsid() < 0 ? -1 : open(name.c_str(), O_RDWR);
        if (slave < 0 || ioctl(slave, TIOCSCTTY, 0) < 0)
            _exit(126);
        dup2(slave, STDIN_FILENO);
        char directory[] = "/tmp/nubols-tty-XXXXXX";
        if (!mkdtemp(directory))
            _exit(126);
        setenv("HOME", directory, 1);
        std::filesystem::current_path(directory);
        const bool ended = run_commands(commands, limit);
        terminals::close_all();
        std::filesystem::current_path("/tmp");
        std::filesystem::remove_all(directory);
        _exit(ended ? 0 : 1);
    }
    // The user types while a command runs. WSL's powershell.exe reads the
    // terminal only once there is something to read.
    sleep(2);
    (void)!write(master, "hello\n", 6);
    int status = 0;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
    }
    close(master);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        return 1;
    std::cout << "PASS: commands that use the terminal end instead of being suspended\n";
}
