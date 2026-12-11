#include "httplib.h"
#include "platform/sandbox.hpp"
#include "remote/claude_cli_source.hpp"
#include "remote/model_registry.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/configuration/configuration_documents.hpp"
#include "runtime/configuration/mcp_auth.hpp"
#include <csignal>
#include <mutex>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>
extern "C" {
#include "linenoise.h"
}
#include "config/ext_commands.hpp"
#include "runtime/configuration/commands.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_service.hpp"
#include "session/chat_title.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tui/background_view.hpp"
#include "tui/commands.hpp"
#include "tui/context_view.hpp"
#include "tui/fields.hpp"
#include "tui/session_lock.hpp"
#include "tui/terminal_attach.hpp"
#include "tui/usage_view.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <future>
#include <iomanip>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>

// ---- Registry ----

static std::unordered_map<std::string, Command>& registry() {
    static std::unordered_map<std::string, Command> r;
    return r;
}

void register_command(const Command& cmd) {
    registry()[cmd.name] = cmd;
}

static std::vector<std::string> help_order() {
    return {
        "auth",   "chats", "new",      "context", "usage", "compact",  "models", "effort", "security", "config", "cwd",    "terminal",
        "skills", "mcps",  "commands", "rules",   "agent", "subagent", "report", "rename", "delete",   "safe",   "unsafe", "exit",
    };
}

static std::vector<std::string> sorted_command_names() {
    std::vector<std::string> names;
    std::set<std::string> seen;

    for (const auto& name : help_order()) {
        if (registry().count(name)) {
            names.push_back(name);
            seen.insert(name);
        }
    }

    std::vector<std::string> rest;
    for (const auto& [name, cmd] : registry()) {
        (void)cmd;
        if (!seen.count(name))
            rest.push_back(name);
    }
    const auto session = SessionManager::instance().get(active_chat());
    for (const auto& [name, command] : all_ext_commands(session ? session->cwd : "")) {
        (void)command;
        if (!seen.count(name) && std::find(rest.begin(), rest.end(), name) == rest.end())
            rest.push_back(name);
    }
    std::sort(rest.begin(), rest.end());
    names.insert(names.end(), rest.begin(), rest.end());
    return names;
}

static std::optional<std::string> command_token_for_input(const std::string& buf) {
    if (buf.empty() || buf[0] != '/')
        return std::nullopt;

    size_t end = 1;
    while (end < buf.size() && !std::isspace(static_cast<unsigned char>(buf[end])))
        ++end;

    if (end != buf.size())
        return std::nullopt;
    return buf.substr(1, end - 1);
}

static std::string format_agent_name(std::string name) {
    bool capitalize = true;
    for (char& ch : name) {
        if (ch == '-' || ch == '_') {
            ch = ' ';
            capitalize = true;
        } else if (std::isspace(static_cast<unsigned char>(ch)))
            capitalize = true;
        else if (capitalize) {
            ch = char(std::toupper(static_cast<unsigned char>(ch)));
            capitalize = false;
        }
    }
    return name;
}

std::string hint_for_input(const std::string& buf) {
    auto typed_token = command_token_for_input(buf);
    if (!typed_token)
        return "";
    const std::string& typed = *typed_token;

    if (typed.empty())
        return "<command>";

    std::map<std::string, std::string> descriptions;
    for (const auto& [name, cmd] : registry())
        descriptions[name] = cmd.description;
    const auto session = SessionManager::instance().get(active_chat());
    for (const auto& [name, cmd] : all_ext_commands(session ? session->cwd : "")) {
        descriptions[name] = cmd.description.empty() ? "User command: " + name : cmd.description;
    }
    std::string match, description;
    int count = 0;
    for (const auto& [name, text] : descriptions) {
        if (name.compare(0, typed.size(), typed) == 0) {
            match = name;
            description = text;
            ++count;
        }
    }
    return count == 1 ? match.substr(typed.size()) + "  - " + description : "";
}

std::vector<std::string> command_completions_for_input(const std::string& buf) {
    std::vector<std::string> completions;
    auto typed_token = command_token_for_input(buf);
    if (!typed_token)
        return completions;
    const std::string& typed = *typed_token;

    for (const auto& name : sorted_command_names()) {
        if (name.size() >= typed.size() && name.compare(0, typed.size(), typed) == 0)
            completions.push_back("/" + name);
    }
    return completions;
}

namespace {
thread_local bool live_snapshot_command = false;
}
bool command_available_while_running(const std::string& line) {
    std::istringstream input(line.size() > 0 ? line.substr(1) : "");
    std::string name;
    input >> name;
    const auto session = SessionManager::instance().get(active_chat());
    if (all_ext_commands(session ? session->cwd : "").count(name))
        return false; // Custom commands may execute tools or change history.
    return name == "chats" || name == "help" || name == "usage" || name == "context" || name == "terminal" || name == "terminals";
}
CommandResult dispatch_live_command(const std::string& line, json& messages, std::string& history_revision) {
    if (!command_available_while_running(line))
        return CommandResult::Continue;
    struct Restore {
        bool previous = live_snapshot_command;
        ~Restore() {
            live_snapshot_command = previous;
        }
    } restore;
    live_snapshot_command = true;
    return dispatch_command(line, messages, history_revision);
}

CommandResult dispatch_command(const std::string& line, json& messages, std::string& history_revision) {
    std::istringstream ss(line.substr(1));
    std::string name;
    ss >> name;
    std::string args;
    std::getline(ss >> std::ws, args);

    const auto session = SessionManager::instance().get(active_chat());
    RunContext context = current_run_context() ? *current_run_context() : RunContext{};
    if (session) {
        context.session_name = session->chat_name;
        context.working_directory = session->cwd;
    }
    RunContextScope scope(std::move(context));
    if (all_ext_commands(session ? session->cwd : "").count(name))
        return run_session_command(line, messages, true, &history_revision);
    auto it = registry().find(name);
    if (it == registry().end()) {
        std::cout << "Unknown command: /" << name << "  (try /help)\n";
        return CommandResult::Continue;
    }
    return it->second.fn(messages, args, history_revision);
}

#include "agent/subagent.hpp"
#include "auth/api_key_store.hpp"
#include "auth/codex_auth.hpp"
#include "auth/firecrawl_auth.hpp"
#include "auth/opencode_auth.hpp"
#include "config/agent_md.hpp"
#include "config/config.hpp"
#include "config/hooks.hpp"
#include "config/mcp.hpp"
#include "config/skills.hpp"
#include "hooks/hooks_runner.hpp"
#include "linenoise.h"
#include "remote/model_catalog.hpp"
#include "remote/provider_discovery.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/session_notices.hpp"
#include "session/chat_registry.hpp"
#include "session/chat_search.hpp"
#include "session/session.hpp"
#include "session/session_explain.hpp"
#include "tools/bash.hpp"
#include "tools/terminals.hpp"
#include "tui/colors.hpp"
#include "tui/selector.hpp"
#include "tui/session_print.hpp"
#include "tui/transcript.hpp"

struct HookRenderSuppressGuard {
    bool active = true;
    HookRenderSuppressGuard() {
        tui::push_hook_render_suppression();
    }
    ~HookRenderSuppressGuard() {
        release();
    }
    void release() {
        if (!active)
            return;
        tui::pop_hook_render_suppression();
        active = false;
    }
};

static std::vector<std::string> checked_names(const std::vector<std::string>& names, const std::vector<bool>& checked) {
    std::vector<std::string> out;
    for (size_t i = 0; i < names.size() && i < checked.size(); ++i)
        if (checked[i])
            out.push_back(names[i]);
    return out;
}

static std::vector<bool> checked_state(const std::vector<std::string>& names,
                                       const std::optional<std::vector<std::string>>& selected) {
    std::vector<bool> checked;
    checked.reserve(names.size());
    for (const auto& name : names) {
        checked.push_back(!selected || std::find(selected->begin(), selected->end(), name) != selected->end());
    }
    return checked;
}

static std::string spinner_frame() {
    static const std::vector<std::string> frames = {"✵", "✴", "✸", "✹", "✸", "✴"};
    using namespace std::chrono;
    auto ms = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    return frames[static_cast<size_t>((ms / 260) % frames.size())];
}

static std::string animated_ellipsis() {
    using namespace std::chrono;
    auto ms = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    return std::string(static_cast<size_t>((ms / 650) % 3) + 1, '.');
}

