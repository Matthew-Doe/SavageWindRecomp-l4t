// Direct VI tests, included by test_landfall.c. eventfd supplies a real,
// pollable release fence without opening a GPU or display device.
#include <sys/eventfd.h>

static struct lf_direct_display {
    int fd[3], newest;
    unsigned count, opens, flips, releases, closes;
    bool native, fail_flip, fail_close, vertical;
    void (*in_flip)(void);
    struct { unsigned slot, interval; uint64_t at; } log[64];  // the last flips
} fake_dc;
static uint32_t direct_interval;  // of the next QueueBuffer
static int32_t direct_crop[2];    // likewise, and what the display must be given
static KEvent direct_event;
static Service direct_service;
static uint32_t direct_binder;
static _Atomic bool direct_waiting;

struct lf_direct_display *lf_direct_open(lf_client *client, lf_session session,
                                         int invert_h, int invert_v) {
    assert(client == test_lf_client && session == test_lf_session);
    assert(invert_h == !fake_dc.vertical && invert_v == fake_dc.vertical);
    assert(++fake_dc.opens == fake_dc.closes + 1);
    return &fake_dc;
}

int lf_nvmap_present_direct(struct lf_direct_display *d, uint32_t handle,
                            uint32_t offset, uint32_t size, const struct lf_display_layout *layout,
                            const struct lf_display_params *params,
                            const uint32_t (*fences)[2], unsigned fence_count) {
    assert(d == &fake_dc && d->opens == d->closes + 1);
    assert(handle == test_nvmap_handle && size == (d->native ? LF_NATIVE_SIZE : LF_SOURCE_SIZE));
    assert(lf_frame_validate_scanout(layout, params, size));
    assert(params->crop[2] == direct_crop[0] && params->crop[3] == direct_crop[1]);
    assert(layout->width == (d->native ? 1280 : 1920));
    assert(layout->height == (d->native ? 720 : 1080));
    assert(vi_buffer_held && params->swap_interval >= 1 && params->swap_interval <= 4);
    assert(fence_count == 2 && fences[0][0] == 12 && fences[0][1] == 14245 &&
           fences[1][0] == 12 && fences[1][1] == 14246);
    unsigned i = offset / size;
    assert(!(offset % size) && i < d->count && d->fd[i] == -1);
    d->log[d->flips % 64].slot = i;
    d->log[d->flips % 64].interval = params->swap_interval;
    d->log[d->flips++ % 64].at = vi_profile_clock(true);
    if (d->in_flip) d->in_flip();
    if (d->fail_flip) {
        errno = EIO;
        return -1;
    }
    d->newest = (int)i;
    d->fd[i] = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(d->fd[i] >= 0);
    return d->fd[i];
}

int lf_direct_wait(struct lf_direct_display *d, int fd, int timeout_ms) {
    assert(d == &fake_dc && d->opens == d->closes + 1 && timeout_ms == 0);
    for (unsigned i = 0; i < d->count; i++) {
        if (d->fd[i] != fd) continue;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int rc = poll(&p, 1, 0);
        assert(rc >= 0);
        if (!rc) return 0;
        if (d->newest == (int)i || p.revents != POLLIN) {
            errno = EPROTO;
            return -1;
        }
        assert(!close(fd));
        d->fd[i] = -1;
        d->releases++;
        return 1;
    }
    abort();
}

int lf_direct_close(struct lf_direct_display *d) {
    assert(d == &fake_dc && ++d->closes == d->opens && !test_lf_disconnect_calls);
    for (unsigned i = 0; i < d->count; i++) {
        if (d->fd[i] >= 0) assert(!close(d->fd[i]));
        d->fd[i] = -1;
    }
    fprintf(stderr, "fake display closed\n");
    return d->fail_close ? -1 : 0;
}

void kernel_guest_host_wait_begin(void) {
    assert(test_display_core_released);
    atomic_store(&direct_waiting, true);
}
void kernel_guest_host_wait_end(void) {
    assert(test_display_core_released);
}

