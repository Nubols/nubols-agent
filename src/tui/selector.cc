#include "tui/selector.hpp"
#include "linenoise.h"
#include "platform/terminal.hpp"
#include "tui/colors.hpp"
#include "tui/display_lock.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <iostream>
#include <limits>
#include <optional>
#include <sstream>
#include <thread>
#include <tuple>

namespace tui {

static constexpr const char* kHideCursor = "\033[?25l";
static constexpr const char* kShowCursor = "\033[?25h";
static constexpr const char* kDisableWrap = "\033[?7l";
static constexpr const char* kEnableWrap = "\033[?7h";
static constexpr const char* kBold = "\033[1m";
static constexpr const char* kWhiteText = "\033[97m";

// ---- RAII terminal guard ----

struct RawMode {
    std::optional<nebula::platform::RawModeGuard> guard;

    bool enter() {
        guard.emplace(nebula::platform::RawModeKind::Menu);
        if (!guard->active()) {
            guard.reset();
            return false;
        }
        return true;
    }

    ~RawMode() {
        if (!guard)
            return;
        guard->restore();
        std::cout << kEnableWrap << kShowCursor << std::flush;
    }
};

// ---- Rendering ----

static void clear_selector(int erase_lines) {
    if (erase_lines > 0)
        std::cout << "\033[" << erase_lines << "A\033[J";
}

static std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(line);
    }
    if (lines.empty() || (!text.empty() && text.back() == '\n'))
        lines.push_back("");
    return lines;
}

static int terminal_cols() {
    return nebula::platform::terminal_size().cols;
}

static int terminal_rows() {
    return nebula::platform::terminal_size().rows;
}

static int visual_width(const std::string& text) {
    std::string clean = text;
    for (char& byte : clean)
        if (static_cast<unsigned char>(byte) < 32 || byte == 127)
            byte = ' ';
    return static_cast<int>(linenoiseDisplayWidth(clean.data(), clean.size()));
}

static std::string prompt_summary(const std::string& prompt) {
    auto lines = split_lines(prompt);
    return lines.empty() ? prompt : lines.front();
}

static std::string prefix_with_width(const std::string& text, int max_width) {
    if (max_width <= 0)
        return "";
    std::string result;
    int width = 0;
    for (size_t i = 0; i < text.size();) {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        size_t length = 1;
        if ((lead & 0xE0) == 0xC0)
            length = 2;
        else if ((lead & 0xF0) == 0xE0)
            length = 3;
        else if ((lead & 0xF8) == 0xF0)
            length = 4;
        length = std::min(length, text.size() - i);
        std::string character = text.substr(i, length);
        if (lead < 32 || lead == 127)
            character = " ";
        const int character_width = visual_width(character);
        if (width + character_width > max_width)
            break;
        result += character;
        i += length;
        width += character_width;
    }
    return result;
}

static std::string truncate_to_width(const std::string& text, int max_width) {
    max_width = std::max(max_width, 1);
    if (visual_width(text) <= max_width)
        return prefix_with_width(text, max_width);
    if (max_width == 1)
        return "…";
    return prefix_with_width(text, max_width - 1) + "…";
}

struct StyledTextSegment {
    std::string text;
    std::string color;
    bool bold = false;
};

static std::vector<StyledTextSegment> live_row_segments(const LiveSelectRow& row, bool active, int max_width = 0) {
    if (!row.selectable)
        return {{row.title, row.title_color.empty() ? c(kWhiteText) : row.title_color}};
    std::vector<StyledTextSegment> segments;
    segments.push_back({active ? "❯ " : "  ", active ? c(kSelection) : c(kGray)});
    if (!row.prefix.empty())
        segments.push_back({row.prefix, active ? c(kSelection) : c(kGray)});

    std::string title_color = active ? c(kSelection) : c(kWhiteText);
    if (!active && !row.title_color.empty())
        title_color = row.title_color;
    const size_t title_index = segments.size();
    segments.push_back({row.title, std::move(title_color), row.bold});

    if (!row.marker.empty()) {
        std::string marker_color = row.marker_color.empty() ? c(kCyan) : row.marker_color;
        segments.push_back({" " + row.marker, std::move(marker_color)});
    }
    if (!row.suffix.empty())
        segments.push_back({row.suffix, c(kGray)});
    if (active && !row.chip.empty())
        segments.push_back({"  " + row.chip, c(kWarn)});
    if (!row.status.empty()) {
        std::string status_color = row.status_color.empty() ? c(kGray) : row.status_color;
        segments.push_back({"  " + row.status, std::move(status_color)});
    }
    if (!row.meta.empty()) {
        std::string meta = "  ";
        meta += row.meta_prefix.empty() ? std::string(std::max(0, row.meta_indent), ' ') + "└ " : row.meta_prefix + "└ ";
        meta += row.meta;
        segments.push_back({std::move(meta), c(kGray)});
    }
    if (max_width > 0) {
        int total_width = 0;
        for (const auto& segment : segments)
            total_width += visual_width(segment.text);
        if (total_width > max_width) {
            const int other_width = total_width - visual_width(segments[title_index].text);
            const int title_budget = max_width - other_width;
            if (title_budget >= 4)
                segments[title_index].text = truncate_to_width(segments[title_index].text, title_budget);
        }
    }
    return segments;
}

static void render_styled_line(const std::vector<StyledTextSegment>& segments, int max_width, std::ostream& out = std::cout) {
    int total_width = 0;
    for (const auto& segment : segments)
        total_width += visual_width(segment.text);

    const bool truncated = total_width > max_width;
    int remaining = std::max(max_width - (truncated ? 1 : 0), 0);
    for (const auto& segment : segments) {
        if (remaining <= 0)
            break;
        std::string visible = prefix_with_width(segment.text, remaining);
        if (visible.empty())
            continue;
        out << segment.color;
        if (segment.bold)
            out << kBold;
        out << visible << c(kReset);
        remaining -= visual_width(visible);
    }
    if (truncated)
        out << c(kGray) << "…" << c(kReset);
}

LiveSelectViewport calculate_live_select_viewport(int row_count, int selected, int visible_capacity, int previous_begin) {
    LiveSelectViewport viewport;
    if (row_count <= 0)
        return viewport;

    visible_capacity = std::max(visible_capacity, 1);
    selected = std::clamp(selected, 0, row_count - 1);
    const int max_begin = std::max(0, row_count - visible_capacity);
    int begin = std::clamp(previous_begin, 0, max_begin);
    if (selected < begin)
        begin = selected;
    else if (selected >= begin + visible_capacity)
        begin = selected - visible_capacity + 1;
    begin = std::clamp(begin, 0, max_begin);

    viewport.begin = begin;
    viewport.end = std::min(row_count, begin + visible_capacity);
    viewport.hidden_above = begin > 0;
    viewport.hidden_below = viewport.end < row_count;
    return viewport;
}

