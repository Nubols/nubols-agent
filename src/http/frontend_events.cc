#include "http/frontend_events.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/run_status_bus.hpp"
#include "runtime/execution/unread_chats.hpp"
#include "session/session.hpp"
#include "tools/terminals.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace nebula::http {
namespace {
// A frontend following the runtime. Several can at once (terminals and the
// desktop on one shared runtime), each with the chat it shows. One that names
// no client is the single frontend of old: it follows the runtime's open chat.
struct Frontend {
    std::shared_ptr<EventChannel> channel;
    std::string client;
};
std::mutex mutex;
std::vector<Frontend> connected;
// What the runtime said while starting, before any frontend: every frontend
// that joins later sees it too (a shared runtime outlives its first one).
std::deque<json> startup;
bool started = false;
// What it said later while no frontend was there, for the next one.
std::deque<json> early;
// The chat each named client shows, kept also while its event stream is not
// connected: a frontend may focus a chat before it listens.
std::map<std::string, std::string> focus_by_client;

void push_to(const Frontend& frontend, const json& event) {
    frontend.channel->push(event);
    frontend.channel->complete_turn();
}

// Called with the mutex held. Nothing is kept once a frontend has read it.
void push_locked(const json& event) {
    for (const auto& frontend : connected)
        push_to(frontend, event);
}

bool publish(const json& event) {
    std::lock_guard<std::mutex> lock(mutex);
    if (connected.empty())
        return false;
    push_locked(event);
    return true;
}

// Called with the mutex held.
std::string focus_of(const Frontend& frontend) {
    if (frontend.client.empty())
        return active_chat();
    const auto found = focus_by_client.find(frontend.client);
    return found == focus_by_client.end() ? "" : found->second;
}

BackgroundRunObserver observe(const BackgroundRunInfo& info) {
    static std::atomic<unsigned long long> sequence{0};
    const auto id = ++sequence;
    if (!publish({{"type", "background_start"},
                  {"id", id},
                  {"chat", info.chat},
                  {"source", info.source},
                  {"hook", info.hook},
                  {"content", info.content}}))
        return {};
    BackgroundRunObserver observer;
    observer.on_event = [id](const SessionEvent& event) {
        publish({{"type", "background_event"}, {"id", id}, {"event", event.snapshot()}});
    };
    observer.on_complete = [id, retired = info.retired] {
        if (!retired || !retired->load())
            publish({{"type", "background_end"}, {"id", id}});
    };
    return observer;
}
} // namespace

void install_frontend_events(const std::string& terminal_hint) {
    terminals::set_takeover_hint(terminal_hint);
    set_diagnostic_sink([](const json& event) {
        std::lock_guard<std::mutex> lock(mutex);
        json entry = {{"type", "diagnostic"}, {"diagnostic", event}};
        if (!connected.empty())
            return push_locked(entry);
        auto& kept = started ? early : startup;
        if (kept.size() == 256)
            kept.pop_front();
        kept.push_back(std::move(entry));
    });
}

namespace {
void follow_runtime() {
    set_foreground_event_sink([](const std::string& chat, const json& message) {
        if (chat.empty())
            return false;
        const json event = {{"type", "chat_event"}, {"chat", chat}, {"message", message}};
        std::lock_guard<std::mutex> lock(mutex);
        bool shown = false;
        for (const auto& frontend : connected)
            if (focus_of(frontend) == chat) {
                push_to(frontend, event);
                shown = true;
            }
        return shown;
    });
    nebula::runtime::set_chat_shown_check([](const std::string& chat) {
        std::lock_guard<std::mutex> lock(mutex);
        return std::any_of(connected.begin(), connected.end(), [&](const Frontend& frontend) {
            return focus_of(frontend) == chat;
        });
    });
    // A chat that gets its name keeps its viewers.
    set_chat_rename_listener([](const std::string& from, const std::string& to) {
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& [client, focus] : focus_by_client)
            if (focus == from)
                focus = to;
    });
    set_background_observer_factory(observe, [](const std::string& chat) {
        publish({{"type", "chat_removed"}, {"chat", chat}});
    });
    RunStatusBus::instance().set_listener([](const json& event) {
        publish(event);
    });
}
} // namespace

std::shared_ptr<EventChannel> connect_frontend(const std::string& client) {
    static std::once_flag followed;
    std::call_once(followed, follow_runtime);
    auto channel = std::make_shared<EventChannel>();
    std::lock_guard<std::mutex> lock(mutex);
    // The same client reconnecting replaces itself and keeps what it shows.
    for (auto it = connected.begin(); it != connected.end();)
        if (it->client == client) {
            it->channel->finish();
            it = connected.erase(it);
        } else
            ++it;
    connected.push_back({channel, client});
    // Changes published from here on wait for the mutex, so they follow this.
    channel->push({{"type", "runs"}, {"runs", RunRegistry::instance().snapshot_json().at("runs")}});
    started = true;
    for (const auto& event : startup)
        channel->push(event);
    for (auto& event : early)
        channel->push(std::move(event));
    early.clear();
    return channel;
}

void focus_frontend(const std::string& client, const std::string& chat) {
    std::lock_guard<std::mutex> lock(mutex);
    if (chat.empty())
        focus_by_client.erase(client);
    else
        focus_by_client[client] = chat;
}

void disconnect_frontend(const std::shared_ptr<EventChannel>& channel) {
    std::lock_guard<std::mutex> lock(mutex);
    connected.erase(std::remove_if(connected.begin(), connected.end(),
                                   [&](const Frontend& frontend) {
                                       return frontend.channel == channel;
                                   }),
                    connected.end());
    // A client gone for good shows nothing; one that reconnected keeps its chat.
    for (auto it = focus_by_client.begin(); it != focus_by_client.end();)
        if (std::none_of(connected.begin(), connected.end(), [&](const Frontend& frontend) {
                return frontend.client == it->first;
            }))
            it = focus_by_client.erase(it);
        else
            ++it;
}

void close_frontend_events() {
    std::lock_guard<std::mutex> lock(mutex);
    for (auto& frontend : connected)
        frontend.channel->finish();
    connected.clear();
}

} // namespace nebula::http
