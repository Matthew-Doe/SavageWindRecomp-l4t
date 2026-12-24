// Swap guest pages under running threads: no store may be lost, no load may go back in time, and file reads must
// arrive whole. Needs no game data or GPU. On the Switch, the argument "cached" or "wc" takes the new pages from nvmap.
#define _GNU_SOURCE
#undef NDEBUG
#include "landfall_memory.h"
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include "l4t.h"

enum { PAGE = 4096, PAGES = 6, WRITERS = 3, FILE_BYTES = 2 * PAGE - 512 };
#define BYTES ((size_t)PAGES * PAGE)
static unsigned char *guest;
static unsigned char *second;  // another range, swapped by its own thread
static int nvmap = -1, coherency;
// The Tegra X1 raises an SError for exclusive accesses to write-combined memory, and writes through the kernel's own
// mapping are not coherent with it. The game does neither there.
static bool plain_only;
static _Atomic int stop, faults, wild;
static uint64_t stores[WRITERS], adds[WRITERS], reads, loads, replies;
#define SECONDS 6

static void on_fault(int sig, siginfo_t *info, void *ctx) {
    (void)sig, (void)ctx;
    faults++;
    if (guest_swap_fault((uintptr_t)info->si_addr)) return;
    if (!wild) _exit(3);
    // The deliberate bad access: let it continue on a real page.
    wild = 2;
    if (mprotect((void *)((uintptr_t)info->si_addr & ~4095ul), PAGE, PROT_READ | PROT_WRITE)) _exit(4);
}

// Faults are handled on an alternate stack, as in the game.
static void own_signal_stack(void) {
    stack_t stack = {.ss_size = 65536};
    assert((stack.ss_sp = malloc(stack.ss_size)) && !sigaltstack(&stack, NULL));
}

// Pages 0 and 1: a private word per thread with plain stores, and one shared word with atomic adds.
static void *writer(void *arg) {
    own_signal_stack();
    long id = (long)arg;
    volatile uint64_t *own = (uint64_t *)(guest + 64 * (id + 1));
    _Atomic uint64_t *shared = (_Atomic uint64_t *)(guest + PAGE);
    uint64_t n = 0;
    while (!stop) {
        if (*own != n) _exit(5);  // the last store went missing
        *own = ++n;
        if (!plain_only) {
            atomic_fetch_add(shared, 1);
            adds[id]++;
        }
        // Store pairs and memset also restart (DC ZVA on Arm).
        memset(guest + 2 * PAGE + 1024 * id, (int)n, 1024);
        for (int i = 0; i < 1024; i += 341)
            if (guest[2 * PAGE + 1024 * id + i] != (unsigned char)n) _exit(6);
        volatile uint64_t *far = (uint64_t *)(second + 64 * (id + 1));
        if (*far != n - 1) _exit(11);
        *far = n;
    }
    stores[id] = n;
    return NULL;
}

static void *reader(void *arg) {
    (void)arg;
    uint64_t last = 0;
    while (!stop) {
        uint64_t now = atomic_load((_Atomic uint64_t *)(guest + PAGE));
        if (now < last) _exit(7);
        last = now;
        loads++;
    }
    return NULL;
}

// Page 3 and most of page 4, from a file that is longer than the read.
static void *file_reader(void *arg) {
    int fd = *(int *)arg;
    unsigned char *to = guest + 3 * PAGE + 256;
    for (unsigned k = 0; !stop; k++) {
        size_t off = k % 7 * 100;
        memset(to, 0xee, FILE_BYTES);
        if (guest_swap_pread(fd, to, FILE_BYTES, (off_t)off) != FILE_BYTES) _exit(8);
        for (size_t i = 0; i < FILE_BYTES; i += 97)
            if (to[i] != (unsigned char)((i + off) * 13 >> 3)) _exit(9);
        reads++;
    }
    return NULL;
}

// Replies through process_vm_writev, on the last page.
static void *replier(void *arg) {
    (void)arg;
    volatile uint64_t *at = (uint64_t *)(guest + (PAGES - 1) * PAGE + 512);
    for (uint64_t n = 1; !stop && !plain_only; n++) {
        struct iovec from = {&n, sizeof n}, to = {(void *)at, sizeof n};
        if (guest_swap_writev(&from, &to, 1) != sizeof n) _exit(12);
        if (*at != n) _exit(13);
        replies++;
    }
    return NULL;
}