struct LiveRenderFrame {
    LiveSelectViewport viewport;
    int lines = 0;
};

static std::vector<std::string> wrap_footer_text(const std::string& text, int cols) {
    std::vector<std::string> out;
    if (text.empty())
        return out;
    std::istringstream words(text);
    std::string word, line;
    const int limit = std::max(10, cols - 2);
    while (words >> word) {
        if (!line.empty() && visual_width(line + " " + word) > limit) {
            out.push_back("  " + line);
            line.clear();
        }
        if (!line.empty())
            line += ' ';
        line += word;
    }
    if (!line.empty())
        out.push_back("  " + line);
    return out;
}

static std::vector<StyledTextSegment> prompt_title_segments(const std::string& line) {
    const std::string sep = " · ";
    const auto dot = line.find(sep);
    if (dot == std::string::npos)
        return {{line, c(kGray)}};
    std::vector<StyledTextSegment> segs;
    const std::string left = line.substr(0, dot);
    const std::string right = line.substr(dot + sep.size());
    if (left.rfind("Sessions ", 0) == 0 || left.rfind("Continue ", 0) == 0) {
        segs.push_back({left.substr(0, 9), c(kGray)});
        segs.push_back({left.substr(9), c(kWhite)});
    } else {
        segs.push_back({left, c(kGray)});
    }
    if (right.rfind("Runtime ", 0) == 0) {
        segs.push_back({" · Runtime ", c(kGray)});
        const std::string rest = right.substr(8);
        const auto paren = rest.find(" (");
        if (paren != std::string::npos) {
            segs.push_back({rest.substr(0, paren), c(kWhite)});
            segs.push_back({rest.substr(paren), c(kGray)});
        } else {
            segs.push_back({rest, c(kWhite)});
        }
    } else {
        segs.push_back({sep, c(kGray)});
        segs.push_back({right, c(kWhite)});
    }
    return segs;
}

static LiveRenderFrame render_live_rows(const std::string& prompt, const std::vector<LiveSelectRow>& rows, int selected,
                                        int erase_lines, int previous_begin, const LiveSummary& summary = {},
                                        const std::string& footer_text = {}, const std::string& hints = {}, int max_slots = 0) {
    const int cols = std::max(terminal_cols() - 1, 1);
    const int widget_budget = std::max(terminal_rows() - 1, 1);
    auto prompt_lines = split_lines(prompt);
    // Keep the search field visible when the terminal is short.
    const bool show_summary = !summary.empty() && !prompt_lines.empty() && widget_budget >= 9;
    if (show_summary)
        prompt_lines.insert(prompt_lines.begin() + 1, std::string{});
    const int prompt_rows = widget_budget >= 2 ? std::min(static_cast<int>(prompt_lines.size()), std::max(1, widget_budget / 3)) : 0;

    auto footer_lines = wrap_footer_text(footer_text, cols);
    const bool show_hints = !hints.empty() && widget_budget >= prompt_rows + 3;
    const int hints_rows = show_hints ? 2 : 0; // blank line + hint line
    const int max_footer = std::max(0, widget_budget - prompt_rows - hints_rows - 2);
    if (static_cast<int>(footer_lines.size()) + 1 > max_footer)
        footer_lines.resize(max_footer > 1 ? static_cast<size_t>(max_footer - 1) : 0);
    const int footer_rows = footer_lines.empty() ? 0 : static_cast<int>(footer_lines.size()) + 1;

    const int count = static_cast<int>(rows.size());
    const int available = std::max(widget_budget - prompt_rows - footer_rows - hints_rows, 1);
    const int slot_cap = max_slots > 0 ? std::min(max_slots, available) : available;
    const int slots = std::min(count, slot_cap);

    LiveRenderFrame frame;
    if (count > 0) {
        if (count <= slots) {
            frame.viewport.begin = 0;
            frame.viewport.end = count;
        } else {
            int begin = std::clamp(previous_begin, 0, count - 1);
            const int clamped_sel = std::clamp(selected, 0, count - 1);
            if (clamped_sel < begin)
                begin = clamped_sel;
            if (begin == 1)
                begin = 0;
            auto end_for = [&](int b) {
                int cap = slots - (b > 0 ? 1 : 0);
                if (b + cap < count)
                    cap = std::max(1, cap - 1);
                return std::min(count, b + cap);
            };
            int end = end_for(begin);
            while (clamped_sel >= end && begin + 1 < count) {
                begin = (begin == 0) ? 2 : begin + 1;
                end = end_for(begin);
            }
            if (count - end == 1 && begin > 0) {
                end = count;
                begin = std::max(0, end - (slots - 1));
                if (begin == 1)
                    begin = 0;
            }
            frame.viewport.begin = begin;
            frame.viewport.end = end;
            frame.viewport.hidden_above = begin > 0;
            frame.viewport.hidden_below = end < count;
        }
    }

    std::ostringstream out;
    if (erase_lines > 0)
        out << "\033[" << erase_lines << "A";
    for (int i = 0; i < prompt_rows; ++i) {
        out << "\033[2K\r";
        if (show_summary && i == 1) {
            std::vector<StyledTextSegment> segments;
            for (const auto& [text, color] : summary)
                segments.push_back({text, color});
            render_styled_line(segments, cols, out);
        } else if (i == 0) {
            render_styled_line(prompt_title_segments(prompt_lines[i]), cols, out);
        } else
            out << c(kGray) << truncate_to_width(prompt_lines[i], cols) << c(kReset);
        out << "\n";
        ++frame.lines;
    }

    if (frame.viewport.hidden_above) {
        out << "\033[2K\r" << c(kGray) << truncate_to_width("  ↑ " + std::to_string(frame.viewport.begin) + " more", cols) << c(kReset)
            << "\n";
        ++frame.lines;
    }

    for (int i = frame.viewport.begin; i < frame.viewport.end; ++i) {
        const bool active = i == selected;
        const auto& row = rows[static_cast<size_t>(i)];
        out << "\033[2K\r";
        render_styled_line(live_row_segments(row, active, cols), cols, out);
        out << "\n";
        ++frame.lines;
    }

    if (frame.viewport.hidden_below) {
        out << "\033[2K\r" << c(kGray) << truncate_to_width("  ↓ " + std::to_string(count - frame.viewport.end) + " more", cols)
            << c(kReset) << "\n";
        ++frame.lines;
    }

    if (!footer_lines.empty()) {
        out << "\033[2K\r\n";
        ++frame.lines;
        for (const auto& line : footer_lines) {
            out << "\033[2K\r" << c(kLightGray) << truncate_to_width(line, cols) << c(kReset) << "\n";
            ++frame.lines;
        }
    }
    if (show_hints) {
        out << "\033[2K\r\n";
        ++frame.lines;
        out << "\033[2K\r" << c(kGray) << truncate_to_width("  " + hints, cols) << c(kReset) << "\n";
        ++frame.lines;
    }

    // Clear only the unused tail, after painting the replacement frame.
    out << "\033[J";
    std::cout << out.str() << std::flush;
    return frame;
}

