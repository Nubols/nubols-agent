#pragma once

#include "util/json.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>

using json = nebula::Json;

// Bounded, replayable status bus used by long-lived activity views.
// Each consumer owns a cursor; new consumers start at the current cursor after
// receiving a snapshot from RunRegistry, while reconnecting consumers can still
// consume events that arrived during snapshot creation.
class RunStatusBus {
public:
    static RunStatusBus& instance();

    void publish(json event);
    // Also receives each event, in order. It must not publish.
    void set_listener(std::function<void(const json&)> listener);
    std::uint64_t cursor() const;
    std::optional<json> pop(std::uint64_t& cursor, std::chrono::milliseconds timeout = std::chrono::seconds(15));

private:
    struct Event {
        std::uint64_t id;
        json payload;
    };

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<Event> events_;
    std::function<void(const json&)> listener_;
    std::uint64_t next_id_ = 1;
};
