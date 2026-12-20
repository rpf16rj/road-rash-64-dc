#include <kos.h>
#include <dc/sound/stream.h>
#include <cstdio>
#include <cstring>
#include <cstdint>

#include "recomp.h"
#include "ultramodern/ultra64.h"

/* DC_NO_PERF: build without any profiling timers (they compile to 0). */
#ifdef DC_NO_PERF
#undef timer_us_gettime64
#define timer_us_gettime64() 0ULL
#endif

/* ============================================================================
 * Native 32-Bit HLE aspMain (libultra ABI1) Audio Synthesizer + AICA Driver
 * Replaces cycle-emulated RSP vector code (aspMain.cpp) for ~50x SH-4 speedup
 * ============================================================================ */

namespace {

/* Per-second audio statistics: us in adpcm, resample, envmixer, mixer, other; tasks; commands. */
uint32_t s_ast[7];
int s_acat = 4;
uint64_t s_acat_t0 = 0;
inline void acat_switch(int cat) {
    if (cat == s_acat) return;
    uint64_t now = timer_us_gettime64();
    s_ast[s_acat] += static_cast<uint32_t>(now - s_acat_t0);
    s_acat_t0 = now;
    s_acat = cat;
}

constexpr uint32_t RING_CAP  = 16384; /* 16 KB per channel (~370 ms at 22050 Hz) */
constexpr uint32_t RING_MASK = RING_CAP - 1u;

struct AudioRing {
    uint8_t ALIGNED(32) buf[RING_CAP];
    volatile uint32_t head = 0;
    volatile uint32_t tail = 0;
};

AudioRing s_ring_l;
AudioRing s_ring_r;

snd_stream_hnd_t s_shnd = SND_STREAM_INVALID;
uint32_t s_audio_freq = 22050;
bool s_stream_started = false;
bool s_audio_ok = false;

inline void ring_write(AudioRing& r, const void* src, uint32_t bytes) {
    uint32_t head = r.head;
    uint32_t tail = r.tail;
    uint32_t free_bytes = RING_CAP - (head - tail);
    if (bytes > free_bytes) {
        bytes = free_bytes & ~1u;
    }
    if (bytes == 0) return;

    uint32_t idx = head & RING_MASK;
    uint32_t first = (bytes < (RING_CAP - idx)) ? bytes : (RING_CAP - idx);
    memcpy(r.buf + idx, src, first);
    if (bytes > first) {
        memcpy(r.buf, static_cast<const uint8_t*>(src) + first, bytes - first);
    }
    r.head = head + bytes;
}

inline void ring_read_aica(AudioRing& r, uintptr_t dst_aica, uint32_t bytes) {
    static uint8_t ALIGNED(32) tmp[4096];
    while (bytes > 0) {
        uint32_t chunk = (bytes > sizeof(tmp)) ? sizeof(tmp) : bytes;
        uint32_t tail = r.tail;
        uint32_t head = r.head;
        uint32_t avail = head - tail;

        if (avail >= chunk) {
            uint32_t idx = tail & RING_MASK;
            uint32_t first = (chunk < (RING_CAP - idx)) ? chunk : (RING_CAP - idx);
            memcpy(tmp, r.buf + idx, first);
            if (chunk > first) {
                memcpy(tmp + first, r.buf, chunk - first);
            }
            r.tail = tail + chunk;
        } else {
            if (avail > 0) {
                uint32_t idx = tail & RING_MASK;
                uint32_t first = (avail < (RING_CAP - idx)) ? avail : (RING_CAP - idx);
                memcpy(tmp, r.buf + idx, first);
                if (avail > first) {
                    memcpy(tmp + first, r.buf, avail - first);
                }
                r.tail = tail + avail;
            }
            memset(tmp + avail, 0, chunk - avail);
        }

        spu_memload(dst_aica, tmp, chunk);
        dst_aica += chunk;
        bytes -= chunk;
    }
}

size_t dc_audio_cb(snd_stream_hnd_t hnd, uintptr_t l_addr, uintptr_t r_addr, size_t req) {
    (void)hnd;
    uint32_t per_ch = static_cast<uint32_t>(req >> 1);
    ring_read_aica(s_ring_l, l_addr, per_ch);
    ring_read_aica(s_ring_r, r_addr, per_ch);
    return req;
}

void* dc_audio_poll_thread(void* arg) {
    (void)arg;
    while (true) {
        if (s_audio_ok && s_stream_started && s_shnd != SND_STREAM_INVALID) {
            snd_stream_poll(s_shnd);
        }
        thd_sleep(8);
    }
    return nullptr;
}

/* ============================================================================
 * ABI1 HLE State & Helpers
 * s_dmem uses the SAME 32-bit word-swapped (^2 / ^3) layout as N64Recomp rdram
 * so all RDRAM <-> DMEM transfers are direct memcpy!
 * ============================================================================ */
constexpr uint32_t AUD_DMEM_BASE = 0x5C0u;
uint8_t  ALIGNED(32) s_dmem[4096];
uint32_t s_seg[16];

uint16_t s_buf_in    = 0;
uint16_t s_buf_out   = 0;
uint16_t s_buf_count = 0;
uint16_t s_aux_dry_r = 0;
uint16_t s_aux_wet_l = 0;
uint16_t s_aux_wet_r = 0;

int16_t  s_vol_cur_l = 0;
int16_t  s_vol_cur_r = 0;
int16_t  s_vol_tgt_l = 0;
int16_t  s_vol_tgt_r = 0;
int32_t  s_vol_rate_l = 0; /* 16.16 fixed point */
int32_t  s_vol_rate_r = 0; /* 16.16 fixed point */
int16_t  s_vol_dry   = 0;
int16_t  s_vol_wet   = 0;
uint32_t s_loop_addr = 0;

inline uint8_t dmem_bu(uint32_t off) {
    return s_dmem[(off & 0xFFFu) ^ 3u];
}

inline int16_t dmem_s16(uint32_t off) {
    return *reinterpret_cast<const int16_t*>(s_dmem + (((off & 0xFFEu)) ^ 2u));
}

inline void dmem_set_s16(uint32_t off, int16_t v) {
    *reinterpret_cast<int16_t*>(s_dmem + (((off & 0xFFEu)) ^ 2u)) = v;
}

inline int16_t clamp16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}

