#include <kos.h>
#include <dc/matrix.h>
#include <dc/fmath.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <stdint.h>

#include "recomp.h"
#include "dc_gfx.h"

/* DC_NO_PERF: build without any profiling timers (they compile to 0). */
#ifdef DC_NO_PERF
#undef timer_us_gettime64
#define timer_us_gettime64() 0ULL
#endif
#ifdef DC_NO_PERF
#undef timer_ns_gettime64
#define timer_ns_gettime64() 0ULL
#endif

#define DC_SCREEN_W 640.0f
#define DC_SCREEN_H 480.0f

/* F3DEX2 Opcodes */
#define G_NOOP            0x00
#define G_VTX             0x01
#define G_MODIFYVTX       0x02
#define G_CULLDL          0x03
#define G_BRANCH_Z        0x04
#define G_TRI1            0x05
#define G_TRI2            0x06
#define G_QUAD            0x07
#define G_TEXTURE         0xD7
#define G_POPMTX          0xD8
#define G_GEOMETRYMODE    0xD9
#define G_MTX             0xDA
#define G_MOVEWORD        0xDB
#define G_MOVEMEM         0xDC
#define G_DL              0xDE
#define G_ENDDL           0xDF
#define G_SPNOOP          0xE0
#define G_RDPHALF_1       0xE1
#define G_SETOTHERMODE_L  0xE2
#define G_SETOTHERMODE_H  0xE3
#define G_TEXRECT         0xE4
#define G_TEXRECTFLIP     0xE5
#define G_RDPLOADSYNC     0xE6
#define G_RDPPIPESYNC     0xE7
#define G_RDPTILESYNC     0xE8
#define G_RDPFULLSYNC     0xE9
#define G_SETSCISSOR      0xED
#define G_SETPRIMDEPTH    0xEE
#define G_RDPSETOTHERMODE 0xEF
#define G_LOADTLUT        0xF0
#define G_RDPHALF_2       0xF1
#define G_SETTILESIZE     0xF2
#define G_LOADBLOCK       0xF3
#define G_LOADTILE        0xF4
#define G_SETTILE         0xF5
#define G_FILLRECT        0xF6
#define G_SETFILLCOLOR    0xF7
#define G_SETFOGCOLOR     0xF8
#define G_SETBLENDCOLOR   0xF9
#define G_SETPRIMCOLOR    0xFA
#define G_SETENVCOLOR     0xFB
#define G_SETCOMBINE      0xFC
#define G_SETTIMG         0xFD
#define G_SETZIMG         0xFE
#define G_SETCIMG         0xFF

#define G_MTX_PUSH        0x01
#define G_MTX_LOAD        0x02
#define G_MTX_PROJECTION  0x04

#define G_MW_NUMLIGHT     0x02
#define G_MW_SEGMENT      0x06
#define G_MW_FOG          0x08

#define G_MV_VIEWPORT     8
#define G_MV_LIGHT        10

#define G_ZBUFFER            0x00000001u
#define G_SHADE              0x00000004u
#define G_CULL_FRONT         0x00000200u
#define G_CULL_BACK          0x00000400u
#define G_FOG                0x00010000u
#define G_LIGHTING           0x00020000u
#define G_TEXTURE_GEN        0x00040000u
#define G_SHADING_SMOOTH     0x00200000u

#define G_IM_FMT_RGBA 0
#define G_IM_FMT_YUV  1
#define G_IM_FMT_CI   2
#define G_IM_FMT_IA   3
#define G_IM_FMT_I    4

#define G_IM_SIZ_4b   0
#define G_IM_SIZ_8b   1
#define G_IM_SIZ_16b  2
#define G_IM_SIZ_32b  3

#define G_TX_MIRROR   0x1
#define G_TX_CLAMP    0x2

#define MAX_RSP_VERTS 64

/* Sign applied to x/w and y/w before the viewport transform (see handle_vtx).
 * Must be +1: the RSP projects with a plain x/w, y/w divide. A -1 here produced a
 * 180-degree screen rotation (both axes mirrored) for every vertex-transformed
 * primitive while 2D texrects stayed upright. */
#define NDC_SIGN (1.0f)

/* Which sign of w is "in front of the camera" this frame. The game mixes conventions
 * (race geometry in view has w < 0, menu models w > 0), so it is taken from the majority
 * of projected vertices in the previous frame. */
static float s_front_sign = 1.0f;
static uint32_t s_vtx_pos_cnt = 0, s_vtx_neg_cnt = 0;
/* Set when one w sign clearly dominates the previous frame: depth-tested triangles that
 * lie wholly on the other side are behind the camera. Projected through |w| they would
 * show up mirrored (upside-down trees sweeping across the road), so they are dropped. */
static int s_cull_back = 0;
static uint32_t s_st_flips = 0, s_st_nocull = 0, s_st_vote_pos = 0, s_st_vote_neg = 0;

/* Per-second renderer statistics, read and reset by the PERF line in dc_runtime. */
static uint32_t s_st_wait_us, s_st_walk_us, s_st_flush_us;
static uint32_t s_st_tri_in, s_st_tri_out, s_st_tri_back, s_st_tex_new, s_st_tex_hash_kb;
static uint32_t s_st_verts, s_st_clipped;
/* Display-list time split by command class (switch-on-change, so totals are exact). */
enum { CAT_OTHER, CAT_VTX, CAT_TRI, CAT_LOAD, CAT_MTX, CAT_RECT, CAT_N };
static uint32_t s_st_cat_us[CAT_N];
static int s_cat_cur = CAT_OTHER;
static uint64_t s_cat_t0 = 0;
static inline void cat_switch(int cat) {
    if (cat == s_cat_cur) return;
    uint64_t now = timer_us_gettime64();
    s_st_cat_us[s_cat_cur] += (uint32_t)(now - s_cat_t0);
    s_cat_t0 = now;
    s_cat_cur = cat;
}

typedef struct {
    float cx, cy, cz, cw;
    float sx, sy, inv_w;
    float u, v;
    uint8_t r, g, b, a;
    uint8_t fog_a;
    uint8_t clip;
    float dk;   /* depth key scale: dk * inv_w ~ N64 depth (1 - z/w) for this vertex's matrix */
} RspVert;

typedef struct {
    uint32_t fmt, siz, line, tmem, palette;
    uint32_t cmt, maskt, shiftt;
    uint32_t cms, masks, shifts;
    uint16_t uls, ult, lrs, lrt;
} RdpTile;

typedef struct TexCacheSlot_ {
    uint32_t key_hash;
    uint32_t key_tag;
    uint32_t fast_key;
    pvr_ptr_t pvr_tex;
    uint16_t pw, ph;
    uint16_t orig_w, orig_h;
    float inv_pw, inv_ph;
    uint32_t pvr_fmt;
    uint32_t lru_tick;
    uint8_t used;
    uint8_t dithered;     /* screen-door alpha smoothed into real alpha: draw translucent */
    uint8_t soft_alpha;   /* many partially transparent texels: blend instead of alpha-test */
} TexCacheSlot;

#define TEX_CACHE_SIZE 1024
static TexCacheSlot s_tex_cache[TEX_CACHE_SIZE];
static uint32_t s_tex_lru_clock = 1;
static uint32_t s_frame_start_lru = 1;
static uint32_t s_prev_frame_start_lru = 1;
uint32_t g_dc_tex_fences = 0;   /* evictions that had to wait for the previous render */

static uint16_t __attribute__((aligned(32))) s_tex_staging[512 * 256];
static uint8_t  __attribute__((aligned(32))) s_tmem[4096];
static uint16_t __attribute__((aligned(8)))  s_tlut[256];
static uint32_t s_tlut_hash16[16];
static uint32_t s_tlut_hash256 = 1;
static uint32_t s_last_load_addr = 0;

static uint32_t s_tmem_gen = 1;
/* Raw SETTILE words per tile, to ignore re-sets that change nothing. */
static uint32_t s_tile_raw_w0[8], s_tile_raw_w1[8];
static uint8_t  s_tile_raw_valid[8];
/* Loads whose data is still intact in TMEM / the TLUT this frame. RDRAM does not change
 * while one display list is processed, so loading the same source with the same command
 * into the same place again produces identical bytes and can be skipped (keeping the
 * resolved textures valid, so nothing is re-hashed). Cleared every frame. */
typedef struct { uint32_t lo, hi, src, w0, w1, extra, sample; } LoadRec;
#define MAX_LOAD_RECS 8
static LoadRec s_tmem_recs[MAX_LOAD_RECS];
static int s_tmem_rec_n = 0;
static LoadRec s_tlut_recs[MAX_LOAD_RECS];
static int s_tlut_rec_n = 0;
static uint32_t s_st_load_skip = 0;

/* Lazy TMEM (as the Dreamcast Fast3D ports do, textures are identified by where they come
 * from, not by re-reading their bytes): LoadBlock/LoadTile are queued, not executed. A tile
 * whose TMEM range was written by a single queued/recorded load is looked up by that load's
 * source (RDRAM address + command + a few sampled source words). Only a miss materialises
 * TMEM and takes the old content-hash path. */
typedef struct {
    uint8_t  is_tile;
    uint32_t lo, hi;      /* TMEM bytes written */
    uint32_t w0, w1;
    uint32_t timg_addr, timg_width, timg_siz;
    uint32_t tile_siz, tile_tmem, tile_line;
} PendLoad;
#define MAX_PEND_LOADS 32
static PendLoad s_pend[MAX_PEND_LOADS];
static int s_pend_n = 0;
static uint8_t* s_rdram_cur = NULL;
static uint32_t s_st_tex_fast = 0, s_st_tmem_exec = 0;

/* ---- Per-frame snapshot of the data a display list reads (asynchronous rendering).
 * The display list is drawn on its own thread while the game computes the next frame. On the
 * N64 the RSP had read matrices, vertices and texture sources within a few ms; here drawing
 * takes ~20 ms, long enough for the game to rewrite some of them (objects jumping around,
 * torn CPU-made textures). dc_gfx_snapshot() copies those ranges up front, on the game thread,
 * and the renderer reads the copies through snap_base(). Anything not found is read live. */
/* The snapshot is off (g_dc_gfx_snapshot = 0 in dc_runtime.cpp): build it with
 * -DDC_GFX_SNAPSHOT to get its 576 KiB of buffers back. */
#ifdef DC_GFX_SNAPSHOT
#define SNAP_ARENA_BYTES (512u * 1024u)
#define SNAP_HASH 4096u
#else
#define SNAP_ARENA_BYTES 64u
#define SNAP_HASH 16u
#endif
typedef struct { uint32_t gen, addr, size, off; } SnapEnt;
static uint8_t __attribute__((aligned(32))) s_snap_arena[SNAP_ARENA_BYTES];
static SnapEnt s_snap_tab[SNAP_HASH];
static uint32_t s_snap_used = 0, s_snap_gen = 0, s_snap_active = 0;
static uint32_t s_st_snap_kb = 0, s_st_snap_hit = 0, s_st_snap_miss = 0, s_st_snap_full = 0;

static inline uint32_t snap_hash(uint32_t addr) { return ((addr >> 2) * 2654435761u) >> 20; }

static void snap_add(const uint8_t* rdram, uint32_t addr, uint32_t size) {
    addr &= DC_RDRAM_MASK;
    if (size == 0 || size > 64u * 1024u) return;
    uint32_t a0 = addr & ~3u, a1 = (addr + size + 3u) & ~3u;
    if (a1 > DC_RDRAM_SIZE) return;
    uint32_t h = snap_hash(addr);
    SnapEnt* slot = NULL;
    for (uint32_t i = 0; i < 16; i++) {
        SnapEnt* e = &s_snap_tab[(h + i) & (SNAP_HASH - 1u)];
        if (e->gen == s_snap_gen && e->addr == addr) {
            if (e->size >= size) return;   /* already have it */
            slot = e; break;               /* grow: copy again below */
        }
        if (e->gen != s_snap_gen) { slot = e; break; }
    }
    if (!slot) { s_st_snap_full++; return; }
    uint32_t n = a1 - a0;
    if (s_snap_used + n > SNAP_ARENA_BYTES) { s_st_snap_full++; return; }
    memcpy(s_snap_arena + s_snap_used, rdram + a0, n);
    slot->gen = s_snap_gen; slot->addr = addr; slot->size = size; slot->off = s_snap_used;
    s_snap_used += n;
}

/* Base pointer to use instead of rdram for reading [addr, addr + size): MEM_* macros on it hit
 * the snapshot copy (same word layout, word aligned). */
static inline uint8_t* snap_base(uint8_t* rdram, uint32_t addr, uint32_t size) {
    if (!s_snap_active) return rdram;
    addr &= DC_RDRAM_MASK;
    uint32_t h = snap_hash(addr);
    for (uint32_t i = 0; i < 16; i++) {
        const SnapEnt* e = &s_snap_tab[(h + i) & (SNAP_HASH - 1u)];
        if (e->gen != s_snap_gen) break;
        if (e->addr == addr && e->size >= size) {
            s_st_snap_hit++;
            return s_snap_arena + e->off - (addr & ~3u);
        }
    }
    s_st_snap_miss++;
    return rdram;
}

static uint32_t rdram_sample(const uint8_t* rdram, uint32_t addr, uint32_t span) {
    rdram = snap_base((uint8_t*)rdram, addr, span);
    uint32_t step = (span >> 3) & ~3u;
    if (step == 0) step = 4;
    uint32_t h = 2166136261u;
    for (uint32_t k = 0; k < 8; k++) {
        uint32_t a = (addr + k * step) & DC_RDRAM_MASK & ~3u;
        h = (h ^ *(const uint32_t*)(rdram + a)) * 16777619u;
    }
    return h;
}

static void exec_loadblock(const uint8_t* rdram, const PendLoad* pl) {
    uint32_t texels = ((pl->w1 >> 12) & 0xFFFu) + 1u;
    uint32_t bytes = ((texels * (4u << pl->tile_siz)) + 7u) >> 3;
    uint32_t dst_off = (pl->tile_tmem << 3) & 0xFFFu;
    if (dst_off + bytes > 4096u) bytes = 4096u - dst_off;
    uint32_t src = pl->timg_addr;
    rdram = snap_base((uint8_t*)rdram, src, bytes);
    if (((src & 3u) == 0) && ((dst_off & 3u) == 0) && ((bytes & 3u) == 0)) {
        uint32_t* d32 = (uint32_t*)(s_tmem + dst_off);
        const uint32_t* s32 = (const uint32_t*)(rdram + src);
        uint32_t nw = bytes >> 2;
        for (uint32_t w = 0; w < nw; w++) d32[w] = __builtin_bswap32(s32[w]);
    } else {
        for (uint32_t b = 0; b < bytes; b++) s_tmem[dst_off + b] = rdram[((src + b) ^ 3u) & DC_RDRAM_MASK];
    }
    /* RDP LoadBlock: a 1.11 counter advances by dxt per 64-bit word; words that
     * fall on an odd texture line get their 32-bit halves swapped in TMEM. */
    uint32_t dxt = pl->w1 & 0xFFFu;
    if (dxt != 0 && pl->tile_siz != G_IM_SIZ_32b && (dst_off & 7u) == 0) {
        uint32_t nwords = bytes >> 3;
        for (uint32_t i = 0; i < nwords; i++) {
            if (((i * dxt) >> 11) & 1u) {
                uint32_t* q = (uint32_t*)(s_tmem + dst_off + i * 8u);
                uint32_t tmp = q[0]; q[0] = q[1]; q[1] = tmp;
            }
        }
    }
}

static void exec_loadtile(const uint8_t* rdram, const PendLoad* pl) {
    uint32_t uls = (pl->w0 >> 12) & 0xFFFu, ult = pl->w0 & 0xFFFu;
    uint32_t lrs = (pl->w1 >> 12) & 0xFFFu, lrt = pl->w1 & 0xFFFu;
    uint32_t x0 = uls >> 2, y0 = ult >> 2, x1 = lrs >> 2, y1 = lrt >> 2;
    uint32_t bpp_shift = pl->timg_siz;
    uint32_t src_row_bytes = ((pl->timg_width * (4u << bpp_shift)) + 7u) >> 3;
    uint32_t copy_bytes = (((x1 - x0 + 1u) * (4u << bpp_shift)) + 7u) >> 3;
    uint32_t dst_stride = pl->tile_line << 3;
    if (dst_stride == 0) dst_stride = (copy_bytes + 7u) & ~7u;
    uint32_t dst_base = (pl->tile_tmem << 3) & 0xFFFu;
    uint32_t x0_byte = (x0 * (4u << bpp_shift)) >> 3;
    rdram = snap_base((uint8_t*)rdram, pl->timg_addr + y0 * src_row_bytes + x0_byte,
                      (y1 >= y0 ? (y1 - y0) : 0u) * src_row_bytes + copy_bytes);
    for (uint32_t y = y0; y <= y1; y++) {
        uint32_t src_off = pl->timg_addr + y * src_row_bytes + x0_byte;
        uint32_t dst_off = dst_base + (y - y0) * dst_stride;
        if (dst_off >= 4096u) break;
        uint32_t n = (dst_off + copy_bytes > 4096u) ? (4096u - dst_off) : copy_bytes;
        if (((src_off & 3u) == 0) && ((dst_off & 3u) == 0) && ((n & 3u) == 0)) {
            uint32_t* d32 = (uint32_t*)(s_tmem + dst_off);
            const uint32_t* s32 = (const uint32_t*)(rdram + (src_off & DC_RDRAM_MASK));
            uint32_t nw = n >> 2;
            for (uint32_t w = 0; w < nw; w++) d32[w] = __builtin_bswap32(s32[w]);
        } else {
            for (uint32_t b = 0; b < n; b++) s_tmem[dst_off + b] = rdram[((src_off + b) ^ 3u) & DC_RDRAM_MASK];
        }
        /* RDP LoadTile swaps the 32-bit halves of each 64-bit word on odd lines. */
        if (((y - y0) & 1u) && bpp_shift != G_IM_SIZ_32b && (dst_off & 7u) == 0) {
            for (uint32_t o = 0; o + 8u <= n; o += 8u) {
                uint32_t* q = (uint32_t*)(s_tmem + dst_off + o);
                uint32_t tmp = q[0]; q[0] = q[1]; q[1] = tmp;
            }
        }
    }
}

/* Run every queued load, in order, so s_tmem holds what the RDP would have. */
static void tmem_materialize(void) {
    for (int i = 0; i < s_pend_n; i++) {
        if (s_pend[i].is_tile) exec_loadtile(s_rdram_cur, &s_pend[i]);
        else exec_loadblock(s_rdram_cur, &s_pend[i]);
    }
    s_st_tmem_exec += (uint32_t)s_pend_n;
    s_pend_n = 0;
}

static void queue_load(const PendLoad* pl) {
    /* Queued loads were never read (any TMEM read materialises the queue first), so a queued
     * load whose whole range the new one overwrites can never be observed: drop it. */
    int m = 0;
    for (int i = 0; i < s_pend_n; i++) {
        if (!(pl->lo <= s_pend[i].lo && s_pend[i].hi <= pl->hi)) s_pend[m++] = s_pend[i];
    }
    s_pend_n = m;
    if (s_pend_n == MAX_PEND_LOADS) tmem_materialize();
    s_pend[s_pend_n++] = *pl;
}

/* Newest recorded load that alone wrote all of TMEM [lo, hi). Records are kept
 * non-overlapping (an overlapping load drops the older one), so any full cover is current. */
static const LoadRec* tmem_region_for(uint32_t lo, uint32_t hi) {
    for (int i = s_tmem_rec_n - 1; i >= 0; i--) {
        const LoadRec* r = &s_tmem_recs[i];
        if (r->lo <= lo && hi <= r->hi) return r;
    }
    return NULL;
}

#define TEX_FAST_MAP 1024
typedef struct { uint32_t key; struct TexCacheSlot_* slot; } TexFastEnt;
static TexFastEnt s_tex_fast[TEX_FAST_MAP];
/* Returns 1 if an identical load is still intact; otherwise records it (dropping any
 * record it overwrites) and returns 0. */
static int load_rec_check(LoadRec* recs, int* n, const LoadRec* r) {
    for (int i = 0; i < *n; i++) {
        const LoadRec* q = &recs[i];
        if (q->lo == r->lo && q->hi == r->hi && q->src == r->src &&
            q->w0 == r->w0 && q->w1 == r->w1 && q->extra == r->extra) return 1;
    }
    int m = 0;
    for (int i = 0; i < *n; i++) {
        if (recs[i].hi <= r->lo || recs[i].lo >= r->hi) recs[m++] = recs[i];
    }
    if (m == MAX_LOAD_RECS) { for (int i = 1; i < m; i++) recs[i - 1] = recs[i]; m--; }
    recs[m++] = *r;
    *n = m;
    return 0;
}
static uint32_t s_tile_gen[8] = { 0 };
static TexCacheSlot* s_tile_slot[8] = { NULL };

/* Precompiled 6 Base Headers ([textured 0..1][kind 0=OP, 1=PT, 2=TR]) — mk64-dc technique */
#define PVR_KIND_OP 0
#define PVR_KIND_PT 1
#define PVR_KIND_TR 2
static pvr_poly_hdr_t __attribute__((aligned(32))) s_base_hdr[2][3];

typedef struct {
    pvr_poly_hdr_t hdr;
    uint32_t first_tri;
    uint32_t num_tris;
} DeferredBatch;

typedef struct {
    pvr_vertex_t v[3];
} DeferredTri;

#define MAX_PT_BATCHES 256
#define MAX_PT_TRIS    1536
#define MAX_TR_BATCHES 512
#define MAX_TR_TRIS    4096

