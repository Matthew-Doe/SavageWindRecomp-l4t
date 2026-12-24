// nn::vi display services. Wire layouts: libnx nx/source/services/vi.c,
// Eden src/core/hle/service/vi and Landfall services/vi.h. Device mode accepts
// only source-backed commands verified on the target; everything else stops.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <string.h>

#ifdef SW_LANDFALL_CLIENT
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#endif

#ifdef __linux__
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#endif

#include "../guest_swap.h"
#include "../hle.h"
#include "../ipc.h"
#include "../landfall_probe.h"
#include "vi.h"

// Eden src/core/hle/service/vi/layer_list.h: up to eight layers, with
// monotonically increasing IDs starting at 1.
#define VI_MAX_LAYERS 8
#define VI_MAX_BUFFER_SLOTS 64u
#define VI_GRAPHIC_BUFFER_WORDS 91u
typedef struct {
    bool used;
    uint32_t nvmap_id;
    uint32_t offset;
    uint32_t size;
    uint32_t pitch;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t usage;
    uint32_t kind;
    uint32_t block_height_log2;
    bool dequeued;
    // Direct display, while queued_order != 0.
    struct LandfallDisplayParams params;
    uint32_t fences[4][2];
    uint32_t fence_count;
    int release_fd;  // Borrowed from Landfall. -1: the flip waits for the frame before it.
    uint64_t queued_order;
    uint32_t flattened[VI_GRAPHIC_BUFFER_WORDS];
} ViBufferSlot;

typedef struct {
    bool used;
    bool open;
    uint32_t refs[2];
    KEvent *buffer_wait_event;
    uint32_t buffer_wait_handle;
    uint64_t id;
    uint64_t owner_aruid;
    uint64_t display_id;
    uint32_t connected_api;
    uint32_t producer_controlled_by_app;
    uint32_t next_slot;
    unsigned pending;
    uint64_t blocked_since;
    uint64_t wait_slots;
    ViBufferSlot slots[VI_MAX_BUFFER_SLOTS];
} ViLayer;

enum {
    VI_CONNECT_PARCEL_SIZE = 108u,
    VI_DISCONNECT_PARCEL_SIZE = 100u,
    VI_QUERY_PARCEL_SIZE = 100u,
    VI_DEQUEUE_PARCEL_SIZE = 116u,
    VI_QUEUE_PARCEL_SIZE = 192u,
    VI_DEQUEUE_ARGS_SIZE = 20u,
    VI_REQUEST_BUFFER_PARCEL_SIZE = 100u,
    VI_PREALLOCATED_PARCEL_SIZE = 476u,
    VI_PREALLOCATED_ARGS_SIZE = 380u,
    VI_PREALLOCATED_GRAPHIC_SIZE = VI_GRAPHIC_BUFFER_WORDS * 4u,
    VI_PREALLOCATED_ARGS_OFFSET = 96u,
    VI_CONNECT_REPLY_SIZE = 36u,
    VI_DISCONNECT_REPLY_SIZE = 20u,
    VI_QUERY_REPLY_SIZE = 24u,
    VI_DEQUEUE_REPLY_SIZE = 72u,
    VI_QUEUE_REPLY_SIZE = 36u,
    VI_REQUEST_BUFFER_REPLY_SIZE = 396u,
    VI_MULTI_FENCE_SIZE = 36u,
    VI_PREALLOCATED_REPLY_SIZE = 16u,
    VI_DISPLAY_WIDTH = 1280u,
    VI_DISPLAY_HEIGHT = 720u,
    VI_PIXEL_FORMAT_RGBA8888 = 1u,
    VI_PREALLOCATED_WIDTH = 1920u,
    VI_PREALLOCATED_HEIGHT = 1080u,
    VI_PREALLOCATED_USAGE = 0xb00u,
    VI_PREALLOCATED_PITCH = 7680u,
    VI_PREALLOCATED_SIZE = 0x870000u,
    VI_PREALLOCATED_KIND = 0xfeu,
    VI_PREALLOCATED_BLOCK_HEIGHT_LOG2 = 4u,
    VI_PREALLOCATED_FLAGS_HIGH = 0x80000000u,
    VI_QUEUE_STICKY_TRANSFORM = 8u,
    VI_QUEUE_SWAP_INTERVAL_MIN = 1u,
    VI_QUEUE_SWAP_INTERVAL_MAX = 4u,
};

// Eden src/core/hle/service/nvnflinger/window.h and buffer_queue_producer.cpp.
enum {
    VI_QUERY_WIDTH = 0u,
    VI_QUERY_HEIGHT = 1u,
    VI_QUERY_FORMAT = 2u,
    VI_QUERY_MIN_UNDEQUEUED_BUFFERS = 3u,
    VI_QUERY_CONSUMER_RUNNING_BEHIND = 9u,
    VI_QUERY_CONSUMER_USAGE_BITS = 10u,
    VI_QUERY_STICKY_TRANSFORM = 11u,
};

static uint64_t vi_display_id;
static bool vi_display_open;
static ViLayer vi_layers[VI_MAX_LAYERS];
static uint64_t vi_next_layer_id;
static KEvent *vi_display_vsync_event;
static uint32_t vi_display_vsync_writable;
static uint32_t vi_display_vsync_readable;
static bool vi_display_vsync_started;

static uint64_t vi_profile_clock(bool enabled);

static bool vi_present_slot(const ViBufferSlot *slot, uint32_t slot_index,
                            uint64_t *out_present, int *out_release) {
    struct LandfallDisplayLayout layout = {
        .width = slot->width,
        .height = slot->height,
        .format = slot->format,
        .pitch = slot->pitch,
        .kind = slot->kind,
        .block_height_log2 = slot->block_height_log2,
    };
    return landfall_probe_present_blocklinear(slot->nvmap_id, slot->offset, slot->size,
                                              &layout, &slot->params, slot->fences,
                                              slot->fence_count, slot_index, out_present,
                                              out_release);
}

#ifdef SW_LANDFALL_CLIENT
// The same lock covers Binder slot transitions and Landfall's single display
// owner. Lock order: vi_buffer_lock, then g_klock.
static pthread_mutex_t vi_buffer_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local bool vi_buffer_held;
static bool vi_direct_stopped;
static uint64_t vi_queue_order;
static const uint64_t vi_release_timeout_ns = 2000000000ull;
static const uint64_t vi_refresh_ns = 16666667;
// Lands a paced flip just after a refresh, with the rest of the period as
// slack before the refresh it is meant for.
static const uint64_t vi_flip_margin_ns = 1500000;

// The newest flip. The frame before it is released when it reaches the screen.
static unsigned vi_flipped;  // flips not released yet, including the front buffer
static uint32_t vi_flip_interval;
static uint64_t vi_latched_at;  // 0 while it is not on the screen yet

static pthread_t vi_release_worker;
static bool vi_release_started;
static int vi_release_wake = -1;

static struct {
    uint64_t start, queue_sum, queue_max, wait_sum, wait_max;
    unsigned frames, dequeues;
} vi_timing;

static void vi_record_queue(uint64_t start) {
    uint64_t now = vi_profile_clock(true);
    if (!vi_timing.start) vi_timing.start = start;
    uint64_t elapsed = now - start;
    vi_timing.queue_sum += elapsed;
    if (elapsed > vi_timing.queue_max) vi_timing.queue_max = elapsed;
    if (++vi_timing.frames < 300) return;
    unsigned n = vi_timing.dequeues ? vi_timing.dequeues : 1;
    LOG("[landfall] direct frames=%u queued_fps=%.2f QueueBuffer_ms avg=%.3f worst=%.3f "
        "DequeueBuffer_wait_ms avg=%.3f worst=%.3f\n",
        vi_timing.frames, vi_timing.frames * 1e9 / (now - vi_timing.start),
        vi_timing.queue_sum / (1e6 * vi_timing.frames), vi_timing.queue_max / 1e6,
        vi_timing.wait_sum / (1e6 * n), vi_timing.wait_max / 1e6);
    memset(&vi_timing, 0, sizeof vi_timing);
    vi_timing.start = now;
}

static void vi_buffer_acquire(void) {
    pthread_mutex_lock(&vi_buffer_lock);
    vi_buffer_held = true;
}

// Whoever lets go of the lock after a stop closes the display, so nobody
// closes it under a thread that is still using it.
static void vi_buffer_release(void) {
    int rc = vi_direct_stopped ? landfall_probe_direct_close() : 0;
    vi_buffer_held = false;
    pthread_mutex_unlock(&vi_buffer_lock);
    if (rc) landfall_request_stop("direct display close failed");
}

