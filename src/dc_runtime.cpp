#include <kos.h>
#include <malloc.h>
#include <dc/fs_vmu.h>
#include <unistd.h>
#include <dc/maple.h>
#include <dc/maple/controller.h>
#include <dc/maple/purupuru.h>
#include <dc/maple/vmu.h>
#include <dc/vmu_pkg.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <cassert>

#include "recomp.h"
#include "ultramodern/ultra64.h"
#include "librecomp/sections.h"
#include "dc_gfx.h"

/* DC_NO_PERF: build without any profiling timers (they compile to 0). */
#ifdef DC_NO_PERF
#undef timer_us_gettime64
#define timer_us_gettime64() 0ULL
#endif

#include "../RecompiledFuncs/recomp_overlays.inl"

extern "C" void dc_rsp_audio_init(void);
extern "C" bool dc_rsp_audio_need_more(void);
extern "C" void dc_rsp_run_audio_task(uint8_t* rdram, const OSTask* task);
extern "C" void dc_rsp_audio_take_stats(uint32_t out[7]);
extern "C" void dc_aica_synth_frame(uint8_t* rdram);
extern "C" void dc_aica_synth_take_stats(uint32_t out[9]);
extern "C" void dc_aica_synth_take_stats2(uint32_t out[4]);
extern "C" int g_dc_aica_audio;
void dc_drain_external_messages(uint8_t* rdram);

uint32_t g_dc_cop1_rounding_mode = 0;

/* Level-of-detail bias for models (cars, scenery objects): the camera distance the game compares
 * against each detail level is multiplied by this, so > 1 switches to the lighter levels sooner.
 * 1.0 = original N64 behaviour. Hooked in func_800CD8E4 (cspeed_dc.toml). */
/* DC_LITE builds trade detail for speed: lighter model LODs sooner and a shorter terrain
 * draw distance (fraction of the track's own distance, func_800CDE40). */
#ifdef DC_LITE
extern "C" { float g_dc_lod_bias = 2.0f; float g_dc_draw_dist = 0.85f; }
#else
extern "C" { float g_dc_lod_bias = 1.5f; float g_dc_draw_dist = 1.0f; }
#endif

/* Time the CPU spends blocked waiting for an event (no N64 thread runnable). */
static uint64_t s_perf_block_us = 0;

#ifndef DC_NO_PERF
/* Sampling profiler: TMU1 interrupts ~997 times a second and the interrupted PC is counted
 * in 16-byte buckets. Every 10 s the hottest buckets are printed; map them to code with
 * sh-elf-addr2line -f -e calspeed.elf <addr>. */
#define PROF_SLOTS 4096u
static uint32_t s_prof_key[PROF_SLOTS];
static uint32_t s_prof_cnt[PROF_SLOTS];
static volatile uint32_t s_prof_total = 0, s_prof_lost = 0;
static void prof_irq(irq_t src, irq_context_t* context, void* data) {
    (void)src; (void)data;
    timer_clear(TMU1);
    uint32_t key = (context->pc >> 4) | 1u;
    uint32_t h = (key * 2654435761u) >> 20;
    for (uint32_t i = 0; i < 16; i++) {
        uint32_t j = (h + i) & (PROF_SLOTS - 1u);
        if (s_prof_key[j] == key) { s_prof_cnt[j]++; s_prof_total++; return; }
        if (s_prof_key[j] == 0) { s_prof_key[j] = key; s_prof_cnt[j] = 1; s_prof_total++; return; }
    }
    s_prof_lost++;
}
static void prof_init(void) {
    irq_set_handler(EXC_TMU1_TUNI1, prof_irq, nullptr);
    timer_prime(TMU1, 997, 1);
    timer_start(TMU1);
}
static void prof_dump(void) {
    uint32_t total = s_prof_total;
    if (total == 0) return;
    printf("[PROF] %lu samples (lost %lu), top 16-byte buckets (addr:count):\n",
           (unsigned long)total, (unsigned long)s_prof_lost);
    uint8_t taken[PROF_SLOTS / 8];
    memset(taken, 0, sizeof(taken));
    char line[200];
    int len = 0;
    for (int rank = 0; rank < 80; rank++) {
        uint32_t best = 0, bj = 0;
        for (uint32_t j = 0; j < PROF_SLOTS; j++) {
            if (!(taken[j >> 3] & (1u << (j & 7))) && s_prof_cnt[j] > best) { best = s_prof_cnt[j]; bj = j; }
        }
        if (!best) break;
        taken[bj >> 3] |= (uint8_t)(1u << (bj & 7));
        len += snprintf(line + len, sizeof(line) - (size_t)len, " %08lx:%lu",
                        (unsigned long)((s_prof_key[bj] & ~1u) << 4), (unsigned long)best);
        if ((rank & 7) == 7) { printf("[PROF]%s\n", line); len = 0; }
    }
    if (len) printf("[PROF]%s\n", line);
    memset(s_prof_key, 0, sizeof(s_prof_key));
    memset(s_prof_cnt, 0, sizeof(s_prof_cnt));
    s_prof_total = 0;
    s_prof_lost = 0;
}
#endif
static inline void timed_ext_wait(semaphore_t* sem) {
    uint64_t t0 = timer_us_gettime64();
    sem_wait(sem);
    s_perf_block_us += timer_us_gettime64() - t0;
}

static int32_t s_section_addrs[16] = { 0 };
extern "C" { static maple_device_t* dc_rumble_dev(int ch); }
extern "C" void dc_gfx_take_vb_stats(uint32_t out[4]);
extern "C" uint32_t g_dc_vb_dma_timeouts, g_dc_vb_dma_fallbacks, g_dc_tex_fences;
extern "C" { static int dc_gfx_busy_now(void); }
extern "C" { extern uint32_t g_dc_stream_total, g_dc_stream_last_len, g_dc_decim_last_len; }
extern "C" {
int32_t* section_addresses = s_section_addrs;
}

static uint8_t ALIGNED(32) s_rdram[DC_RDRAM_SIZE];

/* ============================================================================
 * 1. O(1) Function Lookup Table
 * ============================================================================ */
namespace {

constexpr uint32_t FUNC_HASH_SIZE = 4096;
constexpr uint32_t FUNC_HASH_MASK = FUNC_HASH_SIZE - 1;

struct FuncSlot {
    int32_t vram;
    recomp_func_t* func;
};

FuncSlot s_func_table[FUNC_HASH_SIZE];

void stub_missing_func(uint8_t*, recomp_context*) {}

inline uint32_t hash_vram(uint32_t vram) {
    uint32_t x = vram >> 2;
    x ^= x >> 12;
    x *= 0x9E3779B1u;
    return x & FUNC_HASH_MASK;
}

void register_func_addr(int32_t vram, recomp_func_t* fn) {
    uint32_t idx = hash_vram((uint32_t)vram);
    for (uint32_t i = 0; i < FUNC_HASH_SIZE; i++) {
        FuncSlot& s = s_func_table[(idx + i) & FUNC_HASH_MASK];
        if (s.vram == 0 || s.vram == vram) {
            s.vram = vram;
            s.func = fn;
            return;
        }
    }
}

void register_all_sections(void) {
    memset(s_func_table, 0, sizeof(s_func_table));
    for (size_t s = 0; s < ARRLEN(section_table); s++) {
        const SectionTableEntry& sec = section_table[s];
        if (sec.index < 16) s_section_addrs[sec.index] = (int32_t)sec.ram_addr;
        for (size_t f = 0; f < sec.num_funcs; f++) {
            register_func_addr((int32_t)(sec.ram_addr + sec.funcs[f].offset), sec.funcs[f].func);
        }
    }
}

} // namespace

extern "C" recomp_func_t* get_function(int32_t vram) {
    uint32_t idx = hash_vram((uint32_t)vram);
    for (uint32_t i = 0; i < 64; i++) {
        const FuncSlot& s = s_func_table[(idx + i) & FUNC_HASH_MASK];
        if (s.vram == vram) return s.func;
        if (s.vram == 0) break;
    }
    return stub_missing_func;
}

extern "C" void cop0_status_write(recomp_context* ctx, gpr value) {
    uint32_t new_sr = (uint32_t)value;
    ctx->status_reg = new_sr;
    if (new_sr & 0x04000000u) {
        ctx->f_odd = &ctx->f1.u32l;
        ctx->mips3_float_mode = 1;
    } else {
        ctx->f_odd = &ctx->f0.u32h;
        ctx->mips3_float_mode = 0;
    }
}

extern "C" gpr cop0_status_read(recomp_context* ctx) { return (gpr)(int32_t)ctx->status_reg; }
extern "C" void switch_error(const char*, uint32_t, uint32_t) {}
extern "C" void do_break(uint32_t) {}
extern "C" void recomp_syscall_handler(uint8_t*, recomp_context*, int32_t) {}

/* ============================================================================
 * 2. 5 MiB In-RAM Word-Swapped ROM LRU Page Cache (Eliminates GD-ROM Seeks!)
 * ============================================================================ */
