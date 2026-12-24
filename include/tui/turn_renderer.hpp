#pragma once

#include "tui/chat.hpp"
#include "tui/live_runs.hpp"
#include "tui/queued_input.hpp"
#include "util/json.hpp"
#include <deque>
#include <memory>
#include <string>

namespace tui {

struct TurnEnd {
    enum class Status { Completed, Cancelled, Failed };
    Status status = Status::Completed;
    std::string error_code, error;
    bool completed() const {
        return status == Status::Completed;
    }
};

// Shows a turn until it ends or the user opens another chat. `info` is the
// chat's chat_info; `events` start with the turn's first. `view` is loaded
// again at the end, unless the user left.
TurnEnd watch_turn(const nebula::Json& info, const std::string& run_id, ChatEvents& events, ChatView& view,
                   std::deque<QueuedInput>& queued);
// The same for a run that was already going, whoever started it.
TurnEnd attach_to_run(const nebula::Json& info, const std::string& run_id, ChatView& view, std::deque<QueuedInput>& queued);
void set_conversation_screen(bool enabled);
bool conversation_screen_enabled();
char* read_conversation_input();

class TurnStreamRenderer {
public:
    TurnStreamRenderer();
    ~TurnStreamRenderer();

    void thinking(const std::string& text);
    void text(const std::string& text);
    void error(const std::string& text);
    void finish(bool has_pending_tools, const std::string& assistant_text);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tui