// Safe with the lock held: the holder closes the display when it lets go.
// leaving: the caller never returns to the code that took the lock.
void vi_direct_shutdown(bool leaving) {
    bool held = vi_buffer_held;
    if (!held) vi_buffer_acquire();
    vi_direct_stopped = true;
    if (vi_release_started) eventfd_write(vi_release_wake, 1);
    if (!held || leaving) vi_buffer_release();
}

// libnx 7644c9b nx/source/display/native_window.c:70-76,219-226 waits on
// event 0x0f before trying the async dequeue. binder.c:122-140 loads it
// without auto-clear. An async retry needs a slot matching its request.
static void vi_update_buffer_event(ViLayer *layer) {
    bool free_slot = false, producer_owned = false;
    for (unsigned i = 0; i < VI_MAX_BUFFER_SLOTS; i++) {
        ViBufferSlot *slot = &layer->slots[i];
        if (!slot->used || (layer->wait_slots && !(layer->wait_slots & (UINT64_C(1) << i))))
            continue;
        if (slot->dequeued) producer_owned = true;
        else if (!slot->queued_order) free_slot = true;
    }
    if (free_slot) {
        layer->blocked_since = 0;
        layer->wait_slots = 0;
    } else if ((layer->wait_slots || (layer->pending && !producer_owned)) && !layer->blocked_since) {
        layer->blocked_since = vi_profile_clock(true);
    }
    if (!layer->buffer_wait_event) return;
    klock();
    if (!free_slot) layer->buffer_wait_event->signaled = false;
    else if (!layer->buffer_wait_event->signaled) kernel_signal(layer->buffer_wait_event);
    kunlock();
}

static bool vi_poll_releases(ViLayer *layer) {
    unsigned before = layer->pending;
    for (unsigned i = 0; i < VI_MAX_BUFFER_SLOTS && layer->pending; i++) {
        ViBufferSlot *slot = &layer->slots[i];
        if (!slot->queued_order || slot->release_fd < 0) continue;
        int rc = landfall_probe_direct_poll(slot->release_fd);
        if (rc < 0) {
            LOG("[landfall] direct release failed layer=%llu slot=%u errno=%d\n",
                (unsigned long long)layer->id, i, errno);
            return false;
        }
        if (!rc) continue;
        slot->queued_order = 0;
        slot->release_fd = -1;
        layer->pending--;
        if (--vi_flipped == 1) vi_latched_at = vi_profile_clock(true);
    }
    if (before != layer->pending) vi_update_buffer_event(layer);
    if (layer->blocked_since && vi_profile_clock(true) - layer->blocked_since >= vi_release_timeout_ns) {
        LOG("[landfall] direct buffer event timed out after 2000 ms layer=%llu pending=%u\n",
            (unsigned long long)layer->id, layer->pending);
        return false;
    }
    return true;
}

static ViBufferSlot *vi_oldest_queued(bool flipped, uint32_t *out_index) {
    ViBufferSlot *oldest = NULL;
    for (unsigned i = 0; i < VI_MAX_LAYERS; i++) {
        for (unsigned j = 0; vi_layers[i].pending && j < VI_MAX_BUFFER_SLOTS; j++) {
            ViBufferSlot *slot = &vi_layers[i].slots[j];
            if (!slot->queued_order || (slot->release_fd >= 0) != flipped ||
                (oldest && slot->queued_order > oldest->queued_order)) continue;
            oldest = slot;
            if (out_index) *out_index = j;
        }
    }
    return oldest;
}

// The display driver treats every nonzero swap interval as 1
// (switch-l4t-kernel-nvidia ed735c6d drivers/video/tegra/dc/ext/dev.c:1188), so
// hold a flip back until the frame before it has had its refreshes. Pacing
// flips rather than returned buffers leaves the game all of the interval to
// draw, as on the console, and also holds when it has a spare buffer. The time
// counts from when that frame really appeared, so rounding does not add up.
static uint64_t vi_next_flip_at(void) {
    if (vi_flip_interval <= 1) return 0;
    if (!vi_latched_at) return UINT64_MAX;
    return vi_latched_at + (vi_flip_interval - 1) * vi_refresh_ns + vi_flip_margin_ns;
}

// Releases first: they tell when the newest flip appeared.
static bool vi_direct_advance(void) {
    for (unsigned i = 0; i < VI_MAX_LAYERS; i++) {
        ViLayer *layer = &vi_layers[i];
        if ((layer->pending || layer->blocked_since) && !vi_poll_releases(layer)) return false;
    }
    uint32_t index;
    for (ViBufferSlot *slot; (slot = vi_oldest_queued(false, &index));) {
        uint64_t now = vi_profile_clock(true);
        if (now < vi_next_flip_at()) break;
        if (!vi_present_slot(slot, index, NULL, &slot->release_fd)) return false;
        // No fence reports the first frame: assume the next refresh.
        vi_latched_at = vi_flipped++ ? 0 : now + vi_refresh_ns;
        vi_flip_interval = slot->params.swap_interval;
    }
    return true;
}

// Wakes for the oldest release fence, the next paced flip, a queued frame or
// a stop, and signals event 0x0f for clients asleep on it.
static void *vi_release_thread(void *arg) {
    (void)arg;
    plat_thread_realtime(vi_refresh_ns);
    bool ok = true;
    vi_buffer_acquire();
    while (!vi_direct_stopped) {
        ok = vi_direct_advance();
        uint64_t now = vi_profile_clock(true), until = now + vi_release_timeout_ns;
        for (unsigned i = 0; i < VI_MAX_LAYERS; i++) {
            uint64_t since = vi_layers[i].blocked_since;
            if (since && since + vi_release_timeout_ns < until) until = since + vi_release_timeout_ns;
        }
        if (vi_oldest_queued(false, NULL) && vi_next_flip_at() < until) until = vi_next_flip_at();
        ViBufferSlot *shown = vi_oldest_queued(true, NULL);
        int fd = ok && shown ? fcntl(shown->release_fd, F_DUPFD_CLOEXEC, 0) : -1;
        if (ok && shown && fd < 0) {
            LOG("[landfall] direct release fd duplication failed errno=%d\n", errno);
            ok = false;
        }
        if (!ok) {
            vi_direct_stopped = true;
            break;
        }
        vi_buffer_release();
        uint64_t ns = until > now ? until - now : 0;
        struct timespec ts = {.tv_sec = ns / 1000000000u, .tv_nsec = ns % 1000000000u};
        struct pollfd p[] = {{.fd = vi_release_wake, .events = POLLIN}, {.fd = fd, .events = POLLIN}};
        int rc = ppoll(p, 2, &ts, NULL), error = errno;
        eventfd_t woken;
        if (rc > 0 && p[0].revents) eventfd_read(vi_release_wake, &woken);
        if (fd >= 0) close(fd);
        vi_buffer_acquire();
        if (rc < 0 && error != EINTR) {
            LOG("[landfall] direct release poll failed errno=%d\n", error);
            vi_direct_stopped = true;
            ok = false;
        }
    }
    vi_buffer_release();
    if (!ok) landfall_request_stop("direct display release failed");
    return NULL;
}

// Started by the first frame, ended by any stop and joined by vi_reset.
static bool vi_release_start(void) {
    if (vi_release_started) return true;
    vi_release_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (vi_release_wake < 0) return false;
    if (pthread_create(&vi_release_worker, NULL, vi_release_thread, NULL)) {
        close(vi_release_wake);
        return false;
    }
    vi_release_started = true;
    return true;
}

// The API consumes a signaled fd and requires serialized calls. Sleep on
// our own reference so the release thread or shutdown may consume the original.
// Recheck under the lock after waking. Short slices also bound reboot delay.
static bool vi_wait_release(ViBufferSlot *oldest, uint64_t deadline) {
    uint64_t now = vi_profile_clock(true);
    if (now >= deadline) {
        LOG("[landfall] direct DequeueBuffer timed out after 2000 ms\n");
        return false;
    }
    bool flipped = oldest && oldest->release_fd >= 0;
    int fd = flipped ? fcntl(oldest->release_fd, F_DUPFD_CLOEXEC, 0) : -1;
    if (flipped && fd < 0) {
        LOG("[landfall] direct release fd duplication failed errno=%d\n", errno);
        return false;
    }
    vi_buffer_release();
    kernel_host_work_begin();
    kernel_guest_host_wait_begin();
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int ms = (int)((deadline - now + 999999) / 1000000);
    int rc = poll(&p, 1, ms < 20 ? ms : 20);
    int error = errno;
    if (fd >= 0) close(fd);
    kernel_guest_host_wait_end();
    kernel_host_work_end();
    vi_buffer_acquire();
    if (rc < 0 && error != EINTR) {
        LOG("[landfall] direct release poll failed errno=%d\n", error);
        return false;
    }
    return !vi_direct_stopped && !g_rt_unwind;
}
#endif

