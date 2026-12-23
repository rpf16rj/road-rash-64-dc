#pragma once
#include <stdint.h>

typedef struct { const char* name; uint32_t flag; } dc_menu_item;

/* Shows the start menu. Returns 1 for "start with everything unlocked", 0 for "start normally";
 * *out_flags receives the flags of the cheats switched on. Call before pvr_init(). */
int dc_menu_run(const char* title, const dc_menu_item* items, int n_items, uint32_t* out_flags);
