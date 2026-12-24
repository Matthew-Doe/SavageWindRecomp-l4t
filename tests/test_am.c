#define _GNU_SOURCE
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../runtime/services/am.c"

void rt_fatal_trace(void) { abort(); }
uint64_t rt_log_bytes;
void rt_log_capped(void) { abort(); }
bool landfall_probe, landfall_device_probe;
bool sw_graphics_is_landfall(void) { return false; }
_Noreturn void landfall_stop(const char *reason) {
    (void)reason;
    _Exit(3);
}
const uint8_t g_user_id[16] = "Test account ID";
const char *language_text_code(void) { return "en-US"; }
KMutex g_klock = KMUTEX_INIT;
void kmutex_lock(KMutex *m) { (void)m; }
void kmutex_unlock(KMutex *m) { (void)m; }
void klock(void) { kmutex_lock(&g_klock); }

static KEvent test_event;
KEvent *kernel_create_event_pair(uint32_t *writable, uint32_t *readable) {
    *writable = 0x300;
    *readable = 0x301;
    return &test_event;
}
void kernel_signal(KObject *o) { o->signaled = true; }
bool vi_create_managed_layer(uint64_t owner, uint64_t display, uint64_t *out) {
    (void)owner;
    (void)display;
    (void)out;
    return false;
}

Service *service_new(const char *name, ServiceHandler h, void *state) {
    Service *s = calloc(1, sizeof *s);
    assert(s);
    s->name = strdup(name);
    s->handler = h;
    s->state = state;
    return s;
}
void ipc_return_object(IpcResp *resp, Service *s) {
    assert(resp->nobjects < (int)(sizeof resp->objects / sizeof *resp->objects));
    resp->objects[resp->nobjects++] = s;
}

static void expect_valid(uint32_t extension) {
    IpcReq req = {
        .cmd = 62,
        .data = (const uint8_t *)&extension,
        .data_size = sizeof extension,
    };
    IpcResp resp = {0};
    self_controller(NULL, &req, &resp);
    assert(resp.result == 0);
    assert(resp.data_size == 0);
    assert(resp.ncopy == 0 && resp.nmove == 0 && resp.nobjects == 0);
    assert(atomic_load_explicit(&idle_time_detection_extension,
                                memory_order_relaxed) == extension);
}

struct invalid_case {
    uint32_t data_size;
    uint32_t value;
    uint8_t nx, na, nb, nc, ncopy, nmove, ndomain_in;
};

static void expect_fatal(struct invalid_case tc) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        uint8_t data[8] = {0};
        memcpy(data, &tc.value, sizeof tc.value);
        IpcReq req = {
            .cmd = 62,
            .data = data,
            .data_size = tc.data_size,
            .nx = tc.nx,
            .na = tc.na,
            .nb = tc.nb,
            .nc = tc.nc,
            .ncopy = tc.ncopy,
            .nmove = tc.nmove,
            .ndomain_in = tc.ndomain_in,
        };
        IpcResp resp = {0};
        landfall_device_probe = true;
        self_controller(NULL, &req, &resp);
        _Exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 3);
}

static void expect_recording_fatal(struct invalid_case tc) {
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        uint8_t data[8] = {0};
        memcpy(data, &tc.value, sizeof tc.value);
        IpcReq req = {
            .cmd = 67,
            .data = data,
            .data_size = tc.data_size,
            .nx = tc.nx,
            .na = tc.na,
            .nb = tc.nb,
            .nc = tc.nc,
            .ncopy = tc.ncopy,
            .nmove = tc.nmove,
            .ndomain_in = tc.ndomain_in,
        };
        IpcResp resp = {0};
        landfall_device_probe = true;
        application_functions(NULL, &req, &resp);
        _Exit(0);
    }
    int status = 0;
    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 3);
}

static void expect_recording_valid(uint32_t state) {
    IpcReq req = {
        .cmd = 67,
        .data = (const uint8_t *)&state,
        .data_size = sizeof state,
    };
    IpcResp resp = {0};
    application_functions(NULL, &req, &resp);
    assert(resp.result == 0);
    assert(resp.data_size == 0);
    assert(resp.ncopy == 0 && resp.nmove == 0 && resp.nobjects == 0);
    assert(atomic_load_explicit(&game_play_recording_state,
                                memory_order_relaxed) == state);
}

static void expect_display_mode(uint32_t mode, int32_t width, int32_t height) {
    IpcReq req = {.cmd = 5};
    IpcResp resp = {0};
    common_state_getter(NULL, &req, &resp);
    assert(!resp.result && resp.data_size == 1 && resp.data[0] == mode);

    req.cmd = 6;
    resp = (IpcResp){0};
    common_state_getter(NULL, &req, &resp);
    assert(!resp.result && resp.data_size == 4 && !memcmp(resp.data, &mode, sizeof mode));

    req.cmd = 60;
    resp = (IpcResp){0};
    common_state_getter(NULL, &req, &resp);
    int32_t dimensions[] = {width, height};
    assert(!resp.result && resp.data_size == 8 && !memcmp(resp.data, dimensions, sizeof dimensions));
}