static void direct_transaction(unsigned transaction, void *parcel, size_t bytes,
                               void *reply, size_t capacity) {
    uint32_t command[] = {direct_binder, transaction, 0, 0};
    IpcReq req = {
        .type = 6, .cmd = 3, .data = (const uint8_t *)command, .data_size = sizeof command,
        .nx = 1, .na = 1, .nb = 1, .nc = 1,
        .x = {{(uintptr_t)parcel, bytes}}, .c = {{(uintptr_t)reply, capacity}},
    };
    IpcResp resp = {0};
    memset(reply, 0xcc, capacity);
    vi_binder_driver(&direct_service, &req, &resp);
    assert(!resp.result && !resp.data_size && !resp.ncopy && !resp.nmove);
}

static void direct_set_buffers(void) {
    uint32_t size = fake_dc.native ? LF_NATIVE_SIZE : LF_SOURCE_SIZE;
    test_nvmap_size = size * fake_dc.count;
    for (unsigned i = 0; i < fake_dc.count; i++) {
        uint8_t parcel[VI_PREALLOCATED_PARCEL_SIZE], reply[VI_PREALLOCATED_REPLY_SIZE];
        fill_vi_preallocated_parcel(parcel, i, test_nvmap_handle, size * i);
        if (fake_dc.native) {
            uint32_t words[sizeof parcel / 4];
            memcpy(words, parcel, sizeof words);
            words[29] = words[31] = words[47] = words[51] = 1280;
            words[30] = words[52] = 720;
            words[56] = 5120;
            words[48] = words[65] = size;
            memcpy(parcel, words, sizeof words);
        }
        direct_transaction(14, parcel, sizeof parcel, reply, sizeof reply);
    }
}

static void direct_setup(unsigned count, bool native) {
    reset_probe_globals();
    landfall_device_probe = true;
    assert(!direct_display && landfall_direct_enabled());
    direct_interval = 1;
    fake_dc = (struct lf_direct_display){.count = count, .native = native, .fd = {-1,-1,-1}};
    atomic_store(&direct_waiting, false);
    test_presenter_pump_calls = test_presenter_shutdown_calls = 0;
    ProbeSession *state = calloc(1, sizeof *state);
    assert(state);
    setup_queue_service(&direct_binder, &direct_event, state, &direct_service);
    probe_session_init(state);
    direct_service.name = "IHOSBinderDriver";
    vi_layers[0].slots[0] = (ViBufferSlot){0};
    direct_set_buffers();
    landfall_probe_present_pump();
    assert(direct_event.signaled && !fake_dc.opens && !test_presenter_pump_calls);
}

static uint64_t direct_now(void) {
    struct timespec ts;
    assert(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return (uint64_t)ts.tv_sec * 1000000000u + ts.tv_nsec;
}

static bool direct_signaled(void) {
    klock();
    bool signaled = direct_event.signaled;
    kunlock();
    return signaled;
}

// Spin for up to two seconds.
#define DIRECT_AWAIT(condition) do {                    \
    uint64_t limit = direct_now() + 2000000000ull;      \
    while (!(condition)) {                              \
        assert(direct_now() < limit);                   \
        sched_yield();                                  \
    }                                                   \
} while (0)

// The frame in this slot has been replaced on the screen.
static void direct_fire(unsigned slot) {
    vi_buffer_acquire();
    assert(fake_dc.fd[slot] >= 0 && !eventfd_write(fake_dc.fd[slot], 1));
    vi_buffer_release();
}

static unsigned direct_flips(void) {
    vi_buffer_acquire();
    unsigned flips = fake_dc.flips;
    vi_buffer_release();
    return flips;
}

