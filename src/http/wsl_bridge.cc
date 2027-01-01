#include "http/wsl_bridge.hpp"
#include "client/runtime_client.hpp"
#include "hooks/hooks_runner.hpp"
#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "platform/subprocess.hpp"
#include "remote/claude_cli_source.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/run_status_bus.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/paths.hpp"
#include "runtime/wsl_side.hpp"
#include "session/session.hpp"
#include "util/debug_log.hpp"
#include "util/json_io.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace nebula::http::wsl {
namespace {
using json = nebula::Json;
using Clock = std::chrono::steady_clock;
using nebula::client::Endpoint;
using nebula::client::RuntimeClient;
namespace side = nebula::runtime::wsl;
using side::Folder;
using side::linux_path;
using side::parse_folder;
using side::valid_distro;
using side::windows_path;

// A first start boots WSL and copies the program.
constexpr auto kStartLimit = std::chrono::seconds(60);
// Windows reaches a newly opened WSL port only after a moment.
constexpr auto kAnswerLimit = std::chrono::seconds(15);
// Unused for this long, WSL may sleep again.
constexpr auto kIdleLimit = std::chrono::minutes(10);

// Copies the program into the distribution (Windows cannot replace one that
// runs) and joins, or starts, the runtime that works there for this one: with
// this one's .nubols folder, and a place of its own for what is not shared.
constexpr const char* kJoin = R"sh(set -eu
umask 077
source=$(wslpath -u "$1")
hash=$(sha256sum -- "$source"); hash=${hash%% *}
directory="$HOME/.cache/nubols-desktop/runtimes/$hash"
target="$directory/nubols"
existing=""
if test -f "$target"; then existing=$(sha256sum -- "$target"); existing=${existing%% *}; fi
if test "$existing" != "$hash"; then
  mkdir -p -- "$directory"
  temporary=$(mktemp "$directory/.nubols.XXXXXX")
  trap 'rm -f -- "$temporary"' EXIT HUP INT TERM
  cp -- "$source" "$temporary"
  chmod 700 "$temporary"
  mv -f -- "$temporary" "$target"
  trap - EXIT HUP INT TERM
fi
cd "$HOME"
state="$HOME/.local/state/nubols/$(printf %s "$5" | cksum | cut -d" " -f1)"
mkdir -p -- "$state"
test -z "${7:-}" || export NUBOLS_ANTIGRAVITY_CLI="$7"
exec env NUBOLS_CLAUDE_CODE="$2" NUBOLS_WINDOWS_HOME="${8:-}" NUBOLS_WINDOWS_CLAUDE="${9:-}" NUBOLS_HTTP_ALLOWED_ORIGINS="$3" NUBOLS_WSL_SIDE="$4" NUBOLS_DIR="$(wslpath -u "$5")" \
  NUBOLS_WORKSPACE_ROOT="$(wslpath -u "$6")" NUBOLS_STATE_DIR="$state" "$target" --local-runtime)sh";

std::string text(const json& object, const char* key) {
    return object.is_object() && object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : "";
}

struct Unavailable : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// The runtime of one distribution.
class Side {
public:
    explicit Side(std::string distro)
        : distro_(std::move(distro)) {}
    ~Side() {
        close();
    }

