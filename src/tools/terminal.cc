#include "runtime/execution/approval.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"
#include "tools/terminals.hpp"

#include <algorithm>
#include <map>

namespace {

constexpr int kDefaultWaitSeconds = 30;
constexpr int kMaximumWaitSeconds = 1800;

// Cursor keys as a terminal sends them: ESC [ letter. This is input to the
// program, not presentation.
std::string arrow(char letter) {
    return std::string(1, '\x1b') + '[' + letter;
}

const std::map<std::string, std::string>& keys() {
    static const std::map<std::string, std::string> table = {
        {"enter", "\r"},    {"tab", "\t"},      {"esc", "\x1b"},    {"backspace", "\x7f"}, {"ctrl-c", "\x03"},    {"ctrl-d", "\x04"},
        {"ctrl-z", "\x1a"}, {"ctrl-l", "\x0c"}, {"up", arrow('A')}, {"down", arrow('B')},  {"right", arrow('C')}, {"left", arrow('D')},
        {"y", "y"},         {"n", "n"},         {"q", "q"},         {"space", " "},
    };
    return table;
}

// Same policy as bash: full mode runs, an explicit permission decides (the
// terminal's own, else bash's), and otherwise the user is asked.
std::optional<json> approve(const ToolContext& context, const std::string& action) {
    if (context.security_mode == SecurityMode::Full)
        return std::nullopt;
    std::string permission;
    if (auto session = SessionManager::instance().get(context.session_name)) {
        permission = session->check_permission("terminal");
        if (permission.empty() || permission == "default")
            permission = session->check_permission("bash");
    }
    if (permission == "deny")
        return json{{"error", "terminals are not permitted in this session"}, {"error_code", "permission_denied"}};
    if (permission == "allow" || (context.auto_accept && context.auto_accept->load()))
        return std::nullopt;
    if (!context.input_fn)
        return json{{"error", "Terminal requires approval in non-interactive mode: " + action}};
    const int choice = context.input_fn("Allow tool: Terminal\n\n" + action, turn_approval_options());
    if (!accept_turn_approval(choice, context.auto_accept))
        return json{{"skipped", true}};
    return std::nullopt;
}

int seconds_arg(const json& args, const char* key, int fallback) {
    if (!args.contains(key) || !args[key].is_number())
        return fallback;
    return std::clamp(static_cast<int>(args[key].get<double>()), 0, kMaximumWaitSeconds);
}

json describe(const Terminal& terminal) {
    json out = {
        {"name", terminal.name()}, {"kind", terminal.interactive() ? "interactive" : "command"}, {"running", terminal.running()}};
    if (!terminal.command().empty())
        out["command"] = terminal.command();
    if (auto code = terminal.exit_code())
        out["exit_code"] = *code;
    return out;
}

// Waits as the call asks, then returns the new output with how the wait ended.
json wait_and_read(Terminal& terminal, const json& args, const ToolContext& context, int default_timeout, bool quiet_wait,
                   std::optional<Terminal::Mark> since = std::nullopt) {
    Terminal::WaitGuard waiting(terminal);
    std::optional<std::regex> until;
    if (args.contains("until") && args["until"].is_string() && !args["until"].get<std::string>().empty()) {
        try {
            until.emplace(args["until"].get<std::string>(), std::regex::ECMAScript | std::regex::multiline);
        } catch (const std::regex_error& error) {
            return {{"error", std::string("invalid until pattern: ") + error.what()}};
        }
    }
    const int timeout = seconds_arg(args, "timeout", default_timeout);
    std::optional<std::chrono::milliseconds> quiet;
    if (quiet_wait && !until) {
        const double seconds = args.contains("quiet") && args["quiet"].is_number() ? args["quiet"].get<double>() : 2.0;
        quiet = std::chrono::milliseconds(static_cast<long long>(std::clamp(seconds, 0.2, 600.0) * 1000));
    }
    Terminal::Waited waited;
    if (timeout > 0)
        waited = terminal.wait(until, std::chrono::seconds(timeout), quiet, context.stop_flag, since);
    // A command's last line often matches just before it exits. Give it a
    // moment, so the read reports the exit (and claims its notice) instead of
    // a finish notice repeating what the agent already saw.
    if ((waited.matched || waited.quiet) && !terminal.interactive() && terminal.running()) {
        const auto settled = terminal.wait({}, std::chrono::milliseconds(300), std::nullopt, context.stop_flag);
        if (settled.exited)
            waited = settled;
    }
    json out = terminal.read_new();
    if (timeout > 0)
        out["waited"] = waited.exited      ? "exited"
                        : waited.matched   ? "matched"
                        : waited.quiet     ? "quiet"
                        : waited.cancelled ? "cancelled"
                                           : "timeout";
    if (timeout > 0 && waited.timed_out && terminal.running())
        out["note"] = "Still running after " + std::to_string(timeout) + "s.";
    return out;
}

json run(const json& args, const ToolContext& context) {
    if (!args.is_object() || !args.contains("action") || !args["action"].is_string())
        return {{"error", "arg 'action' is required: start, send, read, list or close"}};
    const std::string action = args["action"];
    if (context.session_name.empty())
        return {{"error", "terminals belong to a chat; none is active"}};
    const std::string name = args.value("name", "");

    if (action == "list") {
        json items = json::array();
        for (const auto& terminal : terminals::list(context.session_name))
            items.push_back(describe(*terminal));
        return {{"terminals", items}};
    }

    if (action == "start") {
        const std::string command = args.value("command", "");
        if (auto refusal = approve(context, command.empty() ? "Open a shell" : "Start: " + command))
            return *refusal;
        TerminalSpec spec;
        spec.chat = context.session_name;
        spec.name = name;
        spec.command = command;
        spec.working_directory =
            args.value("cwd", "").empty() ? context.working_directory : resolve_tool_path(context, args.value("cwd", ""));
        spec.workspace_root = context.workspace_root;
        spec.security_mode = context.security_mode;
        spec.notify = args.value("notify", true);
        std::string error;
        const auto terminal = terminals::open(spec, &error);
        if (!terminal)
            return {{"error", error}};
        json out = wait_and_read(*terminal, args, context, 10, true, terminal->start_mark());
        if (const auto hint = terminals::takeover_hint(terminal->name()); !hint.empty() && !out.contains("error"))
            out["note"] = out.contains("note") ? out["note"].get<std::string>() + " " + hint : hint;
        return out;
    }

    if (name.empty())
        return {{"error", "arg 'name' is required for " + action}};
    const auto terminal = terminals::find(context.session_name, name);
    if (!terminal) {
        std::string known;
        for (const auto& item : terminals::list(context.session_name))
            known += (known.empty() ? "" : ", ") + item->name();
        return {{"error", "no terminal named '" + name + "'" + (known.empty() ? "" : "; this chat has: " + known)}};
    }

    if (action == "read")
        return wait_and_read(*terminal, args, context, 0, false);

    if (action == "send") {
        if (!terminal->interactive())
            return {{"error", "'" + name + "' runs a command moved from bash and takes no input; read or close it"}};
        if (!terminal->running())
            return {{"error", "'" + name + "' has exited"}, {"exit_code", terminal->exit_code().value_or(-1)}};
        // Models often fill in every parameter, so a call can carry both
        // `input` and a default `key`: text to type wins, and `key` is used
        // only when there is none.
        const std::string input = args.contains("input") && args["input"].is_string() ? args["input"].get<std::string>() : "";
        const std::string key = args.contains("key") && args["key"].is_string() ? args["key"].get<std::string>() : "";
        std::string bytes;
        if (!input.empty()) {
            bytes = input;
            if (args.value("enter", true))
                bytes += "\r";
        } else if (!key.empty()) {
            const auto found = keys().find(key);
            if (found == keys().end())
                return {{"error", "unknown key; use enter, tab, esc, backspace, space, up, down, left, right, ctrl-c, "
                                  "ctrl-d, ctrl-z or ctrl-l"}};
            bytes = found->second;
        } else {
            return {{"error", "send needs 'input' or 'key'"}};
        }
        // Typing into a shell runs arbitrary commands, so it is approved like
        // bash; the program the user approved at start takes its input while
        // it runs. Once it ends, the shell it leaves asks again.
        if (!input.empty() && (terminal->command().empty() || !terminal->program_in_foreground()))
            if (auto refusal = approve(context, "Run in shell '" + name + "': " + input))
                return *refusal;
        const auto before = terminal->mark();
        if (!terminal->write_input(bytes))
            return {{"error", "could not write to '" + name + "'"}};
        return wait_and_read(*terminal, args, context, kDefaultWaitSeconds, true, before);
    }

    if (action == "close") {
        const bool was_running = terminal->running();
        terminal->stop();
        terminal->wait({}, std::chrono::seconds(3), std::nullopt, nullptr);
        json out = terminal->read_new();
        terminal->claim_report(); // closed on purpose: no notice
        terminals::forget(terminal);
        out["closed"] = true;
        if (was_running)
            out["note"] = "Stopped.";
        return out;
    }

    return {{"error", "unknown action '" + action + "'; use start, send, read, list or close"}};
}

// The model learns how terminals behave from this text alone.
const char* const kDescription =
    "Terminals you share with the user, for programs that take input or keep running: REPLs and tool shells "
    "(python, gdb, fm_shell, vivado -mode tcl), a shell whose state (cwd, venv, exports) carries over "
    "between commands, servers. Use bash for one-off commands.\n\n"
    "Actions:\n"
    "- start: open a terminal running `command`, or a persistent shell when it is omitted. It runs with the user's "
    "login and .bashrc environment; when the program ends, a shell stays open there. Returns its name and first output.\n"
    "- send: type `input` and press Enter (`enter: false` to not), or press `key`. Then waits and returns the new "
    "output.\n"
    "- read: output you have not read yet, and whether it still runs. `timeout` waits for a REPL's output (with "
    "`until`), never for a command to finish: its notice tells you.\n"
    "- list: this chat's terminals. close: stop one and its program.\n\n"
    "Waiting (start and send): returns when `until` (a regular expression) matches the new output, the program exits, "
    "output pauses for `quiet` seconds (default 2), or `timeout` passes (default 30, at most 1800). For REPLs, pass the "
    "prompt as `until` (for example `fm_shell \\(\\w+\\)> $` or `>>> $`): a slow command then can't return early at a "
    "pause. If a wait ends with the program still busy, read again with a timeout and until.\n\n"
    "Output is plain text, without colour codes; the unfinished last line, usually the prompt, is included as is. "
    "Full-screen programs (vim, top, less) are not readable: use batch options instead. Long output is shortened like "
    "bash output, with the full text in log_path.\n\n"
    "Terminals keep running after your turn ends; do not wait for one. When a moved command or a terminal's shell ends, "
    "you get one notice with its exit code and last lines: before your next step if you are working, or as a new turn if you ended "
    "yours. Commands bash moved are read-only terminals (read, close). `notify: false` at start skips the "
    "notice.\n\n"
    "The user can watch any terminal and type into it; what they type appears in its output. At most 6 run per "
    "chat.";

} // namespace

