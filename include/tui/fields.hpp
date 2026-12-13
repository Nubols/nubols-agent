#pragma once
#include "linenoise.h"
#include "tui/colors.hpp"
#include <algorithm>
#include <iostream>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

namespace tui {
inline size_t field_columns() {
    winsize size{};
    return ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_col ? size.ws_col : 80;
}
inline std::string field_value(const std::string& text) {
    return std::string(c(kWhite)) + text + c(kReset);
}
inline std::string colored_field(const std::string& text, const char* color) {
    return std::string(c(color)) + text + c(kReset);
}
inline size_t field_width(const std::string& text) {
    size_t width = 0;
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '\033') {
            const size_t end = text.find('m', i);
            if (end != std::string::npos) {
                i = end + 1;
                continue;
            }
        }
        const auto ch = static_cast<unsigned char>(text[i]);
        const size_t length = std::min(text.size() - i, size_t(ch < 128 ? 1 : ch < 224 ? 2 : ch < 240 ? 3 : 4));
        width += linenoiseDisplayWidth(text.data() + i, length);
        i += length;
    }
    return width;
}
// Gray labels, white values, and separators that wrap between complete fields.
// Fields may supply their own semantic colors, for example ON/OFF or percentages.
inline void print_fields(const std::string& name, const std::vector<std::string>& fields, size_t indent = 10) {
    indent = std::max(indent, field_width(name) + 1);
    const size_t columns = field_columns();
    std::cout << c(kGray) << name << c(kReset) << std::string(indent - field_width(name), ' ');
    size_t used_columns = indent;
    bool first = true;
    for (const auto& field : fields) {
        const size_t width = field_width(field);
        if (!first) {
            if (used_columns + 3 + width > columns) {
                std::cout << "\n" << std::string(indent, ' ');
                used_columns = indent;
            } else {
                std::cout << c(kGray) << " · " << c(kReset);
                used_columns += 3;
            }
        }
        std::cout << field;
        used_columns += width;
        first = false;
    }
    std::cout << c(kReset) << "\n";
}
inline void print_field(const std::string& name, const std::string& value) {
    print_fields(name, {field_value(value)});
}
inline void print_status(const std::string& label, const std::string& value, const std::string& detail = "",
                         const char* color = kWhite) {
    std::vector<std::string> fields = {colored_field(value, color)};
    if (!detail.empty())
        fields.push_back(colored_field(detail, kGray));
    print_fields(label, fields, 0);
}
inline std::string format_duration(long long total_seconds) {
    if (total_seconds < 0)
        total_seconds = 0;
    const long long hours = total_seconds / 3600;
    const long long minutes = (total_seconds % 3600) / 60;
    const long long secs = total_seconds % 60;
    std::string out;
    if (hours > 0)
        out += std::to_string(hours) + "h ";
    if (hours > 0 || minutes > 0)
        out += std::to_string(minutes) + "m ";
    out += std::to_string(secs) + "s";
    return out;
}
} // namespace tui
