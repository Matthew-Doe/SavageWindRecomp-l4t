#include <assert.h>
#include <stdio.h>

#include "cache.h"

static void check(uintptr_t addr, uint64_t size, uintptr_t line, uintptr_t first, uint64_t count) {
    CacheRange range = cache_range(addr, size, line);
    assert(range.first == first && range.count == count);
}

int main(void) {
    check(0x1000, 0, 64, 0x1000, 0);
    check(0x103f, 0, 64, 0x1000, 0);
    check(0x1000, 64, 64, 0x1000, 1);
    check(0x1001, 63, 64, 0x1000, 1);
    check(0x103f, 2, 64, 0x1000, 2);
    check(0x1000, 65, 64, 0x1000, 2);
    check(0x1001, 128, 64, 0x1000, 3);
    check(0x103f, 2, 128, 0x1000, 1);
    check(UINTPTR_MAX - 64, 65, 64, UINTPTR_MAX - 127, 2);
    puts("PASS cache flush ranges");
}