namespace {

constexpr uint32_t N64_ROM_BASE    = 0x10000000u;
constexpr uint32_t ROM_PAGE_SHIFT  = 15;             /* 32 KiB per page */
constexpr uint32_t ROM_PAGE_SIZE   = 1u << ROM_PAGE_SHIFT;
constexpr uint32_t ROM_PAGE_MASK   = ROM_PAGE_SIZE - 1u;
constexpr uint32_t ROM_MAX_PAGES       = 1024;       /* 1024 * 32 KiB = 32 MiB (Road Rash 64 is a 32 MiB ROM) */
constexpr uint32_t ROM_CACHE_MAX_SLOTS = 160;        /* Up to 5.0 MiB RAM cache */

/* Native KOS descriptor, not stdio: newlib's fread goes through its small, unaligned
 * buffer, which makes fs_iso9660 fetch the page sector by sector (~260 ms per 32 KiB page).
 * fs_read into a 32-byte aligned buffer takes the DMA stream path instead. */
file_t s_rom_fd = -1;
bool s_rom_open = false;
uint32_t s_rom_size = 0;

/* Direct O(1) lookup: page_idx [0..511] -> cache slot [0..s_rom_cache_slots-1] or -1 */
int16_t  s_page_to_slot[ROM_MAX_PAGES];
int16_t  s_slot_to_page[ROM_CACHE_MAX_SLOTS];
uint32_t s_slot_lru_tick[ROM_CACHE_MAX_SLOTS];
uint32_t s_rom_cache_slots = 0;
kthread_t* g_rr64_last_thd = nullptr;
uint32_t s_lru_clock = 1;
uint8_t* s_rom_cache_mem = nullptr;

bool open_rom_file(void) {
    for (int i = 0; i < (int)ROM_MAX_PAGES; i++) s_page_to_slot[i] = -1;
    for (int i = 0; i < (int)ROM_CACHE_MAX_SLOTS; i++) {
        s_slot_to_page[i] = -1;
        s_slot_lru_tick[i] = 0;
    }

    /* Dynamically size cache while preserving >= 1.75 MiB free heap for KOS threads/FS */
    for (uint32_t slots = ROM_CACHE_MAX_SLOTS; slots >= 32; slots -= 8) {
        /* Take the cache first, then check that 2.5 MiB is still free for threads, VMU and FS
         * (with 8 MiB RDRAM the heap is only ~4.5 MiB). */
        uint8_t* mem = static_cast<uint8_t*>(memalign(32, slots * ROM_PAGE_SIZE));
        if (!mem) continue;
        struct mallinfo gmi = mallinfo();
        uint32_t room = (0x8d000000u - 65536u) - (uint32_t)(uintptr_t)sbrk(0) + (uint32_t)gmi.fordblks;
        if (room < 2560u * 1024u) { free(mem); continue; }
        if (mem) {
            s_rom_cache_mem = mem;
            s_rom_cache_slots = slots;
            printf("[RR64 DC] Allocated %lu KiB in-RAM ROM LRU cache (%lu x 32 KiB pages)\n",
                   (unsigned long)(slots * 32), (unsigned long)slots);
            {
                struct mallinfo mi = mallinfo();
                printf("[RR64 DC] heap after cache: arena %lu KiB, free %lu KiB\n",
                       (unsigned long)(mi.arena >> 10), (unsigned long)(mi.fordblks >> 10));
            }
            break;
        }
    }
    if (!s_rom_cache_mem) return false;

    const char* candidates[] = {
        "/cd/roadrash64.z64",
        "/cd/ROADRASH64.Z64",
        "/sd/roadrash64.z64",
        "/pc/roadrash64.z64",
    };
    for (const char* path : candidates) {
        file_t fd = fs_open(path, O_RDONLY);
        if (fd >= 0) {
            size_t sz = fs_total(fd);
            if (sz > 0x100000 && sz != (size_t)-1) {
                s_rom_fd = fd;
                s_rom_open = true;
                s_rom_size = (uint32_t)sz;
                return true;
            }
            fs_close(fd);
        }
    }
    return false;
}

uint32_t g_rom_miss_count = 0, g_rom_miss_us = 0;

/* Returns pointer to 32 KiB word-swapped page (matching RDRAM ^3 byte order!) */
const uint8_t* get_rom_page(uint32_t page_idx) {
    if (page_idx >= ROM_MAX_PAGES) return nullptr;
    int16_t slot = s_page_to_slot[page_idx];
    if (__builtin_expect(slot >= 0, 1)) {
        s_slot_lru_tick[slot] = ++s_lru_clock;
        return s_rom_cache_mem + ((uint32_t)slot << ROM_PAGE_SHIFT);
    }

    /* Evict oldest LRU slot */
    uint64_t miss_t0 = timer_us_gettime64();
    uint32_t best_slot = 0;
    uint32_t best_tick = 0xFFFFFFFFu;
    for (uint32_t i = 0; i < s_rom_cache_slots; i++) {
        if (s_slot_to_page[i] < 0) { best_slot = i; break; }
        if (s_slot_lru_tick[i] < best_tick) {
            best_tick = s_slot_lru_tick[i];
            best_slot = i;
        }
    }

    if (s_slot_to_page[best_slot] >= 0) {
        s_page_to_slot[s_slot_to_page[best_slot]] = -1;
    }

    uint8_t* dst = s_rom_cache_mem + (best_slot << ROM_PAGE_SHIFT);
    uint32_t file_off = page_idx << ROM_PAGE_SHIFT;
    size_t got = 0;
    if (fs_seek(s_rom_fd, (off_t)file_off, SEEK_SET) >= 0) {
        while (got < ROM_PAGE_SIZE) {
            ssize_t r = fs_read(s_rom_fd, dst + got, ROM_PAGE_SIZE - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
    }
    if (got < ROM_PAGE_SIZE) {
        memset(dst + got, 0, ROM_PAGE_SIZE - got);
    }

    /* Byte-swap 32-bit words once on load so RDRAM copies are pure memcpy! */
    uint32_t* w32 = reinterpret_cast<uint32_t*>(dst);
    for (uint32_t w = 0; w < (ROM_PAGE_SIZE >> 2); w++) {
        w32[w] = __builtin_bswap32(w32[w]);
    }

    s_slot_to_page[best_slot] = (int16_t)page_idx;
    s_page_to_slot[page_idx] = (int16_t)best_slot;
    s_slot_lru_tick[best_slot] = ++s_lru_clock;
    g_rom_miss_count++;
    g_rom_miss_us += (uint32_t)(timer_us_gettime64() - miss_t0);
    return dst;
}

} // namespace

/* Copy ROM bytes in natural order (pages are stored 32-bit word swapped). */
extern "C" void dc_rom_read(uint32_t rom_off, uint8_t* dst, uint32_t n) {
    while (n > 0) {
        const uint8_t* page = get_rom_page(rom_off >> ROM_PAGE_SHIFT);
        uint32_t off = rom_off & ROM_PAGE_MASK;
        uint32_t chunk = ROM_PAGE_SIZE - off;
        if (chunk > n) chunk = n;
        if (!page) { memset(dst, 0, chunk); }
        else { for (uint32_t i = 0; i < chunk; i++) dst[i] = page[(off + i) ^ 3u]; }
        dst += chunk; rom_off += chunk; n -= chunk;
    }
}

/* Native replacement for the game's ROM decompressor (func_80002DD8(rom, dst) -> size).
 * Format (from the MIPS code): a flags byte read LSB first; flag 1 = literal byte; flag 0 =
 * 2-byte pair: high nibble of the first byte and the second byte form a 12-bit absolute
 * window position, the low nibble + 2 is the length; position 0 with length 0 ends the
 * stream. The window position starts at 1 and the match is copied from the output itself
 * (distance = pos - offset, +4096 if <= 0). The original streams the input through two 4 KiB
 * PI DMA buffers; reading the ROM cache directly needs none of that (no DMA is issued, so the
 * game's message queue stays balanced). */
/* Native memcpy for the game's byte-at-a-time libc memcpy (memcpy_recomp): RDRAM keeps the N64's
 * 32-bit words in host order, so 4-byte aligned spans copy as plain words; only unaligned
 * bytes need the ^3 byte swizzle. Returns dst like memcpy. */
extern "C" void dc_native_memcpy(uint8_t* rdram, recomp_context* ctx) {
    uint32_t d = (uint32_t)ctx->r4 & DC_RDRAM_MASK;
    uint32_t s = (uint32_t)ctx->r5 & DC_RDRAM_MASK;
    uint32_t n = (uint32_t)ctx->r6;
    ctx->r2 = ctx->r4;
    if (n == 0 || d + n > DC_RDRAM_SIZE || s + n > DC_RDRAM_SIZE) {
        for (uint32_t i = 0; i < n; i++)
            rdram[((d + i) ^ 3u) & DC_RDRAM_MASK] = rdram[((s + i) ^ 3u) & DC_RDRAM_MASK];
        return;
    }
    if ((d & 3u) == (s & 3u)) {
        while ((d & 3u) && n) { rdram[d ^ 3u] = rdram[s ^ 3u]; d++; s++; n--; }
        uint32_t words = n & ~3u;
        if (words) { memmove(rdram + d, rdram + s, words); d += words; s += words; n -= words; }
    }
    while (n) { rdram[d ^ 3u] = rdram[s ^ 3u]; d++; s++; n--; }
}

extern "C" void dc_native_decompress(uint8_t* rdram, recomp_context* ctx) {
    uint32_t rom = (uint32_t)ctx->r4 & 0x0FFFFFFFu;
    const uint32_t d0 = (uint32_t)ctx->r5 & DC_RDRAM_MASK;
    uint32_t d = d0;
    const uint8_t* page = nullptr;
    uint32_t page_idx = 0xFFFFFFFFu;
#define DC_IN_BYTE(out) do { \
        uint32_t _pi = rom >> ROM_PAGE_SHIFT; \
        if (_pi != page_idx) { page = get_rom_page(_pi); page_idx = _pi; } \
        (out) = page ? page[(rom & ROM_PAGE_MASK) ^ 3u] : 0; \
        rom++; \
    } while (0)
    uint32_t pos = 1, flags = 0, bits = 0;
    for (;;) {
        if (bits == 0) { DC_IN_BYTE(flags); bits = 8; }
        bits--;
        if (flags & 1u) {
            uint8_t b;
            DC_IN_BYTE(b);
            rdram[(d ^ 3u) & DC_RDRAM_MASK] = b;
            d++;
            pos = (pos + 1u) & 0xFFFu;
        } else {
            uint8_t b0, b1;
            DC_IN_BYTE(b0);
            DC_IN_BYTE(b1);
            uint32_t len = b0 & 0xFu;
            uint32_t off = (((uint32_t)(b0 & 0xF0u) << 4) + b1) & 0xFFFu;
            if (off == 0 && len == 0) break;
            int32_t dist = (int32_t)pos - (int32_t)off;
            if (dist <= 0) dist += 0x1000;
            uint32_t src = d - (uint32_t)dist;
            for (uint32_t k = 0; k < len + 2u; k++) {
                rdram[(d ^ 3u) & DC_RDRAM_MASK] = rdram[(src ^ 3u) & DC_RDRAM_MASK];
                d++; src++;
            }
            pos = (pos + len + 2u) & 0xFFFu;
        }
        flags >>= 1;
        if (d - d0 >= DC_RDRAM_SIZE) break; /* corrupt stream guard */
    }
#undef DC_IN_BYTE
    ctx->r2 = (gpr)(d - d0);
}

namespace {

void do_rom_read(uint8_t* rdram, uint32_t dram_addr, uint32_t rom_offset, uint32_t num_bytes) {
    if (!s_rom_open || num_bytes == 0 || rom_offset >= s_rom_size) return;
    if (rom_offset + num_bytes > s_rom_size) num_bytes = s_rom_size - rom_offset;

    uint32_t cur_rom  = rom_offset;
    uint32_t cur_dram = dram_addr & DC_RDRAM_MASK;
    uint32_t rem      = num_bytes;

    while (rem > 0) {
        uint32_t page_idx = cur_rom >> ROM_PAGE_SHIFT;
        uint32_t page_off = cur_rom & ROM_PAGE_MASK;
        uint32_t chunk    = ROM_PAGE_SIZE - page_off;
        if (chunk > rem) chunk = rem;
        if (cur_dram + chunk > DC_RDRAM_SIZE) chunk = DC_RDRAM_SIZE - cur_dram;

        const uint8_t* page = get_rom_page(page_idx);
        if (!page) break;

        if (__builtin_expect(((cur_dram & 3u) == 0) && ((page_off & 3u) == 0) && ((chunk & 3u) == 0), 1)) {
            /* Both page and rdram use identical 32-bit word-swapped (^3) layout! */
            memcpy(rdram + cur_dram, page + page_off, chunk);
        } else {
            for (uint32_t b = 0; b < chunk; b++) {
                rdram[(cur_dram + b) ^ 3u] = page[(page_off + b) ^ 3u];
            }
        }

        cur_rom  += chunk;
        cur_dram = (cur_dram + chunk) & DC_RDRAM_MASK;
        rem      -= chunk;
    }
}

void do_rom_pio(uint8_t* rdram, uint32_t dram_addr, uint32_t rom_offset) {
    if (!s_rom_open || rom_offset + 4 > s_rom_size) {
        MEM_W(0, dram_addr) = 0;
        return;
    }
    const uint8_t* page = get_rom_page(rom_offset >> ROM_PAGE_SHIFT);
    uint32_t page_off = rom_offset & ROM_PAGE_MASK;
    if (page && ((page_off & 3u) == 0)) {
        MEM_W(0, dram_addr) = *reinterpret_cast<const int32_t*>(page + page_off);
    } else {
        for (uint32_t b = 0; b < 4; b++) {
            const uint8_t* p = get_rom_page((rom_offset + b) >> ROM_PAGE_SHIFT);
            MEM_BU(b, dram_addr) = p ? p[((rom_offset + b) & ROM_PAGE_MASK) ^ 3u] : 0;
        }
    }
}

} // namespace

/* ============================================================================
 * 3. Lock-Free Cooperative N64 Thread Scheduler (Zero Timer-Sleep Stalls!)
 * ============================================================================ */
struct UltraThreadContext {
    kthread_t* host_thread;
    semaphore_t initialized;
    semaphore_t running;
    PTR(OSThread) self_ptr;
    PTR(thread_func_t) entrypoint;
    PTR(void) arg;
    uint8_t* rdram;
};

namespace {

constexpr PTR(PTR(OSThread)) RUNNING_QUEUE_SENTINEL = -1;
PTR(OSThread) s_running_queue_head = NULLPTR;

/* Since cooperative scheduling runs strictly one N64 thread at a time, track active thread in O(1) */
volatile PTR(OSThread) s_active_n64_thread = NULLPTR;
kthread_t* volatile    s_active_n64_kthd   = nullptr;

}  // namespace
extern "C" kthread_t* dc_dbg_active_kthd(void) { return s_active_n64_kthd; }
extern "C" void dc_crash_frame_tick(void);
extern "C" void dc_crash_install(void);
extern "C" uint32_t dc_fpu_exception_count(void);
namespace {

inline bool is_current_game_thread(void) {
    return thd_get_current() == s_active_n64_kthd;
}

PTR(OSThread)* queue_to_ptr(uint8_t* rdram, PTR(PTR(OSThread)) q) {
    return (q == RUNNING_QUEUE_SENTINEL) ? &s_running_queue_head : TO_PTR(PTR(OSThread), q);
}

void thread_queue_insert(uint8_t* rdram, PTR(PTR(OSThread)) q, PTR(OSThread) toadd_) {
    PTR(OSThread)* cur = queue_to_ptr(rdram, q);
    OSThread* toadd = TO_PTR(OSThread, toadd_);
    while (*cur != NULLPTR && TO_PTR(OSThread, *cur)->priority > toadd->priority) {
        cur = &TO_PTR(OSThread, *cur)->next;
    }
    toadd->next = *cur;
    toadd->queue = q;
    *cur = toadd_;
}

PTR(OSThread) thread_queue_pop(uint8_t* rdram, PTR(PTR(OSThread)) q) {
    PTR(OSThread)* head = queue_to_ptr(rdram, q);
    PTR(OSThread) ret = *head;
    if (ret != NULLPTR) {
        *head = TO_PTR(OSThread, ret)->next;
        TO_PTR(OSThread, ret)->queue = NULLPTR;
        TO_PTR(OSThread, ret)->next = NULLPTR;
    }
    return ret;
}

bool thread_queue_remove(uint8_t* rdram, PTR(PTR(OSThread)) q, PTR(OSThread) t_) {
    if (q == NULLPTR) return false;
    PTR(OSThread)* link = queue_to_ptr(rdram, q);
    while (*link != NULLPTR) {
        if (*link == t_) {
            OSThread* t = TO_PTR(OSThread, t_);
            *link = t->next;
            t->next = NULLPTR;
            t->queue = NULLPTR;
            return true;
        }
        link = &TO_PTR(OSThread, *link)->next;
    }
    return false;
}

inline bool thread_queue_empty(uint8_t* rdram, PTR(PTR(OSThread)) q) {
    return *queue_to_ptr(rdram, q) == NULLPTR;
}

inline PTR(OSThread) thread_queue_peek(uint8_t* rdram, PTR(PTR(OSThread)) q) {
    return *queue_to_ptr(rdram, q);
}

struct QueuedMessage {
    PTR(OSMesgQueue) mq;
    OSMesg mesg;
    uint8_t jam;
    uint8_t requeue;
};

constexpr uint32_t EXT_MSG_CAP = 256;
QueuedMessage s_ext_ring[EXT_MSG_CAP];
volatile uint32_t s_ext_head = 0;
volatile uint32_t s_ext_tail = 0;
semaphore_t s_ext_sem;

void enqueue_external_message(PTR(OSMesgQueue) mq, OSMesg msg, bool jam, bool requeue) {
    if (mq == NULLPTR) return;
    int old_irq = irq_disable();
    uint32_t next_head = (s_ext_head + 1u) & (EXT_MSG_CAP - 1u);
    if (next_head != s_ext_tail) {
        s_ext_ring[s_ext_head] = { mq, msg, (uint8_t)(jam ? 1 : 0), (uint8_t)(requeue ? 1 : 0) };
        s_ext_head = next_head;
        sem_signal(&s_ext_sem);
    }
    irq_restore(old_irq);
}

inline bool pop_external_message(QueuedMessage* out) {
    if (s_ext_tail == s_ext_head) return false;
    int old_irq = irq_disable();
    if (s_ext_tail == s_ext_head) {
        irq_restore(old_irq);
        return false;
    }
    *out = s_ext_ring[s_ext_tail];
    s_ext_tail = (s_ext_tail + 1u) & (EXT_MSG_CAP - 1u);
    irq_restore(old_irq);
    return true;
}

inline void schedule_running_thread(uint8_t* rdram, PTR(OSThread) t_) {
    thread_queue_insert(rdram, RUNNING_QUEUE_SENTINEL, t_);
    TO_PTR(OSThread, t_)->state = OS_QUEUED;
}

inline void handoff_to_thread(PTR(OSThread) next_ptr, OSThread* next_t, UltraThreadContext* cur_ctx) {
    s_active_n64_thread = next_ptr;
    s_active_n64_kthd   = next_t->context->host_thread;
    next_t->state = OS_RUNNING;
    sem_signal(&next_t->context->running);
    sem_wait(&cur_ctx->running);
}

void run_next_thread_and_wait(uint8_t* rdram) {
    PTR(OSThread) self_ptr = s_active_n64_thread;
    UltraThreadContext* cur_ctx = TO_PTR(OSThread, self_ptr)->context;

    while (thread_queue_empty(rdram, RUNNING_QUEUE_SENTINEL)) {
        dc_drain_external_messages(rdram);
        if (!thread_queue_empty(rdram, RUNNING_QUEUE_SENTINEL)) break;
        timed_ext_wait(&s_ext_sem);
        dc_drain_external_messages(rdram);
    }

    PTR(OSThread) next_ptr = thread_queue_pop(rdram, RUNNING_QUEUE_SENTINEL);
    handoff_to_thread(next_ptr, TO_PTR(OSThread, next_ptr), cur_ctx);
}

void check_running_queue(uint8_t* rdram, bool allow_equal_pri = false) {
    PTR(OSThread) self_ptr = s_active_n64_thread;
    if (self_ptr == NULLPTR || !is_current_game_thread()) return;

    if (!thread_queue_empty(rdram, RUNNING_QUEUE_SENTINEL)) {
        PTR(OSThread) next_ptr = thread_queue_peek(rdram, RUNNING_QUEUE_SENTINEL);
        OSThread* next_t = TO_PTR(OSThread, next_ptr);
        OSThread* self_t = TO_PTR(OSThread, self_ptr);
        bool should_switch = allow_equal_pri ? (next_t->priority >= self_t->priority)
                                             : (next_t->priority >  self_t->priority);
        if (should_switch) {
            thread_queue_pop(rdram, RUNNING_QUEUE_SENTINEL);
            thread_queue_insert(rdram, RUNNING_QUEUE_SENTINEL, self_ptr);
            self_t->state = OS_QUEUED;
            handoff_to_thread(next_ptr, next_t, self_t->context);
        }
    }
}

bool do_send_mesg(uint8_t* rdram, PTR(OSMesgQueue) mq_, OSMesg msg, bool jam, bool block) {
    OSMesgQueue* mq = TO_PTR(OSMesgQueue, mq_);
    if (!block) {
        if (mq->validCount >= mq->msgCount) return false;
    } else {
        while (mq->validCount >= mq->msgCount) {
            thread_queue_insert(rdram, GET_MEMBER(OSMesgQueue, mq_, blocked_on_send), s_active_n64_thread);
            run_next_thread_and_wait(rdram);
        }
    }

    if (mq->msgCount > 0) {
        if (jam) {
            mq->first = (mq->first + mq->msgCount - 1) % mq->msgCount;
            TO_PTR(OSMesg, mq->msg)[mq->first] = msg;
            mq->validCount++;
        } else {
            s32 last = (mq->first + mq->validCount) % mq->msgCount;
            TO_PTR(OSMesg, mq->msg)[last] = msg;
            mq->validCount++;
        }
    }

    PTR(PTR(OSThread)) blocked_q = GET_MEMBER(OSMesgQueue, mq_, blocked_on_recv);
    if (!thread_queue_empty(rdram, blocked_q)) {
        schedule_running_thread(rdram, thread_queue_pop(rdram, blocked_q));
    }
    return true;
}

bool do_recv_mesg(uint8_t* rdram, PTR(OSMesgQueue) mq_, PTR(OSMesg) msg_out, bool block) {
    OSMesgQueue* mq = TO_PTR(OSMesgQueue, mq_);
    if (!block) {
        if (mq->validCount <= 0) return false;
    } else {
        while (mq->validCount <= 0) {
            thread_queue_insert(rdram, GET_MEMBER(OSMesgQueue, mq_, blocked_on_recv), s_active_n64_thread);
            run_next_thread_and_wait(rdram);
        }
    }

    if (msg_out != NULLPTR) {
        *TO_PTR(OSMesg, msg_out) = TO_PTR(OSMesg, mq->msg)[mq->first];
    }
    mq->first = (mq->first + 1) % mq->msgCount;
    mq->validCount--;

    PTR(PTR(OSThread)) blocked_q = GET_MEMBER(OSMesgQueue, mq_, blocked_on_send);
    if (!thread_queue_empty(rdram, blocked_q)) {
        schedule_running_thread(rdram, thread_queue_pop(rdram, blocked_q));
    }
    return true;
}

void* n64_host_thread_entry(void* param) {
    UltraThreadContext* tctx = static_cast<UltraThreadContext*>(param);
    uint8_t* rdram = tctx->rdram;

    sem_signal(&tctx->initialized);
    sem_wait(&tctx->running);

    OSThread* self = TO_PTR(OSThread, tctx->self_ptr);
    if (self->context == tctx) {
        recomp_context ctx{};
        ctx.r29 = (gpr)self->sp;
        ctx.r4  = (gpr)tctx->arg;
        ctx.mips3_float_mode = 0;
        ctx.f_odd = &ctx.f0.u32h;

        recomp_func_t* fn = get_function(tctx->entrypoint);
        fn(rdram, &ctx);
    }

    if (self->context == tctx) {
        self->context = nullptr;
        if (!thread_queue_empty(rdram, RUNNING_QUEUE_SENTINEL)) {
            PTR(OSThread) next_ptr = thread_queue_pop(rdram, RUNNING_QUEUE_SENTINEL);
            OSThread* next_t = TO_PTR(OSThread, next_ptr);
            s_active_n64_thread = next_ptr;
            s_active_n64_kthd   = next_t->context->host_thread;
            sem_signal(&next_t->context->running);
        }
    }
    return nullptr;
}

} // namespace

/* ============================================================================
 * 4. Events, VI VBlank Interrupts, and Ordered External Message Drain
 * ============================================================================ */
namespace {

struct EventSlot {
    PTR(OSMesgQueue) mq;
    OSMesg msg;
};

EventSlot s_ev_sp = { NULLPTR, 0 };
EventSlot s_ev_dp = { NULLPTR, 0 };
EventSlot s_ev_ai = { NULLPTR, 0 };
EventSlot s_ev_si = { NULLPTR, 0 };
EventSlot s_ev_vi = { NULLPTR, 0 };
uint32_t  s_vi_retrace_period = 1;
uint32_t  s_vi_retrace_rem = 1;
volatile uint32_t s_pending_vi_retraces = 0;
volatile uint32_t s_dbg_retrace_irq = 0;
PTR(void) s_vi_cur_fb = (int32_t)0x80300000;
PTR(void) s_vi_nxt_fb = (int32_t)0x80300000;
volatile bool s_game_started = false;
uint64_t s_boot_ns = 0;

void dc_vblank_irq(uint32_t code, void* data) {
    (void)code; (void)data;
    if (!s_game_started) return;

    if (s_vi_retrace_rem > 0) s_vi_retrace_rem--;
    if (s_vi_retrace_rem == 0) {
        s_vi_retrace_rem = (s_vi_retrace_period > 0) ? s_vi_retrace_period : 1;
        s_vi_cur_fb = s_vi_nxt_fb;
        if (s_ev_vi.mq != NULLPTR) {
            uint32_t p = s_pending_vi_retraces;
            if (p < 6u) s_pending_vi_retraces = p + 1u;
            s_dbg_retrace_irq++;
            sem_signal(&s_ext_sem);
        }
    }
    if (s_ev_ai.mq != NULLPTR && dc_rsp_audio_need_more()) {
        enqueue_external_message(s_ev_ai.mq, s_ev_ai.msg, false, false);
    }
}

} // namespace

void dc_drain_external_messages(uint8_t* rdram) {
    /* 1. Drain SP/DP/PI/SI/AI completion messages FIRST so finished tasks complete before new retraces */
    if (s_ext_tail != s_ext_head) {
        QueuedMessage requeue_list[64];
        int rq_cnt = 0;
        QueuedMessage qm;
        while (pop_external_message(&qm)) {
            if (!do_send_mesg(rdram, qm.mq, qm.mesg, qm.jam != 0, false) && qm.requeue) {
                if (rq_cnt < 64) requeue_list[rq_cnt++] = qm;
            }
        }
        for (int i = 0; i < rq_cnt; i++) {
            enqueue_external_message(requeue_list[i].mq, requeue_list[i].mesg,
                                     requeue_list[i].jam != 0, true);
        }
    }

    /* 2. Deliver pending VI retraces without ever dropping VBlank ticks on temporary queue pressure */
    while (s_pending_vi_retraces > 0 && s_ev_vi.mq != NULLPTR) {
        if (do_send_mesg(rdram, s_ev_vi.mq, s_ev_vi.msg, false, false)) {
            int old_irq = irq_disable();
            uint32_t p = s_pending_vi_retraces;
            if (p > 0) s_pending_vi_retraces = p - 1u;
            irq_restore(old_irq);
        } else {
            break;
        }
    }
}

extern "C" void pause_self(uint8_t* rdram) {
    while (true) {
        dc_drain_external_messages(rdram);
        check_running_queue(rdram, true);
        if (s_ext_tail == s_ext_head && s_pending_vi_retraces == 0 &&
            thread_queue_empty(rdram, RUNNING_QUEUE_SENTINEL)) {
            timed_ext_wait(&s_ext_sem);
        }
    }
}

/* Boot breadcrumb (rr64_dc.toml hooks in game_thread_entry): the next call about to run. */
#ifdef DC_NO_PERF
#define RR64_VERBOSE 0
#else
#define RR64_VERBOSE 0
#endif
volatile uint32_t s_rr64_stage = 0;
static uint32_t s_rr64_stage_prints = 0;
extern "C" void rr64_stage(uint32_t next_call) {
    if (RR64_VERBOSE && next_call != s_rr64_stage && s_rr64_stage_prints < 40) {
        s_rr64_stage_prints++;
        printf("[RR64 BOOT] calling %08lx at %lu ms\n", (unsigned long)next_call,
               (unsigned long)timer_ms_gettime64());
    }
    s_rr64_stage = next_call;
}

/* Game heap (pool table at 0x800BBD00; block = {u32 size; u16 align; u8 used; u8 pad}, next =
 * block + 8 + size + pad, size 0 ends the list). Trace allocations and report the pool when a
 * request cannot fit: the game's allocator then loops forever. */
static uint32_t s_alloc_calls = 0;
static bool     s_alloc_oom_reported = false;
extern "C" void rr64_alloc_trace(uint8_t* rdram, uint32_t pool, uint32_t size, uint32_t ra) {
    s_alloc_calls++;
    uint32_t need = (size + 7u) & ~7u;
    if (RR64_VERBOSE && s_alloc_calls <= 40) {
        printf("[RR64 ALLOC] #%lu pool %lu size %lx from %08lx\n", (unsigned long)s_alloc_calls,
               (unsigned long)pool, (unsigned long)size, (unsigned long)ra);
    }
    if (pool >= 16 || s_alloc_oom_reported) return;
    uint32_t blk = (uint32_t)MEM_W(0, 0x800BBD00u + pool * 4u);
    uint32_t largest = 0, free_total = 0, used_total = 0, nblk = 0;
    bool fits = false;
    for (uint32_t i = 0; i < 20000 && blk; i++) {
        uint32_t bsz = (uint32_t)MEM_W(0, blk);
        uint8_t used = MEM_BU(6, blk), pad = MEM_BU(7, blk);
        nblk++;
        if (bsz == 0) break;
        if (used) used_total += bsz; else { free_total += bsz; if (bsz > largest) largest = bsz; if (bsz >= need) fits = true; }
        blk = blk + 8u + bsz + pad;
    }
    if (fits) return;
    s_alloc_oom_reported = true;
    printf("[RR64 OOM] pool %lu request %lx (call #%lu from %08lx): blocks %lu used %lx free %lx largest free %lx end %08lx\n",
           (unsigned long)pool, (unsigned long)size, (unsigned long)s_alloc_calls, (unsigned long)ra,
           (unsigned long)nblk, (unsigned long)used_total, (unsigned long)free_total, (unsigned long)largest,
           (unsigned long)blk);
    blk = (uint32_t)MEM_W(0, 0x800BBD00u + pool * 4u);
    for (uint32_t i = 0; i < 80 && blk; i++) {
        uint32_t bsz = (uint32_t)MEM_W(0, blk);
        printf("[RR64 OOM]   %08lx size %lx used %u pad %u tag %04x\n", (unsigned long)blk, (unsigned long)bsz,
               MEM_BU(6, blk), MEM_BU(7, blk), (unsigned)MEM_HU(4, blk));
        if (bsz == 0) break;
        blk = blk + 8u + bsz + MEM_BU(7, blk);
    }
}

static uint64_t s_probe_last_ms = 0;
static uint32_t s_probe_frames = 0;
extern "C" void rr64_frame_probe(uint8_t* rdram) {
#ifndef RR64_PROBE
    (void)rdram; return;
#endif
    s_probe_frames++;
    uint64_t now = timer_ms_gettime64();
    if (now - s_probe_last_ms < 1000) return;
    s_probe_last_ms = now;
    uint32_t d = (uint32_t)MEM_W(0, 0x8009CBA8u);
    float df; memcpy(&df, &d, 4);
    printf("[RR64 LOOP] frames %lu mode %ld pending %ld pause %u delta %d.%03d t2198 %08lx t219c %08lx t21a4 %08lx\n",
           (unsigned long)s_probe_frames, (long)MEM_W(0, 0x800A1810u), (long)MEM_W(0, 0x800A1814u),
           (unsigned)MEM_HU(0, 0x800A2192u), (int)df, (int)((df - (int)df) * 1000.0f),
           (unsigned long)MEM_W(0, 0x800A2198u), (unsigned long)MEM_W(0, 0x800A219Cu), (unsigned long)MEM_W(0, 0x800A21A4u));
    s_probe_frames = 0;
    /* Terrain cell residency (grid of map_width^2 16-byte cells, state byte at +0xC, 5 = ready). */
    uint32_t grid = (uint32_t)MEM_W(0, 0x800DDEA4u), w = (uint32_t)MEM_W(0, 0x800DEA8Cu);
    uint32_t hist[8] = {0};
    if ((grid & 0xFF000000u) == 0x80000000u && w > 0 && w <= 128) {
        for (uint32_t i = 0; i < w * w; i++) hist[MEM_BU(0xC, grid + i * 16u) & 7u]++;
    }
    uint32_t bike = (uint32_t)MEM_W(0, 0x800D8570u + 0xE0u);
    printf("[RR64 LOOP]   racers %ld buttons %04x grid %08lx w %lu cells s0 %lu s1 %lu s2 %lu s3 %lu s4 %lu s5 %lu s6 %lu s7 %lu | bike0 %08lx lockout %u\n",
           (long)MEM_W(0, 0x8009EF5Cu), (unsigned)MEM_HU(0, 0x8009CD90u), (unsigned long)grid, (unsigned long)w,
           (unsigned long)hist[0], (unsigned long)hist[1], (unsigned long)hist[2], (unsigned long)hist[3],
           (unsigned long)hist[4], (unsigned long)hist[5], (unsigned long)hist[6], (unsigned long)hist[7],
           (unsigned long)bike, ((bike & 0xFF000000u) == 0x80000000u) ? (unsigned)MEM_HU(0x7F6, bike) : 0xFFFFu);
    if ((bike & 0xFF000000u) == 0x80000000u) {
        float px, py, pz; uint32_t u;
        u = (uint32_t)MEM_W(0x404, bike); memcpy(&px, &u, 4);
        u = (uint32_t)MEM_W(0x408, bike); memcpy(&py, &u, 4);
        u = (uint32_t)MEM_W(0x40C, bike); memcpy(&pz, &u, 4);
        printf("[RR64 LOOP]   bike0 pos %d %d %d | +858 %08lx | cba4 %08lx | 9cc50 %08lx | 1830 %08lx\n",
               (int)px, (int)py, (int)pz, (unsigned long)MEM_W(0x858, bike), (unsigned long)MEM_W(0, 0x8009CBA4u),
               (unsigned long)MEM_W(0, 0x8009CC50u), (unsigned long)MEM_W(0, 0x800A1830u));
        uint32_t rider = (uint32_t)MEM_W(0x800, bike);
        printf("[RR64 LOOP]   bike0 rider_att %u rider %08lx", (unsigned)MEM_HU(0x7F8, bike), (unsigned long)rider);
        if ((rider & 0xFF000000u) == 0x80000000u)
            printf(" bike_att %u ejected %u", (unsigned)MEM_HU(0x57C, rider), (unsigned)MEM_HU(0x57E, rider));
        printf(" |");
        for (uint32_t sl = 1; sl < 10; sl++) {
            uint32_t b2 = (uint32_t)MEM_W(0xE0, 0x800D8570u + sl * 0x118u);
            if ((b2 & 0xFF000000u) != 0x80000000u) { printf(" -"); continue; }
            float x; uint32_t u2 = (uint32_t)MEM_W(0x404, b2); memcpy(&x, &u2, 4);
            printf(" %d", (int)x);
        }
        printf("\n");
    }
}

extern "C" void yield_self(uint8_t* rdram) {
    dc_drain_external_messages(rdram);
    if (!thread_queue_empty(rdram, RUNNING_QUEUE_SENTINEL)) {
        check_running_queue(rdram, true);
        return;
    }
    timed_ext_wait(&s_ext_sem);
    dc_drain_external_messages(rdram);
    check_running_queue(rdram, true);
}

/* ============================================================================
 * 5. Dreamcast Maple Controller, PuruPuru Rumble, and VMU Controller Pak
 * ============================================================================ */
namespace {

#include "dc_vmu_icon.h"
constexpr size_t PAK_SIZE = 0x8000;
constexpr size_t PAK_BLOCK = 32;
constexpr uint16_t PAK_BLOCKS = PAK_SIZE / PAK_BLOCK;
constexpr int32_t PFS_ERR_NOPACK = 1;

struct DcPak {
    uint8_t data[PAK_SIZE];
    bool loaded = false;
    volatile bool dirty = false;
    uint64_t last_write_ms = 0;
};

DcPak s_paks[4];
mutex_t s_pak_mutex = MUTEX_INITIALIZER;

uint16_t pak_be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
void pak_put_be16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

void format_fresh_pak(DcPak& pak, int channel) {
    memset(pak.data, 0, PAK_SIZE);
    uint8_t id[32]{};
    memset(id + 0x00, 0xFF, 4);
    uint32_t rnd = 0xCA159EEDu ^ ((uint32_t)channel * 0x9E3779B9u);
    id[0x04] = (uint8_t)(rnd >> 24);
    id[0x05] = (uint8_t)(rnd >> 16);
    id[0x06] = (uint8_t)(rnd >> 8);
    id[0x07] = (uint8_t)(rnd);
    memset(id + 0x10, 0xFF, 8);
    pak_put_be16(id + 0x18, 0x0001);
    id[0x1A] = 1;
    id[0x1B] = 0;
    uint16_t sum = 0;
    for (int i = 0; i < 0x1C; i += 2) sum += pak_be16(id + i);
    pak_put_be16(id + 0x1C, sum);
    pak_put_be16(id + 0x1E, (uint16_t)(0xFFF2u - sum));
    const size_t id_offs[4] = { 0x20, 0x60, 0x80, 0xC0 };
    for (size_t off : id_offs) memcpy(&pak.data[off], id, 32);

    const size_t tbl_offs[2] = { 0x100, 0x200 };
    for (size_t tbl : tbl_offs) {
        uint8_t csum = 0;
        for (int page = 5; page < 128; page++) {
            pak_put_be16(&pak.data[tbl + page * 2], 0x0003);
            csum += 0x03;
        }
        pak.data[tbl + 1] = csum;
    }
}

/* Compact VMU save ("DCP2"): magic, a 128-bit page bitmap, then every 256-byte Controller Pak
 * page that is not all zero (loading zero-fills the rest). A pak with one game note takes a few
 * VMU blocks instead of the 65 of the whole 32 KiB image. If packing does not save space the bare
 * 32 KiB image is written (the older format, which still loads). One shared buffer, no copies:
 * the runtime is short of RAM (Road Rash 64). */
constexpr size_t PAK_PAGE = 256;
constexpr size_t PAK_PAGES = PAK_SIZE / PAK_PAGE;
constexpr size_t PAK_PACK_HDR = 4 + PAK_PAGES / 8;
uint8_t s_pak_io_buf[PAK_SIZE];
mutex_t s_pak_io_mutex = MUTEX_INITIALIZER;

/* Returns the packed size, or 0 when the packed form would not be smaller than the image. */
size_t pak_pack(const uint8_t* img, uint8_t* out) {
    out[0] = 'D'; out[1] = 'C'; out[2] = 'P'; out[3] = '2';
    uint8_t* bm = out + 4;
    memset(bm, 0, PAK_PAGES / 8);
    size_t n = PAK_PACK_HDR;
    for (size_t pg = 0; pg < PAK_PAGES; pg++) {
        const uint8_t* p = img + pg * PAK_PAGE;
        size_t i = 0;
        while (i < PAK_PAGE && p[i] == 0) i++;
        if (i == PAK_PAGE) continue;
        if (n + PAK_PAGE >= PAK_SIZE) return 0;
        bm[pg >> 3] |= (uint8_t)(1u << (pg & 7));
        memcpy(out + n, p, PAK_PAGE);
        n += PAK_PAGE;
    }
    return n;
}

bool pak_unpack(const uint8_t* in, size_t len, uint8_t* img) {
    if (len < PAK_PACK_HDR || in[0] != 'D' || in[1] != 'C' || in[2] != 'P' || in[3] != '2') return false;
    memset(img, 0, PAK_SIZE);
    const uint8_t* bm = in + 4;
    size_t n = PAK_PACK_HDR;
    for (size_t pg = 0; pg < PAK_PAGES; pg++) {
        if (!(bm[pg >> 3] & (1u << (pg & 7)))) continue;
        if (n + PAK_PAGE > len) return false;
        memcpy(img + pg * PAK_PAGE, in + n, PAK_PAGE);
        n += PAK_PAGE;
    }
    return true;
}

void vmu_pak_path(int ch, char* out, size_t cap) { snprintf(out, cap, "/vmu/%c1/RR64PAK", 'a' + (ch & 3)); }
void ram_pak_path(int ch, char* out, size_t cap) { snprintf(out, cap, "/ram/rr64_pak%d.mpk", ch + 1); }

void load_pak_if_needed(int ch) {
    DcPak& pak = s_paks[ch];
    if (pak.loaded) return;
    pak.loaded = true;

    /* KOS's VMU filesystem strips the VMU file header on open, so the file reads back as the
     * bare 32 KiB Controller Pak image (padded to whole 512-byte blocks). */
    char vpath[32];
    vmu_pak_path(ch, vpath, sizeof(vpath));
    file_t vf = fs_open(vpath, O_RDONLY);
    if (vf != FILEHND_INVALID) {
        mutex_lock(&s_pak_io_mutex);
        ssize_t got = fs_read(vf, s_pak_io_buf, PAK_SIZE);
        fs_close(vf);
        bool ok = got > 0 && pak_unpack(s_pak_io_buf, (size_t)got, pak.data);
        if (!ok && got >= (ssize_t)PAK_SIZE) { memcpy(pak.data, s_pak_io_buf, PAK_SIZE); ok = true; }  /* bare 32 KiB image */
        mutex_unlock(&s_pak_io_mutex);
        if (ok) {
            printf("[RR64 DC] Controller Pak %d loaded from %s\n", ch + 1, vpath);
            return;
        }
        printf("[RR64 DC] Controller Pak %d: %s too short (%d bytes), starting a new one\n", ch + 1, vpath, (int)got);
    }

    char rpath[40];
    ram_pak_path(ch, rpath, sizeof(rpath));
    FILE* fp = fopen(rpath, "rb");
    if (fp) {
        if (fread(pak.data, 1, PAK_SIZE, fp) == PAK_SIZE) { fclose(fp); return; }
        fclose(fp);
    }
    format_fresh_pak(pak, ch);
}

void save_pak_to_storage(int ch, const uint8_t* snapshot) {
    vmu_pkg_t pkg{};
    strcpy(pkg.desc_short, "Road Rash 64");
    strcpy(pkg.desc_long, "Road Rash 64 Controller Pak");
    strcpy(pkg.app_id, "ROADRASH64_DC");
    pkg.icon_cnt = 1;
    pkg.icon_anim_speed = 0;
    pkg.eyecatch_type = VMUPKG_EC_NONE;
    memcpy(pkg.icon_pal, k_vmu_icon_pal, sizeof(pkg.icon_pal));
    pkg.icon_data = (uint8_t*)k_vmu_icon_data;
    mutex_lock(&s_pak_io_mutex);
    size_t packed = pak_pack(snapshot, s_pak_io_buf);
    const uint8_t* body = s_pak_io_buf;
    if (packed == 0) { packed = PAK_SIZE; body = snapshot; }
    pkg.data_len = (int)packed;
    pkg.data = body;

    /* Give the file a proper VMU header through the filesystem, which builds it (and its
     * CRC) on close; writing a prebuilt package made KOS store it as headerless data. */
    bool saved_vmu = false;
    char vpath[32];
    vmu_pak_path(ch, vpath, sizeof(vpath));
    file_t vf = fs_open(vpath, O_WRONLY | O_TRUNC);
    if (vf != FILEHND_INVALID) {
        if (fs_vmu_set_header(vf, &pkg) == 0 &&
            fs_write(vf, body, packed) == (ssize_t)packed) saved_vmu = true;
        if (fs_close(vf) != 0) saved_vmu = false;
    }
    mutex_unlock(&s_pak_io_mutex);
    printf("[RR64 DC] Controller Pak %d %s %s (%u bytes)\n", ch + 1, saved_vmu ? "saved to" : "FAILED to save to", vpath, (unsigned)packed);

    if (!saved_vmu) {
        char rpath[40];
        ram_pak_path(ch, rpath, sizeof(rpath));
        FILE* fp = fopen(rpath, "wb");
        if (fp) {
            (void)fwrite(snapshot, 1, PAK_SIZE, fp);
            fclose(fp);
        }
    }
}

/* Title screen on every VMU LCD (the screens stay blank otherwise). Redrawn every 2 s, which
 * also covers a VMU plugged in later; one 192-byte maple write per VMU. */
#include "dc_vmu_art.h"
static void draw_vmu_screens(void) {
    maple_device_t* dev;
    for (int i = 0; (dev = maple_enum_type(i, MAPLE_FUNC_LCD)) != nullptr; i++)
        vmu_draw_lcd(dev, k_vmu_lcd);   /* raw frame: DreamColor Plus keys its colour image on these bytes */
}

void* pak_flush_worker(void* arg) {
    (void)arg;
    static uint8_t snapshot[PAK_SIZE];
    uint32_t tick = 0;
    while (true) {
        thd_sleep(250);
        if ((tick++ & 7u) == 0) draw_vmu_screens();
        uint64_t now = timer_ms_gettime64();
        for (int ch = 0; ch < 4; ch++) {
            bool do_write = false;
            mutex_lock(&s_pak_mutex);
            if (s_paks[ch].dirty && (now - s_paks[ch].last_write_ms >= 500)) {
                s_paks[ch].dirty = false;
                memcpy(snapshot, s_paks[ch].data, PAK_SIZE);
                do_write = true;
            }
            mutex_unlock(&s_pak_mutex);
            if (do_write) save_pak_to_storage(ch, snapshot);
        }
    }
    return nullptr;
}

/* Restart the console as its power switch would. arch_exit() is no use here: it shuts KOS down
 * and destroys every thread, including the one that called it, which ended in a crash screen. */
[[noreturn]] void hard_reset(void) {
    printf("[RR64 DC] reset from the controller\n");
    /* Never cut a VMU write: let a pending save start, then wait for the one in progress. */
    for (int i = 0; i < 60; i++) {
        bool dirty = false;
        mutex_lock(&s_pak_mutex);
        for (int ch = 0; ch < 4; ch++) dirty |= s_paks[ch].dirty;
        mutex_unlock(&s_pak_mutex);
        if (!dirty) break;
        thd_sleep(50);
    }
    for (int i = 0; i < 100 && mutex_trylock(&s_pak_io_mutex) != 0; i++) thd_sleep(50);

    irq_disable();
    spu_disable();
    *(volatile uint32_t*)0xA05F6890u = 0x7611u;   /* SB_SFRES: system reset */
    for (volatile int i = 0; i < 2000000; i++) {}
    reinterpret_cast<void (*)(void)>(0xA0000000u)();   /* not reset yet: enter the BIOS directly */
    for (;;) {}
}

inline bool dc_controller_present(int ch) {
    return (ch >= 0 && ch < 4) && (maple_enum_type(ch, MAPLE_FUNC_CONTROLLER) != nullptr);
}

} // namespace

/* ============================================================================
 * 6. All External *_recomp & cspeed_* Implementations
 * ============================================================================ */
extern "C" {

void osInitialize_recomp(uint8_t*, recomp_context*) {}
void osCreatePiManager_recomp(uint8_t*, recomp_context*) {}
void osCreateViManager_recomp(uint8_t*, recomp_context*) {}
void osInvalDCache_recomp(uint8_t*, recomp_context*) {}
void osInvalICache_recomp(uint8_t*, recomp_context*) {}
void osWritebackDCache_recomp(uint8_t*, recomp_context*) {}
void osWritebackDCacheAll_recomp(uint8_t*, recomp_context*) {}
void osSetIntMask_recomp(uint8_t*, recomp_context*) {}
void __osDisableInt_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = 0; }
void __osRestoreInt_recomp(uint8_t*, recomp_context*) {}
void osSpTaskLoad_recomp(uint8_t*, recomp_context*) {}
void osDpSetNextBuffer_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = 0; }
void osViBlack_recomp(uint8_t*, recomp_context*) {}
void osViSetSpecialFeatures_recomp(uint8_t*, recomp_context*) {}
void __osSetFpcCsr_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = 0; }
void osAiGetStatus_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = 0; }
void __osSpSetPc_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = 0; }
void osEPiRawStartDma_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = 0; }

