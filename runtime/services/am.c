// Applet manager (appletOE), apm, and lm.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../ipc.h"
#include "../landfall_probe.h"
#include "../language.h"
#include "vi.h"

#define AM_NO_MESSAGE MAKE_RESULT(128, 3)
#define AM_NO_DATA MAKE_RESULT(128, 2)
#define VI_OPERATION_FAILED MAKE_RESULT(114, 1)  // Eden vi_results.h
#define APPLET_RESOURCE_USER_ID 0x1234ULL

static uint32_t msg_event_r, msg_event_w;
static KEvent *msg_event;
static uint32_t msg_queue[16];
static int msg_count;

static bool preselected_popped;
static _Atomic uint32_t idle_time_detection_extension;
static _Atomic uint32_t game_play_recording_state;
RT_ON_RESET(am_reset) {  // (reboot: the message queue starts over with FocusStateChanged)
    msg_event = NULL;
    msg_event_r = msg_event_w = 0;
    msg_count = 0;
    preselected_popped = false;
    atomic_store_explicit(&idle_time_detection_extension, 0, memory_order_relaxed);
    atomic_store_explicit(&game_play_recording_state, 0, memory_order_relaxed);
}

static void am_init_once(void) {
    if (msg_event) return;
    msg_event = kernel_create_event_pair(&msg_event_w, &msg_event_r);
    msg_queue[msg_count++] = 15;  // FocusStateChanged
    klock();
    kernel_signal(msg_event);
    kunlock();
}

static uint32_t new_event(void) {
    uint32_t w, r;
    kernel_create_event_pair(&w, &r);
    return r;
}

// An event that is already signaled: the state it reports has been reached.
static uint32_t new_signaled_event(void) {
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    klock();
    kernel_signal(ev);
    kunlock();
    return r;
}

// Logged the first time each: BOTW asks ICommonStateGetter 50 every frame (formatting and writing the line was ~1% of
// the main thread).
static void unhandled(const char *iface, uint32_t cmd) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    static struct { const char *iface; uint32_t cmd; } seen[64];
    static int n;
    pthread_mutex_lock(&m);
    for (int i = 0; i < n; i++)
        if (seen[i].cmd == cmd && !strcmp(seen[i].iface, iface)) { pthread_mutex_unlock(&m); return; }
    if (n < 64) seen[n++] = (__typeof__(seen[0])){iface, cmd};
    pthread_mutex_unlock(&m);
    LOG("[am] %s cmd %u (unhandled, ok; logged once)\n", iface, cmd);
}
#define UNHANDLED(iface) unhandled(iface, req->cmd)

static bool am_handheld(void) {
    const char *mode = getenv("SAVAGEWIND_OPERATION_MODE");
    return mode && !strcmp(mode, "handheld");
}

