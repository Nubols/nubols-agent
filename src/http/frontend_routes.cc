#include "config/agent_md.hpp"
#include "config/ext_commands.hpp"
#include "config/mcp.hpp"
#include "config/skills.hpp"
#include "http/frontend_events.hpp"
#include "http/frontend_view.hpp"
#include "http/http_server.hpp"
#include "http/message_view.hpp"
#include "http/response.hpp"
#include "http/route_groups.hpp"
#include "http/sse_encoder.hpp"
#include "runtime/configuration/commands.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/configuration/model_picker.hpp"
#include "runtime/execution/interactive_turn.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_context.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/execution/unread_chats.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "util/json_io.hpp"

#include "platform/fs.hpp"
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>

// Routes for a frontend that shows one chat at a time and keeps its own
// screen, such as the terminal. docs/api.md describes them.

using nebula::http::set_cors;

namespace {
void reply(httplib::Response& res, const json& body, int status = 200) {
    res.status = status;
    res.set_content(body.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
}
void fail(httplib::Response& res, int status, const std::string& error) {
    reply(res, {{"error", error}}, status);
}

bool known_chat(const std::string& chat) {
    return is_transient_chat(chat) ? SessionManager::instance().get(chat).has_value() : chat_exists(chat);
}

std::string pending_path(const std::string& chat) {
    return nebula_dir() + "/pending/" + chat + ".json";
}

json custom_banner_json() {
    std::ifstream file(nebula_dir() + "/banner.txt");
    if (!file.is_open())
        return nullptr;
    std::ostringstream text;
    if (file.good())
        text << file.rdbuf();
    return text.str();
}

// The prompts typed before, oldest first, in the format terminals share.
constexpr std::size_t kRecallLimit = 500;
std::mutex recall_mutex;
std::string recall_path() {
    return nebula_dir() + "/history";
}
std::vector<std::string> load_recall() {
    std::vector<std::string> out;
    std::ifstream file(recall_path());
    for (std::string line; std::getline(file, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.empty() || line[0] != '\x1f') { // written by older versions
            out.push_back(line);
            continue;
        }
        std::string text;
        for (std::size_t i = 1; i < line.size(); ++i) {
            if (line[i] != '\\' || i + 1 == line.size())
                text += line[i];
            else {
                ++i;
                text += line[i] == 'n' ? '\n' : line[i] == 'r' ? '\r' : line[i];
            }
        }
        out.push_back(std::move(text));
    }
    return out;
}
void add_recall(const std::string& text) {
    std::lock_guard<std::mutex> lock(recall_mutex);
    auto entries = load_recall();
    if (!entries.empty() && entries.back() == text)
        return;
    entries.push_back(text);
    if (entries.size() > kRecallLimit)
        entries.erase(entries.begin(), entries.end() - kRecallLimit);
    std::string out;
    for (const auto& entry : entries) {
        out += '\x1f';
        for (const char ch : entry) {
            if (ch == '\\')
                out += "\\\\";
            else if (ch == '\n')
                out += "\\n";
            else if (ch == '\r')
                out += "\\r";
            else
                out += ch;
        }
        out += '\n';
    }
    // Prompts are private: the file is only for its owner.
    (void)nebula::platform::atomic_write_file(
        recall_path(),
        [&out](const std::function<bool(const char*, std::size_t)>& sink) {
            return sink(out.data(), out.size());
        },
        0600);
}

// Commands a client may still cancel, by the id it chose.
std::mutex commands_mutex;
std::map<std::string, std::shared_ptr<std::atomic<bool>>> running_commands;

struct RunningCommand {
    std::string id;
    std::shared_ptr<std::atomic<bool>> cancel = std::make_shared<std::atomic<bool>>(false);
    explicit RunningCommand(std::string value)
        : id(std::move(value)) {
        std::lock_guard<std::mutex> lock(commands_mutex);
        running_commands[id] = cancel;
    }
    ~RunningCommand() {
        std::lock_guard<std::mutex> lock(commands_mutex);
        const auto found = running_commands.find(id);
        if (found != running_commands.end() && found->second == cancel)
            running_commands.erase(found);
    }
};

// Runs a command for the terminal: its output is returned, not recorded.
// "snapshot" reads the saved chat without waiting for a running turn.
void run_command(const httplib::Request& req, httplib::Response& res) {
    set_cors(res);
    const std::string chat = req.matches[1];
    const auto body = json::parse(req.body, nullptr, false);
    if (!body.is_object() || !body.contains("message") || !body["message"].is_string() || !body.contains("id") ||
        !body["id"].is_string() || (body.contains("snapshot") && !body["snapshot"].is_boolean()) ||
        !nebula::runtime::is_command_line(body["message"]))
        return fail(res, 400, "expected a command as message, and an id");
    if (!known_chat(chat))
        return fail(res, 404, "chat not found");
    RunningCommand command(body["id"]);
    auto stopped = [&] {
        return g_stop.load() || command.cancel->load() || req.is_connection_closed();
    };
    std::optional<ChatLock> lock;
    if (!body.value("snapshot", false)) {
        lock.emplace(chat, stopped);
        if (!lock->owns_lock())
            return reply(res, {{"cancelled", true}});
    }
    const auto session = SessionManager::instance().get_or_create(chat);
    RunContext context;
    context.session_name = chat;
    context.working_directory = session.cwd;
    RunContextScope scope(std::move(context));

    auto snapshot = load_chat_snapshot(chat);
    json messages = std::move(snapshot.messages);
    const std::size_t previous = messages.size();
    const auto result = nebula::runtime::dispatch_session_command(chat, body["message"], messages, command.cancel.get(), [&] {
        return req.is_connection_closed();
    });
    if (result.history_changed && messages.size() > previous) {
        if (is_transient_chat(chat))
            for (std::size_t i = previous; i < messages.size(); ++i)
                append_transient_message(chat, messages[i]);
        else
            // Added to the latest history: these are passive events.
            update_chat(chat, [&](json& saved) {
                for (std::size_t i = previous; i < messages.size(); ++i)
                    saved.push_back(messages[i]);
            });
    }
    json output = json::array();
    for (const auto& item : result.output)
        output.push_back({{"kind", item.kind}, {"label", item.label}, {"values", item.values}});
    reply(res, {{"output", std::move(output)},
                {"data", result.data},
                {"run_agent", result.run_agent},
                {"message", result.user_message},
                {"history_changed", result.history_changed}});
}

bool valid_model_choice(const json& body) {
    if (!body.is_object() || (body.contains("effort") && !body["effort"].is_string()))
        return false;
    for (const char* name : {"provider", "url", "model"})
        if (!body.contains(name) || !body[name].is_string())
            return false;
    return true;
}

void open_chat(const httplib::Request& req, httplib::Response& res) {
    set_cors(res);
    const std::string chat = req.matches[1];
    const auto body = req.body.empty() ? json::object() : json::parse(req.body, nullptr, false);
    if (!body.is_object() || (body.contains("agent") && !body["agent"].is_string()) ||
        (body.contains("security_mode") && !body["security_mode"].is_string()))
        return fail(res, 400, "agent and security_mode must be strings");
    const auto mode = body.contains("security_mode") ? parse_security_mode(body["security_mode"]) : std::nullopt;
    if (body.contains("security_mode") && !mode)
        return fail(res, 400, "unknown security mode");
    if (mode)
        if (const auto error = nebula::runtime::validate_configuration_setting("security_mode", body["security_mode"]); !error.empty())
            return fail(res, 400, error);
    if (!known_chat(chat))
        return fail(res, 404, "chat not found");
    const std::string requested = body.value("agent", "");
    std::optional<AgentDef> agent;
    if (!requested.empty())
        agent = load_agent_file(requested, load_session_cwd(chat));
    else if (const auto [name, definition] = load_session_agent(chat); !name.empty())
        agent = load_agent_file(name, load_session_cwd(chat));
    else if (!definition.empty())
        agent = parse_agent_md(definition);
    const bool found = requested.empty() || agent;
    set_active_chat(chat);
    auto& sessions = SessionManager::instance();
    const auto opened = sessions.get_or_create(chat, agent, /*warm_mcps_async=*/true);
    if (!opened.loaded_mcps.empty()) {
        auto mcps = opened.loaded_mcps;
        auto cwd = opened.cwd;
        TaskSupervisor::instance().start("mcp-warmup", [mcps = std::move(mcps), cwd = std::move(cwd)] {
            for (const auto& mcp_name : mcps) {
                if (g_stop.load())
                    return;
                ensure_mcp_server(mcp_name, cwd);
            }
        });
    }
    if (agent)
        sessions.set_agent(chat, *agent);
    if (agent && !requested.empty())
        save_session_agent(chat, agent->name, agent->name.empty() ? agent->prompt : "");
    if (mode)
        nebula::runtime::configure_security_mode(chat, *mode);
    // An unsaved chat has no saved agent yet: describe the one in use.
    auto info = frontend_chat_json(chat, is_transient_chat(chat) && !requested.empty() ? "session" : "saved");
    info["agent_found"] = found;
    info["banner"] = custom_banner_json();
    reply(res, info);
}

void start_turn(const httplib::Request& req, httplib::Response& res, const std::shared_ptr<nebula::http::StreamSlots>& slots) {
    set_cors(res);
    const std::string chat = req.matches[1];
    const auto body = json::parse(req.body, nullptr, false);
    const bool message = body.is_object() && body.contains("message");
    const bool event = body.is_object() && body.contains("event");
    if (!body.is_object() || (message && event) ||
        (message && (!body["message"].is_string() || body["message"].get<std::string>().empty())) ||
        (event && (!body["event"].is_object() || body["event"].value("role", "") != "event")) ||
        (body.contains("history_revision") && !body["history_revision"].is_string()))
        return fail(res, 400, "expected a message or an event, and the chat's history_revision");
    if (!known_chat(chat))
        return fail(res, 404, "chat not found");
    auto slot = slots->acquire(res);
    if (!slot)
        return;
    json added;
    if (message)
        added = {{"role", "user"}, {"content", body["message"]}};
    else if (event)
        added = body["event"];
    nebula::runtime::InteractiveTurn turn;
    try {
        turn = nebula::runtime::start_interactive_turn(chat, added, body.value("history_revision", ""));
    } catch (const ChatHistoryConflict&) {
        return fail(res, 409, "history_conflict");
    } catch (const std::invalid_argument& error) {
        return fail(res, 400, error.what());
    }
    res.set_header("Cache-Control", "no-cache");
    res.set_header("X-Accel-Buffering", "no");
    const std::string first = sse(json{{"type", "turn_started"},
                                       {"chat", turn.chat},
                                       {"run_id", turn.run_id},
                                       {"published", turn.published},
                                       {"title_pending", turn.title_pending}});
    // The bus goes on after this turn: the answer ends with the turn.
    const std::string last = json("live_run_end").dump(), id = json(turn.run_id).dump();
    res.set_chunked_content_provider(
        "text/event-stream", [turn, slot, first, last, id, started = false, ended = false](size_t, httplib::DataSink& sink) mutable {
            if (!started) {
                started = true;
                return sink.write(first.data(), first.size());
            }
            if (ended) {
                static const std::string done = "data: [DONE]\n\n";
                if (!sink.write(done.data(), done.size()))
                    return false;
                sink.done();
                return true;
            }
            const auto frame = next_chat_frame(*turn.channel, *turn.reader, true);
            // Quotes inside an event's text are escaped, so this matches only its type.
            ended = frame.empty() || (frame.find("\"type\":" + last) != std::string::npos && frame.find(id) != std::string::npos);
            return frame.empty() || sink.write(frame.data(), frame.size());
        });
}
} // namespace

void nebula::http::setup_frontend_routes(httplib::Server& svr, const std::shared_ptr<StreamSlots>& stream_slots) {
    // `client` names this frontend among others following the same runtime.
    svr.Get("/frontend/events", [stream_slots](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string client = req.get_param_value("client");
        if (client.size() > 128)
            return fail(res, 400, "client is too long");
        auto slot = stream_slots->acquire(res);
        if (!slot)
            return;
        auto channel = connect_frontend(client);
        res.set_header("Cache-Control", "no-cache");
        res.set_header("X-Accel-Buffering", "no");
        res.set_chunked_content_provider(
            "text/event-stream",
            [channel, slot, reader = channel->subscribe()](size_t, httplib::DataSink& sink) {
                const auto next = channel->pop(*reader, std::chrono::seconds(2));
                if (next.state == EventChannel::Read::State::Closed) {
                    sink.done();
                    return true;
                }
                const std::string frame =
                    next.state == EventChannel::Read::State::Timeout
                        ? ": heartbeat\n\n"
                        : "data: " + next.event->data().dump(-1, ' ', false, json::error_handler_t::replace) + "\n\n";
                return sink.write(frame.data(), frame.size());
            },
            [channel](bool) {
                disconnect_frontend(channel);
            });
    });

    // The chat on screen. Hooks for "the open chat" go to it.
    svr.Put("/frontend/focus", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("chat") || !body["chat"].is_string())
            return fail(res, 400, "chat must be a string");
        const std::string chat = body["chat"];
        if (!chat.empty() && !known_chat(chat))
            return fail(res, 404, "chat not found");
        if (body.contains("client") && body["client"].is_string() && !body["client"].get<std::string>().empty())
            focus_frontend(body["client"], chat);
        if (chat.empty())
            clear_active_chat();
        else {
            set_active_chat(chat);
            nebula::runtime::mark_chat_read(chat);
        }
        reply(res, {{"ok", true}});
    });

    svr.Get("/frontend/banner", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        const auto banner = custom_banner_json();
        reply(res, {{"custom", banner.is_string()}, {"text", banner.is_string() ? banner.get<std::string>() : std::string{}}});
    });

    svr.Get("/frontend/recall", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        std::lock_guard<std::mutex> lock(recall_mutex);
        reply(res, {{"entries", load_recall()}});
    });
    svr.Post("/frontend/recall", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("entry") || !body["entry"].is_string() || body["entry"].get<std::string>().empty())
            return fail(res, 400, "entry must be a nonempty string");
        add_recall(body["entry"]);
        reply(res, {{"ok", true}});
    });

    svr.Get(R"(/frontend/chats/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat = req.matches[1];
        const auto agent = req.has_param("agent") ? req.get_param_value("agent") : "saved";
        if (agent != "saved" && agent != "session" && agent != "none")
            return fail(res, 400, "agent must be saved, session or none");
        if (!known_chat(chat))
            return fail(res, 404, "chat not found");
        reply(res, frontend_chat_json(chat, agent));
    });
    // Opens a chat on screen with its saved agent, or with the one given.
    svr.Post(R"(/frontend/chats/([^/]+)/open)", open_chat);
    // The skills and MCP servers to choose from, and the chat's choice (null:
    // the agent's own).
    svr.Get(R"(/frontend/chats/([^/]+)/capabilities)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat = req.matches[1];
        if (!known_chat(chat))
            return fail(res, 404, "chat not found");
        const auto session = SessionManager::instance().get_or_create(chat);
        json skills = json::array(), mcps = json::array();
        for (const auto& [name, _] : all_skills(session.cwd))
            skills.push_back(name);
        for (const auto& [name, _] : mcp_catalog(session.cwd))
            mcps.push_back(name);
        auto chosen = [](const std::optional<std::vector<std::string>>& names) {
            return names ? json(*names) : json(nullptr);
        };
        reply(res, {{"skills", {{"names", skills}, {"selected", chosen(session.selected_skills)}}},
                    {"mcps", {{"names", mcps}, {"selected", chosen(session.selected_mcps)}}}});
    });

    svr.Get("/frontend/models", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        reply(res, nebula::runtime::model_choices(req.get_param_value("chat")));
    });
    svr.Post("/frontend/models/prefetch", [](const httplib::Request&, httplib::Response& res) {
        set_cors(res);
        nebula::runtime::prefetch_models();
        reply(res, {{"ok", true}}, 202);
    });
    svr.Put("/frontend/models/default", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        if (!valid_model_choice(body) || body["model"].get<std::string>().empty())
            return fail(res, 400, "expected provider, url and model, and an optional effort");
        try {
            const auto saved =
                nebula::runtime::save_default_model(body["provider"], body["url"], body["model"], body.value("effort", ""));
            reply(res, {{"applies", saved.applies}, {"notice", saved.notice}});
        } catch (const std::exception&) {
            fail(res, 500, "Could not save the default model.");
        }
    });
    // An empty model returns the chat to the default.
    svr.Put(R"(/frontend/chats/([^/]+)/model)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat = req.matches[1];
        const auto body = json::parse(req.body, nullptr, false);
        if (!valid_model_choice(body))
            return fail(res, 400, "expected provider, url and model, and an optional effort");
        if (!known_chat(chat))
            return fail(res, 404, "chat not found");
        nebula::runtime::configure_model_selection(chat, body["provider"], body["url"], body["model"]);
        if (const auto effort = body.value("effort", ""); !effort.empty()) {
            const auto applied = nebula::runtime::configure_session(chat, {{"reasoning_effort", effort}});
            if (applied.contains("error"))
                return reply(res, applied, 400);
        }
        reply(res, {{"ok", true}});
    });

    svr.Get(R"(/frontend/chats/([^/]+)/history)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat = req.matches[1];
        if (!known_chat(chat))
            return fail(res, 404, "chat not found");
        const auto snapshot = load_chat_snapshot(chat);
        reply(res, {{"history_revision", snapshot.revision},
                    {"messages", transcript_for_api(snapshot.messages, false)},
                    {"summary", load_session_compaction(chat).value("summary", "")}});
    });
    svr.Get(R"(/frontend/chats/([^/]+)/commands)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        json out = json::array();
        for (const auto& [name, command] : all_ext_commands(load_session_cwd(req.matches[1])))
            out.push_back({{"name", name}, {"description", command.description}});
        reply(res, {{"commands", std::move(out)}});
    });
    svr.Post(R"(/frontend/chats/([^/]+)/commands)", run_command);
    svr.Delete(R"(/frontend/commands/([^/]+))", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::lock_guard<std::mutex> lock(commands_mutex);
        const auto found = running_commands.find(req.matches[1]);
        if (found == running_commands.end())
            return fail(res, 404, "no running command with that id");
        found->second->store(true);
        reply(res, {{"ok", true}});
    });

    // What waits for this chat's turn, as the terminal keeps it: its own
    // commands and shell lines too, which run only when it is open there.
    svr.Get(R"(/frontend/chats/([^/]+)/pending)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        reply(res, {{"entries", nebula::json_io::load_array(pending_path(req.matches[1]))}});
    });
    svr.Put(R"(/frontend/chats/([^/]+)/pending)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        bool valid = body.is_object() && body.contains("entries") && body["entries"].is_array();
        if (valid)
            for (const auto& entry : body["entries"])
                valid = valid && (entry.is_string() ||
                                  (entry.is_object() && entry.size() == 1 && entry.contains("event") && entry["event"].is_object()));
        if (!valid)
            return fail(res, 400, "entries must hold text or events");
        if (!known_chat(req.matches[1]))
            return fail(res, 404, "chat not found");
        nebula::json_io::atomic_write_json(pending_path(req.matches[1]), body["entries"]);
        reply(res, {{"ok", true}});
    });

    svr.Post(R"(/frontend/chats/([^/]+)/turns)", [stream_slots](const httplib::Request& req, httplib::Response& res) {
        start_turn(req, res, stream_slots);
    });
    svr.Post(R"(/frontend/chats/([^/]+)/steer)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        if (!body.is_object() || !body.contains("message") || !body["message"].is_string() ||
            body["message"].get<std::string>().empty())
            return fail(res, 400, "message must be a nonempty string");
        nebula::runtime::steer_interactive_turn(req.matches[1], body["message"]);
        reply(res, {{"ok", true}}, 202);
    });
    svr.Delete(R"(/frontend/chats/([^/]+)/steer)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        reply(res, {{"messages", nebula::runtime::take_back_steered(req.matches[1])}});
    });
}
