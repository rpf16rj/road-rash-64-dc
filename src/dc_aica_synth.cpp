/* AICA hardware voices for the libultra synthesizer (alSyn*).
 *
 * The game drives every sound (music sequencer and sound-effect player) through the stock
 * libultra synthesizer API. Hooks at the entry of those functions (see cspeed_dc.toml and
 * RecompiledFuncs) mirror each ALVoice onto an AICA channel: the sample (N64 VADPCM or raw
 * PCM16 from ROM) is decoded once into sound RAM, and pitch / volume / pan become channel
 * frequency / level / pan. The software mixer (RSP audio HLE) is then skipped, which is what
 * the Dreamcast ports of SF64/MK64 do with their native synthesizers.
 *
 * Like the N64, which applies parameter updates at the next audio frame, all changes are
 * collected per voice and sent to the AICA once per audio task (dc_aica_synth_frame).
 *
 * Known gaps (first version): no reverb (fxmix only scales the dry level), volume ramps are
 * stepped at the audio-frame rate, and channels can play at most 65534 samples.
 */
#include <kos.h>
#include <dc/sound/sound.h>
#include <dc/sound/sfxmgr.h>
#include <dc/sound/aica_comm.h>
#include <dc/spu.h>
#include <dc/g2bus.h>
#include <cstddef>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdint>

#include "recomp.h"

extern "C" void dc_rom_read(uint32_t rom_off, uint8_t* dst, uint32_t n);
extern "C" { uint32_t g_dc_stream_total = 0, g_dc_stream_last_len = 0, g_dc_decim_last_len = 0; }

