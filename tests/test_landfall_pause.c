// Synthetic kernel rendezvous test. No guest image, GPU, or guest mappings.
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>

#define SW_PROF_DISABLE
#define GUEST_PAUSE_TIMEOUT_NS 200000000
#include "../runtime/kernel.c"

bool landfall_probe = true;
bool landfall_device_probe;
uint64_t rt_log_bytes;

bool sw_graphics_is_landfall(void) { return false; }
void rt_log_capped(void) { abort(); }
int plat_cpu_count(void) { return 1; }

uint64_t plat_now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int host_calls, host_tid;
static bool host_important;
bool plat_thread_important(int tid, bool important, bool may_raise) {
    assert(may_raise);
    host_calls++, host_tid = tid, host_important = important;
    return true;
}

static KThread owner = {.handle = 0x101, .started = true, .core_held = -1};
static KThread peer = {.handle = 0x102, .started = true, .core_held = -1};
static KThread contention_owner = {.handle = 0x201, .started = true, .core_held = -1};
static KThread contention_waiter = {.handle = 0x202, .started = true, .core_held = -1};
static KThread contention_peer = {.handle = 0x203, .started = true, .core_held = -1};
static KThread mid_peer = {.handle = 0x301, .started = true, .core_held = -1};
static atomic_bool worker_ready;
static atomic_bool worker_stop;
static atomic_bool contention_peer_ready;
static atomic_bool contention_allow_pause;
static atomic_bool contention_waiter_done;
static atomic_bool mid_ready;
static atomic_bool mid_woken;
static bool contention_owner_ok;
static bool contention_waiter_ok;

static void assert_kernel_unlocked(void) {
    assert(kmutex_trylock(&g_klock));
    kunlock();
}

static void *run_peer(void *unused) {
    (void)unused;
    t_cur = &peer;
    atomic_store(&worker_ready, true);
    while (!atomic_load(&worker_stop)) {
        // Match the generated loop's preemption check.
        if (__atomic_load_n(&peer.cpu.preempt, __ATOMIC_RELAXED))
            rt_loop_preempt(&peer.cpu);
        sched_yield();
    }
    return NULL;
}

static void *run_until_unwind(void *unused) {
    (void)unused;
    t_cur = &peer;
    if (!setjmp(peer.unwind)) {
        atomic_store(&worker_ready, true);
        for (;;) {
            if (__atomic_load_n(&peer.cpu.preempt, __ATOMIC_RELAXED))
                rt_loop_preempt(&peer.cpu);
            sched_yield();
        }
    }
    klock();
    peer.finished = true;
    kunlock();
    return NULL;
}

static void *run_contention_peer(void *unused) {
    (void)unused;
    t_cur = &contention_peer;
    atomic_store(&contention_peer_ready, true);
    while (!atomic_load(&contention_allow_pause)) sched_yield();
    kernel_guest_pause_point();
    klock();
    contention_peer.finished = true;
    kunlock();
    return NULL;
}

static void *run_contention_owner(void *unused) {
    (void)unused;
    t_cur = &contention_owner;
    contention_owner_ok = kernel_guest_exclusive_begin(HEAP_BASE, 4096);
    if (!contention_owner_ok) return NULL;
    struct timespec hold = {.tv_sec = 0, .tv_nsec = 20000000};
    nanosleep(&hold, NULL);
    contention_owner.finished = true;
    kernel_guest_exclusive_end();
    return NULL;
}

static void *run_contention_waiter(void *unused) {
    (void)unused;
    t_cur = &contention_waiter;
    contention_waiter_ok = kernel_guest_exclusive_begin(HEAP_BASE, 4096);
    atomic_store(&contention_waiter_done, true);
    if (!contention_waiter_ok) return NULL;
    struct timespec hold = {.tv_sec = 0, .tv_nsec = 20000000};
    nanosleep(&hold, NULL);
    contention_waiter.finished = true;
    kernel_guest_exclusive_end();
    return NULL;
}

static void *run_mid_wait_peer(void *unused) {
    (void)unused;
    t_cur = &mid_peer;
    klock();
    atomic_store(&mid_ready, true);
    bool ok = kwait(-1, NULL);
    assert(ok);
    atomic_store(&mid_woken, true);
    kunlock();
    return NULL;
}

static pthread_mutex_t host_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t host_cv = PTHREAD_COND_INITIALIZER;
static bool host_waiting, host_wake, host_allow_timeout;
static atomic_bool host_guest_work;

