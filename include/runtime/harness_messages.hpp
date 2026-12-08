#pragma once

// Every note the harness itself adds to a conversation lives here, so the
// texts can be reviewed together. docs/architecture/0003-harness-messages.md
// lists when each one is sent.
//
// A note that accompanies the user's own message is stored in that message's
// "harness" field, never mixed into "content": transcripts show only what the
// user wrote, and the model receives the note as a <system-reminder> block
// (see with_harness_note).

#include <string>

namespace nebula::harness {

// A message the user sent while a turn was running, delivered into that turn
// before its next model request. Nothing was stopped.
inline std::string steering_note() {
    return "The user sent this message while you were working; nothing was stopped. To deliver it, your answer in "
           "progress may have been cut short, and a command still running was moved to a background terminal. "
           "Answer or act on it, then continue the earlier work. Change course only if the message asks you to "
           "stop, replaces the earlier request, or makes it unnecessary.";
}

// Prefix for automatic notices: a background terminal or subagent finished.
inline std::string automatic_notice_prefix() {
    return "Automatic notice from Nubols, not from the user.";
}

// Header for a hook or external event that is recorded without starting a turn.
inline std::string passive_event_header() {
    return "A passive state event was recorded. It did not trigger an agent turn.";
}

// Header for a hook or external event that started this turn.
inline std::string triggered_event_header() {
    return "An external event triggered this message.";
}

// Stored with the user message that starts a run with limits, so the model can
// plan the run around them from its first step. `limits` lists them, such as
// "30 minutes and 500,000 tokens".
inline std::string run_limits_note(const std::string& limits) {
    return "This run has limits: " + limits +
           ". When one is reached the run pauses: its work so far is kept, and the user can continue it. Plan the "
           "work to fit; there is no need to wrap up early while the limits are far off.";
}

// Sent once, not stored, when a run has used 80% of a limit. `usage` says how
// much, such as "24 of its 30 minutes".
inline std::string run_limit_note(const std::string& usage) {
    return "This run has used " + usage +
           " and will pause at the limit. Its work is kept and the user can continue it. Finish or save the "
           "current step so the pause loses nothing, then say what is done and what remains.";
}

// Stored after every step that ran tools, as a silent `event: status` message,
// so the model can pace its work. `status` is the line, such as "step 12 |
// context 84,312 tokens (8% of 1,000,000; auto-compact in 715,688) | ...".
inline std::string status_line(const std::string& status) {
    return "[status] " + status;
}

// The model-visible text of a user message that carries a harness note.
inline std::string with_harness_note(const std::string& note, const std::string& content) {
    if (note.empty())
        return content;
    return "<system-reminder>\n" + note + "\n</system-reminder>\n\n" + content;
}
} // namespace nebula::harness