namespace {

constexpr int      MAX_VOICES    = 160;
constexpr int      MAX_CHANNELS  = 40;
constexpr int      MAX_SAMPLES   = 256;
constexpr uint32_t MAX_PCM       = 65534;      /* AICA LEA is 16 bits */
} // namespace
extern "C" float dc_audio_synth_rate(void);
namespace {
#define OUTPUT_RATE (dc_audio_synth_rate())   /* the game's synthesizer rate: pitch 1.0 */
constexpr float    MASTER        = 0.55f;  // was 0.85 (too loud on real hardware)

/* ALWaveTable (libultra): base, len, type, flags, waveInfo { loop, book } */
constexpr uint32_t WT_BASE = 0x00, WT_LEN = 0x04, WT_TYPE = 0x08, WT_LOOP = 0x0C, WT_BOOK = 0x10;
constexpr uint32_t AL_ADPCM_WAVE = 0, AL_RAW16_WAVE = 1;
/* ALVoice: node(8), pvoice */
constexpr uint32_t VOICE_PVOICE = 0x08;

struct Sample {
    uint32_t key;          /* wavetable address in RDRAM */
    uint32_t base, len;
    uint32_t aica;         /* sound RAM address, 0 = not resident */
    uint32_t nsamp;
    uint32_t loop_start, loop_end;
    int      loop;
    uint32_t rate_div;     /* samples longer than a channel can play are stored decimated */
    uint32_t fmt;          /* AICA_SM_16BIT or AICA_SM_8BIT (large samples, to save sound RAM) */
    uint32_t last_use;
    int      users;
};

struct Voice {
    uint32_t addr;         /* ALVoice in RDRAM, 0 = free slot */
    int      chn;          /* AICA channel, -1 = none */
    int      stream;       /* streamed long sample: index into s_streams, -1 = none */
    Sample*  smp;
    uint32_t wt;
    int      pending_start;
    int      stop_after;   /* 1: stopped before it started -> play one frame; 2: stop now */
    int      playing;
    float    pitch;
    float    vol_from, vol_to;   /* 0..1 */
    uint64_t ramp_t0_ms;
    uint32_t ramp_ms;
    int      pan;                /* 0..127, 64 = centre */
    int      fx;                 /* 0..127 */
    uint32_t sent_freq, sent_vol, sent_pan;
};

Voice    s_voices[MAX_VOICES];
Sample   s_samples[MAX_SAMPLES];
int      s_chn[MAX_CHANNELS];
uint8_t  s_chn_used[MAX_CHANNELS];
int      s_nchn = 0;
int      s_ready = 0;
uint32_t s_use_clock = 1;

int16_t  s_pcm[MAX_PCM + 16] __attribute__((aligned(32)));
constexpr uint32_t SRC_CHUNK_FRAMES = 256;
uint8_t  s_src[SRC_CHUNK_FRAMES * 9 + 64] __attribute__((aligned(32)));

uint32_t s_st_starts = 0, s_st_decodes = 0, s_st_decode_kb = 0, s_st_nochan = 0, s_st_nomem = 0;
uint32_t s_st_fail = 0, s_st_novoice = 0, s_st_decim = 0;
uint32_t s_st_stolen = 0, s_st_silent = 0, s_st_short = 0, s_st_loops = 0;

inline uint32_t rd32(uint8_t* rdram, uint32_t addr) { return (uint32_t)MEM_W(0, (int32_t)addr); }
inline int16_t  rd16(uint8_t* rdram, uint32_t addr) { return (int16_t)MEM_H(0, (int32_t)addr); }

inline float bits_to_float(uint32_t b) { float f; memcpy(&f, &b, 4); return f; }

void aica_chan_cmd(int chn, uint32_t cmd, const Voice* v, uint32_t freq, uint32_t vol, uint32_t pan) {
    AICA_CMDSTR_CHANNEL(tmp, c, ch);
    c->cmd = AICA_CMD_CHAN;
    c->timestamp = 0;
    c->size = AICA_CMDSTR_CHANNEL_SIZE;
    c->cmd_id = (uint32_t)chn;
    ch->cmd = cmd;
    ch->freq = freq;
    ch->vol = vol;
    ch->pan = pan;
    if ((cmd & AICA_CH_CMD_MASK) == AICA_CH_CMD_START && v && v->smp) {
        const Sample* s = v->smp;
        ch->base = s->aica;
        ch->type = s->fmt;
        ch->length = s->nsamp;
        ch->loop = s->loop ? 1 : 0;
        ch->loopstart = s->loop ? s->loop_start : 0;
        ch->loopend = s->loop ? s->loop_end : s->nsamp;
        ch->pos = 0;
    }
    snd_sh4_to_aica(tmp, c->size);
}

/* ---------------------------------------------------------------- sample cache */

/* Output sink: keeps every sample, or averages groups of k when the sample is too long for
 * one AICA channel (it is then played k times slower in frequency, same pitch). */
struct Decim {
    uint32_t k, cnt, n;
    int32_t  acc;
    int32_t  inv_k;   /* 65536 / k */
};
inline void decim_push(Decim& d, int32_t x) {
    if (d.k == 1) { if (d.n < MAX_PCM) s_pcm[d.n++] = (int16_t)x; return; }
    d.acc += x;
    if (++d.cnt == d.k) {
        if (d.n < MAX_PCM) s_pcm[d.n++] = (int16_t)((d.acc * d.inv_k) >> 16);
        d.acc = 0;
        d.cnt = 0;
    }
}

/* N64 VADPCM (order 2, as the RSP ucode decodes it), read from ROM in chunks. */
uint32_t decode_vadpcm(uint8_t* rdram, uint32_t book_addr, uint32_t rom, uint32_t frames, Decim& d) {
    int32_t order = (int32_t)rd32(rdram, book_addr);
    int32_t npred = (int32_t)rd32(rdram, book_addr + 4);
    if (order != 2 || npred <= 0 || npred > 16) return 0;
    int16_t book[16][16];
    for (int p = 0; p < npred; p++)
        for (int k = 0; k < 16; k++) book[p][k] = rd16(rdram, book_addr + 8 + (uint32_t)(p * 16 + k) * 2);

    int32_t prev2 = 0, prev1 = 0;
    for (uint32_t f0 = 0; f0 < frames && d.n < MAX_PCM; f0 += SRC_CHUNK_FRAMES) {
        uint32_t nf = frames - f0;
        if (nf > SRC_CHUNK_FRAMES) nf = SRC_CHUNK_FRAMES;
        dc_rom_read(rom + f0 * 9, s_src, nf * 9);
        for (uint32_t f = 0; f < nf; f++) {
            const uint8_t* fr = s_src + f * 9;
            uint32_t lsh = fr[0] >> 4;
            if (lsh > 12) lsh = 12;
            int pred = fr[0] & 0xF;
            if (pred >= npred) pred = 0;
            const int16_t* b1 = &book[pred][0];
            const int16_t* b2 = &book[pred][8];
            for (int half = 0; half < 2; half++) {
                int32_t e[8];
                for (int k = 0; k < 4; k++) {
                    uint8_t byte = fr[1 + half * 4 + k];
                    e[k * 2 + 0] = (int32_t)((int8_t)byte >> 4) << lsh;
                    e[k * 2 + 1] = (int32_t)((int8_t)(byte << 4) >> 4) << lsh;
                }
                int16_t out8[8];
                for (int i = 0; i < 8; i++) {
                    int32_t acc = b1[i] * prev2 + b2[i] * prev1 + (e[i] << 11);
                    for (int j = 0; j < i; j++) acc += b2[i - 1 - j] * e[j];
                    acc >>= 11;
                    if (acc > 32767) acc = 32767; else if (acc < -32768) acc = -32768;
                    out8[i] = (int16_t)acc;
                    decim_push(d, acc);
                }
                prev2 = out8[6];
                prev1 = out8[7];
            }
        }
    }
    return d.n;
}

Sample* sample_get(uint8_t* rdram, uint32_t wt) {
    const uint32_t base = rd32(rdram, wt + WT_BASE);
    const uint32_t len  = rd32(rdram, wt + WT_LEN);
    Sample* free_slot = nullptr;
    Sample* lru = nullptr;
    for (int i = 0; i < MAX_SAMPLES; i++) {
        Sample* s = &s_samples[i];
        /* The same wavetable address may hold another bank's sound later: check its data too. */
        if (s->key == wt && s->aica && s->base == base && s->len == len) { s->last_use = ++s_use_clock; return s; }
        if (s->key == wt && s->users == 0) { free_slot = s; break; }
        if (!s->key && !free_slot) free_slot = s;
        if (s->users == 0 && (!lru || s->last_use < lru->last_use)) lru = s;
    }
    Sample* s = free_slot ? free_slot : lru;
    if (!s) return nullptr;
    if (s->aica) { snd_mem_free(s->aica); s->aica = 0; }

    uint32_t type = rd32(rdram, wt + WT_TYPE) >> 24;
    uint32_t loop_addr = rd32(rdram, wt + WT_LOOP);
    uint32_t rom = base & 0x0FFFFFFFu;
    if (rom >= 0x01000000u) rom -= 0x00000000u; /* already a ROM offset */

    uint32_t nin = 0;
    if (type == AL_ADPCM_WAVE) nin = (len / 9) * 16;
    else if (type == AL_RAW16_WAVE) nin = len / 2;
    uint32_t k = (nin + MAX_PCM - 1) / MAX_PCM;
    if (k < 1) k = 1;
    if (k > 1) { s_st_decim++; g_dc_decim_last_len = nin; }
    Decim d = { k, 0, 0, 0, (int32_t)(65536 / k) };

    uint32_t n = 0;
    if (type == AL_ADPCM_WAVE) {
        n = decode_vadpcm(rdram, rd32(rdram, wt + WT_BOOK), rom, len / 9, d);
    } else if (type == AL_RAW16_WAVE) {
        for (uint32_t off = 0; off < nin * 2 && d.n < MAX_PCM; off += SRC_CHUNK_FRAMES * 8) {
            uint32_t bytes = nin * 2 - off;
            if (bytes > SRC_CHUNK_FRAMES * 8) bytes = SRC_CHUNK_FRAMES * 8;
            dc_rom_read(rom + off, s_src, bytes);
            for (uint32_t i = 0; i + 1 < bytes; i += 2)
                decim_push(d, (int16_t)((s_src[i] << 8) | s_src[i + 1]));
        }
        n = d.n;
    }
    if (n == 0) { s_st_fail++; return nullptr; }

    s->key = wt; s->base = base; s->len = len; s->nsamp = n; s->loop = 0; s->rate_div = k;
    s->loop_start = 0; s->loop_end = n; s->users = 0;
    if (loop_addr) {
        uint32_t ls = rd32(rdram, loop_addr + 0) / k, le = rd32(rdram, loop_addr + 4) / k;
        uint32_t lc = rd32(rdram, loop_addr + 8);
        if (lc != 0 && le > ls && ls < n) {
            s->loop = 1;
            s->loop_start = ls;
            s->loop_end = (le < n) ? le : n;
        }
    }

    /* Sound RAM is 2 MiB and fragments: big samples go in as 8-bit PCM (half the size), and a
     * failed allocation first drops every sample not playing, then retries smaller. */
    uint32_t fmt = (n * 2u > 48u * 1024u) ? AICA_SM_8BIT : AICA_SM_16BIT;
    uint32_t bytes = 0, addr = 0;
    for (int attempt = 0; attempt < 3 && !addr; attempt++) {
        if (attempt == 1) {
            for (int i = 0; i < MAX_SAMPLES; i++) {
                Sample* o = &s_samples[i];
                if (o != s && o->aica && o->users == 0) { snd_mem_free(o->aica); o->aica = 0; }
            }
        }
        if (attempt == 2) fmt = AICA_SM_8BIT;
        bytes = (fmt == AICA_SM_8BIT) ? ((n + 31u) & ~31u) : ((n * 2u + 31u) & ~31u);
        addr = snd_mem_malloc(bytes);
    }
    if (!addr) { s_st_nomem++; s->key = 0; return nullptr; }
    if (fmt == AICA_SM_8BIT) {
        int8_t* b8 = reinterpret_cast<int8_t*>(s_pcm);   /* in place: byte i <= short i */
        for (uint32_t i = 0; i < n; i++) b8[i] = (int8_t)(s_pcm[i] >> 8);
        for (uint32_t i = n; i < bytes; i++) b8[i] = 0;
    } else {
        for (uint32_t i = n; i < bytes / 2; i++) s_pcm[i] = 0;
    }
    s->fmt = fmt;
    spu_memload(addr, s_pcm, bytes);
    s->aica = addr;
    s->last_use = ++s_use_clock;
    s_st_decodes++;
    s_st_decode_kb += bytes >> 10;
    return s;
}

/* ---------------------------------------------------------------- streamed long samples */

/* Samples longer than one AICA channel can address (the music in Road Rash 64 is one long
 * VADPCM sample per song, megabytes of ROM) used to be decoded whole and box-averaged down to
 * 65534 samples: seconds of decoding on the SH4 (the game froze for ~3 s at the start and end
 * of a race) and a heavy low-pass (only the bass of the music was left). They now play from a
 * small ring in sound RAM that is decoded ahead of the channel position every audio frame. */
constexpr int      MAX_STREAMS = 4;
constexpr uint32_t RING        = 32768;        /* samples (16-bit) per stream ring */
constexpr uint32_t SRC_FRAMES  = 64;           /* VADPCM frames read from ROM at a time */

struct Stream {
    int      used;
    uint32_t ring;                 /* sound RAM address of the ring, 0 = not allocated yet */
    Sample   smp;                  /* what the channel plays: the ring, looping */
    uint32_t type, rom, total;     /* source: wave type, ROM offset, length in samples */
    int      loop;
    uint32_t loop_start, loop_end;
    int16_t  loop_prev2, loop_prev1;
    int      npred;
    int16_t  book[16][16];
    uint32_t pos;                  /* next source sample */
    int32_t  prev2, prev1;
    int16_t  frame[16];
    uint32_t frame_no;             /* frame held in frame[], ~0 = none */
    uint8_t  src[SRC_FRAMES * 9 + 8];
    uint32_t src_first, src_count; /* frames held in src[] (VADPCM) */
    uint32_t write_pos;            /* ring index of the next sample to write */
    int      chn_hw;               /* AICA channel playing it, -1 before start */
};

Stream  s_streams[MAX_STREAMS];
int16_t s_stream_buf[2048] __attribute__((aligned(32)));
uint32_t s_st_streams = 0;

void stream_decode_frame(Stream& st, uint32_t fno) {
    if (st.type == AL_RAW16_WAVE) {
        uint8_t b[32];
        dc_rom_read(st.rom + fno * 32, b, 32);
        for (int i = 0; i < 16; i++) st.frame[i] = (int16_t)((b[i * 2] << 8) | b[i * 2 + 1]);
        st.frame_no = fno;
        return;
    }
    if (fno < st.src_first || fno >= st.src_first + st.src_count) {
        uint32_t nframes = st.total / 16;
        uint32_t n = nframes - fno;
        if (n > SRC_FRAMES) n = SRC_FRAMES;
        dc_rom_read(st.rom + fno * 9, st.src, n * 9);
        st.src_first = fno;
        st.src_count = n;
    }
    const uint8_t* fr = st.src + (fno - st.src_first) * 9;
    uint32_t lsh = fr[0] >> 4;
    if (lsh > 12) lsh = 12;
    int pred = fr[0] & 0xF;
    if (pred >= st.npred) pred = 0;
    const int16_t* b1 = &st.book[pred][0];
    const int16_t* b2 = &st.book[pred][8];
    for (int half = 0; half < 2; half++) {
        int32_t e[8];
        for (int k = 0; k < 4; k++) {
            uint8_t byte = fr[1 + half * 4 + k];
            e[k * 2 + 0] = (int32_t)((int8_t)byte >> 4) << lsh;
            e[k * 2 + 1] = (int32_t)((int8_t)(byte << 4) >> 4) << lsh;
        }
        for (int i = 0; i < 8; i++) {
            int32_t acc = b1[i] * st.prev2 + b2[i] * st.prev1 + (e[i] << 11);
            for (int j = 0; j < i; j++) acc += b2[i - 1 - j] * e[j];
            acc >>= 11;
            if (acc > 32767) acc = 32767; else if (acc < -32768) acc = -32768;
            st.frame[half * 8 + i] = (int16_t)acc;
        }
        st.prev2 = st.frame[half * 8 + 6];
        st.prev1 = st.frame[half * 8 + 7];
    }
    st.frame_no = fno;
}

/* Produce n samples of the source into out (loops, then silence after the end). */
void stream_produce(Stream& st, int16_t* out, uint32_t n) {
    const uint32_t end = st.loop ? st.loop_end : st.total;
    for (uint32_t i = 0; i < n; i++) {
        if (st.pos >= end) {
            if (!st.loop) { out[i] = 0; continue; }
            st.pos = st.loop_start;
            st.prev2 = st.loop_prev2;
            st.prev1 = st.loop_prev1;
            st.frame_no = ~0u;   /* the loop-start frame is decoded from the loop state */
        }
        uint32_t fno = st.pos >> 4;
        if (fno != st.frame_no) stream_decode_frame(st, fno);
        out[i] = st.frame[st.pos & 15];
        st.pos++;
    }
}

void stream_write(Stream& st, uint32_t n) {
    while (n) {
        uint32_t chunk = n;
        if (chunk > 2048) chunk = 2048;
        if (chunk > RING - st.write_pos) chunk = RING - st.write_pos;
        stream_produce(st, s_stream_buf, chunk);
        spu_memload(st.ring + st.write_pos * 2, s_stream_buf, chunk * 2);
        st.write_pos += chunk;
        if (st.write_pos >= RING) st.write_pos = 0;
        n -= chunk;
    }
}

uint32_t wave_samples(uint8_t* rdram, uint32_t wt) {
    uint32_t type = rd32(rdram, wt + WT_TYPE) >> 24, len = rd32(rdram, wt + WT_LEN);
    if (type == AL_ADPCM_WAVE) return (len / 9) * 16;
    if (type == AL_RAW16_WAVE) return len / 2;
    return 0;
}

/* Open a stream for a long sample and fill its ring; returns its index or -1. */
int stream_open(uint8_t* rdram, uint32_t wt) {
    int idx = -1;
    for (int i = 0; i < MAX_STREAMS; i++) if (!s_streams[i].used) { idx = i; break; }
    if (idx < 0) return -1;
    Stream& st = s_streams[idx];
    if (!st.ring) {
        st.ring = snd_mem_malloc(RING * 2);
        if (!st.ring) return -1;
    }
    st.type = rd32(rdram, wt + WT_TYPE) >> 24;
    st.rom = rd32(rdram, wt + WT_BASE) & 0x0FFFFFFFu;
    st.total = wave_samples(rdram, wt) & ~15u;
    st.npred = 0;
    if (st.type == AL_ADPCM_WAVE) {
        uint32_t book_addr = rd32(rdram, wt + WT_BOOK);
        int32_t order = (int32_t)rd32(rdram, book_addr);
        int32_t npred = (int32_t)rd32(rdram, book_addr + 4);
        if (order != 2 || npred <= 0 || npred > 16) { s_st_fail++; return -1; }
        st.npred = npred;
        for (int p = 0; p < npred; p++)
            for (int k = 0; k < 16; k++) st.book[p][k] = rd16(rdram, book_addr + 8 + (uint32_t)(p * 16 + k) * 2);
    }
    st.loop = 0;
    uint32_t loop_addr = rd32(rdram, wt + WT_LOOP);
    if (loop_addr) {
        uint32_t ls = rd32(rdram, loop_addr + 0), le = rd32(rdram, loop_addr + 4);
        uint32_t lc = rd32(rdram, loop_addr + 8);
        if (lc != 0 && le > ls && ls < st.total) {
            st.loop = 1;
            st.loop_start = ls;
            st.loop_end = (le < st.total) ? le : st.total;
            /* ALADPCMloop.state: the 16 decoded samples before the loop start */
            st.loop_prev2 = rd16(rdram, loop_addr + 12 + 14 * 2);
            st.loop_prev1 = rd16(rdram, loop_addr + 12 + 15 * 2);
        }
    }
    st.pos = 0;
    st.prev2 = st.prev1 = 0;
    st.frame_no = ~0u;
    st.src_first = st.src_count = 0;
    st.write_pos = 0;
    st.chn_hw = -1;
    st.smp = Sample{};
    st.smp.aica = st.ring;
    st.smp.nsamp = RING;
    st.smp.loop = 1;
    st.smp.loop_start = 0;
    st.smp.loop_end = RING;
    st.smp.rate_div = 1;
    st.smp.fmt = AICA_SM_16BIT;
    stream_write(st, RING);          /* full ring before the channel starts */
    st.used = 1;
    s_st_streams++;
    g_dc_stream_total++;
    g_dc_stream_last_len = st.total;
    printf("[DC Audio] stream %d: %s %lu samples, loop %d (%lu-%lu), rom %08lx, wt %08lx, at %lu ms\n", idx,
           st.type == AL_ADPCM_WAVE ? "adpcm" : "raw16", (unsigned long)st.total, st.loop,
           (unsigned long)st.loop_start, (unsigned long)st.loop_end, (unsigned long)st.rom, (unsigned long)wt,
           (unsigned long)timer_ms_gettime64());
    return idx;
}

void stream_close(int idx) {
    if (idx >= 0 && idx < MAX_STREAMS && s_streams[idx].used) {
        printf("[DC Audio] stream %d closed at %lu ms, pos %lu of %lu\n", idx, (unsigned long)timer_ms_gettime64(),
               (unsigned long)s_streams[idx].pos, (unsigned long)s_streams[idx].total);
        s_streams[idx].used = 0;
    }
}

/* Top the ring up to just behind the channel's play position. */
void stream_poll(Stream& st) {
    if (st.chn_hw < 0) return;
    uint32_t play = g2_read_32(SPU_RAM_UNCACHED_BASE + 0x020000u + (uint32_t)st.chn_hw * sizeof(aica_channel_t) +
                               offsetof(aica_channel_t, pos)) & 0xFFFFu;
    if (play >= RING) return;
    play &= ~15u;
    uint32_t free_n = (play + RING - st.write_pos) % RING;
    if (free_n > 16) stream_write(st, (free_n - 16) & ~15u);
}

/* ---------------------------------------------------------------- voices */

Voice* voice_find(uint32_t addr, int create) {
    Voice* free_v = nullptr;
    for (int i = 0; i < MAX_VOICES; i++) {
        if (s_voices[i].addr == addr) return &s_voices[i];
        if (!s_voices[i].addr && !free_v) free_v = &s_voices[i];
    }
    if (!create) return nullptr;
    if (!free_v) {
        /* Table full: reuse a slot whose voice is silent (the game keeps many ALVoices). */
        for (int i = 0; i < MAX_VOICES; i++) {
            Voice* v = &s_voices[i];
            if (!v->playing && !v->pending_start && v->chn < 0) { free_v = v; break; }
        }
        if (!free_v) { s_st_novoice++; return nullptr; }
    }
    memset(free_v, 0, sizeof(*free_v));
    free_v->addr = addr;
    free_v->chn = -1;
    free_v->stream = -1;
    free_v->pitch = 1.0f;
    free_v->pan = 64;
    return free_v;
}

int chan_alloc(void) {
    for (int i = 0; i < s_nchn; i++) if (!s_chn_used[i]) { s_chn_used[i] = 1; return i; }
    return -1;
}

void voice_stop(Voice* v) {
    if (v->chn >= 0) {
        if (v->playing) aica_chan_cmd(s_chn[v->chn], AICA_CH_CMD_STOP, v, 0, 0, 0);
        s_chn_used[v->chn] = 0;
        v->chn = -1;
    }
    if (v->smp) { if (v->smp->users > 0) v->smp->users--; v->smp = nullptr; }
    if (v->stream >= 0) { stream_close(v->stream); v->stream = -1; }
    v->playing = 0;
    v->pending_start = 0;
}

float voice_level(const Voice* v, uint64_t now_ms) {
    float vol = v->vol_to;
    if (v->ramp_ms && now_ms < v->ramp_t0_ms + v->ramp_ms) {
        float t = (float)(now_ms - v->ramp_t0_ms) / (float)v->ramp_ms;
        vol = v->vol_from + (v->vol_to - v->vol_from) * t;
    }
    /* fxmix sends part of the voice to the reverb (not emulated): keep the dry share and fold
     * some of the wet share back in so heavily-reverbed sounds don't vanish. */
    float fx = (float)v->fx * (1.0f / 127.0f);
    float dry = cosf(fx * 1.5707963f), wet = sinf(fx * 1.5707963f);
    return vol * (dry + 0.5f * wet);
}

void voice_set_vol(Voice* v, float target, uint32_t t_us) {
    uint64_t now = timer_ms_gettime64();
    float cur = v->vol_to;
    if (v->ramp_ms && now < v->ramp_t0_ms + v->ramp_ms) {
        float t = (float)(now - v->ramp_t0_ms) / (float)v->ramp_ms;
        cur = v->vol_from + (v->vol_to - v->vol_from) * t;
    }
    v->vol_from = cur;
    v->vol_to = target;
    v->ramp_t0_ms = now;
    v->ramp_ms = t_us / 1000u;
}

} // namespace

