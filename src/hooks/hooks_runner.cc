#include "hooks/hooks_runner.hpp"
#include "agent/callbacks.hpp"
#include "agent/runner.hpp"
#include "agent/subagent.hpp"
#include "config/config.hpp"
#include "nebulad/work_queue.hpp"
#include "remote/antigravity_source.hpp"
#include "remote/claude_cli_source.hpp"
#include "runtime/configuration/capabilities.hpp"
#include "runtime/configuration/configuration.hpp"
#include "runtime/execution/background_events.hpp"
#include "runtime/execution/event_channel.hpp"
#include "runtime/execution/hook_order.hpp"
#include "runtime/execution/hook_sources.hpp"
#include "runtime/execution/live_turn.hpp"
#include "runtime/execution/run_service.hpp"
#include "runtime/execution/session_notices.hpp"
#include "runtime/execution/steering.hpp"
#include "runtime/execution/task_supervisor.hpp"
#include "runtime/execution/unread_chats.hpp"
#include "runtime/harness_messages.hpp"
#include "runtime/wsl_side.hpp"
#include "session/session.hpp"
#include "session/session_manager.hpp"

#include "util/allocator.hpp"
#include <algorithm>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <thread>

// ── Globals ───────────────────────────────────────────────────────────────────

static bool g_serve_mode = false;
static bool g_follow_focus = false;

void set_hooks_follow_focus(bool follow) {
    g_follow_focus = follow;
}
void drop_waiting_notice(const std::string& key);
void set_serve_mode(bool serve) {
    g_serve_mode = serve;
    // A running turn takes a finished terminal's or subagent's notice between
    // its steps; the queue must stop showing that notice as waiting.
    if (serve)
        set_session_notice_settled_listener(drop_waiting_notice);
}

static std::queue<WorkItem> g_queue;
static std::mutex g_queue_mtx;
static std::condition_variable g_queue_cv;

static std::string get_default_session_name();

static bool definition_applies(const std::string& name, const std::string& identity) {
    if (identity.empty())
        return true; // internal lifecycle events bypass config routing
    const auto session = SessionManager::instance().get(name);
    const auto config = load_hooks(session ? session->cwd : load_session_cwd(name));
    return std::any_of(config.hooks.begin(), config.hooks.end(), [&](const auto& hook) {
        return hook.source_id == identity;
    });
}

std::vector<std::string> hook_targets(const std::string& hook_name, bool fire_default, const std::string& definition_id) {
    std::vector<std::string> targets;
    // /config can turn hooks off for every chat.
    if (!load_config().value("hooks_enabled", true))
        return targets;

    if (!hook_name.empty()) {
        auto claimed = SessionManager::instance().sessions_for_hook(hook_name);
        for (const auto& chat_name : claimed)
            if (!load_session_hooks_paused(chat_name))
                targets.push_back(chat_name);

        for (const auto& chat_name : list_chats()) {
            if (load_session_hooks_paused(chat_name))
                continue;
            if (load_session_meta(chat_name).kind == "subagent")
                continue;
            if (std::find(targets.begin(), targets.end(), chat_name) != targets.end())
                continue;

            auto [agent_name, agent_md] = load_session_agent(chat_name);
            std::optional<AgentDef> agent;
            if (!agent_name.empty())
                agent = load_agent_file(agent_name, load_session_cwd(chat_name));
            else if (!agent_md.empty())
                agent = parse_agent_md(agent_md);

            if (!agent || !agent->hooks)
                continue;
            const auto& hooks = *agent->hooks;
            if (std::find(hooks.begin(), hooks.end(), hook_name) != hooks.end()) {
                if (nebula::runtime::wsl::place(load_session_summary(chat_name).raw_cwd).empty())
                    SessionManager::instance().get_or_create(chat_name, agent);
                targets.push_back(chat_name);
            }
        }
    }

    if (fire_default) {
        std::string def = get_default_session_name();
        if (!def.empty() && std::find(targets.begin(), targets.end(), def) == targets.end()) {
            // An agent restricts hooks only with an explicit hooks: list; then
            // it receives just the hooks it names (the claims above).
            auto sess = SessionManager::instance().get(def);
            const bool listed =
                sess && sess->agent && sess->agent->hooks &&
                std::find(sess->agent->hooks->begin(), sess->agent->hooks->end(), hook_name) != sess->agent->hooks->end();
            if ((!sess || !sess->agent || !sess->agent->hooks || listed) && !load_session_hooks_paused(def))
                targets.push_back(def);
        }
    }

    if (!definition_id.empty()) {
        targets.erase(std::remove_if(targets.begin(), targets.end(),
                                     [&](const auto& name) {
                                         return !definition_applies(name, definition_id);
                                     }),
                      targets.end());
    }
    return targets;
}