// ---- Input reading ----

enum class Key { Up, Down, Left, Right, Toggle, Enter, Escape, Cancel, Other };
enum class LiveKey { Up, Down, Left, Right, Enter, Cancel, Stop, Hooks, Scope, Default, Refresh, Other };

static int timed_byte(int /*fd*/, unsigned char& byte, int timeout_ms) {
    char ch = 0;
    const int n = nebula::platform::read_stdin_timeout(&ch, 1, timeout_ms);
    if (n <= 0)
        return -1;
    byte = static_cast<unsigned char>(ch);
    return 1;
}
struct CsiParsed {
    unsigned char final_byte = 0;
    int code = 0;
    int mod = 1;
};

// Reads the remainder of a CSI sequence (after ESC '[') up to its final byte
// (0x40..0x7E) so partial parameter bytes never leak into search queries.
static CsiParsed read_csi_sequence(int fd, unsigned char first) {
    CsiParsed parsed;
    std::string params;
    unsigned char ch = first;
    while (true) {
        if (ch >= 0x40 && ch <= 0x7E) {
            parsed.final_byte = ch;
            break;
        }
        if (params.size() < 32)
            params.push_back(static_cast<char>(ch));
        if (timed_byte(fd, ch, 100) != 1)
            break;
    }
    if (parsed.final_byte == 'u' || parsed.final_byte == '~') {
        int part = 0;
        int val = 0;
        bool has = false;
        for (char c : params) {
            if (c >= '0' && c <= '9') {
                val = val * 10 + (c - '0');
                has = true;
            } else if (c == ';' || c == ':') {
                if (part == 0 && has)
                    parsed.code = val;
                else if (part == 1 && has)
                    parsed.mod = val;
                if (c == ';') {
                    ++part;
                    val = 0;
                    has = false;
                } else {
                    break;
                }
            }
        }
        if (part == 0 && has)
            parsed.code = val;
        else if (part == 1 && has)
            parsed.mod = val;
    }
    return parsed;
}

static bool map_csi_to_control_byte(const CsiParsed& csi, unsigned char& out_byte) {
    if (csi.final_byte != 'u')
        return false;
    const int mod_bits = csi.mod > 0 ? (csi.mod - 1) : 0;
    const bool ctrl = (mod_bits & 4) != 0;
    const bool alt = (mod_bits & 2) != 0;
    if (csi.code == 27 && !ctrl && !alt) {
        out_byte = 27;
        return true;
    }
    if (csi.code == 13 && !ctrl && !alt) {
        out_byte = '\r';
        return true;
    }
    if ((csi.code == 127 || csi.code == 8) && !ctrl && !alt) {
        out_byte = 127;
        return true;
    }
    if (ctrl && !alt) {
        const int lower = (csi.code >= 'A' && csi.code <= 'Z') ? (csi.code - 'A' + 'a') : csi.code;
        if (lower >= 'a' && lower <= 'z') {
            out_byte = static_cast<unsigned char>(lower - 'a' + 1);
            return true;
        }
    }
    return false;
}

static Key decode_key_ex(int fd, unsigned char byte, unsigned char* csi_control_byte = nullptr) {
    if (csi_control_byte)
        *csi_control_byte = 0;
    if (byte == '\r' || byte == '\n')
        return Key::Enter;
    if (byte == 3)
        return Key::Cancel;
    if (byte == ' ')
        return Key::Toggle;
    if (byte == 16)
        return Key::Up;
    if (byte == 14)
        return Key::Down;
    if (byte != 27)
        return Key::Other;
    unsigned char prefix, direction;
    if (timed_byte(fd, prefix, 100) != 1)
        return Key::Escape;
    if (prefix != '[' && prefix != 'O')
        return Key::Other;
    if (timed_byte(fd, direction, 100) != 1)
        return Key::Cancel;
    if (prefix == 'O') {
        if (direction == 'A')
            return Key::Up;
        if (direction == 'B')
            return Key::Down;
        if (direction == 'C')
            return Key::Right;
        if (direction == 'D')
            return Key::Left;
        return Key::Other;
    }
    // SGR mouse events (\033[<btn;x;yM): turn wheel up/down (64/65) into menu
    // navigation and consume other mouse coordinates so digits never leak.
    if (direction == '<') {
        int button = 0;
        bool in_button = true;
        unsigned char next;
        while (timed_byte(fd, next, 100) == 1) {
            if (in_button && next >= '0' && next <= '9')
                button = button * 10 + (next - '0');
            else if (next == ';')
                in_button = false;
            if (next == 'M' || next == 'm') {
                if (next == 'M' && button == 64)
                    return Key::Up;
                if (next == 'M' && button == 65)
                    return Key::Down;
                break;
            }
        }
        return Key::Other;
    }
    if (direction == 'M') {
        unsigned char next;
        for (int i = 0; i < 3; ++i)
            if (timed_byte(fd, next, 100) != 1)
                break;
        return Key::Other;
    }
    const CsiParsed csi = read_csi_sequence(fd, direction);
    if (csi.final_byte == 'A')
        return Key::Up;
    if (csi.final_byte == 'B')
        return Key::Down;
    if (csi.final_byte == 'C')
        return Key::Right;
    if (csi.final_byte == 'D')
        return Key::Left;
    unsigned char ctrl_byte = 0;
    if (map_csi_to_control_byte(csi, ctrl_byte)) {
        if (csi_control_byte)
            *csi_control_byte = ctrl_byte;
        if (ctrl_byte == 27)
            return Key::Escape;
        if (ctrl_byte == '\r')
            return Key::Enter;
        if (ctrl_byte == 3)
            return Key::Cancel;
        if (ctrl_byte == 16)
            return Key::Up;
        if (ctrl_byte == 14)
            return Key::Down;
    }
    return Key::Other;
}