static DeferredBatch __attribute__((aligned(32))) s_pt_batches[MAX_PT_BATCHES];
static DeferredTri   __attribute__((aligned(32))) s_pt_tris[MAX_PT_TRIS];
static uint32_t s_pt_batch_cnt = 0;
static uint32_t s_pt_tri_cnt = 0;

static DeferredBatch __attribute__((aligned(32))) s_tr_batches[MAX_TR_BATCHES];
static DeferredTri   __attribute__((aligned(32))) s_tr_tris[MAX_TR_TRIS];
static uint32_t s_tr_batch_cnt = 0;
static uint32_t s_tr_tri_cnt = 0;

static uint32_t s_segments[16];
static matrix_t __attribute__((aligned(32))) s_model_stack[16];
static int s_model_sp = 0;
static matrix_t __attribute__((aligned(32))) s_proj_mtx;
static matrix_t __attribute__((aligned(32))) s_mvp_mtx;
static int s_mvp_dirty = 1;
static int s_proj_is_ortho = 0;
/* N64 depth-tests z/w, which differs from 1/w between projections with different near/far
 * (Road Rash 64 draws the rider with its own projection). For a perspective matrix
 * z = A*w + B, so 1 - z/w = (1 - A) - B/w: |B| * (1/w) orders like the N64 z-buffer while
 * keeping the PVR depth proportional to 1/w for perspective-correct textures. */
static float s_depth_k = 1.0f;

static RspVert s_verts[MAX_RSP_VERTS];

/* Each RSP vertex converted to PVR form (position, z, u/v, colours) once per batch state:
 * triangles sharing it then only copy 32 bytes. A tag != s_fill_gen means stale; the
 * generation moves whenever anything fill_pvr_vert reads changes (batch state, fog colour). */
static pvr_vertex_t __attribute__((aligned(32))) s_vc[MAX_RSP_VERTS];
static uint32_t s_vc_tag[MAX_RSP_VERTS];
static uint32_t s_fill_gen = 1;

/* Opaque triangles sharing an edge with the previous one are sent as one PVR strip: one new
 * vertex per triangle instead of three. The strip's last vertex is held back (s_strip_pend)
 * until we know whether the next triangle continues it, then written with or without EOL. */
static int s_strip_open = 0;
static uint32_t s_strip_i1 = 0, s_strip_i2 = 0;
static pvr_vertex_t __attribute__((aligned(32))) s_strip_pend;
static uint32_t s_st_strip_join = 0;
static uint32_t s_st_batches = 0, s_st_batch_us = 0, s_st_resolve_us = 0;
/* Sampled split of the triangle path: every 8th submitted triangle is timed whole, and the
 * PVR emission part of it separately. */
static uint32_t s_samp_ctr = 0, s_samp_on = 0;
static uint64_t s_samp_emit_t0 = 0;
static uint32_t s_st_samp_n = 0, s_st_samp_emit_n = 0;
static uint64_t s_st_samp_total_ns = 0, s_st_samp_emit_ns = 0;
static inline void samp_emit_begin(void) { if (s_samp_on) s_samp_emit_t0 = timer_ns_gettime64(); }
static inline void samp_emit_end(void) {
    if (s_samp_on) { s_st_samp_emit_ns += timer_ns_gettime64() - s_samp_emit_t0; s_st_samp_emit_n++; }
}
static void strip_flush(void);
static RdpTile s_tiles[8];
static int s_active_tile = 0;
static int s_tex_enabled = 0;
static float s_tex_scale_s = 1.0f;
static float s_tex_scale_t = 1.0f;

static uint32_t s_timg_fmt = 0;
static uint32_t s_timg_siz = 0;
static uint32_t s_timg_width = 1;
static uint32_t s_timg_addr = 0;
static uint32_t s_cimg_addr = 0;
static uint32_t s_zimg_addr = 0xFFFFFFFFu;

static uint32_t s_geom_mode = G_ZBUFFER | G_SHADE | G_SHADING_SMOOTH;
static uint32_t s_othermode_l = 0;
static uint32_t s_othermode_h = 0;
static uint32_t s_combine_w0 = 0;
static uint32_t s_combine_w1 = 0;
static uint32_t s_rdp_half1 = 0;

static uint8_t s_prim_rgba[4] = { 255, 255, 255, 255 };
static uint8_t s_env_rgba[4]  = { 255, 255, 255, 255 };
static uint8_t s_fog_rgba[4]  = { 0, 0, 0, 255 };
static uint8_t s_fill_rgba[4] = { 0, 0, 0, 255 };
static uint16_t s_prim_depth_z = 0;
static int16_t s_fog_mul = 0;
static int16_t s_fog_ofs = 0;

typedef struct {
    float col[3];
    float ndir[3];
} N64Light;

static N64Light s_lights[8];
static int s_num_lights = 1;

static float s_vp_scale_x = 160.0f;
static float s_vp_scale_y = 120.0f;
static float s_vp_trans_x = 160.0f;
static float s_vp_trans_y = 120.0f;
static float s_vi_scale_x = 2.0f;
static float s_vi_scale_y = 2.0f;

/* RDP scissor rect (screen pixels, already scaled). Full screen when unset. */
static float s_sc_x0 = 0.0f, s_sc_y0 = 0.0f;
static float s_sc_x1 = DC_SCREEN_W, s_sc_y1 = DC_SCREEN_H;
static int   s_sc_set = 0;
/* Rectangle triangles are actually cut to. With a full-screen scissor it is a guard band
 * well outside the screen: the PVR discards off-screen pixels for free, so only triangles
 * reaching far out (precision / binning cost) pay for CPU clipping. */
#define GUARD_PX 512.0f
static float s_clip_x0 = -GUARD_PX, s_clip_y0 = -GUARD_PX;
static float s_clip_x1 = DC_SCREEN_W + GUARD_PX, s_clip_y1 = DC_SCREEN_H + GUARD_PX;
static void update_clip_rect(void) {
    if (s_sc_x0 <= 0.5f && s_sc_y0 <= 0.5f && s_sc_x1 >= DC_SCREEN_W - 1.0f && s_sc_y1 >= DC_SCREEN_H - 1.0f) {
        s_clip_x0 = -GUARD_PX; s_clip_y0 = -GUARD_PX;
        s_clip_x1 = DC_SCREEN_W + GUARD_PX; s_clip_y1 = DC_SCREEN_H + GUARD_PX;
    } else {
        s_clip_x0 = s_sc_x0; s_clip_y0 = s_sc_y0; s_clip_x1 = s_sc_x1; s_clip_y1 = s_sc_y1;
    }
}

/* mk64-dc background vs foreground 2D depth separation:
 * 2D quads / skybox before 3D get far-pinned Z (< 0.000014) so 3D models render in front of them;
 * 2D quads / ortho overlays after 3D get foreground Z (>= 20.0) so HUD renders in front of 3D! */
static int   s_has_drawn_3d = 0;
static float s_bg_2d_z = 0.000001f;
static float s_fg_2d_z = 20.0f;
static int   s_pvr_oom = 0;

typedef struct {
    int uses_tex;
    int uses_tex_alpha;
    int is_translucent;
    int is_punchthrough;
    uint8_t mod_rgba[4];
    int use_shade_rgb;
    int use_shade_a;
    /* Cycle-2 "fog in the combiner": lerp(COMBINED, constant, shade alpha) per vertex.
     * 0 none, 1 factor = shade alpha, 2 factor = 1 - shade alpha. */
    int shade_a_lerp;
    uint8_t lerp_rgb[3];
} CombinerEval;

static int s_batch_state_dirty = 1;
static CombinerEval s_cached_ce;
static TexCacheSlot* s_cached_3d_tex = NULL;
static int s_cached_3d_kind = PVR_KIND_OP;
static pvr_poly_hdr_t __attribute__((aligned(32))) s_cached_3d_hdr;
static float s_batch_u_mul = 1.0f;
static float s_batch_v_mul = 1.0f;
static float s_batch_u_off = 0.0f;
static float s_batch_v_off = 0.0f;
static float s_batch_z_bias = 1.0f;
static float s_batch_prim_z = 0.0f;
static int   s_batch_zs_prim = 0;
static int   s_batch_z_cmp = 1;
static int   s_op_submitted_cur_hdr = 0;
/* DC_GFX_RAM_LISTS: build each TA list in a RAM buffer and DMA it to the TA when complete.
 * Off by default: on real hardware it gave no gain (27-30 ms per frame against 29 ms), the
 * vertices go through the 16 KiB operand cache, and it is the only path that waits on the
 * hardware (a blocking DMA wait hung the console at the end of a race). The default path writes
 * every entry straight to the TA through the store queues. */
#ifdef DC_GFX_RAM_LISTS
/* TA input goes through in-RAM vertex buffers, one per list, sent to the TA by DMA once the
 * list is complete. Writing straight to the TA through the store queues stalled the CPU
 * whenever the TA was busy binning large polygons (the road near the camera). Sizes are about
 * 1.5x the peaks seen in the race (op ~140, pt ~90, tr ~35 KiB). */
#define VB_OP_BYTES (224u * 1024u)
#define VB_PT_BYTES (144u * 1024u)
#define VB_TR_BYTES (64u * 1024u)
static uint8_t* s_vb_ptr;
static uint8_t* s_vb_base;
static uint8_t* s_vb_lim;
static uint8_t  __attribute__((aligned(32))) s_vb_dummy[32];
static void* s_vb_bufs[3];
uint32_t g_dc_vb_dma_timeouts = 0, g_dc_vb_dma_fallbacks = 0;
static uint32_t s_vb_drop;          /* 32-byte entries dropped because a buffer was full */
static uint32_t s_vb_peak[3];       /* bytes used per frame: OP, PT, TR (peak since last PERF) */

/* Next 32-byte TA entry. movca.l allocates its cache line without reading RAM first. */
static inline void* vb_target(void) {
    uint8_t* p = s_vb_ptr;
    if (__builtin_expect(p >= s_vb_lim, 0)) { s_vb_drop++; return s_vb_dummy; }
    /* Allocate the cache line without reading it from RAM: the caller writes all 32 bytes. */
    register uint32_t z __asm__("r0") = 0;
    __asm__ volatile("movca.l %1,@%0" : : "r"(p), "z"(z) : "memory");
    return p;
}
static inline void vb_commit(void* d) {
    if (__builtin_expect(d != (void*)s_vb_dummy, 1)) s_vb_ptr += 32;
}
/* PERF: peak bytes used per list since the last call, and entries dropped (full buffer). */
void dc_gfx_take_vb_stats(uint32_t out[4]) {
    out[0] = s_vb_peak[0]; out[1] = s_vb_peak[1]; out[2] = s_vb_peak[2]; out[3] = s_vb_drop;
    s_vb_peak[0] = s_vb_peak[1] = s_vb_peak[2] = 0; s_vb_drop = 0;
}
/* Each list is built in its own RAM buffer during the walk and handed to the TA by DMA when
 * it is complete (vb_close). KOS's own vertex-DMA mode (dma_enabled) drew nothing but the
 * clear colour, so the PVR runs in direct mode and the lists are DMA'd by hand. */
static void vb_open(pvr_list_t list, uint32_t bytes) {
    int i = list == PVR_LIST_OP_POLY ? 0 : list == PVR_LIST_PT_POLY ? 1 : 2;
    s_vb_base = s_vb_ptr = (uint8_t*)s_vb_bufs[i];
    s_vb_lim = s_vb_base + bytes - 32u;
}
static void vb_close(pvr_list_t list, int slot) {
    uint32_t used = (uint32_t)(s_vb_ptr - s_vb_base);
    if (used) {
        pvr_list_begin(list);
        /* DMA the finished list to the TA and poll the PVR's own busy bit, yielding to the
         * game threads meanwhile. A blocking DMA (KOS waits on a semaphore signalled by the
         * DMA interrupt) hung the renderer for good on real hardware at the end of a race. If
         * the DMA cannot start or does not finish in time, the list goes through the store
         * queues instead. */
        int sent = 0;
        if (pvr_dma_ready() && pvr_dma_load_ta(s_vb_base, (used + 31u) & ~31u, false, NULL, NULL) == 0) {
            uint64_t t0 = timer_ms_gettime64();
            while (!pvr_dma_ready()) {
                if (timer_ms_gettime64() - t0 > 100u) break;
                thd_pass();
            }
            sent = pvr_dma_ready();
            if (!sent) g_dc_vb_dma_timeouts++;
        } else {
            g_dc_vb_dma_fallbacks++;
        }
        if (!sent) pvr_sq_load(NULL, s_vb_base, used, PVR_DMA_TA);
        pvr_list_finish();
    }
    if (used > s_vb_peak[slot]) s_vb_peak[slot] = used;
    s_vb_lim = s_vb_ptr = s_vb_base;   /* nothing may be written until the next vb_open */
}
#else
#define VB_OP_BYTES 0u
#define VB_PT_BYTES 0u
#define VB_TR_BYTES 0u
static pvr_dr_state_t s_dr_state;
uint32_t g_dc_vb_dma_timeouts = 0, g_dc_vb_dma_fallbacks = 0;
static inline void* vb_target(void) { return (void*)pvr_dr_target(s_dr_state); }
static inline void vb_commit(void* d) { pvr_dr_commit(d); }
void dc_gfx_take_vb_stats(uint32_t out[4]) { out[0] = out[1] = out[2] = out[3] = 0; }
static void vb_open(pvr_list_t list, uint32_t bytes) { (void)bytes; pvr_list_begin(list); }
static void vb_close(pvr_list_t list, int slot) { (void)list; (void)slot; pvr_list_finish(); }
#endif

/* Debug trace: display list number DC_GFX_DEBUG_EVERY is logged over serial. */
#ifndef DC_GFX_DEBUG_EVERY
#define DC_GFX_DEBUG_EVERY 0
#endif
static int s_dbg_frame = 0;
static uint32_t s_frame_no = 0;
#if DC_GFX_DEBUG_EVERY > 0
#include <stdarg.h>
/* Writes straight to SCIF: KOS disables its serial output for good after one TX timeout. */
static void gdbg_printf(const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
    volatile uint16_t* scfsr2 = (volatile uint16_t*)0xFFE80010;
    volatile uint8_t*  scftdr2 = (volatile uint8_t*)0xFFE8000C;
    for (int i = 0; i < n; i++) {
        for (uint32_t t = 0; t < 50000000u && !(*scfsr2 & 0x20); t++) { }
        *scftdr2 = (uint8_t)buf[i];
        *scfsr2 &= 0xff9f;
    }
}
#define GDBG(...) do { if (s_dbg_frame) gdbg_printf(__VA_ARGS__); } while (0)
#else
#define GDBG(...) do { } while (0)
#endif

static inline void mtx_ident(matrix_t m) {
    memset(m, 0, sizeof(matrix_t));
    m[0][0] = m[1][1] = m[2][2] = m[3][3] = 1.0f;
}

static void mtx_mul(matrix_t out, const matrix_t a, const matrix_t b) {
    matrix_t tmp;
    for (int i = 0; i < 4; i++) {
        const float a0 = a[i][0], a1 = a[i][1], a2 = a[i][2], a3 = a[i][3];
        tmp[i][0] = a0 * b[0][0] + a1 * b[1][0] + a2 * b[2][0] + a3 * b[3][0];
        tmp[i][1] = a0 * b[0][1] + a1 * b[1][1] + a2 * b[2][1] + a3 * b[3][1];
        tmp[i][2] = a0 * b[0][2] + a1 * b[1][2] + a2 * b[2][2] + a3 * b[3][2];
        tmp[i][3] = a0 * b[0][3] + a1 * b[1][3] + a2 * b[2][3] + a3 * b[3][3];
    }
    memcpy(out, tmp, sizeof(tmp));
}

static inline uint32_t resolve_seg_addr(uint32_t addr) {
    uint32_t seg = (addr >> 24) & 0xFFu;
    if (seg < 16u) {
        return (s_segments[seg] + (addr & 0x00FFFFFFu)) & DC_RDRAM_MASK;
    }
    return addr & DC_RDRAM_MASK;
}

static void load_n64_mtx(uint8_t* rdram, uint32_t addr, matrix_t out) {
    uint32_t phys = resolve_seg_addr(addr);
    rdram = snap_base(rdram, phys, 64u);
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 4; c++) {
            int idx = r * 4 + c;
            int16_t ip  = MEM_H(idx * 2, phys);
            uint16_t fp = MEM_HU(0x20 + idx * 2, phys);
            int32_t fixed = ((int32_t)ip << 16) | (int32_t)fp;
            out[r][c] = (float)fixed * (1.0f / 65536.0f);
        }
    }
}

static inline void ensure_mvp(void) {
    if (__builtin_expect(s_mvp_dirty, 0)) {
        mtx_mul(s_mvp_mtx, s_model_stack[s_model_sp], s_proj_mtx);
        /* Orthographic when w does not depend on the position. Test the combined matrix, not
         * the projection alone: some screens (Road Rash 64 bike/track select) load the whole
         * perspective transform into the modelview stack and leave the projection identity. */
        {
            float wdep = fabsf(s_mvp_mtx[0][3]) + fabsf(s_mvp_mtx[1][3]) + fabsf(s_mvp_mtx[2][3]);
            s_proj_is_ortho = (wdep <= 1e-5f * fabsf(s_mvp_mtx[3][3]));
            s_depth_k = 1.0f;
            if (!s_proj_is_ortho) {
                int bi = 0;
                for (int i = 1; i < 3; i++)
                    if (fabsf(s_mvp_mtx[i][3]) > fabsf(s_mvp_mtx[bi][3])) bi = i;
                float A = s_mvp_mtx[bi][2] / s_mvp_mtx[bi][3];
                float B = fabsf(s_mvp_mtx[3][2] - A * s_mvp_mtx[3][3]);
                if (B > 1e-4f && B < 1e6f) s_depth_k = B;
            }
        }
        s_mvp_dirty = 0;
    }
}

static void init_base_headers(void) {
    const int lists[3] = { PVR_LIST_OP_POLY, PVR_LIST_PT_POLY, PVR_LIST_TR_POLY };
    pvr_ptr_t dummy_addr = (pvr_ptr_t)(uintptr_t)0xA5000000u;
    for (int kind = 0; kind < 3; kind++) {
        pvr_poly_cxt_t cxt;
        pvr_poly_cxt_col(&cxt, lists[kind]);
        cxt.gen.culling  = PVR_CULLING_NONE;
        cxt.gen.specular = PVR_SPECULAR_ENABLE;
        pvr_poly_compile(&s_base_hdr[0][kind], &cxt);

        pvr_poly_cxt_txr(&cxt, lists[kind], PVR_TXRFMT_ARGB4444,
                         8, 8, dummy_addr, PVR_FILTER_BILINEAR);
        cxt.txr.env      = PVR_TXRENV_MODULATEALPHA;
        cxt.gen.culling  = PVR_CULLING_NONE;
        cxt.gen.specular = PVR_SPECULAR_ENABLE;
        pvr_poly_compile(&s_base_hdr[1][kind], &cxt);
    }
}

static inline void build_poly_hdr_fast(pvr_poly_hdr_t* out, int kind, TexCacheSlot* tex,
                                       const RdpTile* tile, int z_cmp, int z_upd, int bilinear,
                                       int uses_tex_alpha) {
    int textured = (tex && tex->pvr_tex) ? 1 : 0;
    *out = s_base_hdr[textured][kind];

    if (textured) {
        out->mode3 = tex->pvr_fmt | ((((uint32_t)(uintptr_t)tex->pvr_tex) & 0x00FFFFF8u) >> 3);
        out->m2.u_size       = (pvr_uv_size_t)(__builtin_ctz(tex->pw) - 3);
        out->m2.v_size       = (pvr_uv_size_t)(__builtin_ctz(tex->ph) - 3);
        out->m2.filter_mode  = bilinear ? PVR_FILTER_BILINEAR : PVR_FILTER_NONE;
        out->m2.txralpha_dis = uses_tex_alpha ? 0 : 1;
        if (tile) {
            /* N64: a mask of 0 disables wrapping, which behaves like clamp. */
            int clamp_s = (tile->cms & G_TX_CLAMP) || tile->masks == 0;
            int clamp_t = (tile->cmt & G_TX_CLAMP) || tile->maskt == 0;
            out->m2.u_clamp = clamp_s ? 1 : 0;
            out->m2.v_clamp = clamp_t ? 1 : 0;
            out->m2.u_flip  = (!clamp_s && (tile->cms & G_TX_MIRROR)) ? 1 : 0;
            out->m2.v_flip  = (!clamp_t && (tile->cmt & G_TX_MIRROR)) ? 1 : 0;
        } else {
            out->m2.u_clamp = 1;
            out->m2.v_clamp = 1;
            out->m2.u_flip  = 0;
            out->m2.v_flip  = 0;
        }
    }

    out->m1.depth_cmp       = z_cmp ? PVR_DEPTHCMP_GEQUAL : PVR_DEPTHCMP_ALWAYS;
    out->m1.depth_write_dis = (z_upd && kind != PVR_KIND_TR) ? 0 : 1;
    if (kind == PVR_KIND_TR) {
        out->m2.blend_src = PVR_BLEND_SRCALPHA;
        out->m2.blend_dst = PVR_BLEND_INVSRCALPHA;
        /* RDP blender: P*A + M*B (othermode_l bits 31..16; in 2-cycle mode the second cycle,
         * bits 29..16, produces the final colour). Map the "colour in over memory" forms to PVR
         * factors so additive glows (B = 1), e.g. the highlighted menu plate, stay additive. */
        uint32_t two_cycle = ((s_othermode_h >> 20) & 0x3u) == 1u;
        uint32_t P = two_cycle ? (s_othermode_l >> 28) & 3u : (s_othermode_l >> 30) & 3u;
        uint32_t A = two_cycle ? (s_othermode_l >> 24) & 3u : (s_othermode_l >> 26) & 3u;
        uint32_t M = two_cycle ? (s_othermode_l >> 20) & 3u : (s_othermode_l >> 22) & 3u;
        uint32_t B = two_cycle ? (s_othermode_l >> 16) & 3u : (s_othermode_l >> 18) & 3u;
        if (P == 0u /* CLR_IN */ && M == 1u /* CLR_MEM */) {
            out->m2.blend_src = (A == 3u) ? PVR_BLEND_ZERO : PVR_BLEND_SRCALPHA;   /* A: 0 -> zero */
            if (B == 2u) out->m2.blend_dst = PVR_BLEND_ONE;                        /* 1 */
            else if (B == 3u) out->m2.blend_dst = PVR_BLEND_ZERO;                  /* 0 */
            else out->m2.blend_dst = PVR_BLEND_INVSRCALPHA;                        /* 1-A, A_MEM */
        }
    }
}

