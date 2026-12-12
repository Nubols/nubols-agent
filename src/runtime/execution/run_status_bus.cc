#include "runtime/execution/run_status_bus.hpp"

namespace {
constexpr std::size_t kRetainedEvents = 256;
}

RunStatusBus& RunStatusBus::instance() {
    static RunStatusBus bus;
    return bus;
}

void RunStatusBus::publish(json event) {
    {
        std::lock_guard<std::mutex> lock(mtx_);
        if (listener_)
            listener_(event);
        events_.push_back({next_id_++, std::move(event)});
        while (events_.size() > kRetainedEvents)
            events_.pop_front();
    }
    cv_.notify_all();
}

void RunStatusBus::set_listener(std::function<void(const json&)> listener) {
    std::lock_guard<std::mutex> lock(mtx_);
    listener_ = std::move(listener);
}

std::uint64_t RunStatusBus::cursor() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return next_id_;
}

std::optional<json> RunStatusBus::pop(std::uint64_t& cursor, std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(mtx_);
    const auto ready = [this, &cursor] {
        return cursor < next_id_;
    };

    if (!cv_.wait_for(lock, timeout, ready))
        return std::nullopt; // caller emits an SSE heartbeat

    if (!events_.empty() && cursor < events_.front().id)
        cursor = events_.front().id;

    for (const auto& event : events_) {
        if (event.id < cursor)
            continue;
        cursor = event.id + 1;
        return event.payload;
    }

    // The cursor can only reach this point if an event was trimmed while a
    // consumer was catching up. Start at the oldest retained event.
    if (!events_.empty()) {
        cursor = events_.front().id + 1;
        return events_.front().payload;
    }
    return std::nullopt;
}
