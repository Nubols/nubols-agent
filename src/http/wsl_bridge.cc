#include "http/wsl_bridge.hpp"
#include "client/runtime_client.hpp"
#include "platform/fs.hpp"
#include "platform/process.hpp"
#include "platform/subprocess.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/run_status_bus.hpp"
#include "runtime/paths.hpp"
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

// A first start boots WSL and copies the program.
constexpr auto kStartLimit = std::chrono::seconds(60);
// Windows reaches a newly opened WSL port only after a moment.
constexpr auto kAnswerLimit = std::chrono::seconds(15);
// Unused for this long, WSL may sleep again.
constexpr auto kIdleLimit = std::chrono::minutes(10);

// Copies the program into the distribution (Windows cannot replace one that
// runs) and joins, or starts, the runtime shared there.
constexpr const char* kJoin = R"(set -eu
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
exec env NUBOLS_CLAUDE_CODE="$2" NUBOLS_HTTP_ALLOWED_ORIGINS="$3" ${NUBOLS_WSL_DIR:+"NUBOLS_DIR=$NUBOLS_WSL_DIR"} "$target" --local-runtime)";

std::string setup_file() {
    return nebula_dir() + "/wsl.json";
}
std::string sessions_file() {
    return nebula_dir() + "/wsl-sessions.json";
}

std::string text(const json& object, const char* key) {
    return object.is_object() && object.contains(key) && object[key].is_string() ? object[key].get<std::string>() : "";
}

