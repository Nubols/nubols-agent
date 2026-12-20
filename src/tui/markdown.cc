#include "tui/markdown.hpp"
#include "linenoise.h"
#include "platform/terminal.hpp"
#include "tui/colors.hpp"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <utility>

namespace tui {

static constexpr const char* kBold = "\033[1m";
static constexpr const char* kItalic = "\033[3m";
static constexpr const char* kUnderline = "\033[4m";

static bool is_closing_fence(std::string line) {
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t'))
        line.pop_back();
    while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
        line.erase(line.begin());
    return line == "```";
}

static int display_width(const std::string& text) {
    return static_cast<int>(linenoiseDisplayWidth(text.data(), text.size()));
}

static size_t tick_run_length(const std::string& text, size_t pos) {
    size_t n = 0;
    while (pos + n < text.size() && text[pos + n] == '`')
        ++n;
    return n;
}

static size_t find_closing_ticks(const std::string& text, size_t start, size_t ticks) {
    for (size_t i = start; i + ticks <= text.size(); ++i) {
        if (text[i] != '`')
            continue;
        size_t n = tick_run_length(text, i);
        if (n == ticks)
            return i;
        i += n - 1;
    }
    return std::string::npos;
}

StreamMarkdown::StreamMarkdown(std::string ambient, bool rewrite)
    : ambient_style(std::move(ambient))
    , rewrite_spans(rewrite) {}

std::string StreamMarkdown::line_style() const {
    return in_quote_line ? std::string(kQuote) : ambient_style;
}

// ---- Span helpers ----

void StreamMarkdown::begin_span(const std::string& marker) {
    span_buf.clear();
    span_cols = 0;
    open_len = (int)marker.size();
    span_marker = marker;
    if (rewrite_spans)
        std::cout << kDim << marker << kReset << line_style() << std::flush;
}

static bool is_link_target(const std::string& url) {
    if (url.empty())
        return false;
    for (unsigned char ch : url)
        if (ch <= 0x20 || ch == 0x7f || ch == '<' || ch == '>')
            return false;
    return true;
}

void StreamMarkdown::commit_span(const std::string& ansi_open, const std::string& ansi_close) {
    int total = open_len + display_width(span_buf);
    if (rewrite_spans && total > 0)
        std::cout << "\033[" << total << "D\033[K";
    const bool use_color = nebula::platform::is_stdout_tty() && !std::getenv("NO_COLOR");
    std::cout << line_style() << ansi_open;
    for (size_t i = 0; i < span_buf.size(); ++i) {
        if (span_buf[i] == '`') {
            size_t ticks = tick_run_length(span_buf, i);
            size_t content_start = i + ticks;
            size_t close = find_closing_ticks(span_buf, content_start, ticks);
            if (close == std::string::npos) {
                std::cout << span_buf.substr(i, ticks);
                i += ticks - 1;
                continue;
            }

            std::cout << (bold_heading ? kHeadingCode : kInlineCode) << span_buf.substr(content_start, close - content_start) << kReset
                      << line_style() << ansi_open;
            i = close + ticks - 1;
            continue;
        }
        if (span_buf[i] == '[') {
            const size_t mid = span_buf.find("](", i + 1);
            if (mid != std::string::npos) {
                const size_t end = span_buf.find(')', mid + 2);
                if (end != std::string::npos) {
                    const std::string label = span_buf.substr(i + 1, mid - i - 1);
                    const std::string url = span_buf.substr(mid + 2, end - mid - 2);
                    if (!label.empty() && is_link_target(url)) {
                        if (use_color)
                            std::cout << kUnderline << label << kReset << line_style() << ansi_open;
                        else
                            std::cout << label;
                        i = end;
                        continue;
                    }
                }
            }
        }
        std::cout << span_buf[i];
    }
    std::cout << ansi_close << line_style() << std::flush;
    span_buf.clear();
    span_cols = 0;
    open_len = 0;
}

void StreamMarkdown::abandon_span() {
    if (!rewrite_spans)
        std::cout << span_marker << span_buf;
    // Live content is already on screen; completed content is emitted once.
    span_buf.clear();
    span_cols = 0;
    open_len = 0;
}

// ---- Code block ----

void StreamMarkdown::emit_pending_blank() {
    if (pending_blank) {
        std::cout << "\r\n";
        pending_blank = false;
    }
}

void StreamMarkdown::emit_code_line() {
    if (!code_line_started)
        std::cout << kLineNumber << std::right << std::setw(2) << line_num << " │" << kReset << line_style() << " " << code_line;
    std::cout << "\r\n" << std::flush;
    code_line_started = false;
    code_line.clear();
    ++line_num;
}

// ---- Tables ----

static const char* table_color(const char* style) {
    return nebula::platform::is_stdout_tty() && !std::getenv("NO_COLOR") ? style : "";
}

static std::string trim_cell(const std::string& text) {
    const auto begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return {};
    return text.substr(begin, text.find_last_not_of(" \t\r\n") - begin + 1);
}

static std::vector<std::string> table_cells(const std::string& line) {
    const auto text = trim_cell(line);
    if (text.empty() || text.front() != '|')
        return {};
    std::vector<std::string> cells;
    std::string cell;
    size_t ticks = 0;
    bool trailing_separator = false;
    for (size_t i = 1; i < text.size(); ++i) {
        const char ch = text[i];
        trailing_separator = false;
        if (ch == '\\' && i + 1 < text.size() && text[i + 1] == '|') {
            cell += '|';
            ++i;
            continue;
        }
        if (ch == '`') {
            const size_t run = tick_run_length(text, i);
            if (!ticks)
                ticks = run;
            else if (ticks == run)
                ticks = 0;
            cell.append(run, '`');
            i += run - 1;
            continue;
        }
        if (ch == '|' && !ticks) {
            cells.push_back(trim_cell(cell));
            cell.clear();
            trailing_separator = true;
        } else
            cell += ch;
    }
    if (!trailing_separator)
        cells.push_back(trim_cell(cell));
    return cells;
}

static std::string plain_cell(std::string text) {
    // Strip markdown links [label](url) -> label.
    size_t pos = 0;
    while ((pos = text.find('[', pos)) != std::string::npos) {
        const size_t close = text.find("](", pos + 1);
        if (close == std::string::npos)
            break;
        const size_t end = text.find(')', close + 2);
        if (end == std::string::npos)
            break;
        const std::string url = text.substr(close + 2, end - close - 2);
        if (is_link_target(url)) {
            const std::string label = text.substr(pos + 1, close - pos - 1);
            text.replace(pos, end - pos + 1, label);
            pos += label.size();
        } else {
            pos = close + 2;
        }
    }
    // Remove paired inline formatting delimiters without terminal cursor rewrites.
    for (const std::string marker : {"**", "__", "`", "*", "_"}) {
        size_t start = 0;
        while ((start = text.find(marker, start)) != std::string::npos) {
            if (marker.front() == '_' && start && std::isalnum(static_cast<unsigned char>(text[start - 1]))) {
                start += marker.size();
                continue;
            }
            const size_t end = text.find(marker, start + marker.size());
            if (end == std::string::npos)
                break;
            text.erase(end, marker.size());
            text.erase(start, marker.size());
            start = end - marker.size();
        }
    }
    return text;
}

static bool numeric_cell(const std::string& text) {
    const std::string value = trim_cell(text);
    size_t i = 0;
    if (i < value.size() && (value[i] == '+' || value[i] == '-' || value[i] == '$'))
        ++i;
    bool digit = false;
    for (; i < value.size(); ++i) {
        const unsigned char ch = value[i];
        if (std::isdigit(ch))
            digit = true;
        else if (ch != '.' && ch != ',')
            break;
    }
    if (!digit)
        return false;
    const auto unit = trim_cell(value.substr(i));
    for (const char* known : {"", "%", "B", "KB", "MB", "GB", "TB", "KiB", "MiB", "GiB", "ms", "s", "tokens", "USD", "EUR"})
        if (unit == known || unit == std::string(known) + " (binary)")
            return true;
    return false;
}

static std::vector<std::string> wrap_cell(const std::string& text, int width) {
    std::vector<std::string> lines;
    std::string line;
    int used = 0;
    bool after_zwj = false;
    for (size_t i = 0; i < text.size();) {
        size_t length = 1;
        const unsigned char ch = text[i];
        if ((ch & 0xe0) == 0xc0)
            length = 2;
        else if ((ch & 0xf0) == 0xe0)
            length = 3;
        else if ((ch & 0xf8) == 0xf0)
            length = 4;
        length = std::min(length, text.size() - i);
        const std::string glyph = text.substr(i, length);
        const bool is_zwj = length == 3 && static_cast<unsigned char>(glyph[0]) == 0xe2 &&
                            static_cast<unsigned char>(glyph[1]) == 0x80 && static_cast<unsigned char>(glyph[2]) == 0x8d;
        const int next_used = display_width(line + glyph);
        if (!after_zwj && !is_zwj && next_used > used && next_used > width && !line.empty()) {
            lines.push_back(std::move(line));
            line = glyph;
            used = display_width(line);
        } else {
            line += glyph;
            used = next_used;
        }
        after_zwj = is_zwj;
        i += length;
    }
    lines.push_back(std::move(line));
    return lines;
}

void StreamMarkdown::replay_table_candidate() {
    const std::string pending = table_header + table_line;
    table_header.clear();
    table_line.clear();
    for (char ch : pending)
        process(ch);
}

void StreamMarkdown::emit_table() {
    emit_pending_blank();
    if (table_rows.empty() || (table_rows.size() == 1 && table_emitted))
        return;
    const size_t count = table_align.size();
    auto& rows = table_rows;
    std::vector<int> widths(count, 2), alignment = table_align;
    for (auto& row : rows)
        for (size_t col = 0; col < count; ++col) {
            row[col] = plain_cell(row[col]);
            widths[col] = std::max(widths[col], display_width(row[col]));
        }
    for (size_t col = 0; col < count; ++col)
        if (!alignment[col]) {
            bool numeric = rows.size() > 1, seen = false;
            for (size_t row = 1; row < rows.size(); ++row)
                if (!rows[row][col].empty()) {
                    seen = true;
                    numeric = numeric && numeric_cell(rows[row][col]);
                }
            alignment[col] = numeric && seen ? 2 : 1;
        }
    const auto size = nebula::platform::terminal_size();
    const int available = std::max(2, size.cols - 1);
    int total = int(count - 1) * 2;
    for (int width : widths)
        total += width;
    while (total > available) {
        auto widest = std::max_element(widths.begin(), widths.end());
        if (*widest <= 2)
            break;
        --*widest;
        --total;
    }
    std::ostringstream out;
    for (size_t row = 0; row < rows.size(); ++row) {
        const char* background = row > 0 && row % 2 ? table_color(kSurface) : "";
        const char* foreground = row == 0 ? table_color(kTableHeader) : table_color(kWhite);
        if (total > available) {
            // Too many columns for even two cells each: preserve values vertically.
            for (size_t col = 0; col < count; ++col) {
                const auto value = row ? rows[0][col] + ": " + rows[row][col] : rows[row][col];
                for (const auto& line : wrap_cell(value, available))
                    out << background << foreground << line << table_color(kReset) << line_style() << "\r\n";
            }
            continue;
        }
        std::vector<std::vector<std::string>> cells;
        size_t height = 1;
        for (size_t col = 0; col < count; ++col) {
            cells.push_back(wrap_cell(rows[row][col], widths[col]));
            height = std::max(height, cells.back().size());
        }
        for (size_t line = 0; line < height; ++line) {
            out << background << foreground;
            for (size_t col = 0; col < count; ++col) {
                const auto value = line < cells[col].size() ? cells[col][line] : "";
                const int padding = std::max(0, widths[col] - display_width(value));
                const int left = alignment[col] == 2 ? padding : alignment[col] == 3 ? padding / 2 : 0;
                out << std::string(left, ' ') << value << std::string(padding - left, ' ');
                if (col + 1 < count)
                    out << "  ";
            }
            out << table_color(kReset) << line_style() << "\r\n";
        }
    }
    std::cout << out.str() << std::flush;
    // Keep only the header for a bounded continuation of exceptionally long tables.
    table_rows.erase(table_rows.begin() + 1, table_rows.end());
    table_bytes = 0;
    table_emitted = true;
    compact_heading_gap = false;
    heading_closed = false;
    prose_newlines = 0;
    at_line_start = true;
}

void StreamMarkdown::finish_table_line() {
    if (table_header.empty() && !table_active) {
        table_header = std::move(table_line);
        table_line.clear();
        return;
    }
    const auto cells = table_cells(table_line);
    if (!table_active) {
        const auto header = table_cells(table_header);
        std::vector<int> alignment;
        for (auto cell : cells) {
            int align = 0;
            if (!cell.empty() && cell.front() == ':') {
                align = 1;
                cell.erase(0, 1);
            }
            if (!cell.empty() && cell.back() == ':') {
                align = align ? 3 : 2;
                cell.pop_back();
            }
            if (cell.size() < 3 || cell.find_first_not_of('-') != std::string::npos) {
                alignment.clear();
                break;
            }
            alignment.push_back(align);
        }
        if (alignment.empty() || alignment.size() != header.size()) {
            replay_table_candidate();
            return;
        }
        table_align = std::move(alignment);
        table_rows = {header};
        table_active = true;
        table_emitted = false;
        table_bytes = 0;
        table_header.clear();
        table_line.clear();
        return;
    }
    if (cells.empty()) {
        const auto pending = table_line;
        emit_table();
        table_rows.clear();
        table_align.clear();
        table_active = false;
        pending_blank = true;
        table_line.clear();
        for (char ch : pending)
            process(ch);
        return;
    }
    auto row = cells;
    row.resize(table_align.size());
    // Extra cells are invalid Markdown for this header; preserve them as prose.
    if (cells.size() > table_align.size()) {
        const auto pending = table_line;
        emit_table();
        table_rows.clear();
        table_align.clear();
        table_active = false;
        pending_blank = true;
        table_line.clear();
        for (char ch : pending)
            process(ch);
        return;
    }
    table_bytes += table_line.size();
    table_rows.push_back(std::move(row));
    table_line.clear();
    if (table_rows.size() >= 256 || table_bytes >= 65536)
        emit_table();
}

void StreamMarkdown::feed_char(char ch) {
    if (!table_active && table_header.empty() && !table_line.empty() && table_line.find_first_not_of(" ") == std::string::npos &&
        ch != '|' && (ch != ' ' || table_line.size() >= 3)) {
        replay_table_candidate();
        process(ch);
        return;
    }
    if (table_active || !table_header.empty() || !table_line.empty()) {
        if (table_active && table_line.empty() && ch != '|' && ch != ' ' && ch != '\t') {
            emit_table();
            table_rows.clear();
            table_align.clear();
            table_active = false;
            pending_blank = true;
            process(ch);
            return;
        }
        table_line += ch;
        if (ch == '\n')
            finish_table_line();
        else if (table_line.size() > 8192) {
            if (table_active) {
                emit_table();
                table_rows.clear();
                table_align.clear();
                table_active = false;
                pending_blank = true;
            }
            replay_table_candidate();
        }
        return;
    }
    if (state == State::Normal && at_line_start && (ch == '|' || ch == ' ')) {
        table_line += ch;
        return;
    }
    process(ch);
}

// ---- Flush ----

void StreamMarkdown::flush() {
    if (!table_active && !table_header.empty() && !table_line.empty())
        finish_table_line();
    if (table_active) {
        if (!table_line.empty())
            finish_table_line();
        if (table_active)
            emit_table();
        table_active = false;
        pending_blank = true;
        table_rows.clear();
        table_align.clear();
        table_line.clear();
    } else if (!table_header.empty() || !table_line.empty())
        replay_table_candidate();
    switch (state) {
    case State::ListMarker:
        std::cout << list_marker;
        list_marker.clear();
        break;
    case State::Bold:
    case State::BoldClose:
    case State::Italic:
    case State::InlineCode:
        if (!rewrite_spans && state == State::BoldClose)
            span_buf += '*';
        abandon_span();
        break;
    case State::InHeader:
        std::cout << kReset << line_style() << "\r\n" << std::flush;
        break;
    case State::CodeBlock:
        if (code_line_started || (!code_line.empty() && !is_closing_fence(code_line)))
            emit_code_line();
        in_code_block = false;
        break;
    case State::LinkLabel:
        std::cout << '[' << link_label << std::flush;
        link_label.clear();
        break;
    case State::LinkMid:
        std::cout << '[' << link_label << ']' << std::flush;
        link_label.clear();
        break;
    case State::LinkUrl:
        std::cout << '[' << link_label << "](" << link_url << std::flush;
        link_label.clear();
        link_url.clear();
        break;
    default:
        break;
    }
    state = State::Normal;
    at_line_start = true;
    code_line.clear();
    code_line_started = false;
    lang.clear();
    line_num = 1;
    pending_blank = false;
}

// ---- Main state machine ----

void StreamMarkdown::process(char c) {
    switch (state) {

    // ------------------------------------------------------------------ Normal
    case State::Normal:
        if (c == '\n') {
            if (at_line_start && (compact_heading_gap || prose_newlines >= 2))
                return;
            ++prose_newlines;
            if (at_line_start) {
                pending_blank = true;
                return;
            }
            if (heading_closed) {
                compact_heading_gap = true;
                heading_closed = false;
            }
            if (in_quote_line) {
                std::cout << kReset << ambient_style;
                in_quote_line = false;
                skip_quote_space = false;
            }
            std::cout << "\r\n" << std::flush;
            at_line_start = true;
            return;
        }
        if (c != '`')
            emit_pending_blank();
        prose_newlines = 0;
        compact_heading_gap = false;
        heading_closed = false;
        if (at_line_start && !in_code_block && (c == '-' || c == '+' || (c >= '0' && c <= '9'))) {
            list_marker.assign(1, c);
            state = State::ListMarker;
            return;
        }
        if (at_line_start && !in_code_block && c == '#') {
            header_level = 1;
            at_line_start = false;
            state = State::Header;
            return;
        }
        if (at_line_start && !in_code_block && c == '>') {
            std::cout << kQuote << std::flush;
            in_quote_line = true;
            skip_quote_space = true;
            at_line_start = false;
            return;
        }
        if (skip_quote_space && c == ' ') {
            skip_quote_space = false;
            return;
        }
        skip_quote_space = false;
        if (c == '*') {
            star_at_line_start = at_line_start;
            at_line_start = false;
            state = State::Star1;
            return;
        }
        if (c == '`') {
            at_line_start = false;
            state = State::Backtick1;
            return;
        }
        if (c == '[') {
            at_line_start = false;
            link_label.clear();
            link_url.clear();
            state = State::LinkLabel;
            return;
        }
        std::cout << c << std::flush;
        if (c != ' ' && c != '\t')
            at_line_start = false;
        return;

    case State::ListMarker: {
        const bool numbered = list_marker.front() >= '0' && list_marker.front() <= '9';
        const bool has_delimiter = numbered && (list_marker.back() == '.' || list_marker.back() == ')');
        if (numbered && !has_delimiter && c >= '0' && c <= '9' && list_marker.size() < 9) {
            list_marker += c;
            return;
        }
        if (numbered && !has_delimiter && (c == '.' || c == ')')) {
            list_marker += c;
            return;
        }
        if ((c == ' ' || c == '\t') && (!numbered || has_delimiter)) {
            std::cout << kListMarker << list_marker << kReset << line_style() << c << std::flush;
            list_marker.clear();
            at_line_start = false;
            state = State::Normal;
            return;
        }
        std::cout << list_marker << std::flush;
        list_marker.clear();
        at_line_start = false;
        state = State::Normal;
        process(c);
        return;
    }

    // ----------------------------------------------------------------- Header
    case State::Header:
        if (c == '#') {
            header_level++;
            return;
        }
        if (c == ' ') {
            header_inline_code = false;
            std::cout << line_style() << kBold << kHeading;
            if (header_level == 1)
                std::cout << kUnderline;
            state = State::InHeader;
            return;
        }
        // Not a real header
        std::cout << std::string(header_level, '#') << c << std::flush;
        header_level = 0;
        state = State::Normal;
        return;

    case State::InHeader:
        if (c == '`') {
            header_inline_code = !header_inline_code;
            std::cout << (header_inline_code ? kHeadingCode : kHeading) << std::flush;
            return;
        }
        if (c == '[' && !header_inline_code) {
            link_label.clear();
            link_url.clear();
            link_return_state = State::InHeader;
            state = State::LinkLabel;
            return;
        }
        if (c == '\n') {
            header_inline_code = false;
            std::cout << kReset << line_style() << "\r\n" << std::flush;
            header_level = 0;
            at_line_start = true;
            compact_heading_gap = true;
            state = State::Normal;
            return;
        }
        std::cout << c << std::flush;
        return;

    // ------------------------------------------------------------------- Star
    case State::Star1:
        if (c == '*') {
            bold_heading = star_at_line_start;
            begin_span("**");
            state = State::Bold;
            return;
        }
        if (star_at_line_start && c == ' ') {
            // Bullet list: "* item"
            std::cout << kListMarker << "•" << kReset << line_style() << " " << std::flush;
            state = State::Normal;
            return;
        }
        if (c == '\n') {
            std::cout << "*\r\n" << std::flush;
            at_line_start = true;
            state = State::Normal;
            return;
        }
        // Single *: open italic
        begin_span("*");
        span_buf += c;
        span_cols++;
        if (rewrite_spans)
            std::cout << c << std::flush;
        state = State::Italic;
        return;

    // ----------------------------------------------------------------- Italic
    case State::Italic:
        if (c == '*') {
            commit_span(kItalic, kReset);
            state = State::Normal;
            return;
        }
        if (c == '\n') {
            // Unclosed italic — abandon and fall through
            abandon_span();
            std::cout << '\n' << std::flush;
            at_line_start = true;
            state = State::Normal;
            return;
        }
        span_buf += c;
        span_cols++;
        if (rewrite_spans)
            std::cout << c << std::flush;
        return;

    // ------------------------------------------------------------------- Bold
    case State::Bold:
        if (c == '*') {
            state = State::BoldClose;
            return;
        }
        if (c == '\n') {
            abandon_span();
            std::cout << '\n' << std::flush;
            at_line_start = true;
            state = State::Normal;
            return;
        }
        span_buf += c;
        span_cols++;
        if (rewrite_spans)
            std::cout << c << std::flush;
        return;

    case State::BoldClose:
        if (c == '*') {
            commit_span(bold_heading ? std::string(kBold) + kHeading : std::string(kBold), kReset);
            heading_closed = bold_heading;
            bold_heading = false;
            state = State::Normal;
            return;
        }
        // False alarm: the '*' was not a close
        span_buf += '*';
        span_buf += c;
        span_cols += 2;
        if (rewrite_spans)
            std::cout << '*' << c << std::flush;
        state = State::Bold;
        return;

    // -------------------------------------------------------------- InlineCode
    case State::InlineCode:
        if (c == '`') {
            commit_span(kInlineCode, kReset);
            state = State::Normal;
            return;
        }
        if (c == '\n') {
            abandon_span();
            std::cout << '\n' << std::flush;
            at_line_start = true;
            state = State::Normal;
            return;
        }
        span_buf += c;
        span_cols++;
        if (rewrite_spans)
            std::cout << c << std::flush;
        return;

    // --------------------------------------------------------- Fence detection
    case State::Backtick1:
        if (c != '`')
            emit_pending_blank();
        if (c == '`') {
            state = State::Backtick2;
            return;
        }
        // Single backtick: inline code
        begin_span("`");
        if (c != '\n') {
            span_buf += c;
            span_cols++;
            if (rewrite_spans)
                std::cout << c << std::flush;
            state = State::InlineCode;
        } else {
            abandon_span();
            std::cout << '\n' << std::flush;
            at_line_start = true;
            state = State::Normal;
        }
        return;

    case State::Backtick2:
        if (c != '`')
            emit_pending_blank();
        if (c == '`') {
            // Found ```: code fence
            pending_blank = false;
            line_num = 1;
            lang.clear();
            state = State::FenceInfo;
            return;
        }
        if (c == '\n') {
            std::cout << "``\r\n" << std::flush;
            at_line_start = true;
        } else {
            std::cout << "``" << c << std::flush;
            at_line_start = false;
        }
        state = State::Normal;
        return;

    case State::FenceInfo:
        if (c == '\n') {
            code_line.clear();
            in_code_block = true;
            state = State::CodeBlock;
            return;
        }
        lang += c;
        return;

    // -------------------------------------------------------------- LinkLabel
    case State::LinkLabel:
        if (c == ']') {
            state = State::LinkMid;
            return;
        }
        if (c == '\n' || c == '[' || link_label.size() >= 256) {
            std::cout << '[' << link_label << std::flush;
            link_label.clear();
            state = link_return_state;
            link_return_state = State::Normal;
            process(c);
            return;
        }
        link_label += c;
        return;

    case State::LinkMid:
        if (c == '(') {
            state = State::LinkUrl;
            return;
        }
        std::cout << '[' << link_label << ']' << std::flush;
        link_label.clear();
        state = link_return_state;
        link_return_state = State::Normal;
        process(c);
        return;

    case State::LinkUrl:
        if (c == ')') {
            const State ret = link_return_state;
            link_return_state = State::Normal;
            if (!link_label.empty() && is_link_target(link_url)) {
                if (nebula::platform::is_stdout_tty() && !std::getenv("NO_COLOR")) {
                    std::cout << kUnderline << link_label << kReset << line_style();
                    if (ret == State::InHeader) {
                        std::cout << kBold << kHeading;
                        if (header_level == 1)
                            std::cout << kUnderline;
                    }
                    std::cout << std::flush;
                } else {
                    std::cout << link_label << std::flush;
                }
            } else {
                std::cout << '[' << link_label << "](" << link_url << ')' << std::flush;
            }
            link_label.clear();
            link_url.clear();
            state = ret;
            return;
        }
        if (c == '\n' || c == ' ' || c == '\t' || link_url.size() >= 2048) {
            std::cout << '[' << link_label << "](" << link_url << std::flush;
            link_label.clear();
            link_url.clear();
            state = link_return_state;
            link_return_state = State::Normal;
            process(c);
            return;
        }
        link_url += c;
        return;

    // -------------------------------------------------------------- CodeBlock
    case State::CodeBlock:
        if (c == '\n') {
            // Accept closing fence even if the LLM adds trailing whitespace.
            if (!code_line_started && is_closing_fence(code_line)) {
                code_line.clear();
                at_line_start = true;
                in_code_block = false;
                lang.clear();
                line_num = 1;
                state = State::Normal;
            } else {
                emit_code_line();
            }
            return;
        }
        if (code_line_started)
            std::cout << c << std::flush;
        else {
            code_line += c;
            // Keep only a possible closing fence buffered. Ordinary code
            // appears before its newline, with one fewer column of line-number padding.
            if (code_line.find_first_not_of(" \t\r`") != std::string::npos) {
                std::cout << kLineNumber << std::right << std::setw(2) << line_num << " │" << kReset << line_style() << " "
                          << code_line << std::flush;
                code_line.clear();
                code_line_started = true;
            }
        }
        return;
    }
}

// ---- Public ----

void StreamMarkdown::feed(const std::string& chunk) {
    for (char c : chunk)
        feed_char(c);
}

} // namespace tui
