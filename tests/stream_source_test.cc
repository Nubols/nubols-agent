#include "remote/curl_source.hpp"
#include "runtime/execution/event_channel.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

std::vector<Event> collect(const std::string& url, const std::string& prompt) {
    std::atomic<bool> stop{false};
    auto source = make_curl_source(
        url, nebula::Json{{"messages", nebula::Json::array({{{"role", "user"}, {"content", prompt}}})}}.dump(), &stop);

    std::vector<Event> events;
    while (auto event = source->next())
        events.push_back(std::move(*event));
    return events;
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << "\n";
        std::exit(1);
    }
}

bool has_type(const std::vector<Event>& events, EventType type) {
    for (const auto& event : events)
        if (event.type == type)
            return true;
    return false;
}

} // namespace

int main() {
    const char* configured = std::getenv("NUBOLS_TEST_URL");
    const std::string url = configured ? configured : "http://127.0.0.1:8000/agent";

    auto normal = collect(url, "normal response");
    require(has_type(normal, EventType::Text), "normal response emits text");
    require(has_type(normal, EventType::Done), "normal response emits done");

    auto provider_error = collect(url, "error response");
    require(has_type(provider_error, EventType::Error), "provider error is surfaced");
    require(has_type(provider_error, EventType::Done), "error response still terminates");

    auto malformed = collect(url, "malformed response");
    require(has_type(malformed, EventType::Error), "malformed SSE is surfaced");

    auto started = Clock::now();
    auto slow = collect(url, "slow response");
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started);
    require(has_type(slow, EventType::Text), "slow response emits text");
    require(elapsed.count() >= 200, "slow response preserves streaming timing");

    EventChannel pipe;
    size_t cursor = 0;
    auto heartbeat_started = Clock::now();
    auto heartbeat = pipe.pop(cursor, std::chrono::milliseconds(25));
    auto heartbeat_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - heartbeat_started);
    require(heartbeat.state == EventChannel::Read::State::Timeout, "idle channel reports timeout");
    require(heartbeat_elapsed.count() >= 20, "SSE heartbeat waits for its timeout");

    std::cout << "stream_source_test: ok\n";
    return 0;
}
