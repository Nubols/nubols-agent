#pragma once
#include <atomic>
// Process shutdown is distinct from per-run flags.
extern std::atomic<bool> g_stop;
