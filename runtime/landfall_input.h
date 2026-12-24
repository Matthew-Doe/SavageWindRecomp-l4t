#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef SW_LANDFALL_BUILD
void landfall_input_tick(uint64_t now);
size_t landfall_input_read(uint32_t id, void *output, size_t count);
uint32_t landfall_input_style(uint32_t id);
#endif