static void *vi_display_vsync_thread(void *arg) {
    KEvent *event = arg;
    const uint64_t period = 16666667;
    plat_thread_realtime(period);
    uint64_t next = plat_now_ns();
    for (;;) {
        next += period;
        plat_sleep_until_ns(next);
        uint64_t now = plat_now_ns();
        if (now > next + period * 3) next = now;
        klock();
        kernel_signal(event);
        kunlock();
    }
    return NULL;
}

RT_ON_RESET(vi_reset) {
#ifdef SW_LANDFALL_CLIENT
    if (landfall_direct_enabled()) vi_direct_shutdown(false);
    if (vi_release_started) {
        pthread_join(vi_release_worker, NULL);
        close(vi_release_wake);
        vi_release_started = false;
    }
    vi_direct_stopped = false;
    vi_queue_order = 0;
    vi_flipped = 0;
    vi_flip_interval = 0;
    vi_latched_at = 0;
    memset(&vi_timing, 0, sizeof vi_timing);
#endif
    vi_display_id = 0;
    vi_display_open = false;
    memset(vi_layers, 0, sizeof vi_layers);
    vi_next_layer_id = 0;
    // The vsync timer and event live on across a reboot; only handles are replaced.
    vi_display_vsync_writable = 0;
    vi_display_vsync_readable = 0;
}

bool vi_create_managed_layer(uint64_t owner_aruid, uint64_t display_id, uint64_t *out_layer_id) {
    if (!out_layer_id || display_id != 0) return false;
    for (unsigned i = 0; i < VI_MAX_LAYERS; i++) {
        if (vi_layers[i].used) continue;
        vi_layers[i].used = true;
        vi_layers[i].id = ++vi_next_layer_id;
        vi_layers[i].owner_aruid = owner_aruid;
        vi_layers[i].display_id = display_id;
        *out_layer_id = vi_layers[i].id;
        return true;
    }
    return false;
}

bool vi_open_layer(uint64_t layer_id, uint64_t owner_aruid, uint64_t display_id,
                   uint32_t *out_binder_id) {
    if (!out_binder_id || !layer_id) return false;
    for (unsigned i = 0; i < VI_MAX_LAYERS; i++) {
        ViLayer *layer = &vi_layers[i];
        if (!layer->used || layer->id != layer_id) continue;
        if (layer->open || layer->owner_aruid != owner_aruid || layer->display_id != display_id)
            return false;
        uint32_t writable = 0;
        layer->buffer_wait_event = kernel_create_event_pair(&writable, &layer->buffer_wait_handle);
        layer->open = true;
        *out_binder_id = (uint32_t)layer->id;
        return true;
    }
    return false;
}

static ViLayer *vi_binder_layer(uint32_t binder_id) {
    if (!binder_id) return NULL;
    for (unsigned i = 0; i < VI_MAX_LAYERS; i++) {
        ViLayer *layer = &vi_layers[i];
        if (layer->used && layer->open && (uint32_t)layer->id == binder_id) return layer;
    }
    return NULL;
}

static bool vi_binder_adjust_refcount(uint32_t binder_id, int32_t addval, uint32_t type) {
    if (type > 1) return false;
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer) return false;
    uint32_t *refs = &layer->refs[type];
    if (addval == 1) {
        if (*refs == UINT32_MAX) return false;
        ++*refs;
        return true;
    }
    if (addval == -1) {
        if (!*refs) return false;
        --*refs;
        return true;
    }
    return false;
}

static bool vi_binder_get_native_handle(uint32_t binder_id, uint32_t type,
                                        uint32_t *out_handle) {
    if (type != 0x0f || !out_handle) return false;
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer || !layer->refs[1] || !layer->buffer_wait_handle) return false;
    *out_handle = layer->buffer_wait_handle;
    return true;
}

static bool vi_guest_read(uint64_t address, void *out, size_t size) {
#ifdef __linux__
    if (!address || !out || !size) return false;
    struct iovec local = {out, size}, remote = {(void *)(uintptr_t)address, size};
    return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == (ssize_t)size;
#else
    (void)address;
    (void)out;
    (void)size;
    return false;
#endif
}

static bool vi_guest_write(uint64_t address, const void *in, size_t size) {
#ifdef __linux__
    if (!address || !in || !size) return false;
    struct iovec local = {(void *)in, size}, remote = {(void *)(uintptr_t)address, size};
    return guest_swap_writev(&local, &remote, 1) == (ssize_t)size;
#else
    (void)address;
    (void)in;
    (void)size;
    return false;
#endif
}

static bool vi_parcel_read(const uint8_t *input, size_t input_size, size_t args_size,
                           const uint8_t **out_args) {
    static const char interface[] = "android.gui.IGraphicBufferProducer";
    if (!input || !out_args) return false;
    size_t token_bytes = ((sizeof interface) * 2u + 3u) & ~(size_t)3u;
    if (input_size != 16u + 8u + token_bytes + args_size) return false;
    uint32_t header[4];
    memcpy(header, input, sizeof header);
    if (header[0] != input_size - 16u || header[1] != 16u || header[2] ||
        header[3] != input_size) return false;
    const uint8_t *payload = input + header[1];
    uint32_t token_tag, token_len;
    memcpy(&token_tag, payload, sizeof token_tag);
    memcpy(&token_len, payload + 4, sizeof token_len);
    if (token_tag != 0x100 || token_len != sizeof interface - 1) return false;
    for (size_t i = 0; i < sizeof interface; i++) {
        uint16_t character;
        memcpy(&character, payload + 8 + 2 * i, sizeof character);
        if (character != (uint8_t)interface[i]) return false;
    }
    for (size_t i = sizeof interface * 2; i < token_bytes; i++)
        if (payload[8 + i]) return false;
    *out_args = payload + 8 + token_bytes;
    return true;
}

static bool vi_parcel_read_connect(const uint8_t *input, size_t input_size,
                                   uint32_t *out_api, uint32_t *out_controlled) {
    const uint8_t *args;
    if (!out_api || !out_controlled ||
        !vi_parcel_read(input, input_size, 12, &args)) return false;
    uint32_t listener;
    memcpy(&listener, args, sizeof listener);
    memcpy(out_api, args + 4, sizeof *out_api);
    memcpy(out_controlled, args + 8, sizeof *out_controlled);
    return !listener && *out_api >= 1 && *out_api <= 4 && *out_controlled <= 1;
}

static bool vi_parcel_read_query(const uint8_t *input, size_t input_size, uint32_t *out_what) {
    const uint8_t *args;
    if (!out_what || !vi_parcel_read(input, input_size, 4, &args)) return false;
    memcpy(out_what, args, sizeof *out_what);
    return true;
}

static bool vi_parcel_read_slot(const uint8_t *input, size_t input_size,
                                uint32_t *out_slot) {
    const uint8_t *args;
    if (!out_slot || !vi_parcel_read(input, input_size, 4, &args)) return false;
    memcpy(out_slot, args, sizeof *out_slot);
    return *out_slot < VI_MAX_BUFFER_SLOTS;
}

// libnx BqBufferInput and Eden nvnflinger/graphic_buffer_producer.h.
typedef struct {
    uint32_t timestamp[2];
    uint32_t auto_timestamp;
    int32_t crop[4];
    uint32_t scaling_mode, transform, sticky_transform, async, swap_interval;
    uint32_t fence_count;
    uint32_t fences[4][2];
} ViQueueInput;
_Static_assert(sizeof(ViQueueInput) == 84, "QueueBuffer input ABI");

static bool vi_parcel_read_queue(const uint8_t *input, size_t input_size,
                                uint32_t *slot, ViQueueInput *out) {
    const uint8_t *args;
    uint32_t flat[3];
    if (!slot || !out || !vi_parcel_read(input, input_size, sizeof flat + sizeof *out, &args))
        return false;
    memcpy(flat, args, sizeof flat);
    if (flat[0] >= VI_MAX_BUFFER_SLOTS || flat[1] != sizeof *out || flat[2]) return false;
    *slot = flat[0];
    memcpy(out, args + sizeof flat, sizeof *out);
    return out->fence_count <= 4 && out->auto_timestamp <= 1 &&
           out->async <= 1 && out->scaling_mode <= 4;
}

