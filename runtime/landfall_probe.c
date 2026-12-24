#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "ipc.h"
#include "landfall_probe.h"
#include "landfall_hud.h"

#ifdef SW_LANDFALL_CLIENT
#include <pthread.h>
#include <unistd.h>
#include <stdio.h>
#include <inttypes.h>
#include <errno.h>
#include <poll.h>
#include <sys/uio.h>
#include <sys/resource.h>
#include "cache.h"
#include "client.h"
#include "game_sites.h"
#include "host_control.h"
#include "kernel.h"
#include "landfall_memory.h"
#include "sdl3.h"
#include "services/vi.h"
#endif

// Set once before the game starts. The probe is single-boot.
bool landfall_probe, landfall_device_probe;
// The first violation stops the probe, including calls from renderer workers.
static _Atomic unsigned calls[3];
static _Atomic int requested_exit = -1;
static _Atomic unsigned fast_kickoff_progress;

static bool diag_fast_enabled(void) {
    const char *value = getenv("LANDFALL_DIAG_FAST");
    return value && *value && strcmp(value, "0");
}

static bool memory_stage_enabled(const char *stage) {
    if (!diag_fast_enabled()) return true;
    return !strcmp(stage, "startup") || !strcmp(stage, "graphics") ||
           !strcmp(stage, "closed") || !strcmp(stage, "kickoff-failed");
}

static void report_dispatch(void) {
    LOG("[landfall] dispatch replacements=%u vulkan=%u translations=%u\n",
        calls[LF_REPLACEMENT], calls[LF_VULKAN], calls[LF_TRANSLATION]);
}

static void landfall_request_exit(int status, const char *reason) {
    // A clean probe pass must not mask a later teardown or protocol failure.
    int expected = atomic_load_explicit(&requested_exit, memory_order_acquire);
    for (;;) {
        if (expected >= 0 && (expected != 0 || status == 0)) return;
        if (atomic_compare_exchange_weak_explicit(&requested_exit, &expected, status,
                                                  memory_order_acq_rel, memory_order_acquire))
            break;
    }
    LOG("[landfall] %s: %s\n", status ? "stop requested" : "clean exit",
        reason && *reason ? reason : "unspecified");
    g_rt_unwind = 1;
#ifdef SW_LANDFALL_CLIENT
    if (landfall_direct_enabled()) vi_direct_shutdown(false);
#endif
    sw_graphics_report(status ? "stop" : landfall_probe ? "probe-pass" : "exit");
}

void landfall_request_stop(const char *reason) { landfall_request_exit(3, reason); }
void landfall_request_shutdown(void) { landfall_request_exit(0, "shutdown signal"); }

bool landfall_stop_requested(void) {
    return atomic_load_explicit(&requested_exit, memory_order_acquire) >= 0;
}

int landfall_exit_status(void) {
    int status = atomic_load_explicit(&requested_exit, memory_order_acquire);
    return status >= 0 ? status : 0;
}

static _Noreturn void landfall_finish(int status, const char *reason) {
    landfall_request_exit(status, reason);
#ifdef SW_LANDFALL_CLIENT
    // A second stop can race the first caller's close, so wait for it before
    // _Exit. A caller inside VI also lets go of its lock before unwinding.
    if (landfall_direct_enabled()) vi_direct_shutdown(true);
#endif
    if (kernel_current_thread()) rt_unwind_point();
    _Exit(landfall_exit_status());
}

// The last request that LANDFALL_LOG_FRAMES=0 left out, so that a stop can still name it.
static _Thread_local struct { uint64_t pc, x[4]; uint32_t imm; bool set; } unlogged;

_Noreturn void landfall_stop(const char *reason) {
    if (unlogged.set)
        LOG("[landfall] last request thread=%x pc=%llx svc=%x args=%llx,%llx,%llx,%llx\n",
            kernel_current_thread_handle(), (unsigned long long)unlogged.pc, unlogged.imm,
            (unsigned long long)unlogged.x[0], (unsigned long long)unlogged.x[1],
            (unsigned long long)unlogged.x[2], (unsigned long long)unlogged.x[3]);
    landfall_finish(3, reason);
}

void landfall_forbidden_call(enum LandfallCall kind, const char *name) {
    calls[kind]++;
    LOG("[landfall] unexpected host call %s\n", name);
    report_dispatch();
    landfall_stop("unexpected host call");
}

static _Thread_local bool initializing;
static bool transferred;
static uint64_t pool, size;

#ifdef SW_LANDFALL_CLIENT
typedef enum {
    PROBE_BUFFER_ACTIVE = 0,
    PROBE_BUFFER_ALLOCATING,
    PROBE_BUFFER_CLOSING,
} ProbeBufferState;

// Callback addresses must stay stable until Landfall releases each range.
typedef struct ProbeBuffer {
    struct ProbeBuffer *next, *prev, *handle_next;
    uint64_t address;  // the requested range, also before the loan
    struct guest_loan loan;
    uint32_t handle;
    uint32_t alignment;
    bool uncached;
    bool cpu_cached;
    ProbeBufferState state;
} ProbeBuffer;

typedef struct {
    struct guest_loan loan;
    uint32_t handle;
    uint32_t alignment;
    bool uncached;
    bool cpu_cached;
} ProbeBufferInfo;

typedef struct ProbeMap {
    struct ProbeMap *next;
    uint64_t dst, src, bytes;
} ProbeMap;

// The native token never enters guest memory. Tracking lists are protected by
// tracking_lock; no lookup returns a pointer that can outlive that lock.
enum { PROBE_HANDLE_BUCKETS = 1024 };

typedef struct {
    lf_client *client;
    lf_session token;
    bool initialized;
    pid_t owner;
    bool margin_requested;
    int semaphore_fd;
    const volatile uint16_t *error_status; // protected by g_klock
    pthread_mutex_t tracking_lock;
    ProbeBuffer *buffers;
    // The game has thousands of buffers and asks about them several times per change, so find them without a walk.
    ProbeBuffer *by_handle[PROBE_HANDLE_BUCKETS];
    ProbeBuffer **by_address;  // sorted
    size_t buffer_count, address_capacity;
    ProbeMap *maps;
    pthread_t reader;
    bool reader_started;
    pthread_t host_reader;
    bool host_reader_started;
    bool host_closing;
    _Atomic bool host_stopping;
    int host_fds[LF_HOST_EVENT_SLOTS];
    bool host_active[LF_HOST_EVENT_SLOTS];
    bool disconnected;
    bool cleanup_failed;
    _Atomic bool stopping;
} ProbeSession;

static pthread_mutex_t probe_cleanup_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t host_event_lock = PTHREAD_MUTEX_INITIALIZER;
// Blocks new Landfall entry while disconnect and ownership release run outside g_klock.
static _Atomic bool probe_closing;
static lf_client *client;
static bool client_cleanup_failed;
static uint32_t owner_handle;
static Service *active_service;
static ProbeSession *device_session;
static Service *device_service;
static _Thread_local uint64_t bootstrap;
// Conservative for the single boot. Any prior alias or permission change
// touching heap memory rules out replacing a heap page.
static _Atomic bool heap_changed;

enum {
    LF_PROBE_HOST_IOCTL_MAX_BYTES = 16,
    LF_PROBE_DRAIN_TIMEOUT_MS = 5000,
};

static KEvent host_events[LF_HOST_EVENT_SLOTS];

static void probe_session_init(ProbeSession *state) {
    if (pthread_mutex_init(&state->tracking_lock, NULL))
        landfall_stop("probe tracking lock init failed");
    state->semaphore_fd = -1;
    for (unsigned i = 0; i < LF_HOST_EVENT_SLOTS; i++) state->host_fds[i] = -1;
}

static bool lf_probe_ranges_overlap(uint64_t a, uint64_t a_bytes,
                                    uint64_t b, uint64_t b_bytes);
static void writable_forget(void);
static bool lf_probe_backing_unmapped(const ProbeMap *maps, uint64_t addr, uint64_t bytes);
static bool lf_probe_map_memory_clear(uint64_t dst, uint64_t src, uint64_t bytes,
                                      const ProbeBuffer *buffers);
static bool probe_session_map_memory(ProbeSession *state, uint64_t dst,
                                     uint64_t src, uint64_t bytes);
static bool probe_session_unmap_memory(ProbeSession *state, uint64_t dst,
                                       uint64_t src, uint64_t bytes);

static void probe_tracking_lock(ProbeSession *state) {
    pthread_mutex_lock(&state->tracking_lock);
}

static void probe_tracking_unlock(ProbeSession *state) {
    pthread_mutex_unlock(&state->tracking_lock);
}

static _Noreturn void probe_tracking_failure(uint32_t handle, const char *operation,
                                             const char *reason) {
    LOG("[landfall] probe tracking integrity failure op=%s handle=%u thread=%x: %s\n",
        operation, handle, kernel_current_thread_handle(), reason);
    landfall_stop("probe tracking integrity failure");
}

static _Noreturn void probe_map_failure(uint64_t dst, const char *operation,
                                        const char *reason) {
    LOG("[landfall] probe map tracking integrity failure op=%s dst=%llx thread=%x: %s\n",
        operation, (unsigned long long)dst, kernel_current_thread_handle(), reason);
    landfall_stop("probe map tracking integrity failure");
}

#ifdef LANDFALL_MEMORY_TEST
static size_t probe_test_visits;
#define PROBE_VISIT() (probe_test_visits++)
#else
#define PROBE_VISIT() ((void)0)
#endif

static ProbeBuffer *probe_buffer_find_locked(ProbeSession *state, uint32_t handle,
                                             const char *operation) {
    ProbeBuffer *found = NULL;
    for (ProbeBuffer *b = state->by_handle[handle % PROBE_HANDLE_BUCKETS]; b; b = b->handle_next) {
        PROBE_VISIT();
        if (b->handle != handle) continue;
        if (found) {
            probe_tracking_unlock(state);
            probe_tracking_failure(handle, operation, "duplicate tracked handle");
        }
        found = b;
    }
    return found;
}

// The first position in by_address whose range starts at address or later.
static size_t probe_address_position(const ProbeSession *state, uint64_t address) {
    size_t lo = 0, hi = state->buffer_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        PROBE_VISIT();
        if (state->by_address[mid]->address < address) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void probe_buffer_link_locked(ProbeSession *state, ProbeBuffer *b, uint64_t address) {
    if (state->buffer_count == state->address_capacity) {
        size_t capacity = state->address_capacity ? state->address_capacity * 2 : 1024;
        ProbeBuffer **grown = realloc(state->by_address, capacity * sizeof *grown);
        if (!grown) landfall_stop("buffer index allocation failed");
        state->by_address = grown;
        state->address_capacity = capacity;
    }
    size_t at = probe_address_position(state, address);
    memmove(state->by_address + at + 1, state->by_address + at,
            (state->buffer_count - at) * sizeof *state->by_address);
    state->by_address[at] = b;
    state->buffer_count++;
    b->address = address;
    b->prev = NULL;
    b->next = state->buffers;
    if (b->next) b->next->prev = b;
    state->buffers = b;
    ProbeBuffer **bucket = &state->by_handle[b->handle % PROBE_HANDLE_BUCKETS];
    b->handle_next = *bucket;
    *bucket = b;
}

// False when the buffer is not tracked.
static bool probe_buffer_unlink_locked(ProbeSession *state, ProbeBuffer *b) {
    ProbeBuffer **link = &state->by_handle[b->handle % PROBE_HANDLE_BUCKETS];
    while (*link && *link != b) link = &(*link)->handle_next;
    size_t at = probe_address_position(state, b->address);
    while (at < state->buffer_count && state->by_address[at] != b && state->by_address[at]->address == b->address) at++;
    if (!*link || at == state->buffer_count || state->by_address[at] != b) return false;
    *link = b->handle_next;
    state->buffer_count--;
    memmove(state->by_address + at, state->by_address + at + 1,
            (state->buffer_count - at) * sizeof *state->by_address);
    if (b->prev) b->prev->next = b->next;
    else state->buffers = b->next;
    if (b->next) b->next->prev = b->prev;
    b->next = b->prev = b->handle_next = NULL;
    return true;
}

static bool probe_buffer_active(const ProbeBuffer *b) {
    return b->state == PROBE_BUFFER_ACTIVE && b->loan.address && b->loan.bytes;
}

// Active ranges never overlap each other, so the last one that starts before the end decides. A buffer in transition
// may share its range with an active one.
static bool probe_buffer_overlap_locked(const ProbeSession *state, uint64_t addr, uint64_t bytes) {
    for (size_t at = probe_address_position(state, addr + bytes); at; at--) {
        const ProbeBuffer *b = state->by_address[at - 1];
        PROBE_VISIT();
        if (probe_buffer_active(b)) return lf_probe_ranges_overlap(addr, bytes, b->loan.address, b->loan.bytes);
    }
    return false;
}

static ProbeBuffer *probe_buffer_at_locked(ProbeSession *state, uint64_t address, const char *operation) {
    ProbeBuffer *found = NULL;
    for (size_t at = probe_address_position(state, address);
         at < state->buffer_count && state->by_address[at]->address == address; at++) {
        ProbeBuffer *b = state->by_address[at];
        PROBE_VISIT();
        if (b->state != PROBE_BUFFER_ACTIVE || b->loan.address != address) continue;
        if (found) {
            probe_tracking_unlock(state);
            probe_tracking_failure(b->handle, operation, "duplicate backing address");
        }
        found = b;
    }
    return found;
}

static bool probe_buffer_lookup(ProbeSession *state, uint32_t handle, ProbeBufferInfo *out) {
    if (!state || !handle) return false;
    probe_tracking_lock(state);
    ProbeBuffer *b = probe_buffer_find_locked(state, handle, "lookup");
    if (b && b->state != PROBE_BUFFER_ACTIVE) b = NULL;
    if (b && out)
        *out = (ProbeBufferInfo){.loan = b->loan, .handle = b->handle,
                                 .alignment = b->alignment, .uncached = b->uncached,
                                 .cpu_cached = b->cpu_cached};
    probe_tracking_unlock(state);
    return b != NULL;
}

static bool probe_session_has_buffers(ProbeSession *state) {
    if (!state) return false;
    probe_tracking_lock(state);
    bool have = state->buffers != NULL;
    probe_tracking_unlock(state);
    return have;
}

static bool probe_session_query_backing(ProbeSession *state, uint64_t address,
                                        bool *backed, bool *uncached) {
    bool found = false, uncached_found = false;
    if (state) {
        probe_tracking_lock(state);
        ProbeBuffer *b = probe_buffer_at_locked(state, address, "query");
        found = b != NULL;
        uncached_found = b && b->uncached;
        probe_tracking_unlock(state);
    }
    if (backed) *backed = found;
    if (uncached) *uncached = uncached_found;
    return true;
}

static bool probe_session_backed_clear(ProbeSession *state, uint64_t addr, uint64_t bytes) {
    if (!state || !bytes || ((addr | bytes) & 4095) || addr > UINT64_MAX - bytes) return false;
    probe_tracking_lock(state);
    bool clear = !probe_buffer_overlap_locked(state, addr, bytes);
    probe_tracking_unlock(state);
    return clear;
}

static bool probe_session_create_transfer_memory_allowed(ProbeSession *state, uint64_t addr,
                                                         uint64_t bytes, uint64_t perm) {
    return addr && (perm == 0 || perm == 1 || perm == 3) &&
           probe_session_backed_clear(state, addr, bytes);
}

static bool probe_session_set_uncached(ProbeSession *state, uint64_t address, uint64_t bytes,
                                       uint64_t attribute, uint64_t value) {
    if (!state) return false;
    probe_tracking_lock(state);
    ProbeBuffer *found = probe_buffer_at_locked(state, address, "SetMemoryAttribute");
    bool handled = found && !found->cpu_cached && !found->uncached &&
                   bytes == found->loan.bytes && attribute == 8 && value == 8;
    if (handled) found->uncached = true;
    probe_tracking_unlock(state);
    return handled;
}

static bool probe_alloc_slot_locked(ProbeSession *state, ProbeBuffer *b, uint64_t addr,
                                    uint32_t bytes) {
    if (probe_buffer_find_locked(state, b->handle, "alloc")) {
        probe_tracking_unlock(state);
        probe_tracking_failure(b->handle, "alloc", "duplicate tracked handle");
    }
    if (bytes && addr <= UINT64_MAX - bytes && probe_buffer_overlap_locked(state, addr, bytes)) {
        probe_tracking_unlock(state);
        probe_tracking_failure(b->handle, "alloc", "stale ownership overlaps live backing");
    }
    if (!lf_probe_backing_unmapped(state->maps, addr, bytes)) return false;
    probe_buffer_link_locked(state, b, addr);
    b->state = PROBE_BUFFER_ALLOCATING;
    return true;
}

static KEvent *host_event_slot(unsigned slot) {
    KEvent *event = &host_events[slot];
    event->type = KOBJ_EVENT;
    return event;
}

static bool lf_probe_host_ioctl_size(uint32_t code, size_t *bytes) {
    size_t size;
    switch (code) {
    case LF_HOST_IOCTL_SYNCPT_READ: size = sizeof(struct lf_host_syncpt_read_args); break;
    case LF_HOST_IOCTL_SYNCPT_INCR: size = sizeof(struct lf_host_syncpt_incr_args); break;
    case LF_HOST_IOCTL_SYNCPT_WAIT: size = sizeof(struct lf_host_syncpt_wait_args); break;
    case LF_HOST_IOCTL_EVENT_SIGNAL: size = sizeof(struct lf_host_event_signal_args); break;
    case LF_HOST_IOCTL_EVENT_WAIT: size = sizeof(struct lf_host_event_wait_args); break;
    case LF_HOST_IOCTL_EVENT_WAIT_ASYNC: size = sizeof(struct lf_host_event_wait_async_args); break;
    case LF_HOST_IOCTL_EVENT_REGISTER: size = sizeof(struct lf_host_event_register_args); break;
    case LF_HOST_IOCTL_EVENT_UNREGISTER: size = sizeof(struct lf_host_event_register_args); break;
    case LF_HOST_IOCTL_EVENT_UNREGISTER_BATCH:
        size = sizeof(struct lf_host_event_unregister_batch_args);
        break;
    default: return false;
    }
    if (bytes) *bytes = size;
    return true;
}

static bool lf_probe_host_ioctl_shape(uint32_t token, uint32_t code, uint64_t bytes) {
    size_t expected;
    return token == 6 && lf_probe_host_ioctl_size(code, &expected) && bytes == expected;
}

static bool lf_probe_host_event_query_valid(uint32_t event_id) {
    uint32_t slot, syncpoint;
    return lf_host_event_decode(event_id, &slot, &syncpoint);
}

static void host_event_clear(unsigned slot) {
    if (slot >= LF_HOST_EVENT_SLOTS) return;
    klock();
    host_event_slot(slot)->signaled = false;
    kunlock();
}

static bool probe_join_readers(ProbeSession *state) {
    if (!state) return true;
    atomic_store_explicit(&state->stopping, true, memory_order_release);
    atomic_store_explicit(&state->host_stopping, true, memory_order_release);
    if (state->reader_started) {
        if (pthread_equal(pthread_self(), state->reader)) {
            LOG("[landfall] semaphore reader cannot join itself\n");
            landfall_request_stop("semaphore reader cleanup from reader");
            return false;
        }
        if (pthread_join(state->reader, NULL)) {
            LOG("[landfall] semaphore reader join failed\n");
            landfall_request_stop("semaphore reader join failed");
            return false;
        }
        state->reader_started = false;
    }
    if (state->host_reader_started) {
        if (pthread_equal(pthread_self(), state->host_reader)) {
            LOG("[landfall] host event reader cannot join itself\n");
            landfall_request_stop("host event reader cleanup from reader");
            return false;
        }
        if (pthread_join(state->host_reader, NULL)) {
            LOG("[landfall] host event reader join failed\n");
            landfall_request_stop("host event reader join failed");
            return false;
        }
        state->host_reader_started = false;
    }
    return true;
}

static bool host_reader_stop(ProbeSession *state) {
    if (!state || !state->host_reader_started) return true;
    if (pthread_equal(pthread_self(), state->host_reader)) {
        LOG("[landfall] host event reader cannot join itself\n");
        landfall_request_stop("host event reader cleanup from reader");
        return false;
    }
    atomic_store_explicit(&state->host_stopping, true, memory_order_release);
    if (pthread_join(state->host_reader, NULL)) {
        LOG("[landfall] host event reader join failed\n");
        landfall_request_stop("host event reader join failed");
        return false;
    }
    state->host_reader_started = false;
    atomic_store_explicit(&state->host_stopping, false, memory_order_release);
    return true;
}

static void *read_host_events(void *arg) {
    ProbeSession *state = arg;
    struct pollfd polls[LF_HOST_EVENT_SLOTS];
    unsigned slots[LF_HOST_EVENT_SLOTS];
    while (!atomic_load_explicit(&state->host_stopping, memory_order_acquire) &&
           !landfall_stop_requested()) {
        nfds_t count = 0;
        pthread_mutex_lock(&host_event_lock);
        for (unsigned i = 0; i < LF_HOST_EVENT_SLOTS; i++) {
            if (!state->host_active[i] || state->host_fds[i] < 0) continue;
            polls[count] = (struct pollfd){
                .fd = state->host_fds[i], .events = POLLIN, .revents = 0,
            };
            slots[count] = i;
            count++;
        }
        pthread_mutex_unlock(&host_event_lock);

        int rc = poll(polls, count, 50);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) {
            LOG("[landfall] host event poll failed rc=%d errno=%d\n", rc, errno);
            landfall_request_stop("host event poll failed");
            return NULL;
        }
        if (!rc) continue;

        for (nfds_t i = 0; i < count; i++) {
            if (!polls[i].revents) continue;
            if (polls[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                LOG("[landfall] host event poll failed flags=%x\n", polls[i].revents);
                landfall_request_stop("host event poll failed");
                return NULL;
            }
            if (!(polls[i].revents & (POLLIN | POLLPRI))) continue;
            pthread_mutex_lock(&host_event_lock);
            if (!state->host_active[slots[i]] || state->host_fds[slots[i]] != polls[i].fd) {
                pthread_mutex_unlock(&host_event_lock);
                continue;
            }
            uint64_t value;
            ssize_t got = read(polls[i].fd, &value, sizeof value);
            if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                pthread_mutex_unlock(&host_event_lock);
                continue;
            }
            if (got != (ssize_t)sizeof value) {
                pthread_mutex_unlock(&host_event_lock);
                LOG("[landfall] host event read failed rc=%zd errno=%d\n", got, errno);
                landfall_request_stop("host event read failed");
                return NULL;
            }
            while (read(polls[i].fd, &value, sizeof value) == (ssize_t)sizeof value) {}
            klock();
            kernel_signal(host_event_slot(slots[i]));
            kunlock();
            pthread_mutex_unlock(&host_event_lock);
        }
    }
    return NULL;
}

static void host_event_reset_slot(ProbeSession *state, unsigned slot) {
    if (!state || slot >= LF_HOST_EVENT_SLOTS) return;
    state->host_active[slot] = false;
    state->host_fds[slot] = -1;
    host_event_clear(slot);
}

static void host_event_note_ioctl(ProbeSession *state, uint32_t code, const uint8_t *arg) {
    switch (code) {
    case LF_HOST_IOCTL_EVENT_REGISTER:
    case LF_HOST_IOCTL_EVENT_UNREGISTER: {
        uint32_t event_id;
        memcpy(&event_id, arg, sizeof event_id);
        if (event_id < LF_HOST_EVENT_SLOTS) host_event_reset_slot(state, event_id);
        break;
    }
    case LF_HOST_IOCTL_EVENT_UNREGISTER_BATCH: {
        uint64_t mask;
        memcpy(&mask, arg, sizeof mask);
        for (unsigned i = 0; i < LF_HOST_EVENT_SLOTS; i++)
            if (mask & (UINT64_C(1) << i)) host_event_reset_slot(state, i);
        break;
    }
    case LF_HOST_IOCTL_EVENT_SIGNAL: {
        uint32_t event_id, slot;
        memcpy(&event_id, arg, sizeof event_id);
        if (lf_host_event_slot_for_signal(event_id, &slot) && slot < LF_HOST_EVENT_SLOTS)
            host_event_clear(slot);
        break;
    }
    default: break;
    }
}

