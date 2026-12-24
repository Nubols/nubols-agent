#include "runtime/execution/run_service.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/run_context.hpp"
#include <stdexcept>

RunService::RunService(std::string chat, const std::string& source, const std::string& label, const std::string& parent,
                       std::shared_ptr<std::atomic<bool>> cancel)
    : chat_(std::move(chat))
    , run_(chat_, source, label, parent, std::move(cancel)) {}

void RunService::acquire_lock(std::shared_ptr<std::mutex> mutex) {
    if (lock_)
        throw std::logic_error("RunService already owns a session lock");
    lock_.emplace(
        mutex ? std::move(mutex) : chat_mutex(chat_),
        [] {
            return false;
        },
        chat_);
}
bool RunService::acquire_lock_until(const std::function<bool()>& stopped, std::shared_ptr<std::mutex> mutex) {
    if (lock_)
        throw std::logic_error("RunService already owns a session lock");
    ChatLock queued(mutex ? std::move(mutex) : chat_mutex(chat_), stopped, chat_);
    if (!queued.owns_lock())
        return false;
    lock_.emplace(std::move(queued));
    return true;
}
void RunService::adopt_lock(ChatLock lock) {
    if (lock_)
        throw std::logic_error("RunService already owns a session lock");
    lock_.emplace(std::move(lock));
}
Session RunService::acquire_session(const std::string& chat) {
    return SessionManager::instance().get_or_create(chat);
}
Session RunService::session() const {
    return acquire_session(chat_);
}
TurnRequest RunService::prepare(json& messages, const Session& session, std::atomic<bool>* stop, RunCallbacks callbacks) {
    return prepare(messages, session, stop, std::move(callbacks), RequestOptions{});
}
TurnRequest RunService::prepare(json& messages, const Session& session, std::atomic<bool>* stop, RunCallbacks callbacks,
                                RequestOptions options) {
    if (session.chat_name != chat_)
        throw std::invalid_argument("RunService session does not match its chat");
    TurnRequest request(messages);
    request.url = session.effective_url();
    if (options.snapshot_defaults) {
        request.system_prompt = session.effective_system_prompt();
        request.tools_json = session.effective_tools_json();
    }
    if (const auto* context = current_run_context())
        request.job_budget = context->job_budget;
    request.stop_flag = stop;
    request.callbacks = std::move(callbacks);
    request.session_name = chat_;
    request.run_id = id();
    if (options.checkpoints && !history_revision_)
        throw std::logic_error("Persistent runs require a captured chat history revision");
    if (options.checkpoints || history_revision_)
        request.checkpoint = [this](const json& state) {
            save(state);
        };
    return request;
}
TurnResult RunService::execute(TurnRequest request) {
    if (request.session_name != chat_ || request.run_id != id())
        throw std::invalid_argument("RunService request does not match its run");
    return run_turn(std::move(request));
}
json RunService::load_full_history() {
    auto snapshot = load_chat_snapshot(chat_);
    history_revision_ = std::move(snapshot.revision);
    return std::move(snapshot.messages);
}
json RunService::load_history() {
    auto snapshot = load_live_chat_snapshot(chat_);
    history_revision_ = std::move(snapshot.revision);
    history_cursor_ = std::move(snapshot.cursor);
    return std::move(snapshot.messages);
}
void RunService::expect_history_revision(std::string revision, std::shared_ptr<nebula::history::Cursor> cursor) {
    if (revision.empty())
        throw std::invalid_argument("Chat history revision is required");
    history_revision_ = std::move(revision);
    if (cursor)
        history_cursor_ = std::move(cursor);
}
std::string RunService::history_revision() const {
    if (!history_revision_)
        throw std::logic_error("Chat history has no retained revision");
    return *history_revision_;
}
void RunService::save(const json& messages) const {
    if (!history_revision_)
        throw std::logic_error("Persistent runs require a captured chat history revision");
    if (!history_cursor_)
        history_cursor_ = std::make_shared<nebula::history::Cursor>();
    history_revision_ = save_chat_snapshot(chat_, messages, *history_revision_, history_cursor_.get());
}
void RunService::save_initial_state(const Session& session, const json& messages) const {
    if (!history_revision_ || *history_revision_ != "missing")
        throw std::logic_error("Session initialization requires an unsaved chat");
    history_revision_ = create_chat_snapshot(chat_, messages, nebula::runtime::initial_session_settings(session));
}
void RunService::finish(const TurnResult& result, bool cancelled) {
    finish(cancelled || result.status == TurnStatus::Cancelled ? "cancelled" : result.completed() ? "done" : "failed");
}
