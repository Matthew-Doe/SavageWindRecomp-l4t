// Single-boot diagnostics for SDK graphics startup.
#pragma once
#include <stdlib.h>
#include <string.h>

#include "graphics_mode.h"
#include "rt.h"

#ifdef __cplusplus
extern "C" {
#endif

extern bool landfall_probe, landfall_device_probe;
static inline bool landfall_graphics_active(void) {
    return landfall_probe || landfall_device_probe || sw_graphics_is_landfall();
}
static inline bool landfall_direct_enabled(void) {
#ifdef SW_LANDFALL_CLIENT
    const char *mode = getenv("LANDFALL_PRESENT");
    return mode && !strcmp(mode, "direct");
#else
    return false;
#endif
}
// The lines written for every frame, 80 MB an hour. LANDFALL_LOG_FRAMES=0 leaves them out, for players.
static inline bool landfall_log_frames(void) {
    static int on = -1;
    if (on < 0) {
        const char *flag = getenv("LANDFALL_LOG_FRAMES");
        on = !flag || strcmp(flag, "0");
    }
    return on;
}
static inline bool landfall_load_profile_enabled(void) {
    const char *flag = getenv("SAVAGEWIND_LANDFALL_LOAD_PROFILE");
    return flag && !strcmp(flag, "1");
}
enum LandfallCall { LF_REPLACEMENT, LF_VULKAN, LF_TRANSLATION };
void landfall_forbidden_call(enum LandfallCall kind, const char *name);
void landfall_request_stop(const char *reason);
void landfall_request_shutdown(void);
bool landfall_stop_requested(void);
int landfall_exit_status(void);
void landfall_shutdown(void);
void landfall_stop(const char *reason) __attribute__((noreturn));
void landfall_graphics(Cpu *c, const char *name, bool initialize);
void landfall_svc(Cpu *c, uint32_t imm, uint64_t pc);
struct Service;
struct Service *landfall_open_nvdrv(const unsigned char *name, size_t length);
void landfall_memory_startup(void);
GuestFn landfall_observe(uint64_t pc, GuestFn fn);

#define LANDFALL_DISPLAY_WIDTH 1280u
#define LANDFALL_DISPLAY_HEIGHT 720u
#define LANDFALL_DISPLAY_PIXELS (LANDFALL_DISPLAY_WIDTH * LANDFALL_DISPLAY_HEIGHT)
struct LandfallDisplayLayout {
    uint32_t width, height, format, pitch, kind, block_height_log2;
};
struct LandfallDisplayParams {
    int32_t crop[4];
    uint32_t scaling_mode, transform, sticky_transform, swap_interval;
};

bool landfall_probe_display_fences_complete(const uint32_t (*fences)[2], unsigned count);
int landfall_probe_nvmap_backed_range(uint32_t handle, uint32_t offset,
                                      uint32_t size, uint32_t *out_size);
int landfall_probe_present_blocklinear(uint32_t handle, uint32_t offset, uint32_t size,
                                       const struct LandfallDisplayLayout *layout,
                                       const struct LandfallDisplayParams *params,
                                       const uint32_t (*fences)[2], unsigned fence_count,
                                       uint32_t queue_index, uint64_t *out_present,
                                       int *out_release);
#ifdef SW_LANDFALL_CLIENT
// Direct mode queues the flip and sets out_release. VI serializes direct flips, nonblocking release checks and close.
int landfall_probe_direct_poll(int release_fd);
int landfall_probe_direct_close(void);
// Any thread. Lay a picture over the game in direct mode, or hide it with NULL. False when it could not.
bool landfall_probe_hud(const uint32_t *rgba, unsigned width, unsigned height, unsigned x, unsigned y);
#endif
void landfall_probe_present_pump(void);
void landfall_probe_present_shutdown(void);

#ifdef __cplusplus
}
#endif
