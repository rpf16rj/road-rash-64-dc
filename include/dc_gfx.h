#ifndef __DC_GFX_H__
#define __DC_GFX_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void dc_gfx_init(void);
void dc_gfx_set_vi_width(uint32_t width);
void dc_gfx_process_dl(uint8_t* rdram, uint32_t dl_addr);
/* [0..2] wait, walk, flush us; [3..5] tris in/out/behind-camera; [6] new textures;
 * [7] hashed KiB; [8] verts; [9] CPU-clipped tris; [10..15] walk us by class
 * (other, vtx, tri, load, mtx, rect); [16] skipped redundant loads; [17] triangles joined into strips;
 * [18] batch state rebuilds, [19] us in them, [20] us of that resolving textures;
 * [21] textures found by load source (no TMEM), [22] TMEM loads actually executed;
 * [23] ns per sampled triangle, [24] ns per sampled emission, [25] ns timer overhead;
 * [26] snapshot KiB, [27] snapshot hits, [28] misses, [29] arena/table full. Resets the counters. */
/* [30] front-side flips, [31] frames without back culling, [32]/[33] w>0 / w<0 votes, [34] front is w<0 */
#define DC_GFX_STATS_N 35
void dc_gfx_take_stats(uint32_t out[DC_GFX_STATS_N]);
/* Copy what the display list will read (for drawing it asynchronously). */
void dc_gfx_snapshot(uint8_t* rdram, uint32_t dl_addr);

#ifdef __cplusplus
}
#endif

#endif