static bool host_control_ioctl_shape(const IpcReq *req, uint32_t *code, size_t *bytes) {
    if (!req || req->cmd != 1 || req->data_size != 12 || !req->data ||
        req->nx != 1 || req->na != 1 || req->nb != 1 || req->nc != 1 ||
        req->a[0].size || req->b[0].size ||
        req->x[0].size != req->c[0].size || req->x[0].addr != req->c[0].addr)
        return false;
    uint32_t in[2];
    memcpy(in, req->data, sizeof in);
    size_t expected;
    if (!lf_probe_host_ioctl_shape(in[0], in[1], req->x[0].size))
        return false;
    (void)lf_probe_host_ioctl_size(in[1], &expected);
    if (code) *code = in[1];
    if (bytes) *bytes = expected;
    return true;
}

static void host_control_ioctl(ProbeSession *state, IpcReq *req, IpcResp *resp) {
    uint32_t code;
    size_t bytes;
    if (!state || !host_control_ioctl_shape(req, &code, &bytes) ||
        bytes > LF_PROBE_HOST_IOCTL_MAX_BYTES)
        landfall_stop("invalid host-control ioctl");

    uint32_t in[2];
    memcpy(in, req->data, sizeof in);
    uint8_t arg[LF_PROBE_HOST_IOCTL_MAX_BYTES];
    IpcBuf buf = req->x[0];
    struct iovec local = {arg, bytes};
    struct iovec remote = {(void *)(uintptr_t)buf.addr, bytes};
    if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)bytes)
        landfall_stop("unreadable host-control arguments");

    bool event_call = code == LF_HOST_IOCTL_EVENT_SIGNAL ||
                      code == LF_HOST_IOCTL_EVENT_WAIT ||
                      code == LF_HOST_IOCTL_EVENT_WAIT_ASYNC ||
                      code == LF_HOST_IOCTL_EVENT_REGISTER ||
                      code == LF_HOST_IOCTL_EVENT_UNREGISTER ||
                      code == LF_HOST_IOCTL_EVENT_UNREGISTER_BATCH;
    if (event_call) pthread_mutex_lock(&host_event_lock);
    uint32_t result = lf_nv_host_ioctl(state->client, state->token, in[0], code, arg, bytes);
    if (event_call && result == LF_NV_ERROR_SUCCESS)
        host_event_note_ioctl(state, code, arg);
    if (event_call) pthread_mutex_unlock(&host_event_lock);

    if (guest_swap_writev(&local, &remote, 1) != (ssize_t)bytes)
        landfall_stop("host-control reply write failed");
    uint32_t error = result;
    memcpy(resp->data, &error, sizeof error);
    resp_size(resp, sizeof error);
    LOG("[landfall] host-control ioctl %x result=%u\n", code, result);
}

static bool host_query_event(ProbeSession *state, uint32_t token, uint32_t event_id,
                             IpcResp *resp) {
    uint32_t slot, syncpoint;
    if (!state || !resp || token != 6 || !lf_host_event_decode(event_id, &slot, &syncpoint))
        return false;
    int fd = lf_nv_host_event_fd(state->client, state->token, token, event_id);
    if (fd < 0) return false;
    pthread_mutex_lock(&host_event_lock);
    if (state->host_closing) {
        pthread_mutex_unlock(&host_event_lock);
        return false;
    }
    state->host_fds[slot] = fd;
    state->host_active[slot] = true;
    host_event_clear(slot);
    if (!state->host_reader_started) {
        if (pthread_create(&state->host_reader, NULL, read_host_events, state)) {
            state->host_fds[slot] = -1;
            state->host_active[slot] = false;
            pthread_mutex_unlock(&host_event_lock);
            return false;
        }
        state->host_reader_started = true;
    }
    pthread_mutex_unlock(&host_event_lock);
    resp->copy_handles[resp->ncopy++] = kernel_new_handle(host_event_slot(slot));
    resp_size(resp, 4);
    LOG("[landfall] copied host event handle=%x slot=%u\n", resp->copy_handles[0], slot);
    return true;
}

static bool host_control_close(ProbeSession *state) {
    if (!state) return false;
    pthread_mutex_lock(&host_event_lock);
    if (state->host_closing) {
        pthread_mutex_unlock(&host_event_lock);
        return false;
    }
    state->host_closing = true;
    pthread_mutex_unlock(&host_event_lock);

    if (!host_reader_stop(state)) {
        pthread_mutex_lock(&host_event_lock);
        state->host_closing = false;
        pthread_mutex_unlock(&host_event_lock);
        return false;
    }

    pthread_mutex_lock(&host_event_lock);
    bool closed = lf_nv_close_host_control(state->client, state->token, 6);
    if (closed)
        for (unsigned i = 0; i < LF_HOST_EVENT_SLOTS; i++) host_event_reset_slot(state, i);
    state->host_closing = false;
    pthread_mutex_unlock(&host_event_lock);
    return closed;
}
static bool touches_heap(uint64_t addr, uint64_t n) {
    return addr < HEAP_BASE ? n > HEAP_BASE - addr : addr - HEAP_BASE < HEAP_MAX;
}
static bool lf_probe_backing_unmapped(const ProbeMap *maps, uint64_t addr, uint64_t bytes);

// This L4T kernel lacks smaps_rollup and PSI. Count resident plus swapped
// guest pages separately from the MAP_NORESERVE window. allocstall is a
// system-wide cumulative direct reclaim counter.
static void memory_sample(const char *stage, ProbeSession *state) {
    if (!landfall_device_probe && !sw_graphics_is_landfall()) return;
    if (!memory_stage_enabled(stage)) return;
    struct lf_memory_stats gpu = {0};
    if (state && state->client && state->token &&
        !lf_nv_memory_stats(state->client, state->token, &gpu)) {
        LOG("[landfall] memory stats failed at stage=%s\n", stage);
        landfall_request_stop("memory stats failed");
        return;
    }
    unsigned long rss = 0, pss = 0, swap = 0, guest = 0, reserved = 0, value;
    unsigned long available = 0, total = 0, unused = 0, stalls = 0;
    static unsigned long peak_pss;
    char line[512];
    bool inside = false;
    FILE *f = fopen("/proc/self/smaps", "r");
    if (!f) {
        LOG("[landfall] cannot read /proc/self/smaps\n");
        landfall_request_stop("memory sample failed");
        return;
    }
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx", &lo, &hi) == 2) {
            inside = lo >= GUEST_LO && hi <= GUEST_HI;
            if (inside) reserved += (hi - lo) >> 10;
        } else if (sscanf(line, "Rss: %lu", &value) == 1) {
            rss += value;
            if (inside) guest += value;
        } else if (sscanf(line, "Pss: %lu", &value) == 1) {
            pss += value;
        } else if (sscanf(line, "Swap: %lu", &value) == 1) {
            swap += value;
            if (inside) guest += value;
        }
    }
    fclose(f);
    if (pss > peak_pss) peak_pss = pss;
    f = fopen("/proc/meminfo", "r");
    if (!f) {
        LOG("[landfall] cannot read /proc/meminfo\n");
        landfall_request_stop("memory sample failed");
        return;
    }
    while (fgets(line, sizeof line, f)) {
        sscanf(line, "MemAvailable: %lu", &available);
        sscanf(line, "SwapTotal: %lu", &total);
        sscanf(line, "SwapFree: %lu", &unused);
    }
    fclose(f);
    f = fopen("/proc/vmstat", "r");
    if (!f) {
        LOG("[landfall] cannot read /proc/vmstat\n");
        landfall_request_stop("memory sample failed");
        return;
    }
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "allocstall%*s %lu", &value) == 1 ||
            sscanf(line, "allocstall %lu", &value) == 1) stalls += value;
    fclose(f);
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage)) {
        LOG("[landfall] getrusage failed at stage=%s\n", stage);
        landfall_request_stop("memory sample failed");
        return;
    }
    LOG("[landfall] memory stage=%s KiB reserved=%lu populated=%lu heap=%llu alias=%llu loan=%llu "
        "rss=%lu pss=%lu peak_rss=%ld peak_sample_pss=%lu available=%lu swap=%lu system_swap=%lu "
        "allocstall=%lu bytes gpu_va=%llu handles=%u requested=%llu backed=%llu retained=%llu cpu=%llu mapped=%llu\n",
        stage, reserved, guest, kernel_heap_size() >> 10, ALIAS_SIZE >> 10, transferred ? size >> 10 : 0,
        rss, pss, usage.ru_maxrss, peak_pss, available, swap, total - unused, stalls,
        gpu.gpu_reserved, gpu.handles, gpu.requested, gpu.backed, gpu.retained, gpu.cpu, gpu.mapped);
}

// Content comparison must not retain an allocation-sized copy.
static uint64_t guest_checksum(uint64_t address, size_t bytes) {
    const unsigned char *p = (const unsigned char *)(uintptr_t)address;
    uint64_t h1 = UINT64_C(14695981039346656037) ^ bytes;
    uint64_t h2 = UINT64_C(0x9e3779b97f4a7c15) ^ (bytes * UINT64_C(1099511628211));
    size_t off = 0;
    while (off + sizeof(uint64_t) <= bytes) {
        uint64_t word;
        memcpy(&word, p + off, sizeof word);
        h1 ^= word;
        h1 *= UINT64_C(1099511628211);
        h2 += word;
        h2 = (h2 << 17) | (h2 >> 47);
        h2 *= UINT64_C(0xbf58476d1ce4e5b9);
        off += sizeof(uint64_t);
    }
    while (off < bytes) {
        h1 ^= p[off];
        h1 *= UINT64_C(1099511628211);
        h2 ^= (uint64_t)p[off] << ((off & 7u) * 8u);
        off++;
    }
    return h1 ^ h2;
}

// Small buffers change their pages under running guest threads (guest_swap.h). Stopping the threads took 3 ms each
// time, at up to nine buffers a frame. Large ones, made while loading, still stop them: their copy takes long, and
// without other threads it can give the old pages back as it goes. SAVAGEWIND_LANDFALL_PAUSE_ALL=1 always stops them.
#define LIVE_SWAP_MAX (1u << 20)
static int pause_all = -1;
static bool live_swap(size_t bytes) {
    if (pause_all < 0) {
        const char *value = getenv("SAVAGEWIND_LANDFALL_PAUSE_ALL");
        pause_all = value && !strcmp(value, "1");
    }
    return !pause_all && bytes <= LIVE_SWAP_MAX;
}

static bool backing_begin(uint64_t addr, uint64_t bytes, bool live) {
    return live ? kernel_guest_exclusive_range_valid(addr, bytes) : kernel_guest_exclusive_begin(addr, bytes);
}

static void backing_end(bool live) {
    if (!live) kernel_guest_exclusive_end();
}

static bool free_probe_backing(ProbeSession *state, uint32_t args[6]) {
    probe_tracking_lock(state);
    ProbeBuffer *b = probe_buffer_find_locked(state, args[0], "free");
    if (!b) {
        probe_tracking_unlock(state);
        probe_tracking_failure(args[0], "free", "missing tracked node");
    }
    if (b->state != PROBE_BUFFER_ACTIVE) {
        probe_tracking_unlock(state);
        probe_tracking_failure(args[0], "free", "double release or concurrent transition");
    }
    uintptr_t address = b->loan.address;
    size_t bytes = b->loan.bytes;
    if (!address || !bytes) {
        probe_tracking_unlock(state);
        probe_tracking_failure(args[0], "free", "active node has no backing ownership");
    }
    probe_tracking_unlock(state);

    // Landfall keeps a freed buffer's GPU mappings until the GPU is done, so there is no need to wait here.
    bool live = live_swap(bytes);
    if (!backing_begin(address, bytes, live)) {
        return false;
    }

    probe_tracking_lock(state);
    b = probe_buffer_find_locked(state, args[0], "free");
    if (!b) {
        probe_tracking_unlock(state);
        backing_end(live);
        probe_tracking_failure(args[0], "free", "node disappeared before release");
    }
    if (b->state != PROBE_BUFFER_ACTIVE || b->loan.address != address || b->loan.bytes != bytes) {
        probe_tracking_unlock(state);
        backing_end(live);
        probe_tracking_failure(args[0], "free", "ownership changed while entering exclusive section");
    }
    b->state = PROBE_BUFFER_CLOSING;
    probe_tracking_unlock(state);

    bool ok = !heap_changed && lf_nvmap_free(state->client, state->token, args);
    bool retained = ok && b->loan.address;
    bool restored = false;
    uint64_t restore_start = landfall_load_profile_enabled() ? plat_now_ns() : 0;
    if (ok && !retained) restored = guest_restore_private_range(address, bytes, live);
    uint64_t restore_end = restore_start ? plat_now_ns() : 0;
    backing_end(live);
    if (restore_start && restored)
        LOG("[load-backing] end=%llu restore_ns=%llu bytes=%zu\n",
            (unsigned long long)restore_end, (unsigned long long)(restore_end - restore_start), bytes);

    if (retained) {
        probe_tracking_lock(state);
        if (b->state == PROBE_BUFFER_CLOSING) b->state = PROBE_BUFFER_ACTIVE;
        probe_tracking_unlock(state);
        landfall_stop("released buffer retained guest address");
    }
    if (!ok) {
        probe_tracking_lock(state);
        if (b->state == PROBE_BUFFER_CLOSING) b->state = PROBE_BUFFER_ACTIVE;
        probe_tracking_unlock(state);
        return false;
    }

    probe_tracking_lock(state);
    if (b->state != PROBE_BUFFER_CLOSING) {
        probe_tracking_unlock(state);
        probe_tracking_failure(args[0], "free", "node state changed during release");
    }
    if (!probe_buffer_unlink_locked(state, b)) {
        probe_tracking_unlock(state);
        probe_tracking_failure(args[0], "free", "node disappeared during release");
    }
    b->state = PROBE_BUFFER_ACTIVE;
    probe_tracking_unlock(state);
    free(b);
    if (!restored) landfall_stop("cached guest range restore failed");
    return true;
}

static bool alloc_probe_backing(ProbeSession *state, const uint32_t args[8],
                                uint64_t addr, uint32_t bytes) {
    ProbeBuffer *b = calloc(1, sizeof *b);
    if (!b) landfall_stop("nvmap allocation tracking failed");
    b->handle = args[0];
    b->alignment = args[3];
    b->cpu_cached = args[2] == 1;
    b->state = PROBE_BUFFER_ALLOCATING;

    const char *skip = getenv("SAVAGEWIND_LANDFALL_SKIP_EARLIER_VMAS");
    bool skip_earlier_vmas = skip && !strcmp(skip, "1");
    bool profile = landfall_load_profile_enabled();
    struct guest_loan_profile loan_profile = {0};
    uint64_t checksum_ns = 0, alloc_ns = 0, profile_end = 0;
    bool live = live_swap(bytes), exclusive_ok = backing_begin(addr, bytes, live);
    bool heap_ok = false, mapped_ok = false, alloc_ok = false, content_ok = false;
    bool linked = false;
    if (exclusive_ok) {
        heap_ok = !heap_changed;
        if (heap_ok) {
            b->loan = (struct guest_loan){.base = HEAP_BASE, .extent = kernel_heap_size(),
                .protected_base = pool, .protected_size = size,
                .skip_earlier_vmas = skip_earlier_vmas, .live = live};
            probe_tracking_lock(state);
            mapped_ok = probe_alloc_slot_locked(state, b, addr, bytes);
            if (mapped_ok && b->state == PROBE_BUFFER_ALLOCATING &&
                state->buffers != b) {
                probe_tracking_unlock(state);
                probe_tracking_failure(b->handle, "alloc", "node was not linked");
            }
            linked = b->state == PROBE_BUFFER_ALLOCATING && state->buffers == b;
            probe_tracking_unlock(state);
            if (mapped_ok) {
                struct lf_guest_memory mem = guest_memory(&b->loan);
                b->loan.profile = profile ? &loan_profile : NULL;
                uint64_t checksum_start = profile ? plat_now_ns() : 0;
                // With other threads running, a difference would prove nothing.
                uint64_t before = live ? 0 : guest_checksum(addr, bytes);
                uint64_t alloc_start = profile ? plat_now_ns() : 0;
                alloc_ok = lf_nvmap_alloc_flags(state->client, state->token, b->handle,
                                               args[2], args[3], addr, &mem);
                uint64_t alloc_end = profile ? plat_now_ns() : 0;
                b->loan.profile = NULL;
                if (alloc_ok) content_ok = live || guest_checksum(addr, bytes) == before;
                if (profile) {
                    profile_end = plat_now_ns();
                    checksum_ns = alloc_start - checksum_start + profile_end - alloc_end;
                    alloc_ns = alloc_end - alloc_start;
                }
                probe_tracking_lock(state);
                if (alloc_ok) {
                    if (b->state != PROBE_BUFFER_ALLOCATING) {
                        probe_tracking_unlock(state);
                        probe_tracking_failure(b->handle, "alloc", "stale node state");
                    }
                    if (b->loan.address != addr || b->loan.bytes != bytes) {
                        probe_tracking_unlock(state);
                        probe_tracking_failure(b->handle, "alloc", "owned range mismatch");
                    }
                    b->state = PROBE_BUFFER_ACTIVE;
                } else {
                    if (!probe_buffer_unlink_locked(state, b)) {
                        probe_tracking_unlock(state);
                        probe_tracking_failure(b->handle, "alloc", "node disappeared after failure");
                    }
                    linked = false;
                }
                probe_tracking_unlock(state);
            }
        }
        backing_end(live);
    }
    if (profile_end && content_ok) {
        uint64_t loan_ns = loan_profile.validate_ns + loan_profile.map_ns +
                           loan_profile.copy_ns + loan_profile.remap_ns;
        LOG("[load-backing] end=%llu alloc_ns=%llu checksum_ns=%llu validate_ns=%llu "
            "map_ns=%llu copy_ns=%llu remap_ns=%llu bytes=%u maps_scanned=%d\n",
            (unsigned long long)profile_end, (unsigned long long)(alloc_ns - loan_ns),
            (unsigned long long)checksum_ns, (unsigned long long)loan_profile.validate_ns,
            (unsigned long long)loan_profile.map_ns, (unsigned long long)loan_profile.copy_ns,
            (unsigned long long)loan_profile.remap_ns, bytes, loan_profile.maps_scanned);
    }
    if (!linked) free(b);
    if (!content_ok)
        LOG("[landfall] backing transition failed heap=%d mapped=%d exclusive=%d alloc=%d content=%d addr=%llx bytes=%u\n",
            heap_ok, mapped_ok, exclusive_ok, alloc_ok, content_ok,
            (unsigned long long)addr, bytes);
    return content_ok;
}

static int protect_loan(uintptr_t addr, size_t bytes, int allow) {
    int result = plat_protect(addr, bytes, allow ? PLAT_PROT_RW : PLAT_PROT_NONE);
    if (!allow) writable_forget();
    return result;
}

// The diagnostic admits one nvdrv service per process. Its copied event
// handles can outlive the service. No guest pointers survive shutdown.
static KEvent semaphore = {.type = KOBJ_EVENT};
static KEvent channel_error = {.type = KOBJ_EVENT};

static void *read_semaphore(void *arg) {
    ProbeSession *state = arg;
    struct pollfd p = {.fd = state->semaphore_fd, .events = POLLIN | POLLPRI};
    while (!state->stopping && !landfall_stop_requested()) {
        int rc = poll(&p, 1, 50);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0 || (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            LOG("[landfall] semaphore poll failed rc=%d flags=%x\n", rc, p.revents);
            landfall_request_stop("semaphore poll failed");
            return NULL;
        }
        klock();
        if (rc && (p.revents & (POLLIN | POLLPRI))) kernel_signal(&semaphore);
        // linux-channel.c:134 publishes the terminal error as 0xffff.
        if (state->error_status && *state->error_status == 0xffff) {
            state->error_status = NULL;
            kernel_signal(&channel_error);
        }
        kunlock();
    }
    return NULL;
}

static bool cleanup_probe(Service *service, ProbeSession *state, bool exclusive) {
    if (!state) return true;
    // The display pins both the session and the current front buffer. Close
    // before even a failed reader join or GPU drain can retain the client.
    if (landfall_direct_enabled()) vi_direct_shutdown(false);
    if (state->cleanup_failed) return false;
    if (!probe_join_readers(state)) {
        state->cleanup_failed = true;
        return false;
    }
    atomic_store_explicit(&probe_closing, true, memory_order_release);
    if (state->client) {
        int idle = lf_client_wait_idle(state->client, LF_PROBE_DRAIN_TIMEOUT_MS);
        if (idle != 1) {
            LOG("[landfall] cleanup drain %s; retaining resources\n",
                idle == 0 ? "timed out" : "failed");
            landfall_request_stop(idle == 0 ? "cleanup drain timed out" : "cleanup drain failed");
            state->cleanup_failed = true;
            return false;
        }
        LOG("[landfall] cleanup drain complete\n");
    }
    if (!state->disconnected) {
        bool held = false;
        if (exclusive) {
            struct ProbeRange { uint64_t address, bytes; } *ranges = NULL;
            size_t count = 0;
            probe_tracking_lock(state);
            for (ProbeBuffer *b = state->buffers; b; b = b->next) {
                if (b->state != PROBE_BUFFER_ACTIVE) {
                    uint32_t handle = b->handle;
                    probe_tracking_unlock(state);
                    probe_tracking_failure(handle, "cleanup", "buffer transition still active");
                }
                if (b->loan.address && b->loan.bytes) count++;
            }
            probe_tracking_unlock(state);
            if (count) {
                ranges = calloc(count, sizeof *ranges);
                if (!ranges) landfall_stop("cleanup backing snapshot allocation failed");
                size_t i = 0;
                probe_tracking_lock(state);
                for (ProbeBuffer *b = state->buffers; b; b = b->next) {
                    if (!b->loan.address || !b->loan.bytes) continue;
                    if (i >= count) {
                        probe_tracking_unlock(state);
                        free(ranges);
                        probe_tracking_failure(b->handle, "cleanup", "backing snapshot changed");
                    }
                    ranges[i++] = (struct ProbeRange){b->loan.address, b->loan.bytes};
                }
                probe_tracking_unlock(state);
            }
            for (size_t i = 0; i < count; i++) {
                bool ready = held
                    ? kernel_guest_exclusive_range_valid(ranges[i].address, ranges[i].bytes)
                    : kernel_guest_exclusive_begin(ranges[i].address, ranges[i].bytes);
                if (!ready) {
                    if (held) kernel_guest_exclusive_end();
                    free(ranges);
                    LOG("[landfall] backing exclusion failed during cleanup\n");
                    landfall_request_stop("backing exclusion failed during cleanup");
                    return false;
                }
                held = true;
            }
            free(ranges);
        }
        bool disconnected = !state->client || lf_nv_disconnect(state->client, state->token);
        if (held) kernel_guest_exclusive_end();
        if (!disconnected) {
            LOG("[landfall] nvdrv disconnect failed\n");
            landfall_request_stop("nvdrv disconnect failed");
            return false;
        }
        state->disconnected = true;
    }
    bool ownership_ok = true;
    probe_tracking_lock(state);
    ProbeBuffer *buffers = state->buffers;
    ProbeMap *maps = state->maps;
    state->buffers = NULL;
    memset(state->by_handle, 0, sizeof state->by_handle);
    free(state->by_address);
    state->by_address = NULL;
    state->buffer_count = state->address_capacity = 0;
    state->maps = NULL;
    probe_tracking_unlock(state);
    while (buffers) {
        ProbeBuffer *b = buffers;
        buffers = b->next;
        if (b->loan.address) {
            LOG("[landfall] released buffer retained guest address=%llx\n",
                (unsigned long long)b->loan.address);
            ownership_ok = false;
        }
        free(b);
    }
    while (maps) {
        ProbeMap *m = maps;
        maps = m->next;
        free(m);
    }
    if (state->client && !lf_client_destroy(state->client)) {
        LOG("[landfall] client destroy failed\n");
        landfall_request_stop("client destroy failed");
        return false;
    }
    if (service && service->state == state) service->state = NULL;
    if (device_session == state) device_session = NULL;
    if (device_service == service) device_service = NULL;
    if (active_service == service) active_service = NULL;
    if (client == state->client) client = NULL;
    owner_handle = 0;
    transferred = false;
    pthread_mutex_destroy(&state->tracking_lock);
    free(state);
    if (!ownership_ok) {
        landfall_request_stop("guest backing retained after release");
    }
    return true;
}