static Key decode_key(int fd, unsigned char byte) {
    return decode_key_ex(fd, byte, nullptr);
}
static Key read_picker_key(int fd, int timeout_ms) {
    unsigned char byte;
    const int count = timed_byte(fd, byte, timeout_ms);
    if (count == 0)
        return Key::Cancel;
    if (count != 1)
        return Key::Other;
    return decode_key(fd, byte);
}
static LiveKey read_live_key(int fd, int timeout_ms, int* shortcut = nullptr) {
    unsigned char byte;
    const int count = timed_byte(fd, byte, timeout_ms);
    if (count == 0)
        return LiveKey::Cancel;
    if (count != 1)
        return LiveKey::Refresh;
    if (shortcut && byte >= '1' && byte <= '9') {
        *shortcut = byte - '1';
        return LiveKey::Enter;
    }
    // Ctrl+X/S/D/Q mirror the letter shortcuts so searchable pickers can
    // keep letters for the query. Raw mode disables IXON and ISIG, so Ctrl+S
    // and Ctrl+Q arrive as bytes instead of pausing or resuming output.
    if (byte == 24)
        return LiveKey::Stop;
    if (byte == 19)
        return LiveKey::Hooks;
    if (byte == 4)
        return LiveKey::Default;
    if (byte == 17)
        return LiveKey::Scope;
    if (byte == 'x' || byte == 'X')
        return LiveKey::Stop;
    if (byte == 's' || byte == 'S')
        return LiveKey::Hooks;
    if (byte == 'q' || byte == 'Q')
        return LiveKey::Scope;
    if (byte == 'd' || byte == 'D')
        return LiveKey::Default;
    unsigned char csi_ctrl = 0;
    const Key decoded = decode_key_ex(fd, byte, &csi_ctrl);
    if (csi_ctrl == 24)
        return LiveKey::Stop;
    if (csi_ctrl == 19)
        return LiveKey::Hooks;
    if (csi_ctrl == 4)
        return LiveKey::Default;
    if (csi_ctrl == 17)
        return LiveKey::Scope;
    switch (decoded) {
    case Key::Up:
        return LiveKey::Up;
    case Key::Down:
        return LiveKey::Down;
    case Key::Enter:
        return LiveKey::Enter;
    case Key::Escape:
    case Key::Cancel:
        return LiveKey::Cancel;
    case Key::Left:
        return LiveKey::Left;
    case Key::Right:
        return LiveKey::Right;
    case Key::Toggle:
    case Key::Other:
        return LiveKey::Other;
    }
    return LiveKey::Other;
}

static bool same_rows(const std::vector<LiveSelectRow>& left, const std::vector<LiveSelectRow>& right) {
    auto fields = [](const LiveSelectRow& row) {
        return std::tie(row.prefix, row.title, row.marker, row.marker_color, row.suffix, row.title_color, row.chip, row.meta,
                        row.status, row.status_color, row.bold, row.selectable, row.meta_indent, row.meta_prefix);
    };
    return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin(), [&](const auto& a, const auto& b) {
               return fields(a) == fields(b);
           });
}

// ---- TTY fallback ----

static int plain_select(const std::string& prompt, const std::vector<std::string>& options) {
    std::cout << prompt << "\n";
    for (int i = 0; i < (int)options.size(); i++)
        std::cout << "  " << (i + 1) << ". " << options[i] << "\n";
    std::cout << "Choice [1-" << options.size() << "]: " << std::flush;
    int n = 0;
    std::cin >> n;
    std::cin.ignore();
    return (n >= 1 && n <= (int)options.size()) ? n - 1 : -1;
}

static std::vector<bool> plain_multi_select(const std::string& prompt, const std::vector<std::string>& options,
                                            std::vector<bool> selected) {
    std::cout << prompt << "\n";
    for (int i = 0; i < (int)options.size(); i++)
        std::cout << "  " << (i + 1) << ". " << (selected[i] ? "[×] " : "[ ] ") << options[i] << "\n";
    std::cout << "Toggle numbers separated by spaces, empty to keep: " << std::flush;
    std::string line;
    std::getline(std::cin, line);
    std::istringstream in(line);
    int n = 0;
    while (in >> n)
        if (n >= 1 && n <= (int)options.size())
            selected[static_cast<size_t>(n - 1)] = !selected[static_cast<size_t>(n - 1)];
    return selected;
}

// ---- Public ----

int select(const std::string& prompt, const std::vector<std::string>& options, bool print_selection, bool numbered,
           const std::function<bool()>& cancelled) {
    std::vector<LiveSelectRow> rows;
    for (const auto& option : options) {
        LiveSelectRow row;
        if (numbered)
            row.prefix = std::to_string(rows.size() + 1) + " ";
        row.title = option;
        row.title_color = c(kGray);
        rows.push_back(std::move(row));
    }
    // Numbered approval pickers retain their immediate 1–9 shortcuts.
    return select_rows(prompt, rows, print_selection, cancelled);
}