// ── Work queue ────────────────────────────────────────────────────────────────

bool push_work(const std::string& hook_name, bool fire_default, const std::string& prompt, const std::string& source,
               const std::string& definition_id) {
    if (hook_targets(hook_name, fire_default, definition_id).empty())
        return false;

    {
        std::lock_guard<std::mutex> lock(g_queue_mtx);
        g_queue.push({hook_name, fire_default, prompt, source, definition_id, "", false, ""});
    }
    g_queue_cv.notify_one();
    return true;
}

bool push_session_event(const std::string& chat_name, const std::string& prompt, const std::string& source) {
    if (chat_name.empty())
        return false;
    {
        std::lock_guard<std::mutex> lock(g_queue_mtx);
        g_queue.push({"", false, prompt, source, "", chat_name, false, ""});
    }
    g_queue_cv.notify_one();
    return true;
}

bool push_chat_hook(const std::string& chat_name, const std::string& hook_name, const std::string& prompt, const std::string& source) {
    if (chat_name.empty() || prompt.empty())
        return false;
    {
        std::lock_guard<std::mutex> lock(g_queue_mtx);
        g_queue.push({hook_name, false, prompt, source, "", chat_name, false, ""});
    }
    g_queue_cv.notify_one();
    return true;
}

static std::mutex g_forwarder_mtx;
static HookForwarder g_forwarder;
void set_hook_forwarder(HookForwarder forwarder) {
    std::lock_guard<std::mutex> lock(g_forwarder_mtx);
    g_forwarder = std::move(forwarder);
}
static bool runs_elsewhere(const std::string& chat_name, const WorkItem& item) {
    if (!item.target_chat.empty())
        return false; // about something in this runtime
    std::lock_guard<std::mutex> lock(g_forwarder_mtx);
    return g_forwarder && g_forwarder(chat_name, item.hook_name, item.source, item.prompt);
}

void hook_worker_notify() {
    g_queue_cv.notify_all();
}

// ── Visible queue (server mode) ───────────────────────────────────────────────
//
// Hooks and queued user messages wait for a busy chat in ticket order. What
// waits is published to the chat's event stream as {"type":"queue"}, so
// clients show it above the composer instead of in the transcript.

