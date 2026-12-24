// Linux synthetic test. Use section GC to isolate the actual relocation and
// guest buffer checks without linking a renderer or any generated game code.
#define _GNU_SOURCE
#define LANDFALL_MEMORY_TEST 1
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../runtime/graphics_mode.c"
#include "../runtime/landfall_probe.c"
#include "../runtime/loader.c"
#include "../runtime/ipc.c"

static enum LandfallIpcRoute landfall_device_ipc_route(Cpu *c, uint64_t pc, bool initializing,
                                                       const char *session, bool active_nvdrv) {
    return landfall_device_ipc_route_impl(c, pc, initializing, session,
                                          service_registered(session), active_nvdrv);
}

const uint8_t g_user_id[16] = "Test account ID";

static KSession ipc_parse_session;
static void ipc_parse_service_handler(Service *s, IpcReq *req, IpcResp *resp);
static KTransferMem ipc_test_tmem[2];
static void test_service_handler(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s; (void)req; (void)resp;
}
#define TEST_SERVICE(id, name) \
    __attribute__((used, section(SERVICE_SECTION))) static const ServiceDef \
        test_svc_##id = {name, test_service_handler}
TEST_SERVICE(acc, "acc:u0");
TEST_SERVICE(aoc, "aoc:u");
TEST_SERVICE(apm, "apm");
TEST_SERVICE(applet, "appletOE");
TEST_SERVICE(audren, "audren:u");
TEST_SERVICE(ectx, "ectx:aw");
TEST_SERVICE(fsp, "fsp-srv");
TEST_SERVICE(hid, "hid");
TEST_SERVICE(lm, "lm");
TEST_SERVICE(pctl, "pctl");
TEST_SERVICE(pctl_a, "pctl:a");
TEST_SERVICE(pctl_r, "pctl:r");
TEST_SERVICE(pctl_s, "pctl:s");
TEST_SERVICE(prepo_a, "prepo:a");
TEST_SERVICE(prepo_a2, "prepo:a2");
TEST_SERVICE(prepo_m, "prepo:m");
TEST_SERVICE(prepo_s, "prepo:s");
TEST_SERVICE(prepo_u, "prepo:u");
TEST_SERVICE(time, "time:u");
TEST_SERVICE(vi_m, "vi:m");
TEST_SERVICE(vi_s, "vi:s");
TEST_SERVICE(vi_u, "vi:u");

void rt_fatal_trace(void) { abort(); }

KObject *handle_get(uint32_t handle) {
    if (handle == 0x117) return &ipc_parse_session.obj;
    if (handle == 0x501) return &ipc_test_tmem[0].obj;
    if (handle == 0x502) return &ipc_test_tmem[1].obj;
    return NULL;
}

// Host stub for Landfall's backed-range helper. The real helper is exercised
// on hardware by Landfall's tests/services/client-backing.c.
static uint32_t test_nvmap_handle = 7;
static uint32_t test_nvmap_size = 0x10e0000u;
static bool test_nvmap_backed = true;
static lf_client *test_nvmap_client;
static lf_session test_nvmap_session;

static int test_display_fences_calls, test_display_fences_result;
static lf_client *test_display_fences_client;
static lf_session test_display_fences_session;
static uint32_t test_display_fences[4][2];
static unsigned test_display_fences_count;

static int test_present_calls, test_present_result = 1;
static bool test_display_core_released;
static int test_display_core_returns;
static lf_client *test_present_client;
static lf_session test_present_session;
static uint32_t test_present_handle, test_present_offset, test_present_size;
static struct lf_display_layout test_present_layout;
static struct lf_display_params test_present_params;
static uint32_t test_present_fences[4][2];
static unsigned test_present_fence_count;
static uint32_t *test_present_out;
static size_t test_present_out_pixels;

static int test_presenter_submit_calls, test_presenter_submit_result = 1;
static size_t test_presenter_submit_pixels;
static uint32_t test_presenter_submit_first;
static int test_presenter_pump_calls, test_presenter_shutdown_calls;
static uint32_t test_presenter_queue_index;
static uint8_t test_presenter_timing_enabled;
static uint32_t test_presenter_worker_count, test_presenter_worker_top_handle;
static uint64_t test_presenter_worker_cpu_ns, test_presenter_worker_top_cpu_ns;
static uint64_t test_presenter_worker_top_entry;
static uint64_t test_presenter_client_ns;
static KThreadCpu test_worker_snapshot[8];
static unsigned test_worker_snapshot_count;

int lf_nvmap_backed_range(lf_client *client, lf_session session, uint32_t handle,
                          uint32_t offset, uint32_t size, uint32_t *out_size) {
    if (!test_nvmap_backed || !client || client != test_nvmap_client ||
        session != test_nvmap_session || !handle || handle != test_nvmap_handle || !size ||
        offset > test_nvmap_size || size > test_nvmap_size - offset) return 0;
    if (out_size) *out_size = test_nvmap_size;
    return 1;
}

static lf_client *test_lf_client = (lf_client *)(uintptr_t)0x1000;
static lf_session test_lf_session = 0x1234;
static int test_lf_wait_idle_calls, test_lf_wait_idle_result = 1;
static int test_lf_disconnect_calls, test_lf_disconnect_result = 1;
static int test_lf_destroy_calls, test_lf_destroy_result = 1;
static int test_host_ioctl_calls, test_host_close_calls, test_host_close_result = 1;
static int test_host_close_open = 1;
static int test_lf_nvmap_modify_calls, test_lf_nvmap_modify_result = 1;
static uint32_t test_lf_nvmap_modify_flags, test_lf_nvmap_modify_kind;
static uint32_t test_lf_nvmap_modify_handle, test_lf_nvmap_modify_page_size;
static uint64_t test_lf_nvmap_modify_buffer_offset;
static uint64_t test_lf_nvmap_modify_mapping_size, test_lf_nvmap_modify_va;
static uint32_t test_host_ioctl_token, test_host_ioctl_code;
static lf_session test_host_ioctl_session;
static size_t test_host_ioctl_bytes;
static uint8_t test_host_ioctl_input[LF_PROBE_HOST_IOCTL_MAX_BYTES];
static uint32_t test_host_ioctl_result;
static void (*test_host_ioctl_output)(uint32_t code, uint8_t *arg, size_t bytes);
static int test_host_event_calls;
static uint32_t test_host_event_token, test_host_event_id;
static lf_session test_host_event_session;
static int test_host_event_fd_result = -1;
static uint32_t test_host_close_token;
static lf_session test_host_close_session;
static bool test_heap_exclusive = true, test_exclusive_held, test_live;  // live: other threads keep running
static uint64_t test_exclusive_rejected_address;
static bool test_disconnect_exclusive;
static ProbeBuffer *test_disconnect_buffers;

int lf_nv_display_fences_complete(lf_client *client, lf_session session,
                                  const uint32_t (*fences)[2], unsigned count) {
    test_display_fences_calls++;
    test_display_fences_client = client;
    test_display_fences_session = session;
    test_display_fences_count = count;
    for (unsigned i = 0; fences && i < count && i < 4; i++) {
        test_display_fences[i][0] = fences[i][0];
        test_display_fences[i][1] = fences[i][1];
    }
    return test_display_fences_result;
}

int lf_nvmap_present_blocklinear(lf_client *client, lf_session session,
                                 uint32_t handle, uint32_t offset, uint32_t size,
                                 const struct lf_display_layout *layout,
                                 const struct lf_display_params *params,
                                 const uint32_t (*fences)[2], unsigned fence_count,
                                 uint32_t *out_rgba, size_t out_pixels) {
    return lf_nvmap_present_blocklinear_ex(client, session, handle, offset, size, layout,
                                           params, fences, fence_count, out_rgba,
                                           out_pixels, NULL);
}

int lf_nvmap_present_blocklinear_ex(lf_client *client, lf_session session,
                                    uint32_t handle, uint32_t offset, uint32_t size,
                                    const struct lf_display_layout *layout,
                                    const struct lf_display_params *params,
                                    const uint32_t (*fences)[2], unsigned fence_count,
                                    uint32_t *out_rgba, size_t out_pixels,
                                    struct lf_present_timing *timing) {
    test_present_calls++;
    test_present_client = client;
    test_present_session = session;
    test_present_handle = handle;
    test_present_offset = offset;
    test_present_size = size;
    if (layout) test_present_layout = *layout;
    if (params) test_present_params = *params;
    test_present_fence_count = fence_count;
    for (unsigned i = 0; fences && i < fence_count && i < 4; i++) {
        test_present_fences[i][0] = fences[i][0];
        test_present_fences[i][1] = fences[i][1];
    }
    test_present_out = out_rgba;
    test_present_out_pixels = out_pixels;
    if (timing) memset(timing, 0, sizeof *timing);
    if (!test_present_result) return 0;
    if (timing) {
        timing->client_start_ns = 1234;
        timing->fence_ok = 1;
        timing->cache_ok = 1;
        timing->decode_ok = 1;
        timing->fence_ns = 11;
        timing->cache_ns = 22;
        timing->decode_ns = 33;
        timing->client_ns = 66;
    }
    if (out_rgba && out_pixels) out_rgba[0] = 0x11223344u;
    return 1;
}

int landfall_present_submit(const uint32_t *rgba, size_t pixels) {
    struct lf_present_call call = {0};
    return landfall_present_submit_ex(rgba, pixels, &call);
}

int landfall_present_submit_ex(const uint32_t *rgba, size_t pixels,
                               struct lf_present_call *call) {
    test_presenter_submit_calls++;
    test_presenter_submit_pixels = pixels;
    test_presenter_submit_first = rgba && pixels ? rgba[0] : 0;
    if (call) {
        test_presenter_queue_index = call->queue_index;
        test_presenter_timing_enabled = call->timing_enabled;
        test_presenter_worker_count = call->timing.worker_count;
        test_presenter_worker_cpu_ns = call->timing.worker_cpu_ns;
        test_presenter_worker_top_handle = call->timing.worker_top_handle;
        test_presenter_worker_top_entry = call->timing.worker_top_entry;
        test_presenter_worker_top_cpu_ns = call->timing.worker_top_cpu_ns;
        test_presenter_client_ns = call->timing.client_ns;
        if (test_presenter_submit_result) {
            call->present_index = 1;
            call->presented_monotonic_ns = 55;
            call->timing.queue_ns = 44;
            call->timing.convert_ns = 55;
            call->timing.update_ns = 66;
            call->timing.present_ns = 165;
        }
    }
    return test_presenter_submit_result;
}

void landfall_present_pump(void) { test_presenter_pump_calls++; }
void landfall_present_shutdown(void) { test_presenter_shutdown_calls++; }

int lf_client_wait_idle(lf_client *client, int timeout_ms) {
    assert(client == test_lf_client);
    assert(timeout_ms == LF_PROBE_DRAIN_TIMEOUT_MS);
    test_lf_wait_idle_calls++;
    return test_lf_wait_idle_result;
}

int plat_protect(uint64_t addr, uint64_t bytes, int prot) {
    return mprotect((void *)(uintptr_t)addr, bytes, prot == PLAT_PROT_RW ? PROT_READ | PROT_WRITE : PROT_NONE);
}

int lf_nv_disconnect(lf_client *client, lf_session session) {
    assert(client == test_lf_client);
    assert(session == test_lf_session);
    assert(!pthread_mutex_trylock(&g_klock.pm));
    assert(!pthread_mutex_unlock(&g_klock.pm));
    test_lf_disconnect_calls++;
    assert(test_exclusive_held == test_disconnect_exclusive);
    if (test_lf_disconnect_result)
        for (ProbeBuffer *b = test_disconnect_buffers; b; b = b->next)
            b->loan.address = 0;
    return test_lf_disconnect_result;
}

int lf_nvmap_modify(lf_client *client, lf_session session, uint32_t flags,
                    uint32_t kind, uint32_t handle, uint32_t page_size,
                    uint64_t buffer_offset, uint64_t mapping_size, uint64_t va) {
    assert(client == test_lf_client);
    assert(session == test_lf_session);
    test_lf_nvmap_modify_calls++;
    test_lf_nvmap_modify_flags = flags;
    test_lf_nvmap_modify_kind = kind;
    test_lf_nvmap_modify_handle = handle;
    test_lf_nvmap_modify_page_size = page_size;
    test_lf_nvmap_modify_buffer_offset = buffer_offset;
    test_lf_nvmap_modify_mapping_size = mapping_size;
    test_lf_nvmap_modify_va = va;
    return test_lf_nvmap_modify_result;
}

int lf_client_destroy(lf_client *client) {
    assert(client == test_lf_client);
    test_lf_destroy_calls++;
    return test_lf_destroy_result;
}

int lf_nv_memory_stats(lf_client *client, lf_session session, struct lf_memory_stats *out) {
    (void)client;
    (void)session;
    if (out) *out = (struct lf_memory_stats){0};
    return 1;
}

uint32_t lf_nv_host_ioctl(lf_client *client, lf_session session, uint32_t token,
                          uint32_t code, void *arg, size_t bytes) {
    assert(client == test_lf_client);
    assert(session == test_lf_session);
    assert(bytes <= sizeof test_host_ioctl_input);
    test_host_ioctl_calls++;
    test_host_ioctl_session = session;
    test_host_ioctl_token = token;
    test_host_ioctl_code = code;
    test_host_ioctl_bytes = bytes;
    memcpy(test_host_ioctl_input, arg, bytes);
    if (test_host_ioctl_output) test_host_ioctl_output(code, arg, bytes);
    return test_host_ioctl_result;
}

int lf_nv_host_event_fd(lf_client *client, lf_session session, uint32_t token,
                        uint32_t event_id) {
    assert(client == test_lf_client);
    test_host_event_calls++;
    test_host_event_session = session;
    test_host_event_token = token;
    test_host_event_id = event_id;
    return test_host_event_fd_result;
}

int lf_nv_close_host_control(lf_client *client, lf_session session, uint32_t token) {
    assert(client == test_lf_client);
    test_host_close_calls++;
    test_host_close_session = session;
    test_host_close_token = token;
    if (!test_host_close_open || !test_host_close_result) return 0;
    test_host_close_open = 0;
    return 1;
}

static bool test_backing_result, test_backing_modify_content;
static int test_backing_calls;
static int test_backing_fd = -1;
static ProbeBuffer *test_free_buffer;

int lf_nvmap_alloc_flags(lf_client *client, lf_session session, uint32_t handle,
                         uint32_t flags, uint32_t alignment, uintptr_t address,
                         const struct lf_guest_memory *mem) {
    assert(client == test_lf_client && session == test_lf_session);
    assert(!pthread_mutex_trylock(&g_klock.pm));
    assert(!pthread_mutex_unlock(&g_klock.pm));
    assert(test_exclusive_held == !test_live && handle == 7 && flags <= 1 && alignment == 4096);
    test_backing_calls++;
    if (!test_backing_result) return 0;
    struct guest_loan *loan = mem->ctx;
    loan->address = address;
    loan->bytes = 4096;
    if (test_backing_fd >= 0)
        assert(mem->replace(mem->ctx, test_backing_fd, address, loan->bytes));
    if (test_backing_modify_content) *(uint8_t *)address = 1;
    return 1;
}

int lf_nvmap_free(lf_client *client, lf_session session, uint32_t args[6]) {
    assert(client == test_lf_client && session == test_lf_session);
    assert(!pthread_mutex_trylock(&g_klock.pm));
    assert(!pthread_mutex_unlock(&g_klock.pm));
    assert(test_exclusive_held == !test_live && args[0] == 7);
    test_backing_calls++;
    if (!test_backing_result) return 0;
    guest_release(&test_free_buffer->loan);
    return 1;
}

bool kernel_guest_exclusive_begin(uint64_t addr, uint64_t bytes) {
    assert(addr && bytes && !test_exclusive_held);
    assert(!pthread_mutex_trylock(&g_klock.pm));
    assert(!pthread_mutex_unlock(&g_klock.pm));
    if (!test_heap_exclusive || addr == test_exclusive_rejected_address) return false;
    test_exclusive_held = true;
    return true;
}

bool kernel_guest_exclusive_range_valid(uint64_t addr, uint64_t bytes) {
    assert(addr && bytes && test_exclusive_held == !test_live);
    return (!test_live || test_heap_exclusive) && addr != test_exclusive_rejected_address;
}

void kernel_guest_exclusive_end(void) {
    assert(test_exclusive_held);
    assert(!pthread_mutex_trylock(&g_klock.pm));
    assert(!pthread_mutex_unlock(&g_klock.pm));
    test_exclusive_held = false;
}

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

// Nonzero: the time vi.c sees (test_landfall_direct.inc).
static _Atomic uint64_t test_clock_ns;
static int test_clock_gettime(clockid_t clock, struct timespec *ts) {
    uint64_t ns = atomic_load(&test_clock_ns);
    if (!ns) return clock_gettime(clock, ts);
    *ts = (struct timespec){.tv_sec = ns / 1000000000u, .tv_nsec = ns % 1000000000u};
    return 0;
}
#define clock_gettime test_clock_gettime
#include "../runtime/services/vi.c"
#undef clock_gettime

static bool test_aoc_present[9];

bool fs_aoc_present(int index) {
    return index >= 1 && index <= 8 && test_aoc_present[index];
}

uint64_t fs_aoc_base_id(void) { return 0x1000; }

#include "../runtime/services/misc.c"

uint64_t rt_log_bytes;
void rt_log_capped(void) { abort(); }

static void replacement(Cpu *c) { abort(); }
HostFn hle_lookup_impl(const char *name) { return replacement; }
uint64_t hle_register(const char *name, HostFn fn) {
    assert(fn == replacement);
    return HLE_BASE;
}

uint32_t kernel_current_thread_handle(void) { return 0x5a5a; }
static _Thread_local bool test_guest_thread;
KThread *kernel_current_thread(void) {
    static KThread thread;
    return test_guest_thread ? &thread : NULL;
}
void kernel_host_work_begin(void) {
    assert(!test_display_core_released);
    test_display_core_released = true;
}
void kernel_host_work_end(void) {
    assert(test_display_core_released);
    assert(!pthread_mutex_trylock(&present_frame_lock));
    pthread_mutex_unlock(&present_frame_lock);
    test_display_core_released = false;
    test_display_core_returns++;
}
int kernel_thread_cpu_snapshot(KThreadCpu *out, int max) {
    assert(out && max > 0);
    int count = (int)test_worker_snapshot_count;
    if (count > max) count = max;
    memcpy(out, test_worker_snapshot, (size_t)count * sizeof *out);
    return count;
}
volatile int g_rt_unwind;
void rt_unwind_point(void) {
    if (g_rt_unwind && test_guest_thread) pthread_exit(NULL);
}
uint64_t kernel_heap_size(void) { return 0; }

static KObject test_event;
static uint32_t test_next_event_handle = 0x300;
static KObject *test_last_new_handle_object;
static uint32_t test_last_new_handle_value;

KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable) {
    *writable = test_next_event_handle++;
    *readable = test_next_event_handle++;
    return &test_event;
}

uint32_t kernel_new_handle(KObject *o) {
    test_last_new_handle_object = o;
    test_last_new_handle_value = test_next_event_handle++;
    return test_last_new_handle_value;
}

uint64_t plat_now_ns(void) { return 0; }
void plat_sleep_until_ns(uint64_t t) { (void)t; usleep(100000); }
void plat_thread_realtime(uint64_t period_ns) { (void)period_ns; }

static void run_child_capture(void (*fn)(void), char *log, size_t log_size) {
    int fds[2];
    assert(!pipe(fds));
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        close(fds[0]);
        assert(dup2(fds[1], STDERR_FILENO) >= 0);
        close(fds[1]);
        fn();
        _Exit(0);
    }
    close(fds[1]);
    size_t n = 0;
    while (n + 1 < log_size) {
        ssize_t got = read(fds[0], log + n, log_size - 1 - n);
        if (got <= 0) break;
        n += (size_t)got;
    }
    log[n] = '\0';
    close(fds[0]);
    int status;
    assert(waitpid(child, &status, 0) == child);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 3) {
        fprintf(stderr, "expected exit 3, got status %d; child log:\n%s\n", status, log);
        abort();
    }
}

static void child_zero_native_window(void) {
    landfall_require_native_window(0, 0x7092000200ULL);
}

static void child_placeholder_native_window(void) {
    landfall_require_native_window(0x7092000200ULL, 0x7092000200ULL);
}

static void child_unreadable_native_window(void) {
    landfall_require_native_window(0x12345000ULL, 0x7092000200ULL);
}

static void child_invalid_native_window(void) {
    uint64_t *window = calloc(1, 0x100);
    assert(window);
    window[0] = 0x1234;
    landfall_require_native_window((uintptr_t)window, 0x7092000200ULL);
}

static void child_zero_window_builder(void) {
    landfall_require_window_builder(0, 0x1111, 0x2222);
}

static void child_unreadable_window_builder(void) {
    landfall_require_window_builder(0x12345000ULL, 0x1111, 0x2222);
}

static void child_wrong_builder_device(void) {
    uint8_t *builder = calloc(1, 0x100);
    assert(builder);
    *(uint64_t *)(builder + 0x08) = 0x1111;
    *(uint64_t *)(builder + 0x18) = 0x2222;
    landfall_require_window_builder((uintptr_t)builder, 0x3333, 0x2222);
}

static void child_wrong_builder_native_window(void) {
    uint8_t *builder = calloc(1, 0x100);
    assert(builder);
    *(uint64_t *)(builder + 0x08) = 0x1111;
    *(uint64_t *)(builder + 0x18) = 0x2222;
    landfall_require_window_builder((uintptr_t)builder, 0x1111, 0x3333);
}

static void check_native_window_guard(void) {
    char log[4096];
    run_child_capture(child_zero_native_window, log, sizeof log);
    assert(strstr(log, "rejected zero native window"));
    run_child_capture(child_placeholder_native_window, log, sizeof log);
    assert(strstr(log, "rejected VI placeholder native window"));
    assert(strstr(log, "7092000200"));
    run_child_capture(child_unreadable_native_window, log, sizeof log);
    assert(strstr(log, "rejected unreadable native window"));
    run_child_capture(child_invalid_native_window, log, sizeof log);
    assert(strstr(log, "rejected invalid native window"));

    uint64_t *window = calloc(1, 0x100);
    assert(window);
    window[0] = 0x000000c05f776e64ULL;
    landfall_require_native_window((uintptr_t)window, 0x7092000200ULL);

    run_child_capture(child_zero_window_builder, log, sizeof log);
    assert(strstr(log, "rejected zero window builder"));
    run_child_capture(child_unreadable_window_builder, log, sizeof log);
    assert(strstr(log, "rejected unreadable window builder"));
    run_child_capture(child_wrong_builder_device, log, sizeof log);
    assert(strstr(log, "rejected window builder device"));
    run_child_capture(child_wrong_builder_native_window, log, sizeof log);
    assert(strstr(log, "rejected window builder native window"));

    uint8_t *builder = calloc(1, 0x100);
    assert(builder);
    *(uint64_t *)(builder + 0x08) = 0x1111;
    *(uint64_t *)(builder + 0x18) = (uintptr_t)window;
    landfall_require_window_builder((uintptr_t)builder, 0x1111, (uintptr_t)window);
    free(builder);
    free(window);
}

static void check_vi_layers(void) {
    vi_reset();
    uint64_t first = 0, second = 0;
    assert(vi_create_managed_layer(0x1234, 0, &first));
    assert(vi_create_managed_layer(0x1234, 0, &second));
    assert(first == 1 && second == 2);
    uint64_t rejected = 0;
    assert(!vi_create_managed_layer(0x1234, 1, &rejected));
    assert(!vi_create_managed_layer(0x1234, 0, NULL));
    for (unsigned i = 2; i < VI_MAX_LAYERS; i++) {
        uint64_t id = 0;
        assert(vi_create_managed_layer(0x1234, 0, &id));
        assert(id == i + 1);
    }
    uint64_t exhausted = 0;
    assert(!vi_create_managed_layer(0x1234, 0, &exhausted));
    vi_display_open = true;
    vi_reset();
    assert(!vi_display_open && vi_display_id == 0);
    uint64_t reset_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &reset_id));
    assert(reset_id == 1);

    uint32_t binder_id = 0;
    vi_display_open = true;
    assert(!vi_open_layer(reset_id, 0x5678, 0, &binder_id));
    assert(!vi_open_layer(reset_id, 0x1234, 1, &binder_id));
    assert(!vi_open_layer(reset_id + 1, 0x1234, 0, &binder_id));
    assert(vi_open_layer(reset_id, 0x1234, 0, &binder_id));
    assert(binder_id == reset_id);
    assert(!vi_open_layer(reset_id, 0x1234, 0, &binder_id));
    assert(!vi_open_layer(reset_id, 0x1234, 0, NULL));
    vi_reset();
}

static void check_vi_open_layer_service(void) {
    vi_reset();
    static const uint8_t display_name[0x40] = "Default";
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 1010;
    req.data = display_name;
    req.data_size = sizeof display_name;
    vi_application_display(NULL, &req, &resp);
    assert(vi_display_open && vi_display_id == 0);
    assert(resp.result == 0 && resp.data_size == 8);

    uint64_t layer_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    uint8_t payload[0x50] = {0};
    memcpy(payload, "Default", 7);
    memcpy(payload + 0x40, &layer_id, sizeof layer_id);
    uint64_t aruid = 0x1234;
    memcpy(payload + 0x48, &aruid, sizeof aruid);
    uint8_t output[0x100];
    memset(output, 0xcc, sizeof output);
    memset(&req, 0, sizeof req);
    memset(&resp, 0, sizeof resp);
    req.type = 6;
    req.cmd = 2020;
    req.data = payload;
    req.data_size = sizeof payload;
    req.nb = 1;
    req.b[0].addr = (uintptr_t)output;
    req.b[0].size = sizeof output;
    vi_application_display(NULL, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 8);
    uint64_t parcel_size = 0;
    memcpy(&parcel_size, resp.data, sizeof parcel_size);
    assert(parcel_size == 60);
    uint32_t expected[15] = {40, 16, 4, 56, 2, 1, (uint32_t)layer_id};
    memcpy(expected + 10, "dispdrv", 8);
    assert(!memcmp(output, expected, sizeof expected));
    assert(output[sizeof expected] == 0xcc);
    vi_reset();
}

static void check_vi_binder_refcount_service(void) {
    vi_reset();
    vi_display_open = true;
    uint64_t layer_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    uint32_t binder_id = 0;
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));
    assert(binder_id == 1);
    assert(!vi_binder_adjust_refcount(0, 1, 0));
    assert(!vi_binder_adjust_refcount(binder_id, 0, 0));
    assert(!vi_binder_adjust_refcount(binder_id, 1, 2));
    assert(!vi_binder_adjust_refcount(binder_id, -1, 0));

    uint32_t payload[3] = {binder_id, 1, 0};
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 1;
    req.data = (const uint8_t *)payload;
    req.data_size = sizeof payload;
    vi_binder_driver(NULL, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0);
    assert(vi_layers[0].refs[0] == 1 && vi_layers[0].refs[1] == 0);

    payload[2] = 1;
    memset(&resp, 0, sizeof resp);
    vi_binder_driver(NULL, &req, &resp);
    assert(vi_layers[0].refs[0] == 1 && vi_layers[0].refs[1] == 1);

    payload[1] = (uint32_t)-1;
    memset(&resp, 0, sizeof resp);
    vi_binder_driver(NULL, &req, &resp);
    assert(vi_layers[0].refs[1] == 0);
    payload[2] = 0;
    memset(&resp, 0, sizeof resp);
    vi_binder_driver(NULL, &req, &resp);
    assert(vi_layers[0].refs[0] == 0);
    assert(!vi_binder_adjust_refcount(binder_id, -1, 0));
    vi_reset();
}

static void check_vi_binder_native_handle_service(void) {
    vi_reset();
    vi_display_open = true;
    uint64_t layer_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    uint32_t binder_id = 0;
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));
    assert(vi_layers[0].buffer_wait_handle != 0);

    uint32_t handle = 0;
    assert(!vi_binder_get_native_handle(binder_id, 0x0f, &handle));
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(!vi_binder_get_native_handle(binder_id, 0x0f, &handle));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));
    assert(!vi_binder_get_native_handle(0, 0x0f, &handle));
    assert(!vi_binder_get_native_handle(binder_id, 0x0e, &handle));
    assert(!vi_binder_get_native_handle(binder_id, 0x0f, NULL));
    assert(vi_binder_get_native_handle(binder_id, 0x0f, &handle));
    assert(handle == vi_layers[0].buffer_wait_handle);

    uint32_t payload[2] = {binder_id, 0x0f};
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 2;
    req.data = (const uint8_t *)payload;
    req.data_size = sizeof payload;
    vi_binder_driver(NULL, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0 && resp.ncopy == 1);
    assert(resp.copy_handles[0] == handle);
    vi_reset();
}

#define VI_CONNECT_PARCEL_SIZE 108u
#define VI_QUERY_PARCEL_SIZE 100u
#define VI_DEQUEUE_PARCEL_SIZE 116u
#define VI_REQUEST_BUFFER_PARCEL_SIZE 100u
#define VI_REQUEST_BUFFER_REPLY_SIZE 396u
#define VI_PREALLOCATED_PARCEL_SIZE 476u

static void fill_vi_connect_parcel(uint8_t parcel[VI_CONNECT_PARCEL_SIZE],
                                   uint32_t enable_listener, uint32_t api,
                                   uint32_t producer_controlled_by_app) {
    memset(parcel, 0, VI_CONNECT_PARCEL_SIZE);
    uint32_t header[4] = {92, 16, 0, 108};
    memcpy(parcel, header, sizeof header);
    uint32_t token_tag = 0x100, token_len = 34;
    memcpy(parcel + 16, &token_tag, sizeof token_tag);
    memcpy(parcel + 20, &token_len, sizeof token_len);
    static const char token[] = "android.gui.IGraphicBufferProducer";
    assert(sizeof token - 1 == token_len);
    for (size_t i = 0; i < sizeof token; i++) {
        uint16_t character = (uint8_t)token[i];
        memcpy(parcel + 24 + 2 * i, &character, sizeof character);
    }
    memcpy(parcel + 96, &enable_listener, sizeof enable_listener);
    memcpy(parcel + 100, &api, sizeof api);
    memcpy(parcel + 104, &producer_controlled_by_app, sizeof producer_controlled_by_app);
}

static void fill_vi_query_parcel(uint8_t parcel[VI_QUERY_PARCEL_SIZE], uint32_t what) {
    memset(parcel, 0, VI_QUERY_PARCEL_SIZE);
    uint32_t header[4] = {84, 16, 0, 100};
    memcpy(parcel, header, sizeof header);
    uint32_t token_tag = 0x100, token_len = 34;
    memcpy(parcel + 16, &token_tag, sizeof token_tag);
    memcpy(parcel + 20, &token_len, sizeof token_len);
    static const char token[] = "android.gui.IGraphicBufferProducer";
    assert(sizeof token - 1 == token_len);
    for (size_t i = 0; i < sizeof token; i++) {
        uint16_t character = (uint8_t)token[i];
        memcpy(parcel + 24 + 2 * i, &character, sizeof character);
    }
    memcpy(parcel + 96, &what, sizeof what);
}

static void fill_vi_dequeue_parcel(uint8_t parcel[VI_DEQUEUE_PARCEL_SIZE],
                                   uint32_t async, uint32_t width, uint32_t height,
                                   uint32_t format, uint32_t usage) {
    memset(parcel, 0, VI_DEQUEUE_PARCEL_SIZE);
    uint32_t header[4] = {100, 16, 0, 116};
    memcpy(parcel, header, sizeof header);
    uint32_t token_tag = 0x100, token_len = 34;
    memcpy(parcel + 16, &token_tag, sizeof token_tag);
    memcpy(parcel + 20, &token_len, sizeof token_len);
    static const char token[] = "android.gui.IGraphicBufferProducer";
    assert(sizeof token - 1 == token_len);
    for (size_t i = 0; i < sizeof token; i++) {
        uint16_t character = (uint8_t)token[i];
        memcpy(parcel + 24 + 2 * i, &character, sizeof character);
    }
    memcpy(parcel + 96, &async, sizeof async);
    memcpy(parcel + 100, &width, sizeof width);
    memcpy(parcel + 104, &height, sizeof height);
    memcpy(parcel + 108, &format, sizeof format);
    memcpy(parcel + 112, &usage, sizeof usage);
}

static void fill_vi_request_buffer_parcel(uint8_t parcel[VI_REQUEST_BUFFER_PARCEL_SIZE],
                                          uint32_t slot) {
    memset(parcel, 0, VI_REQUEST_BUFFER_PARCEL_SIZE);
    uint32_t header[4] = {84, 16, 0, 100};
    memcpy(parcel, header, sizeof header);
    uint32_t token_tag = 0x100, token_len = 34;
    memcpy(parcel + 16, &token_tag, sizeof token_tag);
    memcpy(parcel + 20, &token_len, sizeof token_len);
    static const char token[] = "android.gui.IGraphicBufferProducer";
    assert(sizeof token - 1 == token_len);
    for (size_t i = 0; i < sizeof token; i++) {
        uint16_t character = (uint8_t)token[i];
        memcpy(parcel + 24 + 2 * i, &character, sizeof character);
    }
    memcpy(parcel + 96, &slot, sizeof slot);
}

static void fill_vi_preallocated_parcel(uint8_t parcel[VI_PREALLOCATED_PARCEL_SIZE],
                                        uint32_t slot, uint32_t nvmap_id, uint32_t offset) {
    uint32_t w[VI_PREALLOCATED_PARCEL_SIZE / 4];
    memset(w, 0, sizeof w);
    w[0] = 460;
    w[1] = 16;
    w[2] = 0;
    w[3] = 476;
    w[4] = 0x100;
    w[5] = 34;
    static const char token[] = "android.gui.IGraphicBufferProducer";
    assert(sizeof token - 1 == 34);
    for (size_t i = 0; i < sizeof token; i++) {
        uint16_t character = (uint8_t)token[i];
        memcpy((uint8_t *)(w + 6) + 2 * i, &character, sizeof character);
    }
    uint32_t *args = w + 24;
    args[0] = slot;
    args[1] = 1;
    args[2] = 364;
    args[3] = 0;
    uint32_t *graphic = args + 4;
    graphic[0] = 0x47424652;
    graphic[1] = 1920;
    graphic[2] = 1080;
    graphic[3] = 1920;
    graphic[4] = 1;
    graphic[5] = 0xb00;
    graphic[6] = 42;
    graphic[7] = 0;
    graphic[8] = 0;
    graphic[9] = 81;
    uint32_t *native = graphic + 10;
    native[0] = 0xffffffffu;
    native[1] = nvmap_id;
    native[2] = 0;
    native[3] = 0xdaffcaffu;
    native[4] = 42;
    native[5] = 0;
    native[6] = 0xb00;
    native[7] = 1;
    native[8] = 1;
    native[9] = 1920;
    native[10] = 0x870000;
    native[11] = 1;
    native[12] = 0;
    uint32_t *plane = native + 13;
    plane[0] = 1920;
    plane[1] = 1080;
    plane[2] = 0x00532120u;
    plane[3] = 1;
    plane[4] = 3;
    plane[5] = 7680;
    plane[6] = nvmap_id;
    plane[7] = offset;
    plane[8] = 0xfe;
    plane[9] = 4;
    plane[10] = 0;
    plane[11] = 0;
    plane[12] = 0;
    plane[13] = 0x80000000u;
    plane[14] = 0x870000;
    plane[15] = 0;
    plane[66] = 0x40019540u;
    plane[67] = 0x00000072u;
    memcpy(parcel, w, sizeof w);
}

static ViQueueInput valid_vi_queue_input(void) {
    return (ViQueueInput){
        .timestamp = {0x11111111u, 0x22222222u},
        .auto_timestamp = 0,
        .crop = {0, 0, 0, 0},
        .scaling_mode = 0,
        .transform = 0,
        .sticky_transform = VI_QUEUE_STICKY_TRANSFORM,
        .async = 0,
        .swap_interval = 2u,
        .fence_count = 1,
        .fences = {{12, 14245}},
    };
}

static void fill_vi_queue_parcel(uint8_t parcel[VI_QUEUE_PARCEL_SIZE],
                                  uint32_t slot, const ViQueueInput *input) {
    memset(parcel, 0, VI_QUEUE_PARCEL_SIZE);
    uint32_t header[4] = {176, 16, 0, 192};
    memcpy(parcel, header, sizeof header);
    uint32_t token_tag = 0x100, token_len = 34;
    memcpy(parcel + 16, &token_tag, sizeof token_tag);
    memcpy(parcel + 20, &token_len, sizeof token_len);
    static const char token[] = "android.gui.IGraphicBufferProducer";
    assert(sizeof token - 1 == token_len);
    for (size_t i = 0; i < sizeof token; i++) {
        uint16_t character = (uint8_t)token[i];
        memcpy(parcel + 24 + 2 * i, &character, sizeof character);
    }
    uint32_t flat[3] = {slot, (uint32_t)sizeof *input, 0};
    memcpy(parcel + 96, flat, sizeof flat);
    memcpy(parcel + 108, input, sizeof *input);
}

static void set_valid_queue_slot(ViBufferSlot *slot) {
    *slot = (ViBufferSlot){
        .used = true,
        .nvmap_id = 7,
        .offset = 0,
        .size = 0x870000,
        .pitch = 7680,
        .width = 1920,
        .height = 1080,
        .format = 1,
        .usage = 0xb00,
        .kind = 0xfe,
        .block_height_log2 = 4,
        .dequeued = true,
    };
}

static void reset_queue_test_stubs(void) {
    test_display_fences_calls = 0;
    test_display_fences_result = 0;
    test_present_calls = 0;
    test_present_result = 1;
    test_present_client = NULL;
    test_present_session = 0;
    test_present_handle = 0;
    test_present_offset = 0;
    test_present_size = 0;
    memset(&test_present_layout, 0, sizeof test_present_layout);
    memset(&test_present_params, 0, sizeof test_present_params);
    memset(test_present_fences, 0, sizeof test_present_fences);
    test_present_fence_count = 0;
    test_present_out = NULL;
    test_present_out_pixels = 0;
    test_presenter_submit_calls = 0;
    test_presenter_submit_result = 1;
    test_presenter_submit_pixels = 0;
    test_presenter_submit_first = 0;
    test_presenter_queue_index = UINT32_MAX;
    test_presenter_timing_enabled = 0;
    test_presenter_worker_count = 0;
    test_presenter_worker_cpu_ns = 0;
    test_presenter_worker_top_handle = 0;
    test_presenter_worker_top_entry = 0;
    test_presenter_worker_top_cpu_ns = 0;
    test_presenter_client_ns = 0;
    test_worker_snapshot_count = 0;
    memset(test_worker_snapshot, 0, sizeof test_worker_snapshot);
}

static void setup_queue_service(uint32_t *out_binder, KEvent *event,
                                ProbeSession *state, Service *service) {
    vi_reset();
    vi_display_open = true;
    uint64_t layer_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    uint32_t binder = 0;
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder));
    vi_layers[0].buffer_wait_event = event;
    assert(vi_binder_adjust_refcount(binder, 1, 0));
    assert(vi_binder_adjust_refcount(binder, 1, 1));
    uint8_t connect[VI_CONNECT_PARCEL_SIZE], reply[0x100];
    fill_vi_connect_parcel(connect, 0, 1, 0);
    assert(vi_binder_connect(binder, 10, 0, connect, sizeof connect,
                             reply, sizeof reply));
    *state = (ProbeSession){
        .client = (lf_client *)(uintptr_t)0x1000,
        .token = 0x1234,
        .initialized = true,
        .owner = getpid(),
    };
    *service = (Service){.state = state};
    test_nvmap_client = state->client;
    test_nvmap_session = state->token;
    test_nvmap_handle = 7;
    test_nvmap_size = 0x10e0000u;
    test_nvmap_backed = true;
    active_service = service;
    event->signaled = false;
    set_valid_queue_slot(&vi_layers[0].slots[0]);
    reset_queue_test_stubs();
    *out_binder = binder;
}

static void teardown_queue_service(void) {
    active_service = NULL;
    vi_reset();
    test_nvmap_backed = true;
    test_present_result = 1;
    test_presenter_submit_result = 1;
}

static void check_queue_buffer_failure(uint32_t binder_id, uint32_t transaction_id,
                                       uint32_t flags, const uint8_t *input,
                                       size_t input_size, uint8_t *reply,
                                       size_t reply_size, KEvent *event,
                                       const ViBufferSlot *expected_slot) {
    uint8_t before[0x100];
    if (reply) memset(reply, 0xcc, sizeof before);
    if (reply) memcpy(before, reply, sizeof before);
    event->signaled = false;
    uint32_t slot = UINT32_MAX;
    ViQueueInput decoded = {0};
    assert(!vi_binder_queue_buffer(binder_id, transaction_id, flags, input,
                                   input_size, reply, reply_size, &slot, &decoded, NULL));
    assert(slot == UINT32_MAX && decoded.sticky_transform == 0);
    if (reply) assert(!memcmp(reply, before, sizeof before));
    assert(!event->signaled);
    assert(!memcmp(&vi_layers[0].slots[0], expected_slot, sizeof *expected_slot));
}

static void check_queue_layout_failure(uint32_t binder_id, const uint8_t *parcel,
                                       uint8_t *reply, KEvent *event,
                                       ViBufferSlot *slot) {
    ViBufferSlot expected = *slot;
    int present_calls = test_present_calls;
    check_queue_buffer_failure(binder_id, 7, 0, parcel, VI_QUEUE_PARCEL_SIZE,
                               reply, 0x100, event, &expected);
    assert(test_present_calls == present_calls);
    *slot = expected;
}

static void check_vi_binder_transact_service(void) {
    vi_reset();
    vi_display_open = true;
    uint64_t layer_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    uint32_t binder_id = 0;
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));

    uint8_t parcel[VI_CONNECT_PARCEL_SIZE];
    uint8_t reply[0x1000];
    fill_vi_connect_parcel(parcel, 0, 1, 0);
    assert(!vi_binder_connect(binder_id, 10, 0, parcel, sizeof parcel, reply, sizeof reply));

    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));
    static const struct { size_t offset; uint32_t value; } bad_words[] = {
        {0, 91}, {0, 93}, {4, 15}, {8, 4}, {12, 107}, {16, 0x101},
        {20, 33}, {20, 35}, {96, 1}, {100, 0}, {100, 5}, {104, 2},
    };
    for (unsigned i = 0; i < sizeof bad_words / sizeof *bad_words; i++) {
        uint8_t bad[VI_CONNECT_PARCEL_SIZE];
        memcpy(bad, parcel, sizeof bad);
        memcpy(bad + bad_words[i].offset, &bad_words[i].value, sizeof bad_words[i].value);
        assert(!vi_binder_connect(binder_id, 10, 0, bad, sizeof bad, reply, sizeof reply));
        assert(vi_layers[0].connected_api == 0);
    }
    uint8_t bad[VI_CONNECT_PARCEL_SIZE];
    memcpy(bad, parcel, sizeof bad);
    bad[24 + 2 * 7] ^= 1;
    assert(!vi_binder_connect(binder_id, 10, 0, bad, sizeof bad, reply, sizeof reply));
    memcpy(bad, parcel, sizeof bad);
    bad[94] = 1;
    assert(!vi_binder_connect(binder_id, 10, 0, bad, sizeof bad, reply, sizeof reply));
    assert(!vi_binder_connect(binder_id, 9, 0, parcel, sizeof parcel, reply, sizeof reply));
    assert(!vi_binder_connect(binder_id, 10, 1, parcel, sizeof parcel, reply, sizeof reply));
    assert(!vi_binder_connect(binder_id, 10, 0, parcel, sizeof parcel - 1, reply, sizeof reply));
    assert(!vi_binder_connect(binder_id, 10, 0, parcel, sizeof parcel, reply, 35));
    assert(!vi_binder_connect(binder_id + 1, 10, 0, parcel, sizeof parcel, reply, sizeof reply));
    assert(vi_layers[0].connected_api == 0);

    memset(reply, 0xcc, sizeof reply);
    assert(vi_binder_connect(binder_id, 10, 0, parcel, sizeof parcel, reply, sizeof reply));
    uint32_t expected[9] = {20, 16, 0, 36, 1280, 720, 0, 0, 0};
    assert(!memcmp(reply, expected, sizeof expected));
    assert(reply[sizeof expected] == 0xcc);
    assert(vi_layers[0].connected_api == 1 && vi_layers[0].producer_controlled_by_app == 0);
    assert(!vi_binder_connect(binder_id, 10, 0, parcel, sizeof parcel, reply, sizeof reply));

    vi_reset();
    vi_display_open = true;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));
    uint8_t service_reply[0x1000];
    memset(service_reply, 0xcc, sizeof service_reply);
    uint32_t command[4] = {binder_id, 10, 0, 0};
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 3;
    req.data = (const uint8_t *)command;
    req.data_size = sizeof command;
    req.nx = req.na = req.nb = req.nc = 1;
    req.x[0].addr = (uintptr_t)parcel;
    req.x[0].size = sizeof parcel;
    req.c[0].addr = (uintptr_t)service_reply;
    req.c[0].size = sizeof service_reply;
    vi_binder_driver(NULL, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0 && resp.ncopy == 0);
    assert(!memcmp(service_reply, expected, sizeof expected));
    assert(service_reply[sizeof expected] == 0xcc);
    assert(vi_layers[0].connected_api == 1);
    vi_reset();
}

static void check_vi_binder_query_service(void) {
    vi_reset();
    vi_display_open = true;
    uint64_t layer_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    uint32_t binder_id = 0;
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));

    uint8_t parcel[VI_QUERY_PARCEL_SIZE];
    uint8_t reply[0x1000];
    fill_vi_query_parcel(parcel, 0);
    assert(!vi_binder_query(binder_id, 9, 0, parcel, sizeof parcel, reply, sizeof reply, NULL, NULL));
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));

    static const struct { uint32_t what, value; } queries[] = {
        {0, 1280}, {1, 720}, {2, 1}, {3, 0}, {9, 0}, {10, 0}, {11, 0},
    };
    for (unsigned i = 0; i < sizeof queries / sizeof *queries; i++) {
        fill_vi_query_parcel(parcel, queries[i].what);
        memset(reply, 0xcc, sizeof reply);
        uint32_t what = 0, value = 0;
        assert(vi_binder_query(binder_id, 9, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &what, &value));
        assert(what == queries[i].what && value == queries[i].value);
        uint32_t expected[6] = {8, 16, 0, 24, queries[i].value, 0};
        assert(!memcmp(reply, expected, sizeof expected));
        assert(reply[sizeof expected] == 0xcc);
    }

    static const uint32_t bad_whats[] = {4, 5, 6, 7, 8, 12, 13, UINT32_MAX};
    for (unsigned i = 0; i < sizeof bad_whats / sizeof *bad_whats; i++) {
        fill_vi_query_parcel(parcel, bad_whats[i]);
        assert(!vi_binder_query(binder_id, 9, 0, parcel, sizeof parcel, reply, sizeof reply,
                                NULL, NULL));
    }

    fill_vi_query_parcel(parcel, 0);
    static const struct { size_t offset; uint32_t value; } bad_words[] = {
        {0, 83}, {0, 85}, {4, 15}, {8, 4}, {12, 99}, {16, 0x101},
        {20, 33}, {20, 35}, {96, 4},
    };
    for (unsigned i = 0; i < sizeof bad_words / sizeof *bad_words; i++) {
        uint8_t bad[VI_QUERY_PARCEL_SIZE];
        memcpy(bad, parcel, sizeof bad);
        memcpy(bad + bad_words[i].offset, &bad_words[i].value, sizeof bad_words[i].value);
        assert(!vi_binder_query(binder_id, 9, 0, bad, sizeof bad, reply, sizeof reply,
                                NULL, NULL));
    }
    uint8_t bad[VI_QUERY_PARCEL_SIZE];
    memcpy(bad, parcel, sizeof bad);
    bad[24 + 2 * 7] ^= 1;
    assert(!vi_binder_query(binder_id, 9, 0, bad, sizeof bad, reply, sizeof reply, NULL, NULL));
    memcpy(bad, parcel, sizeof bad);
    bad[94] = 1;
    assert(!vi_binder_query(binder_id, 9, 0, bad, sizeof bad, reply, sizeof reply, NULL, NULL));
    assert(!vi_binder_query(binder_id, 10, 0, parcel, sizeof parcel, reply, sizeof reply,
                            NULL, NULL));
    assert(!vi_binder_query(binder_id, 9, 1, parcel, sizeof parcel, reply, sizeof reply,
                            NULL, NULL));
    assert(!vi_binder_query(binder_id, 9, 0, parcel, sizeof parcel - 1, reply, sizeof reply,
                            NULL, NULL));
    assert(!vi_binder_query(binder_id, 9, 0, parcel, sizeof parcel, reply, 23, NULL, NULL));
    assert(!vi_binder_query(binder_id + 1, 9, 0, parcel, sizeof parcel, reply, sizeof reply,
                            NULL, NULL));
    assert(!vi_binder_query(0, 9, 0, parcel, sizeof parcel, reply, sizeof reply, NULL, NULL));

    vi_reset();
    vi_display_open = true;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));
    fill_vi_query_parcel(parcel, 0);
    uint8_t service_reply[0x1000];
    memset(service_reply, 0xcc, sizeof service_reply);
    uint32_t command[4] = {binder_id, 9, 0, 0};
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 3;
    req.data = (const uint8_t *)command;
    req.data_size = sizeof command;
    req.nx = req.na = req.nb = req.nc = 1;
    req.x[0].addr = (uintptr_t)parcel;
    req.x[0].size = sizeof parcel;
    req.c[0].addr = (uintptr_t)service_reply;
    req.c[0].size = sizeof service_reply;
    vi_binder_driver(NULL, &req, &resp);
    uint32_t expected[6] = {8, 16, 0, 24, 1280, 0};
    assert(resp.result == 0 && resp.data_size == 0 && resp.ncopy == 0);
    assert(!memcmp(service_reply, expected, sizeof expected));
    assert(service_reply[sizeof expected] == 0xcc);
    vi_reset();
}

static void check_vi_binder_dequeue_service(void) {
    vi_reset();
    vi_display_open = true;
    uint64_t layer_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    uint32_t binder_id = 0;
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));
    for (unsigned i = 0; i < 2; i++) {
        vi_layers[0].slots[i] = (ViBufferSlot){
            .used = true,
            .nvmap_id = 7,
            .offset = i * 0x870000u,
            .size = 0x870000u,
            .pitch = 7680,
            .width = 1920,
            .height = 1080,
            .format = 1,
            .usage = 0xb00,
            .block_height_log2 = 4,
        };
    }

    uint8_t parcel[VI_DEQUEUE_PARCEL_SIZE];
    uint8_t reply[0x100];
    fill_vi_dequeue_parcel(parcel, 1, 1920, 1080, 0, 0x300);
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    uint8_t connect[VI_CONNECT_PARCEL_SIZE];
    fill_vi_connect_parcel(connect, 0, 1, 0);
    assert(vi_binder_connect(binder_id, 10, 0, connect, sizeof connect,
                             reply, sizeof reply));

    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, NULL, sizeof parcel,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     NULL, sizeof reply, NULL));
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     reply, VI_DEQUEUE_REPLY_SIZE - 1, NULL));
    assert(!vi_binder_dequeue_buffer(binder_id, 4, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 1, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel - 1,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_dequeue_buffer(binder_id + 1, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_dequeue_buffer(0, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));

    fill_vi_dequeue_parcel(parcel, 2, 1920, 1080, 1, 0xb00);
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    fill_vi_dequeue_parcel(parcel, 1, 1280, 720, 0, 0x300);
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    fill_vi_dequeue_parcel(parcel, 1, 1920, 720, 0, 0x300);
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    fill_vi_dequeue_parcel(parcel, 1, 1920, 1080, 4, 0x300);
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    fill_vi_dequeue_parcel(parcel, 1, 1920, 1080, 0, 0xb01);
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    assert(!vi_layers[0].slots[0].dequeued && !vi_layers[0].slots[1].dequeued);

    fill_vi_dequeue_parcel(parcel, 1, 1920, 1080, 0, 0x300);
    static const struct { size_t offset; uint32_t value; } bad_words[] = {
        {0, 99}, {0, 101}, {4, 15}, {8, 4}, {12, 115}, {16, 0x101},
        {20, 33}, {20, 35}, {96, 2},
    };
    for (unsigned i = 0; i < sizeof bad_words / sizeof *bad_words; i++) {
        uint8_t bad[VI_DEQUEUE_PARCEL_SIZE];
        memcpy(bad, parcel, sizeof bad);
        memcpy(bad + bad_words[i].offset, &bad_words[i].value,
               sizeof bad_words[i].value);
        assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, bad, sizeof bad,
                                         reply, sizeof reply, NULL));
    }
    uint8_t bad[VI_DEQUEUE_PARCEL_SIZE];
    memcpy(bad, parcel, sizeof bad);
    bad[24 + 2 * 7] ^= 1;
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, bad, sizeof bad,
                                     reply, sizeof reply, NULL));
    memcpy(bad, parcel, sizeof bad);
    bad[94] = 1;
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, bad, sizeof bad,
                                     reply, sizeof reply, NULL));
    assert(!vi_layers[0].slots[0].dequeued && !vi_layers[0].slots[1].dequeued);

    vi_layers[0].refs[1] = 0;
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    vi_layers[0].refs[1] = 1;

    uint32_t expected[18] = {[0] = 56, [1] = 16, [3] = 72, [4] = 0, [5] = 1, [6] = 36};
    memset(reply, 0xcc, sizeof reply);
    uint32_t slot = UINT32_MAX;
    assert(vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                    reply, sizeof reply, &slot));
    assert(slot == 0);
    assert(!memcmp(reply, expected, sizeof expected));
    assert(reply[sizeof expected] == 0xcc);
    assert(vi_layers[0].slots[0].dequeued && !vi_layers[0].slots[1].dequeued);
    assert(vi_layers[0].next_slot == 1);

    fill_vi_dequeue_parcel(parcel, 0, 1920, 1080, 1, 0xb00);
    memset(reply, 0xcc, sizeof reply);
    slot = UINT32_MAX;
    assert(vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                    reply, sizeof reply, &slot));
    assert(slot == 1);
    expected[4] = 1;
    assert(!memcmp(reply, expected, sizeof expected));
    assert(reply[sizeof expected] == 0xcc);
    assert(vi_layers[0].slots[1].dequeued && vi_layers[0].next_slot == 2);

    memset(reply, 0xcc, sizeof reply);
    assert(!vi_binder_dequeue_buffer(binder_id, 3, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, &slot));
    assert(reply[0] == 0xcc);

    vi_reset();
    vi_display_open = true;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));
    vi_layers[0].slots[0] = (ViBufferSlot){
        .used = true,
        .nvmap_id = 7,
        .size = 0x870000,
        .pitch = 7680,
        .width = 1920,
        .height = 1080,
        .format = 1,
        .usage = 0xb00,
        .block_height_log2 = 4,
    };
    fill_vi_connect_parcel(connect, 0, 1, 0);
    assert(vi_binder_connect(binder_id, 10, 0, connect, sizeof connect,
                             reply, sizeof reply));
    fill_vi_dequeue_parcel(parcel, 1, 1920, 1080, 0, 0x300);
    uint8_t service_reply[0x100];
    memset(service_reply, 0xcc, sizeof service_reply);
    uint32_t command[4] = {binder_id, 3, 0, 0};
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 3;
    req.data = (const uint8_t *)command;
    req.data_size = sizeof command;
    req.nx = req.na = req.nb = req.nc = 1;
    req.x[0].addr = (uintptr_t)parcel;
    req.x[0].size = sizeof parcel;
    req.c[0].addr = (uintptr_t)service_reply;
    req.c[0].size = sizeof service_reply;
    vi_binder_driver(NULL, &req, &resp);
    expected[4] = 0;
    assert(resp.result == 0 && resp.data_size == 0 && resp.ncopy == 0);
    assert(!memcmp(service_reply, expected, sizeof expected));
    assert(service_reply[sizeof expected] == 0xcc);
    vi_reset();
}

static void check_vi_queue_parcel(void) {
    uint8_t parcel[VI_QUEUE_PARCEL_SIZE];
    ViQueueInput input = valid_vi_queue_input();
    fill_vi_queue_parcel(parcel, 5, &input);
    ViQueueInput decoded;
    uint32_t slot;
    assert(vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));
    assert(slot == 5 && decoded.timestamp[1] == 0x22222222u &&
           decoded.fence_count == 1 && decoded.fences[0][1] == 14245);

    fill_vi_queue_parcel(parcel, 63, &input);
    assert(vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded) && slot == 63);
    fill_vi_queue_parcel(parcel, 64, &input);
    assert(!vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));

    fill_vi_queue_parcel(parcel, 5, &input);
    uint32_t flat[3];
    memcpy(flat, parcel + 96, sizeof flat);
    flat[1]--;
    memcpy(parcel + 96, flat, sizeof flat);
    assert(!vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));
    flat[1] += 2;
    memcpy(parcel + 96, flat, sizeof flat);
    assert(!vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));

    input.fence_count = 4;
    fill_vi_queue_parcel(parcel, 5, &input);
    assert(vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));
    input.fence_count = 5;
    fill_vi_queue_parcel(parcel, 5, &input);
    assert(!vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));

    input = valid_vi_queue_input();
    input.auto_timestamp = 1;
    fill_vi_queue_parcel(parcel, 5, &input);
    assert(vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));
    input.auto_timestamp = 2;
    fill_vi_queue_parcel(parcel, 5, &input);
    assert(!vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));

    input = valid_vi_queue_input();
    input.async = 1;
    fill_vi_queue_parcel(parcel, 5, &input);
    assert(vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));
    input.async = 2;
    fill_vi_queue_parcel(parcel, 5, &input);
    assert(!vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));

    input = valid_vi_queue_input();
    input.scaling_mode = 4;
    fill_vi_queue_parcel(parcel, 5, &input);
    assert(vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));
    input.scaling_mode = 5;
    fill_vi_queue_parcel(parcel, 5, &input);
    assert(!vi_parcel_read_queue(parcel, sizeof parcel, &slot, &decoded));

    input = valid_vi_queue_input();
    fill_vi_queue_parcel(parcel, 5, &input);
    uint8_t bad[VI_QUEUE_PARCEL_SIZE];
    memcpy(bad, parcel, sizeof bad);
    bad[24 + 2 * 7] ^= 1;
    assert(!vi_parcel_read_queue(bad, sizeof bad, &slot, &decoded));
    memcpy(bad, parcel, sizeof bad);
    bad[3] = 191;
    assert(!vi_parcel_read_queue(bad, sizeof bad, &slot, &decoded));
    assert(!vi_parcel_read_queue(parcel, sizeof parcel - 1, &slot, &decoded));
}

static void check_vi_binder_queue_validation(void) {
    KEvent event = {.type = KOBJ_EVENT};
    ProbeSession state;
    Service service;
    uint32_t binder = 0;
    setup_queue_service(&binder, &event, &state, &service);

    uint8_t parcel[VI_QUEUE_PARCEL_SIZE], reply[0x100];
    ViQueueInput input = valid_vi_queue_input();
    fill_vi_queue_parcel(parcel, 0, &input);
    ViBufferSlot valid_slot = vi_layers[0].slots[0];

    check_queue_buffer_failure(0, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    check_queue_buffer_failure(binder + 1, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    check_queue_buffer_failure(binder, 8, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    check_queue_buffer_failure(binder, 7, 1, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    check_queue_buffer_failure(binder, 7, 0, NULL, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel - 1, reply, sizeof reply,
                               &event, &valid_slot);
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply,
                               VI_QUEUE_REPLY_SIZE - 1, &event, &valid_slot);
    event.signaled = false;
    uint32_t slot = UINT32_MAX;
    ViQueueInput decoded = {0};
    assert(!vi_binder_queue_buffer(binder, 7, 0, parcel, sizeof parcel, NULL,
                                   VI_QUEUE_REPLY_SIZE, &slot, &decoded, NULL));
    assert(slot == UINT32_MAX && !event.signaled);
    assert(!memcmp(&vi_layers[0].slots[0], &valid_slot, sizeof valid_slot));

    vi_layers[0].refs[1] = 0;
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    vi_layers[0].refs[1] = 1;
    vi_layers[0].connected_api = 0;
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    vi_layers[0].connected_api = 1;

    input = valid_vi_queue_input();
    input.fence_count = 5;
    fill_vi_queue_parcel(parcel, 0, &input);
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    fill_vi_queue_parcel(parcel, 64, &input);
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    input = valid_vi_queue_input();
    fill_vi_queue_parcel(parcel, 0, &input);
    parcel[24 + 2 * 7] ^= 1;
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    fill_vi_queue_parcel(parcel, 0, &input);
    assert(test_present_calls == 0);

    ViBufferSlot bad_slots[13];
    for (unsigned i = 0; i < sizeof bad_slots / sizeof *bad_slots; i++) bad_slots[i] = valid_slot;
    bad_slots[0].used = false;
    bad_slots[1].dequeued = false;
    bad_slots[2].width = 1919;
    bad_slots[3].width = 1921;
    bad_slots[4].height = 1079;
    bad_slots[5].height = 1081;
    bad_slots[6].format = 0;
    bad_slots[7].pitch = 7679;
    bad_slots[8].kind = 0xfd;
    bad_slots[9].block_height_log2 = 3;
    bad_slots[10].block_height_log2 = 5;
    bad_slots[11].size = 0x86f000;
    bad_slots[12].size = 0x870004;
    for (unsigned i = 0; i < sizeof bad_slots / sizeof *bad_slots; i++) {
        vi_layers[0].slots[0] = bad_slots[i];
        check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                                   &event, &bad_slots[i]);
    }

    ViQueueInput bad_params[18];
    for (unsigned i = 0; i < sizeof bad_params / sizeof *bad_params; i++) bad_params[i] = input;
    for (unsigned i = 0; i < 4; i++) bad_params[i].crop[i] = 1;
    bad_params[4].scaling_mode = 1;
    bad_params[5].scaling_mode = 4;
    bad_params[6].transform = 1;
    bad_params[7].sticky_transform = 0;
    bad_params[8].sticky_transform = 7;
    bad_params[9].swap_interval = 0;
    bad_params[10].swap_interval = 5;
    bad_params[11].fence_count = 5;
    bad_params[12].auto_timestamp = 2;
    bad_params[13].async = 2;
    bad_params[14].crop[2] = VI_PREALLOCATED_WIDTH - 1;
    bad_params[14].crop[3] = VI_PREALLOCATED_HEIGHT;
    bad_params[15].crop[2] = VI_PREALLOCATED_WIDTH;
    bad_params[15].crop[3] = VI_PREALLOCATED_HEIGHT - 1;
    bad_params[16].swap_interval = UINT32_MAX;
    bad_params[17].crop[2] = 1280;  // handheld mode needs LANDFALL_PRESENT=direct
    bad_params[17].crop[3] = 720;
    for (unsigned i = 0; i < sizeof bad_params / sizeof *bad_params; i++) {
        fill_vi_queue_parcel(parcel, 0, &bad_params[i]);
        vi_layers[0].slots[0] = valid_slot;
        check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                                   &event, &valid_slot);
    }
    assert(test_present_calls == 0);

    reset_queue_test_stubs();
    ViQueueInput full_crop = valid_vi_queue_input();
    full_crop.crop[2] = VI_PREALLOCATED_WIDTH;
    full_crop.crop[3] = VI_PREALLOCATED_HEIGHT;
    fill_vi_queue_parcel(parcel, 0, &full_crop);
    vi_layers[0].slots[0] = valid_slot;
    memset(reply, 0xcc, sizeof reply);
    uint32_t full_slot = UINT32_MAX;
    ViQueueInput full_decoded = {0};
    assert(vi_binder_queue_buffer(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                                  &full_slot, &full_decoded, NULL));
    assert(full_slot == 0);
    assert(full_decoded.crop[0] == 0 && full_decoded.crop[1] == 0 &&
           full_decoded.crop[2] == VI_PREALLOCATED_WIDTH &&
           full_decoded.crop[3] == VI_PREALLOCATED_HEIGHT);
    assert(test_present_calls == 1 && test_present_params.crop[0] == 0 &&
           test_present_params.crop[1] == 0 &&
           test_present_params.crop[2] == VI_PREALLOCATED_WIDTH &&
           test_present_params.crop[3] == VI_PREALLOCATED_HEIGHT);
    assert(vi_layers[0].slots[0].dequeued && !event.signaled);
    reset_queue_test_stubs();

    for (uint32_t swap_interval = 1; swap_interval <= 4; swap_interval++) {
        reset_queue_test_stubs();
        ViQueueInput swap_input = valid_vi_queue_input();
        swap_input.swap_interval = swap_interval;
        fill_vi_queue_parcel(parcel, 0, &swap_input);
        vi_layers[0].slots[0] = valid_slot;
        memset(reply, 0xcc, sizeof reply);
        uint32_t swap_slot = UINT32_MAX;
        ViQueueInput swap_decoded = {0};
        assert(vi_binder_queue_buffer(binder, 7, 0, parcel, sizeof parcel, reply,
                                      sizeof reply, &swap_slot, &swap_decoded, NULL));
        assert(swap_slot == 0 && swap_decoded.swap_interval == swap_interval);
        assert(test_present_calls == 1 && test_present_params.swap_interval == swap_interval);
        assert(vi_layers[0].slots[0].dequeued && !event.signaled);
    }
    reset_queue_test_stubs();

    fill_vi_queue_parcel(parcel, 0, &input);
    vi_layers[0].slots[0] = valid_slot;
    test_nvmap_backed = false;
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    assert(test_present_calls == 0);
    test_nvmap_backed = true;

    test_present_result = 0;
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    assert(test_present_calls == 1 && test_presenter_submit_calls == 0);
    test_present_result = 1;

    reset_queue_test_stubs();
    test_presenter_submit_result = 0;
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    assert(test_present_calls == 1 && test_presenter_submit_calls == 1);
    assert(test_presenter_submit_first == 0x11223344u);

    reset_queue_test_stubs();
    active_service = NULL;
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    active_service = &service;
    assert(test_present_calls == 0);

    atomic_store_explicit(&probe_closing, true, memory_order_release);
    check_queue_buffer_failure(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                               &event, &valid_slot);
    atomic_store_explicit(&probe_closing, false, memory_order_release);
    assert(test_present_calls == 0);

    teardown_queue_service();
}

static void check_vi_binder_queue_service(void) {
    KEvent event = {.type = KOBJ_EVENT};
    ProbeSession state;
    Service service;
    uint32_t binder = 0;
    setup_queue_service(&binder, &event, &state, &service);

    uint8_t parcel[VI_QUEUE_PARCEL_SIZE], reply[0x100], service_reply[0x100];
    ViQueueInput input = valid_vi_queue_input();
    fill_vi_queue_parcel(parcel, 0, &input);
    static const uint32_t expected_reply[VI_QUEUE_REPLY_SIZE / 4u] = {
        20, 16, 0, 36, 1280, 720, 0, 0, 0,
    };

    memset(reply, 0xcc, sizeof reply);
    event.signaled = false;
    uint32_t reported = UINT32_MAX;
    ViQueueInput decoded = {0};
    assert(vi_binder_queue_buffer(binder, 7, 0, parcel, sizeof parcel, reply, sizeof reply,
                                  &reported, &decoded, NULL));
    assert(reported == 0);
    assert(!memcmp(reply, expected_reply, sizeof expected_reply));
    assert(reply[sizeof expected_reply] == 0xcc);
    assert(decoded.timestamp[0] == input.timestamp[0] &&
           decoded.timestamp[1] == input.timestamp[1] &&
           decoded.auto_timestamp == input.auto_timestamp && decoded.async == input.async &&
           decoded.fence_count == 1 && decoded.fences[0][0] == 12 &&
           decoded.fences[0][1] == 14245);
    assert(test_present_calls == 1 && test_presenter_submit_calls == 1);
    assert(test_present_client == state.client && test_present_session == state.token);
    assert(test_present_handle == 7 && test_present_offset == 0 &&
           test_present_size == VI_PREALLOCATED_SIZE);
    assert(test_present_layout.width == 1920 && test_present_layout.height == 1080 &&
           test_present_layout.format == 1 && test_present_layout.pitch == 7680 &&
           test_present_layout.kind == 0xfe && test_present_layout.block_height_log2 == 4);
    assert(test_present_params.crop[0] == 0 && test_present_params.crop[1] == 0 &&
           test_present_params.crop[2] == 0 && test_present_params.crop[3] == 0 &&
           test_present_params.scaling_mode == 0 && test_present_params.transform == 0 &&
           test_present_params.sticky_transform == 8 &&
           test_present_params.swap_interval == 2);
    assert(test_present_fence_count == 1 && test_present_fences[0][0] == 12 &&
           test_present_fences[0][1] == 14245);
    assert(test_present_out && test_present_out_pixels == LANDFALL_DISPLAY_PIXELS);
    assert(test_presenter_queue_index == 0);
    assert(test_presenter_submit_pixels == LANDFALL_DISPLAY_PIXELS);
    assert(test_presenter_submit_first == 0x11223344u);
    assert(vi_layers[0].slots[0].dequeued && !event.signaled);

    memset(service_reply, 0xcc, sizeof service_reply);
    event.signaled = false;
    assert(vi_binder_queue_commit(binder, reported, (uintptr_t)service_reply, reply,
                                  VI_QUEUE_REPLY_SIZE));
    assert(!memcmp(service_reply, expected_reply, sizeof expected_reply));
    assert(service_reply[sizeof expected_reply] == 0xcc);
    assert(!vi_layers[0].slots[0].dequeued && event.signaled);

    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    uint8_t *readonly = mmap(NULL, page, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(readonly != MAP_FAILED);
    memset(readonly, 0xcc, page);
    assert(!mprotect(readonly, page, PROT_READ));
    vi_layers[0].slots[0].dequeued = true;
    event.signaled = false;
    assert(!vi_binder_queue_commit(binder, reported, (uintptr_t)readonly, reply,
                                   VI_QUEUE_REPLY_SIZE));
    for (size_t i = 0; i < VI_QUEUE_REPLY_SIZE; i++) assert(readonly[i] == 0xcc);
    assert(vi_layers[0].slots[0].dequeued && !event.signaled);
    assert(!munmap(readonly, page));

    assert(!vi_binder_queue_commit(0, reported, (uintptr_t)service_reply, reply,
                                   VI_QUEUE_REPLY_SIZE));
    assert(!vi_binder_queue_commit(binder, VI_MAX_BUFFER_SLOTS, (uintptr_t)service_reply,
                                   reply, VI_QUEUE_REPLY_SIZE));
    assert(!vi_binder_queue_commit(binder, reported, (uintptr_t)service_reply, NULL,
                                   VI_QUEUE_REPLY_SIZE));
    assert(!vi_binder_queue_commit(binder, reported, (uintptr_t)service_reply, reply,
                                   VI_QUEUE_REPLY_SIZE - 1));
    assert(vi_layers[0].slots[0].dequeued && !event.signaled);

    set_valid_queue_slot(&vi_layers[0].slots[0]);
    event.signaled = false;
    reset_queue_test_stubs();
    memset(service_reply, 0xcc, sizeof service_reply);
    uint32_t command[4] = {binder, 7, 0, 0};
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 3;
    req.data = (const uint8_t *)command;
    req.data_size = sizeof command;
    req.nx = req.na = req.nb = req.nc = 1;
    req.x[0].addr = (uintptr_t)parcel;
    req.x[0].size = sizeof parcel;
    req.c[0].addr = (uintptr_t)service_reply;
    req.c[0].size = sizeof service_reply;
    vi_binder_driver(NULL, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0 && resp.ncopy == 0);
    assert(!memcmp(service_reply, expected_reply, sizeof expected_reply));
    assert(service_reply[sizeof expected_reply] == 0xcc);
    assert(!vi_layers[0].slots[0].dequeued && event.signaled);
    assert(test_present_calls == 1 && test_presenter_submit_calls == 1);

    active_service = NULL;
    vi_reset();
    assert(!vi_display_open && !vi_layers[0].used && !vi_layers[0].buffer_wait_event);
    assert(!vi_layers[0].slots[0].used && !vi_layers[0].slots[0].dequeued);
    assert(vi_layers[0].slots[0].kind == 0);
    teardown_queue_service();
}

static void check_landfall_presenter_bridge(void) {
    reset_queue_test_stubs();
    test_presenter_pump_calls = 0;
    test_presenter_shutdown_calls = 0;
    landfall_probe_present_pump();
    landfall_probe_present_shutdown();
    assert(test_presenter_pump_calls == 1 && test_presenter_shutdown_calls == 1);

    active_service = NULL;
    struct LandfallDisplayLayout layout = {1920, 1080, 1, 7680, 0xfe, 4};
    struct LandfallDisplayParams params = {.sticky_transform = 8, .swap_interval = 2};
    assert(!landfall_probe_present_blocklinear(7, 0, VI_PREALLOCATED_SIZE, NULL, &params,
                                               NULL, 0, 0, NULL, NULL));
    assert(!landfall_probe_present_blocklinear(7, 0, VI_PREALLOCATED_SIZE, &layout, NULL,
                                               NULL, 0, 0, NULL, NULL));
    assert(!landfall_probe_present_blocklinear(7, 0, VI_PREALLOCATED_SIZE, &layout, &params,
                                               NULL, 0, 0, NULL, NULL));
    assert(test_present_calls == 0);
}

static void check_landfall_presenter_diagnostics(void) {
    unsetenv("SAVAGEWIND_LANDFALL_DISPLAY_RELEASE_CORE");
    unsetenv("LANDFALL_CAPTURE_EVERY");
    unsetenv("LANDFALL_CAPTURE_DIR");
    unsetenv("LANDFALL_PRESENT_TIMING");
    landfall_probe_present_shutdown();
    reset_queue_test_stubs();

    ProbeSession state = {
        .client = test_lf_client,
        .token = test_lf_session,
        .initialized = true,
        .owner = getpid(),
    };
    Service service = {.state = &state};
    active_service = &service;
    test_nvmap_client = state.client;
    test_nvmap_session = state.token;
    test_nvmap_handle = 7;
    test_nvmap_size = 0x10e0000u;
    test_nvmap_backed = true;
    struct LandfallDisplayLayout layout = {1920, 1080, 1, 7680, 0xfe, 4};
    struct LandfallDisplayParams params = {.sticky_transform = 8, .swap_interval = 2};

    assert(landfall_probe_present_blocklinear(7, 0, VI_PREALLOCATED_SIZE, &layout, &params,
                                              NULL, 0, 1, NULL, NULL));
    assert(test_presenter_queue_index == 1);
    assert(test_presenter_timing_enabled == 0);
    assert(test_presenter_worker_count == 0 && test_presenter_worker_cpu_ns == 0);

    assert(test_display_core_returns == 0 && !test_display_core_released);
    assert(!setenv("SAVAGEWIND_LANDFALL_DISPLAY_RELEASE_CORE", "1", 1));
    for (int ok = 0; ok <= 1; ok++) {
        reset_queue_test_stubs();
        test_present_result = ok;
        assert(landfall_probe_present_blocklinear(7, 0, VI_PREALLOCATED_SIZE, &layout, &params,
                                                  NULL, 0, 1, NULL, NULL) == ok);
        assert(test_presenter_submit_calls == ok);
        assert(test_display_core_returns == ok + 1 && !test_display_core_released);
    }
    unsetenv("SAVAGEWIND_LANDFALL_DISPLAY_RELEASE_CORE");

    reset_queue_test_stubs();
    assert(!setenv("LANDFALL_PRESENT_TIMING", "1", 1));
    test_worker_snapshot_count = 3;
    test_worker_snapshot[0] = (KThreadCpu){.handle = 0x5a5a, .prio = 48,
                                            .entry = 0x1111, .cpu_ns = 5000};
    test_worker_snapshot[1] = (KThreadCpu){.handle = 0x125, .prio = 30,
                                            .entry = 0x700664c470ull, .cpu_ns = 1000};
    test_worker_snapshot[2] = (KThreadCpu){.handle = 0x158, .prio = 48,
                                            .entry = 0x700664c470ull, .cpu_ns = 2000};
    assert(landfall_probe_present_blocklinear(7, 0, VI_PREALLOCATED_SIZE, &layout, &params,
                                              NULL, 0, 1, NULL, NULL));
    assert(test_presenter_queue_index == 1 && test_presenter_timing_enabled == 1);
    assert(test_presenter_client_ns == 66);
    assert(test_presenter_worker_count == 2 && test_presenter_worker_cpu_ns == 0);
    assert(test_presenter_worker_top_handle == 0x125);

    test_worker_snapshot[0].cpu_ns += 500;
    test_worker_snapshot[1].cpu_ns += 100;
    test_worker_snapshot[2].cpu_ns += 300;
    assert(landfall_probe_present_blocklinear(7, 0, VI_PREALLOCATED_SIZE, &layout, &params,
                                              NULL, 0, 0, NULL, NULL));
    assert(test_presenter_queue_index == 0);
    assert(test_presenter_worker_count == 2 && test_presenter_worker_cpu_ns == 400);
    assert(test_presenter_worker_top_handle == 0x158);
    assert(test_presenter_worker_top_entry == 0x700664c470ull);
    assert(test_presenter_worker_top_cpu_ns == 300);

    unsetenv("LANDFALL_PRESENT_TIMING");
    reset_queue_test_stubs();
    assert(!setenv("LANDFALL_CAPTURE_EVERY", "30", 1));
    assert(!setenv("LANDFALL_CAPTURE_DIR", "/tmp", 1));
    assert(landfall_probe_present_blocklinear(7, 0, VI_PREALLOCATED_SIZE, &layout, &params,
                                              NULL, 0, 2, NULL, NULL));
    assert(test_presenter_queue_index == 2 && test_presenter_timing_enabled == 1);

    landfall_probe_present_shutdown();
    reset_queue_test_stubs();
    active_service = NULL;
    unsetenv("LANDFALL_CAPTURE_EVERY");
    unsetenv("LANDFALL_CAPTURE_DIR");
    unsetenv("LANDFALL_PRESENT_TIMING");
}

static void check_vi_binder_request_buffer_service(void) {
    vi_reset();
    vi_display_open = true;
    uint64_t layer_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    uint32_t binder_id = 0;
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));
    uint8_t connect[VI_CONNECT_PARCEL_SIZE];
    uint8_t reply[0x200];
    fill_vi_connect_parcel(connect, 0, 1, 0);
    assert(vi_binder_connect(binder_id, 10, 0, connect, sizeof connect,
                             reply, sizeof reply));

    vi_layers[0].slots[0].used = true;
    vi_layers[0].slots[0].dequeued = true;
    for (unsigned i = 0; i < sizeof vi_layers[0].slots[0].flattened /
                                 sizeof vi_layers[0].slots[0].flattened[0]; i++)
        vi_layers[0].slots[0].flattened[i] = 0x1000u + i;
    vi_layers[0].slots[1].used = true;

    uint8_t parcel[VI_REQUEST_BUFFER_PARCEL_SIZE];
    fill_vi_request_buffer_parcel(parcel, 0);
    assert(!vi_binder_request_buffer(binder_id, 1, 0, NULL, sizeof parcel,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel,
                                     NULL, sizeof reply, NULL));
    assert(!vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel,
                                     reply, VI_REQUEST_BUFFER_REPLY_SIZE - 1, NULL));
    assert(!vi_binder_request_buffer(binder_id, 2, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_request_buffer(binder_id, 1, 1, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel - 1,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_request_buffer(binder_id + 1, 1, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    assert(!vi_binder_request_buffer(0, 1, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));

    fill_vi_request_buffer_parcel(parcel, 1);
    assert(!vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    fill_vi_request_buffer_parcel(parcel, 2);
    assert(!vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    fill_vi_request_buffer_parcel(parcel, 64);
    assert(!vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));

    fill_vi_request_buffer_parcel(parcel, 0);
    vi_layers[0].refs[1] = 0;
    assert(!vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    vi_layers[0].refs[1] = 1;
    vi_layers[0].connected_api = 0;
    assert(!vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel,
                                     reply, sizeof reply, NULL));
    vi_layers[0].connected_api = 1;

    static const struct { size_t offset; uint32_t value; } bad_words[] = {
        {0, 83}, {0, 85}, {4, 15}, {8, 4}, {12, 99}, {16, 0x101},
        {20, 33}, {20, 35}, {96, 1},
    };
    for (unsigned i = 0; i < sizeof bad_words / sizeof *bad_words; i++) {
        uint8_t bad[VI_REQUEST_BUFFER_PARCEL_SIZE];
        memcpy(bad, parcel, sizeof bad);
        memcpy(bad + bad_words[i].offset, &bad_words[i].value,
               sizeof bad_words[i].value);
        assert(!vi_binder_request_buffer(binder_id, 1, 0, bad, sizeof bad,
                                         reply, sizeof reply, NULL));
    }
    uint8_t bad[VI_REQUEST_BUFFER_PARCEL_SIZE];
    memcpy(bad, parcel, sizeof bad);
    bad[24 + 2 * 7] ^= 1;
    assert(!vi_binder_request_buffer(binder_id, 1, 0, bad, sizeof bad,
                                     reply, sizeof reply, NULL));
    memcpy(bad, parcel, sizeof bad);
    bad[94] = 1;
    assert(!vi_binder_request_buffer(binder_id, 1, 0, bad, sizeof bad,
                                     reply, sizeof reply, NULL));

    uint32_t expected[VI_REQUEST_BUFFER_REPLY_SIZE / 4u] = {0};
    expected[0] = 380;
    expected[1] = 16;
    expected[3] = VI_REQUEST_BUFFER_REPLY_SIZE;
    expected[4] = 1;
    expected[5] = 364;
    for (unsigned i = 0; i < 91; i++) expected[7 + i] = 0x1000u + i;
    memset(reply, 0xcc, sizeof reply);
    uint32_t reported = UINT32_MAX;
    assert(vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel,
                                    reply, sizeof reply, &reported));
    assert(reported == 0);
    assert(!memcmp(reply, expected, sizeof expected));
    assert(reply[sizeof expected] == 0xcc);
    assert(vi_binder_request_buffer(binder_id, 1, 0, parcel, sizeof parcel,
                                    reply, sizeof reply, NULL));

    vi_reset();
    vi_display_open = true;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));
    fill_vi_connect_parcel(connect, 0, 1, 0);
    assert(vi_binder_connect(binder_id, 10, 0, connect, sizeof connect,
                             reply, sizeof reply));
    vi_layers[0].slots[0].used = true;
    vi_layers[0].slots[0].dequeued = true;
    for (unsigned i = 0; i < 91; i++) vi_layers[0].slots[0].flattened[i] = 0x1000u + i;
    fill_vi_request_buffer_parcel(parcel, 0);
    uint8_t service_reply[0x200];
    memset(service_reply, 0xcc, sizeof service_reply);
    uint32_t command[4] = {binder_id, 1, 0, 0};
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 3;
    req.data = (const uint8_t *)command;
    req.data_size = sizeof command;
    req.nx = req.na = req.nb = req.nc = 1;
    req.x[0].addr = (uintptr_t)parcel;
    req.x[0].size = sizeof parcel;
    req.c[0].addr = (uintptr_t)service_reply;
    req.c[0].size = sizeof service_reply;
    vi_binder_driver(NULL, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0 && resp.ncopy == 0);
    assert(!memcmp(service_reply, expected, sizeof expected));
    assert(service_reply[sizeof expected] == 0xcc);
    vi_reset();
}

static void check_preallocated_bad_word(uint32_t binder_id,
                                        const uint8_t base[VI_PREALLOCATED_PARCEL_SIZE],
                                        size_t word, uint32_t value, KEvent *event,
                                        uint8_t reply[0x100]) {
    uint32_t w[VI_PREALLOCATED_PARCEL_SIZE / 4];
    uint8_t parcel[VI_PREALLOCATED_PARCEL_SIZE];
    memcpy(w, base, sizeof w);
    w[word] = value;
    memcpy(parcel, w, sizeof parcel);
    event->signaled = false;
    memset(reply, 0xcc, 0x100);
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel,
                                              reply, 0x100));
    assert(!event->signaled);
    assert(!vi_layers[0].slots[2].used);
    assert(reply[0] == 0xcc && reply[15] == 0xcc && reply[16] == 0xcc);
}

static void check_vi_handheld_buffer(void) {
    KEvent event = {.type = KOBJ_EVENT};
    ProbeSession state;
    Service service;
    uint32_t binder;
    setup_queue_service(&binder, &event, &state, &service);

    uint8_t parcel[VI_PREALLOCATED_PARCEL_SIZE], reply[0x100];
    fill_vi_preallocated_parcel(parcel, 2, 7, 0);
    uint32_t words[VI_PREALLOCATED_PARCEL_SIZE / 4];
    memcpy(words, parcel, sizeof words);
    uint32_t *graphic = words + 28, *native = graphic + 10, *plane = native + 13;
    graphic[1] = graphic[3] = native[9] = plane[0] = 1280;
    graphic[2] = plane[1] = 720;
    plane[5] = 5120;
    native[10] = plane[14] = 0x3c0000;
    memcpy(parcel, words, sizeof parcel);

    check_preallocated_bad_word(binder, parcel, 47, 1920, &event, reply);
    check_preallocated_bad_word(binder, parcel, 56, 7680, &event, reply);
    check_preallocated_bad_word(binder, parcel, 60, 3, &event, reply);
    check_preallocated_bad_word(binder, parcel, 65, 0x870000, &event, reply);
    assert(vi_binder_set_preallocated_buffer(binder, 14, 0, parcel, sizeof parcel, reply, sizeof reply));
    uint8_t dequeue[VI_DEQUEUE_PARCEL_SIZE], queue[VI_QUEUE_PARCEL_SIZE];
    uint32_t slot;
    fill_vi_dequeue_parcel(dequeue, 1, 1280, 720, 0, 0x300);
    assert(vi_binder_dequeue_buffer(binder, 3, 0, dequeue, sizeof dequeue, reply, sizeof reply, &slot));
    assert(slot == 2);
    ViQueueInput input = valid_vi_queue_input();
    input.crop[2] = 1920;
    input.crop[3] = 1080;
    fill_vi_queue_parcel(queue, slot, &input);
    assert(!vi_binder_queue_buffer(binder, 7, 0, queue, sizeof queue, reply, sizeof reply, NULL, NULL, NULL));
    assert(!test_present_calls);
    input.crop[2] = 1280;
    input.crop[3] = 720;
    fill_vi_queue_parcel(queue, slot, &input);
    assert(vi_binder_queue_buffer(binder, 7, 0, queue, sizeof queue, reply, sizeof reply, NULL, NULL, NULL));
    assert(test_present_calls == 1 && test_present_size == 0x3c0000);
    assert(test_present_layout.width == 1280 && test_present_layout.height == 720 &&
           test_present_layout.pitch == 5120 && test_present_layout.block_height_log2 == 4);
    teardown_queue_service();
}

static void check_vi_binder_set_preallocated_service(void) {
    vi_reset();
    vi_display_open = true;
    uint64_t layer_id = 0;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    uint32_t binder_id = 0;
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));

    KEvent event = {.type = KOBJ_EVENT};
    vi_layers[0].buffer_wait_event = &event;
    uint8_t parcel[VI_PREALLOCATED_PARCEL_SIZE];
    uint8_t reply[0x100];
    fill_vi_preallocated_parcel(parcel, 0, 7, 0);

    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel,
                                              reply, sizeof reply));
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));

    ProbeSession state = {
        .client = (lf_client *)(uintptr_t)0x1000,
        .token = 0x1234,
        .initialized = true,
        .owner = getpid(),
    };
    Service service = {.state = &state};
    test_nvmap_client = state.client;
    test_nvmap_session = state.token;
    test_nvmap_handle = 7;
    test_nvmap_size = 0x10e0000u;
    test_nvmap_backed = true;
    active_service = &service;

    event.signaled = false;
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, NULL, sizeof parcel, reply, sizeof reply));
    assert(!event.signaled);
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel, NULL, sizeof reply));
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel, reply, 15));
    assert(!vi_binder_set_preallocated_buffer(binder_id, 13, 0, parcel, sizeof parcel, reply, sizeof reply));
    assert(!vi_binder_set_preallocated_buffer(binder_id, 15, 0, parcel, sizeof parcel, reply, sizeof reply));
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 1, parcel, sizeof parcel, reply, sizeof reply));
    assert(!vi_binder_set_preallocated_buffer(binder_id + 1, 14, 0, parcel, sizeof parcel, reply, sizeof reply));
    assert(!vi_binder_set_preallocated_buffer(0, 14, 0, parcel, sizeof parcel, reply, sizeof reply));
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel - 1, reply, sizeof reply));
    assert(!event.signaled && !vi_layers[0].slots[0].used);

    state.initialized = false;
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel, reply, sizeof reply));
    state.initialized = true;
    state.owner = getpid() + 1;
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel, reply, sizeof reply));
    state.owner = getpid();
    active_service = NULL;
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel, reply, sizeof reply));
    active_service = &service;
    assert(!event.signaled && !vi_layers[0].slots[0].used);

    static const uint32_t empty_reply[4] = {0, 16, 0, 16};
    memset(reply, 0xcc, sizeof reply);
    event.signaled = false;
    assert(vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel,
                                             reply, sizeof reply));
    assert(!memcmp(reply, empty_reply, sizeof empty_reply));
    assert(reply[sizeof empty_reply] == 0xcc);
    assert(event.signaled);
    assert(vi_layers[0].slots[0].used);
    assert(vi_layers[0].slots[0].nvmap_id == 7);
    assert(vi_layers[0].slots[0].offset == 0);
    assert(vi_layers[0].slots[0].size == 0x870000);
    assert(vi_layers[0].slots[0].pitch == 7680);
    assert(vi_layers[0].slots[0].width == 1920 && vi_layers[0].slots[0].height == 1080);
    assert(vi_layers[0].slots[0].format == 1 && vi_layers[0].slots[0].usage == 0xb00);
    assert(vi_layers[0].slots[0].kind == 0xfe);
    assert(vi_layers[0].slots[0].block_height_log2 == 4);
    assert(vi_layers[0].slots[0].flattened[0] == 0x47424652u);
    assert(vi_layers[0].slots[0].flattened[1] == 1920);
    assert(vi_layers[0].slots[0].flattened[2] == 1080);
    assert(vi_layers[0].slots[0].flattened[89] == 0x40019540u);
    assert(vi_layers[0].slots[0].flattened[90] == 0x00000072u);

    fill_vi_preallocated_parcel(parcel, 1, 7, 0x870000);
    memset(reply, 0xcc, sizeof reply);
    event.signaled = false;
    assert(vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel,
                                             reply, sizeof reply));
    assert(!memcmp(reply, empty_reply, sizeof empty_reply));
    assert(event.signaled);
    assert(vi_layers[0].slots[1].used && vi_layers[0].slots[1].offset == 0x870000);

    uint8_t free_parcel[VI_PREALLOCATED_PARCEL_SIZE];
    fill_vi_preallocated_parcel(free_parcel, 2, 7, 0);
    static const struct { size_t word; uint32_t value; } bad_words[] = {
        {0, 459}, {0, 461}, {1, 17}, {2, 1}, {3, 475}, {4, 0x101}, {5, 33}, {5, 35},
        {6, 0}, {23, 1}, {24, UINT32_MAX}, {24, 64}, {25, 0}, {25, 2}, {26, 363},
        {26, 365}, {27, 1}, {28, 0x47424653u}, {29, 1919}, {30, 1081}, {31, 1919},
        {32, 4}, {33, 0xb01}, {34, 43}, {36, 1}, {37, 80}, {38, 0}, {39, 8}, {39, 0},
        {40, 1}, {41, 0xdaffcafeu}, {42, 43}, {43, 1}, {44, 0xb01}, {45, 2}, {46, 2},
        {47, 1919}, {48, 0x86f000u}, {49, 2}, {50, 1}, {51, 1919}, {52, 1081},
        {53, 0x00532121u}, {54, 2}, {55, 2}, {56, 7679}, {58, 0x10e0000u}, {59, 0xfd},
        {57, 12345u}, {60, 3}, {61, 1}, {62, 1}, {63, 1}, {64, 0}, {64, 1}, {65, 0x86f000u},
        {66, 1}, {67, 1},
        {72, 1}, {73, 1}, {94, 1}, {95, 1}, {116, 1},
    };
    for (unsigned i = 0; i < sizeof bad_words / sizeof *bad_words; i++)
        check_preallocated_bad_word(binder_id, free_parcel, bad_words[i].word,
                                    bad_words[i].value, &event, reply);

    fill_vi_preallocated_parcel(parcel, 0, 7, 0);
    event.signaled = false;
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, parcel, sizeof parcel,
                                              reply, sizeof reply));
    assert(!event.signaled);

    test_nvmap_backed = false;
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, free_parcel, sizeof free_parcel,
                                              reply, sizeof reply));
    test_nvmap_backed = true;
    test_nvmap_size = 0x870000;
    fill_vi_preallocated_parcel(free_parcel, 2, 7, 0x870000);
    assert(!vi_binder_set_preallocated_buffer(binder_id, 14, 0, free_parcel, sizeof free_parcel,
                                              reply, sizeof reply));
    test_nvmap_size = 0x10e0000u;
    assert(!vi_layers[0].slots[2].used);

    fill_vi_preallocated_parcel(free_parcel, 2, 7, 0);
    uint32_t *free_words = (uint32_t *)(void *)free_parcel;
    free_words[35] = 12345;
    free_words[117] = 0xdeadbeef;
    free_words[118] = 0xfeedface;
    memset(reply, 0xcc, sizeof reply);
    event.signaled = false;
    assert(vi_binder_set_preallocated_buffer(binder_id, 14, 0, free_parcel,
                                             sizeof free_parcel, reply, sizeof reply));
    assert(!memcmp(reply, empty_reply, sizeof empty_reply));
    assert(event.signaled && vi_layers[0].slots[2].used);
    assert(vi_layers[0].slots[2].flattened[7] == 12345);

    vi_reset();
    vi_display_open = true;
    assert(vi_create_managed_layer(0x1234, 0, &layer_id));
    assert(vi_open_layer(layer_id, 0x1234, 0, &binder_id));
    vi_layers[0].buffer_wait_event = &event;
    assert(vi_binder_adjust_refcount(binder_id, 1, 0));
    assert(vi_binder_adjust_refcount(binder_id, 1, 1));
    fill_vi_preallocated_parcel(parcel, 0, 7, 0);
    uint8_t service_reply[0x1000];
    memset(service_reply, 0xcc, sizeof service_reply);
    uint32_t command[4] = {binder_id, 14, 0, 0};
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 3;
    req.data = (const uint8_t *)command;
    req.data_size = sizeof command;
    req.nx = req.na = req.nb = req.nc = 1;
    req.x[0].addr = (uintptr_t)parcel;
    req.x[0].size = sizeof parcel;
    req.c[0].addr = (uintptr_t)service_reply;
    req.c[0].size = sizeof service_reply;
    event.signaled = false;
    vi_binder_driver(NULL, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0 && resp.ncopy == 0);
    assert(!memcmp(service_reply, empty_reply, sizeof empty_reply));
    assert(service_reply[sizeof empty_reply] == 0xcc);
    assert(event.signaled && vi_layers[0].slots[0].used);

    active_service = NULL;
    vi_reset();
}

static void check_vi_display_vsync_service(void) {
    vi_reset();
    uint32_t handle = 0;
    assert(!vi_get_display_vsync_event(0, &handle));
    vi_display_open = true;
    assert(!vi_get_display_vsync_event(1, &handle));
    assert(!vi_get_display_vsync_event(0, NULL));
    assert(vi_get_display_vsync_event(0, &handle));
    assert(handle != 0);

    uint64_t display_id = 0;
    IpcReq req = {0};
    IpcResp resp = {0};
    req.type = 6;
    req.cmd = 5202;
    req.data = (const uint8_t *)&display_id;
    req.data_size = sizeof display_id;
    vi_application_display(NULL, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0 && resp.ncopy == 1);
    assert(resp.copy_handles[0] == handle);

    vi_reset();
    assert(vi_display_vsync_readable == 0);
    vi_display_open = true;
    uint32_t reset_handle = 0;
    assert(vi_get_display_vsync_event(0, &reset_handle));
    assert(reset_handle != 0 && reset_handle != handle);
    vi_reset();
}

static Cpu ipc_test_cpu;
static uint32_t ipc_test_msg[64];

static void set_tipc_service(uint32_t *msg, const char *service) {
    memset(msg, 0, 8 * sizeof *msg);
    msg[0] = 17;
    msg[1] = 2;
    char padded[8] = {0};
    size_t len = strlen(service);
    assert(len <= sizeof padded);
    memcpy(padded, service, len);
    memcpy(msg + 2, padded, sizeof padded);
}

static void set_tipc_register_client(uint32_t *msg) {
    memset(msg, 0, 8 * sizeof *msg);
    msg[0] = 16;
    msg[1] = 0x80000000u;
    msg[2] = 1;
    // PID words contain stale TLS data and must be ignored.
    msg[3] = 0x4f434653u;
    msg[4] = 0x12345678u;
}

static void set_applet_oe_open_proxy(uint32_t *msg) {
    memset(msg, 0, 18 * sizeof *msg);
    msg[0] = 6;
    msg[1] = 0x8000000eu;
    msg[2] = 3;
    msg[3] = 0x11111111u;
    msg[4] = 0x4f434653u;
    msg[5] = 0xffff8001u;
    msg[6] = 0x22222222u;
    msg[7] = 0x33333333u;
    msg[8] = 0x00180001u;
    msg[9] = 1;
    msg[12] = 0x49434653u;
    msg[13] = 1;
}

static void set_applet_storage_read_request(uint32_t *msg, uint64_t address, uint32_t size) {
    memset(msg, 0, 22 * sizeof *msg);
    msg[0] = 0x01000006u;
    msg[1] = 0x00000c0fu;
    msg[8] = 0x00180001u;
    msg[9] = 12;
    msg[12] = 0x49434653u;
    msg[13] = 1;
    msg[14] = 11;
    msg[20] = (uint32_t)address;
    msg[21] = ((uint32_t)(address >> 32) & 0xffffu) | (size << 16);
}

static void set_domain_request_data(uint32_t *msg, uint32_t object, uint32_t command,
                                    const void *data, size_t data_size) {
    memset(msg, 0, 24 * sizeof *msg);
    uint32_t actual_size = (uint32_t)((16 + 16 + 16 + data_size + 1) & ~(size_t)1);
    msg[0] = 6;
    msg[1] = (actual_size + 3) / 4;
    msg[4] = ((16u + (uint32_t)data_size) << 16) | 1u;
    msg[5] = object;
    msg[8] = 0x49434653u;
    msg[9] = 1;
    msg[10] = command;
    if (data_size) memcpy(msg + 12, data, data_size);
}

static void set_static_descriptor_words(uint32_t *words, uint64_t address,
                                        uint32_t size, uint32_t index) {
    words[0] = (size << 16) | (((uint32_t)(address >> 32) & 0xfu) << 12) |
               (((uint32_t)(address >> 36) & 0x3fu) << 6) | (index & 0x3fu);
    words[1] = (uint32_t)address;
}

static void set_buffer_descriptor_words(uint32_t *words, uint64_t address,
                                        uint64_t size, uint32_t mode) {
    words[0] = (uint32_t)size;
    words[1] = (uint32_t)address;
    words[2] = (mode & 3u) |
               (((uint32_t)(address >> 36) & 0x3fffffu) << 2) |
               (((uint32_t)(size >> 32) & 0xfu) << 24) |
               (((uint32_t)(address >> 32) & 0xfu) << 28);
}

static void set_domain_payload(uint32_t *msg, unsigned data_offset, uint32_t object,
                               uint32_t command, const void *data, size_t data_size) {
    uint32_t actual_size = (uint32_t)(16 + data_size);
    msg[data_offset] = (actual_size << 16) | 1u;
    msg[data_offset + 1] = object;
    msg[data_offset + 4] = 0x49434653u;
    msg[data_offset + 5] = 1;
    msg[data_offset + 6] = command;
    if (data_size) memcpy(msg + data_offset + 8, data, data_size);
}

static void set_domain_paths_request(uint32_t *msg, uint32_t object, uint32_t command,
                                     const void *data, size_t data_size,
                                     const uint64_t *paths, unsigned path_count,
                                     uint32_t path_size) {
    memset(msg, 0, 64 * sizeof *msg);
    unsigned descriptor_words = 2u * path_count;
    unsigned data_offset = (2u + descriptor_words + 3u) & ~3u;
    msg[0] = 6u | (path_count << 16);
    msg[1] = 8u + (16u + (unsigned)data_size + 3u) / 4u;
    for (unsigned i = 0; i < path_count; i++)
        set_static_descriptor_words(msg + 2u + 2u * i, paths[i], path_size, i);
    set_domain_payload(msg, data_offset, object, command, data, data_size);
}

static void set_domain_buffer_request(uint32_t *msg, uint32_t object, uint32_t command,
                                      const void *data, size_t data_size,
                                      bool input, uint64_t address, uint64_t size,
                                      uint32_t mode) {
    memset(msg, 0, 64 * sizeof *msg);
    msg[0] = 6u | (1u << (input ? 20 : 24));
    msg[1] = 8u + (16u + (unsigned)data_size + 3u) / 4u;
    set_buffer_descriptor_words(msg + 2, address, size, mode);
    set_domain_payload(msg, 8, object, command, data, data_size);
}

static void set_prepo_report_request(uint32_t *msg, uint32_t object, uint32_t command,
                                     const void *data, size_t data_size, bool send_pid,
                                     uint64_t x_address, uint32_t x_size,
                                     uint64_t a_address, uint64_t a_size) {
    memset(msg, 0, 64 * sizeof *msg);
    uint32_t data_words = 8u + (uint32_t)((16u + data_size + 3u) / 4u);
    msg[0] = 6u | (1u << 16) | (1u << 20);
    msg[1] = data_words | (send_pid ? 0x80000000u : 0u);
    unsigned desc = 2;
    if (send_pid) {
        msg[2] = 1;
        msg[3] = 0x11111111u;
        msg[4] = 0x4f434653u;
        desc = 5;
    }
    set_static_descriptor_words(msg + desc, x_address, x_size, 0);
    set_buffer_descriptor_words(msg + desc + 2, a_address, a_size, 0);
    unsigned data_offset = (desc + 5u + 3u) & ~3u;
    set_domain_payload(msg, data_offset, object, command, data, data_size);
}

static void set_applet_domain_request(uint32_t *msg, uint32_t object, uint32_t command) {
    set_domain_request_data(msg, object, command, NULL, 0);
}

static void set_send_pid_domain_request(uint32_t *msg, uint32_t object, uint32_t command,
                                        const void *data, size_t data_size) {
    memset(msg, 0, 24 * sizeof *msg);
    uint32_t actual_size = (uint32_t)((16 + 16 + 16 + data_size + 1) & ~(size_t)1);
    msg[0] = 6;
    msg[1] = 0x80000000u | ((actual_size + 3) / 4);
    msg[2] = 1;
    msg[3] = 0x11111111u;
    msg[4] = 0x4f434653u;
    msg[5] = 0x22222222u;
    msg[6] = 0x33333333u;
    msg[7] = 0x44444444u;
    msg[8] = ((16u + (uint32_t)data_size) << 16) | 1u;
    msg[9] = object;
    msg[12] = 0x49434653u;
    msg[13] = 1;
    msg[14] = command;
    if (data_size) memcpy(msg + 16, data, data_size);
}

static void set_domain_close(uint32_t *msg, uint32_t object) {
    memset(msg, 0, 16 * sizeof *msg);
    msg[0] = 6;
    msg[1] = 8;
    msg[2] = 0x4f434653u;
    msg[3] = 0x12345678u;
    msg[4] = 2;
    msg[5] = object;
    msg[8] = 0x4f434653u;
    msg[9] = 0x8000u;
    msg[10] = 0xdeadbeefu;
}

static void set_session_close(uint32_t *msg) {
    memset(msg, 0, 16 * sizeof *msg);
    msg[0] = 2;
}

static void set_control_request(uint32_t *msg, uint32_t command) {
    memset(msg, 0, 16 * sizeof *msg);
    msg[0] = 7;
    msg[1] = 8;
    msg[2] = 0x20;
    msg[3] = 0x105;
    msg[4] = 0x49434653u;
    msg[5] = 1;
    msg[6] = command;
    msg[8] = 0x8000u;
    msg[9] = 0xdeadbeefu;
}

static void set_direct_request(uint32_t *msg, uint32_t command, const void *data, size_t data_size) {
    memset(msg, 0, 24 * sizeof *msg);
    uint32_t actual_size = (uint32_t)((16 + 16 + data_size + 1) & ~(size_t)1);
    msg[0] = 6;
    msg[1] = (actual_size + 3) / 4;
    msg[2] = 0x20;
    msg[3] = 0x110;
    msg[4] = 0x49434653u;
    msg[5] = 1;
    msg[6] = command;
    msg[8] = 0x8000u;
    msg[9] = 0xdeadbeefu;
    if (data_size) memcpy(msg + 8, data, data_size);
}

static void set_send_pid_direct_request(uint32_t *msg, uint32_t command,
                                        const void *data, size_t data_size) {
    memset(msg, 0, 24 * sizeof *msg);
    uint32_t actual_size = (uint32_t)((16 + 16 + data_size + 1) & ~(size_t)1);
    msg[0] = 6;
    msg[1] = 0x80000000u | ((actual_size + 3) / 4);
    msg[2] = 1;
    msg[3] = 0x128;
    msg[8] = 0x49434653u;
    msg[9] = 1;
    msg[10] = command;
    if (data_size) memcpy(msg + 12, data, data_size);
}

static void set_send_pid_handles_request(uint32_t *msg, uint32_t command,
                                         uint32_t handle0, uint32_t handle1,
                                         const void *data, size_t data_size) {
    memset(msg, 0, 28 * sizeof *msg);
    uint32_t actual_size = (uint32_t)((16 + 16 + data_size + 1) & ~(size_t)1);
    msg[0] = 6;
    msg[1] = 0x80000000u | ((actual_size + 3) / 4);
    msg[2] = 1u | (2u << 1);
    msg[5] = handle0;
    msg[6] = handle1;
    msg[8] = 0x49434653u;
    msg[9] = 1;
    msg[10] = command;
    if (data_size) memcpy(msg + 12, data, data_size);
}

static void set_send_pid_pointer_request(uint32_t *msg, uint32_t command,
                                         uint64_t address, uint32_t size,
                                         const void *data, size_t data_size) {
    assert(data_size <= 8);
    memset(msg, 0, 24 * sizeof *msg);
    uint32_t actual_size = (uint32_t)((16 + 16 + data_size + 1) & ~(size_t)1);
    msg[0] = 0x00010006u;
    msg[1] = 0x80000000u | ((actual_size + 3) / 4);
    msg[2] = 1;
    msg[4] = 0x4f434653u;
    msg[5] = (size << 16) | (uint32_t)(((address >> 32) & 0xfu) << 12) |
             (uint32_t)(((address >> 36) & 0x3fu) << 6);
    msg[6] = (uint32_t)address;
    msg[8] = 0x49434653u;
    msg[9] = 1;
    msg[10] = command;
    if (data_size) memcpy(msg + 12, data, data_size);
}

static void set_buffer_request(uint32_t *msg, uint32_t command, bool send_pid,
                               uint64_t address, uint64_t size,
                               const void *data, size_t data_size) {
    memset(msg, 0, 32 * sizeof *msg);
    uint32_t data_words = 8u + (uint32_t)((data_size + 3) / 4);
    msg[0] = 0x01000006u;
    msg[1] = data_words | (send_pid ? 0x80000000u : 0u);
    uint32_t desc = 2;
    if (send_pid) {
        msg[2] = 1;
        msg[3] = 0x11111111u;
        msg[4] = 0x4f434653u;
        desc = 5;
    }
    msg[desc] = (uint32_t)size;
    msg[desc + 1] = (uint32_t)address;
    msg[desc + 2] = (((uint32_t)(address >> 36) & 0x3fffffu) << 2) |
                    (((uint32_t)(size >> 32) & 0xfu) << 24) |
                    (((uint32_t)(address >> 32) & 0xfu) << 28);
    msg[8] = 0x49434653u;
    msg[9] = 1;
    msg[10] = command;
    if (data_size) memcpy(msg + 12, data, data_size);
}

static void set_lm_logger_request(uint32_t *msg) {
    memset(msg, 0, 24 * sizeof *msg);
    msg[0] = 0x00110006u;
    msg[1] = 12;
    msg[2] = 0x00bc01c0u;
    msg[3] = 0x070e65f8u;
    msg[8] = 0x00100001u;
    msg[9] = 2;
    msg[12] = 0x49434653u;
    msg[13] = 1;
}

static void set_fsp_read_object_request(uint32_t *msg, uint32_t object,
                                        uint64_t offset, uint64_t size) {
    memset(msg, 0, 24 * sizeof *msg);
    msg[0] = 0x01000006u;
    msg[1] = 0x10;
    msg[2] = (uint32_t)size;
    msg[3] = 0x3ffffbe0u;
    msg[4] = 0x2000001du;
    msg[5] = 0x4f434653u;
    msg[6] = 0x12345678u;
    msg[7] = 0xdeadbeefu;
    msg[8] = 0x00200001u;
    msg[9] = object;
    msg[12] = 0x49434653u;
    msg[13] = 1;
    msg[16] = (uint32_t)offset;
    msg[17] = (uint32_t)(offset >> 32);
    msg[18] = (uint32_t)size;
    msg[19] = (uint32_t)(size >> 32);
    msg[20] = 0x8000u;
}

static void set_fsp_read_request(uint32_t *msg, uint64_t offset, uint64_t size) {
    set_fsp_read_object_request(msg, 2, offset, size);
}

static void set_fsp_data_storage_request(uint32_t *msg, uint8_t storage_id,
                                         uint32_t unknown, uint64_t title_id) {
    uint8_t data[16] = {0};
    memcpy(data, &storage_id, sizeof storage_id);
    memcpy(data + 4, &unknown, sizeof unknown);
    memcpy(data + 8, &title_id, sizeof title_id);
    set_domain_request_data(msg, 1, 202, data, sizeof data);
}

static void set_vi_open_layer_request(uint32_t *msg, uint64_t layer_id, uint64_t aruid,
                                      uint64_t buffer_address) {
    memset(msg, 0, 36 * sizeof *msg);
    msg[0] = 0x01000006u;
    msg[1] = 0x8000001cu;
    msg[2] = 1;
    msg[3] = 0x11111111u;
    msg[4] = 0x4f434653u;
    msg[5] = 0x100;
    msg[6] = (uint32_t)buffer_address;
    msg[7] = ((uint32_t)((buffer_address >> 36) & 0x3fffffu) << 2) |
             ((uint32_t)((buffer_address >> 32) & 0xfu) << 28);
    msg[8] = 0x49434653u;
    msg[9] = 1;
    msg[10] = 2020;
    memcpy(msg + 12, "Default", 7);
    memcpy(msg + 28, &layer_id, sizeof layer_id);
    memcpy(msg + 30, &aruid, sizeof aruid);
}

static void set_vi_binder_refcount_request(uint32_t *msg, uint32_t binder_id,
                                           int32_t addval, uint32_t type) {
    memset(msg, 0, 13 * sizeof *msg);
    msg[0] = 6;
    msg[1] = 0xb;
    msg[4] = 0x49434653u;
    msg[5] = 1;
    msg[6] = 1;
    msg[8] = binder_id;
    msg[9] = (uint32_t)addval;
    msg[10] = type;
}

static void set_vi_binder_native_handle_request(uint32_t *msg, uint32_t binder_id,
                                                uint32_t type) {
    memset(msg, 0, 12 * sizeof *msg);
    msg[0] = 6;
    msg[1] = 0xa;
    msg[4] = 0x49434653u;
    msg[5] = 1;
    msg[6] = 2;
    msg[8] = binder_id;
    msg[9] = type;
}

static void set_vi_binder_transact_shape(uint32_t *msg, uint64_t input_address,
                                         uint32_t input_size, uint32_t transaction_id,
                                         uint64_t output_address, uint32_t output_size) {
    memset(msg, 0, 64 * sizeof *msg);
    msg[0] = 0x01110006u;
    msg[1] = 0x00000c0cu;
    msg[2] = (input_size << 16) | (((uint32_t)(input_address >> 32) & 0xfu) << 12) |
             (((uint32_t)(input_address >> 36) & 0x3fu) << 6);
    msg[3] = (uint32_t)input_address;
    msg[12] = 0x49434653u;
    msg[13] = 1;
    msg[14] = 3;
    msg[16] = 1;
    msg[17] = transaction_id;
    msg[21] = output_size & 0xffffu;
    msg[22] = (uint32_t)output_address;
    msg[23] = ((output_size & 0xffffu) << 16) |
              ((uint32_t)(output_address >> 32) & 0xffffu);
}

static void set_vi_binder_transact_request(uint32_t *msg, uint64_t input_address,
                                           uint64_t output_address, uint32_t output_size) {
    set_vi_binder_transact_shape(msg, input_address, 0x6cu, 10, output_address, output_size);
}

static void set_vi_binder_query_request(uint32_t *msg, uint64_t input_address,
                                        uint64_t output_address, uint32_t output_size) {
    set_vi_binder_transact_shape(msg, input_address, 0x64u, 9, output_address, output_size);
}

static void set_vi_binder_dequeue_request(uint32_t *msg, uint64_t input_address,
                                          uint64_t output_address, uint32_t output_size) {
    set_vi_binder_transact_shape(msg, input_address, 0x74u, 3, output_address, output_size);
}

static void set_vi_binder_request_buffer_request(uint32_t *msg, uint64_t input_address,
                                                 uint64_t output_address,
                                                 uint32_t output_size) {
    set_vi_binder_transact_shape(msg, input_address, 0x64u, 1, output_address, output_size);
}

static void set_vi_binder_set_preallocated_request(uint32_t *msg, uint64_t input_address,
                                                   uint64_t output_address, uint32_t output_size) {
    set_vi_binder_transact_shape(msg, input_address, 476u, 14u, output_address, output_size);
}

static void set_vi_display_vsync_request(uint32_t *msg, uint64_t display_id) {
    memset(msg, 0, 10 * sizeof *msg);
    msg[0] = 6;
    msg[1] = 0xa;
    msg[2] = 0x12345678u;
    msg[3] = 0x9abcdef0u;
    msg[4] = 0x49434653u;
    msg[5] = 1;
    msg[6] = 5202;
    msg[8] = (uint32_t)display_id;
    msg[9] = (uint32_t)(display_id >> 32);
}

static void set_nvdrv_ioctl_shape(uint32_t *msg, uint32_t device, uint32_t request,
                                  uint32_t size) {
    memset(msg, 0, 24 * sizeof *msg);
    msg[0] = 0x01110006u;
    msg[1] = 0x00000c0bu;
    msg[12] = 0x49434653u;
    msg[13] = 1;
    msg[14] = 1;
    msg[16] = device;
    msg[17] = request;
    msg[20] = size;
}

static void check_nvdrv_ioctl_shape(void) {
    uint32_t msg[24], bad[24];
    set_nvdrv_ioctl_shape(msg, 3, 0xc008010eu, 8);
    assert(lf_nvdrv_ioctl_shape(msg));
    set_nvdrv_ioctl_shape(msg, 3, 0xc0080101u, 8);
    assert(lf_nvdrv_ioctl_shape(msg));
    set_nvdrv_ioctl_shape(msg, 3, 0xc0200104u, 32);
    assert(lf_nvdrv_ioctl_shape(msg));
    assert(lf_probe_inout_device(0xc0084105u) == 2);
    assert(lf_probe_inout_device(0xc008010eu) == 3);
    assert(lf_probe_inout_device(0xc004481du) == 5);
    assert(!lf_probe_inout_device(0xc0084205u));
    set_nvdrv_ioctl_shape(msg, 2, 0xc0084105u, 8);
    assert(lf_nvdrv_ioctl_shape(msg));
    msg[16] = 3;
    assert(!lf_nvdrv_ioctl_shape(msg));
    set_nvdrv_ioctl_shape(msg, 2, 0xc0084105u, 4);
    assert(!lf_nvdrv_ioctl_shape(msg));
    set_nvdrv_ioctl_shape(msg, 2, 0xc0144114u, 20);
    assert(lf_nvdrv_ioctl_shape(msg));
    memcpy(bad, msg, sizeof bad);
    bad[16] = 3;
    assert(!lf_nvdrv_ioctl_shape(bad));
    memcpy(bad, msg, sizeof bad);
    bad[17] = 0xc0144113u;
    assert(!lf_nvdrv_ioctl_shape(bad));
    memcpy(bad, msg, sizeof bad);
    bad[20] = 24;
    assert(!lf_nvdrv_ioctl_shape(bad));
    set_nvdrv_ioctl_shape(msg, 3, 0xc008010eu, 8);
    static const struct { unsigned index; uint32_t value; } invalid[] = {
        {0, 0x01000006u}, {1, 0x00000c0cu}, {12, 0}, {13, 2}, {14, 2}, {15, 1},
        {16, 2}, {17, 0xc008010du}, {17, 0xc0080100u}, {20, 4}, {20, 12},
    };
    for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; i++) {
        memcpy(bad, msg, sizeof bad);
        bad[invalid[i].index] = invalid[i].value;
        assert(!lf_nvdrv_ioctl_shape(bad));
    }

    uint64_t zbc_addr = 0x723fffed10ULL;
    uint32_t hi = (uint32_t)(zbc_addr >> 32);
    memset(msg, 0, sizeof msg);
    msg[0] = 0x01110006u;
    msg[1] = 0x00000c0bu;
    msg[2] = (44u << 16) | ((hi & 0xfu) << 12) | (((hi >> 4) & 7u) << 6);
    msg[3] = (uint32_t)zbc_addr;
    msg[12] = 0x49434653u;
    msg[13] = 1;
    msg[14] = 1;
    msg[16] = 1;
    msg[17] = 0x402c4703u;
    msg[21] = (uint32_t)zbc_addr;
    msg[22] = hi & 0xffffu;
    assert(lf_nvdrv_ioctl_shape(msg));
    memcpy(bad, msg, sizeof bad);
    bad[2] = (bad[2] & ~0xffffu) | (43u << 16);
    assert(!lf_nvdrv_ioctl_shape(bad));
    memcpy(bad, msg, sizeof bad);
    bad[16] = 2;
    assert(!lf_nvdrv_ioctl_shape(bad));
    memcpy(bad, msg, sizeof bad);
    bad[17] = 0x40000000u;
    assert(!lf_nvdrv_ioctl_shape(bad));
    memcpy(bad, msg, sizeof bad);
    bad[18] = 1;
    assert(!lf_nvdrv_ioctl_shape(bad));
    memcpy(bad, msg, sizeof bad);
    bad[21] ^= 0x100;
    assert(!lf_nvdrv_ioctl_shape(bad));
    memcpy(bad, msg, sizeof bad);
    bad[22] |= 1u << 16;
    assert(!lf_nvdrv_ioctl_shape(bad));
}

static void check_nvmap_alloc_policy(void) {
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 4096, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 65536, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 524288, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 1191936, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 4194304, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 25165824, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 25165824 - 4096, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 0, 131072, 25165824 + 4096, 0, 0));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 25165824, 0, 0));
    assert(!lf_probe_uncached_auto(4, 0xfe, 65536, 25165824 + 4096, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 10485760, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 2240512, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 131072, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 24576, 0, 0));
    assert(lf_probe_uncached_auto(4, 0, 65536, 24576, 0, 0));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 24576, 0, 0));
    for (uint32_t pages = 0; pages <= 561; ++pages) {
        uint32_t size = pages * 4096;
        bool padded = (pages == 2 || pages == 12 || pages > 16) && pages < 560 && pages % 16 &&
                      pages != 49 && pages != 89 && pages != 291;
        uint32_t extent = padded ? ((pages + 15) / 16) * 65536 : 0;
        assert(lf_nvmap_padded_extent(size) == extent);
        assert(!lf_nvmap_padded_extent(size + 1));
        bool wc = pages != 0;
        assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, size, 0, 0) == wc);
        assert(lf_probe_uncached_auto(4, 0, 65536, size, 0, 0) == wc);
        assert(lf_probe_uncached_auto(4, 0xfe, 65536, size, 0, 0) == wc);
        assert(!lf_probe_nvmap_alloc_supported(0, 0, 131072, size + 1, 0, 0));
        assert(!lf_probe_uncached_auto(4, 0, 65536, size + 1, 0, 0));
    }
    assert(!lf_nvmap_padded_extent(UINT32_MAX));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 2240512, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 479232, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 49152, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 1548288, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 839680, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 839680, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 25165824, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 200704, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 4096, 4096, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 4096, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 1, 65536, 4096, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 0, 4096, 4096, 0, 0));
    for (uint32_t n = 4097; n <= 69632; ++n) {
        bool allowed = !(n % 4096);
        assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, n, 0, 0) == allowed);
        assert(!lf_probe_nvmap_alloc_supported(0, 1, 4096, n, 0, 0));
        assert(lf_probe_nvmap_map_cached(4, 0, 65536, n, 131072, 0, 0) == allowed);
        assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, n, 131072, 0, 0) == allowed);
    }
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 364544, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 176128, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 1, 131072, 176129, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 1, 4096, 176128, 0, 0));
    assert(lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 176128, 131072, 196608, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 176128, 131072, 176128, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 176128, 131072, 196608, 0x10001));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 176128, 131072, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 135168, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 135168, 131072, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 1048576, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 1003520, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0, 65536, 1003520, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 1003520, 131072, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 17694720, 0, 0));
    assert(lf_nvmap_padded_extent(18051072) == 18087936);
    assert(!lf_nvmap_padded_extent(18051072 - 4096));
    assert(!lf_nvmap_padded_extent(18051072 + 4096));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 18051072, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 18051072, 0, 0));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 18051072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0, 65536, 18051072, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 18051072, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xfe, 65536, 18051072, 131072, 4096, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xfe, 65536, 18051072, 131072, 0, 4096));
    assert(lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 8192, 131072, 65536, 0x10000));
    assert(lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 135168, 131072, 196608, 0x10000));
    assert(lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 18051072, 131072, 18087936, 0x10000));
    assert(lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 4096, 131072, 65536, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 4096, 4096, 65536, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 4096, 131072, 4096, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 4096, 131072, 131072, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 4096, 131072, 65536, 0));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0xfe, 65536, 4096, 131072, 65536, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 4096, 4096, 131072, 65536, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(4, 0, 65536, 4096, 131072, 65536, 0x10000));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 4096, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0, 65536, 4096, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xff, 65536, 4096, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xfe, 65536, 4096, 131072, 4096, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xfe, 65536, 4096, 131072, 0, 4096));
    assert(!lf_probe_nvmap_map_cached(4, 0xfe, 4096, 4096, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(5, 0xfe, 65536, 4096, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 18051072, 131072, 18051072, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(4, 0, 65536, 18051072, 131072, 18087936, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0xfe, 65536, 18051072, 131072, 18087936, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 4096, 18051072, 131072, 18087936, 0x10000));
    assert(!lf_probe_nvmap_map_cached_fixed(5, 0, 65536, 18051072, 131072, 18087936, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 120586240, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 524275712, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 1, 131072, 524275712 + 4096, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 1, 131072, 0, 0, 0));
    assert(lf_probe_nvmap_alloc_supported(0, 1, 131072, 31453184, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0, 65536, 31453184, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 31453184, 131072, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 0, 131072, 524275712, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0, 65536, 524275712, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 524275712, 131072, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(1, 0, 131072, 200704, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 0, 4096, 200704, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 0, 131072, 200704, 1, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 0, 131072, 200704, 0, 1));
    assert(lf_probe_nvmap_alloc_supported(0, 0, 131072, 16384, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 1, 4096, 16384, 0, 0));
    assert(!lf_probe_nvmap_alloc_supported(0, 0, 131072, 120586240, 0, 0));
    for (uint32_t kind = 0; kind < 256; kind++) {
        bool supported = lf_nvmap_kind_supported(kind);
        bool compressed = lf_nvmap_kind_is_compressed(kind);
        assert(lf_probe_nvmap_map_cached(4, kind, 65536, 1187840, 131072, 0, 0) == supported);
        assert(lf_probe_nvmap_map_cached(4, kind, 65536, 364544, 131072, 0, 0) ==
               (supported && !compressed));
        assert(lf_probe_uncached_auto(4, kind, 65536, 4096, 0, 0) ==
               (supported && !compressed));
        assert(lf_probe_uncached_auto(4, kind, 65536, 1187840, 0, 0) == supported);
    }
}

static void check_nvmap_map_policy(void) {
    assert(lf_probe_nvmap_map_wc(0, 0, 65536, 4096, 0, 0));
    assert(lf_probe_nvmap_map_wc(0, 0, 65536, 16384, 0, 0));
    assert(lf_probe_nvmap_map_wc(0, 0xfe, 65536, 200704, 0, 0));
    assert(lf_probe_nvmap_map_wc(0, 0x2a, 65536, 524288, 0, 0));
    assert(lf_probe_nvmap_map_wc(0, 0xdb, 65536, 65536, 0, 0));
    assert(lf_probe_nvmap_map_wc(0, 0xe9, 65536, 10485760, 0, 0));
    assert(lf_probe_nvmap_map_wc(0, 0, 65536, 25165824, 0, 0));
    assert(!lf_probe_nvmap_map_wc(0, 0xdb, 65536, 200704, 0, 0));
    assert(!lf_probe_nvmap_map_wc(0, 0xff, 65536, 65536, 0, 0));
    assert(!lf_probe_nvmap_map_wc(4, 0, 65536, 65536, 0, 0));
    assert(!lf_probe_nvmap_map_wc(0, 0, 4096, 65536, 0, 0));
    assert(!lf_probe_nvmap_map_wc(0, 0, 65536, 25165824 + 4096, 0, 0));
    assert(!lf_probe_nvmap_map_wc(0, 0, 65536, 65536, 4096, 0));
    assert(!lf_probe_nvmap_map_wc(0, 0, 65536, 65536, 0, 65536));
    assert(lf_probe_nvmap_map_wc_cached(5, 0, 65536, 1187840, 1245184, 0x10000));
    assert(lf_probe_nvmap_map_wc_cached(5, 0, 65536, 65536, 65536, 0x10000));
    assert(lf_probe_nvmap_map_wc_cached(5, 0, 65536, 61440, 65536, 0x10000));
    assert(!lf_probe_nvmap_map_wc_cached(5, 0, 65536, 61440, 61440, 0x10000));
    assert(lf_probe_nvmap_map_wc_cached(5, 0, 65536, 18051072, 18087936, 0x10000));
    assert(!lf_probe_nvmap_map_wc_cached(5, 0, 65536, 200704, 200704, 0x10000));
    assert(lf_probe_nvmap_map_wc_cached(5, 0, 65536, 4096, 65536, 0x10000));
    assert(!lf_probe_nvmap_map_wc_cached(5, 0, 65536, 1187840, 1187840, 0x10000));
    assert(!lf_probe_nvmap_map_wc_cached(5, 0, 65536, 1187840, 1245184, 0x10001));
    assert(!lf_probe_nvmap_map_wc_cached(5, 0xfe, 65536, 1187840, 1245184, 0x10000));
    assert(!lf_probe_nvmap_map_wc_cached(4, 0, 65536, 1187840, 1245184, 0x10000));
    assert(!lf_probe_nvmap_map_wc_cached(5, 0, 4096, 1187840, 1245184, 0x10000));
    assert(!lf_probe_nvmap_map_wc_cached(5, 0, 65536, 25165824 + 4096, 25165824 + 4096, 0x10000));
    assert(lf_probe_uncached_auto(4, 0, 65536, 4096, 0, 0));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 4096, 0, 0));
    assert(!lf_probe_uncached_auto(4, 0xff, 65536, 4096, 0, 0));
    assert(!lf_probe_uncached_auto(4, 0, 65536, 4095, 0, 0));
    assert(!lf_probe_uncached_auto(4, 0, 65536, 4097, 0, 0));
    assert(!lf_probe_uncached_auto(4, 0, 65536, 4096, 4096, 0));
    assert(!lf_probe_uncached_auto(4, 0, 65536, 4096, 0, 65536));
    assert(!lf_probe_uncached_auto(4, 0, 4096, 4096, 0, 0));
    assert(!lf_probe_uncached_auto(5, 0, 65536, 4096, 0, 0));
    assert(lf_probe_uncached_auto(4, 0, 65536, 65536, 0, 0));
    assert(lf_probe_uncached_auto(4, 0, 65536, 16384, 0, 0));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 479232, 0, 0));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 1548288, 0, 0));
    assert(lf_probe_uncached_auto(4, 0, 65536, 839680, 0, 0));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 839680, 0, 0));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 16384, 0, 0));
    assert(lf_probe_uncached_auto(4, 0xfe, 65536, 65536, 0, 0));
    assert(!lf_probe_uncached_auto(4, 0xff, 65536, 65536, 0, 0));
    assert(!lf_probe_uncached_auto(5, 0, 65536, 65536, 0, 0));
    assert(!lf_probe_uncached_auto(4, 0, 4096, 65536, 0, 0));
    assert(!lf_probe_uncached_auto(4, 0, 65536, 65536, 65536, 0));
    assert(!lf_probe_uncached_auto(4, 0, 65536, 65536, 0, 65536));
    assert(lf_probe_nvmap_map_cached(4, 0, 65536, 364544, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 364544, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0, 65536, 16384, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 16384, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xff, 65536, 16384, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0, 4096, 16384, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0, 65536, 1048576, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 17694720, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0, 65536, 120586240, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xfe, 65536, 120586240, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xdb, 65536, 1187840, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xdb, 65536, 1191936, 131072, 0, 0));
    assert(lf_probe_nvmap_map_cached(4, 0xdb, 65536, 65536, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xdb, 65536, 364544, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xdb, 65536, 4096, 4096, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xdb, 4096, 1187840, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xdb, 65536, 1187840, 131072, 65536, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xdb, 65536, 1187840, 131072, 0, 65536));
    assert(!lf_probe_nvmap_map_cached(5, 0xdb, 65536, 1187840, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(0, 0, 65536, 1048576, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0xff, 65536, 1048576, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0, 4096, 1048576, 131072, 0, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0, 65536, 1048576, 131072, 4096, 0));
    assert(!lf_probe_nvmap_map_cached(4, 0, 65536, 1048576, 131072, 0, 4096));
}

static void check_nvmap_modify_dispatch(void) {
    const uint64_t offset = 0x1122334455667788ULL;
    const uint64_t bytes = 0x99aabbccddeeff00ULL;
    const uint64_t va = 0x123456789abcdef0ULL;
    uint32_t args[10] = {0x100, 0xdb, 0, 0};
    memcpy(&args[4], &offset, sizeof offset);
    memcpy(&args[6], &bytes, sizeof bytes);
    memcpy(&args[8], &va, sizeof va);

    const uint32_t accepted[] = {0x100, 0x101};
    unsigned calls = 0;
    test_lf_nvmap_modify_calls = 0;
    test_lf_nvmap_modify_result = 1;
    for (unsigned i = 0; i < sizeof accepted / sizeof *accepted; i++) {
        args[0] = accepted[i];
        assert(lf_probe_nvmap_modify(test_lf_client, test_lf_session, args));
        assert(test_lf_nvmap_modify_calls == ++calls);
        assert(test_lf_nvmap_modify_flags == accepted[i] && test_lf_nvmap_modify_kind == 0xdb);
        assert(!test_lf_nvmap_modify_handle && !test_lf_nvmap_modify_page_size);
        assert(test_lf_nvmap_modify_buffer_offset == offset);
        assert(test_lf_nvmap_modify_mapping_size == bytes);
        assert(test_lf_nvmap_modify_va == va);
    }

    test_lf_nvmap_modify_result = 0;
    args[0] = 0x100;
    assert(!lf_probe_nvmap_modify(test_lf_client, test_lf_session, args));
    assert(test_lf_nvmap_modify_calls == ++calls);
    test_lf_nvmap_modify_result = 1;

    const uint32_t rejected[] = {0, 1, 4, 5, 0x102, 0x104, 0x105, 0x1ff, UINT32_MAX};
    for (unsigned i = 0; i < sizeof rejected / sizeof *rejected; i++) {
        args[0] = rejected[i];
        assert(!lf_probe_nvmap_modify(test_lf_client, test_lf_session, args));
        assert(test_lf_nvmap_modify_calls == calls);
    }
}

static void check_svc_guard(void) {
    assert(lf_svc_guard(0x0b) == LF_SVC_GUARD_ALLOW);
    assert(lf_svc_guard(0x18) == LF_SVC_GUARD_ALLOW);
    assert(lf_svc_guard(0x21) == LF_SVC_GUARD_ALLOW);
    assert(lf_svc_guard(0x24) == LF_SVC_GUARD_ALLOW);
    assert(lf_svc_guard(0x29) == LF_SVC_GUARD_ALLOW);
    assert(lf_svc_guard(0x01) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x02) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x03) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x04) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x05) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x06) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x13) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x14) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x15) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x2c) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x2d) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x73) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x74) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x75) == LF_SVC_GUARD_MEMORY);
    assert(lf_svc_guard(0x22) == LF_SVC_GUARD_IPC_VARIANT);
}

static void check_kernel_thread_parked(void) {
    KThread thread = {0};
    assert(!kernel_thread_parked(&thread));
    thread.in_sync_wait = true;
    assert(!kernel_thread_parked(&thread));
    static const WaitKind kinds[] = {WAIT_MUTEX, WAIT_CONDVAR, WAIT_ARBITER};
    for (unsigned i = 0; i < sizeof kinds / sizeof *kinds; i++) {
        thread.wait_kind = kinds[i];
        assert(!kernel_thread_parked(&thread));
    }
    thread.wait_sleeping = true;
    assert(kernel_thread_parked(&thread));
    thread.wait_sleeping = false;
    thread.in_sync_wait = false;
    thread.wait_kind = WAIT_NONE;
    assert(!kernel_thread_parked(&thread));
}

static void check_svc_query_memory_policy(void) {
    assert(lf_probe_query_memory_allowed(false, false));
    assert(lf_probe_query_memory_allowed(true, false));
    assert(!lf_probe_query_memory_allowed(true, true));
}

static void check_svc_map_memory_policy(void) {
    ProbeBuffer handle8 = {.loan = {.address = 0x72445ac000ULL, .bytes = 0x31000}};
    ProbeBuffer handle9 = {.loan = {.address = 0x72446de000ULL, .bytes = 0x100000}};
    handle8.next = &handle9;
    assert(lf_probe_map_memory_clear(0x7222b87000ULL, 0x72447df000ULL, 0x4000, &handle8));
    assert(!lf_probe_map_memory_clear(0x7222b87000ULL, 0x72445dc000ULL, 0x4000, &handle8));
    assert(!lf_probe_map_memory_clear(0x72445dc000ULL, 0x72447df000ULL, 0x4000, &handle8));
    assert(!lf_probe_map_memory_clear(0x7222b87000ULL, 0x7222b89000ULL, 0x4000, &handle8));
    assert(!lf_probe_map_memory_clear(0x7222b87001ULL, 0x72447df000ULL, 0x4000, &handle8));
    assert(!lf_probe_map_memory_clear(0x7222b87000ULL, 0x72447df000ULL, 0x3001, &handle8));
    assert(!lf_probe_map_memory_clear(0x7222b87000ULL, 0x72447df000ULL, 0, &handle8));
    assert(lf_probe_backed_clear(0x70e3120000ULL, 0x40000, &handle8));
    assert(!lf_probe_backed_clear(0x72445ac000ULL, 0x40000, &handle8));
}

static void check_svc_create_transfer_memory_policy(void) {
    ProbeBuffer handle = {.loan = {.address = 0x7244640000ULL, .bytes = 0x8000}};
    assert(lf_probe_create_transfer_memory_allowed(0x72dc46d000ULL, 0x1000, 0, &handle));
    assert(lf_probe_create_transfer_memory_allowed(0x72dc46d000ULL, 0x1000, 1, &handle));
    assert(lf_probe_create_transfer_memory_allowed(0x72dc46d000ULL, 0x1000, 3, &handle));
    assert(lf_probe_create_transfer_memory_allowed(0x724463f000ULL, 0x1000, 1, &handle));
    assert(lf_probe_create_transfer_memory_allowed(0x7244648000ULL, 0x1000, 1, &handle));
    assert(!lf_probe_create_transfer_memory_allowed(0x72dc46d000ULL, 0x1000, 2, &handle));
    assert(!lf_probe_create_transfer_memory_allowed(0x72dc46d000ULL, 0x1000, 4, &handle));
    assert(!lf_probe_create_transfer_memory_allowed(0, 0x1000, 1, &handle));
    assert(!lf_probe_create_transfer_memory_allowed(0x72dc46d001ULL, 0x1000, 1, &handle));
    assert(!lf_probe_create_transfer_memory_allowed(0x72dc46d000ULL, 0x800, 1, &handle));
    assert(!lf_probe_create_transfer_memory_allowed(0x72dc46d000ULL, 0, 1, &handle));
    assert(!lf_probe_create_transfer_memory_allowed(0x7244644000ULL, 0x1000, 1, &handle));
    assert(!lf_probe_create_transfer_memory_allowed(0xfffffffffffff000ULL, 0x2000, 1, &handle));
}

static void check_svc_map_memory_tracking(void) {
    ProbeSession state;
    memset(&state, 0, sizeof state);
    probe_session_init(&state);
    assert(lf_probe_map_memory_add(&state, 0x7215a38000ULL, 0x7244803000ULL, 0x2000));
    assert(lf_probe_map_memory_add(&state, 0x722d306000ULL, 0x72447df000ULL, 0x4000));
    assert(!lf_probe_backing_unmapped(state.maps, 0x7244803000ULL, 0x2000));
    assert(!lf_probe_backing_unmapped(state.maps, 0x7244802000ULL, 0x2000));
    assert(!lf_probe_backing_unmapped(state.maps, 0x7215a38000ULL, 0x1000));
    assert(lf_probe_backing_unmapped(state.maps, 0x7244805000ULL, 0x1000));
    assert(!lf_probe_backing_unmapped(state.maps, 0x7244803000ULL, 0));
    assert(!lf_probe_map_memory_add(&state, 0x7215a38000ULL, 0x7244805000ULL, 0x2000));
    assert(!lf_probe_map_memory_add(&state, 0x7215a39000ULL, 0x7244805000ULL, 0x2000));
    assert(!lf_probe_map_memory_remove(&state, 0x7215a38000ULL, 0x7244803000ULL, 0x1000));
    assert(!lf_probe_map_memory_remove(&state, 0x7215a38000ULL, 0x7244804000ULL, 0x2000));
    assert(!lf_probe_map_memory_remove(&state, 0x7215a3a000ULL, 0x7244803000ULL, 0x2000));
    assert(lf_probe_map_memory_remove(&state, 0x7215a38000ULL, 0x7244803000ULL, 0x2000));
    assert(!lf_probe_map_memory_remove(&state, 0x7215a38000ULL, 0x7244803000ULL, 0x2000));
    assert(lf_probe_map_memory_add(&state, 0x7215a38000ULL, 0x7244803000ULL, 0x2000));
    assert(lf_probe_map_memory_remove(&state, 0x7215a38000ULL, 0x7244803000ULL, 0x2000));
    assert(lf_probe_backing_unmapped(state.maps, 0x7244803000ULL, 0x2000));
    assert(lf_probe_map_memory_remove(&state, 0x722d306000ULL, 0x72447df000ULL, 0x4000));
    assert(lf_probe_backing_unmapped(state.maps, 0x72447df000ULL, 0x4000));
    assert(!state.maps);
    assert(!pthread_mutex_destroy(&state.tracking_lock));
}

static void child_vi_sm_request(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false);
}

static void child_vi_session_request(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:m", false);
}

static void child_vi_system_request(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:s", false);
}

static void child_vi_application_request(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:u", false);
}

static void child_vi_initializing_request(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, true, "sm:", false);
}

static void child_bad_register_client(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false);
}

static void child_lm_bad_control(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "lm", false);
}

static void child_lm_bad_request(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "lm", false);
}

static void child_apm_bad_get_service(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false);
}

static void child_appletoe_bad_get_service(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false);
}

static void child_appletoe_bad_control(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false);
}

static const char *ipc_test_stop_session;

static void child_ipc_stop_request(void) {
    landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, ipc_test_stop_session, false);
}

static void expect_ipc_stop(const char *session, const char *message) {
    char log[8192];
    ipc_test_stop_session = session;
    run_child_capture(child_ipc_stop_request, log, sizeof log);
    assert(strstr(log, "session="));
    assert(strstr(log, "[landfall] stopped at unsupported session"));
    assert(strstr(log, message));
}

static void check_ipc_boundary(void) {
    char log[8192];
    memset(&ipc_test_cpu, 0, sizeof ipc_test_cpu);
    memset(ipc_test_msg, 0, sizeof ipc_test_msg);
    ipc_test_cpu.tpidrro = (uintptr_t)ipc_test_msg;
    ipc_test_cpu.x[0] = 0x117;
    ipc_test_cpu.x[1] = 0x7090000000ULL;
    ipc_test_cpu.x[2] = 0x117;
    ipc_test_cpu.x[3] = 1;
    landfall_device_probe = true;

    set_tipc_service(ipc_test_msg, "vi:m");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);

    memset(ipc_test_msg, 0, sizeof ipc_test_msg);
    ipc_test_msg[0] = 4;
    ipc_test_msg[1] = 8;
    run_child_capture(child_vi_session_request, log, sizeof log);
    assert(strstr(log, "session=vi:m"));
    assert(strstr(log, "[landfall] stopped at unsupported session vi:m"));

    set_tipc_service(ipc_test_msg, "vi:m");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, true, "sm:", false) == LF_IPC_PASS);

    uint32_t policy = 1;
    set_direct_request(ipc_test_msg, 2, &policy, sizeof policy);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:m", false) == LF_IPC_PASS);

    policy = 2;
    set_direct_request(ipc_test_msg, 2, &policy, sizeof policy);
    expect_ipc_stop("vi:m", "session=vi:m");
    policy = 1;
    set_direct_request(ipc_test_msg, 3, &policy, sizeof policy);
    expect_ipc_stop("vi:m", "session=vi:m");
    uint32_t two_words[2] = {1, 0};
    set_direct_request(ipc_test_msg, 2, two_words, sizeof two_words);
    expect_ipc_stop("vi:m", "session=vi:m");

    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IApplicationDisplayService", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 102, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IApplicationDisplayService", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 101, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IApplicationDisplayService", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 100, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IApplicationDisplayService", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 103, NULL, 0);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_direct_request(ipc_test_msg, 102, &policy, sizeof policy);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    uint8_t display_name[0x40] = {0};
    memcpy(display_name, "Default", 7);
    set_direct_request(ipc_test_msg, 1010, display_name, sizeof display_name);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IApplicationDisplayService", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 1010, display_name, sizeof display_name - 4);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    memcpy(display_name, "External", 9);
    set_direct_request(ipc_test_msg, 1010, display_name, sizeof display_name);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");

    uint8_t open_layer_output[0x100] = {0};
    uint64_t open_layer_addr = (uintptr_t)open_layer_output;
    set_vi_open_layer_request(ipc_test_msg, 1, 0x1234, open_layer_addr);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IApplicationDisplayService", false) == LF_IPC_PASS);
    set_vi_open_layer_request(ipc_test_msg, 1, 0x1234, open_layer_addr);
    ipc_test_msg[1] = 0x8000001bu;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_open_layer_request(ipc_test_msg, 1, 0x1234, open_layer_addr);
    ipc_test_msg[1] = 0x8000001du;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_open_layer_request(ipc_test_msg, 0, 0x1234, open_layer_addr);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_open_layer_request(ipc_test_msg, 1, 0, open_layer_addr);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_open_layer_request(ipc_test_msg, 1, 0x1234, open_layer_addr);
    memcpy(ipc_test_msg + 12, "External", 8);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_open_layer_request(ipc_test_msg, 1, 0x1234, open_layer_addr);
    ipc_test_msg[27] = 1;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_open_layer_request(ipc_test_msg, 1, 0x1234, open_layer_addr);
    ipc_test_msg[0] = 6;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_open_layer_request(ipc_test_msg, 1, 0x1234, open_layer_addr);
    ipc_test_msg[5] = 0xfc;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_open_layer_request(ipc_test_msg, 1, 0x1234, 0);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_open_layer_request(ipc_test_msg, 1, 0x1234, open_layer_addr);
    ipc_test_msg[7] |= 1;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    check_vi_open_layer_service();

    set_vi_display_vsync_request(ipc_test_msg, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IApplicationDisplayService", false) == LF_IPC_PASS);
    set_vi_display_vsync_request(ipc_test_msg, 1);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_display_vsync_request(ipc_test_msg, 1ULL << 32);
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_display_vsync_request(ipc_test_msg, 0);
    ipc_test_msg[1] = 0x9;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_display_vsync_request(ipc_test_msg, 0);
    ipc_test_msg[1] = 0xb;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_display_vsync_request(ipc_test_msg, 0);
    ipc_test_msg[6] = 5203;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_display_vsync_request(ipc_test_msg, 0);
    ipc_test_msg[0] = 7;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_display_vsync_request(ipc_test_msg, 0);
    ipc_test_msg[1] |= 0x80000000u;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    set_vi_display_vsync_request(ipc_test_msg, 0);
    ipc_test_msg[0] = 0x01000006u;
    expect_ipc_stop("IApplicationDisplayService", "session=IApplicationDisplayService");
    check_vi_display_vsync_service();

    set_vi_binder_refcount_request(ipc_test_msg, 1, 1, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_refcount_request(ipc_test_msg, 0, 1, 0);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_refcount_request(ipc_test_msg, 1, 0, 0);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_refcount_request(ipc_test_msg, 1, 2, 0);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_refcount_request(ipc_test_msg, 1, 1, 2);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_refcount_request(ipc_test_msg, 1, 1, 0);
    ipc_test_msg[1] = 0xa;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_refcount_request(ipc_test_msg, 1, 1, 0);
    ipc_test_msg[1] = 0xc;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_refcount_request(ipc_test_msg, 1, 1, 0);
    ipc_test_msg[0] = 0x00100006u;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    check_vi_binder_refcount_service();

    set_vi_binder_native_handle_request(ipc_test_msg, 1, 0x0f);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_native_handle_request(ipc_test_msg, 0, 0x0f);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_native_handle_request(ipc_test_msg, 1, 0x0e);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_native_handle_request(ipc_test_msg, 1, 0x0f);
    ipc_test_msg[1] = 0x9;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_native_handle_request(ipc_test_msg, 1, 0x0f);
    ipc_test_msg[1] = 0xb;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_native_handle_request(ipc_test_msg, 1, 0x0f);
    ipc_test_msg[0] = 0x00100006u;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_native_handle_request(ipc_test_msg, 1, 0x0f);
    ipc_test_msg[0] = 0x01000006u;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_native_handle_request(ipc_test_msg, 1, 0x0f);
    ipc_test_msg[1] = 0x8000000au;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_native_handle_request(ipc_test_msg, 1, 0x0f);
    ipc_test_msg[6] = 1;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    check_vi_binder_native_handle_service();

    uintptr_t guest_map_addr = STACK_BASE + 0x10000000u;
    uint8_t *guest_map = mmap((void *)guest_map_addr, 0x4000, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(guest_map == (void *)guest_map_addr);
    uint8_t *guest_input = guest_map + 0x2000;
    uint8_t *guest_output = guest_map + 0x1000;
    uint64_t guest_input_addr = (uintptr_t)guest_input;
    uint64_t guest_output_addr = (uintptr_t)guest_output;
    fill_vi_connect_parcel(guest_input, 0, 2, 0);
    memset(guest_output, 0xcc, 0x1000);
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[1] = (ipc_test_msg[1] & ~0x3c00u) | (2u << 10);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[1] |= 1u << 14;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[1] |= 1u << 20;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[1] = 0xc;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[1] = 0xb0cu;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[2] = (ipc_test_msg[2] & 0xffffu) | (0x6bu << 16);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[2] |= 1;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, 0, guest_output_addr, 0x1000);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[4] = 1;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[7] = 1;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, 0, 0x1000);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 35);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x5000);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[21] = 0x800;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[21] |= 0x10000u;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[13] = 0;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[14] = 2;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[15] = 1;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[16] = 0;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[17] = 9;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[18] = 1;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");

    fill_vi_query_parcel(guest_input, 0);
    set_vi_binder_query_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_query_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[2] = (ipc_test_msg[2] & 0xffffu) | (0x6cu << 16);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[2] = (ipc_test_msg[2] & 0xffffu) | (0x64u << 16);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_query_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[17] = 8;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_query_request(ipc_test_msg, guest_input_addr, guest_output_addr, 23);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_query_request(ipc_test_msg, guest_input_addr, guest_output_addr, 24);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_query_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[18] = 1;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    fill_vi_dequeue_parcel(guest_input, 0, 1920, 1080, 1, 0xb00);
    set_vi_binder_dequeue_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_dequeue_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[2] = (ipc_test_msg[2] & 0xffffu) | (0x6cu << 16);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_dequeue_request(ipc_test_msg, guest_input_addr, guest_output_addr, 71);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_dequeue_request(ipc_test_msg, guest_input_addr, guest_output_addr, 72);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_dequeue_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[17] = 4;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    fill_vi_request_buffer_parcel(guest_input, 0);
    set_vi_binder_request_buffer_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_request_buffer_request(ipc_test_msg, guest_input_addr, guest_output_addr, 395);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_request_buffer_request(ipc_test_msg, guest_input_addr, guest_output_addr, 396);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_request_buffer_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[2] = (ipc_test_msg[2] & 0xffffu) | (0x6cu << 16);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_request_buffer_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[17] = 2;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    fill_vi_preallocated_parcel(guest_input, 0, 7, 0);
    set_vi_binder_set_preallocated_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_set_preallocated_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[2] = (ipc_test_msg[2] & 0xffffu) | (0x6cu << 16);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_set_preallocated_request(ipc_test_msg, guest_input_addr, guest_output_addr, 15);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_set_preallocated_request(ipc_test_msg, guest_input_addr, guest_output_addr, 16);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_set_preallocated_request(ipc_test_msg, guest_input_addr, guest_output_addr, 0x1000);
    ipc_test_msg[17] = 13;
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    set_vi_binder_transact_shape(ipc_test_msg, guest_input_addr, 192, 7, guest_output_addr, 36);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_vi_binder_transact_shape(ipc_test_msg, guest_input_addr, 192, 7, guest_output_addr, 35);
    expect_ipc_stop("IHOSBinderDriver", "session=IHOSBinderDriver");
    check_vi_binder_transact_service();
    check_vi_binder_query_service();
    check_vi_binder_set_preallocated_service();
    check_vi_handheld_buffer();
    check_vi_binder_dequeue_service();
    check_vi_queue_parcel();
    check_vi_binder_queue_validation();
    check_vi_binder_queue_service();
    check_landfall_presenter_bridge();
    check_landfall_presenter_diagnostics();
    check_vi_binder_request_buffer_service();
    assert(!munmap(guest_map, 0x4000));

    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IHOSBinderDriver", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "ISystemDisplayService", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IManagerDisplayService", false) == LF_IPC_PASS);

    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:m", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:m", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 1);
    expect_ipc_stop("vi:m", "session=vi:m");

    set_tipc_service(ipc_test_msg, "vi:s");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:s", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 1, &policy, sizeof policy);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:s", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 0, &policy, sizeof policy);
    expect_ipc_stop("vi:s", "session=vi:s");

    set_tipc_service(ipc_test_msg, "vi:u");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:u", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 0, &policy, sizeof policy);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:u", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 1, &policy, sizeof policy);
    expect_ipc_stop("vi:u", "session=vi:u");

    set_tipc_register_client(ipc_test_msg);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    static const struct { unsigned word; uint32_t value; } bad_register_client[] = {
        {0, 17}, {1, 0x80000001u}, {1, 0x80000400u}, {2, 0x201u}, {2, 3},
    };
    for (unsigned i = 0; i < sizeof bad_register_client / sizeof *bad_register_client; i++) {
        set_tipc_register_client(ipc_test_msg);
        ipc_test_msg[bad_register_client[i].word] = bad_register_client[i].value;
        run_child_capture(child_bad_register_client, log, sizeof log);
        assert(strstr(log, "session=sm:"));
        assert(strstr(log, "[landfall] stopped at unsupported session sm:"));
    }
    set_control_request(ipc_test_msg, 3);
    ipc_test_msg[1] |= 0x400u;
    expect_ipc_stop("lm", "session=lm");
    set_control_request(ipc_test_msg, 3);
    ipc_test_msg[1] |= 0x40000000u;
    expect_ipc_stop("lm", "session=lm");
    set_control_request(ipc_test_msg, 3);
    ipc_test_msg[0] = 7 | (0xfu << 16) | (0xfu << 20) | (0xfu << 24) | (0xfu << 28);
    expect_ipc_stop("lm", "session=lm");
    set_control_request(ipc_test_msg, 3);
    ipc_test_msg[1] = 0x3ffu;
    expect_ipc_stop("lm", "session=lm");

    set_tipc_service(ipc_test_msg, "nvdrv");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, true, "sm:", false) == LF_IPC_PASS);
    set_tipc_service(ipc_test_msg, "lm");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    set_tipc_service(ipc_test_msg, "apm");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    ipc_test_msg[1] = 3;
    run_child_capture(child_apm_bad_get_service, log, sizeof log);
    assert(strstr(log, "session=sm:"));
    assert(strstr(log, "[landfall] stopped at unsupported session sm:"));
    set_tipc_service(ipc_test_msg, "appletOE");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    ipc_test_msg[1] = 3;
    run_child_capture(child_appletoe_bad_get_service, log, sizeof log);
    assert(strstr(log, "session=sm:"));
    assert(strstr(log, "[landfall] stopped at unsupported session sm:"));
    set_tipc_service(ipc_test_msg, "aoc:u");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    ipc_test_msg[3] = 'v';
    run_child_capture(child_appletoe_bad_get_service, log, sizeof log);
    assert(strstr(log, "session=sm:"));
    assert(strstr(log, "[landfall] stopped at unsupported service aoc:v"));
    set_tipc_service(ipc_test_msg, "audren:u");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    set_tipc_service(ipc_test_msg, "miss:uu");
    run_child_capture(child_appletoe_bad_get_service, log, sizeof log);
    assert(strstr(log, "[landfall] stopped at unsupported service miss:uu"));
    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "audren:u", false) == LF_IPC_PASS);
    set_session_close(ipc_test_msg);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "audren:u", false) == LF_IPC_PASS);
    set_session_close(ipc_test_msg);
    expect_ipc_stop("miss:uu", "session=miss:uu");
    set_tipc_service(ipc_test_msg, "hid");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    set_tipc_service(ipc_test_msg, "acc:u0");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    uint64_t applet_resource_user_id = 0x1234;
    set_send_pid_direct_request(ipc_test_msg, 0, &applet_resource_user_id,
                                sizeof applet_resource_user_id);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    applet_resource_user_id = 0x1235;
    set_send_pid_direct_request(ipc_test_msg, 0, &applet_resource_user_id,
                                sizeof applet_resource_user_id);
    expect_ipc_stop("hid", "session=hid");
    applet_resource_user_id = 0x1234;
    set_send_pid_direct_request(ipc_test_msg, 1, &applet_resource_user_id,
                                sizeof applet_resource_user_id);
    expect_ipc_stop("hid", "session=hid");
    set_send_pid_direct_request(ipc_test_msg, 0, &applet_resource_user_id, 4);
    expect_ipc_stop("hid", "session=hid");
    set_direct_request(ipc_test_msg, 0, &applet_resource_user_id,
                       sizeof applet_resource_user_id);
    expect_ipc_stop("hid", "session=hid");
    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 0);
    expect_ipc_stop("hid", "session=hid");
    struct { uint32_t revision, pad; uint64_t user_id; } activate = {5, 0, 0x1234};
    set_send_pid_direct_request(ipc_test_msg, 109, &activate, sizeof activate);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    activate.revision = 4;
    set_send_pid_direct_request(ipc_test_msg, 109, &activate, sizeof activate);
    expect_ipc_stop("hid", "session=hid");
    activate.revision = 5;
    activate.pad = 1;
    set_send_pid_direct_request(ipc_test_msg, 109, &activate, sizeof activate);
    expect_ipc_stop("hid", "session=hid");
    activate.pad = 0;
    activate.user_id = 0x1235;
    set_send_pid_direct_request(ipc_test_msg, 109, &activate, sizeof activate);
    expect_ipc_stop("hid", "session=hid");
    activate.user_id = 0x1234;
    set_send_pid_direct_request(ipc_test_msg, 109, &activate, 12);
    expect_ipc_stop("hid", "session=hid");
    struct { uint32_t style, pad; uint64_t user_id; } style = {0x7, 0, 0x1234};
    set_send_pid_direct_request(ipc_test_msg, 100, &style, sizeof style);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    style.style = 0x20;
    set_send_pid_direct_request(ipc_test_msg, 100, &style, sizeof style);
    expect_ipc_stop("hid", "session=hid");
    style.style = 0x1f;
    style.pad = 1;
    set_send_pid_direct_request(ipc_test_msg, 100, &style, sizeof style);
    expect_ipc_stop("hid", "session=hid");
    style.pad = 0;
    style.user_id = 0x1235;
    set_send_pid_direct_request(ipc_test_msg, 100, &style, sizeof style);
    expect_ipc_stop("hid", "session=hid");
    style.user_id = 0x1234;
    set_send_pid_direct_request(ipc_test_msg, 100, &style, 12);
    expect_ipc_stop("hid", "session=hid");
    struct { uint64_t user_id, value; } u64_aruid = {0x1234, 1};
    set_send_pid_direct_request(ipc_test_msg, 120, &u64_aruid, sizeof u64_aruid);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    u64_aruid.value = 2;
    set_send_pid_direct_request(ipc_test_msg, 120, &u64_aruid, sizeof u64_aruid);
    expect_ipc_stop("hid", "session=hid");
    u64_aruid.value = 2;
    set_send_pid_direct_request(ipc_test_msg, 128, &u64_aruid, sizeof u64_aruid);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    u64_aruid.value = 3;
    set_send_pid_direct_request(ipc_test_msg, 128, &u64_aruid, sizeof u64_aruid);
    expect_ipc_stop("hid", "session=hid");
    u64_aruid.value = 0;
    u64_aruid.user_id = 0x1235;
    set_send_pid_direct_request(ipc_test_msg, 120, &u64_aruid, sizeof u64_aruid);
    expect_ipc_stop("hid", "session=hid");
    u64_aruid.user_id = 0x1234;
    set_send_pid_direct_request(ipc_test_msg, 120, &u64_aruid, 12);
    expect_ipc_stop("hid", "session=hid");
    struct { uint32_t id, pad; uint64_t user_id; } npad_mode = {0, 0, 0x1234};
    set_send_pid_direct_request(ipc_test_msg, 124, &npad_mode, sizeof npad_mode);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    set_send_pid_direct_request(ipc_test_msg, 122, &npad_mode, sizeof npad_mode);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    npad_mode.id = 8;
    set_send_pid_direct_request(ipc_test_msg, 124, &npad_mode, sizeof npad_mode);
    expect_ipc_stop("hid", "session=hid");
    npad_mode.id = 0;
    npad_mode.pad = 1;
    set_send_pid_direct_request(ipc_test_msg, 124, &npad_mode, sizeof npad_mode);
    expect_ipc_stop("hid", "session=hid");
    uint32_t npad_ids[9] = {0, 1, 2, 3, 4, 5, 6, 7, 0x20};
    uintptr_t hid_ids_addr = STACK_BASE + 0x10000000u;
    uint8_t *hid_ids_map = mmap((void *)hid_ids_addr, 0x1000, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(hid_ids_map == (void *)hid_ids_addr);
    memcpy(hid_ids_map, npad_ids, sizeof npad_ids);
    set_send_pid_pointer_request(ipc_test_msg, 102, hid_ids_addr, sizeof npad_ids,
                                 &applet_resource_user_id, sizeof applet_resource_user_id);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    set_send_pid_pointer_request(ipc_test_msg, 102, hid_ids_addr, sizeof npad_ids - 4,
                                 &applet_resource_user_id, sizeof applet_resource_user_id);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    set_send_pid_pointer_request(ipc_test_msg, 102, hid_ids_addr, sizeof npad_ids - 1,
                                 &applet_resource_user_id, sizeof applet_resource_user_id);
    expect_ipc_stop("hid", "session=hid");
    set_send_pid_pointer_request(ipc_test_msg, 102, hid_ids_addr, sizeof npad_ids,
                                 &applet_resource_user_id, 4);
    expect_ipc_stop("hid", "session=hid");
    set_send_pid_pointer_request(ipc_test_msg, 102, 0, sizeof npad_ids,
                                 &applet_resource_user_id, sizeof applet_resource_user_id);
    expect_ipc_stop("hid", "session=hid");
    set_send_pid_pointer_request(ipc_test_msg, 102, hid_ids_addr, sizeof npad_ids,
                                 &applet_resource_user_id, sizeof applet_resource_user_id);
    ipc_test_msg[5] |= 1;
    expect_ipc_stop("hid", "session=hid");
    applet_resource_user_id = 0x1235;
    set_send_pid_pointer_request(ipc_test_msg, 102, hid_ids_addr, sizeof npad_ids,
                                 &applet_resource_user_id, sizeof applet_resource_user_id);
    expect_ipc_stop("hid", "session=hid");
    applet_resource_user_id = 0x1234;
    assert(!munmap(hid_ids_map, 0x1000));
    struct {
        uint32_t handle, amp_low, freq_low, amp_high, freq_high, pad;
        uint64_t user_id;
    } vibration = {3, 0, 0x43200000u, 0, 0x43a00000u, 0, 0x1234};
    _Static_assert(sizeof vibration == 32, "SendVibrationValue payload");
    set_send_pid_direct_request(ipc_test_msg, 201, &vibration, sizeof vibration);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "hid", false) == LF_IPC_PASS);
    vibration.user_id = 0x1235;
    set_send_pid_direct_request(ipc_test_msg, 201, &vibration, sizeof vibration);
    expect_ipc_stop("hid", "session=hid");
    vibration.user_id = 0x1234;
    vibration.pad = 1;
    set_send_pid_direct_request(ipc_test_msg, 201, &vibration, sizeof vibration);
    expect_ipc_stop("hid", "session=hid");
    vibration.pad = 0;
    vibration.handle = 0x00020003u;
    set_send_pid_direct_request(ipc_test_msg, 201, &vibration, sizeof vibration);
    expect_ipc_stop("hid", "session=hid");
    vibration.handle = 0x00003003u;
    set_send_pid_direct_request(ipc_test_msg, 201, &vibration, sizeof vibration);
    expect_ipc_stop("hid", "session=hid");
    vibration.handle = 2;
    set_send_pid_direct_request(ipc_test_msg, 201, &vibration, sizeof vibration);
    expect_ipc_stop("hid", "session=hid");
    vibration.handle = 3;
    set_send_pid_direct_request(ipc_test_msg, 201, &vibration, sizeof vibration - 4);
    expect_ipc_stop("hid", "session=hid");
    set_send_pid_direct_request(ipc_test_msg, 201, &vibration, sizeof vibration);
    ipc_test_msg[0] |= 1u << 16;
    expect_ipc_stop("hid", "session=hid");
    uint64_t sensor_user_id = 0x1234;
    set_send_pid_direct_request(ipc_test_msg, 305, &sensor_user_id, sizeof sensor_user_id);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "hid", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 305, &sensor_user_id, sizeof sensor_user_id);
    expect_ipc_stop("hid", "session=hid");
    sensor_user_id++;
    set_send_pid_direct_request(ipc_test_msg, 305, &sensor_user_id, sizeof sensor_user_id);
    expect_ipc_stop("hid", "session=hid");

    struct { uint64_t user_id, size0, size1; } seven_six = {0x1234, 0x1000, 0x7f000};
    ipc_test_tmem[0] = (KTransferMem){.obj.type = KOBJ_TMEM, .addr = 0x72dc46d000ULL, .size = 0x1000};
    ipc_test_tmem[1] = (KTransferMem){.obj.type = KOBJ_TMEM, .addr = 0x72dc46e000ULL, .size = 0x7f000};
    set_send_pid_handles_request(ipc_test_msg, 306, 0x501, 0x502, &seven_six, sizeof seven_six);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "hid", false) == LF_IPC_PASS);
    set_send_pid_handles_request(ipc_test_msg, 307, 0x501, 0x502, &seven_six, sizeof seven_six);
    expect_ipc_stop("hid", "session=hid");
    seven_six.user_id = 0x1235;
    set_send_pid_handles_request(ipc_test_msg, 306, 0x501, 0x502, &seven_six, sizeof seven_six);
    expect_ipc_stop("hid", "session=hid");
    seven_six.user_id = 0x1234;
    seven_six.size0 = 0x2000;
    set_send_pid_handles_request(ipc_test_msg, 306, 0x501, 0x502, &seven_six, sizeof seven_six);
    expect_ipc_stop("hid", "session=hid");
    seven_six.size0 = 0x1001;
    ipc_test_tmem[0].size = 0x1001;
    set_send_pid_handles_request(ipc_test_msg, 306, 0x501, 0x502, &seven_six, sizeof seven_six);
    expect_ipc_stop("hid", "session=hid");
    ipc_test_tmem[0].size = 0x1000;
    seven_six.size0 = 0x1000;
    ipc_test_tmem[1].addr = 0x72dc46f000ULL;
    set_send_pid_handles_request(ipc_test_msg, 306, 0x501, 0x502, &seven_six, sizeof seven_six);
    expect_ipc_stop("hid", "session=hid");
    ipc_test_tmem[1].addr = 0x72dc46e000ULL;
    set_send_pid_handles_request(ipc_test_msg, 306, 0x117, 0x502, &seven_six, sizeof seven_six);
    expect_ipc_stop("hid", "session=hid");
    set_send_pid_handles_request(ipc_test_msg, 306, 0x501, 0x599, &seven_six, sizeof seven_six);
    expect_ipc_stop("hid", "session=hid");
    set_send_pid_handles_request(ipc_test_msg, 306, 0x501, 0x502, &seven_six, sizeof seven_six - 4);
    expect_ipc_stop("hid", "session=hid");
    set_direct_request(ipc_test_msg, 0, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IAppletResource", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 1, NULL, 0);
    expect_ipc_stop("IAppletResource", "session=IAppletResource");
    set_control_request(ipc_test_msg, 0);
    expect_ipc_stop("IAppletResource", "session=IAppletResource");
    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "acc:u0", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "acc:u0", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 1, 2, NULL, 0);
    ipc_test_msg[1] = 0xc0d;
    ipc_test_msg[14] = 0x80;
    ipc_test_msg[15] = 0x3ffff6a0;
    void *acc_page = mmap((void *)(uintptr_t)(STACK_BASE + 0x3ffff000), 4096,
                          PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(acc_page != MAP_FAILED);
    ipc_test_msg[16] = 0x800072;
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "acc:u0", false) == LF_IPC_PASS);
    ipc_test_msg[14] = 0x7f;
    expect_ipc_stop("acc:u0", "session=acc:u0");
    ipc_test_msg[14] = 0x80;
    ipc_test_msg[16] = 0x7f0072;
    expect_ipc_stop("acc:u0", "session=acc:u0");
    ipc_test_msg[16] = 0x800072;
    ipc_test_msg[15] = 0;
    assert(munmap(acc_page, 4096) == 0);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    uint64_t acc_pid_placeholder = 0;
    set_send_pid_domain_request(ipc_test_msg, 1, 160, &acc_pid_placeholder,
                                sizeof acc_pid_placeholder);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "acc:u0", false) == LF_IPC_PASS);
    set_send_pid_domain_request(ipc_test_msg, 2, 160, &acc_pid_placeholder,
                                sizeof acc_pid_placeholder);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_send_pid_domain_request(ipc_test_msg, 1, 159, &acc_pid_placeholder,
                                sizeof acc_pid_placeholder);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    acc_pid_placeholder = 1;
    set_send_pid_domain_request(ipc_test_msg, 1, 160, &acc_pid_placeholder,
                                sizeof acc_pid_placeholder);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    acc_pid_placeholder = 0;
    set_send_pid_domain_request(ipc_test_msg, 1, 160, &acc_pid_placeholder, 4);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 160, &acc_pid_placeholder,
                            sizeof acc_pid_placeholder);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_send_pid_direct_request(ipc_test_msg, 160, &acc_pid_placeholder,
                                sizeof acc_pid_placeholder);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 150, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "acc:u0", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 2, 150, NULL, 0);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 149, NULL, 0);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 150, &acc_pid_placeholder,
                            sizeof acc_pid_placeholder);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_send_pid_domain_request(ipc_test_msg, 1, 150, NULL, 0);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_direct_request(ipc_test_msg, 150, NULL, 0);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    const uint8_t acc_user_id[16] = {
        0x4c, 0x41, 0x52, 0x65, 0x63, 0x6f, 0x6d, 0x70,
        0x01, 0, 0, 0, 0, 0, 0, 0x01,
    };
    set_domain_request_data(ipc_test_msg, 1, 101, acc_user_id, sizeof acc_user_id);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "acc:u0", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 2, 101, acc_user_id, sizeof acc_user_id);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 100, acc_user_id, sizeof acc_user_id);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 102, acc_user_id, sizeof acc_user_id);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 101, NULL, 0);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 101, acc_user_id, 8);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 101, acc_user_id, 12);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 101, acc_user_id, 20);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    const uint8_t zero_user_id[16] = {0};
    set_domain_request_data(ipc_test_msg, 1, 101, zero_user_id, sizeof zero_user_id);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_send_pid_domain_request(ipc_test_msg, 1, 101, acc_user_id, sizeof acc_user_id);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_direct_request(ipc_test_msg, 101, acc_user_id, sizeof acc_user_id);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_domain_request_data(ipc_test_msg, 1, 101, acc_user_id, sizeof acc_user_id);
    ipc_test_msg[0] |= 1u << 16;
    expect_ipc_stop("acc:u0", "session=acc:u0");
    set_control_request(ipc_test_msg, 1);
    expect_ipc_stop("acc:u0", "session=acc:u0");
    static const char *const non_graphics_services[] = {
        "ectx:aw", "pctl", "pctl:s", "pctl:a", "pctl:r", "time:u", "fsp-srv",
    };
    for (unsigned i = 0; i < sizeof non_graphics_services / sizeof *non_graphics_services; i++) {
        set_tipc_service(ipc_test_msg, non_graphics_services[i]);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "sm:", false) == LF_IPC_PASS);
    }
    memset(ipc_test_msg, 0, sizeof ipc_test_msg);
    ipc_test_msg[0] = 7;
    ipc_test_msg[1] = 8;
    ipc_test_msg[4] = 0x49434653u;
    ipc_test_msg[5] = 1;
    ipc_test_msg[6] = 3;
    for (unsigned i = 0; i < sizeof non_graphics_services / sizeof *non_graphics_services; i++) {
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                         non_graphics_services[i], false) == LF_IPC_PASS);
    }
    memset(ipc_test_msg, 0, sizeof ipc_test_msg);
    ipc_test_msg[0] = 7;
    ipc_test_msg[1] = 8;
    ipc_test_msg[4] = 0x49434653;
    ipc_test_msg[5] = 1;
    ipc_test_msg[6] = 3;
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "lm", false) == LF_IPC_PASS);
    ipc_test_msg[6] = 0;
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "lm", false) == LF_IPC_PASS);
    ipc_test_msg[6] = 4;
    run_child_capture(child_lm_bad_control, log, sizeof log);
    assert(strstr(log, "session=lm"));
    assert(strstr(log, "[landfall] stopped at unsupported session lm"));
    memset(ipc_test_msg, 0, sizeof ipc_test_msg);
    ipc_test_msg[0] = 7;
    ipc_test_msg[1] = 8;
    ipc_test_msg[4] = 0x49434653;
    ipc_test_msg[5] = 1;
    ipc_test_msg[6] = 3;
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    ipc_test_msg[6] = 0;
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    ipc_test_msg[6] = 4;
    run_child_capture(child_appletoe_bad_control, log, sizeof log);
    assert(strstr(log, "session=appletOE"));
    assert(strstr(log, "[landfall] stopped at unsupported session appletOE"));
    set_applet_oe_open_proxy(ipc_test_msg);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    static const struct { unsigned word; uint32_t value; } bad_open_proxy[] = {
        {1, 0x8000000fu}, {2, 2}, {5, 0xffff8002u}, {8, 0x00180002u},
        {9, 2}, {13, 0}, {14, 1}, {16, 1},
    };
    for (unsigned i = 0; i < sizeof bad_open_proxy / sizeof *bad_open_proxy; i++) {
        set_applet_oe_open_proxy(ipc_test_msg);
        ipc_test_msg[bad_open_proxy[i].word] = bad_open_proxy[i].value;
        run_child_capture(child_appletoe_bad_control, log, sizeof log);
        assert(strstr(log, "session=appletOE"));
        assert(strstr(log, "[landfall] stopped at unsupported session appletOE"));
    }
    static const struct { uint32_t object, command; } applet_domain[] = {
        {2, 20}, {2, 11}, {2, 0}, {2, 1}, {2, 2}, {7, 1}, {2, 3}, {2, 4}, {2, 1000},
        {5, 900}, {6, 91}, {3, 130}, {5, 0}, {5, 1}, {5, 9}, {7, 10},
    };
    for (unsigned i = 0; i < sizeof applet_domain / sizeof *applet_domain; i++) {
        set_applet_domain_request(ipc_test_msg, applet_domain[i].object, applet_domain[i].command);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    }
    set_applet_domain_request(ipc_test_msg, 5, 0);
    ipc_test_msg[2] = 2;
    ipc_test_msg[3] = 0x109;
    ipc_test_msg[12] = 10;
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    memset(ipc_test_msg, 0, sizeof ipc_test_msg);
    ipc_test_msg[0] = 6;
    ipc_test_msg[1] = 13;
    ipc_test_msg[4] = 0x00130001u;
    ipc_test_msg[5] = 6;
    ipc_test_msg[8] = 0x49434653u;
    ipc_test_msg[9] = 1;
    ipc_test_msg[10] = 13;
    ipc_test_msg[12] = 0x00010000u;
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    ipc_test_msg[12] = 0x00020000u;
    run_child_capture(child_appletoe_bad_control, log, sizeof log);
    assert(strstr(log, "session=appletOE"));
    assert(strstr(log, "[landfall] stopped at unsupported session appletOE"));
    memset(ipc_test_msg, 0, sizeof ipc_test_msg);
    ipc_test_msg[0] = 6;
    ipc_test_msg[1] = 13;
    ipc_test_msg[4] = 0x00110001u;
    ipc_test_msg[5] = 6;
    ipc_test_msg[8] = 0x49434653u;
    ipc_test_msg[9] = 1;
    ipc_test_msg[10] = 16;
    ipc_test_msg[12] = 0;
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    ipc_test_msg[12] = 1;
    run_child_capture(child_appletoe_bad_control, log, sizeof log);
    assert(strstr(log, "session=appletOE"));
    assert(strstr(log, "[landfall] stopped at unsupported session appletOE"));
    static const struct { unsigned word; uint32_t value; } bad_get_functions[] = {
        {0, 4}, {1, 13}, {4, 0x00100002u}, {5, 250}, {8, 0x49434654u},
        {9, 0}, {10, 0x1234}, {11, 1},
    };
    for (unsigned i = 0; i < sizeof bad_get_functions / sizeof *bad_get_functions; i++) {
        set_applet_domain_request(ipc_test_msg, 2, 20);
        ipc_test_msg[bad_get_functions[i].word] = bad_get_functions[i].value;
        run_child_capture(child_appletoe_bad_control, log, sizeof log);
        assert(strstr(log, "session=appletOE"));
        assert(strstr(log, "[landfall] stopped at unsupported session appletOE"));
    }
    memset(ipc_test_msg, 0, sizeof ipc_test_msg);
    ipc_test_msg[0] = 6;
    ipc_test_msg[1] = 0x8000000e;
    ipc_test_msg[2] = 1;
    ipc_test_msg[8] = 0x180001;
    ipc_test_msg[9] = 1;
    ipc_test_msg[12] = 0x49434653;
    ipc_test_msg[13] = 1;
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "lm", false) == LF_IPC_PASS);
    ipc_test_msg[14] = 1;
    run_child_capture(child_lm_bad_request, log, sizeof log);
    assert(strstr(log, "session=lm"));
    assert(strstr(log, "[landfall] stopped at unsupported session lm"));

    static const uint8_t zero_input[8] = {0};
    static const char *const pctl_sessions[] = {"pctl", "pctl:s", "pctl:a", "pctl:r"};
    for (unsigned i = 0; i < sizeof pctl_sessions / sizeof *pctl_sessions; i++) {
        set_control_request(ipc_test_msg, 3);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, pctl_sessions[i], false) == LF_IPC_PASS);
        set_control_request(ipc_test_msg, 0);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, pctl_sessions[i], false) == LF_IPC_PASS);
        set_send_pid_domain_request(ipc_test_msg, 1, 1, zero_input, sizeof zero_input);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, pctl_sessions[i], false) == LF_IPC_PASS);
        set_domain_request_data(ipc_test_msg, 2, 1, NULL, 0);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, pctl_sessions[i], false) == LF_IPC_PASS);
        set_domain_close(ipc_test_msg, 2);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, pctl_sessions[i], false) == LF_IPC_PASS);
        set_domain_close(ipc_test_msg, 1);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, pctl_sessions[i], false) == LF_IPC_PASS);
        if (strcmp(pctl_sessions[i], "pctl")) {
            set_session_close(ipc_test_msg);
            assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, pctl_sessions[i], false) == LF_IPC_PASS);
        }
    }
    set_session_close(ipc_test_msg);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "pctl", false) == LF_IPC_PASS);
    set_domain_close(ipc_test_msg, 3);
    expect_ipc_stop("pctl", "session=pctl");
    set_control_request(ipc_test_msg, 2);
    expect_ipc_stop("pctl", "session=pctl");

    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "time:u", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "time:u", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 1, 3, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "time:u", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 1, 20, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "time:u", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 1, 4, NULL, 0);
    expect_ipc_stop("time:u", "session=time:u");
    int64_t timestamp = 946684800;
    set_domain_request_data(ipc_test_msg, 2, 101, &timestamp, sizeof timestamp);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "ITimeZoneService", false) == LF_IPC_PASS);
    expect_ipc_stop("time:u", "session=time:u");
    set_domain_request_data(ipc_test_msg, 2, 101, &timestamp, sizeof timestamp - 4);
    expect_ipc_stop("ITimeZoneService", "session=ITimeZoneService");


    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 2);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_send_pid_domain_request(ipc_test_msg, 1, 1, zero_input, sizeof zero_input);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 1, 1005, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 1, 200, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 2, 4, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 3, 4, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 4, 4, NULL, 0);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_domain_request_data(ipc_test_msg, 1, 4, NULL, 0);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_domain_request_data(ipc_test_msg, 3, 4, &policy, sizeof policy);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_data_storage_request(ipc_test_msg, 0, 0, 0x01007ef00011f001ULL);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_fsp_data_storage_request(ipc_test_msg, 0, 0x12345678u, 0x01007ef00011f001ULL);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_fsp_data_storage_request(ipc_test_msg, 1, 0, 0x01007ef00011f001ULL);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_data_storage_request(ipc_test_msg, 5, 0, 0x01007ef00011f001ULL);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_data_storage_request(ipc_test_msg, 0, 0, 0x01007ef00011f001ULL);
    ipc_test_msg[5] = 2;
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_data_storage_request(ipc_test_msg, 0, 0, 0x01007ef00011f001ULL);
    ipc_test_msg[10] = 201;
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_data_storage_request(ipc_test_msg, 0, 0, 0x01007ef00011f001ULL);
    ipc_test_msg[10] = 203;
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_data_storage_request(ipc_test_msg, 0, 0, 0x01007ef00011f001ULL);
    ipc_test_msg[0] |= 1u << 16;
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_domain_request_data(ipc_test_msg, 1, 202, NULL, 0);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_domain_request_data(ipc_test_msg, 1, 202, &policy, 8);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_domain_request_data(ipc_test_msg, 1, 202, &policy, 12);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    uint8_t fsp_extra_data[20] = {0};
    uint8_t save_request[72] = {[0] = 1, [40] = 1};
    memcpy(save_request + 16, g_user_id, sizeof g_user_id);
    set_domain_request_data(ipc_test_msg, 1, 51, save_request, sizeof save_request);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "fsp-srv", false) == LF_IPC_PASS);
    save_request[8] = 1;
    set_domain_request_data(ipc_test_msg, 1, 51, save_request, sizeof save_request);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    save_request[8] = 0;
    save_request[16] ^= 1;
    set_domain_request_data(ipc_test_msg, 1, 51, save_request, sizeof save_request);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_domain_request_data(ipc_test_msg, 1, 202, fsp_extra_data, sizeof fsp_extra_data);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_send_pid_domain_request(ipc_test_msg, 1, 202, fsp_extra_data, 16);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_direct_request(ipc_test_msg, 202, fsp_extra_data, 16);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_read_object_request(ipc_test_msg, 3, 0, 0x50);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_fsp_read_object_request(ipc_test_msg, 1, 0, 0x50);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_read_object_request(ipc_test_msg, 4, 0, 0x50);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_read_request(ipc_test_msg, 0x385d2aec4ULL, 0x250650);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    ipc_test_msg[2] = 0x123;
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_read_request(ipc_test_msg, 0x385d2aec4ULL, 0x250650);
    ipc_test_msg[4] = 0x2000001eu;
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_read_request(ipc_test_msg, 0x385d2aec4ULL, 0x250650);
    ipc_test_msg[0] = 0x02000006u;
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_read_request(ipc_test_msg, 0x385d2aec4ULL, 0x250650);
    ipc_test_msg[8] = 0x001c0001u;
    ipc_test_msg[1] = 15;
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_fsp_read_request(ipc_test_msg, 0x385d2aec4ULL, 0x250650);
    ipc_test_msg[1] = 0x3ffu;
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_domain_close(ipc_test_msg, 2);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_domain_close(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "fsp-srv", false) == LF_IPC_PASS);
    set_domain_close(ipc_test_msg, 1);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");
    set_domain_close(ipc_test_msg, 4);
    expect_ipc_stop("fsp-srv", "session=fsp-srv");

    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "lm", false) == LF_IPC_PASS);
    set_control_request(ipc_test_msg, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "lm", false) == LF_IPC_PASS);
    set_send_pid_domain_request(ipc_test_msg, 1, 0, zero_input, sizeof zero_input);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "lm", false) == LF_IPC_PASS);
    set_lm_logger_request(ipc_test_msg);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "lm", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 2, 1, NULL, 0);
    expect_ipc_stop("lm", "session=lm");

    set_direct_request(ipc_test_msg, 0, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "apm", false) == LF_IPC_PASS);
    set_direct_request(ipc_test_msg, 1, NULL, 0);
    expect_ipc_stop("apm", "session=apm");
    uint32_t performance[2] = {0, 0x92220008u};
    set_direct_request(ipc_test_msg, 0, performance, sizeof performance);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "apm:ISession", false) == LF_IPC_PASS);
    performance[1] = 0x92220009u;
    set_direct_request(ipc_test_msg, 0, performance, sizeof performance);
    expect_ipc_stop("apm:ISession", "session=apm:ISession");
    performance[1] = 0x92220008u;
    set_direct_request(ipc_test_msg, 0, performance, sizeof performance);
    ipc_test_msg[5] = 2;
    expect_ipc_stop("apm:ISession", "session=apm:ISession");
    set_direct_request(ipc_test_msg, 0, performance, sizeof performance);
    ipc_test_msg[7] = 1;
    expect_ipc_stop("apm:ISession", "session=apm:ISession");
    set_direct_request(ipc_test_msg, 0, performance, sizeof performance);
    ipc_test_msg[4] = 0x49434654u;
    expect_ipc_stop("apm:ISession", "session=apm:ISession");
    uint32_t short_performance[1] = {0};
    set_direct_request(ipc_test_msg, 0, short_performance, sizeof short_performance);
    expect_ipc_stop("apm:ISession", "session=apm:ISession");
    set_direct_request(ipc_test_msg, 0, performance, 4);
    expect_ipc_stop("apm", "session=apm");

    set_control_request(ipc_test_msg, 3);
    ipc_test_msg[5] = 2;
    expect_ipc_stop("lm", "session=lm");
    set_control_request(ipc_test_msg, 3);
    ipc_test_msg[7] = 1;
    expect_ipc_stop("lm", "session=lm");
    set_control_request(ipc_test_msg, 3);
    ipc_test_msg[1] = 9;
    expect_ipc_stop("lm", "session=lm");

    set_applet_oe_open_proxy(ipc_test_msg);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    static const struct { uint32_t object, command; } applet_no_data[] = {
        {2, 20}, {2, 11}, {2, 0}, {2, 1}, {2, 2}, {2, 3}, {2, 4}, {2, 1000},
        {7, 1}, {7, 10}, {5, 900}, {5, 0}, {5, 1}, {5, 5}, {5, 6}, {5, 9}, {5, 50},
        {6, 44}, {6, 91}, {3, 21}, {3, 40}, {3, 130}, {3, 210},
    };
    for (unsigned i = 0; i < sizeof applet_no_data / sizeof *applet_no_data; i++) {
        set_domain_request_data(ipc_test_msg, applet_no_data[i].object, applet_no_data[i].command, NULL, 0);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    }
    set_domain_request_data(ipc_test_msg, 5, 50, zero_input, 4);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 3, 40, zero_input, 4);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 5, 54, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "appletOE", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 5, 54, zero_input, 4);
    expect_ipc_stop("appletOE", "session=appletOE");
    uint32_t recording_state = 1;
    set_domain_request_data(ipc_test_msg, 3, 67, &recording_state, sizeof recording_state);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "appletOE", false) == LF_IPC_PASS);
    recording_state = 0;
    set_domain_request_data(ipc_test_msg, 3, 67, &recording_state, sizeof recording_state);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "appletOE", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 3, 68, NULL, 0);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 3, 67, NULL, 0);
    expect_ipc_stop("appletOE", "session=appletOE");
    for (size_t partial = 1; partial < sizeof recording_state; partial++) {
        recording_state = 1;
        set_domain_request_data(ipc_test_msg, 3, 67, &recording_state, partial);
        expect_ipc_stop("appletOE", "session=appletOE");
    }
    uint64_t long_recording_state = 1;
    set_domain_request_data(ipc_test_msg, 3, 67, &long_recording_state,
                            sizeof long_recording_state);
    expect_ipc_stop("appletOE", "session=appletOE");
    recording_state = 2;
    set_domain_request_data(ipc_test_msg, 3, 67, &recording_state, sizeof recording_state);
    expect_ipc_stop("appletOE", "session=appletOE");
    recording_state = UINT32_MAX;
    set_domain_request_data(ipc_test_msg, 3, 67, &recording_state, sizeof recording_state);
    expect_ipc_stop("appletOE", "session=appletOE");
    recording_state = 1;
    set_domain_request_data(ipc_test_msg, 5, 67, &recording_state, sizeof recording_state);
    expect_ipc_stop("appletOE", "session=appletOE");
    uint32_t launch_kind = 2;
    set_domain_request_data(ipc_test_msg, 3, 1, &launch_kind, sizeof launch_kind);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    launch_kind = 1;
    set_domain_request_data(ipc_test_msg, 3, 1, &launch_kind, sizeof launch_kind);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "appletOE", false) == LF_IPC_PASS);
    launch_kind = 3;
    set_domain_request_data(ipc_test_msg, 3, 1, &launch_kind, sizeof launch_kind);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 3, 1, NULL, 0);
    expect_ipc_stop("appletOE", "session=appletOE");
    static const uint32_t long_launch_kind[2] = {2, 0};
    set_domain_request_data(ipc_test_msg, 3, 1, long_launch_kind, sizeof long_launch_kind);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 11, 0, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 11, 0, &launch_kind, sizeof launch_kind);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 11, 1, NULL, 0);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 12, 0, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 12, 0, &launch_kind, sizeof launch_kind);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 12, 1, NULL, 0);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_close(ipc_test_msg, 12);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    set_domain_close(ipc_test_msg, 11);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    set_domain_close(ipc_test_msg, 10);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_close(ipc_test_msg, 13);
    expect_ipc_stop("appletOE", "session=appletOE");
    uintptr_t storage_addr = STACK_BASE + 0x10000000u;
    uint8_t *storage_map = mmap((void *)storage_addr, 0x1000, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(storage_map == (void *)storage_addr);
    memset(storage_map, 0, 0x1000);
    strcpy((char *)storage_map, "/entry");
    strcpy((char *)storage_map + 0x400, "/next");
    uint64_t fs_paths[2] = {storage_addr, storage_addr + 0x400};
    uint64_t fs_buffer_addr = storage_addr + 0x800;
    Service fs_object = {.name = "IFileSystem", .handler = ipc_parse_service_handler};
    Service file_object = {.name = "IFile", .handler = ipc_parse_service_handler};
    Service dir_object = {.name = "IDirectory", .handler = ipc_parse_service_handler};
    Service fsp_object = {.name = "fsp-srv", .handler = ipc_parse_service_handler};
    Service time_object = {.name = "time:u", .handler = ipc_parse_service_handler};
    Service time_zone_object = {.name = "ITimeZoneService", .handler = ipc_parse_service_handler};
    Domain fs_domain = {.objs = {[4] = &fs_object, [5] = &file_object, [6] = &dir_object}};
    KSession fs_session = {.domain = &fs_domain};
    assert(ipc_domain_service_is(&fs_session, 4, "IFileSystem"));
    assert(ipc_domain_service_is(&fs_session, 5, "IFile"));
    assert(ipc_domain_service_is(&fs_session, 6, "IDirectory"));
    assert(!ipc_domain_service_is(&fs_session, 4, "IStorage"));
    assert(!ipc_domain_service_is(&fs_session, 7, "IFileSystem"));
    assert(!ipc_domain_service_is(&fs_session, 256, "IFileSystem"));
    Domain fsp_domain = {.objs = {[4] = &fs_object, [5] = &file_object, [6] = &dir_object}};
    KSession fsp_session = {.svc = &fsp_object, .domain = &fsp_domain};
    assert(!strcmp(lf_domain_child_name(&fsp_session, 4), "IFileSystem"));
    assert(!strcmp(lf_domain_child_name(&fsp_session, 5), "IFile"));
    assert(!strcmp(lf_domain_child_name(&fsp_session, 6), "IDirectory"));
    assert(!lf_domain_child_name(&fsp_session, 7));
    Domain time_domain = {.objs = {[2] = &time_zone_object}};
    KSession time_session = {.svc = &time_object, .domain = &time_domain};
    assert(!strcmp(lf_domain_child_name(&time_session, 2), "ITimeZoneService"));
    assert(!lf_domain_child_name(&time_session, 3));
    set_domain_close(ipc_test_msg, 4);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IFileSystem", false) == LF_IPC_PASS);
    set_domain_close(ipc_test_msg, 5);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IFile", false) == LF_IPC_PASS);
    set_domain_close(ipc_test_msg, 6);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IDirectory", false) == LF_IPC_PASS);
    set_domain_close(ipc_test_msg, 2);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "ITimeZoneService", false) == LF_IPC_PASS);

    static const uint32_t fs_path_commands[] = {1, 2, 3, 4, 7, 11, 12, 13, 14};
    for (unsigned i = 0; i < sizeof fs_path_commands / sizeof *fs_path_commands; i++) {
        set_domain_paths_request(ipc_test_msg, 4, fs_path_commands[i], NULL, 0,
                                 fs_paths, 1, 0x301);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                         "IFileSystem", false) == LF_IPC_PASS);
    }
    static const uint32_t fs_two_path_commands[] = {5, 6};
    for (unsigned i = 0; i < sizeof fs_two_path_commands / sizeof *fs_two_path_commands; i++) {
        set_domain_paths_request(ipc_test_msg, 4, fs_two_path_commands[i], NULL, 0,
                                 fs_paths, 2, 0x301);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                         "IFileSystem", false) == LF_IPC_PASS);
    }
    set_domain_paths_request(ipc_test_msg, 4, 10, NULL, 0, NULL, 0, 0x301);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IFileSystem", false) == LF_IPC_PASS);
    set_domain_paths_request(ipc_test_msg, 4, 10, NULL, 0, fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");

    struct {
        uint32_t option;
        uint32_t pad;
        int64_t size;
    } create = {.option = 0, .pad = 0, .size = 0x1000};
    set_domain_paths_request(ipc_test_msg, 4, 0, &create, sizeof create, fs_paths, 1, 0x301);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IFileSystem", false) == LF_IPC_PASS);
    create.option = 1;
    set_domain_paths_request(ipc_test_msg, 4, 0, &create, sizeof create, fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    create.option = 0;
    create.size = -1;
    set_domain_paths_request(ipc_test_msg, 4, 0, &create, sizeof create, fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    uint8_t short_payload[12] = {0};
    set_domain_paths_request(ipc_test_msg, 4, 0, short_payload, sizeof short_payload,
                             fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    set_domain_paths_request(ipc_test_msg, 4, 1, short_payload, sizeof short_payload,
                             fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");

    static const uint32_t fs_file_modes[] = {1, 2, 3, 5, 6, 7};
    for (unsigned i = 0; i < sizeof fs_file_modes / sizeof *fs_file_modes; i++) {
        uint32_t mode = fs_file_modes[i];
        set_domain_paths_request(ipc_test_msg, 4, 8, &mode, sizeof mode, fs_paths, 1, 0x301);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                         "IFileSystem", false) == LF_IPC_PASS);
    }
    static const uint32_t fs_bad_file_modes[] = {0, 4, 8, 0xffffffffu};
    for (unsigned i = 0; i < sizeof fs_bad_file_modes / sizeof *fs_bad_file_modes; i++) {
        uint32_t mode = fs_bad_file_modes[i];
        set_domain_paths_request(ipc_test_msg, 4, 8, &mode, sizeof mode, fs_paths, 1, 0x301);
        expect_ipc_stop("IFileSystem", "session=IFileSystem");
    }
    static const uint32_t fs_dir_modes[] = {1, 2, 3, 0x80000001u, 0x80000002u, 0x80000003u};
    for (unsigned i = 0; i < sizeof fs_dir_modes / sizeof *fs_dir_modes; i++) {
        uint32_t mode = fs_dir_modes[i];
        set_domain_paths_request(ipc_test_msg, 4, 9, &mode, sizeof mode, fs_paths, 1, 0x301);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                         "IFileSystem", false) == LF_IPC_PASS);
    }
    static const uint32_t fs_bad_dir_modes[] = {0, 4, 0x80000004u, 0x40000003u};
    for (unsigned i = 0; i < sizeof fs_bad_dir_modes / sizeof *fs_bad_dir_modes; i++) {
        uint32_t mode = fs_bad_dir_modes[i];
        set_domain_paths_request(ipc_test_msg, 4, 9, &mode, sizeof mode, fs_paths, 1, 0x301);
        expect_ipc_stop("IFileSystem", "session=IFileSystem");
    }
    uint32_t mode = 1;
    set_domain_paths_request(ipc_test_msg, 4, 8, &mode, sizeof mode - 1, fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    set_domain_paths_request(ipc_test_msg, 4, 9, NULL, 0, fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    set_domain_paths_request(ipc_test_msg, 4, 5, NULL, 0, fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");

    strcpy((char *)storage_map, "entry");
    set_domain_paths_request(ipc_test_msg, 4, 7, NULL, 0, fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    strcpy((char *)storage_map, "/a/../entry");
    set_domain_paths_request(ipc_test_msg, 4, 7, NULL, 0, fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    memset(storage_map, 'a', 0x301);
    storage_map[0] = '/';
    set_domain_paths_request(ipc_test_msg, 4, 7, NULL, 0, fs_paths, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    memset(storage_map, 0, 0x1000);
    strcpy((char *)storage_map, "/entry");
    strcpy((char *)storage_map + 0x400, "/next");
    set_domain_paths_request(ipc_test_msg, 4, 7, NULL, 0, fs_paths, 1, 0x300);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    set_domain_paths_request(ipc_test_msg, 4, 7, NULL, 0, fs_paths, 1, 0x301);
    ipc_test_msg[2] = (ipc_test_msg[2] & ~0x3fu) | 1u;
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    set_domain_paths_request(ipc_test_msg, 4, 5, NULL, 0, fs_paths, 2, 0x301);
    ipc_test_msg[4] &= ~0x3fu;
    expect_ipc_stop("IFileSystem", "session=IFileSystem");
    uint64_t unmapped_path = 0x1000;
    set_domain_paths_request(ipc_test_msg, 4, 7, NULL, 0, &unmapped_path, 1, 0x301);
    expect_ipc_stop("IFileSystem", "session=IFileSystem");

    struct {
        uint32_t option;
        uint32_t pad;
        int64_t offset;
        uint64_t size;
    } file_op = {.option = 0, .pad = 0, .offset = 0x100, .size = 0x200};
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, false,
                              fs_buffer_addr, 0x200, 1);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IFile", false) == LF_IPC_PASS);
    file_op.option = 1;
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, false,
                              fs_buffer_addr, 0x200, 1);
    expect_ipc_stop("IFile", "session=IFile");
    file_op.option = 0;
    file_op.pad = 1;
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, false,
                              fs_buffer_addr, 0x200, 1);
    expect_ipc_stop("IFile", "session=IFile");
    file_op.pad = 0;
    file_op.offset = -1;
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, false,
                              fs_buffer_addr, 0x200, 1);
    expect_ipc_stop("IFile", "session=IFile");
    file_op.offset = 0x100;
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, false,
                              fs_buffer_addr, 0x1ff, 1);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, false,
                              fs_buffer_addr, 0x200, 0);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, false,
                              fs_buffer_addr, 0x200, 3);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, false,
                              unmapped_path, 0x200, 1);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, true,
                              fs_buffer_addr, 0x200, 1);
    expect_ipc_stop("IFile", "session=IFile");
    file_op.size = 0;
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op, false, 0, 0, 1);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IFile", false) == LF_IPC_PASS);
    file_op.size = 0x200;
    set_domain_buffer_request(ipc_test_msg, 5, 1, &file_op, sizeof file_op, true,
                              fs_buffer_addr, 0x200, 1);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IFile", false) == LF_IPC_PASS);
    set_domain_buffer_request(ipc_test_msg, 5, 1, &file_op, sizeof file_op, true,
                              fs_buffer_addr, 0x200, 0);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_buffer_request(ipc_test_msg, 5, 1, &file_op, sizeof file_op, true,
                              fs_buffer_addr, 0x1ff, 1);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_buffer_request(ipc_test_msg, 5, 1, &file_op, sizeof file_op, false,
                              fs_buffer_addr, 0x200, 1);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_buffer_request(ipc_test_msg, 5, 0, &file_op, sizeof file_op - 4, false,
                              fs_buffer_addr, 0x200, 1);
    expect_ipc_stop("IFile", "session=IFile");
    static const uint32_t file_no_data_commands[] = {2, 4};
    for (unsigned i = 0; i < sizeof file_no_data_commands / sizeof *file_no_data_commands; i++) {
        set_domain_request_data(ipc_test_msg, 5, file_no_data_commands[i], NULL, 0);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                         "IFile", false) == LF_IPC_PASS);
    }
    set_domain_request_data(ipc_test_msg, 5, 2, &file_op, 4);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_buffer_request(ipc_test_msg, 5, 2, NULL, 0, false,
                              fs_buffer_addr, 0x20, 1);
    expect_ipc_stop("IFile", "session=IFile");
    int64_t set_size = 0x1000;
    set_domain_request_data(ipc_test_msg, 5, 3, &set_size, sizeof set_size);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IFile", false) == LF_IPC_PASS);
    set_size = -1;
    set_domain_request_data(ipc_test_msg, 5, 3, &set_size, sizeof set_size);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_request_data(ipc_test_msg, 5, 3, &set_size, 4);
    expect_ipc_stop("IFile", "session=IFile");
    set_domain_request_data(ipc_test_msg, 5, 5, NULL, 0);
    expect_ipc_stop("IFile", "session=IFile");

    set_domain_buffer_request(ipc_test_msg, 6, 0, NULL, 0, false,
                              fs_buffer_addr, 0x310, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IDirectory", false) == LF_IPC_PASS);
    set_domain_buffer_request(ipc_test_msg, 6, 0, NULL, 0, false,
                              fs_buffer_addr, 0x620, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IDirectory", false) == LF_IPC_PASS);
    set_domain_buffer_request(ipc_test_msg, 6, 0, NULL, 0, false, 0, 0, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IDirectory", false) == LF_IPC_PASS);
    set_domain_buffer_request(ipc_test_msg, 6, 0, NULL, 0, false,
                              fs_buffer_addr, 0x310, 1);
    expect_ipc_stop("IDirectory", "session=IDirectory");
    set_domain_buffer_request(ipc_test_msg, 6, 0, NULL, 0, false,
                              fs_buffer_addr, 0x300, 0);
    expect_ipc_stop("IDirectory", "session=IDirectory");
    set_domain_buffer_request(ipc_test_msg, 6, 0, NULL, 0, false,
                              unmapped_path, 0x310, 0);
    expect_ipc_stop("IDirectory", "session=IDirectory");
    set_domain_buffer_request(ipc_test_msg, 6, 0, NULL, 0, true,
                              fs_buffer_addr, 0x310, 0);
    expect_ipc_stop("IDirectory", "session=IDirectory");
    set_domain_request_data(ipc_test_msg, 6, 1, NULL, 0);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "IDirectory", false) == LF_IPC_PASS);
    set_domain_buffer_request(ipc_test_msg, 6, 1, NULL, 0, false,
                              fs_buffer_addr, 0x310, 0);
    expect_ipc_stop("IDirectory", "session=IDirectory");
    set_domain_request_data(ipc_test_msg, 6, 1, &file_op, 4);
    expect_ipc_stop("IDirectory", "session=IDirectory");
    set_domain_request_data(ipc_test_msg, 6, 2, NULL, 0);
    expect_ipc_stop("IDirectory", "session=IDirectory");
    set_applet_storage_read_request(ipc_test_msg, storage_addr, 0x88);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    set_applet_storage_read_request(ipc_test_msg, storage_addr, 0x88);
    ipc_test_msg[1] = 0x00000c0eu;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_applet_storage_read_request(ipc_test_msg, storage_addr, 0x88);
    ipc_test_msg[1] = 0x00000c10u;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_applet_storage_read_request(ipc_test_msg, storage_addr, 0x87);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_applet_storage_read_request(ipc_test_msg, 0, 0x88);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_applet_storage_read_request(ipc_test_msg, storage_addr, 0x88);
    ipc_test_msg[16] = 1;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_applet_storage_read_request(ipc_test_msg, storage_addr, 0x88);
    ipc_test_msg[0] = 0x00000006u;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_applet_storage_read_request(ipc_test_msg, storage_addr, 0x88);
    ipc_test_msg[1] = 0x0000000fu;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_applet_storage_read_request(ipc_test_msg, storage_addr, 0x88);
    ipc_test_msg[2] = 0x88;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_applet_storage_read_request(ipc_test_msg, storage_addr, 0x88);
    ipc_test_msg[14] = 10;
    expect_ipc_stop("appletOE", "session=appletOE");
    assert(!munmap(storage_map, 0x1000));
    uint32_t one = 1;
    set_domain_request_data(ipc_test_msg, 5, 66, &one, sizeof one);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    uint32_t boost_mode = 0;
    set_domain_request_data(ipc_test_msg, 5, 66, &boost_mode, sizeof boost_mode);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "appletOE", false) == LF_IPC_PASS);
    boost_mode = 2;
    set_domain_request_data(ipc_test_msg, 5, 66, &boost_mode, sizeof boost_mode);
    expect_ipc_stop("appletOE", "session=appletOE");
    uint8_t enabled = 1;
    set_domain_request_data(ipc_test_msg, 6, 11, &enabled, sizeof enabled);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 6, 12, &enabled, sizeof enabled);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    set_domain_request_data(ipc_test_msg, 6, 14, &enabled, sizeof enabled);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    uint8_t disabled = 0;
    set_domain_request_data(ipc_test_msg, 6, 16, &disabled, sizeof disabled);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    static const uint8_t focus_modes[][3] = {{0, 0, 1}, {1, 0, 1}};
    for (unsigned i = 0; i < sizeof focus_modes / sizeof *focus_modes; i++) {
        set_domain_request_data(ipc_test_msg, 6, 13, focus_modes[i], sizeof focus_modes[i]);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "appletOE", false) == LF_IPC_PASS);
    }
    static const uint8_t bad_focus[] = {0, 0, 2};
    set_domain_request_data(ipc_test_msg, 6, 13, bad_focus, sizeof bad_focus);
    expect_ipc_stop("appletOE", "session=appletOE");
    uint64_t layer_payload = 1;
    set_domain_request_data(ipc_test_msg, 6, 44, &layer_payload, sizeof layer_payload);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 2, 10, NULL, 0);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 2, 20, NULL, 0);
    ipc_test_msg[8] = 0x49434654u;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 2, 20, NULL, 0);
    ipc_test_msg[9] = 2;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 2, 20, NULL, 0);
    ipc_test_msg[11] = 1;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 2, 20, NULL, 0);
    ipc_test_msg[6] = 1;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 2, 20, NULL, 0);
    ipc_test_msg[4] = 0x000f0001u;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 2, 20, NULL, 0);
    ipc_test_msg[1] = 13;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 2, 20, NULL, 0);
    ipc_test_msg[0] = 0x0f0f0f06u;
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 5, 66, NULL, 0);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 2, 20, zero_input, sizeof zero_input);
    expect_ipc_stop("appletOE", "session=appletOE");

    Domain live_domain = {0};
    Service live_self = {.name = "ISelfController", .handler = ipc_parse_service_handler};
    Service live_other = {.name = "IApplicationFunctions", .handler = ipc_parse_service_handler};
    live_domain.objs[9] = &live_self;
    live_domain.objs[10] = &live_other;
    memset(&ipc_parse_session, 0, sizeof ipc_parse_session);
    ipc_parse_session.obj.type = KOBJ_SESSION;
    ipc_parse_session.domain = &live_domain;
    for (uint32_t extension = 0; extension <= 2; extension++) {
        set_domain_request_data(ipc_test_msg, 9, 62, &extension, sizeof extension);
        assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                         "appletOE", false) == LF_IPC_PASS);
    }
    set_domain_request_data(ipc_test_msg, 9, 62, NULL, 0);
    expect_ipc_stop("appletOE", "session=appletOE");
    for (size_t partial = 1; partial < sizeof(uint32_t); partial++) {
        uint32_t extension = 1;
        set_domain_request_data(ipc_test_msg, 9, 62, &extension, partial);
        expect_ipc_stop("appletOE", "session=appletOE");
    }
    uint64_t oversized_extension = 1;
    set_domain_request_data(ipc_test_msg, 9, 62, &oversized_extension,
                            sizeof oversized_extension);
    expect_ipc_stop("appletOE", "session=appletOE");
    uint32_t bad_extension = 3;
    set_domain_request_data(ipc_test_msg, 9, 62, &bad_extension, sizeof bad_extension);
    expect_ipc_stop("appletOE", "session=appletOE");
    bad_extension = UINT32_MAX;
    set_domain_request_data(ipc_test_msg, 9, 62, &bad_extension, sizeof bad_extension);
    expect_ipc_stop("appletOE", "session=appletOE");
    uint32_t good_extension = 1;
    set_domain_request_data(ipc_test_msg, 6, 62, &good_extension, sizeof good_extension);
    expect_ipc_stop("appletOE", "session=appletOE");
    set_domain_request_data(ipc_test_msg, 10, 62, &good_extension, sizeof good_extension);
    expect_ipc_stop("appletOE", "session=appletOE");
    ipc_parse_session.domain = NULL;
    set_domain_request_data(ipc_test_msg, 9, 62, &good_extension, sizeof good_extension);
    expect_ipc_stop("appletOE", "session=appletOE");
    ipc_parse_session.domain = &live_domain;
    ipc_parse_session.obj.type = KOBJ_THREAD;
    set_domain_request_data(ipc_test_msg, 9, 62, &good_extension, sizeof good_extension);
    expect_ipc_stop("appletOE", "session=appletOE");
    ipc_parse_session.obj.type = KOBJ_SESSION;
    memset(ipc_test_msg, 0, 24 * sizeof *ipc_test_msg);
    ipc_test_msg[0] = 6u | (1u << 16);
    ipc_test_msg[1] = 13;
    ipc_test_msg[4] = (20u << 16) | 1u;
    ipc_test_msg[5] = 9;
    ipc_test_msg[8] = 0x49434653u;
    ipc_test_msg[9] = 1;
    ipc_test_msg[10] = 62;
    ipc_test_msg[12] = 2;
    expect_ipc_stop("appletOE", "session=appletOE");
    memset(ipc_test_msg, 0, 24 * sizeof *ipc_test_msg);
    ipc_test_msg[0] = 6u | (1u << 24);
    ipc_test_msg[1] = 13;
    ipc_test_msg[8] = (20u << 16) | 1u;
    ipc_test_msg[9] = 9;
    ipc_test_msg[12] = 0x49434653u;
    ipc_test_msg[13] = 1;
    ipc_test_msg[14] = 62;
    ipc_test_msg[16] = 2;
    expect_ipc_stop("appletOE", "session=appletOE");
    memset(ipc_test_msg, 0, 24 * sizeof *ipc_test_msg);
    ipc_test_msg[0] = 6;
    ipc_test_msg[1] = 0x80000000u | 13;
    ipc_test_msg[4] = (20u << 16) | 1u;
    ipc_test_msg[5] = 9;
    ipc_test_msg[8] = 0x49434653u;
    ipc_test_msg[9] = 1;
    ipc_test_msg[10] = 62;
    ipc_test_msg[12] = 2;
    expect_ipc_stop("appletOE", "session=appletOE");
    memset(ipc_test_msg, 0, 24 * sizeof *ipc_test_msg);
    ipc_test_msg[0] = 6;
    ipc_test_msg[1] = 0x80000000u | 13;
    ipc_test_msg[2] = 2;  // one copy descriptor; command 62 is plain HIPC only
    ipc_test_msg[3] = 0x1234;
    ipc_test_msg[4] = (20u << 16) | 1u;
    ipc_test_msg[5] = 9;
    ipc_test_msg[8] = 0x49434653u;
    ipc_test_msg[9] = 1;
    ipc_test_msg[10] = 62;
    ipc_test_msg[12] = 2;
    expect_ipc_stop("appletOE", "session=appletOE");
    memset(&ipc_parse_session, 0, sizeof ipc_parse_session);

    set_send_pid_domain_request(ipc_test_msg, 1, 1, zero_input, sizeof zero_input);
    ipc_test_msg[2] |= 0x200u;
    expect_ipc_stop("pctl", "session=pctl");

    set_direct_request(ipc_test_msg, 0, NULL, 0);
    expect_ipc_stop("ectx:aw", "session=ectx:aw");
    uint64_t aoc_zero = 0;
    set_send_pid_direct_request(ipc_test_msg, 50, &aoc_zero, sizeof aoc_zero);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "aoc:u", false) == LF_IPC_PASS);
    aoc_zero = 1;
    set_send_pid_direct_request(ipc_test_msg, 50, &aoc_zero, sizeof aoc_zero);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    aoc_zero = 0;
    set_send_pid_direct_request(ipc_test_msg, 50, &aoc_zero, 4);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 50, &aoc_zero, 12);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_direct_request(ipc_test_msg, 50, &aoc_zero, sizeof aoc_zero);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 49, &aoc_zero, sizeof aoc_zero);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 51, &aoc_zero, sizeof aoc_zero);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_domain_request_data(ipc_test_msg, 1, 50, NULL, 0);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 50, &aoc_zero, sizeof aoc_zero);
    ipc_test_msg[2] |= 2u;
    expect_ipc_stop("aoc:u", "session=aoc:u");

    uintptr_t aoc_page_addr = 0x723ffff000ULL;
    uint8_t *aoc_page = mmap((void *)aoc_page_addr, 0x1000, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(aoc_page == (void *)aoc_page_addr);
    uint64_t aoc_list_addr = 0x723ffffa18ULL;
    uint32_t aoc_list_args[4] = {0, 2, 0, 0};
    set_buffer_request(ipc_test_msg, 3, true, aoc_list_addr, 8,
                       aoc_list_args, sizeof aoc_list_args);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "aoc:u", false) == LF_IPC_PASS);
    set_buffer_request(ipc_test_msg, 3, true, aoc_list_addr, 8,
                       aoc_list_args, sizeof aoc_list_args);
    ipc_test_msg[14] = 1;
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, true, aoc_list_addr, 8,
                       aoc_list_args, sizeof aoc_list_args);
    ipc_test_msg[15] = 1;
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, true, aoc_list_addr, 8,
                       aoc_list_args, sizeof aoc_list_args);
    ipc_test_msg[1] = 0x8000000bu;
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, true, aoc_list_addr, 8,
                       aoc_list_args, sizeof aoc_list_args);
    ipc_test_msg[1] = 0x8000000du;
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 2, true, aoc_list_addr, 8,
                       aoc_list_args, sizeof aoc_list_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 4, true, aoc_list_addr, 8,
                       aoc_list_args, sizeof aoc_list_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, false, aoc_list_addr, 8,
                       aoc_list_args, sizeof aoc_list_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_domain_request_data(ipc_test_msg, 1, 3, aoc_list_args, sizeof aoc_list_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, true, aoc_list_addr, 8,
                       aoc_list_args, sizeof aoc_list_args);
    ipc_test_msg[7] |= 1u;
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, true, aoc_list_addr + 1, 8,
                       aoc_list_args, sizeof aoc_list_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, true, aoc_list_addr, 0,
                       aoc_list_args, sizeof aoc_list_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, true, aoc_list_addr, 6,
                       aoc_list_args, sizeof aoc_list_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, true, 0x723fffeffcULL, 8,
                       aoc_list_args, sizeof aoc_list_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 3, true, 0, 8,
                       aoc_list_args, sizeof aoc_list_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    assert(!munmap(aoc_page, 0x1000));

    uint32_t aoc_prepare_args[4] = {1, 0, 0, 0};
    set_send_pid_direct_request(ipc_test_msg, 7, aoc_prepare_args, sizeof aoc_prepare_args);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "aoc:u", false) == LF_IPC_PASS);
    set_send_pid_direct_request(ipc_test_msg, 7, aoc_prepare_args, sizeof aoc_prepare_args);
    ipc_test_msg[13] = 1;
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 7, aoc_prepare_args, sizeof aoc_prepare_args);
    ipc_test_msg[14] = 1;
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 7, aoc_prepare_args, sizeof aoc_prepare_args);
    ipc_test_msg[15] = 1;
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 7, aoc_prepare_args, 12);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 7, aoc_prepare_args, 20);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 6, aoc_prepare_args, sizeof aoc_prepare_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 8, aoc_prepare_args, sizeof aoc_prepare_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_direct_request(ipc_test_msg, 7, aoc_prepare_args, sizeof aoc_prepare_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_domain_request_data(ipc_test_msg, 1, 7, aoc_prepare_args, sizeof aoc_prepare_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 7, true, 0x723ffffa18ULL, 8,
                       aoc_prepare_args, sizeof aoc_prepare_args);
    expect_ipc_stop("aoc:u", "session=aoc:u");

    aoc_zero = 0;
    set_send_pid_direct_request(ipc_test_msg, 5, &aoc_zero, sizeof aoc_zero);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "aoc:u", false) == LF_IPC_PASS);
    aoc_zero = 1;
    set_send_pid_direct_request(ipc_test_msg, 5, &aoc_zero, sizeof aoc_zero);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    aoc_zero = 0;
    set_send_pid_direct_request(ipc_test_msg, 5, &aoc_zero, 4);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 5, &aoc_zero, 12);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 4, &aoc_zero, sizeof aoc_zero);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 6, &aoc_zero, sizeof aoc_zero);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_direct_request(ipc_test_msg, 5, &aoc_zero, sizeof aoc_zero);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_domain_request_data(ipc_test_msg, 1, 5, NULL, 0);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 5, true, 0x723ffffa18ULL, 8,
                       &aoc_zero, sizeof aoc_zero);
    expect_ipc_stop("aoc:u", "session=aoc:u");

    uint64_t aoc_mount_args[3] = {0x01007ef00011f001ULL, 0, 0};
    set_send_pid_direct_request(ipc_test_msg, 11, aoc_mount_args, 16);
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false,
                                     "aoc:u", false) == LF_IPC_PASS);
    aoc_mount_args[1] = 1;
    set_send_pid_direct_request(ipc_test_msg, 11, aoc_mount_args, 16);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    aoc_mount_args[1] = 0;
    aoc_mount_args[0] = 0;
    set_send_pid_direct_request(ipc_test_msg, 11, aoc_mount_args, 16);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    aoc_mount_args[0] = 0x01007ef00011f001ULL;
    set_send_pid_direct_request(ipc_test_msg, 11, aoc_mount_args, 0);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 11, aoc_mount_args, 8);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 11, aoc_mount_args, 12);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 11, aoc_mount_args, 20);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_direct_request(ipc_test_msg, 12, aoc_mount_args, 16);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_direct_request(ipc_test_msg, 11, aoc_mount_args, 16);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_domain_request_data(ipc_test_msg, 1, 11, aoc_mount_args, 16);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_send_pid_domain_request(ipc_test_msg, 1, 11, aoc_mount_args, 16);
    expect_ipc_stop("aoc:u", "session=aoc:u");
    set_buffer_request(ipc_test_msg, 11, true, 0x723ffffa18ULL, 8,
                       aoc_mount_args, 16);
    expect_ipc_stop("aoc:u", "session=aoc:u");

    Service audio_device = {.name = "IAudioDevice", .handler = test_service_handler};
    assert(service_implemented(&audio_device));
    assert(!service_implemented(NULL));
    set_control_request(ipc_test_msg, 3);
    assert(landfall_device_ipc_route_impl(&ipc_test_cpu, 0x700667970cULL, false,
                                          "IAudioDevice", service_implemented(&audio_device),
                                          false) == LF_IPC_PASS);

    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "nvdrv", true) == LF_IPC_NVDRV);
    landfall_device_probe = false;
    set_tipc_service(ipc_test_msg, "vi:m");
    assert(landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, "vi:m", false) == LF_IPC_NVDRV);
}

static void check_aoc_mount_status(void) {
    Service service = {.name = "aoc:u"};
    IpcReq req = {.cmd = 50, .data_size = 8};
    IpcResp resp = {0};
    aoc_u(&service, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0);
}

static void check_aoc_list_service(void) {
    Service service = {.name = "aoc:u"};
    uint32_t indices[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
    uint32_t request[4] = {0, 2, 0, 0};
    IpcReq req = {
        .cmd = 3,
        .data = (const uint8_t *)request,
        .data_size = sizeof request,
        .nb = 1,
    };
    req.b[0] = (IpcBuf){.addr = (uintptr_t)indices, .size = 8};
    IpcResp resp = {0};
    test_aoc_present[1] = true;
    test_aoc_present[3] = true;

    aoc_u(&service, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 4);
    assert(*(uint32_t *)resp.data == 2);
    assert(indices[0] == 1 && indices[1] == 3 && indices[2] == UINT32_MAX);

    indices[0] = indices[1] = UINT32_MAX;
    request[0] = 1;
    request[1] = 1;
    memset(&resp, 0, sizeof resp);
    aoc_u(&service, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 4);
    assert(*(uint32_t *)resp.data == 1);
    assert(indices[0] == 3 && indices[1] == UINT32_MAX);

    indices[0] = indices[1] = indices[2] = UINT32_MAX;
    request[0] = 0;
    request[1] = 3;
    memset(&resp, 0, sizeof resp);
    aoc_u(&service, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 4);
    assert(*(uint32_t *)resp.data == 2);
    assert(indices[0] == 1 && indices[1] == 3 && indices[2] == UINT32_MAX);

    memset(test_aoc_present, 0, sizeof test_aoc_present);
    indices[0] = indices[1] = UINT32_MAX;
    request[0] = 0;
    request[1] = 2;
    memset(&resp, 0, sizeof resp);
    aoc_u(&service, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 4);
    assert(*(uint32_t *)resp.data == 0);
    assert(indices[0] == UINT32_MAX && indices[1] == UINT32_MAX);
}

static void check_aoc_prepare_service(void) {
    Service service = {.name = "aoc:u"};
    uint32_t request[4] = {1, 0, 0, 0};
    IpcReq req = {
        .cmd = 7,
        .data = (const uint8_t *)request,
        .data_size = sizeof request,
    };
    IpcResp resp = {0};
    aoc_u(&service, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0);
}

static void check_aoc_base_id_service(void) {
    Service service = {.name = "aoc:u"};
    IpcReq req = {.cmd = 5, .data_size = 8};
    IpcResp resp = {0};
    aoc_u(&service, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 8);
    uint64_t base_id;
    memcpy(&base_id, resp.data, sizeof base_id);
    assert(base_id == 0x1000);
}

static void check_aoc_notify_mount_service(void) {
    Service service = {.name = "aoc:u"};
    uint64_t request[2] = {0x01007ef00011f001ULL, 0};
    IpcReq req = {
        .cmd = 11,
        .data = (const uint8_t *)request,
        .data_size = sizeof request,
    };
    IpcResp resp = {0};
    aoc_u(&service, &req, &resp);
    assert(resp.result == 0 && resp.data_size == 0);
}

static void check_prepo_service(void) {
    static void (*const handlers[])(Service *, IpcReq *, IpcResp *) = {
        prepo_a, prepo_a2, prepo_m, prepo_s, prepo_u,
    };
    static const char *const names[] = {
        "prepo:a", "prepo:a2", "prepo:m", "prepo:s", "prepo:u",
    };
    static const struct { uint32_t command, size; } outputs[] = {
        {10300, 4}, {10400, 8}, {30300, 16}, {30600, 16}, {40100, 1},
    };
    static const uint32_t silent[] = {
        10100, 10101, 10102, 10103, 10104, 10105, 10106, 10107,
        10200, 20100, 20101, 20102, 20103, 20200, 30100, 30200,
        30500, 40101,
    };

    for (unsigned i = 0; i < sizeof handlers / sizeof *handlers; i++) {
        Service service = {.name = names[i]};
        IpcReq req = {.cmd = 10300};
        IpcResp resp = {0};
        handlers[i](&service, &req, &resp);
        assert(resp.result == 0 && resp.data_size == 4);
        uint32_t value;
        memcpy(&value, resp.data, sizeof value);
        assert(value == 0);
    }

    for (unsigned i = 0; i < sizeof outputs / sizeof *outputs; i++) {
        Service service = {.name = "prepo:u"};
        IpcReq req = {.cmd = outputs[i].command};
        IpcResp resp = {0};
        memset(resp.data, 0xcc, sizeof resp.data);
        prepo_u(&service, &req, &resp);
        assert(resp.result == 0 && resp.data_size == outputs[i].size);
        for (unsigned j = 0; j < outputs[i].size; j++)
            assert(resp.data[j] == 0);
    }

    for (unsigned i = 0; i < sizeof silent / sizeof *silent; i++) {
        Service service = {.name = "prepo:u"};
        IpcReq req = {.cmd = silent[i]};
        IpcResp resp = {0};
        memset(resp.data, 0xcc, sizeof resp.data);
        prepo_u(&service, &req, &resp);
        assert(resp.result == 0 && resp.data_size == 0);
    }
}

static enum LandfallIpcRoute prepo_ipc_route(const char *session) {
    return landfall_device_ipc_route(&ipc_test_cpu, 0x700667970cULL, false, session, false);
}

static void check_prepo_ipc(void) {
    static const char *const sessions[] = {
        "prepo:a", "prepo:a2", "prepo:m", "prepo:s", "prepo:u",
    };
    static const struct { uint32_t command; size_t payload; } reports[] = {
        {10100, 8}, {10101, 24}, {10102, 8}, {10103, 24},
        {10104, 8}, {10105, 24}, {10106, 16}, {10107, 32},
        {20100, 8}, {20101, 24}, {20102, 16}, {20103, 32},
    };
    static const struct { uint32_t command; size_t payload; } no_buffer[] = {
        {10200, 0}, {10300, 0}, {10400, 0}, {20200, 8},
        {30100, 0}, {30200, 0}, {30300, 0}, {30500, 0},
        {30600, 0}, {40100, 0},
    };
    static const uint32_t unsupported[] = {10500, 30400, 30401, 50100, 90100, 99999};
    static const struct { uint32_t command; size_t payload; } bad_report_sizes[] = {
        {10100, 12}, {10101, 20}, {10106, 8}, {10106, 24},
        {10107, 24}, {10107, 40}, {20102, 8}, {20103, 24},
    };
    static const struct { uint32_t command; size_t payload; } bad_no_buffer_sizes[] = {
        {10300, 4}, {20200, 0}, {20200, 12}, {30300, 8},
    };

    memset(&ipc_test_cpu, 0, sizeof ipc_test_cpu);
    memset(ipc_test_msg, 0, sizeof ipc_test_msg);
    ipc_test_cpu.tpidrro = (uintptr_t)ipc_test_msg;
    ipc_test_cpu.x[0] = 0x117;
    ipc_test_cpu.x[1] = 0x7090000000ULL;
    ipc_test_cpu.x[2] = 0x117;
    ipc_test_cpu.x[3] = 1;
    landfall_device_probe = true;

    for (unsigned i = 0; i < sizeof sessions / sizeof *sessions; i++) {
        set_tipc_service(ipc_test_msg, sessions[i]);
        assert(prepo_ipc_route("sm:") == LF_IPC_PASS);
        set_control_request(ipc_test_msg, 3);
        assert(prepo_ipc_route(sessions[i]) == LF_IPC_PASS);
        set_control_request(ipc_test_msg, 0);
        assert(prepo_ipc_route(sessions[i]) == LF_IPC_PASS);
        set_domain_close(ipc_test_msg, 1);
        assert(prepo_ipc_route(sessions[i]) == LF_IPC_PASS);
    }
    set_domain_close(ipc_test_msg, 2);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_control_request(ipc_test_msg, 1);
    expect_ipc_stop("prepo:u", "session=prepo:u");

    uintptr_t map_addr = STACK_BASE + 0x11000000u;
    uint8_t *map = mmap((void *)map_addr, 0x4000, PROT_READ | PROT_WRITE,
                        MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(map == (void *)map_addr);
    uint64_t x_addr = (uintptr_t)map;
    uint64_t a_addr = (uintptr_t)map + 0x1000;
    uint32_t x_size = 0x100, a_size = 0x200;

    uint8_t payload[32] = {0};
    for (unsigned i = 0; i < sizeof reports / sizeof *reports; i++) {
        for (unsigned send_pid = 0; send_pid < 2; send_pid++) {
            set_prepo_report_request(ipc_test_msg, 1, reports[i].command,
                                     payload, reports[i].payload, send_pid,
                                     x_addr, x_size, a_addr, a_size);
            assert(prepo_ipc_route("prepo:u") == LF_IPC_PASS);
        }
    }
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             0, 0, a_addr, a_size);
    assert(prepo_ipc_route("prepo:u") == LF_IPC_PASS);
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, true,
                             x_addr, x_size, 0, 0);
    assert(prepo_ipc_route("prepo:u") == LF_IPC_PASS);
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, true, 0, 0, 0, 0);
    assert(prepo_ipc_route("prepo:u") == LF_IPC_PASS);

    for (unsigned i = 0; i < sizeof no_buffer / sizeof *no_buffer; i++) {
        uint8_t data[8] = {0};
        const void *input = no_buffer[i].payload ? data : NULL;
        set_domain_request_data(ipc_test_msg, 1, no_buffer[i].command,
                                input, no_buffer[i].payload);
        assert(prepo_ipc_route("prepo:u") == LF_IPC_PASS);
        set_send_pid_domain_request(ipc_test_msg, 1, no_buffer[i].command,
                                    input, no_buffer[i].payload);
        assert(prepo_ipc_route("prepo:u") == LF_IPC_PASS);
    }

    uint8_t agreement = 0;
    set_domain_request_data(ipc_test_msg, 1, 40101, &agreement, 1);
    assert(prepo_ipc_route("prepo:u") == LF_IPC_PASS);
    agreement = 1;
    set_send_pid_domain_request(ipc_test_msg, 1, 40101, &agreement, 1);
    assert(prepo_ipc_route("prepo:u") == LF_IPC_PASS);
    agreement = 2;
    set_domain_request_data(ipc_test_msg, 1, 40101, &agreement, 1);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_domain_request_data(ipc_test_msg, 1, 40101, NULL, 0);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    uint8_t agreement2[2] = {0, 0};
    set_domain_request_data(ipc_test_msg, 1, 40101, agreement2, sizeof agreement2);
    expect_ipc_stop("prepo:u", "session=prepo:u");

    for (unsigned i = 0; i < sizeof bad_report_sizes / sizeof *bad_report_sizes; i++) {
        set_prepo_report_request(ipc_test_msg, 1, bad_report_sizes[i].command,
                                 payload, bad_report_sizes[i].payload, true,
                                 x_addr, x_size, a_addr, a_size);
        expect_ipc_stop("prepo:u", "session=prepo:u");
    }
    for (unsigned i = 0; i < sizeof bad_no_buffer_sizes / sizeof *bad_no_buffer_sizes; i++) {
        uint8_t data[16] = {0};
        set_domain_request_data(ipc_test_msg, 1, bad_no_buffer_sizes[i].command,
                                data, bad_no_buffer_sizes[i].payload);
        expect_ipc_stop("prepo:u", "session=prepo:u");
    }
    for (unsigned i = 0; i < sizeof unsupported / sizeof *unsupported; i++) {
        set_domain_request_data(ipc_test_msg, 1, unsupported[i], NULL, 0);
        expect_ipc_stop("prepo:u", "session=prepo:u");
    }

    set_prepo_report_request(ipc_test_msg, 2, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    expect_ipc_stop("prepo:u", "session=prepo:u");

    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    ipc_test_msg[0] &= ~(1u << 16);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    ipc_test_msg[0] &= ~(1u << 20);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    ipc_test_msg[0] += 1u << 16;
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    ipc_test_msg[0] += 1u << 20;
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    ipc_test_msg[0] |= 1u << 24;
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    ipc_test_msg[0] |= 1u << 28;
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    ipc_test_msg[1] |= 3u << 10;
    expect_ipc_stop("prepo:u", "session=prepo:u");

    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    set_static_descriptor_words(ipc_test_msg + 2, x_addr, x_size, 1);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    set_buffer_descriptor_words(ipc_test_msg + 4, a_addr, a_size, 1);
    expect_ipc_stop("prepo:u", "session=prepo:u");

    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             0, x_size, a_addr, a_size);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             0x12345000ULL, x_size, a_addr, a_size);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, 0, a_addr, a_size);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, 0, a_size);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, 0);
    expect_ipc_stop("prepo:u", "session=prepo:u");

    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, true,
                             x_addr, x_size, a_addr, a_size);
    ipc_test_msg[2] = 0;
    expect_ipc_stop("prepo:u", "session=prepo:u");

    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, true,
                             x_addr, x_size, a_addr, a_size);
    for (unsigned i = 9; i >= 5; i--) ipc_test_msg[i + 1] = ipc_test_msg[i];
    ipc_test_msg[5] = 0xffff8001u;
    ipc_test_msg[2] = 1u | (1u << 1);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, true,
                             x_addr, x_size, a_addr, a_size);
    for (unsigned i = 9; i >= 5; i--) ipc_test_msg[i + 1] = ipc_test_msg[i];
    ipc_test_msg[5] = 0xffff8001u;
    ipc_test_msg[2] = 1u | (1u << 5);
    expect_ipc_stop("prepo:u", "session=prepo:u");

    set_send_pid_direct_request(ipc_test_msg, 10100, payload, 8);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_direct_request(ipc_test_msg, 10300, NULL, 0);
    expect_ipc_stop("prepo:u", "session=prepo:u");
    set_prepo_report_request(ipc_test_msg, 1, 10100, payload, 8, false,
                             x_addr, x_size, a_addr, a_size);
    ipc_test_msg[0] = (ipc_test_msg[0] & 0xffff0000u) | 7u;
    expect_ipc_stop("prepo:u", "session=prepo:u");

    assert(!munmap(map, 0x4000));
    landfall_device_probe = false;
}

static uint32_t ipc_parsed_data_size;
static uint8_t ipc_parsed_data[32];

static void ipc_parse_service_handler(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    ipc_parsed_data_size = req->data_size;
    size_t bytes = req->data_size < sizeof ipc_parsed_data ? req->data_size
                                                           : sizeof ipc_parsed_data;
    if (bytes) memcpy(ipc_parsed_data, req->data, bytes);
    resp->result = 0;
}

static void check_ipc_payload_size(void) {
    Domain domain = {0};
    Service service = {.name = "test:ipc", .handler = ipc_parse_service_handler};
    domain.objs[1] = &service;
    memset(&ipc_parse_session, 0, sizeof ipc_parse_session);
    ipc_parse_session.obj.type = KOBJ_SESSION;
    ipc_parse_session.svc = &service;
    ipc_parse_session.domain = &domain;
    Cpu cpu = {0};
    cpu.tpidrro = (uintptr_t)ipc_test_msg;

    const uint8_t payload[16] = {
        0x4c, 0x41, 0x52, 0x65, 0x63, 0x6f, 0x6d, 0x70,
        0x01, 0, 0, 0, 0, 0, 0, 0x01,
    };
    set_domain_request_data(ipc_test_msg, 1, 101, payload, sizeof payload);
    ipc_parsed_data_size = UINT32_MAX;
    memset(ipc_parsed_data, 0, sizeof ipc_parsed_data);
    assert(ipc_handle_request(&cpu, 0x117) == 0);
    assert(ipc_parsed_data_size == sizeof payload);
    assert(!memcmp(ipc_parsed_data, payload, sizeof payload));

    set_domain_request_data(ipc_test_msg, 1, 150, NULL, 0);
    ipc_parsed_data_size = UINT32_MAX;
    assert(ipc_handle_request(&cpu, 0x117) == 0);
    assert(ipc_parsed_data_size == 0);

    ipc_parse_session.domain = NULL;
    set_direct_request(ipc_test_msg, 101, payload, sizeof payload);
    ipc_parsed_data_size = UINT32_MAX;
    assert(ipc_handle_request(&cpu, 0x117) == 0);
    assert(ipc_parsed_data_size == sizeof payload);
}

static void check_import(const char *name) {
    Elf64Sym imports[2] = {0};
    Elf64Sym exports[2] = {{0}, {.shndx = 1, .value = 0x100}};
    Module main = {.name = "main", .strtab = (uintptr_t)name, .symtab = (uintptr_t)imports, .nsyms = 2};
    g_modules[0] = (Module){.name = "sdk", .base = MAIN_BASE, .symtab = (uintptr_t)exports,
                            .strtab = (uintptr_t)name, .nsyms = 2};
    g_nmodules = 1;
    landfall_device_probe = false;
    assert(resolve(&main, 1) == HLE_BASE);
    landfall_device_probe = true;
    assert(resolve(&main, 1) == MAIN_BASE + 0x100);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        g_nmodules = 0;
        resolve(&main, 1);
        _Exit(1);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 3);
    g_nmodules = 0;
}

// A pipe injects readiness only in this host test. The actual TSG consumes
// its event on poll, so stop the worker immediately after the first signal.
KMutex g_klock = KMUTEX_INIT;
void klock(void) { assert(!pthread_mutex_lock(&g_klock.pm)); }
void kmutex_unlock(KMutex *m) { assert(!pthread_mutex_unlock(&m->pm)); }
static ProbeSession reader_test;
void kernel_signal(KObject *o) {
    if (o == &test_event) {
        o->signaled = true;
        return;
    }
    if (o != &semaphore && o != &channel_error) {
        o->signaled = true;
        return;
    }
    assert((o == &semaphore || o == &channel_error) && !o->signaled);
    o->signaled = true;
    reader_test.stopping = true;
}

static void check_reader(void) {
    int fds[2];
    assert(!pipe(fds));
    reader_test.semaphore_fd = fds[0];
    assert(!pthread_create(&reader_test.reader, NULL, read_semaphore, &reader_test));
    assert(write(fds[1], "x", 1) == 1);
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec++;
    assert(!pthread_timedjoin_np(reader_test.reader, NULL, &until));
    assert(semaphore.signaled && !channel_error.signaled);
    char byte;
    assert(read(fds[0], &byte, 1) == 1);
    uint16_t synthetic_status = 0xffff;
    reader_test.error_status = &synthetic_status;
    reader_test.stopping = false;
    assert(!pthread_create(&reader_test.reader, NULL, read_semaphore, &reader_test));
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec++;
    assert(!pthread_timedjoin_np(reader_test.reader, NULL, &until));
    assert(channel_error.signaled && !reader_test.error_status);
    close(fds[0]);
    close(fds[1]);
}

static uint64_t gp_entry(uint64_t address, uint32_t words, uint32_t flags) {
    uint32_t lo = (uint32_t)address;
    uint32_t hi = (uint32_t)((address >> 32) & 0xffu) | ((words & 0x1fffffu) << 10) | flags;
    return (uint64_t)lo | ((uint64_t)hi << 32);
}

static void set_static_descriptor(uint32_t *words, uint64_t address, uint32_t size, uint32_t index) {
    words[0] = (index & 0x3fu) | (((uint32_t)(address >> 36) & 0x3fu) << 6) |
               (((uint32_t)(address >> 32) & 0xfu) << 12) | (size << 16);
    words[1] = (uint32_t)address;
}

static void set_map_descriptor(uint32_t *words, uint64_t address, uint64_t size) {
    words[0] = (uint32_t)size;
    words[1] = (uint32_t)address;
    words[2] = (((uint32_t)(address >> 36) & 7u) << 2) |
               (((uint32_t)(size >> 32) & 0xfu) << 24) |
               (((uint32_t)(address >> 32) & 0xfu) << 28);
}

static void set_recv_descriptor(uint32_t *words, uint64_t address, uint32_t size) {
    words[0] = (uint32_t)address;
    words[1] = ((uint32_t)(address >> 32) & 0xffffu) | (size << 16);
}

enum {
    KICKOFF_ARGS_STATIC = 1u << 0,
    KICKOFF_ENTRIES_STATIC = 1u << 1,
    KICKOFF_OUTPUT_STATIC = 1u << 2,
    KICKOFF_ALL_STATIC = KICKOFF_ARGS_STATIC | KICKOFF_ENTRIES_STATIC | KICKOFF_OUTPUT_STATIC,
};

static const uint64_t kickoff_test_args_address = 0x721a364c08ULL;
static const uint64_t kickoff_test_entries_address = 0x72433af000ULL;

static void set_kickoff_request(IpcReq *req, uint32_t *data, uint32_t count, unsigned flags) {
    memset(req, 0, sizeof *req);
    data[0] = LF_KICKOFF_CHANNEL;
    data[1] = LF_KICKOFF_IOCTL;
    data[2] = 0;
    req->type = LF_KICKOFF_TYPE;
    req->cmd = LF_KICKOFF_CMD;
    req->data = (const uint8_t *)data;
    req->data_size = LF_KICKOFF_DATA_SIZE;
    req->nx = 2;
    req->na = 2;
    req->nb = 1;
    req->nc = 1;
    IpcBuf args = {.addr = kickoff_test_args_address, .size = LF_KICKOFF_ARGS_SIZE};
    IpcBuf entries = {.addr = kickoff_test_entries_address,
                      .size = (uint64_t)count * LF_KICKOFF_ENTRY_BYTES};
    if (flags & KICKOFF_ARGS_STATIC) req->x[0] = args; else req->a[0] = args;
    if (flags & KICKOFF_ENTRIES_STATIC) req->x[1] = entries; else req->a[1] = entries;
    if (flags & KICKOFF_OUTPUT_STATIC) req->c[0] = args; else req->b[0] = args;
}

static void check_kickoff_request(void) {
    uint32_t data[3];
    IpcReq req, bad;
    struct KickoffBuffers buffers;

    for (unsigned flags = 0; flags < 8; flags++) {
        set_kickoff_request(&req, data, 2, flags);
        assert(kickoff_request_shape(&req));
        assert(kickoff_buffers_valid(&req, 2, &buffers));
        assert(buffers.args.address == kickoff_test_args_address);
        assert(buffers.args.size == LF_KICKOFF_ARGS_SIZE);
        assert(buffers.entries.address == kickoff_test_entries_address);
        assert(buffers.entries.size == 2 * LF_KICKOFF_ENTRY_BYTES);
        assert(buffers.output.address == kickoff_test_args_address);
        assert(buffers.output.size == LF_KICKOFF_ARGS_SIZE);
    }

    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    bad = req;
    bad.type = 4;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.cmd = 10;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.data_size = 8;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.nx = 1;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.na = 1;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.nb = 0;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.nc = 0;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.ncopy = 1;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.nmove = 1;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.domain_obj = 1;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.ndomain_in = 1;
    assert(!kickoff_request_shape(&bad));
    bad = req;
    bad.data = NULL;
    assert(!kickoff_request_shape(&bad));
    assert(!kickoff_request_shape(NULL));

    uint32_t wrong_data[3] = {4, LF_KICKOFF_IOCTL, 0};
    bad = req;
    bad.data = (const uint8_t *)wrong_data;
    assert(!kickoff_request_shape(&bad));
    wrong_data[0] = LF_KICKOFF_CHANNEL;
    wrong_data[1] = 0xc018481a;
    assert(!kickoff_request_shape(&bad));
    wrong_data[1] = LF_KICKOFF_IOCTL;
    wrong_data[2] = 1;
    assert(!kickoff_request_shape(&bad));

    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.a[0] = req.x[0];
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.x[0] = (IpcBuf){0};
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, 0);
    req.a[0].addr = 0;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.x[0].size = LF_KICKOFF_ARGS_SIZE - 1;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, 0);
    req.a[0].size = LF_KICKOFF_ARGS_SIZE + 1;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));

    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.a[1] = req.x[1];
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.x[1] = (IpcBuf){0};
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.x[1].addr = 0;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, 0);
    req.a[1].addr = 0;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.x[1].size = 0;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.x[1].size = 15;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, 0);
    req.a[1].size = 15;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));

    set_kickoff_request(&req, data, LF_KICKOFF_MAX_ENTRIES, 0);
    assert(kickoff_request_shape(&req));
    assert(kickoff_buffers_valid(&req, LF_KICKOFF_MAX_ENTRIES, &buffers));
    assert(buffers.entries.size ==
           (uint64_t)LF_KICKOFF_MAX_ENTRIES * LF_KICKOFF_ENTRY_BYTES);
    set_kickoff_request(&req, data, LF_KICKOFF_MAX_ENTRIES + 1, 0);
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, LF_KICKOFF_MAX_ENTRIES + 1, &buffers));

    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.b[0] = req.c[0];
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.c[0] = (IpcBuf){0};
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.c[0].size = 16;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, 0);
    req.b[0].size = 16;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.c[0].addr = 0;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.c[0].addr++;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, 0);
    req.b[0].addr++;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
    set_kickoff_request(&req, data, 2, KICKOFF_ALL_STATIC);
    req.a[0].size = 1;
    assert(!kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));

    set_kickoff_request(&req, data, 2, 0);
    assert(kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 0, &buffers));
    assert(!kickoff_buffers_valid(&req, 1, &buffers));
    assert(!kickoff_buffers_valid(&req, 3, &buffers));
    assert(!kickoff_buffers_valid(&req, 2, NULL));
    assert(!kickoff_buffers_valid(NULL, 2, &buffers));
    req.a[1].size = LF_KICKOFF_ENTRY_BYTES;
    assert(kickoff_request_shape(&req));
    assert(!kickoff_buffers_valid(&req, 2, &buffers));
}

static void check_kickoff_args(void) {
    uint32_t args[6] = {0x12345678, 0x9abcdef0, 1, LF_KICKOFF_FLAGS_BASE, 0, 0};
    assert(kickoff_args_valid(args, 1));
    args[5] = 1;
    assert(!kickoff_args_valid(args, 1));
    args[3] = LF_KICKOFF_FLAGS_SYNCPT;
    assert(kickoff_args_valid(args, 1));
    args[5] = 0;
    assert(kickoff_args_valid(args, 1));
    args[5] = UINT32_MAX;
    assert(kickoff_args_valid(args, 1));
    args[3] = 5;
    args[5] = 1;
    assert(!kickoff_args_valid(args, 1));
    args[3] = 0x105;
    assert(!kickoff_args_valid(args, 1));
    args[3] = LF_KICKOFF_FLAGS_BASE;
    args[4] = 1;
    args[5] = 0;
    assert(!kickoff_args_valid(args, 1));
    args[4] = 0;
    args[2] = 2;
    assert(!kickoff_args_valid(args, 1));
    args[2] = 0;
    assert(!kickoff_args_valid(args, 0));
    args[2] = LF_KICKOFF_MAX_ENTRIES + 1;
    assert(!kickoff_args_valid(args, LF_KICKOFF_MAX_ENTRIES + 1));
    args[2] = LF_KICKOFF_MAX_ENTRIES;
    assert(kickoff_args_valid(args, LF_KICKOFF_MAX_ENTRIES));
    assert(!kickoff_args_valid(NULL, 1));
}

static void check_kickoff_entries(void) {
    const uint64_t address = 0x123456789cULL;
    const uint32_t flags = (1u << 9) | (1u << 31);
    struct KickoffEntry entry;
    assert(kickoff_entry_decode(gp_entry(address, 3, flags), &entry));
    assert(entry.address == address && entry.words == 3);
    assert(kickoff_entry_decode(gp_entry(address, 1, 0), NULL));
    assert(!kickoff_entry_decode(gp_entry(address, 0, 0), &entry));
    assert(!kickoff_entry_decode(gp_entry(address + 1, 1, 0), &entry));
    assert(!kickoff_entry_decode(gp_entry(address + 2, 1, 0), &entry));
    assert(!kickoff_entry_decode(gp_entry(address, 1, 1u << 8), &entry));
    assert(!kickoff_entry_decode(gp_entry((UINT64_C(1) << 40) - 4, 2, 0), &entry));
    assert(kickoff_entry_decode(gp_entry((UINT64_C(1) << 40) - 4, 1, 0), &entry));
    assert(kickoff_buffer_address(0x001821c0, 0x3ffffa08) == 0x723ffffa08ULL);
}

static void set_kickoff_svc_message(uint32_t *msg, uint32_t count, unsigned flags) {
    memset(msg, 0, 28 * sizeof *msg);
    msg[0] = 0x01220006u;
    msg[1] = 0x00000c0bu;
    msg[4] = 1;  // empty static x1 still carries its descriptor index
    msg[16] = 0x49434653u;
    msg[17] = 1;
    msg[18] = LF_KICKOFF_CMD;
    msg[20] = LF_KICKOFF_CHANNEL;
    msg[21] = LF_KICKOFF_IOCTL;
    uint64_t entry_bytes = (uint64_t)count * LF_KICKOFF_ENTRY_BYTES;
    if (flags & KICKOFF_ARGS_STATIC)
        set_static_descriptor(msg + 2, kickoff_test_args_address, LF_KICKOFF_ARGS_SIZE, 0);
    else
        set_map_descriptor(msg + 6, kickoff_test_args_address, LF_KICKOFF_ARGS_SIZE);
    if (flags & KICKOFF_ENTRIES_STATIC)
        set_static_descriptor(msg + 4, kickoff_test_entries_address, (uint32_t)entry_bytes, 1);
    else
        set_map_descriptor(msg + 9, kickoff_test_entries_address, entry_bytes);
    if (flags & KICKOFF_OUTPUT_STATIC) {
        msg[25] = LF_KICKOFF_ARGS_SIZE;
        set_recv_descriptor(msg + 26, kickoff_test_args_address, LF_KICKOFF_ARGS_SIZE);
    } else {
        set_map_descriptor(msg + 12, kickoff_test_args_address, LF_KICKOFF_ARGS_SIZE);
    }
}

static const uint32_t kickoff_observed_message[28] = {
    0x01220006u, 0x00000c0bu, 0, 0, 1, 0, 0x18, 0x1a364c08u,
    0x2000001cu, 0xa168u, 0x433af000u, 0x2000001cu, 0x18, 0x1a364c08u,
    0x2000001cu, 0, 0x49434653u, 1, 0xbu, 0, 5, 0xc018481bu, 0, 0,
    0, 0, 0, 0,
};

static void check_kickoff_svc_message(void) {
    uint32_t msg[28], bad[28];
    for (unsigned flags = 0; flags < 8; flags++) {
        set_kickoff_svc_message(msg, 2, flags);
        assert(kickoff_svc_message(msg));
    }

    set_kickoff_svc_message(msg, 5165, 0);
    assert(!memcmp(msg, kickoff_observed_message, sizeof msg));
    assert(kickoff_svc_message(kickoff_observed_message));
    set_kickoff_svc_message(msg, LF_KICKOFF_MAX_ENTRIES, 0);
    assert(kickoff_svc_message(msg));
    assert(!kickoff_svc_message(NULL));

    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
#define REJECT_SVC_WORD(i, value) do { memcpy(bad, msg, sizeof bad); bad[(i)] = (value); assert(!kickoff_svc_message(bad)); } while (0)
    REJECT_SVC_WORD(0, 0x01220007);
    REJECT_SVC_WORD(1, 0x00000c0a);
    REJECT_SVC_WORD(2, 0x001921c0);
    REJECT_SVC_WORD(3, 0x3ffffa0c);
    REJECT_SVC_WORD(16, 0x49434654);
    REJECT_SVC_WORD(17, 2);
    REJECT_SVC_WORD(18, 12);
    REJECT_SVC_WORD(19, 1);
    REJECT_SVC_WORD(20, 4);
    REJECT_SVC_WORD(21, 0xc018481c);
    REJECT_SVC_WORD(22, 1);
    REJECT_SVC_WORD(25, 0x10);
    REJECT_SVC_WORD(26, 0x3ffffa0c);
    REJECT_SVC_WORD(27, 0x00190072);
    REJECT_SVC_WORD(27, 0x00180073);
#undef REJECT_SVC_WORD

    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_map_descriptor(msg + 6, kickoff_test_args_address, LF_KICKOFF_ARGS_SIZE);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    set_map_descriptor(msg + 6, 0, 0);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_static_descriptor(msg + 2, 0, LF_KICKOFF_ARGS_SIZE, 0);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_static_descriptor(msg + 2, kickoff_test_args_address, 16, 0);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    set_map_descriptor(msg + 6, kickoff_test_args_address, 16);
    assert(!kickoff_svc_message(msg));

    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_map_descriptor(msg + 9, kickoff_test_entries_address, 16);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_static_descriptor(msg + 4, 0, 0, 1);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    set_map_descriptor(msg + 9, 0, 0);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_static_descriptor(msg + 4, 0, 16, 1);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    set_map_descriptor(msg + 9, 0, 16);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_static_descriptor(msg + 4, kickoff_test_entries_address, 0, 1);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    set_map_descriptor(msg + 9, kickoff_test_entries_address, 0);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_static_descriptor(msg + 4, kickoff_test_entries_address, 15, 1);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    set_map_descriptor(msg + 9, kickoff_test_entries_address, 15);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, LF_KICKOFF_MAX_ENTRIES, 0);
    set_map_descriptor(msg + 9, kickoff_test_entries_address,
                       (uint64_t)(LF_KICKOFF_MAX_ENTRIES + 1) * LF_KICKOFF_ENTRY_BYTES);
    assert(!kickoff_svc_message(msg));

    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_map_descriptor(msg + 12, kickoff_test_args_address, LF_KICKOFF_ARGS_SIZE);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_recv_descriptor(msg + 26, 0, 0);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_recv_descriptor(msg + 26, 0, LF_KICKOFF_ARGS_SIZE);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    set_map_descriptor(msg + 12, 0, LF_KICKOFF_ARGS_SIZE);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_recv_descriptor(msg + 26, kickoff_test_args_address, 16);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    set_map_descriptor(msg + 12, kickoff_test_args_address, 16);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    set_recv_descriptor(msg + 26, kickoff_test_args_address + 4, LF_KICKOFF_ARGS_SIZE);
    assert(!kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    set_map_descriptor(msg + 12, kickoff_test_args_address + 4, LF_KICKOFF_ARGS_SIZE);
    assert(!kickoff_svc_message(msg));

    set_kickoff_svc_message(msg, 2, KICKOFF_ALL_STATIC);
    msg[25] = 0;
    assert(!kickoff_svc_message(msg));
    msg[25] = LF_KICKOFF_ARGS_SIZE;
    set_recv_descriptor(msg + 26, kickoff_test_args_address, LF_KICKOFF_ARGS_SIZE);
    assert(kickoff_svc_message(msg));
    set_kickoff_svc_message(msg, 2, 0);
    msg[25] = LF_KICKOFF_ARGS_SIZE;
    assert(!kickoff_svc_message(msg));
    msg[25] = 1;
    assert(!kickoff_svc_message(msg));
    msg[25] = 0;
    set_recv_descriptor(msg + 26, kickoff_test_args_address, LF_KICKOFF_ARGS_SIZE);
    assert(!kickoff_svc_message(msg));
}

static IpcReq ipc_kickoff_req;
static uint32_t ipc_kickoff_data[3];
static bool ipc_kickoff_seen;

static void ipc_kickoff_service_handler(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    ipc_kickoff_req = *req;
    ipc_kickoff_seen = true;
    memset(ipc_kickoff_data, 0, sizeof ipc_kickoff_data);
    if (req->data && req->data_size <= sizeof ipc_kickoff_data)
        memcpy(ipc_kickoff_data, req->data, req->data_size);
    resp->result = 0;
}

static void check_kickoff_ipc_parse(void) {
    Service service = {.name = "nvdrv", .handler = ipc_kickoff_service_handler};
    memset(&ipc_parse_session, 0, sizeof ipc_parse_session);
    ipc_parse_session.obj.type = KOBJ_SESSION;
    ipc_parse_session.svc = &service;
    Cpu cpu = {0};
    memcpy(ipc_test_msg, kickoff_observed_message, sizeof kickoff_observed_message);
    cpu.tpidrro = (uintptr_t)ipc_test_msg;
    memset(&ipc_kickoff_req, 0, sizeof ipc_kickoff_req);
    memset(ipc_kickoff_data, 0, sizeof ipc_kickoff_data);
    ipc_kickoff_seen = false;
    assert(ipc_handle_request(&cpu, 0x117) == 0);
    assert(ipc_kickoff_seen);
    assert(ipc_kickoff_req.type == LF_KICKOFF_TYPE);
    assert(ipc_kickoff_req.cmd == LF_KICKOFF_CMD);
    assert(ipc_kickoff_req.data_size == LF_KICKOFF_DATA_SIZE);
    assert(ipc_kickoff_req.nx == 2 && ipc_kickoff_req.na == 2);
    assert(ipc_kickoff_req.nb == 1 && ipc_kickoff_req.nc == 1);
    assert(!ipc_kickoff_req.ncopy && !ipc_kickoff_req.nmove);
    assert(!ipc_kickoff_req.domain_obj && !ipc_kickoff_req.ndomain_in);
    assert(!ipc_kickoff_req.x[0].addr && !ipc_kickoff_req.x[0].size);
    assert(!ipc_kickoff_req.x[1].addr && !ipc_kickoff_req.x[1].size);
    assert(ipc_kickoff_req.a[0].addr == kickoff_test_args_address);
    assert(ipc_kickoff_req.a[0].size == LF_KICKOFF_ARGS_SIZE);
    assert(ipc_kickoff_req.a[1].addr == kickoff_test_entries_address);
    assert(ipc_kickoff_req.a[1].size == 5165u * LF_KICKOFF_ENTRY_BYTES);
    assert(ipc_kickoff_req.b[0].addr == kickoff_test_args_address);
    assert(ipc_kickoff_req.b[0].size == LF_KICKOFF_ARGS_SIZE);
    assert(!ipc_kickoff_req.c[0].addr && !ipc_kickoff_req.c[0].size);
    assert(ipc_kickoff_data[0] == LF_KICKOFF_CHANNEL);
    assert(ipc_kickoff_data[1] == LF_KICKOFF_IOCTL);
    assert(ipc_kickoff_data[2] == 0);
    ipc_kickoff_req.data = (const uint8_t *)ipc_kickoff_data;
    assert(kickoff_request_shape(&ipc_kickoff_req));
    struct KickoffBuffers buffers;
    assert(kickoff_buffers_valid(&ipc_kickoff_req, 5165, &buffers));
    assert(buffers.args.address == kickoff_test_args_address && buffers.args.size == 24);
    assert(buffers.entries.address == kickoff_test_entries_address &&
           buffers.entries.size == 5165u * LF_KICKOFF_ENTRY_BYTES);
    assert(buffers.output.address == kickoff_test_args_address && buffers.output.size == 24);
}

struct test_mapping {
    unsigned long lo, hi;
    char perms[5];
    unsigned major, minor;
    unsigned long inode;
    char path[256];
};

static int test_mapping_lookup(uintptr_t addr, size_t bytes, int *count,
                               struct test_mapping *found) {
    if (!bytes || addr > UINTPTR_MAX - bytes) return 0;
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps) return 0;
    char line[512];
    int matches = 0, ok = 0;
    while (fgets(line, sizeof line, maps)) {
        unsigned long lo, hi, offset, inode;
        unsigned major, minor;
        char perms[5];
        int consumed = 0;
        if (sscanf(line, "%lx-%lx %4s %lx %x:%x %lu %n", &lo, &hi, perms,
                   &offset, &major, &minor, &inode, &consumed) != 7) continue;
        if (!(lo < addr + bytes && addr < hi)) continue;
        if (!matches && lo <= addr && addr + bytes <= hi) {
            char *tail = line + consumed;
            while (*tail == ' ' || *tail == '\t') tail++;
            size_t len = strlen(tail);
            while (len && (tail[len - 1] == '\n' || tail[len - 1] == '\r')) len--;
            if (len >= sizeof found->path) len = sizeof found->path - 1;
            memcpy(found->path, tail, len);
            found->path[len] = 0;
            found->lo = lo;
            found->hi = hi;
            memcpy(found->perms, perms, 5);
            found->major = major;
            found->minor = minor;
            found->inode = inode;
            ok = 1;
        }
        matches++;
    }
    fclose(maps);
    *count = matches;
    return ok;
}

static int test_mapping_anonymous(uintptr_t addr, size_t bytes) {
    struct test_mapping m;
    int count = 0;
    return test_mapping_lookup(addr, bytes, &count, &m) && count == 1 &&
           m.lo <= addr && addr + bytes <= m.hi && !strcmp(m.perms, "rw-p") &&
           !m.major && !m.minor && !m.inode && !m.path[0];
}

static int test_mapping_shared(uintptr_t addr, size_t bytes, unsigned long inode) {
    struct test_mapping m;
    int count = 0;
    return test_mapping_lookup(addr, bytes, &count, &m) && count == 1 &&
           m.lo == addr && m.hi == addr + bytes && !strcmp(m.perms, "rw-s") &&
           m.inode == inode && m.path[0];
}

static int test_mapping_unmapped(uintptr_t addr, size_t bytes) {
    struct test_mapping m;
    int count = 0;
    test_mapping_lookup(addr, bytes, &count, &m);
    return count == 0;
}

static int test_backing_file(size_t bytes, unsigned char fill) {
    char path[] = "/tmp/landfall-memory-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    assert(!unlink(path));
    assert(!ftruncate(fd, (off_t)bytes));
    unsigned char buf[4096];
    memset(buf, fill, sizeof buf);
    for (size_t off = 0; off < bytes; off += sizeof buf) {
        size_t len = bytes - off < sizeof buf ? bytes - off : sizeof buf;
        assert(pwrite(fd, buf, len, (off_t)off) == (ssize_t)len);
    }
    return fd;
}

static int test_backing_matches(int fd, const unsigned char *data, size_t bytes) {
    unsigned char buf[4096];
    for (size_t off = 0; off < bytes; off += sizeof buf) {
        size_t len = bytes - off < sizeof buf ? bytes - off : sizeof buf;
        if (pread(fd, buf, len, (off_t)off) != (ssize_t)len ||
            memcmp(buf, data + off, len)) return 0;
    }
    return 1;
}

// Proven pages must skip the maps scan. Anything else must still reach it.
static void swap_fault(int sig, siginfo_t *info, void *ctx) {
    (void)ctx;
    if (!guest_swap_fault((uintptr_t)info->si_addr)) signal(sig, SIG_DFL);
}

static void check_guest_pages(bool live) {
    struct sigaction action = {.sa_sigaction = swap_fault, .sa_flags = SA_SIGINFO}, before[2];
    assert(!sigaction(SIGSEGV, &action, &before[0]) && !sigaction(SIGBUS, &action, &before[1]));
    const size_t page = 4096, n = 300 * page; // more than one 256-page batch
    unsigned char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED && !madvise(p, n, MADV_NOHUGEPAGE));
    struct guest_loan g = {.base = (uintptr_t)p, .extent = n, .live = live};
    guest_test_maps_scans = 0;
    assert(guest_acquire(&g, (uintptr_t)p, n) && !guest_test_maps_scans); // untouched
    guest_release(&g);
    assert(!madvise(p, n, MADV_DONTNEED));
    for (size_t i = 0; i < n; i += 3 * page) assert(!((volatile unsigned char *)p)[i]);
    assert(guest_acquire(&g, (uintptr_t)p, n) && !guest_test_maps_scans); // some pages only read
    guest_release(&g);
    for (size_t i = 0; i < n; i++) p[i] = (unsigned char)(i * 7 + (i >> 12));
    assert(guest_acquire(&g, (uintptr_t)p, n) && !guest_test_maps_scans); // written
    guest_release(&g);
    for (size_t i = 0; i < n; i++) assert(p[i] == (unsigned char)(i * 7 + (i >> 12)));
    // What a page holds must not matter. Linux 4.9 took a negative first word for an error.
    static const uint32_t words[] = {0x80000000, 0xbf800000, 0xffffffff, 0x7fffffff};
    for (size_t i = 0; i < n / page; i++) memcpy(p + i * page, &words[i % 4], 4);
    assert(guest_acquire(&g, (uintptr_t)p, n) && !guest_test_maps_scans);
    guest_release(&g);
    for (size_t i = 0; i < n / page; i++) assert(!memcmp(p + i * page, &words[i % 4], 4));

    unsigned char *last = p + n - page;
    assert(!mprotect(last, page, PROT_READ)); // read-only, second batch
    assert(!guest_pages_private((uintptr_t)p, n, g.live));
    assert(!guest_acquire(&g, (uintptr_t)p, n) && guest_test_maps_scans == 1);
    assert(!mprotect(last, page, PROT_NONE) && !guest_acquire(&g, (uintptr_t)p, n));
    assert(!mprotect(last, page, PROT_READ | PROT_WRITE) && guest_acquire(&g, (uintptr_t)p, n));
    guest_release(&g);

    int fd = test_backing_file(page, 0x5a);
    // Shared pages inside the range, one file and one anonymous, before and
    // after the first write.
    for (int shared = 0; shared < 2; shared++) {
        assert(mmap(last, page, PROT_READ | PROT_WRITE,
                    MAP_FIXED | MAP_SHARED | (shared ? MAP_ANONYMOUS : 0),
                    shared ? -1 : fd, 0) == last);
        assert(!guest_pages_private((uintptr_t)p, n, g.live) && !guest_acquire(&g, (uintptr_t)p, n));
        last[0] = 1;
        assert(!guest_pages_private((uintptr_t)p, n, g.live) && !guest_acquire(&g, (uintptr_t)p, n));
    }
    assert(!munmap(last, page) && !guest_pages_private((uintptr_t)p, n, g.live)); // hole
    assert(!guest_acquire(&g, (uintptr_t)p, n) && !munmap(p, n - page) && !close(fd));
    assert(!sigaction(SIGSEGV, &before[0], NULL) && !sigaction(SIGBUS, &before[1], NULL));
}

static void check_guest_memory(bool skip_earlier_vmas) {
    size_t page = 4096;
    unsigned char *anon = mmap(NULL, page, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char *shared = mmap(NULL, page, PROT_READ | PROT_WRITE,
                                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(anon != MAP_FAILED && shared != MAP_FAILED);
    int file_fd = test_backing_file(page, 0x5a);
    unsigned char *file_private = mmap(NULL, page, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE, file_fd, 0);
    unsigned char *file_shared = mmap(NULL, page, PROT_READ | PROT_WRITE,
                                      MAP_SHARED, file_fd, 0);
    assert(file_private != MAP_FAILED && file_shared != MAP_FAILED);

    struct guest_loan loan = {.base = (uintptr_t)anon, .extent = page,
                              .skip_earlier_vmas = skip_earlier_vmas};
    assert(guest_acquire(&loan, (uintptr_t)anon, page));
    assert(loan.address == (uintptr_t)anon && loan.bytes == page);
    guest_release(&loan);
    assert(!loan.address && !loan.bytes);
    loan = (struct guest_loan){.base = (uintptr_t)shared, .extent = page,
                              .skip_earlier_vmas = skip_earlier_vmas};
    assert(!guest_acquire(&loan, (uintptr_t)shared, page) && !loan.address);
    loan = (struct guest_loan){.base = (uintptr_t)file_private, .extent = page,
                              .skip_earlier_vmas = skip_earlier_vmas};
    // Still backed by the file, so refused. Once written it is private memory.
    assert(*(volatile unsigned char *)file_private == 0x5a);
    assert(!guest_acquire(&loan, (uintptr_t)file_private, page) && !loan.address);
    file_private[0] = 1;
    assert(guest_acquire(&loan, (uintptr_t)file_private, page));
    loan = (struct guest_loan){.base = (uintptr_t)file_shared, .extent = page,
                              .skip_earlier_vmas = skip_earlier_vmas};
    assert(!guest_acquire(&loan, (uintptr_t)file_shared, page) && !loan.address);
    assert(!munmap(file_shared, page));
    assert(!munmap(file_private, page));
    assert(!munmap(shared, page));
    assert(!munmap(anon, page));
    assert(!close(file_fd));

    unsigned char *split = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(split != MAP_FAILED);
    assert(!mprotect(split + page, page, PROT_READ));
    loan = (struct guest_loan){.base = (uintptr_t)split, .extent = 2 * page,
                              .skip_earlier_vmas = skip_earlier_vmas};
    assert(!guest_acquire(&loan, (uintptr_t)split, 2 * page) && !loan.address);
    assert(guest_acquire(&loan, (uintptr_t)split, page));
    guest_release(&loan);
    assert(!mprotect(split + page, page, PROT_READ | PROT_WRITE));
    assert(!madvise(split + page, page, MADV_DONTDUMP));
    assert(guest_acquire(&loan, (uintptr_t)split, 2 * page));
    split[page - 1] = 0x53;
    split[page] = 0xa6;
    int split_fd = test_backing_file(2 * page, 0);
    assert(guest_replace(&loan, split_fd, (uintptr_t)split, 2 * page));
    assert(test_backing_matches(split_fd, split, 2 * page));
    assert(split[page - 1] == 0x53 && split[page] == 0xa6);
    assert(!close(split_fd));
    guest_release(&loan);
    assert(guest_restore_private_range((uintptr_t)split, 2 * page, false));
    assert(!munmap(split + page, page));
    assert(!guest_acquire(&loan, (uintptr_t)split, 2 * page));
    assert(!munmap(split, page));

    const size_t n = 4 * LF_GUEST_REPLACE_CHUNK;
    unsigned char *guest = mmap(NULL, n, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char *saved = malloc(n);
    assert(guest != MAP_FAILED && saved);
    for (size_t i = 0; i < n; i++) guest[i] = saved[i] = (unsigned char)(i * 31u + 7u);
    int fd = test_backing_file(n, 0xcc);
    struct stat st;
    assert(!fstat(fd, &st));
    struct guest_loan g = {.base = (uintptr_t)guest, .extent = n};
    struct lf_guest_memory mem = guest_memory(&g);
    assert(test_mapping_anonymous((uintptr_t)guest, n));
    assert(mem.acquire(mem.ctx, (uintptr_t)guest, n));
    assert(!mem.acquire(mem.ctx, (uintptr_t)guest, n));
    assert(mem.replace(mem.ctx, fd, (uintptr_t)guest, n));
    assert(!memcmp(guest, saved, n));
    assert(test_mapping_shared((uintptr_t)guest, n, (unsigned long)st.st_ino));
    assert(test_backing_matches(fd, saved, n));
    guest[17] ^= 0x5a;
    saved[17] = guest[17];
    unsigned char byte = 0;
    assert(pread(fd, &byte, 1, 17) == 1 && byte == guest[17]);
    assert(!close(fd));
    assert(!memcmp(guest, saved, n));
    assert(test_mapping_shared((uintptr_t)guest, n, (unsigned long)st.st_ino));
    mem.release(&g);
    assert(!g.address && !g.bytes);
    assert(test_mapping_shared((uintptr_t)guest, n, (unsigned long)st.st_ino));
    assert(!memcmp(guest, saved, n));
    struct guest_loan reuse = {.base = (uintptr_t)guest, .extent = n};
    assert(!guest_acquire(&reuse, (uintptr_t)guest, n) && !reuse.address);
    assert(!munmap(guest, n));
    assert(test_mapping_unmapped((uintptr_t)guest, n));
    free(saved);

    const size_t partial_n = 3 * LF_GUEST_REPLACE_CHUNK;
    guest = mmap(NULL, partial_n, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    saved = malloc(partial_n);
    assert(guest != MAP_FAILED && saved);
    for (size_t i = 0; i < partial_n; i++) guest[i] = saved[i] = (unsigned char)(i * 13u + 3u);
    fd = test_backing_file(partial_n, 0);
    g = (struct guest_loan){.base = (uintptr_t)guest, .extent = partial_n};
    mem = guest_memory(&g);
    guest_test_fail_after = LF_GUEST_REPLACE_CHUNK;
    assert(mem.acquire(mem.ctx, (uintptr_t)guest, partial_n));
    assert(!mem.replace(mem.ctx, fd, (uintptr_t)guest, partial_n));
    guest_test_fail_after = (size_t)-1;
    assert(test_mapping_anonymous((uintptr_t)guest, partial_n));
    assert(!memcmp(guest, saved, partial_n));
    mem.release(&g);
    assert(!g.address);
    assert(!close(fd));
    fd = test_backing_file(partial_n, 0xcc);
    assert(!fstat(fd, &st));
    assert(mem.acquire(mem.ctx, (uintptr_t)guest, partial_n));
    assert(mem.replace(mem.ctx, fd, (uintptr_t)guest, partial_n));
    assert(!memcmp(guest, saved, partial_n));
    assert(test_mapping_shared((uintptr_t)guest, partial_n, (unsigned long)st.st_ino));
    mem.release(&g);
    assert(!close(fd));
    assert(!munmap(guest, partial_n));
    free(saved);

    guest = mmap(NULL, partial_n, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    saved = malloc(partial_n);
    assert(guest != MAP_FAILED && saved);
    for (size_t i = 0; i < partial_n; i++) guest[i] = saved[i] = (unsigned char)(i * 17u + 5u);
    fd = test_backing_file(partial_n, 0);
    g = (struct guest_loan){.base = (uintptr_t)guest, .extent = partial_n};
    mem = guest_memory(&g);
    guest_test_fail_mremap = 1;
    assert(mem.acquire(mem.ctx, (uintptr_t)guest, partial_n));
    assert(!mem.replace(mem.ctx, fd, (uintptr_t)guest, partial_n));
    guest_test_fail_mremap = 0;
    assert(test_mapping_anonymous((uintptr_t)guest, partial_n));
    assert(!memcmp(guest, saved, partial_n));
    mem.release(&g);
    assert(!close(fd));
    assert(!munmap(guest, partial_n));
    free(saved);

    const size_t cycle_n = 2 * LF_GUEST_REPLACE_CHUNK;
    guest = mmap(NULL, cycle_n, PROT_READ | PROT_WRITE,
                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(guest != MAP_FAILED);
    uintptr_t address = (uintptr_t)guest;
    assert(!munmap(guest, cycle_n));
    for (unsigned cycle = 0; cycle < 32; cycle++) {
        guest = mmap((void *)address, cycle_n, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        assert((uintptr_t)guest == address);
        memset(guest, (int)(cycle + 1), cycle_n);
        fd = test_backing_file(cycle_n, 0xee);
        assert(!fstat(fd, &st));
        g = (struct guest_loan){.base = address, .extent = cycle_n};
        mem = guest_memory(&g);
        assert(mem.acquire(mem.ctx, address, cycle_n));
        assert(mem.replace(mem.ctx, fd, address, cycle_n));
        assert(guest[0] == (unsigned char)(cycle + 1) &&
               guest[cycle_n - 1] == (unsigned char)(cycle + 1));
        assert(!close(fd));
        mem.release(&g);
        assert(test_mapping_shared(address, cycle_n, (unsigned long)st.st_ino));
        assert(guest[0] == (unsigned char)(cycle + 1));
        assert(!munmap(guest, cycle_n));
        assert(test_mapping_unmapped(address, cycle_n));
    }
}

static void check_graphics_mode(void) {
    enum sw_graphics_mode mode = 0;
    char why[256] = {0};
    unsigned all = SW_GRAPHICS_SUPPORT_VULKAN | SW_GRAPHICS_SUPPORT_LANDFALL;

    assert(sw_graphics_resolve(NULL, all, &mode, why, sizeof why));
    assert(mode == SW_GRAPHICS_VULKAN);
    assert(sw_graphics_resolve("", all, &mode, why, sizeof why));
    assert(mode == SW_GRAPHICS_VULKAN);
    assert(sw_graphics_resolve("vulkan", all, &mode, why, sizeof why));
    assert(mode == SW_GRAPHICS_VULKAN);
    assert(sw_graphics_resolve("landfall", all, &mode, why, sizeof why));
    assert(mode == SW_GRAPHICS_LANDFALL);
    assert(!strcmp(sw_graphics_mode_name(mode), "landfall"));

    why[0] = '\0';
    assert(!sw_graphics_resolve("landfall", SW_GRAPHICS_SUPPORT_VULKAN, &mode, why, sizeof why));
    assert(strstr(why, "landfall") && strstr(why, "not available"));
    why[0] = '\0';
    assert(!sw_graphics_resolve("software", all, &mode, why, sizeof why));
    assert(strstr(why, "software") && strstr(why, "SAVAGEWIND_GRAPHICS"));

    landfall_probe = false;
    landfall_device_probe = false;
    assert(!landfall_graphics_active());
    landfall_probe = true;
    assert(landfall_graphics_active());
    landfall_probe = false;
    landfall_device_probe = true;
    assert(landfall_graphics_active());
    landfall_device_probe = false;

    assert(sw_graphics_commit(SW_GRAPHICS_LANDFALL, why, sizeof why));
    assert(sw_graphics_is_landfall());
    assert(landfall_graphics_active());
    assert(!sw_graphics_commit(SW_GRAPHICS_VULKAN, why, sizeof why));
    assert(strstr(why, "already selected"));

    struct sw_graphics_counts before = {0}, after = {0};
    sw_graphics_counts(&before);
    sw_graphics_count_renderer_start();
    sw_graphics_count_vulkan_resource();
    sw_graphics_count_shader_translation();
    sw_graphics_count_pipelines(2);
    sw_graphics_count_cache_write();
    sw_graphics_counts(&after);
    assert(after.renderer_starts == before.renderer_starts + 1);
    assert(after.vulkan_resources == before.vulkan_resources + 1);
    assert(after.shader_translations == before.shader_translations + 1);
    assert(after.pipeline_creations == before.pipeline_creations + 2);
    assert(after.cache_writes == before.cache_writes + 1);

    assert(!landfall_stop_requested());
    assert(landfall_exit_status() == 0);
    landfall_request_stop("test stop");
    assert(landfall_stop_requested());
    assert(landfall_exit_status() == 3);

    atomic_store_explicit(&requested_exit, -1, memory_order_relaxed);
    g_rt_unwind = 0;
    landfall_request_exit(0, "test clean exit");
    assert(landfall_stop_requested());
    assert(landfall_exit_status() == 0);
    landfall_request_stop("test failure after clean exit");
    assert(landfall_exit_status() == 3);
}

static void set_host_control_ioctl_req(IpcReq *req, uint32_t in[2], void *buffer,
                                       size_t bytes, uint32_t token, uint32_t code) {
    memset(req, 0, sizeof *req);
    in[0] = token;
    in[1] = code;
    req->cmd = 1;
    req->data = (const uint8_t *)in;
    req->data_size = 12;
    req->nx = req->na = req->nb = req->nc = 1;
    req->x[0] = (IpcBuf){.addr = (uintptr_t)buffer, .size = bytes};
    req->c[0] = req->x[0];
}

static void host_syncpt_read_output(uint32_t code, uint8_t *arg, size_t bytes) {
    assert(code == LF_HOST_IOCTL_SYNCPT_READ);
    assert(bytes == sizeof(struct lf_host_syncpt_read_args));
    struct lf_host_syncpt_read_args *read = (void *)arg;
    read->value = 0x12345678u;
}

static void clear_host_events(void) {
    for (unsigned i = 0; i < LF_HOST_EVENT_SLOTS; i++) {
        host_events[i].type = KOBJ_EVENT;
        host_events[i].signaled = false;
    }
}

static void check_host_control_shapes(void) {
    static const struct { uint32_t code; size_t bytes; } codes[] = {
        {LF_HOST_IOCTL_SYNCPT_READ, 8},
        {LF_HOST_IOCTL_SYNCPT_INCR, 4},
        {LF_HOST_IOCTL_SYNCPT_WAIT, 12},
        {LF_HOST_IOCTL_EVENT_SIGNAL, 4},
        {LF_HOST_IOCTL_EVENT_WAIT, 16},
        {LF_HOST_IOCTL_EVENT_WAIT_ASYNC, 16},
        {LF_HOST_IOCTL_EVENT_REGISTER, 4},
        {LF_HOST_IOCTL_EVENT_UNREGISTER, 4},
        {LF_HOST_IOCTL_EVENT_UNREGISTER_BATCH, 8},
    };
    uint32_t msg[24];
    for (unsigned i = 0; i < sizeof codes / sizeof *codes; i++) {
        size_t bytes = 0;
        assert(lf_probe_host_ioctl_size(codes[i].code, &bytes));
        assert(bytes == codes[i].bytes);
        set_nvdrv_ioctl_shape(msg, 6, codes[i].code, (uint32_t)bytes);
        assert(lf_nvdrv_ioctl_shape(msg));
        set_nvdrv_ioctl_shape(msg, 5, codes[i].code, (uint32_t)bytes);
        assert(!lf_nvdrv_ioctl_shape(msg));
        set_nvdrv_ioctl_shape(msg, 6, codes[i].code, (uint32_t)bytes - 1);
        assert(!lf_nvdrv_ioctl_shape(msg));
    }
    assert(!lf_probe_host_ioctl_size(0, NULL));
    set_nvdrv_ioctl_shape(msg, 6, 0, 4);
    assert(!lf_nvdrv_ioctl_shape(msg));

    uint8_t guest[16] = {0};
    uint32_t in[2];
    IpcReq req;
    for (unsigned i = 0; i < sizeof codes / sizeof *codes; i++) {
        set_host_control_ioctl_req(&req, in, guest, codes[i].bytes, 6, codes[i].code);
        uint32_t code = 0;
        size_t bytes = 0;
        assert(host_control_ioctl_shape(&req, &code, &bytes));
        assert(code == codes[i].code && bytes == codes[i].bytes);
    }

    set_host_control_ioctl_req(&req, in, guest, 8, 6, LF_HOST_IOCTL_SYNCPT_READ);
    assert(!host_control_ioctl_shape(NULL, NULL, NULL));
    IpcReq bad = req;
    bad.cmd = 2;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.data_size = 8;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.data = NULL;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.nx = 0;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.na = 0;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.nb = 0;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.nc = 0;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.a[0].size = 1;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.b[0].size = 1;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.x[0].size = 7;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.c[0].size = 7;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    bad.c[0].addr = (uintptr_t)guest + 1;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    bad = req;
    in[0] = 5;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));
    in[0] = 6;
    in[1] = 0;
    assert(!host_control_ioctl_shape(&bad, NULL, NULL));

    uint32_t close_msg[16] = {0};
    close_msg[0] = 6;
    close_msg[1] = 9;
    close_msg[4] = 0x49434653u;
    close_msg[5] = 1;
    close_msg[6] = 2;
    for (uint32_t token = 4; token <= 6; token++) {
        close_msg[8] = token;
        assert(lf_nv_close_shape(close_msg));
    }
    close_msg[8] = 0;
    assert(!lf_nv_close_shape(close_msg));
    close_msg[8] = 7;
    assert(!lf_nv_close_shape(close_msg));
    close_msg[8] = 6;
    close_msg[7] = 1;
    assert(!lf_nv_close_shape(close_msg));
    close_msg[7] = 0;
    close_msg[0] = 7;
    assert(!lf_nv_close_shape(close_msg));

    uint32_t query_msg[16] = {0};
    query_msg[0] = 6;
    query_msg[1] = 10;
    query_msg[4] = 0x49434653u;
    query_msg[5] = 1;
    query_msg[6] = 4;
    query_msg[8] = 1;
    query_msg[9] = 2;
    assert(lf_nv_query_event_shape(query_msg));
    query_msg[8] = 5;
    query_msg[9] = 3;
    assert(lf_nv_query_event_shape(query_msg));
    query_msg[8] = 6;
    query_msg[9] = 0x10000007u;
    assert(lf_nv_query_event_shape(query_msg));
    query_msg[9] = (1u << 28) | (17u << 16) | 63u;
    assert(lf_nv_query_event_shape(query_msg));
    query_msg[9] = 0x10000040u;
    assert(!lf_nv_query_event_shape(query_msg));
    query_msg[9] = 0x20000007u;
    assert(!lf_nv_query_event_shape(query_msg));
    query_msg[9] = 0x00000007u;
    assert(!lf_nv_query_event_shape(query_msg));
    query_msg[8] = 1;
    query_msg[9] = 3;
    assert(!lf_nv_query_event_shape(query_msg));
    query_msg[8] = 5;
    query_msg[9] = 2;
    assert(!lf_nv_query_event_shape(query_msg));
    query_msg[8] = 6;
    query_msg[9] = 0x10000007u;
    query_msg[7] = 1;
    assert(!lf_nv_query_event_shape(query_msg));
}

static void check_host_control_ioctl(void) {
    ProbeSession state;
    memset(&state, 0, sizeof state);
    probe_session_init(&state);
    state.client = test_lf_client;
    state.token = test_lf_session;
    state.initialized = true;
    state.owner = getpid();
    clear_host_events();

    uint8_t guest[16];
    uint32_t in[2];
    IpcReq req;
    IpcResp resp;
    struct lf_host_syncpt_read_args read = {.id = 17, .value = 0};
    memcpy(guest, &read, sizeof read);
    set_host_control_ioctl_req(&req, in, guest, sizeof read, 6, LF_HOST_IOCTL_SYNCPT_READ);
    test_host_ioctl_calls = 0;
    test_host_ioctl_result = LF_NV_ERROR_SUCCESS;
    test_host_ioctl_output = host_syncpt_read_output;
    memset(&resp, 0, sizeof resp);
    host_control_ioctl(&state, &req, &resp);
    assert(test_host_ioctl_calls == 1);
    assert(test_host_ioctl_session == test_lf_session);
    assert(test_host_ioctl_token == 6 && test_host_ioctl_code == LF_HOST_IOCTL_SYNCPT_READ);
    assert(test_host_ioctl_bytes == sizeof read);
    struct lf_host_syncpt_read_args captured;
    memcpy(&captured, test_host_ioctl_input, sizeof captured);
    assert(captured.id == 17 && !captured.value);
    memcpy(&read, guest, sizeof read);
    assert(read.id == 17 && read.value == 0x12345678u);
    uint32_t error = UINT32_MAX;
    memcpy(&error, resp.data, sizeof error);
    assert(error == LF_NV_ERROR_SUCCESS && resp.data_size == 4);

    struct lf_host_syncpt_wait_args wait = {.id = 17, .threshold = 5, .timeout = 1000};
    memset(guest, 0xaa, sizeof guest);
    memcpy(guest, &wait, sizeof wait);
    set_host_control_ioctl_req(&req, in, guest, sizeof wait, 6, LF_HOST_IOCTL_SYNCPT_WAIT);
    test_host_ioctl_result = LF_NV_ERROR_TIMEOUT;
    test_host_ioctl_output = NULL;
    memset(&resp, 0, sizeof resp);
    host_control_ioctl(&state, &req, &resp);
    assert(test_host_ioctl_code == LF_HOST_IOCTL_SYNCPT_WAIT);
    assert(test_host_ioctl_bytes == sizeof wait);
    memcpy(&error, resp.data, sizeof error);
    assert(error == LF_NV_ERROR_TIMEOUT && resp.data_size == 4);
    assert(!memcmp(guest, &wait, sizeof wait));

    test_host_ioctl_result = LF_NV_ERROR_SUCCESS;
    struct lf_host_event_register_args reg = {.event_id = 2};
    memcpy(guest, &reg, sizeof reg);
    set_host_control_ioctl_req(&req, in, guest, sizeof reg, 6,
                               LF_HOST_IOCTL_EVENT_REGISTER);
    host_events[2].signaled = true;
    test_host_ioctl_result = LF_NV_ERROR_BUSY;
    host_control_ioctl(&state, &req, &resp);
    assert(host_events[2].signaled);
    test_host_ioctl_result = LF_NV_ERROR_SUCCESS;
    host_control_ioctl(&state, &req, &resp);
    assert(!host_events[2].signaled);

    struct lf_host_event_register_args unreg = {.event_id = 3};
    memcpy(guest, &unreg, sizeof unreg);
    set_host_control_ioctl_req(&req, in, guest, sizeof unreg, 6,
                               LF_HOST_IOCTL_EVENT_UNREGISTER);
    host_events[3].signaled = true;
    host_control_ioctl(&state, &req, &resp);
    assert(!host_events[3].signaled);

    struct lf_host_event_unregister_batch_args batch = {.bitmask = UINT64_C(1) << 4};
    memcpy(guest, &batch, sizeof batch);
    set_host_control_ioctl_req(&req, in, guest, sizeof batch, 6,
                               LF_HOST_IOCTL_EVENT_UNREGISTER_BATCH);
    host_events[4].signaled = true;
    host_control_ioctl(&state, &req, &resp);
    assert(!host_events[4].signaled);

    struct lf_host_event_signal_args signal = {.event_id = 0x10000002u};
    memcpy(guest, &signal, sizeof signal);
    set_host_control_ioctl_req(&req, in, guest, sizeof signal, 6,
                               LF_HOST_IOCTL_EVENT_SIGNAL);
    host_events[2].signaled = true;
    host_control_ioctl(&state, &req, &resp);
    assert(!host_events[2].signaled);
    signal.event_id = 5;
    memcpy(guest, &signal, sizeof signal);
    host_events[5].signaled = true;
    host_control_ioctl(&state, &req, &resp);
    assert(!host_events[5].signaled);
}

static void child_malformed_host_control(void) {
    ProbeSession state;
    memset(&state, 0, sizeof state);
    probe_session_init(&state);
    state.client = test_lf_client;
    state.token = test_lf_session;
    state.owner = getpid();
    uint8_t guest[16] = {0};
    uint32_t in[2];
    IpcReq req;
    IpcResp resp = {0};
    set_host_control_ioctl_req(&req, in, guest, 8, 6, LF_HOST_IOCTL_SYNCPT_READ);
    req.x[0].size = 7;
    host_control_ioctl(&state, &req, &resp);
}

static void child_unreadable_host_control(void) {
    ProbeSession state;
    memset(&state, 0, sizeof state);
    probe_session_init(&state);
    state.client = test_lf_client;
    state.token = test_lf_session;
    state.owner = getpid();
    uint8_t guest[16] = {0};
    uint32_t in[2];
    IpcReq req;
    IpcResp resp = {0};
    set_host_control_ioctl_req(&req, in, guest, 8, 6, LF_HOST_IOCTL_SYNCPT_READ);
    req.x[0].addr = req.c[0].addr = 0x12345000ULL;
    host_control_ioctl(&state, &req, &resp);
}

static void check_host_control_rejections(void) {
    char log[4096];
    atomic_store_explicit(&requested_exit, -1, memory_order_relaxed);
    run_child_capture(child_malformed_host_control, log, sizeof log);
    assert(strstr(log, "invalid host-control ioctl"));
    atomic_store_explicit(&requested_exit, -1, memory_order_relaxed);
    run_child_capture(child_unreadable_host_control, log, sizeof log);
    assert(strstr(log, "unreadable host-control arguments"));
}

static void wait_host_event_signaled(unsigned slot) {
    for (unsigned i = 0; i < 200; i++) {
        klock();
        bool signaled = host_events[slot].signaled;
        kunlock();
        if (signaled) return;
        usleep(5000);
    }
    assert(!"host event was not signaled");
}

static void check_host_event_delivery(void) {
    clear_host_events();
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(fd >= 0);
    ProbeSession state;
    memset(&state, 0, sizeof state);
    probe_session_init(&state);
    state.client = test_lf_client;
    state.token = test_lf_session;
    state.initialized = true;
    state.owner = getpid();

    IpcResp bad = {0};
    test_host_event_calls = 0;
    assert(!host_query_event(&state, 5, 0x10000003u, &bad));
    assert(!host_query_event(&state, 6, 0x00000003u, &bad));
    assert(!test_host_event_calls);

    test_host_event_fd_result = fd;
    test_host_event_calls = 0;
    host_events[3].signaled = true;
    IpcResp first = {0};
    assert(host_query_event(&state, 6, 0x10000003u, &first));
    assert(test_host_event_calls == 1);
    assert(test_host_event_session == test_lf_session && test_host_event_token == 6);
    assert(test_host_event_id == 0x10000003u);
    assert(first.ncopy == 1 && first.data_size == 4);
    assert(test_last_new_handle_object == &host_events[3]);
    assert(test_last_new_handle_value == first.copy_handles[0]);
    assert(host_events[3].type == KOBJ_EVENT && !host_events[3].signaled);
    assert(state.host_reader_started && state.host_active[3] && state.host_fds[3] == fd);

    host_events[3].signaled = true;
    IpcResp second = {0};
    assert(host_query_event(&state, 6, (1u << 28) | (17u << 16) | 3u, &second));
    assert(second.ncopy == 1 && second.data_size == 4);
    assert(second.copy_handles[0] != first.copy_handles[0]);
    assert(test_last_new_handle_object == &host_events[3]);
    assert(!host_events[3].signaled);

    uint64_t one = 1;
    assert(write(fd, &one, sizeof one) == (ssize_t)sizeof one);
    wait_host_event_signaled(3);
    uint64_t drain = 0;
    assert(read(fd, &drain, sizeof drain) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));

    uint8_t guest[16] = {0};
    uint32_t in[2];
    IpcReq req;
    IpcResp resp = {0};
    struct lf_host_event_register_args reg = {.event_id = 3};
    memcpy(guest, &reg, sizeof reg);
    set_host_control_ioctl_req(&req, in, guest, sizeof reg, 6,
                               LF_HOST_IOCTL_EVENT_UNREGISTER);
    test_host_ioctl_result = LF_NV_ERROR_SUCCESS;
    test_host_ioctl_output = NULL;
    host_control_ioctl(&state, &req, &resp);
    assert(!state.host_active[3] && state.host_fds[3] == -1);
    assert(!host_events[3].signaled && state.host_reader_started);

    set_host_control_ioctl_req(&req, in, guest, sizeof reg, 6,
                               LF_HOST_IOCTL_EVENT_REGISTER);
    host_events[3].signaled = true;
    host_control_ioctl(&state, &req, &resp);
    assert(!host_events[3].signaled && !state.host_active[3]);
    IpcResp third = {0};
    assert(host_query_event(&state, 6, 0x10000003u, &third));
    assert(third.copy_handles[0] != first.copy_handles[0]);
    assert(state.host_reader_started && state.host_active[3] && state.host_fds[3] == fd);

    test_host_close_calls = 0;
    test_host_close_result = 1;
    test_host_close_open = 1;
    assert(host_control_close(&state));
    assert(test_host_close_calls == 1 && test_host_close_token == 6 &&
           test_host_close_session == test_lf_session);
    assert(!state.host_reader_started && !state.host_stopping && !state.host_closing);
    for (unsigned i = 0; i < LF_HOST_EVENT_SLOTS; i++) {
        assert(!state.host_active[i] && state.host_fds[i] == -1);
        assert(!host_events[i].signaled);
    }
    assert(!host_control_close(&state));
    assert(close(fd) == 0);

    clear_host_events();
    fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    assert(fd >= 0);
    memset(&state, 0, sizeof state);
    probe_session_init(&state);
    state.client = test_lf_client;
    state.token = test_lf_session;
    test_host_event_fd_result = fd;
    test_host_close_open = 1;
    IpcResp retained = {0};
    assert(host_query_event(&state, 6, 0x10000005u, &retained));
    test_host_close_calls = 0;
    test_host_close_result = 0;
    assert(!host_control_close(&state));
    assert(!state.host_reader_started && !state.host_closing);
    assert(state.host_active[5] && state.host_fds[5] == fd);
    test_host_close_result = 1;
    assert(host_control_close(&state));
    assert(test_host_close_calls == 2);
    assert(!state.host_active[5] && state.host_fds[5] == -1);
    assert(close(fd) == 0);
}

static void reset_probe_globals(void) {
    client = NULL;
    client_cleanup_failed = false;
    device_session = NULL;
    device_service = NULL;
    active_service = NULL;
    atomic_store_explicit(&probe_closing, false, memory_order_release);
    atomic_store_explicit(&heap_changed, false, memory_order_release);
    owner_handle = 0;
    transferred = false;
    atomic_store_explicit(&requested_exit, -1, memory_order_relaxed);
    g_rt_unwind = 0;
    test_lf_wait_idle_calls = 0;
    test_lf_disconnect_calls = 0;
    test_lf_destroy_calls = 0;
    test_lf_wait_idle_result = 1;
    test_lf_disconnect_result = 1;
    test_lf_destroy_result = 1;
    assert(!test_exclusive_held);
    test_heap_exclusive = true;
    test_disconnect_exclusive = false;
    test_disconnect_buffers = NULL;
    test_exclusive_rejected_address = 0;
}

static ProbeSession *new_probe_session(void) {
    ProbeSession *state = calloc(1, sizeof *state);
    assert(state);
    probe_session_init(state);
    state->client = test_lf_client;
    state->token = test_lf_session;
    state->initialized = true;
    state->owner = getpid();
    return state;
}

static void check_cleanup_probe_success(void) {
    reset_probe_globals();
    ProbeSession *state = new_probe_session();
    Service service = {.state = state};
    assert(cleanup_probe(&service, state, false));
    assert(service.state == NULL);
    assert(test_lf_wait_idle_calls == 1);
    assert(test_lf_disconnect_calls == 1 && test_lf_destroy_calls == 1);
    assert(atomic_load_explicit(&probe_closing, memory_order_acquire));
    reset_probe_globals();
}

static void check_cleanup_probe_retained(int idle_result) {
    reset_probe_globals();
    test_lf_wait_idle_result = idle_result;
    ProbeSession *state = new_probe_session();
    Service service = {.state = state};
    assert(!cleanup_probe(&service, state, false));
    assert(service.state == state && state->cleanup_failed);
    assert(test_lf_wait_idle_calls == 1);
    assert(!test_lf_disconnect_calls && !test_lf_destroy_calls);
    assert(landfall_stop_requested() && landfall_exit_status() == 3);
    assert(!cleanup_probe(&service, state, false));
    assert(test_lf_wait_idle_calls == 1);
    assert(!test_lf_disconnect_calls && !test_lf_destroy_calls);
    free(state);
    reset_probe_globals();
}

static void check_cleanup_probe_exclusion_retry(void) {
    reset_probe_globals();
    test_heap_exclusive = false;
    ProbeSession *state = new_probe_session();
    ProbeBuffer *buffer = calloc(1, sizeof *buffer);
    assert(buffer);
    buffer->loan.address = 0x10000000ULL;
    buffer->loan.bytes = 4096;
    probe_buffer_link_locked(state, buffer, buffer->loan.address);
    Service service = {.state = state};
    assert(!cleanup_probe(&service, state, true));
    assert(service.state == state && !state->cleanup_failed);
    assert(test_lf_wait_idle_calls == 1);
    assert(!test_lf_disconnect_calls && !test_lf_destroy_calls);
    assert(!test_exclusive_held);

    ProbeBuffer *second = calloc(1, sizeof *second);
    assert(second);
    second->loan.address = 0x10002000ULL;
    second->loan.bytes = 4096;
    buffer->next = second;
    test_heap_exclusive = true;
    test_exclusive_rejected_address = second->loan.address;
    assert(!cleanup_probe(&service, state, true));
    assert(!test_exclusive_held && !test_lf_disconnect_calls);

    test_exclusive_rejected_address = 0;
    test_disconnect_exclusive = true;
    test_disconnect_buffers = buffer;
    test_lf_disconnect_result = 0;
    assert(!cleanup_probe(&service, state, true));
    assert(!test_exclusive_held && test_lf_disconnect_calls == 1);
    assert(service.state == state && state->buffers == buffer);

    test_lf_disconnect_result = 1;
    assert(cleanup_probe(&service, state, true));
    assert(!test_exclusive_held && service.state == NULL);
    assert(test_lf_wait_idle_calls == 4);
    assert(test_lf_disconnect_calls == 2 && test_lf_destroy_calls == 1);
    assert(!atomic_load_explicit(&heap_changed, memory_order_acquire));
    reset_probe_globals();
}

static void check_backing_exclusion_flags(uint32_t flags) {
    reset_probe_globals();
    ProbeSession *state = new_probe_session();
    const size_t storage_bytes = 4096;
    uint8_t *storage = mmap(NULL, storage_bytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(storage != MAP_FAILED);
    storage[17] = 0x6b;
    test_backing_fd = test_backing_file(storage_bytes, 0);
    uint64_t address = (uintptr_t)storage;
    uint32_t alloc[8] = {7, 0, flags, 4096};
    uint32_t release[6] = {7};
    test_backing_calls = 0;
    test_backing_result = false;
    test_heap_exclusive = false;
    assert(!alloc_probe_backing(state, alloc, address, storage_bytes));
    assert(!state->buffers && !test_exclusive_held && !test_backing_calls);

    test_heap_exclusive = true;
    assert(!alloc_probe_backing(state, alloc, address, storage_bytes));
    assert(!state->buffers && !test_exclusive_held && test_backing_calls == 1);

    test_backing_result = true;
    heap_changed = true;
    assert(!alloc_probe_backing(state, alloc, address, storage_bytes));
    assert(!state->buffers && !test_exclusive_held && test_backing_calls == 1);
    heap_changed = false;
    assert(alloc_probe_backing(state, alloc, address, storage_bytes));
    assert(state->buffers && !test_exclusive_held && test_backing_calls == 2);
    assert(state->buffers->cpu_cached == (flags == 1));
    test_free_buffer = state->buffers;

    test_heap_exclusive = false;
    assert(!free_probe_backing(state, release));
    assert(state->buffers == test_free_buffer && !test_exclusive_held && test_backing_calls == 2);

    test_heap_exclusive = true;
    heap_changed = true;
    assert(!free_probe_backing(state, release));
    assert(state->buffers == test_free_buffer && !test_exclusive_held && test_backing_calls == 2);
    heap_changed = false;
    test_backing_result = false;
    assert(!free_probe_backing(state, release));
    assert(state->buffers == test_free_buffer && !test_exclusive_held && test_backing_calls == 3);

    test_backing_result = true;
    assert(free_probe_backing(state, release));
    assert(!state->buffers && !test_exclusive_held && test_backing_calls == 4);
    assert(test_mapping_anonymous(address, storage_bytes));
    assert(storage[17] == 0x6b);
    test_backing_modify_content = true;
    // Other threads may write during a live swap, so only a stopped guest can tell that content changed.
    assert(alloc_probe_backing(state, alloc, address, storage_bytes) == test_live);
    assert(state->buffers && !test_exclusive_held && test_backing_calls == 5);
    test_backing_modify_content = false;
    test_free_buffer = state->buffers;
    assert(free_probe_backing(state, release));
    assert(!state->buffers && !test_exclusive_held && test_backing_calls == 6);
    test_free_buffer = NULL;
    assert(test_mapping_anonymous(address, storage_bytes));
    assert(storage[0] == 1 && storage[17] == 0x6b);
    assert(!munmap(storage, storage_bytes));
    assert(!close(test_backing_fd));
    test_backing_fd = -1;
    free(state);
    reset_probe_globals();
}

static void check_backing_exclusion(void) {
    for (int live = 0; live < 2; live++) {
        test_live = live;
        pause_all = !live;
        check_backing_exclusion_flags(0);
        check_backing_exclusion_flags(1);
    }
    test_live = false;
    pause_all = 1;
    assert(!live_swap(4096));
    assert(!setenv("SAVAGEWIND_LANDFALL_PAUSE_ALL", "0", 1));
    pause_all = -1;
    assert(live_swap(4096) && live_swap(LIVE_SWAP_MAX) && !live_swap(LIVE_SWAP_MAX + 4096));
    assert(!setenv("SAVAGEWIND_LANDFALL_PAUSE_ALL", "1", 1));
    pause_all = 1;
}

static atomic_bool tracking_stop;
static atomic_int tracking_scans;
static uintptr_t tracking_address;

static void *tracking_buffer_scanner(void *arg) {
    ProbeSession *state = arg;
    while (!atomic_load_explicit(&tracking_stop, memory_order_acquire)) {
        bool backed = true, uncached = true;
        assert(probe_session_query_backing(state, tracking_address, &backed, &uncached));
        assert(probe_session_query_backing(state, 0x7100000000ULL, &backed, &uncached));
        (void)probe_session_has_buffers(state);
        (void)probe_session_backed_clear(state, 0x7300000000ULL, 4096);
        (void)probe_session_create_transfer_memory_allowed(state, 0x7300000000ULL, 4096, 1);
        atomic_fetch_add_explicit(&tracking_scans, 1, memory_order_relaxed);
        sched_yield();
    }
    return NULL;
}

static void *tracking_map_scanner(void *arg) {
    ProbeSession *state = arg;
    for (unsigned i = 0; !atomic_load_explicit(&tracking_stop, memory_order_acquire); i++) {
        uint64_t dst = 0x7400000000ULL + (uint64_t)(i & 15u) * 0x2000;
        uint64_t src = 0x7500000000ULL + (uint64_t)(i & 15u) * 0x2000;
        assert(probe_session_map_memory(state, dst, src, 0x1000));
        assert(probe_session_unmap_memory(state, dst, src, 0x1000));
        atomic_fetch_add_explicit(&tracking_scans, 1, memory_order_relaxed);
    }
    return NULL;
}

// The overlay's own half is in test_landfall_hud.c.
static unsigned test_hud_calls;
int lf_display_hud(lf_client *to, const uint32_t *rgba, unsigned width, unsigned height, unsigned x, unsigned y) {
    (void)to, (void)rgba, (void)width, (void)height, (void)x, (void)y;
    test_hud_calls++;
    return 1;
}
void landfall_hud_frame(void) {}

static void check_hud_client(void) {
    int client_object;
    assert(!landfall_probe_hud(NULL, 0, 0, 0, 0) && !test_hud_calls);
    set_hud_client((lf_client *)&client_object);
    assert(landfall_probe_hud(NULL, 0, 0, 0, 0) && test_hud_calls == 1);
    assert(!landfall_probe_direct_close());  // from here on the client may be gone
    assert(!landfall_probe_hud(NULL, 0, 0, 0, 0) && test_hud_calls == 1);
}

// The buffer index must give the answers of a plain walk, without visiting every buffer.
static void check_buffer_index(void) {
    enum { COUNT = 5000, SLOTS = 3 * COUNT };
    static ProbeBuffer *slot[SLOTS];  // the model: buffer i covers one to three of these pages
    ProbeSession state;
    memset(&state, 0, sizeof state);
    probe_session_init(&state);
    unsigned seed = 1, live = 0, handles = 0;
    ProbeBuffer *all[COUNT];
    for (unsigned step = 0; step < 60000; step++) {
        unsigned at = (unsigned)rand_r(&seed) % SLOTS, pages = 1 + (unsigned)rand_r(&seed) % 3;
        uint64_t address = HEAP_BASE + at * 4096ull;
        if (at + pages > SLOTS) continue;
        bool taken = false;
        for (unsigned i = at; i < at + pages; i++) taken |= slot[i] != NULL;
        assert(probe_session_backed_clear(&state, address, pages * 4096ull) == !taken);
        assert(probe_session_map_range_clear_locked(&state, address, 0x7100000000ull, pages * 4096ull) == !taken);
        bool backed;
        assert(probe_session_query_backing(&state, address, &backed, NULL));
        assert(backed == (slot[at] && slot[at]->address == address));
        if (!taken && live < COUNT) {
            ProbeBuffer *b = calloc(1, sizeof *b);
            assert(b);
            b->handle = 10 + handles++;
            assert(probe_alloc_slot_locked(&state, b, address, pages * 4096));
            // In transition it is found by its handle, but its range does not count yet.
            assert(probe_buffer_find_locked(&state, b->handle, "test") == b);
            assert(probe_session_backed_clear(&state, address, pages * 4096ull));
            b->loan.address = address;
            b->loan.bytes = pages * 4096;
            b->state = PROBE_BUFFER_ACTIVE;
            for (unsigned i = at; i < at + pages; i++) slot[i] = b;
            all[live++] = b;
        } else if (live && (live == COUNT || rand_r(&seed) % 2)) {
            unsigned victim = (unsigned)rand_r(&seed) % live;
            ProbeBuffer *b = all[victim];
            all[victim] = all[--live];
            for (unsigned i = 0; i < b->loan.bytes / 4096; i++) slot[(b->address - HEAP_BASE) / 4096 + i] = NULL;
            b->state = PROBE_BUFFER_CLOSING;
            assert(probe_session_backed_clear(&state, b->address, b->loan.bytes));
            assert(probe_buffer_unlink_locked(&state, b) && !probe_buffer_unlink_locked(&state, b));
            assert(!probe_buffer_find_locked(&state, b->handle, "test"));
            free(b);
        }
    }
    unsigned walked = 0;
    for (ProbeBuffer *b = state.buffers, *prev = NULL; b; prev = b, b = b->next, walked++) assert(b->prev == prev);
    assert(live > 2000 && walked == live && state.buffer_count == live);
    for (size_t i = 1; i < state.buffer_count; i++) assert(state.by_address[i - 1]->address < state.by_address[i]->address);
    size_t most = 0;
    for (unsigned i = 0; i < live; i++) {
        bool backed;
        probe_test_visits = 0;
        assert(probe_buffer_lookup(&state, all[i]->handle, NULL));
        assert(probe_session_query_backing(&state, all[i]->address, &backed, NULL) && backed);
        assert(!probe_session_backed_clear(&state, all[i]->address, 4096));
        if (probe_test_visits > most) most = probe_test_visits;
    }
    assert(most < 100);  // three walks would be over 6,000
    for (unsigned i = 0; i < live; i++) {
        assert(probe_buffer_unlink_locked(&state, all[i]));
        free(all[i]);
    }
    assert(!state.buffers && !state.buffer_count);
    free(state.by_address);
    assert(!pthread_mutex_destroy(&state.tracking_lock));
}

static void check_multithreaded_tracking_lifecycle(void) {
    reset_probe_globals();
    ProbeSession state;
    memset(&state, 0, sizeof state);
    probe_session_init(&state);
    state.client = test_lf_client;
    state.token = test_lf_session;
    state.initialized = true;
    state.owner = getpid();

    const size_t storage_bytes = 4096;
    uint8_t *storage = mmap(NULL, storage_bytes, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(storage != MAP_FAILED);
    storage[17] = 0x6b;
    uintptr_t address = (uintptr_t)storage;
    tracking_address = address;
    test_backing_fd = -1;
    test_backing_result = true;
    test_backing_modify_content = false;
    test_heap_exclusive = true;
    test_exclusive_rejected_address = 0;
    test_backing_calls = 0;

    atomic_store_explicit(&tracking_stop, false, memory_order_release);
    atomic_store_explicit(&tracking_scans, 0, memory_order_relaxed);
    pthread_t buffer_thread, map_thread;
    assert(!pthread_create(&buffer_thread, NULL, tracking_buffer_scanner, &state));
    assert(!pthread_create(&map_thread, NULL, tracking_map_scanner, &state));

    uint32_t release[6] = {7};
    for (unsigned i = 0; i < 1000; i++) {
        uint32_t alloc[8] = {7, 0, i & 1u, 4096};
        uint64_t dst = 0x7100000000ULL + (uint64_t)(i & 15u) * 0x2000;
        uint64_t src = 0x7200000000ULL + (uint64_t)(i & 15u) * 0x2000;
        assert(probe_session_map_memory(&state, dst, src, 0x1000));
        assert(alloc_probe_backing(&state, alloc, address, storage_bytes));
        assert(state.buffers && state.buffers->state == PROBE_BUFFER_ACTIVE);
        bool backed = false, uncached = true;
        assert(probe_session_query_backing(&state, address, &backed, &uncached));
        assert(backed && !uncached);
        test_free_buffer = state.buffers;
        assert(probe_session_unmap_memory(&state, dst, src, 0x1000));
        assert(free_probe_backing(&state, release));
        sched_yield();
    }

    atomic_store_explicit(&tracking_stop, true, memory_order_release);
    assert(!pthread_join(buffer_thread, NULL));
    assert(!pthread_join(map_thread, NULL));
    assert(atomic_load_explicit(&tracking_scans, memory_order_relaxed) > 0);
    assert(!state.buffers && !state.maps);
    assert(!pthread_mutex_destroy(&state.tracking_lock));
    assert(!munmap(storage, storage_bytes));
    reset_probe_globals();
}

static void check_shutdown_fallback(void) {
    reset_probe_globals();
    client = test_lf_client;
    test_lf_wait_idle_result = 1;
    test_lf_destroy_result = 1;
    landfall_shutdown();
    assert(client == NULL && !client_cleanup_failed);
    assert(test_lf_wait_idle_calls == 1 && test_lf_destroy_calls == 1);
    assert(atomic_load_explicit(&probe_closing, memory_order_acquire));
    reset_probe_globals();

    for (unsigned i = 0; i < 2; i++) {
        reset_probe_globals();
        client = test_lf_client;
        test_lf_wait_idle_result = i ? -1 : 0;
        landfall_shutdown();
        assert(client == test_lf_client && client_cleanup_failed);
        assert(test_lf_wait_idle_calls == 1 && !test_lf_destroy_calls);
        landfall_shutdown();
        assert(client == test_lf_client && client_cleanup_failed);
        assert(test_lf_wait_idle_calls == 1 && !test_lf_destroy_calls);
        reset_probe_globals();
    }

    reset_probe_globals();
    client = test_lf_client;
    test_lf_destroy_result = 0;
    landfall_shutdown();
    assert(client == test_lf_client && !client_cleanup_failed);
    assert(test_lf_wait_idle_calls == 1 && test_lf_destroy_calls == 1);
    landfall_shutdown();
    assert(test_lf_destroy_calls == 2);
    reset_probe_globals();
}

static void clear_ipc_inventory(void) {
    memset(lf_ipc_inventory, 0, sizeof lf_ipc_inventory);
    memset(lf_ipc_inventory_used, 0, sizeof lf_ipc_inventory_used);
    lf_ipc_inventory_new_count = 0;
    lf_ipc_inventory_full = false;
}

static void check_diag_fast_policy(void) {
    assert(unsetenv("LANDFALL_DIAG_FAST") == 0);
    assert(!diag_fast_enabled());
    assert(memory_stage_enabled("kickoff"));
    assert(setenv("LANDFALL_DIAG_FAST", "1", 1) == 0);
    assert(diag_fast_enabled());
    assert(!memory_stage_enabled("kickoff"));
    assert(memory_stage_enabled("startup"));
    assert(memory_stage_enabled("graphics"));
    assert(memory_stage_enabled("closed"));
    assert(memory_stage_enabled("kickoff-failed"));
    assert(setenv("LANDFALL_DIAG_FAST", "0", 1) == 0);
    assert(!diag_fast_enabled());
    assert(memory_stage_enabled("kickoff"));
    assert(unsetenv("LANDFALL_DIAG_FAST") == 0);
}

static void check_ipc_inventory_dedup(void) {
    clear_ipc_inventory();
    assert(setenv("LANDFALL_IPC_INVENTORY", "1", 1) == 0);
    uint32_t payload[4] = {0};
    uint32_t words[16] = {0};
    IpcReq req = {
        .type = 6,
        .cmd = 0,
        .data = (const uint8_t *)payload,
        .data_size = sizeof payload,
        .nx = 1,
    };
    req.x[0].addr = 0x12340000;
    req.x[0].size = 0x301;
    assert(ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));
    assert(!ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));

    // Argument and descriptor-size changes add bounded variants, not shapes.
    req.x[0].size = 0x302;
    assert(ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));
    assert(!ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));
    payload[1] = 1;
    assert(ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));
    assert(!ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));

    // Descriptor counts and handle counts define distinct request shapes.
    req.x[0].size = 0x301;
    req.nx = 2;
    req.x[1].size = 0x10;
    assert(ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));
    assert(!ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));
    req.ncopy = 1;
    assert(ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));
    assert(!ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));

    IpcReq variants = {
        .type = 6,
        .cmd = 1,
        .data = (const uint8_t *)payload,
        .data_size = sizeof payload,
    };
    for (unsigned i = 0; i < LF_IPC_INVENTORY_VARIANTS; i++) {
        payload[0] = i;
        assert(ipc_inventory_observe("fsp-srv", "IFileSystem", &variants, words, true));
    }
    payload[0] = 0xff;
    assert(!ipc_inventory_observe("fsp-srv", "IFileSystem", &variants, words, true));

    assert(setenv("LANDFALL_IPC_INVENTORY", "0", 1) == 0);
    assert(!ipc_inventory_observe("fsp-srv", "IFileSystem", &req, words, true));
    assert(unsetenv("LANDFALL_IPC_INVENTORY") == 0);
    clear_ipc_inventory();
}

#include "test_landfall_direct.inc"

#ifndef LANDFALL_TRACKING_TEST
GameSites g_site;
static GuestFn test_lookup;
GuestFn dispatch_lookup(uint64_t pc) { (void)pc; return test_lookup; }
static unsigned interval_calls;
static void interval_sdk(Cpu *c) { interval_calls++; c->x[0] = c->x[1]; }

static void check_max_interval(void) {
    setenv("SAVAGEWIND_MAX_INTERVAL", "2", 1);
    uint32_t frame_loop[0x240 / 4] = {0}, *highest = &frame_loop[0x234 / 4];
    uint64_t saved = g_site.frame_loop_interval_ret, saved_boot = bootstrap;
    Cpu c = {0};
    bootstrap = 0x1000, procedures[INTERVAL] = 0x2000;
    assert(landfall_observe(0x2000, interval_sdk) == limit_interval);
    assert(landfall_observe(0x2004, interval_sdk) == interval_sdk);
    g_site.frame_loop_interval_ret = 0x3000;
    test_lookup = interval_sdk;
    c.pc = 0x2000, c.x[1] = 3, c.x[19] = (uintptr_t)frame_loop;
    *highest = 3, c.x[30] = 0x3004;  // (another caller: x19 is not the frame loop's)
    limit_interval(&c);
    assert(*highest == 3 && interval_calls == 1 && c.x[0] == 3);
    c.x[30] = 0x3000;
    limit_interval(&c);
    assert(*highest == 2 && interval_calls == 2);
    *highest = 1;
    limit_interval(&c);
    assert(*highest == 1 && interval_calls == 3);  // (only ever lowered)
    test_lookup = NULL, procedures[INTERVAL] = 0, bootstrap = saved_boot, g_site.frame_loop_interval_ret = saved;
    unsetenv("SAVAGEWIND_MAX_INTERVAL");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--direct")) {
        check_direct_display();
        return 0;
    }
    assert(!setenv("SAVAGEWIND_LANDFALL_PAUSE_ALL", "1", 1));  // test_landfall_swap.c covers the live way
    assert(!landfall_direct_enabled());
    check_reader();
    check_native_window_guard();
    check_max_interval();
    check_vi_layers();
    check_ipc_boundary();
    check_prepo_service();
    check_prepo_ipc();
    check_aoc_mount_status();
    check_aoc_list_service();
    check_aoc_prepare_service();
    check_aoc_base_id_service();
    check_aoc_notify_mount_service();
    check_ipc_payload_size();
    check_nvdrv_ioctl_shape();
    check_nvmap_alloc_policy();
    check_nvmap_map_policy();
    check_nvmap_modify_dispatch();
    check_svc_guard();
    check_kernel_thread_parked();
    check_svc_query_memory_policy();
    check_svc_map_memory_policy();
    check_svc_create_transfer_memory_policy();
    check_svc_map_memory_tracking();
    check_import("nvnBootstrapLoader");
    check_import("nvnDeviceGetProcAddress");
    check_import("nvnDeviceInitialize");
    check_import("_ZN2nn2vi10InitializeEv");
    check_import("_ZN2nn2vi18OpenDefaultDisplayEPPNS0_7DisplayE");
    check_import("_ZN2nn2vi11CreateLayerEPPNS0_5LayerEPNS0_7DisplayE");
    check_import("_ZN2nn2vi20GetDisplayVsyncEventEPNS_2os15SystemEventTypeEPNS0_7DisplayE");
    check_import("_ZN2nn2vi15GetNativeWindowEPPvPNS0_5LayerE");
    check_kickoff_request();
    check_kickoff_args();
    check_kickoff_entries();
    check_kickoff_svc_message();
    check_kickoff_ipc_parse();
    check_guest_pages(false);
    check_guest_pages(true);
    check_guest_memory(false);
    check_guest_memory(true);

    size_t page = sysconf(_SC_PAGESIZE);
    char *map = mmap(NULL, 3 * page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(map != MAP_FAILED);
    uintptr_t base = (uintptr_t)map;
    pool = base + page;
    size = page;
    assert(query_buffer(pool - 8, 8, base, page));
    assert(!query_buffer(pool - 7, 8, base, 3 * page));
    assert(!query_buffer(pool, 4, base, 3 * page));
    assert(query_buffer(pool + size, 4, base, 3 * page));
    assert(!query_buffer(base - 1, 4, base, page));
    assert(!query_buffer(base + 5, 4, base, 8));
    assert(!query_buffer(UINT64_MAX - 2, 4, UINT64_MAX - 8, 16));
    // A buffer across several mappings, as where a GPU buffer sits in the heap: all of them writable and no gap.
    char *split = mmap((void *)(uintptr_t)HEAP_BASE, 5 * page, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(split != MAP_FAILED);
    assert(mmap(split + page, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0) ==
           split + page);
    assert(!mprotect(split + 4 * page, page, PROT_NONE));
    uintptr_t s = (uintptr_t)split;
    assert(query_buffer(s + 8, 3 * page, s, 4 * page));
    assert(query_buffer(s, 4 * page, s, 4 * page));
    assert(!query_buffer(s + 8, 4 * page, s, 5 * page));
    // Remembered until a permission is taken away, which goes through protect_loan.
    assert(writable.count && writable_known(s, s + 4 * page) && !writable_known(s, s + 5 * page));
    assert(!protect_loan(s + 2 * page, page, 0));
    assert(!writable.count && !query_buffer(s + 8, 3 * page, s, 4 * page));
    assert(!protect_loan(s + 2 * page, page, 1));
    assert(query_buffer(s + 8, 3 * page, s, 4 * page));
    assert(!mprotect(split + page, page, PROT_READ));
    writable_forget();
    assert(!query_buffer(s + 8, 3 * page, s, 4 * page));
    assert(query_buffer(s + 2 * page, 2 * page, s, 4 * page));
    assert(!munmap(split + page, page));
    writable_forget();
    assert(!query_buffer(s + 8, 3 * page, s, 4 * page));
    assert(!munmap(split, page) && !munmap(split + 2 * page, 3 * page));
    assert(!mprotect(map + page * 2, page, PROT_READ));
    writable_forget();
    assert(!query_buffer(pool + size, 4, base, 3 * page));
    if (page == 4096) {
        struct guest_loan g = {.base = base, .extent = 3 * page,
                               .protected_base = pool, .protected_size = page};
        struct lf_guest_memory mem = guest_memory(&g);
        assert(!mem.acquire(&g, pool, page));
        assert(!mem.acquire(&g, pool + page, page));
        assert(!mem.acquire(&g, base, page + 1));
        assert(mem.acquire(&g, base, page));
        assert(!mem.acquire(&g, base, page));
        mem.release(&g);
    }
    assert(!munmap(map, 3 * page));
    check_host_control_shapes();
    check_host_control_ioctl();
    check_host_control_rejections();
    check_host_event_delivery();
    check_cleanup_probe_success();
    check_cleanup_probe_retained(0);
    check_cleanup_probe_retained(-1);
    check_cleanup_probe_exclusion_retry();
    check_backing_exclusion();
    check_hud_client();
    check_buffer_index();
    check_multithreaded_tracking_lifecycle();
    check_shutdown_fallback();
    check_diag_fast_policy();
    check_ipc_inventory_dedup();
    check_graphics_mode();
    puts("PASS SDK imports, missing exports and guarded query ranges");
}
#endif