void osCartRomInit_recomp(uint8_t* rdram, recomp_context* ctx) {
    constexpr uint32_t cart_hnd = 0x80000380u;
    MEM_BU(0x7, cart_hnd) = 0;
    MEM_BU(0xA, cart_hnd) = 0;
    MEM_W(0xC, cart_hnd)  = (int32_t)0xB0000000u;
    ctx->r2 = (gpr)(int32_t)cart_hnd;
}

void __ull_to_d_recomp(uint8_t*, recomp_context* ctx) {
    uint64_t a = ((uint64_t)(uint32_t)ctx->r4 << 32) | (uint64_t)(uint32_t)ctx->r5;
    ctx->f0.d = (double)a;
}

void __ull_to_f_recomp(uint8_t*, recomp_context* ctx) {
    uint64_t a = ((uint64_t)(uint32_t)ctx->r4 << 32) | (uint64_t)(uint32_t)ctx->r5;
    ctx->f0.fl = (float)a;
}

void osVirtualToPhysical_recomp(uint8_t*, recomp_context* ctx) {
    uint32_t addr = (uint32_t)ctx->r4;
    ctx->r2 = (addr >= 0x80000000u && addr < 0xC0000000u)
        ? (gpr)(int32_t)(addr & 0x1FFFFFFFu) : (gpr)(int32_t)addr;
}