static void common_state_getter(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: resp->copy_handles[resp->ncopy++] = msg_event_r; break;  // GetEventHandle
    case 1:  // ReceiveMessage
        klock();
        if (msg_count) {
            OUT(uint32_t, 0) = msg_queue[0];
            memmove(msg_queue, msg_queue + 1, --msg_count * sizeof(uint32_t));
            if (!msg_count) msg_event->signaled = false;
            resp_size(resp, 4);
        } else {
            resp->result = AM_NO_MESSAGE;
        }
        kunlock();
        break;
    case 5: OUT(uint8_t, 0) = !am_handheld(); resp_size(resp, 1); break;   // GetOperationMode
    case 6: OUT(uint32_t, 0) = !am_handheld(); resp_size(resp, 4); break;  // GetPerformanceMode
    case 8: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;   // GetBootMode
    case 9: OUT(uint8_t, 0) = 1; resp_size(resp, 1); break;   // GetCurrentFocusState: in focus
    case 13: case 61: resp->copy_handles[resp->ncopy++] = new_event(); break;
    case 50: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // IsVrModeEnabled
    case 54:  // EndVrModeEx. The applet already uses the non-VR display path.
        if (req->data_size && landfall_graphics_active())
            landfall_stop("invalid EndVrModeEx request");
        break;
    case 60: {  // GetDefaultDisplayResolution
        bool handheld = am_handheld();
        const char *width = getenv("SAVAGEWIND_DISPLAY_W");
        int w = handheld ? 1280 : (width ? atoi(width) : 1920);
        int h = handheld ? 720 : 1080;
        LOG("[am] GetDefaultDisplayResolution -> %dx%d\n", w, h);
        OUT(int32_t, 0) = w; OUT(int32_t, 4) = h; resp_size(resp, 8); break;
    }
    case 66: {  // SetCpuBoostMode (libnx appletSetCpuBoostMode)
        uint32_t mode;
        if (req->data_size == sizeof mode) {
            memcpy(&mode, req->data, sizeof mode);
            if (mode <= 1) {
                // The host governor owns clocks. FastLoad is advisory on this backend.
                LOG("[am] SetCpuBoostMode mode=%u (host clock policy retained)\n", mode);
                break;
            }
        }
        if (landfall_graphics_active()) landfall_stop("invalid applet CPU boost mode");
        UNHANDLED("ICommonStateGetter");
        break;
    }
    default: UNHANDLED("ICommonStateGetter");
    }
}

static void self_controller(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 0: LOG("[am] application requested exit\n"); exit(0);
    case 9: resp->copy_handles[resp->ncopy++] = new_event(); break;
    case 40: OUT(uint64_t, 0) = 1; resp_size(resp, 8); break;  // CreateManagedDisplayLayer
    case 62: {  // SetIdleTimeDetectionExtension (Eden self_controller.cpp)
        uint32_t extension = UINT32_MAX;
        bool valid = req->data_size == sizeof extension && req->data &&
                     !req->nx && !req->na && !req->nb && !req->nc &&
                     !req->ncopy && !req->nmove && !req->ndomain_in;
        if (valid) memcpy(&extension, req->data, sizeof extension);
        if (!valid || extension > 2) {
            if (landfall_graphics_active())
                landfall_stop("invalid idle time detection extension");
            UNHANDLED("ISelfController");
            break;
        }
        atomic_store_explicit(&idle_time_detection_extension, extension, memory_order_relaxed);
        LOG("[am] SetIdleTimeDetectionExtension=%u (no idle policy)\n", extension);
        break;
    }
    case 44: {  // CreateManagedDisplaySeparableLayer
        // Eden display_layer_manager.cpp creates one managed layer in the
        // Default display and returns 0 for the unsupported recording layer.
        uint64_t layer_id = 0;
        if (!vi_create_managed_layer(APPLET_RESOURCE_USER_ID, 0, &layer_id)) {
            resp->result = VI_OPERATION_FAILED;
            break;
        }
        OUT(uint64_t, 0) = layer_id;
        OUT(uint64_t, 8) = 0;
        resp_size(resp, 16);
        break;
    }
    case 69: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;
    default: UNHANDLED("ISelfController");
    }
}

static void window_controller(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1: OUT(uint64_t, 0) = APPLET_RESOURCE_USER_ID; resp_size(resp, 8); break;  // GetAppletResourceUserId
    default: UNHANDLED("IWindowController");
    }
}

static void generic_ok(Service *s, IpcReq *req, IpcResp *resp) {
    LOG("[am] %s cmd %u (ok)\n", s->name, req->cmd);
    resp_size(resp, 0x10);
}

// ------------------------------------------------------------------ IStorage / IStorageAccessor
typedef struct { uint8_t *data; uint64_t size; } AmStorage;

