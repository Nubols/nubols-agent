#pragma once

#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace tui {

// Renders an interactive list picker in the terminal.
// Returns the selected index, or -1 if cancelled (Ctrl+C / Escape).
// Falls back to a plain numbered prompt when stdout is not a TTY.
// Numbered pickers also accept 1–9 to choose immediately.
// If print_selection is true, prints "prompt  chosen" in dim gray after selection.
int select(const std::string& prompt, const std::vector<std::string>& options, bool print_selection = false, bool numbered = false,
           const std::function<bool()>& cancelled = {});

struct LiveSelectResult {
    int index = -1;
    char action = 0; // '\n' = enter, 'x' = cancel run, 's' = pause hooks, 0 = cancelled
};

struct LiveSelectRow {
    std::string prefix;
    std::string title;
    std::string marker;
    std::string marker_color;
    std::string suffix;
    std::string title_color;
    std::string chip;
    std::string meta;
    std::string status;
    std::string status_color;
    bool bold = false;
    bool selectable = true;
    int meta_indent = 2;
    std::string meta_prefix;
};

// Pass action to accept D/d in addition to Enter. It receives the selected key.
// With print_selection, the chosen row is printed after a gray label: summary
// when given (for example "Security"), else the prompt's first line.
int select_rows(const std::string& prompt, const std::vector<LiveSelectRow>& rows, bool print_selection = false,
                const std::function<bool()>& cancelled = {}, char* action = nullptr, const std::string& summary = {},
                const std::string& hints = {}, const std::function<std::string(int)>& footer_fn = {});

// Returns indices of rows whose title, suffix or meta contain every
// whitespace-separated term of query, ignoring ASCII case.
std::vector<int> filter_rows(const std::vector<LiveSelectRow>& rows, const std::string& query);

// A live selector keeps global row indices while rendering only this window.
// Exposed so the scrolling behavior can be tested without a terminal.
struct LiveSelectViewport {
    int begin = 0;
    int end = 0;
    bool hidden_above = false;
    bool hidden_below = false;
};

LiveSelectViewport calculate_live_select_viewport(int row_count, int selected, int visible_capacity, int previous_begin = 0);

// Searchable live pickers filter rows as the user types; actions then use
// Ctrl+X, Ctrl+S, Ctrl+D and Ctrl+Q instead of letters, and Esc clears the
// query before cancelling.
using LiveSummary = std::vector<std::pair<std::string, std::string>>; // text, color
struct LiveSelectSearch {
    bool enabled = false;
    std::string initial_query;
    // Replaces filter_rows, e.g. to search chat transcripts.
    std::function<std::vector<int>(const std::vector<LiveSelectRow>&, const std::string&)> matcher;
    // Optional high-contrast line between the prompt and the search field.
    std::function<LiveSummary()> summary = {};
    // Optional quiet keybind bar shown at the bottom (after any footer).
    std::string hints;
    // Optional contextual footer for the currently highlighted row index.
    std::function<std::string(int)> footer_fn = {};
    // Optional cap on visible list slots (0 = fill available terminal height).
    int max_slots = 0;
    // Optional dynamic title provider (re-evaluated on actions / refreshes).
    std::function<std::string()> prompt_fn = {};
};

LiveSelectResult live_select_rows(const std::string& prompt, const std::function<std::vector<LiveSelectRow>()>& rows_fn,
                                  int refresh_ms = 120, int initial_selected = 0, bool toggle_scope = false,
                                  const std::function<std::string()>& on_scope = {},
                                  // Handled actions ('x' Stop, 's' hooks, 'd' default) update rows in
                                  // place without dismissing the picker.
                                  const std::function<void(int, char)>& on_action = {}, const LiveSelectSearch& search = {});

struct SettingRow {
    std::string label;
    bool enabled = false;
    bool numeric = false;
    bool show_value = true;
    long long value = 0;
    long long minimum = 0;
    std::optional<long long> maximum;
    long long step = 1;
    std::string unit = "tokens";
    std::vector<std::string> choices = {};
};

// Enter or Space toggles; Left/Right adjusts enabled numeric/choice rows.
// Esc applies, Ctrl+C restores the original rows.
std::vector<SettingRow> settings_select(const std::string& prompt, const std::vector<SettingRow>& settings,
                                        const std::function<std::string(const std::vector<SettingRow>&, int)>& footer_fn = {},
                                        const std::string& hints = {});

// Renders an interactive multi-select list. Enter or Space toggles the current row.
// Esc applies changes; Ctrl+C preserves the original state.
std::vector<bool> multi_select(const std::string& prompt, const std::vector<std::string>& options, const std::vector<bool>& selected,
                               const std::vector<std::string>& descriptions = {}, const std::string& hints = {});

struct EffortSliderResult {
    int index = -1;
    bool set_default = false;
};

// Interactive horizontal effort slider ("Faster ... Smarter", ◂ ───▲─── ▸).
// Left/Right moves, Enter selects for chat, Ctrl+D sets runtime default, Esc cancels.
EffortSliderResult effort_slider_select(const std::string& title, const std::vector<std::string>& labels,
                                        const std::vector<std::string>& descriptions, int current_index, int default_index,
                                        const std::string& hints = "←/→ adjust · Enter select · Ctrl+D set default · Esc to exit");

enum class BrowserAuthPoll { Pending, Done, Failed };
enum class BrowserAuthStatus { Done, Cancelled, TimedOut, Failed };

struct BrowserAuthOptions {
    std::string title;       // e.g. "ChatGPT sign-in"
    std::string url;         // full authorization URL (always printed for headless/fallback)
    std::string code;        // optional device code (e.g. "ABCD-1234")
    std::string wait_label = "Waiting for sign-in";
    int poll_interval_ms = 250;
    int timeout_seconds = 300;
};

// Standard TUI component for browser-based auth flows: prints title, URL (and
// optional device code), shows an animated spinner with "Esc to cancel", and
// polls `poll_fn` until Done/Failed, Esc/Ctrl+C, or timeout.
BrowserAuthStatus wait_for_browser_auth(const BrowserAuthOptions& options, const std::function<BrowserAuthPoll()>& poll_fn);

} // namespace tui
