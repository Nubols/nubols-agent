#pragma once
#include "linenoise.h"
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace tui {

// A logical styled document, independent of terminal width and cursor position.
// Markdown rewinds edit this document, never already printed terminal rows.
class LiveDocument {
    struct Cell {
        uint32_t code;
        uint16_t style;
        uint8_t width;
        uint8_t unused = 0;
    };
    std::vector<std::vector<Cell>> lines_{{}};
    size_t position_ = 0;
    std::vector<std::string> styles_{""};
    std::map<std::string, uint16_t> ids_{{"", 0}};
    std::string style_, pending_;
    uint16_t style_id_ = 0;

    // Lines before lines_.back() are immutable once a newline terminates them,
    // so wrap-caching finalized lines keeps streaming redraws O(1) per chunk.
    mutable size_t cached_width_ = 0;
    mutable size_t cached_final_lines_ = 0;
    mutable size_t cached_final_rows_ = 0;
    mutable std::vector<std::string> cached_rows_;

    static void append_utf8(std::string& s, uint32_t code) {
        if (code < 128)
            s += char(code);
        else if (code < 2048) {
            s += char(0xc0 | (code >> 6));
            s += char(0x80 | (code & 63));
        } else if (code < 65536) {
            s += char(0xe0 | (code >> 12));
            s += char(0x80 | ((code >> 6) & 63));
            s += char(0x80 | (code & 63));
        } else {
            s += char(0xf0 | (code >> 18));
            s += char(0x80 | ((code >> 12) & 63));
            s += char(0x80 | ((code >> 6) & 63));
            s += char(0x80 | (code & 63));
        }
    }
    void put(uint32_t code, size_t width) {
        auto& line = lines_.back();
        Cell cell{code, style_id_, static_cast<uint8_t>(width), 0};
        if (position_ < line.size())
            line[position_] = cell;
        else
            line.push_back(cell);
        ++position_;
    }
    void sgr(const std::string& parameters) {
        if (parameters.empty() || parameters == "0")
            style_.clear();
        else {
            const std::string code = "\033[" + parameters + "m";
            const auto old = style_.find(code);
            if (old != std::string::npos)
                style_.erase(old, code.size());
            style_ += code;
        }
        auto found = ids_.find(style_);
        if (found == ids_.end()) {
            if (styles_.size() >= 65535) {
                style_.clear();
                style_id_ = 0;
                return;
            }
            style_id_ = static_cast<uint16_t>(styles_.size());
            ids_.emplace(style_, style_id_);
            styles_.push_back(style_);
        } else
            style_id_ = found->second;
    }

public:
    void feed(const std::string& text) {
        const std::string input = pending_ + text;
        pending_.clear();
        for (size_t i = 0; i < input.size();) {
            const unsigned char ch = input[i];
            if (ch == 27 && i + 1 == input.size()) {
                pending_ = input.substr(i);
                break;
            }
            if (ch == 27 && i + 1 < input.size() && input[i + 1] == '[') {
                size_t end = i + 2;
                while (end < input.size() && !(input[end] >= '@' && input[end] <= '~'))
                    ++end;
                if (end == input.size()) {
                    pending_ = input.substr(i);
                    break;
                }
                const std::string parameters = input.substr(i + 2, end - i - 2);
                const size_t count = parameters.empty() ? 1 : std::strtoul(parameters.c_str(), nullptr, 10);
                if (input[end] == 'm')
                    sgr(parameters);
                else if (input[end] == 'D') {
                    size_t remaining = count;
                    while (position_ && remaining) {
                        const auto width = lines_.back()[--position_].width;
                        remaining -= std::min(remaining, size_t(width));
                    }
                } else if (input[end] == 'K')
                    lines_.back().resize(position_);
                i = end + 1;
                continue;
            }
            if (ch == '\r') {
                position_ = 0;
                ++i;
                continue;
            }
            if (ch == '\n') {
                lines_.push_back({});
                position_ = 0;
                ++i;
                continue;
            }
            if (ch == '\t') {
                size_t column = 0;
                for (size_t j = 0; j < position_; ++j)
                    column += lines_.back()[j].width;
                for (size_t n = 8 - column % 8; n; --n)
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
    }

    // Explicit wrapping, with no terminal autowrap or cursor rewinds involved.
    const std::vector<std::string>& rows_view(size_t width) const {
        width = std::max(size_t(2), width);
        if (cached_width_ != width) {
            cached_rows_.clear();
            cached_final_lines_ = 0;
            cached_final_rows_ = 0;
            cached_width_ = width;
        } else {
            cached_rows_.resize(cached_final_rows_);
        }
        for (size_t l = cached_final_lines_; l < lines_.size(); ++l) {
            const auto& line = lines_[l];
            std::string row;
            size_t column = 0;
            int style = -1;
            for (const auto& cell : line) {
                if (cell.width && column + cell.width > width) {
                    row += "\033[0m";
                    cached_rows_.push_back(std::move(row));
                    row.clear();
                    column = 0;
                    style = -1;
                }
                if (style != cell.style) {
                    row += "\033[0m";
                    row += styles_[cell.style];
                    style = cell.style;
                }
                append_utf8(row, cell.code);
                column += cell.width;
            }
            row += "\033[0m";
            cached_rows_.push_back(std::move(row));
            if (l + 1 < lines_.size()) {
                cached_final_lines_ = l + 1;
                cached_final_rows_ = cached_rows_.size();
            }
        }
        return cached_rows_;
    }
    std::vector<std::string> rows(size_t width) const {
        return rows_view(width);
    }
    std::pair<size_t, size_t> cursor(size_t width) const {
        width = std::max(size_t(2), width);
        size_t row = 0, column = 0;
        for (size_t l = 0; l < lines_.size(); ++l) {
            const size_t end = l + 1 == lines_.size() ? position_ : lines_[l].size();
            for (size_t i = 0; i < end; ++i) {
                const auto cells = lines_[l][i].width;
                if (cells && column + cells > width) {
                    ++row;
                    column = 0;
                }
                column += cells;
            }
            if (l + 1 < lines_.size()) {
                ++row;
                column = 0;
            }
        }
        if (column == width) {
            ++row;
            column = 0;
        }
        return {row, column};
    }
    std::string committed(bool trim_trailing = false) const {
        size_t count = lines_.size();
        if (trim_trailing)
            while (count && lines_[count - 1].empty())
                --count;
        if (!count)
            return "";
        std::string output;
        int style = -1;
        for (size_t l = 0; l < count; ++l) {
            for (const auto& cell : lines_[l]) {
                if (style != cell.style) {
                    output += "\033[0m";
                    output += styles_[cell.style];
                    style = cell.style;
                }
                append_utf8(output, cell.code);
            }
            if (l + 1 < count) {
                output += "\033[0m\r\n";
                style = -1;
            }
        }
        if (!lines_[count - 1].empty())
            output += "\033[0m\r\n";
        return output;
    }
    bool trailing_empty() const {
        return lines_.size() > 1 && lines_.back().empty();
    }
};

// Store the top visible row while reviewing history, rather than an offset
// from the changing bottom. New streaming rows cannot pull the reader forward.
class LiveViewport {
    size_t begin_ = 0, capacity_ = 0, total_ = 0;
    bool following_ = true;

public:
    void update(size_t total, size_t capacity) {
        total_ = total;
        capacity_ = capacity;
        const size_t bottom = total > capacity ? total - capacity : 0;
        begin_ = following_ ? bottom : std::min(begin_, bottom);
    }
    void move(int direction, size_t lines) {
        const size_t bottom = total_ > capacity_ ? total_ - capacity_ : 0;
        if (direction < 0)
            begin_ -= std::min(begin_, lines);
        else
            begin_ += std::min(bottom - begin_, lines);
        following_ = begin_ == bottom;
    }
    void follow() {
        following_ = true;
        update(total_, capacity_);
    }
    bool following() const {
        return following_;
    }
    size_t begin() const {
        return begin_;
    }
    size_t end() const {
        return std::min(total_, begin_ + capacity_);
    }
};

inline std::string live_plain(const std::string& text) {
    std::string result;
    for (unsigned char byte : text)
        if (byte >= 32 || byte == '\n' || byte == '\t')
            result += char(byte);
    return result;
}

} // namespace tui
