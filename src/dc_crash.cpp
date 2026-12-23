/* On-screen crash and hang report for real Dreamcast hardware.
 *
 * Without a serial cable nothing printed by KOS is visible, so this draws the report straight
 * into video RAM with a built-in 5x7 font (no BIOS font, no locks, safe inside an exception):
 *   - CPU exceptions KOS does not handle (address error, illegal instruction, ...), plus
 *     double faults and failed asserts: type, PC, PR, faulting address, stack words.
 *   - Hangs: when no display list has been processed for HANG_MS, every KOS thread with its
 *     state, what it waits on, PC and PR.
 * The addresses are resolved against the ELF of the same build (sh-elf-addr2line). */
#include <kos.h>
#include <arch/irq.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

extern "C" kthread_t* dc_dbg_active_kthd(void);
extern "C" void dc_reset_poll(void);

namespace {

constexpr int SCR_W = 640, SCR_H = 480;
constexpr int CELL_W = 12, CELL_H = 16;   /* 5x7 glyphs drawn at 2x, with spacing */
constexpr int COLS = SCR_W / CELL_W, ROWS = SCR_H / CELL_H;
constexpr uint64_t HANG_MS = 12000;
constexpr uint16_t BG = 0x0010, FG = 0xFFFF, HI = 0xFFE0;

volatile uint64_t s_last_frame_ms = 0;
volatile uint32_t s_frames = 0;
volatile int s_reported = 0;
volatile int s_in_exception = 0;   /* no stdio from exception context */
extern volatile uint32_t s_fpu_exc;
int s_row = 0;
uint16_t s_color = FG;

const uint8_t* glyph(char c) {
    static const uint8_t digits[10][7] = {
        {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
        {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
        {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
        {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
        {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}};
    static const uint8_t letters[26][7] = {
        {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
        {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C},
        {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
        {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
        {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0C},
        {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
        {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, {0x11,0x11,0x19,0x15,0x13,0x11,0x11},
        {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
        {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
        {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, {0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
        {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
        {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
        {0x11,0x11,0x11,0x0A,0x04,0x04,0x04}, {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}};
    static const struct { char c; uint8_t rows[7]; } punct[] = {
        {':', {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00}}, {'-', {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}},
        {'=', {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}}, {'.', {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}},
        {'/', {0x01,0x01,0x02,0x04,0x08,0x10,0x10}}, {'(', {0x02,0x04,0x08,0x08,0x08,0x04,0x02}},
        {')', {0x08,0x04,0x02,0x02,0x02,0x04,0x08}}, {'+', {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}},
        {'_', {0x00,0x00,0x00,0x00,0x00,0x00,0x1F}}, {'!', {0x04,0x04,0x04,0x04,0x04,0x00,0x04}},
        {',', {0x00,0x00,0x00,0x00,0x0C,0x04,0x08}}, {'?', {0x0E,0x11,0x01,0x02,0x04,0x00,0x04}},
        {'[', {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}}, {']', {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}},
        {'>', {0x08,0x04,0x02,0x01,0x02,0x04,0x08}}, {'<', {0x02,0x04,0x08,0x10,0x08,0x04,0x02}}};
    if (c >= '0' && c <= '9') return digits[c - '0'];
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= 'A' && c <= 'Z') return letters[c - 'A'];
    for (const auto& p : punct) if (p.c == c) return p.rows;
    return nullptr;
}

/* Show the start of video RAM and paint it; the PVR is not flipping any more at this point. */
void scr_begin(void) {
    vid_set_start(0);
    uint16_t* fb = vram_s;
    for (int i = 0; i < SCR_W * SCR_H; i++) fb[i] = BG;
    s_row = 0;
    s_color = FG;
}

void scr_line(const char* s) {
    if (s_row >= ROWS) return;
    uint16_t* fb = vram_s;
    int y0 = s_row * CELL_H + 1;
    for (int col = 0; col < COLS && s[col]; col++) {
        const uint8_t* g = glyph(s[col]);
        if (!g) continue;
        int x0 = col * CELL_W + 1;
        for (int r = 0; r < 7; r++) {
            for (int b = 0; b < 5; b++) {
                if (!(g[r] & (0x10 >> b))) continue;
                uint16_t* p = fb + (y0 + r * 2) * SCR_W + x0 + b * 2;
                p[0] = p[1] = p[SCR_W] = p[SCR_W + 1] = s_color;
            }
        }
    }
    s_row++;
}

void scr_printf(const char* fmt, ...) {
    char buf[96];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    scr_line(buf);
    printf("[CRASH] %s\n", buf);
}

bool ram_ptr(uint32_t p) { return (p & 3u) == 0 && p >= 0x8c000000u && p < 0x8d000000u - 128u; }

void scr_stack(uint32_t sp, int words) {
    if (!ram_ptr(sp)) { scr_printf("SP %08lX (NOT IN RAM)", (unsigned long)sp); return; }
    const uint32_t* w = reinterpret_cast<const uint32_t*>(sp);
    for (int i = 0; i < words; i += 4)
        scr_printf("SP+%02X %08lX %08lX %08lX %08lX", i * 4, (unsigned long)w[i], (unsigned long)w[i + 1],
                   (unsigned long)w[i + 2], (unsigned long)w[i + 3]);
}

void spin_ms(uint32_t ms) {
    /* Interrupts may be off: busy-wait on the free-running TMU2 counter is not available here,
     * so just burn cycles (~200 MHz, a few cycles per iteration). */
    for (volatile uint32_t i = 0; i < ms * 40000u; i++) {}
}

const char* exc_name(uint32_t evt) {
    switch (evt) {
        case 0x0e0: return "ADDRESS ERROR (READ)";
        case 0x100: return "ADDRESS ERROR (WRITE)";
        case 0x180: return "ILLEGAL INSTRUCTION";
        case 0x1a0: return "SLOT ILLEGAL INSTRUCTION";
        case 0x040: return "TLB MISS (READ)";
        case 0x060: return "TLB MISS (WRITE)";
        case 0x0a0: return "TLB PROTECTION (READ)";
        case 0x0c0: return "TLB PROTECTION (WRITE)";
        case 0x120: return "FPU EXCEPTION";
        case 0x800: return "GENERAL FPU DISABLE";
        case 0x820: return "SLOT FPU DISABLE";
        case 0x160: return "TRAPA";
        default:    return "UNKNOWN";
    }
}

[[noreturn]] void exc_report(const char* title, uint32_t evt, const irq_context_t* c) {
    uint32_t tea = *(volatile uint32_t*)0xFF00000Cu;
    s_in_exception = 1;
    kthread_t* cur = thd_get_current();
    for (;;) {
        spin_ms(150);
        scr_begin();
        s_color = HI;
        scr_printf("CALIFORNIA SPEED DC - %s", title);
        s_color = FG;
        scr_printf("EVT %03lX %s", (unsigned long)evt, exc_name(evt));
        scr_printf("PC %08lX  PR %08lX", (unsigned long)c->pc, (unsigned long)c->pr);
        scr_printf("ADDR(TEA) %08lX  SR %08lX", (unsigned long)tea, (unsigned long)c->sr);
        scr_printf("THREAD %s  FRAMES %lu  FPU EXC %lu", cur ? cur->label : "?", (unsigned long)s_frames, (unsigned long)s_fpu_exc);
        for (int r = 0; r < 16; r += 4)
            scr_printf("R%-2d %08lX %08lX %08lX %08lX", r, (unsigned long)c->r[r], (unsigned long)c->r[r + 1],
                       (unsigned long)c->r[r + 2], (unsigned long)c->r[r + 3]);
        scr_stack(c->r[15], 48);
        s_color = HI;
        scr_line("TIRE UMA FOTO DESTA TELA");
        spin_ms(3000);
    }
}

void on_unhandled(irq_t code, irq_context_t* c, void*) { exc_report("CPU EXCEPTION", (uint32_t)code, c); }
void on_double(irq_t code, irq_context_t* c, void*) { exc_report("DOUBLE FAULT", (uint32_t)code, c); }

void on_assert(const char* file, int line, const char* expr, const char* msg, const char* func) {
    irq_disable();
    s_in_exception = 1;
    for (;;) {
        spin_ms(150);
        scr_begin();
        s_color = HI;
        scr_line("CALIFORNIA SPEED DC - ASSERT");
        s_color = FG;
        scr_printf("%s:%d", file ? file : "?", line);
        scr_printf("%s", func ? func : "?");
        scr_printf("%s", expr ? expr : "?");
        if (msg) scr_printf("%s", msg);
        scr_printf("FRAMES %lu", (unsigned long)s_frames);
        s_color = HI;
        scr_line("TIRE UMA FOTO DESTA TELA");
        spin_ms(3000);
    }
}

int list_thread(kthread_t* t, void*) {
    scr_printf("%-10.10s S%d P%-3d %-12.12s PC %08lX PR %08lX", t->label, (int)t->state, (int)t->prio,
               t->wait_msg ? t->wait_msg : "-", (unsigned long)t->context.pc, (unsigned long)t->context.pr);
    return 0;
}

void* hang_watch(void*) {
    for (;;) {
        thd_sleep(200);
        dc_reset_poll();
        if (s_frames == 0 || s_reported) continue;
        uint64_t now = timer_ms_gettime64();
        if (now - s_last_frame_ms < HANG_MS) continue;
        s_reported = 1;
        kthread_t* act = dc_dbg_active_kthd();
        uint32_t pcs[6] = {}, prs[6] = {};
        for (int i = 0; i < 6; i++) {   /* where the active game thread spends its time */
            if (act) { pcs[i] = act->context.pc; prs[i] = act->context.pr; }
            thd_sleep(3);
        }
        scr_begin();
        s_color = HI;
        scr_printf("CALIFORNIA SPEED DC - TRAVOU (%lu MS SEM FRAME)", (unsigned long)(now - s_last_frame_ms));
        s_color = FG;
        scr_printf("FRAMES %lu  ACTIVE %s  FPU EXC %lu", (unsigned long)s_frames, act ? act->label : "-", (unsigned long)s_fpu_exc);
        for (int i = 0; i < 6; i += 2)
            scr_printf("PC %08lX PR %08lX  PC %08lX PR %08lX", (unsigned long)pcs[i], (unsigned long)prs[i],
                       (unsigned long)pcs[i + 1], (unsigned long)prs[i + 1]);
        thd_each(list_thread, nullptr);
        if (act) scr_stack(act->context.r[15], 24);
        s_color = HI;
        scr_line("TIRE UMA FOTO DESTA TELA");
    }
    return nullptr;
}

/* SH4 FPU exceptions. Threads start with FPSCR = 0, so DN = 0 and any denormal operand
 * raises an FPU error exception (it cannot be masked). KOS's default handler skips the
 * instruction (pc += 2): the result is silently lost, and when the instruction sits in a branch
 * delay slot the branch is lost too and the CPU runs into the literal pool after it (real-hardware
 * crash at race start, invisible in Flycast, which does not raise FPU exceptions).
 * Here: turn on DN (denormals read as zero) for the thread and re-execute the instruction. For a
 * delay slot SPC holds the branch, so the branch is re-executed with its slot. */
constexpr uint32_t FPSCR_DN = 1u << 18;
constexpr uint32_t FPSCR_CAUSE = 0x3Fu << 12;
volatile uint32_t s_fpu_exc = 0;
uint32_t s_fpu_last_pc = 0, s_fpu_repeat = 0;

void on_fpu(irq_t, irq_context_t* c, void*) {
    s_fpu_exc++;
    if ((c->fpscr & FPSCR_DN) == 0 || c->pc != s_fpu_last_pc) {
        c->fpscr = (c->fpscr | FPSCR_DN) & ~FPSCR_CAUSE;
        s_fpu_last_pc = c->pc;
        s_fpu_repeat = 0;
        return;   /* retry with denormals flushed */
    }
    /* DN was already on and the same instruction trapped again: not a denormal. Fall back to
     * KOS's behaviour rather than loop forever. */
    c->fpscr &= ~FPSCR_CAUSE;
    if (++s_fpu_repeat > 1) { c->pc += 2; s_fpu_repeat = 0; }
}

} // namespace

extern "C" uint32_t dc_fpu_exception_count(void) { return s_fpu_exc; }

extern "C" void dc_crash_frame_tick(void) {
    s_last_frame_ms = timer_ms_gettime64();
    s_frames++;
}

extern "C" void dc_crash_install(void) {
    irq_set_handler(EXC_UNHANDLED_EXC, on_unhandled, nullptr);
    irq_set_handler(EXC_DOUBLE_FAULT, on_double, nullptr);
    irq_set_handler(EXC_FPU, on_fpu, nullptr);
    /* DN for this thread and for GCC's FPSCR mode-switch values (__fpscr_values), which double
     * arithmetic loads into FPSCR. New threads still start at 0: on_fpu fixes those on first use. */
    __builtin_sh_set_fpscr(__builtin_sh_get_fpscr() | FPSCR_DN);
    assert_set_handler(on_assert);
    kthread_attr_t attr{};
    attr.create_detached = 1;
    attr.stack_size = 8192;
    attr.prio = 2;   /* above every game thread, so it runs even if one of them spins */
    attr.label = "HANG_WATCH";
    thd_create_ex(&attr, hang_watch, nullptr);
}
