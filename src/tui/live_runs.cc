#include "tui/live_runs.hpp"
#include "tui/background_view.hpp"
#include "tui/chat.hpp"
#include "tui/interrupt.hpp"
#include "tui/runtime.hpp"

#include <atomic>
#include <chrono>
#include <map>
#include <set>

namespace tui {

using json = nlohmann::json;
using nebula::client::route;
using nebula::client::RuntimeError;
using Stream = nebula::client::RuntimeClient::Stream;

namespace {
std::mutex mutex;
std::condition_variable changed;
std::map<std::string, Run> runs;
std::set<std::string> forgotten;
std::shared_ptr<Stream> feed;
std::thread feed_thread;
bool following = false, connected = false;
std::atomic<bool> lost{false};

Run parse_run(const json& value) {
    Run run;
    run.id = value.value("id", "");
    run.chat = value.value("chat", "");
    run.status = value.value("status", "");
    run.input_prompt = value.value("input_prompt", "");
    run.input_options = value.value("input_options", std::vector<std::string>{});
    run.started_at_ms = value.value("started_at_ms", 0LL);
    return run;
}

void receive(const json& event) {
    const auto type = event.value("type", "");
    if (type != "runs" && type != "run_status") {
        show_background_event(event);
        return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    if (type == "runs") {
        runs.clear();
        for (const auto& value : event.at("runs")) {
            const auto run = parse_run(value);
            if (!forgotten.count(run.id))
                runs[run.id] = run;
        }
        connected = true;
        changed.notify_all();
        return;
    }
    const auto run = parse_run(event.at("run"));
    if (event.value("action", "") == "finished") {
        runs.erase(run.id);
        forgotten.erase(run.id);
    } else if (!forgotten.count(run.id))
        runs[run.id] = run;
}

void read_feed() {
    // A private runtime answers at once or is gone.
    constexpr int kAttempts = 10;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        std::shared_ptr<Stream> stream;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!following)
                return;
            stream = feed = runtime().stream("/frontend/events", {{"client", frontend_client()}});
        }
        try {
            stream->run([&](const json& event) {
                attempt = 0;
                receive(event);
                return true;
            });
        } catch (const RuntimeError&) {
        }
        std::unique_lock<std::mutex> lock(mutex);
        connected = false;
        changed.notify_all();
        if (changed.wait_for(lock, std::chrono::milliseconds(100), [] {
                return !following;
            }))
            return;
    }
    std::lock_guard<std::mutex> lock(mutex);
    lost = true;
    changed.notify_all();
}
} // namespace

void follow_runtime() {
    std::unique_lock<std::mutex> lock(mutex);
    connected = false;
    lost = false;
    forgotten.clear();
    runs.clear();
    following = true;
    feed_thread = std::thread(read_feed);
    changed.wait(lock, [] {
        return connected || lost;
    });
}

void unfollow_runtime() {
    {
        std::lock_guard<std::mutex> lock(mutex);
        following = false;
        if (feed)
            feed->stop();
        changed.notify_all();
    }
    if (feed_thread.joinable())
        feed_thread.join();
    feed.reset();
    clear_background_view();
}

bool runtime_lost() {
    return lost.load();
}

void wait_for_runtime() {
    using namespace std::chrono_literals;
    std::unique_lock<std::mutex> lock(mutex);
    // Its events may end just after the request that failed.
    changed.wait_for(lock, 100ms, [] {
        return !connected || lost;
    });
    while (!connected && !lost && !quit.load())
        changed.wait_for(lock, 50ms);
}

std::optional<Run> running(const std::string& chat) {
    std::lock_guard<std::mutex> lock(mutex);
    std::optional<Run> first;
    for (const auto& [_, run] : runs)
        if (run.chat == chat && (!first || run.started_at_ms < first->started_at_ms))
            first = run;
    return first;
}

std::optional<Run> find_run(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex);
    const auto found = runs.find(id);
    return found == runs.end() ? std::nullopt : std::optional<Run>(found->second);
}

void forget_run(const std::string& id) {
    std::lock_guard<std::mutex> lock(mutex);
    if (runs.erase(id))
        forgotten.insert(id); // until the runtime says it finished
}

void cancel_run(const std::string& id) {
    try {
        runtime().post(route({"runs", id, "cancel"}));
    } catch (const RuntimeError&) {
        // It has just ended.
    }
}

void answer_run(const Run& run, int choice) {
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (const auto found = runs.find(run.id); found != runs.end()) {
            found->second.status = "thinking";
            found->second.input_prompt.clear();
            found->second.input_options.clear();
        }
    }
    try {
        runtime().post(route({"chat", run.chat, "input"}), {{"id", run.id}, {"choice", choice}});
    } catch (const RuntimeError&) {
        // Another client answered first, or the turn ended.
    }
}

ChatEvents::ChatEvents(std::shared_ptr<Stream> stream)
    : stream_(std::move(stream))
    , thread_([this] {
        std::optional<RuntimeError> refused;
        try {
            stream_->run([this](const json& event) {
                std::lock_guard<std::mutex> lock(mutex_);
                events_.push_back(event);
                changed_.notify_all();
                return true;
            });
        } catch (const RuntimeError& error) {
            refused = error;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        refused_ = std::move(refused);
        done_ = true;
        changed_.notify_all();
    }) {}

ChatEvents::~ChatEvents() {
    stream_->stop();
    thread_.join();
}

std::optional<json> ChatEvents::wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [this] {
        return done_ || !events_.empty();
    });
    if (events_.empty()) {
        if (refused_)
            throw RuntimeError(*refused_);
        return std::nullopt;
    }
    auto event = std::move(events_.front());
    events_.pop_front();
    return event;
}

std::optional<json> ChatEvents::take() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (events_.empty())
        return std::nullopt;
    auto event = std::move(events_.front());
    events_.pop_front();
    return event;
}

bool ChatEvents::ended() {
    std::lock_guard<std::mutex> lock(mutex_);
    return done_ && events_.empty();
}

} // namespace tui