static std::string hook_listening_frame() {
    static const std::vector<std::string> frames = {"•", "∙", "•"};
    using namespace std::chrono;
    auto ms = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    return frames[static_cast<size_t>((ms / 650) % frames.size())];
}

static std::string compact_chat_title(const std::string& title) {
    constexpr size_t kMaxTitle = 36;
    if (title.size() <= kMaxTitle)
        return title;
    return title.substr(0, kMaxTitle - 3) + "…";
}

static std::string run_status_label(const RunInfo& run) {
    if (run.status == "needs_input" || !run.input_prompt.empty() || !run.input_options.empty())
        return "Needs input";
    if (run.status == "cancelling")
        return "Cancelling" + animated_ellipsis();
    return "Thinking" + animated_ellipsis();
}

static std::optional<RunInfo> active_run_for_chat(const std::string& chat) {
    std::optional<RunInfo> selected;
    for (const auto& run : RunRegistry::instance().snapshot()) {
        if (run.chat_name != chat)
            continue;
        if (!selected || run.updated_at_ms >= selected->updated_at_ms)
            selected = run;
    }
    return selected;
}

static bool cancel_chat_run(const std::string& chat) {
    auto run = active_run_for_chat(chat);
    if (!run || !run->cancellable)
        return false;
    return RunRegistry::instance().cancel(run->run_id);
}

static void toggle_chat_hooks(const ChatEntry& chat) {
    if (chat.transient || !chat.has_hooks)
        return;
    save_session_hooks_paused(chat.name, !chat.hooks_paused);
}

static std::optional<AgentDef> persisted_agent_for_chat(const std::string& chat) {
    auto [saved_name, saved_md] = load_session_agent(chat);
    if (!saved_name.empty())
        return load_agent_file(saved_name, load_session_cwd(chat));
    if (!saved_md.empty())
        return parse_agent_md(saved_md);
    return std::nullopt;
}

static void load_command_history(const std::string& name, json& messages, std::string& revision) {
    auto snapshot = load_chat_snapshot(name);
    messages = std::move(snapshot.messages);
    revision = std::move(snapshot.revision);
}

static std::pair<std::string, std::string> parse_agent_flag(const std::string& args) {
    std::istringstream in(args);
    std::string first;
    in >> first;
    if (first != "--agent")
        return {"", args};
    std::string agent;
    in >> agent;
    std::string rest;
    std::getline(in >> std::ws, rest);
    return {agent, rest};
}

static std::vector<tui::LiveSelectRow> chat_picker_rows(const std::vector<ChatEntry>& chats) {
    std::vector<tui::LiveSelectRow> display;
    for (const auto& chat : chats) {
        tui::LiveSelectRow row;
        if (chat.depth > 0) {
            row.prefix = std::string("  ") + (chat.last_child ? "└ " : "├ ");
            row.title = compact_chat_title(display_chat_title(chat.display_name));
        } else {
            row.title = compact_chat_title(display_chat_title(chat.display_name));
        }
        if (chat.kind == "subagent")
            row.title_color = tui::c(tui::kGray);
        if (chat.has_hooks) {
            row.marker = chat.hooks_paused ? "⚬" : hook_listening_frame();
            row.marker_color = tui::c(tui::kCyan);
        }
        if (chat.transient)
            row.suffix += "  (unsaved)";
        if (chat.active)
            row.suffix += "  (active)";
        row.bold = chat.active;

        std::string agent = chat.agent.empty() ? "Default" : chat.agent;
        row.chip = "[Agent: " + format_agent_name(agent) + "]";

        if (auto run = active_run_for_chat(chat.name)) {
            bool needs_input = run->status == "needs_input" || !run->input_prompt.empty() || !run->input_options.empty();
            row.status = spinner_frame() + " " + run_status_label(*run);
            if (needs_input)
                row.status_color = tui::c(tui::kWarn);
            else
                row.status_color = tui::c(tui::kBlue);
        }
        display.push_back(row);
    }
    return display;
}

// One picker serves --continue and /chats. Typing searches titles, projects
// and transcripts like GET /chats/search; Ctrl+Q switches between this project
// and all chats; Ctrl+X and Ctrl+S stop work or toggle hooks in place.
struct ChatPickerOptions {
    std::string title;
    std::string escape_hint;
    bool all = false;
    bool saved_only = false; // --continue offers resumable transcripts only.
    bool recent_first = false;
    std::string initial_query;
};

static std::optional<ChatEntry> pick_chat(ChatPickerOptions& options) {
    const std::string project = discover_project_root(nebula_workspace_root());
    // live_select_rows reports indices into the rows it last painted, which
    // can be one refresh older than `entries`; keep that list for lookups.
    std::vector<ChatEntry> entries, painted;
    auto load = [&] {
        auto next = chat_registry_snapshot();
        next.erase(std::remove_if(next.begin(), next.end(),
                                  [&](const auto& entry) {
                                      if (options.saved_only && !entry.saved)
                                          return true;
                                      // Unsaved sessions are live in this process, so in this project.
                                      return !options.all && entry.saved &&
                                             !session_belongs_to_project(
                                                 session_location(entry.parent_chat.empty() ? entry.name : entry.parent_chat),
                                                 project);
                                  }),
                   next.end());
        if (options.recent_first) {
            const auto recent = list_chats();
            std::stable_sort(next.begin(), next.end(), [&](const auto& a, const auto& b) {
                return std::find(recent.begin(), recent.end(), a.name) < std::find(recent.begin(), recent.end(), b.name);
            });
        }
        painted = std::move(entries);
        entries = nest_chat_entries(next, !options.recent_first);
        auto rows = chat_picker_rows(entries);
        for (size_t i = 0; i < entries.size(); ++i) {
            if (!entries[i].saved)
                continue;
            const auto location = session_location(entries[i].name);
            rows[i].suffix += !location.known ? "  (directory unknown)" : !location.available ? "  (directory missing)" : "";
        }
        if (rows.empty()) {
            tui::LiveSelectRow empty;
            empty.title = options.all ? "No saved chats." : "No chats in this project.";
            empty.title_color = tui::c(tui::kWhite);
            empty.selectable = false;
            rows.push_back(empty);
        }
        return rows;
    };
    auto prompt = [&] {
        return options.title + " - " + (options.all ? "All chats" : project) +
               "\n[Type to search · Enter open · Ctrl+Q scope · Ctrl+X stop working · Ctrl+S hooks · Esc " + options.escape_hint + "]";
    };

    // Cache search hits per query: the picker re-filters on every refresh.
    // Row labels still match, so unsaved chats the index skips stay findable.
    std::string searched_query;
    std::set<std::string> searched_names;
    auto match_chats = [&](const std::vector<tui::LiveSelectRow>& shown, const std::string& typed) {
        auto matches = tui::filter_rows(shown, typed);
        if (typed.find_first_not_of(" \t") == std::string::npos)
            return matches;
        if (typed != searched_query) {
            searched_query = typed;
            searched_names.clear();
            for (int offset = 0;; offset += 100) {
                const json page = search_chats(typed, 100, offset);
                for (const auto& hit : page["chats"])
                    searched_names.insert(hit.value("name", ""));
                if (page["chats"].size() < 100)
                    break;
            }
        }
        for (size_t i = 0; i < shown.size() && i < entries.size(); ++i)
            if (searched_names.count(entries[i].name))
                matches.push_back(static_cast<int>(i));
        // Label-only hits (including unsaved chats) need the same family
        // context as transcript hits returned by search_chats.
        std::set<std::string> families;
        for (int index : matches) {
            if (index < 0 || static_cast<size_t>(index) >= entries.size())
                continue;
            const auto& entry = entries[static_cast<size_t>(index)];
            families.insert(entry.parent_chat.empty() ? entry.name : entry.parent_chat);
        }
        for (size_t i = 0; i < shown.size() && i < entries.size(); ++i) {
            const auto& entry = entries[i];
            if (families.count(entry.parent_chat.empty() ? entry.name : entry.parent_chat))
                matches.push_back(static_cast<int>(i));
        }
        std::sort(matches.begin(), matches.end());
        matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
        return matches;
    };

    const auto result = tui::live_select_rows(
        prompt(), load, 120, 0, true,
        [&] {
            options.all = !options.all;
            return prompt();
        },
        [&](int index, char action) {
            // Actions run before the next refresh, so `entries` is what is painted.
            if (index < 0 || index >= int(entries.size()))
                return;
            const auto chosen = entries[size_t(index)];
            if (action == 's')
                toggle_chat_hooks(chosen);
            else if (action == 'x')
                cancel_chat_run(chosen.name);
        },
        {true, options.initial_query, match_chats});
    if (result.action != '\n' || result.index < 0 || result.index >= int(painted.size()))
        return std::nullopt;
    return painted[size_t(result.index)];
}

