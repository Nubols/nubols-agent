#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/session_notices.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "session/ask_first.hpp"
#include "session/chat_title.hpp"
#include "session/session_manager.hpp"
#include "tools/terminals.hpp"

#include <chrono>
#include <future>
#include <memory>

namespace nebula::runtime {
struct PendingTitle {
    size_t message_count;
    std::string request_id;
    std::shared_future<TitleResult> result;
};

bool start_filename_title(const Session& session, const nebula::Json& messages, const std::string& request_id) {
    if (session.meta.kind == "subagent" || load_session_meta(session.chat_name).kind == "subagent")
        return false;
    auto promise = std::make_shared<std::promise<TitleResult>>();
    auto pending = std::make_shared<PendingTitle>();
    pending->message_count = messages.size();
    pending->request_id = request_id;
    pending->result = promise->get_future();
    if (!TaskSupervisor::instance().start("title:" + session.chat_name, [promise, session, messages] {
            try {
                promise->set_value(generate_chat_title(session, messages, &g_stop));
            } catch (const std::exception& error) {
                TitleResult failed;
                failed.status = "fallback";
                failed.error = error.what();
                promise->set_value(std::move(failed));
            }
        }))
        return false;
    return SessionManager::instance().update(session.chat_name, [&](Session& current) {
        current.pending_title = std::move(pending);
    });
}

bool filename_title_ready(const std::string& chat) {
    const auto session = SessionManager::instance().get(chat);
    return !session || !session->pending_title ||
           session->pending_title->result.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
}

std::optional<std::string> apply_filename_title(const std::string& chat, const std::string& request_id) {
    auto& sessions = SessionManager::instance();
    std::shared_ptr<PendingTitle> pending;
    sessions.update(chat, [&](Session& current) {
        if (current.pending_title && current.pending_title->request_id == request_id &&
            current.pending_title->result.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            pending = std::move(current.pending_title);
    });
    if (!pending || !chat_exists(chat))
        return std::nullopt;
    const auto meta = load_session_meta(chat);
    if (meta.kind == "subagent")
        return std::nullopt;
    const auto& title = pending->result.get();
    record_llm_request(chat, "title", title.status, title.usage, false, pending->message_count, title.error, title.request_identity);
    if (title.status == "fallback" || title.name.empty() || (!request_id.empty() && !meta.display_name.empty()) ||
        !rename_chat(chat, title.name))
        return chat;
    sessions.rename(chat, title.name);
    terminals::rename_chat(chat, title.name);
    nebula::session::move_ask_first(chat, title.name);
    rename_session_notices(chat, title.name);
    transfer_session_usage(chat, title.name);
    transfer_session_compaction(chat, title.name);
    transfer_session_meta(chat, title.name);
    return title.name;
}
} // namespace nebula::runtime