/* ---------------------------------------------------------------- hooks (alSyn* entry) */

extern "C" int g_dc_aica_audio;
int g_dc_aica_audio = 1;

extern "C" void dc_syn_start_voice(uint8_t* rdram, uint32_t voice, uint32_t wt) {
    if (!g_dc_aica_audio) return;
    Voice* v = voice_find(voice, 1);
    if (!v) return;
    voice_stop(v);
    v->wt = wt;
    v->pending_start = 1;
    v->stop_after = 0;
    s_st_starts++;
}

extern "C" void dc_syn_start_voice_params(uint8_t* rdram, uint32_t voice, uint32_t wt, uint32_t pitch_bits,
                                          int32_t vol, uint32_t pan, uint32_t fx, uint32_t t_us) {
    if (!g_dc_aica_audio) return;
    dc_syn_start_voice(rdram, voice, wt);
    Voice* v = voice_find(voice, 0);
    if (!v) return;
    v->pitch = bits_to_float(pitch_bits);
    v->vol_from = 0.0f;
    v->vol_to = (float)(vol < 0 ? 0 : vol) * (1.0f / 32767.0f);
    v->ramp_t0_ms = timer_ms_gettime64();
    v->ramp_ms = t_us / 1000u;
    v->pan = (int)(pan & 0x7F);
    v->fx = (int)(fx & 0x7F);
}

