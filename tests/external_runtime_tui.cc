// The TUI alone, on a runtime it did not start: argv is host, port and token.
#include "tui/app.hpp"
#include "tui/runtime.hpp"
#include "tui/terminal_capture.hpp"

#include <cstdlib>

int main(int, char** argv) {
    tui::TerminalCapture capture;
    tui::connect_runtime({"", argv[1], std::atoi(argv[2]), argv[3]});
    return tui::run({});
}
