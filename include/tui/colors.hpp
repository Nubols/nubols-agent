#pragma once
#include "platform/terminal.hpp"
#include <cstdlib>

namespace tui {

// Returns true when ANSI escape codes should be emitted.
inline bool color_ok() {
    static const bool v = nebula::platform::is_stdout_tty() && !std::getenv("NO_COLOR");
    return v;
}

// Consistent blue-toned palette.
// kSlate  — infrastructure:  [mcp]  [http]  [inotify]
// kCyan   — event triggers:  [hook] [cron]  [webhook]
// kBlue   — tool calls:      [bash] [read_file] …
// kGray   — secondary text, separators

static constexpr const char* kReset = "\033[0m";
static constexpr const char* kDim = "\033[2m";
static constexpr const char* kBlue = "\033[38;5;75m";       // cornflower blue — banner, tools
static constexpr const char* kCyan = "\033[38;5;116m";      // soft cyan — events
static constexpr const char* kSlate = "\033[38;5;67m";      // muted steel blue — system
static constexpr const char* kGray = "\033[38;5;244m";      // medium gray — secondary
static constexpr const char* kLightGray = "\033[38;5;250m"; // soft light gray — queued prompt text, subtle emphasis
static constexpr const char* kPrompt = "\033[39m";          // terminal foreground, matching the normal composer
static constexpr const char* kUser = "\033[38;5;153m";      // pale blue — user messages
static constexpr const char* kWarn = "\033[38;5;214m";      // warm orange — input needed
static constexpr const char* kBeige = "\033[38;5;229m";     // soft beige — selected metadata
static constexpr const char* kStop = "\033[38;5;203m";      // muted coral — paused/stopped
static constexpr const char* kError = "\033[38;5;217m";     // pastel red — error messages
static constexpr const char* kWhite = "\033[97m";           // primary tool arguments
static constexpr const char* kRed = "\033[31m";             // removed diff lines
static constexpr const char* kGreen = "\033[32m";           // added diff lines

// Semantic renderer roles. Keep palette choices here rather than in adapters.
static constexpr const char* kHeading = "\033[38;5;117m"; // light sky
static constexpr const char* kSelection = kHeading;       // selected rows/arrows
static constexpr const char* kPermission = kHeading;
static constexpr const char* kInlineCode = "\033[22m\033[38;5;110m"; // muted sky
static constexpr const char* kHeadingCode = "\033[36m";              // original cyan within titles
static constexpr const char* kLineNumber = kGray;
static constexpr const char* kListMarker = kSlate;
static constexpr const char* kQuote = kBeige;
static constexpr const char* kTableHeader = kInlineCode;
static constexpr const char* kSuccess = "\033[38;5;114m";       // soft green — success / ON
static constexpr const char* kOff = "\033[38;5;167m";           // muted red — OFF
static constexpr const char* kCompactMarker = "\033[38;5;180m"; // soft yellow — threshold
static constexpr const char* kSurface = "\033[48;5;235m";       // subtle alternating rows
static constexpr const char* kEmptyFill = "\033[48;5;236m";     // visible empty chart cells
static constexpr const char* kSelectionBg = "\033[48;5;24m";    // deep blue
static constexpr const char* kContextFill = "\033[48;5;24m\033[38;5;153m";

// Helpers so callers can write c(kBlue) instead of branching on color_ok() every time.
inline const char* c(const char* code) {
    return color_ok() ? code : "";
}

} // namespace tui
