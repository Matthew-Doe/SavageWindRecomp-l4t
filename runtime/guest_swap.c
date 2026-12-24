// See guest_swap.h.
#ifdef SW_LANDFALL_BUILD
#define _GNU_SOURCE
#include "guest_swap.h"
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <setjmp.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t swap_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t swap_seq;  // odd while a range is being swapped
static _Atomic uintptr_t swap_lo, swap_hi;

// Called from the signal handler, so only the raw system call. False after two seconds.
static bool wait_past(uint32_t seq) {
    struct timespec step = {.tv_nsec = 10000000}, start, now;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (swap_seq == seq) {
        syscall(SYS_futex, &swap_seq, FUTEX_WAIT_PRIVATE, seq, &step, NULL, 0);
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec - start.tv_sec > 2) return swap_seq != seq;
    }
    return true;
}

bool guest_swap_begin(uintptr_t addr, size_t bytes) {
    pthread_mutex_lock(&swap_lock);
    swap_lo = addr;
    swap_hi = addr + bytes;
    swap_seq++;  // before the protection, so no fault can miss it
    if (!mprotect((void *)addr, bytes, PROT_READ)) return true;
    // A hole can leave the pages before it read-only.
    int error = errno;
    mprotect((void *)addr, bytes, PROT_READ | PROT_WRITE);
    guest_swap_end();
    errno = error;
    return false;
}

void guest_swap_end(void) {
    swap_seq++;
    syscall(SYS_futex, &swap_seq, FUTEX_WAKE_PRIVATE, INT32_MAX, NULL, NULL, 0);
    pthread_mutex_unlock(&swap_lock);
}

void guest_swap_block(void) { pthread_mutex_lock(&swap_lock); }
void guest_swap_unblock(void) { pthread_mutex_unlock(&swap_lock); }

static __thread sigjmp_buf touch_failed;
static __thread volatile uintptr_t touching;

// Not with FUTEX_WAKE_OP: before Linux 5.1 arm64 returns the word itself as the result, so a negative one looks like
// an error, and -EFAULT in memory makes the kernel repeat the add forever (fixed by 045afc24124d).
bool guest_swap_touch(uintptr_t addr, size_t pages) {
    if (sigsetjmp(touch_failed, 1)) {
        touching = 0;
        return false;
    }
    for (size_t i = 0; i < pages; i++) {
        uint32_t *word = (uint32_t *)(addr + i * 4096);
        touching = (uintptr_t)word;
        // In assembly, since a compiler may turn an atomic add of zero into a load.
#if defined(__aarch64__)
        uint32_t value, retry;
        __asm__ volatile("1: ldxr %w0, %2\n stxr %w1, %w0, %2\n cbnz %w1, 1b"
                         : "=&r"(value), "=&r"(retry), "+Q"(*word) : : "memory");
#else
        __asm__ volatile("lock addl $0, %0" : "+m"(*word) : : "memory", "cc");
#endif
    }
    touching = 0;
    return true;
}

bool guest_swap_fault(uintptr_t addr) {
    static __thread uint32_t repeated;
    int error = errno;
    uint32_t seq;
    bool inside, repeat;
    do {  // the bounds must belong to this number
        seq = swap_seq;
        inside = (seq & 1) && addr >= swap_lo && addr < swap_hi;
    } while (swap_seq != seq);
    if (inside) {
        repeat = wait_past(seq);
    } else if (touching && addr == touching) {
        siglongjmp(touch_failed, 1);
    } else {
        // The swap may have ended before this handler ran. Repeat once for each change of the counter. An access
        // that is really bad faults again at once and is reported then.
        repeat = seq != repeated;
        repeated = seq;
    }
    errno = error;
    return repeat;
}

ssize_t guest_swap_writev(const struct iovec *from, const struct iovec *to, size_t to_count) {
    guest_swap_block();
    ssize_t done = process_vm_writev(getpid(), from, 1, to, to_count, 0);
    guest_swap_unblock();
    return done;
}

ssize_t guest_swap_pread(int fd, void *dst, size_t bytes, off_t off) {
    size_t done = 0;
    uint32_t seen = swap_seq;
    while (done < bytes) {
        uint32_t before = swap_seq;
        ssize_t got = pread(fd, (char *)dst + done, bytes - done, off + (off_t)done);
        if (got > 0) {
            done += (size_t)got;
            continue;
        }
        if (!got) break;
        if (errno == EINTR) continue;
        if (errno != EFAULT) return done ? (ssize_t)done : -1;
        // Only a swap that was active at some point since the last look can explain this.
        if (!(before & 1) && swap_seq == before && before == seen) return done ? (ssize_t)done : -1;
        seen = swap_seq;
        if (seen & 1) {
            if (!wait_past(seen)) return done ? (ssize_t)done : -1;
        }
    }
    return (ssize_t)done;
}
#endif
