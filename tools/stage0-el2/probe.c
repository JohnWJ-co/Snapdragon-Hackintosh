// SPDX-License-Identifier: BSD-2-Clause
// Steps E1a and E1b: a stand-in kernel. MMU off, screen only. It reports the state DarwinBoot-EL2 hands over,
// proves that exceptions and the timer work at this level, runs for a while and restarts the machine once.
// Boot arguments: x1e-el2=1 (EL2 expected, else EL1), probe-seconds=N (90), probe-hold=N (result 40, exception 60),
// probe-more=1 for E1b: the timer interrupt through the GIC, then CPUs 1, 4 and 8 started one at a time.
// probe-pace=N: before each step of E1b that could reset the machine, name it at the top right and wait N seconds.
// It touches no device but the frame buffer and, in E1b, the GIC. It never reads CNTPOFF_EL2, which resets this chip.
typedef unsigned char u8; typedef unsigned int u32; typedef unsigned long u64;
typedef u64 UINT64;
#define STATIC static
#define CONST const
#include "DiagFont.h"
static const u64 mDiagFont[] = GLYPH_FONT;

#define RD(r) ({ u64 v_; __asm__ volatile("mrs %0, " #r : "=r"(v_)); v_; })
#define WR(r, x) __asm__ volatile("msr " #r ", %0\n isb" :: "r"((u64)(x)))
#define PSCI_SYSTEM_RESET 0x84000009u
#define BRK_PLANNED 0xE1A
enum { WHITE = 0xFFFFFFFF, GREY = 0xFFA0A0A0, GREEN = 0xFF40FF40, RED = 0xFFFF4040, YELLOW = 0xFFFFE040, BLACK = 0xFF000000 };

extern __attribute__((visibility("hidden"))) char vectors[], _start[], secondary[];
static volatile u32 *fb; static u64 stride, width, height, el, freq, col, row, scale = 4;
static u32 ink = WHITE, paper = BLACK;
static volatile u64 planned, in_exception; static u64 failures, hold; static u32 stage;

