#pragma once

#include "tui/colors.hpp"

#include <atomic>
#include <string>

namespace tui {

// The composer's "> " shows the active chat's security mode at a glance:
// light green in sandbox mode, light red in full (unsafe) mode, and the
// terminal's normal foreground in default mode.
enum class PromptMode { Default, Sandbox, Full };
inline std::atomic<PromptMode> g_prompt_mode{PromptMode::Default};

// `mode` as the runtime names it.
inline void set_prompt_mode(const std::string& mode) {
    g_prompt_mode.store(mode == "sandbox" ? PromptMode::Sandbox
                        : mode == "full"  ? PromptMode::Full
                                          : PromptMode::Default,
                        std::memory_order_relaxed);
}

inline const char* prompt_color() {
    switch (g_prompt_mode.load(std::memory_order_relaxed)) {
    case PromptMode::Sandbox:
        return "\033[38;5;120m"; // light green
    case PromptMode::Full:
        return "\033[38;5;210m"; // light red
    case PromptMode::Default:
        break;
    }
    return kPrompt;
}

// "> " for linenoise and redraws; colored only when colors are enabled.
// Default mode keeps the plain marker, exactly as before.
inline std::string remote_prompt;
inline std::string prompt_header_line;

inline std::string sanitize_prompt_field(std::string value) {
    for (auto& ch : value)
        if (static_cast<unsigned char>(ch) < 32 || ch == 127)
            ch = '?';
    return value;
}

inline std::string shorten_local_home(const std::string& path) {
    const char* home = std::getenv("HOME");
    if (!home || !*home)
        return path;
    const std::string prefix(home);
    if (path == prefix)
        return "~";
    if (path.size() > prefix.size() && path.rfind(prefix, 0) == 0 && path[prefix.size()] == '/')
        return "~" + path.substr(prefix.size());
    return path;
}

inline void set_prompt_header(const std::string& remote, const std::string& cwd, const std::string& agent,
                              const std::string& model_title, const std::string& effort) {
    const std::string clean_cwd = sanitize_prompt_field(cwd);
    const std::string clean_remote = sanitize_prompt_field(remote);
    const std::string display_remote = clean_remote == "cloud" ? "Cloud" : clean_remote;
    remote_prompt = display_remote.empty() ? "" : display_remote + " " + clean_cwd;
    const std::string display_cwd = display_remote.empty() ? shorten_local_home(clean_cwd) : clean_cwd;
    std::string line;
    if (!display_remote.empty())
        line += std::string(c(kBlue)) + display_remote + " " + c(kGray) + display_cwd;
    else if (!display_cwd.empty())
        line += std::string(c(kBlue)) + display_cwd;
    auto append_meta = [&](const std::string& value, const char* color = kGray) {
        if (value.empty())
            return;
        if (!line.empty())
            line += std::string(c(kGray)) + " · ";
        line += std::string(c(color)) + value;
    };
    if (!agent.empty() && agent != "default" && agent != "Default")
        append_meta(agent, kLightGray);
    append_meta(model_title, kGray);
    append_meta(effort, kGray);
    if (!line.empty())
        line += c(kReset);
    prompt_header_line = std::move(line);
}

inline const std::string& prompt_header() {
    return prompt_header_line;
}

inline std::string prompt_marker() {
    if (!color_ok() || g_prompt_mode.load(std::memory_order_relaxed) == PromptMode::Default)
        return "> ";
    return std::string(prompt_color()) + "> " + kReset;
}

} // namespace tui
