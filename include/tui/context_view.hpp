#pragma once
#include "util/json.hpp"
namespace tui {
// Pure presentation of a runtime context snapshot; does not read session state.
void render_context(const nebula::Json& snapshot);
} // namespace tui
