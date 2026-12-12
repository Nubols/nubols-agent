#include "tui/commands.hpp"

static bool reg_context = [] {
    register_command({"context", "Show context window usage and settings", [](tui::ChatView& view, const std::string&) {
                          return run_session_command("/context", view);
                      }});
    return true;
}();

static bool reg_compact = [] {
    register_command({"compact", "Summarize part of the chat into session memory: /compact [guidance]",
                      [](tui::ChatView& view, const std::string& args) {
                          return run_session_command("/compact" + (args.empty() ? "" : " " + args), view);
                      }});
    return true;
}();
