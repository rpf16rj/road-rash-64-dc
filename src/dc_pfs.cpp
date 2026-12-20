/* Controller Pak file API (osPfs*) for the Dreamcast.
 *
 * N64Recomp replaces libultra's osPfs* functions with external implementations. Road Rash 64
 * saves through them, so they are implemented here on top of the per-port 32 KiB pak image kept
 * by dc_runtime.cpp (which writes it to the VMU a moment after it changes).
 *
 * The model follows the virtual Controller Pak of linkssy2/RoadRash64Recompiled (GPL-3.0): up
 * to 16 files identified by company code, game code, game name and extension, 123 pages of
 * 256 bytes of usable space. The image layout is this port's own (it is not a real mempak
 * file system):
 *
 *   0x000  magic "RR64PFS1"
 *   0x008  16 directory entries of 36 bytes
 *   0x400  file data, packed in directory order
 */
#include <kos.h>
#include <cstdint>
#include <cstring>

#include "recomp.h"

extern "C" uint8_t* dc_pak_lock(int ch);
extern "C" void dc_pak_unlock(int ch, int dirty);
extern "C" uint32_t dc_pak_size(void);

namespace {

constexpr int32_t PFS_OK = 0;
constexpr int32_t PFS_ERR_NOPACK = 1;
constexpr int32_t PFS_ERR_INVALID = 5;
constexpr int32_t PFS_DATA_FULL = 7;
constexpr int32_t PFS_DIR_FULL = 8;
constexpr int32_t PFS_ERR_EXIST = 9;

constexpr int DIR_ENTRIES = 16;
constexpr uint32_t USABLE_BYTES = 123u * 256u;
constexpr uint32_t DIR_OFFSET = 0x008;
constexpr uint32_t DATA_OFFSET = 0x400;
constexpr char MAGIC[8] = { 'R', 'R', '6', '4', 'P', 'F', 'S', '1' };

/* libultra OSPfs field offsets */
constexpr uint32_t PFS_STATUS = 0x00, PFS_CHANNEL = 0x08, PFS_VERSION = 0x4C, PFS_DIR_SIZE = 0x50;
constexpr uint32_t PFS_BANKS = 0x64;

struct Entry {
    uint8_t used;
    uint8_t pad;
    uint16_t company;
    uint32_t game_code;
    uint32_t offset;
    uint32_t size;
    uint8_t name[16];
    uint8_t ext[4];
};
static_assert(sizeof(Entry) == 36, "directory entry layout");

Entry* dir(uint8_t* img) { return reinterpret_cast<Entry*>(img + DIR_OFFSET); }

void ensure_format(uint8_t* img) {
    if (memcmp(img, MAGIC, sizeof(MAGIC)) != 0) {
        memset(img, 0, dc_pak_size());
        memcpy(img, MAGIC, sizeof(MAGIC));
    }
}

uint32_t used_bytes(uint8_t* img) {
    uint32_t n = 0;
    for (int i = 0; i < DIR_ENTRIES; i++) if (dir(img)[i].used) n += dir(img)[i].size;
    return n;
}

uint32_t data_end(uint8_t* img) {
    uint32_t end = DATA_OFFSET;
    for (int i = 0; i < DIR_ENTRIES; i++) {
        const Entry& e = dir(img)[i];
        if (e.used && e.offset + e.size > end) end = e.offset + e.size;
    }
    return end;
}

void read_guest(uint8_t* rdram, uint32_t addr, uint8_t* out, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) out[i] = addr ? (uint8_t)MEM_BU(i, addr) : 0;
}

int find(uint8_t* img, uint16_t company, uint32_t game_code, const uint8_t* name, const uint8_t* ext) {
    for (int i = 0; i < DIR_ENTRIES; i++) {
        const Entry& e = dir(img)[i];
        if (e.used && e.company == company && e.game_code == game_code &&
            memcmp(e.name, name, 16) == 0 && memcmp(e.ext, ext, 4) == 0) {
            return i;
        }
    }
    return -1;
}

