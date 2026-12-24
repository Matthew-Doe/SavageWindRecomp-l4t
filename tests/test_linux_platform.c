#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "platform.h"

// Code around 6 MB of padding, so that the segment holds whole 2 MiB blocks.
__asm__(".text\n.globl huge_first\nhuge_first: .fill 3145728, 1, 0\n"
        ".globl huge_answer\nhuge_answer:\n"
#ifdef __aarch64__
        "mov w0, #42\nret\n"
#else
        "movl $42, %eax\nret\n"
#endif
        ".fill 3145728, 1, 0x5a\n.globl huge_last\nhuge_last:\n.p2align 4\n");
extern const uint8_t huge_first[], huge_last[];
int huge_answer(void);

static void check_huge_code(void) {
    size_t bytes = (size_t)(huge_last - huge_first);
    uint8_t *before = malloc(bytes);
    assert(before);
    memcpy(before, huge_first, bytes);
    assert(!plat_huge_code(before, 0));  // not code
    assert(huge_answer() == 42);
    size_t part = plat_huge_code((const void *)(uintptr_t)huge_answer, (3u << 20));
    assert(part == 0 || part == (2u << 20));  // whole blocks within the limit
    assert(!memcmp(before, huge_first, bytes) && huge_answer() == 42);
    size_t moved = plat_huge_code((const void *)(uintptr_t)huge_answer, 0);
    if (!moved) { puts("test_linux_platform: no huge pages here, code not moved"); free(before); return; }
    assert(moved >= (2u << 20) && moved % (2u << 20) == 0);
    assert(!memcmp(before, huge_first, bytes) && huge_answer() == 42);
    // The middle is private memory now, still readable and executable only.
    FILE *f = fopen("/proc/self/maps", "r");
    assert(f);
    char line[512], perms[5];
    unsigned long lo, hi, at = (unsigned long)(uintptr_t)huge_first + bytes / 2, inode;
    bool found = false;
    while (!found && fgets(line, sizeof line, f))
        found = sscanf(line, "%lx-%lx %4s %*x %*s %lu", &lo, &hi, perms, &inode) == 4 && lo <= at && at < hi;
    fclose(f);
    assert(found && !inode && !strcmp(perms, "r-xp") && hi - lo == moved);
    free(before);
}

bool SDL_SetLinuxThreadPriority(int64_t tid, int priority) { (void)tid, (void)priority; return false; }  // (no rtkit)

static int nice_of(int tid) { errno = 0; int n = getpriority(PRIO_PROCESS, (id_t)tid); assert(!errno); return n; }

// A service such as ananicy can set a new thread's priority too, between our call and the check. Try a few times.
static bool lowers(int tid, bool may_raise, int want) {
    for (int i = 0; i < 5; i++) {
        if (!plat_thread_important(tid, false, may_raise)) return false;
        if (nice_of(tid) == want) return true;
        usleep(20000);
    }
    return false;
}

static void *check_priority(void *lower_only) {
    int tid = (int)syscall(SYS_gettid);
    if (lower_only) {
        assert(!plat_thread_important(tid, true, false));
        assert(lowers(tid, false, 10));
        return NULL;
    }
    assert(!plat_thread_important(tid, false, true));  // (nobody knows yet whether raising works)
    bool raised = plat_thread_important(tid, true, true);
    assert(lowers(tid, true, raised ? 0 : 10));
    return NULL;
}

int main(void) {
    check_huge_code();
    pthread_t thread;
    for (int lower = 0; lower < 2; lower++) {
        assert(!pthread_create(&thread, NULL, check_priority, lower ? &thread : NULL));
        assert(!pthread_join(thread, NULL));
    }
    assert(nice_of((int)getpid()) != 10);  // only the threads that asked
    long page = sysconf(_SC_PAGESIZE);
    assert(page > 0);
    size_t bytes = (size_t)page * 3;
    uint8_t *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(map != MAP_FAILED);
    uint64_t lo = (uint64_t)(uintptr_t)map;
    uint64_t mid = lo + (uint64_t)page;
    uint64_t hi = mid + (uint64_t)page * 2;
    uint64_t a, e;

    assert(plat_committed_range(lo, hi, &a, &e) && a == lo && e == hi);
    assert(plat_protect(mid, (size_t)page, PLAT_PROT_NONE) == 0);
    assert(plat_committed_range(lo, hi, &a, &e) && a == lo && e == mid);
    assert(plat_committed_range(mid, hi, &a, &e) && a == mid + (uint64_t)page && e == hi);
    assert(!plat_committed_range(mid, mid + (uint64_t)page, &a, &e));
    assert(plat_protect(mid, (size_t)page, PLAT_PROT_RW) == 0);
    assert(plat_committed_range(lo, hi, &a, &e) && a == lo && e == hi);

    assert(!munmap(map, bytes));
    puts("test_linux_platform: ok");
    return 0;
}