/* pvr_wait_ready() returns when the previous frame STARTS rendering, so the PVR may still be
 * reading that frame's textures while this one is built. Call before freeing a texture whose
 * last use was lru_tick: only one drawn in the previous frame has to wait for the render. */
static void tex_vram_fence(uint32_t lru_tick) {
    if (lru_tick < s_prev_frame_start_lru) return;
    g_dc_tex_fences++;
    pvr_wait_render_done();
}

static void tex_cache_clear(void) {
    pvr_wait_ready();
    pvr_wait_render_done();
    for (int i = 0; i < TEX_CACHE_SIZE; i++) {
        if (s_tex_cache[i].used && s_tex_cache[i].pvr_tex) {
            pvr_mem_free(s_tex_cache[i].pvr_tex);
        }
        s_tex_cache[i].used = 0;
        s_tex_cache[i].pvr_tex = NULL;
        s_tex_cache[i].fast_key = 0;
    }
    memset(s_tile_gen, 0, sizeof(s_tile_gen));
    memset(s_tile_slot, 0, sizeof(s_tile_slot));
}

static inline uint16_t rgba5551_to_argb1555(uint16_t c) {
    return (uint16_t)(((c & 1u) << 15) | (c >> 1));
}

static inline uint16_t rgba8888_to_argb4444(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return (uint16_t)(((a >> 4) << 12) | ((r >> 4) << 8) | ((g >> 4) << 4) | (b >> 4));
}

static uint32_t next_pow2_pvr(uint32_t v, uint32_t max_v) {
    uint32_t p = 8;
    while (p < v && p < max_v) p <<= 1;
    return p;
}

static void refresh_tlut_hashes(void) {
    uint32_t h256 = 2166136261u;
    const uint32_t* w32 = (const uint32_t*)s_tlut;
    for (int p = 0; p < 16; p++) {
        uint32_t hp = 2166136261u;
        for (int k = 0; k < 8; k++) {
            uint32_t v = w32[p * 8 + k];
            hp = (hp ^ v) * 16777619u;
            h256 = (h256 ^ v) * 16777619u;
        }
        s_tlut_hash16[p] = hp ? hp : 1u;
    }
    s_tlut_hash256 = h256 ? h256 : 1u;
}

/* Full 32-bit word FNV-1a hash of s_tmem[tmem_base .. tmem_base + byte_len]
 * Only called once per tile when s_tile_gen[ti] != s_tmem_gen; prevents all hash collisions! */
static inline uint32_t hash_tmem_full(uint32_t tmem_base, uint32_t byte_len, uint32_t h) {
    const uint32_t* w = (const uint32_t*)(s_tmem + (tmem_base & 0xFFCu));
    uint32_t nwords = (byte_len + 3u) >> 2;
    s_st_tex_hash_kb += byte_len;
    /* Two independent FNV lanes: the SH-4 multiplier latency no longer serialises the loop. */
    uint32_t h2 = h ^ 0x9E3779B9u;
    uint32_t i = 0;
    for (; i + 1u < nwords; i += 2u) {
        h  = (h  ^ w[i])      * 16777619u;
        h2 = (h2 ^ w[i + 1u]) * 16777619u;
    }
    if (i < nwords) h = (h ^ w[i]) * 16777619u;
    return (h ^ (h2 >> 7) ^ (h2 << 13)) * 16777619u ^ nwords;
}

static TexCacheSlot* resolve_pvr_texture(int tile_idx) {
    int ti = tile_idx & 7;
    if (s_tile_gen[ti] == s_tmem_gen) {
        return s_tile_slot[ti];
    }

    RdpTile* t = &s_tiles[ti];
    int raw_w = ((int)t->lrs - (int)t->uls) / 4 + 1;
    int raw_h = ((int)t->lrt - (int)t->ult) / 4 + 1;
    if (raw_w <= 1 && t->masks > 0) raw_w = 1 << t->masks;
    if (raw_h <= 1 && t->maskt > 0) raw_h = 1 << t->maskt;
    if (raw_w < 1) raw_w = 1;
    if (raw_h < 1) raw_h = 1;
    /* Only wrap-mask raw_w/raw_h when G_TX_CLAMP is NOT set! */
    if (!(t->cms & G_TX_CLAMP) && t->masks > 0 && (1 << t->masks) < raw_w) raw_w = 1 << t->masks;
    if (!(t->cmt & G_TX_CLAMP) && t->maskt > 0 && (1 << t->maskt) < raw_h) raw_h = 1 << t->maskt;
    if (raw_w > 512) raw_w = 512;
    if (raw_h > 256) raw_h = 256;

    uint32_t tmem_base = (t->tmem << 3) & 0xFFCu;
    uint32_t row_stride = t->line << 3;
    if (row_stride == 0) {
        uint32_t bits = (uint32_t)raw_w * (4u << t->siz);
        row_stride = (bits + 7u) >> 3;
    }
    uint32_t hash_bytes = row_stride * (uint32_t)raw_h;
    if (tmem_base + hash_bytes > 4096u) hash_bytes = 4096u - tmem_base;

    uint32_t tag = (t->fmt << 28) | (t->siz << 26) | (t->palette << 22) |
                   ((t->tmem & 0x1FFu) << 12) | ((uint32_t)t->uls ^ ((uint32_t)t->ult << 4));

    uint32_t fast_key = 0;
#ifndef DC_NO_TEXFAST
    {
        const LoadRec* rr = tmem_region_for(tmem_base, tmem_base + hash_bytes);
        if (rr) {
            uint32_t tl = (s_othermode_h >> 14) & 0x3u;
            uint32_t k = 2166136261u;
            k = (k ^ rr->src) * 16777619u;   k = (k ^ rr->w0) * 16777619u;
            k = (k ^ rr->w1) * 16777619u;    k = (k ^ rr->extra) * 16777619u;
            k = (k ^ rr->sample) * 16777619u; k = (k ^ (tmem_base - rr->lo)) * 16777619u;
            k = (k ^ tag) * 16777619u;       k = (k ^ ((uint32_t)raw_w | ((uint32_t)raw_h << 16))) * 16777619u;
            k = (k ^ (row_stride | (t->cms << 16) | (t->cmt << 18) | (t->masks << 20) | (t->maskt << 24))) * 16777619u;
            if (t->fmt == G_IM_FMT_CI) {
                uint32_t th = (t->siz == G_IM_SIZ_4b) ? s_tlut_hash16[t->palette & 0xFu] : s_tlut_hash256;
                k = (k ^ th ^ tl) * 16777619u;
            }
            fast_key = k ? k : 1u;
            TexFastEnt* fe = &s_tex_fast[fast_key & (TEX_FAST_MAP - 1u)];
            if (fe->key == fast_key && fe->slot && fe->slot->used && fe->slot->fast_key == fast_key) {
                TexCacheSlot* fs = fe->slot;
                fs->lru_tick = ++s_tex_lru_clock;
                s_tile_gen[ti] = s_tmem_gen;
                s_tile_slot[ti] = fs;
                s_st_tex_fast++;
                return fs;
            }
        }
    }
#endif
    tmem_materialize();

    uint32_t h = 2166136261u;
    h = (h ^ s_last_load_addr) * 16777619u;
    h = (h ^ tag) * 16777619u;
    h = hash_tmem_full(tmem_base, hash_bytes, h);

    uint32_t tlut_type = (s_othermode_h >> 14) & 0x3u;
    if (t->fmt == G_IM_FMT_CI) {
        uint32_t th = (t->siz == G_IM_SIZ_4b) ? s_tlut_hash16[t->palette & 0xFu] : s_tlut_hash256;
        h = (h ^ th ^ tlut_type) * 16777619u;
    }
    if (h == 0) h = 1u;

    uint32_t base_idx = h & (TEX_CACHE_SIZE - 1u);
    for (uint32_t probe = 0; probe < 32u; probe++) {
        TexCacheSlot* s = &s_tex_cache[(base_idx + probe) & (TEX_CACHE_SIZE - 1u)];
        if (s->used && s->key_hash == h && s->key_tag == tag &&
            s->orig_w == raw_w && s->orig_h == raw_h) {
            s->lru_tick = ++s_tex_lru_clock;
            s_tile_gen[ti] = s_tmem_gen;
            s_tile_slot[ti] = s;
            if (fast_key) {
                s->fast_key = fast_key;
                s_tex_fast[fast_key & (TEX_FAST_MAP - 1u)].key = fast_key;
                s_tex_fast[fast_key & (TEX_FAST_MAP - 1u)].slot = s;
            }
            return s;
        }
    }

    GDBG(" NEWTEX t%d fmt%u siz%u line%u tmem%u pal%u cms%u cmt%u ms%u mt%u shs%u sht%u sz(%u,%u)-(%u,%u) raw%dx%d tlut%u\n",
         ti, t->fmt, t->siz, t->line, t->tmem, t->palette, t->cms, t->cmt, t->masks, t->maskt, t->shifts, t->shiftt,
         t->uls, t->ult, t->lrs, t->lrt, raw_w, raw_h, tlut_type);
    uint32_t pw = next_pow2_pvr((uint32_t)raw_w, 512);
    uint32_t ph = next_pow2_pvr((uint32_t)raw_h, 256);
    uint32_t pvr_fmt = PVR_TXRFMT_ARGB4444;
    if ((t->fmt == G_IM_FMT_RGBA && t->siz == G_IM_SIZ_16b) ||
        (t->fmt == G_IM_FMT_CI && tlut_type != 3u)) {
        pvr_fmt = PVR_TXRFMT_ARGB1555;
    }

    for (int y = 0; y < raw_h; y++) {
        uint32_t row_off = (tmem_base + (uint32_t)y * row_stride) & 0xFFFu;
        uint16_t* dst = &s_tex_staging[(uint32_t)y * pw];
        /* Odd TMEM rows are stored with 32-bit halves swapped (RDP interleave). */
        const uint32_t sw = ((y & 1) && t->siz != G_IM_SIZ_32b) ? 4u : 0u;
#define TMB(o) s_tmem[((uint32_t)(o) ^ sw) & 0xFFFu]

        for (int x = 0; x < raw_w; x++) {
            uint16_t out_px = 0xFFFFu;
            if (t->fmt == G_IM_FMT_RGBA) {
                if (t->siz == G_IM_SIZ_16b) {
                    uint32_t off = (row_off + (uint32_t)x * 2u) & 0xFFFu;
                    uint16_t c = ((uint16_t)TMB(off) << 8) | TMB(off + 1u);
                    out_px = rgba5551_to_argb1555(c);
                } else if (t->siz == G_IM_SIZ_32b) {
                    uint32_t off = (row_off + (uint32_t)x * 4u) & 0xFFFu;
                    out_px = rgba8888_to_argb4444(
                        TMB(off), TMB(off + 1u),
                        TMB(off + 2u), TMB(off + 3u));
                }
            } else if (t->fmt == G_IM_FMT_CI) {
                uint8_t ci;
                if (t->siz == G_IM_SIZ_4b) {
                    uint8_t byte = TMB(row_off + ((uint32_t)x >> 1));
                    uint8_t nib = (x & 1) ? (byte & 0xFu) : (byte >> 4);
                    ci = (uint8_t)(((t->palette & 0xFu) << 4) | nib);
                } else {
                    ci = TMB(row_off + (uint32_t)x);
                }
                uint16_t tc = s_tlut[ci];
                if (tlut_type == 3u) {
                    uint8_t i8 = (uint8_t)(tc >> 8);
                    uint8_t a8 = (uint8_t)(tc & 0xFFu);
                    out_px = rgba8888_to_argb4444(i8, i8, i8, a8);
                } else {
                    out_px = rgba5551_to_argb1555(tc);
                }
            } else if (t->fmt == G_IM_FMT_IA) {
                if (t->siz == G_IM_SIZ_4b) {
                    uint8_t byte = TMB(row_off + ((uint32_t)x >> 1));
                    uint8_t nib = (x & 1) ? (byte & 0xFu) : (byte >> 4);
                    uint8_t i3 = (nib >> 1) & 0x7u;
                    uint8_t i8 = (uint8_t)((i3 << 5) | (i3 << 2) | (i3 >> 1));
                    uint8_t a8 = (nib & 1u) ? 255u : 0u;
                    out_px = rgba8888_to_argb4444(i8, i8, i8, a8);
                } else if (t->siz == G_IM_SIZ_8b) {
                    uint8_t byte = TMB(row_off + (uint32_t)x);
                    uint8_t i4 = byte >> 4;
                    uint8_t a4 = byte & 0xFu;
                    out_px = (uint16_t)((a4 << 12) | (i4 << 8) | (i4 << 4) | i4);
                } else {
                    uint32_t off = (row_off + (uint32_t)x * 2u) & 0xFFFu;
                    uint8_t i8 = TMB(off);
                    uint8_t a8 = TMB(off + 1u);
                    out_px = rgba8888_to_argb4444(i8, i8, i8, a8);
                }
            } else {
                uint8_t i8;
                if (t->siz == G_IM_SIZ_4b) {
                    uint8_t byte = TMB(row_off + ((uint32_t)x >> 1));
                    uint8_t nib = (x & 1) ? (byte & 0xFu) : (byte >> 4);
                    i8 = (uint8_t)((nib << 4) | nib);
                } else {
                    i8 = TMB(row_off + (uint32_t)x);
                }
                out_px = rgba8888_to_argb4444(i8, i8, i8, i8);
            }
            dst[x] = out_px;
        }

#undef TMB
        int wrap_s = !(t->cms & G_TX_CLAMP) && t->masks != 0;
        for (uint32_t x = (uint32_t)raw_w; x < pw; x++) {
            dst[x] = dst[wrap_s ? (x % (uint32_t)raw_w) : (uint32_t)(raw_w - 1)];
        }
    }

    int wrap_t = !(t->cmt & G_TX_CLAMP) && t->maskt != 0;
    for (uint32_t y = (uint32_t)raw_h; y < ph; y++) {
        uint32_t src_y = wrap_t ? (y % (uint32_t)raw_h) : (uint32_t)(raw_h - 1);
        memcpy(&s_tex_staging[y * pw], &s_tex_staging[src_y * pw], pw * sizeof(uint16_t));
    }

    /* Screen-door alpha: N64 effects such as tire smoke use textures whose texels alternate
     * between transparent and opaque, and rely on the RDP coverage/AA and the VI filter to
     * blur that into a soft cloud. Drawn as punch-through on the PVR it shows as a checker
     * pattern. Detect it (binary alpha with many transitions both ways) and replace it with
     * the 2x2 average, stored as ARGB4444 and drawn translucent. */
    uint8_t dithered = 0, soft_alpha = 0;
    if (raw_w >= 8 && raw_h >= 8) {
        const int a1555 = (pvr_fmt == PVR_TXRFMT_ARGB1555);
        uint32_t trans_h = 0, trans_v = 0, pairs = 0, clear = 0, partial = 0;
        for (int y = 0; y < raw_h; y++) {
            const uint16_t* row = &s_tex_staging[(uint32_t)y * pw];
            const uint16_t* nxt = &s_tex_staging[(uint32_t)((y + 1 < raw_h) ? y + 1 : y) * pw];
            for (int x = 0; x < raw_w; x++) {
                uint32_t a  = a1555 ? (row[x] >> 15) : (row[x] >> 12);
                uint32_t ar = a1555 ? (row[(x + 1 < raw_w) ? x + 1 : x] >> 15) : (row[(x + 1 < raw_w) ? x + 1 : x] >> 12);
                uint32_t ad = a1555 ? (nxt[x] >> 15) : (nxt[x] >> 12);
                if (!a1555 && a != 0 && a != 15) partial++;
                if (a == 0) clear++;
                trans_h += (a != ar);
                trans_v += (a != ad);
                pairs++;
            }
        }
        /* Mostly semi-transparent texels (smoke, dust): coverage-from-alpha on the N64 blends
         * them; a punch-through alpha test would cut them into hard blocks. */
        if (partial * 4u > pairs) soft_alpha = 1;
        if (partial * 20u < pairs && clear * 5u > pairs && clear * 5u < pairs * 4u &&
            trans_h * 10u > pairs * 3u && trans_v * 10u > pairs * 3u) {
            dithered = 1;
            static uint16_t s_tmp_row[2][512];
            for (uint32_t y = 0; y < ph; y++) {
                uint16_t* row = &s_tex_staging[y * pw];
                const uint16_t* nxt = &s_tex_staging[((y + 1 < ph) ? y + 1 : y) * pw];
                uint16_t* out = s_tmp_row[y & 1];
                for (uint32_t x = 0; x < pw; x++) {
                    uint32_t x1 = (x + 1 < pw) ? x + 1 : x;
                    uint16_t px[4] = { row[x], row[x1], nxt[x], nxt[x1] };
                    uint32_t on = 0, r = 0, g = 0, b = 0;
                    for (int k = 0; k < 4; k++) {
                        uint16_t c = px[k];
                        uint32_t opaque = a1555 ? (c >> 15) : ((c >> 12) != 0);
                        if (!opaque) continue;
                        on++;
                        if (a1555) { r += (c >> 10) & 31u; g += (c >> 5) & 31u; b += c & 31u; }
                        else       { r += ((c >> 8) & 15u) * 2u; g += ((c >> 4) & 15u) * 2u; b += (c & 15u) * 2u; }
                    }
                    if (on == 0) { out[x] = 0; continue; }
                    r /= on; g /= on; b /= on;               /* 5-bit channels */
                    uint32_t a4 = (on * 15u + 2u) / 4u;
                    out[x] = (uint16_t)((a4 << 12) | ((r >> 1) << 8) | ((g >> 1) << 4) | (b >> 1));
                }
                /* row y is still read as "nxt" by row y - 1 only, which is already done */
                if (y > 0) memcpy(&s_tex_staging[(y - 1) * pw], s_tmp_row[(y - 1) & 1], pw * sizeof(uint16_t));
            }
            if (ph > 0) memcpy(&s_tex_staging[(ph - 1) * pw], s_tmp_row[(ph - 1) & 1], pw * sizeof(uint16_t));
            pvr_fmt = PVR_TXRFMT_ARGB4444;
        }
        /* The RDP turns this alpha into 3-bit pixel coverage: texels below ~1/8 never show.
         * Without that cut-off the faint fringe turns the whole sprite into a pale square. */
        if ((dithered || soft_alpha) && pvr_fmt == PVR_TXRFMT_ARGB4444) {
            for (uint32_t y = 0; y < ph; y++) {
                uint16_t* row = &s_tex_staging[y * pw];
                for (uint32_t x = 0; x < pw; x++)
                    if ((row[x] >> 12) < 3u) row[x] &= 0x0FFFu;
            }
        }
    }

    TexCacheSlot* target = NULL;
    uint32_t oldest_tick = 0xFFFFFFFFu;
    for (uint32_t probe = 0; probe < 32u; probe++) {
        TexCacheSlot* s = &s_tex_cache[(base_idx + probe) & (TEX_CACHE_SIZE - 1u)];
        if (!s->used) { target = s; break; }
        if (s->lru_tick < s_frame_start_lru && s->lru_tick < oldest_tick) {
            oldest_tick = s->lru_tick;
            target = s;
        }
    }
    if (!target) {
        s_pvr_oom = 1;
        return NULL;
    }
    if (target->used && target->pvr_tex) {
        tex_vram_fence(target->lru_tick);
        pvr_mem_free(target->pvr_tex);
        target->pvr_tex = NULL;
        target->used = 0;
    }

    uint32_t byte_size = pw * ph * 2u;
    s_st_tex_new++;
    pvr_ptr_t pvr_mem = pvr_mem_malloc(byte_size);
    if (!pvr_mem) {
        s_pvr_oom = 1;
        return NULL;
    }

    /* CRITICAL: pvr_txr_load_ex twiddles via CPU uint16_t writes and NEVER touches
     * SH-4 QACR0/QACR1 Store Queues while PVR_LIST_OP_POLY is open! */
    pvr_txr_load_ex(s_tex_staging, pvr_mem, pw, ph, PVR_TXRLOAD_16BPP);
    target->key_hash = h;
    target->key_tag  = tag;
    target->pvr_tex  = pvr_mem;
    target->pw = (uint16_t)pw;
    target->ph = (uint16_t)ph;
    target->orig_w = (uint16_t)raw_w;
    target->orig_h = (uint16_t)raw_h;
    target->inv_pw = 1.0f / (float)pw;
    target->inv_ph = 1.0f / (float)ph;
    target->pvr_fmt = pvr_fmt;
    target->dithered = dithered;
    target->soft_alpha = soft_alpha;
    target->lru_tick = ++s_tex_lru_clock;
    target->used = 1;
    target->fast_key = fast_key;
    if (fast_key) {
        s_tex_fast[fast_key & (TEX_FAST_MAP - 1u)].key = fast_key;
        s_tex_fast[fast_key & (TEX_FAST_MAP - 1u)].slot = target;
    }

    s_tile_gen[ti] = s_tmem_gen;
    s_tile_slot[ti] = target;
    return target;
}

