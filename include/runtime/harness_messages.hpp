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

// Sent once when a run has used 80% of a budget ("time", "token", "cost", "request").
inline std::string run_limit_note(const std::string& budget) {
    return "This run has used most of its " + budget +
           " budget and will pause soon. Finish the current step, commit or save your work, and report what is "
           "done and what remains.";
}

// The model-visible text of a user message that carries a harness note.
inline std::string with_harness_note(const std::string& note, const std::string& content) {
    if (note.empty())
        return content;
    return "<system-reminder>\n" + note + "\n</system-reminder>\n\n" + content;
}
} // namespace nebula::harness