std::string choose_continue_chat() {
    HookRenderSuppressGuard suppress_hook_render;
    ChatPickerOptions options{"Continue", "new chat", false, true, true, ""};
    while (true) {
        const auto chosen = pick_chat(options);
        if (!chosen)
            return "";
        const std::string name = chosen->name;
        const auto location = session_location(name);
        if (location.known && !location.available) {
            std::cout << "Cannot open chat: saved directory is missing: " << location.cwd << "\n";
            continue;
        }
        if (!location.known)
            std::cout << "Legacy chat has no reliable directory; using " << nebula_workspace_root() << "\n";
        ensure_session_location(name);
        return name;
    }
}

CommandResult run_session_command(const std::string& line, json& messages, bool show_output, std::string* history_revision) {
    const std::string chat = active_chat();
    ChatLock lock;
    if (!chat.empty() && !has_scoped_active_chat() && !live_snapshot_command) {
        lock = tui::acquire_session_lock(chat, [] {
            return g_stop.load() || g_cancel.load();
        });
        if (!lock.owns_lock())
            return CommandResult::Continue;
    }
    const size_t previous_messages = messages.size();
    auto cancel_poll = [] {
        if (!linenoiseInputRoom())
            return false;
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (poll(&input, 1, 0) <= 0 || !(input.revents & POLLIN))
            return false;
        char key;
        if (read(STDIN_FILENO, &key, 1) != 1)
            return false;
        if (key == 3)
            return true;
        linenoiseBufferInput(&key, 1);
        return false;
    };
    auto result = nebula::runtime::dispatch_session_command(chat, line, messages, &g_cancel, cancel_poll);
    if (result.history_changed && !has_scoped_active_chat() && !is_transient_chat(chat)) {
        // Neutral commands append passive events; merge those into fresh
        // persisted history instead of replacing it with the TUI's old draft.
        update_chat(chat, [&](json& persisted) {
            for (size_t i = previous_messages; i < messages.size(); ++i)
                persisted.push_back(messages[i]);
        });
        if (history_revision)
            load_command_history(chat, messages, *history_revision);
        else
            messages = load_chat(chat);
    }
    if (show_output && line == "/context" && messages.size() > previous_messages && !has_scoped_active_chat())
        std::cout << "[synced " << messages.size() << " messages from disk]\n";
    // Hidden output still shows plain text, which is how a command reports a refusal or error.
    for (const auto& output : result.output) {
        if (!show_output && output.kind != "text")
            continue;
        if (output.kind == "field") {
            std::vector<std::string> values;
            for (size_t i = 0; i < output.values.size(); ++i) {
                if (output.label == "Files" && i > 0)
                    values.push_back(std::string(tui::c(tui::kGray)) + output.values[i] + tui::c(tui::kReset));
                else
                    values.push_back(tui::field_value(output.values[i]));
            }
            const bool agent_command = line == "/agent" || line.rfind("/agent ", 0) == 0;
            tui::print_fields(output.label, values, agent_command ? output.label.size() + 1 : 10);
        } else if (output.kind == "context")
            tui::render_context(result.data);
        else if (output.kind == "usage")
            tui::render_usage(result.data);
        else if (output.kind == "heading")
            std::cout << tui::c(tui::kGray) << output.label << tui::c(tui::kReset) << "\n";
        else if (output.kind == "list")
            std::cout << "  /" << std::left << std::setw(16) << output.label << tui::c(tui::kGray) << output.values.front()
                      << tui::c(tui::kReset) << "\n";
        else if (output.kind == "session") {
            auto session = SessionManager::instance().get_or_create(chat);
            print_session_info(chat, 0, load_config().value("port", 7777), session.agent, load_hooks());
        } else
            std::cout << output.label;
    }
    if (result.run_agent)
        messages.push_back({{"role", "user"}, {"content", result.user_message}});
    return result.run_agent ? CommandResult::RunAgent : CommandResult::Continue;
}

static void authenticate_mcp(const std::string& name) {
    const auto catalog = mcp_catalog();
    const auto entry = catalog.find(name);
    if (entry == catalog.end() || !entry->second.config.contains("url")) {
        std::cout << "Choose an HTTP MCP server: /mcps auth <name>\n";
        return;
    }
    httplib::Server callback;
    callback.new_task_queue = [] {
        return new httplib::ThreadPool(1);
    };
    const int port = callback.bind_to_any_port("127.0.0.1");
    if (port < 0) {
        std::cout << "Cannot start MCP login callback.\n";
        return;
    }
    json event;
    try {
        event = nebula::runtime::begin_mcp_authorization(name, entry->second.config,
                                                         "http://127.0.0.1:" + std::to_string(port) + "/callback");
    } catch (const std::exception& error) {
        std::cout << error.what() << "\n";
        return;
    }
    const auto state = event.at("state").get<std::string>();
    std::atomic<bool> done{false};
    std::string outcome;
    callback.Get("/callback", [&](const httplib::Request& request, httplib::Response& response) {
        if (request.get_param_value("state") != state) {
            response.status = 400;
            response.set_content("Invalid login state.", "text/plain");
            return;
        }
        try {
            if (request.has_param("error"))
                throw std::runtime_error("MCP login cancelled by the authorization server");
            (void)nebula::runtime::complete_mcp_authorization(state, request.get_param_value("code"));
            outcome = "MCP authorized: " + name;
        } catch (const std::exception& error) {
            outcome = error.what();
            response.status = 400;
        }
        response.set_content("Return to Nubols.", "text/plain");
        done.store(true);
    });
    std::thread listener([&] {
        callback.listen_after_bind();
    });
    callback.wait_until_ready(); // a stop() before it listens would be lost
    std::cout << "Open this URL to authorize " << name << ":\n"
              << event.at("authorization_url").get<std::string>() << "\nWaiting for login (Ctrl+C to cancel)...\n"
              << std::flush;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);
    while (!done.load() && !g_cancel.load() && !g_stop.load() && std::chrono::steady_clock::now() < deadline) {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (linenoiseInputRoom() && poll(&input, 1, 50) > 0 && (input.revents & POLLIN)) {
            char key;
            if (read(STDIN_FILENO, &key, 1) == 1) {
                if (key == 3)
                    break;
                linenoiseBufferInput(&key, 1);
            }
        } else
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    callback.stop();
    listener.join();
    nebula::runtime::cancel_mcp_authorization(state);
    if (!done.load())
        std::cout << "MCP login cancelled or timed out.\n";
    else {
        std::cout << outcome << "\n";
        if (outcome == "MCP authorized: " + name)
            (void)ensure_mcp_server(name);
    }
}

namespace {
std::mutex prefetch_mutex;
std::thread prefetch_thread;
std::atomic<bool> prefetch_running{false};
std::chrono::steady_clock::time_point prefetch_started{};
} // namespace

void prefetch_models() {
    // The sources cache for 5 minutes; refresh a little before that.
    const std::lock_guard lock(prefetch_mutex);
    const auto now = std::chrono::steady_clock::now();
    if (prefetch_running.load() ||
        (prefetch_started != std::chrono::steady_clock::time_point{} && now - prefetch_started < std::chrono::minutes(4)))
        return;
    if (prefetch_thread.joinable())
        prefetch_thread.join();
    prefetch_started = now;
    prefetch_running = true;
    prefetch_thread = std::thread([] {
        try {
            auto claude = std::async(std::launch::async, [] {
                return claude_cli_models(claude_cli_status());
            });
            auto chatgpt = std::async(std::launch::async, [] {
                return chatgpt_has_credentials() ? chatgpt_list_models(nullptr) : std::vector<CodexModelInfo>{};
            });
            discover_catalog_models(nullptr);
            claude.get();
            chatgpt.get();
        } catch (...) {
        }
        prefetch_running = false;
    });
}

void stop_model_prefetch() {
    const std::lock_guard lock(prefetch_mutex);
    if (prefetch_thread.joinable())
        prefetch_thread.join();
}