static void *run_host_wait_peer(void *arg) {
    bool timeout = *(const bool *)arg;
    t_cur = &mid_peer;
    if (!setjmp(mid_peer.unwind)) {
        kernel_guest_host_wait_begin();
        pthread_mutex_lock(&host_lock);
        host_waiting = true;
        pthread_cond_broadcast(&host_cv);
        if (timeout) {
            while (!host_allow_timeout) pthread_cond_wait(&host_cv, &host_lock);
            struct timespec until;
            deadline(&until, 10000000);
            int rc;
            do {
                rc = pthread_cond_timedwait(&host_cv, &host_lock, &until);
                assert(rc == 0 || rc == ETIMEDOUT);
            } while (rc == 0);
        } else {
            while (!host_wake) pthread_cond_wait(&host_cv, &host_lock);
        }
        pthread_mutex_unlock(&host_lock);
        kernel_guest_host_wait_end();
        rt_unwind_point();
        atomic_store(&host_guest_work, true);
    }
    return NULL;
}

static void check_host_wait(bool shutdown, bool timeout) {
    host_waiting = host_wake = host_allow_timeout = false;
    atomic_store(&host_guest_work, false);
    pthread_t worker;
    assert(pthread_create(&worker, NULL, run_host_wait_peer, &timeout) == 0);
    pthread_mutex_lock(&host_lock);
    while (!host_waiting) pthread_cond_wait(&host_cv, &host_lock);
    pthread_mutex_unlock(&host_lock);

    // The same condition wait must acknowledge successive exclusions.
    assert(kernel_guest_exclusive_begin(HEAP_BASE, 4096));
    kernel_guest_exclusive_end();
    assert(kernel_guest_exclusive_begin(HEAP_BASE, 4096));
    g_rt_unwind = shutdown;
    pthread_mutex_lock(&host_lock);
    host_wake = !timeout;
    host_allow_timeout = timeout;
    pthread_cond_broadcast(&host_cv);
    pthread_mutex_unlock(&host_lock);

    for (;;) {
        klock();
        bool paused = mid_peer.guest_paused;
        kunlock();
        assert(!atomic_load(&host_guest_work));
        if (paused) break;
        sched_yield();
    }
    kernel_guest_exclusive_end();
    assert(pthread_join(worker, NULL) == 0);
    assert(atomic_load(&host_guest_work) == !shutdown);
    assert(!mid_peer.wait_sleeping && !mid_peer.guest_paused);
    g_rt_unwind = 0;
    assert_kernel_unlocked();
}

#ifdef __linux__
bool nvn_timeline(void) { return false; }

struct TraceWaiter {
    KThread thread;
    uint32_t mutex, result;
};

static uint32_t trace_key;

static void *run_trace_waiter(void *arg) {
    struct TraceWaiter *w = arg;
    t_cur = &w->thread;
    w->result = svc_wait_process_wide_key((uintptr_t)&w->mutex, (uintptr_t)&trace_key,
                                         w->thread.handle, -1, 0x44);
    return NULL;
}

static void start_trace_waiter(struct TraceWaiter *w) {
    w->mutex = w->thread.handle;
    w->thread.cpu.x[30] = cond_trace_lr;
    w->thread.core_held = -1;
    kcond_init(&w->thread.cond);
    assert(!pthread_create(&w->thread.host, NULL, run_trace_waiter, w));
    for (int i = 0; i < 2000; i++) {
        klock();
        bool asleep = w->thread.wait_sleeping;
        kunlock();
        if (asleep) return;
        usleep(1000);
    }
    assert(!"condition waiter failed to block");
}

static void join_trace_waiter(struct TraceWaiter *w, uint32_t result) {
    assert(!pthread_join(w->thread.host, NULL));
    assert(w->result == result);
    assert(w->mutex == w->thread.handle);
    kcond_destroy(&w->thread.cond);
}