    // Its address, starting it first when it does not run. Throws Unavailable.
    Endpoint endpoint() {
        std::unique_lock<std::mutex> lock(mutex_);
        used_ = Clock::now();
        changed_.wait(lock, [&] {
            return state_ != State::Starting && state_ != State::Stopping;
        });
        if (closed_)
            throw Unavailable("Nubols is closing.");
        if (state_ == State::Up)
            return endpoint_;
        state_ = State::Starting;
        lock.unlock();
        if (keeper_.joinable())
            keeper_.join();
        std::string problem;
        Endpoint found;
        std::unique_ptr<nebula::platform::Subprocess> process;
        try {
            process = join(found);
        } catch (const std::exception& error) {
            problem = error.what();
        }
        lock.lock();
        if (problem.empty() && closed_)
            problem = "Nubols is closing.";
        if (!problem.empty()) {
            state_ = State::Down;
            changed_.notify_all();
            nebula::debug::write("wsl.start_failed", {{"distro", distro_}, {"error", problem}});
            throw Unavailable("Cannot start Nubols in " + distro_ + " (WSL): " + problem);
        }
        endpoint_ = found;
        process_ = std::move(process);
        state_ = State::Up;
        used_ = Clock::now();
        keeper_ = std::thread([this] {
            keep();
        });
        changed_.notify_all();
        nebula::debug::write("wsl.started", {{"distro", distro_}});
        return endpoint_;
    }

    bool up() {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_ == State::Up;
    }
    json runs() {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_ == State::Up ? runs_ : json::array();
    }
    bool follows_asks_first() {
        std::lock_guard<std::mutex> lock(mutex_);
        return asks_first_;
    }

    // Keeps WSL awake while a request or stream is open.
    std::shared_ptr<void> use() {
        ++open_;
        return std::shared_ptr<void>(nullptr, [this](void*) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                used_ = Clock::now();
            }
            --open_;
        });
    }

    void close() {
        std::unique_lock<std::mutex> lock(mutex_);
        closed_ = true;
        if (stream_)
            stream_->stop();
        changed_.notify_all();
        changed_.wait(lock, [&] {
            return state_ != State::Starting;
        });
        lock.unlock();
        if (keeper_.joinable())
            keeper_.join();
    }

