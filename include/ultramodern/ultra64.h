#ifndef __ULTRA64_DC_H__
#define __ULTRA64_DC_H__

#include <stdint.h>
#include "recomp.h"

#ifdef __GNUC__
#define UNUSED __attribute__((unused))
#define ALIGNED(x) __attribute__((aligned(x)))
#else
#define UNUSED
#define ALIGNED(x)
#endif

typedef int64_t s64;
typedef uint64_t u64;
typedef int32_t s32;
typedef uint32_t u32;
typedef int16_t s16;
typedef uint16_t u16;
typedef int8_t s8;
typedef uint8_t u8;

#define PTR(x) int32_t
#define RDRAM_ARG uint8_t *rdram,
#define RDRAM_ARG1 uint8_t *rdram
#define PASS_RDRAM rdram,
#define PASS_RDRAM1 rdram
#define TO_PTR(type, var) ((type*)(&rdram[((uint32_t)(var)) & DC_RDRAM_MASK]))
#define GET_MEMBER(type, addr, member) ((int32_t)((uint32_t)(addr) + (uint32_t)(uintptr_t)&(((type*)0)->member)))
#ifdef __cplusplus
#define NULLPTR ((PTR(void))0)
#else
#define NULLPTR ((int32_t)0)
#endif

#define OS_MESG_NOBLOCK 0
#define OS_MESG_BLOCK   1

typedef s32 OSPri;
typedef s32 OSId;
typedef u64 OSTime;

#define OS_EVENT_SW1          0
#define OS_EVENT_SW2          1
#define OS_EVENT_CART         2
#define OS_EVENT_COUNTER      3
#define OS_EVENT_SP           4
#define OS_EVENT_SI           5
#define OS_EVENT_AI           6
#define OS_EVENT_VI           7
#define OS_EVENT_PI           8
#define OS_EVENT_DP           9
#define OS_EVENT_CPU_BREAK    10
#define OS_EVENT_SP_BREAK     11
#define OS_EVENT_FAULT        12
#define OS_EVENT_THREADSTATUS 13
#define OS_EVENT_PRENMI       14

#define M_GFXTASK   1
#define M_AUDTASK   2
#define M_VIDTASK   3
#define M_NJPEGTASK 4

typedef struct UltraThreadContext UltraThreadContext;

typedef enum {
    OS_STOPPED = 0,
    OS_QUEUED  = 1,
    OS_RUNNING = 2,
    OS_BLOCKED = 3
} OSThreadState;

/* Keep context at +0x20 inside OSThread (inside N64 __OSThreadContext save area) */
typedef struct OSThread_t {
    PTR(struct OSThread_t) next;       /* +0x00 */
    OSPri priority;                    /* +0x04 */
    PTR(PTR(struct OSThread_t)) queue; /* +0x08 */
    uint32_t pad2;                     /* +0x0C */
    uint16_t flags;                    /* +0x10 */
    uint16_t state;                    /* +0x12 */
    OSId id;                           /* +0x14 */
    int32_t pad3;                      /* +0x18 */
    int32_t pad4;                      /* +0x1C */
    UltraThreadContext* context;       /* +0x20 (4 bytes on 32-bit SH-4) */
    int32_t pad5;                      /* +0x24 */
    int32_t sp;                        /* +0x28 */
} OSThread;

typedef u32 OSEvent;
typedef PTR(void) OSMesg;

typedef struct OSMesgQueue {
    PTR(OSThread) blocked_on_recv;
    PTR(OSThread) blocked_on_send;
    s32 validCount;
    s32 first;
    s32 msgCount;
    PTR(OSMesg) msg;
} OSMesgQueue;

typedef struct {
    u32 type;
    u32 flags;
    PTR(u64) ucode_boot;
    u32 ucode_boot_size;
    PTR(u64) ucode;
    u32 ucode_size;
    PTR(u64) ucode_data;
    u32 ucode_data_size;
    PTR(u64) dram_stack;
    u32 dram_stack_size;
    PTR(u64) output_buff;
    PTR(u64) output_buff_size;
    PTR(u64) data_ptr;
    u32 data_size;
    PTR(u64) yield_data_ptr;
    u32 yield_data_size;
} OSTask_s;

typedef union {
    OSTask_s t;
    int64_t force_structure_alignment;
} OSTask;

typedef struct {
    u8 status;
    u8 pri;
    u16 type;
    PTR(OSMesgQueue) retQueue;
} OSIoMesgHdr;

typedef struct {
    OSIoMesgHdr hdr;
    PTR(void) dramAddr;
    u32 devAddr;
    u32 size;
    u32 piHandle;
} OSIoMesg;

typedef struct {
    u32 ctrl;
    u32 width;
    u32 burst;
    u32 vSync;
    u32 hSync;
    u32 leap;
    u32 hStart;
    u32 xScale;
    u32 vCurrent;
} OSViCommonRegs;

typedef struct {
    u32 origin;
    u32 yScale;
    u32 vStart;
    u32 vBurst;
    u32 vIntr;
} OSViFieldRegs;

typedef struct {
    u8 padding[3];
    u8 type;
    OSViCommonRegs comRegs;
    OSViFieldRegs fldRegs[2];
} OSViMode;

typedef struct {
    int status;
    PTR(OSMesgQueue) queue;
    int channel;
    u8 id[32];
    u8 label[32];
    int version;
    int dir_size;
    int inode_table;
    int minode_table;
    int dir_table;
    int inode_start_page;
    u8 padding[2];
    u8 activebank;
    u8 banks;
} OSPfs;

typedef struct {
    u8 err_no;
    u8 status;
    u16 type;
} OSContStatus;

typedef struct {
    u16 button;
    s8 stick_x;
    s8 stick_y;
    u8 err_no;
} OSContPad;

#endif
