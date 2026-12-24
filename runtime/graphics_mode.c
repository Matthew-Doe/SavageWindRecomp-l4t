#include "graphics_mode.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "rt.h"

static _Atomic int g_mode = SW_GRAPHICS_UNRESOLVED;
static _Atomic uint64_t g_renderer_starts, g_vulkan_resources, g_shader_translations;
static _Atomic uint64_t g_pipeline_creations, g_cache_writes;

static void set_why(char *why, size_t size, const char *text) {
    if (why && size) snprintf(why, size, "%s", text);
}

int sw_graphics_resolve(const char *value, unsigned supported, enum sw_graphics_mode *out,
                        char *why, size_t why_size) {
    if (!out) return 0;
    if (why && why_size) why[0] = '\0';
    if (!value || !*value || !strcmp(value, "vulkan")) {
        if (!(supported & SW_GRAPHICS_SUPPORT_VULKAN)) {
            set_why(why, why_size, "Vulkan backend is not available in this build");
            return 0;
        }
        *out = SW_GRAPHICS_VULKAN;
        return 1;
    }
    if (!strcmp(value, "landfall")) {
        if (!(supported & SW_GRAPHICS_SUPPORT_LANDFALL)) {
            set_why(why, why_size,
                    "landfall backend is not available in this build; rebuild with LANDFALL_DIR set");
            return 0;
        }
        *out = SW_GRAPHICS_LANDFALL;
        return 1;
    }
    if (why && why_size)
        snprintf(why, why_size, "invalid SAVAGEWIND_GRAPHICS='%s' (expected 'vulkan' or 'landfall')",
                 value);
    return 0;
}

int sw_graphics_commit(enum sw_graphics_mode mode, char *why, size_t why_size) {
    if (mode != SW_GRAPHICS_VULKAN && mode != SW_GRAPHICS_LANDFALL) {
        set_why(why, why_size, "invalid graphics backend selection");
        return 0;
    }
    int expected = SW_GRAPHICS_UNRESOLVED;
    if (!atomic_compare_exchange_strong_explicit(&g_mode, &expected, (int)mode,
                                                 memory_order_relaxed, memory_order_relaxed)) {
        if (why && why_size)
            snprintf(why, why_size, "graphics backend already selected as %s",
                     sw_graphics_mode_name((enum sw_graphics_mode)expected));
        return 0;
    }
    if (why && why_size) why[0] = '\0';
    return 1;
}

enum sw_graphics_mode sw_graphics_mode(void) {
    return (enum sw_graphics_mode)atomic_load_explicit(&g_mode, memory_order_relaxed);
}

bool sw_graphics_is_landfall(void) {
    return sw_graphics_mode() == SW_GRAPHICS_LANDFALL;
}

const char *sw_graphics_mode_name(enum sw_graphics_mode mode) {
    switch (mode) {
    case SW_GRAPHICS_VULKAN: return "vulkan";
    case SW_GRAPHICS_LANDFALL: return "landfall";
    default: return "unresolved";
    }
}

void sw_graphics_count_renderer_start(void) {
    atomic_fetch_add_explicit(&g_renderer_starts, 1, memory_order_relaxed);
}

void sw_graphics_count_vulkan_resource(void) {
    atomic_fetch_add_explicit(&g_vulkan_resources, 1, memory_order_relaxed);
}

void sw_graphics_count_shader_translation(void) {
    atomic_fetch_add_explicit(&g_shader_translations, 1, memory_order_relaxed);
}

void sw_graphics_count_pipelines(uint32_t count) {
    if (count) atomic_fetch_add_explicit(&g_pipeline_creations, count, memory_order_relaxed);
}

void sw_graphics_count_cache_write(void) {
    atomic_fetch_add_explicit(&g_cache_writes, 1, memory_order_relaxed);
}

void sw_graphics_counts(struct sw_graphics_counts *out) {
    if (!out) return;
    *out = (struct sw_graphics_counts){
        .renderer_starts = atomic_load_explicit(&g_renderer_starts, memory_order_relaxed),
        .vulkan_resources = atomic_load_explicit(&g_vulkan_resources, memory_order_relaxed),
        .shader_translations = atomic_load_explicit(&g_shader_translations, memory_order_relaxed),
        .pipeline_creations = atomic_load_explicit(&g_pipeline_creations, memory_order_relaxed),
        .cache_writes = atomic_load_explicit(&g_cache_writes, memory_order_relaxed),
    };
}

void sw_graphics_report(const char *stage) {
    struct sw_graphics_counts c;
    sw_graphics_counts(&c);
    LOG("[graphics] stage=%s backend=%s renderer_starts=%llu vulkan_resources=%llu "
        "shader_translations=%llu pipeline_creations=%llu cache_writes=%llu\n",
        stage ? stage : "?", sw_graphics_mode_name(sw_graphics_mode()),
        (unsigned long long)c.renderer_starts, (unsigned long long)c.vulkan_resources,
        (unsigned long long)c.shader_translations, (unsigned long long)c.pipeline_creations,
        (unsigned long long)c.cache_writes);
}