void __ull_div_recomp(uint8_t*, recomp_context* ctx) {
    uint64_t a = ((uint64_t)(uint32_t)ctx->r4 << 32) | (uint64_t)(uint32_t)ctx->r5;
    uint64_t b = ((uint64_t)(uint32_t)ctx->r6 << 32) | (uint64_t)(uint32_t)ctx->r7;
    uint64_t ret = (b != 0) ? (a / b) : 0ULL;
    ctx->r2 = (gpr)(int32_t)(ret >> 32);
    ctx->r3 = (gpr)(int32_t)(ret >> 0);
}

void osGetCount_recomp(uint8_t*, recomp_context* ctx) {
    uint64_t ns = timer_ns_gettime64() - s_boot_ns;
    uint64_t ticks = (ns * 46875ULL) / 1000000ULL;
    ctx->r2 = (gpr)(int32_t)(uint32_t)ticks;
}

void osGetTime_recomp(uint8_t*, recomp_context* ctx) {
    uint64_t ns = timer_ns_gettime64() - s_boot_ns;
    uint64_t ticks = (ns * 46875ULL) / 1000000ULL;
    ctx->r2 = (gpr)(int32_t)(ticks >> 32);
    ctx->r3 = (gpr)(int32_t)(ticks >> 0);
}

