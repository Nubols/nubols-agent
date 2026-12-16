#include "client/runtime_client.hpp"
#include "http/private_listener.hpp"
#include "runtime/paths.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"

#include <cassert>
#include <filesystem>
#include <iostream>
#include <sys/stat.h>
#include <thread>

using nebula::client::EventParser;
using nebula::client::route;
using nebula::client::RuntimeClient;
using nebula::client::RuntimeError;
using Stream = RuntimeClient::Stream;

static int refused(const std::function<void()>& request) {
    try {
        request();
    } catch (const RuntimeError& error) {
        return error.status;
    }
    return -1;
}

static void parses_events_split_anywhere() {
    const std::string wire = ": keepalive\n\ndata: {\"a\":1}\r\n\r\nevent: x\ndata: one\ndata: two\n\ndata:[DONE]\n\ndata: late\n\n";
    for (size_t piece = 1; piece <= wire.size(); ++piece) {
        EventParser parser;
        std::vector<std::string> events;
        bool more = true;
        for (size_t i = 0; more && i < wire.size(); i += piece)
            more = parser.feed(wire.data() + i, std::min(piece, wire.size() - i), [&](const std::string& event) {
                events.push_back(event);
                return event != "[DONE]";
            });
        assert(!more && events == (std::vector<std::string>{"{\"a\":1}", "one\ntwo", "[DONE]"}));
    }
}

int main() {
    namespace fs = std::filesystem;
    parses_events_split_anywhere();
    assert(route({"chat", "a b/c?d%", "session"}) == "/chat/a%20b%2Fc%3Fd%25/session");

    std::string home = "/tmp/runtime-client-XXXXXX";
    assert(mkdtemp(home.data()));
    nebula::runtime::configure_paths({home, home + "/state"});
    fs::create_directories(home + "/state");

    std::string socket;
    {
        nebula::http::PrivateListener listener;
        socket = listener.socket_path();
        struct stat info {};
        assert(stat(fs::path(socket).parent_path().c_str(), &info) == 0 && (info.st_mode & 0777) == 0700);

        RuntimeClient stranger({socket, "", 0, ""}), wrong({socket, "", 0, "wrong"});
        assert(refused([&] {
                   stranger.get("/chats");
               }) == 401);
        assert(refused([&] {
                   wrong.get("/chats");
               }) == 401);
        assert(refused([&] {
                   stranger.stream("/runs/events")->run([](const auto&) {
                       return true;
                   });
               }) == 401);

        const RuntimeClient runtime({socket, "", 0, listener.token()});
        assert(runtime.get("/runtime/capabilities").at("features").is_object());
        assert(refused([&] {
                   runtime.get("/no/such/route");
               }) == 404);

        // The listener serves this process's own runtime.
        const auto chat = new_transient_chat_id();
        SessionManager::instance().get_or_create(chat);
        assert(runtime.get(route({"chat", chat, "session"})).is_object());
        assert(runtime.put(route({"chat", chat, "security-mode"}), {{"mode", "sandbox"}}).is_object());
        assert(SessionManager::instance().get(chat)->security_mode == SecurityMode::Sandbox);

        // A stream ends when its reader says so, or when another thread does.
        auto stream = runtime.stream("/runs/events");
        assert(stream->run([](const auto& event) {
            return event.at("type") != "run_snapshot";
        }) == Stream::End::Stopped);
        stream = runtime.stream("/runs/events");
        std::atomic<bool> open{false};
        std::thread stopper([&] {
            while (!open)
                std::this_thread::yield();
            stream->stop();
        });
        const auto started = std::chrono::steady_clock::now();
        const auto end = stream->run([&](const auto&) {
            open = true;
            return true;
        });
        stopper.join();
        assert(end == Stream::End::Stopped && std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
        // Stopped before it starts: it never connects.
        stream = runtime.stream("/runs/events");
        stream->stop();
        assert(stream->run([](const auto&) {
            return true;
        }) == Stream::End::Stopped);
    }
    assert(!fs::exists(fs::path(socket).parent_path()) && "the socket goes with its listener");
    assert(!fs::exists(home + "/state/http-token") && "a private runtime writes no token file");
    const RuntimeClient gone({socket, "", 0, "x"});
    assert(refused([&] {
               gone.get("/chats");
           }) == 0);
    fs::remove_all(home);
    std::cout << "PASS: event parsing, private socket, authentication, requests, streams and shutdown\n";
}
