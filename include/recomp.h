#ifndef __RECOMP_DC_H__
#define __RECOMP_DC_H__

#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include <assert.h>

#define RECOMP_FUNC
#define SET_FENV_ACCESS()

/* Portable 64x64 -> 128-bit integer multiply for 32-bit Hitachi SH-4 */
static inline void DMULTU(uint64_t a, uint64_t b, uint64_t* lo64, uint64_t* hi64) {
    uint64_t a_lo = (uint32_t)a;
    uint64_t a_hi = a >> 32;
    uint64_t b_lo = (uint32_t)b;
    uint64_t b_hi = b >> 32;

    uint64_t p0 = a_lo * b_lo;
    uint64_t p1 = a_lo * b_hi;
    uint64_t p2 = a_hi * b_lo;
    uint64_t p3 = a_hi * b_hi;

    uint32_t cy = (uint32_t)(((p0 >> 32) + (uint32_t)p1 + (uint32_t)p2) >> 32);
    *lo64 = p0 + (p1 << 32) + (p2 << 32);
    *hi64 = p3 + (p1 >> 32) + (p2 >> 32) + cy;
}

static inline void DMULT(int64_t a, int64_t b, int64_t* lo64, int64_t* hi64) {
    uint64_t ua = (a < 0) ? (0ULL - (uint64_t)a) : (uint64_t)a;
    uint64_t ub = (b < 0) ? (0ULL - (uint64_t)b) : (uint64_t)b;
    uint64_t ulo, uhi;
    DMULTU(ua, ub, &ulo, &uhi);
    if ((a < 0) ^ (b < 0)) {
        ulo = ~ulo + 1ULL;
        uhi = ~uhi + (ulo == 0 ? 1ULL : 0ULL);
    }
    *lo64 = (int64_t)ulo;
    *hi64 = (int64_t)uhi;
}

static inline void DDIV(int64_t a, int64_t b, int64_t* quot, int64_t* rem) {
    int overflow = ((uint64_t)a == 0x8000000000000000ULL) && (b == -1LL);
    *quot = overflow ? a : (a / b);
    *rem  = overflow ? 0 : (a % b);
}

static inline void DDIVU(uint64_t a, uint64_t b, uint64_t* quot, uint64_t* rem) {
    *quot = a / b;
    *rem  = a % b;
}

typedef uint32_t gpr;

#define SIGNED(val) ((int32_t)(val))
#define ADD32(a, b) ((gpr)((uint32_t)(a) + (uint32_t)(b)))
#define SUB32(a, b) ((gpr)((uint32_t)(a) - (uint32_t)(b)))

/* 8 MiB N64 RDRAM (0x80000000..0x807FFFFF): Expansion Pak mode. Road Rash 64 reads osMemSize
 * and, above 4 MiB, uses a larger heap and offers its extra graphics modes (hi-res, widescreen,
 * letterbox). */
#define DC_RDRAM_SIZE 0x00800000u
#define DC_RDRAM_MASK 0x007FFFFFu

#define MEM_W(offset, reg) \
    (*(int32_t*)(rdram + (((uint32_t)(reg) + (uint32_t)(offset)) & DC_RDRAM_MASK)))

#define MEM_H(offset, reg) \
    (*(int16_t*)(rdram + ((((uint32_t)(reg) + (uint32_t)(offset)) ^ 2u) & DC_RDRAM_MASK)))

#define MEM_B(offset, reg) \
    (*(int8_t*)(rdram + ((((uint32_t)(reg) + (uint32_t)(offset)) ^ 3u) & DC_RDRAM_MASK)))

#define MEM_HU(offset, reg) \
    (*(uint16_t*)(rdram + ((((uint32_t)(reg) + (uint32_t)(offset)) ^ 2u) & DC_RDRAM_MASK)))

#define MEM_BU(offset, reg) \
    (*(uint8_t*)(rdram + ((((uint32_t)(reg) + (uint32_t)(offset)) ^ 3u) & DC_RDRAM_MASK)))