namespace {
struct Waiting {
    // source: what started a hook ("cron", "terminal:bash-1", …), so clients can show its icon.
    std::string id, kind, label, content, source;
    std::shared_ptr<HookOrderState> state;
    unsigned long long ticket = 0;
    std::shared_ptr<std::atomic<bool>> removed = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> steer = std::make_shared<std::atomic<bool>>(false);
    bool shown = false;
};
std::mutex g_waiting_mtx;
std::map<std::string, std::vector<Waiting>> g_waiting;

json waiting_json(const std::vector<Waiting>& items) {
    json out = json::array();
    for (const auto& item : items)
        if (item.shown)
            out.push_back({{"id", item.id},
                           {"kind", item.kind},
                           {"source", item.source},
                           {"label", item.label},
                           {"content", item.content},
                           {"steer", item.steer->load()}});
    return out;
}

// Called with g_waiting_mtx held.
void publish_waiting(const std::string& chat) {
    if (!g_serve_mode)
        return;
    const auto found = g_waiting.find(chat);
    json items = found == g_waiting.end() ? json::array() : waiting_json(found->second);
    if (auto bus = SessionManager::instance().event_bus(chat))
        bus->push({{"type", "queue"}, {"items", std::move(items)}});
}

std::string next_queue_id() {
    static std::atomic<unsigned long long> counter{0};
    return "queued_" + std::to_string(message_timestamp_ms()) + "_" + std::to_string(++counter);
}

// Registers work that may have to wait; it is shown only when the chat is
// busy (an earlier ticket or a running turn), so idle chats never flicker.
void register_waiting(const std::string& chat, Waiting entry) {
    bool busy = false;
    {
        std::lock_guard<std::mutex> lock(entry.state->mtx);
        busy = entry.state->next_turn != entry.ticket;
    }
    if (!busy) {
        auto mutex = chat_mutex(chat);
        if (mutex->try_lock())
            mutex->unlock();
        else
            busy = true;
    }
    std::lock_guard<std::mutex> lock(g_waiting_mtx);
    entry.shown = busy;
    g_waiting[chat].push_back(std::move(entry));
    if (busy)
        publish_waiting(chat);
}

void unregister_waiting(const std::string& chat, const std::string& id) {
    std::lock_guard<std::mutex> lock(g_waiting_mtx);
    auto found = g_waiting.find(chat);
    if (found == g_waiting.end())
        return;
    auto& items = found->second;
    const auto it = std::find_if(items.begin(), items.end(), [&](const Waiting& item) {
        return item.id == id;
    });
    if (it == items.end())
        return;
    const bool shown = it->shown;
    items.erase(it);
    if (items.empty())
        g_waiting.erase(found);
    if (shown)
        publish_waiting(chat);
}
} // namespace

// The notice's own worker still runs later, finds it claimed and stops;
// only its queue row goes now.
void drop_waiting_notice(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_waiting_mtx);
    for (auto found = g_waiting.begin(); found != g_waiting.end();) {
        auto& items = found->second;
        const auto before = items.size();
        bool shown = false;
        items.erase(std::remove_if(items.begin(), items.end(),
                                   [&](const Waiting& item) {
                                       const bool match = item.kind == "hook" && item.source == key;
                                       shown = shown || (match && item.shown);
                                       return match;
                                   }),
                    items.end());
        const std::string chat = found->first;
        const bool removed = items.size() != before;
        if (items.empty())
            found = g_waiting.erase(found);
        else
            ++found;
        if (removed && shown)
            publish_waiting(chat);
    }
}

std::string enqueue_user_message(const std::string& chat_name, const std::string& text) {
    if (chat_name.empty() || text.empty())
        return "";
    const std::string id = next_queue_id();
    {
        std::lock_guard<std::mutex> lock(g_queue_mtx);
        g_queue.push({"", false, text, "queue", "", chat_name, true, id});
    }
    g_queue_cv.notify_one();
    return id;
}

bool remove_queued_message(const std::string& chat_name, const std::string& id) {
    std::lock_guard<std::mutex> lock(g_waiting_mtx);
    auto found = g_waiting.find(chat_name);
    if (found == g_waiting.end())
        return false;
    auto& items = found->second;
    const auto it = std::find_if(items.begin(), items.end(), [&](const Waiting& item) {
        return item.id == id && item.kind == "message";
    });
    if (it == items.end())
        return false;
    it->removed->store(true);
    it->state->cv.notify_all();
    items.erase(it);
    if (items.empty())
        g_waiting.erase(found);
    publish_waiting(chat_name);
    return true;
}

// A running turn takes the chat's steered messages before its next model
// request. Taking one retires its waiting thread exactly like taking it back.
static std::vector<json> take_steered_messages(const std::string& chat_name) {
    std::vector<json> out;
    std::lock_guard<std::mutex> lock(g_waiting_mtx);
    auto found = g_waiting.find(chat_name);
    if (found == g_waiting.end())
        return out;
    auto& items = found->second;
    for (auto it = items.begin(); it != items.end();) {
        if (it->kind != "message" || !it->steer->load()) {
            ++it;
            continue;
        }
        out.push_back({{"role", "user"},
                       {"content", it->content},
                       {"harness", nebula::harness::steering_note()},
                       {"steered", true},
                       {"created_at_ms", message_timestamp_ms()}});
        it->removed->store(true);
        it->state->cv.notify_all();
        it = items.erase(it);
    }
    if (items.empty())
        g_waiting.erase(found);
    if (!out.empty())
        publish_waiting(chat_name);
    return out;
}

