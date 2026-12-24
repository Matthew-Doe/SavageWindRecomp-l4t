// Linux single-owner diagnostic. Caller must exclude logical aliases, and
// guest threads too unless the loan is live. Replacing the mapping transfers
// the guest range to the supplied DMA-BUF without retaining an original or
// rollback VMA. A live loan swaps the pages under running threads.
#pragma once
#include "client.h"
#include "guest_swap.h"
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define LF_GUEST_REPLACE_CHUNK 65536u

struct guest_loan_profile {
    uint64_t validate_ns, map_ns, copy_ns, remap_ns;
    bool maps_scanned;
};

static uint64_t guest_loan_now(void) {
    struct timespec ts;
    return clock_gettime(CLOCK_MONOTONIC, &ts) == 0 ?
           (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec : 0;
}

struct guest_loan {
    uintptr_t base, extent, protected_base, protected_size;
    uintptr_t address;
    size_t bytes;
    bool skip_earlier_vmas;
    bool live; // guest threads keep running
    struct guest_loan_profile *profile;
};

#ifdef LANDFALL_MEMORY_TEST
static size_t guest_test_fail_after = (size_t)-1;
static int guest_test_fail_mremap;
static unsigned guest_test_maps_scans;
#endif

// Reading all of /proc/self/maps takes about 10 ms once the game has thousands
// of mappings, for buffers that are mostly 16 KB. Ask about these pages only.
// Returns true when every page is proven private and writable. False means
// unproven, so scan the maps instead. Unless live, the caller has paused the
// guest.
// Documentation/vm/pagemap.txt: bit 63 present, bit 61 file or shared anonymous,
// bit 56 mapped exactly once. The zero page has only the first.
#define GUEST_PAGE_PRESENT (UINT64_C(1) << 63)
#define GUEST_PAGE_FILE (UINT64_C(1) << 61)
#define GUEST_PAGE_ONCE (UINT64_C(1) << 56)
enum { GUEST_PAGE_BATCH = 256 };

static bool guest_pages_read(int fd, uintptr_t addr, uint64_t *entry, size_t count) {
    ssize_t bytes = (ssize_t)(count * sizeof *entry);
    return pread(fd, entry, (size_t)bytes, (off_t)(addr / 4096 * sizeof *entry)) == bytes;
}

// Whether an atomic access to each of these pages is safe, found out by reading
// only. On write-combined memory the Tegra X1 raises an SError and the kernel
// repeats the access forever. nvmap pages count as file pages, but only after
// the first access, so have the kernel read every page not known to be private
// and look again. That read fails on pages without a struct page.
static bool guest_pages_anonymous(int fd, uintptr_t addr, size_t count) {
    uint64_t entry[GUEST_PAGE_BATCH], sink[GUEST_PAGE_BATCH];
    struct iovec page[GUEST_PAGE_BATCH];
    size_t unknown = 0;
    if (!guest_pages_read(fd, addr, entry, count)) return false;
    for (size_t i = 0; i < count; i++) {
        if (entry[i] & GUEST_PAGE_FILE) return false;
        if (!(entry[i] & GUEST_PAGE_ONCE))
            page[unknown++] = (struct iovec){(void *)(addr + i * 4096), sizeof sink[0]};
    }
    if (!unknown) return true;
    struct iovec into = {sink, unknown * sizeof sink[0]};
    if (process_vm_readv(getpid(), &into, 1, page, unknown, 0) != (ssize_t)into.iov_len ||
        !guest_pages_read(fd, addr, entry, count)) return false;
    for (size_t i = 0; i < count; i++)
        if ((entry[i] & (GUEST_PAGE_PRESENT | GUEST_PAGE_FILE)) != GUEST_PAGE_PRESENT) return false;
    return true;
}

// Write one word of each page onto itself. Unlike a store, this reports a hole
// or a read-only page as an error. It also gives pages the game never wrote
// their own memory, which proves them private.
static bool guest_pages_own(uintptr_t addr, size_t count, bool live) {
    if (live) return guest_swap_touch(addr, count); // a copy could undo another thread's store
    struct iovec word[GUEST_PAGE_BATCH];
    for (size_t i = 0; i < count; i++) word[i] = (struct iovec){(void *)(addr + i * 4096), 8};
    return process_vm_writev(getpid(), word, count, word, count, 0) == (ssize_t)(count * 8);
}

static bool guest_pages_private(uintptr_t addr, size_t n, bool live) {
    if (sysconf(_SC_PAGESIZE) != 4096) return false;
    int fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = true;
    for (size_t done = 0; ok && done < n; done += GUEST_PAGE_BATCH * 4096) {
        uint64_t entry[GUEST_PAGE_BATCH];
        size_t count = (n - done) / 4096;
        if (count > GUEST_PAGE_BATCH) count = GUEST_PAGE_BATCH;
        ok = guest_pages_anonymous(fd, addr + done, count) && guest_pages_own(addr + done, count, live) &&
             guest_pages_read(fd, addr + done, entry, count);
        for (size_t i = 0; ok && i < count; i++)
            ok = (entry[i] & (GUEST_PAGE_PRESENT | GUEST_PAGE_FILE | GUEST_PAGE_ONCE)) ==
                 (GUEST_PAGE_PRESENT | GUEST_PAGE_ONCE);
    }
    close(fd);
    return ok;
}

static bool guest_maps_private(uintptr_t addr, size_t n, bool skip_earlier_vmas);

static int guest_acquire(void *ctx, uintptr_t addr, size_t n) {
    struct guest_loan *g = ctx;
    if (!g || g->address || !n || ((addr | n) & 4095) || addr < g->base || n > g->extent ||
        addr - g->base > g->extent - n || addr > UINTPTR_MAX - n ||
        (addr < g->protected_base ? g->protected_base - addr < n :
         addr - g->protected_base < g->protected_size)) return 0;
    uint64_t start = g->profile ? guest_loan_now() : 0;
    bool fast = guest_pages_private(addr, n, g->live);
    bool ok = fast || guest_maps_private(addr, n, g->skip_earlier_vmas);
    if (g->profile) {
        g->profile->validate_ns = guest_loan_now() - start;
        g->profile->maps_scanned = !fast;
    }
    if (!ok) return 0;
    g->address = addr;
    g->bytes = n;
    return 1;
}

static bool guest_maps_private(uintptr_t addr, size_t n, bool skip_earlier_vmas) {
#ifdef LANDFALL_MEMORY_TEST
    guest_test_maps_scans++;
#endif
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return false;
    char *line = NULL, perms[5];
    size_t capacity = 0;
    uintptr_t end = addr + n, covered = addr;
    while (covered < end && getline(&line, &capacity, maps) >= 0) {
        if (skip_earlier_vmas) {
            // A preceding VMA cannot contribute to coverage. Keep the full
            // parser and ownership check for every possible overlap.
            const char *dash = strchr(line, '-');
            if (dash) {
                char *after;
                unsigned long limit = strtoul(dash + 1, &after, 16);
                if (after > dash + 1 && *after == ' ' && limit <= covered) continue;
            }
        }
        unsigned long lo, hi, offset, inode;
        unsigned major, minor;
        int consumed = 0;
        if (sscanf(line, "%lx-%lx %4s %lx %x:%x %lu %n", &lo, &hi, perms,
                   &offset, &major, &minor, &inode, &consumed) != 7) continue;
        if (hi <= covered) continue;
        char *tail = line + consumed;
        while (*tail == ' ' || *tail == '\t') tail++;
        // A restored heap slice can abut another anonymous VMA.
        if (lo > covered || strcmp(perms, "rw-p") || offset || major || minor || inode ||
            (*tail && *tail != '\n' && *tail != '\r'))
            break;
        covered = hi;
    }
    free(line);
    fclose(maps);
    return covered >= end;
}

// Copy and swap while guest threads run. Consumes mapping on success.
static bool guest_swap_live(unsigned char *mapping, uintptr_t addr, size_t n, uint64_t *copied_at) {
    // Get the new pages first to keep the read-only time short.
    for (size_t i = 0; i < n; i += 4096) ((volatile unsigned char *)mapping)[i] = 0;
    if (!guest_swap_begin(addr, n)) return false;
    // Nobody can store to the range now. Reads still see the old pages.
    memcpy(mapping, (void *)addr, n);
    if (copied_at) *copied_at = guest_loan_now();
    // The kernel does this under one mmap_sem, so no thread sees a hole.
    // After a failure the old pages may be gone while threads use them.
    if (mremap(mapping, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)addr) != (void *)addr) {
        dprintf(2, "[landfall] page swap failed at %#lx, %zu bytes: errno %d\n", (unsigned long)addr, n, errno);
        abort();
    }
    guest_swap_end();
    return true;
}