static void storage_accessor(Service *s, IpcReq *req, IpcResp *resp) {
    AmStorage *st = s->state;
    switch (req->cmd) {
    case 0: OUT(int64_t, 0) = (int64_t)st->size; resp_size(resp, 8); break;  // GetSize
    case 10: {  // Write(offset, A)
        int64_t off = IN(int64_t, 0);
        IpcBuf *a = in_buf(req, 0);
        uint64_t n = a->size;
        if ((uint64_t)off + n > st->size) n = st->size - (uint64_t)off;
        memcpy(st->data + off, (void *)(uintptr_t)a->addr, n);
        break;
    }
    case 11: {  // Read(offset, B)
        int64_t off = IN(int64_t, 0);
        IpcBuf *b = out_buf(req, 0);
        uint64_t n = b->size;
        if ((uint64_t)off + n > st->size) n = st->size - (uint64_t)off;
        memcpy((void *)(uintptr_t)b->addr, st->data + off, n);
        break;
    }
    default: LOG("[am] IStorageAccessor cmd %u (ok)\n", req->cmd);
    }
}

static void am_storage(Service *s, IpcReq *req, IpcResp *resp) {
    if (req->cmd == 0) ipc_return_object(resp, service_new("IStorageAccessor", storage_accessor, s->state));
    else LOG("[am] IStorage cmd %u (ok)\n", req->cmd);
}

static Service *new_am_storage(const void *data, uint64_t size) {
    AmStorage *st = calloc(1, sizeof *st);
    st->data = calloc(1, size);
    st->size = size;
    if (data) memcpy(st->data, data, size);
    return service_new("IStorage", am_storage, st);
}

extern const uint8_t g_user_id[16];

static void application_functions(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    switch (req->cmd) {
    case 1:  // PopLaunchParameter(kind)
        if (IN(uint32_t, 0) == 2 && !preselected_popped) {  // PreselectedUser
            uint8_t p[0x88] = {0};
            *(uint32_t *)p = 0xC79497CA;
            *(uint32_t *)(p + 4) = 1;
            memcpy(p + 8, g_user_id, 16);
            preselected_popped = true;
            ipc_return_object(resp, new_am_storage(p, sizeof p));
        } else {
            resp->result = AM_NO_DATA;
        }
        break;
    case 20: OUT(uint64_t, 0) = 0; resp_size(resp, 8); break;  // EnsureSaveData
    case 21: {  // GetDesiredLanguage: the text language (runtime/language.c)
        const char *code = language_text_code();
        memset(resp->data, 0, 8);
        memcpy(resp->data, code, strlen(code) < 8 ? strlen(code) : 8);
        resp_size(resp, 8);
        LOG("[am] GetDesiredLanguage -> %s\n", code);
        break;
    }
    case 23: memcpy(resp->data, "1.0.0", 6); resp_size(resp, 0x10); break;
    case 40: OUT(uint8_t, 0) = 0; resp_size(resp, 1); break;  // NotifyRunning
    case 130: case 140: resp->copy_handles[resp->ncopy++] = new_event(); break;
    // GetHealthWarningDisappearedSystemEvent: BOTW 1.8.2 waits on it before its first frame; there is no
    // health warning screen here, so it is gone from the start
    case 210: resp->copy_handles[resp->ncopy++] = new_signaled_event(); break;
    case 67: {  // SetGamePlayRecordingState
        uint32_t state = UINT32_MAX;
        bool valid = req->data_size == sizeof state && req->data &&
                     !req->nx && !req->na && !req->nb && !req->nc &&
                     !req->ncopy && !req->nmove && !req->ndomain_in;
        if (valid) memcpy(&state, req->data, sizeof state);
        if (valid && state <= 1) {
            atomic_store_explicit(&game_play_recording_state, state, memory_order_relaxed);
            LOG("[landfall] SetGamePlayRecordingState=%u (no capture backend)\n", state);
            break;
        }
        if (landfall_graphics_active())
            landfall_stop("invalid gameplay recording state");
        UNHANDLED("IApplicationFunctions");
        break;
    }
    default: UNHANDLED("IApplicationFunctions");
    }
}

