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
inline std::string prompt_marker() {
    if (!color_ok() || g_prompt_mode.load(std::memory_order_relaxed) == PromptMode::Default)
        return remote_prompt + "> ";
    return remote_prompt + std::string(prompt_color()) + "> " + kReset;
}

} // namespace tui
