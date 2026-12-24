#include "util/allocator.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#ifdef __GLIBC__
#    include <malloc.h>
#endif

namespace nebula {
namespace {
const char* policy = "platform_default";
int configured_limit = 0;
constexpr long long kReleaseForMs = 10000, kReleaseEveryMs = 2000;
std::atomic<long long> release_until{0};

long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

void configure_allocator() {
#ifdef __GLIBC__
    const char* arenas = std::getenv("MALLOC_ARENA_MAX");
    const char* tunables = std::getenv("GLIBC_TUNABLES");
    if ((arenas && *arenas) || (tunables && std::strstr(tunables, "glibc.malloc.arena_max="))) {
        policy = "environment";
        return;
    }
    // Blocks of 1 MiB and more go straight back to the system when freed. By
    // default glibc raises that limit after the first large one (a long chat)
    // and then keeps the next ones.
    if (!std::getenv("MALLOC_MMAP_THRESHOLD_") && !(tunables && std::strstr(tunables, "glibc.malloc.mmap_threshold=")))
        mallopt(M_MMAP_THRESHOLD, 1024 * 1024);
    // Keep per-thread glibc arenas tight so worker threads don't each retain
    // multi-megabyte heaps in RSS. Explicit env settings still take precedence.
    if (mallopt(M_ARENA_MAX, 2)) {
        configured_limit = 2;
        policy = "nebula_default";
    }
#endif
}

void trim_process_memory() {
#ifdef __GLIBC__
    malloc_trim(0);
#endif
}

void note_heavy_load() {
    release_until = now_ms() + kReleaseForMs;
}

void release_memory_after_load() {
    static std::atomic<long long> last{0};
    const auto now = now_ms();
    if (now - last < kReleaseEveryMs || last >= release_until + kReleaseEveryMs)
        return;
    last = now;
    trim_process_memory();
}

nebula::Json allocator_snapshot() {
    nebula::Json result = {{"policy", policy}, {"configured_arena_limit", configured_limit}, {"statistics_supported", false}};
#ifdef __GLIBC__
#    if __GLIBC_PREREQ(2, 33)
    const auto info = mallinfo2();
    result["statistics_supported"] = true;
    result["arena_bytes"] = info.arena;
    result["arena_used_bytes"] = info.uordblks;
    result["arena_free_bytes"] = info.fordblks;
    result["mmap_bytes"] = info.hblkhd;
    // These are allocator bookkeeping, not resident pages or a leak verdict.
#    endif
#endif
    return result;
}
} // namespace nebula