static int guest_replace(void *ctx, int fd, uintptr_t addr, size_t n) {
    struct guest_loan *g = ctx;
    if (!g || fd < 0 || !n || ((addr | n) & 4095) || addr > UINTPTR_MAX - n ||
        g->address != addr || g->bytes != n) return 0;
    uint64_t start = g->profile ? guest_loan_now() : 0;
    unsigned char *mapping = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapping == MAP_FAILED) return 0;
    uint64_t mapped = g->profile ? guest_loan_now() : 0;
    if (g->profile) g->profile->map_ns = mapped - start;
    if (g->live) {
        uint64_t copied_at = 0;
        if (!guest_swap_live(mapping, addr, n, g->profile ? &copied_at : NULL)) {
            munmap(mapping, n);
            return 0;
        }
        if (g->profile) {
            g->profile->copy_ns = copied_at - mapped; // with the protection
            g->profile->remap_ns = guest_loan_now() - copied_at;
        }
        return 1;
    }
    unsigned char *guest = (unsigned char *)addr;
    size_t copied = 0;
    while (copied < n) {
#ifdef LANDFALL_MEMORY_TEST
        if (copied >= guest_test_fail_after) {
            memcpy(guest, mapping, copied);
            munmap(mapping, n);
            return 0;
        }
#endif
        size_t chunk = n - copied;
        if (chunk > LF_GUEST_REPLACE_CHUNK) chunk = LF_GUEST_REPLACE_CHUNK;
        memcpy(mapping + copied, guest + copied, chunk);
        copied += chunk;
        if (madvise(guest + copied - chunk, chunk, MADV_DONTNEED)) {
            memcpy(guest, mapping, copied);
            munmap(mapping, n);
            return 0;
        }
    }