static u64 now(void) { __asm__ volatile("isb"); return RD(cntvct_el0); }
static void rest(u64 seconds) { u64 t = now(); while (now() - t < seconds * freq) {} }
static void fill(u64 x, u64 y, u64 w, u64 h, u32 c) {
    if (x + w > width || y + h > height) return;
    for (u64 j = y; j < y + h; j++) for (u64 i = x; i < x + w; i++) fb[j * stride + i] = c;
}
static void glyph(char ch, u64 x, u64 y, u64 s) {
    if (ch < 32 || ch > 126) ch = '?';
    u64 g = mDiagFont[ch - 32];
    fill(x, y, 6 * s, 14 * s, paper);
    for (u64 j = 0; j < 12; j++) {
        u64 bits = j < 6 ? (g >> 32) >> (j * 5) : (g & 0xFFFFFFFFul) >> ((j - 6) * 5);
        for (u64 i = 0; i < 5; i++) if (bits >> i & 1) fill(x + i * s, y + j * s, s, s, ink);
    }
}
static void ch(char c) {
    if (c == '\n' || (col + 1) * 6 * scale > width) { col = 0; row++; }
    if (c == '\n') return;
    glyph(c, col++ * 6 * scale, row * 14 * scale, scale);
}
static void str(const char *s) { while (*s) ch(*s++); }
static void dec(u64 n) { char b[20]; int i = 0; do b[i++] = '0' + n % 10; while (n /= 10); while (i) ch(b[--i]); }
static void hex(u64 n) { str("0x"); for (int i = 60; i >= 0; i -= 4) { u64 d = n >> i & 15; ch(d < 10 ? '0' + d : 'a' + d - 10); } }
static void reg(const char *name, u64 v) {              // two on a line
    u64 start = col ? 61 : 0; col = start; ink = GREY; str(name); col = start + 18; ink = WHITE; hex(v);
    if (start) ch('\n');
}
static void line(void) { if (col) ch('\n'); ink = WHITE; }
static void big(const char *s, u32 c) { ink = c; for (u64 x = 0; *s; s++, x += 72) glyph(*s, x, height - 200, 12); ink = WHITE; }
static u64 more;                                        // E1b
static void step(u32 n, const char *what) { stage = n; line(); if (more && (n == 2 || n == 4)) return;     /* saves room */ ink = YELLOW; dec(n); ch(' '); str(what); line(); }
static int quiet;                                       // only failures are printed
static int check(int ok, const char *what) {
    if (ok && quiet) return ok;
    line(); ink = ok ? GREEN : RED; str(ok ? "  ok    " : "  WRONG "); ink = WHITE; str(what); ch(' ');
    if (!ok) failures++;
    return ok;
}
static u64 option(const char *args, const char *name, u64 otherwise) {
    for (const char *p = args; *p; p++) {
        if (p != args && p[-1] != ' ') continue;
        u64 i = 0; while (name[i] && p[i] == name[i]) i++;
        if (name[i] || p[i] != '=') continue;
        u64 v = 0; for (i++; p[i] >= '0' && p[i] <= '9'; i++) v = v * 10 + p[i] - '0';
        return v;
    }
    return otherwise;
}
static u64 pace;
static void mark(const char *what, u64 n) {
    if (!pace) return;
    u64 r = row, c = col; u32 i = ink; row = 0; col = 78; ink = YELLOW; str("> "); str(what);
    if (n) { ch(' '); dec(n); }
    while (col < 120) ch(' ');
    row = r; col = c; ink = i; rest(pace);
}
static u64 smc(u64 id, u64 a, u64 b, u64 c) {
    register u64 x0 __asm__("x0") = id; register u64 x1 __asm__("x1") = a; register u64 x2 __asm__("x2") = b; register u64 x3 __asm__("x3") = c;
    __asm__ volatile("dsb sy\n smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    return x0;
}
static u64 reset(void) { return smc(PSCI_SYSTEM_RESET, 0, 0, 0); }
// Leaves the screen up for `seconds`, then asks the firmware for one restart.
static __attribute__((noreturn)) void finish(u64 seconds) {
    line();
    u64 at = row;
    for (u64 s = seconds; s; s--) { row = at; col = 0; str("Restarting in "); dec(s); str(" s.  "); rest(1); }
    row = at; col = 0; str("Restart requested.   ");
    u64 r = reset();
    line(); ink = RED; str("The firmware refused the restart: "); hex(r); str("  Hold the power button.");
    for (;;) __asm__ volatile("wfi");
}

// ---- E1b: interrupts. Addresses from the machine's device tree; fixed instructions, so that the harness can follow them.
#define GICD 0x17000000ul
#define GICR 0x17080000ul
static u32 r32(u64 a) { u32 v; __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a)); return v; }
static u64 r64(u64 a) { u64 v; __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(a)); return v; }
static void w32(u64 a, u32 v) { __asm__ volatile("str %w0, [%1]\n dsb sy" :: "r"(v), "r"(a) : "memory"); }
static volatile u64 irq_want, irq_got, irq_other, irq_last; static u64 sgi;
static void timer(u64 tval, u64 ctl) { if (el == 2) { WR(S3_4_C14_C2_0, tval); WR(S3_4_C14_C2_1, ctl); } else { WR(cntv_tval_el0, tval); WR(cntv_ctl_el0, ctl); } }
static void on_irq(void) {
    u64 id = RD(S3_0_C12_C12_0) & 0xFFFFFF;                 // ICC_IAR1_EL1
    __asm__ volatile("dsb sy");
    if (id >= 1020 && id < 1024) return;
    if (id == irq_want) { timer(0, 2); irq_got++; }
    else { irq_other++; irq_last = id; if (id < 32) w32(sgi + 0x180, 1u << id); else w32(GICD + 0x180 + id / 32 * 4, 1u << id % 32); }
    WR(S3_0_C12_C12_1, id);                                 // ICC_EOIR1_EL1
}
static int gic_wait(u64 a, u32 bit) { u64 t = now(); while (r32(a) & bit) if (now() - t > freq) return 0; return 1; }
static void interrupts(void) {
    u64 mpidr = RD(mpidr_el1), aff = (mpidr & 0xFFFFFF) | (mpidr >> 32 & 0xFF) << 24, rd = 0, typer = 0; u32 ctlr, waker;
    mark("read GICD_CTLR", 0); ctlr = r32(GICD); mark("read GICR_TYPER", 0);
    for (u64 i = 0; i < 12 && !rd; i++) if ((typer = r64(GICR + i * 0x40000 + 8)) >> 32 == aff) rd = GICR + i * 0x40000;
    if (!rd) { check(0, "this CPU's redistributor was not found"); return; }
    mark("read GICR_WAKER", 0); sgi = rd + 0x10000; waker = r32(rd + 0x14); irq_want = el == 2 ? 26 : 27; u32 bit = 1u << irq_want;
    mark("ICC_SRE", 0);
    if (el == 2) {
        u64 sre = RD(S3_4_C12_C9_5); WR(S3_4_C12_C9_5, sre | 9);
        reg("ICC_SRE_EL2", sre); reg("ICH_HCR_EL2", RD(S3_4_C12_C11_0)); reg("ICH_VTR_EL2", RD(S3_4_C12_C11_1));
    } else { u64 sre = RD(S3_0_C12_C12_5); WR(S3_0_C12_C12_5, sre | 1); reg("ICC_SRE_EL1", sre); reg("ICC_CTLR_EL1", RD(S3_0_C12_C12_4)); reg("ICC_PMR_EL1", RD(S3_0_C4_C6_0)); }
    reg("GICD_CTLR", ctlr); reg("GICR_TYPER", typer); reg("GICR_WAKER", waker);
    int ok = 1;
    if (waker & 2) { mark("write GICR_WAKER", 0); w32(rd + 0x14, waker & ~2u); ok &= gic_wait(rd + 0x14, 4); }
    mark("write GICR_ICENABLER0", 0); w32(sgi + 0x180, bit); ok &= gic_wait(rd, 8);                                               // off while it is set up
    mark("write GICR_IGROUPR0", 0); w32(sgi + 0x80, r32(sgi + 0x80) | bit);                      // IGRPMODR0 belongs to the secure world
    mark("write GICR_IPRIORITYR", 0);
    u64 p = sgi + 0x400 + (irq_want & ~3ul), s = (irq_want & 3) * 8; w32(p, (r32(p) & ~(0xFFu << s)) | 0xA0u << s);
    mark("write GICR_ICPENDR0", 0); w32(sgi + 0x280, bit);
    mark("write GICD_CTLR", 0);
    if (!(ctlr & 0x10)) { w32(GICD, 0); ok &= gic_wait(GICD, 1u << 31); w32(GICD, 0x10); ok &= gic_wait(GICD, 1u << 31); }
    w32(GICD, (ctlr & 0x7FFFFFFF) | 0x13); ok &= gic_wait(GICD, 1u << 31);
    mark("ICC_PMR, BPR1, CTLR, IGRPEN1", 0); WR(S3_0_C4_C6_0, 0xF0); WR(S3_0_C12_C12_3, 0); WR(S3_0_C12_C12_4, RD(S3_0_C12_C12_4) & ~2ul); WR(S3_0_C12_C12_7, 1);
    mark("write GICR_ISENABLER0", 0); w32(sgi + 0x100, bit);
    check(ok, "GIC set up");
    mark("take interrupts", 0);
    for (int i = 1; i <= 10; i++) {
        timer(freq / 20, 1);
        u64 t = now(); __asm__ volatile("msr daifclr, #2");
        while (irq_got < (u64)i && now() - t < freq) {}
        __asm__ volatile("msr daifset, #15"); timer(0, 2);
        if (irq_got != (u64)i) break;
    }
    w32(sgi + 0x180, bit); WR(S3_0_C12_C12_7, 0);
    check(irq_got == 10, "timer interrupt"); dec(irq_want); str(" arrived "); dec(irq_got); str(" of 10 times");
    if (irq_other) { str(", others "); dec(irq_other); str(", last "); dec(irq_last); }
}