static void check_condition_trace(void) {
    CondTrace buffer[5] = {0};
    struct TraceWaiter a = {.thread = {.handle = 0x211, .prio = 10, .base_prio = 10}};
    struct TraceWaiter b = {.thread = {.handle = 0x212, .prio = 20, .base_prio = 20}};
    struct TraceWaiter c = {.thread = {.handle = 0x213, .prio = 30, .base_prio = 30}};
    t_cur = &owner;
    cond_trace_buffer = buffer;
    cond_trace_lr = 0x48;
    owner.cpu.x[30] = 0x88;
    start_trace_waiter(&a);
    start_trace_waiter(&b);
    start_trace_waiter(&c);

    // Wake one while holding its mutex. The other waits on the same key
    // must keep their own records and remain selectable by wake-all.
    __atomic_store_n(&a.mutex, owner.handle, __ATOMIC_SEQ_CST);
    svc_signal_process_wide_key((uintptr_t)&trace_key, 1, 0x84);
    klock();
    assert(a.thread.wait_kind == WAIT_MUTEX && b.thread.wait_kind == WAIT_CONDVAR &&
           c.thread.wait_kind == WAIT_CONDVAR && trace_key == 1);
    kunlock();
    svc_arbitrate_unlock((uintptr_t)&a.mutex);
    join_trace_waiter(&a, R_OK);
    svc_signal_process_wide_key((uintptr_t)&trace_key, -1, 0x90);
    join_trace_waiter(&b, R_OK);
    join_trace_waiter(&c, R_OK);
    assert(!trace_key);
    assert(buffer[0].owner == owner.handle && buffer[0].count == 1 && buffer[0].signal_pc == 0x84);
    assert(buffer[1].signal == buffer[2].signal && buffer[1].count == -1 && buffer[2].count == -1);
    for (int i = 0; i < 3; i++) {
        CondTrace *r = &buffer[i];
        assert(r->enter <= r->signal && r->signal <= r->signal_lock && r->signal_lock <= r->selected);
        assert(r->selected <= r->mutex_owned && r->mutex_owned <= r->wake && r->wake <= r->host);
        assert(r->host <= r->core && r->core <= r->returned && r->cpu_enter <= r->cpu_return);
        assert(r->signaler == owner.handle && r->signal_tid == syscall(SYS_gettid) && r->signal_lr == 0x88);
    }

    start_trace_waiter(&a);
    klock();
    a.thread.cancel = true;
    wake(&a.thread);
    kunlock();
    join_trace_waiter(&a, R_CANCELLED);
    assert(buffer[3].result == R_CANCELLED && !buffer[3].signal && buffer[3].returned);

    owner.cpu.x[30] = cond_trace_lr;
    uint32_t mutex = owner.handle;
    assert(svc_wait_process_wide_key((uintptr_t)&mutex, (uintptr_t)&trace_key, owner.handle,
                                     0, 0x44) == R_TIMEOUT);
    assert(!mutex && buffer[4].result == R_TIMEOUT && !buffer[4].signal && buffer[4].returned);
    assert(cond_trace_used == 5 && !g_waitlist);
    for (int i = 0; i < 5; i++) assert(buffer[i].key == (uintptr_t)&trace_key);
    cond_trace_buffer = NULL;
    cond_trace_lr = cond_trace_used = 0;
}
#endif

// A background thread holding a mutex the main thread waits for is raised on the host too, until it lets go.
static void check_host_priority_inheritance(void) {
    static uint32_t word __attribute__((aligned(8)));
    KThread background = {.handle = 0x401, .prio = 48, .base_prio = 48, .host_tid = 77, .core_held = -1};
    KThread main_thread = {.handle = 0x402, .prio = 44, .base_prio = 44, .host_tid = 78, .core_held = -1};
    int cores = g_cores_on;
    g_cores_on = 0;
    prio_set(&background, 46);
    assert(!host_calls && background.prio == 46);  // (still behind the threads a frame waits for)
    word = background.handle;
    main_thread.wait_kind = WAIT_MUTEX, main_thread.wait_addr = (uintptr_t)&word, main_thread.wnext = NULL;
    g_waitlist = &main_thread;
    prio_refresh(&background);
    assert(background.prio == 44 && host_calls == 1 && host_tid == 77 && host_important);
    prio_refresh(&background);
    assert(host_calls == 1);  // (no change, no call)
    g_waitlist = NULL;
    prio_refresh(&background);
    assert(background.prio == 48 && host_calls == 2 && host_tid == 77 && !host_important);
    prio_set(&main_thread, 30);
    assert(host_calls == 2);
    g_cores_on = cores;
}

