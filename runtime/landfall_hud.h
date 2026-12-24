// The performance overlay in Landfall's direct mode. The menus' overlay is drawn with Vulkan, which direct mode never
// uses. This one draws a small picture on the CPU, and the display controller lays it over the game.
#pragma once
#include "perfmon.h"

enum { HUD_WIDTH = 480, HUD_HEIGHT = 240 };

// After each frame shown. Starts the drawing thread the first time the setting is on.
void landfall_hud_frame(void);
// Draw into rgba (tightly packed, RGBA bytes, at most HUD_WIDTH x HUD_HEIGHT). mode is PERF_FPS or PERF_FULL.
void landfall_hud_draw(const PerfStats *s, int mode, uint32_t *rgba, unsigned *width, unsigned *height);