#ifdef LANDFALL_MEMORY_TEST
    if (guest_test_fail_mremap) {
        void *restored = mmap((void *)addr, n, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (restored != (void *)addr) abort();
        memcpy(guest, mapping, n);
        munmap(mapping, n);
        return 0;
    }
#endif
    uint64_t copied_at = g->profile ? guest_loan_now() : 0;
    if (g->profile) g->profile->copy_ns = copied_at - mapped;
    void *moved = mremap(mapping, n, n, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)addr);
    if (g->profile) g->profile->remap_ns = guest_loan_now() - copied_at;
    if (moved == (void *)addr) return 1;
    if (moved != MAP_FAILED) abort();
    // The kernel may unmap the destination before a later mremap failure.
    // Restore an anonymous VMA from the complete temporary DMA-BUF mapping.
    void *restored = mmap((void *)addr, n, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (restored != (void *)addr) abort();
    memcpy(guest, mapping, n);
    munmap(mapping, n);
    return 0;
}

// Call after retiring the DMA-BUF. Unless live, guest threads are excluded.
static bool guest_restore_private_range(uintptr_t addr, size_t bytes, bool live) {
    void *copy = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (copy == MAP_FAILED) return false;
    if (live) {
        if (guest_swap_live(copy, addr, bytes, NULL)) return true;
        munmap(copy, bytes);
        return false;
    }
    memcpy(copy, (void *)addr, bytes);
    void *restored = mremap(copy, bytes, bytes, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)addr);
    if (restored == (void *)addr) return true;
    if (restored != MAP_FAILED) abort();

    // mremap can remove the destination before reporting failure.
    restored = mmap((void *)addr, bytes, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    if (restored != (void *)addr) abort();
    memcpy(restored, copy, bytes);
    return munmap(copy, bytes) == 0;
}

static void guest_release(void *ctx) {
    struct guest_loan *g = ctx;
    g->address = g->bytes = 0;
}

__attribute__((unused)) static struct lf_guest_memory guest_memory(struct guest_loan *g) {
    return (struct lf_guest_memory){
        .ctx = g, .acquire = guest_acquire, .replace = guest_replace, .release = guest_release
    };
}