static void register_steering_source() {
    static std::once_flag once;
    std::call_once(once, [] {
        nebula::runtime::add_steering_source(take_steered_messages);
    });
}

bool steer_queued_message(const std::string& chat_name, const std::string& id) {
    register_steering_source();
    std::lock_guard<std::mutex> lock(g_waiting_mtx);
    auto found = g_waiting.find(chat_name);
    if (found == g_waiting.end())
        return false;
    auto& items = found->second;
    const auto it = std::find_if(items.begin(), items.end(), [&](const Waiting& item) {
        return item.id == id && item.kind == "message";
    });
    if (it == items.end())
        return false;
    it->steer->store(true);
    prioritize_hook_turn(it->state, it->ticket);
    // Shown first: it runs next.
    std::rotate(items.begin(), it, std::next(it));
    publish_waiting(chat_name);
    nebula::runtime::announce_steering(chat_name);
    return true;
}

json queued_work(const std::string& chat_name) {
    std::lock_guard<std::mutex> lock(g_waiting_mtx);
    const auto found = g_waiting.find(chat_name);
    return found == g_waiting.end() ? json::array() : waiting_json(found->second);
}

// ── Default session resolution ────────────────────────────────────────────────

static std::string get_default_session_name() {
    if (g_serve_mode && !g_follow_focus)
        return "default";
    std::string a = active_chat();
    return a.empty() ? "default" : a;
}

// ── Worker ────────────────────────────────────────────────────────────────────