/* Stall report: when no graphics task has run for 3 s, print every N64 thread (id, priority,
 * state, queue it waits on, and where its last blocking osRecvMesg came from). Costs nothing
 * while frames are being produced. */
constexpr int DBG_MAX_THREADS = 32;
static PTR(OSThread) s_dbg_threads[DBG_MAX_THREADS];
static uint32_t s_dbg_wait_mq[DBG_MAX_THREADS];
static uint32_t s_dbg_wait_ra[DBG_MAX_THREADS];
static uint32_t s_dbg_entry[DBG_MAX_THREADS];
static int s_dbg_thread_n = 0;
static volatile uint64_t s_dbg_last_gfx_ms = 0;
static volatile uint32_t s_dbg_gfx_tasks = 0, s_dbg_aud_tasks = 0, s_dbg_pi_dma = 0;

static int dbg_thread_index(PTR(OSThread) t) {
    for (int i = 0; i < s_dbg_thread_n; i++) if (s_dbg_threads[i] == t) return i;
    return -1;
}

static void* dbg_stall_watchdog(void* arg) {
    uint8_t* rdram = static_cast<uint8_t*>(arg);
    int reports = 0;
    for (;;) {
        thd_sleep(3000);
        uint64_t now = timer_ms_gettime64();
        if (now - s_dbg_last_gfx_ms < 3000 || reports >= 3) continue;
        reports++;
        printf("[RR64 STALL] last boot stage: calling %08lx\n", (unsigned long)s_rr64_stage);
        {
            struct mallinfo mi = mallinfo();
            printf("[RR64 STALL] heap arena %lu KiB free %lu KiB | rom cache %lu slots | last thd_create %p\n",
                   (unsigned long)(mi.arena >> 10), (unsigned long)(mi.fordblks >> 10),
                   (unsigned long)s_rom_cache_slots, (void*)g_rr64_last_thd);
        }
        printf("[RR64 STALL] no frame for %lu ms | gfx tasks %lu audio tasks %lu pi dma %lu retraces %lu | active thread %08lx\n",
               (unsigned long)(now - s_dbg_last_gfx_ms), (unsigned long)s_dbg_gfx_tasks,
               (unsigned long)s_dbg_aud_tasks, (unsigned long)s_dbg_pi_dma, (unsigned long)s_dbg_retrace_irq,
               (unsigned long)(uint32_t)s_active_n64_thread);
        printf("[RR64 STALL] renderer busy %d | list dma ready %d timeouts %lu fallbacks %lu\n",
               dc_gfx_busy_now(), (int)pvr_dma_ready(), (unsigned long)g_dc_vb_dma_timeouts,
               (unsigned long)g_dc_vb_dma_fallbacks);
        for (int i = 0; i < s_dbg_thread_n; i++) {
            PTR(OSThread) t_ = s_dbg_threads[i];
            OSThread* t = TO_PTR(OSThread, t_);
            printf("[RR64 STALL]   thread %08lx id %ld pri %ld state %d queue %08lx entry %08lx | last block mq %08lx from %08lx\n",
                   (unsigned long)(uint32_t)t_, (long)t->id, (long)t->priority, (int)t->state,
                   (unsigned long)(uint32_t)t->queue, (unsigned long)s_dbg_entry[i],
                   (unsigned long)s_dbg_wait_mq[i], (unsigned long)s_dbg_wait_ra[i]);
        }
        /* Where the active N64 thread's host thread is: sampled pc/pr plus a stack dump, to be
         * matched against the ELF symbols (sh-elf-addr2line). */
        kthread_t* k = s_active_n64_kthd;
        if (k) {
            for (int smp = 0; smp < 8; smp++) {
                printf("[RR64 STALL]   host thread state %d pc %08lx pr %08lx\n", (int)k->state,
                       (unsigned long)k->context.pc, (unsigned long)k->context.pr);
                thd_sleep(2);
            }
            const uint32_t* sp = reinterpret_cast<const uint32_t*>(k->context.r[15]);
            if (((uintptr_t)sp & 3u) == 0 && (uintptr_t)sp >= 0x8c010000u && (uintptr_t)sp < 0x8d000000u - 256u) {
                for (int w = 0; w < 64; w += 8) {
                    printf("[RR64 STALL]   stack+%02x %08lx %08lx %08lx %08lx %08lx %08lx %08lx %08lx\n", w * 4,
                           (unsigned long)sp[w], (unsigned long)sp[w + 1], (unsigned long)sp[w + 2], (unsigned long)sp[w + 3],
                           (unsigned long)sp[w + 4], (unsigned long)sp[w + 5], (unsigned long)sp[w + 6], (unsigned long)sp[w + 7]);
                }
            }
        }
    }
    return nullptr;
}

void osCreateThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSThread) t_ = (int32_t)ctx->r4;
    OSId id = (OSId)ctx->r5;
    PTR(thread_func_t) entry = (int32_t)ctx->r6;
    PTR(void) arg = (int32_t)ctx->r7;
    PTR(void) sp = (int32_t)MEM_W(0x10, ctx->r29);
    OSPri pri = (OSPri)MEM_W(0x14, ctx->r29);

    OSThread* t = TO_PTR(OSThread, t_);
    if (dbg_thread_index(t_) < 0 && s_dbg_thread_n < DBG_MAX_THREADS) {
        s_dbg_entry[s_dbg_thread_n] = (uint32_t)entry;
        s_dbg_threads[s_dbg_thread_n++] = t_;
    }
    t->next = NULLPTR;
    t->queue = NULLPTR;
    t->priority = pri;
    t->id = id;
    t->state = OS_STOPPED;
    t->sp = sp - 0x10;

    UltraThreadContext* uctx = new UltraThreadContext{};
    sem_init(&uctx->initialized, 0);
    sem_init(&uctx->running, 0);
    uctx->self_ptr = t_;
    uctx->entrypoint = entry;
    uctx->arg = arg;
    uctx->rdram = rdram;
    t->context = uctx;

    kthread_attr_t attr{};
    attr.create_detached = 0;
    attr.stack_size = 65536;
    attr.prio = PRIO_DEFAULT;
    attr.label = "N64_THD";
    uctx->host_thread = thd_create_ex(&attr, n64_host_thread_entry, uctx);
    g_rr64_last_thd = uctx->host_thread;
    if (!uctx->host_thread) printf("[RR64] thd_create_ex FAILED for N64 thread %08lx\n", (unsigned long)t_);

    sem_wait(&uctx->initialized);
}

void osStartThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSThread) t_ = (int32_t)ctx->r4;
    OSThread* t = TO_PTR(OSThread, t_);

    if (is_current_game_thread() && s_active_n64_thread != NULLPTR) {
        schedule_running_thread(rdram, t_);
        check_running_queue(rdram);
    } else {
        s_active_n64_thread = t_;
        s_active_n64_kthd   = t->context->host_thread;
        t->state = OS_RUNNING;
        sem_signal(&t->context->running);
    }
}

void osStopThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSThread) t_ = (int32_t)ctx->r4;
    PTR(OSThread) self_ptr = s_active_n64_thread;
    if (t_ == NULLPTR) t_ = self_ptr;

    OSThread* t = TO_PTR(OSThread, t_);
    if (t_ == self_ptr) {
        t->state = OS_STOPPED;
        run_next_thread_and_wait(rdram);
    } else if (t->state != OS_STOPPED) {
        if (t->queue != NULLPTR) thread_queue_remove(rdram, t->queue, t_);
        t->state = OS_STOPPED;
    }
}

void osSetThreadPri_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSThread) t_ = (int32_t)ctx->r4;
    OSPri pri = (OSPri)ctx->r5;
    PTR(OSThread) self_ptr = s_active_n64_thread;
    if (t_ == NULLPTR) t_ = self_ptr;

    OSThread* t = TO_PTR(OSThread, t_);
    if (t->priority != pri) {
        t->priority = pri;
        if (t_ != self_ptr && t->state != OS_STOPPED && t->queue != NULLPTR) {
            PTR(PTR(OSThread)) q = t->queue;
            thread_queue_remove(rdram, q, t_);
            thread_queue_insert(rdram, q, t_);
        }
        check_running_queue(rdram);
    }
}

void osGetThreadPri_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSThread) t_ = (int32_t)ctx->r4;
    if (t_ == NULLPTR) t_ = s_active_n64_thread;
    ctx->r2 = (t_ != NULLPTR) ? (gpr)TO_PTR(OSThread, t_)->priority : 10;
}