static void eval_combiner_mode(CombinerEval* out) {
    uint32_t a0  = (s_combine_w0 >> 20) & 0xFu;
    uint32_t c0  = (s_combine_w0 >> 15) & 0x1Fu;
    uint32_t Aa0 = (s_combine_w0 >> 12) & 0x7u;
    uint32_t Ac0 = (s_combine_w0 >> 9)  & 0x7u;

    uint32_t b0  = (s_combine_w1 >> 28) & 0xFu;
    uint32_t d0  = (s_combine_w1 >> 15) & 0x7u;
    uint32_t Ab0 = (s_combine_w1 >> 12) & 0x7u;
    uint32_t Ad0 = (s_combine_w1 >> 9)  & 0x7u;

    out->uses_tex = s_tex_enabled && (a0 == 1 || a0 == 2 || b0 == 1 || c0 == 1 || c0 == 2 || c0 == 8 || c0 == 9 ||
                                      d0 == 1 || Aa0 == 1 || Ac0 == 1 || Ad0 == 1);
    out->uses_tex_alpha = (Aa0 == 1 || Aa0 == 2 || Ab0 == 1 || Ab0 == 2 ||
                           Ac0 == 1 || Ac0 == 2 || Ad0 == 1 || Ad0 == 2);

    out->use_shade_rgb = (a0 == 4 || c0 == 4 || d0 == 4);
    out->use_shade_a   = (Aa0 == 4 || Ac0 == 4 || Ad0 == 4);

    float ar = 1, ag = 1, ab = 1;
    float br = 0, bg = 0, bb = 0;
    float cr = 1, cg = 1, cb = 1;
    float dr = 0, dg = 0, db = 0;

    #define PICK_RGB_ABCD(code, R, G, B, def_val) do { \
        switch (code) { \
            case 1: case 2: case 4: case 6: R = 1.0f; G = 1.0f; B = 1.0f; break; \
            case 3: R = s_prim_rgba[0]*(1.f/255.f); G = s_prim_rgba[1]*(1.f/255.f); B = s_prim_rgba[2]*(1.f/255.f); break; \
            case 5: R = s_env_rgba[0]*(1.f/255.f);  G = s_env_rgba[1]*(1.f/255.f);  B = s_env_rgba[2]*(1.f/255.f); break; \
            default: R = (def_val); G = (def_val); B = (def_val); break; \
        } \
    } while (0)

    PICK_RGB_ABCD(a0, ar, ag, ab, 0.0f);
    PICK_RGB_ABCD(b0, br, bg, bb, 0.0f);
    switch (c0) {
        case 1: case 2: case 4: case 6: case 8: case 9: case 11:
            cr = cg = cb = 1.0f; break;
        case 3:
            cr = s_prim_rgba[0]*(1.f/255.f); cg = s_prim_rgba[1]*(1.f/255.f); cb = s_prim_rgba[2]*(1.f/255.f); break;
        case 5:
            cr = s_env_rgba[0]*(1.f/255.f); cg = s_env_rgba[1]*(1.f/255.f); cb = s_env_rgba[2]*(1.f/255.f); break;
        case 10:
            cr = cg = cb = s_prim_rgba[3]*(1.f/255.f); break;
        case 12:
            cr = cg = cb = s_env_rgba[3]*(1.f/255.f); break;
        default:
            cr = cg = cb = 0.0f; break;
    }
    PICK_RGB_ABCD(d0, dr, dg, db, 0.0f);

    float rr = (ar - br) * cr + dr;
    float rg = (ag - bg) * cg + dg;
    float rb = (ab - bb) * cb + db;
    if (rr < 0.0f) rr = 0.0f; else if (rr > 1.0f) rr = 1.0f;
    if (rg < 0.0f) rg = 0.0f; else if (rg > 1.0f) rg = 1.0f;
    if (rb < 0.0f) rb = 0.0f; else if (rb > 1.0f) rb = 1.0f;

    float aa = 1, ba = 0, ca = 1, da = 0;
    #define PICK_A(code, A, def_val) do { \
        switch (code) { \
            case 1: case 2: case 4: case 6: A = 1.0f; break; \
            case 3: A = s_prim_rgba[3]*(1.f/255.f); break; \
            case 5: A = s_env_rgba[3]*(1.f/255.f); break; \
            default: A = (def_val); break; \
        } \
    } while (0)
    PICK_A(Aa0, aa, 0.0f);
    PICK_A(Ab0, ba, 0.0f);
    PICK_A(Ac0, ca, 0.0f);
    PICK_A(Ad0, da, 0.0f);
    float ra = (aa - ba) * ca + da;
    if (ra < 0.0f) ra = 0.0f; else if (ra > 1.0f) ra = 1.0f;

    /* Second combiner cycle (2-cycle mode): its COMBINED input is the cycle-1 result. Without
     * it effects done in cycle 2 are lost, e.g. the main menu tints every plate with
     * COMBINED * PRIM and makes the selected one brighter through PRIM. The model stays
     * "texture x per-vertex colour": cycle 2 references to texels or shade only switch the
     * corresponding flags on, as in cycle 1. */
    if (((s_othermode_h >> 20) & 0x3u) == 1u) {
        uint32_t a1  = (s_combine_w0 >> 5) & 0xFu;
        uint32_t c1  = s_combine_w0 & 0x1Fu;
        uint32_t b1  = (s_combine_w1 >> 24) & 0xFu;
        uint32_t d1  = (s_combine_w1 >> 6) & 0x7u;
        uint32_t Aa1 = (s_combine_w1 >> 21) & 0x7u;
        uint32_t Ac1 = (s_combine_w1 >> 18) & 0x7u;
        uint32_t Ab1 = (s_combine_w1 >> 3) & 0x7u;
        uint32_t Ad1 = s_combine_w1 & 0x7u;
        const float cr1 = rr, cg1 = rg, cb1 = rb, ca1 = ra;
        const int tex1 = out->uses_tex, texa1 = out->uses_tex_alpha;
        const int sh1 = out->use_shade_rgb, sha1 = out->use_shade_a;

        /* (X - COMBINED) * SHADE_ALPHA + COMBINED or (COMBINED - X) * SHADE_ALPHA + X with X =
         * PRIM/ENV: a per-vertex blend towards a constant (fog done in the combiner). Treating
         * shade alpha as 1 would paint the whole surface in X, so do it per vertex instead. */
        out->shade_a_lerp = 0;
        if (c1 == 11u) {
            uint32_t xc = 0;
            if (b1 == 0u && d1 == 0u && (a1 == 3u || a1 == 5u)) { out->shade_a_lerp = 1; xc = a1; }
            else if (a1 == 0u && b1 == d1 && (b1 == 3u || b1 == 5u)) { out->shade_a_lerp = 2; xc = b1; }
            if (out->shade_a_lerp) {
                const uint8_t* src = (xc == 3u) ? s_prim_rgba : s_env_rgba;
                out->lerp_rgb[0] = src[0]; out->lerp_rgb[1] = src[1]; out->lerp_rgb[2] = src[2];
            }
        }

        /* colour A/B/D: 0 combined, 1/2 texel, 3 prim, 4 shade, 5 env, 6 one (D) */
        #define PICK2_RGB(code, isD, R, G, B) do { \
            switch (code) { \
                case 0: R = cr1; G = cg1; B = cb1; break; \
                case 1: case 2: case 4: R = G = B = 1.0f; break; \
                case 3: R = s_prim_rgba[0]*(1.f/255.f); G = s_prim_rgba[1]*(1.f/255.f); B = s_prim_rgba[2]*(1.f/255.f); break; \
                case 5: R = s_env_rgba[0]*(1.f/255.f);  G = s_env_rgba[1]*(1.f/255.f);  B = s_env_rgba[2]*(1.f/255.f); break; \
                case 6: R = G = B = (isD) ? 1.0f : 1.0f; break; \
                default: R = G = B = 0.0f; break; \
            } \
        } while (0)
        float A2r, A2g, A2b, B2r, B2g, B2b, C2r, C2g, C2b, D2r, D2g, D2b;
        PICK2_RGB(a1, 0, A2r, A2g, A2b);
        PICK2_RGB(b1, 0, B2r, B2g, B2b);
        PICK2_RGB(d1, 1, D2r, D2g, D2b);
        switch (c1) {
            case 0: C2r = cr1; C2g = cg1; C2b = cb1; break;
            case 1: case 2: case 4: case 8: case 9: case 11: C2r = C2g = C2b = 1.0f; break;
            case 3: C2r = s_prim_rgba[0]*(1.f/255.f); C2g = s_prim_rgba[1]*(1.f/255.f); C2b = s_prim_rgba[2]*(1.f/255.f); break;
            case 5: C2r = s_env_rgba[0]*(1.f/255.f);  C2g = s_env_rgba[1]*(1.f/255.f);  C2b = s_env_rgba[2]*(1.f/255.f); break;
            case 7: C2r = C2g = C2b = ca1; break;
            case 10: C2r = C2g = C2b = s_prim_rgba[3]*(1.f/255.f); break;
            case 12: C2r = C2g = C2b = s_env_rgba[3]*(1.f/255.f); break;
            default: C2r = C2g = C2b = 0.0f; break;
        }
        #undef PICK2_RGB
        /* alpha A/B/D: 0 combined, 1/2 texel, 3 prim, 4 shade, 5 env, 6 one; C: 1/2 texel,
         * 3 prim, 4 shade, 5 env, others 0 */
        #define PICK2_A(code, isC, A) do { \
            switch (code) { \
                case 0: A = (isC) ? 0.0f : ca1; break; \
                case 1: case 2: case 4: A = 1.0f; break; \
                case 3: A = s_prim_rgba[3]*(1.f/255.f); break; \
                case 5: A = s_env_rgba[3]*(1.f/255.f); break; \
                case 6: A = (isC) ? 0.0f : 1.0f; break; \
                default: A = 0.0f; break; \
            } \
        } while (0)
        float A2a, B2a, C2a, D2a;
        PICK2_A(Aa1, 0, A2a); PICK2_A(Ab1, 0, B2a); PICK2_A(Ac1, 1, C2a); PICK2_A(Ad1, 0, D2a);
        #undef PICK2_A

        if (out->shade_a_lerp) {
            /* colour stays the cycle-1 result; the blend is applied per vertex */
            A2r = cr1; A2g = cg1; A2b = cb1; B2r = B2g = B2b = 0.0f; C2r = C2g = C2b = 1.0f; D2r = D2g = D2b = 0.0f;
        }
        rr = (A2r - B2r) * C2r + D2r;
        rg = (A2g - B2g) * C2g + D2g;
        rb = (A2b - B2b) * C2b + D2b;
        ra = (A2a - B2a) * C2a + D2a;
        if (rr < 0.0f) rr = 0.0f; else if (rr > 1.0f) rr = 1.0f;
        if (rg < 0.0f) rg = 0.0f; else if (rg > 1.0f) rg = 1.0f;
        if (rb < 0.0f) rb = 0.0f; else if (rb > 1.0f) rb = 1.0f;
        if (ra < 0.0f) ra = 0.0f; else if (ra > 1.0f) ra = 1.0f;

        int comb_rgb = (a1 == 0 || b1 == 0 || c1 == 0 || d1 == 0);
        int comb_a_in_rgb = (c1 == 7);
        int comb_a = (Aa1 == 0 || Ab1 == 0 || Ad1 == 0);
        int tex2 = (a1 == 1 || a1 == 2 || b1 == 1 || b1 == 2 || c1 == 1 || c1 == 2 || c1 == 8 || c1 == 9 || d1 == 1 || d1 == 2);
        int texa2 = (Aa1 == 1 || Aa1 == 2 || Ab1 == 1 || Ab1 == 2 || Ac1 == 1 || Ac1 == 2 || Ad1 == 1 || Ad1 == 2);
        out->uses_tex = s_tex_enabled && (tex2 || texa2 || ((comb_rgb || comb_a_in_rgb) && tex1) || (comb_a && tex1));
        out->uses_tex_alpha = texa2 || (comb_a && texa1) || (comb_a_in_rgb && texa1);
        out->use_shade_rgb = (a1 == 4 || c1 == 4 || d1 == 4) || (comb_rgb && sh1);
        out->use_shade_a   = (Aa1 == 4 || Ac1 == 4 || Ad1 == 4) || (comb_a && sha1);
        if (out->shade_a_lerp) {
            out->uses_tex = tex1;
            out->use_shade_rgb = sh1;
        }
    } else {
        out->shade_a_lerp = 0;
    }

    out->mod_rgba[0] = (uint8_t)(rr * 255.0f + 0.5f);
    out->mod_rgba[1] = (uint8_t)(rg * 255.0f + 0.5f);
    out->mod_rgba[2] = (uint8_t)(rb * 255.0f + 0.5f);
    out->mod_rgba[3] = (uint8_t)(ra * 255.0f + 0.5f);

    uint32_t zmode = (s_othermode_l >> 10) & 0x3u;
    int force_bl   = (s_othermode_l & 0x4000u) != 0;
    int cvg_x_a    = (s_othermode_l & 0x1000u) != 0;
    int alpha_cmp  = (s_othermode_l & 0x3u) == 1u;
    /* G_AC_DITHER: the RDP compares alpha against a random threshold, a screen-door pattern
     * that the N64's VI filter smooths into soft transparency (smoke, dust). The PVR has no
     * such filter, so it shows as blocks: blend it as real translucency instead. */
    int alpha_dither = (s_othermode_l & 0x3u) == 3u;
    /* Additive blender form (CLR_IN * A + CLR_MEM * 1): must blend even if the other rules
     * would call it opaque. */
    uint32_t cyc2 = ((s_othermode_h >> 20) & 0x3u) == 1u;
    uint32_t bl_p = cyc2 ? (s_othermode_l >> 28) & 3u : (s_othermode_l >> 30) & 3u;
    uint32_t bl_m = cyc2 ? (s_othermode_l >> 20) & 3u : (s_othermode_l >> 22) & 3u;
    uint32_t bl_b = cyc2 ? (s_othermode_l >> 16) & 3u : (s_othermode_l >> 18) & 3u;
    int additive = force_bl && bl_p == 0u && bl_m == 1u && bl_b == 2u;

    out->is_translucent = (zmode == 2u) || (force_bl && !cvg_x_a && zmode != 0u) ||
                          (force_bl && out->mod_rgba[3] < 250) ||
                          (alpha_dither && (out->uses_tex_alpha || out->use_shade_a || out->mod_rgba[3] < 250)) ||
                          additive;
    out->is_punchthrough = !out->is_translucent && (cvg_x_a || (alpha_cmp && out->uses_tex_alpha));
}

#if !defined(DC_NO_PERF) && defined(RR64_MODE_LOG)
/* Diagnostic: print every new rendering mode the first time it is used, so the mode of an
 * effect (e.g. tire smoke) can be identified by when it shows up in the log. */
static uint32_t s_mode_seen[256];
static uint32_t s_mode_seen_n = 0;
static void log_new_mode(char what, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e, uint32_t f) {
    uint32_t k = 2166136261u;
    k = (k ^ (uint32_t)what) * 16777619u; k = (k ^ a) * 16777619u; k = (k ^ b) * 16777619u;
    k = (k ^ c) * 16777619u; k = (k ^ d) * 16777619u; k = (k ^ e) * 16777619u;
    for (uint32_t i = 0; i < s_mode_seen_n; i++) if (s_mode_seen[i] == k) return;
    if (s_mode_seen_n < 256) s_mode_seen[s_mode_seen_n++] = k;
    printf("[MODE] %c frame %lu cc %06lx:%08lx omh %08lx oml %08lx tex %08lx extra %08lx\n", what,
           (unsigned long)s_frame_no, (unsigned long)a, (unsigned long)b, (unsigned long)c, (unsigned long)d,
           (unsigned long)e, (unsigned long)f);
}
#define LOG_NEW_MODE(...) log_new_mode(__VA_ARGS__)
#else
#define LOG_NEW_MODE(...) do { } while (0)
#endif

static inline void ensure_3d_batch_state(void) {
    int ti = s_active_tile & 7;
    if (!s_batch_state_dirty && (!s_cached_ce.uses_tex || s_tile_gen[ti] == s_tmem_gen)) {
        return;
    }
    uint64_t bt0 = timer_us_gettime64();
    s_st_batches++;
    eval_combiner_mode(&s_cached_ce);
    if (s_cached_ce.uses_tex) {
        uint64_t rt0 = timer_us_gettime64();
        s_cached_3d_tex = resolve_pvr_texture(ti);
        s_st_resolve_us += (uint32_t)(timer_us_gettime64() - rt0);
    } else {
        s_cached_3d_tex = NULL;
    }
    s_cached_3d_kind = PVR_KIND_OP;
    if (s_cached_ce.is_translucent) s_cached_3d_kind = PVR_KIND_TR;
    else if (s_cached_ce.is_punchthrough) s_cached_3d_kind = PVR_KIND_PT;
    if (s_cached_3d_kind != PVR_KIND_TR && s_cached_3d_tex &&
        (s_cached_3d_tex->dithered || (s_cached_3d_kind == PVR_KIND_PT && s_cached_3d_tex->soft_alpha)))
        s_cached_3d_kind = PVR_KIND_TR;   /* smoothed screen-door alpha / soft alpha */

    int z_cmp = (s_geom_mode & G_ZBUFFER) && ((s_othermode_l & 0x10u) != 0);
    int z_upd = (s_geom_mode & G_ZBUFFER) && ((s_othermode_l & 0x20u) != 0);
    s_batch_z_cmp = z_cmp;
    const RdpTile* tile = &s_tiles[ti];
    /* Always enable PVR GEQUAL depth comparison so background/skybox (s_bg_2d_z)
     * stays behind 3D and foreground overlays (s_fg_2d_z) stay in front of 3D! */
    build_poly_hdr_fast(&s_cached_3d_hdr, s_cached_3d_kind, s_cached_3d_tex, tile,
                        1, z_upd, 1, s_cached_ce.uses_tex_alpha);

    float shift_s = 1.0f, shift_t = 1.0f;
    const int shs = (int)tile->shifts, sht = (int)tile->shiftt;
    if (shs > 0 && shs < 11) shift_s = 1.0f / (float)(1 << shs);
    else if (shs >= 11) shift_s = (float)(1 << (16 - shs));
    if (sht > 0 && sht < 11) shift_t = 1.0f / (float)(1 << sht);
    else if (sht >= 11) shift_t = (float)(1 << (16 - sht));

    float inv_pw = s_cached_3d_tex ? s_cached_3d_tex->inv_pw : 1.0f;
    float inv_ph = s_cached_3d_tex ? s_cached_3d_tex->inv_ph : 1.0f;
    s_batch_u_mul = shift_s * inv_pw;
    s_batch_v_mul = shift_t * inv_ph;
    s_batch_u_off = -((float)tile->uls * 0.25f) * inv_pw;
    s_batch_v_off = -((float)tile->ult * 0.25f) * inv_ph;

    s_batch_zs_prim = (s_othermode_l & 0x4u) != 0;
    uint32_t zmode = (s_othermode_l >> 10) & 0x3u;
    s_batch_z_bias = (zmode == 3u) ? 1.002f : 1.0f;
    s_batch_prim_z = 2.0f * (1.0f - (float)s_prim_depth_z * (1.0f / 32736.0f));
    if (s_batch_prim_z < 0.000015f) s_batch_prim_z = 0.000015f;

    LOG_NEW_MODE('T', s_combine_w0, s_combine_w1, s_othermode_h, s_othermode_l,
                 (tile->fmt << 28) | (tile->siz << 24) | ((uint32_t)(s_cached_3d_tex ? s_cached_3d_tex->orig_w : 0) << 12) |
                 (uint32_t)(s_cached_3d_tex ? s_cached_3d_tex->orig_h : 0),
                 ((uint32_t)s_cached_3d_kind << 28) | ((uint32_t)s_cached_ce.uses_tex << 24) |
                 ((uint32_t)s_cached_ce.uses_tex_alpha << 20) | ((uint32_t)s_proj_is_ortho << 16) |
                 (s_geom_mode & 0xFFFFu));
    GDBG(" BATCH tex%d tile%d en%d cc%06x:%08x omh%08x oml%08x kind%d ortho%d zc%d sc(%.3f,%.3f) geo%06x\n",
         s_cached_ce.uses_tex, ti, s_tex_enabled, s_combine_w0, s_combine_w1, s_othermode_h, s_othermode_l,
         s_cached_3d_kind, s_proj_is_ortho, z_cmp, s_tex_scale_s, s_tex_scale_t, s_geom_mode);
    s_batch_state_dirty = 0;
    s_op_submitted_cur_hdr = 0;
    s_fill_gen++;
    s_st_batch_us += (uint32_t)(timer_us_gettime64() - bt0);
}

static void defer_tri(DeferredBatch* batches, uint32_t* batch_cnt, uint32_t max_batches,
                      DeferredTri* tris, uint32_t* tri_cnt, uint32_t max_tris,
                      const pvr_poly_hdr_t* hdr, const pvr_vertex_t v[3]) {
    if (*tri_cnt >= max_tris) return;

    int need_new_batch = (*batch_cnt == 0);
    if (!need_new_batch) {
        const uint32_t* a = (const uint32_t*)&batches[*batch_cnt - 1].hdr;
        const uint32_t* b = (const uint32_t*)hdr;
        if ((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]) | (a[3] ^ b[3])) {
            need_new_batch = 1;
        }
    }
    if (need_new_batch) {
        if (*batch_cnt >= max_batches) return;
        DeferredBatch* b = &batches[(*batch_cnt)++];
        b->hdr = *hdr;
        b->first_tri = *tri_cnt;
        b->num_tris = 0;
    }
    DeferredBatch* cur = &batches[*batch_cnt - 1];
    tris[*tri_cnt].v[0] = v[0];
    tris[*tri_cnt].v[1] = v[1];
    tris[*tri_cnt].v[2] = v[2];
    tris[*tri_cnt].v[0].flags = PVR_CMD_VERTEX;
    tris[*tri_cnt].v[1].flags = PVR_CMD_VERTEX;
    tris[*tri_cnt].v[2].flags = PVR_CMD_VERTEX_EOL;
    (*tri_cnt)++;
    cur->num_tris++;
}