void hook_worker_run() {
    register_steering_source();
    auto next_reconcile = std::chrono::steady_clock::time_point{};
    while (!g_stop) {
        if (std::chrono::steady_clock::now() >= next_reconcile) {
            nebula::runtime::reconcile_hook_sources();
            antigravity_close_idle();
            claude_cli_close_idle();
            nebula::release_memory_after_load();
            next_reconcile = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
        std::unique_lock<std::mutex> lock(g_queue_mtx);
        g_queue_cv.wait_for(lock, std::chrono::seconds(1), [] {
            return !g_queue.empty() || g_stop.load();
        });
        if (g_queue.empty() && !g_stop)
            continue;
        if (g_stop && g_queue.empty())
            break;

        WorkItem item = g_queue.front();
        g_queue.pop();
        lock.unlock();

        // Collect target chat names (deduplicated).
        std::vector<std::string> targets = item.target_chat.empty()
                                               ? hook_targets(item.hook_name, item.fire_default, item.definition_id)
                                               : std::vector<std::string>{item.target_chat};

        if (targets.empty())
            continue;
        if (!item.user_message && is_session_notice_source(item.source) && is_session_notice_settled(item.source))
            continue;

        std::string content = item.prompt;

        // Fire all target sessions concurrently — each has its own mutex,
        // message history, and event bus so they are fully independent. The
        // supervisor owns these workers and joins them during shutdown.
        for (const auto& chat_name : targets) {
            if (runs_elsewhere(chat_name, item))
                continue;
            HookTicket ticket = reserve_hook_ticket(chat_name);
            TaskSupervisor::instance().start("hook:" + chat_name, [chat_name, content, hook_name = item.hook_name,
                                                                   source = item.source, definition_id = item.definition_id,
                                                                   queued_message = item.user_message, queue_id = item.queue_id,
                                                                   ticket]() {
                if (g_stop)
                    return; // already shutting down — skip entirely
                if (!queued_message && is_session_notice_source(source) && is_session_notice_settled(source))
                    return; // already reported to the agent before this worker started
                // Visible while it waits for earlier work or a running turn.
                Waiting entry;
                entry.id = queue_id.empty() ? next_queue_id() : queue_id;
                entry.kind = queued_message ? "message" : "hook";
                entry.label = queued_message       ? content.substr(0, content.find('\n'))
                              : !hook_name.empty() ? hook_name
                                                   : content.substr(0, content.find('\n'));
                entry.content = content;
                entry.source = queued_message ? "" : source;
                entry.state = ticket.state;
                entry.ticket = ticket.ticket;
                const auto removed = entry.removed;
                const auto steer = entry.steer;
                const std::string entry_id = entry.id;
                register_waiting(chat_name, std::move(entry));
                struct Unregister {
                    std::string chat, id;
                    ~Unregister() {
                        unregister_waiting(chat, id);
                    }
                } leaving{chat_name, entry_id};
                HookTurnGate turn_gate(ticket);
                if (g_stop || ticket.state->retired || removed->load())
                    return;

                std::string target_chat = ticket.chat_name;
                BackgroundRunObserver observer;
                bool should_flush = false;
                TurnResult outcome;
                target_chat = resolve_hook_alias(target_chat);

                // Announce the hook before waiting for an in-flight foreground
                // turn. The model work remains serialized by chat_mutex, while
                // clients can immediately render the incoming event.
                const bool notice_source = is_session_notice_source(source);

                // The TUI's open chat queues a hook as soon as it arrives, in
                // order with the user's messages, instead of waiting here for
                // the running turn. (Notices wait: a running turn takes them
                // between its steps.)
                if (!notice_source && !queued_message && definition_applies(target_chat, definition_id) &&
                    offer_foreground_event(target_chat, {{"role", "event"},
                                                         {"hook", hook_name},
                                                         {"source", source},
                                                         {"content", content},
                                                         {"created_at_ms", message_timestamp_ms()}}))
                    return;

                auto stopped = [&] {
                    return g_stop.load() || ticket.state->retired.load() || removed->load();
                };
                ChatLock cguard(chat_mutex(target_chat), stopped, target_chat);
                if (!cguard.owns_lock())
                    return;
                // A title/explicit rename may have happened while we waited
                // for the parent's foreground turn. Never load the old name.
                while (resolve_hook_alias(target_chat) != target_chat) {
                    target_chat = resolve_hook_alias(target_chat);
                    cguard.unlock();
                    cguard = ChatLock(chat_mutex(target_chat), stopped, target_chat);
                    if (!cguard.owns_lock())
                        return;
                }
                // Its turn: no longer waiting. A hook's card appears now, as it
                // starts, not while it waited.
                unregister_waiting(chat_name, entry_id);
                if (g_serve_mode && !g_stop && !notice_source && !queued_message) {
                    json start = {{"type", "hook_start"}, {"hook", hook_name}, {"content", content}};
                    if (!source.empty())
                        start["trigger"] = source;
                    if (auto bus = SessionManager::instance().event_bus(target_chat))
                        bus->push(start);
                }
                if (!definition_applies(target_chat, definition_id)) {
                    if (g_serve_mode) {
                        auto bus = SessionManager::instance().event_bus(target_chat);
                        bus->push({{"type", "hook_end"}, {"hook", hook_name}, {"discarded", true}});
                    }
                    return;
                }
                auto history = load_live_chat_snapshot(target_chat);
                json messages = std::move(history.messages);
                // Recheck after the parent lock: a foreground turn may have
                // consumed this exact completion while the hook waited.
                if (subagent_completion_observed(messages, source, content)) {
                    if (g_serve_mode) {
                        auto bus = SessionManager::instance().event_bus(target_chat);
                        bus->push({{"type", "hook_end"}, {"hook", hook_name}, {"discarded", true}, {"handled", true}});
                    }
                    return;
                }
                // A background terminal's exit is told once: discard this turn
                // when a running turn or a terminal read already reported it.
                json notice_message;
                if (queued_message) {
                    // A queued message is the user's own turn. A steered one no
                    // running turn took (it ended first) is simply the next turn.
                    json message = {{"role", "user"}, {"content", content}, {"created_at_ms", message_timestamp_ms()}};
                    if (g_serve_mode)
                        if (auto bus = SessionManager::instance().event_bus(target_chat))
                            bus->push({{"type", "queued_turn_start"}, {"message", message}});
                    messages.push_back(std::move(message));
                } else if (notice_source) {
                    auto notice = claim_session_notice(source);
                    if (!notice)
                        return;
                    (*notice)["created_at_ms"] = message_timestamp_ms();
                    notice_message = *notice;
                    if (g_serve_mode) {
                        auto bus = SessionManager::instance().event_bus(target_chat);
                        bus->push({{"type", "notice"}, {"message", *notice}});
                    }
                    messages.push_back(std::move(*notice));
                } else {
                    messages.push_back({{"role", "event"},
                                        {"hook", hook_name},
                                        {"source", source},
                                        {"content", content},
                                        {"created_at_ms", message_timestamp_ms()}});
                }
                // A chat open in the TUI runs the event as its own turn, like a
                // typed message: streamed, with approvals and the user's input.
                if (!queued_message && offer_foreground_event(target_chat, messages.back()))
                    return;
                if (is_transient_chat(target_chat)) {
                    std::string named_chat;
                    while (true) {
                        named_chat = derive_chat_name(messages);
                        try {
                            history.revision = nebula::runtime::publish_transient_session(target_chat, named_chat, messages);
                            break;
                        } catch (const ChatHistoryConflict&) {
                        }
                    }
                    follow_chat_rename(target_chat, named_chat);
                    alias_hook_chat(target_chat, named_chat, ticket.state);
                    target_chat = named_chat;
                    cguard.unlock();
                    cguard = ChatLock(chat_mutex(target_chat), stopped, target_chat);
                    if (!cguard.owns_lock())
                        return;
                    // A peer turn may have run after initial publication and
                    // before this lease was acquired. Use its completed history.
                    history = load_live_chat_snapshot(target_chat);
                    messages = history.messages;
                }
                Session session = RunService::acquire_session(target_chat);
                auto run_cancel = std::make_shared<std::atomic<bool>>(false);
                RunService run(target_chat, source.empty() ? "hook" : source,
                               queued_message      ? "Queued message"
                               : notice_source     ? (source.rfind("terminal:", 0) == 0 ? "Terminal finished" : "Subagent finished")
                               : hook_name.empty() ? "Hook event"
                                                   : hook_name,
                               "", run_cancel);
                run.adopt_lock(std::move(cguard));
                run.expect_history_revision(std::move(history.revision), std::move(history.cursor));

                auto bus = SessionManager::instance().event_bus(target_chat);
                const bool serving = g_serve_mode && !g_stop;
                RunCallbacks callbacks;
                if (serving) {
                    bus->push({{"type", "hook_running"}, {"hook", hook_name}});
                    callbacks = start_live_turn(bus, run.id(), messages.size());
                } else {
                    // Notices render as a notice line and an ordinary reply, not a hook.
                    observer = observe_background_run(
                        {target_chat, notice_source ? "notice" : "hook", hook_name, notice_source ? notice_message.dump() : content,
                         std::shared_ptr<const std::atomic<bool>>(ticket.state, &ticket.state->retired), nullptr});
                    callbacks = make_live_run_callbacks(bus, observer.on_event);
                }
                try {
                    TurnRequest request = run.prepare(messages, session, run_cancel.get(), std::move(callbacks));
                    if (!serving)
                        bus->push({{"type", "live_run_start"}, {"run_id", run.id()}, {"history_size", messages.size()}});
                    outcome = run.execute(std::move(request));
                    should_flush = !serving && !g_stop;
                    // Never flush the settings snapshot captured before provider/tool work.
                    if (!g_stop)
                        run.save(messages);
                } catch (const std::exception& error) {
                    if (serving) {
                        end_live_turn(*bus, run.id(), {TurnStatus::Failed, "runtime_exception", error.what()});
                        bus->push({{"type", "hook_end"}, {"hook", hook_name}});
                        bus->complete_turn();
                    }
                    throw;
                }
                if (g_stop || run_cancel->load())
                    outcome.status = TurnStatus::Cancelled;
                end_live_turn(*bus, run.id(), outcome);
                if (serving)
                    bus->push({{"type", "hook_end"}, {"hook", hook_name}});
                bus->complete_turn();
                nebula::runtime::note_reply(chat_name, outcome);
                run.finish(outcome);
                turn_gate.release();

                if (should_flush) {
                    HookCompletionGate completion_gate(ticket);
                    if (!g_stop)
                        if (observer.on_complete)
                            observer.on_complete();
                }
            });
        } // for each target
    } // while !g_stop
    nebula::runtime::stop_hook_sources();
}