void osDestroyThread_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSThread) t_ = (int32_t)ctx->r4;
    PTR(OSThread) self_ptr = s_active_n64_thread;
    if (t_ == NULLPTR) t_ = self_ptr;
    if (t_ == NULLPTR) return;

    OSThread* t = TO_PTR(OSThread, t_);
    if (t->state != OS_STOPPED && t->queue != NULLPTR) thread_queue_remove(rdram, t->queue, t_);
    t->state = OS_STOPPED;
    UltraThreadContext* uctx = t->context;
    t->context = nullptr;
    if (t_ == self_ptr) {
        if (!thread_queue_empty(rdram, RUNNING_QUEUE_SENTINEL)) {
            PTR(OSThread) next_ptr = thread_queue_pop(rdram, RUNNING_QUEUE_SENTINEL);
            OSThread* next_t = TO_PTR(OSThread, next_ptr);
            s_active_n64_thread = next_ptr;
            s_active_n64_kthd   = next_t->context->host_thread;
            sem_signal(&next_t->context->running);
        }
        thd_exit(nullptr);
    } else if (uctx != nullptr) {
        sem_signal(&uctx->running);
    }
}

struct DcTimerEntry {
    PTR(void) timer_addr;
    uint64_t next_fire_ns;
    uint64_t interval_ns;
    PTR(OSMesgQueue) mq;
    OSMesg msg;
    bool active;
};

static DcTimerEntry s_timers[16];
static mutex_t s_timer_mutex = MUTEX_INITIALIZER;
static bool s_timer_worker_started = false;

static void* dc_timer_worker(void* arg) {
    (void)arg;
    while (true) {
        thd_sleep(1);
        uint64_t now = timer_ns_gettime64();
        mutex_lock(&s_timer_mutex);
        for (int i = 0; i < 16; i++) {
            if (s_timers[i].active && now >= s_timers[i].next_fire_ns) {
                enqueue_external_message(s_timers[i].mq, s_timers[i].msg, false, false);
                if (s_timers[i].interval_ns > 0) s_timers[i].next_fire_ns += s_timers[i].interval_ns;
                else s_timers[i].active = false;
            }
        }
        mutex_unlock(&s_timer_mutex);
    }
    return nullptr;
}

void osSetTimer_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(void) timer_addr = (int32_t)ctx->r4;
    uint64_t countdown = ((uint64_t)(uint32_t)ctx->r6 << 32) | (uint64_t)(uint32_t)ctx->r7;
    uint64_t interval = load_doubleword(rdram, ctx->r29, 0x10);
    PTR(OSMesgQueue) mq = (int32_t)MEM_W(0x18, ctx->r29);
    OSMesg msg = (OSMesg)MEM_W(0x1C, ctx->r29);

    uint64_t countdown_ns = (countdown * 1000000ULL) / 46875ULL;
    uint64_t interval_ns  = (interval  * 1000000ULL) / 46875ULL;

    mutex_lock(&s_timer_mutex);
    if (!s_timer_worker_started) {
        s_timer_worker_started = true;
        kthread_attr_t attr{};
        attr.create_detached = 1;
        attr.stack_size = 8192;
        attr.prio = PRIO_DEFAULT - 1;
        attr.label = "N64_TMR";
        thd_create_ex(&attr, dc_timer_worker, nullptr);
    }
    int slot = -1;
    for (int i = 0; i < 16; i++) {
        if (s_timers[i].active && s_timers[i].timer_addr == timer_addr) { slot = i; break; }
        if (!s_timers[i].active && slot < 0) slot = i;
    }
    if (slot >= 0) {
        s_timers[slot].timer_addr = timer_addr;
        s_timers[slot].next_fire_ns = timer_ns_gettime64() + (countdown_ns > 0 ? countdown_ns : interval_ns);
        s_timers[slot].interval_ns = interval_ns;
        s_timers[slot].mq = mq;
        s_timers[slot].msg = msg;
        s_timers[slot].active = (countdown_ns > 0 || interval_ns > 0);
    }
    mutex_unlock(&s_timer_mutex);
    ctx->r2 = 0;
}

void osCreateMesgQueue_recomp(uint8_t* rdram, recomp_context* ctx) {
    OSMesgQueue* mq = TO_PTR(OSMesgQueue, ctx->r4);
    mq->blocked_on_recv = NULLPTR;
    mq->blocked_on_send = NULLPTR;
    mq->validCount = 0;
    mq->first = 0;
    mq->msgCount = (s32)ctx->r6;
    mq->msg = (int32_t)ctx->r5;
}

void osSendMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSMesgQueue) mq_ = (int32_t)ctx->r4;
    OSMesg msg = (OSMesg)ctx->r5;
    s32 flags = (s32)ctx->r6;
    if (mq_ == (int32_t)0x800AC638) {
        extern int rr64_take_fb_credit(void);
        if (rr64_take_fb_credit()) { ctx->r2 = 0; return; }
    }

    if (!is_current_game_thread()) {
        enqueue_external_message(mq_, msg, false, false);
        ctx->r2 = 0;
        return;
    }
    dc_drain_external_messages(rdram);
    bool ok = do_send_mesg(rdram, mq_, msg, false, flags == OS_MESG_BLOCK);
    check_running_queue(rdram);
    ctx->r2 = ok ? 0 : (gpr)-1;
}

void osJamMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSMesgQueue) mq_ = (int32_t)ctx->r4;
    OSMesg msg = (OSMesg)ctx->r5;
    s32 flags = (s32)ctx->r6;

    if (!is_current_game_thread()) {
        enqueue_external_message(mq_, msg, true, false);
        ctx->r2 = 0;
        return;
    }
    dc_drain_external_messages(rdram);
    bool ok = do_send_mesg(rdram, mq_, msg, true, flags == OS_MESG_BLOCK);
    check_running_queue(rdram);
    ctx->r2 = ok ? 0 : (gpr)-1;
}

void osRecvMesg_recomp(uint8_t* rdram, recomp_context* ctx) {
    if ((s32)ctx->r6 == OS_MESG_BLOCK) {
        int di = dbg_thread_index(s_active_n64_thread);
        if (di >= 0) { s_dbg_wait_mq[di] = (uint32_t)ctx->r4; s_dbg_wait_ra[di] = (uint32_t)ctx->r31; }
    }
    dc_drain_external_messages(rdram);
    bool ok = do_recv_mesg(rdram, (int32_t)ctx->r4, (int32_t)ctx->r5, (s32)ctx->r6 == OS_MESG_BLOCK);
    check_running_queue(rdram);
    ctx->r2 = ok ? 0 : (gpr)-1;
}

void osSetEventMesg_recomp(uint8_t*, recomp_context* ctx) {
    OSEvent ev = (OSEvent)ctx->r4;
    PTR(OSMesgQueue) mq = (int32_t)ctx->r5;
    OSMesg msg = (OSMesg)ctx->r6;

    int old_irq = irq_disable();
    switch (ev) {
        case OS_EVENT_SP: s_ev_sp = { mq, msg }; break;
        case OS_EVENT_DP: s_ev_dp = { mq, msg }; break;
        case OS_EVENT_AI: s_ev_ai = { mq, msg }; break;
        case OS_EVENT_SI: s_ev_si = { mq, msg }; break;
        default: break;
    }
    irq_restore(old_irq);
}

void osViSetEvent_recomp(uint8_t*, recomp_context* ctx) {
    int old_irq = irq_disable();
    s_ev_vi.mq = (int32_t)ctx->r4;
    s_ev_vi.msg = (OSMesg)ctx->r5;
    uint32_t rc = (uint32_t)ctx->r6;
    s_vi_retrace_period = (rc > 0) ? rc : 1;
    s_vi_retrace_rem = s_vi_retrace_period;
    irq_restore(old_irq);
}

void osViSetMode_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSViMode) mode_ptr = (int32_t)ctx->r4;
    if (mode_ptr != NULLPTR) {
        dc_gfx_set_vi_width(TO_PTR(const OSViMode, mode_ptr)->comRegs.width);
    }
}

static uint32_t s_perf_swaps = 0;
void osViSwapBuffer_recomp(uint8_t*, recomp_context* ctx) { s_vi_nxt_fb = (int32_t)ctx->r4; s_perf_swaps++; }
void osViGetCurrentFramebuffer_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = (gpr)s_vi_cur_fb; }
void osViGetNextFramebuffer_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = (gpr)s_vi_nxt_fb; }

void osPiRawReadIo_recomp(uint8_t* rdram, recomp_context* ctx) {
    uint32_t dev_addr = (uint32_t)ctx->r4 & 0x1FFFFFFFu;
    uint32_t dram_addr = (uint32_t)ctx->r5;
    if (dev_addr >= N64_ROM_BASE) {
        do_rom_pio(rdram, dram_addr, dev_addr - N64_ROM_BASE);
    } else if (dev_addr < DC_RDRAM_SIZE) {
        MEM_W(0, dram_addr) = MEM_W(0, 0x80000000u | dev_addr);
    } else {
        MEM_W(0, dram_addr) = 0;
    }
    ctx->r2 = 0;
}

void osPiStartDma_recomp(uint8_t* rdram, recomp_context* ctx) {
    uint32_t direction = (uint32_t)ctx->r6;
    uint32_t dev_addr = ((uint32_t)ctx->r7 | N64_ROM_BASE) & 0x1FFFFFFFu;
    uint32_t dram_addr = (uint32_t)MEM_W(0x10, ctx->r29);
    uint32_t size = (uint32_t)MEM_W(0x14, ctx->r29);
    PTR(OSMesgQueue) mq = (int32_t)MEM_W(0x18, ctx->r29);

    s_dbg_pi_dma++;
    if (direction == 0 && dev_addr >= N64_ROM_BASE) {
        do_rom_read(rdram, dram_addr, dev_addr - N64_ROM_BASE, size);
    }
    enqueue_external_message(mq, 0, false, true);
    ctx->r2 = 0;
}

/* Task bookkeeping shared by the game threads and the display list worker. */
static uint32_t s_perf_frames = 0;
static uint64_t s_perf_gfx_us = 0;
static uint64_t s_perf_aud_us = 0;
static uint64_t s_perf_last_ms = 0;