int select_rows(const std::string& prompt, const std::vector<LiveSelectRow>& rows, bool print_selection,
                const std::function<bool()>& cancelled, char* action, const std::string& summary, const std::string& hints,
                const std::function<std::string(int)>& footer_fn) {
    if (action)
        *action = '\n';
    if (rows.empty())
        return -1;
    std::vector<std::string> options;
    for (const auto& row : rows)
        options.push_back(row.title + row.suffix + (row.status.empty() ? "" : "  " + row.status));
    if (!nebula::platform::is_stdin_tty() || !nebula::platform::is_stdout_tty())
        return plain_select(prompt, options);
    std::lock_guard<std::recursive_mutex> display_guard(display_mutex());
    RawMode term;
    if (!term.enter())
        return plain_select(prompt, options);
    std::cout << kDisableWrap << kHideCursor << std::flush;
    const bool numbered = !rows.front().prefix.empty() && (rows.front().prefix == "1 " || rows.front().prefix == "1. ");
    int selected = 0;
    auto footer_for = [&](int idx) {
        return footer_fn && idx >= 0 && idx < static_cast<int>(rows.size()) ? footer_fn(idx) : std::string{};
    };
    auto rendered = render_live_rows(prompt, rows, selected, 0, 0, {}, footer_for(selected), hints);
    int width = terminal_cols(), height = terminal_rows();
    while (true) {
        if (cancelled && cancelled()) {
            selected = -1;
            break;
        }
        int shortcut = -1;
        const auto key = read_live_key(0, 120, numbered ? &shortcut : nullptr);
        if (key == LiveKey::Enter) {
            if (shortcut >= static_cast<int>(rows.size()))
                continue;
            if (shortcut >= 0)
                selected = shortcut;
            break;
        }
        if (key == LiveKey::Default && action) {
            *action = 'd';
            break;
        }
        if (key == LiveKey::Cancel) {
            selected = -1;
            break;
        }
        const int previous = selected;
        if (key == LiveKey::Up)
            selected = selected ? selected - 1 : static_cast<int>(rows.size()) - 1;
        if (key == LiveKey::Down)
            selected = selected + 1 < static_cast<int>(rows.size()) ? selected + 1 : 0;
        if (selected != previous || width != terminal_cols() || height != terminal_rows()) {
            rendered = render_live_rows(prompt, rows, selected, rendered.lines, rendered.viewport.begin, {}, footer_for(selected), hints);
            width = terminal_cols();
            height = terminal_rows();
        }
    }
    clear_selector(rendered.lines);

    if (print_selection && selected >= 0) {
        const std::string label = summary.empty() ? prompt_summary(prompt) : summary;
        std::cout << c(kGray) << label << "  " << c(kReset);
        // The summary records the choice; a status tag such as [Current] described the list.
        auto chosen = rows[selected];
        chosen.status.clear();
        auto segments = live_row_segments(chosen, false);
        segments.erase(segments.begin());
        render_styled_line(segments, std::max(1, terminal_cols() - visual_width(label) - 2));
        std::cout << c(kReset) << "\n";
    }

    std::cout << std::flush;
    return selected;
}

static std::string ascii_lower(std::string text) {
    for (auto& ch : text)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}

std::vector<int> filter_rows(const std::vector<LiveSelectRow>& rows, const std::string& query) {
    std::vector<std::string> terms;
    std::istringstream words(ascii_lower(query));
    for (std::string term; words >> term;)
        terms.push_back(std::move(term));
    std::vector<int> matches;
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto haystack = ascii_lower(rows[i].title + " " + rows[i].suffix + " " + rows[i].meta);
        if (std::all_of(terms.begin(), terms.end(), [&](const auto& term) {
                return haystack.find(term) != std::string::npos;
            }))
            matches.push_back(static_cast<int>(i));
    }
    return matches;
}

// Searchable pickers keep printable keys for the query; actions use Ctrl.
static LiveKey read_search_key(int fd, int timeout_ms, std::string& query, bool& query_changed) {
    query_changed = false;
    unsigned char byte;
    const int count = timed_byte(fd, byte, timeout_ms);
    if (count == 0)
        return LiveKey::Cancel;
    if (count != 1)
        return LiveKey::Refresh;
    switch (byte) {
    case '\r':
    case '\n':
        return LiveKey::Enter;
    case 3:
        return LiveKey::Cancel;
    case 4:
        return LiveKey::Default;
    case 17:
        return LiveKey::Scope;
    case 19:
        return LiveKey::Hooks;
    case 24:
        return LiveKey::Stop;
    case 8:
    case 127:
        // Drop one UTF-8 character, not one byte.
        while (!query.empty() && (static_cast<unsigned char>(query.back()) & 0xC0) == 0x80)
            query.pop_back();
        if (!query.empty())
            query.pop_back();
        query_changed = true;
        return LiveKey::Other;
    case 21:
        query_changed = !query.empty();
        query.clear();
        return LiveKey::Other;
    default:
        break;
    }
    if (byte == 27 || byte == 14 || byte == 16) {
        unsigned char csi_ctrl = 0;
        const Key decoded = decode_key_ex(fd, byte, &csi_ctrl);
        if (csi_ctrl == 4)
            return LiveKey::Default;
        if (csi_ctrl == 17)
            return LiveKey::Scope;
        if (csi_ctrl == 19)
            return LiveKey::Hooks;
        if (csi_ctrl == 24)
            return LiveKey::Stop;
        if (csi_ctrl == 127 || csi_ctrl == 8) {
            while (!query.empty() && (static_cast<unsigned char>(query.back()) & 0xC0) == 0x80)
                query.pop_back();
            if (!query.empty())
                query.pop_back();
            query_changed = true;
            return LiveKey::Other;
        }
        if (csi_ctrl == 21) {
            query_changed = !query.empty();
            query.clear();
            return LiveKey::Other;
        }
        switch (decoded) {
        case Key::Up:
            return LiveKey::Up;
        case Key::Down:
            return LiveKey::Down;
        case Key::Left:
            return LiveKey::Left;
        case Key::Right:
            return LiveKey::Right;
        case Key::Escape:
        case Key::Cancel:
            // Esc clears an active query before it closes the picker.
            if (query.empty())
                return LiveKey::Cancel;
            query.clear();
            query_changed = true;
            return LiveKey::Other;
        default:
            return LiveKey::Other;
        }
    }
    if (byte >= 32) {
        query.push_back(static_cast<char>(byte));
        query_changed = true;
    }
    return LiveKey::Other;
}