static inline void sq_emit_hdr(const pvr_poly_hdr_t* hdr) {
    pvr_poly_hdr_t* dst = (pvr_poly_hdr_t*)vb_target();
    *dst = *hdr;
    vb_commit(dst);
}

static inline void sq_emit_vert(const pvr_vertex_t* v) {
    pvr_vertex_t* dst = (pvr_vertex_t*)vb_target();
    *dst = *v;
    vb_commit(dst);
}

static void handle_vtx(uint8_t* rdram, uint32_t w0, uint32_t w1) {
    ensure_mvp();
    uint32_t n = (w0 >> 12) & 0xFFu;
    uint32_t vend = (w0 >> 1) & 0x7Fu;
    uint32_t v0 = (vend >= n) ? (vend - n) : 0u;
    if (v0 + n > MAX_RSP_VERTS) {
        if (v0 >= MAX_RSP_VERTS) return;
        n = MAX_RSP_VERTS - v0;
    }

    uint32_t vaddr = resolve_seg_addr(w1);
    rdram = snap_base(rdram, vaddr, n * 16u);
    s_st_verts += n;
    strip_flush(); /* the strip refers to vertex slots that are about to be overwritten */
    int do_light  = (s_geom_mode & G_LIGHTING) != 0;
    int do_texgen = (s_geom_mode & G_TEXTURE_GEN) != 0;
    int do_fog    = (s_geom_mode & G_FOG) != 0;
    const float (*mv)[4] = s_model_stack[s_model_sp];

    float sx_mul = s_vp_scale_x * s_vi_scale_x;
    float sy_mul = -s_vp_scale_y * s_vi_scale_y;
    float sx_add = s_vp_trans_x * s_vi_scale_x;
    float sy_add = s_vp_trans_y * s_vi_scale_y;
    float us_mul = s_tex_scale_s * (1.0f / 32.0f);
    float vt_mul = s_tex_scale_t * (1.0f / 32.0f);
    float fog_mul_f = (float)s_fog_mul;
    float fog_ofs_f = (float)s_fog_ofs;

    /* SH-4 matrix unit: XMTRX holds the MVP and ftrv transforms a vertex in one instruction.
     * ftrv treats the matrix in memory as column-major, which is exactly the row-vector *
     * matrix product the N64 uses (c_j = sum_i v_i * m[i][j]). */
    mat_load(&s_mvp_mtx);

    for (uint32_t i = 0; i < n; i++) {
        uint32_t va = (vaddr + i * 16u) & DC_RDRAM_MASK;
        __builtin_prefetch(rdram + ((va + 32u) & DC_RDRAM_MASK));

        /* One N64 vertex is 4 words (RDRAM is stored word-swapped, so each word reads
         * natively): x|y, z|flag, s|t, r|g|b|a (or nx|ny|nz|a when lit). */
        const uint32_t* vw = (const uint32_t*)(rdram + (va & ~3u));
        const uint32_t w_xy = vw[0], w_z = vw[1], w_st = vw[2], w_c = vw[3];
        float vx = (float)(int16_t)(w_xy >> 16);
        float vy = (float)(int16_t)w_xy;
        float vz = (float)(int16_t)(w_z >> 16);
        float cx = vx, cy = vy, cz = vz, cw = 1.0f;
        mat_trans_nodiv(cx, cy, cz, cw);

        int16_t tc_s = (int16_t)(w_st >> 16);
        int16_t tc_t = (int16_t)w_st;

        RspVert* dst = &s_verts[v0 + i];
        s_vc_tag[v0 + i] = 0;
        dst->cx = cx; dst->cy = cy; dst->cz = cz; dst->cw = cw;

        /* The game runs "F3DEX.NoN" (no near clipping): vertices with w < 0 are drawn,
         * not clipped. A signed 1/cw divide rotates every w < 0 triangle 180 degrees
         * around the viewport center (visible as upside-down cars and floating scenery),
         * while on real hardware they render upright. Dividing by |w| reproduces the
         * correct on-screen placement for both w signs. */
        float aw = fabsf(cw);
        uint8_t clip = 0;
        if (cx < -aw)   clip |= 0x01;
        if (cx >  aw)   clip |= 0x02;
        if (cy < -aw)   clip |= 0x04;
        if (cy >  aw)   clip |= 0x08;
        if (aw < 0.1f)  clip |= 0x10;
        dst->clip = clip;

        if (aw >= 0.1f) {
            /* Only vertices inside the depth range vote: z/w lies in [-1, 1] in front of the
             * camera whatever the w sign convention, while points behind it always give
             * z/w > 1. Counting everything let scenery behind a turning camera win the vote
             * and flip the front side, culling the real terrain (demo camera pans). */
            if (fabsf(cz) <= aw) {
                if (cw < 0.0f) s_vtx_neg_cnt++; else s_vtx_pos_cnt++;
            }
            float iw = NDC_SIGN * frsqrt(aw * aw); /* fsrra: 1/|w| without fdiv */
            dst->inv_w = fabsf(iw);
            dst->dk = s_depth_k;
            dst->sx = cx * iw * sx_mul + sx_add;
            dst->sy = cy * iw * sy_mul + sy_add;
        } else {
            dst->inv_w = 10.0f;
            dst->dk = s_depth_k;
            dst->sx = 0.0f;
            dst->sy = 0.0f;
        }

        if (do_light) {
            float nx = (float)(int8_t)(w_c >> 24);
            float ny = (float)(int8_t)(w_c >> 16);
            float nz = (float)(int8_t)(w_c >> 8);
            uint8_t alpha = (uint8_t)w_c;

            float wx = nx * mv[0][0] + ny * mv[1][0] + nz * mv[2][0];
            float wy = nx * mv[0][1] + ny * mv[1][1] + nz * mv[2][1];
            float wz = nx * mv[0][2] + ny * mv[1][2] + nz * mv[2][2];
            float len2 = fipr_magnitude_sqr(wx, wy, wz, 0.0f);
            if (len2 > 1e-6f) {
                float inv_l = frsqrt(len2);
                wx *= inv_l; wy *= inv_l; wz *= inv_l;
            }

            int amb = (s_num_lights >= 0 && s_num_lights < 8) ? s_num_lights : 0;
            float lr = s_lights[amb].col[0];
            float lg = s_lights[amb].col[1];
            float lb = s_lights[amb].col[2];

            for (int l = 0; l < s_num_lights; l++) {
                float dot = fipr(wx, wy, wz, 0.0f,
                                 s_lights[l].ndir[0], s_lights[l].ndir[1], s_lights[l].ndir[2], 0.0f);
                if (dot > 0.0f) {
                    lr += dot * s_lights[l].col[0];
                    lg += dot * s_lights[l].col[1];
                    lb += dot * s_lights[l].col[2];
                }
            }
            dst->r = (lr > 255.0f) ? 255u : (uint8_t)lr;
            dst->g = (lg > 255.0f) ? 255u : (uint8_t)lg;
            dst->b = (lb > 255.0f) ? 255u : (uint8_t)lb;
            dst->a = alpha;

            if (do_texgen) {
                dst->u = (wx * 0.5f + 0.5f) * 32.0f * s_tex_scale_s;
                dst->v = (wy * 0.5f + 0.5f) * 32.0f * s_tex_scale_t;
            } else {
                dst->u = (float)tc_s * us_mul;
                dst->v = (float)tc_t * vt_mul;
            }
        } else {
            dst->r = (uint8_t)(w_c >> 24);
            dst->g = (uint8_t)(w_c >> 16);
            dst->b = (uint8_t)(w_c >> 8);
            dst->a = (uint8_t)w_c;
            dst->u = (float)tc_s * us_mul;
            dst->v = (float)tc_t * vt_mul;
        }

        if (i < 4) GDBG("  v%u xyz(%d,%d,%d) st(%d,%d) clip(%.1f,%.1f,%.1f,%.1f) scr(%.1f,%.1f)\n", v0 + i,
                        (int)vx, (int)vy, (int)vz, tc_s, tc_t, cx, cy, cz, cw, dst->sx, dst->sy);
        if (do_fog && cw >= 0.1f) {
            float f = (cz * dst->inv_w) * fog_mul_f + fog_ofs_f;
            if (f < 0.0f) f = 0.0f; else if (f > 255.0f) f = 255.0f;
            dst->fog_a = (uint8_t)f;
        } else {
            dst->fog_a = 0;
        }
    }
}

static inline void fill_pvr_vert(pvr_vertex_t* out, const RspVert* sv, uint32_t flags,
                                 const CombinerEval* ce, float override_z) {
    out->flags = flags;
    out->x = sv->sx;
    out->y = sv->sy;

    float pz;
    if (override_z > 0.0f) {
        pz = override_z;
    } else if (s_batch_zs_prim) {
        pz = s_batch_prim_z;
    } else {
        pz = sv->inv_w * sv->dk * s_batch_z_bias;
        if (pz < 0.000015f) pz = 0.000015f;
        else if (pz > 15.0f) pz = 15.0f;
    }
    out->z = pz;

    out->u = sv->u * s_batch_u_mul + s_batch_u_off;
    out->v = sv->v * s_batch_v_mul + s_batch_v_off;

    uint32_t cr = ce->use_shade_rgb ? ((sv->r * ce->mod_rgba[0]) >> 8) : ce->mod_rgba[0];
    uint32_t cg = ce->use_shade_rgb ? ((sv->g * ce->mod_rgba[1]) >> 8) : ce->mod_rgba[1];
    uint32_t cb = ce->use_shade_rgb ? ((sv->b * ce->mod_rgba[2]) >> 8) : ce->mod_rgba[2];
    uint32_t ca = ce->use_shade_a   ? ((sv->a * ce->mod_rgba[3]) >> 8) : ce->mod_rgba[3];

    uint32_t orr = 0, org = 0, orb = 0;
    if (ce->shade_a_lerp) {
        /* texture * colour * (1 - f) + X * f: the X part goes to the offset colour, which
         * the PVR adds after texturing */
        uint32_t f = (ce->shade_a_lerp == 1) ? sv->a : (255u - sv->a);
        uint32_t inv_f = 255u - f;
        cr = (cr * inv_f) >> 8;
        cg = (cg * inv_f) >> 8;
        cb = (cb * inv_f) >> 8;
        orr = (ce->lerp_rgb[0] * f) >> 8;
        org = (ce->lerp_rgb[1] * f) >> 8;
        orb = (ce->lerp_rgb[2] * f) >> 8;
    }
    if (sv->fog_a > 0) {
        uint32_t inv_f = 255u - sv->fog_a;
        cr = (cr * inv_f) >> 8;
        cg = (cg * inv_f) >> 8;
        cb = (cb * inv_f) >> 8;
        orr = ((orr * inv_f) >> 8) + ((s_fog_rgba[0] * sv->fog_a) >> 8);
        org = ((org * inv_f) >> 8) + ((s_fog_rgba[1] * sv->fog_a) >> 8);
        orb = ((orb * inv_f) >> 8) + ((s_fog_rgba[2] * sv->fog_a) >> 8);
    }
    if (orr > 255u) orr = 255u;
    if (org > 255u) org = 255u;
    if (orb > 255u) orb = 255u;
    out->oargb = (orr | org | orb) ? ((0xFFu << 24) | (orr << 16) | (org << 8) | orb) : 0u;
    out->argb = (ca << 24) | (cr << 16) | (cg << 8) | cb;
}

static inline int in_vert_buf(const RspVert* v) {
    return v >= s_verts && v < s_verts + MAX_RSP_VERTS;
}

static inline const pvr_vertex_t* cached_pvr_vert(uint32_t idx) {
    if (s_vc_tag[idx] != s_fill_gen) {
        fill_pvr_vert(&s_vc[idx], &s_verts[idx], PVR_CMD_VERTEX, &s_cached_ce, 0.0f);
        s_vc_tag[idx] = s_fill_gen;
    }
    return &s_vc[idx];
}

/* Write a prepared vertex to the TA through the store queue with the given command word. */
static inline void sq_put_vert(const pvr_vertex_t* src, uint32_t flags) {
    uint32_t* d = (uint32_t*)vb_target();
    const uint32_t* w = (const uint32_t*)src;
    d[0] = flags; d[1] = w[1]; d[2] = w[2]; d[3] = w[3];
    d[4] = w[4];  d[5] = w[5]; d[6] = w[6]; d[7] = w[7];
    vb_commit(d);
}

static void strip_flush(void) {
    if (s_strip_open) {
        sq_put_vert(&s_strip_pend, PVR_CMD_VERTEX_EOL);
        s_strip_open = 0;
    }
}

/* Vertex for the TA: cached conversion when it is an unmodified RSP vertex. */
static inline void put_vert(pvr_vertex_t* scratch, const RspVert* v, uint32_t flags,
                            const CombinerEval* ce, float override_z, int to_sq) {
    if (override_z <= 0.0f && in_vert_buf(v)) {
        const pvr_vertex_t* cv = cached_pvr_vert((uint32_t)(v - s_verts));
        if (to_sq) { sq_put_vert(cv, flags); return; }
        *scratch = *cv;
        scratch->flags = flags;
        return;
    }
    if (to_sq) {
        pvr_vertex_t* d = (pvr_vertex_t*)vb_target();
        fill_pvr_vert(d, v, flags, ce, override_z);
        vb_commit(d);
        return;
    }
    fill_pvr_vert(scratch, v, flags, ce, override_z);
}

/* Opaque, unclipped triangle of RSP vertices ia, ib, ic: extend the open strip when it shares
 * the strip's last edge, otherwise start a new one. PVR culling is off, so winding is free. */
static void op_strip_tri_impl(uint32_t ia, uint32_t ib, uint32_t ic);
static void op_strip_tri(uint32_t ia, uint32_t ib, uint32_t ic) {
    samp_emit_begin();
    op_strip_tri_impl(ia, ib, ic);
    samp_emit_end();
}
static void op_strip_tri_impl(uint32_t ia, uint32_t ib, uint32_t ic) {
    s_st_tri_out++;
    if (!s_op_submitted_cur_hdr) {
        strip_flush();
        s_op_submitted_cur_hdr = 1;
        sq_emit_hdr(&s_cached_3d_hdr);
    } else if (s_strip_open) {
        const uint32_t i1 = s_strip_i1, i2 = s_strip_i2;
        int h1 = (ia == i1) + (ib == i1) + (ic == i1);
        int h2 = (ia == i2) + (ib == i2) + (ic == i2);
        if (h1 == 1 && h2 == 1) {
            uint32_t nw = (ia != i1 && ia != i2) ? ia : (ib != i1 && ib != i2) ? ib : ic;
            if (nw != i1 && nw != i2) {
                sq_put_vert(&s_strip_pend, PVR_CMD_VERTEX);
                s_strip_pend = *cached_pvr_vert(nw);
                s_strip_i1 = i2;
                s_strip_i2 = nw;
                s_st_strip_join++;
                return;
            }
        }
        strip_flush();
    }
    sq_put_vert(cached_pvr_vert(ia), PVR_CMD_VERTEX);
    sq_put_vert(cached_pvr_vert(ib), PVR_CMD_VERTEX);
    s_strip_pend = *cached_pvr_vert(ic);
    s_strip_i1 = ib;
    s_strip_i2 = ic;
    s_strip_open = 1;
}

static RspVert lerp_vert_scr(const RspVert* a, const RspVert* b, float t) {
    RspVert r;
    r.cx = 0.0f; r.cy = 0.0f; r.cz = 0.0f; r.cw = 1.0f;
    r.sx = a->sx + t * (b->sx - a->sx);
    r.sy = a->sy + t * (b->sy - a->sy);
    /* Screen-space cut: 1/w is linear on screen but u, v are not. Interpolate u/w, v/w and
     * divide back, otherwise textures on large near triangles slide at the cut. */
    r.inv_w = a->inv_w + t * (b->inv_w - a->inv_w);
    r.dk = a->dk;
    if (r.inv_w > 1e-12f) {
        float ri = 1.0f / r.inv_w;
        r.u = (a->u * a->inv_w + t * (b->u * b->inv_w - a->u * a->inv_w)) * ri;
        r.v = (a->v * a->inv_w + t * (b->v * b->inv_w - a->v * a->inv_w)) * ri;
    } else {
        r.u = a->u + t * (b->u - a->u);
        r.v = a->v + t * (b->v - a->v);
    }
    r.r = (uint8_t)(a->r + t * ((int)b->r - (int)a->r));
    r.g = (uint8_t)(a->g + t * ((int)b->g - (int)a->g));
    r.b = (uint8_t)(a->b + t * ((int)b->b - (int)a->b));
    r.a = (uint8_t)(a->a + t * ((int)b->a - (int)a->a));
    r.fog_a = (uint8_t)(a->fog_a + t * ((int)b->fog_a - (int)a->fog_a));
    r.clip = 0;
    return r;
}

/* Sutherland-Hodgman clip of a screen-space polygon against the scissor rect. */
static int clip_poly_scissor(RspVert* poly, int n) {
    for (int plane = 0; plane < 4 && n > 0; plane++) {
        RspVert out[8];
        int m = 0;
        for (int i = 0, j = n - 1; i < n; j = i++) {
            const RspVert* cur = &poly[i];
            const RspVert* prv = &poly[j];
            float cd, pd;
            switch (plane) {
                case 0: cd = cur->sx - s_clip_x0; pd = prv->sx - s_clip_x0; break;
                case 1: cd = s_clip_x1 - cur->sx; pd = s_clip_x1 - prv->sx; break;
                case 2: cd = cur->sy - s_clip_y0; pd = prv->sy - s_clip_y0; break;
                default: cd = s_clip_y1 - cur->sy; pd = s_clip_y1 - prv->sy; break;
            }
            int cin = (cd >= 0.0f), pin = (pd >= 0.0f);
            if (cin != pin) {
                float t = pd / (pd - cd);
                if (m < 8) out[m++] = lerp_vert_scr(prv, cur, t);
            }
            if (cin && m < 8) out[m++] = *cur;
        }
        n = (m > 8) ? 8 : m;
        for (int i = 0; i < n; i++) poly[i] = out[i];
    }
    return n;
}

static void emit_pvr_tri_impl(const RspVert* a, const RspVert* b, const RspVert* c,
                              const CombinerEval* ce, float override_z);
static void emit_pvr_tri(const RspVert* a, const RspVert* b, const RspVert* c,
                         const CombinerEval* ce, float override_z) {
    samp_emit_begin();
    emit_pvr_tri_impl(a, b, c, ce, override_z);
    samp_emit_end();
}
static void emit_pvr_tri_impl(const RspVert* a, const RspVert* b, const RspVert* c,
                              const CombinerEval* ce, float override_z) {
    s_st_tri_out++;
    if (s_cached_3d_kind == PVR_KIND_OP) {
        strip_flush();
        if (!s_op_submitted_cur_hdr) {
            s_op_submitted_cur_hdr = 1;
            sq_emit_hdr(&s_cached_3d_hdr);
        }
        put_vert(NULL, a, PVR_CMD_VERTEX, ce, override_z, 1);
        put_vert(NULL, b, PVR_CMD_VERTEX, ce, override_z, 1);
        put_vert(NULL, c, PVR_CMD_VERTEX_EOL, ce, override_z, 1);
    } else {
        pvr_vertex_t pv[3];
        put_vert(&pv[0], a, PVR_CMD_VERTEX, ce, override_z, 0);
        put_vert(&pv[1], b, PVR_CMD_VERTEX, ce, override_z, 0);
        put_vert(&pv[2], c, PVR_CMD_VERTEX_EOL, ce, override_z, 0);

        if (s_cached_3d_kind == PVR_KIND_PT) {
            defer_tri(s_pt_batches, &s_pt_batch_cnt, MAX_PT_BATCHES,
                      s_pt_tris, &s_pt_tri_cnt, MAX_PT_TRIS, &s_cached_3d_hdr, pv);
        } else {
            defer_tri(s_tr_batches, &s_tr_batch_cnt, MAX_TR_BATCHES,
                      s_tr_tris, &s_tr_tri_cnt, MAX_TR_TRIS, &s_cached_3d_hdr, pv);
        }
    }
}

#ifdef RR64_TRI_DUMP
static uint32_t s_dump_left = 0;   /* triangles still to print in the dump frame */
int g_rr64_quiet = 0;
static uint32_t s_dump_seen = 0;
#endif
/* California Speed draws HUD pieces as 3D with Z_CMP off after the course. Road Rash 64 draws
 * scenery that way (far terrain strips, water), which must stay depth sorted: as an overlay
 * it showed through the hills. Off: such triangles keep their own depth. */
