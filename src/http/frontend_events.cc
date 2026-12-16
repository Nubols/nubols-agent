#include "http/frontend_events.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/run_registry.hpp"
#include "runtime/execution/run_status_bus.hpp"
#include "session/session.hpp"
#include "tools/terminals.hpp"

#include <atomic>
#include <deque>
#include <mutex>

namespace nebula::http {
namespace {
std::mutex mutex;
std::shared_ptr<EventChannel> connected;
std::deque<json> early;

// Called with the mutex held. Nothing is kept once the frontend has read it.
void push_locked(json event) {
    connected->push(std::move(event));
    connected->complete_turn();
}

bool publish(json event) {
    std::lock_guard<std::mutex> lock(mutex);
    if (!connected)
        return false;
    push_locked(std::move(event));
    return true;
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
        if (connected)
            return push_locked(std::move(entry));
        if (early.size() == 256)
            early.pop_front();
        early.push_back(std::move(entry));
    });
}

namespace {
void follow_runtime() {
    set_foreground_event_sink([](const std::string& chat, const json& message) {
        return !chat.empty() && chat == active_chat() && publish({{"type", "chat_event"}, {"chat", chat}, {"message", message}});
    });
    set_background_observer_factory(observe, [](const std::string& chat) {
        publish({{"type", "chat_removed"}, {"chat", chat}});
    });
    RunStatusBus::instance().set_listener([](const json& event) {
        publish(event);
    });
}
} // namespace

std::shared_ptr<EventChannel> connect_frontend() {
    static std::once_flag followed;
    std::call_once(followed, follow_runtime);
    auto channel = std::make_shared<EventChannel>();
    std::lock_guard<std::mutex> lock(mutex);
    if (connected)
        connected->finish();
    connected = channel;
    // Changes published from here on wait for the mutex, so they follow this.
    connected->push({{"type", "runs"}, {"runs", RunRegistry::instance().snapshot_json().at("runs")}});
    for (auto& event : early)
        connected->push(std::move(event));
    early.clear();
    return channel;
}

void disconnect_frontend(const std::shared_ptr<EventChannel>& channel) {
    std::lock_guard<std::mutex> lock(mutex);
    if (connected == channel)
        connected.reset();
}

void close_frontend_events() {
    std::lock_guard<std::mutex> lock(mutex);
    if (connected) {
        connected->finish();
        connected.reset();
    }
}

} // namespace nebula::http