#ifdef RR64_TRI_DUMP
extern "C" int g_rr64_quiet;
#endif
/* Process one graphics task (display list) and its once-a-second statistics. */
static void gfx_task_core(uint8_t* rdram, uint32_t dl) {
    s_dbg_last_gfx_ms = timer_ms_gettime64();
    s_dbg_gfx_tasks++;
    uint64_t t0 = timer_us_gettime64();
    dc_gfx_process_dl(rdram, dl);
    dc_crash_frame_tick();
    s_perf_gfx_us += (timer_us_gettime64() - t0);
    s_perf_frames++;
    {
        static uint32_t s_dbg_fc = 0;
        if (++s_dbg_fc == 2 || s_dbg_fc == 600) printf("[RR64] gfx frame %lu at %lu ms\n", (unsigned long)s_dbg_fc, (unsigned long)timer_ms_gettime64());
    }

    uint64_t now_ms = timer_ms_gettime64();
    if (s_perf_last_ms == 0) s_perf_last_ms = now_ms;
#ifdef DC_NO_PERF
    if (now_ms - s_perf_last_ms >= 5000 && s_perf_frames > 0) {
        printf("[RR64] %lu fps\n", (unsigned long)(s_perf_frames * 1000ULL / (now_ms - s_perf_last_ms)));
        s_perf_frames = 0;
        s_perf_last_ms = now_ms;
    }
#else
#ifdef RR64_TRI_DUMP
    if (g_rr64_quiet) { s_perf_last_ms = now_ms; s_perf_frames = 0; return; }
#endif
    if (now_ms - s_perf_last_ms >= 5000 && s_perf_frames > 0) {
        uint32_t gs[DC_GFX_STATS_N];
        dc_gfx_take_stats(gs);
        const unsigned long f = s_perf_frames;
        printf("[RR64 PERF]   camera side: front %s | flips %lu | frames without back cull %lu | votes w>0 %lu w<0 %lu\n",
               gs[34] ? "w<0" : "w>0", (unsigned long)gs[30], (unsigned long)gs[31], gs[32] / f, gs[33] / f);
        printf("[RR64 PERF] %lu fps | gfx_avg=%lu us (wait %lu walk %lu flush %lu) | "
               "vtx %lu tris %lu->%lu back %lu clip %lu | tex new %lu hash %luK | aud_total=%lu us\n",
               (unsigned long)(s_perf_frames * 1000ULL / (now_ms - s_perf_last_ms)),
               (unsigned long)(s_perf_gfx_us / f),
               gs[0] / f, gs[1] / f, gs[2] / f,
               gs[8] / f, gs[3] / f, gs[4] / f, gs[5] / f, gs[9] / f,
               (unsigned long)gs[6], gs[7] / f,
               (unsigned long)s_perf_aud_us);
        static uint64_t s_idle_ns_last = 0;
        uint64_t idle_ns = thd_get_cpu_time(thd_get_idle());
        unsigned long idle_ms = (unsigned long)((idle_ns - s_idle_ns_last) / 1000000ULL);
        s_idle_ns_last = idle_ns;
        (void)idle_ms;
        printf("[RR64 PERF]   walk split us: vtx %lu tri %lu load %lu mtx %lu rect %lu other %lu"
               " | loads skipped %lu | strip joins %lu | batches %lu (%lu us, tex resolve %lu us)"
               " | tex by source %lu, tmem loads run %lu | tri ns: whole %lu emit %lu (timer %lu)"
               " | snapshot %luK hit %lu miss %lu full %lu\n",
               gs[11] / f, gs[12] / f, gs[13] / f, gs[14] / f, gs[15] / f, gs[10] / f,
               gs[16] / f, gs[17] / f, gs[18] / f, gs[19] / f, gs[20] / f, gs[21] / f, gs[22] / f,
               (unsigned long)gs[23], (unsigned long)gs[24], (unsigned long)gs[25],
               gs[26] / f, gs[27] / f, gs[28] / f, gs[29] / f);
        { uint32_t vb[4]; dc_gfx_take_vb_stats(vb);
          pvr_stats_t ps; pvr_get_stats(&ps);
          printf("[RR64 PERF]   vertex buffers peak KiB: op %lu pt %lu tr %lu | dropped %lu | pvr frames %lu vbl %lu rnd %lu us reg %lu us buf %lu us\n", (unsigned long)(vb[0] >> 10),
                 (unsigned long)(vb[1] >> 10), (unsigned long)(vb[2] >> 10), (unsigned long)vb[3],
                 (unsigned long)ps.frame_count, (unsigned long)ps.vbl_count, (unsigned long)(ps.rnd_last_time / 1000u),
                 (unsigned long)(ps.reg_last_time / 1000u), (unsigned long)(ps.buf_last_time / 1000u)); }
        uint32_t as[7];
        dc_rsp_audio_take_stats(as);
        const unsigned long span = (unsigned long)(now_ms - s_perf_last_ms);
        const unsigned long gfx_ms = (unsigned long)(s_perf_gfx_us / 1000ULL);
        const unsigned long aud_ms = (unsigned long)(s_perf_aud_us / 1000ULL);
        const unsigned long blk_ms = (unsigned long)(s_perf_block_us / 1000ULL);
        const unsigned long used = gfx_ms + aud_ms + blk_ms;
        printf("[RR64 PERF]   rom cache misses %lu (%lu ms reading disc) | vi period %lu swaps %lu | list dma timeouts %lu fallbacks %lu | tex fences %lu\n",
               (unsigned long)g_rom_miss_count, (unsigned long)(g_rom_miss_us / 1000u),
               (unsigned long)s_vi_retrace_period, (unsigned long)s_perf_swaps,
               (unsigned long)g_dc_vb_dma_timeouts, (unsigned long)g_dc_vb_dma_fallbacks, (unsigned long)g_dc_tex_fences);
        s_perf_swaps = 0;
        {
            uint32_t ys[9];
            dc_aica_synth_take_stats(ys);
            printf("[RR64 PERF]   aica voices %lu | starts %lu | decoded %lu (%lu KiB, 1000*streams+decimated %lu) | "
                   "no chan %lu | no mem %lu | decode fail %lu | voice table full %lu\n",
                   (unsigned long)ys[0], (unsigned long)ys[1], (unsigned long)ys[2], (unsigned long)ys[3],
                   (unsigned long)ys[8], (unsigned long)ys[4], (unsigned long)ys[5], (unsigned long)ys[6],
                   (unsigned long)ys[7]);
            uint32_t yz[4];
            dc_aica_synth_take_stats2(yz);
            { extern uint32_t g_rr64_motor_starts, g_rr64_motor_inits;
              extern uint32_t g_rr64_rumble_probes;
              printf("[RR64 PERF]   rumble: motor init %lu start %lu rumble-on %lu | rumble pak %s | 1810=%ld 2192=%u aa0=%u aa8=%d a98=%d ac8=%d\n", (unsigned long)g_rr64_motor_inits,
                     (unsigned long)g_rr64_motor_starts, (unsigned long)g_rr64_rumble_probes, dc_rumble_dev(0) ? "yes" : "no",
                     (long)MEM_W(0, (int32_t)0x800A1810), (unsigned)MEM_HU(0, (int32_t)0x800A2192), (unsigned)MEM_HU(0, (int32_t)0x800B0AA0),
                     (int)MEM_H(0, (int32_t)0x800B0AA8), (int)MEM_H(0, (int32_t)0x800B0A98), (int)MEM_H(0, (int32_t)0x800B0AC8)); }
            { printf("[RR64 PERF]   streams total %lu last %lu samples | last decimated %lu samples\n",
                     (unsigned long)g_dc_stream_total, (unsigned long)g_dc_stream_last_len, (unsigned long)g_dc_decim_last_len); }
            printf("[RR64 PERF]   aica notes: stolen %lu | started silent %lu | one-frame %lu | looped %lu\n",
                   (unsigned long)yz[0], (unsigned long)yz[1], (unsigned long)yz[2], (unsigned long)yz[3]);
        }
        g_rom_miss_count = 0;
        g_rom_miss_us = 0;
        printf("[RR64 PERF]   cpu ms/%lu: gfx %lu audio %lu blocked %lu game+rest %lu"
               " | audio us: adpcm %lu resample %lu envmix %lu mixer %lu other %lu (%lu tasks, %lu cmds)\n",
               span, gfx_ms, aud_ms, blk_ms, (span > used) ? span - used : 0UL,
               (unsigned long)as[0], (unsigned long)as[1], (unsigned long)as[2],
               (unsigned long)as[3], (unsigned long)as[4], (unsigned long)as[5], (unsigned long)as[6]);
        s_perf_block_us = 0;
        {
            static int s_prof_secs = 0;
            if (++s_prof_secs >= 3) { s_prof_secs = 0; prof_dump(); }
        }
        s_perf_frames = 0;
        s_perf_gfx_us = 0;
        s_perf_aud_us = 0;
        s_perf_last_ms = now_ms;
    }
#endif

}

/* Display lists run on their own KOS thread, like the N64's RSP/RDP run beside the CPU: the
 * game hands the task over and carries on (next frame's logic, waiting for the retrace...),
 * and the SP/DP completion messages are posted when drawing is done. The worker has a lower
 * priority than the game threads, so it uses the time they spend blocked instead of
 * competing with them. */
int g_dc_async_gfx = 1;
/* Copy the display list's data before drawing it asynchronously (dc_gfx_snapshot). Off: it
 * cost ~1-2 ms on the game thread and the glitches it targeted had another cause. */
int g_dc_gfx_snapshot = 0;
static semaphore_t s_gfx_go;
static semaphore_t s_gfx_done;
static volatile uint32_t s_gfx_dl = 0;
static volatile int s_gfx_busy = 0;
static int dc_gfx_busy_now(void) { return s_gfx_busy; }
static uint8_t* volatile s_gfx_rdram = nullptr;
static int s_gfx_worker_up = 0;

/* RSP yield emulation. On the N64 the scheduler yields a running graphics task when an audio
 * task is due (osSpTaskYield), runs the audio task and then resumes graphics. Without it the
 * audio task waited for the whole display list, so in heavy frames fewer audio frames were
 * made per second and the music slowed down with the frame rate. The worker cannot pause, so
 * a yield is faked: the SP message is posted at once and osSpTaskYielded reports the task as
 * yielded; the worker keeps drawing, and its completion messages are held back until the
 * scheduler restarts the yielded task. */
static volatile int s_gfx_yield = 0;          /* SP already faked, completion deferred */
static volatile int s_gfx_yield_report = 0;   /* answer for the next osSpTaskYielded */
static volatile int s_gfx_done_deferred = 0;  /* worker finished while yielded */

/* Road Rash 64 double-buffers: its render thread waits on this queue until the scheduler
 * reports the previous frame shown, which only happens at the next retrace. On the Dreamcast
 * the N64 framebuffer is never displayed (the PVR draws the frame), so release it as soon as
 * the display list is drawn and drop the scheduler's late message. Frames that miss a retrace
 * then no longer wait for the one after it. */
int g_rr64_early_fb = 0;  /* tested: no measurable gain in Flycast */
static constexpr int32_t RR64_FB_DONE_MQ = (int32_t)0x800AC638;
static volatile int s_rr64_fb_credit = 0;
static void rr64_early_fb_release() {
    if (!g_rr64_early_fb) return;
    int old = irq_disable();
    s_rr64_fb_credit++;
    irq_restore(old);
    enqueue_external_message(RR64_FB_DONE_MQ, 0, false, true);
}

static void post_gfx_done() {
    rr64_early_fb_release();
    if (s_ev_sp.mq != NULLPTR) enqueue_external_message(s_ev_sp.mq, s_ev_sp.msg, false, true);
    if (s_ev_dp.mq != NULLPTR) enqueue_external_message(s_ev_dp.mq, s_ev_dp.msg, false, true);
}

static void* gfx_worker(void*) {
    for (;;) {
        sem_wait(&s_gfx_go);
        gfx_task_core(s_gfx_rdram, s_gfx_dl);
        int old = irq_disable();
        s_gfx_busy = 0;
        int deferred = s_gfx_yield;
        if (deferred) s_gfx_done_deferred = 1;
        irq_restore(old);
        sem_signal(&s_gfx_done);
        if (!deferred) post_gfx_done();
    }
    return nullptr;
}

int g_dc_fake_yield = 0;  /* RR64: the osSc scheduler loses the audio task with a faked yield */
int rr64_take_fb_credit(void) {
    int old = irq_disable();
    int had = s_rr64_fb_credit > 0;
    if (had) s_rr64_fb_credit--;
    irq_restore(old);
    return had;
}

void osSpTaskYield_recomp(uint8_t*, recomp_context*) {
    if (!g_dc_fake_yield) return;
    int old = irq_disable();
    int fake = g_dc_async_gfx && s_gfx_busy && !s_gfx_yield;
    if (fake) { s_gfx_yield = 1; s_gfx_yield_report = 1; }
    irq_restore(old);
    if (fake && s_ev_sp.mq != NULLPTR) enqueue_external_message(s_ev_sp.mq, s_ev_sp.msg, false, true);
}

void osSpTaskYielded_recomp(uint8_t*, recomp_context* ctx) {
    ctx->r2 = s_gfx_yield_report ? 1 : 0;
    s_gfx_yield_report = 0;
}

void osSpTaskStartGo_recomp(uint8_t* rdram, recomp_context* ctx) {
    const OSTask* task = TO_PTR(const OSTask, ctx->r4);
    if (task->t.type == M_GFXTASK) {
        uint32_t dl = (uint32_t)task->t.data_ptr;
        if (g_dc_async_gfx) {
            /* Restart of a yielded task: it never stopped drawing. */
            int old = irq_disable();
            if (s_gfx_yield && dl == s_gfx_dl) {
                s_gfx_yield = 0;
                int done = s_gfx_done_deferred;
                s_gfx_done_deferred = 0;
                irq_restore(old);
                if (done) post_gfx_done();
                return;
            }
            irq_restore(old);
            if (!s_gfx_worker_up) {
                sem_init(&s_gfx_go, 0);
                sem_init(&s_gfx_done, 0);
                kthread_attr_t attr{};
                attr.create_detached = 1;
                attr.stack_size = 64 * 1024;
                attr.prio = PRIO_DEFAULT + 1;
                attr.label = "GFX_DL";
                thd_create_ex(&attr, gfx_worker, nullptr);
                s_gfx_worker_up = 1;
            }
            /* The scheduler waits for completion before the next graphics task, so the
             * worker should be idle here; wait just in case. */
            while (s_gfx_busy) sem_wait(&s_gfx_done);
            if (g_dc_gfx_snapshot) dc_gfx_snapshot(rdram, dl);
            s_gfx_rdram = rdram;
            s_gfx_dl = dl;
            s_gfx_busy = 1;
            sem_signal(&s_gfx_go);
            return;
        }
        gfx_task_core(rdram, dl);
        rr64_early_fb_release();
        if (s_ev_sp.mq != NULLPTR) enqueue_external_message(s_ev_sp.mq, s_ev_sp.msg, false, true);
        if (s_ev_dp.mq != NULLPTR) enqueue_external_message(s_ev_dp.mq, s_ev_dp.msg, false, true);
    } else if (task->t.type == M_AUDTASK) {
        s_dbg_aud_tasks++;
        uint64_t t0 = timer_us_gettime64();
        if (g_dc_aica_audio) {
            /* Voices play on AICA channels: apply this audio frame's synthesizer changes and
             * skip the software mixer (the frame's output buffer is fed as silence). */
            dc_aica_synth_frame(rdram);
        } else {
            dc_rsp_run_audio_task(rdram, task);
        }
        s_perf_aud_us += (timer_us_gettime64() - t0);
        if (s_ev_sp.mq != NULLPTR) enqueue_external_message(s_ev_sp.mq, s_ev_sp.msg, false, true);
    }
}

static void fill_cont_status(OSContStatus* data, uint8_t* bitpattern_out) {
    uint8_t pat = 0;
    for (int i = 0; i < 4; i++) {
        if (dc_controller_present(i)) {
            data[i].type = 0x0005;
            data[i].status = 0x01;
            data[i].err_no = 0;
            pat |= (uint8_t)(1u << i);
        } else {
            data[i].type = 0;
            data[i].status = 0;
            data[i].err_no = 0x08;
        }
    }
    if (bitpattern_out) *bitpattern_out = pat;
}

/* Called a few times per second by the HANG_WATCH thread, so the buttons also work while the
 * game is loading or stuck. */
extern "C" void dc_reset_poll(void) {
    constexpr uint32_t COMBO = CONT_START | CONT_A | CONT_B | CONT_X | CONT_Y;
    for (int ch = 0; ch < 4; ch++) {
        maple_device_t* dev = maple_enum_type(ch, MAPLE_FUNC_CONTROLLER);
        cont_state_t* st = dev ? static_cast<cont_state_t*>(maple_dev_status(dev)) : nullptr;
        if (st && (st->buttons & COMBO) == COMBO) hard_reset();
    }
#ifdef DC_RESET_TEST   /* ms after power-on: tests the reset without a controller */
    if (timer_ns_gettime64() / 1000000u >= DC_RESET_TEST) hard_reset();
#endif
}

void osContInit_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSMesgQueue) mq = (int32_t)ctx->r4;
    PTR(u8) bitpat_ptr = (int32_t)ctx->r5;
    OSContStatus* status = TO_PTR(OSContStatus, ctx->r6);

    if (s_ev_si.mq == NULLPTR && mq != NULLPTR) s_ev_si = { mq, 1 };
    uint8_t pat = 0;
    fill_cont_status(status, &pat);
    if (bitpat_ptr != NULLPTR) MEM_BU(0, bitpat_ptr) = pat;
    ctx->r2 = 0;
}

