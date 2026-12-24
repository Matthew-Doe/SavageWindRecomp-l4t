// The overlay's picture: stays inside its bounds whatever the numbers are. With an argument, writes it as PAM images.
#undef NDEBUG
#include "../runtime/landfall_hud.c"
#include <assert.h>
#include <math.h>

Settings g_settings;
void perfmon_frame(void) {}
void perfmon_snapshot(PerfStats *out) { memset(out, 0, sizeof *out); }
bool landfall_probe_hud(const uint32_t *rgba, unsigned width, unsigned height, unsigned x, unsigned y) {
    (void)rgba, (void)width, (void)height, (void)x, (void)y;
    return true;
}

static uint32_t guarded[HUD_WIDTH * HUD_HEIGHT + 64];
static void draw(const PerfStats *s, int mode, const char *path) {
    unsigned width, height;
    for (unsigned i = 0; i < sizeof guarded / 4; i++) guarded[i] = 0x12345678;
    landfall_hud_draw(s, mode, guarded, &width, &height);
    assert(width && height && width <= HUD_WIDTH && height <= HUD_HEIGHT);
    for (unsigned i = 0; i < width * height; i++) assert(guarded[i] != 0x12345678);
    for (unsigned i = width * height; i < sizeof guarded / 4; i++) assert(guarded[i] == 0x12345678);
    FILE *f = path ? fopen(path, "wb") : NULL;
    if (!f) return;
    fprintf(f, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", width, height);
    fwrite(guarded, 4, width * height, f);
    fclose(f);
}

int main(int argc, char **argv) {
    PerfStats s = {.fps = 29.9f, .frame_ms_avg = 33.4f, .frame_ms_max = 47.1f, .cpu_total_pct = 63, .cpu_game_pct = 58,
                   .cpu_temp_c = 58.5f, .ram_used_mb = 3170, .ram_total_mb = 3950, .ram_game_mb = 2540, .gpu_pct = 72,
                   .gpu_temp_c = 57, .gpu_clock_mhz = 845, .gpu_power_w = -1, .vram_used_mb = -1, .vram_total_mb = -1};
    for (int i = 0; i < PERF_HISTORY; i++) s.frame_ms[i] = i % 17 ? 33.3f : 50;
    draw(&s, PERF_FPS, argc > 1 ? argv[1] : NULL);
    draw(&s, PERF_FULL, argc > 2 ? argv[2] : NULL);
    const float odd[] = {-1, 0, 1e30f, NAN, INFINITY, -INFINITY};
    for (unsigned i = 0; i < sizeof odd / sizeof *odd; i++) {
        float v = odd[i];
        s = (PerfStats){.fps = v, .frame_ms_avg = v, .frame_ms_max = v, .cpu_total_pct = v, .cpu_game_pct = v, .cpu_temp_c = v,
                        .ram_used_mb = v, .ram_total_mb = v, .ram_game_mb = v, .gpu_pct = v, .gpu_temp_c = v, .gpu_clock_mhz = v};
        for (int k = 0; k < PERF_HISTORY; k++) s.frame_ms[k] = v;
        draw(&s, PERF_FPS, NULL);
        draw(&s, PERF_FULL, NULL);
    }
    puts("PASS overlay picture");
    return 0;
}