int g_dc_zoff_3d_overlay = 0;
static void emit_single_clipped_tri(const RspVert* a, const RspVert* b, const RspVert* c) {
#ifdef RR64_TRI_DUMP
    if (s_dump_left && fminf(a->sy, fminf(b->sy, c->sy)) < 400.0f && fmaxf(a->sy, fmaxf(b->sy, c->sy)) > 400.0f && fminf(a->sx, fminf(b->sx, c->sx)) < 320.0f && fmaxf(a->sx, fmaxf(b->sx, c->sx)) > 320.0f) {
        s_dump_seen++;
        if (1) {
            s_dump_left--;
            if (0) printf("[P] %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f\n", s_proj_mtx[0][0], s_proj_mtx[1][1], s_proj_mtx[2][2], s_proj_mtx[3][2],
                   s_proj_mtx[0][3], s_proj_mtx[1][3], s_proj_mtx[2][3], s_proj_mtx[3][3]);
            printf("[TRI] #%lu scr (%d,%d)(%d,%d)(%d,%d) iw %.5f %.5f %.5f nz %.4f %.4f cw %.1f clip %x%x%x ortho %d zc %d d3 %d kind %d geom %lx oml %lx\n",
                   (unsigned long)s_dump_seen, (int)a->sx, (int)a->sy, (int)b->sx, (int)b->sy, (int)c->sx, (int)c->sy,
                   a->inv_w, b->inv_w, c->inv_w, a->cz / a->cw, c->cz / c->cw, a->cw, a->clip, b->clip, c->clip, s_proj_is_ortho, s_batch_z_cmp, s_has_drawn_3d,
                   (int)s_cached_3d_kind, (unsigned long)s_geom_mode, (unsigned long)s_othermode_l);
        }
    }
#endif
    uint32_t cull = s_geom_mode & (G_CULL_FRONT | G_CULL_BACK);
    if (cull && cull != (G_CULL_FRONT | G_CULL_BACK)) {
        float area = (b->sx - a->sx) * (c->sy - a->sy) - (c->sx - a->sx) * (b->sy - a->sy);
        if ((cull & G_CULL_BACK) && area >= 0.0f) return;
        if ((cull & G_CULL_FRONT) && area <= 0.0f) return;
    }

    /* Clip to the scissor (full screen when unset). This is also the guard band: polygons
     * reaching thousands of pixels off-screen are slow for the PVR and lose precision, so
     * they must be trimmed here. Only triangles crossing an edge pay for it. */
    float minx = fminf(a->sx, fminf(b->sx, c->sx)), maxx = fmaxf(a->sx, fmaxf(b->sx, c->sx));
    float miny = fminf(a->sy, fminf(b->sy, c->sy)), maxy = fmaxf(a->sy, fmaxf(b->sy, c->sy));
    if (maxx < s_sc_x0 || minx > s_sc_x1 || maxy < s_sc_y0 || miny > s_sc_y1) return;
    int need_clip = (minx < s_clip_x0 || maxx > s_clip_x1 || miny < s_clip_y0 || maxy > s_clip_y1);

    float override_z = 0.0f;
    if (s_proj_is_ortho) {
        if (!s_has_drawn_3d) {
            s_bg_2d_z += 0.000000002f;
            if (s_bg_2d_z > 0.000012f) s_bg_2d_z = 0.000012f;
            override_z = s_bg_2d_z;
        } else {
            s_fg_2d_z += 0.005f;
            override_z = s_fg_2d_z;
        }
    } else if (!s_batch_z_cmp && !s_has_drawn_3d) {
        /* Skybox / backdrop drawn with Z_CMP off before the 3D course */
        s_bg_2d_z += 0.000000002f;
        if (s_bg_2d_z > 0.000012f) s_bg_2d_z = 0.000012f;
        override_z = s_bg_2d_z;
    } else if (!s_batch_z_cmp && g_dc_zoff_3d_overlay) {
        /* 3D drawn with Z_CMP off after the course is an overlay (e.g. the speedometer
         * needle, a quad at w ~ 3200 drawn right before the dial): it must not be depth
         * tested against the scene, so it goes in front like the 2D HUD. */
        s_fg_2d_z += 0.005f;
        override_z = s_fg_2d_z;
    } else {
        s_has_drawn_3d = 1;
    }

    const CombinerEval* ce = &s_cached_ce;
    if (!need_clip) {
        if (override_z <= 0.0f && s_cached_3d_kind == PVR_KIND_OP &&
            in_vert_buf(a) && in_vert_buf(b) && in_vert_buf(c)) {
            uint32_t ia = (uint32_t)(a - s_verts), ib = (uint32_t)(b - s_verts), ic = (uint32_t)(c - s_verts);
            if (ia != ib && ib != ic && ia != ic) {
                op_strip_tri(ia, ib, ic);
                return;
            }
        }
        emit_pvr_tri(a, b, c, ce, override_z);
        return;
    }
    RspVert poly[8];
    poly[0] = *a; poly[1] = *b; poly[2] = *c;
    s_st_clipped++;
    int n = clip_poly_scissor(poly, 3);
    for (int k = 1; k + 1 < n; k++) {
        emit_pvr_tri(&poly[0], &poly[k], &poly[k + 1], ce, override_z);
    }
}

/* Distance from the camera plane (in clip-space w) at which straddling triangles are cut.
 * Small enough that the cut lies far outside the screen for anything not dead ahead. */
#define CAM_PLANE_EPS 10.0f

/* Point on edge in_v -> out_v where w == target_w, projected through |w| exactly as
 * handle_vtx projects ordinary vertices. */
static RspVert lerp_vert_w(const RspVert* in_v, const RspVert* out_v, float target_w) {
    float denom = in_v->cw - out_v->cw;
    float t = (fabsf(denom) > 1e-6f) ? ((in_v->cw - target_w) / denom) : 0.0f;
    if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;

    RspVert r;
    r.cx = in_v->cx + t * (out_v->cx - in_v->cx);
    r.cy = in_v->cy + t * (out_v->cy - in_v->cy);
    r.cz = in_v->cz + t * (out_v->cz - in_v->cz);
    r.cw = target_w;
    float iw = NDC_SIGN / fabsf(target_w);
    r.inv_w = fabsf(iw);
    r.dk = in_v->dk;
    r.sx = r.cx * iw * (s_vp_scale_x * s_vi_scale_x) + s_vp_trans_x * s_vi_scale_x;
    r.sy = r.cy * iw * (-s_vp_scale_y * s_vi_scale_y) + s_vp_trans_y * s_vi_scale_y;
    r.u = in_v->u + t * (out_v->u - in_v->u);
    r.v = in_v->v + t * (out_v->v - in_v->v);
    r.r = (uint8_t)(in_v->r + t * ((int)out_v->r - (int)in_v->r));
    r.g = (uint8_t)(in_v->g + t * ((int)out_v->g - (int)in_v->g));
    r.b = (uint8_t)(in_v->b + t * ((int)out_v->b - (int)in_v->b));
    r.a = (uint8_t)(in_v->a + t * ((int)out_v->a - (int)in_v->a));
    r.fog_a = (uint8_t)(in_v->fog_a + t * ((int)out_v->fog_a - (int)in_v->fog_a));
    r.clip = 0;
    return r;
}

/* Clip a triangle to the half-space sign * w >= CAM_PLANE_EPS (sign = +1 or -1).
 * Returns the vertex count of the remaining convex polygon (0, 3 or 4). */
static int clip_tri_w_side(const RspVert tri[3], float sign, RspVert out[4]) {
    const float lim = sign * CAM_PLANE_EPS;
    int n = 0;
    for (int e = 0; e < 3; e++) {
        const RspVert* cur = &tri[e];
        const RspVert* nxt = &tri[(e + 1) % 3];
        int cur_in = (sign * cur->cw >= CAM_PLANE_EPS);
        int nxt_in = (sign * nxt->cw >= CAM_PLANE_EPS);
        if (cur_in && n < 4) out[n++] = *cur;
        if (cur_in != nxt_in && n < 4) out[n++] = cur_in ? lerp_vert_w(cur, nxt, lim) : lerp_vert_w(nxt, cur, lim);
    }
    return n;
}

static inline void submit_triangle_impl(uint32_t i0, uint32_t i1, uint32_t i2);
static inline void submit_triangle(uint32_t i0, uint32_t i1, uint32_t i2) {
    if (__builtin_expect(((++s_samp_ctr) & 7u) != 0, 1)) {
        submit_triangle_impl(i0, i1, i2);
        return;
    }
    s_samp_on = 1;
    uint64_t t0 = timer_ns_gettime64();
    submit_triangle_impl(i0, i1, i2);
    s_st_samp_total_ns += timer_ns_gettime64() - t0;
    s_st_samp_n++;
    s_samp_on = 0;
}
static inline void submit_triangle_impl(uint32_t i0, uint32_t i1, uint32_t i2) {
    if (i0 >= MAX_RSP_VERTS || i1 >= MAX_RSP_VERTS || i2 >= MAX_RSP_VERTS) return;
    const RspVert* v0 = &s_verts[i0];
    const RspVert* v1 = &s_verts[i1];
    const RspVert* v2 = &s_verts[i2];

    if ((v0->clip & v1->clip & v2->clip) != 0) return;

    ensure_3d_batch_state();

    int s0 = (v0->cw >= 0.0f), s1 = (v1->cw >= 0.0f), s2 = (v2->cw >= 0.0f);
    GDBG(" TRI %u,%u,%u cw(%.1f,%.1f,%.1f) clip(%02x,%02x,%02x) sign%d%d%d scr(%.0f,%.0f)(%.0f,%.0f)(%.0f,%.0f)\n",
         i0, i1, i2, v0->cw, v1->cw, v2->cw, v0->clip, v1->clip, v2->clip, s0, s1, s2,
         v0->sx, v0->sy, v1->sx, v1->sy, v2->sx, v2->sy);
    s_st_tri_in++;
    /* Orthographic projections have w == 1 everywhere: no camera-plane handling. */
    if (s_proj_is_ortho) {
        if (((v0->clip | v1->clip | v2->clip) & 0x10) == 0) emit_single_clipped_tri(v0, v1, v2);
        return;
    }
    const int cull_back = s_cull_back && s_batch_z_cmp;
    if (cull_back) {
        const float fs = s_front_sign;
        if (fs * v0->cw < CAM_PLANE_EPS && fs * v1->cw < CAM_PLANE_EPS && fs * v2->cw < CAM_PLANE_EPS) {
            s_st_tri_back++;
            return;
        }
    }
    float min_aw = fminf(fabsf(v0->cw), fminf(fabsf(v1->cw), fabsf(v2->cw)));
    if (__builtin_expect(s0 == s1 && s1 == s2 && min_aw >= CAM_PLANE_EPS, 1)) {
        /* Whole triangle on one side of the camera plane (either sign — F3DEX.NoN
         * also draws w < 0 objects, projected by |w|). */
        emit_single_clipped_tri(v0, v1, v2);
        return;
    }

    /* The triangle straddles the camera plane (w changes sign) or has a vertex with
     * |w| ~ 0. Drawn whole it folds (vertices near w = 0 are flung off-screen); its part
     * behind the camera, projected through |w|, is a mirror image smeared across the
     * view. Near-clip it like a normal renderer: keep only the part in front of the
     * camera (s_front_sign side). The cut edge lands below/around the screen edge, so the
     * road under the car still reaches the bottom of the screen. */
    const RspVert tri[3] = { *v0, *v1, *v2 };
    RspVert poly[4];
    /* Same-sign triangle with a vertex very close to the camera: clip on its own side
     * (a vertex at tiny |w| would otherwise be flung into a long spike). */
    float side = (!cull_back && s0 == s1 && s1 == s2) ? (s0 ? 1.0f : -1.0f) : s_front_sign;
    int n = clip_tri_w_side(tri, side, poly);
    for (int k = 1; k + 1 < n; k++) {
        emit_single_clipped_tri(&poly[0], &poly[k], &poly[k + 1]);
    }
}

static void submit_2d_quad(int kind, const pvr_poly_hdr_t* hdr,
                           float x0, float y0, float x1, float y1,
                           float u0, float v0, float u1, float v1,
                           uint32_t argb, int flip_uv) {
    if (s_sc_set) {
        float nx0 = fmaxf(x0, s_sc_x0), ny0 = fmaxf(y0, s_sc_y0);
        float nx1 = fminf(x1, s_sc_x1), ny1 = fminf(y1, s_sc_y1);
        if (nx1 <= nx0 || ny1 <= ny0 || x1 <= x0 || y1 <= y0) return;
        if (flip_uv) {
            /* u spans the rect's Y axis, v spans its X axis */
            v0 += (v1 - v0) * (nx0 - x0) / (x1 - x0);
            v1 -= (v1 - v0) * (x1 - nx1) / (x1 - x0);
            u0 += (u1 - u0) * (ny0 - y0) / (y1 - y0);
            u1 -= (u1 - u0) * (y1 - ny1) / (y1 - y0);
        } else {
            u0 += (u1 - u0) * (nx0 - x0) / (x1 - x0);
            u1 -= (u1 - u0) * (x1 - nx1) / (x1 - x0);
            v0 += (v1 - v0) * (ny0 - y0) / (y1 - y0);
            v1 -= (v1 - v0) * (y1 - ny1) / (y1 - y0);
        }
        x0 = nx0; y0 = ny0; x1 = nx1; y1 = ny1;
    }

    float z;
    if (!s_has_drawn_3d) {
        s_bg_2d_z += 0.000000002f;
        if (s_bg_2d_z > 0.000012f) s_bg_2d_z = 0.000012f;
        z = s_bg_2d_z;
    } else if ((s_othermode_l & 0x14u) == 0x14u) {
        /* Depth-tested rectangle at the primitive depth (Z_CMP + G_ZS_PRIM): a backdrop drawn
         * after the 3D (Road Rash 64 bike/track select draws its panel behind the model this
         * way). Same depth mapping as G_ZS_PRIM triangles. */
        z = 2.0f * (1.0f - (float)s_prim_depth_z * (1.0f / 32736.0f));
        if (z < 0.000015f) z = 0.000015f;
    } else {
        s_fg_2d_z += 0.005f;
        z = s_fg_2d_z;
    }
#ifdef RR64_TRI_DUMP
    static uint32_t s_dump_rects = 0;
    if (s_dump_left && s_dump_rects++ < 0) {
        printf("[RECT] (%d,%d)-(%d,%d) kind %d z %.6f oml %08lx pd %04x argb %08lx d3 %d\n", (int)x0, (int)y0,
               (int)x1, (int)y1, kind, z, (unsigned long)s_othermode_l, (unsigned)s_prim_depth_z,
               (unsigned long)argb, s_has_drawn_3d);
    }
#endif

    pvr_vertex_t q[4];
    for (int i = 0; i < 4; i++) {
        q[i].flags = PVR_CMD_VERTEX;
        q[i].z = z;
        q[i].argb = argb;
        q[i].oargb = 0;
    }
    q[0].x = x0; q[0].y = y0; q[0].u = u0; q[0].v = v0;
    q[1].x = x1; q[1].y = y0; q[1].u = flip_uv ? u0 : u1; q[1].v = flip_uv ? v1 : v0;
    q[2].x = x0; q[2].y = y1; q[2].u = flip_uv ? u1 : u0; q[2].v = flip_uv ? v0 : v1;
    q[3].x = x1; q[3].y = y1; q[3].u = u1; q[3].v = v1;

    pvr_vertex_t t0[3] = { q[0], q[1], q[2] };
    pvr_vertex_t t1[3] = { q[1], q[3], q[2] };

    if (kind == PVR_KIND_PT) {
        defer_tri(s_pt_batches, &s_pt_batch_cnt, MAX_PT_BATCHES, s_pt_tris, &s_pt_tri_cnt, MAX_PT_TRIS, hdr, t0);
        defer_tri(s_pt_batches, &s_pt_batch_cnt, MAX_PT_BATCHES, s_pt_tris, &s_pt_tri_cnt, MAX_PT_TRIS, hdr, t1);
    } else {
        defer_tri(s_tr_batches, &s_tr_batch_cnt, MAX_TR_BATCHES, s_tr_tris, &s_tr_tri_cnt, MAX_TR_TRIS, hdr, t0);
        defer_tri(s_tr_batches, &s_tr_batch_cnt, MAX_TR_BATCHES, s_tr_tris, &s_tr_tri_cnt, MAX_TR_TRIS, hdr, t1);
    }
}

static void handle_fillrect(uint32_t w0, uint32_t w1) {
    /* Skip N64 Z-buffer clears! PowerVR2 clears depth in hardware automatically */
    if (s_cimg_addr == s_zimg_addr) return;

    uint32_t lrx = (w0 >> 12) & 0xFFFu;
    uint32_t lry = w0 & 0xFFFu;
    uint32_t ulx = (w1 >> 12) & 0xFFFu;
    uint32_t uly = w1 & 0xFFFu;

    uint32_t cyc = (s_othermode_h >> 20) & 0x3u;
    float x0 = (ulx * 0.25f) * s_vi_scale_x;
    float y0 = (uly * 0.25f) * s_vi_scale_y;
    float x1 = ((lrx * 0.25f) + (cyc == 3u ? 1.0f : 0.0f)) * s_vi_scale_x;
    float y1 = ((lry * 0.25f) + (cyc == 3u ? 1.0f : 0.0f)) * s_vi_scale_y;

    uint8_t r, g, b, a;
    if (cyc == 3u) {
        r = s_fill_rgba[0]; g = s_fill_rgba[1]; b = s_fill_rgba[2]; a = 255;
    } else {
        CombinerEval ce;
        eval_combiner_mode(&ce);
        r = ce.mod_rgba[0]; g = ce.mod_rgba[1]; b = ce.mod_rgba[2]; a = ce.mod_rgba[3];
    }
    if (a == 0) return;

    pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
    build_poly_hdr_fast(&hdr, PVR_KIND_TR, NULL, NULL, 1, 0, 0, 0);

    uint32_t argb = ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
    submit_2d_quad(PVR_KIND_TR, &hdr, x0, y0, x1, y1, 0, 0, 0, 0, argb, 0);
}

static void handle_texrect(uint32_t w0, uint32_t w1, uint32_t st_word, uint32_t dsdx_word, int flip) {
    uint32_t lrx = (w0 >> 12) & 0xFFFu;
    uint32_t lry = w0 & 0xFFFu;
    int tile_idx = (w1 >> 24) & 0x7;
    uint32_t ulx = (w1 >> 12) & 0xFFFu;
    uint32_t uly = w1 & 0xFFFu;

    int16_t s_fix = (int16_t)(st_word >> 16);
    int16_t t_fix = (int16_t)(st_word & 0xFFFFu);
    int16_t dsdx_fix = (int16_t)(dsdx_word >> 16);
    int16_t dtdy_fix = (int16_t)(dsdx_word & 0xFFFFu);

    uint32_t cyc = (s_othermode_h >> 20) & 0x3u;
    if (cyc == 2u) {
        dsdx_fix >>= 2;
        lrx += 4;
        lry += 4;
    }

    GDBG(" TEXRECT%s t%d (%u,%u)-(%u,%u) st(%d,%d) d(%d,%d) cyc%u\n", flip ? "F" : "", tile_idx,
         ulx, uly, lrx, lry, s_fix, t_fix, dsdx_fix, dtdy_fix, cyc);
    TexCacheSlot* tex = resolve_pvr_texture(tile_idx);
    if (!tex || !tex->pvr_tex) return;
    RdpTile* tile = &s_tiles[tile_idx];

    float px_w = (float)((int)lrx - (int)ulx) * 0.25f;
    float px_h = (float)((int)lry - (int)uly) * 0.25f;
    if (px_w <= 0.0f || px_h <= 0.0f) return;

    float x0 = (ulx * 0.25f) * s_vi_scale_x;
    float y0 = (uly * 0.25f) * s_vi_scale_y;
    float x1 = x0 + px_w * s_vi_scale_x;
    float y1 = y0 + px_h * s_vi_scale_y;

    float uls = (float)tile->uls * 0.25f;
    float ult = (float)tile->ult * 0.25f;
    float s0 = (float)s_fix * (1.0f / 32.0f) - uls;
    float t0 = (float)t_fix * (1.0f / 32.0f) - ult;
    float ds = (float)dsdx_fix * (1.0f / 1024.0f);
    float dt = (float)dtdy_fix * (1.0f / 1024.0f);
    /* The RDP samples pixel i at s0 + i*ds (pixel corner) while the PVR samples at pixel
     * centers. Shifting by 0.5 - 0.5*d puts each center on the texel the RDP would pick.
     * Without it, rectangles with negative dtdy (images stored bottom-up, e.g. the title
     * screen) sample one row off and the last row of every strip reads outside the strip. */
    s0 += 0.5f - 0.5f * ds;
    t0 += 0.5f - 0.5f * dt;

    float s1 = s0 + (flip ? px_h : px_w) * ds;
    float t1 = t0 + (flip ? px_w : px_h) * dt;

    float u0 = s0 * tex->inv_pw;
    float v0 = t0 * tex->inv_ph;
    float u1 = s1 * tex->inv_pw;
    float v1 = t1 * tex->inv_ph;

    uint32_t argb = 0xFFFFFFFFu;
    int uses_tex_alpha = 1;
    if (cyc != 2u) {
        CombinerEval ce;
        eval_combiner_mode(&ce);
        uses_tex_alpha = ce.uses_tex_alpha;
        argb = ((uint32_t)ce.mod_rgba[3] << 24) |
               ((uint32_t)ce.mod_rgba[0] << 16) |
               ((uint32_t)ce.mod_rgba[1] << 8)  |
               (uint32_t)ce.mod_rgba[2];
    }

    /* Unscaled rectangles (1 texel per N64 pixel) map texels 1:1, so point sampling is exact.
     * Bilinear at our 2x output would blend each strip's edge row with the wrapped opposite
     * edge and leave a seam line between the strips that make up 2D images. */
    int unscaled = (cyc == 2u) || (abs((int)dsdx_fix) == 1024 && abs((int)dtdy_fix) == 1024);
    LOG_NEW_MODE('R', s_combine_w0, s_combine_w1, s_othermode_h, s_othermode_l,
                 (tile->fmt << 28) | (tile->siz << 24) | ((uint32_t)(tex ? tex->orig_w : 0) << 12) | (uint32_t)(tex ? tex->orig_h : 0),
                 ((uint32_t)unscaled << 31) | (((uint32_t)dsdx_fix & 0xFFFFu) << 12) | ((uint32_t)dtdy_fix & 0xFFFu));
    pvr_poly_hdr_t __attribute__((aligned(32))) hdr;
    build_poly_hdr_fast(&hdr, PVR_KIND_TR, tex, tile, 1, 0, !unscaled, uses_tex_alpha);
    submit_2d_quad(PVR_KIND_TR, &hdr, x0, y0, x1, y1, u0, v0, u1, v1, argb, flip);
}