/* DMEM stores the two halfwords of each 32-bit word swapped (^2). An element-wise operation
 * over ranges that start on 4-byte boundaries and cover whole words can run directly on the
 * physical halfwords: every buffer is permuted the same way, so element k still meets k. */
inline int16_t* dmem_p16(uint32_t off) {
    return reinterpret_cast<int16_t*>(s_dmem + off);
}
inline bool dmem_span_ok(uint32_t off, uint32_t bytes) {
    return ((off | bytes) & 3u) == 0 && off + bytes <= 4096u;
}

inline uint32_t seg_to_dram(uint32_t seg_word) {
    uint32_t seg = (seg_word >> 24) & 0xFu;
    uint32_t off = seg_word & 0x00FFFFFFu;
    return (s_seg[seg] + off) & DC_RDRAM_MASK;
}

inline void copy_rdram_to_dmem(const uint8_t* rdram, uint32_t dmem_dst, uint32_t dram_src, uint32_t len) {
    dmem_dst &= 0xFFFu;
    dram_src &= DC_RDRAM_MASK;
    if (dmem_dst + len > 4096u) len = 4096u - dmem_dst;
    if (dram_src + len > DC_RDRAM_SIZE) len = DC_RDRAM_SIZE - dram_src;
    if (((dmem_dst & 3u) == 0) && ((dram_src & 3u) == 0) && ((len & 3u) == 0)) {
        memcpy(s_dmem + dmem_dst, rdram + dram_src, len);
    } else {
        for (uint32_t i = 0; i < len; i++) {
            s_dmem[((dmem_dst + i) & 0xFFFu) ^ 3u] = rdram[((dram_src + i) & DC_RDRAM_MASK) ^ 3u];
        }
    }
}

inline void copy_dmem_to_rdram(uint8_t* rdram, uint32_t dram_dst, uint32_t dmem_src, uint32_t len) {
    dmem_src &= 0xFFFu;
    dram_dst &= DC_RDRAM_MASK;
    if (dmem_src + len > 4096u) len = 4096u - dmem_src;
    if (dram_dst + len > DC_RDRAM_SIZE) len = DC_RDRAM_SIZE - dram_dst;
    if (((dmem_src & 3u) == 0) && ((dram_dst & 3u) == 0) && ((len & 3u) == 0)) {
        memcpy(rdram + dram_dst, s_dmem + dmem_src, len);
    } else {
        for (uint32_t i = 0; i < len; i++) {
            rdram[((dram_dst + i) & DC_RDRAM_MASK) ^ 3u] = s_dmem[((dmem_src + i) & 0xFFFu) ^ 3u];
        }
    }
}

