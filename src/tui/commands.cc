#include "tui/commands.hpp"
#include "client/callback_listener.hpp"
#include "client/connections.hpp"
#include "tui/app.hpp"
#include "tui/background_view.hpp"
#include "tui/chat.hpp"
#include "tui/colors.hpp"
#include "tui/context_view.hpp"
#include "tui/fields.hpp"
#include "tui/interrupt.hpp"
#include "tui/prompt_marker.hpp"
#include "tui/runtime.hpp"
#include "tui/selector.hpp"
#include "tui/session_print.hpp"
#include "tui/shell.hpp"
#include "tui/terminal_attach.hpp"
#include "tui/transcript.hpp"
#include "tui/usage_view.hpp"

#include "platform/process.hpp"
#include "platform/terminal.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <future>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <unordered_map>

extern "C" {
#include "linenoise.h"
}

using nebula::client::route;
using nebula::client::RuntimeError;
using tui::ChatView;
using tui::interrupted;
using tui::open_chat;
using tui::unsaved_chat;

// The user's own commands in the open chat's project. The editor asks on every
// key, so non-fresh reads return the cache and refresh off the input thread.
static std::map<std::string, std::string> user_commands(bool fresh = false) {
    struct Cache {
        std::mutex mutex;
        std::string chat;
        std::map<std::string, std::string> commands;
        std::chrono::steady_clock::time_point read_at{};
        bool refreshing = false;
    };
    static Cache& cache = *new Cache();
    const auto current = open_chat();
    const auto key = tui::active + "/" + current;
    const auto now = std::chrono::steady_clock::now();
    if (!fresh) {
        std::map<std::string, std::string> cached;
        bool start_refresh = false;
        {
            std::lock_guard<std::mutex> lock(cache.mutex);
            if (cache.chat == key)
                cached = cache.commands;
            if (!cache.refreshing && (cache.chat != key || now - cache.read_at >= std::chrono::seconds(10))) {
                cache.refreshing = true;
                start_refresh = true;
            }
        }
        if (start_refresh && !current.empty()) {
            tui::command_lookup =
                std::async(std::launch::async, [current, key, client = tui::runtime_connections.at(tui::active).client] {
                    std::map<std::string, std::string> found;
                    bool ok = false;
                    try {
                        const auto listed = client->get(route({"frontend", "chats", current, "commands"}), {}, [] {
                            return tui::closing.load();
                        });
                        for (const auto& command : listed.at("commands"))
                            found[command.at("name")] = command.at("description");
                        ok = true;
                    } catch (const std::exception&) {
                    }
                    std::lock_guard<std::mutex> lock(cache.mutex);
                    if (ok) {
                        cache.chat = key;
                        cache.commands = std::move(found);
                        cache.read_at = std::chrono::steady_clock::now();
                    }
                    cache.refreshing = false;
                });
        } else if (start_refresh) {
            std::lock_guard<std::mutex> lock(cache.mutex);
            cache.refreshing = false;
        }
        return cached;
    }
    std::map<std::string, std::string> found;
    const auto listed = tui::runtime().get(route({"frontend", "chats", current, "commands"}));
    for (const auto& command : listed.at("commands"))
        found[command.at("name")] = command.at("description");
    std::lock_guard<std::mutex> lock(cache.mutex);
    cache.chat = key;
    cache.commands = found;
    cache.read_at = std::chrono::steady_clock::now();
    return found;
}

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
        "auth",   "chats",  "new",      "context", "usage",  "compact",  "models", "effort", "security",
        "config", "cwd",    "terminal", "skills",  "mcps",   "commands", "rules",  "agent",  "subagent",
        "report", "rename", "delete",   "safe",    "unsafe", "connect",  "exit",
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
    for (const auto& [name, description] : user_commands()) {
        (void)description;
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
    for (const auto& [name, text] : user_commands())
        descriptions[name] = text.empty() ? "User command: " + name : text;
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
// Commands given during a turn read the saved chat instead of waiting for it.
bool during_turn = false;
} // namespace
bool command_available_while_running(const std::string& line) {
    std::istringstream input(line.size() > 0 ? line.substr(1) : "");
    std::string name;
    input >> name;
    if (user_commands(true).count(name))
        return false; // Custom commands may execute tools or change history.
    return name == "chats" || name == "help" || name == "usage" || name == "context" || name == "terminal" || name == "terminals";
}
void dispatch_live_command(const std::string& line) {
    struct Restore {
        ~Restore() {
            during_turn = false;
        }
    } restore;
    during_turn = true;
    ChatView ignored;
    dispatch_command(line, ignored);
}

CommandResult dispatch_command(const std::string& line, ChatView& view) {
    std::istringstream ss(line.substr(1));
    std::string name;
    ss >> name;
    std::string args;
    std::getline(ss >> std::ws, args);

    if (user_commands(true).count(name))
        return run_session_command(line, view);
    auto it = registry().find(name);
    if (it == registry().end()) {
        std::cout << "Unknown command: /" << name << "  (try /help)\n";
        return CommandResult::Continue;
    }
    return it->second.fn(view, args);
}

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

// `selected` is a list of names, or null when everything is on.
static std::vector<bool> checked_state(const std::vector<std::string>& names, const json& selected) {
    std::vector<bool> checked;
    checked.reserve(names.size());
    for (const auto& name : names)
        checked.push_back(selected.is_null() || std::find(selected.begin(), selected.end(), name) != selected.end());
    return checked;
}

