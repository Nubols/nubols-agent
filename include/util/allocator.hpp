#pragma once
#include "util/json.hpp"

namespace nebula {
// Call once at startup, before creating worker threads. Explicit libc settings
// take precedence; other allocators/platforms retain their own behavior.
void configure_allocator();
void trim_process_memory();
// Heavy work (a long chat, the usage records) was just loaded. What it frees in
// the next seconds goes back to the system from release_memory_after_load().
void note_heavy_load();
// Called about once a second by a background thread; does nothing when idle.
void release_memory_after_load();
nebula::Json allocator_snapshot();
} // namespace nebula
