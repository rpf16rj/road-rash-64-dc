/* Start menu, shown before the game boots: start normally or with everything unlocked, and
 * switch cheats on and off. Drawn on the frame buffer with the BIOS font, before the PVR and the
 * game are started, so it needs no memory afterwards. */
#include <kos.h>
#include <dc/biosfont.h>
#include <string.h>
#include <stdio.h>
#include "dc_menu.h"

#define COL_BG     0x0000u
#define COL_BAR    0x01B0u
#define COL_TEXT   0xFFFFu
#define COL_DIM    0x9CF3u
#define COL_SEL_BG 0xFD20u
#define COL_SEL    0x0000u
#define COL_ON     0x07E0u

static void fill(int x, int y, int w, int h, uint16_t c) {
    for (int j = y; j < y + h; j++) {
        uint16_t* p = vram_s + j * 640 + x;
        for (int i = 0; i < w; i++) p[i] = c;
    }
}

static void text(int x, int y, uint16_t fg, uint16_t bg, const char* s) {
    bfont_draw_str_ex(vram_s + y * 640 + x, 640, fg, bg, 16, true, s);
}

static void text_center(int y, uint16_t fg, uint16_t bg, const char* s) {
    text((640 - (int)strlen(s) * BFONT_THIN_WIDTH) / 2, y, fg, bg, s);
}

/* Rows 0 and 1 are the two ways to start; the cheats follow. */
static int s_top = 216, s_step = 32;   /* tighter when there are many cheats */
static int row_y(int row) { return row < 2 ? 104 + row * 32 : s_top + (row - 2) * s_step; }

static void draw_row(const dc_menu_item* items, int row, bool sel, uint32_t flags) {
    static const char* const start[2] = { "INICIAR NORMAL", "INICIAR COM TUDO LIBERADO" };
    int y = row_y(row);
    uint16_t bg = sel ? COL_SEL_BG : COL_BG;
    fill(64, y - 3, 512, 30, bg);
    if (row < 2) { text(80, y, sel ? COL_SEL : COL_TEXT, bg, start[row]); return; }
    bool on = (flags & items[row - 2].flag) != 0;
    text(80, y, sel ? COL_SEL : COL_TEXT, bg, items[row - 2].name);
    text(560 - 9 * BFONT_THIN_WIDTH, y, sel ? COL_SEL : (on ? COL_ON : COL_DIM), bg,
         on ? "   LIGADO" : "DESLIGADO");
}

static uint32_t pad_state(void) {
    uint32_t b = 0;
    for (int ch = 0; ch < 4; ch++) {
        maple_device_t* dev = maple_enum_type(ch, MAPLE_FUNC_CONTROLLER);
        cont_state_t* st = dev ? (cont_state_t*)maple_dev_status(dev) : NULL;
        if (!st) continue;
        b |= st->buttons & (CONT_DPAD_UP | CONT_DPAD_DOWN | CONT_A | CONT_START);
        if (st->joyy < -64) b |= CONT_DPAD_UP;
        if (st->joyy > 64)  b |= CONT_DPAD_DOWN;
    }
    return b;
}

#ifdef DC_MENU_SCRIPT   /* Test builds: buttons pressed by themselves, one every 700 ms (U, D, A, S). */
#define DC_STR2(x) #x
#define DC_STR(x)  DC_STR2(x)
static uint32_t script_state(void) {
    static const char* s = DC_STR(DC_MENU_SCRIPT);
    static uint64_t t0 = 0;
    uint64_t t = timer_ms_gettime64();
    if (!t0) t0 = t + 1500;
    if (t < t0) return 0;
    uint32_t i = (uint32_t)((t - t0) / 700u), ph = (uint32_t)((t - t0) % 700u);
    if (i >= strlen(s) || ph > 200u) return 0;
    switch (s[i]) {
        case 'U': return CONT_DPAD_UP;
        case 'D': return CONT_DPAD_DOWN;
        case 'S': return CONT_START;
        default:  return CONT_A;
    }
}
#endif

int dc_menu_run(const char* title, const dc_menu_item* items, int n_items, uint32_t* out_flags) {
    int rows = n_items + 2, cur = 0, unlocked = 0;
    uint32_t flags = 0, last = 0xFFFFFFFFu;   /* a button held since power-on doesn't count */

    if (n_items > 5) { s_top = 210; s_step = 30; }
    vid_set_mode(DM_640x480, PM_RGB565);
    bfont_set_encoding(BFONT_CODE_ISO8859_1);
    fill(0, 0, 640, 480, COL_BG);
    fill(0, 32, 640, 40, COL_BAR);
    text_center(40, COL_TEXT, COL_BAR, title);
    text(80, 180, COL_DIM, COL_BG, "TRAPA\xC7" "AS");
    text_center(400, COL_DIM, COL_BG, "Direcional: escolher    A: confirmar");
    text_center(428, COL_DIM, COL_BG, "O progresso salvo n\xE3o \xE9 alterado pelo menu");
    for (int r = 0; r < rows; r++) draw_row(items, r, r == cur, flags);

    for (;;) {
        vid_waitvbl();
        uint32_t now = pad_state();
#ifdef DC_MENU_SCRIPT
        now |= script_state();
#endif
        uint32_t hit = now & ~last;
        last = now;
        int old = cur;
        if (hit & CONT_DPAD_UP)   cur = (cur + rows - 1) % rows;
        if (hit & CONT_DPAD_DOWN) cur = (cur + 1) % rows;
        if (cur != old) {
            draw_row(items, old, false, flags);
            draw_row(items, cur, true, flags);
            continue;
        }
        if (hit & (CONT_A | CONT_START)) {
            if (cur < 2) { unlocked = cur; break; }
            flags ^= items[cur - 2].flag;
            draw_row(items, cur, true, flags);
        }
    }

    /* Leave only after the button is released, or the game would see it pressed. */
    fill(0, 0, 640, 480, COL_BG);
    text_center(228, COL_TEXT, COL_BG, "Carregando...");
    for (int i = 0; i < 180 && pad_state(); i++) vid_waitvbl();

    printf("[MENU] liberado %d trapacas 0x%lx\n", unlocked, (unsigned long)flags);
    *out_flags = flags;
    return unlocked;
}
