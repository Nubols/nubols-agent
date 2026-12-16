#pragma once

#include "runtime/execution/event_channel.hpp"

#include <memory>

// What a frontend that shows one chat at a time, such as the terminal, follows
// besides that chat's own events: every run, notices and hooks for the open
// chat, work in the background and diagnostics.
namespace nebula::http {

// For a runtime started by its frontend: keeps diagnostics for it until it
// connects. `terminal_hint` is added to what agents are told about terminals.
void install_frontend_events(const std::string& terminal_hint);
// The newest connection replaces an earlier one. Events for the open chat
// (active_chat) reach it instead of starting a background turn.
std::shared_ptr<EventChannel> connect_frontend();
void disconnect_frontend(const std::shared_ptr<EventChannel>& channel);
void close_frontend_events();

} // namespace nebula::http
