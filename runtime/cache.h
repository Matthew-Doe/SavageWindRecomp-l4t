#pragma once
#include <stdint.h>

typedef struct {
    uintptr_t first;
    uint64_t count;
} CacheRange;

// Count both partially covered lines. Using the last byte also works when the
// range ends at the top of the address space.
static inline CacheRange cache_range(uintptr_t addr, uint64_t size, uintptr_t line) {
    uintptr_t first = addr & ~(line - 1);
    if (!size) return (CacheRange){first, 0};
    uintptr_t last = addr + (size - 1);
    return (CacheRange){first, (last - first) / line + 1};
}

void cache_flush_frame(void);
