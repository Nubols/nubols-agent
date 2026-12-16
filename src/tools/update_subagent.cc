#include "agent/subagent.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/run_context.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"
#include "tools/registry.hpp"

static json run(const json& args, const ToolContext& context) {
    std::string chat = context.session_name;
    if (chat.empty())
        return {{"error", "no active session"}};

    bool was_terminal = false;
    std::optional<SessionMeta> updated;
    try {
        updated = update_session_meta(chat, [&](SessionMeta& current) {
            if (current.kind != "subagent")
                throw std::invalid_argument("update_subagent can only be used inside a subagent");
            was_terminal = current.terminal;
            current.status = args.value("state", args.value("status", "working"));
            // Older saved tool calls can still supply the legacy field.
            current.summary = args.value("report", args.value("summary", current.summary));
            if (is_subagent_terminal_state(current.status)) {
                current.terminal = true;
                if (!was_terminal)
                    stamp_subagent_completion(current);
            }
        });
    } catch (const std::invalid_argument& error) {
        return {{"error", error.what()}};
    }
    if (!updated)
        return {{"error", "Session was deleted or renamed"}};
    const auto& meta = *updated;
    SessionManager::instance().set_meta(chat, meta);

    bool notified = false;
    if (meta.terminal && !was_terminal && !meta.parent_chat.empty()) {
        notify_subagent_parent(chat, meta);
        notified = true;
    }

    return {{"ok", true}, {"state", meta.status}, {"terminal", meta.terminal}, {"parent_notified", notified}};
}

void register_update_subagent_tool() {
    register_tool(
        {"update_subagent",
         "Report progress or deliver the subagent's completed work to its parent. "
         "Non-terminal states are progress updates. A terminal state (done, failed, "
         "blocked, cancelled) ends the subagent's run at once, so its report must "
         "contain the actual findings, conclusions, requested details and references: "
         "nothing written after this call runs or reaches the parent.",
         {{"type", "object"},
          {"properties",
           {{"state",
             {{"type", "string"}, {"description", "Documented subagent state, e.g. exploring, working, done, failed, or blocked."}}},
            {"report",
             {{"type", "string"},
              {"description", "Progress for non-terminal states; the complete task deliverable for terminal states. Include findings "
                              "and requested references, not a promise to report later."}}}}},
          {"required", json::array({"state", "report"})}},
         run});
}