// ---- E1b: other CPUs. The offsets are used by `secondary` in entry.S.
struct other { u64 state, unused, daif, spsel, el, mpidr, hcr, sctlr, cptr, cnthctl, mdcr, sre, esr, elr; };
static struct other others[3] __attribute__((aligned(64)));
static void other_cpu(int slot, u64 n, u64 mpidr) {
    volatile struct other *o = &others[slot]; u64 t;
    mark("CPU_ON: CPU", n); t = now();
    u64 r = smc(0xC4000003, mpidr, (u64)secondary, (u64)o);                                     // PSCI CPU_ON
    while (!r && !o->state && now() - t < 2 * freq) {}
    int good = !r && o->state == 1 && o->el >> 2 == el && (o->mpidr & 0xFF00FFFFFFul) == mpidr && !(o->sctlr & 5);
    check(good, "CPU"); dec(n);
    if (r) { str(" was refused: "); hex(r); return; }
    if (!o->state) { str(" did not report"); return; }
    str(": EL"); dec(o->el >> 2); str(", MPIDR "); hex(o->mpidr); str(", DAIF "); dec(o->daif >> 6); str(", SPSel "); dec(o->spsel);
    line();
    if (o->state == 2 || o->esr) { reg("  ESR", o->esr); reg("  ELR - _start", o->elr - (u64)_start); }
    if (el == 2) { reg("  HCR_EL2", o->hcr); reg("  SCTLR_EL2", o->sctlr); reg("  CPTR_EL2", o->cptr); reg("  CNTHCTL_EL2", o->cnthctl); reg("  MDCR_EL2", o->mdcr); reg("  ICC_SRE_EL2", o->sre); }
    else { reg("  SCTLR_EL1", o->sctlr); reg("  CPACR_EL1", o->cptr); }
}