static int new_backing(size_t bytes) {
    int fd;
    if (nvmap < 0) {
        fd = memfd_create("lf-swap", MFD_CLOEXEC);
        assert(fd >= 0 && !ftruncate(fd, (off_t)bytes));
        return fd;
    }
    struct nvmap_create_handle create = {.size = (uint32_t)bytes};
    assert(!ioctl(nvmap, NVMAP_IOC_CREATE, &create));
    struct nvmap_alloc_handle alloc = {
        .handle = create.handle, .align = PAGE, .heap_mask = 1u << 30, .flags = coherency};
    assert(!ioctl(nvmap, NVMAP_IOC_ALLOC, &alloc));
    return (int)create.handle;
}

static uint64_t swap_in_ns, swap_out_ns;
static unsigned swap_range(unsigned char *at, size_t bytes, bool timed) {
    struct guest_loan loan = {.base = (uintptr_t)at, .extent = bytes, .live = true};
    unsigned swaps = 0;
    for (uint64_t start = guest_loan_now(); guest_loan_now() - start < SECONDS * UINT64_C(1000000000); swaps++) {
        int fd = new_backing(bytes);
        uint64_t t = guest_loan_now();
        // The quick check must do, also while others write. The scan would hide a failure.
        if (!guest_pages_private((uintptr_t)at, bytes, true)) _exit(23);
        assert(guest_acquire(&loan, (uintptr_t)at, bytes));
        assert(guest_replace(&loan, fd, (uintptr_t)at, bytes));
        if (timed) swap_in_ns += guest_loan_now() - t;
        guest_release(&loan);
        // The pages in use can never pass as private ones.
        assert(!guest_acquire(&loan, (uintptr_t)at, bytes));
        assert(!close(fd));  // the mapping keeps the pages, as after Free
        usleep(100);
        t = guest_loan_now();
        assert(guest_restore_private_range((uintptr_t)at, bytes, true));
        if (timed) swap_out_ns += guest_loan_now() - t;
        usleep(100);
    }
    return swaps;
}

static void *second_swapper(void *arg) {
    own_signal_stack();
    *(unsigned *)arg = swap_range(second, 2 * PAGE, false);
    return NULL;
}

