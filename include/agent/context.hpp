#pragma once

#include "agent/runner.hpp"
#include "util/json.hpp"
#include <functional>
using json = nebula::Json;

// Rough character count across all message fields (content, args, results).
// Used as a proxy for token count (~4 chars/token for English text).
size_t estimate_chars(const json& messages);

// Build a model-facing copy without applying session compaction. Passive
// workspace events are projected and redundant identical file reads are
// replaced with compact receipts. The persisted transcript is never changed.
json project_messages_for_model(const json& messages);

// Build the model-facing transcript for a session. If the session has compact
// state, the selected original span is replaced by a summary message while the
// full chat.json transcript remains untouched.
json effective_messages_for_session(const std::string& chat_name, const json& messages);

// Manually compact a chat transcript into session memory using the same AI path
// as auto-summarize. Returns false when compaction fails or is unnecessary.
bool compact_session_context(const std::string& chat_name, const std::string& extra_context, const json& messages,
                             const ProviderSourceFactory& factory = {}, std::atomic<bool>* stop = nullptr);

// Runs the same AI compaction path used by /compact when the effective context
// reaches the reserved input threshold and auto_summarize is enabled.
bool auto_compact_if_needed(const std::string& chat_name, const json& messages, const std::function<void()>& on_start = {},
                            const ProviderSourceFactory& factory = {}, std::atomic<bool>* stop = nullptr);

// Machine-readable context data for HTTP clients; terminal rendering stays separate.
json context_snapshot(const std::string& chat_name, const json& messages);

size_t estimate_request_tokens(const json& messages, const std::string& system, const json& tools);
int input_context_limit(const std::string& chat_name);

int context_output_limit(const std::string& chat_name);
// The model's context window, the auto-compaction threshold and whether it is
// on: {"window", "auto_compact", "auto_compact_enabled"}.
json context_window_status(const std::string& chat_name);
