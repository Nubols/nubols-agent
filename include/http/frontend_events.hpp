#pragma once

#include "runtime/execution/event_channel.hpp"

#include <memory>
#include <string>

// What a frontend that shows one chat at a time, such as the terminal, follows
// besides that chat's own events: every run, notices and hooks for the open
// chat, work in the background and diagnostics.
namespace nebula::http {

// For a runtime started by its frontend: keeps diagnostics for it until it
// connects. `terminal_hint` is added to what agents are told about terminals.
void install_frontend_events(const std::string& terminal_hint);
// Several frontends can follow one runtime, each named by its `client`; a
// client connecting again replaces its earlier connection. Events for the
// chat a frontend shows reach it instead of starting a background turn. A
// frontend with no client name shows the runtime's open chat (active_chat).
std::shared_ptr<EventChannel> connect_frontend(const std::string& client = {});
// The chat a named client shows.
void focus_frontend(const std::string& client, const std::string& chat);
void disconnect_frontend(const std::shared_ptr<EventChannel>& channel);
void close_frontend_events();

} // namespace nebula::http