void hle_adpcm(uint8_t* rdram, uint8_t flags, uint32_t state_dram) {
    uint32_t in_p  = s_buf_in;
    uint32_t out_p = s_buf_out;
    int32_t  count = s_buf_count;

    if (flags & 0x1u) {
        memset(s_dmem + (out_p & 0xFE0u), 0, 32);
    } else {
        uint32_t src_state = (flags & 0x2u) ? s_loop_addr : state_dram;
        copy_rdram_to_dmem(rdram, out_p, src_state, 32);
    }

    int32_t prev2 = dmem_s16(out_p + 28);
    int32_t prev1 = dmem_s16(out_p + 30);
    out_p = (out_p + 32u) & 0xFFFu;

    while (count > 0) {
        uint8_t hdr   = dmem_bu(in_p++);
        uint32_t lsh  = (hdr >> 4) & 0xFu;
        if (lsh > 12u) lsh = 12u;
        uint32_t pred = (hdr & 0xFu) << 5; /* * 32 bytes per predictor at 0x4C0 */
        uint32_t book_base = 0x4C0u + pred;

        int16_t b1[8], b2[8];
        for (int i = 0; i < 8; i++) {
            b1[i] = dmem_s16(book_base + i * 2);
            b2[i] = dmem_s16(book_base + 16 + i * 2);
        }

        for (int sub = 0; sub < 2; sub++) {
            int32_t e[8];
            for (int k = 0; k < 4; k++) {
                uint8_t byte = dmem_bu(in_p++);
                int32_t n0 = static_cast<int8_t>(byte) >> 4;
                int32_t n1 = static_cast<int8_t>(byte << 4) >> 4;
                e[k * 2 + 0] = n0 << lsh;
                e[k * 2 + 1] = n1 << lsh;
            }

            int16_t out8[8];
            for (int i = 0; i < 8; i++) {
                int32_t acc = b1[i] * prev2 + b2[i] * prev1 + (e[i] << 11);
                for (int j = 0; j < i; j++) {
                    acc += b2[i - 1 - j] * e[j];
                }
                out8[i] = clamp16(acc >> 11);
                dmem_set_s16(out_p + i * 2, out8[i]);
            }
            prev2 = out8[6];
            prev1 = out8[7];
            out_p = (out_p + 16u) & 0xFFFu;
        }
        count -= 32;
    }

    copy_dmem_to_rdram(rdram, state_dram, (out_p - 32u) & 0xFFFu, 32);
}

void hle_polef(uint8_t* rdram, uint8_t flags, uint16_t gain, uint32_t state_dram) {
    int32_t count = s_buf_count;
    if (count <= 0) return;

    int32_t prev2 = 0, prev1 = 0;
    if (!(flags & 0x1u)) {
        prev2 = MEM_H(4, state_dram);
        prev1 = MEM_H(6, state_dram);
    }

    int16_t h1[8], h2[8];
    for (int i = 0; i < 8; i++) {
        h1[i] = dmem_s16(0x4C0u + i * 2);
        int32_t raw2 = dmem_s16(0x4D0u + i * 2);
        h2[i] = static_cast<int16_t>((raw2 * static_cast<int32_t>(gain)) >> 14);
        dmem_set_s16(0x4D0u + i * 2, h2[i]);
    }

    uint32_t in_p  = s_buf_in;
    uint32_t out_p = s_buf_out;
    while (count > 0) {
        int32_t x[8];
        for (int i = 0; i < 8; i++) x[i] = dmem_s16(in_p + i * 2);

        int16_t y[8];
        for (int i = 0; i < 8; i++) {
            int32_t acc = h1[i] * prev2 + h2[i] * prev1 + (x[i] << 14);
            for (int j = 0; j < i; j++) {
                acc += h2[i - 1 - j] * x[j];
            }
            y[i] = clamp16(acc >> 14);
            dmem_set_s16(out_p + i * 2, y[i]);
        }
        prev2 = y[6];
        prev1 = y[7];
        in_p  = (in_p  + 16u) & 0xFFFu;
        out_p = (out_p + 16u) & 0xFFFu;
        count -= 16;
    }

    uint32_t tail = (out_p - 8u) & 0xFFFu;
    copy_dmem_to_rdram(rdram, state_dram, tail, 8);
}