static bool vi_parcel_read_dequeue(const uint8_t *input, size_t input_size,
                                   uint32_t *out_width, uint32_t *out_height,
                                   uint32_t *out_format, uint32_t *out_usage,
                                   uint32_t *out_async) {
    const uint8_t *args;
    if (!out_width || !out_height || !out_format || !out_usage || !out_async ||
        !vi_parcel_read(input, input_size, VI_DEQUEUE_ARGS_SIZE, &args)) return false;
    memcpy(out_async, args, sizeof *out_async);
    memcpy(out_width, args + 4, sizeof *out_width);
    memcpy(out_height, args + 8, sizeof *out_height);
    memcpy(out_format, args + 12, sizeof *out_format);
    memcpy(out_usage, args + 16, sizeof *out_usage);
    return *out_async <= 1;
}

static bool vi_binder_connect(uint32_t binder_id, uint32_t transaction_id, uint32_t flags,
                              const uint8_t *input, size_t input_size,
                              uint8_t *reply, size_t reply_size) {
    if (transaction_id != 10 || flags || !reply || reply_size < VI_CONNECT_REPLY_SIZE)
        return false;
    uint32_t api = 0, controlled = 0;
    if (!vi_parcel_read_connect(input, input_size, &api, &controlled)) return false;
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer || !layer->refs[1] || layer->connected_api) return false;
    uint32_t parcel[9] = {20, 16, 0, 36, VI_DISPLAY_WIDTH, VI_DISPLAY_HEIGHT, 0, 0, 0};
    memcpy(reply, parcel, sizeof parcel);
    layer->connected_api = api;
    layer->producer_controlled_by_app = controlled;
    return true;
}

#ifdef SW_LANDFALL_CLIENT
// libnx 7644c9b nx/source/display/buffer_producer.c:217-235 sends the API and
// reads a status. native_window.c:324-340 then expects every slot to be free
// for SetPreallocatedBuffer. The buffer on the screen stays pinned until a
// flip replaces it, and the game may release it now, so close the display.
// The next QueueBuffer opens it again.
static bool vi_binder_disconnect(uint32_t binder_id, const uint8_t *input, size_t input_size,
                                 uint8_t reply[VI_DISCONNECT_REPLY_SIZE]) {
    const uint8_t *args;
    uint32_t api;
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer || !vi_parcel_read(input, input_size, sizeof api, &args)) return false;
    memcpy(&api, args, sizeof api);
    if (!api || api != layer->connected_api) return false;
    if (landfall_probe_direct_close()) {
        LOG("[landfall] direct display close failed at disconnect errno=%d\n", errno);
        return false;
    }
    memset(layer->slots, 0, sizeof layer->slots);
    layer->connected_api = 0;
    layer->producer_controlled_by_app = 0;
    layer->next_slot = 0;
    layer->wait_slots = 0;
    for (unsigned i = 0; i < VI_MAX_LAYERS; i++) {
        for (unsigned j = 0; j < VI_MAX_BUFFER_SLOTS; j++) vi_layers[i].slots[j].queued_order = 0;
        vi_layers[i].pending = 0;
        vi_layers[i].blocked_since = 0;
        if (vi_layers[i].open) vi_update_buffer_event(&vi_layers[i]);
    }
    vi_flipped = 0;
    vi_flip_interval = 0;
    vi_latched_at = 0;
    if (vi_release_started) eventfd_write(vi_release_wake, 1);
    static const uint32_t parcel[VI_DISCONNECT_REPLY_SIZE / 4u] = {4, 16, 0, VI_DISCONNECT_REPLY_SIZE, 0};
    memcpy(reply, parcel, sizeof parcel);
    return true;
}
#endif

static bool vi_binder_query_value(uint32_t what, uint32_t *out) {
    switch (what) {
    case VI_QUERY_WIDTH: *out = VI_DISPLAY_WIDTH; return true;
    case VI_QUERY_HEIGHT: *out = VI_DISPLAY_HEIGHT; return true;
    case VI_QUERY_FORMAT: *out = VI_PIXEL_FORMAT_RGBA8888; return true;
    case VI_QUERY_MIN_UNDEQUEUED_BUFFERS: *out = 0; return true;
    case VI_QUERY_CONSUMER_RUNNING_BEHIND: *out = 0; return true;
    case VI_QUERY_CONSUMER_USAGE_BITS: *out = 0; return true;
    case VI_QUERY_STICKY_TRANSFORM: *out = 0; return true;
    default: return false;
    }
}

static bool vi_binder_query(uint32_t binder_id, uint32_t transaction_id, uint32_t flags,
                            const uint8_t *input, size_t input_size,
                            uint8_t *reply, size_t reply_size,
                            uint32_t *out_what, uint32_t *out_value) {
    if (transaction_id != 9 || flags || !reply || reply_size < VI_QUERY_REPLY_SIZE)
        return false;
    uint32_t what = 0, value = 0;
    if (!vi_parcel_read_query(input, input_size, &what) ||
        !vi_binder_query_value(what, &value)) return false;
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer || !layer->refs[1]) return false;
    uint32_t parcel[6] = {8, 16, 0, 24, value, 0};
    memcpy(reply, parcel, sizeof parcel);
    if (out_what) *out_what = what;
    if (out_value) *out_value = value;
    return true;
}

// libnx 7644c9b nx/source/display/buffer_producer.c:62-96 reads the slot
// and optional flattened NvMultiFence before the Binder status. Keep the
// SDK's observed 72-byte envelope with a zero-fence count in both cases.
static void vi_dequeue_reply(uint8_t *reply, uint32_t *out_slot, uint32_t slot, int32_t status) {
    uint32_t parcel[VI_DEQUEUE_REPLY_SIZE / 4u] = {
        56, 16, 0, VI_DEQUEUE_REPLY_SIZE,
        slot, 1, VI_MULTI_FENCE_SIZE, 0, [17] = (uint32_t)status,
    };
    memcpy(reply, parcel, sizeof parcel);
    if (out_slot) *out_slot = slot;
}

static bool vi_binder_dequeue_buffer(uint32_t binder_id, uint32_t transaction_id,
                                     uint32_t flags, const uint8_t *input,
                                     size_t input_size, uint8_t *reply,
                                     size_t reply_size, uint32_t *out_slot) {
    if (transaction_id != 3 || flags || !input || !reply ||
        input_size != VI_DEQUEUE_PARCEL_SIZE ||
        reply_size < VI_DEQUEUE_REPLY_SIZE) return false;
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer || !layer->refs[1] || !layer->connected_api) {
        LOG("[landfall] binder dequeue state rejected id=%u\n", binder_id);
        return false;
    }
    uint32_t width, height, format, usage, async;
    if (!vi_parcel_read_dequeue(input, input_size, &width, &height, &format, &usage, &async)) {
        LOG("[landfall] binder dequeue parcel rejected id=%u\n", binder_id);
        return false;
    }
    uint32_t slot_index = UINT32_MAX;
#ifdef SW_LANDFALL_CLIENT
    bool direct = landfall_direct_enabled();
    uint64_t wait_start = 0;
#endif
    for (;;) {
        ViBufferSlot *oldest = NULL;
        uint64_t matching = 0;
#ifdef SW_LANDFALL_CLIENT
        if (direct && !vi_poll_releases(layer)) return false;
#endif
        for (unsigned i = 0; i < VI_MAX_BUFFER_SLOTS; i++) {
            uint32_t index = (layer->next_slot + i) % VI_MAX_BUFFER_SLOTS;
            ViBufferSlot *slot = &layer->slots[index];
            // Eden buffer_queue_producer.cpp: format 0 selects the default format
            // and the requested usage must be a subset of the buffer's usage.
            if (!slot->used || width != slot->width || height != slot->height ||
                (format && format != slot->format) || (slot->usage & usage) != usage)
                continue;
            matching |= UINT64_C(1) << index;
            if (slot->dequeued) continue;
            if (slot->queued_order) {
                if (!oldest || slot->queued_order < oldest->queued_order) oldest = slot;
                continue;
            }
            slot_index = index;
            slot->dequeued = true;
            layer->next_slot = (index + 1u) % VI_MAX_BUFFER_SLOTS;
            break;
        }
        if (!matching) break;
        if (slot_index != UINT32_MAX) {
#ifdef SW_LANDFALL_CLIENT
            if (direct) {
                vi_update_buffer_event(layer);
                uint64_t waited = wait_start ? vi_profile_clock(true) - wait_start : 0;
                vi_timing.dequeues++;
                vi_timing.wait_sum += waited;
                if (waited > vi_timing.wait_max) vi_timing.wait_max = waited;
            }
#endif
            vi_dequeue_reply(reply, out_slot, slot_index, 0);
            return true;
        }
#ifdef SW_LANDFALL_CLIENT
        if (!direct) break;
        if (async) {
            // libnx binder.c:84-92 and native_window.c:219-226. The first
            // argument selects async. Return WOULD_BLOCK inside successful CMIF.
            layer->wait_slots = matching;
            vi_update_buffer_event(layer);
            vi_dequeue_reply(reply, out_slot, UINT32_MAX, -11);
            return true;
        }
        if (!wait_start) wait_start = vi_profile_clock(true);
        if (!vi_wait_release(oldest, wait_start + vi_release_timeout_ns)) return false;
#else
        break;
#endif
    }
    LOG("[landfall] binder dequeue no slot id=%u width=%u height=%u format=%u usage=%x next=%u\n",
        binder_id, width, height, format, usage, layer->next_slot);
    return false;
}