static void direct_teardown(void) {
    landfall_shutdown();
    landfall_probe_present_shutdown();
    assert(fake_dc.opens && fake_dc.closes == fake_dc.opens && !direct_display);
    assert(test_lf_disconnect_calls == 1 && test_lf_destroy_calls == 1);
    assert(!test_present_calls && !test_display_fences_calls && !test_presenter_submit_calls);
    assert(!test_presenter_pump_calls && !test_presenter_shutdown_calls);
    vi_reset();
    reset_probe_globals();
    landfall_device_probe = false;
}

static void direct_dequeue(bool async, uint32_t expected) {
    uint8_t parcel[VI_DEQUEUE_PARCEL_SIZE];
    uint32_t reply[19], want[19] = {56, 16, 0, 72, expected, 1, 36, 0, [18] = 0xcccccccc};
    if (expected == UINT32_MAX) want[17] = (uint32_t)-11;
    fill_vi_dequeue_parcel(parcel, async, fake_dc.native ? 1280 : 1920,
                           fake_dc.native ? 720 : 1080, 0, 0x300);
    direct_transaction(3, parcel, sizeof parcel, reply, sizeof reply);
    assert(!memcmp(reply, want, sizeof reply));
}

static void direct_queue(unsigned slot) {
    uint8_t parcel[VI_QUEUE_PARCEL_SIZE];
    ViQueueInput params = valid_vi_queue_input();
    params.swap_interval = direct_interval;
    params.crop[2] = direct_crop[0];
    params.crop[3] = direct_crop[1];
    params.fence_count = 2;
    params.fences[1][0] = 12;
    params.fences[1][1] = 14246;
    fill_vi_queue_parcel(parcel, slot, &params);
    uint32_t reply[10], want[] = {20, 16, 0, 36, 1280, 720, 0, 0, 0, 0xcccccccc};
    direct_transaction(7, parcel, sizeof parcel, reply, sizeof reply);
    assert(!memcmp(reply, want, sizeof reply));
    vi_buffer_acquire();
    if (!vi_direct_stopped) {
        assert(vi_layers[0].slots[slot].release_fd == fake_dc.fd[slot]);
        assert(vi_layers[0].slots[slot].queued_order && !vi_layers[0].slots[slot].dequeued);
    }
    vi_buffer_release();
}

static void direct_fill(void) {
    for (unsigned i = 0; i < fake_dc.count; i++) {
        assert(direct_signaled());
        direct_dequeue(true, i);
        direct_queue(i);
    }
    assert(!direct_signaled());
}

static void *direct_blocking_dequeue(void *unused) {
    (void)unused;
    direct_dequeue(false, 1);
    return NULL;
}

static void *direct_interrupted_dequeue(void *unused) {
    (void)unused;
    uint8_t parcel[VI_DEQUEUE_PARCEL_SIZE], reply[VI_DEQUEUE_REPLY_SIZE];
    fill_vi_dequeue_parcel(parcel, 0, 1280, 720, 0, 0x300);
    direct_transaction(3, parcel, sizeof parcel, reply, sizeof reply);
    // The test unwind stub returns. No slot should have been written.
    for (unsigned i = 0; i < sizeof reply; i++) assert(reply[i] == 0xcc);
    return NULL;
}

static void child_direct_timeout(void) {
    direct_setup(2, true);
    direct_fill();
    direct_dequeue(false, UINT32_MAX);
}

static void child_direct_flip_failure(void) {
    direct_setup(2, false);
    direct_dequeue(true, 0);
    direct_queue(0);
    direct_dequeue(true, 1);
    fake_dc.fail_flip = true;
    direct_queue(1);
}

static void child_direct_capture(void) {
    assert(!setenv("LANDFALL_CAPTURE_EVERY", "5", 1));
    direct_setup(2, false);
    direct_dequeue(true, 0);
    direct_queue(0);
}

static void child_direct_alias(void) {
    direct_setup(2, false);
    direct_fill();
    uint8_t parcel[VI_PREALLOCATED_PARCEL_SIZE], reply[VI_PREALLOCATED_REPLY_SIZE];
    fill_vi_preallocated_parcel(parcel, 2, 7, 0x10000);
    direct_transaction(14, parcel, sizeof parcel, reply, sizeof reply);
}

