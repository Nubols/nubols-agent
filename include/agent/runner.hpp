#pragma once

#include "agent/callbacks.hpp"
#include "remote/event_source.hpp"
#include "util/json.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>

using json = nebula::Json;

using ProviderSourceFactory = std::function<std::unique_ptr<EventSource>(const std::string& provider, const std::string& url,
                                                                         const json& request, std::atomic<bool>* stop_flag)>;

class JobBudget;

struct TurnRequest {
    std::shared_ptr<JobBudget> job_budget;
    explicit TurnRequest(json& message_history)
        : messages(message_history) {}

    std::string url;
    std::string system_prompt;
    json& messages;
    json tools_json = json::array();
    std::atomic<bool>* stop_flag = nullptr;
    RunCallbacks callbacks;
    std::string session_name;
    std::string run_id;
    std::string usage_purpose = "chat";
    bool update_context_usage = true;
    bool use_compaction = true;
    std::function<void()> on_compaction_start;
    // After an automatic compaction that started: true when it compacted
    // (the transcript then has its marker), false when it stopped or failed.
    std::function<void(bool compacted)> on_compaction_end;
    // Negative values inherit config; zero disables the corresponding budget.
    int max_requests = -1;
    int max_seconds = -1;
    long long max_total_tokens = -1;
    int max_repeated_results = -1;
    bool use_session_overrides = true;
    std::function<void(const json&)> checkpoint;
    std::function<void(json&)> on_before_request;
    ProviderSourceFactory source_factory;
};

enum class TurnStatus {
    Completed,
    Ended,
    Cancelled,
    Failed,
};

struct TurnResult {
    TurnStatus status = TurnStatus::Completed;

    std::string error_code;
    std::string error;

    TurnResult(TurnStatus value = TurnStatus::Completed, std::string code = {}, std::string detail = {})
        : status(value)
        , error_code(std::move(code))
        , error(std::move(detail)) {}

    bool completed() const {
        return status == TurnStatus::Completed;
    }
};

// Runs one full agent turn: request, stream, execute tools, then request again
// until no tool calls remain. Appends assistant/tool messages to the supplied
// history. RunService owns lifecycle registration and persistence policy;
// adapters own input and presentation.
TurnResult run_turn(TurnRequest request);