static bool vi_binder_request_buffer(uint32_t binder_id, uint32_t transaction_id,
                                     uint32_t flags, const uint8_t *input,
                                     size_t input_size, uint8_t *reply,
                                     size_t reply_size, uint32_t *out_slot) {
    if (transaction_id != 1 || flags || !input || !reply ||
        input_size != VI_REQUEST_BUFFER_PARCEL_SIZE ||
        reply_size < VI_REQUEST_BUFFER_REPLY_SIZE) return false;
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer || !layer->refs[1] || !layer->connected_api) return false;
    uint32_t slot_index;
    if (!vi_parcel_read_slot(input, input_size, &slot_index)) return false;
    ViBufferSlot *slot = &layer->slots[slot_index];
    if (!slot->used || !slot->dequeued) return false;
    uint32_t parcel[VI_REQUEST_BUFFER_REPLY_SIZE / 4u] = {
        380, 16, 0, VI_REQUEST_BUFFER_REPLY_SIZE,
        1, VI_PREALLOCATED_GRAPHIC_SIZE, 0,
    };
    memcpy(parcel + 7, slot->flattened, sizeof slot->flattened);
    memcpy(reply, parcel, sizeof parcel);
    if (out_slot) *out_slot = slot_index;
    return true;
}

static bool vi_preallocated_layout(uint32_t width, uint32_t height, uint32_t pitch, uint32_t size) {
    return (width == VI_PREALLOCATED_WIDTH && height == VI_PREALLOCATED_HEIGHT &&
            pitch == VI_PREALLOCATED_PITCH && size == VI_PREALLOCATED_SIZE) ||
           (width == 1280u && height == 720u && pitch == 5120u && size == 0x3c0000u);
}

static bool vi_queue_slot_supported(const ViBufferSlot *slot) {
    return slot && slot->used && slot->dequeued &&
           vi_preallocated_layout(slot->width, slot->height, slot->pitch, slot->size) &&
           slot->format == VI_PIXEL_FORMAT_RGBA8888 &&
           slot->kind == VI_PREALLOCATED_KIND &&
           slot->block_height_log2 == VI_PREALLOCATED_BLOCK_HEIGHT_LOG2;
}

static bool vi_queue_params_supported(const ViQueueInput *params, const ViBufferSlot *slot) {
    if (!params) return false;
    bool crop_disabled = !params->crop[0] && !params->crop[1] &&
                         !params->crop[2] && !params->crop[3];
    bool crop_full = params->crop[0] == 0 && params->crop[1] == 0 &&
                     params->crop[2] == (int32_t)slot->width &&
                     params->crop[3] == (int32_t)slot->height;
    // In handheld mode the game draws the panel's size into the corner of the
    // same buffer. The copying path always reads the whole buffer.
    bool crop_panel = landfall_direct_enabled() &&
                      params->crop[0] == 0 && params->crop[1] == 0 &&
                      params->crop[2] == (int32_t)LANDFALL_DISPLAY_WIDTH &&
                      params->crop[3] == (int32_t)LANDFALL_DISPLAY_HEIGHT;
    return (crop_disabled || crop_full || crop_panel) &&
           params->scaling_mode == 0 && params->transform == 0 &&
           params->sticky_transform == VI_QUEUE_STICKY_TRANSFORM &&
           params->swap_interval >= VI_QUEUE_SWAP_INTERVAL_MIN &&
           params->swap_interval <= VI_QUEUE_SWAP_INTERVAL_MAX;
}

static bool vi_binder_queue_buffer(uint32_t binder_id, uint32_t transaction_id,
                                   uint32_t flags, const uint8_t *input,
                                   size_t input_size, uint8_t *reply,
                                   size_t reply_size, uint32_t *out_slot,
                                   ViQueueInput *out_params, uint64_t *out_present) {
    if (transaction_id != 7 || flags || !input || !reply ||
        input_size != VI_QUEUE_PARCEL_SIZE ||
        reply_size < VI_QUEUE_REPLY_SIZE) return false;
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer || !layer->refs[1] || !layer->connected_api) {
        LOG("[landfall] binder queue state rejected id=%u\n", binder_id);
        return false;
    }
    uint32_t slot_index;
    ViQueueInput params;
    if (!vi_parcel_read_queue(input, input_size, &slot_index, &params)) {
        uint32_t flat[3];
        memcpy(flat, input + 96, sizeof flat);
        LOG("[landfall] binder queue parcel rejected id=%u flat=%u,%u,%u\n",
            binder_id, flat[0], flat[1], flat[2]);
        return false;
    }
    ViBufferSlot *slot = &layer->slots[slot_index];
    if (!vi_queue_slot_supported(slot) || slot->queued_order) {
        LOG("[landfall] binder queue slot rejected id=%u slot=%u used=%u dequeued=%u "
            "width=%u height=%u format=%u pitch=%u kind=%x block=%u size=%x\n",
            binder_id, slot_index, slot->used, slot->dequeued, slot->width, slot->height,
            slot->format, slot->pitch, slot->kind, slot->block_height_log2, slot->size);
        return false;
    }
    if (!vi_queue_params_supported(&params, slot)) {
        LOG("[landfall] binder queue params rejected id=%u crop=%d,%d,%d,%d scale=%u "
            "transform=%x sticky=%x swap=%u fences=%u\n", binder_id, params.crop[0],
            params.crop[1], params.crop[2], params.crop[3], params.scaling_mode,
            params.transform, params.sticky_transform, params.swap_interval,
            params.fence_count);
        return false;
    }
    if (!landfall_probe_nvmap_backed_range(slot->nvmap_id, slot->offset, slot->size, NULL)) {
        LOG("[landfall] binder queue range rejected id=%u slot=%u nvmap=%u offset=%x size=%x\n",
            binder_id, slot_index, slot->nvmap_id, slot->offset, slot->size);
        return false;
    }
    ViBufferSlot queued = *slot;
    queued.params = (struct LandfallDisplayParams){
        .crop = {params.crop[0], params.crop[1], params.crop[2], params.crop[3]},
        .scaling_mode = params.scaling_mode,
        .transform = params.transform,
        .sticky_transform = params.sticky_transform,
        .swap_interval = params.swap_interval,
    };
    memcpy(queued.fences, params.fences, sizeof queued.fences);
    queued.fence_count = params.fence_count;
#ifdef SW_LANDFALL_CLIENT
    if (landfall_direct_enabled()) {
        queued.release_fd = -1;
        queued.queued_order = ++vi_queue_order;
        *slot = queued;
        layer->pending++;
        if (!vi_direct_advance() || !vi_release_start()) return false;
        eventfd_write(vi_release_wake, 1);
    } else
#endif
    if (!vi_present_slot(&queued, slot_index, out_present, NULL)) return false;
    static const uint32_t parcel[VI_QUEUE_REPLY_SIZE / 4u] = {
        20, 16, 0, VI_QUEUE_REPLY_SIZE,
        VI_DISPLAY_WIDTH, VI_DISPLAY_HEIGHT, 0, 0, 0,
    };
    memcpy(reply, parcel, sizeof parcel);
    if (out_slot) *out_slot = slot_index;
    if (out_params) *out_params = params;
    return true;
}