static void close_probe(Service *service) {
    if (!service) return;
    pthread_mutex_lock(&probe_cleanup_lock);
    ProbeSession *state = service->state;
    if (state && cleanup_probe(service, state, true)) {
        memory_sample("closed", NULL);
        sw_graphics_report("close");
    }
    pthread_mutex_unlock(&probe_cleanup_lock);
}

void landfall_shutdown(void) {
#ifdef SW_LANDFALL_CLIENT
    if (landfall_direct_enabled()) vi_direct_shutdown(false);
    pthread_mutex_lock(&probe_cleanup_lock);
    Service *service = device_service ? device_service : active_service;
    ProbeSession *state = device_session;
    if (!state && service) state = service->state;
    bool complete = true;
    if (state) {
        complete = cleanup_probe(service, state, false);
    } else if (client) {
        atomic_store_explicit(&probe_closing, true, memory_order_release);
        if (client_cleanup_failed) {
            complete = false;
        } else {
            int idle = lf_client_wait_idle(client, LF_PROBE_DRAIN_TIMEOUT_MS);
            if (idle != 1) {
                LOG("[landfall] shutdown drain %s; retaining client\n",
                    idle == 0 ? "timed out" : "failed");
                landfall_request_stop(idle == 0 ? "shutdown drain timed out" : "shutdown drain failed");
                client_cleanup_failed = true;
                complete = false;
            } else if (!lf_client_destroy(client)) {
                LOG("[landfall] client destroy failed during shutdown\n");
                landfall_request_stop("client destroy failed during shutdown");
                complete = false;
            } else {
                client = NULL;
                owner_handle = 0;
                transferred = false;
            }
        }
    }
    if (complete) {
        device_session = NULL;
        device_service = NULL;
        active_service = NULL;
        heap_changed = false;
        memory_sample("closed", NULL);
    }
    pthread_mutex_unlock(&probe_cleanup_lock);
    sw_graphics_report("shutdown");
#else
    sw_graphics_report("shutdown");
#endif
}

int landfall_probe_nvmap_backed_range(uint32_t handle, uint32_t offset,
                                      uint32_t size, uint32_t *out_size) {
    if (atomic_load_explicit(&probe_closing, memory_order_acquire)) return 0;
    ProbeSession *state = active_service ? active_service->state : NULL;
    if (!state || !state->initialized || state->owner != getpid()) return 0;
    return lf_nvmap_backed_range(state->client, state->token, handle, offset, size, out_size);
}

bool landfall_probe_display_fences_complete(const uint32_t (*fences)[2], unsigned count) {
    if (atomic_load_explicit(&probe_closing, memory_order_acquire)) return false;
    ProbeSession *state = active_service ? active_service->state : NULL;
    return state && state->initialized && state->owner == getpid() &&
           lf_nv_display_fences_complete(state->client, state->token, fences, count);
}

_Static_assert(sizeof(struct LandfallDisplayLayout) == sizeof(struct lf_display_layout),
               "Landfall display layout ABI");
_Static_assert(sizeof(struct LandfallDisplayParams) == sizeof(struct lf_display_params),
               "Landfall display params ABI");
static pthread_mutex_t present_frame_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t present_frame[LANDFALL_DISPLAY_PIXELS];
static struct lf_direct_display *direct_display;

// The HUD thread outlives the display, so it must not keep the client.
static pthread_mutex_t hud_client_lock = PTHREAD_MUTEX_INITIALIZER;
static lf_client *hud_client;

static void set_hud_client(lf_client *to) {
    pthread_mutex_lock(&hud_client_lock);
    hud_client = to;
    pthread_mutex_unlock(&hud_client_lock);
}

bool landfall_probe_hud(const uint32_t *rgba, unsigned width, unsigned height, unsigned x, unsigned y) {
    pthread_mutex_lock(&hud_client_lock);
    bool ok = hud_client && lf_display_hud(hud_client, rgba, width, height, x, y);
    pthread_mutex_unlock(&hud_client_lock);
    return ok;
}

int landfall_probe_direct_close(void) {
    set_hud_client(NULL);
    if (!direct_display) return 0;
    int rc = lf_direct_close(direct_display);
    direct_display = NULL;
    return rc;
}

int landfall_probe_direct_poll(int release_fd) {
    return lf_direct_wait(direct_display, release_fd, 0);
}

static bool probe_direct_open(ProbeSession *state, const struct lf_diagnostic_config *diag) {
    if (direct_display) return true;
    const char *invert = getenv("LANDFALL_DIRECT_INVERT");
    if (!invert) invert = "h"; // Upright on the OLED (Landfall experiments/gpu/direct-flip.c).
    if (strcmp(invert, "h") && strcmp(invert, "v")) {
        LOG("[landfall] LANDFALL_DIRECT_INVERT must be h or v\n");
        return false;
    }
    if (diag->capture_requested || lf_flag_enabled(getenv("SAVAGEWIND_SHOT_AT")) ||
        lf_flag_enabled(getenv("SAVAGEWIND_WINDOW_SHOT_AT")) ||
        lf_flag_enabled(getenv("SAVAGEWIND_FG_SHOT_AT"))) {
        LOG("[landfall] screen capture is unavailable with LANDFALL_PRESENT=direct. "
            "Use LANDFALL_PRESENT=nvdc for Landfall captures.\n");
        return false;
    }
    direct_display = lf_direct_open(state->client, state->token, *invert == 'h', *invert == 'v');
    if (!direct_display) {
        LOG("[landfall] direct display open failed errno=%d\n", errno);
        return false;
    }
    set_hud_client(state->client);
    LOG("[landfall] direct display opened invert=%s\n", invert);
    return true;
}

#define LF_PROBE_WORKER_MAX 128
static struct lf_worker_cpu {
    uint32_t handle;
    uint64_t entry;
    uint64_t cpu_ns;
} worker_prev[LF_PROBE_WORKER_MAX];
static unsigned worker_prev_count;

static void probe_worker_sample(struct lf_present_timing *timing) {
    KThreadCpu current[LF_PROBE_WORKER_MAX];
    int count = kernel_thread_cpu_snapshot(current, LF_PROBE_WORKER_MAX);
    uint32_t self = kernel_current_thread_handle();
    uint64_t total = 0, top_cpu = 0, top_entry = 0;
    uint32_t top_handle = 0, top_prio = 0, workers = 0;
    int have_top = 0;
    for (int i = 0; i < count; i++) {
        uint64_t delta = 0;
        for (unsigned j = 0; j < worker_prev_count; j++) {
            if (worker_prev[j].handle == current[i].handle &&
                worker_prev[j].entry == current[i].entry) {
                if (current[i].cpu_ns >= worker_prev[j].cpu_ns)
                    delta = current[i].cpu_ns - worker_prev[j].cpu_ns;
                break;
            }
        }
        if (current[i].handle != self) {
            workers++;
            total += delta;
            if (!have_top || delta > top_cpu) {
                have_top = 1;
                top_cpu = delta;
                top_handle = current[i].handle;
                top_prio = current[i].prio;
                top_entry = current[i].entry;
            }
        }
    }
    timing->worker_count = workers;
    timing->worker_cpu_ns = total;
    timing->worker_top_handle = top_handle;
    timing->worker_top_prio = top_prio;
    timing->worker_top_entry = top_entry;
    timing->worker_top_cpu_ns = top_cpu;
    for (int i = 0; i < count; i++) {
        worker_prev[i].handle = current[i].handle;
        worker_prev[i].entry = current[i].entry;
        worker_prev[i].cpu_ns = current[i].cpu_ns;
    }
    worker_prev_count = (unsigned)count;
}

int landfall_probe_present_blocklinear(uint32_t handle, uint32_t offset, uint32_t size,
                                       const struct LandfallDisplayLayout *layout,
                                       const struct LandfallDisplayParams *params,
                                       const uint32_t (*fences)[2], unsigned fence_count,
                                       uint32_t queue_index, uint64_t *out_present,
                                       int *out_release) {
    if (!layout || !params) return 0;
    if (atomic_load_explicit(&probe_closing, memory_order_acquire)) return 0;
    ProbeSession *state = active_service ? active_service->state : NULL;
    if (!state || !state->initialized || state->owner != getpid()) return 0;
    struct lf_display_layout lf_layout = {
        .width = layout->width,
        .height = layout->height,
        .format = layout->format,
        .pitch = layout->pitch,
        .kind = layout->kind,
        .block_height_log2 = layout->block_height_log2,
    };
    struct lf_display_params lf_params = {
        .crop = {params->crop[0], params->crop[1], params->crop[2], params->crop[3]},
        .scaling_mode = params->scaling_mode,
        .transform = params->transform,
        .sticky_transform = params->sticky_transform,
        .swap_interval = params->swap_interval,
    };
    struct lf_diagnostic_config diag;
    int valid = lf_diagnostic_config_env(&diag);
    if (landfall_direct_enabled()) {
        if (!valid) {
            LOG("[landfall] invalid capture settings for direct display\n");
            return 0;
        }
        if (!out_release || !probe_direct_open(state, &diag)) return 0;
        int fd = lf_nvmap_present_direct(direct_display, handle, offset, size, &lf_layout,
                                         &lf_params, fences, fence_count);
        if (fd < 0) {
            LOG("[landfall] direct flip failed slot=%u handle=%u offset=%x size=%x errno=%d\n",
                queue_index, handle, offset, size, errno);
            return 0;
        }
        *out_release = fd;
        landfall_hud_frame();
        if (diag.enabled) cache_flush_frame();
        return 1;
    }
    struct lf_present_call call = {
        .queue_index = queue_index,
        .handle = handle,
        .offset = offset,
        .size = size,
        .timing_enabled = diag.enabled ? 1 : 0,
    };
    const char *release_core = getenv("SAVAGEWIND_LANDFALL_DISPLAY_RELEASE_CORE");
    bool host_work = release_core && !strcmp(release_core, "1");
    // The guest still owns the dequeued slot until the synchronous display
    // operation finishes. Let other guest threads use this core meanwhile.
    if (host_work) kernel_host_work_begin();
    if (pthread_mutex_lock(&present_frame_lock)) {
        if (host_work) kernel_host_work_end();
        return 0;
    }
    int ok = lf_nvmap_present_blocklinear_ex(state->client, state->token, handle, offset,
                                            size, &lf_layout, &lf_params, fences,
                                            fence_count, present_frame,
                                            LANDFALL_DISPLAY_PIXELS,
                                            diag.enabled ? &call.timing : NULL);
    if (ok && (diag.timing || diag.capture)) probe_worker_sample(&call.timing);
    if (ok) ok = landfall_present_submit_ex(present_frame, LANDFALL_DISPLAY_PIXELS, &call);
    if (ok && diag.enabled) cache_flush_frame();
    if (out_present) *out_present = ok && diag.pipeline ? call.present_index : 0;
    pthread_mutex_unlock(&present_frame_lock);
    if (host_work) kernel_host_work_end();
    if (!ok)
        LOG("[landfall] present failed handle=%u offset=%x size=%x\n", handle, offset, size);
    return ok;
}

void landfall_probe_present_pump(void) {
    if (!landfall_direct_enabled()) landfall_present_pump();  // (direct: vi.c has its own thread)
}

void landfall_probe_present_shutdown(void) {
    if (landfall_direct_enabled()) {
        vi_direct_shutdown(false);
        return;
    }
    if (!pthread_mutex_lock(&present_frame_lock)) {
        worker_prev_count = 0;
        pthread_mutex_unlock(&present_frame_lock);
    }
    landfall_present_shutdown();
}

// Ranges that were readable and writable at the last look, neighbors joined. Reading /proc/self/maps takes about 10 ms
// once GPU buffers have split the heap into thousands of mappings, and every file read asks. Joined, the heap is one
// range. Buffer changes swap one writable mapping for another, so only a lost permission makes this untrue.
static struct {
    pthread_mutex_t lock;
    unsigned count;
    struct { uint64_t lo, hi; } range[64];
} writable = {.lock = PTHREAD_MUTEX_INITIALIZER};

static bool writable_known(uint64_t addr, uint64_t end) {
    for (unsigned i = 0; i < writable.count; i++)
        if (addr >= writable.range[i].lo && end <= writable.range[i].hi) return true;
    return false;
}

static void writable_forget(void) {
    pthread_mutex_lock(&writable.lock);
    writable.count = 0;
    pthread_mutex_unlock(&writable.lock);
}

// Look again and remember the joined ranges. Requires the lock.
static bool writable_scan(uint64_t addr, uint64_t end) {
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return false;
    guest_swap_block();  // a range being swapped is read-only for a moment
    char *line = NULL, perms[5];
    size_t capacity = 0;
    uint64_t lo, hi, from = 0, to = 0;
    bool found = false, more;
    writable.count = 0;
    do {
        more = getline(&line, &capacity, maps) >= 0;
        if (more && sscanf(line, "%" SCNx64 "-%" SCNx64 " %4s", &lo, &hi, perms) != 3) continue;
        bool usable = more && perms[0] == 'r' && perms[1] == 'w';
        if (usable && lo == to) {
            to = hi;
            continue;
        }
        if (from < to) {
            found |= addr >= from && end <= to;
            // Everything the guest can pass lies between these. Beyond the table, a range is just looked up again.
            if (to > GUEST_LO && from < GUEST_HI && writable.count < sizeof writable.range / sizeof *writable.range) {
                writable.range[writable.count].lo = from;
                writable.range[writable.count++].hi = to;
            }
        }
        from = usable ? lo : 0;
        to = usable ? hi : 0;
    } while (more);
    guest_swap_unblock();
    free(line);
    fclose(maps);
    return found;
}

// Check both destinations before the ioctl so a bad second descriptor cannot cause a partial scatter write.
static bool query_buffer(uint64_t addr, size_t bytes, uint64_t base, uint64_t extent) {
    if (!bytes || addr < base || bytes > extent || addr - base > extent - bytes ||
        addr > UINT64_MAX - bytes ||
        (addr < pool ? pool - addr < bytes : addr - pool < size)) return false;
    pthread_mutex_lock(&writable.lock);
    bool valid = writable_known(addr, addr + bytes) || writable_scan(addr, addr + bytes);
    pthread_mutex_unlock(&writable.lock);
    return valid;
}

static bool lf_probe_nvmap_alloc_supported(uint32_t heap, uint32_t flags,
                                           uint32_t alignment, uint32_t bytes,
                                           uint32_t kind, uint32_t pad) {
    bool cpu_cached = flags == 1 && lf_nvmap_cached_backing_extent(bytes, alignment);
    bool wc = !flags && alignment == 131072 && lf_nvmap_sdk_wc_size_supported(bytes);
    return !heap && !kind && !pad && (cpu_cached || wc);
}

static bool lf_probe_nvmap_map_wc(uint32_t flags, uint32_t kind,
                                  uint32_t requested_page, uint32_t bytes,
                                  uint64_t length, uint64_t fixed) {
    return !flags && lf_nvmap_kind_supported(kind) && requested_page == 65536 &&
           !length && !fixed && lf_nvmap_sdk_wc_size_supported(bytes) &&
           (!lf_nvmap_kind_is_compressed(kind) || !(bytes % 65536));
}

static bool lf_probe_nvmap_map_wc_cached(uint32_t flags, uint32_t kind,
                                         uint32_t requested_page, uint32_t bytes,
                                         uint64_t length, uint64_t fixed) {
    uint32_t backing = lf_nvmap_wc_backing_extent(bytes);
    return flags == 5 && !kind && requested_page == 65536 &&
           lf_nvmap_sdk_wc_size_supported(bytes) && backing >= 65536 &&
           !(backing % 65536) && fixed && !(fixed % 65536) && length == backing;
}

// GPU cacheability is independent of the CPU mapping's cache policy.
static bool lf_probe_uncached_auto(uint32_t flags, uint32_t kind,
                                    uint32_t requested_page, uint32_t bytes,
                                    uint64_t length, uint64_t fixed) {
    uint32_t backing = lf_nvmap_padded_extent(bytes);
    if (!backing) backing = bytes;
    return flags == 4 && lf_nvmap_kind_supported(kind) && requested_page == 65536 &&
           !length && !fixed && lf_nvmap_sdk_wc_size_supported(bytes) &&
           (!lf_nvmap_kind_is_compressed(kind) || !(backing % 65536));
}

static bool lf_probe_nvmap_map_cached(uint32_t flags, uint32_t kind,
                                      uint32_t requested_page, uint32_t bytes,
                                      uint32_t alignment, uint64_t length,
                                      uint64_t fixed) {
    uint32_t extent = lf_nvmap_cached_backing_extent(bytes, alignment);
    if (flags != 4 || requested_page != 65536 || length || fixed || !extent ||
        !lf_nvmap_kind_supported(kind)) return false;
    // GM20B compression requires big PTEs and maps the whole padded backing.
    return !lf_nvmap_kind_is_compressed(kind) || !(extent % 65536);
}

static bool lf_probe_nvmap_map_cached_fixed(uint32_t flags, uint32_t kind,
                                            uint32_t requested_page, uint32_t bytes,
                                            uint32_t alignment, uint64_t length,
                                            uint64_t fixed) {
    uint32_t extent = lf_nvmap_cached_backing_extent(bytes, alignment);
    return flags == 5 && !kind && requested_page == 65536 && fixed &&
           !(fixed % 65536) && extent && !(extent % 65536) && length == extent;
}

static bool lf_probe_nvmap_modify(lf_client *client, lf_session session,
                                  const uint32_t args[10]) {
    if (!args || !lf_nvmap_modify_flags_supported(args[0])) return false;
    uint64_t buffer_offset, mapping_size, va;
    memcpy(&buffer_offset, &args[4], sizeof buffer_offset);
    memcpy(&mapping_size, &args[6], sizeof mapping_size);
    memcpy(&va, &args[8], sizeof va);
    return lf_nvmap_modify(client, session, args[0], args[1], args[2], args[3],
                           buffer_offset, mapping_size, va);
}

enum {
    LF_KICKOFF_CMD = 11,
    LF_KICKOFF_TYPE = 6,
    LF_KICKOFF_DATA_SIZE = 12,
    LF_KICKOFF_CHANNEL = 5,
    LF_KICKOFF_IOCTL = 0xc018481bu,
    LF_KICKOFF_ARGS_SIZE = 24,
    LF_KICKOFF_ENTRY_BYTES = 8,
    LF_KICKOFF_MAX_ENTRIES = 32765u,
    LF_KICKOFF_FLAGS_BASE = 4u,
    LF_KICKOFF_FLAGS_SYNCPT = 0x104u,
};

struct KickoffEntry {
    uint64_t address;
    uint32_t words;
};

struct KickoffBuffer {
    uint64_t address;
    uint64_t size;
};

struct KickoffDescriptorPair {
    struct KickoffBuffer static_buffer;
    struct KickoffBuffer mapped_buffer;
    bool static_present;
    bool mapped_present;
};

struct KickoffDescriptors {
    struct KickoffDescriptorPair args;
    struct KickoffDescriptorPair entries;
    struct KickoffDescriptorPair output;
};

struct KickoffBuffers {
    struct KickoffBuffer args;
    struct KickoffBuffer entries;
    struct KickoffBuffer output;
};

static bool lf_guest_buffer(uint64_t address, uint64_t size);

static uint64_t kickoff_buffer_address(uint32_t lo, uint32_t hi) {
    return hi | ((uint64_t)((lo >> 12) & 0xf) << 32) |
           ((uint64_t)((lo >> 6) & 7) << 36);
}

static bool kickoff_buffer_empty(IpcBuf buffer) {
    return !buffer.addr && !buffer.size;
}

static struct KickoffBuffer kickoff_static_buffer(uint32_t lo, uint32_t hi) {
    return (struct KickoffBuffer){
        .address = kickoff_buffer_address(lo, hi),
        .size = lo >> 16,
    };
}

static bool kickoff_static_empty(uint32_t lo, uint32_t hi) {
    return !(lo & 0xffffffc0u) && !hi;
}

static struct KickoffBuffer kickoff_map_buffer(const uint32_t *words) {
    return (struct KickoffBuffer){
        .address = words[1] | ((uint64_t)(words[2] >> 28) << 32) |
                   ((uint64_t)((words[2] >> 2) & 7) << 36),
        .size = words[0] | ((uint64_t)((words[2] >> 24) & 0xf) << 32),
    };
}

static bool kickoff_map_empty(const uint32_t *words) {
    return !words[0] && !words[1] && !words[2];
}

static struct KickoffBuffer kickoff_recv_buffer(uint32_t lo, uint32_t hi) {
    return (struct KickoffBuffer){
        .address = lo | ((uint64_t)(hi & 0xffffu) << 32),
        .size = hi >> 16,
    };
}

static bool kickoff_recv_empty(uint32_t lo, uint32_t hi) {
    return !lo && !hi;
}

static bool kickoff_descriptors_valid(const struct KickoffDescriptors *descriptors,
                                      struct KickoffBuffers *out) {
    if (!descriptors || !out ||
        descriptors->args.static_present == descriptors->args.mapped_present ||
        descriptors->entries.static_present == descriptors->entries.mapped_present ||
        descriptors->output.static_present == descriptors->output.mapped_present) return false;
    struct KickoffBuffers buffers = {
        .args = descriptors->args.static_present ? descriptors->args.static_buffer
                                                 : descriptors->args.mapped_buffer,
        .entries = descriptors->entries.static_present ? descriptors->entries.static_buffer
                                                       : descriptors->entries.mapped_buffer,
        .output = descriptors->output.static_present ? descriptors->output.static_buffer
                                                     : descriptors->output.mapped_buffer,
    };
    if (!buffers.args.address || buffers.args.size != LF_KICKOFF_ARGS_SIZE ||
        !buffers.entries.address || !buffers.entries.size ||
        buffers.entries.size % LF_KICKOFF_ENTRY_BYTES ||
        buffers.entries.size > (uint64_t)LF_KICKOFF_MAX_ENTRIES * LF_KICKOFF_ENTRY_BYTES ||
        !buffers.output.address || buffers.output.size != LF_KICKOFF_ARGS_SIZE ||
        buffers.output.address != buffers.args.address) return false;
    *out = buffers;
    return true;
}

static struct KickoffDescriptorPair kickoff_request_pair(IpcBuf static_buffer,
                                                         IpcBuf mapped_buffer) {
    return (struct KickoffDescriptorPair){
        .static_buffer = {.address = static_buffer.addr, .size = static_buffer.size},
        .mapped_buffer = {.address = mapped_buffer.addr, .size = mapped_buffer.size},
        .static_present = !kickoff_buffer_empty(static_buffer),
        .mapped_present = !kickoff_buffer_empty(mapped_buffer),
    };
}

static bool kickoff_request_buffers(const IpcReq *req, struct KickoffBuffers *out) {
    if (!req || !out) return false;
    struct KickoffDescriptors descriptors = {
        .args = kickoff_request_pair(req->x[0], req->a[0]),
        .entries = kickoff_request_pair(req->x[1], req->a[1]),
        .output = kickoff_request_pair(req->c[0], req->b[0]),
    };
    return kickoff_descriptors_valid(&descriptors, out);
}

static bool kickoff_request_shape(const IpcReq *req) {
    if (!req || !req->data || req->type != LF_KICKOFF_TYPE || req->cmd != LF_KICKOFF_CMD ||
        req->data_size != LF_KICKOFF_DATA_SIZE || req->nx != 2 || req->na != 2 ||
        req->nb != 1 || req->nc != 1 || req->ncopy || req->nmove ||
        req->domain_obj || req->ndomain_in) return false;
    uint32_t in[3];
    memcpy(in, req->data, sizeof in);
    if (in[0] != LF_KICKOFF_CHANNEL || in[1] != LF_KICKOFF_IOCTL || in[2]) return false;
    struct KickoffBuffers buffers;
    return kickoff_request_buffers(req, &buffers);
}

