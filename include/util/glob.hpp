#pragma once

#include <string_view>

namespace nebula::util {

// Portable fnmatch-compatible glob matching (*, ?, [abc], [!abc], [a-z]).
// When `pathname` is true (like FNM_PATHNAME), wildcards do not match '/'.
inline bool glob_match(std::string_view pattern, std::string_view text, bool pathname = false) {
    std::size_t p = 0, t = 0;
    std::size_t star_p = std::string_view::npos, star_t = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] == '?') {
            if (pathname && text[t] == '/')
                return false;
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star_p = p++;
            star_t = t;
        } else if (p < pattern.size() && pattern[p] == '[') {
            const std::size_t start = p + 1;
            std::size_t end = start;
            if (end < pattern.size() && (pattern[end] == '!' || pattern[end] == '^'))
                ++end;
            if (end < pattern.size() && pattern[end] == ']')
                ++end;
            while (end < pattern.size() && pattern[end] != ']')
                ++end;
            if (end < pattern.size() && !(pathname && text[t] == '/')) {
                const bool negate = pattern[start] == '!' || pattern[start] == '^';
                std::size_t i = negate ? start + 1 : start;
                bool matched = false;
                while (i < end) {
                    if (i + 2 < end && pattern[i + 1] == '-') {
                        if (text[t] >= pattern[i] && text[t] <= pattern[i + 2])
                            matched = true;
                        i += 3;
                    } else {
                        if (text[t] == pattern[i])
                            matched = true;
                        ++i;
                    }
                }
                if (matched != negate) {
                    p = end + 1;
                    ++t;
                    continue;
                }
            }
            if (star_p != std::string_view::npos && !(pathname && text[star_t] == '/')) {
                p = star_p + 1;
                t = ++star_t;
            } else {
                return false;
            }
        } else if (p < pattern.size() && pattern[p] == text[t]) {
            ++p;
            ++t;
        } else if (star_p != std::string_view::npos && !(pathname && text[star_t] == '/')) {
            p = star_p + 1;
            t = ++star_t;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}

} // namespace nebula::util