int main(void) {
    check_host_priority_inheritance();
#ifdef __linux__
    check_condition_trace();
#endif
    alarm(5);
    heap_size = 8192;
    g_cores_on = 0;
    t_cur = &owner;
    g_threads = &owner;
    owner.anext = &peer;
    peer.cpu.thread = &peer;
    kcond_init(&owner.cond);
    kcond_init(&peer.cond);

    peer.wait_sleeping = true;
    assert(kernel_guest_exclusive_begin(HEAP_BASE, 4096));
    assert_kernel_unlocked();
    kernel_guest_exclusive_end();
    assert_kernel_unlocked();
    peer.wait_sleeping = false;

    // A live peer with no safe point must time out and release the kernel lock.
    assert(!kernel_guest_exclusive_begin(HEAP_BASE, 4096));
    assert_kernel_unlocked();

    pthread_t worker;
    assert(pthread_create(&worker, NULL, run_peer, NULL) == 0);
    while (!atomic_load(&worker_ready)) sched_yield();
    assert(kernel_guest_exclusive_begin(HEAP_BASE, 4096));
    assert(peer.guest_paused);
    assert_kernel_unlocked();
    kernel_guest_exclusive_end();
    atomic_store(&worker_stop, true);
    assert(pthread_join(worker, NULL) == 0);
    assert(!peer.guest_paused);
    assert_kernel_unlocked();

    g_threads = &contention_owner;
    contention_owner.anext = &contention_waiter;
    contention_waiter.anext = &contention_peer;
    contention_waiter.cpu.thread = &contention_waiter;
    contention_peer.cpu.thread = &contention_peer;
    atomic_store(&contention_peer_ready, false);
    atomic_store(&contention_allow_pause, false);
    atomic_store(&contention_waiter_done, false);
    pthread_t contention_peer_thread, contention_owner_thread, contention_waiter_thread;
    assert(pthread_create(&contention_peer_thread, NULL, run_contention_peer, NULL) == 0);
    while (!atomic_load(&contention_peer_ready)) sched_yield();
    assert(pthread_create(&contention_owner_thread, NULL, run_contention_owner, NULL) == 0);
    while (!__atomic_load_n(&g_guest_pause, __ATOMIC_ACQUIRE)) sched_yield();
    assert(pthread_create(&contention_waiter_thread, NULL, run_contention_waiter, NULL) == 0);
    bool waiter_paused = false;
    for (unsigned i = 0; i < 200; i++) {
        klock();
        waiter_paused = contention_waiter.guest_paused;
        kunlock();
        if (waiter_paused || atomic_load(&contention_waiter_done)) break;
        usleep(1000);
    }
    assert(waiter_paused && !atomic_load(&contention_waiter_done));
    atomic_store(&contention_allow_pause, true);
    assert(pthread_join(contention_owner_thread, NULL) == 0);
    assert(pthread_join(contention_waiter_thread, NULL) == 0);
    assert(pthread_join(contention_peer_thread, NULL) == 0);
    assert(contention_owner_ok && contention_waiter_ok);
    assert(contention_owner.finished && contention_waiter.finished);
    assert(!contention_owner.guest_paused && !contention_waiter.guest_paused &&
           !contention_peer.guest_paused);
    assert_kernel_unlocked();

    // A peer woken from a kernel wait during an exclusive section must stay
    // parked until the section ends rather than touching guest memory.
    kcond_init(&mid_peer.cond);
    g_threads = &owner;
    owner.anext = &mid_peer;
    mid_peer.anext = NULL;
    mid_peer.wait_kind = WAIT_MUTEX;
    atomic_store(&mid_ready, false);
    atomic_store(&mid_woken, false);
    pthread_t mid_thread;
    assert(pthread_create(&mid_thread, NULL, run_mid_wait_peer, NULL) == 0);
    while (!atomic_load(&mid_ready)) sched_yield();
    for (unsigned i = 0; i < 200; i++) {
        klock();
        bool sleeping = mid_peer.wait_sleeping;
        kunlock();
        if (sleeping) break;
        usleep(1000);
    }
    klock();
    assert(mid_peer.wait_sleeping);
    kunlock();
    assert(kernel_guest_exclusive_begin(HEAP_BASE, 4096));
    assert_kernel_unlocked();
    klock();
    mid_peer.wait_kind = WAIT_NONE;
    wake(&mid_peer);
    kunlock();
    bool mid_paused = false;
    for (unsigned i = 0; i < 200; i++) {
        klock();
        mid_paused = mid_peer.guest_paused;
        kunlock();
        if (mid_paused || atomic_load(&mid_woken)) break;
        usleep(1000);
    }
    assert(mid_paused && !atomic_load(&mid_woken));
    kernel_guest_exclusive_end();
    assert(pthread_join(mid_thread, NULL) == 0);
    assert(atomic_load(&mid_woken) && !mid_peer.guest_paused);
    kcond_destroy(&mid_peer.cond);
    assert_kernel_unlocked();

    check_host_wait(false, false);
    check_host_wait(false, true);
    check_host_wait(true, false);

    g_threads = &peer;
    atomic_store(&worker_ready, false);
    __atomic_store_n(&peer.cpu.preempt, 0, __ATOMIC_RELAXED);
    assert(pthread_create(&peer.host, NULL, run_until_unwind, NULL) == 0);
    while (!atomic_load(&worker_ready)) sched_yield();
    kernel_stop_threads(NULL);
    assert(peer.finished);

    kcond_destroy(&peer.cond);
    kcond_destroy(&owner.cond);
    puts("landfall pause tests passed");
    return 0;
}