void register_builtin_commands() {
    register_command({"rules", "Inspect active rules and their sources",
                      [](json& messages, const std::string&, [[maybe_unused]] std::string& history_revision) {
                          return run_session_command("/rules", messages);
                      }});
    register_command({"new", "Start a new chat (current chat is saved)",
                      [](json& messages, const std::string&, [[maybe_unused]] std::string& history_revision) {
                          messages = json::array();
                          history_revision = "transient";
                          std::string chat = new_transient_chat_id();
                          set_active_chat(chat);
                          SessionManager::instance().get_or_create(chat);
                          int port = load_config().value("port", 7777);
                          print_banner();
                          print_session_info(chat, messages.size(), port, std::nullopt, load_hooks());
                          return CommandResult::Continue;
                      }});

    register_command({"fork", "Fork the current chat through its latest assistant message",
                      [](json& messages, const std::string&, std::string& history_revision) {
                          const auto current = active_chat();
                          if (current.empty() || is_transient_chat(current)) {
                              std::cout << "A saved assistant reply is required to fork.\n";
                              return CommandResult::Continue;
                          }
                          auto ownership = tui::acquire_session_lock(current, [] {
                              return g_stop.load() || g_cancel.load();
                          });
                          if (!ownership.owns_lock())
                              return CommandResult::Continue;
                          const auto snapshot = load_chat_snapshot(current);
                          size_t point = snapshot.messages.size();
                          while (point > 0) {
                              --point;
                              const auto role = snapshot.messages[point].value("role", "");
                              if (role == "assistant" || role == "tool_result")
                                  break;
                          }
                          if (snapshot.messages.empty() || (snapshot.messages[point].value("role", "") != "assistant" &&
                                                            snapshot.messages[point].value("role", "") != "tool_result")) {
                              std::cout << "No assistant message to fork yet.\n";
                              return CommandResult::Continue;
                          }
                          while (point + 1 < snapshot.messages.size()) {
                              const auto role = snapshot.messages[point + 1].value("role", "");
                              if (role != "tool_use" && role != "tool_result")
                                  break;
                              ++point;
                          }
                          const auto fork = fork_chat(current, point, snapshot.revision);
                          SessionManager::instance().get_or_create(fork);
                          set_active_chat(fork);
                          load_command_history(fork, messages, history_revision);
                          std::cout << "Forked '" << current << "' to '" << fork << "'.\n";
                          return CommandResult::Continue;
                      }});

    register_command({"chats", "Search and resume sessions: /chats [query]",
                      [](json& messages, const std::string& query, [[maybe_unused]] std::string& history_revision) {
                          HookRenderSuppressGuard suppress_hook_render;
                          ChatPickerOptions options{"Sessions", "to exit", true, false, false, query};
                          const auto picked = pick_chat(options);
                          if (!picked)
                              return CommandResult::Continue;
                          const ChatEntry& chosen_entry = *picked;
                          std::string chosen = chosen_entry.name;

                          bool same_chat = chosen_entry.active;
                          if (!chosen_entry.transient)
                              load_command_history(chosen, messages, history_revision);

                          if (same_chat) {
                              suppress_hook_render.release();
                              tui::flush_pending_hook_renders(chosen);
                              return CommandResult::Continue;
                          }

                          set_active_chat(chosen);
                          tui::discard_pending_hook_renders(chosen);
                          auto agent = chosen_entry.transient ? std::nullopt : persisted_agent_for_chat(chosen);
                          SessionManager::instance().get_or_create(chosen, agent);
                          if (agent)
                              SessionManager::instance().set_agent(chosen, *agent);
                          int port = load_config().value("port", 7777);
                          print_resume_context(chosen, messages);
                          print_session_info(chosen, messages.size(), port, agent, load_hooks());
                          suppress_hook_render.release();
                          return CommandResult::Continue;
                      }});

    register_command({"subagent", "Create an isolated subagent: /subagent [--agent name] <task>",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          auto [agent_name, task] = parse_agent_flag(args);
                          if (task.empty()) {
                              std::cout << "Usage: /subagent [--agent name] <task>\n";
                              return CommandResult::Continue;
                          }

                          std::string parent = active_chat();
                          if (parent.empty() || is_transient_chat(parent)) {
                              std::cout << "Subagents need a named parent chat first.\n";
                              return CommandResult::Continue;
                          }
                          SessionMeta parent_meta = load_session_meta(parent);
                          if (parent_meta.kind == "subagent") {
                              std::cout << "Subagents are limited to one level. Use /parent first.\n";
                              return CommandResult::Continue;
                          }

                          SessionMeta meta;
                          meta.kind = "subagent";
                          meta.parent_chat = parent;
                          meta.purpose = task;
                          meta.status = "working";

                          std::optional<AgentDef> agent;
                          if (!agent_name.empty()) {
                              agent = load_agent_file(agent_name);
                              if (!agent) {
                                  std::cout << "Agent not found: " << agent_name << "\n";
                                  return CommandResult::Continue;
                              }
                          } else {
                              agent = inherited_subagent_agent(parent);
                          }
                          json parent_messages = load_chat(parent);
                          messages = build_subagent_initial_messages(parent, task, &parent_messages);
                          const auto settings = subagent_initial_settings(parent, meta, agent, agent_name.empty());
                          const std::string child = create_subagent_chat("sub-" + subagent_slugify(task, "task"), messages, settings);
                          load_command_history(child, messages, history_revision);
                          SessionManager::instance().get_or_create(child);

                          set_active_chat(child);

                          tui::print_field("Subagent", child);
                          tui::print_field("Parent", parent);
                          tui::print_field("Agent", agent ? (agent->name.empty() ? "parent profile" : agent->name) : "default");
                          tui::print_field("Task", task);
                          std::cout << "Switched to subagent.\n";
                          int port = load_config().value("port", 7777);
                          print_session_info(child, messages.size(), port, agent, load_hooks());
                          return CommandResult::RunAgent;
                      }});

    register_command({"report", "Report subagent findings to the parent and switch back",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          std::string child = active_chat();
                          SessionMeta meta = load_session_meta(child);
                          if (meta.kind != "subagent" || meta.parent_chat.empty()) {
                              std::cout << "Current chat is not a subagent.\n";
                              return CommandResult::Continue;
                          }

                          std::string purpose = meta.purpose;
                          if (!args.empty())
                              purpose += "\nExtra report note: " + args;
                          auto result = RunService::report_subagent(child, meta.parent_chat, purpose, messages);
                          if (!result.outcome.completed() || result.text.empty()) {
                              std::cout << "Could not create subagent report.\n";
                              return CommandResult::Continue;
                          }

                          const std::string& report = result.text;
                          update_chat(meta.parent_chat, [&](json& parent_messages) {
                              parent_messages.push_back(
                                  {{"role", "assistant"}, {"content", "[subagent report: " + child + "]\n\n" + report}});
                          });

                          const auto updated = update_session_meta(child, [&](SessionMeta& current) {
                              current.status = "done";
                              current.summary = report;
                              current.terminal = true;
                          });
                          if (updated)
                              SessionManager::instance().set_meta(child, *updated);

                          set_active_chat(meta.parent_chat);
                          load_command_history(meta.parent_chat, messages, history_revision);
                          tui::print_field("Parent", meta.parent_chat);
                          int port = load_config().value("port", 7777);
                          print_session_info(meta.parent_chat, messages.size(), port, std::nullopt, load_hooks());
                          return CommandResult::Continue;
                      }});

    register_command({"delete", "Delete a saved chat: /delete <name>",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          if (args.empty()) {
                              std::cout << "Usage: /delete <name>\n";
                              return CommandResult::Continue;
                          }
                          terminals::close_chat(args);
                          drop_session_notices(args);
                          if (!delete_chat(args)) {
                              std::cout << "No chat named '" << args << "'\n";
                              return CommandResult::Continue;
                          }
                          if (active_chat() == args) {
                              messages = json::array();
                              history_revision = "transient";
                              clear_active_chat();
                          }
                          std::cout << tui::c(tui::kGray) << "Deleted '" << args << "'\n" << tui::c(tui::kReset);
                          return CommandResult::Continue;
                      }});

    register_command({"rename", "Rename the current chat: /rename <title>",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          // The title is what lists show; the chat keeps its key,
                          // so its terminals, notices and links stay attached.
                          const std::string title = user_chat_title(args);
                          if (title.empty()) {
                              std::cout << "Usage: /rename <title>\n";
                              return CommandResult::Continue;
                          }
                          std::string current = active_chat();
                          if (current.empty()) {
                              std::cout << "No active chat to rename.\n";
                              return CommandResult::Continue;
                          }
                          auto ownership = tui::acquire_session_lock(current, [] {
                              return g_stop.load() || g_cancel.load();
                          });
                          if (!ownership.owns_lock())
                              return CommandResult::Continue;
                          if (is_transient_chat(current)) {
                              // Saved now, under a key made from the title, as
                              // automatic naming does.
                              const std::string base = sanitize_chat_title(title);
                              std::string key = base;
                              for (int i = 2; key.empty() || chat_namespace_exists(key); ++i)
                                  key = (base.empty() ? std::string("chat") : base) + "_" + std::to_string(i);
                              try {
                                  const auto initial = SessionManager::instance().get_or_create(current);
                                  create_chat_snapshot(key, messages, nebula::runtime::initial_session_settings(initial), current);
                              } catch (const ChatHistoryConflict&) {
                                  std::cout << "Could not rename chat.\n";
                                  return CommandResult::Continue;
                              }
                              SessionManager::instance().rename(current, key);
                              terminals::rename_chat(current, key);
                              rename_session_notices(current, key);
                              tui::rename_foreground_events(current, key);
                              discard_transient_session_state(current);
                              set_active_chat(key);
                              load_command_history(key, messages, history_revision);
                              current = key;
                          }
                          const auto meta = update_session_meta(current, [&](SessionMeta& value) {
                              value.display_name = title;
                          });
                          if (!meta) {
                              std::cout << "Could not rename chat.\n";
                              return CommandResult::Continue;
                          }
                          SessionManager::instance().set_meta(current, *meta);
                          std::cout << tui::c(tui::kGray) << "Renamed to '" << title << "'\n" << tui::c(tui::kReset);
                          return CommandResult::Continue;
                      }});

    register_command({"usage", "Show daily usage: /usage [1d..3650d] [costs]",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          return run_session_command("/usage" + (args.empty() ? "" : " " + args), messages);
                      }});

    register_command(
        {"help", "Show available commands", [](json&, const std::string&, [[maybe_unused]] std::string& history_revision) {
             std::cout << tui::c(tui::kGray) << "Commands:" << tui::c(tui::kReset) << "\n";
             auto print_cmd = [](const std::string& name, const Command& cmd) {
                 std::cout << "  /" << std::left << std::setw(16) << name << tui::c(tui::kGray) << cmd.description
                           << tui::c(tui::kReset) << "\n";
             };

             for (const auto& name : help_order()) {
                 auto it = registry().find(name);
                 if (it == registry().end() || it->second.user_defined)
                     continue;
                 print_cmd(name, it->second);
             }

             return CommandResult::Continue;
         }});

    register_command(
        {"commands", "List user commands", [](json& messages, const std::string&, [[maybe_unused]] std::string& history_revision) {
             return run_session_command("/commands", messages);
         }});

    register_command({"exit", "Exit Nubols [Ctrl+C]", [](json&, const std::string&, [[maybe_unused]] std::string& history_revision) {
                          return CommandResult::Exit;
                      }});

    register_command({"safe", "Add a pattern to the safe list: /safe <pattern>",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          return run_session_command("/safe" + (args.empty() ? "" : " " + args), messages);
                      }});

    register_command({"unsafe", "Add a pattern to the unsafe list: /unsafe <pattern>",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          return run_session_command("/unsafe" + (args.empty() ? "" : " " + args), messages);
                      }});

    register_command({"agent", "Set the session agent: /agent <name|default> (no args shows current agent)",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          return run_session_command("/agent" + (args.empty() ? "" : " " + args), messages);
                      }});

    register_command({"agents", "List available agents",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          return run_session_command("/agents" + (args.empty() ? "" : " " + args), messages);
                      }});

    register_command({"security", "Set security mode: /security default|sandbox|full",
                      [](json&, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          std::string chat = active_chat();
                          if (chat.empty()) {
                              std::cout << "No active session.\n";
                              return CommandResult::Continue;
                          }

                          std::string chosen = args;
                          if (chosen.empty()) {
                              if (has_scoped_active_chat()) {
                                  std::cout << "Usage: /security default|sandbox|full\n";
                                  return CommandResult::Continue;
                              }
                              Session session = SessionManager::instance().get_or_create(chat);
                              const std::vector<std::string> names = {"Default", "Sandbox", "Full access"};
                              const std::vector<std::string> descriptions = {"agent permissions, unrestricted filesystem",
                                                                             "agent permissions, writes limited to workspace",
                                                                             "no approvals, unrestricted filesystem"};
                              std::vector<tui::LiveSelectRow> rows;
                              const int current = session.security_mode == SecurityMode::Default   ? 0
                                                  : session.security_mode == SecurityMode::Sandbox ? 1
                                                                                                   : 2;
                              for (size_t i = 0; i < names.size(); ++i) {
                                  tui::LiveSelectRow row;
                                  row.title = names[i];
                                  row.suffix = std::string(12 - names[i].size(), ' ') + descriptions[i];
                                  if (i == 1 && !nebula::platform::sandbox_supported())
                                      row.suffix = std::string(12 - names[i].size(), ' ') + "not available on this operating system";
                                  if (int(i) == current) {
                                      row.status = "[Current]";
                                      row.status_color = tui::c(tui::kWarn);
                                  }
                                  rows.push_back(std::move(row));
                              }
                              int index = tui::select_rows("Select security mode: [Esc to exit]", rows, /*print_selection=*/true, {},
                                                           nullptr, "Security");
                              if (index < 0)
                                  return CommandResult::Continue;
                              chosen = index == 0 ? "default" : index == 1 ? "sandbox" : "full";
                          }

                          // A picked mode is already shown by the picker; typed arguments print the result.
                          json unused = json::array();
                          return run_session_command("/security " + chosen, unused, !args.empty());
                      }});

    register_command({"terminal", "Terminals: /terminal [name [new [command] | kill]] (Esc twice returns)",
                      [](json&, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          tui::terminal_command(active_chat(), args);
                          return CommandResult::Continue;
                      }});

    register_command(
        {"terminals", "Alias for /terminal", [](json&, const std::string& args, [[maybe_unused]] std::string& history_revision) {
             tui::terminal_command(active_chat(), args);
             return CommandResult::Continue;
         }});

    register_command({"cwd", "Show session files or set the project directory: /cwd [path]",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          return run_session_command("/cwd" + (args.empty() ? "" : " " + args), messages, true, &history_revision);
                      }});

    register_command({"config", "Configure global defaults",
                      [](json& messages, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          if (!args.empty()) {
                              const auto result = run_session_command("/config " + args, messages);
                              tui::set_thinking_hidden(load_config().value("hide_thinking", false));
                              return result;
                          }
                          const auto chat = active_chat();
                          if (chat.empty())
                              return CommandResult::Continue;
                          const auto settings = nebula::runtime::dispatch_session_command(chat, "/config", messages).data;
                          const auto compact_value =
                              std::max(100000LL, settings.value("auto_compact_tokens", 250000LL) / 10000 * 10000);
                          const auto budget_value = std::clamp(settings.value("token_budget_tokens", 1000000LL), 50000LL, 5000000LL);
                          std::vector<tui::SettingRow> original(8);
                          original[0].label = "Auto-compact";
                          original[0].enabled = settings.value("auto_compact", true);
                          original[0].numeric = true;
                          original[0].value = compact_value;
                          original[0].minimum = 100000;
                          original[0].step = 10000;
                          original[1].label = "Hooks";
                          original[1].enabled = settings.value("hooks", true);
                          original[2].label = "Token budget";
                          original[2].enabled = settings.value("token_budget_enabled", false);
                          original[2].numeric = true;
                          original[2].value = budget_value;
                          original[2].minimum = 50000;
                          original[2].maximum = 5000000;
                          original[2].step = 50000;
                          original[3].label = "Scroll chat on turn end";
                          original[3].enabled = settings.value("scroll_chat_on_turn_end", false);
                          original[4].label = "Full conversation screen";
                          original[4].enabled = settings.value("conversation_screen", false);
                          original[5].label = "Security";
                          original[5].choices = {"default", "sandbox", "full"};
                          const auto security = settings.value("security_mode", "default");
                          original[5].value = security == "full" ? 2 : security == "sandbox" ? 1 : 0;
                          original[6].label = "Hide thinking";
                          original[6].enabled = settings.value("hide_thinking", false);
                          original[7].label = "Subagents";
                          original[7].enabled = settings.value("subagents", false);
                          const auto selected =
                              tui::settings_select("Global config (↕) [Space toggle · ←/→ adjust · Esc to exit]:", original);
                          std::string command = "/config";
                          if (selected[0].enabled != original[0].enabled)
                              command += std::string(" auto-compact ") + (selected[0].enabled ? "on" : "off");
                          if (selected[1].enabled != original[1].enabled)
                              command += std::string(" hooks ") + (selected[1].enabled ? "on" : "off");
                          if (selected[2].enabled != original[2].enabled)
                              command += std::string(" token-budget ") + (selected[2].enabled ? "on" : "off");
                          if (selected[3].enabled != original[3].enabled)
                              command += std::string(" scroll-chat-on-turn-end ") + (selected[3].enabled ? "on" : "off");
                          if (selected[4].enabled != original[4].enabled)
                              command += std::string(" conversation-screen ") + (selected[4].enabled ? "on" : "off");
                          if (selected[5].value != original[5].value)
                              command += " security " + selected[5].choices.at(static_cast<size_t>(selected[5].value));
                          if (selected[6].enabled != original[6].enabled)
                              command += std::string(" hide-thinking ") + (selected[6].enabled ? "on" : "off");
                          if (selected[7].enabled != original[7].enabled)
                              command += std::string(" subagents ") + (selected[7].enabled ? "on" : "off");
                          if (selected[0].value != original[0].value)
                              command += " compact-tokens " + std::to_string(selected[0].value);
                          if (selected[2].value != original[2].value)
                              command += " budget-tokens " + std::to_string(selected[2].value);
                          if (command != "/config")
                              run_session_command(command, messages);
                          tui::set_thinking_hidden(load_config().value("hide_thinking", false));
                          return CommandResult::Continue;
                      }});

    register_command({"skills", "Select skills exposed in this session",
                      [](json&, const std::string&, [[maybe_unused]] std::string& history_revision) {
                          std::string chat = active_chat();
                          if (chat.empty()) {
                              std::cout << "No active session.\n";
                              return CommandResult::Continue;
                          }

                          std::vector<std::string> names;
                          const auto current = SessionManager::instance().get(chat);
                          for (auto& [name, _] : all_skills(current ? current->cwd : ""))
                              names.push_back(name);
                          if (names.empty()) {
                              std::cout << "No skills loaded.\n";
                              return CommandResult::Continue;
                          }

                          Session sess = SessionManager::instance().get_or_create(chat);
                          std::vector<bool> selected = tui::multi_select("Select skills (↕) [Space to toggle · Esc to exit]:", names,
                                                                         checked_state(names, sess.selected_skills));

                          sess.selected_skills = checked_names(names, selected);
                          nebula::runtime::configure_capability_selection(chat, "skills", sess.selected_skills);
                          return CommandResult::Continue;
                      }});

    register_command({"mcps", "Select MCP servers; /mcps auth <name> to sign in",
                      [](json&, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          if (args.rfind("auth ", 0) == 0) {
                              authenticate_mcp(args.substr(5));
                              return CommandResult::Continue;
                          }
                          std::string chat = active_chat();
                          if (chat.empty()) {
                              std::cout << "No active session.\n";
                              return CommandResult::Continue;
                          }

                          std::vector<std::string> names;
                          for (auto& [name, _] : mcp_catalog())
                              names.push_back(name);
                          if (names.empty()) {
                              std::cout << "No MCP servers configured.\n";
                              return CommandResult::Continue;
                          }

                          Session sess = SessionManager::instance().get_or_create(chat);
                          std::vector<bool> selected = tui::multi_select("Select MCPs (↕) [Space to toggle · Esc to exit]:", names,
                                                                         checked_state(names, sess.selected_mcps));

                          sess.selected_mcps = checked_names(names, selected);
                          sess.loaded_mcps = *sess.selected_mcps;
                          for (const auto& name : sess.loaded_mcps)
                              ensure_mcp_server(name);
                          nebula::runtime::configure_capability_selection(chat, "mcps", sess.selected_mcps);
                          SessionManager::instance().update(chat, [&](Session& live) {
                              live.loaded_mcps = sess.loaded_mcps;
                          });
                          save_session_loaded_mcps(chat, sess.loaded_mcps);
                          return CommandResult::Continue;
                      }});

    register_command(
        {"auth", "Sign in to a provider: /auth chatgpt|claude|opencode|openrouter|ollama|firecrawl",
         [](json&, const std::string& args, [[maybe_unused]] std::string& history_revision) {
             // Every sign-in first reports an existing one and asks before
             // replacing it, defaulting to No. Cancelling at any later step
             // keeps the existing sign-in, exactly like answering No.
             auto keep_existing = [](const std::string& status) {
                 std::cout << status << "\n";
                 const int choice =
                     tui::select("Sign in again? [Esc keeps it]", {"No, keep the current sign-in", "Yes, sign in again"}, true);
                 if (choice == 1)
                     return false;
                 std::cout << "Kept the current sign-in.\n";
                 return true;
             };
             // API keys are typed masked and never enter command history.
             auto read_key = [](const char* prompt) -> std::optional<std::string> {
                 struct MaskGuard {
                     MaskGuard() {
                         linenoiseMaskModeEnable();
                     }
                     ~MaskGuard() {
                         linenoiseMaskModeDisable();
                     }
                 };
                 char* raw = nullptr;
                 {
                     MaskGuard masked;
                     raw = linenoise(prompt);
                 }
                 std::cout << "\n";
                 if (!raw) {
                     std::cout << "Authentication cancelled.\n";
                     return std::nullopt;
                 }
                 std::string key(raw);
                 linenoiseFree(raw);
                 if (key.empty()) {
                     std::cout << "No key entered; nothing changed.\n";
                     return std::nullopt;
                 }
                 return key;
             };
             // Names where an active key comes from, following docs/environment.md.
             auto key_source = [](const std::string& stored, const char* env_name, const std::string& active) {
                 if (!stored.empty())
                     return std::string("saved with /auth");
                 const char* env = std::getenv(env_name);
                 if (env && *env)
                     return std::string("from ") + env_name;
                 return active.empty() ? std::string() : std::string("from configuration");
             };

             static std::string chatgpt_flow;
             if (args == "chatgpt") {
                 if (chatgpt_has_credentials() && keep_existing("ChatGPT is already connected."))
                     return CommandResult::Continue;
                 const auto result = chatgpt_oauth_login();
                 if (result.authorization_url.empty()) {
                     std::cout << result.message << "\n";
                 } else {
                     chatgpt_flow = result.flow_id;
                     std::cout << "Finish sign-in in your browser. To cancel, run /auth chatgpt cancel.\n";
                 }
                 return CommandResult::Continue;
             }
             if (args == "chatgpt cancel") {
                 if (!chatgpt_flow.empty())
                     chatgpt_browser_login_cancel(chatgpt_flow);
                 return CommandResult::Continue;
             }
             if (args == "claude") {
                 const auto status = claude_cli_status().value("status", "");
                 if (status == "missing") {
                     std::cout << "Install Claude Code from https://code.claude.com/docs/en/setup, then run /auth claude again.\n";
                     return CommandResult::Continue;
                 }
                 if (status == "unavailable") {
                     std::cout << "Claude Code is available in local Nubols.\n";
                     return CommandResult::Continue;
                 }
                 if (status == "connected" && keep_existing("Claude Code is already connected."))
                     return CommandResult::Continue;
                 if (status != "connected" && status != "signed_out") {
                     std::cout << "Couldn't read Claude Code sign-in status. Run claude auth status in your terminal.\n";
                     return CommandResult::Continue;
                 }
                 // Claude Code owns its login; run it on this terminal.
                 const auto executable = claude_cli_executable();
                 std::cout << "Starting claude auth login…\n" << std::flush;
                 const pid_t child = fork();
                 if (child == 0) {
                     signal(SIGINT, SIG_DFL);
                     signal(SIGTERM, SIG_DFL);
                     execl(executable.c_str(), executable.c_str(), "auth", "login", static_cast<char*>(nullptr));
                     _exit(127);
                 }
                 if (child > 0) {
                     // Ctrl+C belongs to the login while it runs.
                     struct sigaction ignore {
                     }, previous{};
                     ignore.sa_handler = SIG_IGN;
                     sigemptyset(&ignore.sa_mask);
                     sigaction(SIGINT, &ignore, &previous);
                     int child_status = 0;
                     while (waitpid(child, &child_status, 0) < 0 && errno == EINTR) {
                     }
                     sigaction(SIGINT, &previous, nullptr);
                 }
                 claude_cli_forget_status();
                 if (claude_cli_status().value("status", "") == "connected")
                     std::cout << "Claude Code connected. Use /models to choose a Claude model.\n";
                 else
                     std::cout << "Claude Code is not signed in. Run /auth claude to try again.\n";
                 return CommandResult::Continue;
             }
             if (args == "opencode") {
                 const auto active = config_get_api_key("opencode-go");
                 if (!active.empty()) {
                     auto source = key_source(opencode_api_key(), "NUBOLS_OPENCODE_GO_API_KEY", active);
                     if (source == "from configuration" && std::getenv("NUBOLS_OPENCODE_GO_KEY_FILE"))
                         source = "from NUBOLS_OPENCODE_GO_KEY_FILE or configuration";
                     if (keep_existing("An OpenCode Go key is already configured (" + source + ")."))
                         return CommandResult::Continue;
                 }
                 const auto key = read_key("OpenCode API key: ");
                 if (!key)
                     return CommandResult::Continue;
                 if (!opencode_save_api_key(*key)) {
                     std::cout << "Could not save the OpenCode API key.\n";
                     return CommandResult::Continue;
                 }
                 std::cout << "OpenCode API key saved. Use /models to choose an OpenCode model.\n";
                 return CommandResult::Continue;
             }
             if (args == "firecrawl") {
                 const auto active = firecrawl_api_key();
                 if (!active.empty() &&
                     keep_existing("A Firecrawl key is already configured (" +
                                   key_source(firecrawl_stored_api_key(), "NUBOLS_FIRECRAWL_API_KEY", active) + ")."))
                     return CommandResult::Continue;
                 std::cout << "Web search and fetch use Firecrawl. Get a free API key at https://firecrawl.dev.\n";
                 const auto key = read_key("Firecrawl API key: ");
                 if (!key)
                     return CommandResult::Continue;
                 if (!firecrawl_save_api_key(*key)) {
                     std::cout << "Could not save the Firecrawl API key.\n";
                     return CommandResult::Continue;
                 }
                 std::cout << "Firecrawl API key saved. Web search and fetch will use it.\n";
                 return CommandResult::Continue;
             }
             if (args == "openrouter") {
                 const auto active = config_get_api_key("openrouter");
                 if (!active.empty() &&
                     keep_existing("An OpenRouter key is already configured (" +
                                   key_source(stored_api_key("openrouter"), "NUBOLS_OPENROUTER_API_KEY", active) + ")."))
                     return CommandResult::Continue;
                 std::cout << "Create an API key at https://openrouter.ai/settings/keys.\n";
                 const auto key = read_key("OpenRouter API key: ");
                 if (!key)
                     return CommandResult::Continue;
                 if (!save_api_key("openrouter", *key)) {
                     std::cout << "Could not save the OpenRouter API key.\n";
                     return CommandResult::Continue;
                 }
                 std::cout << "OpenRouter API key saved. Use /models to choose an OpenRouter model.\n";
                 return CommandResult::Continue;
             }
             if (args == "ollama") {
                 // Ollama has no sign-in: report whether the server answers.
                 std::string problem;
                 const auto models = discover_provider_models("ollama", &problem);
                 const auto base = ollama_base_url();
                 if (!models.empty())
                     std::cout << "Ollama is running at " << base << " with " << models.size()
                               << (models.size() == 1 ? " model" : " models") << ". Use /models to choose one.\n";
                 else if (!problem.empty())
                     std::cout << "Ollama at " << base << " did not list models: " << problem << "\n";
                 else
                     std::cout << "Ollama is not running at " << base
                               << ". Start it with ollama serve, or set NUBOLS_OLLAMA_BASE_URL.\n";
                 return CommandResult::Continue;
             }
             std::cout << "Usage: /auth chatgpt|claude|opencode|openrouter|ollama|firecrawl\n";
             return CommandResult::Continue;
         }});

    register_command(
        {"models", "List and switch available models", [](json&, const std::string&, [[maybe_unused]] std::string& history_revision) {
             json cfg = load_config();
             std::string provider = cfg.value("provider", "");
             if (provider == "codex")
                 provider = "openai-chatgpt";
             const std::string current = config_get_model();
             std::string chat = active_chat();
             json runtime = chat.empty() ? json::object() : load_session_runtime(chat);
             const std::string session_model = runtime.value("model", "");

             // Discovery sources are independent network/process calls; overlap them.
             auto claude_future = std::async(std::launch::async, [] {
                 return claude_cli_models(claude_cli_status());
             });
             std::string chatgpt_error;
             auto chatgpt_future = std::async(std::launch::async, [&] {
                 return chatgpt_has_credentials() ? chatgpt_list_models(&chatgpt_error) : std::vector<CodexModelInfo>{};
             });
             std::vector<std::string> catalog_warnings;
             auto catalog_future = std::async(std::launch::async, [&] {
                 return discover_catalog_models(&catalog_warnings);
             });
             std::vector<RuntimeModelInfo> built_in_models = built_in_runtime_models();
             const auto claude = claude_future.get();
             built_in_models.insert(built_in_models.end(), claude.begin(), claude.end());
             for (const auto& model : chatgpt_future.get()) {
                 if (auto route = infer_provider_model_route("openai-chatgpt", model.slug)) {
                     route->display_name = model.display_name;
                     built_in_models.push_back(std::move(*route));
                 }
             }
             if (!chatgpt_error.empty())
                 std::cout << "[warn] " << chatgpt_error << "\n";
             auto catalog_models = catalog_future.get();
             built_in_models.insert(built_in_models.end(), catalog_models.begin(), catalog_models.end());
             if (built_in_models.empty()) {
                 // Nothing to choose from: no provider is set up yet.
                 std::cout << tui::c(tui::kError) << "Configure a provider with /auth" << tui::c(tui::kReset) << "\n";
                 return CommandResult::Continue;
             }
             for (const auto& warning : catalog_warnings)
                 std::cout << "[warn] " << warning << "\n";
             {
                 std::vector<std::pair<std::string, std::string>> names;
                 for (const auto& model : built_in_models)
                     names.emplace_back(model.slug, model.display_name);
                 remember_model_names(names);
             }

             struct ModelChoice {
                 std::string provider;
                 std::string url;
                 std::string model;
                 bool clear_override = false;
                 std::string effort = "";
                 std::vector<std::string> efforts = {};
                 bool effort_changed = false;
             };

             std::vector<tui::LiveSelectRow> display;
             std::vector<ModelChoice> choices;
             auto provider_name = [](const std::string& id) {
                 if (id == "claude-agent")
                     return std::string("Claude Code");
                 if (auto definition = find_provider(id))
                     return definition->display_name;
                 return id;
             };
             auto mark = [&](tui::LiveSelectRow& row, const ModelChoice& choice) {
                 row.status.clear();
                 row.status_color.clear();
                 if (choice.clear_override) {
                     row.status = "[Default]";
                     row.status_color = tui::c(tui::kWarn);
                 } else if (choice.model == session_model && choice.provider == runtime.value("provider", "")) {
                     row.status = "[Current]";
                     row.status_color = tui::c(tui::kGray);
                 }
             };
             auto append = [&](std::string name, ModelChoice choice) {
                 tui::LiveSelectRow row;
                 row.title = std::move(name);
                 row.title_color = tui::c(tui::kWhite);
                 row.suffix = provider_name(choice.provider);
                 choice.efforts = reasoning_efforts_for(choice.model);
                 const auto selected_session = SessionManager::instance().get(chat);
                 choice.effort = selected_session ? selected_session->effective_reasoning_effort()
                                                  : nebula::runtime::configuration_defaults().value("reasoning_effort", "medium");
                 if (!choice.efforts.empty()) {
                     if (std::find(choice.efforts.begin(), choice.efforts.end(), choice.effort) == choice.efforts.end())
                         choice.effort = choice.efforts.front();
                     row.chip = choice.effort;
                 }
                 mark(row, choice);
                 display.push_back(std::move(row));
                 choices.push_back(std::move(choice));
             };
             const auto default_slug = provider == "openai-chatgpt" && current.rfind("codex/", 0) == 0 ? current.substr(6) : current;
             auto is_default_model = [&](const RuntimeModelInfo& model) {
                 return model.provider == provider && (model.slug == default_slug || model.slug == provider + "/" + default_slug);
             };
             if (!current.empty()) {
                 const auto model = std::find_if(built_in_models.begin(), built_in_models.end(), is_default_model);
                 const auto name = model != built_in_models.end() && !model->display_name.empty() ? model->display_name : current;
                 append(name, {provider, cfg.value("url", ""), current, true});
             }
             for (const auto& model : built_in_models) {
                 if (is_default_model(model))
                     continue;
                 append(model.display_name.empty() ? model.slug : model.display_name, {model.provider, model.url, model.slug, false});
             }
             size_t name_width = 0;
             for (const auto& row : display)
                 name_width = std::max(name_width, linenoiseDisplayWidth(row.title.data(), row.title.size()));
             for (auto& row : display) {
                 const size_t width = linenoiseDisplayWidth(row.title.data(), row.title.size());
                 row.suffix = std::string(name_width - width + 2, ' ') + row.suffix;
             }

             // Ctrl+D saves the highlighted model as the default and keeps the
             // picker open: it moves to the top Default row and the previous
             // default takes its place. Messages wait until the picker closes.
             std::string saved_default;
             std::string notice;
             auto set_default = [&](int index, char action) {
                 if (index < 0 || index >= int(choices.size()))
                     return;
                 auto& item = choices[static_cast<size_t>(index)];
                 if ((action == '<' || action == '>') && !item.efforts.empty()) {
                     const auto at = std::find(item.efforts.begin(), item.efforts.end(), item.effort);
                     const auto count = static_cast<int>(item.efforts.size());
                     const auto offset = at == item.efforts.end() ? 0 : static_cast<int>(at - item.efforts.begin());
                     item.effort = item.efforts[static_cast<size_t>((offset + (action == '<' ? count - 1 : 1)) % count)];
                     item.effort_changed = true;
                     display[static_cast<size_t>(index)].chip = item.effort;
                     return;
                 }
                 if (action != 'd' || (item.clear_override && !item.effort_changed))
                     return;
                 const auto chosen = item;
                 try {
                     // The endpoint stays in config.json; model and effort go on the Default agent.
                     update_config([&](json& config) {
                         config["provider"] = chosen.provider;
                         config["url"] = chosen.url;
                         // The discovered route supplies its own protocol.
                         config.erase("protocol");
                     });
                     nebula::runtime::update_default_agent([&](AgentDef& agent) {
                         agent.model = chosen.model;
                         if (!chosen.efforts.empty())
                             agent.reasoning_effort = chosen.effort;
                     });
                 } catch (const std::exception&) {
                     notice = "Could not save the default model.";
                     return;
                 }
                 saved_default = display[size_t(index)].title;
                 if (load_config().value("provider", "") != chosen.provider) {
                     notice = "This project's configuration still takes precedence.";
                     return;
                 }
                 notice.clear();
                 if (const char* env = std::getenv("NUBOLS_MODEL"); env && *env && chosen.model != env)
                     notice = "Saved. NUBOLS_MODEL is set in the environment and still overrides the saved default.";
                 if (!choices.empty() && choices.front().clear_override) {
                     choices.front().clear_override = false;
                     std::swap(choices.front(), choices[size_t(index)]);
                     std::swap(display.front(), display[size_t(index)]);
                 } else {
                     std::rotate(choices.begin(), choices.begin() + index, choices.begin() + index + 1);
                     std::rotate(display.begin(), display.begin() + index, display.begin() + index + 1);
                 }
                 choices.front().clear_override = true;
                 for (size_t i = 0; i < display.size(); ++i)
                     mark(display[i], choices[i]);
             };
             const auto result =
                 tui::live_select_rows("Models (↕) [Type to search · ←/→ effort · Enter select · Ctrl+D set default · Esc to exit]:",
                                       [&] {
                                           return display;
                                       },
                                       120, 0, false, {}, set_default, {true, "", {}});
             if (!saved_default.empty())
                 tui::print_field("Default model", saved_default);
             if (!notice.empty())
                 std::cout << notice << "\n";
             const int idx = result.index;
             if (idx < 0 || result.action != '\n')
                 return CommandResult::Continue;
             const ModelChoice& choice = choices[static_cast<size_t>(idx)];

             if (chat.empty()) {
                 std::cout << "No active session.\n";
                 return CommandResult::Continue;
             }

             if (choice.clear_override) {
                 nebula::runtime::configure_model_selection(chat, "", "", "");
             } else {
                 nebula::runtime::configure_model_selection(chat, choice.provider, choice.url, choice.model);
             }
             if (choice.effort_changed)
                 nebula::runtime::configure_session(chat, {{"reasoning_effort", choice.effort}});
             tui::print_field("Model", display[static_cast<size_t>(idx)].title);
             return CommandResult::Continue;
         }});

    register_command({"effort", "Set reasoning effort: /effort <effort-level> (no args = list available)",
                      [](json&, const std::string& args, [[maybe_unused]] std::string& history_revision) {
                          std::string chat = active_chat();
                          if (chat.empty()) {
                              std::cout << "No active session.\n";
                              return CommandResult::Continue;
                          }

                          json cfg = load_config();
                          json runtime = load_session_runtime(chat);

                          std::string chosen = args;
                          if (chosen.empty()) {
                              if (has_scoped_active_chat()) {
                                  std::cout << "Usage: /effort none|minimal|low|medium|high|xhigh|max|default\n";
                                  return CommandResult::Continue;
                              }
                              std::string current = runtime.value("reasoning_effort", "");
                              std::string inherited = nebula::runtime::configuration_defaults().value("reasoning_effort", "medium");
                              if (auto session = SessionManager::instance().get(chat)) {
                                  session->reasoning_effort.clear();
                                  inherited = session->effective_reasoning_effort();
                              }
                              static const std::vector<std::string> values = {"default", "none", "minimal", "low",
                                                                              "medium",  "high", "xhigh",   "max"};
                              std::vector<tui::LiveSelectRow> rows;
                              for (const auto& effort : values) {
                                  tui::LiveSelectRow row;
                                  row.title = effort == "default" ? "Default" : effort;
                                  if (effort == "default")
                                      row.suffix = "  " + inherited;
                                  if ((effort == "default" && current.empty()) || effort == current) {
                                      row.status = "[Current]";
                                      row.status_color = tui::c(tui::kWarn);
                                  }
                                  rows.push_back(std::move(row));
                              }
                              std::string saved;
                              const auto result = tui::live_select_rows(
                                  "Effort (↕) [Enter select · Ctrl+D set default · Esc to exit]:",
                                  [&] {
                                      return rows;
                                  },
                                  120, 0, false, {},
                                  [&](int index, char action) {
                                      if (action != 'd' || index <= 0 || index >= static_cast<int>(values.size()))
                                          return;
                                      const auto applied = nebula::runtime::configure_defaults({{"reasoning_effort", values[index]}});
                                      if (applied.contains("error")) {
                                          saved = applied["error"].get<std::string>();
                                          return;
                                      }
                                      rows[0].suffix = "  " + values[index];
                                      saved = "Default effort: " + values[index];
                                  },
                                  {true, "", {}});
                              if (!saved.empty())
                                  std::cout << saved << "\n";
                              if (result.index < 0 || result.action != '\n')
                                  return CommandResult::Continue;
                              // One line records the choice, as other pickers do.
                              const auto& picked = rows[static_cast<size_t>(result.index)];
                              std::cout << tui::c(tui::kGray) << "Effort  " << tui::c(tui::kReset) << tui::c(tui::kWhite)
                                        << picked.title << tui::c(tui::kReset) << tui::c(tui::kGray) << picked.suffix
                                        << tui::c(tui::kReset) << "\n";
                              chosen = values[static_cast<size_t>(result.index)];
                          }

                          json unused = json::array();
                          return run_session_command("/effort " + chosen, unused, !args.empty());
                      }});
}
