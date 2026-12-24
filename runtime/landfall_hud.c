// See landfall_hud.h.
#if defined(SW_LANDFALL_BUILD) && defined(SW_LANDFALL_CLIENT)
#include "landfall_hud.h"
#include "landfall_probe.h"
#include "settings.h"
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define RGBA(r, g, b, a) ((uint32_t)(r) | (uint32_t)(g) << 8 | (uint32_t)(b) << 16 | (uint32_t)(a) << 24)
enum { PAD = 10, MARGIN = 16 };

// 5x7 letters, a byte per column, lowest bit on top.
static const struct { char c; uint8_t column[5]; } glyphs[] = {
    {'%', {0x23, 0x13, 0x08, 0x64, 0x62}}, {'.', {0x00, 0x60, 0x60, 0x00, 0x00}}, {'/', {0x20, 0x10, 0x08, 0x04, 0x02}},
    {'-', {0x08, 0x08, 0x08, 0x08, 0x08}}, {'0', {0x3E, 0x51, 0x49, 0x45, 0x3E}}, {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}},
    {'2', {0x42, 0x61, 0x51, 0x49, 0x46}}, {'3', {0x21, 0x41, 0x45, 0x4B, 0x31}}, {'4', {0x18, 0x14, 0x12, 0x7F, 0x10}},
    {'5', {0x27, 0x45, 0x45, 0x45, 0x39}}, {'6', {0x3C, 0x4A, 0x49, 0x49, 0x30}}, {'7', {0x01, 0x71, 0x09, 0x05, 0x03}},
    {'8', {0x36, 0x49, 0x49, 0x49, 0x36}}, {'9', {0x06, 0x49, 0x49, 0x29, 0x1E}}, {'A', {0x7E, 0x11, 0x11, 0x11, 0x7E}},
    {'B', {0x7F, 0x49, 0x49, 0x49, 0x36}}, {'C', {0x3E, 0x41, 0x41, 0x41, 0x22}}, {'E', {0x7F, 0x49, 0x49, 0x49, 0x41}},
    {'F', {0x7F, 0x09, 0x09, 0x09, 0x01}}, {'G', {0x3E, 0x41, 0x49, 0x49, 0x7A}}, {'H', {0x7F, 0x08, 0x08, 0x08, 0x7F}},
    {'M', {0x7F, 0x02, 0x0C, 0x02, 0x7F}}, {'P', {0x7F, 0x09, 0x09, 0x09, 0x06}}, {'R', {0x7F, 0x09, 0x19, 0x29, 0x46}},
    {'S', {0x46, 0x49, 0x49, 0x49, 0x31}}, {'U', {0x3F, 0x40, 0x40, 0x40, 0x3F}}, {'X', {0x63, 0x14, 0x08, 0x14, 0x63}},
    {'Z', {0x61, 0x51, 0x49, 0x45, 0x43}},
};

struct canvas {
    uint32_t *rgba;
    unsigned width, height;
};

static void fill(const struct canvas *c, unsigned x, unsigned y, unsigned w, unsigned h, uint32_t color) {
    for (unsigned j = y; j < y + h && j < c->height; j++)
        for (unsigned i = x; i < x + w && i < c->width; i++) c->rgba[j * c->width + i] = color;
}

// Returns the x after the text.
__attribute__((format(printf, 6, 7)))
static unsigned text(const struct canvas *c, unsigned x, unsigned y, unsigned scale, uint32_t color, const char *format, ...) {
    char line[64];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof line, format, args);
    va_end(args);
    for (const char *p = line; *p; p++, x += 6 * scale)
        for (size_t g = 0; g < sizeof glyphs / sizeof *glyphs; g++) {
            if (glyphs[g].c != *p) continue;
            for (unsigned i = 0; i < 35; i++)
                if (glyphs[g].column[i / 7] >> i % 7 & 1) fill(c, x + i / 7 * scale, y + i % 7 * scale, scale, scale, color);
            break;
        }
    return x;
}

static float limit(float v, float most) { return v > 0 ? v < most ? v : most : 0; }  // also for a NaN