static uint64_t vi_profile_clock(bool enabled) {
#ifdef __linux__
    struct timespec ts;
    if (enabled && clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
#else
    (void)enabled;
#endif
    return 0;
}

static void vi_notify_buffer(ViLayer *layer) {
#ifdef SW_LANDFALL_CLIENT
    if (landfall_direct_enabled()) {
        vi_update_buffer_event(layer);
        return;
    }
#endif
    if (layer->buffer_wait_event) {
        klock();
        kernel_signal(layer->buffer_wait_event);
        kunlock();
    }
}

static bool vi_binder_queue_commit(uint32_t binder_id, uint32_t slot_index,
                                   uint64_t reply_address, const uint8_t *reply,
                                   size_t reply_size) {
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer || slot_index >= VI_MAX_BUFFER_SLOTS || !reply ||
        reply_size != VI_QUEUE_REPLY_SIZE ||
        !vi_guest_write(reply_address, reply, reply_size)) return false;
    layer->slots[slot_index].dequeued = false;
    vi_notify_buffer(layer);
    return true;
}

static bool vi_binder_set_preallocated_buffer(uint32_t binder_id, uint32_t transaction_id,
                                              uint32_t flags, const uint8_t *input,
                                              size_t input_size, uint8_t *reply,
                                              size_t reply_size) {
    if (transaction_id != 14 || flags || !input || !reply ||
        input_size != VI_PREALLOCATED_PARCEL_SIZE ||
        reply_size < VI_PREALLOCATED_REPLY_SIZE) return false;
    ViLayer *layer = vi_binder_layer(binder_id);
    if (!layer || !layer->refs[1]) return false;
    const uint8_t *payload;
    if (!vi_parcel_read(input, input_size, VI_PREALLOCATED_ARGS_SIZE, &payload)) return false;
    uint32_t args[VI_PREALLOCATED_ARGS_SIZE / 4u];
    memcpy(args, payload, sizeof args);
    uint32_t slot_index = args[0];
    if (slot_index >= VI_MAX_BUFFER_SLOTS || layer->slots[slot_index].used ||
        args[1] != 1u || args[2] != VI_PREALLOCATED_GRAPHIC_SIZE || args[3]) return false;
    const uint32_t *graphic = args + 4;
    const uint32_t *native = graphic + 10;
    const uint32_t *plane = native + 13;
    uint32_t nvmap_id = native[1];
    if (!vi_preallocated_layout(plane[0], plane[1], plane[5], plane[14]) ||
        graphic[1] != plane[0] || graphic[2] != plane[1] || graphic[3] != plane[0] ||
        native[9] != plane[0] || native[10] != plane[14] ||
        plane[8] != VI_PREALLOCATED_KIND || plane[9] != VI_PREALLOCATED_BLOCK_HEIGHT_LOG2) {
        LOG("[landfall] binder preallocated layout rejected id=%u slot=%u graphic=%ux%u "
            "stride=%u native_stride=%u native_size=%x plane=%ux%u pitch=%u kind=%x block=%u size=%x\n",
            binder_id, slot_index, graphic[1], graphic[2], graphic[3], native[9], native[10],
            plane[0], plane[1], plane[5], plane[8], plane[9], plane[14]);
        return false;
    }
    if (graphic[0] != 0x47424652u || graphic[4] != VI_PIXEL_FORMAT_RGBA8888 ||
        graphic[5] != VI_PREALLOCATED_USAGE || graphic[6] != 42u || graphic[8] ||
        graphic[9] != 81u) return false;
    // graphic[7] is the marshalling refcount and is intentionally ignored.
    if (native[0] != UINT32_MAX || !nvmap_id || native[2] || native[3] != 0xdaffcaffu ||
        native[4] != 42u || native[5] || native[6] != VI_PREALLOCATED_USAGE ||
        native[7] != VI_PIXEL_FORMAT_RGBA8888 || native[8] != VI_PIXEL_FORMAT_RGBA8888 ||
        native[11] != 1u || native[12]) return false;
    if (plane[2] != 0x00532120u || plane[3] != 1u || plane[4] != 3u ||
        (plane[6] && plane[6] != nvmap_id) || plane[10] || plane[11] || plane[12] ||
        plane[13] != VI_PREALLOCATED_FLAGS_HIGH || plane[15]) return false;
    for (unsigned i = 16; i < 22; i++)
        if (plane[i]) return false;
    for (unsigned i = 22; i < 66; i++)
        if (plane[i]) return false;
    uint32_t offset = plane[7];
    uint32_t size = plane[14];
    if (!landfall_probe_nvmap_backed_range(nvmap_id, offset, size, NULL)) return false;
#ifdef SW_LANDFALL_CLIENT
    // A second slot aliasing an on-screen range would bypass its release fence.
    if (landfall_direct_enabled()) {
        for (unsigned i = 0; i < VI_MAX_LAYERS; i++) {
            for (unsigned j = 0; j < VI_MAX_BUFFER_SLOTS; j++) {
                ViBufferSlot *other = &vi_layers[i].slots[j];
                if (other->used && other->nvmap_id == nvmap_id &&
                    offset < (uint64_t)other->offset + other->size &&
                    other->offset < (uint64_t)offset + size) {
                    LOG("[landfall] direct slots overlap nvmap=%u offset=%x size=%x\n",
                        nvmap_id, offset, size);
                    return false;
                }
            }
        }
    }
#endif
    static const uint32_t empty_reply[4] = {0, 16, 0, 16};
    memcpy(reply, empty_reply, sizeof empty_reply);
    layer->slots[slot_index] = (ViBufferSlot){
        .used = true,
        .nvmap_id = nvmap_id,
        .offset = offset,
        .size = size,
        .pitch = plane[5],
        .width = plane[0],
        .height = plane[1],
        .format = graphic[4],
        .usage = graphic[5],
        .kind = plane[8],
        .block_height_log2 = plane[9],
    };
    memcpy(layer->slots[slot_index].flattened, graphic,
           sizeof layer->slots[slot_index].flattened);
    vi_notify_buffer(layer);
    return true;
}

static bool vi_get_display_vsync_event(uint64_t display_id, uint32_t *out_handle) {
    if (!out_handle || !vi_display_open || display_id != vi_display_id) return false;
    if (!vi_display_vsync_event) {
        vi_display_vsync_event = kernel_create_event_pair(&vi_display_vsync_writable,
                                                           &vi_display_vsync_readable);
        if (!vi_display_vsync_event) return false;
    }
    if (!vi_display_vsync_readable) {
        vi_display_vsync_writable = kernel_new_handle(vi_display_vsync_event);
        vi_display_vsync_readable = kernel_new_handle(vi_display_vsync_event);
    }
    if (!vi_display_vsync_started) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, vi_display_vsync_thread, vi_display_vsync_event))
            return false;
        vi_display_vsync_started = true;
        LOG("[landfall] display vsync timer started\n");
    }
    *out_handle = vi_display_vsync_readable;
    return true;
}

static void vi_application_display(Service *s, IpcReq *req, IpcResp *resp);
static void vi_system_display(Service *s, IpcReq *req, IpcResp *resp);
static void vi_manager_display(Service *s, IpcReq *req, IpcResp *resp);
static void vi_binder_driver(Service *s, IpcReq *req, IpcResp *resp);

static void vi_stub(Service *s, IpcReq *req, IpcResp *resp) {
    LOG("[ipc] STUB %s cmd %u (in %u bytes) -> ok\n", s->name, req->cmd, req->data_size);
    resp->result = 0;
    resp_size(resp, 0x40);
}

