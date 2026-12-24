// Process-wide graphics backend selection and renderer counters.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum sw_graphics_mode {
    SW_GRAPHICS_UNRESOLVED = 0,
    SW_GRAPHICS_VULKAN,
    SW_GRAPHICS_LANDFALL,
};

enum {
    SW_GRAPHICS_SUPPORT_VULKAN = 1u << 0,
    SW_GRAPHICS_SUPPORT_LANDFALL = 1u << 1,
};

#ifdef SW_LANDFALL_BUILD
#define SW_GRAPHICS_BUILD_SUPPORT (SW_GRAPHICS_SUPPORT_VULKAN | SW_GRAPHICS_SUPPORT_LANDFALL)
#else
#define SW_GRAPHICS_BUILD_SUPPORT SW_GRAPHICS_SUPPORT_VULKAN
#endif

struct sw_graphics_counts {
    uint64_t renderer_starts, vulkan_resources, shader_translations;
    uint64_t pipeline_creations, cache_writes;
};

int sw_graphics_resolve(const char *value, unsigned supported, enum sw_graphics_mode *out,
                        char *why, size_t why_size);
int sw_graphics_commit(enum sw_graphics_mode mode, char *why, size_t why_size);
enum sw_graphics_mode sw_graphics_mode(void);
bool sw_graphics_is_landfall(void);
const char *sw_graphics_mode_name(enum sw_graphics_mode mode);

void sw_graphics_count_renderer_start(void);
void sw_graphics_count_vulkan_resource(void);
void sw_graphics_count_shader_translation(void);
void sw_graphics_count_pipelines(uint32_t count);
void sw_graphics_count_cache_write(void);
void sw_graphics_counts(struct sw_graphics_counts *out);
void sw_graphics_report(const char *stage);

#ifdef __cplusplus
}
#endif
