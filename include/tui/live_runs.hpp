#pragma once

#include "client/runtime_client.hpp"
#include "json.hpp"

#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// What the runtime is doing, as it tells the TUI over its event streams.
namespace tui {

struct Run {
    std::string id, chat, status;
    std::string input_prompt; // the approval it waits for
    std::vector<std::string> input_options;
    long long started_at_ms = 0;

    bool needs_input() const {
        return status == "needs_input";
    }
};

// Follows every run, hooks for the open chat and background work on one
// thread, from before this returns until unfollow_runtime.
void follow_runtime();
void unfollow_runtime();
// The runtime stopped answering: nothing more can be done here.
bool runtime_lost();
// After a request that got no answer: returns once the runtime's events are
// back, or it is lost, so the caller does not repeat the request in a loop.
void wait_for_runtime();

// The chat's run that started first.
std::optional<Run> running(const std::string& chat);
std::optional<Run> find_run(const std::string& id);
void cancel_run(const std::string& id);
// The answer to its approval.
void answer_run(const Run& run, int choice);
// Its own events said it ended; the list of runs may say so a little later.
void forget_run(const std::string& id);

// One chat's events, received on a thread of their own until destroyed.
class ChatEvents {
public:
    explicit ChatEvents(std::shared_ptr<nebula::client::RuntimeClient::Stream> stream);
    ~ChatEvents();
    ChatEvents(const ChatEvents&) = delete;
    ChatEvents& operator=(const ChatEvents&) = delete;

    // Waits for the next event; nothing when the stream ended. Throws
    // RuntimeError when the runtime refused it.
    std::optional<nlohmann::json> wait();
    // Never waits.
    std::optional<nlohmann::json> take();
    bool ended(); // and everything was taken

private:
    std::shared_ptr<nebula::client::RuntimeClient::Stream> stream_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<nlohmann::json> events_;
    std::optional<nebula::client::RuntimeError> refused_;
    bool done_ = false;
    std::thread thread_;
};

} // namespace tui