__attribute__((visibility("hidden"))) void on_exception(u64 slot, u64 *regs) {
    if (slot == 5 && irq_want) { on_irq(); return; }
    u64 esr = el == 2 ? RD(esr_el2) : RD(esr_el1), elr = el == 2 ? RD(elr_el2) : RD(elr_el1);
    if (planned && slot == 4 && esr >> 26 == 0x3C && (esr & 0xFFFF) == BRK_PLANNED) {
        planned = 0;
        if (el == 2) WR(elr_el2, elr + 4); else WR(elr_el1, elr + 4);
        return;
    }
    if (in_exception++) { fill(0, 0, width, 100, RED); rest(20); reset(); for (;;) __asm__ volatile("wfi"); }
    paper = 0xFF600000; line();
    str("EXCEPTION in stage "); dec(stage); str(", vector "); dec(slot); line();
    reg("ESR", esr); reg("ELR", elr); reg("ELR - _start", elr - (u64)_start); reg("FAR", el == 2 ? RD(far_el2) : RD(far_el1));
    reg("SPSR", el == 2 ? RD(spsr_el2) : RD(spsr_el1)); reg("LR", regs[30]);
    big("RESULT: EXCEPTION", RED);
    finish(hold ? hold : 60);
}

// One second on the timer this level owns: CNTHP in EL2, CNTV in EL1. Its interrupt stays masked.
static int timer_second(void) {
    u64 t = now(), c;
    if (el == 2) { WR(S3_4_C14_C2_0, freq); WR(S3_4_C14_C2_1, 3); } else { WR(cntv_tval_el0, freq); WR(cntv_ctl_el0, 3); }
    do { __asm__ volatile("isb"); c = el == 2 ? RD(S3_4_C14_C2_1) : RD(cntv_ctl_el0); } while (!(c & 4) && now() - t < 3 * freq);
    t = now() - t;
    if (el == 2) WR(S3_4_C14_C2_1, 2); else WR(cntv_ctl_el0, 2);
    return (c & 4) && t >= freq - freq / 100 && t < freq + freq / 100;
}

