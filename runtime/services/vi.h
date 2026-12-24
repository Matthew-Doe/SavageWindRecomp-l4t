// Landfall-owned VI layer state.
#pragma once
#include <stdbool.h>
#include <stdint.h>

bool vi_create_managed_layer(uint64_t owner_aruid, uint64_t display_id, uint64_t *out_layer_id);
bool vi_open_layer(uint64_t layer_id, uint64_t owner_aruid, uint64_t display_id,
                   uint32_t *out_binder_id);
#ifdef SW_LANDFALL_CLIENT
void vi_direct_shutdown(bool leaving);
#endif