LiveSelectResult live_select_rows(const std::string& prompt, const std::function<std::vector<LiveSelectRow>()>& rows_fn,
                                  int refresh_ms, int initial_selected, bool toggle_scope,
                                  const std::function<std::string()>& on_scope, const std::function<void(int, char)>& on_action,
                                  const LiveSelectSearch& search) {
    const bool searchable = search.enabled;
    std::string current_prompt = prompt;
    std::vector<LiveSelectRow> rows = rows_fn();
    if (rows.empty())
        return {};
    auto plain_fallback = [&]() -> LiveSelectResult {
        std::vector<std::string> plain;
        for (const auto& row : rows)
            plain.push_back(row.title + (row.meta.empty() ? "" : "  " + row.meta));
        return {plain_select(prompt, plain), '\n'};
    };
    if (!nebula::platform::is_stdin_tty() || !nebula::platform::is_stdout_tty())
        return plain_fallback();

    std::lock_guard<std::recursive_mutex> display_guard(display_mutex());
    RawMode term;
    if (!term.enter())
        return plain_fallback();

    std::cout << kDisableWrap << kHideCursor << std::flush;

    // `selected` is a global row index; the view shows rows matching `query`.
    std::string query = searchable ? search.initial_query : std::string();
    std::vector<int> matches;
    auto filter = [&](const std::vector<LiveSelectRow>& source) {
        if (searchable)
            return search.matcher ? search.matcher(source, query) : filter_rows(source, query);
        std::vector<int> all(source.size());
        for (size_t i = 0; i < all.size(); ++i)
            all[i] = static_cast<int>(i);
        return all;
    };
    auto position = [&](int global) {
        const auto found = std::find(matches.begin(), matches.end(), global);
        return found == matches.end() ? -1 : static_cast<int>(found - matches.begin());
    };
    auto visible_rows = [&](const std::vector<LiveSelectRow>& source) {
        std::vector<LiveSelectRow> visible;
        for (const int index : matches)
            visible.push_back(source[static_cast<size_t>(index)]);
        if (visible.empty()) {
            LiveSelectRow none;
            none.title = "No matches";
            none.title_color = c(kWhite);
            none.selectable = false;
            visible.push_back(std::move(none));
        }
        return visible;
    };
    auto frame_prompt = [&] {
        if (!searchable)
            return current_prompt;
        const auto count = std::to_string(matches.size()) + "/" + std::to_string(rows.size());
        return current_prompt + "\nSearch: " + (query.empty() ? "type to filter" : query + "\xE2\x96\x8F") + "  (" + count + ")";
    };
    auto selectable = [&](int global) {
        return global >= 0 && global < static_cast<int>(rows.size()) && rows[static_cast<size_t>(global)].selectable;
    };

    matches = filter(rows);
    int selected = matches.empty() ? -1 : matches[static_cast<size_t>(std::clamp(initial_selected, 0, (int)matches.size() - 1))];
    auto visible = visible_rows(rows);
    auto summary = search.summary ? search.summary() : LiveSummary{};
    auto footer_for = [&](int global_idx) {
        return search.footer_fn && global_idx >= 0 ? search.footer_fn(global_idx) : std::string{};
    };
    LiveRenderFrame rendered = render_live_rows(frame_prompt(), visible, std::max(position(selected), matches.empty() ? -1 : 0), 0, 0,
                                                summary, footer_for(selected), search.hints, search.max_slots);
    int width = terminal_cols(), height = terminal_rows();

    while (true) {
        bool query_changed = false;
        const LiveKey k =
            searchable ? read_search_key(0, refresh_ms, query, query_changed) : read_live_key(0, refresh_ms);
        const bool changed_scope = k == LiveKey::Scope && toggle_scope && on_scope;
        if (changed_scope)
            current_prompt = on_scope();
        const bool lr_action = k == LiveKey::Left || k == LiveKey::Right;
        if (on_action && (lr_action || selectable(selected)) &&
            (k == LiveKey::Hooks || k == LiveKey::Stop || k == LiveKey::Default || lr_action))
            on_action(selected, k == LiveKey::Hooks   ? 's'
                                : k == LiveKey::Stop  ? 'x'
                                : k == LiveKey::Left  ? '<'
                                : k == LiveKey::Right ? '>'
                                                      : 'd');
        bool prompt_changed = false;
        if (search.prompt_fn) {
            auto updated = search.prompt_fn();
            if (updated != current_prompt) {
                current_prompt = std::move(updated);
                prompt_changed = true;
            }
        }
        auto next_rows = rows_fn();
        if (next_rows.empty()) {
            selected = -1;
            break;
        }
        auto finish = [&](LiveSelectResult result) {
            clear_selector(rendered.lines);
            std::cout << std::flush;
            return result;
        };

        switch (k) {
        case LiveKey::Enter:
            if (selectable(selected))
                return finish({selected, '\n'});
            break;
        case LiveKey::Cancel:
            return finish({-1, 0});
        case LiveKey::Stop:
            if (!on_action)
                return finish({selected, 'x'});
            break;
        case LiveKey::Hooks:
            if (!on_action)
                return finish({selected, 's'});
            break;
        case LiveKey::Scope:
            if (toggle_scope && !on_scope)
                return finish({selected, 'q'});
            break;
        case LiveKey::Up:
        case LiveKey::Down:
        case LiveKey::Left:
        case LiveKey::Right:
        case LiveKey::Default:
        case LiveKey::Refresh:
        case LiveKey::Other:
            break;
        }

        // Re-filter the refreshed rows, keeping the same global row when it
        // still matches. A new query or scope starts from the first match.
        const int previous_position = position(selected);
        const bool reset = changed_scope || query_changed || prompt_changed;
        // Follow the highlighted row by name when a refresh reorders rows.
        auto identity = [](const LiveSelectRow& row) {
            return row.title + '\x1f' + row.suffix;
        };
        if (selected >= 0 && selected < (int)rows.size() &&
            (selected >= (int)next_rows.size() || identity(next_rows[size_t(selected)]) != identity(rows[size_t(selected)]))) {
            const auto key = identity(rows[size_t(selected)]);
            const auto moved = std::find_if(next_rows.begin(), next_rows.end(), [&](const auto& row) {
                return identity(row) == key;
            });
            if (moved != next_rows.end())
                selected = static_cast<int>(moved - next_rows.begin());
        }
        rows = std::move(next_rows);
        matches = filter(rows);
        int next_position = -1;
        if (!matches.empty()) {
            next_position = reset ? 0 : position(selected);
            if (next_position < 0)
                next_position = std::clamp(previous_position, 0, (int)matches.size() - 1);
            const int size = static_cast<int>(matches.size());
            if (k == LiveKey::Up)
                next_position = next_position > 0 ? next_position - 1 : size - 1;
            if (k == LiveKey::Down)
                next_position = next_position + 1 < size ? next_position + 1 : 0;
        }
        const int next_selected = next_position < 0 ? -1 : matches[static_cast<size_t>(next_position)];
        auto next_visible = visible_rows(rows);
        const auto next_summary = search.summary ? search.summary() : LiveSummary{};
        if (reset || summary != next_summary || next_selected != selected || !same_rows(visible, next_visible) ||
            width != terminal_cols() || height != terminal_rows()) {
            summary = next_summary;
            rendered = render_live_rows(frame_prompt(), next_visible, next_position, rendered.lines,
                                        reset ? 0 : rendered.viewport.begin, summary, footer_for(next_selected), search.hints,
                                        search.max_slots);
            width = terminal_cols();
            height = terminal_rows();
        }
        visible = std::move(next_visible);
        selected = next_selected;
    }

    clear_selector(rendered.lines);
    std::cout << std::flush;
    return {selected, 0};
}