static void vi_application_display(Service *s, IpcReq *req, IpcResp *resp) {
    if (landfall_graphics_active()) {
        if (req->cmd == 5202 && req->data_size == 8 && !req->nx && !req->na &&
            !req->nb && !req->nc && !req->ncopy && !req->nmove) {
            uint64_t display_id = IN(uint64_t, 0);
            uint32_t handle = 0;
            if (vi_get_display_vsync_event(display_id, &handle)) {
                resp->copy_handles[resp->ncopy++] = handle;
                LOG("[landfall] display vsync display=%llu handle=%x\n",
                    (unsigned long long)display_id, handle);
                return;
            }
        }
        if (req->cmd == 1010 && req->data_size == 0x40) {
            static const char default_name[0x40] = "Default";
            if (!memcmp(req->data, default_name, sizeof default_name)) {
                // Eden src/core/hle/service/vi/container.cpp assigns display id 0
                // to the first display, "Default".
                vi_display_id = 0;
                vi_display_open = true;
                memcpy(resp->data, &vi_display_id, sizeof vi_display_id);
                resp_size(resp, sizeof vi_display_id);
                return;
            }
        }
        if (req->cmd == 100 && req->data_size == 0) {
            ipc_return_object(resp, service_new("IHOSBinderDriver", vi_binder_driver, NULL));
            return;
        }
        if (req->cmd == 101 && req->data_size == 0) {
            ipc_return_object(resp, service_new("ISystemDisplayService", vi_system_display, NULL));
            return;
        }
        if (req->cmd == 102 && req->data_size == 0) {
            ipc_return_object(resp, service_new("IManagerDisplayService", vi_manager_display, NULL));
            return;
        }
        if (req->cmd == 2020 && req->data_size == 0x50 && req->nb == 1 &&
            req->b[0].size == 0x100 && req->b[0].addr) {
            static const uint8_t default_name[0x40] = "Default";
            uint64_t layer_id, owner_aruid;
            memcpy(&layer_id, req->data + 0x40, sizeof layer_id);
            memcpy(&owner_aruid, req->data + 0x48, sizeof owner_aruid);
            uint32_t binder_id = 0;
            if (vi_display_open && !memcmp(req->data, default_name, sizeof default_name) &&
                vi_open_layer(layer_id, owner_aruid, vi_display_id, &binder_id)) {
                // Eden vi_types.h NativeWindow and libnx display/parcel.h.
                uint32_t parcel[15] = {40, 16, 4, 56, 2, 1, binder_id};
                memcpy(parcel + 10, "dispdrv", 8);
                memcpy((void *)(uintptr_t)req->b[0].addr, parcel, sizeof parcel);
                OUT(uint64_t, 0) = sizeof parcel;
                resp_size(resp, sizeof(uint64_t));
                LOG("[landfall] opened VI layer=%llu binder=%u\n", (unsigned long long)layer_id,
                    binder_id);
                return;
            }
        }
        if (req->cmd == 3 && req->data_size >= 12) {
            uint32_t binder_id = IN(uint32_t, 0);
            uint32_t transaction_id = IN(uint32_t, 4);
            uint32_t flags = IN(uint32_t, 8);
            LOG("[landfall] binder transact rejected id=%u transaction=%u flags=%u "
                "data=%u x=%d:%llx/%llu a=%d:%llx/%llu b=%d:%llx/%llu c=%d:%llx/%llu "
                "copy=%d move=%d\n", binder_id, transaction_id, flags, req->data_size,
                req->nx, (unsigned long long)req->x[0].addr,
                (unsigned long long)req->x[0].size, req->na,
                (unsigned long long)req->a[0].addr, (unsigned long long)req->a[0].size,
                req->nb, (unsigned long long)req->b[0].addr,
                (unsigned long long)req->b[0].size, req->nc,
                (unsigned long long)req->c[0].addr, (unsigned long long)req->c[0].size,
                req->ncopy, req->nmove);
        }
        LOG("[landfall] refused %s command %u\n", s->name, req->cmd);
        landfall_stop("refused VI command");
    }
    vi_stub(s, req, resp);
}

static void vi_system_display(Service *s, IpcReq *req, IpcResp *resp) {
    if (landfall_graphics_active()) {
        LOG("[landfall] refused %s command %u\n", s->name, req->cmd);
        landfall_stop("refused VI system display command");
    }
    vi_stub(s, req, resp);
}

static void vi_manager_display(Service *s, IpcReq *req, IpcResp *resp) {
    if (landfall_graphics_active()) {
        LOG("[landfall] refused %s command %u\n", s->name, req->cmd);
        landfall_stop("refused VI manager display command");
    }
    vi_stub(s, req, resp);
}