extern "C" void dc_syn_stop_voice(uint8_t* rdram, uint32_t voice) {
    (void)rdram;
    Voice* v = voice_find(voice, 0);
    if (!v) return;
    /* Started and stopped within one audio frame: the N64 still plays it for part of the
     * frame, so let it sound for one frame instead of dropping it. */
    if (v->pending_start) { v->stop_after = 1; return; }
    voice_stop(v);
}

extern "C" void dc_syn_free_voice(uint8_t* rdram, uint32_t voice) {
    (void)rdram;
    Voice* v = voice_find(voice, 0);
    if (v) { voice_stop(v); v->addr = 0; }
}

extern "C" void dc_syn_set_pitch(uint8_t* rdram, uint32_t voice, uint32_t pitch_bits) {
    (void)rdram;
    Voice* v = voice_find(voice, 1);
    if (v) v->pitch = bits_to_float(pitch_bits);
}

extern "C" void dc_syn_set_vol(uint8_t* rdram, uint32_t voice, int32_t vol, uint32_t t_us) {
    (void)rdram;
    Voice* v = voice_find(voice, 1);
    if (v) voice_set_vol(v, (float)(vol < 0 ? 0 : vol) * (1.0f / 32767.0f), t_us);
}

extern "C" void dc_syn_set_pan(uint8_t* rdram, uint32_t voice, uint32_t pan) {
    (void)rdram;
    Voice* v = voice_find(voice, 1);
    if (v) v->pan = (int)(pan & 0x7F);
}

