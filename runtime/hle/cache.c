// nn::os::FlushDataCache. Guest addresses are host addresses.
#include "../cache.h"
#include "../hle.h"

#ifdef SW_LANDFALL_BUILD
#include <stdatomic.h>

static _Atomic uint64_t flush_calls, flush_bytes;
static unsigned frames, active_frames;
static uint64_t interval_calls;

RT_ON_RESET(cache_reset) {
    flush_calls = flush_bytes = 0;
    frames = active_frames = 0;
    interval_calls = 0;
}

// Serialized by the presenter or the direct VI queue. Count intervals with at least one flush so
// a burst during loading cannot masquerade as flushing on every frame.
void cache_flush_frame(void) {
    uint64_t calls = atomic_exchange_explicit(&flush_calls, 0, memory_order_relaxed);
    if (calls) active_frames++;
    interval_calls += calls;
    if (++frames < 300) return;
    uint64_t bytes = atomic_exchange_explicit(&flush_bytes, 0, memory_order_relaxed);
    LOG("[landfall] FlushDataCache calls=%llu bytes=%llu frames_with_flush=%u/%u\n",
        (unsigned long long)interval_calls, (unsigned long long)bytes, active_frames, frames);
    frames = active_frames = 0;
    interval_calls = 0;
}
#endif

void hle__ZN2nn2os14FlushDataCacheEPKvm(Cpu *c) {
#ifdef __aarch64__
    uint64_t size = c->x[1];
    if (!size) return;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t line = 4u << ((ctr >> 16) & 15);  // DminLine is log2(words)
    CacheRange range = cache_range(c->x[0], size, line);
    for (uint64_t i = 0; i < range.count; i++)
        __asm__ volatile("dc civac, %0" :: "r"(range.first + i * line) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
#ifdef SW_LANDFALL_BUILD
    atomic_fetch_add_explicit(&flush_bytes, size, memory_order_relaxed);
    atomic_fetch_add_explicit(&flush_calls, 1, memory_order_relaxed);
#endif
#else
    (void)c;
#endif
}