static bool vi_binder_dispatch(Service *s, IpcReq *req, IpcResp *resp) {
    if (landfall_graphics_active()) {
        if (req->cmd == 2 && req->data_size == 8 && !req->nx && !req->na &&
            !req->nb && !req->nc && !req->ncopy && !req->nmove) {
            uint32_t binder_id = IN(uint32_t, 0);
            uint32_t type = IN(uint32_t, 4);
            uint32_t handle = 0;
            if (vi_binder_get_native_handle(binder_id, type, &handle)) {
                resp->copy_handles[resp->ncopy++] = handle;
                LOG("[landfall] binder native handle id=%u type=%u handle=%x\n",
                    binder_id, type, handle);
                return true;
            }
        }
        if (req->cmd == 1 && req->data_size == 12 && !req->nx && !req->na &&
            !req->nb && !req->nc) {
            uint32_t binder_id = IN(uint32_t, 0);
            int32_t addval = IN(int32_t, 4);
            uint32_t type = IN(uint32_t, 8);
            if (vi_binder_adjust_refcount(binder_id, addval, type)) {
                ViLayer *layer = vi_binder_layer(binder_id);
                LOG("[landfall] binder refcount id=%u add=%d type=%u refs=%u/%u\n",
                    binder_id, addval, type, layer->refs[0], layer->refs[1]);
                return true;
            }
        }
        if (req->cmd == 3 && req->data_size == 16 && req->nx == 1 && req->na == 1 &&
            req->nb == 1 && req->nc == 1 && !req->ncopy && !req->nmove &&
            req->x[0].addr && !req->a[0].addr && !req->a[0].size &&
            !req->b[0].addr && !req->b[0].size && req->c[0].addr) {
            uint32_t binder_id = IN(uint32_t, 0);
            uint32_t transaction_id = IN(uint32_t, 4);
            uint32_t flags = IN(uint32_t, 8);
            if (binder_id && transaction_id == 10 &&
                req->x[0].size == VI_CONNECT_PARCEL_SIZE &&
                req->c[0].size >= VI_CONNECT_REPLY_SIZE) {
                uint8_t input[VI_CONNECT_PARCEL_SIZE], reply[VI_CONNECT_REPLY_SIZE];
                if (!flags && vi_guest_read(req->x[0].addr, input, sizeof input) &&
                    vi_binder_connect(binder_id, transaction_id, flags, input, sizeof input,
                                      reply, sizeof reply) &&
                    vi_guest_write(req->c[0].addr, reply, sizeof reply)) {
                    ViLayer *layer = vi_binder_layer(binder_id);
                    LOG("[landfall] binder connect id=%u api=%u controlled=%u width=%u height=%u\n",
                        binder_id, layer->connected_api, layer->producer_controlled_by_app,
                        VI_DISPLAY_WIDTH, VI_DISPLAY_HEIGHT);
                    return true;
                }
            }
#ifdef SW_LANDFALL_CLIENT
            if (binder_id && transaction_id == 11 && landfall_direct_enabled() &&
                req->x[0].size == VI_DISCONNECT_PARCEL_SIZE &&
                req->c[0].size >= VI_DISCONNECT_REPLY_SIZE) {
                uint8_t input[VI_DISCONNECT_PARCEL_SIZE], reply[VI_DISCONNECT_REPLY_SIZE];
                if (!flags && vi_guest_read(req->x[0].addr, input, sizeof input) &&
                    vi_binder_disconnect(binder_id, input, sizeof input, reply) &&
                    vi_guest_write(req->c[0].addr, reply, sizeof reply)) {
                    LOG("[landfall] binder disconnect id=%u\n", binder_id);
                    return true;
                }
            }
#endif
            if (binder_id && transaction_id == 9 &&
                req->x[0].size == VI_QUERY_PARCEL_SIZE &&
                req->c[0].size >= VI_QUERY_REPLY_SIZE) {
                uint8_t input[VI_QUERY_PARCEL_SIZE], reply[VI_QUERY_REPLY_SIZE];
                uint32_t what = 0, value = 0;
                if (!flags && vi_guest_read(req->x[0].addr, input, sizeof input) &&
                    vi_binder_query(binder_id, transaction_id, flags, input, sizeof input,
                                    reply, sizeof reply, &what, &value) &&
                    vi_guest_write(req->c[0].addr, reply, sizeof reply)) {
                    LOG("[landfall] binder query id=%u what=%u value=%u\n",
                        binder_id, what, value);
                    return true;
                }
            }
            if (binder_id && transaction_id == 3 &&
                req->x[0].size == VI_DEQUEUE_PARCEL_SIZE &&
                req->c[0].size >= VI_DEQUEUE_REPLY_SIZE) {
                uint8_t input[VI_DEQUEUE_PARCEL_SIZE], reply[VI_DEQUEUE_REPLY_SIZE];
                uint32_t slot_index = 0;
                if (!flags && vi_guest_read(req->x[0].addr, input, sizeof input) &&
                    vi_binder_dequeue_buffer(binder_id, transaction_id, flags, input,
                                             sizeof input, reply, sizeof reply,
                                             &slot_index) &&
                    vi_guest_write(req->c[0].addr, reply, sizeof reply)) {
                    if (slot_index == UINT32_MAX) return true; // WOULD_BLOCK
                    ViLayer *layer = vi_binder_layer(binder_id);
                    const ViBufferSlot *slot = &layer->slots[slot_index];
                    if (landfall_log_frames()) LOG("[landfall] binder dequeue id=%u slot=%u width=%u height=%u "
                        "format=%u usage=0x%x\n", binder_id, slot_index, slot->width,
                        slot->height, slot->format, slot->usage);
                    return true;
                }
            }
            if (binder_id && transaction_id == 1 &&
                req->x[0].size == VI_REQUEST_BUFFER_PARCEL_SIZE &&
                req->c[0].size >= VI_REQUEST_BUFFER_REPLY_SIZE) {
                uint8_t input[VI_REQUEST_BUFFER_PARCEL_SIZE];
                uint8_t reply[VI_REQUEST_BUFFER_REPLY_SIZE];
                uint32_t slot_index = 0;
                if (!flags && vi_guest_read(req->x[0].addr, input, sizeof input) &&
                    vi_binder_request_buffer(binder_id, transaction_id, flags, input,
                                             sizeof input, reply, sizeof reply,
                                             &slot_index) &&
                    vi_guest_write(req->c[0].addr, reply, sizeof reply)) {
                    ViLayer *layer = vi_binder_layer(binder_id);
                    const ViBufferSlot *slot = &layer->slots[slot_index];
                    LOG("[landfall] binder request id=%u slot=%u nvmap=%u offset=%x "
                        "size=%x\n", binder_id, slot_index, slot->nvmap_id, slot->offset,
                        slot->size);
                    return true;
                }
            }
            if (binder_id && transaction_id == 7 &&
                req->x[0].size == VI_QUEUE_PARCEL_SIZE &&
                req->c[0].size >= VI_QUEUE_REPLY_SIZE) {
                uint8_t input[VI_QUEUE_PARCEL_SIZE], reply[VI_QUEUE_REPLY_SIZE];
                uint32_t slot_index = 0;
                ViQueueInput params;
                uint64_t present = 0;
                const char *profile = getenv("LANDFALL_PIPELINE_PROFILE");
                uint64_t queue_start = vi_profile_clock(profile && !strcmp(profile, "1"));
                if (!flags && vi_guest_read(req->x[0].addr, input, sizeof input) &&
                    vi_binder_queue_buffer(binder_id, transaction_id, flags, input,
                                           sizeof input, reply, sizeof reply, &slot_index,
                                           &params, &present) &&
                    vi_binder_queue_commit(binder_id, slot_index, req->c[0].addr,
                                           reply, sizeof reply)) {
                    ViLayer *layer = vi_binder_layer(binder_id);
                    const ViBufferSlot *slot = &layer->slots[slot_index];
                    if (present) {
                        // One record ties the accepted transaction to the completed host present.
                        LOG("[landfall] pipeline queue present=%llu start=%llu end=%llu "
                            "slot=%u fences=%u f0=%u:%u f1=%u:%u f2=%u:%u f3=%u:%u\n",
                            (unsigned long long)present, (unsigned long long)queue_start,
                            (unsigned long long)vi_profile_clock(true), slot_index, params.fence_count,
                            params.fences[0][0], params.fences[0][1], params.fences[1][0], params.fences[1][1],
                            params.fences[2][0], params.fences[2][1], params.fences[3][0], params.fences[3][1]);
                    }
                    if (!landfall_log_frames()) return true;
                    LOG("[landfall] binder queue id=%u slot=%u nvmap=%u offset=%x size=%x "
                        "crop=%d,%d,%d,%d scale=%u transform=%x sticky=%x swap=%u fences=%u "
                        "timestamp=%u:%u auto_timestamp=%u async=%u\n", binder_id,
                        slot_index, slot->nvmap_id, slot->offset, slot->size,
                        params.crop[0], params.crop[1], params.crop[2], params.crop[3],
                        params.scaling_mode, params.transform, params.sticky_transform,
                        params.swap_interval, params.fence_count, params.timestamp[0],
                        params.timestamp[1], params.auto_timestamp, params.async);
                    for (uint32_t i = 0; i < params.fence_count; i++)
                        LOG("[landfall] binder queue fence id=%u threshold=%u\n",
                            params.fences[i][0], params.fences[i][1]);
                    return true;
                }
            }
            if (binder_id && transaction_id == 14 &&
                req->x[0].size == VI_PREALLOCATED_PARCEL_SIZE &&
                req->c[0].size >= VI_PREALLOCATED_REPLY_SIZE) {
                uint8_t input[VI_PREALLOCATED_PARCEL_SIZE];
                uint8_t reply[VI_PREALLOCATED_REPLY_SIZE];
                if (!flags && vi_guest_read(req->x[0].addr, input, sizeof input) &&
                    vi_binder_set_preallocated_buffer(binder_id, transaction_id, flags,
                                                      input, sizeof input,
                                                      reply, sizeof reply) &&
                    vi_guest_write(req->c[0].addr, reply, sizeof reply)) {
                    uint32_t slot_index;
                    memcpy(&slot_index, input + VI_PREALLOCATED_ARGS_OFFSET, sizeof slot_index);
                    ViLayer *layer = vi_binder_layer(binder_id);
                    const ViBufferSlot *slot = &layer->slots[slot_index];
                    LOG("[landfall] binder preallocated id=%u slot=%u nvmap=%u offset=%x "
                        "size=%x pitch=%u width=%u height=%u\n", binder_id, slot_index,
                        slot->nvmap_id, slot->offset, slot->size, slot->pitch,
                        slot->width, slot->height);
                    return true;
                }
            }
        }
        return false;
    }
    vi_stub(s, req, resp);
    return true;
}

static void vi_binder_driver(Service *s, IpcReq *req, IpcResp *resp) {
    bool ok;
#ifdef SW_LANDFALL_CLIENT
    if (landfall_direct_enabled()) {
        const char *timing = getenv("LANDFALL_PRESENT_TIMING");
        uint64_t start = vi_profile_clock(timing && !strcmp(timing, "1") &&
                                           req->cmd == 3 && req->data_size == 16 &&
                                           IN(uint32_t, 4) == 7);
        vi_buffer_acquire();
        ok = !vi_direct_stopped && vi_binder_dispatch(s, req, resp);
        if (ok && start) vi_record_queue(start);
        if (!ok) vi_direct_stopped = true;
        vi_buffer_release();
        if (!ok && g_rt_unwind && !landfall_exit_status()) {
            rt_unwind_point();
            return;
        }
    } else
#endif
    {
        ok = vi_binder_dispatch(s, req, resp);
    }
    if (!ok) {
        LOG("[landfall] refused %s command %u\n", s->name, req->cmd);
        landfall_stop("refused VI binder command");
    }
}

static void vi_root_get_display(Service *s, IpcReq *req, IpcResp *resp) {
    if (!landfall_graphics_active()) {
        vi_stub(s, req, resp);
        return;
    }
    if (req->data_size != sizeof(uint32_t) || IN(uint32_t, 0) > 1) {
        LOG("[landfall] refused %s GetDisplayService size=%u policy=%u\n", s->name,
            req->data_size, req->data_size >= sizeof(uint32_t) ? IN(uint32_t, 0) : 0);
        landfall_stop("refused VI GetDisplayService");
    }
    ipc_return_object(resp, service_new("IApplicationDisplayService", vi_application_display, NULL));
}

SERVICE("vi:m", vi_manager) {
    if (landfall_graphics_active() && req->cmd != 2) {
        LOG("[landfall] refused vi:m command %u\n", req->cmd);
        landfall_stop("refused vi:m command");
    }
    if (req->cmd == 2) vi_root_get_display(s, req, resp);
    else vi_stub(s, req, resp);
}
SERVICE("vi:s", vi_system_root) {
    if (landfall_graphics_active() && req->cmd != 1) {
        LOG("[landfall] refused vi:s command %u\n", req->cmd);
        landfall_stop("refused vi:s command");
    }
    if (req->cmd == 1) vi_root_get_display(s, req, resp);
    else vi_stub(s, req, resp);
}
SERVICE("vi:u", vi_application_root) {
    if (landfall_graphics_active() && req->cmd != 0) {
        LOG("[landfall] refused vi:u command %u\n", req->cmd);
        landfall_stop("refused vi:u command");
    }
    if (req->cmd == 0) vi_root_get_display(s, req, resp);
    else vi_stub(s, req, resp);
}