void register_terminal_tool() {
    register_tool(
        {"terminal",
         kDescription,
         {{"type", "object"},
          {"properties",
           {{"action", {{"type", "string"}, {"enum", {"start", "send", "read", "list", "close"}}}},
            {"name", {{"type", "string"}, {"description", "The terminal. For start: a short name to give it."}}},
            {"command", {{"type", "string"}, {"description", "start: program to run; omit for a shell."}}},
            {"cwd", {{"type", "string"}, {"description", "start: directory, default the session directory."}}},
            {"input", {{"type", "string"}, {"description", "send: text to type."}}},
            {"enter", {{"type", "boolean"}, {"description", "send: press Enter after input. Default true."}}},
            {"key",
             {{"type", "string"},
              {"enum",
               {"enter", "tab", "esc", "backspace", "space", "up", "down", "left", "right", "ctrl-c", "ctrl-d", "ctrl-z", "ctrl-l",
                "y", "n", "q"}},
              {"description", "send: one key instead of input."}}},
            {"until", {{"type", "string"}, {"description", "Regular expression that ends the wait, such as the prompt."}}},
            {"timeout", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1800}, {"description", "Seconds to wait at most."}}},
            {"quiet", {{"type", "number"}, {"description", "start/send: seconds of silence that end the wait. Default 2."}}},
            {"notify", {{"type", "boolean"}, {"description", "start: notice when it finishes. Default true."}}}}},
          {"required", {"action"}}},
         run});
}