int main(void) {
    unsetenv("SAVAGEWIND_OPERATION_MODE");
    unsetenv("SAVAGEWIND_DISPLAY_W");
    expect_display_mode(1, 1920, 1080);
    assert(!setenv("SAVAGEWIND_DISPLAY_W", "1600", 1));
    expect_display_mode(1, 1600, 1080);
    assert(!setenv("SAVAGEWIND_OPERATION_MODE", "handheld", 1));
    expect_display_mode(0, 1280, 720);
    unsetenv("SAVAGEWIND_DISPLAY_W");
    expect_display_mode(0, 1280, 720);
    unsetenv("SAVAGEWIND_OPERATION_MODE");
    puts("PASS docked and handheld display modes");

    expect_valid(0);
    expect_valid(1);
    expect_valid(2);

    expect_fatal((struct invalid_case){.data_size = 0});
    expect_fatal((struct invalid_case){.data_size = 1, .value = 1});
    expect_fatal((struct invalid_case){.data_size = 2, .value = 1});
    expect_fatal((struct invalid_case){.data_size = 3, .value = 1});
    expect_fatal((struct invalid_case){.data_size = 5, .value = 1});
    expect_fatal((struct invalid_case){.data_size = 8, .value = 1});
    expect_fatal((struct invalid_case){.data_size = 4, .value = 3});
    expect_fatal((struct invalid_case){.data_size = 4, .value = UINT32_MAX});
    expect_fatal((struct invalid_case){.data_size = 4, .value = 1, .nx = 1});
    expect_fatal((struct invalid_case){.data_size = 4, .value = 1, .na = 1});
    expect_fatal((struct invalid_case){.data_size = 4, .value = 1, .nb = 1});
    expect_fatal((struct invalid_case){.data_size = 4, .value = 1, .nc = 1});
    expect_fatal((struct invalid_case){.data_size = 4, .value = 1, .ncopy = 1});
    expect_fatal((struct invalid_case){.data_size = 4, .value = 1, .nmove = 1});
    expect_fatal((struct invalid_case){.data_size = 4, .value = 1, .ndomain_in = 1});

    expect_recording_valid(0);
    expect_recording_valid(1);
    expect_recording_fatal((struct invalid_case){.data_size = 0});
    expect_recording_fatal((struct invalid_case){.data_size = 1, .value = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 2, .value = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 3, .value = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 5, .value = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 8, .value = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 4, .value = 2});
    expect_recording_fatal((struct invalid_case){.data_size = 4, .value = UINT32_MAX});
    expect_recording_fatal((struct invalid_case){.data_size = 4, .value = 1, .nx = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 4, .value = 1, .na = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 4, .value = 1, .nb = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 4, .value = 1, .nc = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 4, .value = 1, .ncopy = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 4, .value = 1, .nmove = 1});
    expect_recording_fatal((struct invalid_case){.data_size = 4, .value = 1, .ndomain_in = 1});

    Service proxy = {.name = "IApplicationProxy", .handler = application_proxy};
    IpcReq req = {.cmd = 1};
    IpcResp resp = {0};
    application_proxy(&proxy, &req, &resp);
    assert(resp.nobjects == 1 && !strcmp(resp.objects[0]->name, "ISelfController"));
    Service *self = resp.objects[0];
    uint32_t extension = 2;
    req = (IpcReq){.cmd = 62, .data = (const uint8_t *)&extension,
                   .data_size = sizeof extension};
    memset(&resp, 0, sizeof resp);
    self->handler(self, &req, &resp);
    assert(resp.data_size == 0);
    assert(atomic_load_explicit(&idle_time_detection_extension,
                                memory_order_relaxed) == 2);

    req = (IpcReq){.cmd = 3};
    memset(&resp, 0, sizeof resp);
    application_proxy(&proxy, &req, &resp);
    assert(resp.nobjects == 1 && !strcmp(resp.objects[0]->name, "IAudioController"));
    Service *audio = resp.objects[0];
    extension = 1;
    req = (IpcReq){.cmd = 62, .data = (const uint8_t *)&extension,
                   .data_size = sizeof extension};
    memset(&resp, 0, sizeof resp);
    audio->handler(audio, &req, &resp);
    assert(atomic_load_explicit(&idle_time_detection_extension,
                                memory_order_relaxed) == 2);

    puts("PASS SetIdleTimeDetectionExtension and SetGamePlayRecordingState validation");
    return 0;
}