private:
    enum class State { Down, Starting, Up, Stopping };

    std::unique_ptr<nebula::platform::Subprocess> join(Endpoint& found) {
        const side::Setup setup = side::setup();
        std::string program = setup.program;
        if (program.empty())
            throw Unavailable("open the Nubols app once, which brings the Linux program.");
        std::replace(program.begin(), program.end(), '\\', '/');
        nebula::platform::SubprocessOptions options;
        options.argv = {"wsl.exe", "--distribution", distro_};
        if (const auto user = setup.users.find(distro_); user != setup.users.end())
            options.argv.insert(options.argv.end(), {"--user", user->second});
        const char* origins = std::getenv("NUBOLS_HTTP_ALLOWED_ORIGINS");
        const char* antigravity = std::getenv("NUBOLS_WSL_ANTIGRAVITY");
        options.argv.insert(options.argv.end(),
                            {"--cd", "~", "--exec", "sh", "-c", kJoin, "nubols-wsl", program, setup.claude_in(distro_),
                             origins ? origins : "", distro_, nebula_dir(), nebula_workspace_root(), antigravity ? antigravity : "",
                             nebula::platform::home_dir(), claude_cli_executable()});
        options.env["WSL_UTF8"] = "1";
        options.stdin_pipe = options.stdout_pipe = options.stderr_pipe = true;
        std::string error;
        auto process = nebula::platform::Subprocess::spawn(options, &error);
        if (!process)
            throw Unavailable("WSL is not installed" + (error.empty() ? "." : " (" + error + ")."));
        const auto deadline = Clock::now() + kStartLimit;
        std::string line, problem;
        char buffer[4096];
        bool ended = false;
        while (line.find('\n') == std::string::npos && !ended && Clock::now() < deadline && !closed_) {
            const int read = process->read_stdout(buffer, sizeof buffer, 200);
            if (read > 0)
                line.append(buffer, static_cast<std::size_t>(read));
            ended = read < 0;
            for (int more; (more = process->read_stderr(buffer, sizeof buffer, 0)) > 0 && problem.size() < 4096;)
                problem.append(buffer, static_cast<std::size_t>(more));
        }
        const json details = json::parse(line.substr(0, line.find('\n')), nullptr, false);
        if (!details.is_object() || !details.contains("port") || !details["port"].is_number_integer()) {
            process->terminate();
            const auto reason = text(details, "error");
            while (!problem.empty() && (problem.back() == '\n' || problem.back() == '\r'))
                problem.pop_back();
            throw Unavailable(!reason.empty()    ? reason
                              : !problem.empty() ? problem
                              : ended            ? "it ended at once."
                                                 : "it took too long.");
        }
        found.host = "127.0.0.1";
        found.port = details["port"];
        found.token = text(details, "token");
        const auto answer_by = Clock::now() + kAnswerLimit;
        for (;;) {
            try {
                const json capabilities = RuntimeClient(found).get("/runtime/capabilities");
                const json features = capabilities.value("features", json::object());
                std::lock_guard<std::mutex> lock(mutex_);
                asks_first_ = features.value("asks_first_header", false);
                return process;
            } catch (const std::exception& failure) {
                if (Clock::now() >= answer_by || closed_) {
                    process->terminate();
                    throw Unavailable(std::string("Windows cannot reach it: ") + failure.what());
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    // Follows its runs until it ends, or nobody used it for a while.
    void keep();
    void follow(const json& event);

    const std::string distro_;
    std::mutex mutex_;
    std::condition_variable changed_;
    State state_ = State::Down;
    std::atomic<bool> closed_{false};
    std::atomic<int> open_{0};
    bool asks_first_ = false;
    Clock::time_point used_ = Clock::now();
    Endpoint endpoint_;
    std::unique_ptr<nebula::platform::Subprocess> process_;
    std::shared_ptr<RuntimeClient::Stream> stream_;
    std::thread keeper_;
    json runs_ = json::array();
};

// The distributions in use, and the unsaved chats in them: a saved one is where
// its folder is.
struct Sides {
    std::mutex mutex;
    std::map<std::string, std::string> unsaved; // chat -> distribution
    std::map<std::string, std::shared_ptr<Side>> all;
};
Sides& sides() {
    static Sides* all = new Sides; // outlives detached requests at exit
    return *all;
}
void claim(const std::string& chat, const std::string& distro) {
    if (!is_transient_chat(chat))
        return;
    std::lock_guard<std::mutex> lock(sides().mutex);
    sides().unsaved[chat] = distro;
}

std::shared_ptr<Side> side_of(const std::string& distro) {
    std::lock_guard<std::mutex> lock(sides().mutex);
    auto& found = sides().all[distro];
    if (!found)
        found = std::make_shared<Side>(distro);
    return found;
}
std::vector<std::pair<std::string, std::shared_ptr<Side>>> known_sides() {
    std::lock_guard<std::mutex> lock(sides().mutex);
    return {sides().all.begin(), sides().all.end()};
}

// The distribution a chat runs in; empty when it is here.
std::string distro_of(const std::string& chat) {
    // A turn ends where it began, also when the setting has changed since.
    for (const auto& run : RunRegistry::instance().snapshot())
        if (run.chat_name == chat)
            return "";
    for (const auto& [distro, there] : known_sides())
        for (const auto& run : there->runs())
            if (text(run, "chat") == chat)
                return distro;
    if (is_transient_chat(chat)) {
        std::lock_guard<std::mutex> lock(sides().mutex);
        const auto found = sides().unsaved.find(chat);
        return found == sides().unsaved.end() ? "" : found->second;
    }
    return side::place(load_session_summary(chat).raw_cwd);
}

// Paths as Windows names them, and where the session runs.
void name_folders(json& session, const std::string& distro) {
    for (const char* key : {"cwd", "workspace_root"})
        if (const auto path = text(session, key); !path.empty() && path.front() == '/')
            session[key] = windows_path({distro, path});
    session["wsl"] = distro;
}

void Side::follow(const json& event) {
    const auto type = text(event, "type");
    if (type == "run_snapshot") {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            runs_ = event.value("runs", json::array());
        }
        RunStatusBus::instance().publish(
            {{"type", "run_snapshot"}, {"runs", with_runs(RunRegistry::instance().snapshot_json())["runs"]}});
        return;
    }
    if (type == "run_status" && event.contains("run") && event["run"].is_object()) {
        const json& run = event["run"];
        std::lock_guard<std::mutex> lock(mutex_);
        json next = json::array();
        for (const auto& other : runs_)
            if (text(other, "id") != text(run, "id"))
                next.push_back(other);
        if (text(event, "action") != "finished")
            next.push_back(run);
        runs_ = std::move(next);
    }
    RunStatusBus::instance().publish(event);
}

void Side::keep() {
    std::atomic<bool> ended{false};
    std::thread follower([&] {
        while (!ended && !closed_) {
            std::shared_ptr<RuntimeClient::Stream> stream;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stream = stream_ = RuntimeClient(endpoint_).stream("/runs/events");
            }
            try {
                if (!closed_ && !ended)
                    stream->run([&](const json& event) {
                        follow(event);
                        return !ended && !closed_;
                    });
            } catch (const std::exception&) {
            }
            for (int i = 0; i < 10 && !ended && !closed_; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
    while (!closed_) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        std::lock_guard<std::mutex> lock(mutex_);
        if (process_->exited())
            break;
        if (open_ > 0 || !runs_.empty())
            used_ = Clock::now();
        else if (Clock::now() - used_ >= kIdleLimit)
            break;
    }
    std::unique_ptr<nebula::platform::Subprocess> process;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        state_ = State::Stopping;
        ended = true;
        if (stream_)
            stream_->stop();
        process = std::move(process_);
        runs_ = json::array();
    }
    follower.join();
    // Lets go: the runtime there ends by itself once nothing runs in it.
    process->close_stdin();
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    while (!process->exited() && Clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    process->terminate();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stream_.reset();
        state_ = State::Down;
        changed_.notify_all();
    }
    nebula::debug::write("wsl.stopped", {{"distro", distro_}});
}

// ── Passing a request on ─────────────────────────────────────────────────────

// One answer on its way from WSL.
struct Exchange {
    std::mutex mutex;
    std::condition_variable changed;
    std::unique_ptr<httplib::Client> client;
    std::thread thread;
    httplib::Response head;
    bool answered = false, done = false, failed = false;
    std::string problem;
    std::atomic<bool> stopped{false};
    std::deque<std::string> chunks;
    std::size_t waiting = 0;
    std::shared_ptr<void> use;

    ~Exchange() {
        stopped = true;
        changed.notify_all();
        while (!finished()) { // the connection may still be opening
            client->stop();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (thread.joinable())
            thread.join();
    }
    bool finished() {
        std::lock_guard<std::mutex> lock(mutex);
        return done;
    }
};

std::string chat_in(const std::string& path) {
    for (const std::string prefix : {"/chat/", "/frontend/chats/"})
        if (path.rfind(prefix, 0) == 0)
            return path.substr(prefix.size(), path.find('/', prefix.size()) - prefix.size());
    return "";
}

void answer(httplib::Response& response, int status, const std::string& error) {
    response.status = status;
    response.set_content(json{{"ok", false}, {"error", error}}.dump(), "application/json");
}

std::string encoded_path(const std::string& path) {
    std::string out;
    std::size_t start = 1;
    while (start <= path.size()) {
        const auto end = std::min(path.find('/', start), path.size());
        out += "/" + httplib::encode_uri_component(path.substr(start, end - start));
        start = end + 1;
    }
    return out.empty() ? "/" : out;
}

void send(const std::shared_ptr<Exchange>& exchange, httplib::Request request) {
    auto* raw = exchange.get();
    request.response_handler = [raw](const httplib::Response& head) {
        std::lock_guard<std::mutex> lock(raw->mutex);
        raw->head.status = head.status;
        raw->head.headers = head.headers;
        raw->answered = true;
        raw->changed.notify_all();
        return !raw->stopped.load();
    };
    request.content_receiver = [raw](const char* data, size_t size, size_t, size_t) {
        std::unique_lock<std::mutex> lock(raw->mutex);
        raw->changed.wait(lock, [&] {
            return raw->stopped || raw->waiting < 1024 * 1024;
        });
        if (raw->stopped)
            return false;
        raw->chunks.emplace_back(data, size);
        raw->waiting += size;
        raw->changed.notify_all();
        return true;
    };
    exchange->thread = std::thread([raw, request = std::move(request)]() mutable {
        const auto result = raw->client->send(request);
        std::lock_guard<std::mutex> lock(raw->mutex);
        raw->failed = !result;
        if (raw->failed) {
            raw->problem = httplib::to_string(result.error());
        } else if (!raw->answered) { // httplib hands over only answers that may have a body
            raw->head.status = result->status;
            raw->head.headers = result->headers;
            raw->answered = true;
        }
        raw->done = true;
        raw->changed.notify_all();
    });
}

// The answer of a session's folder or settings, with its paths named as here.
void adjust(const httplib::Request& request, const std::string& chat, const std::string& distro, httplib::Response& response) {
    if (response.status < 200 || response.status >= 300)
        return;
    if (request.method == "DELETE") {
        std::lock_guard<std::mutex> lock(sides().mutex);
        sides().unsaved.erase(chat);
        return;
    }
    json body = json::parse(response.body, nullptr, false);
    if (!body.is_object())
        return;
    if (request.method == "POST")
        if (const auto created = text(body, "chat"); !created.empty() && created != chat)
            claim(created, distro); // a fork, or a session for a shell
    if (chat.empty() || !(body.contains("cwd") || body.contains("workspace_root")))
        return;
    name_folders(body, distro);
    response.body = body.dump(-1, ' ', false, json::error_handler_t::replace);
}

void relay(const httplib::Request& request, httplib::Response& response, const std::string& chat, const std::string& distro,
           bool asks_first, const std::shared_ptr<StreamSlots>& streams) {
    const auto there = side_of(distro);
    auto exchange = std::make_shared<Exchange>();
    exchange->done = true; // nothing to stop yet
    exchange->use = there->use();
    Endpoint endpoint;
    try {
        endpoint = there->endpoint();
    } catch (const std::exception& error) {
        return answer(response, 503, error.what());
    }
    if (asks_first && !there->follows_asks_first())
        return answer(response, 503,
                      "Nubols in " + distro + " (WSL) is an older version that cannot ask first. Close it, then try again.");

    httplib::Request sent;
    sent.method = request.method;
    sent.path = encoded_path(request.path);
    char separator = '?';
    for (const auto& [key, value] : request.params) {
        if (key == "wsl")
            continue;
        const bool folder = key == "cwd" || key == "folder" || key == "path";
        sent.path += separator + httplib::encode_uri_component(key) + "=" +
                     httplib::encode_uri_component(folder ? linux_path(value, distro) : value);
        separator = '&';
    }
    sent.headers = {{"Host", "localhost"}, {"Authorization", "Bearer " + endpoint.token}};
    for (const char* name : {"Content-Type", "Accept", "If-Match"})
        if (request.has_header(name))
            sent.set_header(name, request.get_header_value(name));
    if (asks_first)
        sent.set_header(kAsksFirst, "1");
    sent.body = request.body;
    if (request.path == "/chat/" + chat + "/cwd") {
        json body = json::parse(request.body, nullptr, false);
        if (const auto path = text(body, "path"); !path.empty()) {
            body["path"] = linux_path(path, distro);
            sent.body = body.dump();
        }
    }
    exchange->client = std::make_unique<httplib::Client>(endpoint.host, endpoint.port);
    exchange->client->set_tcp_nodelay(true);
    exchange->client->set_connection_timeout(std::chrono::seconds(5));
    exchange->client->set_read_timeout(std::chrono::hours(24)); // some wait for a turn to end
    exchange->done = false;
    send(exchange, std::move(sent));

    std::unique_lock<std::mutex> lock(exchange->mutex);
    const auto left = [&] {
        return request.is_connection_closed && request.is_connection_closed();
    };
    while (!exchange->answered && !exchange->done)
        if (exchange->changed.wait_for(lock, std::chrono::milliseconds(200)) == std::cv_status::timeout && left())
            return answer(response, 499, "The request was dropped.");
    if (!exchange->answered)
        return answer(response, 502, "Nubols in " + distro + " (WSL) stopped answering (" + exchange->problem + "). Try again.");
    response.status = exchange->head.status;
    static const std::set<std::string> own = {"content-length", "transfer-encoding", "connection",
                                              "keep-alive",     "content-type",      "vary"};
    for (const auto& [name, value] : exchange->head.headers) {
        std::string lower = name;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (!own.count(lower) && lower.rfind("access-control-", 0) != 0)
            response.set_header(name, value);
    }
    const std::string type = exchange->head.get_header_value("Content-Type");
    if (type.rfind("text/event-stream", 0) != 0) {
        while (!exchange->done || !exchange->chunks.empty()) {
            if (exchange->chunks.empty()) {
                if (exchange->changed.wait_for(lock, std::chrono::milliseconds(200)) == std::cv_status::timeout && left())
                    return;
                continue;
            }
            response.body += exchange->chunks.front();
            exchange->waiting -= exchange->chunks.front().size();
            exchange->chunks.pop_front();
            exchange->changed.notify_all();
        }
        const bool failed = exchange->failed;
        lock.unlock();
        if (failed)
            return answer(response, 502, "Nubols in " + distro + " (WSL) stopped answering (" + exchange->problem + "). Try again.");
        adjust(request, chat, distro, response);
        if (!type.empty())
            response.set_content(std::string(response.body), type);
        return;
    }
    lock.unlock();
    auto slot = streams->acquire(response);
    if (!slot)
        return;
    response.set_chunked_content_provider(type, [exchange, slot](size_t, httplib::DataSink& sink) {
        std::unique_lock<std::mutex> waiting(exchange->mutex);
        if (exchange->chunks.empty() && !exchange->done)
            exchange->changed.wait_for(waiting, std::chrono::milliseconds(500));
        if (exchange->chunks.empty()) {
            if (!exchange->done)
                return sink.is_writable();
            if (exchange->failed)
                return false; // cut short: the frontend connects again
            sink.done();
            return true;
        }
        const std::string chunk = std::move(exchange->chunks.front());
        exchange->chunks.pop_front();
        exchange->waiting -= chunk.size();
        exchange->changed.notify_all();
        waiting.unlock();
        return sink.write(chunk.data(), chunk.size());
    });
}

} // namespace

namespace {
bool available() {
    return !side::setup().program.empty();
}
} // namespace

void start() {
    if (side::joined())
        return;
    // Hooks are watched here alone, or each would fire twice: one for a session
    // in WSL is handed over.
    set_hook_forwarder([](const std::string& chat, const std::string& hook, const std::string& source, const std::string& content) {
        const auto distro = distro_of(chat);
        if (distro.empty())
            return false;
        TaskSupervisor::instance().start("wsl-hook:" + chat, [=] {
            try {
                const auto there = side_of(distro);
                const auto awake = there->use();
                RuntimeClient(there->endpoint())
                    .post("/runtime/hook", {{"chat", chat}, {"hook", hook}, {"source", source}, {"content", content}});
            } catch (const std::exception& error) {
                nebula::debug::write("wsl.hook_failed", {{"distro", distro}, {"chat", chat}, {"error", error.what()}});
            }
        });
        return true;
    });
}

void setup_routes(httplib::Server& server) {
    if (!side::joined())
        return;
    server.Post("/runtime/hook", [](const httplib::Request& request, httplib::Response& response) {
        const json body = json::parse(request.body, nullptr, false);
        const bool sent = push_chat_hook(text(body, "chat"), text(body, "hook"), text(body, "content"), text(body, "source"));
        response.status = sent ? 202 : 400;
        response.set_content(json{{"ok", sent}}.dump(), "application/json");
    });
}

void stop() noexcept {
    set_hook_forwarder({});
    std::vector<std::thread> closing;
    for (auto& [distro, there] : known_sides())
        closing.emplace_back([there = there] {
            there->close();
        });
    for (auto& thread : closing)
        thread.join();
}

bool pass_on(const httplib::Request& request, httplib::Response& response, bool asks_first,
             const std::shared_ptr<StreamSlots>& streams) {
    if (!available())
        return false;
    const std::string chat = chat_in(request.path);
    std::string distro;
    if (!chat.empty()) {
        distro = chat == "~auth" ? side::place("") : distro_of(chat); // the terminal of a provider's sign-in
        if (request.method == "PUT" && request.path == "/chat/" + chat + "/cwd")
            if (const auto path = text(json::parse(request.body, nullptr, false), "path"); !path.empty()) {
                // The new folder decides, once nothing runs where it was.
                const auto next = side::place(path);
                if (next != distro) {
                    const auto here = RunRegistry::instance().snapshot();
                    bool runs = std::any_of(here.begin(), here.end(), [&](const auto& run) {
                        return run.chat_name == chat;
                    });
                    for (const auto& [name, there] : known_sides())
                        for (const auto& run : there->runs())
                            runs = runs || text(run, "chat") == chat;
                    if (runs) {
                        answer(response, 409, "This session is working. Move it once it has finished.");
                        return true;
                    }
                }
                if (next.empty() && is_transient_chat(chat)) {
                    std::lock_guard<std::mutex> lock(sides().mutex);
                    sides().unsaved.erase(chat);
                }
                distro = next;
                if (!distro.empty()) {
                    relay(request, response, chat, distro, asks_first, streams);
                    if (response.status >= 200 && response.status < 300)
                        claim(chat, distro);
                    return true;
                }
            }
        // Its files are here too: WSL need not wake to delete them.
        if (!distro.empty() && request.method == "DELETE" && request.path == "/chat/" + chat && !side_of(distro)->up())
            return false;
    } else if (request.has_param("chat")) {
        distro = distro_of(request.get_param_value("chat"));
    } else if (request.has_param("wsl")) {
        distro = request.get_param_value("wsl");
        if (!valid_distro(distro)) {
            answer(response, 400, "Unknown WSL distribution");
            return true;
        }
    } else if (request.path == "/files/upload") {
        distro = side::place(request.get_param_value("cwd"));
    } else if ((request.method == "POST" && request.path == "/chats/transient") || request.path == "/auth/claude" ||
               request.path == "/auth/antigravity" || request.path == "/models") {
        // Where everything runs in WSL, so do the providers' own programs.
        distro = side::place("");
    } else if (request.method == "POST" && request.path.rfind("/runs/", 0) == 0) {
        for (const auto& [name, there] : known_sides())
            for (const auto& run : there->runs())
                if (request.path == "/runs/" + text(run, "id") + "/cancel")
                    distro = name;
    }
    if (distro.empty())
        return false;
    relay(request, response, chat, distro, asks_first, streams);
    return true;
}

json with_runs(json own, const char* chats) {
    for (const auto& [distro, there] : known_sides())
        for (auto run : there->runs()) {
            own["runs"].push_back(run);
            if (!chats || !own.contains(chats))
                continue;
            for (auto& row : own[chats])
                if (text(row, "name") == text(run, "chat")) {
                    run.erase("chat");
                    row["run"] = run;
                }
        }
    return own;
}

bool running() {
    for (const auto& [distro, there] : known_sides())
        if (!there->runs().empty())
            return true;
    return false;
}

} // namespace nebula::http::wsl
