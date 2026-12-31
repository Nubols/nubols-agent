#pragma once
#include "config/hooks.hpp"
#include "runtime/execution/process_state.hpp"
#include "util/json.hpp"
#include <atomic>
#include <functional>
#include <string>
#include <vector>

// Push a hook-triggered turn onto the async work queue.
// hook_name: name of the hook definition (may be "" for unnamed hooks).
// fire_default: if true, also fire in the default session regardless of claims.
// The chats a hook fires in: those whose agent lists it, plus the default
// chat (the TUI's open chat) for default hooks unless its agent's explicit
// hooks: list leaves the hook out.
std::vector<std::string> hook_targets(const std::string& hook_name, bool fire_default, const std::string& definition_id = "");
bool push_work(const std::string& hook_name, bool fire_default, const std::string& prompt, const std::string& source = "",
               const std::string& definition_id = "");

// Push an internal event to one specific session. It uses the same worker,
// per-chat ordering, and rendering behavior as hooks, but bypasses hook-name
// routing. Useful for system events such as subagent completion.
bool push_session_event(const std::string& chat_name, const std::string& prompt, const std::string& source = "");

// The user's messages sent while a chat is busy (server mode) wait in the same
// per-chat order as hooks, and run as their own turns. Returns the queue id.
std::string enqueue_user_message(const std::string& chat_name, const std::string& text);
// Takes back a queued message of the user's (never a hook).
bool remove_queued_message(const std::string& chat_name, const std::string& id);
// Runs a queued message of the user's next, ahead of earlier hooks, as an
// interruption; the caller stops the running turn.
bool steer_queued_message(const std::string& chat_name, const std::string& id);
// What waits for a chat, in order: [{id, kind: "message"|"hook", label, content, steer}].
nebula::Json queued_work(const std::string& chat_name);

// Worker thread entry: pops WorkItems and runs agent turns per-session.
// Runs until g_stop is set and the queue is drained.
void hook_worker_run();

// Runs a hook in this session, whichever hooks it has chosen.
bool push_chat_hook(const std::string& chat_name, const std::string& hook_name, const std::string& prompt, const std::string& source);
// Takes a hook for a session that another runtime runs; false when this one does.
using HookForwarder =
    std::function<bool(const std::string& chat, const std::string& hook, const std::string& source, const std::string& content)>;
void set_hook_forwarder(HookForwarder forwarder);

// Wake the worker so it can notice g_stop and exit cleanly.
void hook_worker_notify();

// In serve mode the default session falls back to the fixed name "default"
// instead of the TUI active chat.
void set_serve_mode(bool serve);
// Hooks for "the open chat" go to the chat a frontend last focused, not to
// "default", in serve mode too (a runtime that terminals share).
void set_hooks_follow_focus(bool follow);