static void application_proxy(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    static const struct { int cmd; const char *name; ServiceHandler h; } subs[] = {
        {0, "ICommonStateGetter", common_state_getter},
        {1, "ISelfController", self_controller},
        {2, "IWindowController", window_controller},
        {3, "IAudioController", generic_ok},
        {4, "IDisplayController", generic_ok},
        {10, "IProcessWindingController", generic_ok},
        {11, "ILibraryAppletCreator", generic_ok},
        {20, "IApplicationFunctions", application_functions},
        {1000, "IDebugFunctions", generic_ok},
    };
    for (unsigned i = 0; i < sizeof subs / sizeof *subs; i++) {
        if (subs[i].cmd == (int)req->cmd) {
            ipc_return_object(resp, service_new(subs[i].name, subs[i].h, NULL));
            return;
        }
    }
    UNHANDLED("IApplicationProxy");
}

SERVICE("appletOE", applet_oe) {
    (void)s;
    am_init_once();
    if (req->cmd == 0) ipc_return_object(resp, service_new("IApplicationProxy", application_proxy, NULL));
    else UNHANDLED("appletOE");
}

// ------------------------------------------------------------------ apm
static void apm_session(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s;
    if (req->cmd == 0) {  // SetPerformanceConfiguration
        uint32_t mode = 0, configuration = 0;
        bool observed = req->data_size == 8;
        if (observed) {
            memcpy(&mode, req->data, sizeof mode);
            memcpy(&configuration, req->data + 4, sizeof configuration);
            observed = mode == 0 && configuration == 0x92220008u;
        }
        if (!observed) {
            if (landfall_graphics_active()) {
                LOG("[landfall] refused apm:ISession configuration mode=%u config=%x size=%u\n",
                    mode, configuration, req->data_size);
                landfall_stop("refused apm:ISession configuration");
            }
            UNHANDLED("apm:ISession");
        }
        return;  // observed stock configuration; no clock change
    }
    if (landfall_graphics_active()) {
        LOG("[landfall] refused apm:ISession command %u\n", req->cmd);
        landfall_stop("refused apm:ISession command");
    }
    if (req->cmd == 1) { OUT(uint32_t, 0) = 0x92220008; resp_size(resp, 4); }  // GetPerformanceConfiguration
}

SERVICE("apm", apm) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("apm:ISession", apm_session, NULL));
    else if (landfall_graphics_active()) {
        LOG("[landfall] refused apm command %u\n", req->cmd);
        landfall_stop("refused apm command");
    }
    else if (req->cmd == 1) { OUT(uint32_t, 0) = 1; resp_size(resp, 4); }
}

// ------------------------------------------------------------------ lm (guest log output)
static void lm_logger(Service *s, IpcReq *req, IpcResp *resp) {
    (void)s; (void)resp;
    if (landfall_graphics_active() && req->cmd != 0) {
        LOG("[landfall] refused lm:ILogger command %u\n", req->cmd);
        landfall_stop("refused lm:ILogger command");
    }
    if (req->cmd != 0) return;
    IpcBuf *b = in_buf(req, 0);
    if (!b || !b->size) return;
    // Log packets are TLV chunks after a 0x18-byte header; print the string chunks.
    const uint8_t *p = (const uint8_t *)(uintptr_t)b->addr, *end = p + b->size;
    p += 0x18;
    char line[1024];
    int n = 0;
    while (p + 2 <= end) {
        uint8_t key = p[0], len = p[1];
        p += 2;
        if (p + len > end) break;
        if (key == 2 || key == 4 || key == 5 || key == 6 || key == 7) {  // message, file, function, module, thread
            n += snprintf(line + n, sizeof line - n, "%s%.*s", n ? " | " : "", len, (const char *)p);
            if (n >= (int)sizeof line) break;
        }
        p += len;
    }
    if (n) LOG("[lm] %s\n", line);
}

SERVICE("lm", lm) {
    (void)s;
    if (req->cmd == 0) ipc_return_object(resp, service_new("lm:ILogger", lm_logger, NULL));
    else if (landfall_graphics_active()) {
        LOG("[landfall] refused lm command %u\n", req->cmd);
        landfall_stop("refused lm command");
    }
}