static void walk_f3dex2_dl(uint8_t* rdram, uint32_t dl_addr, int depth) {
    if (depth > 18) return;
    uint32_t cur = resolve_seg_addr(dl_addr) & ~7u;

    for (int step = 0; step < 32768; step++, cur = (cur + 8u) & DC_RDRAM_MASK) {
        uint32_t w0 = (uint32_t)MEM_W(0, cur);
        uint8_t op = (uint8_t)(w0 >> 24);

        if (op == G_RDPPIPESYNC || op == G_RDPLOADSYNC || op == G_RDPTILESYNC ||
            op == G_RDPFULLSYNC || op == G_NOOP || op == G_SPNOOP) {
            continue;
        }

        uint32_t w1 = (uint32_t)MEM_W(4, cur);

        {
            int cat;
            switch (op) {
                case G_VTX: case G_MODIFYVTX: cat = CAT_VTX; break;
                case G_TRI1: case G_TRI2: case G_QUAD: cat = CAT_TRI; break;
                case G_LOADBLOCK: case G_LOADTILE: case G_LOADTLUT: cat = CAT_LOAD; break;
                case G_MTX: case G_POPMTX: cat = CAT_MTX; break;
                case G_TEXRECT: case G_TEXRECTFLIP: case G_FILLRECT: cat = CAT_RECT; break;
                default: cat = CAT_OTHER; break;
            }
            cat_switch(cat);
        }

        switch (op) {
            case G_ENDDL:
                return;

            case G_SETSCISSOR: {
                uint32_t ulx = (w0 >> 12) & 0xFFFu;
                uint32_t uly = w0 & 0xFFFu;
                uint32_t lrx = (w1 >> 12) & 0xFFFu;
                uint32_t lry = w1 & 0xFFFu;
                s_sc_x0 = (ulx * 0.25f) * s_vi_scale_x;
                s_sc_y0 = (uly * 0.25f) * s_vi_scale_y;
                s_sc_x1 = (lrx * 0.25f) * s_vi_scale_x;
                s_sc_y1 = (lry * 0.25f) * s_vi_scale_y;
                s_sc_set = (ulx != 0u || uly != 0u || lrx != 0u || lry != 0u);
                if (!s_sc_set) {
                    s_sc_x0 = 0.0f; s_sc_y0 = 0.0f; s_sc_x1 = DC_SCREEN_W; s_sc_y1 = DC_SCREEN_H;
                }
                update_clip_rect();
                GDBG(" SCISSOR (%u,%u)-(%u,%u)\n", ulx, uly, lrx, lry);
                break;
            }

            case G_SETZIMG:
                s_zimg_addr = resolve_seg_addr(w1);
                break;

            case G_SETCIMG:
                s_cimg_addr = resolve_seg_addr(w1);
                break;

            case G_DL: {
                int branch = ((w0 >> 16) & 0xFFu) != 0;
                walk_f3dex2_dl(rdram, w1, depth + 1);
                if (branch) return;
                break;
            }

            case G_RDPHALF_1:
                s_rdp_half1 = w1;
                break;

            case G_MODIFYVTX: {
                uint32_t where = (w0 >> 16) & 0xFFu;
                uint32_t vi = (w0 & 0xFFFFu) >> 1;
                if (vi >= MAX_RSP_VERTS) break;
                strip_flush();
                s_vc_tag[vi] = 0;
                RspVert* mv = &s_verts[vi];
                if (where == 0x10u) {          /* G_MWO_POINT_RGBA */
                    mv->r = (uint8_t)(w1 >> 24); mv->g = (uint8_t)(w1 >> 16);
                    mv->b = (uint8_t)(w1 >> 8);  mv->a = (uint8_t)w1;
                } else if (where == 0x14u) {   /* G_MWO_POINT_ST (S10.5, already scaled) */
                    mv->u = (float)(int16_t)(w1 >> 16) * (1.0f / 32.0f);
                    mv->v = (float)(int16_t)(w1 & 0xFFFFu) * (1.0f / 32.0f);
                } else if (where == 0x18u) {   /* G_MWO_POINT_XYSCREEN (10.2 screen coords) */
                    mv->sx = (float)(int16_t)(w1 >> 16) * 0.25f * s_vi_scale_x;
                    mv->sy = (float)(int16_t)(w1 & 0xFFFFu) * 0.25f * s_vi_scale_y;
                }
                break;
            }

            case G_BRANCH_Z: {
                uint32_t vidx = ((w0 >> 12) & 0xFFFu) >> 1;
                if (vidx < MAX_RSP_VERTS) {
                    walk_f3dex2_dl(rdram, s_rdp_half1, depth + 1);
                    return;
                }
                break;
            }

            case G_MTX: {
                /* F3DEX2 encodes the params byte as (p ^ G_MTX_PUSH), so after the XOR
                 * bit 0 is PUSH (set = push), bit 1 LOAD, bit 2 PROJECTION. */
                uint8_t params = (uint8_t)((w0 & 0xFFu) ^ G_MTX_PUSH);
                matrix_t __attribute__((aligned(32))) m;
                load_n64_mtx(rdram, w1, m);
                if (params & G_MTX_PROJECTION) {
                    if (params & G_MTX_LOAD) memcpy(s_proj_mtx, m, sizeof(m));
                    else mtx_mul(s_proj_mtx, m, s_proj_mtx);
                } else {
                    if ((params & G_MTX_PUSH) && s_model_sp < 15) {
                        memcpy(s_model_stack[s_model_sp + 1], s_model_stack[s_model_sp], sizeof(m));
                        s_model_sp++;
                    }
                    if (params & G_MTX_LOAD) memcpy(s_model_stack[s_model_sp], m, sizeof(m));
                    else mtx_mul(s_model_stack[s_model_sp], m, s_model_stack[s_model_sp]);
                }
                GDBG(" MTX p%u sp%d @%06x r0(%.2f %.2f %.2f) r1(%.2f %.2f %.2f) r3(%.1f %.1f %.1f)\n", params, s_model_sp,
                     resolve_seg_addr(w1), m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2], m[3][0], m[3][1], m[3][2]);
                if (params & G_MTX_PROJECTION)
                    GDBG(" PMAT [%.3f %.3f %.3f %.3f][%.3f %.3f %.3f %.3f][%.3f %.3f %.3f %.3f][%.3f %.3f %.3f %.3f]\n",
                         s_proj_mtx[0][0], s_proj_mtx[0][1], s_proj_mtx[0][2], s_proj_mtx[0][3],
                         s_proj_mtx[1][0], s_proj_mtx[1][1], s_proj_mtx[1][2], s_proj_mtx[1][3],
                         s_proj_mtx[2][0], s_proj_mtx[2][1], s_proj_mtx[2][2], s_proj_mtx[2][3],
                         s_proj_mtx[3][0], s_proj_mtx[3][1], s_proj_mtx[3][2], s_proj_mtx[3][3]);
                s_mvp_dirty = 1;
                break;
            }

            case G_POPMTX: {
                uint32_t count = w1 >> 6;
                if (count == 0) count = 1;
                s_model_sp -= (int)count;
                if (s_model_sp < 0) s_model_sp = 0;
                GDBG(" POP %lu sp%d\n", (unsigned long)count, s_model_sp);
                s_mvp_dirty = 1;
                break;
            }

            case G_VTX:
                handle_vtx(rdram, w0, w1);
                break;

            case G_TRI1:
                submit_triangle(((w0 >> 16) & 0xFFu) >> 1, ((w0 >> 8) & 0xFFu) >> 1, (w0 & 0xFFu) >> 1);
                break;

            case G_TRI2:
            case G_QUAD:
                submit_triangle(((w0 >> 16) & 0xFFu) >> 1, ((w0 >> 8) & 0xFFu) >> 1, (w0 & 0xFFu) >> 1);
                submit_triangle(((w1 >> 16) & 0xFFu) >> 1, ((w1 >> 8) & 0xFFu) >> 1, (w1 & 0xFFu) >> 1);
                break;

            case G_CULLDL: {
                uint32_t vs = (w0 & 0xFFFFu) >> 1;
                uint32_t ve = (w1 & 0xFFFFu) >> 1;
                if (vs < MAX_RSP_VERTS && ve < MAX_RSP_VERTS && ve >= vs) {
                    uint8_t mask = 0x1Fu;
                    for (uint32_t k = vs; k <= ve; k++) mask &= s_verts[k].clip;
                    if (mask != 0) return;
                }
                break;
            }

            case G_GEOMETRYMODE: {
                uint32_t clr = ~(w0 & 0x00FFFFFFu);
                uint32_t next_gm = (s_geom_mode & ~clr) | w1;
                if ((next_gm ^ s_geom_mode) & G_ZBUFFER) s_batch_state_dirty = 1;
                s_geom_mode = next_gm;
                break;
            }

            case G_TEXTURE: {
                int new_tile = (w0 >> 8) & 0x7;
                int new_en   = (w0 & 0x2u) != 0;
                if (new_tile != s_active_tile || new_en != s_tex_enabled) s_batch_state_dirty = 1;
                s_active_tile = new_tile;
                s_tex_enabled = new_en;
                uint16_t sc_s = (uint16_t)(w1 >> 16);
                uint16_t sc_t = (uint16_t)(w1 & 0xFFFFu);
                s_tex_scale_s = (sc_s == 0xFFFFu) ? 1.0f : ((float)sc_s * (1.0f / 65536.0f));
                s_tex_scale_t = (sc_t == 0xFFFFu) ? 1.0f : ((float)sc_t * (1.0f / 65536.0f));
                break;
            }

            case G_MOVEWORD: {
                uint8_t mw_idx = (uint8_t)((w0 >> 16) & 0xFFu);
                uint16_t mw_off = (uint16_t)(w0 & 0xFFFFu);
                if (mw_idx == G_MW_SEGMENT) {
                    s_segments[(mw_off >> 2) & 0xFu] = w1 & 0x00FFFFFFu;
                } else if (mw_idx == G_MW_NUMLIGHT) {
                    s_num_lights = (int)(w1 / 24u);
                    if (s_num_lights > 7) s_num_lights = 7;
                } else if (mw_idx == G_MW_FOG) {
                    s_fog_mul = (int16_t)(w1 >> 16);
                    s_fog_ofs = (int16_t)(w1 & 0xFFFFu);
                }
                break;
            }

            case G_MOVEMEM: {
                uint8_t mm_idx = (uint8_t)(w0 & 0xFFu);
                uint32_t addr = resolve_seg_addr(w1);
                uint8_t* const rdram_live = rdram;
                uint8_t* rdram = snap_base(rdram_live, addr, 16u);
                if (mm_idx == G_MV_VIEWPORT) {
                    s_vp_scale_x = (float)MEM_H(0, addr) * 0.25f;
                    s_vp_scale_y = (float)MEM_H(2, addr) * 0.25f;
                    s_vp_trans_x = (float)MEM_H(8, addr) * 0.25f;
                    s_vp_trans_y = (float)MEM_H(10, addr) * 0.25f;
                    GDBG(" VIEWPORT scale(%.1f,%.1f,%.1f) trans(%.1f,%.1f,%.1f)\n", s_vp_scale_x, s_vp_scale_y,
                         (float)MEM_H(4, addr) * 0.25f, s_vp_trans_x, s_vp_trans_y, (float)MEM_H(12, addr) * 0.25f);
                } else if (mm_idx == G_MV_LIGHT) {
                    uint32_t lslot = (((w0 >> 8) & 0xFFu) * 8u) / 24u;
                    if (lslot >= 2u && lslot - 2u < 8u) {
                        N64Light* dst_l = &s_lights[lslot - 2u];
                        dst_l->col[0] = (float)MEM_BU(0, addr);
                        dst_l->col[1] = (float)MEM_BU(1, addr);
                        dst_l->col[2] = (float)MEM_BU(2, addr);
                        float dx = (float)MEM_B(8, addr);
                        float dy = (float)MEM_B(9, addr);
                        float dz = (float)MEM_B(10, addr);
                        float dl2 = dx * dx + dy * dy + dz * dz;
                        if (dl2 > 1e-6f) {
                            float idl = frsqrt(dl2);
                            dst_l->ndir[0] = dx * idl;
                            dst_l->ndir[1] = dy * idl;
                            dst_l->ndir[2] = dz * idl;
                        } else {
                            dst_l->ndir[0] = dst_l->ndir[1] = dst_l->ndir[2] = 0.0f;
                        }
                    }
                }
                break;
            }

            case G_SETOTHERMODE_L: {
                uint32_t len = (w0 & 0xFFu) + 1u;
                uint32_t sft = 32u - ((w0 >> 8) & 0xFFu) - len;
                uint32_t mask = (len >= 32u) ? 0xFFFFFFFFu : (((1u << len) - 1u) << sft);
                uint32_t nv = (s_othermode_l & ~mask) | (w1 & mask);
                if (nv != s_othermode_l) { s_othermode_l = nv; s_batch_state_dirty = 1; }
                break;
            }

            case G_SETOTHERMODE_H: {
                uint32_t len = (w0 & 0xFFu) + 1u;
                uint32_t sft = 32u - ((w0 >> 8) & 0xFFu) - len;
                uint32_t mask = (len >= 32u) ? 0xFFFFFFFFu : (((1u << len) - 1u) << sft);
                uint32_t nv = (s_othermode_h & ~mask) | (w1 & mask);
                if (nv != s_othermode_h) { s_othermode_h = nv; s_batch_state_dirty = 1; }
                break;
            }

            case G_RDPSETOTHERMODE:
                if (s_othermode_h != (w0 & 0x00FFFFFFu) || s_othermode_l != w1) {
                    s_othermode_h = w0 & 0x00FFFFFFu;
                    s_othermode_l = w1;
                    s_batch_state_dirty = 1;
                }
                break;

            case G_SETCOMBINE:
                if (s_combine_w0 != (w0 & 0x00FFFFFFu) || s_combine_w1 != w1) {
                    s_combine_w0 = w0 & 0x00FFFFFFu;
                    s_combine_w1 = w1;
                    s_batch_state_dirty = 1;
                }
                break;

            case G_SETPRIMCOLOR:
                if (s_prim_rgba[0] != (uint8_t)(w1 >> 24) || s_prim_rgba[1] != (uint8_t)(w1 >> 16) ||
                    s_prim_rgba[2] != (uint8_t)(w1 >> 8) || s_prim_rgba[3] != (uint8_t)(w1)) {
                    s_prim_rgba[0] = (uint8_t)(w1 >> 24);
                    s_prim_rgba[1] = (uint8_t)(w1 >> 16);
                    s_prim_rgba[2] = (uint8_t)(w1 >> 8);
                    s_prim_rgba[3] = (uint8_t)(w1);
                    s_batch_state_dirty = 1;
                }
                break;

            case G_SETENVCOLOR:
                if (s_env_rgba[0] != (uint8_t)(w1 >> 24) || s_env_rgba[1] != (uint8_t)(w1 >> 16) ||
                    s_env_rgba[2] != (uint8_t)(w1 >> 8) || s_env_rgba[3] != (uint8_t)(w1)) {
                    s_env_rgba[0] = (uint8_t)(w1 >> 24);
                    s_env_rgba[1] = (uint8_t)(w1 >> 16);
                    s_env_rgba[2] = (uint8_t)(w1 >> 8);
                    s_env_rgba[3] = (uint8_t)(w1);
                    s_batch_state_dirty = 1;
                }
                break;

            case G_SETFOGCOLOR:
                s_fog_rgba[0] = (uint8_t)(w1 >> 24);
                s_fog_rgba[1] = (uint8_t)(w1 >> 16);
                s_fog_rgba[2] = (uint8_t)(w1 >> 8);
                s_fog_rgba[3] = (uint8_t)(w1);
                s_fill_gen++;
                break;

            case G_SETFILLCOLOR: {
                uint16_t c16 = (uint16_t)(w1 >> 16);
                s_fill_rgba[0] = (uint8_t)(((c16 >> 11) & 0x1Fu) * 255u / 31u);
                s_fill_rgba[1] = (uint8_t)(((c16 >> 6)  & 0x1Fu) * 255u / 31u);
                s_fill_rgba[2] = (uint8_t)(((c16 >> 1)  & 0x1Fu) * 255u / 31u);
                s_fill_rgba[3] = (c16 & 1u) ? 255u : 0u;
                break;
            }

            case G_SETPRIMDEPTH:
                if (s_prim_depth_z != (uint16_t)(w1 >> 16)) {
                    s_prim_depth_z = (uint16_t)(w1 >> 16);
                    s_batch_state_dirty = 1;
                }
                break;

            case G_SETTIMG:
                s_timg_fmt = (w0 >> 21) & 0x7u;
                s_timg_siz = (w0 >> 19) & 0x3u;
                s_timg_width = (w0 & 0xFFFu) + 1u;
                s_timg_addr = resolve_seg_addr(w1);
                GDBG(" TIMG fmt%u siz%u w%u @%06x\n", s_timg_fmt, s_timg_siz, s_timg_width, s_timg_addr);
                break;

            case G_SETTILE: {
                int ti = (w1 >> 24) & 0x7;
                /* Re-setting a tile to identical parameters keeps its resolved texture. */
                if (s_tile_raw_valid[ti] && s_tile_raw_w0[ti] == w0 && s_tile_raw_w1[ti] == w1) break;
                s_tile_raw_valid[ti] = 1; s_tile_raw_w0[ti] = w0; s_tile_raw_w1[ti] = w1;
                RdpTile* t = &s_tiles[ti];
                t->fmt     = (w0 >> 21) & 0x7u;
                t->siz     = (w0 >> 19) & 0x3u;
                t->line    = (w0 >> 9)  & 0x1FFu;
                t->tmem    = w0 & 0x1FFu;
                t->palette = (w1 >> 20) & 0xFu;
                t->cmt     = (w1 >> 18) & 0x3u;
                t->maskt   = (w1 >> 14) & 0xFu;
                t->shiftt  = (w1 >> 10) & 0xFu;
                t->cms     = (w1 >> 8)  & 0x3u;
                t->masks   = (w1 >> 4)  & 0xFu;
                t->shifts  = w1 & 0xFu;
                s_tile_gen[ti] = 0;
                s_batch_state_dirty = 1;
                break;
            }

            case G_SETTILESIZE: {
                int ti = (w1 >> 24) & 0x7;
                uint16_t uls = (uint16_t)((w0 >> 12) & 0xFFFu), ult = (uint16_t)(w0 & 0xFFFu);
                uint16_t lrs = (uint16_t)((w1 >> 12) & 0xFFFu), lrt = (uint16_t)(w1 & 0xFFFu);
                if (s_tiles[ti].uls == uls && s_tiles[ti].ult == ult &&
                    s_tiles[ti].lrs == lrs && s_tiles[ti].lrt == lrt) break;
                s_tiles[ti].uls = uls; s_tiles[ti].ult = ult;
                s_tiles[ti].lrs = lrs; s_tiles[ti].lrt = lrt;
                s_tile_gen[ti] = 0;
                s_batch_state_dirty = 1;
                break;
            }

            case G_LOADBLOCK: {
                int ti = (w1 >> 24) & 0x7;
                uint32_t texels = ((w1 >> 12) & 0xFFFu) + 1u;
                uint32_t bytes = ((texels * (4u << s_tiles[ti].siz)) + 7u) >> 3;
                uint32_t dst_off = (s_tiles[ti].tmem << 3) & 0xFFFu;
                if (dst_off + bytes > 4096u) bytes = 4096u - dst_off;

                {
                    LoadRec r = { dst_off, dst_off + bytes, s_timg_addr, 0xB0000000u | (w0 & 0x00FFFFFFu), w1,
                                  (s_tiles[ti].siz << 16) | (s_tiles[ti].tmem & 0x1FFu),
                                  rdram_sample(rdram, s_timg_addr, bytes) };
                    if (load_rec_check(s_tmem_recs, &s_tmem_rec_n, &r)) {
                        s_last_load_addr = s_timg_addr;
                        s_st_load_skip++;
                        break;
                    }
                }
                GDBG(" LBLOCK t%d texels%u dxt%u bytes%u tmem%u\n", ti, texels, w1 & 0xFFFu, bytes, dst_off);
                {
                    PendLoad pl = { 0, dst_off, dst_off + bytes, w0, w1, s_timg_addr, s_timg_width, s_timg_siz,
                                    s_tiles[ti].siz, s_tiles[ti].tmem, s_tiles[ti].line };
                    queue_load(&pl);
                }
                s_last_load_addr = s_timg_addr;
                s_tmem_gen++;
                s_batch_state_dirty = 1;
                break;
            }

            case G_LOADTILE: {
                int ti = (w1 >> 24) & 0x7;
                uint32_t uls = (w0 >> 12) & 0xFFFu, ult = w0 & 0xFFFu;
                uint32_t lrs = (w1 >> 12) & 0xFFFu, lrt = w1 & 0xFFFu;
                s_tiles[ti].uls = (uint16_t)uls; s_tiles[ti].ult = (uint16_t)ult;
                s_tiles[ti].lrs = (uint16_t)lrs; s_tiles[ti].lrt = (uint16_t)lrt;

                uint32_t x0 = uls >> 2, y0 = ult >> 2, x1 = lrs >> 2, y1 = lrt >> 2;
                GDBG(" LTILE t%d (%u,%u)-(%u,%u) line%u tmem%u\n", ti, x0, y0, x1, y1, s_tiles[ti].line, s_tiles[ti].tmem);
                uint32_t bpp_shift = s_timg_siz;
                uint32_t src_row_bytes = ((s_timg_width * (4u << bpp_shift)) + 7u) >> 3;
                uint32_t copy_bytes = (((x1 - x0 + 1u) * (4u << bpp_shift)) + 7u) >> 3;
                uint32_t dst_stride = s_tiles[ti].line << 3;
                if (dst_stride == 0) dst_stride = (copy_bytes + 7u) & ~7u;
                uint32_t dst_base = (s_tiles[ti].tmem << 3) & 0xFFFu;
                uint32_t x0_byte = (x0 * (4u << bpp_shift)) >> 3;
                {
                    uint32_t rows = (y1 >= y0) ? (y1 - y0 + 1u) : 0u;
                    uint32_t hi = dst_base + rows * dst_stride;
                    if (hi > 4096u) hi = 4096u;
                    LoadRec r = { dst_base, hi, s_timg_addr, 0xC0000000u | (w0 & 0x00FFFFFFu), w1,
                                  (s_timg_width << 12) | (bpp_shift << 10) | (s_tiles[ti].line & 0x1FFu),
                                  rdram_sample(rdram, s_timg_addr + y0 * src_row_bytes + x0_byte,
                                               (y1 >= y0 ? (y1 - y0) : 0u) * src_row_bytes + copy_bytes) };
                    if (load_rec_check(s_tmem_recs, &s_tmem_rec_n, &r)) {
                        s_last_load_addr = s_timg_addr ^ (uls << 12) ^ ult;
                        /* The load tile's coordinates were just rewritten above. */
                        s_tile_gen[ti] = 0;
                        s_batch_state_dirty = 1;
                        s_st_load_skip++;
                        break;
                    }
                }

                {
                    uint32_t rows = (y1 >= y0) ? (y1 - y0 + 1u) : 0u;
                    uint32_t hi = dst_base + rows * dst_stride;
                    if (hi > 4096u) hi = 4096u;
                    PendLoad pl = { 1, dst_base, hi, w0, w1, s_timg_addr, s_timg_width, s_timg_siz,
                                    s_tiles[ti].siz, s_tiles[ti].tmem, s_tiles[ti].line };
                    queue_load(&pl);
                }
                s_last_load_addr = s_timg_addr ^ (uls << 12) ^ ult;
                s_tmem_gen++;
                s_batch_state_dirty = 1;
                break;
            }

            case G_LOADTLUT: {
                int ti = (w1 >> 24) & 0x7;
                uint32_t count = ((w1 >> 14) & 0x3FFu) + 1u;
                uint32_t base_idx = (s_tiles[ti].tmem >= 256u) ? ((s_tiles[ti].tmem - 256u) & 0xFFu) : 0u;
                uint32_t uls_idx = (w0 >> 14) & 0x3FFu;
                {
                    uint32_t hi = base_idx + count; if (hi > 256u) hi = 256u;
                    LoadRec r = { base_idx, hi, s_timg_addr, w0 & 0x00FFFFFFu, w1, 0 };
                    if (load_rec_check(s_tlut_recs, &s_tlut_rec_n, &r)) { s_st_load_skip++; break; }
                }
                GDBG(" LTLUT t%d count%u base%u\n", ti, count, base_idx);
                {
                    uint8_t* const rdram_live = rdram;
                    uint8_t* rdram = snap_base(rdram_live, s_timg_addr + uls_idx * 2u, count * 2u);
                    for (uint32_t k = 0; k < count && (base_idx + k) < 256u; k++) {
                        s_tlut[base_idx + k] = MEM_HU((uls_idx + k) * 2u, s_timg_addr);
                    }
                }
                refresh_tlut_hashes();
                s_tmem_gen++;
                s_batch_state_dirty = 1;
                break;
            }

            case G_FILLRECT:
                handle_fillrect(w0, w1);
                break;

            case G_TEXRECT:
            case G_TEXRECTFLIP: {
                uint32_t n1 = (cur + 8u) & DC_RDRAM_MASK;
                uint32_t n2 = (cur + 16u) & DC_RDRAM_MASK;
                uint32_t h1_w0 = (uint32_t)MEM_W(0, n1);
                uint32_t h1_w1 = (uint32_t)MEM_W(4, n1);
                uint32_t h2_w0 = (uint32_t)MEM_W(0, n2);
                uint32_t h2_w1 = (uint32_t)MEM_W(4, n2);
                if ((h1_w0 >> 24) == G_RDPHALF_1 && (h2_w0 >> 24) == G_RDPHALF_2) {
                    handle_texrect(w0, w1, h1_w1, h2_w1, op == G_TEXRECTFLIP);
                    cur = (cur + 16u) & DC_RDRAM_MASK;
                } else {
                    handle_texrect(w0, w1, h1_w0, h1_w1, op == G_TEXRECTFLIP);
                    cur = (cur + 8u) & DC_RDRAM_MASK;
                }
                break;
            }

            default:
                break;
        }
    }
}

