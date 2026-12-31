#pragma once

#include <string>

// Whether a command may do more than its first words say: run a second
// command, write a file, expand something, or stay unfinished. Such a command
// is never run without asking, however harmless its first words are.

inline bool posix_shell_control(const std::string& cmd) {
    bool single = false;
    bool dbl = false;
    bool escape = false;
    for (std::size_t i = 0; i < cmd.size(); ++i) {
        const char ch = cmd[i];
        if (escape) {
            escape = false;
            continue;
        }
        if (ch == '\\' && !single) {
            escape = true;
            continue;
        }
        if (ch == '\'' && !dbl) {
            single = !single;
            continue;
        }
        if (ch == '"' && !single) {
            dbl = !dbl;
            continue;
        }
        if (single)
            continue;
        if (ch == '`' || ch == '\n' || ch == '\r')
            return true;
        if (ch == '$' && i + 1 < cmd.size() && cmd[i + 1] == '(')
            return true;
        if (!dbl && (ch == ';' || ch == '|' || ch == '&' || ch == '<' || ch == '>'))
            return true;
    }
    return single || dbl || escape;
}

// PowerShell differs where it matters: a backslash escapes nothing, so
// `ls C:\;del x` is two commands; `echo (del x)` runs what is in parentheses;
// and typographic quotes open and close strings like the plain ones.
inline bool powershell_control(const std::string& cmd) {
    bool single = false;
    bool dbl = false;
    for (std::size_t i = 0; i < cmd.size(); ++i) {
        const char ch = cmd[i];
        if (cmd.compare(i, 2, "\xE2\x80") == 0) // typographic quotes and dashes
            return true;
        // A network path: opening it signs in to whatever computer it names.
        const auto slash = [](char c) {
            return c == '/' || c == '\\';
        };
        if (slash(ch) && i + 1 < cmd.size() && slash(cmd[i + 1])) {
            const std::string before = cmd.substr(0, i);
            const auto ends_with = [&](const std::string& end) {
                return before.size() >= end.size() && before.compare(before.size() - end.size(), end.size(), end) == 0;
            };
            if (!ends_with("http:") && !ends_with("https:"))
                return true;
            ++i;
            continue;
        }
        if (ch == '\'' && !dbl) {
            single = !single;
            continue;
        }
        if (single)
            continue;
        if (ch == '`' || ch == '$' || ch == '\n' || ch == '\r')
            return true;
        if (ch == '"') {
            dbl = !dbl;
            continue;
        }
        if (!dbl && std::string(";|&<>(){}@").find(ch) != std::string::npos)
            return true;
    }
    return single || dbl;
}