static bool kickoff_args_valid(const uint32_t args[6], uint32_t count) {
    if (!args || !count || count > LF_KICKOFF_MAX_ENTRIES || args[2] != count || args[4]) return false;
    if (args[3] == LF_KICKOFF_FLAGS_BASE) return args[5] == 0;
    if (args[3] == LF_KICKOFF_FLAGS_SYNCPT) return true;
    return false;
}

static bool kickoff_entry_decode(uint64_t raw, struct KickoffEntry *out) {
    uint32_t word0 = (uint32_t)raw;
    uint32_t word1 = (uint32_t)(raw >> 32);
    if (word1 & ~0xfffffeffu) return false;
    uint64_t address = word0 | ((uint64_t)(word1 & 0xffu) << 32);
    uint32_t words = (word1 >> 10) & 0x1fffffu;
    if (!words || (address & 3u)) return false;
    uint64_t bytes = (uint64_t)words * 4u;
    if (bytes > (UINT64_C(1) << 40) - address || address > UINT64_MAX - bytes) return false;
    if (out) *out = (struct KickoffEntry){.address = address, .words = words};
    return true;
}

static bool kickoff_buffers_valid(const IpcReq *req, uint32_t count,
                                  struct KickoffBuffers *out) {
    struct KickoffBuffers buffers;
    if (!out || !count || count > LF_KICKOFF_MAX_ENTRIES ||
        !kickoff_request_buffers(req, &buffers) ||
        buffers.entries.size != (uint64_t)count * LF_KICKOFF_ENTRY_BYTES) return false;
    *out = buffers;
    return true;
}

static bool kickoff_svc_message(const uint32_t *msg) {
    if (!msg || msg[0] != 0x01220006u || msg[1] != 0x00000c0bu ||
        msg[16] != 0x49434653u || msg[17] != 1 || msg[18] != LF_KICKOFF_CMD ||
        msg[19] != 0 || msg[20] != LF_KICKOFF_CHANNEL || msg[21] != LF_KICKOFF_IOCTL ||
        msg[22] != 0) return false;
    struct KickoffDescriptors descriptors = {
        .args = {
            .static_buffer = kickoff_static_buffer(msg[2], msg[3]),
            .mapped_buffer = kickoff_map_buffer(msg + 6),
            .static_present = !kickoff_static_empty(msg[2], msg[3]),
            .mapped_present = !kickoff_map_empty(msg + 6),
        },
        .entries = {
            .static_buffer = kickoff_static_buffer(msg[4], msg[5]),
            .mapped_buffer = kickoff_map_buffer(msg + 9),
            .static_present = !kickoff_static_empty(msg[4], msg[5]),
            .mapped_present = !kickoff_map_empty(msg + 9),
        },
        .output = {
            .static_buffer = kickoff_recv_buffer(msg[26], msg[27]),
            .mapped_buffer = kickoff_map_buffer(msg + 12),
            .static_present = !kickoff_recv_empty(msg[26], msg[27]),
            .mapped_present = !kickoff_map_empty(msg + 12),
        },
    };
    struct KickoffBuffers buffers;
    if (!kickoff_descriptors_valid(&descriptors, &buffers)) return false;
    return descriptors.output.mapped_present ? msg[25] == 0
                                             : msg[25] == LF_KICKOFF_ARGS_SIZE;
}

static uint32_t lf_probe_inout_device(uint32_t request) {
    switch ((request >> 8) & 0xff) {
    case 0x01: return 3; // nvmap
    case 0x41: return 2; // address space
    case 0x48: return 5; // GPU channel
    default: return 0;
    }
}

// Landfall nvshim/session.h, libnx nx/source/services/nv.c _nvCmdInitialize.
// The SVC gate validates the complete shape before the runtime IPC parser.
static void nvdrv_request(Service *service, IpcReq *req, IpcResp *resp) {
    if (atomic_load_explicit(&probe_closing, memory_order_acquire))
        landfall_stop("nvdrv request during shutdown");
    ProbeSession *state = service->state;
    bool detail = !diag_fast_enabled();
    if (state && !state->initialized && req->cmd == 3 && req->data_size == 4 &&
        req->ncopy == 2 && req->copy_handles[0] == 0xffff8001) {
        uint32_t bytes;
        memcpy(&bytes, req->data, sizeof bytes);
        klock();
        KObject *object = handle_get(req->copy_handles[1]);
        KTransferMem *loan = (KTransferMem *)object;
        bool valid = object && object->type == KOBJ_TMEM && loan->addr == pool &&
                     loan->size == bytes && bytes == size;
        kunlock();
        if (valid && lf_nv_initialize(state->client, state->token, pool, bytes)) {
            owner_handle = req->copy_handles[1];
            state->initialized = true;
            resp->result = 0;
            LOG("[landfall] nvdrv Initialize accepted %u bytes\n", bytes);
            return;
        }
    }
    // libnx nv.c _nvSetClientPID. The runtime's IWindowController in
    // services/am.c supplies 0x1234. Never trust PID placeholder words in TLS.
    if (state && state->initialized && !state->owner && req->cmd == 8 && req->data_size == 8) {
        uint64_t aruid;
        memcpy(&aruid, req->data, sizeof aruid);
        if (aruid == 0x1234) {
            state->owner = getpid();
            resp->result = 0;
            LOG("[landfall] bound nvdrv to guest process\n");
            return;
        }
    }
    // https://switchbrew.org/w/index.php?title=NV_services
    // Command 13 is a per-client request gated by a system setting.
    // The probe exposes that setting as disabled. No firmware RAM is reserved.
    if (state && state->owner == getpid() && req->cmd == 13 && req->data_size == 8) {
        uint64_t requested;
        memcpy(&requested, req->data, sizeof requested);
        if (requested <= 1) {
            state->margin_requested = requested != 0;
            LOG("[landfall] firmware margin requested=%d effective=0 (probe policy)\n",
                state->margin_requested);
            resp->result = 0;
            return;
        }
    }
    // libnx nv.c nvClose takes a single u32 and returns NvError.
    if (state && state->owner == getpid() && req->cmd == 2 && req->data_size == 4 &&
        !req->na && !req->nb && !req->nc && !req->nx) {
        uint32_t token;
        memcpy(&token, req->data, sizeof token);
        bool closed = false;
        const char *kind = NULL;
        if (token == 4) {
            closed = lf_nv_close_tsg(state->client, state->token, token);
            kind = "TSG";
        } else if (token == 5) {
            klock();
            state->error_status = NULL;
            kunlock();
            closed = lf_nv_close_channel(state->client, state->token, token);
            kind = "channel";
        } else if (token == 6) {
            closed = host_control_close(state);
            kind = "host-control";
        }
        if (closed) {
            LOG("[landfall] closed %s token %u\n", kind, token);
            resp_size(resp, 4);
            return;
        }
    }
    // libnx nv.c nvOpen, map-alias input and a descriptor/error pair.
    if (state && state->owner == getpid() && req->cmd == 0 && req->na == 1) {
        char path[32];
        IpcBuf in = req->a[0];
        if (!in.size || in.size > sizeof path || in.addr < GUEST_LO ||
            in.addr > GUEST_HI - in.size)
            landfall_stop("invalid nvOpen path descriptor");
        struct iovec local = {path, in.size}, remote = {(void *)(uintptr_t)in.addr, in.size};
        if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)in.size)
            landfall_stop("unreadable nvOpen path");
        if (detail) LOG("[landfall] nvOpen %.*s\n", (int)in.size, path);
        uint32_t token = lf_nv_open_control(state->client, state->token, path, in.size);
        if (!token) token = lf_nv_open_address_space(state->client, state->token, path, in.size);
        if (!token) token = lf_nv_open_nvmap(state->client, state->token, path, in.size);
        if (!token) token = lf_nv_open_tsg(state->client, state->token, path, in.size);
        if (!token) token = lf_nv_open_channel(state->client, state->token, path, in.size);
        if (token) {
            uint32_t out[2] = {token, 0};
            memcpy(resp->data, out, sizeof out);
            resp_size(resp, sizeof out);
            resp->result = 0;
            if (detail) LOG("[landfall] opened L4T node token %u\n", token);
            return;
        }
    }
    // libnx nv.c nvIoctl2 command 11 and nvidia/ioctl/nvchannel.c
    // nvioctlChannel_KickoffPb. The entries are separately staged by the guest.
    if (state && state->owner == getpid() && kickoff_request_shape(req)) {
        uint32_t in[2], args[6];
        memcpy(in, req->data, sizeof in);
        struct KickoffBuffers buffers;
        struct iovec local_args = {args, sizeof args};
        bool fast = diag_fast_enabled();
        if (!fast) LOG("[landfall] KickoffPb token=%u request=%x\n", in[0], in[1]);
        if (!kickoff_request_buffers(req, &buffers)) {
            LOG("[landfall] KickoffPb rejected malformed buffer descriptors\n");
            landfall_stop("malformed KickoffPb request");
        }
        struct iovec guest_args = {(void *)(uintptr_t)buffers.args.address, sizeof args};
        if (!lf_guest_buffer(buffers.args.address, sizeof args) ||
            process_vm_readv(getpid(), &local_args, 1, &guest_args, 1, 0) != (ssize_t)sizeof args) {
            LOG("[landfall] KickoffPb rejected unreadable arguments\n");
            landfall_stop("unreadable KickoffPb arguments");
        }
        uint32_t count = args[2];
        if (!fast)
            LOG("[landfall] KickoffPb gpfifo=%x:%08x count=%u flags=%x fence=%u:%u\n",
                args[1], args[0], count, args[3], args[4], args[5]);
        if (!kickoff_args_valid(args, count) ||
            !kickoff_buffers_valid(req, count, &buffers)) {
            LOG("[landfall] KickoffPb rejected malformed arguments or entry descriptors\n");
            landfall_stop("malformed KickoffPb request");
        }

        size_t entry_bytes = (size_t)buffers.entries.size;
        if (!lf_guest_buffer(buffers.entries.address, entry_bytes)) {
            LOG("[landfall] KickoffPb rejected unreadable entries at %llx\n",
                (unsigned long long)buffers.entries.address);
            landfall_stop("unreadable KickoffPb entries");
        }
        uint64_t *entries = calloc(count, sizeof *entries);
        if (!entries) landfall_stop("KickoffPb allocation failed");
        struct iovec local_entries = {entries, entry_bytes};
        struct iovec guest_entries = {(void *)(uintptr_t)buffers.entries.address, entry_bytes};
        if (process_vm_readv(getpid(), &local_entries, 1, &guest_entries, 1, 0) != (ssize_t)entry_bytes) {
            LOG("[landfall] KickoffPb failed to read entries\n");
            free(entries);
            landfall_stop("unreadable KickoffPb entries");
        }
        for (uint32_t i = 0; i < count; i++) {
            struct KickoffEntry decoded;
            if (!kickoff_entry_decode(entries[i], &decoded)) {
                LOG("[landfall] KickoffPb rejected malformed entry %u raw=%08x:%08x\n",
                    i, (uint32_t)(entries[i] >> 32), (uint32_t)entries[i]);
                free(entries);
                landfall_stop("malformed KickoffPb entry");
            }
            if (!fast && i < 4) {
                uint32_t hi = (uint32_t)(entries[i] >> 32);
                LOG("[landfall] KickoffPb entry %u raw=%08x:%08x address=%x:%08x words=%u "
                    "not_main=%u no_prefetch=%u\n", i, hi, (uint32_t)entries[i],
                    (uint32_t)(decoded.address >> 32), (uint32_t)decoded.address, decoded.words,
                    (hi >> 9) & 1u, (hi >> 31) & 1u);
            }
        }
        if (!fast && count > 4) LOG("[landfall] KickoffPb logged first 4 of %u entries\n", count);

        if (!fast) LOG("[landfall] KickoffPb submitting %u entries\n", count);
        if (!lf_nv_channel_kickoff(state->client, state->token, in[0], args, entries, count)) {
            LOG("[landfall] KickoffPb rejected; last-submission.bin records the attempt\n");
            memory_sample("kickoff-failed", state);
            free(entries);
            landfall_stop("KickoffPb failed");
        }
        free(entries);
        struct iovec guest_output = {(void *)(uintptr_t)buffers.output.address, sizeof args};
        if (!lf_guest_buffer(buffers.output.address, sizeof args) ||
            guest_swap_writev(&local_args, &guest_output, 1) != (ssize_t)sizeof args) {
            LOG("[landfall] KickoffPb could not update the guest fence\n");
            landfall_stop("KickoffPb fence write failed");
        }
        if (fast) {
            unsigned progress = atomic_fetch_add_explicit(&fast_kickoff_progress, 1,
                                                           memory_order_relaxed) + 1;
            if (!(progress & 1023u))
                LOG("[landfall] fast progress kickoffs=%u fence=%u:%u\n", progress, args[4], args[5]);
        } else {
            LOG("[landfall] KickoffPb submitted fence=%u:%u\n", args[4], args[5]);
        }
        memory_sample("kickoff", state);
        resp_size(resp, 4);
        return;
    }
    // Input-only ioctls from libnx nvhost-as-gpu.c and nvchannel.c.
    if (state && state->owner == getpid() && req->cmd == 1 && req->data_size == 12 &&
        req->nx == 1 && req->nc == 1 && req->na == 1 && req->nb == 1 &&
        !req->a[0].size && !req->b[0].size && !req->c[0].size &&
        req->x[0].addr == req->c[0].addr && (req->x[0].size == 40 || req->x[0].size == 8 || req->x[0].size == 4)) {
        uint32_t in[2], args[10];
        memcpy(in, req->data, sizeof in);
        IpcBuf buf = req->x[0];
        struct iovec local = {args, buf.size}, remote = {(void *)(uintptr_t)buf.addr, buf.size};
        bool set_map = buf.size == 4 && in[0] == 5 && in[1] == 0x40044801;
        bool set_user = buf.size == 8 && in[0] == 5 && in[1] == 0x40084714;
        bool timeout = buf.size == 4 && in[0] == 5 && in[1] == 0x40044803;
        bool bind = buf.size == 4 && in[0] == 2 && in[1] == 0x40044101;
        bool init = buf.size == 40 && in[0] == 2 && in[1] == 0x40284109;
        if ((!set_map && !set_user && !timeout && !bind && !init) ||
            !query_buffer(buf.addr, buf.size, STACK_BASE, STACK_SIZE) ||
            process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)buf.size)
            landfall_stop("invalid AS ioctl arguments");
        if (!init) {
            bool ok;
            if (set_user) {
                uint64_t value;
                memcpy(&value, args, sizeof value);
                LOG("[landfall] SetUserData channel=%u value=%llx\n", in[0], value);
                ok = lf_nv_channel_user_data(state->client, state->token, in[0], value);
            } else if (timeout) {
                LOG("[landfall] SetTimeout channel=%u ms=%u\n", in[0], args[0]);
                ok = lf_nv_channel_timeout(state->client, state->token, in[0], args[0]);
            } else {
                LOG("[landfall] %s token=%u\n", set_map ? "SetNvmapFd" : "AS BindChannel", args[0]);
                ok = set_map ? lf_nv_channel_set_nvmap(state->client, state->token, in[0], args[0])
                             : lf_nv_as_bind_channel(state->client, state->token, in[0], args[0]);
            }
            if (!ok) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            if (set_user) LOG("[landfall] stored channel user data\n");
            else if (timeout) LOG("[landfall] set L4T channel timeout ms=%u\n", args[0]);
            else if (set_map) LOG("[landfall] associated channel with session nvmap\n");
            else LOG("[landfall] bound channel to L4T address space\n");
            resp_size(resp, 4);
            return;
        }
        LOG("[landfall] InitializeEx flags=%x fd=%x page=%x reserved=%x tail=%x,%x,%x,%x,%x,%x\n",
            args[0], args[1], args[2], args[3], args[4], args[5], args[6], args[7], args[8], args[9]);
        if (!lf_nv_as_initialize(state->client, state->token, in[0], args, sizeof args))
            landfall_stop("AS InitializeEx failed");
        LOG("[landfall] created L4T address space, awaiting region query\n");
        memory_sample("as", state);
        resp_size(resp, 4);
        return;
    }
    if (state && state->owner == getpid() && req->cmd == 1 && req->data_size == 12) {
        uint32_t in[2];
        memcpy(in, req->data, sizeof in);
        if (in[0] == 6) {
            host_control_ioctl(state, req, resp);
            return;
        }
    }
    if (state && state->owner == getpid() && req->cmd == 1 && req->data_size == 12 &&
        req->nx == 1 && req->nc == 1 && req->na == 1 && req->nb == 1 &&
        !req->a[0].size && !req->b[0].size && req->c[0].size == req->x[0].size &&
        req->x[0].addr == req->c[0].addr &&
        (req->x[0].size == 4 || req->x[0].size == 16 || req->x[0].size == 64 || req->x[0].size == 24 || req->x[0].size == 8 || req->x[0].size == 12 || req->x[0].size == 32 || req->x[0].size == 40 || req->x[0].size == 20)) {
        uint32_t in[2], args[16];
        memcpy(in, req->data, sizeof in);
        IpcBuf buf = req->x[0];
        struct iovec local = {args, buf.size}, remote = {(void *)(uintptr_t)buf.addr, buf.size};
        bool fifo = in[1] == 0xc020481a && buf.size == 32;
        bool object = in[1] == 0xc0104809 && buf.size == 16;
        bool zcull = in[1] == 0xc010480b && buf.size == 16;
        bool notifier = in[1] == 0xc018480c && buf.size == 24;
        bool timeslice = in[1] == 0xc004481d && buf.size == 4;
        uint32_t device = lf_probe_inout_device(in[1]);
        if (!device || in[0] != device ||
            !query_buffer(buf.addr, buf.size, STACK_BASE, STACK_SIZE) ||
            process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)buf.size)
            landfall_stop("invalid nvdrv ioctl arguments");
        if (zcull) {
            LOG("[landfall] ZCullBind va=%x:%08x mode=%u pad=%x\n", args[1], args[0], args[2], args[3]);
            if (!lf_nv_channel_zcull(state->client, state->token, in[0], args)) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            LOG("[landfall] bound L4T ZCull context\n");
            memory_sample("zcull", state);
        } else if (timeslice) {
            LOG("[landfall] SetTimeslice value=%u\n", args[0]);
            if (!lf_nv_channel_timeslice(state->client, state->token, in[0], args[0])) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            LOG("[landfall] verified L4T TSG timeslice us=%u\n", args[0]);
            memory_sample("timeslice", state);
        } else if (notifier) {
            LOG("[landfall] SetErrorNotifier offset=%x:%x size=%x:%x handle=%u pad=%x\n",
                args[1], args[0], args[3], args[2], args[4], args[5]);
            klock();
            bool ok = state->semaphore_fd >= 0 &&
                lf_nv_channel_notifier(state->client, state->token, in[0], args, &state->error_status);
            kunlock();
            if (!ok) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            LOG("[landfall] registered L4T channel notifier\n");
            memory_sample("notifier", state);
        } else if (object) {
            LOG("[landfall] AllocObjCtx class=%x flags=%x id=%x:%08x\n", args[0], args[1], args[3], args[2]);
            if (!lf_nv_channel_object(state->client, state->token, in[0], args)) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            LOG("[landfall] created L4T graphics context class=%x\n", args[0]);
            memory_sample("object", state);
        } else if (fifo) {
            LOG("[landfall] AllocGpfifoEx2 entries=%u flags=%x args=%x,%x,%x,%x,%x,%x\n",
                args[0], args[1], args[2], args[3], args[4], args[5], args[6], args[7]);
            if (!lf_nv_channel_fifo(state->client, state->token, in[0], args)) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            LOG("[landfall] FIFO syncpoint=%u value=%u\n", args[3], args[4]);
            memory_sample("fifo", state);
        } else if (in[1] == 0xc0180105 && buf.size == 24) {
            if (detail) LOG("[landfall] Free handle=%u pad=%x\n", args[0], args[1]);
            if (!free_probe_backing(state, args)) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            memory_sample("freed", state);
        } else if (in[0] == 2 && in[1] == 0xc0084105 && buf.size == 8) {
            // libnx nvhost-as-gpu.c UnmapBuffer takes the GPU base VA.
            uint64_t va;
            memcpy(&va, args, sizeof va);
            if (detail) LOG("[landfall] UnmapBuffer va=%llx\n", (unsigned long long)va);
            if (!lf_nv_as_unmap_wait(state->client, state->token, in[0], va,
                                     LF_PROBE_DRAIN_TIMEOUT_MS)) {
                LOG("[landfall] UnmapBuffer failed token=%u request=%x va=%llx\n",
                    in[0], in[1], (unsigned long long)va);
                landfall_stop("UnmapBuffer failed");
            }
            if (detail) LOG("[landfall] UnmapBuffer complete va=%llx\n", (unsigned long long)va);
        } else if (in[1] == 0xc0284106 && buf.size == 40) {
            if (detail)
                LOG("[landfall] MapBufferEx flags=%x kind=%x handle=%u page=%x start=%x:%08x bytes=%x:%08x va=%x:%08x\n",
                    args[0], args[1], args[2], args[3], args[5], args[4], args[7], args[6], args[9], args[8]);
            if (lf_nvmap_modify_flags_supported(args[0])) {
                if (!lf_probe_nvmap_modify(state->client, state->token, args)) {
                    LOG("[landfall] stopped at unsupported nvdrv request\n");
                    landfall_stop("unsupported nvdrv request");
                }
                if (detail)
                    LOG("[landfall] verified GPU mapping Modify kind=%x offset=%x:%08x bytes=%x:%08x va=%x:%08x\n",
                        args[1], args[5], args[4], args[7], args[6], args[9], args[8]);
                resp_size(resp, 4);
                return;
            }
            // As in Landfall memory.h, use a small page when the entire
            // linear buffer is smaller than the non-fixed big-page hint.
            uint64_t va;
            ProbeBufferInfo b = {0};
            bool have_buffer = probe_buffer_lookup(state, args[2], &b);
            uint64_t length, fixed;
            memcpy(&length, &args[6], sizeof length);
            memcpy(&fixed, &args[8], sizeof fixed);
            bool mapped = false;
            if (have_buffer && b.cpu_cached && !args[4] && !args[5] &&
                lf_probe_nvmap_map_cached_fixed(args[0], args[1], args[3], b.loan.bytes,
                                                b.alignment, length, fixed)) {
                mapped = lf_nvmap_map_cached(state->client, state->token, args[2], fixed, length, &va);
            } else if (have_buffer && b.cpu_cached && !args[4] && !args[5] &&
                lf_probe_nvmap_map_cached(args[0], args[1], args[3], b.loan.bytes,
                                          b.alignment, length, fixed)) {
                mapped = lf_nvmap_map_auto_cached(state->client, state->token, args[2],
                                                  args[1], &va, &args[3]);
            } else if (have_buffer && b.uncached && args[3] == 65536 && !args[4] && !args[5]) {
                if (lf_probe_nvmap_map_wc(args[0], args[1], args[3],
                                           b.loan.bytes, length, fixed)) {
                    if (b.loan.bytes % 65536) {
                        mapped = lf_nvmap_map_kind(state->client, state->token, args[2], args[1],
                                                   4096, 0, &va);
                        args[3] = 4096;
                    } else {
                        mapped = lf_nvmap_map_auto(state->client, state->token, args[2], args[0],
                                                   args[1], &va, &args[3]);
                    }
                } else if (lf_probe_nvmap_map_wc_cached(args[0], args[1], args[3],
                                                        b.loan.bytes, length, fixed)) {
                    // libnx NvMapBufferFlags_FixedOffset | NvMapBufferFlags_IsCacheable.
                    mapped = lf_nvmap_map_cached(state->client, state->token, args[2], fixed, length, &va);
                } else if (lf_probe_uncached_auto(args[0], args[1], args[3],
                                                  b.loan.bytes, length, fixed)) {
                    mapped = lf_nvmap_map_auto_cached(state->client, state->token, args[2],
                                                      args[1], &va, &args[3]);
                }
            }
            if (!mapped) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            memcpy(&args[8], &va, sizeof va);
            if (detail) LOG("[landfall] SDK GPU mapping va=%llx page=%u\n", va, args[3]);
            memory_sample(fixed ? "fixed" : args[1] ? "tiled" : "mapped", state);
        } else if (in[1] == 0xc00c0109 && buf.size == 12) {
            if (detail) LOG("[landfall] Param handle=%u property=%u\n", args[0], args[1]);
            if (!lf_nvmap_param(state->client, state->token, args[0], args[1], &args[2])) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            if (detail) LOG("[landfall] returned Param %u value=%u\n", args[1], args[2]);
        } else if (in[1] == 0xc0200104 && buf.size == 32) {
            if (detail)
                LOG("[landfall] Alloc handle=%u heap=%x flags=%x align=%u kind_pad=%x,%x address=%x:%08x\n",
                    args[0], args[1], args[2], args[3], args[4], args[5], args[7], args[6]);
            memory_sample("alloc", state);
            uint64_t addr = (uint64_t)args[7] << 32 | args[6];
            uint32_t bytes = lf_nvmap_size(state->client, state->token, args[0]);
            if (!lf_probe_nvmap_alloc_supported(args[1], args[2], args[3], bytes,
                                                args[4], args[5])) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            if (!alloc_probe_backing(state, args, addr, bytes)) {
                LOG("[landfall] rejected backing transition\n");
                landfall_stop("rejected backing transition");
            }
            memory_sample("backed", state);
        } else if (in[1] == 0xc0080101 && buf.size == 8) {
            // libnx nvmap.c Create exchanges two u32s, size and handle.
            args[1] = lf_nvmap_create(state->client, state->token, in[0], args[0]);
            if (detail) LOG("[landfall] nvmap Create size=%u handle=%u\n", args[0], args[1]);
            memory_sample("create", state);
            if (!args[1]) {
                landfall_stop("nvmap Create failed");
            }
        } else if (in[1] == 0xc008010e && buf.size == 8) {
            // libnx nvmap.c GetId: out id, in handle.
            if (detail) LOG("[landfall] nvmap GetId handle=%u\n", args[1]);
            if (!lf_nvmap_get_id(state->client, state->token, args[1], &args[0])) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            if (detail) LOG("[landfall] returned nvmap id=%u\n", args[0]);
        } else if (in[1] == 0xc0184102 && buf.size == 24) {
            if (detail)
                LOG("[landfall] AllocSpace pages=%x page=%x flags=%x pad=%x offset=%x:%08x\n",
                    args[0], args[1], args[2], args[3], args[5], args[4]);
            if (!lf_nv_as_reserve(state->client, state->token, in[0], args, buf.size)) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            if (detail) LOG("[landfall] reserved GPU VA %x:%08x\n", args[5], args[4]);
            memory_sample("reserved", state);
        } else if (in[1] == 0xc0144114 && buf.size == 20) {
            uint64_t va = (uint64_t)args[3] << 16;
            if (detail)
                LOG("[landfall] Remap flags=%x kind=%x handle=%u handle_offset=%x va=%x:%08x pages=%x\n",
                    args[0] & 0xffffu, args[0] >> 16, args[1], args[2],
                    (uint32_t)(va >> 32), (uint32_t)va, args[4]);
            if (!lf_nv_as_remap(state->client, state->token, in[0], args, buf.size)) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            if (detail)
                LOG("[landfall] mapped sparse GPU VA %x:%08x kind=%x pages=%x\n",
                    (uint32_t)(va >> 32), (uint32_t)va, args[0] >> 16, args[4]);
            memory_sample("remap", state);
        } else {
            if (in[1] != 0xc0404108 || buf.size != 64 ||
                !lf_nv_as_regions(state->client, state->token, in[0], args, sizeof args, NULL, 0))
                landfall_stop("unsupported AS ioctl");
            if (detail) LOG("[landfall] returned region size=%u\n", args[2]);
        }
        if (guest_swap_writev(&local, &remote, 1) != (ssize_t)buf.size)
            landfall_stop("nvdrv ioctl reply write failed");
        resp_size(resp, 4);
        return;
    }
    // libnx nv.c nvQueryEvent. Every HIPC copy needs a fresh handle.
    if (state && state->owner == getpid() && req->cmd == 4 && req->data_size == 8) {
        uint32_t in[2];
        memcpy(in, req->data, sizeof in);
        if (in[0] == 6) {
            if (!host_query_event(state, in[0], in[1], resp))
                landfall_stop("host event open failed");
            return;
        }
        if (lf_nv_channel_error_event(state->client, state->token, in[0], in[1])) {
            resp->copy_handles[resp->ncopy++] = kernel_new_handle(&channel_error);
            resp_size(resp, 4);
            LOG("[landfall] copied channel error event handle=%x\n", resp->copy_handles[0]);
            return;
        }
        int fd = lf_nv_semaphore_fd(state->client, state->token, in[0], in[1]);
        if (fd < 0) landfall_stop("control semaphore open failed");
        if (state->semaphore_fd < 0) {
            state->semaphore_fd = fd;
            if (pthread_create(&state->reader, NULL, read_semaphore, state))
                landfall_stop("semaphore reader start failed");
            state->reader_started = true;
        }
        resp->copy_handles[resp->ncopy++] = kernel_new_handle(&semaphore);
        resp_size(resp, 4);
        LOG("[landfall] copied control semaphore event handle=%x\n", resp->copy_handles[0]);
        return;
    }
    // libnx nv.c nvIoctl. Output-only _IOR uses a zero-length X
    // descriptor and an aliased C output, with empty A and B alternatives.
    if (state && state->owner == getpid() && req->cmd == 1 && req->data_size == 12 &&
        req->nx == 1 && req->nc == 1 && req->na == 1 && req->nb == 1 &&
        !req->a[0].size && !req->b[0].size && !req->x[0].size &&
        req->x[0].addr == req->c[0].addr) {
        uint32_t in[2], reply[10];
        memcpy(in, req->data, sizeof in);
        IpcBuf out = req->c[0];
        if (detail) LOG("[landfall] Ioctl token=%u request=%x length=%llu\n", in[0], in[1], out.size);
        if (!out.size || out.size > sizeof reply ||
            !query_buffer(out.addr, out.size, STACK_BASE, STACK_SIZE) ||
            !lf_nv_control_query(state->client, state->token, in[0], in[1],
                                 reply, out.size, NULL, 0))
            landfall_stop("invalid control query");
        struct iovec local = {reply, out.size}, remote = {(void *)(uintptr_t)out.addr, out.size};
        if (guest_swap_writev(&local, &remote, 1) != (ssize_t)out.size)
            landfall_stop("control query reply write failed");
        report_dispatch();
        if (detail) LOG("[landfall] returned L4T query %x first word=%x\n", in[1], reply[0]);
        if (detail && in[1] == 0x80084714) LOG("[landfall] ZBC color=%x depth=%x\n", reply[0], reply[1]);
        resp_size(resp, 4);
        return;
    }
    // libnx nv.c nvIoctl3. For this stack-backed query the first output
    // aliases the input. Landfall supplies both outputs from one L4T ioctl.
    if (state && state->owner == getpid() && req->cmd == 12 && req->data_size == 12 &&
        req->nx == 1 && req->nc == 2 && !req->a[0].size && !req->b[0].size && !req->b[1].size) {
        uint32_t in[2];
        memcpy(in, req->data, sizeof in);
        uint8_t reply[176 + 160];
        uint64_t addr = req->x[0].addr;
        size_t n = req->x[0].size, extra = req->c[1].size;
        if (detail) LOG("[landfall] Ioctl3 token=%u request=%x lengths=%zu,%zu\n", in[0], in[1], n, extra);
        uint64_t out = req->c[1].addr;
        bool regions = in[1] == 0xc0404108;
        bool vsm = in[1] == 0xc0084713;
        if (n > sizeof reply || extra > sizeof reply - n ||
            req->c[0].addr != addr || req->c[0].size != n ||
            !query_buffer(addr, n, STACK_BASE, STACK_SIZE))
            landfall_stop("invalid Ioctl3 input descriptor");
        if (vsm || regions) {
            if (n != (regions ? 64 : 8) || extra != (regions ? 48 : 4) ||
                !query_buffer(out, extra, HEAP_BASE, kernel_heap_size()))
                landfall_stop("invalid Ioctl3 output descriptor");
        } else if (n < 16 || extra < 4 || out != addr + n ||
                   !query_buffer(out, extra, STACK_BASE, STACK_SIZE))
            landfall_stop("invalid Ioctl3 output descriptor");

        struct iovec local = {reply, n};
        struct iovec remote[] = {{(void *)(uintptr_t)addr, n}, {(void *)(uintptr_t)out, extra}};
        if (process_vm_readv(getpid(), &local, 1, remote, 1, 0) != (ssize_t)n)
            landfall_stop("unreadable Ioctl3 input");
        if (regions) {
            if (!lf_nv_as_regions(state->client, state->token, in[0], reply, n, reply + n, extra))
                landfall_stop("AS region query failed");
        } else if (!lf_nv_control_query(state->client, state->token, in[0], in[1],
                                        reply, n, reply + n, extra))
            landfall_stop("control query failed");
        local.iov_len = n + extra;
        if (guest_swap_writev(&local, remote, 2) != (ssize_t)(n + extra))
            landfall_stop("Ioctl3 reply write failed");
        uint32_t value;
        memcpy(&value, reply + n, sizeof value);
        if (landfall_graphics_active()) report_dispatch();
        if (detail) LOG("[landfall] returned L4T query %x first word=%x\n", in[1], value);
        resp_size(resp, 4);  // zero NvError in the initialized response
        return;
    }
    // SDK NVN nvhost-ctrl-gpu ZBC_SET_TABLE: send-only X buffer with an
    // empty C descriptor aliased to the same guest address. Switchroot
    // 1ae0167d os/linux/ioctl_ctrl.c:1720-1756 and gk20a/gr_gk20a.c:3955-4055.
    if (state && state->owner == getpid() && req->cmd == 1 && req->data_size == 12 &&
        req->nx == 1 && req->na == 1 && req->nb == 1 && req->nc == 1 &&
        !req->a[0].size && !req->b[0].size && !req->c[0].size &&
        req->x[0].size == 44 && req->x[0].addr == req->c[0].addr) {
        uint32_t in[2], args[11];
        memcpy(in, req->data, sizeof in);
        if (in[0] == 1 && in[1] == 0x402c4703) {
            IpcBuf buf = req->x[0];
            struct iovec local = {args, sizeof args};
            struct iovec remote = {(void *)(uintptr_t)buf.addr, sizeof args};
            if (!query_buffer(buf.addr, sizeof args, STACK_BASE, STACK_SIZE) ||
                process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)sizeof args) {
                LOG("[landfall] stopped at unreadable ZbcSetTable arguments\n");
                landfall_stop("unreadable ZbcSetTable arguments");
            }
            LOG("[landfall] ZbcSetTable type=%u format=%x color_ds=%x,%x,%x,%x color_l2=%x,%x,%x,%x depth=%x\n",
                args[10], args[9], args[0], args[1], args[2], args[3], args[4], args[5],
                args[6], args[7], args[8]);
            if (!lf_nv_control_set_zbc(state->client, state->token, in[0], args, sizeof args)) {
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
            LOG("[landfall] set L4T ZBC entry\n");
            memory_sample("zbc", state);
            resp_size(resp, 4);
            return;
        }
    }
    LOG("[landfall] rejected nvdrv command %u\n", req->cmd);
    LOG("[landfall] stopped at unsupported nvdrv request\n");
    landfall_stop("unsupported nvdrv request");
}
#endif

