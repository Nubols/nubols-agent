#include "http/response.hpp"
#include "http/route_groups.hpp"
#include "runtime/execution/shell_command.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/terminals.hpp"
#include "util/base64.hpp"

#include "httplib.h"

#include <charconv>

namespace nebula::http {
namespace {

void fail(httplib::Response& res, int status, const std::string& error) {
    res.status = status;
    res.set_content(json{{"ok", false}, {"error", error}}.dump(), "application/json");
}

bool chat_open(const std::string& chat) {
    return chat_exists(chat) || (is_transient_chat(chat) && SessionManager::instance().get(chat));
}

struct Target {
    std::shared_ptr<Terminal> terminal;
    std::shared_ptr<runtime::ShellRun> shell;
};
Target find_target(const std::string& chat, const std::string& name) {
    if (const auto shell = runtime::find_shell_command(chat, name))
        return {shell->terminal, shell};
    return {terminals::find(chat, name), nullptr};
}

bool optional_string(const json& body, const char* key) {
    return !body.contains(key) || body[key].is_string();
}

void stream_terminal(const Target& target, std::size_t offset, const std::shared_ptr<void>& slot, httplib::Response& res) {
    struct Reader {
        std::shared_ptr<Terminal> terminal;
        explicit Reader(std::shared_ptr<Terminal> source)
            : terminal(std::move(source)) {
            terminal->attach_reader();
        }
        ~Reader() {
            terminal->detach_reader();
        }
    };
    auto reader = std::make_shared<Reader>(target.terminal);
    res.set_header("Cache-Control", "no-cache");
    res.set_header("X-Accel-Buffering", "no");
    res.set_chunked_content_provider(
        "text/event-stream",
        [reader, slot, offset, shell = target.shell, first = true](size_t, httplib::DataSink& sink) mutable -> bool {
            auto& terminal = *reader->terminal;
            const auto size = first ? terminal.raw_end() : 0;
            const auto chunk = terminal.read_raw(offset, std::chrono::milliseconds(first ? 0 : 2000));
            std::string frame;
            if (first)
                frame += "data: " +
                         json{{"type", "terminal_start"},
                              {"terminal", terminal.name()},
                              {"interactive", terminal.interactive()},
                              {"size", size}}
                             .dump() +
                         "\n\n";
            first = false;
            if (!chunk.data.empty())
                frame +=
                    "data: " +
                    json{{"type", "terminal_output"}, {"offset", chunk.offset}, {"data", util::base64_encode(chunk.data)}}.dump() +
                    "\n\n";
            offset = chunk.offset + chunk.data.size();
            if (chunk.exited) {
                json end = {{"type", "terminal_exit"}, {"exit_code", terminal.exit_code().value_or(-1)}};
                if (shell) // its history entry is saved right after the exit
                    end.update(shell->result.get());
                frame += "data: " + end.dump() + "\n\ndata: [DONE]\n\n";
            } else if (frame.empty()) {
                frame = ": keepalive\n\n";
            }
            if (!sink.write(frame.data(), frame.size()))
                return false;
            if (chunk.exited)
                sink.done();
            return true;
        });
}

} // namespace

bool read_terminal_size(const json& body, unsigned short& rows, unsigned short& columns) {
    for (const auto& [key, value] : {std::pair{"rows", &rows}, std::pair{"columns", &columns}}) {
        if (!body.contains(key))
            continue;
        if (!body[key].is_number_integer() || body[key].get<long long>() < 1 || body[key].get<long long>() > 10000)
            return false;
        *value = body[key].get<unsigned short>();
    }
    return true;
}

void setup_terminal_routes(httplib::Server& svr, const std::shared_ptr<StreamSlots>& stream_slots) {
    // The chat's terminals: GET lists them; changes stream on
    // /chat/:name/events as {"type":"terminals","items":[...]}.
    terminals::set_change_listener([](const std::string& chat) {
        if (auto bus = SessionManager::instance().event_bus(chat))
            bus->push({{"type", "terminals"}, {"items", terminals::list_json(chat)}});
    });
    svr.Get(R"(/chat/([^/]+)/terminals)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        res.set_content(json{{"items", terminals::list_json(req.matches[1])}}.dump(), "application/json");
    });
    // POST /chat/:name/terminals/:terminal/stop: the user stops it. As in the
    // TUI, no notice starts a turn; the agent sees the exit when it next reads.
    svr.Post(R"(/chat/([^/]+)/terminals/([^/]+)/stop)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto terminal = find_target(req.matches[1], req.matches[2]).terminal;
        if (!terminal) {
            res.status = 404;
            res.set_content(R"({"ok":false,"error":"no terminal with that name"})", "application/json");
            return;
        }
        // {"notify": true}: the agent hears of the exit, as if it had ended.
        const auto body = json::parse(req.body.empty() ? "{}" : req.body, nullptr, false);
        const bool notify = body.is_object() && body.contains("notify") && body["notify"] == true;
        if (terminal->running()) {
            if (!notify)
                terminal->claim_report();
            terminal->stop();
            terminal->wait({}, std::chrono::seconds(3), std::nullopt, nullptr);
        }
        res.set_content(json{{"ok", true}, {"exit_code", terminal->exit_code().value_or(-1)}}.dump(), "application/json");
    });

    // POST /chat/:name/terminals {"name","command"?,"rows"?,"columns"?}: a
    // terminal of the user's own. The agent is not told when it ends.
    svr.Post(R"(/chat/([^/]+)/terminals)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const std::string chat = req.matches[1];
        const auto body = json::parse(req.body, nullptr, false);
        TerminalSpec spec;
        if (!body.is_object() || !optional_string(body, "name") || !optional_string(body, "command") ||
            (body.contains("user_shell") && !body["user_shell"].is_boolean()) || !read_terminal_size(body, spec.rows, spec.columns))
            return fail(res, 400, "expected name, command, rows, columns and user_shell");
        if (!chat_open(chat))
            return fail(res, 404, "chat not found");
        spec.chat = chat;
        spec.name = body.value("name", "");
        spec.command = body.value("command", "");
        spec.notify = false;
        spec.user_shell = body.value("user_shell", false);
        if (const auto existing = terminals::find(chat, spec.name)) {
            if (existing->running())
                return fail(res, 409, "'" + spec.name + "' is already running");
            terminals::forget(existing); // reuse the name of a finished one
        }
        const auto session = SessionManager::instance().get_or_create(chat);
        spec.working_directory = session.cwd.empty() ? session.workspace_root : session.cwd;
        spec.workspace_root = session.workspace_root;
        spec.security_mode = session.security_mode;
        std::string error;
        const auto terminal = terminals::open(spec, &error);
        if (!terminal)
            return fail(res, 409, error);
        res.status = 201;
        res.set_content(json{{"ok", true}, {"terminal", terminal->name()}}.dump(), "application/json");
    });

    // POST /chat/:name/shell {"command","rows"?,"columns"?,"term"?}: the
    // user's `!command`. It joins the history when it ends; no turn starts.
    svr.Post(R"(/chat/([^/]+)/shell)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        runtime::ShellRequest request;
        if (!body.is_object() || !body.contains("command") || !body["command"].is_string() || !optional_string(body, "term") ||
            !read_terminal_size(body, request.rows, request.columns))
            return fail(res, 400, "expected command, rows, columns and term");
        request.chat = req.matches[1];
        request.command = body["command"];
        request.term = body.value("term", "");
        if (request.command.empty() || request.command.find('\0') != std::string::npos || request.term.find('\0') != std::string::npos)
            return fail(res, 400, "command must be nonempty text");
        if (!chat_open(request.chat))
            return fail(res, 404, "chat not found");
        std::string error;
        const auto run = runtime::start_shell_command(request, &error);
        if (!run)
            return fail(res, error == "busy" ? 409 : 500, error == "busy" ? "the chat is busy" : error);
        res.status = 201;
        res.set_content(json{{"ok", true}, {"terminal", run->id}, {"run_id", run->run_id}}.dump(), "application/json");
    });

    // GET /chat/:name/terminals/:terminal/stream?offset=N: raw output as SSE.
    svr.Get(R"(/chat/([^/]+)/terminals/([^/]+)/stream)", [stream_slots](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        std::size_t offset = 0;
        const auto text = req.get_param_value("offset");
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), offset);
        if (!text.empty() && (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size()))
            return fail(res, 400, "offset must be a byte position");
        const auto target = find_target(req.matches[1], req.matches[2]);
        if (!target.terminal)
            return fail(res, 404, "no terminal with that name");
        const auto slot = stream_slots->acquire(res);
        if (slot)
            stream_terminal(target, offset, slot, res);
    });

    // POST .../input {"data": "<base64>"}: what the user typed, byte for byte.
    svr.Post(R"(/chat/([^/]+)/terminals/([^/]+)/input)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        const auto bytes = body.is_object() && body.contains("data") && body["data"].is_string()
                               ? util::base64_decode(body["data"].get<std::string>())
                               : std::nullopt;
        if (!bytes)
            return fail(res, 400, "data must be base64");
        const auto terminal = find_target(req.matches[1], req.matches[2]).terminal;
        if (!terminal)
            return fail(res, 404, "no terminal with that name");
        if (!terminal->write_input(*bytes))
            return fail(res, 409, "the terminal takes no input");
        res.set_content(R"({"ok":true})", "application/json");
    });

    // POST .../size {"rows","columns"}
    svr.Post(R"(/chat/([^/]+)/terminals/([^/]+)/size)", [](const httplib::Request& req, httplib::Response& res) {
        set_cors(res);
        const auto body = json::parse(req.body, nullptr, false);
        unsigned short rows = 0, columns = 0;
        if (!body.is_object() || !read_terminal_size(body, rows, columns) || !rows || !columns)
            return fail(res, 400, "expected rows and columns");
        const auto terminal = find_target(req.matches[1], req.matches[2]).terminal;
        if (!terminal)
            return fail(res, 404, "no terminal with that name");
        terminal->resize(rows, columns);
        res.set_content(R"({"ok":true})", "application/json");
    });
}

} // namespace nebula::http
