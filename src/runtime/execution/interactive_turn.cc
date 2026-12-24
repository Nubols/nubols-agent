#include "runtime/execution/interactive_turn.hpp"
#include "agent/subagent.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/live_turn.hpp"
#include "runtime/execution/process_state.hpp"
#include "runtime/execution/run_service.hpp"
#include "runtime/execution/steering.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/execution/unread_chats.hpp"
#include "runtime/harness_messages.hpp"
#include "session/chat_title.hpp"
#include "session/session.hpp"

#include <map>
#include <mutex>

namespace nebula::runtime {
namespace {
std::mutex steer_mutex;
std::map<std::string, std::vector<std::string>> steered_messages;

std::vector<json> take_steered(const std::string& chat) {
    std::vector<json> out;
    for (const auto& text : take_back_steered(chat))
        out.push_back({{"role", "user"},
                       {"content", text},
                       {"harness", nebula::harness::steering_note()},
                       {"steered", true},
                       {"created_at_ms", message_timestamp_ms()}});
    return out;
}

// A subagent the user talks to directly is working again until this turn ends.
void mark_subagent_working(const std::string& chat) {
    const auto meta = update_session_meta(chat, [](SessionMeta& current) {
        current.terminal = false;
        current.status = "working";
        current.completion_id.clear();
    });
    if (meta)
        SessionManager::instance().set_meta(chat, *meta);
}

void mark_subagent_finished(const std::string& chat, const json& messages, const TurnResult& outcome, bool cancelled) {
    bool transitioned = false;
    const auto meta = update_session_meta(chat, [&](SessionMeta& current) {
        if (current.terminal)
            return;
        transitioned = true;
        for (auto it = messages.rbegin(); it != messages.rend(); ++it)
            if (it->value("role", "") == "assistant" && it->contains("content") && (*it)["content"].is_string()) {
                current.summary = (*it)["content"].get<std::string>().substr(0, 2000);
                break;
            }
        finish_subagent_meta(current, outcome.completed(), cancelled, outcome.error, outcome.error_code);
    });
    if (!meta)
        return;
    SessionManager::instance().set_meta(chat, *meta);
    if (transitioned)
        notify_subagent_parent(chat, *meta);
}

// An unsaved chat gets its key from the first thing the user asked.
std::pair<std::string, std::string> publish(const std::string& chat, const json& messages) {
    std::string first_user;
    for (const auto& message : messages)
        if (message.value("role", "") == "user") {
            first_user = message.value("content", "");
            break;
        }
    while (true) {
        const auto key = local_chat_title(first_user);
        try {
            auto revision = publish_transient_session(chat, key, messages);
            return {key, std::move(revision)};
        } catch (const ChatHistoryConflict&) {
            // A peer reserved the key after it was chosen.
        }
    }
}
} // namespace

void steer_interactive_turn(const std::string& chat, const std::string& text) {
    static std::once_flag registered;
    std::call_once(registered, [] {
        add_steering_source(take_steered);
    });
    {
        std::lock_guard<std::mutex> lock(steer_mutex);
        steered_messages[chat].push_back(text);
    }
    announce_steering(chat);
}

std::vector<std::string> take_back_steered(const std::string& chat) {
    std::lock_guard<std::mutex> lock(steer_mutex);
    const auto found = steered_messages.find(chat);
    if (found == steered_messages.end())
        return {};
    auto texts = std::move(found->second);
    steered_messages.erase(found);
    return texts;
}

InteractiveTurn start_interactive_turn(const std::string& chat, const json& message, const std::string& expected) {
    InteractiveTurn turn;
    turn.chat = chat;
    auto snapshot =
        is_transient_chat(chat) ? load_chat_snapshot(chat) : ChatHistorySnapshot{json::array(), chat_history_revision(chat), nullptr};
    std::string revision = snapshot.revision;
    if (is_transient_chat(chat)) {
        if (!message.is_null())
            snapshot.messages.push_back(message);
        if (snapshot.messages.empty())
            throw std::invalid_argument("The chat has nothing to answer");
        std::tie(turn.chat, revision) = publish(chat, snapshot.messages);
        turn.published = true;
        follow_chat_rename(chat, turn.chat);
    } else if (revision != expected)
        throw ChatHistoryConflict();

    auto cancel = std::make_shared<std::atomic<bool>>(false);
    auto run = std::make_shared<RunService>(turn.chat, "tui", "User message", "", cancel);
    turn.run_id = run->id();
    if (turn.published)
        turn.title_pending = start_filename_title(SessionManager::instance().get_or_create(turn.chat), snapshot.messages, turn.run_id);
    turn.channel = SessionManager::instance().event_bus(turn.chat);
    turn.reader = turn.channel->subscribe(true);

    const auto added = turn.published ? json() : message;
    const bool started =
        TaskSupervisor::instance().start("tui:" + turn.chat, [run, cancel, chat = turn.chat, added, revision, channel = turn.channel] {
            TurnResult outcome{TurnStatus::Cancelled, "cancelled", ""};
            try {
                if (run->acquire_lock_until([&] {
                        return cancel->load() || g_stop.load();
                    })) {
                    json messages = run->load_history();
                    if (run->history_revision() != revision)
                        throw ChatHistoryConflict();
                    if (!added.is_null()) {
                        json user_msg = added;
                        if (!user_msg.contains("created_at_ms")) {
                            user_msg["created_at_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(
                                                            std::chrono::system_clock::now().time_since_epoch())
                                                            .count();
                        }
                        messages.push_back(user_msg);
                        run->save(messages);
                        channel->push({{"type", "user_message"}, {"run_id", run->id()}, {"message", user_msg}});
                    }
                    const Session session = run->session();
                    const bool subagent = session.meta.kind == "subagent";
                    if (subagent)
                        mark_subagent_working(chat);
                    RunService::RequestOptions options;
                    options.checkpoints = true;
                    options.snapshot_defaults = false;
                    auto request =
                        run->prepare(messages, session, cancel.get(), start_live_turn(channel, run->id(), messages.size()), options);
                    request.on_compaction_start = [channel] {
                        channel->push({{"type", "compaction_start"}});
                    };
                    request.on_compaction_end = [channel](bool compacted) {
                        if (compacted)
                            channel->push({{"type", "compaction"}, {"content", "Context compacted"}});
                        else
                            channel->push({{"type", "compaction_end"}});
                    };
                    try {
                        outcome = run->execute(std::move(request));
                        run->save(messages);
                    } catch (const std::exception& error) {
                        outcome = {TurnStatus::Failed, "runtime_error", error.what()};
                    }
                    if (subagent)
                        mark_subagent_finished(chat, messages, outcome, cancel->load());
                }
            } catch (const ChatHistoryConflict& error) {
                outcome = {TurnStatus::Failed, "history_conflict", error.what()};
            } catch (const std::exception& error) {
                outcome = {TurnStatus::Failed, "runtime_error", error.what()};
            }
            end_live_turn(*channel, run->id(), outcome);
            channel->complete_turn();
            note_reply(chat, outcome);
            run->finish(outcome);
        });
    if (!started) {
        const TurnResult outcome{TurnStatus::Failed, "stopping", "Runtime is shutting down."};
        end_live_turn(*turn.channel, turn.run_id, outcome);
        run->finish(outcome);
    }
    return turn;
}

} // namespace nebula::runtime