#ifndef SW_LANDFALL_CLIENT
void landfall_shutdown(void) {
    sw_graphics_report("shutdown");
}

int landfall_probe_nvmap_backed_range(uint32_t handle, uint32_t offset,
                                      uint32_t size, uint32_t *out_size) {
    (void)handle;
    (void)offset;
    (void)size;
    (void)out_size;
    return 0;
}
bool landfall_probe_display_fences_complete(const uint32_t (*fences)[2], unsigned count) {
    (void)fences;
    (void)count;
    return false;
}
int landfall_probe_present_blocklinear(uint32_t handle, uint32_t offset, uint32_t size,
                                       const struct LandfallDisplayLayout *layout,
                                       const struct LandfallDisplayParams *params,
                                       const uint32_t (*fences)[2], unsigned fence_count,
                                       uint32_t queue_index, uint64_t *out_present,
                                       int *out_release) {
    (void)handle;
    (void)offset;
    (void)size;
    (void)layout;
    (void)params;
    (void)fences;
    (void)fence_count;
    (void)queue_index;
    (void)out_present;
    (void)out_release;
    return 0;
}
void landfall_probe_present_pump(void) {}
void landfall_probe_present_shutdown(void) {}
#endif

Service *landfall_open_nvdrv(const unsigned char *name, size_t length) {
#ifdef SW_LANDFALL_CLIENT
    if (atomic_load_explicit(&probe_closing, memory_order_acquire))
        landfall_stop("nvdrv opened during shutdown");
    if (initializing && transferred) {
        if (device_session || device_service)
            landfall_stop("second nvdrv session");
        ProbeSession *state = calloc(1, sizeof *state);
        if (!state) landfall_stop("nvdrv session allocation failed");
        probe_session_init(state);
        state->client = client;
        state->token = lf_nv_connect(state->client, name, length);
        if (!state->token) {
            free(state);
            landfall_stop("nvdrv connection failed");
        }
        Service *service = service_new("nvdrv", nvdrv_request, state);
        service->on_close = close_probe;
        active_service = service;
        device_session = state;
        device_service = service;
        LOG("[landfall] opened embedded nvdrv session\n");
        return service;
    }
#else
    (void)name;
    (void)length;
#endif
    LOG("[landfall] nvdrv requested outside the verified lookup\n");
    landfall_stop("nvdrv requested outside verified lookup");
}

void landfall_graphics(Cpu *c, const char *name, bool initialize) {
    if (!landfall_graphics_active()) return;
#ifdef SW_LANDFALL_CLIENT
    if (atomic_load_explicit(&probe_closing, memory_order_acquire))
        landfall_stop("SDK graphics call during shutdown");
#endif
    if (landfall_stop_requested()) {
        if (kernel_current_thread()) rt_unwind_point();
        return;
    }
    uint64_t entry = loader_find_symbol_in("sdk", name);
    if (!entry || !dispatch_lookup(entry) || initializing) {
        LOG("[landfall] invalid SDK entry %s\n", name);
        landfall_stop("invalid SDK entry");
    }
    LOG("[landfall] calling SDK %s\n", name);
    if (initialize) {
        sw_graphics_count_renderer_start();
        pool = c->x[0];
        size = c->x[1];
        initializing = true;
#ifdef SW_LANDFALL_CLIENT
        if (landfall_graphics_active()) bootstrap = loader_find_symbol_in("sdk", "nvnBootstrapLoader");
        memory_sample("graphics", NULL);
#endif
    }
    guest_call(c, entry);
    if (initialize) {
#ifdef SW_LANDFALL_CLIENT
        if (active_service && !owner_handle) {
            ProbeSession *state = active_service->state;
            if (state->initialized && state->owner == getpid() && state->margin_requested) {
                if (landfall_device_probe || (sw_graphics_is_landfall() && !landfall_probe)) {
                    LOG("[landfall] SDK graphics ready, continuing to device setup\n");
                    initializing = false;
                    return;
                }
                close_probe(active_service);
                if (landfall_stop_requested())
                    landfall_finish(landfall_exit_status(), "probe cleanup failed");
                LOG("[landfall] PASS SDK InitializeGraphics returned after nvdrv setup\n");
                landfall_finish(0, "probe pass");
            }
        }
#endif
        LOG("[landfall] InitializeGraphics returned before nvdrv\n");
        landfall_stop("InitializeGraphics returned before nvdrv");
    }
}

#ifdef SW_LANDFALL_CLIENT
static bool tipc_get_service_name(const uint32_t *msg, char name[9]) {
    if (!msg || (msg[0] & 0xffffu) != 17 || msg[1] != 2) return false;
    const uint8_t *raw = (const uint8_t *)(msg + 2);
    unsigned n = 0;
    while (n < 8 && raw[n]) {
        name[n] = raw[n] >= 0x20 && raw[n] < 0x7f ? (char)raw[n] : '?';
        n++;
    }
    name[n] = '\0';
    return n > 0;
}

// Horizon's per-thread IPC message buffer is 0x100 bytes (Eden
// KThread::ThreadLocalRegion::MessageBufferSize; runtime/ipc.c replies use the same limit).
#define LF_IPC_MAX_WORDS 64u
#define LF_CMIF_MAGIC 0x49434653u

typedef struct {
    uint16_t type;
    uint8_t nx, na, nb, nc;
    uint8_t ncopy, nmove;
    uint8_t recv_static_mode, recv_statics;
    uint16_t data_words;
    bool has_special;
    bool send_pid;
    const uint32_t *copy_handles;
    const uint32_t *move_handles;
    const uint32_t *x;
    const uint32_t *a;
    const uint32_t *b;
    const uint32_t *c;
    const uint32_t *recv_list;
    const uint32_t *raw;
    const uint32_t *aligned;
    uint32_t raw_offset_words;
    uint32_t aligned_offset_words;
    uint32_t end_words;
    uint32_t total_words;
} LfHipc;

typedef struct {
    uint64_t address;
    uint32_t size;
    uint32_t index;
} LfStaticDescriptor;

typedef struct {
    uint64_t address;
    uint64_t size;
    uint32_t mode;
} LfBufferDescriptor;

typedef struct {
    uint64_t address;
    uint32_t size;
} LfRecvStaticDescriptor;

typedef struct {
    LfHipc hipc;
    bool domain;
    bool close;
    uint32_t object;
    uint32_t command;
    const uint8_t *payload;
    uint32_t payload_bytes;
    uint32_t payload_words;
} LfCmif;

static bool lf_hipc_parse(const uint32_t *msg, LfHipc *out) {
    if (!msg || !out) return false;
    memset(out, 0, sizeof *out);
    uint32_t w0 = msg[0], w1 = msg[1];
    // Explicit receive-static lists are supported (mode > 2). Auto modes 1 and 2 are not observed.
    if ((w1 >> 14) & 0x3fu) return false;
    if ((w1 >> 20) & 0x7ffu) return false;
    uint32_t recv_static_mode = (w1 >> 10) & 0xfu;
    if (recv_static_mode == 1 || recv_static_mode == 2) return false;
    uint32_t recv_statics = recv_static_mode > 2u ? recv_static_mode - 2u : 0u;
    if (recv_statics > 13u) return false;
    out->type = (uint16_t)(w0 & 0xffffu);
    out->nx = (uint8_t)((w0 >> 16) & 0xfu);
    out->na = (uint8_t)((w0 >> 20) & 0xfu);
    out->nb = (uint8_t)((w0 >> 24) & 0xfu);
    out->nc = (uint8_t)((w0 >> 28) & 0xfu);
    out->recv_static_mode = (uint8_t)recv_static_mode;
    out->recv_statics = (uint8_t)recv_statics;
    out->data_words = (uint16_t)(w1 & 0x3ffu);
    out->has_special = (w1 >> 31) & 1u;
    uint32_t off = 2;
    if (out->has_special) {
        if (off >= LF_IPC_MAX_WORDS) return false;
        uint32_t sh = msg[off++];
        if (sh & ~0x1ffu) return false;
        out->send_pid = (sh & 1u) != 0;
        out->ncopy = (uint8_t)((sh >> 1) & 0xfu);
        out->nmove = (uint8_t)((sh >> 5) & 0xfu);
        if (out->send_pid) {
            if (off + 2u > LF_IPC_MAX_WORDS) return false;
            off += 2;  // PID words carry stale TLS data and are intentionally ignored.
        }
    }
    uint32_t total = off + out->ncopy + out->nmove + 2u * out->nx +
                     3u * (out->na + out->nb + out->nc);
    if (total > LF_IPC_MAX_WORDS) return false;
    out->copy_handles = msg + off; off += out->ncopy;
    out->move_handles = msg + off; off += out->nmove;
    out->x = msg + off; off += 2u * out->nx;
    out->a = msg + off; off += 3u * out->na;
    out->b = msg + off; off += 3u * out->nb;
    out->c = msg + off; off += 3u * out->nc;
    if (out->data_words > LF_IPC_MAX_WORDS - off) return false;
    out->raw_offset_words = off;
    out->raw = msg + off;
    out->end_words = off + out->data_words;
    out->total_words = out->end_words;
    if (out->recv_statics) {
        uint32_t recv_words = 2u * out->recv_statics;
        if (out->total_words > LF_IPC_MAX_WORDS ||
            recv_words > LF_IPC_MAX_WORDS - out->total_words) return false;
        out->recv_list = msg + out->total_words;
        out->total_words += recv_words;
    }
    out->aligned_offset_words = (off + 3u) & ~3u;
    out->aligned = msg + out->aligned_offset_words;
    return true;
}

static bool lf_hipc_plain(const LfHipc *h) {
    return !h->nx && !h->na && !h->nb && !h->nc &&
           !h->ncopy && !h->nmove && !h->has_special && !h->recv_statics;
}

static LfStaticDescriptor lf_static_descriptor(const uint32_t *w) {
    uint32_t packed = w[0];
    return (LfStaticDescriptor){
        .address = (uint64_t)w[1] | ((uint64_t)((packed >> 12) & 0xfu) << 32) |
                   ((uint64_t)((packed >> 6) & 0x3fu) << 36),
        .size = packed >> 16,
        .index = packed & 0x3fu,
    };
}

static LfBufferDescriptor lf_buffer_descriptor(const uint32_t *w) {
    uint32_t packed = w[2];
    return (LfBufferDescriptor){
        .address = (uint64_t)w[1] | ((uint64_t)((packed >> 28) & 0xfu) << 32) |
                   ((uint64_t)((packed >> 2) & 0x3fffffu) << 36),
        .size = (uint64_t)w[0] | ((uint64_t)((packed >> 24) & 0xfu) << 32),
        .mode = packed & 3u,
    };
}

static LfRecvStaticDescriptor lf_recv_static_descriptor(const uint32_t *w) {
    return (LfRecvStaticDescriptor){
        .address = (uint64_t)w[0] | ((uint64_t)(w[1] & 0xffffu) << 32),
        .size = w[1] >> 16,
    };
}

static bool lf_tipc_register_client(const LfHipc *h) {
    return h && h->type == 16 && h->data_words == 0 &&
           h->has_special && h->send_pid && !h->ncopy && !h->nmove &&
           !h->nx && !h->na && !h->nb && !h->nc && !h->recv_statics;
}

static bool lf_tipc_get_service_name(const LfHipc *h, char name[9]) {
    if (!h || h->type != 17 || h->data_words != 2 || !lf_hipc_plain(h)) return false;
    memcpy(name, h->raw, 8);
    name[8] = 0;
    for (size_t i = strlen(name); i < 8; i++)
        if (name[i]) return false;
    return true;
}

static bool lf_tipc_get_service_is(const LfHipc *h, const char *service) {
    char name[9];
    return lf_tipc_get_service_name(h, name) && !strcmp(name, service);
}

static bool lf_cmif_domain_data_words(const LfHipc *h, uint32_t data_size, uint32_t table_entries) {
    return h->data_words == 8u + (data_size + 2u * table_entries + 3u) / 4u;
}

