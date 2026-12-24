#include "util/allocator.hpp"
#include <cstdlib>
#include <cstring>
#ifdef __GLIBC__
#    include <malloc.h>
#endif

namespace nebula {
namespace {
const char* policy = "platform_default";
int configured_limit = 0;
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
