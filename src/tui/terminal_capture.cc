#include "tui/terminal_capture.hpp"
#include "linenoise.h"
#include "tui/display_lock.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <map>
#include <streambuf>
#include "platform/terminal.hpp"

namespace tui {
namespace {
struct Cell {
    uint32_t code;
    uint16_t style;
    uint8_t width;
    uint8_t unused = 0;
};
struct Row {
    std::vector<Cell> cells;
    bool soft = false;
};
class Surface {
    std::vector<Row> rows_{1};
    size_t row_ = 0, col_ = 0, top_ = 0, columns_ = 80, height_ = 24;
    bool wrap_ = true, alternate_ = false;
    std::string pending_, style_;
    std::vector<std::string> styles_{""};
    std::map<std::string, uint16_t> ids_{{"", 0}};
    uint16_t style_id_ = 0;
    static size_t width(const Row& row) {
        size_t n = 0;
        for (const auto& c : row.cells)
            n += c.width;
        return n;
    }
    static std::string utf8(uint32_t c) {
        if (c < 128)
            return std::string(1, char(c));
        std::string s;
        if (c < 2048)
            s += char(0xc0 | (c >> 6));
        else if (c < 65536) {
            s += char(0xe0 | (c >> 12));
            s += char(0x80 | ((c >> 6) & 63));
        } else {
            s += char(0xf0 | (c >> 18));
            s += char(0x80 | ((c >> 12) & 63));
            s += char(0x80 | ((c >> 6) & 63));
        }
        s += char(0x80 | (c & 63));
        return s;
    }
    void ensure() {
        while (rows_.size() <= row_)
            rows_.push_back({});
    }
    void down(bool soft) {
        ensure();
        rows_[row_].soft = soft;
        ++row_;
        col_ = 0;
        ensure();
        if (row_ >= top_ + height_)
            top_ = row_ - height_ + 1;
    }
    size_t index(Row& row, size_t column) {
        size_t i = 0, used = 0;
        while (i < row.cells.size()) {
            const auto w = row.cells[i].width;
            if (used >= column && w)
                break;
            if (used < column && used + w > column) {
                row.cells.erase(row.cells.begin() + i);
                row.cells.insert(row.cells.begin() + i, w, Cell{' ', 0, 1, 0});
                continue;
            }
            used += w;
            ++i;
        }
        while (used < column) {
            row.cells.push_back({' ', 0, 1, 0});
            ++used;
            ++i;
        }
        return i;
    }
    void put(uint32_t code, size_t cells) {
        if (cells && col_ + cells > columns_) {
            if (wrap_)
                down(true);
            else
                col_ = columns_ > cells ? columns_ - cells : 0;
        }
        ensure();
        auto& line = rows_[row_];
        const size_t begin = index(line, col_);
        if (!cells) {
            line.cells.insert(line.cells.begin() + begin, Cell{code, style_id_, 0, 0});
            return;
        }
        size_t end = begin, used = 0;
        while (end < line.cells.size() && used < cells)
            used += line.cells[end++].width;
        while (end < line.cells.size() && !line.cells[end].width)
            ++end;
        line.cells.erase(line.cells.begin() + begin, line.cells.begin() + end);
        line.cells.insert(line.cells.begin() + begin, Cell{code, style_id_, uint8_t(cells), 0});
        if (used > cells)
            line.cells.insert(line.cells.begin() + begin + 1, used - cells, Cell{' ', 0, 1, 0});
        col_ += cells;
    }
    void sgr(const std::string& params) {
        if (params.empty() || params == "0")
            style_.clear();
        else {
            const auto sequence = "\033[" + params + "m";
            const auto old = style_.find(sequence);
            if (old != std::string::npos)
                style_.erase(old, sequence.size());
            style_ += sequence;
        }
        auto found = ids_.find(style_);
        if (found == ids_.end() && styles_.size() < 65535) {
            style_id_ = uint16_t(styles_.size());
            ids_[style_] = style_id_;
            styles_.push_back(style_);
        } else
            style_id_ = found == ids_.end() ? 0 : found->second;
    }
    void bound() {
        // Only the TUI allocates this recorder. Keep recent terminal output
        // bounded; older saved messages remain available through session history.
        if (rows_.size() <= 1024 || top_ < 512)
            return;
        const size_t remove = std::min(top_, rows_.size() - 1024);
        rows_.erase(rows_.begin(), rows_.begin() + remove);
        row_ -= remove;
        top_ -= remove;
    }

public:
    void geometry() {
        const auto size = nebula::platform::terminal_size();
        const size_t cols = std::max(2, size.cols);
        const size_t h = std::max(2, size.rows);
        const bool resized = cols != columns_ || h != height_;
        if (cols != columns_) {
            std::vector<Row> next;
            size_t cursor_row = 0, cursor_col = 0;
            for (size_t begin = 0; begin < rows_.size();) {
                size_t end = begin;
                while (end + 1 < rows_.size() && rows_[end].soft)
                    ++end;
                std::vector<Cell> line;
                size_t offset = 0;
                for (size_t i = begin; i <= end; ++i) {
                    if (i == row_)
                        offset = width(Row{line, false}) + col_;
                    auto cells = rows_[i].cells;
                    if (i < end) {
                        const auto w = width(rows_[i]);
                        if (w < columns_)
                            cells.insert(cells.end(), columns_ - w, Cell{' ', 0, 1, 0});
                    }
                    line.insert(line.end(), cells.begin(), cells.end());
                }
                Row out;
                size_t column = 0, consumed = 0, local_row = next.size();
                bool located = !(begin <= row_ && row_ <= end);
                for (const auto& cell : line) {
                    if (cell.width && column + cell.width > cols) {
                        out.soft = true;
                        next.push_back(std::move(out));
                        out = {};
                        column = 0;
                        ++local_row;
                    }
                    if (!located && consumed >= offset) {
                        cursor_row = local_row;
                        cursor_col = column;
                        located = true;
                    }
                    out.cells.push_back(cell);
                    column += cell.width;
                    consumed += cell.width;
                }
                if (!located) {
                    cursor_row = local_row;
                    cursor_col = column + (offset > consumed ? offset - consumed : 0);
                }
                next.push_back(std::move(out));
                begin = end + 1;
            }
            rows_ = std::move(next);
            row_ = cursor_row;
            col_ = std::min(cursor_col, cols);
            columns_ = cols;
        }
        height_ = h;
        if (resized)
            top_ = row_ >= h ? row_ - h + 1 : 0;
        ensure();
        bound();
    }
    void feed(const char* data, size_t size) {
        geometry();
        const std::string input = pending_ + std::string(data, size);
        pending_.clear();
        for (size_t i = 0; i < input.size();) {
            const unsigned char ch = input[i];
            if (ch == 27) {
                if (i + 1 == input.size()) {
                    pending_ = input.substr(i);
                    break;
                }
                if (input[i + 1] == ']') {
                    size_t end = i + 2;
                    while (end < input.size() && input[end] != '\a' &&
                           !(input[end] == 27 && end + 1 < input.size() && input[end + 1] == '\\'))
                        ++end;
                    if (end == input.size()) {
                        pending_ = input.substr(i);
                        break;
                    }
                    i = end + (input[end] == '\a' ? 1 : 2);
                    continue;
                }
                if (input[i + 1] != '[') {
                    i += 2;
                    continue;
                }
                size_t end = i + 2;
                while (end < input.size() && !(input[end] >= '@' && input[end] <= '~'))
                    ++end;
                if (end == input.size()) {
                    pending_ = input.substr(i);
                    break;
                }
                const auto params = input.substr(i + 2, end - i - 2);
                if ((params == "?1049" || params == "?1047" || params == "?47") && (input[end] == 'h' || input[end] == 'l')) {
                    alternate_ = input[end] == 'h';
                    i = end + 1;
                    continue;
                }
                if (alternate_) {
                    i = end + 1;
                    continue;
                }
                const size_t n = std::max(size_t(1), size_t(std::strtoul(params.c_str(), nullptr, 10)));
                ensure();
                switch (input[end]) {
                case 'm':
                    sgr(params);
                    break;
                case 'A':
                    row_ -= std::min(row_ - top_, n);
                    break;
                case 'B':
                    row_ = std::min(top_ + height_ - 1, row_ + n);
                    ensure();
                    break;
                case 'C':
                    col_ = std::min(columns_ - 1, col_ + n);
                    break;
                case 'D':
                    col_ -= std::min(col_, n);
                    break;
                case 'G':
                    col_ = std::min(columns_ - 1, n - 1);
                    break;
                case 'H':
                case 'f': {
                    const auto sep = params.find(';');
                    const size_t c = sep == std::string::npos ? 1 : std::max(1ul, std::strtoul(params.c_str() + sep + 1, nullptr, 10));
                    row_ = top_ + std::min(height_ - 1, n - 1);
                    col_ = std::min(columns_ - 1, c - 1);
                    ensure();
                    break;
                }
                case 'K': {
                    auto& line = rows_[row_];
                    if (params == "2")
                        line.cells.clear();
                    else if (params == "1") {
                        const auto end_cell = index(line, std::min(columns_, col_ + 1));
                        for (size_t j = 0; j < end_cell; ++j)
                            line.cells[j] = {' ', 0, line.cells[j].width, 0};
                    } else
                        line.cells.resize(index(line, col_));
                    if (!col_ || params == "2")
                        line.soft = false;
                    break;
                }
                case 'J': {
                    if (params == "2" || params == "3") {
                        for (size_t j = top_; j < rows_.size(); ++j)
                            rows_[j] = {};
                    } else {
                        rows_[row_].cells.resize(index(rows_[row_], col_));
                        rows_[row_].soft = false;
                        for (size_t j = row_ + 1; j < rows_.size(); ++j)
                            rows_[j] = {};
                    }
                    break;
                }
                case 'h':
                case 'l':
                    if (params == "?7")
                        wrap_ = input[end] == 'h';
                    break;
                }
                i = end + 1;
                continue;
            }
            if (alternate_) {
                ++i;
                continue;
            }
            if (ch == '\r') {
                col_ = 0;
                ++i;
                continue;
            }
            if (ch == '\n') {
                down(false);
                ++i;
                continue;
            }
            if (ch == '\b') {
                if (col_)
                    --col_;
                ++i;
                continue;
            }
            if (ch == '\t') {
                const size_t n = 8 - col_ % 8;
                for (size_t j = 0; j < n; ++j)
                    put(' ', 1);
                ++i;
                continue;
            }
            if (ch < 32 || ch == 127) {
                ++i;
                continue;
            }
            const size_t length = ch < 128 ? 1 : ch < 224 ? 2 : ch < 240 ? 3 : 4;
            if (i + length > input.size()) {
                pending_ = input.substr(i);
                break;
            }
            uint32_t code = ch & (length == 1 ? 127 : length == 2 ? 31 : length == 3 ? 15 : 7);
            for (size_t j = 1; j < length; ++j)
                code = (code << 6) | (static_cast<unsigned char>(input[i + j]) & 63);
            put(code, linenoiseDisplayWidth(input.data() + i, length));
            i += length;
        }
        bound();
    }
    void align(int visible_row) {
        geometry();
        if (visible_row < 1 || size_t(visible_row) > height_)
            return;
        const size_t y = size_t(visible_row - 1);
        if (row_ < y) {
            const size_t padding = y - row_;
            rows_.insert(rows_.begin(), padding, Row{});
            row_ += padding;
        }
        top_ = row_ - y;
    }
    std::string history(bool visible = false) {
        geometry();
        std::string text;
        int style = -1;
        // The cursor's empty reply row is supplied by the live answer document.
        const size_t count = row_ + (col_ ? 1 : 0);
        for (size_t i = visible ? top_ : 0; i < count; ++i) {
            for (const auto& cell : rows_[i].cells) {
                if (style != cell.style) {
                    text += "\033[0m" + styles_[cell.style];
                    style = cell.style;
                }
                text += utf8(cell.code);
            }
            if (!rows_[i].soft) {
                text += "\033[0m\r\n";
                style = -1;
            }
        }
        return text;
    }
};
struct Recorder {
    Surface surface;
    std::string earlier;
    bool paused = false;
};
Recorder* current = nullptr;
class ObservedBuffer : public std::streambuf {
    std::streambuf* output_;

public:
    explicit ObservedBuffer(std::streambuf* output)
        : output_(output) {}
    std::streamsize xsputn(const char* data, std::streamsize n) override {
        observe_terminal_output(data, size_t(n));
        return output_->sputn(data, n);
    }
    int_type overflow(int_type c) override {
        if (traits_type::eq_int_type(c, traits_type::eof()))
            return traits_type::not_eof(c);
        const char ch = traits_type::to_char_type(c);
        observe_terminal_output(&ch, 1);
        return output_->sputc(ch);
    }
    int sync() override {
        return output_->pubsync();
    }
};
} // namespace
struct TerminalCapture::Impl {
    Recorder recorder;
    std::streambuf* original;
    ObservedBuffer buffer;
    Impl()
        : original(std::cout.rdbuf())
        , buffer(original) {
        current = &recorder;
        std::cout.rdbuf(&buffer);
        linenoiseSetWriteObserver(observe_terminal_output);
    }
    ~Impl() {
        std::cout.flush();
        std::cout.rdbuf(original);
        linenoiseSetWriteObserver(nullptr);
        current = nullptr;
    }
};
TerminalCapture::TerminalCapture()
    : impl_(std::make_unique<Impl>()) {}
TerminalCapture::~TerminalCapture() = default;
std::string capture_terminal_history(const std::string& raw) {
    Surface surface;
    surface.feed(raw.data(), raw.size());
    return surface.history();
}
void observe_terminal_output(const char* text, size_t size) {
    std::lock_guard<std::recursive_mutex> lock(display_mutex());
    if (current && !current->paused)
        current->surface.feed(text, size);
}
void pause_terminal_capture(bool paused) {
    std::lock_guard<std::recursive_mutex> lock(display_mutex());
    if (current)
        current->paused = paused;
}
TerminalSnapshot terminal_snapshot() {
    std::lock_guard<std::recursive_mutex> lock(display_mutex());
    if (!current)
        return {};
    return {current->surface.history(), current->earlier, current->surface.history(true)};
}
void align_terminal_cursor(int row) {
    std::lock_guard<std::recursive_mutex> lock(display_mutex());
    if (current)
        current->surface.align(row);
}
void set_earlier_terminal_history(std::string text) {
    std::lock_guard<std::recursive_mutex> lock(display_mutex());
    if (current)
        current->earlier = std::move(text);
}
} // namespace tui