static bool lf_cmif_decode(const LfHipc *h, LfCmif *out) {
    if (!h || !out) return false;
    memset(out, 0, sizeof *out);
    out->hipc = *h;
    if (h->type != 6 && h->type != 7) return false;
    if (h->data_words < 8 || h->aligned_offset_words + 4u > h->end_words) return false;
    const uint32_t *aligned = h->aligned;
    if (h->type == 7) {
        if (!lf_hipc_plain(h) || h->data_words != 8 || aligned[0] != LF_CMIF_MAGIC ||
            aligned[1] != 1 || aligned[3] != 0) return false;
        out->command = aligned[2];
        out->payload = (const uint8_t *)(aligned + 4);
        return true;
    }
    if (aligned[0] == LF_CMIF_MAGIC) {
        if (aligned[1] != 1 || aligned[3] != 0) return false;
        uint32_t payload_words = h->data_words - 8u;
        if (h->aligned_offset_words + 4u + payload_words > h->end_words) return false;
        out->command = aligned[2];
        out->payload = (const uint8_t *)(aligned + 4);
        out->payload_words = payload_words;
        out->payload_bytes = payload_words * 4u;
        return true;
    }
    uint32_t domain = aligned[0];
    uint32_t kind = domain & 0xffu;
    uint32_t num_in = (domain >> 8) & 0xffu;
    uint32_t data_size = (domain >> 16) & 0xffffu;
    if (aligned[2] != 0 || aligned[3] != 0) return false;
    if (kind == 2) {
        if (num_in || data_size || h->data_words != 8 || !lf_hipc_plain(h)) return false;
        out->domain = true;
        out->close = true;
        out->object = aligned[1];
        return true;
    }
    if (kind != 1 || num_in || data_size < 16) return false;
    bool data_words_ok = false;
    for (uint32_t table_entries = 0; table_entries <= h->recv_statics; table_entries++) {
        if (lf_cmif_domain_data_words(h, data_size, table_entries)) {
            data_words_ok = true;
            break;
        }
    }
    if (!data_words_ok) return false;
    if (h->aligned_offset_words + 8u > h->end_words) return false;
    const uint32_t *cmif = aligned + 4;
    if (cmif[0] != LF_CMIF_MAGIC || cmif[1] != 1 || cmif[3] != 0) return false;
    uint32_t payload_bytes = data_size - 16u;
    uint32_t payload_words = (payload_bytes + 3u) / 4u;
    if (h->aligned_offset_words + 8u + payload_words > h->end_words) return false;
    out->domain = true;
    out->object = aligned[1];
    out->command = cmif[2];
    out->payload = (const uint8_t *)(cmif + 4);
    out->payload_bytes = payload_bytes;
    out->payload_words = payload_words;
    return true;
}

static bool lf_cmif_payload_size(const LfCmif *m, size_t bytes) {
    return m->domain ? m->payload_bytes == bytes : m->payload_words == (bytes + 3u) / 4u;
}

static bool lf_cmif_payload_zeros(const LfCmif *m, size_t bytes) {
    if (!lf_cmif_payload_size(m, bytes)) return false;
    for (size_t i = 0; i < bytes; i++)
        if (m->payload[i]) return false;
    return true;
}

static bool lf_cmif_payload_u32(const LfCmif *m, uint32_t *value) {
    if (!lf_cmif_payload_size(m, 4)) return false;
    memcpy(value, m->payload, sizeof *value);
    return true;
}

static bool lf_cmif_payload_u8(const LfCmif *m, uint8_t value) {
    return lf_cmif_payload_size(m, 1) && m->payload[0] == value;
}

static bool lf_control_request(const LfCmif *m, uint32_t command) {
    return m->hipc.type == 7 && !m->domain && !m->close && m->command == command;
}

static bool lf_session_close(const LfHipc *h) {
    return h->type == 2 && h->data_words == 0 && lf_hipc_plain(h);
}

static bool lf_applet_storage_read(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close || m->object != 12 || m->command != 11)
        return false;
    if (h->has_special || h->ncopy || h->nmove || h->nx || h->na ||
        h->nb != 1 || h->nc || h->recv_statics != 1) return false;
    if (!lf_cmif_domain_data_words(h, 0x18, 1)) return false;
    if (!lf_cmif_payload_zeros(m, 8)) return false;
    LfBufferDescriptor b = lf_buffer_descriptor(h->b);
    LfRecvStaticDescriptor recv = lf_recv_static_descriptor(h->recv_list);
    return b.mode == 0 && b.size == 0 && b.address == 0 &&
           recv.size == 0x88 && recv.address &&
           lf_guest_buffer(recv.address, recv.size);
}

static bool lf_applet_request(const LfCmif *m, const KSession *live_session) {
    if (m->hipc.type != 6 || !m->domain || m->close) return false;
    if (m->object == 1 && m->command == 0) {
        return m->hipc.has_special && m->hipc.send_pid && m->hipc.ncopy == 1 &&
               m->hipc.copy_handles[0] == 0xffff8001u && !m->hipc.nmove &&
               !m->hipc.nx && !m->hipc.na && !m->hipc.nb && !m->hipc.nc &&
               lf_cmif_payload_zeros(m, 8);
    }
    if (m->object == 12 && m->command == 11)
        return lf_applet_storage_read(m);
    if (!lf_hipc_plain(&m->hipc)) return false;
    if (m->command == 62) {  // ISelfController::SetIdleTimeDetectionExtension
        uint32_t extension;
        return ipc_domain_service_is(live_session, m->object, "ISelfController") &&
               lf_cmif_payload_u32(m, &extension) && extension <= 2;
    }
    static const struct { uint32_t object, command; } no_data[] = {
        {2, 0}, {2, 1}, {2, 2}, {2, 3}, {2, 4}, {2, 11}, {2, 20}, {2, 1000},
        {3, 21}, {3, 40}, {3, 130}, {3, 210},
        {5, 0}, {5, 1}, {5, 5}, {5, 6}, {5, 9}, {5, 50}, {5, 54}, {5, 900},
        {6, 44}, {6, 91},
        {7, 1}, {7, 10},
    };
    for (unsigned i = 0; i < sizeof no_data / sizeof *no_data; i++)
        if (m->object == no_data[i].object && m->command == no_data[i].command)
            return lf_cmif_payload_size(m, 0);
    if (m->object == 3 && m->command == 1) {
        uint32_t kind;
        return lf_cmif_payload_u32(m, &kind) && (kind == 1 || kind == 2);
    }
    if (m->object == 3 && m->command == 67) {
        uint32_t state;
        return lf_cmif_payload_u32(m, &state) && state <= 1;
    }
    if (m->object == 11 && m->command == 0)
        return lf_cmif_payload_size(m, 0);
    if (m->object == 12 && m->command == 0)
        return lf_cmif_payload_size(m, 0);
    if (m->object == 5 && m->command == 66) {
        uint32_t mode;
        return lf_cmif_payload_u32(m, &mode) && mode <= 1;
    }
    if (m->object == 6) {
        switch (m->command) {
        case 11: case 12: case 14: return lf_cmif_payload_u8(m, 1);
        case 16: return lf_cmif_payload_u8(m, 0);
        case 13:
            if (!lf_cmif_payload_size(m, 3)) return false;
            return m->payload[1] == 0 && m->payload[2] == 1 &&
                   (m->payload[0] == 0 || m->payload[0] == 1);
        }
    }
    return false;
}

static bool lf_pctl_request(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close) return false;
    if (m->object == 1 && m->command == 1)
        return h->has_special && h->send_pid && !h->ncopy && !h->nmove &&
               !h->nx && !h->na && !h->nb && !h->nc && lf_cmif_payload_zeros(m, 8);
    if (m->object == 2 && m->command == 1)
        return lf_hipc_plain(h) && lf_cmif_payload_size(m, 0);
    return false;
}

static bool lf_time_request(const LfCmif *m) {
    return m->hipc.type == 6 && m->domain && !m->close && lf_hipc_plain(&m->hipc) &&
           m->object == 1 && (m->command == 3 || m->command == 20) &&
           lf_cmif_payload_size(m, 0);
}

static bool lf_fsp_open(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    return h->type == 6 && m->domain && !m->close && m->object == 1 && m->command == 1 &&
           h->has_special && h->send_pid && !h->ncopy && !h->nmove &&
           !h->nx && !h->na && !h->nb && !h->nc && lf_cmif_payload_zeros(m, 8);
}

static bool lf_vi_root_request(const LfCmif *m, uint32_t command) {
    if (m->hipc.type != 6 || m->domain || m->close || !lf_hipc_plain(&m->hipc) ||
        m->command != command) return false;
    uint32_t policy;
    return lf_cmif_payload_u32(m, &policy) && policy <= 1;
}

static bool lf_vi_no_data_request(const LfCmif *m, uint32_t command) {
    return m->hipc.type == 6 && !m->domain && !m->close && lf_hipc_plain(&m->hipc) &&
           m->command == command && lf_cmif_payload_size(m, 0);
}

static bool lf_vi_display_vsync_event(const LfCmif *m) {
    if (m->hipc.type != 6 || m->domain || m->close || !lf_hipc_plain(&m->hipc) ||
        m->command != 5202 || !lf_cmif_payload_size(m, 8)) return false;
    uint64_t display_id;
    memcpy(&display_id, m->payload, sizeof display_id);
    return display_id == 0;
}

static bool lf_vi_open_display(const LfCmif *m) {
    if (m->hipc.type != 6 || m->domain || m->close || !lf_hipc_plain(&m->hipc) ||
        m->command != 1010 || !lf_cmif_payload_size(m, 0x40)) return false;
    static const uint8_t default_name[0x40] = "Default";
    return !memcmp(m->payload, default_name, sizeof default_name);
}

static bool lf_vi_open_layer(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || m->domain || m->close || m->command != 2020) return false;
    if (!h->has_special || !h->send_pid || h->ncopy || h->nmove ||
        h->nx || h->na || h->nb != 1 || h->nc || !lf_cmif_payload_size(m, 0x50)) return false;
    static const uint8_t default_name[0x40] = "Default";
    if (memcmp(m->payload, default_name, sizeof default_name)) return false;
    uint64_t layer_id, aruid;
    memcpy(&layer_id, m->payload + 0x40, sizeof layer_id);
    memcpy(&aruid, m->payload + 0x48, sizeof aruid);
    LfBufferDescriptor b = lf_buffer_descriptor(h->b);
    return layer_id && aruid && b.mode == 0 && b.size == 0x100 && b.address;
}

static bool lf_vi_binder_refcount(const LfCmif *m) {
    if (m->hipc.type != 6 || m->domain || m->close || !lf_hipc_plain(&m->hipc) ||
        m->command != 1 || !lf_cmif_payload_size(m, 12)) return false;
    uint32_t binder_id, addval, type;
    memcpy(&binder_id, m->payload, sizeof binder_id);
    memcpy(&addval, m->payload + 4, sizeof addval);
    memcpy(&type, m->payload + 8, sizeof type);
    return binder_id && type <= 1 && ((int32_t)addval == 1 || (int32_t)addval == -1);
}

static bool lf_vi_binder_native_handle(const LfCmif *m) {
    if (m->hipc.type != 6 || m->domain || m->close || !lf_hipc_plain(&m->hipc) ||
        m->command != 2 || !lf_cmif_payload_size(m, 8)) return false;
    uint32_t binder_id, type;
    memcpy(&binder_id, m->payload, sizeof binder_id);
    memcpy(&type, m->payload + 4, sizeof type);
    return binder_id && type == 0x0f;
}

enum {
    LF_VI_CONNECT_PARCEL_SIZE = 108u,
    LF_VI_QUERY_PARCEL_SIZE = 100u,
    LF_VI_DEQUEUE_PARCEL_SIZE = 116u,
    LF_VI_QUEUE_PARCEL_SIZE = 192u,
    LF_VI_REQUEST_BUFFER_PARCEL_SIZE = 100u,
    LF_VI_PREALLOCATED_PARCEL_SIZE = 476u,
    LF_VI_CONNECT_REPLY_SIZE = 36u,
    LF_VI_QUERY_REPLY_SIZE = 24u,
    LF_VI_DEQUEUE_REPLY_SIZE = 72u,
    LF_VI_QUEUE_REPLY_SIZE = 36u,
    LF_VI_REQUEST_BUFFER_REPLY_SIZE = 396u,
    LF_VI_PREALLOCATED_REPLY_SIZE = 16u,
};

static bool lf_guest_buffer(uint64_t address, uint64_t size) {
    if (!size || address > UINT64_MAX - size) return false;
    return query_buffer(address, (size_t)size, STACK_BASE, STACK_SIZE) ||
           query_buffer(address, (size_t)size, HEAP_BASE, kernel_heap_size());
}

static bool lf_vi_binder_transact(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || m->domain || m->close || m->command != 3 || h->has_special ||
        h->ncopy || h->nmove || h->nx != 1 || h->na != 1 || h->nb != 1 || h->nc ||
        h->data_words != 12 || h->recv_static_mode != 3 || h->recv_statics != 1 ||
        h->total_words != h->end_words + 2u || !lf_cmif_payload_size(m, 16)) return false;
    uint32_t binder_id, transaction_id, flags;
    memcpy(&binder_id, m->payload, sizeof binder_id);
    memcpy(&transaction_id, m->payload + 4, sizeof transaction_id);
    memcpy(&flags, m->payload + 8, sizeof flags);
    if (!binder_id || flags) return false;
    uint32_t input_size, reply_size;
    if (transaction_id == 10) {
        input_size = LF_VI_CONNECT_PARCEL_SIZE;
        reply_size = LF_VI_CONNECT_REPLY_SIZE;
    } else if (transaction_id == 9) {
        input_size = LF_VI_QUERY_PARCEL_SIZE;
        reply_size = LF_VI_QUERY_REPLY_SIZE;
    } else if (transaction_id == 3) {
        input_size = LF_VI_DEQUEUE_PARCEL_SIZE;
        reply_size = LF_VI_DEQUEUE_REPLY_SIZE;
    } else if (transaction_id == 7) {
        input_size = LF_VI_QUEUE_PARCEL_SIZE;
        reply_size = LF_VI_QUEUE_REPLY_SIZE;
    } else if (transaction_id == 1) {
        input_size = LF_VI_REQUEST_BUFFER_PARCEL_SIZE;
        reply_size = LF_VI_REQUEST_BUFFER_REPLY_SIZE;
    } else if (transaction_id == 14) {
        input_size = LF_VI_PREALLOCATED_PARCEL_SIZE;
        reply_size = LF_VI_PREALLOCATED_REPLY_SIZE;
    } else return false;
    if (h->a[0] || h->a[1] || h->a[2] || h->b[0] || h->b[1] || h->b[2]) return false;
    LfStaticDescriptor x = lf_static_descriptor(h->x);
    if (x.index || x.size != input_size || !x.address) return false;
    LfRecvStaticDescriptor recv = lf_recv_static_descriptor(h->recv_list);
    if (!recv.address || recv.size < reply_size ||
        (h->raw[11] & 0xffffu) != recv.size || (h->raw[11] >> 16)) return false;
    return lf_guest_buffer(x.address, x.size) && lf_guest_buffer(recv.address, recv.size);
}

static bool lf_fsp_read(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close ||
        (m->object != 2 && m->object != 3) || m->command != 0) return false;
    if (h->has_special || h->ncopy || h->nmove || h->nx || h->na || h->nb != 1 || h->nc)
        return false;
    if (!lf_cmif_payload_size(m, 16)) return false;
    uint64_t read_size;
    memcpy(&read_size, m->payload + 8, sizeof read_size);
    LfBufferDescriptor b = lf_buffer_descriptor(h->b);
    return b.mode == 1 && b.size == read_size && b.address != 0;
}

static bool lf_fsp_data_storage(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close || !lf_hipc_plain(h) ||
        m->object != 1 || m->command != 202 || !lf_cmif_payload_size(m, 16))
        return false;
    uint8_t storage_id;
    memcpy(&storage_id, m->payload, sizeof storage_id);
    return storage_id == 0;
}

static bool lf_fsp_open_account_save(const LfCmif *m) {
    extern const uint8_t g_user_id[16];
    // libnx fsOpenSaveDataFileSystem takes a space ID and FsSaveDataAttribute.
    if (m->hipc.type != 6 || !m->domain || m->close || m->object != 1 ||
        m->command != 51 || !lf_hipc_plain(&m->hipc) || !lf_cmif_payload_size(m, 72))
        return false;
    // User space, current application, local account, primary save and index zero.
    uint8_t expected[72] = {[0] = 1, [40] = 1};
    memcpy(expected + 16, g_user_id, sizeof g_user_id);
    return !memcmp(m->payload, expected, sizeof expected);
}

static bool lf_filesystem_path(const LfHipc *h, unsigned index) {
    LfStaticDescriptor x = lf_static_descriptor(h->x + 2u * index);
    if (x.index != index || x.size != 0x301 || !lf_guest_buffer(x.address, x.size)) return false;
    const char *path = (const char *)(uintptr_t)x.address;
    const char *end = memchr(path, 0, x.size);
    if (!end || path[0] != '/') return false;
    for (const char *component = path + 1; component <= end;) {
        const char *slash = memchr(component, '/', (size_t)(end - component));
        const char *next = slash ? slash : end;
        if (next - component == 2 && component[0] == '.' && component[1] == '.') return false;
        if (!slash) break;
        component = slash + 1;
    }
    return true;
}

static bool lf_filesystem_request(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close || h->has_special ||
        h->ncopy || h->nmove || h->na || h->nb || h->nc || h->recv_statics)
        return false;
    unsigned paths;
    switch (m->command) {
    case 0: {  // CreateFile(option, size): regular files only
        if (!lf_cmif_payload_size(m, 16)) return false;
        uint32_t option;
        int64_t size;
        memcpy(&option, m->payload, sizeof option);
        memcpy(&size, m->payload + 8, sizeof size);
        if (option || size < 0) return false;
        paths = 1;
        break;
    }
    case 8: {  // OpenFile(mode)
        uint32_t mode;
        if (!lf_cmif_payload_u32(m, &mode) || !mode || (mode & ~7u) || !(mode & 3u))
            return false;
        paths = 1;
        break;
    }
    case 9: {  // OpenDirectory(mode)
        uint32_t mode;
        if (!lf_cmif_payload_u32(m, &mode) || (mode & ~0x80000003u) || !(mode & 3u))
            return false;
        paths = 1;
        break;
    }
    case 5: case 6:  // RenameFile/RenameDirectory(cur, new)
        if (!lf_cmif_payload_size(m, 0)) return false;
        paths = 2;
        break;
    case 1: case 2: case 3: case 4: case 7:
    case 11: case 12: case 13: case 14:
        if (!lf_cmif_payload_size(m, 0)) return false;
        paths = 1;
        break;
    case 10:  // Commit
        if (!lf_cmif_payload_size(m, 0)) return false;
        paths = 0;
        break;
    default:
        return false;
    }
    if (h->nx != paths) return false;
    for (unsigned i = 0; i < paths; i++)
        if (!lf_filesystem_path(h, i)) return false;
    return true;
}

static bool lf_file_request(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close || h->has_special ||
        h->ncopy || h->nmove || h->nx || h->nc || h->recv_statics)
        return false;
    if (m->command == 0 || m->command == 1) {
        if (m->command == 0 ? (h->na || h->nb != 1) : (h->na != 1 || h->nb))
            return false;
        if (!lf_cmif_payload_size(m, 24)) return false;
        uint32_t option, pad;
        int64_t offset;
        uint64_t size;
        memcpy(&option, m->payload, sizeof option);
        memcpy(&pad, m->payload + 4, sizeof pad);
        memcpy(&offset, m->payload + 8, sizeof offset);
        memcpy(&size, m->payload + 16, sizeof size);
        if (option || pad || offset < 0) return false;
        LfBufferDescriptor buffer = m->command == 0 ? lf_buffer_descriptor(h->b) : lf_buffer_descriptor(h->a);
        return buffer.mode == 1 && buffer.size == size &&
               (!size || (buffer.address && lf_guest_buffer(buffer.address, buffer.size)));
    }
    if (m->command == 2 || m->command == 4)
        return !h->na && !h->nb && lf_cmif_payload_size(m, 0);
    if (m->command == 3) {
        if (h->na || h->nb || !lf_cmif_payload_size(m, 8)) return false;
        int64_t size;
        memcpy(&size, m->payload, sizeof size);
        return size >= 0;
    }
    return false;
}

static bool lf_directory_request(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close || h->has_special ||
        h->ncopy || h->nmove || h->nx || h->na || h->nc || h->recv_statics ||
        !lf_cmif_payload_size(m, 0))
        return false;
    if (m->command == 1) return !h->nb;
    if (m->command != 0 || h->nb != 1) return false;
    LfBufferDescriptor buffer = lf_buffer_descriptor(h->b);
    return buffer.mode == 0 && !(buffer.size % 0x310) &&
           (!buffer.size || (buffer.address && lf_guest_buffer(buffer.address, buffer.size)));
}

static bool lf_fsp_request(const LfCmif *m) {
    if (lf_fsp_open(m) || lf_fsp_read(m) || lf_fsp_data_storage(m) || lf_fsp_open_account_save(m)) return true;
    if (m->hipc.type != 6 || !m->domain || m->close || !lf_hipc_plain(&m->hipc) ||
        !lf_cmif_payload_size(m, 0)) return false;
    return (m->object == 1 && (m->command == 1005 || m->command == 200)) ||
           ((m->object == 2 || m->object == 3) && m->command == 4);
}

static bool lf_lm_request(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close) return false;
    if (m->object == 1 && m->command == 0)
        return h->has_special && h->send_pid && !h->ncopy && !h->nmove &&
               !h->nx && !h->na && !h->nb && !h->nc && lf_cmif_payload_zeros(m, 8);
    if (m->object != 2 || m->command != 0) return false;
    if (h->has_special || h->ncopy || h->nmove || h->nx != 1 || h->na != 1 || h->nb || h->nc)
        return false;
    LfStaticDescriptor x = lf_static_descriptor(h->x);
    LfBufferDescriptor a = lf_buffer_descriptor(h->a);
    return x.index == 0 && x.size != 0 && x.address != 0 &&
           a.size == 0 && a.mode <= 1 && lf_cmif_payload_size(m, 0);
}

static bool lf_apm_request(const LfCmif *m) {
    return m->hipc.type == 6 && !m->domain && !m->close && lf_hipc_plain(&m->hipc) &&
           m->command == 0 && lf_cmif_payload_size(m, 0);
}

static bool lf_apm_session_request(const LfCmif *m) {
    if (m->hipc.type != 6 || m->domain || m->close || !lf_hipc_plain(&m->hipc) ||
        m->command != 0 || !lf_cmif_payload_size(m, 8)) return false;
    uint32_t mode, configuration;
    memcpy(&mode, m->payload, sizeof mode);
    memcpy(&configuration, m->payload + 4, sizeof configuration);
    return mode == 0 && configuration == 0x92220008u;
}

static bool lf_hid_vibration_handle_supported(uint32_t handle) {
    uint32_t style = handle & 0xffu;
    uint32_t player = (handle >> 8) & 0xffu;
    uint32_t device = (handle >> 16) & 0xffu;
    if ((handle >> 24) || device > 1) return false;
    if (player > 7 && player != 0x10 && player != 0x20) return false;
    switch (style) {
    case 3: case 4: case 5: case 6: case 7:  // FullKey, Handheld, JoyDual, JoyLeft, JoyRight
    case 8: case 13: case 32: case 33:       // GameCube, N64, SystemExt, System
        return true;
    default:
        return false;
    }
}