void dc_gfx_init(void) {
    pvr_init_params_t params = {
        { PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16 },
        512 * 1024,
        0,          /* direct mode: lists are DMA'd by hand (vb_close) */
        0, 0, 3
    };
    pvr_init(&params);
#ifdef DC_GFX_RAM_LISTS
    {
        static const struct { pvr_list_t list; uint32_t bytes; } k_vb[] = {
            { PVR_LIST_OP_POLY, VB_OP_BYTES }, { PVR_LIST_PT_POLY, VB_PT_BYTES }, { PVR_LIST_TR_POLY, VB_TR_BYTES },
        };
        for (int i = 0; i < 3; i++) {
            void* buf = memalign(32, k_vb[i].bytes);
            if (!buf) { printf("[gfx] vertex buffer %d: out of memory\n", i); continue; }
            s_vb_bufs[i] = buf;
            printf("[gfx] vertex buffer %d: %p, %lu KiB\n", i, buf, (unsigned long)(k_vb[i].bytes >> 10));
        }
    }
#endif
    pvr_set_bg_color(0.0f, 0.0f, 0.0f);
    pvr_set_zclip(0.0f);
    *(volatile uint32_t *)0xA05F811C = 0x80;

    memset(s_tex_cache, 0, sizeof(s_tex_cache));
    memset(s_tmem, 0, sizeof(s_tmem));
    refresh_tlut_hashes();
    init_base_headers();
    mtx_ident(s_model_stack[0]);
    mtx_ident(s_proj_mtx);
}

/* Walk the display list the way walk_f3dex2_dl does (control flow and segments only) and
 * copy every range it will read. Runs on the game thread while the renderer is idle. */
typedef struct { uint32_t segs[16]; uint32_t timg_addr, timg_width, timg_siz; uint32_t half1;
                 uint8_t tile_siz[8]; uint16_t tile_line[8]; } SnapWalk;

static inline uint32_t snap_resolve(const SnapWalk* sw, uint32_t addr) {
    uint32_t seg = (addr >> 24) & 0xFFu;
    if (seg < 16u) return (sw->segs[seg] + (addr & 0x00FFFFFFu)) & DC_RDRAM_MASK;
    return addr & DC_RDRAM_MASK;
}

static void snap_walk(uint8_t* rdram, SnapWalk* sw, uint32_t dl_addr, int depth) {
    if (depth > 18) return;
    uint32_t cur = snap_resolve(sw, dl_addr) & ~7u;
    for (int step = 0; step < 32768; step++, cur = (cur + 8u) & DC_RDRAM_MASK) {
        uint32_t w0 = (uint32_t)MEM_W(0, cur);
        uint32_t w1 = (uint32_t)MEM_W(4, cur);
        uint8_t op = (uint8_t)(w0 >> 24);
        switch (op) {
            case G_ENDDL: return;
            case G_DL: {
                int branch = ((w0 >> 16) & 0xFFu) != 0;
                snap_walk(rdram, sw, w1, depth + 1);
                if (branch) return;
                break;
            }
            case G_RDPHALF_1: sw->half1 = w1; break;
            case G_BRANCH_Z:
                snap_walk(rdram, sw, sw->half1, depth + 1);
                return;
            case G_MOVEWORD:
                if (((w0 >> 16) & 0xFFu) == G_MW_SEGMENT) sw->segs[((w0 & 0xFFFFu) >> 2) & 0xFu] = w1 & 0x00FFFFFFu;
                break;
            case G_MOVEMEM: snap_add(rdram, snap_resolve(sw, w1), 16u); break;
            case G_VTX: snap_add(rdram, snap_resolve(sw, w1), ((w0 >> 12) & 0xFFu) * 16u); break;
            case G_MTX: snap_add(rdram, snap_resolve(sw, w1), 64u); break;
            case G_SETTIMG:
                sw->timg_siz = (w0 >> 19) & 0x3u;
                sw->timg_width = (w0 & 0xFFFu) + 1u;
                sw->timg_addr = snap_resolve(sw, w1);
                break;
            case G_SETTILE: {
                int ti = (w1 >> 24) & 0x7;
                sw->tile_siz[ti] = (uint8_t)((w0 >> 19) & 0x3u);
                sw->tile_line[ti] = (uint16_t)((w0 >> 9) & 0x1FFu);
                break;
            }
            case G_LOADBLOCK: {
                int ti = (w1 >> 24) & 0x7;
                uint32_t texels = ((w1 >> 12) & 0xFFFu) + 1u;
                uint32_t bytes = ((texels * (4u << sw->tile_siz[ti])) + 7u) >> 3;
                if (bytes > 4096u) bytes = 4096u;
                snap_add(rdram, sw->timg_addr, bytes);
                break;
            }
            case G_LOADTILE: {
                uint32_t uls = (w0 >> 12) & 0xFFFu, ult = w0 & 0xFFFu;
                uint32_t lrs = (w1 >> 12) & 0xFFFu, lrt = w1 & 0xFFFu;
                uint32_t x0 = uls >> 2, y0 = ult >> 2, x1 = lrs >> 2, y1 = lrt >> 2;
                uint32_t bpp_shift = sw->timg_siz;
                uint32_t src_row_bytes = ((sw->timg_width * (4u << bpp_shift)) + 7u) >> 3;
                uint32_t copy_bytes = (((x1 - x0 + 1u) * (4u << bpp_shift)) + 7u) >> 3;
                uint32_t x0_byte = (x0 * (4u << bpp_shift)) >> 3;
                snap_add(rdram, sw->timg_addr + y0 * src_row_bytes + x0_byte,
                         (y1 >= y0 ? (y1 - y0) : 0u) * src_row_bytes + copy_bytes);
                break;
            }
            case G_LOADTLUT: {
                uint32_t count = ((w1 >> 14) & 0x3FFu) + 1u;
                uint32_t uls_idx = (w0 >> 14) & 0x3FFu;
                snap_add(rdram, sw->timg_addr + uls_idx * 2u, count * 2u);
                break;
            }
            default: break;
        }
    }
}

void dc_gfx_snapshot(uint8_t* rdram, uint32_t dl_addr) {
    s_snap_gen++;
    if (s_snap_gen == 0) { memset(s_snap_tab, 0, sizeof(s_snap_tab)); s_snap_gen = 1; }
    s_snap_used = 0;
    SnapWalk sw;
    memset(&sw, 0, sizeof(sw));
    memcpy(sw.segs, s_segments, sizeof(sw.segs));
    for (int i = 0; i < 8; i++) { sw.tile_siz[i] = (uint8_t)s_tiles[i].siz; sw.tile_line[i] = (uint16_t)s_tiles[i].line; }
    sw.timg_addr = s_timg_addr; sw.timg_width = s_timg_width; sw.timg_siz = s_timg_siz;
    snap_walk(rdram, &sw, dl_addr, 0);
    s_st_snap_kb += s_snap_used;
    s_snap_active = 1;
}

void dc_gfx_take_stats(uint32_t out[DC_GFX_STATS_N]) {
    memset(out, 0, sizeof(uint32_t) * DC_GFX_STATS_N);
    out[0] = s_st_wait_us;  out[1] = s_st_walk_us; out[2] = s_st_flush_us;
    out[3] = s_st_tri_in;   out[4] = s_st_tri_out; out[5] = s_st_tri_back;
    out[6] = s_st_tex_new;  out[7] = s_st_tex_hash_kb >> 10;
    out[8] = s_st_verts;    out[9] = s_st_clipped;
    out[16] = s_st_load_skip; s_st_load_skip = 0;
    out[17] = s_st_strip_join; s_st_strip_join = 0;
    out[18] = s_st_batches; out[19] = s_st_batch_us; out[20] = s_st_resolve_us;
    out[21] = s_st_tex_fast; out[22] = s_st_tmem_exec; s_st_tex_fast = s_st_tmem_exec = 0;
    /* [23] ns per sampled submitted triangle (whole path), [24] ns per sampled emission,
     * [25] ns of one timer read pair (overhead included in both). */
    out[23] = s_st_samp_n ? (uint32_t)(s_st_samp_total_ns / s_st_samp_n) : 0;
    out[24] = s_st_samp_emit_n ? (uint32_t)(s_st_samp_emit_ns / s_st_samp_emit_n) : 0;
    {
        uint64_t a = timer_ns_gettime64();
        uint64_t b = timer_ns_gettime64();
        out[25] = (uint32_t)(b - a);
    }
    s_st_samp_n = s_st_samp_emit_n = 0;
    s_st_samp_total_ns = s_st_samp_emit_ns = 0;
    out[30] = s_st_flips; out[31] = s_st_nocull; out[32] = s_st_vote_pos; out[33] = s_st_vote_neg;
    out[34] = (s_front_sign < 0.0f) ? 1u : 0u;
    s_st_flips = s_st_nocull = s_st_vote_pos = s_st_vote_neg = 0;
    out[26] = s_st_snap_kb >> 10; out[27] = s_st_snap_hit; out[28] = s_st_snap_miss; out[29] = s_st_snap_full;
    s_st_snap_kb = s_st_snap_hit = s_st_snap_miss = s_st_snap_full = 0;
    s_st_batches = s_st_batch_us = s_st_resolve_us = 0;
    for (int i = 0; i < CAT_N; i++) out[10 + i] = s_st_cat_us[i];
    s_st_wait_us = s_st_walk_us = s_st_flush_us = 0;
    s_st_tri_in = s_st_tri_out = s_st_tri_back = s_st_tex_new = s_st_tex_hash_kb = 0;
    s_st_verts = s_st_clipped = 0;
    memset(s_st_cat_us, 0, sizeof(s_st_cat_us));
}

void dc_gfx_set_vi_width(uint32_t width) {
    printf("[gfx] osViSetMode width=%lu\n", (unsigned long)width);
    if (width >= 512 && width <= 640) {
        s_vi_scale_x = DC_SCREEN_W / (float)width;
        s_vi_scale_y = DC_SCREEN_H / 480.0f;
    } else if (width >= 256 && width < 512) {
        s_vi_scale_x = DC_SCREEN_W / (float)width;
        s_vi_scale_y = DC_SCREEN_H / 240.0f;
    }
}

#define DC_NOTICE_MS 6500u   /* gone before the legal text */
#include "dc_notice.h"

void dc_gfx_process_dl(uint8_t* rdram, uint32_t dl_addr) {
    s_rdram_cur = rdram;
    if (s_pvr_oom) {
        s_pvr_oom = 0;
        tex_cache_clear();
    }

    s_frame_no++;
#ifdef RR64_TRI_DUMP
    {
        uint64_t ms = timer_ms_gettime64();
        static int dumped = 0;
        if (!dumped && ms > 75000) { dumped = 1; s_dump_left = 55; s_dump_seen = 0; printf("[TRI] dump frame %lu\n", (unsigned long)s_frame_no); }
        else if (dumped) { s_dump_left = 0; g_rr64_quiet = 1; }
    }
#endif
    /* Log a single frame (serial output gets disabled by KOS if flooded). */
    s_dbg_frame = (DC_GFX_DEBUG_EVERY > 0) && (s_frame_no == DC_GFX_DEBUG_EVERY);

    GDBG("=== DL frame %lu vi_scale(%.3f,%.3f)\n", (unsigned long)s_frame_no, s_vi_scale_x, s_vi_scale_y);
    {
        /* Which w sign is "in front" (race: w < 0, menus: w > 0), from the previous frame's
         * vertices, with hysteresis: the established side only changes after 4 frames voting
         * the other way (or a clear 3:1 vote), and culling stays on whenever the vote agrees
         * with it. A plain 3:1 threshold failed on tracks with lots of scenery behind the
         * camera, which then came back mirrored ("flying" trees, rocks and overpasses). */
        static int s_flip_votes = 0;
        uint32_t major = (s_vtx_neg_cnt > s_vtx_pos_cnt) ? s_vtx_neg_cnt : s_vtx_pos_cnt;
        uint32_t minor = (s_vtx_neg_cnt > s_vtx_pos_cnt) ? s_vtx_pos_cnt : s_vtx_neg_cnt;
        float vote = (s_vtx_neg_cnt > s_vtx_pos_cnt) ? -1.0f : 1.0f;
        if (major >= 64u) {
            if (vote != s_front_sign) {
                if (++s_flip_votes >= 4 || major > minor * 3u) { s_front_sign = vote; s_flip_votes = 0; s_st_flips++; }
            } else {
                s_flip_votes = 0;
            }
            s_cull_back = (vote == s_front_sign);
        } else {
            s_cull_back = 0;
        }
#ifdef DC_NO_BACKCULL
        s_cull_back = 0;
#endif
        if (!s_cull_back) s_st_nocull++;
        s_st_vote_pos += s_vtx_pos_cnt; s_st_vote_neg += s_vtx_neg_cnt;
    }
    s_vtx_pos_cnt = 0;
    s_vtx_neg_cnt = 0;
    s_prev_frame_start_lru = s_frame_start_lru;
    s_frame_start_lru = s_tex_lru_clock;
    /* Tiles still loaded from the last frame are drawn without a cache lookup: mark their
     * textures as used now, or they could be evicted in the frame that shows them. */
    for (int i = 0; i < 8; i++)
        if (s_tile_gen[i] == s_tmem_gen && s_tile_slot[i]) s_tile_slot[i]->lru_tick = ++s_tex_lru_clock;
    s_tmem_rec_n = 0;
    s_tlut_rec_n = 0;
    s_strip_open = 0;
    s_fill_gen++;
    s_model_sp = 0;
    mtx_ident(s_model_stack[0]);
    mtx_ident(s_proj_mtx);
    s_mvp_dirty = 1;
    s_proj_is_ortho = 0;
    s_has_drawn_3d = 0;
    s_bg_2d_z = 0.000001f;
    s_fg_2d_z = 20.0f;
    s_pt_batch_cnt = 0;
    s_pt_tri_cnt = 0;
    s_tr_batch_cnt = 0;
    s_tr_tri_cnt = 0;
    s_batch_state_dirty = 1;
    s_op_submitted_cur_hdr = 0;

    uint64_t t_a = timer_us_gettime64();
    pvr_wait_ready();
    uint64_t t_b = timer_us_gettime64();
    pvr_scene_begin();
    pvr_set_zclip(0.0f);

    vb_open(PVR_LIST_OP_POLY, VB_OP_BYTES);
    s_cat_cur = CAT_OTHER;
    s_cat_t0 = timer_us_gettime64();
    walk_f3dex2_dl(rdram, dl_addr, 0);
    strip_flush();
    s_st_cat_us[s_cat_cur] += (uint32_t)(timer_us_gettime64() - s_cat_t0); /* close the open segment */
    s_cat_cur = CAT_OTHER;
    vb_close(PVR_LIST_OP_POLY, 0);
    uint64_t t_c = timer_us_gettime64();

    vb_open(PVR_LIST_PT_POLY, VB_PT_BYTES);
    if (s_pt_tri_cnt > 0) {
        for (uint32_t b = 0; b < s_pt_batch_cnt; b++) {
            sq_emit_hdr(&s_pt_batches[b].hdr);
            uint32_t end = s_pt_batches[b].first_tri + s_pt_batches[b].num_tris;
            for (uint32_t t = s_pt_batches[b].first_tri; t < end; t++) {
                sq_emit_vert(&s_pt_tris[t].v[0]);
                sq_emit_vert(&s_pt_tris[t].v[1]);
                sq_emit_vert(&s_pt_tris[t].v[2]);
            }
        }
    }
    vb_close(PVR_LIST_PT_POLY, 1);

    vb_open(PVR_LIST_TR_POLY, VB_TR_BYTES);
    if (s_tr_tri_cnt > 0) {
        for (uint32_t b = 0; b < s_tr_batch_cnt; b++) {
            sq_emit_hdr(&s_tr_batches[b].hdr);
            uint32_t end = s_tr_batches[b].first_tri + s_tr_batches[b].num_tris;
            for (uint32_t t = s_tr_batches[b].first_tri; t < end; t++) {
                sq_emit_vert(&s_tr_tris[t].v[0]);
                sq_emit_vert(&s_tr_tris[t].v[1]);
                sq_emit_vert(&s_tr_tris[t].v[2]);
            }
        }
    }
    dc_notice_draw();
    vb_close(PVR_LIST_TR_POLY, 2);

    pvr_scene_finish();
    uint64_t t_d = timer_us_gettime64();
    s_st_wait_us  += (uint32_t)(t_b - t_a);
    s_st_walk_us  += (uint32_t)(t_c - t_b);
    s_st_flush_us += (uint32_t)(t_d - t_c);
    if (s_dbg_frame) {
        GDBG("=== end frame %lu\n", (unsigned long)s_frame_no);
        /* Flycast buffers serial output in ~4 KiB blocks: pad so the trace gets flushed. */
        for (int i = 0; i < 64; i++)
            GDBG("%s\n", "................................................................................................................................");
    }
}
