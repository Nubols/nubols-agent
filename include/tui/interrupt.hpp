#pragma once

#include <atomic>

namespace tui {

// Set by signals. Quit leaves Nubols; interrupt stops what the open chat is doing.
inline std::atomic<bool> quit{false};
inline std::atomic<bool> interrupt{false};

inline bool interrupted() {
    return quit.load() || interrupt.load();
}

} // namespace tui