static std::string spinner_frame() {
    static const std::vector<std::string> frames = {"|", "/", "-", "\\"};
    using namespace std::chrono;
    auto ms = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    return frames[static_cast<size_t>((ms / 150) % frames.size())];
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

static bool run_needs_input(const json& run) {
    return run.value("status", "") == "needs_input" || !run.value("input_prompt", "").empty() ||
           !run.value("input_options", json::array()).empty();
}

static std::string run_status_label(const json& run) {
    if (run_needs_input(run))
        return "Needs input";
    if (run.value("status", "") == "cancelling")
        return "Cancelling" + animated_ellipsis();
    return "Thinking" + animated_ellipsis();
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

static std::vector<tui::LiveSelectRow> chat_picker_rows(const std::vector<json>& chats) {
    std::vector<tui::LiveSelectRow> display;
    for (const auto& chat : chats) {
        tui::LiveSelectRow row;
        const bool active = chat.value("active", false);
        if (chat.value("depth", 0) > 0)
            row.prefix = std::string("  ") + (chat.value("last_child", true) ? "└ " : "├ ");
        row.title = chat.value("title", "");
        if (chat.value("kind", "") == "subagent")
            row.title_color = tui::c(tui::kGray);
        if (chat.value("has_hooks", false)) {
            row.marker = chat.value("hooks_paused", false) ? "⚬" : hook_listening_frame();
            row.marker_color = tui::c(tui::kCyan);
        }
        if (chat.value("transient", false))
            row.suffix += "  (unsaved)";
        if (active)
            row.suffix += "  (active)";
        row.bold = active;
        row.chip = "[Agent: " + format_agent_name(chat.value("agent", "Default")) + "]";
        if (const auto run = chat.value("run", json()); run.is_object()) {
            row.status = spinner_frame() + " " + run_status_label(run);
            row.status_color = run_needs_input(run) ? tui::c(tui::kWarn) : tui::c(tui::kBlue);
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

static void open_browser(const std::string& url) {
    (void)nebula::platform::open_url(url);
}

// Where the key a provider uses comes from, "" without one.
static std::string key_source(const std::string& path) {
    return tui::runtime().get(path).value("source", "");
}
static bool save_key(const std::string& path, const std::string& key) {
    try {
        tui::runtime().post(path, {{"api_key", key}});
        return true;
    } catch (const RuntimeError& error) {
        if (error.status == 0)
            throw;
        return false;
    }
}

// One line typed at a prompt; nothing when cancelled. Keys are masked and
// never enter the command history.
static std::optional<std::string> read_prompt_line(const std::string& prompt, bool masked = false) {
    if (masked)
        linenoiseMaskModeEnable();
    char* raw = linenoise(prompt.c_str());
    if (masked) {
        linenoiseMaskModeDisable();
        std::cout << "\n";
    }
    if (!raw)
        return std::nullopt;
    std::string value(raw);
    linenoiseFree(raw);
    return value;
}

static std::string runtime_display_name(const std::string& id);

// The form for a provider, one prompt per field, as when adding a connection.
// `values` has the current ones; Enter keeps them. False when cancelled.
static bool ask_provider_fields(const json& type, json& values) {
    const bool saved_key = values.value("has_key", false);
    const auto name = read_prompt_line("Name (" + values.value("name", type.at("title").get<std::string>()) + "): ");
    if (!name)
        return false;
    if (!name->empty())
        values["name"] = *name;
    for (const auto& field : type.at("fields")) {
        const std::string id = field.at("id"), kind = field.at("kind"), label = field.at("label");
        if (field.contains("when")) {
            bool shown = true;
            for (const auto& [key, wanted] : field["when"].items())
                shown = shown && values.contains(key) && values[key] == wanted;
            if (!shown)
                continue;
        }
        if (kind == "choice") {
            std::vector<tui::LiveSelectRow> rows;
            const auto& options = field.at("options");
            const auto current = values.contains(id) ? values[id] : options.front().at("value");
            // The one in use comes first, so Enter keeps it.
            std::vector<json> ordered;
            for (const auto& option : options)
                ordered.insert(option.at("value") == current ? ordered.begin() : ordered.end(), option);
            for (const auto& option : ordered) {
                tui::LiveSelectRow row;
                row.title = option.at("label");
                rows.push_back(std::move(row));
            }
            const int picked = tui::select_rows(label, rows, true, {}, nullptr, label, "Enter select · Esc to cancel");
            if (picked < 0)
                return false;
            values[id] = ordered[static_cast<size_t>(picked)].at("value");
            continue;
        }
        std::string shown;
        if (kind == "key") {
            shown = saved_key || values.contains(id) ? "Enter keeps the saved key" : "";
        } else if (values.contains(id)) {
            const auto& value = values[id];
            if (value.is_array())
                for (const auto& item : value)
                    shown += (shown.empty() ? "" : ", ") + item.get<std::string>();
            else
                shown = value.is_string() ? value.get<std::string>() : value.dump();
        }
        if (shown.empty()) {
            const std::string example = field.at("placeholder");
            shown = field.at("required").get<bool>() ? example : example.empty() ? "optional" : "optional; " + example;
        }
        const auto value = read_prompt_line(label + (shown.empty() ? "" : " (" + shown + ")") + ": ", kind == "key");
        if (!value)
            return false;
        // "-" empties an optional field that has a value.
        if (*value == "-" && !field.at("required").get<bool>())
            values[id] = "";
        else if (!value->empty())
            values[id] = *value;
    }
    return true;
}

// Asks for the fields, tests them and saves. `values` has an "id" when editing.
static void edit_provider(const json& type, json values) {
    while (ask_provider_fields(type, values)) {
        const std::string id = values.value("id", "");
        const std::string name = values.value("name", type.at("title").get<std::string>());
        std::string problem;
        json tested;
        tui::print_status("Provider", name, "testing…");
        try {
            tested = tui::runtime().post("/providers/test", values);
            if (!tested.value("ok", false))
                problem = tested.value("error", "The test failed.");
        } catch (const RuntimeError& error) {
            if (error.status == 0)
                throw;
            problem = error.what();
        }
        int next = 1;
        if (!problem.empty()) {
            std::cout << tui::c(tui::kError) << problem << tui::c(tui::kReset) << "\n";
            next = tui::select("This provider did not work yet.", {"Change the details", "Save it anyway", "Cancel"}, false);
        }
        if (next == 0)
            continue;
        if (next != 1)
            break;
        try {
            const auto saved =
                id.empty() ? tui::runtime().post("/providers", values) : tui::runtime().put(route({"providers", id}), values);
            const auto count = tested.value("models", json::array()).size();
            tui::print_status("Provider", saved.at("name"),
                              problem.empty()
                                  ? "saved · " + std::to_string(count) + (count == 1 ? " model" : " models") + " · /models to choose"
                                  : "saved without a working test");
            return;
        } catch (const RuntimeError& error) {
            if (error.status == 0)
                throw;
            std::cout << tui::c(tui::kError) << error.what() << tui::c(tui::kReset) << "\n";
        }
    }
    tui::print_status("Provider", "unchanged", "", tui::kGray);
}

static void add_provider() {
    const auto types = tui::runtime().get("/providers").at("types");
    size_t width = 0;
    for (const auto& type : types)
        width = std::max(width, type.at("title").get<std::string>().size());
    std::vector<tui::LiveSelectRow> rows;
    for (const auto& type : types) {
        tui::LiveSelectRow row;
        row.title = type.at("title");
        row.suffix = std::string(width - row.title.size() + 2, ' ') + type.at("description").get<std::string>();
        rows.push_back(std::move(row));
    }
    const int kind = tui::select_rows("Add provider", rows, false, {}, nullptr, {}, "Enter select · Esc back");
    if (kind < 0)
        return tui::print_status("Provider", "unchanged", "", tui::kGray);
    const auto& type = types.at(static_cast<size_t>(kind));
    if (type.at("id") == "custom" && tui::active != "local")
        std::cout << "Addresses are seen from " << runtime_display_name(tui::active) << ": localhost is that machine, not this one.\n";
    edit_provider(type, {{"type", type.at("id")}});
}

static void manage_provider(const json& provider, const json& types) {
    const std::string id = provider.at("id"), name = provider.at("name");
    std::vector<tui::LiveSelectRow> rows(3);
    rows[0].title = "Edit";
    rows[1].title = "Test connection";
    rows[2].title = "Remove";
    const int action = tui::select_rows(name, rows, false, {}, nullptr, {}, "Enter select · Esc back");
    if (action == 0) {
        for (const auto& type : types)
            if (type.at("id") == provider.at("type"))
                return edit_provider(type, provider);
    } else if (action == 1) {
        tui::print_status("Provider", name, "testing…");
        const auto tested = tui::runtime().post("/providers/test", {{"id", id}});
        if (tested.value("ok", false))
            tui::print_status("Provider", name, tested.at("model").get<std::string>() + " answered");
        else
            std::cout << tui::c(tui::kError) << tested.value("error", "The test failed.") << tui::c(tui::kReset) << "\n";
        return;
    } else if (action == 2) {
        if (tui::select("Remove " + name + "? Chats that use it need another model.", {"No, keep it", "Yes, remove it"}, false) == 1) {
            tui::runtime().remove(route({"providers", id}));
            return tui::print_status("Provider", name, "removed");
        }
    }
    tui::print_status("Provider", "unchanged", "", tui::kGray);
}

static std::string runtime_display_name(const std::string& id) {
    if (id.empty() || id == "local")
        return "Local";
    if (id == "cloud")
        return "Cloud";
    return id;
}

static std::string scoped_title(const std::string& name) {
    return name + " · " + runtime_display_name(tui::active);
}

static std::vector<std::string> connected_runtime_ids() {
    std::vector<std::string> ids;
    if (tui::runtime_connections.count("local"))
        ids.push_back("local");
    for (const auto& [id, _] : tui::runtime_connections) {
        if (id != "local")
            ids.push_back(id);
    }
    if (ids.empty())
        ids.push_back(tui::active.empty() ? "local" : tui::active);
    return ids;
}

static std::optional<json> pick_chat(ChatPickerOptions& options) {
    if (tui::on_follow_saved)
        tui::on_follow_saved();
    const auto runtime_ids = connected_runtime_ids();
    size_t rt_idx = 0;
    for (size_t i = 0; i < runtime_ids.size(); ++i) {
        if (runtime_ids[i] == tui::active) {
            rt_idx = i;
            break;
        }
    }
    auto current_rt = [&]() -> const std::string& {
        return runtime_ids[rt_idx];
    };
    auto current_client = [&]() -> const nebula::client::RuntimeClient& {
        auto it = tui::runtime_connections.find(current_rt());
        return it != tui::runtime_connections.end() && it->second.client ? *it->second.client : tui::runtime();
    };
    auto current_chat_for = [&](const std::string& id) -> std::string {
        if (id == tui::active)
            return open_chat();
        auto it = tui::runtime_connections.find(id);
        return it != tui::runtime_connections.end() ? it->second.chat : std::string{};
    };
    std::map<std::string, std::string> project_by_rt;
    auto make_query = [&](const std::string& rt_id) {
        nebula::client::Query query = {{"view", "selection"}, {"details", "false"}};
        // The shared local runtime serves other folders too: this terminal's project.
        if (rt_id == "local" && !tui::local_folder().empty())
            query.emplace_back("cwd", tui::local_folder());
        if (!options.all)
            query.emplace_back("scope", "project");
        if (options.saved_only)
            query.emplace_back("saved", "true");
        if (options.recent_first)
            query.emplace_back("order", "recent");
        query.emplace_back("current", current_chat_for(rt_id));
        return query;
    };
    auto annotate = [](json result, const std::string& rt_id) {
        auto& chats = result.at("chats");
        for (auto& chat : chats) {
            chat["_runtime"] = rt_id;
            if (rt_id != tui::active)
                chat["active"] = false;
        }
        return result;
    };
    auto fetch_sync = [&] {
        // A copy: runtime_ids can change while this refresh runs.
        const std::string rt_id = current_rt(); // NOLINT(performance-unnecessary-copy-initialization)
        auto result = annotate(current_client().get("/chats", make_query(rt_id)), rt_id);
        project_by_rt[rt_id] = result.value("runtime_project", std::string{});
        return result;
    };

    struct AsyncRefresh {
        std::atomic<bool> stop{false};
        std::future<json> future;
        std::string rt_id;
        bool scope_all = false;
        void cancel() {
            stop = true;
            if (future.valid())
                future.wait();
            stop = false;
        }
        ~AsyncRefresh() {
            cancel();
        }
    } bg_refresh;

    auto selection = fetch_sync();
    auto last_fetch = std::chrono::steady_clock::now();
    bool need_sync = false;
    bool force_bg = false;
    // live_select_rows reports indices into the rows it last painted, which
    // can be one refresh older than `entries`; keep that list for lookups.
    std::vector<json> entries = selection.at("chats").get<std::vector<json>>();
    std::vector<json> painted = entries;
    auto load = [&] {
        // A copy: runtime_ids can change while this refresh runs.
        const std::string rt_id = current_rt(); // NOLINT(performance-unnecessary-copy-initialization)
        const auto now = std::chrono::steady_clock::now();
        if (need_sync) {
            need_sync = false;
            force_bg = false;
            bg_refresh.cancel();
            try {
                selection = fetch_sync();
                entries = selection.at("chats").get<std::vector<json>>();
            } catch (const std::exception&) {
                entries.clear();
            }
            last_fetch = now;
        } else {
            if (bg_refresh.future.valid() && bg_refresh.future.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
                auto fresh = bg_refresh.future.get();
                if (fresh.is_object() && fresh.contains("chats") && bg_refresh.rt_id == rt_id && bg_refresh.scope_all == options.all) {
                    project_by_rt[rt_id] = fresh.value("runtime_project", project_by_rt[rt_id]);
                    entries = fresh.at("chats").get<std::vector<json>>();
                }
                last_fetch = now;
            }
            const auto poll_interval = rt_id == "local" ? std::chrono::milliseconds(400) : std::chrono::milliseconds(1000);
            if (!bg_refresh.future.valid() && (force_bg || now - last_fetch >= poll_interval)) {
                force_bg = false;
                auto it = tui::runtime_connections.find(rt_id);
                if (it != tui::runtime_connections.end() && it->second.client) {
                    bg_refresh.rt_id = rt_id;
                    bg_refresh.scope_all = options.all;
                    auto client = it->second.client;
                    auto query = make_query(rt_id);
                    bg_refresh.future = std::async(std::launch::async, [client, query, rt_id, annotate, &bg_refresh]() -> json {
                        try {
                            auto res = client->get("/chats", query, [&] {
                                return bg_refresh.stop.load();
                            });
                            return annotate(std::move(res), rt_id);
                        } catch (const std::exception&) {
                            return json(nullptr);
                        }
                    });
                }
            }
        }
        painted = entries;
        auto rows = chat_picker_rows(entries);
        for (size_t i = 0; i < entries.size(); ++i) {
            if (!entries[i].value("saved", false))
                continue;
            rows[i].suffix += !entries[i].value("directory_known", false)       ? "  (directory unknown)"
                              : !entries[i].value("directory_available", false) ? "  (directory missing)"
                                                                                : "";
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
        // A copy: runtime_ids can change while this refresh runs.
        const std::string rt_id = current_rt(); // NOLINT(performance-unnecessary-copy-initialization)
        const std::string proj = project_by_rt[rt_id].empty() ? "All chats" : project_by_rt[rt_id];
        return options.title + " " + (options.all ? "All chats" : proj) + " · Runtime " + runtime_display_name(rt_id) + " (" +
               std::to_string(rt_idx + 1) + "/" + std::to_string(runtime_ids.size()) + ")";
    };

    // Cache search hits per query: the picker re-filters on every refresh.
    // Row labels still match, so unsaved chats the index skips stay findable.
    std::string searched_query;
    std::string searched_rt;
    std::set<std::string> searched_names;
    auto match_chats = [&](const std::vector<tui::LiveSelectRow>& shown, const std::string& typed) {
        auto matches = tui::filter_rows(shown, typed);
        if (typed.find_first_not_of(" \t") == std::string::npos)
            return matches;
        // A copy: runtime_ids can change while this refresh runs.
        const std::string rt_id = current_rt(); // NOLINT(performance-unnecessary-copy-initialization)
        if (typed != searched_query || rt_id != searched_rt) {
            searched_query = typed;
            searched_rt = rt_id;
            searched_names.clear();
            try {
                for (int offset = 0;; offset += 100) {
                    const json page =
                        current_client().get("/chats/search", {{"q", typed}, {"limit", "100"}, {"offset", std::to_string(offset)}});
                    for (const auto& hit : page["chats"])
                        searched_names.insert(hit.value("name", ""));
                    if (page["chats"].size() < 100)
                        break;
                }
            } catch (const std::exception&) {
            }
        }
        for (size_t i = 0; i < shown.size() && i < entries.size(); ++i)
            if (searched_names.count(entries[i].value("name", "")))
                matches.push_back(static_cast<int>(i));
        // Label-only hits (including unsaved chats) need the same family
        // context as transcript hits returned by search_chats.
        auto family = [](const json& entry) {
            return entry.at("_runtime").get<std::string>() + "/" +
                   (entry.at("parent_chat").is_string() ? entry.at("parent_chat").get<std::string>() : entry.value("name", ""));
        };
        std::set<std::string> families;
        for (int index : matches) {
            if (index < 0 || static_cast<size_t>(index) >= entries.size())
                continue;
            families.insert(family(entries[static_cast<size_t>(index)]));
        }
        for (size_t i = 0; i < shown.size() && i < entries.size(); ++i) {
            if (families.count(family(entries[i])))
                matches.push_back(static_cast<int>(i));
        }
        std::sort(matches.begin(), matches.end());
        matches.erase(std::unique(matches.begin(), matches.end()), matches.end());
        return matches;
    };

    const std::string hints = std::string(runtime_ids.size() > 1 ? "←/→ runtime · " : "") +
                              "Enter open · Ctrl+Q scope · Ctrl+X stop · Ctrl+S hooks · Esc " + options.escape_hint;
    const auto result = tui::live_select_rows(
        prompt(), load, 120, 0, true,
        [&] {
            options.all = !options.all;
            need_sync = true;
            return prompt();
        },
        [&](int index, char action) {
            if ((action == '<' || action == '>') && runtime_ids.size() > 1) {
                rt_idx = action == '<' ? (rt_idx + runtime_ids.size() - 1) % runtime_ids.size() : (rt_idx + 1) % runtime_ids.size();
                searched_query.clear();
                searched_rt.clear();
                searched_names.clear();
                need_sync = true;
                return;
            }
            // Actions run before the next refresh, so `entries` is what is painted.
            if (index < 0 || index >= int(entries.size()))
                return;
            const auto chosen = entries[size_t(index)];
            const auto id = chosen.at("_runtime").get<std::string>();
            const auto& owner = *tui::runtime_connections.at(id).client;
            const auto run = chosen.value("run", json());
            try {
                if (action == 's' && !chosen.value("transient", false) && chosen.value("has_hooks", false)) {
                    owner.put(route({"chat", chosen.at("name"), "hooks"}), {{"paused", !chosen.value("hooks_paused", false)}});
                    need_sync = true;
                } else if (action == 'x' && run.is_object() && run.value("cancellable", false)) {
                    owner.post(route({"runs", run.at("id"), "cancel"}));
                    need_sync = true;
                }
            } catch (const RuntimeError&) {
                // It ended or was deleted meanwhile; the next refresh shows it.
            }
        },
        {true, options.initial_query, match_chats, {}, hints, {}, 11, prompt});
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
        const std::string name = chosen->at("name");
        try {
            // A chat with no folder yet takes this terminal's.
            json resume = json::object();
            if (tui::active == "local" && !tui::local_folder().empty())
                resume["cwd"] = tui::local_folder();
            const auto opened = tui::runtime().post(route({"chat", name, "resume"}), resume);
            if (opened.value("legacy", false))
                std::cout << "Legacy chat has no reliable directory; using " << opened.value("cwd", "") << "\n";
            return name;
        } catch (const RuntimeError& error) {
            if (error.body.value("error", "") != "directory_missing")
                throw;
            std::cout << "Cannot open chat: saved directory is missing: " << error.body.value("cwd", "") << "\n";
        }
    }
}

// Ctrl+C while a command runs; other keys wait for the next prompt.
static bool interrupt_typed() {
    if (!linenoiseInputRoom())
        return false;
    char key = 0;
    if (nebula::platform::read_stdin_timeout(&key, 1, 0) != 1)
        return false;
    if (key == 3)
        return true;
    linenoiseBufferInput(&key, 1);
    return false;
}

// Waits for a command without leaving the keyboard unread. Stopping it lets
// it say what it did until then.
static json wait_for_command(const std::string& chat, const std::string& line, bool snapshot) {
    static int sequence = 0;
    const std::string id = "tui-" + std::to_string(nebula::platform::process_id()) + "-" + std::to_string(++sequence);
    auto answer = std::async(std::launch::async, [&] {
        return tui::runtime().request("POST", route({"frontend", "chats", chat, "commands"}),
                                      {{"id", id}, {"message", line}, {"snapshot", snapshot}}, [] {
                                          return false;
                                      });
    });
    bool stopped = false;
    while (answer.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) {
        if (stopped || !(interrupted() || interrupt_typed()))
            continue;
        try {
            tui::runtime().remove(route({"frontend", "commands", id}));
            stopped = true;
        } catch (const RuntimeError&) {
            // It has not started yet, or it has just ended.
            tui::interrupt.store(true);
        }
    }
    return answer.get();
}

CommandResult run_session_command(const std::string& line, ChatView& view, bool show_output) {
    const std::string chat = open_chat();
    const size_t previous_messages = view.messages.size();
    const json result = wait_for_command(chat, line, during_turn);
    if (result.value("cancelled", false))
        return CommandResult::Continue;
    if (result.value("history_changed", false) && !during_turn)
        view.load(chat);
    if (show_output && line == "/context" && view.messages.size() > previous_messages)
        std::cout << "[synced " << view.messages.size() << " messages from disk]\n";
    // Hidden output still shows plain text, which is how a command reports a refusal or error.
    for (const auto& output : result.at("output")) {
        const std::string kind = output.at("kind"), label = output.at("label");
        const auto texts = output.at("values").get<std::vector<std::string>>();
        if (!show_output && kind != "text")
            continue;
        if (kind == "field") {
            std::vector<std::string> values;
            for (size_t i = 0; i < texts.size(); ++i) {
                if (label == "Files" && i > 0)
                    values.push_back(std::string(tui::c(tui::kGray)) + texts[i] + tui::c(tui::kReset));
                else
                    values.push_back(tui::field_value(texts[i]));
            }
            const bool agent_command = line == "/agent" || line.rfind("/agent ", 0) == 0;
            tui::print_fields(label, values, agent_command ? label.size() + 1 : 10);
        } else if (kind == "context")
            tui::render_context(result.at("data"));
        else if (kind == "usage")
            tui::render_usage(result.at("data"));
        else if (kind == "heading")
            std::cout << tui::c(tui::kGray) << label << tui::c(tui::kReset) << "\n";
        else if (kind == "list")
            std::cout << "  /" << std::left << std::setw(16) << label << tui::c(tui::kGray) << texts.front() << tui::c(tui::kReset)
                      << "\n";
        else if (kind == "session")
            print_session_info(tui::chat_info(chat, "session"));
        else
            std::cout << label;
    }
    if (!result.at("run_agent").get<bool>())
        return CommandResult::Continue;
    view.add_message(result.at("message"));
    return CommandResult::RunAgent;
}

static void authenticate_mcp(const std::string& name) {
    std::optional<nebula::client::CallbackListener> callback;
    try {
        callback.emplace();
    } catch (const std::exception&) {
        std::cout << "Cannot start MCP login callback.\n";
        return;
    }
    json login;
    try {
        login = tui::runtime().post(route({"mcps", name, "auth"}), {{"chat", open_chat()}, {"redirect_uri", callback->url()}});
    } catch (const RuntimeError& error) {
        if (error.status == 404)
            std::cout << "Choose an HTTP MCP server: /mcps auth <name>\n";
        else
            std::cout << error.what() << "\n";
        return;
    }
    const std::string state = login.at("state");
    callback->expect(state);
    const std::string auth_url = login.at("authorization_url").get<std::string>();
    if (tui::remote_prompt.empty())
        open_browser(auth_url);
    tui::BrowserAuthOptions auth_opts;
    auth_opts.title = name + " sign-in";
    auth_opts.url = auth_url;
    auth_opts.wait_label = "Waiting for authorization";
    auth_opts.poll_interval_ms = 100;
    const auto wait_status = tui::wait_for_browser_auth(auth_opts, [&]() {
        if (interrupted())
            return tui::BrowserAuthPoll::Failed;
        return callback->answer() ? tui::BrowserAuthPoll::Done : tui::BrowserAuthPoll::Pending;
    });
    const auto answer = wait_status == tui::BrowserAuthStatus::Done ? callback->answer() : std::nullopt;
    callback.reset();
    try {
        if (answer && !answer->refused) {
            tui::runtime().post("/mcps/auth/callback", {{"state", state}, {"code", answer->code}, {"connect", true}});
            std::cout << "MCP authorized: " << name << "\n";
            return;
        }
        tui::runtime().post("/mcps/auth/callback", {{"state", state}, {"error", "cancelled"}});
        std::cout << (answer                                            ? "MCP login cancelled by the authorization server.\n"
                      : wait_status == tui::BrowserAuthStatus::TimedOut ? "MCP login timed out.\n"
                                                                        : "MCP login cancelled.\n");
    } catch (const RuntimeError& error) {
        std::cout << error.what() << "\n";
    }
}

void register_builtin_commands() {
    register_command({"rules", "Inspect active rules and their sources", [](ChatView& view, const std::string&) {
                          return run_session_command("/rules", view);
                      }});
    register_command(
        {"new", "Start a new chat: /new [runtime] [cwd]", [](ChatView& view, const std::string& args) {
             std::string target_rt = tui::active;
             std::string target_cwd;
             auto trim = [](std::string s) {
                 while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
                     s.erase(0, 1);
                 while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
                     s.pop_back();
                 return s;
             };
             const std::string clean_args = trim(args);
             if (!clean_args.empty()) {
                 std::istringstream in(clean_args);
                 std::string first;
                 in >> first;
                 std::string rest;
                 std::getline(in, rest);
                 rest = trim(rest);
                 if (tui::runtime_connections.count(first)) {
                     target_rt = first;
                     target_cwd = rest;
                 } else {
                     target_cwd = clean_args;
                 }
             } else if (tui::runtime_connections.size() > 1 && nebula::platform::is_stdin_tty() && nebula::platform::is_stdout_tty()) {
                 const auto runtime_ids = connected_runtime_ids();
                 std::vector<tui::LiveSelectRow> rows;
                 for (const auto& id : runtime_ids) {
                     tui::LiveSelectRow row;
                     row.title = runtime_display_name(id);
                     row.suffix = std::string(18 > row.title.size() ? 18 - row.title.size() : 2, ' ');
                     if (id == tui::active) {
                         row.status = "Current";
                         row.status_color = tui::c(tui::kWarn);
                     } else {
                         row.status = "Connected";
                         row.status_color = tui::c(tui::kSuccess);
                     }
                     rows.push_back(std::move(row));
                 }
                 const int picked =
                     tui::select_rows("New chat · Select runtime", rows, false, {}, nullptr, {}, "Enter select · Esc cancel");
                 if (picked < 0) {
                     tui::print_status("Chat", "cancelled", "", tui::kGray);
                     return CommandResult::Continue;
                 }
                 target_rt = runtime_ids[static_cast<size_t>(picked)];
                 std::string default_dir;
                 try {
                     const auto& client = *tui::runtime_connections.at(target_rt).client;
                     nebula::client::Query query = {{"view", "selection"}, {"details", "false"}};
                     if (target_rt == "local" && !tui::local_folder().empty())
                         query.emplace_back("cwd", tui::local_folder());
                     default_dir = client.get("/chats", query).value("runtime_project", "");
                 } catch (const std::exception&) {
                 }
                 if (!default_dir.empty())
                     linenoiseSetInitialText(default_dir.c_str());
                 char* raw = linenoise("Directory (Enter to confirm): ");
                 std::cout << "\n";
                 if (!raw) {
                     tui::print_status("Chat", "cancelled", "", tui::kGray);
                     return CommandResult::Continue;
                 }
                 target_cwd = trim(std::string(raw));
                 linenoiseFree(raw);
                 if (target_cwd == default_dir)
                     target_cwd.clear();
             }
             if (target_rt != tui::active) {
                 tui::next_connection = target_rt;
                 tui::new_chat_on_switch = true;
                 tui::new_chat_cwd = target_cwd;
                 tui::print_status("Chat", "new", runtime_display_name(target_rt));
                 return CommandResult::Exit;
             }
             view.clear();
             const std::string chat = tui::new_unsaved_chat();
             tui::show_chat(chat);
             if (!target_cwd.empty()) {
                 try {
                     tui::runtime().post(route({"chat", chat, "command"}), {{"line", "/cwd " + target_cwd}});
                 } catch (const std::exception& e) {
                     std::cout << "Could not set directory: " << e.what() << "\n";
                 }
             }
             tui::print_status("Chat", "new", target_cwd.empty() ? runtime_display_name(target_rt) : target_cwd);
             return CommandResult::Continue;
         }});

    register_command({"fork", "Fork the current chat through its latest assistant message", [](ChatView& view, const std::string&) {
                          const auto current = open_chat();
                          if (current.empty() || unsaved_chat(current)) {
                              std::cout << "A saved assistant reply is required to fork.\n";
                              return CommandResult::Continue;
                          }
                          const auto answer = tui::wait_for_chat("POST", route({"chat", current, "fork"}),
                                                                 {{"through_message", "latest"}}, interrupted);
                          if (!answer)
                              return CommandResult::Continue;
                          if (!answer->contains("chat")) {
                              std::cout << answer->value("error", "Could not fork the chat.") << "\n";
                              return CommandResult::Continue;
                          }
                          const std::string fork = answer->at("chat");
                          tui::show_chat(fork);
                          view.load(fork);
                          tui::print_status("Chat", fork, "forked from " + current);
                          return CommandResult::Continue;
                      }});

    register_command({"chats", "Search and resume sessions: /chats [query]", [](ChatView& view, const std::string& query) {
                          HookRenderSuppressGuard suppress_hook_render;
                          ChatPickerOptions options{"Sessions", "to exit", true, false, false, query};
                          const auto picked = pick_chat(options);
                          if (!picked) {
                              tui::print_status("Chat", "unchanged", "", tui::kGray);
                              return CommandResult::Continue;
                          }
                          const std::string chosen = picked->at("name");
                          if (picked->at("_runtime") != tui::active) {
                              tui::next_connection = picked->at("_runtime");
                              tui::selected_chat = chosen;
                              return CommandResult::Exit;
                          }
                          const bool same_chat = picked->value("active", false);
                          view.load(chosen);

                          if (same_chat) {
                              suppress_hook_render.release();
                              tui::flush_pending_hook_renders(chosen);
                              tui::print_status("Chat", chosen, "already open", tui::kGray);
                              return CommandResult::Continue;
                          }

                          const auto info = tui::runtime().post(route({"frontend", "chats", chosen, "open"}));
                          tui::show_chat(chosen);
                          tui::discard_pending_hook_renders(chosen);
                          tui::print_status("Chat", chosen, "opened");
                          print_resume_context(view);
                          print_session_info(info);
                          suppress_hook_render.release();
                          return CommandResult::Continue;
                      }});

    register_command(
        {"subagent", "Create an isolated subagent: /subagent [--agent name] <task>", [](ChatView& view, const std::string& args) {
             auto [agent_name, task] = parse_agent_flag(args);
             if (task.empty()) {
                 std::cout << "Usage: /subagent [--agent name] <task>\n";
                 return CommandResult::Continue;
             }

             const std::string parent = open_chat();
             json created;
             try {
                 created = tui::runtime().post(route({"chat", parent, "subagents"}),
                                               {{"task", task}, {"agent", agent_name}, {"start", false}});
             } catch (const RuntimeError& error) {
                 // An unsaved chat has nothing to delegate from.
                 std::cout << (error.status == 404 ? "Subagents need a named parent chat first." : error.what()) << "\n";
                 return CommandResult::Continue;
             }
             const std::string child = created.at("chat"), agent = created.at("agent");
             view.load(child);
             view.turn = json::object();
             tui::show_chat(child);

             tui::print_field("Subagent", child);
             tui::print_field("Parent", parent);
             tui::print_field("Agent", agent);
             tui::print_field("Task", task);
             std::cout << "Switched to subagent.\n";
             print_session_info(tui::chat_info(child, agent == "default" ? "none" : "session"));
             return CommandResult::RunAgent;
         }});

    register_command({"report", "Report subagent findings to the parent and switch back", [](ChatView& view, const std::string& args) {
                          std::string child = open_chat();
                          const auto info = tui::chat_info(child);
                          const std::string parent = info.at("parent_chat");
                          if (info.at("kind") != "subagent" || parent.empty()) {
                              std::cout << "Current chat is not a subagent.\n";
                              return CommandResult::Continue;
                          }
                          const auto answer =
                              tui::wait_for_chat("POST", route({"chat", child, "report"}), {{"note", args}}, interrupted);
                          if (!answer || !answer->contains("report")) {
                              std::cout << "Could not create subagent report.\n";
                              return CommandResult::Continue;
                          }
                          tui::show_chat(parent);
                          view.load(parent);
                          tui::print_field("Parent", parent);
                          print_session_info(tui::chat_info(parent, "none"));
                          return CommandResult::Continue;
                      }});

    register_command({"delete", "Delete a saved chat: /delete <name>", [](ChatView& view, const std::string& args) {
                          if (args.empty()) {
                              std::cout << "Usage: /delete <name>\n";
                              return CommandResult::Continue;
                          }
                          try {
                              tui::runtime().remove(route({"chat", args}), {{"strict", "true"}});
                          } catch (const RuntimeError& error) {
                              if (error.status != 404)
                                  throw;
                              std::cout << "No chat named '" << args << "'\n";
                              return CommandResult::Continue;
                          }
                          if (open_chat() == args) {
                              view.clear();
                              tui::show_chat("");
                          }
                          tui::print_status("Chat", args, "deleted");
                          return CommandResult::Continue;
                      }});

    register_command({"rename", "Rename the current chat: /rename <title>", [](ChatView& view, const std::string& args) {
                          // The title is what lists show; a saved chat keeps its
                          // key, so its terminals, notices and links stay attached.
                          if (args.find_first_not_of(" \t") == std::string::npos) {
                              std::cout << "Usage: /rename <title>\n";
                              return CommandResult::Continue;
                          }
                          const std::string current = open_chat();
                          if (current.empty()) {
                              std::cout << "No active chat to rename.\n";
                              return CommandResult::Continue;
                          }
                          const bool unsaved = unsaved_chat(current);
                          const auto answer = tui::wait_for_chat("PUT", route({"chat", current, "title"}),
                                                                 {{"title", args}, {"publish_transient", unsaved}}, interrupted);
                          if (!answer)
                              return CommandResult::Continue;
                          if (!answer->value("ok", false)) {
                              std::cout << "Could not rename chat.\n";
                              return CommandResult::Continue;
                          }
                          if (unsaved) {
                              const std::string key = answer->at("chat");
                              tui::rename_foreground_events(current, key);
                              tui::show_chat(key);
                              view.load(key);
                          }
                          const std::string title = answer->at("display_name");
                          tui::print_status("Chat", title, "renamed");
                          return CommandResult::Continue;
                      }});

    register_command(
        {"usage", "Show daily usage: /usage [1d..3650d] [costs]", [](ChatView& view, const std::string& args) {
             const std::string line = "/usage" + (args.empty() ? "" : " " + args);
             if (tui::runtime_connections.size() <= 1 || !nebula::platform::is_stdin_tty() || !nebula::platform::is_stdout_tty())
                 return run_session_command(line, view);

             const auto runtime_ids = connected_runtime_ids();
             size_t rt_idx = 0;
             for (size_t i = 0; i < runtime_ids.size(); ++i) {
                 if (runtime_ids[i] == tui::active) {
                     rt_idx = i;
                     break;
                 }
             }

             nebula::platform::RawModeGuard raw_mode(nebula::platform::RawModeKind::Menu);
             if (!raw_mode.active())
                 return run_session_command(line, view);
             struct Restore {
                 ~Restore() {
                     std::cout << "\033[?25h" << std::flush;
                 }
             } restore;
             std::cout << "\033[?25l" << std::flush;

             int printed_lines = 0;
             auto render_current = [&] {
                 if (printed_lines > 0)
                     std::cout << "\033[" << printed_lines << "A\033[J";
                 const std::string& id = runtime_ids[rt_idx];
                 const auto& conn = tui::runtime_connections.at(id);
                 std::ostringstream buf;
                 auto* old_cout = std::cout.rdbuf(buf.rdbuf());
                 try {
                     std::cout << tui::c(tui::kGray) << "Runtime " << tui::c(tui::kWhite) << runtime_display_name(id)
                               << tui::c(tui::kGray) << " (" << (rt_idx + 1) << "/" << runtime_ids.size() << ")" << tui::c(tui::kReset)
                               << "\n";
                     const std::string target_chat = id == tui::active ? open_chat() : conn.chat;
                     const auto res = conn.client->post(route({"chat", target_chat.empty() ? "default" : target_chat, "command"}),
                                                        {{"line", line}});
                     if (res.contains("data") && res["data"].is_object())
                         tui::render_usage(res.at("data"));
                     else
                         std::cout << tui::c(tui::kGray) << "No usage data.\n" << tui::c(tui::kReset);
                 } catch (const std::exception& e) {
                     std::cout << tui::c(tui::kError) << e.what() << tui::c(tui::kReset) << "\n";
                 }
                 std::cout << tui::c(tui::kGray) << "  ←/→ runtime · Esc to exit" << tui::c(tui::kReset) << "\n";
                 std::cout.rdbuf(old_cout);
                 const std::string out = buf.str();
                 printed_lines = static_cast<int>(std::count(out.begin(), out.end(), '\n'));
                 std::cout << out << std::flush;
             };

             render_current();
             while (true) {
                 char ch = 0;
                 if (nebula::platform::read_stdin_timeout(&ch, 1, -1) != 1)
                     break;
                 if (ch == 3 || ch == 'q' || ch == 'Q')
                     break;
                 if (ch == 27) {
                     char seq[2] = {};
                     if (nebula::platform::read_stdin_timeout(&seq[0], 1, 25) != 1)
                         break;
                     if (seq[0] == '[' && nebula::platform::read_stdin_timeout(&seq[1], 1, 25) == 1) {
                         if (seq[1] == 'D') {
                             rt_idx = (rt_idx + runtime_ids.size() - 1) % runtime_ids.size();
                             render_current();
                         } else if (seq[1] == 'C') {
                             rt_idx = (rt_idx + 1) % runtime_ids.size();
                             render_current();
                         }
                     }
                 }
             }
             return CommandResult::Continue;
         }});

    register_command({"help", "Show available commands", [](ChatView&, const std::string&) {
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

    register_command({"commands", "List user commands", [](ChatView& view, const std::string&) {
                          if (!nebula::platform::is_stdin_tty() || !nebula::platform::is_stdout_tty())
                              return run_session_command("/commands", view);
                          const auto chat = open_chat();
                          if (chat.empty())
                              return CommandResult::Continue;
                          const auto res = wait_for_command(chat, "/commands", false);
                          std::vector<tui::LiveSelectRow> rows;
                          std::vector<std::string> names;
                          for (const auto& item : res.value("output", json::array())) {
                              if (item.value("kind", "") != "list")
                                  continue;
                              const std::string name = item.value("label", "");
                              const auto vals = item.value("values", json::array());
                              const std::string desc = !vals.empty() && vals[0].is_string() ? vals[0].get<std::string>() : "";
                              tui::LiveSelectRow row;
                              row.title = "/" + name;
                              row.suffix = desc;
                              rows.push_back(std::move(row));
                              names.push_back(name);
                          }
                          if (rows.empty()) {
                              std::cout << tui::c(tui::kGray) << "No user commands found." << tui::c(tui::kReset) << "\n";
                              return CommandResult::Continue;
                          }
                          size_t max_w = 12;
                          for (const auto& r : rows)
                              max_w = std::max(max_w, r.title.size() + 2);
                          for (auto& r : rows) {
                              const size_t pad = max_w > r.title.size() ? max_w - r.title.size() : 2;
                              r.suffix = std::string(pad, ' ') + r.suffix;
                          }
                          const int idx = tui::select_rows("Commands", rows, false, {}, nullptr, {}, "Enter run · Esc to exit");
                          if (idx < 0)
                              return CommandResult::Continue;
                          return run_session_command("/" + names[static_cast<size_t>(idx)], view);
                      }});

    register_command(
        {"connect", "Switch to this computer or a saved connection", [](ChatView&, const std::string& args) {
             if (tui::on_follow_saved)
                 tui::on_follow_saved();
             auto read_line_prompt = [](const char* prompt) -> std::optional<std::string> {
                 char* raw = linenoise(prompt);
                 if (!raw)
                     return std::nullopt;
                 std::string value(raw);
                 linenoiseFree(raw);
                 return value;
             };
             try {
                 std::string pending_drop;
                 std::string pending_next;
                 std::string footer_note;
                 bool changed_any = false;
                 auto build_list = [&](std::vector<tui::LiveSelectRow>& rows, std::vector<std::string>& names) {
                     rows.clear();
                     names.clear();
                     const std::string effective_active = pending_next.empty() ? tui::active : pending_next;
                     auto is_online = [&](const std::string& name) {
                         return name != pending_drop && tui::runtime_connections.count(name) > 0;
                     };
                     auto add = [&](std::string name, std::string title, std::string suffix) {
                         tui::LiveSelectRow row;
                         row.title = std::move(title);
                         row.suffix = std::move(suffix);
                         const bool current = name == effective_active && is_online(name);
                         const bool is_connected = is_online(name);
                         row.status = current ? "Current" : is_connected ? "Connected" : "Offline";
                         row.status_color = tui::c(current ? tui::kWarn : is_connected ? tui::kSuccess : tui::kGray);
                         rows.push_back(std::move(row));
                         names.push_back(std::move(name));
                     };
                     if (args.empty() || args == "local")
                         add("local", "Local", "");
                     if (args.empty() || args == "cloud")
                         add("cloud", "Nubols Cloud", "");
                     for (const auto& entry : nebula::client::connections()) {
                         if (!args.empty() && args != entry.name)
                             continue;
                         const std::string suffix = "  " + entry.address + (entry.workspace.empty() ? "" : "  " + entry.workspace);
                         add(entry.name, entry.name, suffix);
                     }
                     // A live connection may no longer be in the saved list.
                     for (const auto& [id, peer] : tui::runtime_connections) {
                         if ((args.empty() || args == id) && std::find(names.begin(), names.end(), id) == names.end())
                             add(id, id, "  " + peer.address);
                     }
                     size_t max_label = 18;
                     for (const auto& row : rows)
                         max_label = std::max(max_label, row.title.size() + row.suffix.size());
                     for (auto& row : rows) {
                         const size_t used = row.title.size() + row.suffix.size();
                         if (used < max_label)
                             row.suffix += std::string(max_label - used, ' ');
                     }
                     if (args.empty()) {
                         tui::LiveSelectRow add_row;
                         add_row.title = "+ Add connection";
                         rows.push_back(std::move(add_row));
                         names.push_back("__add__");
                     }
                 };

                 std::vector<tui::LiveSelectRow> rows;
                 std::vector<std::string> names;
                 build_list(rows, names);
                 if (names.empty()) {
                     std::cout << "No matching connections. Add one with nubols connect user@server or nubols connect https://host.\n";
                     return CommandResult::Continue;
                 }

                 while (true) {
                     build_list(rows, names);
                     char action = '\n';
                     auto footer = [&](int) -> std::string {
                         return footer_note;
                     };
                     const int index = tui::select_rows("Connections", rows, false, {}, &action, {},
                                                        "Enter select · Ctrl+D toggle connection · Esc to exit", footer);
                     footer_note.clear();
                     if (index < 0)
                         break;
                     const std::string id = names.at(index);
                     if (id == "__add__") {
                         if (action == 'd')
                             continue;
                         std::vector<tui::LiveSelectRow> add_rows(3);
                         add_rows[0].title = "Nubols Cloud";
                         add_rows[0].suffix = "  Sign in with a browser device code";
                         add_rows[1].title = "SSH";
                         add_rows[1].suffix = "           Connect to user@server over SSH";
                         add_rows[2].title = "HTTPS";
                         add_rows[2].suffix = "         Connect to https://host with a runtime token";
                         const int kind =
                             tui::select_rows("Add connection", add_rows, false, {}, nullptr, {}, "Enter select · Esc back");
                         if (kind < 0)
                             continue;
                         if (kind == 0) {
                             tui::print_status("Runtime", "Nubols Cloud", "connecting…");
                             tui::keep_active = true;
                             tui::next_connection = "cloud";
                             return CommandResult::Exit;
                         }
                         if (kind == 1) {
                             const auto target = read_line_prompt("SSH target (user@server): ");
                             if (!target || target->empty())
                                 continue;
                             const auto ws = read_line_prompt("Workspace path (optional): ");
                             const auto nm = read_line_prompt("Connection name (optional): ");
                             tui::keep_active = true;
                             tui::next_connection = *target;
                             tui::next_connection_workspace = ws.value_or("");
                             tui::next_connection_name = nm.value_or("");
                             tui::print_status("Runtime", nm && !nm->empty() ? *nm : *target, "connecting…");
                             return CommandResult::Exit;
                         }
                         const auto url = read_line_prompt("HTTPS URL (https://host): ");
                         if (!url || url->empty())
                             continue;
                         const auto nm = read_line_prompt("Connection name (optional): ");
                         tui::keep_active = true;
                         tui::next_connection = *url;
                         tui::next_connection_name = nm.value_or("");
                         tui::print_status("Runtime", nm && !nm->empty() ? *nm : *url, "connecting…");
                         return CommandResult::Exit;
                     }
                     const bool is_online = id != pending_drop && tui::runtime_connections.count(id) > 0;
                     if (action == 'd') {
                         if (is_online) {
                             // Find another online runtime if disconnecting the active one.
                             std::string fallback;
                             for (const auto& [other_id, _] : tui::runtime_connections) {
                                 if (other_id != id && other_id != pending_drop) {
                                     fallback = other_id;
                                     break;
                                 }
                             }
                             changed_any = true;
                             if (fallback.empty()) {
                                 pending_drop = id;
                                 pending_next = "__none__";
                                 footer_note = "Disconnected " + rows.at(index).title + " · press Esc to choose a runtime.";
                             } else if (id == tui::active) {
                                 pending_drop = id;
                                 pending_next = fallback;
                                 footer_note = "Disconnected " + rows.at(index).title + " · switching to " +
                                               runtime_display_name(fallback) + " on exit.";
                             } else {
                                 if (tui::on_disconnect_runtime)
                                     tui::on_disconnect_runtime(id);
                                 else
                                     tui::runtime_connections.erase(id);
                                 if (pending_next == id)
                                     pending_next = fallback;
                                 footer_note = "Disconnected " + rows.at(index).title + ".";
                             }
                             continue;
                         }
                         // Offline -> toggle ON.
                         if (id == pending_drop) {
                             pending_drop.clear();
                             pending_next.clear();
                             footer_note = "Kept " + rows.at(index).title + " connected.";
                             continue;
                         }
                         if (id == "cloud" && tui::on_reconnect_cloud && tui::on_reconnect_cloud()) {
                             changed_any = true;
                             footer_note = "Connected Nubols Cloud · use /new or /chats.";
                             continue;
                         }
                         tui::keep_active = true;
                         tui::next_connection = id;
                         tui::print_status("Runtime", rows.at(index).title, "connecting…");
                         return CommandResult::Exit;
                     }
                     // Enter key.
                     if (is_online) {
                         if (id == (pending_next.empty() ? tui::active : pending_next))
                             footer_note = rows.at(index).title + " is already current.";
                         else
                             footer_note = rows.at(index).title + " is already connected · use /new or /chats.";
                         continue;
                     }
                     if (id == pending_drop) {
                         pending_drop.clear();
                         pending_next.clear();
                         footer_note = "Kept " + rows.at(index).title + " connected.";
                         continue;
                     }
                     if (id == "cloud" && tui::on_reconnect_cloud && tui::on_reconnect_cloud()) {
                         changed_any = true;
                         footer_note = "Connected Nubols Cloud · use /new or /chats.";
                         continue;
                     }
                     tui::print_status("Runtime", rows.at(index).title, "connecting…");
                     tui::keep_active = true;
                     tui::next_connection = id;
                     return CommandResult::Exit;
                 }
                 if (!pending_drop.empty() && !pending_next.empty()) {
                     tui::disconnect = pending_drop;
                     tui::next_connection = pending_next;
                     tui::print_status("Runtime", runtime_display_name(pending_drop),
                                       pending_next == "__none__"
                                           ? "disconnected"
                                           : "disconnected · switching to " + runtime_display_name(pending_next),
                                       tui::kWarn);
                     return CommandResult::Exit;
                 }
                 if (!changed_any)
                     tui::print_status("Runtime", "unchanged", "", tui::kGray);
                 else
                     tui::print_status("Runtime", "connections updated");
             } catch (const std::exception& e) {
                 std::cout << e.what() << "\n";
             }
             return CommandResult::Continue;
         }});
    register_command({"exit", "Exit Nubols [Ctrl+C]", [](ChatView&, const std::string&) {
                          return CommandResult::Exit;
                      }});

    register_command({"safe", "Add a pattern to the safe list: /safe <pattern>", [](ChatView& view, const std::string& args) {
                          return run_session_command("/safe" + (args.empty() ? "" : " " + args), view);
                      }});

    register_command({"unsafe", "Add a pattern to the unsafe list: /unsafe <pattern>", [](ChatView& view, const std::string& args) {
                          return run_session_command("/unsafe" + (args.empty() ? "" : " " + args), view);
                      }});

    register_command({"agent", "Set the session agent: /agent <name|default> (no args shows current agent)",
                      [](ChatView& view, const std::string& args) {
                          return run_session_command("/agent" + (args.empty() ? "" : " " + args), view);
                      }});

    register_command({"agents", "List available agents", [](ChatView& view, const std::string& args) {
                          if (!args.empty() || !nebula::platform::is_stdin_tty() || !nebula::platform::is_stdout_tty())
                              return run_session_command("/agents" + (args.empty() ? "" : " " + args), view);
                          const auto chat = open_chat();
                          const auto info = chat.empty() ? json::object() : tui::chat_info(chat, "session");
                          const std::string current = info.value("agent", std::string{});
                          const auto index = tui::runtime().get("/agents");
                          std::vector<tui::LiveSelectRow> rows;
                          std::vector<std::string> ids;
                          std::vector<std::string> descs;
                          {
                              tui::LiveSelectRow def_row;
                              def_row.title = "Default";
                              if (current.empty() || current == "Default") {
                                  def_row.status = "[Current]";
                                  def_row.status_color = tui::c(tui::kWarn);
                              }
                              rows.push_back(std::move(def_row));
                              ids.push_back("default");
                              descs.push_back("General-purpose coding agent using your default model, tools, and security mode.");
                          }
                          for (const auto& entry : index.value("agents", json::array())) {
                              const std::string name = entry.value("name", "");
                              if (name.empty() || name == "default" || name == "Default")
                                  continue;
                              tui::LiveSelectRow row;
                              row.title = name;
                              if (name == current) {
                                  row.status = "[Current]";
                                  row.status_color = tui::c(tui::kWarn);
                              }
                              rows.push_back(std::move(row));
                              ids.push_back(name);
                              const std::string desc = entry.value("description", "");
                              descs.push_back(desc.empty() ? "Custom agent defined in agents/" + name + ".md" : desc);
                          }
                          auto footer = [&](int idx) -> std::string {
                              return idx >= 0 && static_cast<size_t>(idx) < descs.size() ? descs[static_cast<size_t>(idx)]
                                                                                         : std::string{};
                          };
                          const int picked = tui::select_rows(scoped_title("Agents"), rows, false, {}, nullptr, {},
                                                              "Enter select · Esc to exit", footer);
                          if (picked < 0) {
                              tui::print_status("Agent", "unchanged", "", tui::kGray);
                              return CommandResult::Continue;
                          }
                          tui::print_status("Agent", rows[static_cast<size_t>(picked)].title);
                          return run_session_command("/agent " + ids[static_cast<size_t>(picked)], view, false);
                      }});

    register_command({"security", "Set security mode: /security default|sandbox|full", [](ChatView& view, const std::string& args) {
                          std::string chat = open_chat();
                          if (chat.empty()) {
                              std::cout << "No active session.\n";
                              return CommandResult::Continue;
                          }

                          std::string chosen = args;
                          if (chosen.empty()) {
                              const auto info = tui::chat_info(chat, "session");
                              const std::vector<std::string> names = {"Default", "Sandbox", "Full access"};
                              const std::vector<std::string> descriptions = {"agent permissions, unrestricted filesystem",
                                                                             "agent permissions, writes limited to workspace",
                                                                             "no approvals, unrestricted filesystem"};
                              std::vector<tui::LiveSelectRow> rows;
                              const std::string mode = info.at("security_mode");
                              const int current = mode == "default" ? 0 : mode == "sandbox" ? 1 : 2;
                              for (size_t i = 0; i < names.size(); ++i) {
                                  tui::LiveSelectRow row;
                                  row.title = names[i];
                                  row.suffix = std::string(12 - names[i].size(), ' ') + descriptions[i];
                                  if (i == 1 && !info.at("sandbox_supported").get<bool>())
                                      row.suffix = std::string(12 - names[i].size(), ' ') + "not available on this operating system";
                                  if (int(i) == current) {
                                      row.status = "[Current]";
                                      row.status_color = tui::c(tui::kWarn);
                                  }
                                  rows.push_back(std::move(row));
                              }
                              int index = tui::select_rows(scoped_title("Security"), rows, /*print_selection=*/true, {}, nullptr,
                                                           "Security", "Enter select · Esc to exit");
                              if (index < 0) {
                                  tui::print_status("Security", "unchanged", "", tui::kGray);
                                  return CommandResult::Continue;
                              }
                              chosen = index == 0 ? "default" : index == 1 ? "sandbox" : "full";
                          }

                          // A picked mode is already shown by the picker; typed arguments print the result.
                          return run_session_command("/security " + chosen, view, !args.empty());
                      }});

    register_command(
        {"terminal", "Terminals: /terminal [name [new [command] | kill]] (Esc twice returns)", [](ChatView&, const std::string& args) {
             tui::terminal_command(open_chat(), args);
             return CommandResult::Continue;
         }});

    register_command({"terminals", "Alias for /terminal", [](ChatView&, const std::string& args) {
                          tui::terminal_command(open_chat(), args);
                          return CommandResult::Continue;
                      }});

    register_command(
        {"cwd", "Show session files or set the project directory: /cwd [path]", [](ChatView& view, const std::string& args) {
             return run_session_command("/cwd" + (args.empty() ? "" : " " + args), view);
         }});

    register_command(
        {"config", "Configure global defaults", [](ChatView& view, const std::string& args) {
             if (!args.empty()) {
                 const auto result = run_session_command("/config " + args, view);
                 tui::set_thinking_hidden(tui::chat_info(open_chat()).value("hide_thinking", true));
                 return result;
             }
             const auto chat = open_chat();
             if (chat.empty())
                 return CommandResult::Continue;
             const auto settings = wait_for_command(chat, "/config", true).at("data");
             const auto compact_value = std::max(100000LL, settings.value("auto_compact_tokens", 250000LL) / 10000 * 10000);
             const auto budget_value = std::clamp(settings.value("token_budget_tokens", 1000000LL), 50000LL, 5000000LL);
             std::vector<tui::SettingRow> original(9);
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
             original[6].enabled = settings.value("hide_thinking", true);
             original[7].label = "Subagents";
             original[7].enabled = settings.value("subagents", false);
             original[8].label = "Send messages";
             original[8].enabled = settings.value("send_message", false);
             auto config_footer = [](const std::vector<tui::SettingRow>& current, int idx) -> std::string {
                 switch (idx) {
                 case 0:
                     return current[0].enabled
                                ? "Auto-compact triggers at " + std::to_string(current[0].value / 1000) +
                                      "k tokens, summarizing older messages to keep context lean and responses fast."
                                : "Off. Enable to summarize older messages automatically when the conversation gets long.";
                 case 1:
                     return current[1].enabled
                                ? "Active. Configured hooks (file watchers, webhooks, cron, Telegram) can trigger turns."
                                : "Paused. Configured hooks will not trigger turns until re-enabled.";
                 case 2:
                     return current[2].enabled
                                ? "Caps total tokens spent per turn or job at " + std::to_string(current[2].value / 1000) + "k tokens."
                                : "Off. Enable to set a maximum token cap per turn or job.";
                 case 3:
                     return current[3].enabled ? "Automatically jumps to the bottom of the transcript when a turn finishes."
                                               : "Keeps your current scroll position when a turn finishes.";
                 case 4:
                     return current[4].enabled ? "Uses a dedicated full-screen scrollable view instead of normal terminal scrollback."
                                               : "Uses normal terminal scrollback for the conversation.";
                 case 5:
                     return current[5].value == 0 ? "Default permission mode for this runtime. Asks before edits and commands."
                            : current[5].value == 1
                                ? "Sandbox mode for this runtime. Asks before edits and restricts writes to the workspace."
                                : "Full access skips approvals and allows writes outside the workspace.";
                 case 6:
                     return current[6].enabled
                                ? "Thinking is not shown and summaries are not requested, so replies appear as they are written."
                                : "Shows thinking and asks for summaries. OpenAI holds each reply back until its summary is done.";
                 case 7:
                     return current[7].enabled ? "Lets the agent delegate independent tasks to parallel subagents."
                                               : "Off. The agent handles all work in the main conversation without subagents.";
                 case 8:
                     return current[8].enabled ? "Lets the agent send messages to other sessions, which can reply the same way."
                                               : "Off. Sessions cannot message each other.";
                 default:
                     return {};
                 }
             };
             const auto selected = tui::settings_select(scoped_title("Global config"), original, config_footer,
                                                        "Enter toggle · ←/→ adjust · Esc to exit");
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
             if (selected[8].enabled != original[8].enabled)
                 command += std::string(" send-message ") + (selected[8].enabled ? "on" : "off");
             if (selected[0].value != original[0].value)
                 command += " compact-tokens " + std::to_string(selected[0].value);
             if (selected[2].value != original[2].value)
                 command += " budget-tokens " + std::to_string(selected[2].value);
             if (command != "/config")
                 run_session_command(command, view);
             tui::set_thinking_hidden(tui::chat_info(chat).value("hide_thinking", true));
             return CommandResult::Continue;
         }});

    register_command({"skills", "Select skills exposed in this session", [](ChatView&, const std::string&) {
                          std::string chat = open_chat();
                          if (chat.empty()) {
                              std::cout << "No active session.\n";
                              return CommandResult::Continue;
                          }

                          const auto skills = tui::runtime().get(route({"frontend", "chats", chat, "capabilities"})).at("skills");
                          const auto names = skills.at("names").get<std::vector<std::string>>();
                          if (names.empty()) {
                              std::cout << "No skills loaded.\n";
                              return CommandResult::Continue;
                          }
                          std::vector<std::string> descs;
                          if (skills.contains("descriptions") && skills["descriptions"].is_array())
                              descs = skills["descriptions"].get<std::vector<std::string>>();
                          const auto selected =
                              tui::multi_select(scoped_title("Skills"), names, checked_state(names, skills.at("selected")), descs,
                                                "Enter toggle · Esc to exit");
                          const auto enabled = checked_names(names, selected);
                          tui::runtime().put(route({"chat", chat, "capabilities"}), {{"skills", enabled}});
                          tui::print_status("Skills", std::to_string(enabled.size()) + " enabled");
                          return CommandResult::Continue;
                      }});

    register_command({"mcps", "Select MCP servers; /mcps auth <name> to sign in", [](ChatView&, const std::string& args) {
                          if (args.rfind("auth ", 0) == 0) {
                              authenticate_mcp(args.substr(5));
                              return CommandResult::Continue;
                          }
                          std::string chat = open_chat();
                          if (chat.empty()) {
                              std::cout << "No active session.\n";
                              return CommandResult::Continue;
                          }

                          const auto mcps = tui::runtime().get(route({"frontend", "chats", chat, "capabilities"})).at("mcps");
                          const auto names = mcps.at("names").get<std::vector<std::string>>();
                          if (names.empty()) {
                              std::cout << "No MCP servers configured.\n";
                              return CommandResult::Continue;
                          }
                          std::vector<std::string> descs;
                          if (mcps.contains("descriptions") && mcps["descriptions"].is_array())
                              descs = mcps["descriptions"].get<std::vector<std::string>>();
                          const auto selected =
                              tui::multi_select(scoped_title("MCP servers"), names, checked_state(names, mcps.at("selected")), descs,
                                                "Enter toggle · Esc to exit");
                          const auto enabled = checked_names(names, selected);
                          tui::runtime().put(route({"chat", chat, "capabilities"}), {{"mcps", enabled}});
                          tui::print_status("MCPs", std::to_string(enabled.size()) + " enabled");
                          return CommandResult::Continue;
                      }});

    register_command(
        {"auth", "Sign in to a provider or add one: /auth add|chatgpt|claude|antigravity|opencode|openrouter|ollama|firecrawl",
         [](ChatView&, const std::string& raw_args) {
             std::string args = raw_args;
             // A runtime from before added providers has no /providers.
             auto added_list = [] {
                 try {
                     return tui::runtime().get("/providers");
                 } catch (const RuntimeError& error) {
                     if (error.status == 0)
                         throw;
                     return json{{"providers", json::array()}, {"types", json::array()}};
                 }
             };
             if (args.empty() && nebula::platform::is_stdin_tty() && nebula::platform::is_stdout_tty()) {
                 struct ProviderSpec {
                     const char* id;
                     const char* label;
                     const char* path;
                 };
                 static const ProviderSpec specs[] = {
                     {"chatgpt", "ChatGPT (Codex)", "/auth/chatgpt"},
                     {"claude", "Claude Code", "/auth/claude"},
                     {"antigravity", "Antigravity", "/auth/antigravity"},
                     {"opencode", "OpenCode Go", "/auth/opencode"},
                     {"openrouter", "OpenRouter", "/auth/openrouter"},
                     {"firecrawl", "Firecrawl", "/auth/firecrawl"},
                     {"ollama", "Ollama", "/auth/ollama"},
                 };
                 std::vector<std::future<json>> futures;
                 auto client = tui::runtime_connections.at(tui::active).client;
                 for (const auto& spec : specs) {
                     futures.push_back(std::async(std::launch::async, [client, path = std::string(spec.path)]() -> json {
                         try {
                             return client->get(path);
                         } catch (const std::exception&) {
                             return json::object();
                         }
                     }));
                 }
                 std::vector<tui::LiveSelectRow> rows;
                 for (size_t i = 0; i < std::size(specs); ++i) {
                     const auto& spec = specs[i];
                     tui::LiveSelectRow row;
                     row.title = spec.label;
                     row.suffix = std::string(20 > row.title.size() ? 20 - row.title.size() : 2, ' ');
                     const auto info = futures[i].get();
                     if (std::string(spec.id) == "chatgpt") {
                         const bool ok = info.value("authenticated", false);
                         row.status = ok ? "Connected" : "Signed out";
                         row.status_color = tui::c(ok ? tui::kSuccess : tui::kGray);
                     } else if (std::string(spec.id) == "claude" || std::string(spec.id) == "antigravity") {
                         const std::string st = info.value("status", "");
                         row.status = st == "connected" ? "Connected" : st == "missing" ? "Not installed" : "Signed out";
                         row.status_color = tui::c(st == "connected" ? tui::kSuccess : tui::kGray);
                     } else if (std::string(spec.id) == "ollama") {
                         const bool ok = info.value("models", 0) > 0;
                         row.status = ok ? "Connected" : "Offline";
                         row.status_color = tui::c(ok ? tui::kSuccess : tui::kGray);
                     } else {
                         const bool ok = !info.value("source", std::string{}).empty();
                         row.status = ok ? "Connected" : "Signed out";
                         row.status_color = tui::c(ok ? tui::kSuccess : tui::kGray);
                     }
                     rows.push_back(std::move(row));
                 }
                 const auto added = added_list();
                 for (const auto& provider : added.at("providers")) {
                     tui::LiveSelectRow row;
                     row.title = provider.at("name");
                     row.suffix = std::string(20 > row.title.size() ? 20 - row.title.size() : 2, ' ');
                     row.status = "Added";
                     row.status_color = tui::c(tui::kSuccess);
                     rows.push_back(std::move(row));
                 }
                 if (!added.at("types").empty()) {
                     tui::LiveSelectRow row;
                     row.title = "+ Add provider";
                     rows.push_back(std::move(row));
                 }
                 const int picked =
                     tui::select_rows(scoped_title("Provider sign-in"), rows, false, {}, nullptr, {}, "Enter select · Esc to exit");
                 if (picked < 0) {
                     tui::print_status("Auth", "unchanged", "", tui::kGray);
                     return CommandResult::Continue;
                 }
                 const auto index = static_cast<size_t>(picked);
                 const auto& providers = added.at("providers");
                 if (index >= std::size(specs) + providers.size())
                     args = "add";
                 else if (index >= std::size(specs))
                     args = providers.at(index - std::size(specs)).at("id");
                 else
                     args = specs[index].id;
             }
             if (args == "add") {
                 try {
                     add_provider();
                 } catch (const RuntimeError& error) {
                     if (error.status == 0)
                         throw;
                     std::cout << (error.status == 404 ? "Update this runtime to add providers." : error.what()) << "\n";
                 }
                 return CommandResult::Continue;
             }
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
             if (args == "chatgpt") {
                 if (tui::runtime().get("/auth/chatgpt").value("authenticated", false) &&
                     keep_existing("ChatGPT is already connected."))
                     return CommandResult::Continue;
                 try {
                     const auto login = tui::runtime().post("/auth/chatgpt", {{"notify", false}});
                     const std::string flow_id = login.at("flow_id");
                     const std::string auth_url = login.at("authorization_url").get<std::string>();
                     // The callback listens on the runtime machine. Never pass
                     // a remote URL to the terminal host's shell.
                     if (tui::remote_prompt.empty())
                         open_browser(auth_url);
                     tui::BrowserAuthOptions auth_opts;
                     auth_opts.title = "ChatGPT sign-in";
                     auth_opts.url = auth_url;
                     auth_opts.wait_label = "Waiting for sign-in";
                     auth_opts.poll_interval_ms = 500;
                     const auto status = tui::wait_for_browser_auth(auth_opts, [&]() {
                         if (interrupted())
                             return tui::BrowserAuthPoll::Failed;
                         try {
                             if (tui::runtime().get("/auth/chatgpt").value("authenticated", false))
                                 return tui::BrowserAuthPoll::Done;
                         } catch (const RuntimeError&) {
                         }
                         return tui::BrowserAuthPoll::Pending;
                     });
                     if (status == tui::BrowserAuthStatus::Done) {
                         std::cout << "ChatGPT connected.\n";
                     } else {
                         try {
                             tui::runtime().remove(route({"auth", "chatgpt", flow_id}));
                         } catch (const RuntimeError&) {
                         }
                         std::cout << (status == tui::BrowserAuthStatus::TimedOut ? "ChatGPT sign-in timed out.\n"
                                                                                  : "ChatGPT sign-in cancelled.\n");
                     }
                 } catch (const RuntimeError& error) {
                     std::cout << error.what() << "\n";
                 }
                 return CommandResult::Continue;
             }
             if (args == "claude") {
                 const auto status = tui::runtime().get("/auth/claude", {{"refresh", "1"}}).value("status", "");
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
                 // Claude Code owns its login; it shows on this terminal.
                 std::cout << "Starting claude auth login…\n" << std::flush;
                 if (!tui::show_claude_login(tui::quit))
                     return CommandResult::Continue;
                 if (tui::runtime().get("/auth/claude", {{"refresh", "1"}}).value("status", "") == "connected")
                     std::cout << "Claude Code connected. Use /models to choose a Claude model.\n";
                 else
                     std::cout << "Claude Code is not signed in. Run /auth claude to try again.\n";
                 return CommandResult::Continue;
             }
             if (args == "antigravity" || args == "agy") {
                 const auto status = tui::runtime().get("/auth/antigravity", {{"refresh", "1"}}).value("status", "");
                 if (status == "missing") {
                     std::cout << "Install the Antigravity CLI (agy), then run /auth antigravity again.\n";
                     return CommandResult::Continue;
                 }
                 if (status == "connected" && keep_existing("Antigravity is already connected."))
                     return CommandResult::Continue;
                 if (status != "connected" && status != "signed_out") {
                     std::cout << "Couldn't read Antigravity sign-in status. Run agy acp --login in your terminal.\n";
                     return CommandResult::Continue;
                 }
                 std::cout << "Starting agy acp --login…\n" << std::flush;
                 if (!tui::show_antigravity_login(tui::quit))
                     return CommandResult::Continue;
                 if (tui::runtime().get("/auth/antigravity", {{"refresh", "1"}}).value("status", "") == "connected")
                     std::cout << "Antigravity connected. Use /models to choose an Antigravity model.\n";
                 else
                     std::cout << "Antigravity is not signed in. Run /auth antigravity to try again.\n";
                 return CommandResult::Continue;
             }
             auto auth_api_key = [&](const char* path, const std::string& existing_prefix, const char* help_line, const char* prompt,
                                     const char* save_error, const char* saved_msg) {
                 const auto source = key_source(path);
                 if (!source.empty() && keep_existing(existing_prefix + " (" + source + ")."))
                     return CommandResult::Continue;
                 if (help_line && *help_line)
                     std::cout << help_line << "\n";
                 const auto key = read_key(prompt);
                 if (!key)
                     return CommandResult::Continue;
                 if (!save_key(path, *key)) {
                     std::cout << save_error << "\n";
                     return CommandResult::Continue;
                 }
                 std::cout << saved_msg << "\n";
                 return CommandResult::Continue;
             };
             if (args == "opencode")
                 return auth_api_key("/auth/opencode", "An OpenCode Go key is already configured", nullptr,
                                     "OpenCode API key: ", "Could not save the OpenCode API key.",
                                     "OpenCode API key saved. Use /models to choose an OpenCode model.");
             if (args == "firecrawl")
                 return auth_api_key("/auth/firecrawl", "A Firecrawl key is already configured",
                                     "Web search and fetch use Firecrawl. Get a free API key at https://firecrawl.dev.",
                                     "Firecrawl API key: ", "Could not save the Firecrawl API key.",
                                     "Firecrawl API key saved. Web search and fetch will use it.");
             if (args == "openrouter")
                 return auth_api_key("/auth/openrouter", "An OpenRouter key is already configured",
                                     "Create an API key at https://openrouter.ai/settings/keys.",
                                     "OpenRouter API key: ", "Could not save the OpenRouter API key.",
                                     "OpenRouter API key saved. Use /models to choose an OpenRouter model.");
             if (args == "ollama") {
                 // Ollama has no sign-in: report whether the server answers.
                 const auto ollama = tui::runtime().get("/auth/ollama");
                 const std::string base = ollama.at("base_url"), problem = ollama.value("error", "");
                 const auto models = ollama.value("models", 0);
                 if (models > 0)
                     std::cout << "Ollama is running at " << base << " with " << models << (models == 1 ? " model" : " models")
                               << ". Use /models to choose one.\n";
                 else if (!problem.empty())
                     std::cout << "Ollama at " << base << " did not list models: " << problem << "\n";
                 else
                     std::cout << "Ollama is not running at " << base
                               << ". Start it with ollama serve, or set NUBOLS_OLLAMA_BASE_URL.\n";
                 return CommandResult::Continue;
             }
             if (!args.empty()) {
                 const auto added = added_list();
                 for (const auto& provider : added.at("providers"))
                     if (provider.at("id") == args) {
                         manage_provider(provider, added.at("types"));
                         return CommandResult::Continue;
                     }
             }
             std::cout << "Usage: /auth add|chatgpt|claude|antigravity|opencode|openrouter|ollama|firecrawl\n";
             return CommandResult::Continue;
         }});

    register_command(
        {"models", "List and switch available models", [](ChatView&, const std::string&) {
             const std::string chat = open_chat();
             const auto listed = tui::runtime().get("/frontend/models", {{"chat", chat}});
             for (const auto& warning : listed.at("warnings"))
                 std::cout << "[warn] " << warning.get<std::string>() << "\n";
             if (listed.at("models").empty()) {
                 // Nothing to choose from: no provider is set up yet.
                 std::cout << tui::c(tui::kError) << "Configure a provider with /auth" << tui::c(tui::kReset) << "\n";
                 return CommandResult::Continue;
             }

             struct ModelChoice {
                 std::string provider, url, model;
                 bool clear_override = false; // the default: no model of its own
                 bool current = false;
                 std::string effort;
                 std::vector<std::string> efforts;
                 bool effort_changed = false;
             };

             std::vector<tui::LiveSelectRow> display;
             std::vector<ModelChoice> choices;
             std::string default_name;
             std::string default_effort = listed.value("default_effort", "");
             std::string current_effort = listed.value("current_effort", "");
             auto summary = [&] {
                 tui::LiveSummary line{{"Default ", tui::c(tui::kGray)},
                                       {default_name.empty() ? "not set" : default_name, tui::c(tui::kWhite)}};
                 if (!default_name.empty()) {
                     line.emplace_back(" · ", tui::c(tui::kGray));
                     line.emplace_back(default_effort, tui::c(tui::kWhite));
                 }
                 return line;
             };
             auto mark = [&](tui::LiveSelectRow& row, const ModelChoice& choice) {
                 row.status = choice.current && choice.effort == current_effort ? "[Current]" : "";
                 row.status_color = tui::c(tui::kWarn);
             };
             for (const auto& model : listed.at("models")) {
                 ModelChoice choice;
                 choice.provider = model.at("provider");
                 choice.url = model.at("url");
                 choice.model = model.at("model");
                 choice.clear_override = model.at("default");
                 choice.current = model.at("current");
                 choice.effort = model.at("effort");
                 choice.efforts = model.at("efforts").get<std::vector<std::string>>();
                 tui::LiveSelectRow row;
                 row.title = model.at("name");
                 if (choice.clear_override) {
                     default_name = row.title;
                     if (default_effort.empty())
                         default_effort = choice.effort;
                 }
                 if (choice.current && current_effort.empty())
                     current_effort = choice.effort;
                 row.title_color = tui::c(tui::kWhite);
                 row.suffix = model.at("provider_name");
                 if (!choice.efforts.empty())
                     row.chip = choice.effort;
                 mark(row, choice);
                 display.push_back(std::move(row));
                 choices.push_back(std::move(choice));
             }
             auto current_first = [&] {
                 const auto current = std::find_if(choices.begin(), choices.end(), [](const auto& choice) {
                     return choice.current;
                 });
                 if (current == choices.end())
                     return;
                 const auto offset = current - choices.begin();
                 std::rotate(choices.begin(), current, current + 1);
                 std::rotate(display.begin(), display.begin() + offset, display.begin() + offset + 1);
             };
             current_first();
             size_t name_width = 0;
             for (const auto& row : display)
                 name_width = std::max(name_width, linenoiseDisplayWidth(row.title.data(), row.title.size()));
             for (auto& row : display) {
                 const size_t width = linenoiseDisplayWidth(row.title.data(), row.title.size());
                 row.suffix = std::string(name_width - width + 2, ' ') + row.suffix;
             }

             // Ctrl+D updates the summary without closing the picker or
             // changing an explicit chat selection.
             std::string saved_default, saved_effort;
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
                     auto& row = display[static_cast<size_t>(index)];
                     row.chip = item.effort;
                     mark(row, item);
                     return;
                 }
                 if (action != 'd' || (item.clear_override && item.effort == default_effort))
                     return;
                 const auto chosen = item;
                 json saved;
                 try {
                     saved = tui::runtime().put("/frontend/models/default", {{"provider", chosen.provider},
                                                                             {"url", chosen.url},
                                                                             {"model", chosen.model},
                                                                             {"effort", chosen.efforts.empty() ? "" : chosen.effort}});
                 } catch (const RuntimeError&) {
                     notice = "Could not save the default model.";
                     return;
                 }
                 saved_default = display[size_t(index)].title;
                 saved_effort = chosen.efforts.empty() ? default_effort : chosen.effort;
                 notice = saved.at("notice");
                 if (!saved.at("applies").get<bool>())
                     return;
                 default_name = saved_default;
                 if (!chosen.efforts.empty())
                     default_effort = chosen.effort;
                 if (listed.value("inherits_effort", false))
                     current_effort = default_effort;
                 for (size_t i = 0; i < choices.size(); ++i) {
                     auto& choice = choices[i];
                     choice.clear_override = i == static_cast<size_t>(index);
                     if (listed.value("inherits_model", false))
                         choice.current = choice.clear_override;
                     if (!choice.effort_changed &&
                         std::find(choice.efforts.begin(), choice.efforts.end(), current_effort) != choice.efforts.end()) {
                         choice.effort = current_effort;
                         display[i].chip = choice.effort;
                     }
                     mark(display[i], choice);
                 }
                 current_first();
             };
             const auto result = tui::live_select_rows(
                 scoped_title("Models"),
                 [&] {
                     return display;
                 },
                 120, 0, false, {}, set_default,
                 {true, "", {}, summary, "←/→ effort · Enter select · Ctrl+D set default · Esc to exit", {}, 11});
             auto confirm = [](const std::string& label, const std::string& model, std::string effort) {
                 if (effort.empty())
                     return tui::print_fields(label, {tui::field_value(model)}, 0);
                 effort.front() = static_cast<char>(std::toupper(static_cast<unsigned char>(effort.front())));
                 tui::print_fields(
                     label, {tui::field_value(model), std::string(tui::c(tui::kGray)) + "Effort " + tui::field_value(effort)}, 0);
             };
             if (!saved_default.empty())
                 confirm("Default model", saved_default, saved_effort);
             if (!notice.empty())
                 std::cout << notice << "\n";
             const int idx = result.index;
             if (idx < 0 || result.action != '\n') {
                 if (saved_default.empty() && notice.empty())
                     tui::print_status("Model", "unchanged", "", tui::kGray);
                 return CommandResult::Continue;
             }
             const ModelChoice& choice = choices[static_cast<size_t>(idx)];

             if (chat.empty()) {
                 std::cout << "No active session.\n";
                 return CommandResult::Continue;
             }

             tui::runtime().put(route({"frontend", "chats", chat, "model"}),
                                {{"provider", choice.clear_override ? "" : choice.provider},
                                 {"url", choice.clear_override ? "" : choice.url},
                                 {"model", choice.clear_override ? "" : choice.model},
                                 {"effort", choice.effort_changed ? choice.effort : ""}});
             confirm("Model", display[static_cast<size_t>(idx)].title, choice.effort_changed ? choice.effort : current_effort);
             return CommandResult::Continue;
         }});

    register_command({"effort", "Set reasoning effort: /effort <effort-level> (no args = list available)",
                      [](ChatView& view, const std::string& args) {
                          std::string chat = open_chat();
                          if (chat.empty()) {
                              std::cout << "No active session.\n";
                              return CommandResult::Continue;
                          }

                          std::string chosen = args;
                          if (chosen.empty()) {
                              const auto effort = tui::chat_info(chat).at("effort");
                              const std::string current = effort.at("chosen"), inherited = effort.at("inherited");
                              static const std::vector<std::string> values = {"low", "medium", "high", "xhigh", "max"};
                              static const std::vector<std::string> labels = {"Low", "Medium", "High", "XHigh", "Max"};
                              static const std::vector<std::string> descriptions = {
                                  "Fastest replies with minimal thinking — best for quick edits and simple questions.",
                                  "Balanced speed and reasoning quality for most tasks.",
                                  "Deeper step-by-step reasoning for complex refactors and debugging.",
                                  "Extended reasoning depth for hard architectural and multi-file problems.",
                                  "Maximum reasoning budget for the toughest open-ended investigations.",
                              };
                              auto find_idx = [&](const std::string& val) {
                                  const auto it = std::find(values.begin(), values.end(), val);
                                  return it == values.end() ? 1 : static_cast<int>(it - values.begin());
                              };
                              const int def_idx = find_idx(inherited);
                              const int cur_idx = current.empty() ? def_idx : find_idx(current);
                              const auto result =
                                  tui::effort_slider_select(scoped_title("Effort"), labels, descriptions, cur_idx, def_idx);
                              if (result.index < 0 || result.index >= static_cast<int>(values.size())) {
                                  tui::print_status("Effort", "unchanged", "", tui::kGray);
                                  return CommandResult::Continue;
                              }
                              const std::string& picked_val = values[static_cast<size_t>(result.index)];
                              const std::string& picked_label = labels[static_cast<size_t>(result.index)];
                              if (result.set_default) {
                                  try {
                                      tui::runtime().patch("/configuration/defaults", {{"reasoning_effort", picked_val}});
                                      tui::print_status("Default effort", picked_label);
                                  } catch (const RuntimeError& error) {
                                      std::cout << error.what() << "\n";
                                  }
                                  return CommandResult::Continue;
                              }
                              tui::print_status("Effort", picked_label);
                              chosen = picked_val;
                          }

                          return run_session_command("/effort " + chosen, view, !args.empty());
                      }});
}