static bool lf_hid_request(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || m->domain || m->close || !h->has_special || !h->send_pid ||
        h->nmove || h->na || h->nb || h->nc || h->recv_statics)
        return false;
    if (m->command == 306) {
        if (h->ncopy != 2 || h->nx || !lf_cmif_payload_size(m, 24)) return false;
        uint64_t user_id, size0, size1;
        memcpy(&user_id, m->payload, sizeof user_id);
        memcpy(&size0, m->payload + 8, sizeof size0);
        memcpy(&size1, m->payload + 16, sizeof size1);
        if (user_id != 0x1234u || !size0 || !size1 || ((size0 | size1) & 4095))
            return false;
        klock();
        KObject *o0 = handle_get(h->copy_handles[0]);
        KObject *o1 = handle_get(h->copy_handles[1]);
        KTransferMem *t0 = o0 && o0->type == KOBJ_TMEM ? (KTransferMem *)o0 : NULL;
        KTransferMem *t1 = o1 && o1->type == KOBJ_TMEM ? (KTransferMem *)o1 : NULL;
        bool valid = t0 && t1 && t0->addr && t1->addr &&
            !((t0->addr | t1->addr) & 4095) &&
            t0->size == size0 && t1->size == size1 &&
            t0->addr <= UINT64_MAX - t0->size &&
            t1->addr == t0->addr + t0->size &&
            t1->addr <= UINT64_MAX - t1->size;
        kunlock();
        return valid;
    }
    if (h->ncopy) return false;
    if (m->command == 0 || m->command == 103 || m->command == 305) {
        if (h->nx || !lf_cmif_payload_size(m, 8)) return false;
        uint64_t user_id;
        memcpy(&user_id, m->payload, sizeof user_id);
        return user_id == 0x1234u;
    }
    if (m->command == 201) {
        if (h->nx || !lf_cmif_payload_size(m, 32)) return false;
        uint32_t handle, pad;
        uint64_t user_id;
        memcpy(&handle, m->payload, sizeof handle);
        memcpy(&pad, m->payload + 20, sizeof pad);
        memcpy(&user_id, m->payload + 24, sizeof user_id);
        return lf_hid_vibration_handle_supported(handle) && !pad && user_id == 0x1234u;
    }
    if (m->command == 109) {
        if (h->nx || !lf_cmif_payload_size(m, 16)) return false;
        uint32_t revision, pad;
        uint64_t user_id;
        memcpy(&revision, m->payload, sizeof revision);
        memcpy(&pad, m->payload + 4, sizeof pad);
        memcpy(&user_id, m->payload + 8, sizeof user_id);
        return revision == 5 && !pad && user_id == 0x1234u;
    }
    if (m->command == 100) {
        if (h->nx || !lf_cmif_payload_size(m, 16)) return false;
        uint32_t style, pad;
        uint64_t user_id;
        memcpy(&style, m->payload, sizeof style);
        memcpy(&pad, m->payload + 4, sizeof pad);
        memcpy(&user_id, m->payload + 8, sizeof user_id);
        return !(style & ~0x1fu) && !pad && user_id == 0x1234u;
    }
    if (m->command == 122 || m->command == 124) {
        if (h->nx || !lf_cmif_payload_size(m, 16)) return false;
        uint32_t id, pad;
        uint64_t user_id;
        memcpy(&id, m->payload, sizeof id);
        memcpy(&pad, m->payload + 4, sizeof pad);
        memcpy(&user_id, m->payload + 8, sizeof user_id);
        return id <= 7u && !pad && user_id == 0x1234u;
    }
    if (m->command == 120 || m->command == 128) {
        if (h->nx || !lf_cmif_payload_size(m, 16)) return false;
        uint64_t user_id, value;
        memcpy(&user_id, m->payload, sizeof user_id);
        memcpy(&value, m->payload + 8, sizeof value);
        return user_id == 0x1234u && value <= (m->command == 120 ? 1u : 2u);
    }
    if (m->command == 102) {
        if (h->nx != 1 || !lf_cmif_payload_size(m, 8)) return false;
        uint64_t user_id;
        memcpy(&user_id, m->payload, sizeof user_id);
        LfStaticDescriptor ids = lf_static_descriptor(h->x);
        return user_id == 0x1234u && !ids.index && ids.size && ids.size <= 40 && !(ids.size % 4) &&
               !(ids.address & 3) && lf_guest_buffer(ids.address, ids.size);
    }
    return false;
}

static bool lf_acc_request(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close || m->object != 1) return false;
    if (m->command == 2) {
        // libnx acc.c _accountListAllUsers: one output pointer for eight AccountUid entries.
        const uint32_t list_size = 8u * 16u;
        if (h->has_special || h->nx || h->na || h->nb || h->nc ||
            h->recv_static_mode != 3 || h->recv_statics != 1 ||
            !lf_cmif_payload_size(m, 0) || !lf_cmif_domain_data_words(h, 16, 1))
            return false;
        LfRecvStaticDescriptor recv = lf_recv_static_descriptor(h->recv_list);
        return (h->raw[h->data_words - 1] & 0xffffu) == list_size &&
               recv.size == list_size && lf_guest_buffer(recv.address, recv.size);
    }
    if (m->command == 160)
        return h->has_special && h->send_pid &&
               !h->ncopy && !h->nmove && !h->nx && !h->na && !h->nb && !h->nc &&
               !h->recv_statics && lf_cmif_payload_zeros(m, 8);
    if (m->command == 101) {
        if (!lf_hipc_plain(h) || !lf_cmif_payload_size(m, 16)) return false;
        uint64_t user_id[2];
        memcpy(user_id, m->payload, sizeof user_id);
        return user_id[0] || user_id[1];
    }
    return m->command == 150 && lf_hipc_plain(h) && lf_cmif_payload_size(m, 0);
}

static bool lf_aoc_request(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || m->domain || m->close) return false;
    if (m->command == 5 || m->command == 50)
        return h->has_special && h->send_pid &&
               !h->ncopy && !h->nmove && !h->nx && !h->na && !h->nb && !h->nc &&
               !h->recv_statics && lf_cmif_payload_zeros(m, 8);
    if (m->command == 11) {
        if (!h->has_special || !h->send_pid || h->ncopy || h->nmove ||
            h->nx || h->na || h->nb || h->nc || h->recv_statics ||
            !lf_cmif_payload_size(m, 16)) return false;
        uint64_t title_id, reserved;
        memcpy(&title_id, m->payload, sizeof title_id);
        memcpy(&reserved, m->payload + 8, sizeof reserved);
        return title_id && !reserved;
    }
    if (m->command == 7) {
        if (!h->has_special || !h->send_pid || h->ncopy || h->nmove ||
            h->nx || h->na || h->nb || h->nc || h->recv_statics ||
            !lf_cmif_payload_size(m, 16)) return false;
        for (size_t i = 4; i < 16; i++)
            if (m->payload[i]) return false;
        return true;
    }
    if (m->command != 3) return false;
    if (!h->has_special || !h->send_pid || h->ncopy || h->nmove ||
        h->nx || h->na || h->nb != 1 || h->nc || h->recv_statics ||
        !lf_cmif_payload_size(m, 16)) return false;
    uint64_t process_id;
    memcpy(&process_id, m->payload + 8, sizeof process_id);
    if (process_id) return false;
    LfBufferDescriptor b = lf_buffer_descriptor(h->b);
    if (b.mode != 0 || !b.address || !b.size || (b.address & 3u) || (b.size & 3u))
        return false;
    return lf_guest_buffer(b.address, b.size);
}

static bool lf_prepo_report_buffers(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->nx != 1 || h->na != 1 || h->nb || h->nc || h->recv_statics) return false;
    LfStaticDescriptor x = lf_static_descriptor(h->x);
    LfBufferDescriptor a = lf_buffer_descriptor(h->a);
    if (x.index || a.mode) return false;
    if (x.size ? (!x.address || !lf_guest_buffer(x.address, x.size)) : x.address != 0)
        return false;
    if (a.size ? (!a.address || !lf_guest_buffer(a.address, a.size)) : a.address != 0)
        return false;
    return true;
}

static bool lf_prepo_request(const LfCmif *m) {
    const LfHipc *h = &m->hipc;
    if (h->type != 6 || !m->domain || m->close || m->object != 1) return false;
    if (h->ncopy || h->nmove || (h->has_special && !h->send_pid)) return false;
    size_t payload;
    switch (m->command) {
    case 10100: case 10102: case 10104:
    case 20100:
        payload = 8;
        break;
    case 10101: case 10103: case 10105:
    case 20101:
        payload = 24;
        break;
    case 10106:
        payload = 16;
        break;
    case 10107:
        payload = 32;
        break;
    case 20102:
        payload = 16;
        break;
    case 20103:
        payload = 32;
        break;
    case 10200: case 10300: case 10400:
    case 30100: case 30200: case 30300: case 30500: case 30600:
    case 40100:
        if (h->nx || h->na || h->nb || h->nc || h->recv_statics) return false;
        return lf_cmif_payload_size(m, 0);
    case 20200:
        if (h->nx || h->na || h->nb || h->nc || h->recv_statics) return false;
        return lf_cmif_payload_size(m, 8);
    case 40101:
        if (h->nx || h->na || h->nb || h->nc || h->recv_statics) return false;
        return lf_cmif_payload_size(m, 1) && m->payload[0] <= 1;
    default:
        return false;
    }
    return lf_cmif_payload_size(m, payload) && lf_prepo_report_buffers(m);
}

static bool lf_applet_resource_request(const LfCmif *m) {
    return m->hipc.type == 6 && !m->domain && !m->close && lf_hipc_plain(&m->hipc) &&
           m->command == 0 && lf_cmif_payload_size(m, 0);
}

static _Noreturn void landfall_stop_unsupported_ipc(const Cpu *c, uint64_t pc, const char *session) {
    report_dispatch();
    const uint32_t *msg = (const uint32_t *)(uintptr_t)c->tpidrro;
    char service[9] = {0};
    bool named = tipc_get_service_name(msg, service);
    LOG("[landfall] unsupported IPC thread=%x pc=%llx handle=%llx session=%s type=%x words=%u "
        "args=%llx,%llx,%llx,%llx\n",
        kernel_current_thread_handle(), (unsigned long long)pc, (unsigned long long)c->x[0],
        session ? session : "?", msg ? msg[0] & 0xffffu : 0, msg ? msg[1] & 0x3ffu : 0,
        (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2],
        (unsigned long long)c->x[3]);
    if (msg) {
        LOG("[landfall] IPC words: %x %x %x %x %x %x %x %x\n",
            msg[0], msg[1], msg[2], msg[3], msg[4], msg[5], msg[6], msg[7]);
        for (unsigned i = 8; i < 32; i += 8)
            LOG("[landfall] IPC words +%x: %x %x %x %x %x %x %x %x\n", i,
                msg[i], msg[i + 1], msg[i + 2], msg[i + 3],
                msg[i + 4], msg[i + 5], msg[i + 6], msg[i + 7]);
    }
    if (named) LOG("[landfall] stopped at unsupported service %s\n", service);
    else LOG("[landfall] stopped at unsupported session %s\n", session ? session : "?");
    landfall_stop("unsupported IPC");
}

enum LandfallIpcRoute { LF_IPC_PASS, LF_IPC_NVDRV };

static const KSession *lf_ipc_session_from_handle(const Cpu *c) {
    if (!c || c->x[0] > UINT32_MAX) return NULL;
    KObject *target = handle_get((uint32_t)c->x[0]);
    return target && target->type == KOBJ_SESSION ? (const KSession *)target : NULL;
}

static const char *lf_domain_child_name(const KSession *session, uint32_t object) {
    if (!session || !session->domain || !session->svc || !session->svc->name) return NULL;
    if (!strcmp(session->svc->name, "fsp-srv")) {
        static const char *const children[] = {"IFileSystem", "IFile", "IDirectory"};
        for (unsigned i = 0; i < sizeof children / sizeof *children; i++)
            if (ipc_domain_service_is(session, object, children[i])) return children[i];
    } else if (!strcmp(session->svc->name, "time:u") &&
               ipc_domain_service_is(session, object, "ITimeZoneService")) {
        return "ITimeZoneService";
    }
    return NULL;
}

static enum LandfallIpcRoute landfall_device_ipc_route_impl(Cpu *c, uint64_t pc, bool initializing,
                                                            const char *session, bool implemented,
                                                            bool active_nvdrv) {
    if (!landfall_graphics_active() || active_nvdrv) return LF_IPC_NVDRV;
    if (!session) landfall_stop_unsupported_ipc(c, pc, session);
    const uint32_t *msg = (const uint32_t *)(uintptr_t)c->tpidrro;
    LfHipc hipc;
    if (!lf_hipc_parse(msg, &hipc)) landfall_stop_unsupported_ipc(c, pc, session);
    if (!strcmp(session, "sm:")) {
        if (lf_tipc_register_client(&hipc)) return LF_IPC_PASS;
        char service[9];
        if (lf_tipc_get_service_name(&hipc, service)) {
            if (!strcmp(service, "nvdrv")) {
                if (initializing) return LF_IPC_PASS;
            } else if (service_registered(service)) {
                return LF_IPC_PASS;
            }
        }
        landfall_stop_unsupported_ipc(c, pc, session);
    }
    if (lf_session_close(&hipc)) {
        if (implemented) return LF_IPC_PASS;
        landfall_stop_unsupported_ipc(c, pc, session);
    }
    LfCmif cmif;
    if (!lf_cmif_decode(&hipc, &cmif)) landfall_stop_unsupported_ipc(c, pc, session);
    bool pass = false;
    if (!strcmp(session, "lm")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) || lf_lm_request(&cmif);
    } else if (!strcmp(session, "apm")) {
        pass = lf_apm_request(&cmif);
    } else if (!strcmp(session, "apm:ISession")) {
        pass = lf_apm_session_request(&cmif);
    } else if (!strcmp(session, "appletOE")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) ||
               lf_applet_request(&cmif, lf_ipc_session_from_handle(c)) ||
               (cmif.domain && cmif.close && (cmif.object == 11 || cmif.object == 12));
    } else if (!strcmp(session, "hid")) {
        pass = lf_control_request(&cmif, 3) || lf_hid_request(&cmif);
    } else if (!strcmp(session, "acc:u0")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) ||
               lf_acc_request(&cmif);
    } else if (!strcmp(session, "aoc:u")) {
        pass = lf_aoc_request(&cmif);
    } else if (!strcmp(session, "IAppletResource")) {
        pass = lf_applet_resource_request(&cmif);
    } else if (!strcmp(session, "pctl") || !strcmp(session, "pctl:s") ||
               !strcmp(session, "pctl:a") || !strcmp(session, "pctl:r")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) ||
               lf_pctl_request(&cmif) ||
               (cmif.domain && cmif.close && (cmif.object == 1 || cmif.object == 2));
    } else if (!strcmp(session, "ITimeZoneService")) {
        pass = (cmif.domain && cmif.close) ||
               (hipc.type == 6 && cmif.domain && !cmif.close && lf_hipc_plain(&hipc) &&
                cmif.command == 101 && lf_cmif_payload_size(&cmif, 8));
    } else if (!strcmp(session, "time:u")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) || lf_time_request(&cmif);
    } else if (!strcmp(session, "IFileSystem")) {
        pass = (cmif.domain && cmif.close) || lf_filesystem_request(&cmif);
    } else if (!strcmp(session, "IFile")) {
        pass = (cmif.domain && cmif.close) || lf_file_request(&cmif);
    } else if (!strcmp(session, "IDirectory")) {
        pass = (cmif.domain && cmif.close) || lf_directory_request(&cmif);
    } else if (!strcmp(session, "fsp-srv")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) ||
               lf_control_request(&cmif, 2) || lf_fsp_request(&cmif) ||
               (cmif.domain && cmif.close && (cmif.object == 2 || cmif.object == 3));
    } else if (!strcmp(session, "ectx:aw")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0);
    } else if (!strcmp(session, "prepo:a") || !strcmp(session, "prepo:a2") ||
               !strcmp(session, "prepo:m") || !strcmp(session, "prepo:s") ||
               !strcmp(session, "prepo:u")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) ||
               lf_prepo_request(&cmif) ||
               (cmif.domain && cmif.close && cmif.object == 1);
    } else if (!strcmp(session, "vi:m") || !strcmp(session, "vi:s") || !strcmp(session, "vi:u")) {
        uint32_t command = !strcmp(session, "vi:m") ? 2 : !strcmp(session, "vi:s") ? 1 : 0;
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) ||
               lf_vi_root_request(&cmif, command);
    } else if (!strcmp(session, "IApplicationDisplayService")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) ||
               lf_vi_no_data_request(&cmif, 100) ||
               lf_vi_no_data_request(&cmif, 101) ||
               lf_vi_no_data_request(&cmif, 102) || lf_vi_open_display(&cmif) ||
               lf_vi_open_layer(&cmif) || lf_vi_display_vsync_event(&cmif);
    } else if (!strcmp(session, "IHOSBinderDriver")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0) ||
               lf_vi_binder_refcount(&cmif) || lf_vi_binder_native_handle(&cmif) ||
               lf_vi_binder_transact(&cmif);
    } else if (!strcmp(session, "ISystemDisplayService")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0);
    } else if (!strcmp(session, "IManagerDisplayService")) {
        pass = lf_control_request(&cmif, 3) || lf_control_request(&cmif, 0);
    } else if (implemented) {
        pass = true;
    }
    if (pass) return LF_IPC_PASS;
    landfall_stop_unsupported_ipc(c, pc, session);
}

static bool lf_nvdrv_ioctl_shape(const uint32_t *msg) {
    return msg[0] == 0x1110006 && msg[1] == 0xc0b &&
           msg[12] == 0x49434653 && msg[13] == 1 && msg[14] == 1 && !msg[15] &&
           ((msg[17] == 0x40284109 && !msg[20]) ||
            lf_probe_host_ioctl_shape(msg[16], msg[17], msg[20]) ||
            (msg[16] == 5 && msg[17] == 0x40084714 && !msg[20] && (msg[2] >> 16) == 8) ||
            (msg[16] == 5 && msg[17] == 0x40044803 && !msg[20] && (msg[2] >> 16) == 4) ||
            (msg[16] == 5 && msg[17] == 0x40044801 && !msg[20] && (msg[2] >> 16) == 4) ||
            (msg[16] == 2 && msg[17] == 0x40044101 && !msg[20] && (msg[2] >> 16) == 4) ||
            (msg[17] == 0xc0404108 && msg[20] == 64) ||
            (msg[16] == 5 && msg[17] == 0xc004481d && msg[20] == 4) ||
            (msg[16] == 5 && msg[17] == 0xc018480c && msg[20] == 24) ||
            (msg[16] == 5 && msg[17] == 0xc010480b && msg[20] == 16) ||
            (msg[16] == 5 && msg[17] == 0xc0104809 && msg[20] == 16) ||
            (msg[16] == 5 && msg[17] == 0xc020481a && msg[20] == 32) ||
            (msg[16] == 3 && msg[17] == 0xc008010e && msg[20] == 8) ||
            (msg[16] == 3 && msg[17] == 0xc0180105 && msg[20] == 24) ||
            (msg[16] == 3 && msg[17] == 0xc0080101 && msg[20] == 8) ||
            (msg[16] == 3 && msg[17] == 0xc0200104 && msg[20] == 32) ||
            (msg[16] == 3 && msg[17] == 0xc00c0109 && msg[20] == 12) ||
            (msg[16] == 2 && msg[17] == 0xc0084105 && msg[20] == 8) ||
            (msg[16] == 2 && msg[17] == 0xc0284106 && msg[20] == 40) ||
            (msg[17] == 0xc0184102 && msg[20] == 24) ||
            (msg[16] == 2 && msg[17] == 0xc0144114 && msg[20] == 20) ||
            (msg[16] == 1 && msg[17] == 0x402c4703 && !msg[18] &&
             (msg[2] >> 16) == 44 && msg[21] == msg[3] && !(msg[22] >> 16) &&
             (msg[22] & 0xffffu) == (((msg[2] >> 12) & 0xfu) |
                                     (((msg[2] >> 6) & 7u) << 4))));
}

static bool lf_nv_close_shape(const uint32_t *msg) {
    return msg[0] == 6 && msg[1] == 9 && msg[4] == 0x49434653u &&
           msg[5] == 1 && msg[6] == 2 && !msg[7] &&
           (msg[8] == 4 || msg[8] == 5 || msg[8] == 6);
}

static bool lf_nv_query_event_shape(const uint32_t *msg) {
    return msg[0] == 6 && msg[1] == 10 && msg[4] == 0x49434653u &&
           msg[5] == 1 && msg[6] == 4 && !msg[7] &&
           ((msg[8] == 1 && msg[9] == 2) ||
            (msg[8] == 5 && msg[9] == 3) ||
            (msg[8] == 6 && lf_probe_host_event_query_valid(msg[9])));
}
#endif

#ifdef SW_LANDFALL_CLIENT
enum LfSvcGuard { LF_SVC_GUARD_ALLOW, LF_SVC_GUARD_MEMORY, LF_SVC_GUARD_IPC_VARIANT };

static enum LfSvcGuard lf_svc_guard(uint32_t imm) {
    switch (imm) {
    case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06:
    case 0x13: case 0x14: case 0x15: case 0x2c: case 0x2d:
    case 0x73: case 0x74: case 0x75:
        return LF_SVC_GUARD_MEMORY;
    case 0x22:
        return LF_SVC_GUARD_IPC_VARIANT;
    default:
        return LF_SVC_GUARD_ALLOW;
    }
}

static bool lf_probe_query_memory_allowed(bool backed, bool uncached) {
    return !backed || !uncached;
}

static bool lf_probe_ranges_overlap(uint64_t a, uint64_t a_bytes,
                                    uint64_t b, uint64_t b_bytes) {
    if (!a_bytes || !b_bytes) return false;
    if (a > UINT64_MAX - a_bytes || b > UINT64_MAX - b_bytes) return true;
    return a < b + b_bytes && b < a + a_bytes;
}

static bool lf_probe_backing_unmapped(const ProbeMap *maps, uint64_t addr, uint64_t bytes) {
    if (!bytes || addr > UINT64_MAX - bytes) return false;
    for (const ProbeMap *m = maps; m; m = m->next)
        if (lf_probe_ranges_overlap(m->dst, m->bytes, addr, bytes) ||
            lf_probe_ranges_overlap(m->src, m->bytes, addr, bytes)) return false;
    return true;
}

static bool lf_probe_backed_clear(uint64_t addr, uint64_t bytes, const ProbeBuffer *buffers) {
    if (!bytes || ((addr | bytes) & 4095) || addr > UINT64_MAX - bytes) return false;
    for (const ProbeBuffer *b = buffers; b; b = b->next) {
        if (!b->loan.address || !b->loan.bytes) continue;
        if (lf_probe_ranges_overlap(addr, bytes, b->loan.address, b->loan.bytes)) return false;
    }
    return true;
}

static bool lf_probe_create_transfer_memory_allowed(uint64_t addr, uint64_t bytes,
                                                    uint64_t perm, const ProbeBuffer *buffers) {
    return addr && (perm == 0 || perm == 1 || perm == 3) &&
           lf_probe_backed_clear(addr, bytes, buffers);
}

static bool lf_probe_map_memory_add(ProbeSession *state, uint64_t dst,
                                    uint64_t src, uint64_t bytes) {
    return probe_session_map_memory(state, dst, src, bytes);
}

static bool lf_probe_map_memory_remove(ProbeSession *state, uint64_t dst,
                                       uint64_t src, uint64_t bytes) {
    return probe_session_unmap_memory(state, dst, src, bytes);
}

static bool probe_session_map_range_clear_locked(ProbeSession *state, uint64_t dst,
                                                 uint64_t src, uint64_t bytes) {
    if (!bytes || ((dst | src | bytes) & 4095) ||
        lf_probe_ranges_overlap(dst, bytes, src, bytes)) return false;
    return dst <= UINT64_MAX - bytes && src <= UINT64_MAX - bytes &&
           !probe_buffer_overlap_locked(state, dst, bytes) && !probe_buffer_overlap_locked(state, src, bytes);
}

static bool probe_session_map_memory(ProbeSession *state, uint64_t dst,
                                     uint64_t src, uint64_t bytes) {
    if (!state) return false;
    ProbeMap *m = malloc(sizeof *m);
    if (!m) landfall_stop("map tracking allocation failed");
    probe_tracking_lock(state);
    if (!probe_session_map_range_clear_locked(state, dst, src, bytes)) {
        probe_tracking_unlock(state);
        free(m);
        return false;
    }
    for (ProbeMap *old = state->maps; old; old = old->next) {
        if (old->dst == dst && old->src == src && old->bytes == bytes) {
            probe_tracking_unlock(state);
            free(m);
            probe_map_failure(dst, "map", "duplicate map entry");
        }
        if (lf_probe_ranges_overlap(old->dst, old->bytes, dst, bytes)) {
            probe_tracking_unlock(state);
            free(m);
            return false;
        }
    }
    *m = (ProbeMap){.next = state->maps, .dst = dst, .src = src, .bytes = bytes};
    state->maps = m;
    probe_tracking_unlock(state);
    return true;
}