#define SD(val, offset, reg) do { \
    uint32_t _addr = ((uint32_t)(reg) + (uint32_t)(offset)) & DC_RDRAM_MASK; \
    uint64_t _v = (uint64_t)(val); \
    *(uint32_t*)(rdram + ((_addr + 4u) & DC_RDRAM_MASK)) = (uint32_t)(_v >> 0); \
    *(uint32_t*)(rdram + _addr) = (uint32_t)(_v >> 32); \
} while (0)

static inline uint64_t load_doubleword(uint8_t* rdram, gpr reg, gpr offset) {
    uint32_t lo = (uint32_t)MEM_W(reg, offset + 4);
    uint32_t hi = (uint32_t)MEM_W(reg, offset + 0);
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

#define LD(offset, reg) load_doubleword(rdram, offset, reg)

static inline gpr do_lwl(uint8_t* rdram, gpr initial_value, gpr offset, gpr reg) {
    uint32_t address = (uint32_t)offset + (uint32_t)reg;
    uint32_t word_address = address & ~0x3u;
    uint32_t loaded_value = (uint32_t)MEM_W(0, word_address);
    uint32_t misalignment = address & 0x3u;
    uint32_t mask = (misalignment == 0) ? 0u : ~(0xFFFFFFFFu << (misalignment * 8));
    uint32_t masked_value = ((uint32_t)initial_value) & mask;
    loaded_value <<= (misalignment * 8);
    return (gpr)(int32_t)(masked_value | loaded_value);
}

static inline gpr do_lwr(uint8_t* rdram, gpr initial_value, gpr offset, gpr reg) {
    uint32_t address = (uint32_t)offset + (uint32_t)reg;
    uint32_t word_address = address & ~0x3u;
    uint32_t loaded_value = (uint32_t)MEM_W(0, word_address);
    uint32_t misalignment = address & 0x3u;
    uint32_t shift = 24 - misalignment * 8;
    uint32_t mask = (shift == 0) ? 0u : ~(0xFFFFFFFFu >> shift);
    uint32_t masked_value = ((uint32_t)initial_value) & mask;
    loaded_value >>= shift;
    return (gpr)(int32_t)(masked_value | loaded_value);
}

static inline void do_swl(uint8_t* rdram, gpr offset, gpr reg, gpr val) {
    uint32_t address = (uint32_t)offset + (uint32_t)reg;
    uint32_t word_address = address & ~0x3u;
    uint32_t initial_value = (uint32_t)MEM_W(0, word_address);
    uint32_t misalignment = address & 0x3u;
    uint32_t masked_initial_value = (misalignment == 0) ? 0u : (initial_value & ~(0xFFFFFFFFu >> (misalignment * 8)));
    uint32_t shifted_input_value = ((uint32_t)val) >> (misalignment * 8);
    MEM_W(0, word_address) = (int32_t)(masked_initial_value | shifted_input_value);
}

static inline void do_swr(uint8_t* rdram, gpr offset, gpr reg, gpr val) {
    uint32_t address = (uint32_t)offset + (uint32_t)reg;
    uint32_t word_address = address & ~0x3u;
    uint32_t initial_value = (uint32_t)MEM_W(0, word_address);
    uint32_t misalignment = address & 0x3u;
    uint32_t shift = 24 - misalignment * 8;
    uint32_t masked_initial_value = (shift == 0) ? 0u : (initial_value & ~(0xFFFFFFFFu << shift));
    uint32_t shifted_input_value = ((uint32_t)val) << shift;
    MEM_W(0, word_address) = (int32_t)(masked_initial_value | shifted_input_value);
}

static inline gpr do_ldl(uint8_t* rdram, gpr initial_value, gpr offset, gpr reg) {
    uint32_t address = (uint32_t)offset + (uint32_t)reg;
    uint32_t dword_address = address & ~0x7u;
    uint64_t loaded_value = load_doubleword(rdram, 0, dword_address);
    uint32_t misalignment = address & 0x7u;
    uint64_t masked_value = (misalignment == 0) ? 0ULL : (initial_value & ~(0xFFFFFFFFFFFFFFFFULL << (misalignment * 8)));
    loaded_value <<= (misalignment * 8);
    return masked_value | loaded_value;
}

static inline gpr do_ldr(uint8_t* rdram, gpr initial_value, gpr offset, gpr reg) {
    uint32_t address = (uint32_t)offset + (uint32_t)reg;
    uint32_t dword_address = address & ~0x7u;
    uint64_t loaded_value = load_doubleword(rdram, 0, dword_address);
    uint32_t misalignment = address & 0x7u;
    uint32_t shift = 56 - misalignment * 8;
    uint64_t masked_value = (shift == 0) ? 0ULL : (initial_value & ~(0xFFFFFFFFFFFFFFFFULL >> shift));
    loaded_value >>= shift;
    return masked_value | loaded_value;
}

static inline void do_sdl(uint8_t* rdram, gpr offset, gpr reg, gpr val) {
    uint32_t address = (uint32_t)offset + (uint32_t)reg;
    uint32_t dword_address = address & ~0x7u;
    uint64_t initial_value = load_doubleword(rdram, 0, dword_address);
    uint32_t misalignment = address & 0x7u;
    uint64_t masked_initial_value = (misalignment == 0) ? 0ULL : (initial_value & ~(0xFFFFFFFFFFFFFFFFULL >> (misalignment * 8)));
    uint64_t shifted_input_value = val >> (misalignment * 8);
    uint64_t ret = masked_initial_value | shifted_input_value;
    MEM_W(0, dword_address + 4) = (int32_t)(uint32_t)ret;
    MEM_W(0, dword_address + 0) = (int32_t)(uint32_t)(ret >> 32);
}

static inline void do_sdr(uint8_t* rdram, gpr offset, gpr reg, gpr val) {
    uint32_t address = (uint32_t)offset + (uint32_t)reg;
    uint32_t dword_address = address & ~0x7u;
    uint64_t initial_value = load_doubleword(rdram, 0, dword_address);
    uint32_t misalignment = address & 0x7u;
    uint32_t shift = 56 - misalignment * 8;
    uint64_t masked_initial_value = (shift == 0) ? 0ULL : (initial_value & ~(0xFFFFFFFFFFFFFFFFULL << shift));
    uint64_t shifted_input_value = val << shift;
    uint64_t ret = masked_initial_value | shifted_input_value;
    MEM_W(0, dword_address + 4) = (int32_t)(uint32_t)ret;
    MEM_W(0, dword_address + 0) = (int32_t)(uint32_t)(ret >> 32);
}

/* Soft rounding mode tracker for SH-4 */
extern uint32_t g_dc_cop1_rounding_mode;

static inline uint32_t get_cop1_cs(void) {
    return g_dc_cop1_rounding_mode;
}

static inline void set_cop1_cs(uint32_t val) {
    g_dc_cop1_rounding_mode = val & 0x3u;
}

#define S32(val) ((int32_t)(val))
#define U32(val) ((uint32_t)(val))
#define S64(val) ((int64_t)(val))
#define U64(val) ((uint64_t)(val))

#define MUL_S(val1, val2) ((val1) * (val2))
#define MUL_D(val1, val2) ((val1) * (val2))
#define DIV_S(val1, val2) ((val1) / (val2))
#define DIV_D(val1, val2) ((val1) / (val2))

#define CVT_S_W(val) ((float)((int32_t)(val)))
#define CVT_D_W(val) ((double)((int32_t)(val)))
#define CVT_D_L(val) ((double)((int64_t)(val)))
#define CVT_S_L(val) ((float)((int64_t)(val)))
#define CVT_D_S(val) ((double)(val))
#define CVT_S_D(val) ((float)(val))

#define TRUNC_W_S(val) ((int32_t)(val))
#define TRUNC_W_D(val) ((int32_t)(val))
#define TRUNC_L_S(val) ((int64_t)(val))
#define TRUNC_L_D(val) ((int64_t)(val))

#define DEFAULT_ROUNDING_MODE 0

static inline int32_t do_cvt_w_s(float val) {
    if (__builtin_expect(g_dc_cop1_rounding_mode == 0, 1)) {
        return (int32_t)(val >= 0.0f ? (val + 0.5f) : (val - 0.5f));
    }
    switch (g_dc_cop1_rounding_mode) {
        case 1: return (int32_t)val;
        case 2: return (int32_t)ceilf(val);
        case 3: return (int32_t)floorf(val);
        default: return (int32_t)val;
    }
}
#define CVT_W_S(val) do_cvt_w_s(val)

static inline int64_t do_cvt_l_s(float val) {
    switch (g_dc_cop1_rounding_mode) {
        case 1: return (int64_t)val;
        case 2: return (int64_t)ceilf(val);
        case 3: return (int64_t)floorf(val);
        default: return (int64_t)llrintf(val);
    }
}
#define CVT_L_S(val) do_cvt_l_s(val);

static inline int32_t do_cvt_w_d(double val) {
    switch (g_dc_cop1_rounding_mode) {
        case 1: return (int32_t)val;
        case 2: return (int32_t)ceil(val);
        case 3: return (int32_t)floor(val);
        default: return (int32_t)lrint(val);
    }
}
#define CVT_W_D(val) do_cvt_w_d(val)

static inline int64_t do_cvt_l_d(double val) {
    switch (g_dc_cop1_rounding_mode) {
        case 1: return (int64_t)val;
        case 2: return (int64_t)ceil(val);
        case 3: return (int64_t)floor(val);
        default: return (int64_t)llrint(val);
    }
}
#define CVT_L_D(val) do_cvt_l_d(val)

#define NAN_CHECK(val) ((void)0)
#define CHECK_FR(ctx, idx) ((void)0)

typedef union {
    double d;
    struct {
        float fl;
        float fh;
    };
    struct {
        uint32_t u32l;
        uint32_t u32h;
    };
    uint64_t u64;
} fpr;

typedef struct {
    gpr r0,  r1,  r2,  r3,  r4,  r5,  r6,  r7,
        r8,  r9,  r10, r11, r12, r13, r14, r15,
        r16, r17, r18, r19, r20, r21, r22, r23,
        r24, r25, r26, r27, r28, r29, r30, r31;
    fpr f0,  f1,  f2,  f3,  f4,  f5,  f6,  f7,
        f8,  f9,  f10, f11, f12, f13, f14, f15,
        f16, f17, f18, f19, f20, f21, f22, f23,
        f24, f25, f26, f27, f28, f29, f30, f31;
    uint64_t hi, lo;
    uint32_t* f_odd;
    uint32_t status_reg;
    uint8_t mips3_float_mode;
} recomp_context;

#ifdef __cplusplus
extern "C" {
#endif

void cop0_status_write(recomp_context* ctx, gpr value);
gpr cop0_status_read(recomp_context* ctx);
void switch_error(const char* func, uint32_t vram, uint32_t jtbl);
void do_break(uint32_t vram);

typedef void (recomp_func_t)(uint8_t* rdram, recomp_context* ctx);
typedef void (recomp_func_ext_t)(uint8_t* rdram, recomp_context* ctx, uintptr_t arg);

recomp_func_t* get_function(int32_t vram);

#define LOOKUP_FUNC(val) get_function((int32_t)(val))

extern int32_t* section_addresses;

#define LO16(x) ((x) & 0xFFFF)
#define HI16(x) (((x) >> 16) + (((x) >> 15) & 1))
#define RELOC_HI16(section_index, offset) HI16(section_addresses[section_index] + (offset))
#define RELOC_LO16(section_index, offset) LO16(section_addresses[section_index] + (offset))

void recomp_syscall_handler(uint8_t* rdram, recomp_context* ctx, int32_t instruction_vram);
void pause_self(uint8_t* rdram);
void yield_self(uint8_t* rdram);
void rr64_stage(uint32_t next_call);
void rr64_alloc_trace(uint8_t* rdram, uint32_t pool, uint32_t size, uint32_t ra);
void rr64_frame_probe(uint8_t* rdram);

#ifdef __cplusplus
}
#endif

#endif