extern "C" void dc_syn_set_fxmix(uint8_t* rdram, uint32_t voice, uint32_t fx) {
    (void)rdram;
    Voice* v = voice_find(voice, 1);
    if (v) v->fx = (int)(fx & 0x7F);
}

/* Once per audio task: start pending voices, push changed parameters, drop voices whose
 * libultra voice lost its physical voice (stolen or freed). */
extern "C" void dc_aica_synth_frame(uint8_t* rdram) {
    if (!g_dc_aica_audio) return;
    if (!s_ready) {
        for (int i = 0; i < MAX_CHANNELS; i++) {
            int c = snd_sfx_chn_alloc();
            if (c < 0) break;
            s_chn[s_nchn++] = c;
        }
        s_ready = 1;
        printf("[DC Audio] AICA synth: %d hardware channels\n", s_nchn);
    }
    uint64_t now = timer_ms_gettime64();
    for (int i = 0; i < MAX_VOICES; i++) {
        Voice* v = &s_voices[i];
        if (!v->addr) continue;
        if (v->stop_after == 2) { v->stop_after = 0; voice_stop(v); continue; }
        if ((v->playing || v->pending_start) && !v->stop_after && rd32(rdram, v->addr + VOICE_PVOICE) == 0) {
            s_st_stolen++;
            voice_stop(v);
            continue;
        }
        if (v->pending_start) {
            v->pending_start = 0;
            int c = chan_alloc();
            if (c < 0) { s_st_nochan++; continue; }
            Sample* s = nullptr;
            if (wave_samples(rdram, v->wt) > MAX_PCM) {
                int si = stream_open(rdram, v->wt);
                if (si >= 0) {
                    v->stream = si;
                    s_streams[si].chn_hw = s_chn[c];
                    s = &s_streams[si].smp;
                }
            } else {
                s = sample_get(rdram, v->wt);
            }
            if (!s) { s_chn_used[c] = 0; continue; }
            v->smp = s;
            s->users++;
            v->chn = c;
            v->sent_freq = v->sent_vol = v->sent_pan = 0xFFFFFFFFu;
            if (v->stop_after == 1) { v->stop_after = 2; s_st_short++; }
            if (s->loop) s_st_loops++;
        }
        if (v->chn < 0 || !v->smp) continue;
        if (v->stream >= 0 && v->playing) stream_poll(s_streams[v->stream]);

        float fr = v->pitch * OUTPUT_RATE / (float)v->smp->rate_div;
        if (fr < 100.0f) fr = 100.0f; else if (fr > 176400.0f) fr = 176400.0f;
        uint32_t freq = (uint32_t)fr;
        float lvl = voice_level(v, now) * MASTER * 255.0f;
        uint32_t vol = (lvl <= 0.0f) ? 0u : (lvl >= 255.0f ? 255u : (uint32_t)(lvl + 0.5f));
        uint32_t pan = (uint32_t)(v->pan * 2);
        if (pan > 255) pan = 255;

        if (!v->playing) {
            if (vol == 0 && v->vol_to <= 0.0f) s_st_silent++;
            aica_chan_cmd(s_chn[v->chn], AICA_CH_CMD_START, v, freq, vol, pan);
            v->playing = 1;
        } else {
            uint32_t upd = 0;
            if (freq != v->sent_freq) upd |= AICA_CH_UPDATE_SET_FREQ;
            if (vol != v->sent_vol)   upd |= AICA_CH_UPDATE_SET_VOL;
            if (pan != v->sent_pan)   upd |= AICA_CH_UPDATE_SET_PAN;
            if (upd) aica_chan_cmd(s_chn[v->chn], AICA_CH_CMD_UPDATE | upd, v, freq, vol, pan);
        }
        v->sent_freq = freq; v->sent_vol = vol; v->sent_pan = pan;
    }
}

extern "C" void dc_aica_synth_take_stats2(uint32_t out[4]) {
    out[0] = s_st_stolen; out[1] = s_st_silent; out[2] = s_st_short; out[3] = s_st_loops;
    s_st_stolen = s_st_silent = s_st_short = s_st_loops = 0;
}

extern "C" void dc_aica_synth_take_stats(uint32_t out[9]) {
    int act = 0;
    for (int i = 0; i < MAX_VOICES; i++) if (s_voices[i].playing) act++;
    out[0] = (uint32_t)act; out[1] = s_st_starts; out[2] = s_st_decodes; out[3] = s_st_decode_kb;
    out[4] = s_st_nochan; out[5] = s_st_nomem; out[6] = s_st_fail; out[7] = s_st_novoice; out[8] = s_st_decim + s_st_streams * 1000u;
    s_st_starts = s_st_decodes = s_st_decode_kb = s_st_nochan = s_st_nomem = 0;
    s_st_fail = s_st_novoice = s_st_decim = s_st_streams = 0;
}