void landfall_hud_draw(const PerfStats *s, int mode, uint32_t *rgba, unsigned *width, unsigned *height) {
    const uint32_t white = RGBA(242, 242, 242, 255), gray = RGBA(158, 163, 148, 255), green = RGBA(140, 212, 79, 255),
                   blue = RGBA(70, 165, 225, 255), pink = RGBA(224, 135, 200, 255);
    struct canvas c = {rgba, mode == PERF_FULL ? 380 : 262, mode == PERF_FULL ? 176 : 41};
    fill(&c, 0, 0, c.width, c.height, RGBA(15, 23, 20, 170));
    *width = c.width;
    *height = c.height;
    float fps = limit(s->fps, 999), average = limit(s->frame_ms_avg, 999), most = limit(s->frame_ms_max, 9999);
    if (mode != PERF_FULL) {
        text(&c, PAD, PAD, 3, white, "%2.0f FPS %4.1f", (double)fps, (double)average);
        text(&c, 218, PAD + 7, 2, gray, "MS");
        return;
    }
    unsigned y = PAD, step = 20;
    text(&c, PAD, y, 2, green, "GPU");
    // A value the machine does not give is negative.
    if (s->gpu_pct >= 0) text(&c, 58, y, 2, white, "%3.0f%%", (double)limit(s->gpu_pct, 100));
    if (s->gpu_temp_c >= 0) text(&c, 124, y, 2, white, "%3.0f C", (double)limit(s->gpu_temp_c, 999));
    if (s->gpu_clock_mhz >= 0) text(&c, 214, y, 2, gray, "%4.0f MHZ", (double)limit(s->gpu_clock_mhz, 9999));
    text(&c, PAD, y += step, 2, blue, "CPU");
    text(&c, 58, y, 2, white, "%3.0f%%", (double)limit(s->cpu_total_pct, 100));
    if (s->cpu_temp_c >= 0) text(&c, 124, y, 2, white, "%3.0f C", (double)limit(s->cpu_temp_c, 999));
    text(&c, 214, y, 2, gray, "GAME %3.0f%%", (double)limit(s->cpu_game_pct, 100));
    text(&c, PAD, y += step, 2, pink, "RAM");
    text(&c, 58, y, 2, white, "%4.1f/%.1f GB", (double)limit(s->ram_used_mb / 1024, 99), (double)limit(s->ram_total_mb / 1024, 99));
    text(&c, 214, y, 2, gray, "GAME %4.1f GB", (double)limit(s->ram_game_mb / 1024, 99));
    text(&c, PAD, y += step, 2, white, "FPS");
    text(&c, 58, y, 2, white, "%4.1f", (double)fps);
    text(&c, 124, y, 2, white, "%4.1f MS", (double)average);
    text(&c, 226, y, 2, gray, "MAX %5.1f", (double)most);
    // Frame times, oldest first. Full height is 100 ms, the lines are at 33 and 67.
    unsigned top = y + step + 4, tall = 66;
    fill(&c, PAD, top, 3 * PERF_HISTORY, tall, RGBA(33, 48, 41, 190));
    fill(&c, PAD, top + tall / 3, 3 * PERF_HISTORY, 1, RGBA(90, 100, 90, 255));
    fill(&c, PAD, top + 2 * tall / 3, 3 * PERF_HISTORY, 1, RGBA(90, 100, 90, 255));
    for (unsigned i = 0; i < PERF_HISTORY; i++) {
        float ms = limit(s->frame_ms[i], 100);
        unsigned h = (unsigned)(ms * (float)tall / 100);
        fill(&c, PAD + 3 * i, top + tall - h, 2, h, ms > 42 ? RGBA(235, 120, 60, 255) : gray);
    }
}

static void *drawer(void *arg) {
    (void)arg;
    static uint32_t picture[HUD_WIDTH * HUD_HEIGHT];
    bool shown = false;
    for (;;) {
        int mode = g_settings.perf_overlay;
        if (mode != PERF_OFF) {
            PerfStats s;
            unsigned width, height;
            perfmon_snapshot(&s);
            landfall_hud_draw(&s, mode, picture, &width, &height);
            shown |= landfall_probe_hud(picture, width, height, 1280 - MARGIN - width, MARGIN);
        } else if (shown) {
            shown = !landfall_probe_hud(NULL, 0, 0, 0, 0);
        }
        nanosleep(&(struct timespec){.tv_nsec = 500000000}, NULL);
    }
    return NULL;
}

void landfall_hud_frame(void) {
    static bool started;  // only the presenting thread comes here
    perfmon_frame();
    if (started || g_settings.perf_overlay == PERF_OFF) return;
    started = true;
    pthread_t thread;
    if (!pthread_create(&thread, NULL, drawer, NULL)) pthread_detach(thread);
}
#endif
