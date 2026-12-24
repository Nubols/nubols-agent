#pragma once
#include "agent/runner.hpp"
#include "runtime/execution/run_registry.hpp"
#include "session/session_manager.hpp"
#include <optional>

// Per-turn lifecycle, without input loops, rendering, transport or extra history
// buffers. Registration and lock adoption are separate to preserve each
// adapter's ordering (including queued cancellation and transient chat rename).
class RunService {
public:
    struct RequestOptions {
        bool checkpoints = false;
        bool snapshot_defaults = true;
    };
    RunService(std::string chat, const std::string& source, const std::string& label, const std::string& parent = "",
               std::shared_ptr<std::atomic<bool>> cancel = nullptr);
    RunService(const RunService&) = delete;
    RunService& operator=(const RunService&) = delete;
    // A non-empty message is appended as the next user turn (control_subagent continue).
    static void start_subagent(const std::string& child, const std::string& message = "");
    struct SubagentReport {
        TurnResult outcome;
        std::string text;
    };
    // Caller owns the child lock and decides how to persist/render the result.
    static SubagentReport report_subagent(const std::string& child, const std::string& parent, const std::string& purpose,
                                          const json& child_messages, ProviderSourceFactory source = {});
    // The user's /report: write the child's report, add it to the parent chat
    // and mark the child done. Caller owns the child lock.
    static SubagentReport report_to_parent(const std::string& child, const std::string& note, const json& child_messages);
    const std::string& id() const {
        return run_.id();
    }
    // TUI may borrow its already-held session lock; background/HTTP callers
    // acquire here or adopt the lock retained during transient promotion.
    void acquire_lock(std::shared_ptr<std::mutex> mutex = nullptr);
    bool acquire_lock_until(const std::function<bool()>& stopped, std::shared_ptr<std::mutex> mutex = nullptr);
    void adopt_lock(ChatLock lock);
    static Session acquire_session(const std::string& chat);
    Session session() const;
    TurnRequest prepare(json& messages, const Session& session, std::atomic<bool>* stop, RunCallbacks callbacks);
    TurnRequest prepare(json& messages, const Session& session, std::atomic<bool>* stop, RunCallbacks callbacks,
                        RequestOptions options);
    TurnResult execute(TurnRequest request);
    // Mutable history readers retain a storage revision across all checkpoints.
    // What the model no longer needs word for word stays on disk.
    json load_history();
    json load_full_history();
    void expect_history_revision(std::string revision, std::shared_ptr<nebula::history::Cursor> cursor = nullptr);
    // Pass the checkpoint revision to the next run using this same draft.
    std::string history_revision() const;
    // No implicit overwrite path: load_history/expect_history_revision is required.
    void save(const json& messages) const;
    // Initialize an owned new chat before its first checkpoint; never flush a live settings cache.
    void save_initial_state(const Session& session, const json& messages) const;
    void finish(const std::string& status) {
        run_.finish(status);
    }
    void finish(const TurnResult& result, bool cancelled = false);

private:
    std::string chat_;
    RunScope run_;
    std::optional<ChatLock> lock_;
    mutable std::optional<std::string> history_revision_;
    mutable std::shared_ptr<nebula::history::Cursor> history_cursor_;
};
