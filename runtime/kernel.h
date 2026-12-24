// Kernel object types shared by kernel.c and the IPC/service layer.
#pragma once
#include <setjmp.h>

#include "ksync.h"
#include "rt.h"

#define STACK_BASE 0x7200000000ull
#define STACK_SIZE 0x0040000000ull

typedef enum { KOBJ_THREAD = 1, KOBJ_EVENT, KOBJ_SESSION, KOBJ_SHMEM, KOBJ_TMEM } KType;
typedef enum { WAIT_NONE = 0, WAIT_MUTEX, WAIT_CONDVAR, WAIT_ARBITER } WaitKind;

typedef struct KObject {
    KType type;
    int refs;
    bool signaled;
} KObject;

typedef KObject KEvent;

enum KernelAudioPhase {
    KERNEL_AUDIO_NONE, KERNEL_AUDIO_HOST, KERNEL_AUDIO_PULL, KERNEL_AUDIO_LOCK,
    KERNEL_AUDIO_RENDER, KERNEL_AUDIO_UNLOCK, KERNEL_AUDIO_PHASE_COUNT,
};

struct KThread {
    KObject obj;  // signaled when the thread exits
    Cpu cpu;
    pthread_t host;
    uint64_t entry, tlr, id;
    uint32_t handle;
    int prio, core;
    int base_prio;  // the priority the game set; prio may be better while a better thread waits for its mutex (g_klock)
    bool cancel, in_sync_wait;
    // wait state (protected by g_klock)
    WaitKind wait_kind;
    uint64_t wait_addr, wait_mutex;
#ifdef __linux__
    struct CondTrace *cond_trace;
#endif
    uint32_t wait_tag, wait_result;
    KThread *wnext;
    KThread *snext;        // in WaitSynchronization (g_syncwaiters)
    KCond cond;   // each thread sleeps on its own condition; wakers signal it directly
    // in-place reboot (kernel_stop_threads): thread_main's setjmp point, where the thread unwinds to and ends
    jmp_buf unwind;
    bool started, finished;
    KThread *anext;        // every thread of this boot (g_klock)
    // core scheduling (runtime/kernel.c "cores"): the core it runs on, the one it holds (-1: none) and its turn
    int core_held;
    int core_waiting;  // the core it waits for in core_acquire (-1: none), for the thread dump
    uint64_t core_ticket;
    bool off_cores;  // runs beside the cores, never holding one (kernel_thread_off_cores)
    bool guest_paused;
    unsigned audio_phase;  // diagnostic, atomic on the worker and pause scanner
    bool wait_sleeping;  // in a kernel or host-only wait (g_klock)
    int host_tid;    // Linux: the host thread's id, 0 before it runs
    void *dcache;    // dispatch.c: this thread's table of call targets (cpuopts bit 1024), allocated at its first miss
};

typedef struct KSharedMem {
    KObject obj;
    uint64_t size, guest_addr;  // guest_addr: where the guest mapped it (0 if not mapped)
    void (*on_map)(struct KSharedMem *s);  // HLE owner fills initial contents
    void *owner;
} KSharedMem;

KSharedMem *kernel_create_shared_memory(uint64_t size, void (*on_map)(KSharedMem *), uint32_t *handle);

typedef struct {
    KObject obj;
    uint64_t addr, size;
} KTransferMem;

extern KMutex g_klock;
#define kunlock() kmutex_unlock(&g_klock)
void klock(void);  // kmutex_lock(&g_klock) (kernel.c)
extern KThread *g_waitlist;

// Caller holds g_klock: a parked thread must finish its wait before touching guest memory.
static inline bool kernel_thread_parked(const KThread *t) {
    return t->wait_sleeping;
}

KObject *handle_get(uint32_t h);
uint32_t kernel_new_handle(KObject *o);
void kernel_signal(KObject *o);  // caller holds g_klock
// (debug) an HLE write of [addr, addr+len) into guest memory: reported when it overlaps SAVAGEWIND_WATCH
void kernel_watch_write(const char *what, uint64_t addr, uint64_t len);
KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable);
KThread *kernel_current_thread(void);
void kernel_thread_off_cores(void);  // the current thread stops taking part in core scheduling (runtime/kernel.c)
void kernel_sleep_until_ns(uint64_t t);  // host code on a guest thread waits until t (plat_now_ns), its core let go
// host work on a guest thread that runs no guest code (the GPU backend: translating command lists, presenting, waiting
// for the GPU), between these two: its core is let go meanwhile, as the console's GPU works beside the CPU cores
void kernel_host_work_begin(void);
void kernel_host_work_end(void);
// (profiling, runtime/prof_sampler.c) the host threads of the guest threads running now: up to max, with their handles
// and entry points; returns how many
int kernel_running_threads(pthread_t *host, uint32_t *handle, uint64_t *entry, int max);
void kernel_profile_load_waits(uint64_t stamp);
typedef struct {
    uint32_t handle, prio;
    uint64_t entry, cpu_ns;
} KThreadCpu;
// Snapshot of live guest threads and their cumulative CPU time. Safe while g_klock is held elsewhere.
int kernel_thread_cpu_snapshot(KThreadCpu *out, int max);
void kernel_sample_host_thread(void);  // (profiling) the calling host thread is sampled too (handle 0xf000 + n)
// A better thread waits for t's core: t lets it have it (dispatch.c, at indirect calls; g_core_best_wait: per core)
typedef struct { volatile int v; char pad[60]; } __attribute__((aligned(64))) CoreBestWait;  // (one cache line per core)
extern CoreBestWait g_core_best_wait[4];
void kernel_preempt(KThread *t);
uint64_t kernel_heap_size(void);  // bytes from HEAP_BASE set by SetHeapSize
extern int g_guest_pause;
static inline bool kernel_pause_requested(void) {
    return __atomic_load_n(&g_guest_pause, __ATOMIC_ACQUIRE);
}
void kernel_guest_pause_point(void);
// Pair around host-only waits with no core held. Enter and leave without host
// wait locks held. End completes the pause handshake before guest memory access.
void kernel_guest_host_wait_begin(void);
void kernel_guest_host_wait_end(void);
// Enter unlocked. Waits for an active exclusive section, parks peers, and returns with g_klock unlocked.
bool kernel_guest_exclusive_begin(uint64_t addr, uint64_t bytes);
bool kernel_guest_exclusive_range_valid(uint64_t addr, uint64_t bytes);
void kernel_guest_exclusive_end(void);
void kernel_memory_setup(int mb);  // game_memory_mb (0: the game's own 3120 MB); once, at start, before the renderer
uint64_t rt_game_heap_size(void);  // the heap the game asks for (tools/patches.py _game_heap_size)
uint64_t rt_game_heap_grow(uint64_t size);  // a resource heap's size with game_memory_mb (tools/patches.py _game_heap_grow)
uint64_t rt_game_texture_pool(uint64_t size);  // the models' texture pool with game_memory_mb (the same)
uint64_t rt_game_resource_heap(uint32_t size, int which);  // ForResourceS (0) / L (1) / StarterPackMgr (2, 3 at the title), the same