int pfs_channel(uint8_t* rdram, uint32_t pfs) {
    return pfs ? (int)MEM_W(PFS_CHANNEL, pfs) : -1;
}

} // namespace

extern "C" {

/* s32 osPfsInitPak(OSMesgQueue* mq, OSPfs* pfs, int channel) */
void osPfsInitPak_recomp(uint8_t* rdram, recomp_context* ctx) {
    uint32_t pfs = (uint32_t)ctx->r5;
    int ch = (int)ctx->r6;
    uint8_t* img = dc_pak_lock(ch);
    if (!img || !pfs) {
        if (img) dc_pak_unlock(ch, 0);
        ctx->r2 = PFS_ERR_NOPACK;
        return;
    }
    int fresh = memcmp(img, MAGIC, sizeof(MAGIC)) != 0;
    ensure_format(img);
    dc_pak_unlock(ch, fresh);
    MEM_W(PFS_STATUS, pfs) = 0;
    MEM_W(PFS_CHANNEL, pfs) = ch;
    MEM_W(PFS_VERSION, pfs) = 1;
    MEM_W(PFS_DIR_SIZE, pfs) = DIR_ENTRIES;
    MEM_BU(PFS_BANKS, pfs) = 1;
    ctx->r2 = PFS_OK;
}

/* s32 osPfsFreeBlocks(OSPfs* pfs, s32* bytes_not_used) */
void osPfsFreeBlocks_recomp(uint8_t* rdram, recomp_context* ctx) {
    int ch = pfs_channel(rdram, (uint32_t)ctx->r4);
    uint32_t out = (uint32_t)ctx->r5;
    uint8_t* img = dc_pak_lock(ch);
    if (!img) { ctx->r2 = PFS_ERR_NOPACK; return; }
    ensure_format(img);
    uint32_t free_bytes = USABLE_BYTES - used_bytes(img);
    dc_pak_unlock(ch, 0);
    if (out) MEM_W(0, out) = (int32_t)free_bytes;
    ctx->r2 = PFS_OK;
}

/* s32 osPfsAllocateFile(OSPfs* pfs, u16 company, u32 game, u8* name, u8* ext, int size, s32* file_no) */
void osPfsAllocateFile_recomp(uint8_t* rdram, recomp_context* ctx) {
    int ch = pfs_channel(rdram, (uint32_t)ctx->r4);
    uint16_t company = (uint16_t)ctx->r5;
    uint32_t game_code = (uint32_t)ctx->r6;
    uint8_t name[16], ext[4];
    read_guest(rdram, (uint32_t)ctx->r7, name, 16);
    read_guest(rdram, (uint32_t)MEM_W(0x10, ctx->r29), ext, 4);
    int32_t size = (int32_t)MEM_W(0x14, ctx->r29);
    uint32_t file_no = (uint32_t)MEM_W(0x18, ctx->r29);

    uint8_t* img = dc_pak_lock(ch);
    if (!img) { ctx->r2 = PFS_ERR_NOPACK; return; }
    ensure_format(img);
    int32_t ret = PFS_OK;
    int slot = -1;
    if (size <= 0 || (uint32_t)size > USABLE_BYTES) {
        ret = PFS_ERR_INVALID;
    } else if (find(img, company, game_code, name, ext) >= 0) {
        ret = PFS_ERR_EXIST;
    } else if (used_bytes(img) + (uint32_t)size > USABLE_BYTES ||
               data_end(img) + (uint32_t)size > dc_pak_size()) {
        ret = PFS_DATA_FULL;
    } else {
        for (int i = 0; i < DIR_ENTRIES; i++) if (!dir(img)[i].used) { slot = i; break; }
        if (slot < 0) {
            ret = PFS_DIR_FULL;
        } else {
            Entry& e = dir(img)[slot];
            e.used = 1;
            e.company = company;
            e.game_code = game_code;
            e.offset = data_end(img);
            e.size = (uint32_t)size;
            memcpy(e.name, name, 16);
            memcpy(e.ext, ext, 4);
            memset(img + e.offset, 0, e.size);
        }
    }
    dc_pak_unlock(ch, ret == PFS_OK);
    if (ret == PFS_OK && file_no) MEM_W(0, file_no) = slot;
    ctx->r2 = ret;
}

/* s32 osPfsDeleteFile(OSPfs* pfs, u16 company, u32 game, u8* name, u8* ext) */
void osPfsDeleteFile_recomp(uint8_t* rdram, recomp_context* ctx) {
    int ch = pfs_channel(rdram, (uint32_t)ctx->r4);
    uint16_t company = (uint16_t)ctx->r5;
    uint32_t game_code = (uint32_t)ctx->r6;
    uint8_t name[16], ext[4];
    read_guest(rdram, (uint32_t)ctx->r7, name, 16);
    read_guest(rdram, (uint32_t)MEM_W(0x10, ctx->r29), ext, 4);

    uint8_t* img = dc_pak_lock(ch);
    if (!img) { ctx->r2 = PFS_ERR_NOPACK; return; }
    ensure_format(img);
    int slot = find(img, company, game_code, name, ext);
    if (slot < 0) {
        dc_pak_unlock(ch, 0);
        ctx->r2 = PFS_ERR_INVALID;
        return;
    }
    /* Keep the data area packed: move later files down. */
    Entry removed = dir(img)[slot];
    uint32_t end = data_end(img);
    memmove(img + removed.offset, img + removed.offset + removed.size, end - removed.offset - removed.size);
    for (int i = 0; i < DIR_ENTRIES; i++) {
        Entry& e = dir(img)[i];
        if (e.used && e.offset > removed.offset) e.offset -= removed.size;
    }
    memset(&dir(img)[slot], 0, sizeof(Entry));
    dc_pak_unlock(ch, 1);
    ctx->r2 = PFS_OK;
}

/* s32 osPfsFileState(OSPfs* pfs, s32 file_no, OSPfsState* state) */
void osPfsFileState_recomp(uint8_t* rdram, recomp_context* ctx) {
    int ch = pfs_channel(rdram, (uint32_t)ctx->r4);
    int32_t file_no = (int32_t)ctx->r5;
    uint32_t state = (uint32_t)ctx->r6;
    uint8_t* img = dc_pak_lock(ch);
    if (!img) { ctx->r2 = PFS_ERR_NOPACK; return; }
    ensure_format(img);
    if (file_no < 0 || file_no >= DIR_ENTRIES || !dir(img)[file_no].used || !state) {
        dc_pak_unlock(ch, 0);
        ctx->r2 = PFS_ERR_INVALID;
        return;
    }
    Entry e = dir(img)[file_no];
    dc_pak_unlock(ch, 0);
    for (uint32_t i = 0; i < 32; i++) MEM_B(i, state) = 0;
    MEM_W(0, state) = (int32_t)e.size;
    MEM_W(4, state) = (int32_t)e.game_code;
    MEM_H(8, state) = (int16_t)e.company;
    for (uint32_t i = 0; i < 4; i++) MEM_B(10 + i, state) = (int8_t)e.ext[i];
    for (uint32_t i = 0; i < 16; i++) MEM_B(14 + i, state) = (int8_t)e.name[i];
    ctx->r2 = PFS_OK;
}

/* s32 osPfsFindFile(OSPfs* pfs, u16 company, u32 game, u8* name, u8* ext, s32* file_no) */
void osPfsFindFile_recomp(uint8_t* rdram, recomp_context* ctx) {
    int ch = pfs_channel(rdram, (uint32_t)ctx->r4);
    uint16_t company = (uint16_t)ctx->r5;
    uint32_t game_code = (uint32_t)ctx->r6;
    uint8_t name[16], ext[4];
    read_guest(rdram, (uint32_t)ctx->r7, name, 16);
    read_guest(rdram, (uint32_t)MEM_W(0x10, ctx->r29), ext, 4);
    uint32_t file_no = (uint32_t)MEM_W(0x14, ctx->r29);

    uint8_t* img = dc_pak_lock(ch);
    if (!img) { ctx->r2 = PFS_ERR_NOPACK; return; }
    ensure_format(img);
    int slot = find(img, company, game_code, name, ext);
    dc_pak_unlock(ch, 0);
    if (slot < 0) { ctx->r2 = PFS_ERR_INVALID; return; }
    if (file_no) MEM_W(0, file_no) = slot;
    ctx->r2 = PFS_OK;
}

/* s32 osPfsReadWriteFile(OSPfs* pfs, s32 file_no, u8 flag, int offset, int size, u8* data) */
void osPfsReadWriteFile_recomp(uint8_t* rdram, recomp_context* ctx) {
    int ch = pfs_channel(rdram, (uint32_t)ctx->r4);
    int32_t file_no = (int32_t)ctx->r5;
    uint8_t flag = (uint8_t)ctx->r6;
    int32_t offset = (int32_t)ctx->r7;
    int32_t size = (int32_t)MEM_W(0x10, ctx->r29);
    uint32_t data = (uint32_t)MEM_W(0x14, ctx->r29);

    uint8_t* img = dc_pak_lock(ch);
    if (!img) { ctx->r2 = PFS_ERR_NOPACK; return; }
    ensure_format(img);
    if (file_no < 0 || file_no >= DIR_ENTRIES || !dir(img)[file_no].used ||
        offset < 0 || size < 0 || !data ||
        (uint32_t)offset > dir(img)[file_no].size ||
        (uint32_t)size > dir(img)[file_no].size - (uint32_t)offset) {
        dc_pak_unlock(ch, 0);
        ctx->r2 = PFS_ERR_INVALID;
        return;
    }
    uint8_t* p = img + dir(img)[file_no].offset + offset;
    if (flag == 0) {
        for (int32_t i = 0; i < size; i++) MEM_B(i, data) = (int8_t)p[i];
        dc_pak_unlock(ch, 0);
    } else {
        for (int32_t i = 0; i < size; i++) p[i] = (uint8_t)MEM_BU(i, data);
        dc_pak_unlock(ch, 1);
    }
    ctx->r2 = PFS_OK;
}

/* s32 osPfsNumFiles(OSPfs* pfs, s32* max_files, s32* files_used) */
void osPfsNumFiles_recomp(uint8_t* rdram, recomp_context* ctx) {
    int ch = pfs_channel(rdram, (uint32_t)ctx->r4);
    uint32_t max_files = (uint32_t)ctx->r5;
    uint32_t files_used = (uint32_t)ctx->r6;
    uint8_t* img = dc_pak_lock(ch);
    if (!img) { ctx->r2 = PFS_ERR_NOPACK; return; }
    ensure_format(img);
    int32_t used = 0;
    for (int i = 0; i < DIR_ENTRIES; i++) used += dir(img)[i].used ? 1 : 0;
    dc_pak_unlock(ch, 0);
    if (max_files) MEM_W(0, max_files) = DIR_ENTRIES;
    if (files_used) MEM_W(0, files_used) = used;
    ctx->r2 = PFS_OK;
}

/* s32 osPfsRepairId(OSPfs* pfs): the virtual pak has no ID area to repair. */
void osPfsRepairId_recomp(uint8_t* rdram, recomp_context* ctx) {
    int ch = pfs_channel(rdram, (uint32_t)ctx->r4);
    uint8_t* img = dc_pak_lock(ch);
    if (!img) { ctx->r2 = PFS_ERR_NOPACK; return; }
    dc_pak_unlock(ch, 0);
    ctx->r2 = PFS_OK;
}

} // extern "C"