static void *map_reader(void *arg) {
    (void)arg;
    while (!stop) {
        guest_swap_block();
        FILE *maps = fopen("/proc/self/maps", "r");
        char line[512];
        assert(maps);
        while (fgets(line, sizeof line, maps)) {
            unsigned long lo, hi;
            char perms[5];
            if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perms) == 3 && lo < (uintptr_t)guest + BYTES &&
                hi > (uintptr_t)guest && strncmp(perms, "rw", 2)) _exit(10);
        }
        fclose(maps);
        guest_swap_unblock();
        usleep(300);
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc > 1) {
        coherency = !strcmp(argv[1], "cached") ? 3 : 1;
        plain_only = !strcmp(argv[1], "wc");
        assert(coherency == 3 || plain_only);
        assert((nvmap = open("/dev/nvmap", O_RDWR | O_CLOEXEC)) >= 0);
    }
    own_signal_stack();
    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    assert(!sigaction(SIGSEGV, &action, NULL) && !sigaction(SIGBUS, &action, NULL));
    // Neighbors in the same mapping must stay as they are.
    unsigned char *area = mmap(NULL, BYTES + 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(area != MAP_FAILED);
    guest = area + PAGE;
    area[PAGE - 1] = area[PAGE + BYTES] = 0x77;
    second = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(second != MAP_FAILED);

    char name[] = "/tmp/lf-swap-XXXXXX";
    int file = mkstemp(name);
    assert(file >= 0 && !unlink(name));
    unsigned char content[FILE_BYTES + 1000];
    for (size_t i = 0; i < sizeof content; i++) content[i] = (unsigned char)(i * 13 >> 3);
    assert(write(file, content, sizeof content) == (ssize_t)sizeof content);

    // Backing pages never pass, touched or not. Only the check that reads runs
    // here: a wrong answer on write-combined memory would hang the kernel.
    int fd = new_backing(2 * PAGE), pages = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    unsigned char *lent = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(pages >= 0 && lent != MAP_FAILED);
    if (guest_pages_anonymous(pages, (uintptr_t)lent, 2)) _exit(20);
    lent[0] = 1;
    if (guest_pages_anonymous(pages, (uintptr_t)lent, 2)) _exit(21);
    assert(!munmap(lent, 2 * PAGE) && !close(fd));
    unsigned char *own = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(own != MAP_FAILED && !((volatile unsigned char *)own)[PAGE]);
    own[0] = 1;  // written, read, untouched
    assert(guest_pages_anonymous(pages, (uintptr_t)own, 3));
    // Linux 4.9 on the Switch took a negative first word for an error.
    for (int i = 0; i < 3; i++) *(int32_t *)(own + i * PAGE) = INT32_MIN + i;
    if (!guest_pages_private((uintptr_t)own, 3 * PAGE, true)) _exit(22);
    for (int i = 0; i < 3; i++) assert(*(int32_t *)(own + i * PAGE) == INT32_MIN + i);
    assert(!munmap(own, 3 * PAGE) && !close(pages));

    enum { THREADS = WRITERS + 5 };
    unsigned second_swaps = 0;
    pthread_t thread[THREADS];
    for (long i = 0; i < WRITERS; i++) assert(!pthread_create(&thread[i], NULL, writer, (void *)i));
    assert(!pthread_create(&thread[WRITERS], NULL, reader, NULL));
    assert(!pthread_create(&thread[WRITERS + 1], NULL, file_reader, &file));
    assert(!pthread_create(&thread[WRITERS + 2], NULL, map_reader, NULL));
    assert(!pthread_create(&thread[WRITERS + 3], NULL, replier, NULL));
    assert(!pthread_create(&thread[WRITERS + 4], NULL, second_swapper, &second_swaps));

    struct guest_loan loan = {.base = (uintptr_t)area, .extent = BYTES + 2 * PAGE, .live = true};
    unsigned swaps = swap_range(guest, BYTES, true);
    assert(!pthread_join(thread[THREADS - 1], NULL));
    stop = 1;
    for (int i = 0; i < THREADS - 1; i++) assert(!pthread_join(thread[i], NULL));
    uint64_t total = 0;
    for (int i = 0; i < WRITERS; i++) {
        assert(*(uint64_t *)(guest + 64 * (i + 1)) == stores[i]);
        assert(*(uint64_t *)(second + 64 * (i + 1)) == stores[i]);
        total += adds[i];
    }
    assert(*(uint64_t *)(guest + PAGE) == total);
    assert(area[PAGE - 1] == 0x77 && area[PAGE + BYTES] == 0x77);
    assert(swaps > 100 && second_swaps > 100 && reads > 100 && (plain_only || replies > 100) && loads > 100 && faults > 0);
    printf("PASS %s: %u and %u swaps each way (%.0f and %.0f us) under %llu stores, %llu file reads, %llu replies, "
           "%d repeated faults\n", argc > 1 ? argv[1] : "memory", swaps, second_swaps, swap_in_ns / 1e3 / swaps,
           swap_out_ns / 1e3 / swaps, (unsigned long long)(stores[0] + stores[1] + stores[2]), (unsigned long long)reads,
           (unsigned long long)replies, faults);

    // Bad ranges are refused and left as they were.
    assert(!mprotect(guest + PAGE, PAGE, PROT_READ) && !guest_pages_private((uintptr_t)guest, BYTES, true));
    assert(!guest_acquire(&loan, (uintptr_t)guest, BYTES) && !loan.address);
    assert(!munmap(guest + PAGE, PAGE) && !guest_acquire(&loan, (uintptr_t)guest, BYTES));
    assert(!guest_swap_begin((uintptr_t)guest, BYTES) && errno == ENOMEM);
    guest[0] = 1;  // writable again

    // A read into memory that is really bad fails instead of repeating forever.
    assert(guest_swap_pread(file, guest + PAGE, 64, 0) == -1 && errno == EFAULT);
    assert(guest_swap_pread(file, guest, 64, 1 << 20) == 0);
    assert(guest_swap_pread(file, guest, 4096, sizeof content - 10) == 10);

    // So does a bad access: one repeat at most, then the handler reports it.
    assert(!mprotect(guest, PAGE, PROT_READ));
    wild = 1;
    int before = faults;
    guest[0] = 2;
    assert(wild == 2 && guest[0] == 2 && faults - before <= 2);
    puts("PASS bad ranges, bad reads and bad accesses are reported");
    return 0;
}