std::vector<SettingRow> settings_select(const std::string& prompt, const std::vector<SettingRow>& settings,
                                        const std::function<std::string(const std::vector<SettingRow>&, int)>& footer_fn,
                                        const std::string& hints) {
    if (settings.empty())
        return {};
    auto checked = settings;
    auto plain = [&] {
        std::vector<std::string> labels;
        std::vector<bool> enabled;
        for (const auto& row : checked) {
            labels.push_back(row.label);
            enabled.push_back(row.enabled);
        }
        const auto selected = plain_multi_select(prompt, labels, enabled);
        for (size_t i = 0; i < checked.size(); ++i)
            checked[i].enabled = selected[i];
        return checked;
    };
    if (!nebula::platform::is_stdin_tty() || !nebula::platform::is_stdout_tty())
        return plain();

    std::lock_guard<std::recursive_mutex> display_guard(display_mutex());
    RawMode term;
    if (!term.enter())
        return plain();

    std::cout << kDisableWrap << kHideCursor << std::flush;
    int current = 0;
    auto rows = [&] {
        std::vector<LiveSelectRow> result;
        for (size_t i = 0; i < checked.size(); ++i) {
            LiveSelectRow row;
            row.prefix = checked[i].choices.empty() ? (checked[i].enabled ? "[×] " : "[ ] ") : "    ";
            const auto& setting = checked[i];
            row.title = setting.label;
            row.bold = !setting.show_value && setting.enabled;
            row.status_color = c(static_cast<int>(i) == current ? kWhite : kGray);
            if (!setting.choices.empty())
                row.status = "< " + setting.choices.at(static_cast<size_t>(setting.value)) + " >";
            else if (setting.enabled && setting.show_value && setting.numeric) {
                auto value = std::to_string(setting.value);
                if (setting.value >= 1000000) {
                    value = std::to_string(setting.value / 1000000);
                    const auto remainder = setting.value % 1000000;
                    if (remainder) {
                        auto fraction = std::to_string(1000000 + remainder).substr(1);
                        while (fraction.back() == '0')
                            fraction.pop_back();
                        value += "," + fraction;
                    }
                    value += "M";
                } else if (setting.value >= 1000) {
                    value = std::to_string(setting.value / 1000) + "k";
                }
                row.status = std::string(setting.value > setting.minimum ? "< " : "  ") + value +
                             (setting.unit.empty() ? "" : " " + setting.unit) +
                             ((!setting.maximum || setting.value < *setting.maximum) ? " >" : "");
            }
            result.push_back(std::move(row));
        }
        return result;
    };
    auto footer_for = [&] {
        return footer_fn ? footer_fn(checked, current) : std::string{};
    };
    auto rendered = render_live_rows(prompt, rows(), current, 0, 0, {}, footer_for(), hints);
    int width = terminal_cols(), height = terminal_rows();
    while (true) {
        const auto key = read_picker_key(0, 120);
        if (key == Key::Escape)
            break;
        if (key == Key::Cancel) {
            checked = settings;
            break;
        }
        auto& setting = checked[current];
        if (setting.enabled && setting.numeric) {
            if (key == Key::Left)
                setting.value = std::max(setting.minimum, setting.value - setting.step);
            if (key == Key::Right) {
                const auto ceiling = setting.maximum.value_or(std::numeric_limits<long long>::max());
                setting.value = setting.value > ceiling - setting.step ? ceiling : setting.value + setting.step;
            }
        }
        const int previous = current;
        const bool toggle_pressed = key == Key::Toggle || key == Key::Enter;
        if (!setting.choices.empty() && (key == Key::Left || key == Key::Right || toggle_pressed)) {
            const auto count = static_cast<long long>(setting.choices.size());
            setting.value = (setting.value + (key == Key::Left ? count - 1 : 1)) % count;
        } else if (toggle_pressed)
            checked[current].enabled = !checked[current].enabled;
        if (key == Key::Up)
            current = current ? current - 1 : static_cast<int>(checked.size()) - 1;
        if (key == Key::Down)
            current = current + 1 < static_cast<int>(checked.size()) ? current + 1 : 0;
        if (current != previous || toggle_pressed || key == Key::Left || key == Key::Right || width != terminal_cols() ||
            height != terminal_rows()) {
            rendered = render_live_rows(prompt, rows(), current, rendered.lines, rendered.viewport.begin, {}, footer_for(), hints);
            width = terminal_cols();
            height = terminal_rows();
        }
    }
    clear_selector(rendered.lines);
    std::cout << std::flush;
    return checked;
}

std::vector<bool> multi_select(const std::string& prompt, const std::vector<std::string>& options, const std::vector<bool>& selected,
                               const std::vector<std::string>& descriptions, const std::string& hints) {
    std::vector<SettingRow> settings;
    for (size_t i = 0; i < options.size(); ++i) {
        SettingRow row;
        row.label = options[i];
        row.show_value = false;
        row.enabled = i < selected.size() && selected[i];
        settings.push_back(row);
    }
    std::function<std::string(const std::vector<SettingRow>&, int)> footer_fn;
    if (!descriptions.empty()) {
        footer_fn = [&](const std::vector<SettingRow>&, int idx) {
            return idx >= 0 && idx < static_cast<int>(descriptions.size()) ? descriptions[static_cast<size_t>(idx)] : std::string{};
        };
    }
    const auto chosen = settings_select(prompt, settings, footer_fn, hints);
    std::vector<bool> result;
    for (const auto& row : chosen)
        result.push_back(row.enabled);
    return result;
}