void osContStartQuery_recomp(uint8_t*, recomp_context* ctx) {
    enqueue_external_message((s_ev_si.mq != NULLPTR) ? s_ev_si.mq : (int32_t)ctx->r4,
                             (s_ev_si.mq != NULLPTR) ? s_ev_si.msg : 0, false, true);
    ctx->r2 = 0;
}

void osContGetQuery_recomp(uint8_t* rdram, recomp_context* ctx) {
    fill_cont_status(TO_PTR(OSContStatus, ctx->r4), nullptr);
}

void osContStartReadData_recomp(uint8_t*, recomp_context* ctx) {
    enqueue_external_message((s_ev_si.mq != NULLPTR) ? s_ev_si.mq : (int32_t)ctx->r4,
                             (s_ev_si.mq != NULLPTR) ? s_ev_si.msg : 0, false, true);
    ctx->r2 = 0;
}

void osContGetReadData_recomp(uint8_t* rdram, recomp_context* ctx) {
    PTR(OSContPad) pad_base = (int32_t)ctx->r4;
    for (int ch = 0; ch < 4; ch++) {
        maple_device_t* dev = maple_enum_type(ch, MAPLE_FUNC_CONTROLLER);
        if (!dev) { MEM_BU(6 * ch + 4, pad_base) = 0x08; continue; }
        cont_state_t* st = static_cast<cont_state_t*>(maple_dev_status(dev));
        if (!st)  { MEM_BU(6 * ch + 4, pad_base) = 0x08; continue; }

    /* A+B+X+Y+Start is handled by dc_reset_poll(). */

        uint16_t n64_btn = 0;
        /* Road Rash 64: Z accelerates, B brakes, A wheelies, C-left/C-right attack.
         * Dreamcast: R trigger = Z (gas), L trigger = B (brake), A = A, B = B,
         * X = C-left, Y = C-right, Start = Start, D-pad = D-pad. */
        if (st->buttons & CONT_A)                     n64_btn |= 0x8000;
        if ((st->buttons & CONT_B) || st->ltrig > 48) n64_btn |= 0x4000;
        if (st->rtrig > 48)                           n64_btn |= 0x2000;
        if (st->buttons & CONT_START)                 n64_btn |= 0x1000;
        if (st->buttons & CONT_DPAD_UP)               n64_btn |= 0x0800;
        if (st->buttons & CONT_DPAD_DOWN)             n64_btn |= 0x0400;
        if (st->buttons & CONT_DPAD_LEFT)             n64_btn |= 0x0200;
        if (st->buttons & CONT_DPAD_RIGHT)            n64_btn |= 0x0100;
        if (st->buttons & CONT_X)                     n64_btn |= 0x0002;
        if (st->buttons & CONT_Y)                     n64_btn |= 0x0001;

        int sx = (st->joyx * 80) / 127;
        int sy = (-st->joyy * 80) / 127;
        if (sx > -7 && sx < 7) sx = 0;
        if (sy > -7 && sy < 7) sy = 0;
        if (sx < -80) sx = -80; else if (sx > 80) sx = 80;
        if (sy < -80) sy = -80; else if (sy > 80) sy = 80;

#ifdef RR64_AUTOPLAY
#ifdef RR64_AUTOPLAY_BIKE
#define RR64_AUTOPLAY_GAS 0
#else
#define RR64_AUTOPLAY_GAS 1
#endif
#ifndef RR64_AUTOPLAY_FIGHT   /* 1: stay on the starting grid and only attack */
#define RR64_AUTOPLAY_FIGHT 0
#endif
        /* Test build only: scripted input from boot to a Thrash race, then hold Z (accelerate). */
        if (ch == 0) {
            static const struct { uint32_t ms; uint16_t btn; } k_script[] = {
                {25000, 0x1000}, {29000, 0x0800}, {30000, 0x0800}, {31000, 0x8000},
#ifndef RR64_SEL_LEVEL
                {35000, 0x8000},
#endif
#ifndef RR64_AUTOPLAY_BIKE
                {39000, 0x8000}, {45000, 0x8000},
#endif
            };
            uint32_t t = (uint32_t)((timer_ns_gettime64() - s_boot_ns) / 1000000ULL);
            for (const auto& k : k_script)
                if (t >= k.ms && t < k.ms + 300) n64_btn |= k.btn;
#ifdef RR64_SEL_LEVEL   /* with RR64_AUTOPLAY_BIKE: move the level and bike cursors, race from 70 s */
            if (t >= 34500 && t < 34500 + RR64_SEL_LEVEL * 600u && (t - 34500) % 600u < 150u) n64_btn |= 0x0100;
            if ((t >= 47000 && t < 47300) || (t >= 66000 && t < 66300) || (t >= 72000 && t < 72300)) n64_btn |= 0x8000;
            if (t >= 50000 && t < 50000 + RR64_SEL_BIKE * 600u && (t - 50000) % 600u < 150u) n64_btn |= 0x0100;
            if (t >= 84000) n64_btn |= 0x2000;
#endif
#ifdef RR64_AUTOPLAY_CAMPAIGN   /* with RR64_AUTOPLAY_BIKE: new game, one letter, 20 bikes to the right in the shop, buy, race */
            n64_btn = (t >= 25000 && t < 25300) ? 0x1000
                    : ((t >= 29000 && (t < 46000 || t >= 68000) && t % 4000u >= 1000u && t % 4000u < 1250u)) ? 0x8000 : (t >= 54000 && t < 66000 && t % 600u < 150u) ? 0x0100 : 0;
            if (t >= 42500 && t < 44900) sy = t % 600u < 150u ? -80 : 0;
#endif
            if (t >= 62000 && RR64_AUTOPLAY_GAS && !RR64_AUTOPLAY_FIGHT) n64_btn |= 0x2000;  /* hold Z: accelerate */
            if (t >= 66000 && RR64_AUTOPLAY_GAS && t % 700u < 150u) n64_btn |= (t / 700u) & 1u ? 0x0001 : 0x0002;  /* attacks */
        }
#endif
        MEM_HU(6 * ch + 0, pad_base) = n64_btn;
        MEM_B(6 * ch + 2, pad_base)  = (int8_t)sx;
        MEM_B(6 * ch + 3, pad_base)  = (int8_t)sy;
        MEM_BU(6 * ch + 4, pad_base) = 0;
    }
}

/* The Puru Puru Pack plugged into the same controller as N64 channel ch (any expansion slot). */
static maple_device_t* dc_rumble_dev(int ch) {
    if (ch < 0 || ch >= 4) return nullptr;
    maple_device_t* cont = maple_enum_type(ch, MAPLE_FUNC_CONTROLLER);
    if (!cont) return nullptr;
    for (int u = 1; u < MAPLE_UNIT_COUNT; u++) {
        maple_device_t* d = maple_enum_dev(cont->port, u);
        if (d && d->valid && (d->info.functions & MAPLE_FUNC_PURUPURU)) return d;
    }
    return nullptr;
}

uint32_t g_rr64_motor_starts = 0, g_rr64_motor_inits = 0;

uint32_t g_rr64_rumble_probes = 0;

static void dc_set_rumble(int channel, bool active);

/* Called each frame from the game's rumble driver: Puru Puru on while the game's per-controller
 * rumble countdown (0x800B0AA8 + 2*ch) is running. Commands go out only on a change. */
void rr64_rumble_frame(uint8_t* rdram) {
    static uint8_t s_on[4];
    for (int ch = 0; ch < 4; ch++) {
        uint8_t want = MEM_H(0, (int32_t)(0x800B0AA8u + 2u * (uint32_t)ch)) > 0 ? 1 : 0;
        if (want == s_on[ch]) continue;
        s_on[ch] = want;
        if (want) g_rr64_rumble_probes++;
        dc_set_rumble(ch, want != 0);
    }
}

static void dc_set_rumble(int channel, bool active) {
    maple_device_t* puru = dc_rumble_dev(channel);
    if (!puru) return;
    purupuru_rumble_raw(puru, active ? 0x00105011u : 0x00000000u);
}

/* Rumble Pak present only when the controller has a Puru Puru Pack; otherwise the game sees no
 * pak (PFS_ERR_NOPACK) and does not try to rumble. */
void osMotorInit_recomp(uint8_t* rdram, recomp_context* ctx) {
    TO_PTR(OSPfs, ctx->r5)->channel = (int)ctx->r6;
    g_rr64_motor_inits++;
    ctx->r2 = dc_rumble_dev((int)ctx->r6) ? 0 : 1;
}

void osMotorStart_recomp(uint8_t* rdram, recomp_context* ctx) {
    g_rr64_motor_starts++;
    dc_set_rumble(TO_PTR(OSPfs, ctx->r4)->channel, true);
    ctx->r2 = 0;
}

void osMotorStop_recomp(uint8_t* rdram, recomp_context* ctx) {
    dc_set_rumble(TO_PTR(OSPfs, ctx->r4)->channel, false);
    ctx->r2 = 0;
}

/* Controller Pak image access for the osPfs* implementation (src/dc_pfs.cpp). The image is
 * PAK_SIZE bytes; the VMU_SAVE thread writes it to the VMU shortly after it is marked dirty. */
uint8_t* dc_pak_lock(int ch) {
    if (ch < 0 || ch > 3 || !dc_controller_present(ch)) return nullptr;
    mutex_lock(&s_pak_mutex);
    load_pak_if_needed(ch);
    return s_paks[ch].data;
}

void dc_pak_unlock(int ch, int dirty) {
    if (dirty) {
        s_paks[ch].dirty = true;
        s_paks[ch].last_write_ms = timer_ms_gettime64();
    }
    mutex_unlock(&s_pak_mutex);
}

uint32_t dc_pak_size(void) { return (uint32_t)PAK_SIZE; }

/* COP0 Cause / Compare are only touched by the game's copies of the exception and timer
 * interrupt code, which are not reached (the exception handler is stubbed and timers are
 * implemented by osSetTimer_recomp). */
void __osGetCause_recomp(uint8_t*, recomp_context* ctx) { ctx->r2 = 0; }
void __osSetCompare_recomp(uint8_t*, recomp_context*) {}

/* libultra osEPiStartDma(OSPiHandle*, OSIoMesg*, s32 direction): the device address in the
 * message is relative to the handle's base address; completion sends the message itself. */
void osEPiStartDma_recomp(uint8_t* rdram, recomp_context* ctx) {
    uint32_t handle = (uint32_t)ctx->r4;
    uint32_t mb = (uint32_t)ctx->r5;
    uint32_t direction = (uint32_t)ctx->r6;
    uint32_t base = handle ? (uint32_t)MEM_W(0xC, handle) : 0xB0000000u;
    PTR(OSMesgQueue) mq = (int32_t)MEM_W(0x4, mb);
    uint32_t dram_addr = (uint32_t)MEM_W(0x8, mb);
    uint32_t dev_addr = ((base | (uint32_t)MEM_W(0xC, mb)) & 0x1FFFFFFFu);
    uint32_t size = (uint32_t)MEM_W(0x10, mb);
    if (direction == 0 && dev_addr >= N64_ROM_BASE) {
        do_rom_read(rdram, dram_addr, dev_addr - N64_ROM_BASE, size);
    }
    if (mq != NULLPTR) enqueue_external_message(mq, (OSMesg)(int32_t)mb, false, true);
    ctx->r2 = 0;
}

} // extern "C"

KOS_INIT_FLAGS(INIT_DEFAULT);

extern "C" void dc_cheats_menu(void);

int main(int argc, char** argv) {
    (void)argc; (void)argv;
    thd_set_hz(1000);
    dc_cheats_menu();
    s_boot_ns = timer_ns_gettime64();
    sem_init(&s_ext_sem, 0);

    dc_gfx_init();
    dc_crash_install();
#ifndef DC_NO_PERF
    prof_init();
#endif
    dc_rsp_audio_init();

    if (!open_rom_file()) {
        pvr_set_bg_color(0.4f, 0.0f, 0.0f);
        while (true) {
            pvr_wait_ready();
            pvr_scene_begin();
            pvr_list_begin(PVR_LIST_OP_POLY);
            pvr_list_finish();
            pvr_scene_finish();
        }
    }

    {
        kthread_attr_t attr{};
        attr.create_detached = 1;
        attr.stack_size = 16384;
        attr.prio = PRIO_DEFAULT + 2;
        attr.label = "VMU_SAVE";
        thd_create_ex(&attr, pak_flush_worker, nullptr);
    }

    memset(s_rdram, 0, sizeof(s_rdram));
    register_all_sections();

    /* Initial 1 MiB boot DMA (also pre-warms first 32 pages of ROM cache!) */
    do_rom_read(s_rdram, 0x80000400u, 0x1000u, 0x100000u);

    uint8_t* rdram = s_rdram;
    MEM_W(0x80000300u, 0) = 1;           /* osTvType = NTSC */
    MEM_W(0x80000308u, 0) = 0xB0000000u; /* osRomBase */
    MEM_W(0x8000030Cu, 0) = 0;           /* osResetType */
    MEM_W(0x80000318u, 0) = (int32_t)DC_RDRAM_SIZE;  /* osMemSize: 8 MiB = Expansion Pak */

    vblank_handler_add(dc_vblank_irq, nullptr);
    s_game_started = true;
    s_dbg_last_gfx_ms = timer_ms_gettime64();
    {
        kthread_attr_t attr{};
        attr.create_detached = 1;
        attr.stack_size = 8192;
        attr.prio = PRIO_DEFAULT - 1;
        attr.label = "STALL_DBG";
        thd_create_ex(&attr, dbg_stall_watchdog, s_rdram);
    }

    recomp_context boot_ctx{};
    boot_ctx.f_odd = &boot_ctx.f0.u32h;
    boot_ctx.mips3_float_mode = 0;

    recomp_entrypoint(s_rdram, &boot_ctx);

    while (true) {
        thd_sleep(1000);
    }
    return 0;
}