void hle_resample(uint8_t* rdram, uint8_t flags, uint16_t pitch, uint32_t state_dram) {
    uint32_t orig_in = s_buf_in;
    uint32_t in_p    = orig_in;
    uint32_t out_p   = s_buf_out;
    int32_t  n_out   = s_buf_count >> 1; /* number of 16-bit samples */

    uint8_t state_buf[32];
    if (flags & 0x1u) {
        memset(state_buf, 0, sizeof(state_buf));
    } else {
        for (uint32_t i = 0; i < 32; i += 4) {
            *reinterpret_cast<int32_t*>(state_buf + i) = MEM_W(i, state_dram);
        }
    }

    if (flags & 0x2u) {
        uint16_t extra = *reinterpret_cast<uint16_t*>(state_buf + (0x0Au ^ 2u));
        if (extra <= 16u) {
            uint32_t dst = (in_p - 16u) & 0xFFFu;
            memcpy(s_dmem + dst, state_buf + 0x10u, 16);
            in_p = (in_p - extra) & 0xFFFu;
        }
    }

    in_p = (in_p - 8u) & 0xFFFu;
    for (int i = 0; i < 8; i += 4) {
        *reinterpret_cast<int32_t*>(s_dmem + ((in_p + i) & 0xFFCu)) =
            *reinterpret_cast<const int32_t*>(state_buf + i);
    }

    uint32_t phase = *reinterpret_cast<uint16_t*>(state_buf + (0x08u ^ 2u));
    uint32_t step  = static_cast<uint32_t>(pitch) << 1;

    for (int32_t i = 0; i < n_out; i++) {
        uint32_t idx  = phase >> 16;
        int32_t  frac = static_cast<int32_t>((phase & 0xFFFFu) >> 1);
        uint32_t byte_off = (in_p + (idx + 2u) * 2u) & 0xFFEu;
        int32_t s0 = dmem_s16(byte_off);
        int32_t s1 = dmem_s16(byte_off + 2u);
        int32_t val = s0 + (((s1 - s0) * frac) >> 15);
        dmem_set_s16(out_p + i * 2u, clamp16(val));
        phase += step;
    }

    uint32_t end_in = (in_p + ((phase >> 16) * 2u)) & 0xFFEu;
    for (int i = 0; i < 4; i++) {
        *reinterpret_cast<int16_t*>(state_buf + ((i * 2) ^ 2)) = dmem_s16(end_in + i * 2u);
    }
    *reinterpret_cast<uint16_t*>(state_buf + (0x08u ^ 2u)) = static_cast<uint16_t>(phase & 0xFFFFu);

    uint32_t after_hist = (end_in + 8u) & 0xFFFu;
    uint32_t consumed   = (after_hist - orig_in) & 0xFFFu;
    uint32_t rem        = consumed & 0xFu;
    uint16_t extra_out  = (rem == 0u) ? 16u : static_cast<uint16_t>(16u - rem);
    uint32_t align_src  = (after_hist - rem) & 0xFF0u;

    *reinterpret_cast<uint16_t*>(state_buf + (0x0Au ^ 2u)) = extra_out;
    memcpy(state_buf + 0x10u, s_dmem + align_src, 16);

    for (uint32_t i = 0; i < 32; i += 4) {
        MEM_W(i, state_dram) = *reinterpret_cast<const int32_t*>(state_buf + i);
    }
}

