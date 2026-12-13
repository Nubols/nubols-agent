#pragma once
#include "json.hpp"

namespace nebula {
// Call once at startup, before creating worker threads. Explicit libc settings
// take precedence; other allocators/platforms retain their own behavior.
void configure_allocator();
void trim_process_memory();
nlohmann::json allocator_snapshot();
} // namespace nebula