static void check_direct_timing(void) {
    int logs = memfd_create("direct timing", MFD_CLOEXEC);
    int saved = dup(STDERR_FILENO);
    assert(logs >= 0 && saved >= 0 && dup2(logs, STDERR_FILENO) >= 0);
    assert(!setenv("LANDFALL_PRESENT_TIMING", "1", 1));
    direct_setup(2, true);
    for (unsigned frame = 0; frame < 300; frame++) {
        unsigned slot = frame % 2;
        if (frame >= 2) direct_fire(slot);
        direct_dequeue(true, slot);
        direct_queue(slot);
        assert(vi_timing.frames == (frame + 1) % 300);
    }
    direct_teardown();
    assert(!unsetenv("LANDFALL_PRESENT_TIMING"));
    assert(dup2(saved, STDERR_FILENO) >= 0 && !close(saved));
    off_t length = lseek(logs, 0, SEEK_END);
    assert(length > 0);
    char *log = calloc(1, length + 1);
    assert(log && pread(logs, log, length, 0) == length);
    assert(strstr(log, "direct frames=300 queued_fps=") && strstr(log, "QueueBuffer_ms avg=") &&
           strstr(log, "DequeueBuffer_wait_ms avg=") && strstr(log, "worst="));
    assert(strstr(log, "FlushDataCache calls=") && strstr(log, "frames_with_flush=0/300"));
    free(log);
    assert(!close(logs));
}

