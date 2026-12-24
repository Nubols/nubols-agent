#pragma once

#include "tui/buffered_output.hpp"
#include "util/json.hpp"

#include <cstddef>
#include <string>
#include <vector>

using json = nebula::Json;

namespace tui {

void buffer_run_event(BufferedRunOutput& output, const json& event);

struct ToolPreview {
    std::vector<std::string> lines;
    bool truncated = false;
};

std::string compact_preview(std::string text, std::size_t max_len = 80);
ToolPreview format_tool_result(const json& result);
std::string format_tool_name(const std::string& name);

void render_event_output(const std::string& text);
void render_user_message(const std::string& text);
void render_assistant_message(const std::string& text);
void render_thinking_message(const std::string& text);
// /config "Hide thinking": saved thinking is not shown either.
void set_thinking_hidden(bool hidden);
// The blank row above the header is left out when one is already there.
void render_event_message(const std::string& hook, const std::string& source, const std::string& text, bool blank_row = true);
// A notice (a background terminal or subagent finished), shown like a hook.
void render_notice_message(const json& message, bool blank_row = true);
// Any event message: the [hook] header and, in gray, what it told the agent.
void render_event(const json& message, bool blank_row = true);
// False when this session notice was already shown live in this process.
bool first_live_notice(const json& message);
void render_tool_call_pending(const std::string& name, const json& args, const std::string& status = "");
void render_tool_call_result(const std::string& name, const json& args, const json& result, bool clear_line = false,
                             const std::string& approval_context = "", bool edit_previewed = false);
// Live completion follows an already printed header; streamed output is not repeated.
void render_tool_result_body(const std::string& name, const json& args, const json& result, bool streamed = false,
                             bool edit_previewed = false);
void render_tool_approval_context(const std::string& prompt, const std::string& name, const json& args);
std::string format_approval_prompt(const std::string& prompt);
std::size_t recent_messages_start(const json& messages, std::size_t conversation_messages = 5);
void render_recent_messages(const json& messages, std::size_t count = 5, bool full_users = false);
void render_message_slice(const json& messages, std::size_t start, std::size_t end, bool full_users = false);

} // namespace tui
