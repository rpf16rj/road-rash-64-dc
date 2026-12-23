/* Notice drawn over the first screens of the game: who made the port, and that it is not licensed.
 * Included by dc_gfx_pvr.c; dc_notice_draw() runs inside the translucent list of every frame. */
#ifndef DC_NOTICE_H
#define DC_NOTICE_H
#include "dc_notice_img.h"

#ifndef DC_NOTICE_MS
#define DC_NOTICE_MS 8000u
#endif
#define NOTICE_FADE_MS 500u

static void dc_notice_draw(void) {
    static pvr_ptr_t tex = NULL;
    static uint64_t t0 = 0;
    static int state = 0;   /* 0 not started, 1 on screen, 2.. waiting for the PVR, 5 finished */
    if (state == 5) return;
    uint64_t now = timer_ms_gettime64();
    if (state == 0) {
        const int tw = 512, th = 128;
        tex = pvr_mem_malloc(tw * th * 2);
        if (!tex) { state = 5; return; }
        uint16_t* dst = (uint16_t*)tex;
        for (int y = 0; y < th; y++)
            for (int x = 0; x < tw; x++) {
                int a = 0;
                if (y < NOTICE_H) a = (k_notice_a4[(y * NOTICE_W + x) >> 1] >> ((x & 1) * 4)) & 15;
                /* White text on a solid band: it covers the "Licensed by Nintendo" line of the N64 screens. */
                int inv = 15 - a, ba = 15;
                int oa = a + (ba * inv + 7) / 15;
                int c = oa ? (a * 15 + oa / 2) / oa : 0;
                dst[y * tw + x] = (uint16_t)(oa << 12 | c << 8 | c << 4 | c);
            }
        t0 = now;
        state = 1;
    }
    uint32_t t = (uint32_t)(now - t0);
    if (state >= 2 || t >= DC_NOTICE_MS) {   /* the last frames that use the texture may still be rendering */
        if (++state == 5) { pvr_mem_free(tex); tex = NULL; }
        return;
    }
    float k = 1.0f;
    if (t > DC_NOTICE_MS - NOTICE_FADE_MS) k = (float)(DC_NOTICE_MS - t) / NOTICE_FADE_MS;

    pvr_poly_cxt_t cxt;
    pvr_poly_hdr_t hdr __attribute__((aligned(32)));
    pvr_poly_cxt_txr(&cxt, PVR_LIST_TR_POLY, PVR_TXRFMT_ARGB4444 | PVR_TXRFMT_NONTWIDDLED, 512, 128, tex, PVR_FILTER_NONE);
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    cxt.depth.write = PVR_DEPTHWRITE_DISABLE;
    cxt.gen.culling = PVR_CULLING_NONE;
    pvr_poly_compile(&hdr, &cxt);
    sq_emit_hdr(&hdr);
    const float x0 = 64.0f, y0 = 380.0f;
    for (int i = 0; i < 4; i++) {
        pvr_vertex_t v __attribute__((aligned(32)));
        int r = i >> 1, b = !(i & 1);
        v.flags = i == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        v.x = x0 + (r ? (float)NOTICE_W : 0.0f);
        v.y = y0 + (b ? (float)NOTICE_H : 0.0f);
        v.z = 1000.0f;
        v.u = r ? 1.0f : 0.0f;
        v.v = b ? (float)NOTICE_H / 128.0f : 0.0f;
        v.argb = (uint32_t)(k * 255.0f) << 24 | 0xFFFFFFu;
        v.oargb = 0;
        sq_emit_vert(&v);
    }
}
#endif