static int direct_compare_ns(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

// Real time and the real thread. Medians, so a busy host cannot fail this.
static void check_direct_latency(void) {
    enum { ROUNDS = 41 };
    uint64_t event_ns[ROUNDS], flip_ns[ROUNDS];
    direct_setup(2, true);
    direct_fill();
    for (unsigned n = 0; n < ROUNDS; n++) {
        usleep(1000);  // Let the thread go to sleep.
        uint64_t start = direct_now();
        direct_fire(n % 2);
        DIRECT_AWAIT(direct_signaled());
        event_ns[n] = direct_now() - start;
        direct_dequeue(true, n % 2);
        direct_queue(n % 2);
    }
    direct_teardown();

    direct_setup(2, true);
    direct_interval = 2;
    direct_dequeue(true, 0);
    direct_queue(0);
    direct_dequeue(true, 1);
    direct_queue(1);
    for (unsigned n = 0; n < ROUNDS; n++) {
        DIRECT_AWAIT(direct_flips() == n + 2);
        uint64_t start = direct_now();
        direct_fire(n % 2);
        DIRECT_AWAIT(direct_signaled());
        direct_dequeue(true, n % 2);
        direct_queue(n % 2);
        DIRECT_AWAIT(direct_flips() == n + 3);
        uint64_t due = start + vi_refresh_ns + vi_flip_margin_ns, at = fake_dc.log[(n + 2) % 64].at;
        assert(at >= due);
        flip_ns[n] = at - due;
    }
    direct_teardown();
    qsort(event_ns, ROUNDS, sizeof *event_ns, direct_compare_ns);
    qsort(flip_ns, ROUNDS, sizeof *flip_ns, direct_compare_ns);
    printf("direct latency median: event %.3f ms, paced flip %.3f ms\n",
           event_ns[ROUNDS / 2] / 1e6, flip_ns[ROUNDS / 2] / 1e6);
    assert(event_ns[ROUNDS / 2] < 1000000 && flip_ns[ROUNDS / 2] < 1000000);
}

static void *direct_no_thread(void *unused) { return unused; }

typedef struct {
    unsigned buffers;
    uint32_t interval[2];  // before and from frame 20
    unsigned draw_us, gpu_us, late_us;  // late_us: extra drawing time for frame 10
    unsigned refresh_ns;
} DirectGame;

enum { DIRECT_FRAMES = 60 };

// A game, GPU and panel on a fake clock. Returns the refresh at which each
// frame appears. The game draws after an async dequeue and queues at once, the
// GPU then takes gpu_us, and the panel shows one ready flip per refresh and
// reports it 300 us later. The release thread is stepped by hand.
static void direct_play(DirectGame game, unsigned latched[DIRECT_FRAMES]) {
    enum { STEP_NS = 100000 };
    uint64_t now = 5000000000ull, next_refresh = now + 7000000, gpu_free = 0;
    uint64_t gpu_done[DIRECT_FRAMES] = {0}, queue_at = 0, report_at = 0;
    unsigned refresh = 0, queued = 0, shown = 0;
    int slot = -1;
    atomic_store(&test_clock_ns, now);
    direct_setup(game.buffers, true);
    vi_release_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    assert(vi_release_wake >= 0);
    assert(!pthread_create(&vi_release_worker, NULL, direct_no_thread, NULL));
    vi_release_started = true;
    while (shown < DIRECT_FRAMES) {
        atomic_store(&test_clock_ns, now += STEP_NS);
        assert(refresh < 1000);
        if (now >= next_refresh) {
            next_refresh += game.refresh_ns;
            refresh++;
            if (shown < fake_dc.flips && gpu_done[shown] <= now) {
                latched[shown++] = refresh;
                if (shown > 1) report_at = now + 300000;
            }
        }
        if (report_at && now >= report_at) {
            direct_fire(fake_dc.log[(shown - 2) % 64].slot);
            report_at = 0;
        }
        vi_buffer_acquire();
        assert(vi_direct_advance());
        vi_buffer_release();
        if (queued == DIRECT_FRAMES) continue;
        if (slot < 0 && direct_signaled()) {
            slot = queued % game.buffers;
            direct_dequeue(true, slot);
            queue_at = now + (game.draw_us + (queued == 10 ? game.late_us : 0)) * 1000ull;
        }
        if (slot >= 0 && now >= queue_at) {
            direct_interval = game.interval[queued >= 20];
            gpu_done[queued] = gpu_free = (gpu_free > now ? gpu_free : now) + game.gpu_us * 1000ull;
            direct_queue(slot);
            queued++;
            slot = -1;
        }
    }
    assert(fake_dc.flips == DIRECT_FRAMES);
    for (unsigned i = 0; i < DIRECT_FRAMES; i++)
        assert(fake_dc.log[i].slot == i % game.buffers &&
               fake_dc.log[i].interval == game.interval[i >= 20]);
    direct_teardown();
    atomic_store(&test_clock_ns, 0);
}

static void check_direct_pacing(void) {
    // Every QueueBuffer is logged.
    int saved = dup(STDERR_FILENO), null = open("/dev/null", O_WRONLY | O_CLOEXEC);
    assert(saved >= 0 && null >= 0 && dup2(null, STDERR_FILENO) >= 0 && !close(null));
    static const uint32_t intervals[][2] = {{1, 1}, {2, 2}, {3, 3}, {4, 4}, {2, 3}, {3, 2}, {1, 2}, {2, 1}};
    // The panel is never exactly 60 Hz.
    static const unsigned refreshes[] = {16666667, 16600000, 16733000};
    unsigned at[DIRECT_FRAMES], free_running[DIRECT_FRAMES];
    for (unsigned buffers = 2; buffers <= 3; buffers++) {
        for (unsigned r = 0; r < 3; r++) {
            DirectGame game = {.buffers = buffers, .refresh_ns = refreshes[r]};
            for (unsigned i = 0; i < sizeof intervals / sizeof *intervals; i++) {
                memcpy(game.interval, intervals[i], sizeof game.interval);
                // No fence tells when the first frame appears, so its time may be short.
                // Much faster than its interval, then with the GPU busy for most of it.
                for (unsigned heavy = 0; heavy < 2; heavy++) {
                    uint32_t least = game.interval[0] < game.interval[1] ? game.interval[0] : game.interval[1];
                    game.draw_us = 1000;
                    game.gpu_us = heavy ? least * 16600 - 6000 : 2000;
                    game.late_us = 0;
                    direct_play(game, at);
                    for (unsigned n = 1; n + 1 < DIRECT_FRAMES; n++)
                        assert(at[n + 1] - at[n] == game.interval[n >= 20]);
                    // One late frame: the frame before it stays up, later ones are on time.
                    game.late_us = 150000;
                    direct_play(game, at);
                    for (unsigned n = 1; n + 1 < DIRECT_FRAMES; n++) {
                        assert(at[n + 1] - at[n] >= game.interval[n >= 20]);
                        if (n != 9) assert(at[n + 1] - at[n] == game.interval[n >= 20]);
                    }
                    assert(at[10] - at[9] > game.interval[0]);
                }
            }
            // Slower than its interval: each frame appears when it would without
            // pacing, unless the frame before it has not had its two refreshes.
            game.late_us = 30000;
            for (game.draw_us = 34000; game.draw_us < 60000; game.draw_us += 5300) {
                for (game.gpu_us = 1000; game.gpu_us < 60000; game.gpu_us += 21000) {
                    game.interval[0] = game.interval[1] = 1;
                    direct_play(game, free_running);
                    game.interval[0] = game.interval[1] = 2;
                    direct_play(game, at);
                    for (unsigned n = 2; n < DIRECT_FRAMES; n++) {
                        unsigned earliest = at[n - 1] + 2;
                        assert(at[n] == (free_running[n] > earliest ? free_running[n] : earliest));
                    }
                    assert(at[DIRECT_FRAMES - 1] <= free_running[DIRECT_FRAMES - 1] + 1);
                }
            }
        }
    }
    assert(dup2(saved, STDERR_FILENO) >= 0 && !close(saved));
}

static void direct_tracking_failure(void) { probe_tracking_failure(7, "test", "stop inside a flip"); }

static void direct_request_stop(void) {
    landfall_request_stop("request inside a flip");
    assert(!fake_dc.closes);  // The flip is still using the display.
}

static void *direct_stop_thread(void *unused) {
    atomic_store(&direct_waiting, true);
    landfall_request_stop("stop during another thread's flip");
    assert(fake_dc.closes == 1);
    return unused;
}

static pthread_t direct_stopper;
static void direct_concurrent_stop(void) {
    assert(!pthread_create(&direct_stopper, NULL, direct_stop_thread, NULL));
    DIRECT_AWAIT(atomic_load(&direct_waiting) && landfall_stop_requested());
    usleep(20000);
    assert(!fake_dc.closes);
}

static void child_direct_reentry(void) {
    alarm(10);
    direct_setup(2, true);
    direct_dequeue(true, 0);
    fake_dc.in_flip = direct_tracking_failure;
    direct_queue(0);
}

static void *direct_guest_stop(void *unused) {
    (void)unused;
    test_guest_thread = true;
    direct_queue(0);
    abort();
}

static void direct_disconnect(void) {
    uint8_t connect[VI_CONNECT_PARCEL_SIZE], parcel[VI_DISCONNECT_PARCEL_SIZE];
    fill_vi_query_parcel(parcel, 1);  // same shape: one word, here the API
    uint32_t reply[6], want[] = {4, 16, 0, 20, 0, 0xcccccccc};
    direct_transaction(11, parcel, sizeof parcel, reply, sizeof reply);
    assert(!memcmp(reply, want, sizeof reply) && !direct_signaled());
    // Nothing pins the old buffers. The game releases them and makes new ones.
    vi_buffer_acquire();
    assert(fake_dc.closes == fake_dc.opens && !direct_display && !vi_direct_stopped);
    for (unsigned i = 0; i < fake_dc.count; i++) assert(fake_dc.fd[i] == -1);
    vi_buffer_release();
    test_nvmap_handle++;
    uint8_t connect_reply[VI_CONNECT_REPLY_SIZE];
    fill_vi_connect_parcel(connect, 0, 1, 0);
    direct_transaction(10, connect, sizeof connect, connect_reply, sizeof connect_reply);
    direct_set_buffers();
}

static void check_direct_disconnect(void) {
    direct_setup(2, true);
    direct_fill();
    direct_disconnect();
    assert(fake_dc.opens == 1);
    direct_fill();
    assert(fake_dc.opens == 2 && fake_dc.flips == 4);
    direct_fire(0);
    DIRECT_AWAIT(direct_signaled());
    // Again with a frame that still waits for its turn, and one in the game's hands.
    direct_interval = 4;
    direct_dequeue(true, 0);
    direct_queue(0);
    direct_fire(1);
    DIRECT_AWAIT(direct_signaled());
    direct_dequeue(true, 1);
    direct_queue(1);
    assert(direct_flips() == 5);
    direct_disconnect();
    direct_interval = 1;
    direct_fill();
    assert(fake_dc.opens == 3 && fake_dc.flips == 7);
    direct_fire(0);
    DIRECT_AWAIT(direct_signaled());
    direct_dequeue(true, 0);
    direct_disconnect();
    direct_fill();
    assert(fake_dc.opens == 4 && !landfall_exit_status());
    direct_teardown();
}

static void check_direct_reentry(void) {
    char log[8192];
    alarm(60);  // A hang is the failure here.
    // Host thread: closes and exits.
    run_child_capture(child_direct_reentry, log, sizeof log);
    assert(strstr(log, "stop inside a flip") && strstr(log, "fake display closed"));

    // Guest thread: unwinds out of the lock and leaves it free.
    direct_setup(2, true);
    direct_dequeue(true, 0);
    fake_dc.in_flip = direct_tracking_failure;
    pthread_t guest;
    assert(!pthread_create(&guest, NULL, direct_guest_stop, NULL) && !pthread_join(guest, NULL));
    assert(landfall_exit_status() == 3 && fake_dc.closes == 1);
    assert(!pthread_mutex_trylock(&vi_buffer_lock) && !pthread_mutex_unlock(&vi_buffer_lock));
    direct_teardown();

    // A request returns to the flip. The display closes once that is over.
    direct_setup(2, true);
    direct_dequeue(true, 0);
    fake_dc.in_flip = direct_request_stop;
    direct_queue(0);
    assert(landfall_exit_status() == 3 && fake_dc.closes == 1);
    direct_teardown();

    direct_setup(2, true);
    direct_dequeue(true, 0);
    fake_dc.in_flip = direct_concurrent_stop;
    direct_queue(0);
    assert(!pthread_join(direct_stopper, NULL));
    assert(landfall_exit_status() == 3 && fake_dc.closes == 1);
    direct_teardown();
    alarm(0);
}

static void check_direct_display(void) {
    assert(landfall_direct_enabled());
    unsetenv("LANDFALL_DIRECT_INVERT");
    unsetenv("LANDFALL_PRESENT_TIMING");
    unsetenv("LANDFALL_CAPTURE_EVERY");
    unsetenv("LANDFALL_CAPTURE_SECONDS");
    unsetenv("LANDFALL_CAPTURE_NONSOLID");
    unsetenv("SAVAGEWIND_SHOT_AT");
    unsetenv("SAVAGEWIND_WINDOW_SHOT_AT");
    unsetenv("SAVAGEWIND_FG_SHOT_AT");
    unsetenv("LANDFALL_PIPELINE_PROFILE");
    direct_setup(2, true);
    direct_fill();
    int returns = test_display_core_returns;
    direct_dequeue(true, UINT32_MAX);
    assert(!direct_signaled() && test_display_core_returns == returns);
    direct_fire(0);
    DIRECT_AWAIT(direct_signaled());
    direct_dequeue(true, 0);
    assert(!direct_signaled());
    direct_teardown(); // Last frame has no successor.

    assert(!setenv("LANDFALL_DIRECT_INVERT", "v", 1));
    direct_setup(3, false);
    fake_dc.vertical = true;
    direct_crop[0] = 1280;  // handheld mode
    direct_crop[1] = 720;
    direct_fill();
    direct_crop[0] = direct_crop[1] = 0;
    // Release a later slot first. The busy slot at next_slot must be skipped.
    direct_fire(1);
    direct_dequeue(false, 1);
    direct_queue(1);
    direct_fire(0);
    direct_dequeue(false, 0);
    direct_fire(2);
    direct_dequeue(false, 2);
    direct_queue(2);
    // Slot 1 is oldest. A concurrent QueueBuffer must still be able to run.
    pthread_t waiter;
    assert(!pthread_create(&waiter, NULL, direct_blocking_dequeue, NULL));
    DIRECT_AWAIT(atomic_load(&direct_waiting));
    assert(!pthread_mutex_trylock(&g_klock.pm));
    assert(!pthread_mutex_unlock(&g_klock.pm));
    direct_queue(0);
    direct_fire(1);
    assert(!pthread_join(waiter, NULL));
    assert(test_display_core_returns > returns && !test_display_core_released);
    assert(vi_timing.wait_max && vi_timing.wait_sum == vi_timing.wait_max);
    assert(!vi_layers[0].slots[1].queued_order && !direct_signaled());
    landfall_request_shutdown();
    assert(fake_dc.closes == 1 && !landfall_exit_status());
    direct_teardown();
    unsetenv("LANDFALL_DIRECT_INVERT");

    direct_setup(2, true);
    direct_fill();
    assert(!pthread_create(&waiter, NULL, direct_interrupted_dequeue, NULL));
    DIRECT_AWAIT(atomic_load(&direct_waiting));
    landfall_request_shutdown();
    assert(!pthread_join(waiter, NULL));
    assert(fake_dc.closes == 1 && !fake_dc.releases && !landfall_exit_status());
    direct_teardown();

    direct_setup(2, false);
    direct_fill();
    vi_buffer_acquire();
    assert(!eventfd_write(fake_dc.fd[1], 1)); // Premature front-buffer signal.
    assert(!eventfd_write(fake_dc.fd[0], 1));
    vi_buffer_release();
    DIRECT_AWAIT(landfall_exit_status() == 3);
    assert(fake_dc.closes == 1 && !direct_signaled());
    direct_teardown();

    direct_setup(2, true);
    direct_fill();
    vi_buffer_acquire();
    vi_layers[0].blocked_since = vi_profile_clock(true) - vi_release_timeout_ns;
    eventfd_write(vi_release_wake, 1);
    vi_buffer_release();
    DIRECT_AWAIT(landfall_exit_status() == 3);
    assert(fake_dc.closes == 1 && !direct_signaled());
    direct_teardown();

    direct_setup(2, true);
    direct_fill();
    fake_dc.fail_close = true;
    landfall_request_shutdown();
    assert(landfall_exit_status() == 3 && fake_dc.closes == 1);
    direct_teardown();

    char log[8192];
    run_child_capture(child_direct_capture, log, sizeof log);
    assert(strstr(log, "screen capture is unavailable") && !strstr(log, "fake display closed"));
    run_child_capture(child_direct_flip_failure, log, sizeof log);
    assert(strstr(log, "direct flip failed") && strstr(log, "fake display closed"));
    run_child_capture(child_direct_alias, log, sizeof log);
    assert(strstr(log, "direct slots overlap") && strstr(log, "fake display closed"));
    run_child_capture(child_direct_timeout, log, sizeof log);
    assert(strstr(log, "timed out after 2000 ms") && strstr(log, "fake display closed"));
    check_direct_timing();
    check_direct_latency();
    check_direct_pacing();
    check_direct_disconnect();
    check_direct_reentry();
    puts("PASS direct VI releases, Binder event, pacing, disconnect, timeout, flip failure, shutdown and timing");
}