__attribute__((visibility("hidden"))) void probe_main(const u8 *args, u64 spsel) {
    const u64 *video = (const u64 *)(args + 0x28); const char *cmd = (const char *)(args + 0x6C);
    u64 t0 = now(), seconds = option(cmd, "probe-seconds", 90), want = option(cmd, "x1e-el2", 0) == 1 ? 2 : 1;
    hold = option(cmd, "probe-hold", 0); more = option(cmd, "probe-more", 0); pace = option(cmd, "probe-pace", 0); el = RD(CurrentEL) >> 2 & 3; freq = RD(cntfrq_el0);
    fb = (volatile u32 *)video[0]; stride = video[2] / 4; width = video[3]; height = video[4];
    if (!freq) freq = 19200000;
    if (el == 2) WR(vbar_el2, vectors); else WR(vbar_el1, vectors);
    if (!fb || width < 1024 || height < 768) { rest(5); reset(); for (;;) __asm__ volatile("wfi"); }
    if (width < 2928) scale = 2;
    fill(0, 0, width, height, BLACK);

    str("DARWINBOOT-EL2 PROBE  build " BUILD_ID "  started "); dec(t0 / freq); str(" s after power-on"); line();
    step(1, "level");
    check(el == want, "running in EL"); dec(el); str(", wanted EL"); dec(want);

    step(2, "exceptions");
    planned = 1;
    __asm__ volatile("brk %0" :: "i"(BRK_PLANNED) : "memory");
    check(!planned, "a planned brk was caught and returned from");

    step(3, "registers");
    quiet = more;                                           // E1a has shown the rest; E1b needs the room
    if (!more) {
    reg("MIDR_EL1", RD(midr_el1)); reg("MPIDR_EL1", RD(mpidr_el1));
    reg("SPSel (loader)", spsel); reg("DAIF", RD(daif));
    reg("CNTFRQ_EL0", freq); reg("ISR_EL1", RD(isr_el1));
    reg("ID_AA64PFR0", RD(id_aa64pfr0_el1)); reg("ID_AA64MMFR0", RD(id_aa64mmfr0_el1));
    reg("ID_AA64MMFR1", RD(id_aa64mmfr1_el1)); reg("ID_AA64MMFR2", RD(id_aa64mmfr2_el1));
    reg("ID_AA64ISAR1", RD(id_aa64isar1_el1)); reg("ID_AA64ISAR2", RD(S3_0_C0_C6_2));
    }
    if (el == 2) {
        u64 hcr = RD(hcr_el2), sctlr = RD(sctlr_el2);
        reg("HCR_EL2", hcr); reg("SCTLR_EL2", sctlr);
        if (!more) { reg("CPTR_EL2", RD(cptr_el2)); reg("CNTHCTL_EL2", RD(cnthctl_el2)); reg("MDCR_EL2", RD(mdcr_el2)); }
        check(hcr >> 34 & 1, "E2H = 1"); check(hcr >> 27 & 1, "TGE = 1"); check(!(hcr & 1), "VM = 0");
        check(!(sctlr & 5), "MMU and data cache off");
        check(RD(vbar_el1) == (u64)vectors, "EL1 register names reach the EL2 registers");
    } else {
        u64 sctlr = RD(sctlr_el1);
        reg("SCTLR_EL1", sctlr);
        check(!(sctlr & 5), "MMU and data cache off");
    }

    quiet = 0;

    step(4, "timer");
    check(timer_second(), el == 2 ? "CNTHP expired after 1 s" : "CNTV expired after 1 s");

    if (more) {
        step(5, "interrupts"); interrupts();
        step(6, "other CPUs"); other_cpu(0, 1, 0x100); other_cpu(1, 4, 0x10000); other_cpu(2, 8, 0x20000);
    }

    if (seconds) step(more ? 7 : 5, "staying up");
    u64 at = row, good = 0; t0 = now();
    for (u64 s = 1; s <= seconds; s++) { good += timer_second(); row = at; col = 0; str("  second "); dec(s); str(" of "); dec(seconds); str(", timer on time "); dec(good); ch(' '); }
    t0 = now() - t0;
    if (seconds) { check(good == seconds, "the timer was on time every second, total "); dec(t0 / freq); str(" s, ISR_EL1 "); hex(RD(isr_el1)); }

    stage = 9; line(); if (more) { u64 p = pace; pace = pace ? 1 : 0; mark("finished", 0); pace = p; }
    big(failures ? "RESULT: FAIL" : el == 2 ? "RESULT: PASS (EL2)" : "RESULT: PASS (EL1)", failures ? RED : GREEN);
    finish(hold ? hold : 40);
}