EffortSliderResult effort_slider_select(const std::string& title, const std::vector<std::string>& labels,
                                        const std::vector<std::string>& descriptions, int current_index, int default_index,
                                        const std::string& hints) {
    if (labels.empty())
        return {};
    if (!nebula::platform::is_stdin_tty() || !nebula::platform::is_stdout_tty())
        return {plain_select(title, labels), false};

    std::lock_guard<std::recursive_mutex> display_guard(display_mutex());
    RawMode term;
    if (!term.enter())
        return {plain_select(title, labels), false};

    std::cout << kDisableWrap << kHideCursor << std::flush;
    int cursor = std::clamp(current_index >= 0 ? current_index : 0, 0, static_cast<int>(labels.size()) - 1);
    int erase_lines = 0;

    auto draw = [&] {
        const int cols = std::max(terminal_cols() - 1, 1);
        constexpr int kGap = 5;
        std::vector<int> centers;
        int total_w = 0;
        for (size_t i = 0; i < labels.size(); ++i) {
            if (i > 0)
                total_w += kGap;
            const int w = visual_width(labels[i]);
            centers.push_back(total_w + w / 2);
            total_w += w;
        }
        const int pointer = centers[static_cast<size_t>(cursor)];
        const int header_gap = std::max(1, total_w - 6 - 7);
        std::string left_track, right_track;
        for (int i = 0; i < pointer; ++i)
            left_track += "─";
        for (int i = pointer + 1; i < total_w; ++i)
            right_track += "─";

        std::vector<std::vector<StyledTextSegment>> frame;
        frame.push_back(prompt_title_segments(title));
        frame.push_back({});
        frame.push_back({{"     Faster" + std::string(static_cast<size_t>(header_gap), ' ') + "Smarter", c(kGray)}});
        frame.push_back({{"  ", ""},
                         {"◂  ", c(cursor > 0 ? kWhite : kGray)},
                         {left_track, c(kBlue)},
                         {"▲", c(kHeading), true},
                         {right_track, c(kGray)},
                         {"  ▸", c(cursor + 1 < static_cast<int>(labels.size()) ? kWhite : kGray)}});
        std::vector<StyledTextSegment> label_row{{"     ", ""}};
        for (size_t i = 0; i < labels.size(); ++i) {
            if (i > 0)
                label_row.push_back({std::string(static_cast<size_t>(kGap), ' '), ""});
            const bool active = static_cast<int>(i) == cursor;
            label_row.push_back({labels[i], c(active ? kWhite : kGray), active});
        }
        frame.push_back(std::move(label_row));
        frame.push_back({});
        std::vector<StyledTextSegment> desc_row;
        const std::string desc =
            cursor < static_cast<int>(descriptions.size()) ? descriptions[static_cast<size_t>(cursor)] : std::string{};
        if (!desc.empty())
            desc_row.push_back({"  " + desc, c(kLightGray)});
        if (cursor == current_index)
            desc_row.push_back({"  (current)", c(kWarn)});
        if (cursor == default_index)
            desc_row.push_back({"  (default)", c(kGray)});
        if (!desc_row.empty())
            frame.push_back(std::move(desc_row));
        if (!hints.empty()) {
            frame.push_back({});
            frame.push_back({{"  " + hints, c(kGray)}});
        }

        std::ostringstream out;
        if (erase_lines > 0)
            out << "\033[" << erase_lines << "A";
        for (const auto& segs : frame) {
            out << "\033[2K\r";
            render_styled_line(segs, cols, out);
            out << "\n";
        }
        out << "\033[J";
        std::cout << out.str() << std::flush;
        erase_lines = static_cast<int>(frame.size());
    };

    draw();
    int width = terminal_cols(), height = terminal_rows();
    EffortSliderResult result;
    while (true) {
        const auto key = read_live_key(0, 120);
        if (key == LiveKey::Cancel) {
            result = {-1, false};
            break;
        }
        if (key == LiveKey::Enter) {
            result = {cursor, false};
            break;
        }
        if (key == LiveKey::Default) {
            result = {cursor, true};
            break;
        }
        const int previous = cursor;
        if (key == LiveKey::Left && cursor > 0)
            --cursor;
        if (key == LiveKey::Right && cursor + 1 < static_cast<int>(labels.size()))
            ++cursor;
        if (cursor != previous || width != terminal_cols() || height != terminal_rows()) {
            draw();
            width = terminal_cols();
            height = terminal_rows();
        }
    }
    clear_selector(erase_lines);
    std::cout << std::flush;
    return result;
}

BrowserAuthStatus wait_for_browser_auth(const BrowserAuthOptions& options, const std::function<BrowserAuthPoll()>& poll_fn) {
    const bool tty = nebula::platform::is_stdin_tty() && nebula::platform::is_stdout_tty();
    const char* heading = c(kHeading);
    const char* white = c(kWhite);
    const char* gray = c(kGray);
    const char* blue = c(kBlue);
    const char* reset = c(kReset);

    if (!options.title.empty())
        std::cout << heading << options.title << reset << "\n";
    if (!options.url.empty())
        std::cout << gray << "  Open " << white << options.url << gray << " in your browser." << reset << "\n";
    if (!options.code.empty())
        std::cout << gray << "  Enter code " << heading << "\033[1m" << options.code << reset << "\n";
    std::cout << "\n" << std::flush;

    std::unique_ptr<nebula::platform::RawModeGuard> raw;
    if (tty)
        raw = std::make_unique<nebula::platform::RawModeGuard>(nebula::platform::RawModeKind::Menu);

    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(options.timeout_seconds > 0 ? options.timeout_seconds : 300);
    const auto poll_every = std::chrono::milliseconds(options.poll_interval_ms > 0 ? options.poll_interval_ms : 250);
    auto next_poll = started + poll_every;

    auto paint_wait = [&] {
        if (!tty)
            return;
        static constexpr const char* kSpin[4] = {"|", "/", "-", "\\"};
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
        const std::string dots(static_cast<std::size_t>((ms / 600) % 3 + 1), '.');
        const std::string padded = dots + std::string(3 - dots.size(), ' ');
        std::cout << "\033[?2026h\r  " << blue << kSpin[(ms / 150) % 4] << " " << options.wait_label << padded << reset << "  " << gray
                  << "Esc to cancel" << reset << "\033[K\033[?2026l" << std::flush;
    };

    auto finish = [&](BrowserAuthStatus status) {
        if (tty)
            std::cout << "\r\033[2K" << kShowCursor << std::flush;
        return status;
    };

    if (tty)
        std::cout << kHideCursor << std::flush;
    paint_wait();
    while (std::chrono::steady_clock::now() < deadline) {
        if (tty) {
            const auto key = read_live_key(0, 120);
            if (key == LiveKey::Cancel)
                return finish(BrowserAuthStatus::Cancelled);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(120));
        }
        paint_wait();
        const auto now = std::chrono::steady_clock::now();
        if (now >= next_poll) {
            next_poll = now + poll_every;
            const auto state = poll_fn();
            if (state == BrowserAuthPoll::Done)
                return finish(BrowserAuthStatus::Done);
            if (state == BrowserAuthPoll::Failed)
                return finish(BrowserAuthStatus::Failed);
        }
    }
    return finish(BrowserAuthStatus::TimedOut);
}

} // namespace tui