void hle_envmixer(uint8_t* rdram, uint8_t flags, uint32_t state_dram) {
    int32_t cur_l, cur_r;
    int16_t tgt_l, tgt_r, dry, wet;
    int32_t rate_l, rate_r;

    if (flags & 0x1u) {
        cur_l  = static_cast<int32_t>(s_vol_cur_l) << 16;
        cur_r  = static_cast<int32_t>(s_vol_cur_r) << 16;
        tgt_l  = s_vol_tgt_l;
        tgt_r  = s_vol_tgt_r;
        rate_l = s_vol_rate_l;
        rate_r = s_vol_rate_r;
        dry    = s_vol_dry;
        wet    = s_vol_wet;
    } else {
        cur_l  = MEM_W(0x00, state_dram);
        cur_r  = MEM_W(0x04, state_dram);
        tgt_l  = MEM_H(0x08, state_dram);
        tgt_r  = MEM_H(0x0A, state_dram);
        rate_l = MEM_W(0x0C, state_dram);
        rate_r = MEM_W(0x10, state_dram);
        dry    = MEM_H(0x14, state_dram);
        wet    = MEM_H(0x16, state_dram);
    }

    uint32_t in_p    = s_buf_in;
    uint32_t dry_l_p = s_buf_out;
    uint32_t dry_r_p = s_aux_dry_r;
    uint32_t wet_l_p = s_aux_wet_l;
    uint32_t wet_r_p = s_aux_wet_r;
    int32_t  n_samp  = s_buf_count >> 1;
    bool     do_aux  = (flags & 0x8u) != 0;

    int32_t tgt_l32 = static_cast<int32_t>(tgt_l) << 16;
    int32_t tgt_r32 = static_cast<int32_t>(tgt_r) << 16;

    const uint32_t span = static_cast<uint32_t>(n_samp) * 2u;
    const bool fast = n_samp > 0 && (n_samp & 1) == 0 &&
                      dmem_span_ok(in_p, span) && dmem_span_ok(dry_l_p, span) && dmem_span_ok(dry_r_p, span) &&
                      (!do_aux || (dmem_span_ok(wet_l_p, span) && dmem_span_ok(wet_r_p, span)));

    for (int32_t i = 0; fast && i < n_samp; i += 8) {
        int32_t chunk = (n_samp - i < 8) ? (n_samp - i) : 8;

        if (rate_l != 0x10000 && cur_l != tgt_l32) {
            int64_t next_l = (static_cast<int64_t>(cur_l) * static_cast<uint32_t>(rate_l)) >> 16;
            if (rate_l > 0x10000) {
                cur_l = (next_l > tgt_l32) ? tgt_l32 : static_cast<int32_t>(next_l);
            } else {
                cur_l = (next_l < tgt_l32) ? tgt_l32 : static_cast<int32_t>(next_l);
            }
        }
        if (rate_r != 0x10000 && cur_r != tgt_r32) {
            int64_t next_r = (static_cast<int64_t>(cur_r) * static_cast<uint32_t>(rate_r)) >> 16;
            if (rate_r > 0x10000) {
                cur_r = (next_r > tgt_r32) ? tgt_r32 : static_cast<int32_t>(next_r);
            } else {
                cur_r = (next_r < tgt_r32) ? tgt_r32 : static_cast<int32_t>(next_r);
            }
        }

        int32_t vol_l = cur_l >> 16;
        int32_t vol_r = cur_r >> 16;
        int32_t dl_gain = (vol_l * static_cast<int32_t>(dry)) >> 15;
        int32_t dr_gain = (vol_r * static_cast<int32_t>(dry)) >> 15;

        const int16_t* src = dmem_p16(in_p) + i;
        int16_t* dl = dmem_p16(dry_l_p) + i;
        int16_t* dr = dmem_p16(dry_r_p) + i;
        for (int32_t k = 0; k < chunk; k++) {
            int32_t sm = src[k];
            dl[k] = clamp16(dl[k] + ((sm * dl_gain) >> 15));
            dr[k] = clamp16(dr[k] + ((sm * dr_gain) >> 15));
        }
        if (do_aux) {
            int32_t wl_gain = (vol_l * static_cast<int32_t>(wet)) >> 15;
            int32_t wr_gain = (vol_r * static_cast<int32_t>(wet)) >> 15;
            int16_t* wl = dmem_p16(wet_l_p) + i;
            int16_t* wr = dmem_p16(wet_r_p) + i;
            for (int32_t k = 0; k < chunk; k++) {
                int32_t sm = src[k];
                wl[k] = clamp16(wl[k] + ((sm * wl_gain) >> 15));
                wr[k] = clamp16(wr[k] + ((sm * wr_gain) >> 15));
            }
        }
    }

    for (int32_t i = 0; !fast && i < n_samp; i += 8) {
        int32_t chunk = (n_samp - i < 8) ? (n_samp - i) : 8;

        if (rate_l != 0x10000 && cur_l != tgt_l32) {
            int64_t next_l = (static_cast<int64_t>(cur_l) * static_cast<uint32_t>(rate_l)) >> 16;
            if (rate_l > 0x10000) {
                cur_l = (next_l > tgt_l32) ? tgt_l32 : static_cast<int32_t>(next_l);
            } else {
                cur_l = (next_l < tgt_l32) ? tgt_l32 : static_cast<int32_t>(next_l);
            }
        }
        if (rate_r != 0x10000 && cur_r != tgt_r32) {
            int64_t next_r = (static_cast<int64_t>(cur_r) * static_cast<uint32_t>(rate_r)) >> 16;
            if (rate_r > 0x10000) {
                cur_r = (next_r > tgt_r32) ? tgt_r32 : static_cast<int32_t>(next_r);
            } else {
                cur_r = (next_r < tgt_r32) ? tgt_r32 : static_cast<int32_t>(next_r);
            }
        }

        int32_t vol_l = cur_l >> 16;
        int32_t vol_r = cur_r >> 16;
        int32_t dl_gain = (vol_l * static_cast<int32_t>(dry)) >> 15;
        int32_t dr_gain = (vol_r * static_cast<int32_t>(dry)) >> 15;
        int32_t wl_gain = (vol_l * static_cast<int32_t>(wet)) >> 15;
        int32_t wr_gain = (vol_r * static_cast<int32_t>(wet)) >> 15;

        for (int32_t k = 0; k < chunk; k++) {
            uint32_t off = (i + k) * 2u;
            int32_t s = dmem_s16(in_p + off);

            int32_t dl = dmem_s16(dry_l_p + off) + ((s * dl_gain) >> 15);
            int32_t dr = dmem_s16(dry_r_p + off) + ((s * dr_gain) >> 15);
            dmem_set_s16(dry_l_p + off, clamp16(dl));
            dmem_set_s16(dry_r_p + off, clamp16(dr));

            if (do_aux) {
                int32_t wl = dmem_s16(wet_l_p + off) + ((s * wl_gain) >> 15);
                int32_t wr = dmem_s16(wet_r_p + off) + ((s * wr_gain) >> 15);
                dmem_set_s16(wet_l_p + off, clamp16(wl));
                dmem_set_s16(wet_r_p + off, clamp16(wr));
            }
        }
    }

    MEM_W(0x00, state_dram) = cur_l;
    MEM_W(0x04, state_dram) = cur_r;
    MEM_H(0x08, state_dram) = tgt_l;
    MEM_H(0x0A, state_dram) = tgt_r;
    MEM_W(0x0C, state_dram) = rate_l;
    MEM_W(0x10, state_dram) = rate_r;
    MEM_H(0x14, state_dram) = dry;
    MEM_H(0x16, state_dram) = wet;
}

} // namespace