static bool probe_session_unmap_memory(ProbeSession *state, uint64_t dst,
                                       uint64_t src, uint64_t bytes) {
    if (!state) return false;
    probe_tracking_lock(state);
    if (!probe_session_map_range_clear_locked(state, dst, src, bytes)) {
        probe_tracking_unlock(state);
        return false;
    }
    ProbeMap *removed = NULL;
    for (ProbeMap **link = &state->maps; *link;) {
        ProbeMap *m = *link;
        if (m->dst == dst && m->src == src && m->bytes == bytes) {
            if (removed) {
                probe_tracking_unlock(state);
                probe_map_failure(dst, "unmap", "duplicate map entry");
            }
            removed = m;
            *link = m->next;
            m->next = NULL;
        } else {
            link = &m->next;
        }
    }
    if (!removed) {
        probe_tracking_unlock(state);
        return false;
    }
    probe_tracking_unlock(state);
    free(removed);
    return true;
}

static bool lf_probe_map_memory_clear(uint64_t dst, uint64_t src, uint64_t bytes,
                                      const ProbeBuffer *buffers) {
    if (!bytes || ((dst | src | bytes) & 4095) ||
        lf_probe_ranges_overlap(dst, bytes, src, bytes)) return false;
    for (const ProbeBuffer *b = buffers; b; b = b->next) {
        if (!b->loan.address || !b->loan.bytes) continue;
        if (lf_probe_ranges_overlap(dst, bytes, b->loan.address, b->loan.bytes) ||
            lf_probe_ranges_overlap(src, bytes, b->loan.address, b->loan.bytes))
            return false;
    }
    return true;
}
#endif

// kernel.c svc_impl and ipc.c ipc_handle_request/sm_handler. Permit only
// the observed transfer loan. Never dispatch the request to a stub service.
void landfall_svc(Cpu *c, uint32_t imm, uint64_t pc) {
    if (landfall_stop_requested()) {
        if (kernel_current_thread()) rt_unwind_point();
        return;
    }
#ifdef SW_LANDFALL_CLIENT
    if (atomic_load_explicit(&probe_closing, memory_order_acquire)) return;
#endif
#ifdef SW_LANDFALL_CLIENT
    if (landfall_graphics_active()) {
        ProbeSession *state = active_service ? active_service->state : device_session;
        if (state) {
            enum LfSvcGuard guard = lf_svc_guard(imm);
            bool have_buffers = probe_session_has_buffers(state);
            if (guard == LF_SVC_GUARD_MEMORY && (have_buffers || imm == 4 || imm == 5)) {
                bool handled = false;
                if (imm == 4) {
                    if (query_buffer(c->x[0], c->x[2], GUEST_LO, GUEST_HI - GUEST_LO) &&
                        query_buffer(c->x[1], c->x[2], GUEST_LO, GUEST_HI - GUEST_LO))
                        handled = probe_session_map_memory(state, c->x[0], c->x[1], c->x[2]);
                    if (handled) {
                        LOG("[landfall] SDK MapMemory dst=%llx src=%llx size=%llx outside backed buffers\n",
                            (unsigned long long)c->x[0], (unsigned long long)c->x[1],
                            (unsigned long long)c->x[2]);
                        return;
                    }
                } else if (imm == 5) {
                    if (query_buffer(c->x[0], c->x[2], GUEST_LO, GUEST_HI - GUEST_LO) &&
                        query_buffer(c->x[1], c->x[2], GUEST_LO, GUEST_HI - GUEST_LO))
                        handled = probe_session_unmap_memory(state, c->x[0], c->x[1], c->x[2]);
                    if (handled) {
                        LOG("[landfall] SDK UnmapMemory dst=%llx src=%llx size=%llx\n",
                            (unsigned long long)c->x[0], (unsigned long long)c->x[1],
                            (unsigned long long)c->x[2]);
                        return;
                    }
                } else if (imm == 3) {
                    // libnx svc.h MemAttr_IsUncached. The verified IOVMM DMA-BUF
                    // already has write-combined CPU access. No other range qualifies.
                    handled = probe_session_set_uncached(state, c->x[0], c->x[1], c->x[2], c->x[3]);
                    if (handled) {
                        if (landfall_log_frames()) LOG("[landfall] SetMemoryAttribute matches write-combined DMA-BUF\n");
                        return;
                    }
                } else if (imm == 6) {
                    bool valid = query_buffer(c->x[0], 40, STACK_BASE, STACK_SIZE);
                    bool backed = false;
                    bool uncached = false;
                    if (valid) {
                        probe_session_query_backing(state, c->x[2], &backed, &uncached);
                        handled = lf_probe_query_memory_allowed(backed, uncached);
                    }
                    if (handled) {
                        if (landfall_log_frames()) LOG("[landfall] SDK QueryMemory on %s\n",
                            backed ? "backed page" : "unbacked address");
                        return;  // kernel.c query_memory returns the heap region
                    }
                } else if (imm == 0x13) {
                    uint64_t addr = c->x[1], bytes = c->x[2];
                    bool valid = c->x[3] == 1 &&
                        query_buffer(addr, bytes, GUEST_LO, GUEST_HI - GUEST_LO);
                    klock();
                    KObject *obj = c->x[0] <= UINT32_MAX ? handle_get((uint32_t)c->x[0]) : NULL;
                    KSharedMem *shmem = obj && obj->type == KOBJ_SHMEM ? (KSharedMem *)obj : NULL;
                    bool shmem_matches = shmem && shmem->size == bytes;
                    kunlock();
                    handled = valid && shmem_matches && probe_session_backed_clear(state, addr, bytes);
                    if (handled) {
                        LOG("[landfall] SDK MapSharedMemory handle=%u dst=%llx size=%llx perm=%llx outside backed buffers\n",
                            (uint32_t)c->x[0], (unsigned long long)addr,
                            (unsigned long long)bytes, (unsigned long long)c->x[3]);
                        return;
                    }
                } else if (imm == 0x14) {
                    // kernel.c validates the exact live mapping and clears it under g_klock.
                    return;
                } else if (imm == 0x15) {
                    uint64_t addr = c->x[1], bytes = c->x[2];
                    bool valid = query_buffer(addr, bytes, GUEST_LO, GUEST_HI - GUEST_LO);
                    handled = valid &&
                        probe_session_create_transfer_memory_allowed(state, addr, bytes, c->x[3]);
                    if (handled) {
                        LOG("[landfall] SDK CreateTransferMemory addr=%llx size=%llx perm=%llx outside backed buffers\n",
                            (unsigned long long)addr, (unsigned long long)bytes,
                            (unsigned long long)c->x[3]);
                        return;
                    }
                }
                LOG("[landfall] after Alloc thread=%x pc=%llx svc=%x args=%llx,%llx,%llx,%llx\n",
                    kernel_current_thread_handle(), pc, imm, c->x[0], c->x[1], c->x[2], c->x[3]);
                LOG("[landfall] stopped at unsupported memory request\n");
                landfall_stop("unsupported memory request");
            }
            if (guard == LF_SVC_GUARD_IPC_VARIANT && have_buffers) {
                LOG("[landfall] after Alloc thread=%x pc=%llx svc=%x args=%llx,%llx,%llx,%llx\n",
                    kernel_current_thread_handle(), pc, imm, c->x[0], c->x[1], c->x[2], c->x[3]);
                LOG("[landfall] stopped at unsupported IPC variant\n");
                landfall_stop("unsupported IPC variant");
            }
        }
        if (((imm == 2 || imm == 3) && touches_heap(c->x[0], c->x[1])) ||
            (imm == 4 && !state && touches_heap(c->x[1], c->x[2])) ||
            (imm == 0x74 && touches_heap(c->x[2], c->x[3]))) {
            if (!heap_changed)
                LOG("[landfall] heap changed imm=%x pc=%llx args=%llx,%llx,%llx,%llx\n",
                    imm, (unsigned long long)pc, (unsigned long long)c->x[0],
                    (unsigned long long)c->x[1], (unsigned long long)c->x[2],
                    (unsigned long long)c->x[3]);
            heap_changed = true;
        }
    }
#endif
#ifdef SW_LANDFALL_CLIENT
    if (landfall_graphics_active() && imm == 0x21) {
        KObject *target = c->x[0] <= UINT32_MAX ? handle_get((uint32_t)c->x[0]) : NULL;
        KSession *session = target && target->type == KOBJ_SESSION ? (KSession *)target : NULL;
        const char *session_name = session && session->svc ? session->svc->name : NULL;
        if (session && session->domain && session_name &&
            (!strcmp(session_name, "fsp-srv") || !strcmp(session_name, "time:u"))) {
            LfHipc hipc;
            LfCmif cmif;
            const uint32_t *msg = (const uint32_t *)(uintptr_t)c->tpidrro;
            if (lf_hipc_parse(msg, &hipc) && lf_cmif_decode(&hipc, &cmif) && cmif.domain) {
                const char *child = lf_domain_child_name(session, cmif.object);
                if (child) session_name = child;
            }
        }
        bool implemented = session && service_implemented(session->svc);
        bool active_nvdrv = active_service && session && session->svc == active_service;
        if (landfall_device_ipc_route_impl(c, pc, initializing, session_name, implemented, active_nvdrv) == LF_IPC_PASS)
            return;
    }
#endif
    if (!initializing) {
#ifdef SW_LANDFALL_CLIENT
        if (!landfall_graphics_active() || imm != 0x21) return;
#else
        return;
#endif
    }
    const uint64_t *x = c->x;
    unlogged.set = !initializing && !landfall_log_frames();
    if (unlogged.set) {
        unlogged.pc = pc, unlogged.imm = imm;
        memcpy(unlogged.x, x, sizeof unlogged.x);
    } else {
        LOG("[landfall] thread=%x pc=%llx svc=%x args=%llx,%llx,%llx,%llx\n",
            kernel_current_thread_handle(), pc, imm, x[0], x[1], x[2], x[3]);
    }
    if (imm == 0x15 && !transferred && x[1] == pool && x[2] == size && !x[3] &&
        size == (16u << 20) && !(pool & 4095) && pool >= HEAP_BASE &&
        size <= kernel_heap_size() && pool - HEAP_BASE <= kernel_heap_size() - size) {
#ifdef SW_LANDFALL_CLIENT
        client = lf_client_create();
        if (!lf_transfer_create(client, HEAP_BASE, kernel_heap_size(), pool, size, protect_loan)) {
            LOG("[landfall] failed to protect transfer memory\n");
            landfall_stop("failed to protect transfer memory");
        }
#endif
        transferred = true;
        return;
    }
#ifdef SW_LANDFALL_CLIENT
    // kernel.c CloseHandle drops only the caller's reference. The service's
    // loan must remain protected until the final session releases it.
    if (imm == 0x16 && owner_handle && x[0] == owner_handle) {
        klock();
        KTransferMem *loan = (KTransferMem *)handle_get(owner_handle);
        bool valid = loan && loan->obj.type == KOBJ_TMEM && loan->addr == pool && loan->size == size;
        kunlock();
        if (!valid || !lf_transfer_close(client))
            landfall_stop("failed to release transfer owner");
        owner_handle = 0;
        LOG("[landfall] transfer owner released, service loan retained\n");
        return;
    }
#endif
    if (imm == 0x21 && transferred && x[0] <= UINT32_MAX) {
        const uint32_t *msg = (const uint32_t *)(uintptr_t)c->tpidrro;
        KObject *obj = handle_get((uint32_t)x[0]);
        if (obj && obj->type == KOBJ_SESSION) {
            KSession *session = (KSession *)obj;
            if (!diag_fast_enabled())
                LOG("[landfall] session=%s header=%x,%x\n", session->svc->name, msg[0], msg[1]);
            if (!session->domain && !strcmp(session->svc->name, "sm:") &&
                msg[0] == 17 && msg[1] == 2 && !memcmp(msg + 2, "nvdrv\0\0", 8)) {
#ifdef SW_LANDFALL_CLIENT
                return;  // sm_handler returns a regular SavageWind KSession
#else
                LOG("[landfall] PASS SDK requested nvdrv before service dispatch\n");
                landfall_finish(0, "probe pass");
#endif
            }
#ifdef SW_LANDFALL_CLIENT
            if (session->svc->handler == nvdrv_request && session->svc->state) {
                ProbeSession *state = session->svc->state;
                if (!lf_nv_connected(state->client, state->token))
                    landfall_stop("nvdrv session disconnected");
                if (!diag_fast_enabled())
                    for (unsigned i = 0; i < ((msg[0] == 0x2110006 || msg[0] == 0x1220006) ? 28u : msg[0] == 0x1110006 ? 24u : 16u); i += 4)
                        LOG("[landfall] words %u: %x %x %x %x\n", i, msg[i], msg[i+1], msg[i+2], msg[i+3]);
                if (!session->domain && !state->initialized &&
                    msg[0] == 6 && msg[1] == 0x80000009 && msg[2] == 4 &&
                    msg[3] == 0xffff8001 && msg[4] && msg[8] == 0x49434653 &&
                    msg[9] == 1 && msg[10] == 3 && !msg[11] && msg[12] == size) return;
                // libnx nv.c serviceCloneEx with tag 1. ipc.c session_new
                // shares the service and releases it after the last clone.
                if (!session->domain && state->initialized && msg[0] == 7 && msg[1] == 9 &&
                    msg[4] == 0x49434653 && msg[5] == 1 && msg[6] == 4 &&
                    !msg[7] && msg[8] == 1) return;
                if (!session->domain && state->initialized && !state->owner &&
                    msg[0] == 6 && msg[1] == 0x8000000a && msg[2] == 1 &&
                    msg[8] == 0x49434653 && msg[9] == 1 && msg[10] == 8 && !msg[11]) return;
                if (!session->domain && state->owner == getpid() && msg[0] == 6 &&
                    msg[1] == 10 && msg[4] == 0x49434653 && msg[5] == 1 &&
                    msg[6] == 13 && !msg[7]) return;
                if (!session->domain && state->owner == getpid() && msg[0] == 0x100006 &&
                    msg[1] == 8 && msg[2] && msg[2] <= 32 && !(msg[4] & 0x0f000003) &&
                    msg[8] == 0x49434653 && msg[9] == 1 && !msg[10] && !msg[11]) return;
                if (!session->domain && state->owner == getpid() &&
                    lf_nv_close_shape(msg)) return;
                // ipc.c QueryPointerBufferSize, libnx sf/cmif.h control command 3.
                if (!session->domain && state->initialized && msg[0] == 7 && msg[1] == 8 &&
                    msg[4] == 0x49434653 && msg[5] == 1 && msg[6] == 3 && !msg[7]) return;
                if (!session->domain && state->owner == getpid() && msg[0] == 0x2110006 &&
                    msg[1] == 0x100b && msg[16] == 0x49434653 && msg[17] == 1 &&
                    msg[18] == 12 && !msg[19]) return;
                if (!session->domain && state->owner == getpid() && msg[0] == 0x1110006 &&
                    msg[1] == 0xc0b && msg[12] == 0x49434653 && msg[13] == 1 &&
                    msg[14] == 1 && !msg[15] && ((msg[17] == 0x80044701 && msg[20] == 4) ||
                    (msg[16] == 1 && msg[17] == 0x80084714 && msg[20] == 8) ||
                    (msg[17] == 0x80284702 && msg[20] == 40))) return;
                if (!session->domain && state->owner == getpid() &&
                    lf_nv_query_event_shape(msg)) return;
                if (!session->domain && state->owner == getpid() &&
                    lf_nvdrv_ioctl_shape(msg)) return;
                if (!session->domain && state->owner == getpid() && kickoff_svc_message(msg)) return;
                LOG("[landfall] stopped at unsupported nvdrv request\n");
                landfall_stop("unsupported nvdrv request");
            }
#endif
        }
    }
#ifdef SW_LANDFALL_CLIENT
    if (imm == 0x21) {
        KObject *target = c->x[0] <= UINT32_MAX ? handle_get((uint32_t)c->x[0]) : NULL;
        KSession *session = target && target->type == KOBJ_SESSION ? (KSession *)target : NULL;
        landfall_stop_unsupported_ipc(c, pc, session && session->svc ? session->svc->name : NULL);
    }
#endif
    LOG("[landfall] unexpected graphics operation\n");
    landfall_stop("unexpected graphics operation");
}

void landfall_memory_startup(void) {
#ifdef SW_LANDFALL_CLIENT
    memory_sample("startup", NULL);
#endif
}

#ifdef SW_LANDFALL_CLIENT
// OLED SDK 1.9.0 native-window object and real nvn window builder fields.
// The SDK native window starts with "dnw_" followed by 0xc0; no public source
// documents the private object, so keep the exactly observed header and the
// builder offsets verified against nvnWindowBuilderSetNativeWindow.
#define LF_NATIVE_WINDOW_HEADER 0x000000c05f776e64ULL
#define LF_WINDOW_BUILDER_DEVICE_OFFSET 0x08
#define LF_WINDOW_BUILDER_NATIVE_WINDOW_OFFSET 0x18

static bool landfall_read_guest(uint64_t address, void *out, size_t size) {
    if (!address || !out || !size) return false;
    struct iovec local = {out, size}, remote = {(void *)(uintptr_t)address, size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
}

static void landfall_require_native_window(uint64_t native_window, uint64_t placeholder) {
    if (!native_window) {
        LOG("[landfall] rejected zero native window\n");
        landfall_stop("rejected zero native window");
    }
    if (placeholder && native_window == placeholder) {
        LOG("[landfall] rejected VI placeholder native window=%llx\n", (unsigned long long)native_window);
        landfall_stop("rejected VI placeholder native window");
    }
    uint64_t header = 0;
    if (!landfall_read_guest(native_window, &header, sizeof header)) {
        LOG("[landfall] rejected unreadable native window=%llx\n", (unsigned long long)native_window);
        landfall_stop("rejected unreadable native window");
    }
    if (header != LF_NATIVE_WINDOW_HEADER) {
        LOG("[landfall] rejected invalid native window=%llx header=%llx\n",
            (unsigned long long)native_window, (unsigned long long)header);
        landfall_stop("rejected invalid native window");
    }
}

static void landfall_require_window_builder(uint64_t builder, uint64_t device,
                                            uint64_t native_window) {
    if (!builder) {
        LOG("[landfall] rejected zero window builder\n");
        landfall_stop("rejected zero window builder");
    }
    uint64_t actual_device = 0, actual_window = 0;
    if (!landfall_read_guest(builder + LF_WINDOW_BUILDER_DEVICE_OFFSET,
                             &actual_device, sizeof actual_device) ||
        !landfall_read_guest(builder + LF_WINDOW_BUILDER_NATIVE_WINDOW_OFFSET,
                             &actual_window, sizeof actual_window)) {
        LOG("[landfall] rejected unreadable window builder=%llx\n", (unsigned long long)builder);
        landfall_stop("rejected unreadable window builder");
    }
    if (!device || actual_device != device) {
        LOG("[landfall] rejected window builder device=%llx expected=%llx\n",
            (unsigned long long)actual_device, (unsigned long long)device);
        landfall_stop("rejected window builder device");
    }
    if (!native_window || actual_window != native_window) {
        LOG("[landfall] rejected window builder native window=%llx expected=%llx\n",
            (unsigned long long)actual_window, (unsigned long long)native_window);
        landfall_stop("rejected window builder native window");
    }
}

// Observe real SDK lookups and returns on the single startup thread.
enum { GPA, DEVICE, QUEUE, NATIVE, WINDOW, INTERVAL, PROC_COUNT };
static const char *const watched[PROC_COUNT] = {
    "nvnDeviceGetProcAddress", "nvnDeviceInitialize", "nvnQueueInitialize",
    "nvnWindowBuilderSetNativeWindow", "nvnWindowInitialize", "nvnWindowSetPresentInterval"
};
static _Thread_local uint64_t procedures[PROC_COUNT];
static _Thread_local uint64_t initialized_device;
static _Thread_local uint64_t observed_native_window;

// SAVAGEWIND_MAX_INTERVAL as in runtime/nvn/objects.c nvnWindowSetPresentInterval: with 2 BOTW never picks 20 fps.
// Frames over 33 ms then show a little late, and the game's clock runs behind by as much.
static uint32_t max_interval(void) {
    static int limit = -1;
    if (limit < 0) {
        const char *e = getenv("SAVAGEWIND_MAX_INTERVAL");
        limit = e ? atoi(e) : 0;
        if (limit < 0) limit = 0;
    }
    return (uint32_t)limit;
}

static void limit_interval(Cpu *c) {
    uint64_t loop = g_site.frame_loop_interval_ret;
    if (loop && c->x[30] == loop) {
        uint32_t *highest = (uint32_t *)(uintptr_t)(c->x[19] + 0x234), limit = max_interval();
        if (*highest > limit) {
            LOG("[landfall] highest present interval %u -> %u\n", *highest, limit);
            *highest = limit;
        }
    }
    GuestFn sdk = dispatch_lookup(c->pc);
    if (!sdk) landfall_stop("unresolved SDK function");
    sdk(c);
}

static void observe_sdk(Cpu *c) {
    if (landfall_stop_requested()) {
        if (kernel_current_thread()) rt_unwind_point();
        return;
    }
    uint64_t pc = c->pc;
    GuestFn sdk = dispatch_lookup(pc);
    if (!sdk) landfall_stop("unresolved SDK function");
    if (pc == bootstrap) {
        char name[64] = {0};
        uintptr_t ptr = c->x[0];
        struct iovec local = {name, sizeof name - 1}, remote = {(void *)ptr, sizeof name - 1};
        ssize_t n = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
        sdk(c);
        if (n > 0 && memchr(name, 0, n)) {
            for (unsigned i = GPA; i <= DEVICE; ++i) {
                if (strcmp(name, watched[i])) continue;
                procedures[i] = c->x[0];
                LOG("[landfall] observed lookup %s -> %llx\n", watched[i], c->x[0]);
            }
        }
        return;
    }
    if (pc == procedures[NATIVE]) {
        extern uint64_t g_native_window;
        LOG("[landfall] native window argument=%llx VI placeholder=%d\n", c->x[1],
            g_native_window && c->x[1] == g_native_window);
        landfall_require_native_window(c->x[1], g_native_window);
        observed_native_window = c->x[1];
    }
    if (pc == procedures[WINDOW]) {
        LOG("[landfall] SDK nvnWindowInitialize pc=%llx window=%llx builder=%llx\n", pc, c->x[0], c->x[1]);
        if (!c->x[0]) {
            LOG("[landfall] rejected zero NVN window\n");
            landfall_stop("rejected zero NVN window");
        }
        landfall_require_window_builder(c->x[1], initialized_device, observed_native_window);
        sdk(c);
        LOG("[landfall] SDK nvnWindowInitialize returned %llu\n", c->x[0]);
        if (c->x[0] != 1) {
            LOG("[landfall] stopped at failed nvnWindowInitialize\n");
            landfall_stop("failed nvnWindowInitialize");
        }
        report_dispatch();
        return;
    }
    uint64_t device = c->x[0];
    if (pc == procedures[DEVICE] && device) initialized_device = device;
    sdk(c);
    if (pc == procedures[DEVICE] && c->x[0] == 1 && procedures[GPA]) {
        // The game also uses a private procedure table. Resolve the public
        // names on the actual device without changing the guest return state.
        Cpu saved = *c;
        for (int i = QUEUE; i < PROC_COUNT; ++i) {
            *c = saved;
            c->x[0] = device;
            c->x[1] = (uintptr_t)watched[i];
            guest_call(c, procedures[GPA]);
            if (!c->x[0] || !dispatch_lookup(c->x[0]))
                landfall_stop("invalid SDK procedure");
            procedures[i] = c->x[0];
            LOG("[landfall] observed lookup %s -> %llx\n", watched[i], c->x[0]);
        }
        *c = saved;
    }
    if (pc == procedures[DEVICE] || pc == procedures[QUEUE])
        LOG("[landfall] SDK %s returned %llu\n", pc == procedures[DEVICE] ? watched[DEVICE] : watched[QUEUE], c->x[0]);
}
#endif

GuestFn landfall_observe(uint64_t pc, GuestFn fn) {
#ifdef SW_LANDFALL_CLIENT
    if (bootstrap && pc) {
        if (pc == bootstrap) return observe_sdk;
        for (unsigned i = DEVICE; i < INTERVAL; ++i)
            if (pc == procedures[i]) return observe_sdk;
        if (pc == procedures[INTERVAL] && max_interval()) return limit_interval;
    }
#else
    (void)pc;
#endif
    return fn;
}