bool valid_distro(const std::string& name) {
    return !name.empty() && name.size() <= 128 && name.front() != '-' &&
           name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._- ") == std::string::npos;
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
        const json setup = nebula::json_io::load_object(setup_file());
        std::string program = text(setup, "runtime");
        if (program.empty())
            throw Unavailable("open the Nubols app once, which brings the Linux program.");
        std::replace(program.begin(), program.end(), '\\', '/');
        nebula::platform::SubprocessOptions options;
        options.argv = {"wsl.exe", "--distribution", distro_};
        const std::string user = setup.contains("users") ? text(setup["users"], distro_.c_str()) : "";
        if (!user.empty())
            options.argv.insert(options.argv.end(), {"--user", user});
        const char* origins = std::getenv("NUBOLS_HTTP_ALLOWED_ORIGINS");
        const std::string claude = setup.contains("claude") ? text(setup["claude"], distro_.c_str()) : "";
        options.argv.insert(options.argv.end(),
                            {"--cd", "~", "--exec", "sh", "-c", kJoin, "nubols-wsl", program, claude, origins ? origins : ""});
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

// The distributions in use, and which chats are theirs.
struct Sessions {
    std::mutex mutex;
    bool loaded = false;
    std::map<std::string, std::string> distro_of; // chat -> distribution
    std::map<std::string, json> rows;             // distribution -> its last list
    std::map<std::string, std::shared_ptr<Side>> sides;
    // Reading the list of a distribution used outside this runtime.
    std::thread first_lists;
    std::atomic<bool> listing{false};
    bool stopped = false;
    Clock::time_point retry_at{};
};
Sessions& sessions() {
    static Sessions* all = new Sessions; // outlives detached requests at exit
    return *all;
}

// With the mutex held.
void load_locked(Sessions& all) {
    if (all.loaded)
        return;
    all.loaded = true;
    const json saved = nebula::json_io::load_object(sessions_file());
    for (const auto& entry : saved.items()) {
        if (!valid_distro(entry.key()) || !entry.value().is_array())
            continue;
        all.rows[entry.key()] = entry.value();
        for (const auto& row : entry.value())
            if (const auto name = text(row, "name"); !name.empty() && !chat_exists(name))
                all.distro_of[name] = entry.key();
    }
}
void save_locked(const Sessions& all) {
    json out = json::object();
    for (const auto& [distro, rows] : all.rows) {
        json kept = rows;
        for (auto& row : kept)
            row.erase("run");
        out[distro] = std::move(kept);
    }
    nebula::json_io::atomic_write_json(sessions_file(), out);
}

std::string distro_of(const std::string& chat) {
    auto& all = sessions();
    std::lock_guard<std::mutex> lock(all.mutex);
    load_locked(all);
    const auto found = all.distro_of.find(chat);
    return found == all.distro_of.end() ? "" : found->second;
}
void claim(const std::string& chat, const std::string& distro) {
    if (chat.empty() || chat_exists(chat))
        return;
    auto& all = sessions();
    std::lock_guard<std::mutex> lock(all.mutex);
    load_locked(all);
    all.distro_of[chat] = distro;
    all.rows.try_emplace(distro, json::array()); // its sessions are listed from now on
}
void forget(const std::string& chat) {
    auto& all = sessions();
    std::lock_guard<std::mutex> lock(all.mutex);
    const auto found = all.distro_of.find(chat);
    if (found == all.distro_of.end())
        return;
    auto& rows = all.rows[found->second];
    json kept = json::array();
    for (auto& row : rows)
        if (text(row, "name") != chat)
            kept.push_back(row);
    rows = std::move(kept);
    all.distro_of.erase(found);
    save_locked(all);
}

std::shared_ptr<Side> side_of(const std::string& distro) {
    auto& all = sessions();
    std::lock_guard<std::mutex> lock(all.mutex);
    auto& side = all.sides[distro];
    if (!side)
        side = std::make_shared<Side>(distro);
    return side;
}

// The distributions that have sessions here.
std::vector<std::pair<std::string, std::shared_ptr<Side>>> known_sides() {
    std::vector<std::string> names;
    {
        auto& all = sessions();
        std::lock_guard<std::mutex> lock(all.mutex);
        load_locked(all);
        for (const auto& [distro, rows] : all.rows)
            names.push_back(distro);
    }
    std::vector<std::pair<std::string, std::shared_ptr<Side>>> out;
    for (const auto& name : names)
        out.emplace_back(name, side_of(name));
    return out;
}

// Paths as Windows names them, and where the session runs.
void name_folders(json& session, const std::string& distro, bool in_list) {
    if (const auto cwd = text(session, "cwd"); !cwd.empty() && cwd.front() == '/')
        session["cwd"] = windows_path({distro, cwd});
    // Lists group by folder below this runtime's workspace: the home of a
    // distribution is a folder like any other there.
    if (in_list)
        session["workspace_root"] = nebula_workspace_root();
    else if (const auto root = text(session, "workspace_root"); !root.empty() && root.front() == '/')
        session["workspace_root"] = windows_path({distro, root});
    session["wsl"] = distro;
}

// Its current list, or the saved one while it sleeps or does not answer.
json rows_of(const std::string& distro, const std::shared_ptr<Side>& side, bool wake = false, bool* read = nullptr) {
    auto& all = sessions();
    if (wake || side->up()) {
        try {
            json list = RuntimeClient(side->endpoint()).get("/chats").value("chats", json::array());
            json rows = json::array();
            for (auto& row : list) {
                const auto name = text(row, "name");
                if (name.empty() || chat_exists(name)) // this runtime's own chat keeps the name
                    continue;
                name_folders(row, distro, true);
                rows.push_back(std::move(row));
            }
            std::lock_guard<std::mutex> lock(all.mutex);
            load_locked(all);
            // One whose folder was just set is not in the list until its first message.
            for (const auto& row : rows)
                all.distro_of[text(row, "name")] = distro;
            json before = all.rows.count(distro) ? all.rows[distro] : json{};
            all.rows[distro] = rows;
            if (before != rows)
                save_locked(all);
            if (read)
                *read = true;
            return rows;
        } catch (const std::exception& error) {
            nebula::debug::write("wsl.list_failed", {{"distro", distro}, {"error", error.what()}});
        }
    }
    std::lock_guard<std::mutex> lock(all.mutex);
    const auto saved = all.rows.find(distro);
    json rows = saved == all.rows.end() ? json::array() : saved->second;
    for (auto& row : rows)
        row.erase("run");
    return rows;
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
        claim(text(run, "chat"), distro_); // a subagent, or one started in WSL itself
        std::lock_guard<std::mutex> lock(mutex_);
        json next = json::array();
        for (const auto& other : runs_)
            if (text(other, "id") != text(run, "id"))
                next.push_back(other);
        if (text(event, "action") != "finished")
            next.push_back(run);
        runs_ = std::move(next);
    } else if (type == "chat_renamed") {
        claim(text(event, "chat"), distro_);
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

bool same_folder(std::string a, std::string b) {
    for (auto* path : {&a, &b}) {
        std::replace(path->begin(), path->end(), '\\', '/');
        while (path->size() > 1 && path->back() == '/')
            path->pop_back();
        std::transform(path->begin(), path->end(), path->begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
    }
    return a == b;
}
bool windows_folder(const std::string& path) {
    return path.size() >= 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':';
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
    if (request.method == "DELETE" && (request.path == "/chat/" + chat || request.path == "/chat/" + chat + "/transient")) {
        forget(chat);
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
    name_folders(body, distro, false);
    response.body = body.dump(-1, ' ', false, json::error_handler_t::replace);
}

void relay(const httplib::Request& request, httplib::Response& response, const std::string& chat, const std::string& distro,
           bool asks_first, const std::shared_ptr<StreamSlots>& streams) {
    const auto side = side_of(distro);
    auto exchange = std::make_shared<Exchange>();
    exchange->done = true; // nothing to stop yet
    exchange->use = side->use();
    Endpoint endpoint;
    try {
        endpoint = side->endpoint();
    } catch (const std::exception& error) {
        return answer(response, 503, error.what());
    }
    if (asks_first && !side->follows_asks_first())
        return answer(response, 503,
                      "Nubols in " + distro + " (WSL) is an older version that cannot ask first. Close it, then try again.");

    httplib::Request sent;
    sent.method = request.method;
    sent.path = encoded_path(request.path);
    char separator = '?';
    for (const auto& [key, value] : request.params) {
        if (key == "wsl")
            continue;
        const auto folder = key == "cwd" || key == "folder" || key == "path" ? parse_folder(value) : std::nullopt;
        sent.path +=
            separator + httplib::encode_uri_component(key) + "=" + httplib::encode_uri_component(folder ? folder->path : value);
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
        if (const auto folder = parse_folder(text(body, "path"))) {
            body["path"] = folder->path;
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

std::optional<Folder> parse_folder(const std::string& path) {
    std::string plain = path;
    std::replace(plain.begin(), plain.end(), '\\', '/');
    std::string lower = plain;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    for (const std::string prefix : {"//wsl.localhost/", "//wsl$/"}) {
        if (lower.rfind(prefix, 0) != 0)
            continue;
        const auto end = std::min(plain.find('/', prefix.size()), plain.size());
        Folder folder{plain.substr(prefix.size(), end - prefix.size()), plain.substr(end)};
        if (!valid_distro(folder.distro))
            return std::nullopt;
        // Windows ignores case in the name; WSL lists the right one.
        for (const auto& known : nebula::platform::wsl_distributions())
            if (same_folder(known, folder.distro))
                folder.distro = known;
        while (folder.path.size() > 1 && folder.path.back() == '/')
            folder.path.pop_back();
        if (folder.path.empty())
            folder.path = "/";
        return folder;
    }
    return std::nullopt;
}

std::string windows_path(const Folder& folder) {
    std::string path = folder.path;
    std::string out;
    if (path.size() >= 6 && path.rfind("/mnt/", 0) == 0 && std::isalpha(static_cast<unsigned char>(path[5])) &&
        (path.size() == 6 || path[6] == '/')) {
        out = std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(path[5])))) + ":";
        path = path.size() == 6 ? "/" : path.substr(6);
    } else {
        out = "//wsl.localhost/" + folder.distro;
    }
    out += path;
    std::replace(out.begin(), out.end(), '/', '\\');
    return out;
}

void remember_setup(const std::string& directory) {
    const char* program = std::getenv("NUBOLS_WSL_RUNTIME");
    if (!program || !*program)
        return;
    const std::string file = directory + "/wsl.json";
    if (std::string(program) == "off") { // everything runs on Windows; the saved lists stay
        std::error_code ignored;
        std::filesystem::remove(file, ignored);
        return;
    }
    json setup = nebula::json_io::load_object(file);
    const json before = setup;
    setup["runtime"] = program;
    // The distribution the app used until now: its sessions are listed too.
    const char* distro = std::getenv("NUBOLS_WSL_DISTRO");
    if (distro && valid_distro(distro)) {
        setup["listed"] = distro;
        for (const auto& [key, variable] : {std::pair{"users", "NUBOLS_WSL_USER"}, std::pair{"claude", "NUBOLS_WSL_CLAUDE"}})
            if (const char* value = std::getenv(variable); value && *value)
                setup[key][distro] = value;
        // Changes each time the app stops running there: its list may have grown.
        if (const char* left = std::getenv("NUBOLS_WSL_LEFT"); left && *left)
            setup["left"] = left;
    }
    if (setup != before)
        nebula::json_io::atomic_write_json(file, setup);
}

bool available() {
    std::error_code error;
    return std::filesystem::is_regular_file(setup_file(), error);
}

void start() {
    if (!available())
        return;
    const json setup = nebula::json_io::load_object(setup_file());
    const auto listed = text(setup, "listed"), left = text(setup, "left");
    if (!valid_distro(listed))
        return;
    auto& all = sessions();
    std::lock_guard<std::mutex> lock(all.mutex);
    load_locked(all);
    if (all.stopped || all.listing || Clock::now() < all.retry_at || (all.rows.count(listed) && text(setup, "read") == left))
        return;
    if (all.first_lists.joinable())
        all.first_lists.join(); // it is done: `listing` is the last it sets
    all.listing = true;
    all.retry_at = Clock::now() + std::chrono::minutes(1);
    all.first_lists = std::thread([&all, listed, left] {
        bool read = false;
        rows_of(listed, side_of(listed), true, &read);
        if (read) {
            json now = nebula::json_io::load_object(setup_file());
            if (!now.empty()) {
                now["read"] = left;
                nebula::json_io::atomic_write_json(setup_file(), now);
            }
            RunStatusBus::instance().publish({{"type", "chats_changed"}}); // frontends read their list again
        }
        all.listing = false;
    });
}

void stop() noexcept {
    auto& all = sessions();
    std::map<std::string, std::shared_ptr<Side>> sides;
    std::thread first;
    {
        std::lock_guard<std::mutex> lock(all.mutex);
        all.stopped = true;
        sides = all.sides;
        first = std::move(all.first_lists);
    }
    std::vector<std::thread> closing;
    for (auto& [distro, side] : sides)
        closing.emplace_back([side = side] {
            side->close();
        });
    for (auto& thread : closing)
        thread.join();
    if (first.joinable())
        first.join();
}

bool pass_on(const httplib::Request& request, httplib::Response& response, bool asks_first,
             const std::shared_ptr<StreamSlots>& streams) {
    if (!available())
        return false;
    std::string chat = chat_in(request.path);
    std::string distro = chat.empty() ? "" : distro_of(chat);
    if (request.method == "PUT" && request.path == "/chat/" + chat + "/cwd") {
        const auto path = text(json::parse(request.body, nullptr, false), "path");
        const auto folder = parse_folder(path);
        const std::string advice = " Start a new session to work there.";
        if (!distro.empty() && folder && folder->distro != distro) {
            answer(response, 409, "This session runs in " + distro + " (WSL), and that folder is in " + folder->distro + "." + advice);
            return true;
        }
        if (!distro.empty() && windows_folder(path)) {
            std::string current;
            try {
                current =
                    text(RuntimeClient(side_of(distro)->endpoint()).get(nebula::client::route({"chat", chat, "session"})), "cwd");
            } catch (const std::exception&) {
            }
            if (!same_folder(windows_path({distro, current}), path)) {
                answer(response, 409, "This session runs in " + distro + " (WSL), and that folder is on Windows." + advice);
                return true;
            }
            const_cast<httplib::Request&>(request).body = json{{"path", current}}.dump();
        }
        if (distro.empty() && folder) {
            if (chat_exists(chat)) {
                answer(response, 409, "This session runs on Windows, and that folder is in " + folder->distro + " (WSL)." + advice);
                return true;
            }
            relay(request, response, chat, folder->distro, asks_first, streams);
            if (response.status >= 200 && response.status < 300)
                claim(chat, folder->distro);
            return true;
        }
    }
    if (distro.empty() && request.has_param("chat"))
        distro = distro_of(request.get_param_value("chat"));
    if (distro.empty() && chat.empty() && request.has_param("wsl")) {
        distro = request.get_param_value("wsl");
        if (!valid_distro(distro)) {
            answer(response, 400, "Unknown WSL distribution");
            return true;
        }
    }
    if (distro.empty() && request.path == "/files/upload")
        if (const auto folder = parse_folder(request.get_param_value("cwd")))
            distro = folder->distro;
    if (distro.empty() && request.method == "POST" && request.path.rfind("/runs/", 0) == 0) {
        for (const auto& [name, side] : known_sides())
            for (const auto& run : side->runs())
                if (request.path == "/runs/" + text(run, "id") + "/cancel")
                    distro = name;
    }
    if (distro.empty())
        return false;
    relay(request, response, chat, distro, asks_first, streams);
    return true;
}

void add_chats(json& list, const char* key) {
    if (!available())
        return;
    start(); // the app may have set WSL up since this runtime began
    for (const auto& [distro, side] : known_sides())
        for (auto& row : rows_of(distro, side))
            list[key].push_back(std::move(row));
}

void add_search(json& page, const std::string& query, int limit, int offset) {
    if (!available())
        return;
    for (const auto& [distro, side] : known_sides()) {
        try {
            // Its matches follow the ones before it, also from page to page.
            const int total = page.value("total", 0);
            const int shown = static_cast<int>(page["chats"].size());
            const int from = std::max(0, offset - total);
            json more =
                RuntimeClient(side->endpoint())
                    .get("/chats/search",
                         {{"q", query}, {"limit", std::to_string(std::max(1, limit - shown))}, {"offset", std::to_string(from)}});
            if (shown < limit)
                for (auto& row : more["chats"]) {
                    name_folders(row, distro, true);
                    page["chats"].push_back(std::move(row));
                }
            page["total"] = total + more.value("total", 0);
            page["total_chats"] = page.value("total_chats", 0) + more.value("total_chats", 0);
        } catch (const std::exception& error) {
            nebula::debug::write("wsl.search_failed", {{"distro", distro}, {"error", error.what()}});
        }
    }
}

json with_runs(json own) {
    if (available())
        for (const auto& [distro, side] : known_sides())
            for (const auto& run : side->runs())
                own["runs"].push_back(run);
    return own;
}

bool running() {
    if (!available())
        return false;
    for (const auto& [distro, side] : known_sides())
        if (!side->runs().empty())
            return true;
    return false;
}

} // namespace nebula::http::wsl