extern "C" void dc_rsp_audio_init(void) {
    memset(s_dmem, 0, sizeof(s_dmem));
    memset(s_seg, 0, sizeof(s_seg));

    if (snd_stream_init() == 0) {
        s_shnd = snd_stream_alloc(nullptr, 4096);
        if (s_shnd != SND_STREAM_INVALID) {
            snd_stream_set_callback_direct(s_shnd, dc_audio_cb);
            snd_stream_volume(s_shnd, 220);
            s_audio_ok = true;

            kthread_attr_t attr{};
            attr.create_detached = 1;
            attr.stack_size = 16384;
            attr.prio = PRIO_DEFAULT - 1;
            attr.label = "AICA_POLL";
            thd_create_ex(&attr, dc_audio_poll_thread, nullptr);
            printf("[DC Audio] Native HLE ABI1 + AICA stream initialized\n");
        }
    } else {
        printf("[DC Audio] Warning: snd_stream_init failed\n");
    }
}

extern "C" bool dc_rsp_audio_need_more(void) {
    /* Only request a new N64 audio frame when < ~80 ms buffered per channel */
    return (s_ring_l.head - s_ring_l.tail) < 3584u;
}

extern "C" void dc_rsp_run_audio_task(uint8_t* rdram, const OSTask* task) {
    uint32_t cmd_ptr  = static_cast<uint32_t>(task->t.data_ptr) & DC_RDRAM_MASK;
    uint32_t cmd_bytes = static_cast<uint32_t>(task->t.data_size);
    if (cmd_bytes > 0x10000u) cmd_bytes = 0x10000u;

    memset(s_seg, 0, sizeof(s_seg));
    uint32_t n_cmds = cmd_bytes >> 3;

    s_ast[5]++;
    s_ast[6] += n_cmds;
    s_acat = 4;
    s_acat_t0 = timer_us_gettime64();
    for (uint32_t c = 0; c < n_cmds; c++) {
        uint32_t addr = (cmd_ptr + c * 8u) & DC_RDRAM_MASK;
        uint32_t w0 = static_cast<uint32_t>(MEM_W(0, addr));
        uint32_t w1 = static_cast<uint32_t>(MEM_W(4, addr));
        uint32_t op = (w0 >> 24) & 0x1Fu;
        acat_switch(op == 0x01 ? 0 : op == 0x05 ? 1 : op == 0x03 ? 2 : op == 0x0C ? 3 : 4);

        switch (op) {
            case 0x00: /* A_SPNOOP */
                break;

            case 0x01: /* A_ADPCM */
                hle_adpcm(rdram, static_cast<uint8_t>(w0 >> 16), seg_to_dram(w1));
                break;

            case 0x02: { /* A_CLEARBUFF */
                uint32_t dmem_off = ((w0 & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFFu;
                uint32_t len      = w1 & 0xFFFFu;
                if (len > 0) {
                    if (dmem_off + len > 4096u) len = 4096u - dmem_off;
                    if (dmem_span_ok(dmem_off, len)) memset(s_dmem + dmem_off, 0, len);
                    else for (uint32_t i = 0; i < len; i += 2) dmem_set_s16(dmem_off + i, 0);
                }
                break;
            }

            case 0x03: /* A_ENVMIXER */
                hle_envmixer(rdram, static_cast<uint8_t>(w0 >> 16), seg_to_dram(w1));
                break;

            case 0x04: /* A_LOADBUFF */
                if (s_buf_count > 0) {
                    copy_rdram_to_dmem(rdram, s_buf_in, seg_to_dram(w1), s_buf_count);
                }
                break;

            case 0x05: /* A_RESAMPLE */
                hle_resample(rdram, static_cast<uint8_t>(w0 >> 16),
                             static_cast<uint16_t>(w0 & 0xFFFFu), seg_to_dram(w1));
                break;

            case 0x06: /* A_SAVEBUFF */
                if (s_buf_count > 0) {
                    copy_dmem_to_rdram(rdram, seg_to_dram(w1), s_buf_out, s_buf_count);
                }
                break;

            case 0x07: /* A_SEGMENT */
                s_seg[(w1 >> 24) & 0xFu] = w1 & 0x00FFFFFFu;
                break;

            case 0x08: { /* A_SETBUFF */
                uint8_t flags = static_cast<uint8_t>(w0 >> 16);
                if (flags & 0x8u) {
                    s_aux_dry_r = static_cast<uint16_t>(((w0 & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFEu);
                    s_aux_wet_l = static_cast<uint16_t>((((w1 >> 16) & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFEu);
                    s_aux_wet_r = static_cast<uint16_t>(((w1 & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFEu);
                } else {
                    s_buf_in    = static_cast<uint16_t>(((w0 & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFFu);
                    s_buf_out   = static_cast<uint16_t>((((w1 >> 16) & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFFu);
                    s_buf_count = static_cast<uint16_t>(w1 & 0xFFFFu);
                }
                break;
            }

            case 0x09: { /* A_SETVOL */
                uint8_t flags = static_cast<uint8_t>(w0 >> 16);
                if (flags & 0x8u) {
                    s_vol_dry = static_cast<int16_t>(w0 & 0xFFFFu);
                    s_vol_wet = static_cast<int16_t>(w1 & 0xFFFFu);
                } else if (flags & 0x4u) {
                    if (flags & 0x2u) s_vol_cur_l = static_cast<int16_t>(w0 & 0xFFFFu);
                    else              s_vol_cur_r = static_cast<int16_t>(w0 & 0xFFFFu);
                } else {
                    if (flags & 0x2u) {
                        s_vol_tgt_l  = static_cast<int16_t>(w0 & 0xFFFFu);
                        s_vol_rate_l = static_cast<int32_t>(w1);
                    } else {
                        s_vol_tgt_r  = static_cast<int16_t>(w0 & 0xFFFFu);
                        s_vol_rate_r = static_cast<int32_t>(w1);
                    }
                }
                break;
            }

            case 0x0A: { /* A_DMEMMOVE */
                uint32_t src = ((w0 & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFFu;
                uint32_t dst = (((w1 >> 16) & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFFu;
                uint32_t len = w1 & 0xFFFFu;
                if (dmem_span_ok(src, len) && dmem_span_ok(dst, len) && (dst + len <= src || src + len <= dst)) {
                    memcpy(s_dmem + dst, s_dmem + src, len);
                    break;
                }
                for (uint32_t i = 0; i < len; i += 2) {
                    dmem_set_s16(dst + i, dmem_s16(src + i));
                }
                break;
            }

            case 0x0B: { /* A_LOADADPCM */
                uint32_t len = w0 & 0xFFFFu;
                if (len > 0) copy_rdram_to_dmem(rdram, 0x4C0u, seg_to_dram(w1), len);
                break;
            }

            case 0x0C: { /* A_MIXER */
                int32_t  gain = static_cast<int16_t>(w0 & 0xFFFFu);
                uint32_t src  = (((w1 >> 16) & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFEu;
                uint32_t dst  = ((w1 & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFEu;
                uint32_t len  = s_buf_count;
                if (dmem_span_ok(src, len) && dmem_span_ok(dst, len)) {
                    const int16_t* sp = dmem_p16(src);
                    int16_t* dp = dmem_p16(dst);
                    for (uint32_t k = 0, n = len >> 1; k < n; k++) {
                        dp[k] = clamp16(dp[k] + ((static_cast<int32_t>(sp[k]) * gain) >> 15));
                    }
                    break;
                }
                for (uint32_t i = 0; i < len; i += 2) {
                    int32_t s = dmem_s16(src + i);
                    int32_t d = dmem_s16(dst + i) + ((s * gain) >> 15);
                    dmem_set_s16(dst + i, clamp16(d));
                }
                break;
            }

            case 0x0D: { /* A_INTERLEAVE */
                uint32_t left  = (((w1 >> 16) & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFEu;
                uint32_t right = ((w1 & 0xFFFFu) + AUD_DMEM_BASE) & 0xFFEu;
                uint32_t out_p = s_buf_out;
                uint32_t n_samp = s_buf_count >> 1;
                if ((n_samp & 1u) == 0 && dmem_span_ok(left, n_samp * 2u) && dmem_span_ok(right, n_samp * 2u) &&
                    dmem_span_ok(out_p, n_samp * 4u) &&
                    (out_p >= left + n_samp * 2u || out_p + n_samp * 4u <= left) &&
                    (out_p >= right + n_samp * 2u || out_p + n_samp * 4u <= right)) {
                    /* Logical sample i lives at physical i ^ 1; logical out[2i] (left) at 2i + 1. */
                    const int16_t* lp = dmem_p16(left);
                    const int16_t* rp = dmem_p16(right);
                    int16_t* op = dmem_p16(out_p);
                    for (uint32_t i = 0; i < n_samp; i++) {
                        op[2u * i + 1u] = lp[i ^ 1u];
                        op[2u * i]      = rp[i ^ 1u];
                    }
                    break;
                }
                for (uint32_t i = 0; i < n_samp; i++) {
                    int16_t l = dmem_s16(left  + i * 2u);
                    int16_t r = dmem_s16(right + i * 2u);
                    dmem_set_s16(out_p + i * 4u + 0u, l);
                    dmem_set_s16(out_p + i * 4u + 2u, r);
                }
                break;
            }

            case 0x0E: /* A_POLEF */
                hle_polef(rdram, static_cast<uint8_t>(w0 >> 16),
                          static_cast<uint16_t>(w0 & 0xFFFFu), seg_to_dram(w1));
                break;

            case 0x0F: /* A_SETLOOP */
                s_loop_addr = seg_to_dram(w1);
                break;

            default:
                break;
        }
    }
    s_ast[s_acat] += static_cast<uint32_t>(timer_us_gettime64() - s_acat_t0);
}

extern "C" void dc_rsp_audio_take_stats(uint32_t out[7]) {
    for (int i = 0; i < 7; i++) { out[i] = s_ast[i]; s_ast[i] = 0; }
}

extern "C" void osAiSetFrequency_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t freq = (uint32_t)ctx->r4;
    if (freq < 8000 || freq > 48000) freq = 22050;
    if (freq != s_audio_freq) printf("[DC Audio] osAiSetFrequency %lu Hz\n", (unsigned long)freq);
    s_audio_freq = freq;
    ctx->r2 = (gpr)(int32_t)freq;
}

/* Rate at which the game's synthesizer plays a voice at pitch 1.0 (its output rate). */
extern "C" float dc_audio_synth_rate(void) { return (float)s_audio_freq; }

extern "C" void osAiSetNextBuffer_recomp(uint8_t* rdram, recomp_context* ctx) {
    uint32_t buf_addr = (uint32_t)ctx->r4;
    uint32_t byte_len = (uint32_t)ctx->r5 & ~3u;
    uint32_t frames = byte_len >> 2;

    if (s_audio_ok && frames > 0) {
        static int16_t ALIGNED(32) left_tmp[2048];
        static int16_t ALIGNED(32) right_tmp[2048];

        const int16_t* src = reinterpret_cast<const int16_t*>(rdram + (buf_addr & DC_RDRAM_MASK));
        uint32_t pos = 0;
        while (pos < frames) {
            uint32_t chunk = (frames - pos > 2048) ? 2048 : (frames - pos);
            extern int g_dc_aica_audio;
            if (g_dc_aica_audio) {
                /* The software mixer is off (voices are AICA channels): keep the stream, and
                 * with it the game's audio pacing, running on silence. */
                memset(left_tmp, 0, chunk * sizeof(int16_t));
                memset(right_tmp, 0, chunk * sizeof(int16_t));
            } else {
                for (uint32_t i = 0; i < chunk; i++) {
                    left_tmp[i]  = src[2 * (pos + i) + 1];
                    right_tmp[i] = src[2 * (pos + i) + 0];
                }
            }
            ring_write(s_ring_l, left_tmp, chunk * sizeof(int16_t));
            ring_write(s_ring_r, right_tmp, chunk * sizeof(int16_t));
            pos += chunk;
        }

        if (!s_stream_started && (s_ring_l.head - s_ring_l.tail) >= 2048) {
            s_stream_started = true;
            snd_stream_start(s_shnd, s_audio_freq, 1);
        }
        if (s_stream_started) {
            snd_stream_poll(s_shnd);
        }
    }

    ctx->r2 = 0;
}

extern "C" void osAiGetLength_recomp(uint8_t* rdram, recomp_context* ctx) {
    (void)rdram;
    uint32_t ch_bytes = s_ring_l.head - s_ring_l.tail;
    uint32_t frames_per_vi = (s_audio_freq / 60) * 2;
    if (ch_bytes > frames_per_vi) {
        ch_bytes -= frames_per_vi;
    } else {
        ch_bytes = 0;
    }
    ctx->r2 = (gpr)(int32_t)(ch_bytes * 2);
}
