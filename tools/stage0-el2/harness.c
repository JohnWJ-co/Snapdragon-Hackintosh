// SPDX-License-Identifier: BSD-2-Clause
// Runs darwinboot-el2.efi and the kernel it loads on this ARM64 Linux host, against a small fake UEFI.
// All code runs in EL0. System registers, exceptions, timers and SMC trap and are emulated for EL1 or EL2.
// The run fails on anything that would be wrong on the machine: PSCI CPU_OFF (reset the target on 2026-12-24), an EL2 register used in EL1, HCR_EL2 changed while the
// MMU is on, CNTPOFF_EL2, an unknown register or SMC, a boot service after ExitBootServices.
// Not emulated: alignment faults of MMU-off memory, caches, and the real switch to EL2.
// usage: harness <efi> <folder with the files> <load options> <1|2: level after ExitBootServices> <screen.ppm>
// V1: with x1e-monitor=1 the loader puts the EL2 monitor into reserved memory (MON) and jumps to it. DUMP then stops at the monitor's first
// instruction and writes both: the kernel's window to $DUMP, the monitor to $DUMP.monitor. The monitor itself only runs in QEMU (qemu-run.py --monitor).
// environment: STALE=1 first ExitBootServices fails; SMALL=1 not enough free memory; REFUSE=1 the restart call returns;
//              FAULT=1 reading MDCR_EL2 raises an undefined-instruction exception; LIMIT=seconds
// E1b: a small GICv3 (one distributor, 12 redistributors) answers at its real address, the timer interrupt is delivered
// only if everything on its path is enabled, and CPU_ON starts the kernel's entry in a second thread with its own registers.
//              NOIRQ=1 the interrupt never comes; STRAY=1 another one comes first; NOCPU=1 CPU_ON is refused;
//              CPUEL=1 other CPUs start in EL1; CPUFAULT=1 ICC_SRE_EL2 is undefined there; CPUDEAD=1 they never report;
//              ASLEEP=1 the redistributor sleeps and the distributor is off
// E2: KERNEL=<link address of arm_init> runs a real XNU as far as the instruction that turns its MMU on, with left-over values in every EL2
// register, then walks its page tables. With RESET=<link address of reset_vector> it goes on to enter the kernel as CPU 4 and as CPU 1,
// with the register values measured on the target (2026-12-24), and checks what the entry made of them.
// DUMP=<file> only writes the memory as the loader hands it to the kernel, and prints the entry address and x0 (for qemu-run.py).
#define _GNU_SOURCE
#include <efi.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#define S(op1, n, m, op2) ((op1) << 11 | (n) << 7 | (m) << 3 | (op2))
enum { CURRENTEL = S(0,4,2,2), SPSEL = S(0,4,2,0), DAIF = S(3,4,2,1), SCTLR = S(4,1,0,0), HCR = S(4,1,1,0), MDCR = S(4,1,1,1), CPTR = S(4,1,1,2),
       CNTHCTL = S(4,14,1,0), HP_TVAL = S(4,14,2,0), HP_CTL = S(4,14,2,1), HV_CTL = S(4,14,3,1), V_TVAL = S(3,14,3,0), V_CTL = S(3,14,3,1),
       ICC_SRE = S(4,12,9,5), ICC_SRE1 = S(0,12,12,5), ICH_HCR = S(4,12,11,0), ICH_VTR = S(4,12,11,1), PMR = S(0,4,6,0), BPR1 = S(0,12,12,3), ICC_CTLR = S(0,12,12,4),
       IGRPEN1 = S(0,12,12,7), IAR1 = S(0,12,12,0), EOIR1 = S(0,12,12,1), MPIDR = S(0,0,0,5), CPACR = S(0,1,0,2),
       VBAR = S(4,12,0,0), ESR = S(4,5,2,0), ELR = S(4,4,0,1), SPSR = S(4,4,0,0), FAR_ = S(4,6,0,0), TCR = S(4,2,0,2), ISR = S(0,12,1,0), CNTPOFF = S(4,14,0,6) };
#define KEY(i) S(0, 2, 1 + (i) / 4, (i) % 4)        /* pointer authentication: APIA, APIB, APDA, APDB, APGA, low and high half each. Every core has to have the same ones */
#define EL1(r) ((r) & 0x7FF)                       /* the same register's EL1 name */
#define PA 0x900000000ull
#define MON 0x8F0000000ull
enum { MON_SIZE_MIN = 0x26000, MON_SIZE_MAX = 0x100000 }; static int monitor; static UINT64 mon_size = MON_SIZE_MIN;
static __thread UINT64 reg[1 << 14], due[2]; static __thread int el = 1, cpu; static UINT64 window_pages = 320 * 256; static int after, exited, resets, refuse, fault;
static UINT64 used; static UINT8 *img; static UINT32 img_size; static UINT32 *screen; static const char *ppm, *dir; static UINT64 taken;
enum { W = 2944, H = 1840, STRIDE = 3072 };

static void dump(void) {
    FILE *f = fopen(ppm, "wb"); fprintf(f, "P6 %d %d 255\n", W, H); static UINT8 line[W * 3];
    for (int y = 0; y < H; y++) { for (int x = 0; x < W; x++) { UINT32 p = screen[y * STRIDE + x]; line[3 * x] = p >> 16; line[3 * x + 1] = p >> 8; line[3 * x + 2] = p; } fwrite(line, 1, sizeof line, f); }
    fclose(f);
}
static int irqs, cpus;
static void end(int code, const char *m) { printf("\n%s: %s (level EL%d, exceptions %llu, restart calls %d, interrupts %d, other CPUs %d)\n", code ? "HARNESS FAIL" : "HARNESS END", m, el, (unsigned long long)taken, resets, irqs, cpus); fflush(stdout); dump(); _exit(code); }
static void where(ucontext_t *u) { UINT64 pc = u->uc_mcontext.pc; printf("\n[pc %s+0x%llx]", pc - (UINT64)img < img_size ? "loader" : "window", (unsigned long long)(pc - (UINT64)img < img_size ? pc - (UINT64)img : pc - PA)); }
#define GICD 0x17000000ull
#define GICR 0x17080000ull
enum { RATE = 0x40000 };
static UINT32 dctlr = 0x12, waker, group, enabled, prio26[2] = { 0xFFFFFFFF, 0xFFFFFFFF }; static int active = 1023, stray; static volatile UINT64 on[12];
static int number(UINT64 mpidr) { UINT64 c = mpidr >> 16 & 255, n = mpidr >> 8 & 255; return mpidr & 255 || c > 2 || n > 3 || mpidr >> 24 & 0xFFFFFFFF7Full ? -1 : c * 4 + n; }
// Loads and stores to the GIC. Anything the probe is not supposed to touch fails the run.
static int mmio(ucontext_t *u, UINT64 a) {
    if (!exited || a < GICD || a >= GICR + 12 * RATE) return 0;
    UINT32 op = *(UINT32 *)u->uc_mcontext.pc; UINT64 *r = (UINT64 *)u->uc_mcontext.regs, v = (op & 31) == 31 ? 0 : r[op & 31]; int size = op >> 30 == 3 ? 8 : 4, load = op >> 22 & 1;
    if ((op & 0xBFBFFC00) != 0xB9000000 || a % size) { where(u); printf("[op %08x at 0x%llx]", op, (unsigned long long)a); end(1, "GIC access of a kind the harness does not know"); }
    UINT64 out = 0; UINT32 *w = 0, clear = 0;
    if (a == GICD) w = &dctlr;
    else if (a >= GICD + 0x180 && a < GICD + 0x200 && !load) { if (stray == 40 && v == 1u << 8 && a == GICD + 0x184) stray = -1; goto done; }
    else if (a >= GICR) { UINT64 n = (a - GICR) / RATE, o = (a - GICR) % RATE;
        if (o == 8 && load && size == 8) { out = (UINT64)(n / 4 << 16 | n % 4 << 8) << 32 | n << 8 | (n == 11) << 4; goto done; }
        if (n != 0) { where(u); end(1, "another CPU's redistributor"); }
        switch (o) { case 0: goto done; case 0x14: w = &waker; break; case 0x10080: w = &group; break; case 0x10100: if (load) end(1, "read of ISENABLER"); enabled |= v; goto done;
            case 0x10180: if (load) end(1, "read of ICENABLER"); enabled &= ~v; goto done; case 0x10280: goto done; case 0x10418: w = &prio26[0]; break; default: clear = 1; } }
    else clear = 1;
    if (clear || size != 4) { where(u); printf("[0x%llx]", (unsigned long long)a); end(1, "GIC register the harness does not know"); }
    if (load) out = *w; else { *w = v; if (w == &waker) *w = v & 2 ? 6 : 0; printf("[gic %05llx = 0x%x]", (unsigned long long)(a - GICD), (UINT32)v); }
done:
    if (load && (op & 31) != 31) r[op & 31] = out;
    u->uc_mcontext.pc += 4; return 1;
}
static UINT64 kernel, reset_va;
enum { CNTVOFF = S(4,14,0,3), HSTR = S(4,1,1,3), PMCR = S(3,9,12,0), P_CTL02 = S(5,14,2,1), V_CTL02 = S(5,14,3,1), TPIDRRO = S(3,13,0,3), TTBR0 = S(4,2,0,0), TTBR1 = S(4,2,0,1), MAIR = S(4,10,2,0), OSLAR = S(0,1,0,4),
       VTTBR = S(4,2,1,0), MDSCR = S(0,0,2,2), AP1R0 = S(0,12,9,0), PMCNTENSET = S(3,9,12,1), PMINTENSET = S(0,9,14,1), PMCNTENCLR = S(3,9,12,2), PMINTENCLR = S(0,9,14,2), PMOVSCLR = S(3,9,12,3) };
static const struct { int r; const char *name; UINT64 want, cpu1, cpu4; } host[] = {   /* what the kernel's entry must leave; what CPU 1 and CPU 4 arrive with */
    { HCR, "HCR_EL2", 0x488000000, 0x1488000038, 0x80000000 }, { CPTR, "CPTR_EL2", 0x300000, 0x300000, 0 }, { CNTHCTL, "CNTHCTL_EL2", 3, 0xf53, 0 }, { MDCR, "MDCR_EL2", 12, 0x88a4e6c, 0xc },
    { CNTVOFF, "CNTVOFF_EL2", 0, 0x1234, 0x1234 }, { HSTR, "HSTR_EL2", 0, 0xffff, 0xffff }, { HP_CTL, "CNTHP_CTL_EL2", 0, 1, 1 }, { HV_CTL, "CNTHV_CTL_EL2", 0, 1, 1 }, { P_CTL02, "CNTP_CTL_EL02", 0, 1, 1 },
    { V_CTL02, "CNTV_CTL_EL02", 0, 1, 1 }, { ICC_SRE, "ICC_SRE_EL2", 15, 15, 15 }, { ICH_HCR, "ICH_HCR_EL2", 0, 0x5805, 0x5805 },
    { VTTBR, "VTTBR_EL2", 0, 0x10080001000, 0 }, { MDSCR, "MDSCR_EL1", 0, 0xa001, 0 }, { AP1R0, "ICC_AP1R0_EL1", 0, 1, 0 }, { IGRPEN1, "ICC_IGRPEN1_EL1", 0, 1, 0 },   /* from here on: other CPUs only, made-up left-overs */
    { PMCNTENSET, "PMCNTENSET_EL0", 0, 0x80000001, 0 }, { PMINTENSET, "PMINTENSET_EL1", 0, 1, 0 } };
static void host_state(const char *who) {
    int bad = 0; for (unsigned i = 0; i < (strcmp(who, "CPU 0") ? sizeof host / sizeof *host : 12); i++) if (reg[host[i].r] != host[i].want) { bad = 1; printf("\n%s: %s is 0x%llx, must be 0x%llx", who, host[i].name, (unsigned long long)reg[host[i].r], (unsigned long long)host[i].want); }
    static UINT64 boot[10]; for (int i = 0; i < 10; i++) { UINT64 v = reg[KEY(i)]; if (!cpu) boot[i] = v; else if (v != boot[i]) { bad = 1; printf("\n%s: pointer key %d is 0x%llx, CPU 0 has 0x%llx", who, i, (unsigned long long)v, (unsigned long long)boot[i]); } }
    if (reg[DAIF] != 0x3C0) { bad = 1; printf("\n%s: DAIF is 0x%llx", who, (unsigned long long)reg[DAIF]); }
    printf("\n[%s: EL2 host registers %s]", who, bad ? "WRONG" : "complete"); if (bad) end(1, "kernel entry");
}
static UINT64 walk(UINT64 va) {                                                       /* 4K pages, through the tables the kernel has just built */
    int high = va >> 63, size = 64 - (reg[TCR] >> (high ? 16 : 0) & 63), level = 4 - (size - 12 + 8) / 9; UINT64 t = reg[high ? TTBR1 : TTBR0] & 0xFFFFFFFFF000ull;
    if ((reg[TCR] >> (high ? 30 : 14) & 3) != (high ? 2 : 0)) end(1, "TCR does not say 4K pages"); if (size < 64 && (high ? ~va : va) >> size) end(1, "address outside the TCR range");
    for (;; level++) { int s = 39 - 9 * level; UINT64 i = level == 4 - (size - 12 + 8) / 9 ? va >> s & ((1ull << (size - s)) - 1) : va >> s & 511, e = ((UINT64 *)t)[i];
        if (!(e & 1)) { printf("[no entry for 0x%llx at level %d]", (unsigned long long)va, level); end(1, "page table walk"); }
        if (level == 3 || !(e & 2)) return (e & 0xFFFFFFFFF000ull & ~((1ull << s) - 1)) | (va & ((1ull << s) - 1)); t = e & 0xFFFFFFFFF000ull; }
}
static UINT64 ticks(void) { UINT64 v; __asm__ volatile("isb\nmrs %0, cntvct_el0" : "=r"(v)); return v; }
static void raise_(ucontext_t *u, UINT64 esr, UINT64 far) {
    int e = el == 2 ? 0 : 1; UINT64 v = reg[e ? EL1(VBAR) : VBAR];
    if (!exited || !v) { where(u); end(1, "exception before the kernel installed its vectors"); }
    if (v & 2047) end(1, "vector base not 2 KiB aligned");
#define E(r) reg[e ? EL1(r) : (r)]
    E(ESR) = esr; E(FAR_) = far; E(ELR) = u->uc_mcontext.pc; E(SPSR) = reg[DAIF] | (el << 2) | 1; u->uc_mcontext.pc = v + 0x200; taken++;
}
struct start { int cpu; UINT64 entry, context; int el; };
static void *other(void *p); static void start_as(int n) { static UINT64 entry; if (!entry) entry = reset_va; static struct start s[12]; s[n] = (struct start){ n, entry, 0, 2 }; pthread_t t; if (pthread_create(&t, 0, other, &s[n])) end(1, "thread"); }
static void mmu_on(ucontext_t *u) {                                                   /* CPU 0 is about to run on its own tables */
    UINT64 pc = u->uc_mcontext.pc, lr = u->uc_mcontext.regs[30], slide = lr - kernel;
    host_state("CPU 0"); if (walk(pc) != pc) end(1, "the running code is not mapped 1:1"); UINT64 init = walk(lr), vectors = walk(reg[VBAR]);
    printf("[MMU on: slide 0x%llx, arm_init 0x%llx -> 0x%llx, vectors -> 0x%llx, TCR 0x%llx]", (unsigned long long)slide, (unsigned long long)lr, (unsigned long long)init, (unsigned long long)vectors, (unsigned long long)reg[TCR]);
    if (init - PA >= window_pages * 4096 || *(UINT32 *)init == 0xAAAAAAAA || vectors % 2048) end(1, "the kernel is not mapped"); if (!reset_va) end(0, "kernel reached MMU on");
    reset_va = walk(reset_va + slide); start_as(4); for (;;) pause();
}
static void *other(void *p) {
    struct start *s = p; cpu = s->cpu; el = s->el; stack_t ss = { .ss_sp = malloc(1 << 18), .ss_size = 1 << 18 }; sigaltstack(&ss, 0); sigset_t m; sigemptyset(&m); sigaddset(&m, SIGVTALRM); pthread_sigmask(SIG_SETMASK, &m, 0);   /* started from a handler */
    reg[SCTLR] = reg[EL1(SCTLR)] = 0x30C50830; reg[HCR] = 1ull << 31; reg[SPSEL] = 1; reg[DAIF] = 0x3C0; reg[ICC_SRE] = 0xF;
    if (getenv("CPUDEAD")) for (;;) pause();
    if (kernel) { reg[SCTLR] = 0x30000000; reg[DAIF] = 2 << 6; reg[PMCR] = 12 << 11; for (int i = 0; i < 10; i++) reg[KEY(i)] = cpu << 8 | i; for (unsigned i = 0; i < sizeof host / sizeof *host; i++) reg[host[i].r] = cpu == 1 ? host[i].cpu1 : host[i].cpu4; }
    ((void (*)(UINT64))s->entry)(s->context); end(1, "the entry of another CPU returned"); return 0;
}
static void onsig(int sig, siginfo_t *si, void *v) {
    ucontext_t *u = v; UINT64 *r = (UINT64 *)u->uc_mcontext.regs;
    if (sig == SIGALRM) end(refuse && resets ? 0 : 1, "time limit");
    if (sig == SIGVTALRM) {                         /* would the timer interrupt be taken now? */
        int e2 = el == 2, id = e2 ? 26 : 27, t = e2 ? 0 : 1; UINT64 ctl = reg[e2 ? HP_CTL : V_CTL], v = reg[e2 ? VBAR : EL1(VBAR)];
        if (cpu || !exited || reg[DAIF] & 0x80 || active != 1023 || !(reg[IGRPEN1] & 1) || (dctlr & 0x12) != 0x12 || waker || getenv("NOIRQ")) return;
        if (stray == 40) active = 40;
        else if ((ctl & 3) == 1 && ticks() >= due[t] && group >> id & 1 && enabled >> id & 1 && (prio26[0] >> (id & 3) * 8 & 255) < reg[PMR]) active = id;
        else return;
        if (e2 && !(reg[ICC_SRE] & 1)) end(1, "interrupt without ICC_SRE_EL2.SRE");
        reg[e2 ? ELR : EL1(ELR)] = u->uc_mcontext.pc; reg[e2 ? SPSR : EL1(SPSR)] = reg[DAIF] | el << 2 | 1; reg[DAIF] = 0x3C0; u->uc_mcontext.pc = v + 0x280; irqs++; return;
    }
    if (sig == SIGSEGV && mmio(u, (UINT64)si->si_addr)) return;
    if (kernel && cpu && sig == SIGSEGV) {                                             /* reset_vector has nothing to look the CPU up in yet: its entry code is done */
        char who[16]; snprintf(who, sizeof who, "CPU %d", cpu); host_state(who); if (!reg[VBAR]) end(1, "no vectors on the other CPU"); if (cpu == 1) end(0, "kernel reached MMU on, other CPUs enter correctly"); start_as(1); for (;;) pause(); }
    if (sig == SIGSEGV || sig == SIGBUS) { printf("\n[bad address %p]", si->si_addr); where(u); raise_(u, 0x96000005, (UINT64)si->si_addr); return; }
    if (getenv("DUMP") && exited && monitor && u->uc_mcontext.pc - MON < mon_size) {
        UINT64 *slot = (UINT64 *)r[0]; if (r[0] - MON >= mon_size || r[0] % 64) end(1, "monitor: x0 is not a slot"); if (el != 2 || reg[SCTLR] & 1) end(1, "monitor entered with the MMU on or not in EL2"); if (slot[0] - PA >= window_pages * 4096) end(1, "monitor: no kernel entry");
        UINT64 top = *(UINT64 *)(slot[1] + 0x20); char p[1024]; snprintf(p, sizeof p, "%s.monitor", getenv("DUMP")); FILE *f = fopen(getenv("DUMP"), "wb"), *g = fopen(p, "wb");
        if (!f || !g || fwrite((void *)used, 1, top - used, f) != top - used || fwrite((void *)MON, 1, mon_size, g) != mon_size || fclose(f) || fclose(g)) end(1, "dump");
        printf("\n[dump base=0x%llx size=0x%llx entry=0x%llx x0=0x%llx monitor=0x%llx]", (unsigned long long)used, (unsigned long long)(top - used), (unsigned long long)u->uc_mcontext.pc, (unsigned long long)r[0], MON); end(0, "memory written"); }
    if (getenv("DUMP") && exited && u->uc_mcontext.pc - PA < window_pages * 4096) {      /* the kernel's first privileged instruction; nothing has been changed yet */
        UINT64 top = *(UINT64 *)(r[0] + 0x20); FILE *f = fopen(getenv("DUMP"), "wb"); if (!f || fwrite((void *)used, 1, top - used, f) != top - used || fclose(f)) end(1, "dump");
        printf("\n[dump base=0x%llx size=0x%llx entry=0x%llx x0=0x%llx]", (unsigned long long)used, (unsigned long long)(top - used), (unsigned long long)u->uc_mcontext.pc, (unsigned long long)r[0]); end(0, "memory written"); }
    UINT32 op = *(UINT32 *)u->uc_mcontext.pc; UINT64 zero = 0, *t = (op & 31) == 31 ? &zero : &r[op & 31];
    if (sig == SIGTRAP) { raise_(u, 0xF2000000 | (op >> 5 & 0xFFFF), 0); return; }
    if ((op & ~31u) == 0x5A00) *t = 0x80000000 | (UINT64)(cpu / 4) << 16 | cpu % 4 << 8;       /* the marked MPIDR_EL1 read */
    else if (kernel && (op & ~31u) == 0x5A20) ;                                         /* the marked TPIDR_EL0 write: Linux keeps this thread's own data there */
    else if (kernel && op >> 12 == 6) { int id = op >> 5 & 127; if (id == (4 << 3)) *t = 0x1201201023111111; else if (id == (5 << 3)) *t = 6 << 8; else { where(u); printf("[ID register c0,c%d,%d]", id >> 3, id & 7); end(1, "ID register the harness does not know"); } }
    else if ((op & 0xFFD00000) == 0xd5100000) {         /* msr/mrs, op0 = 3 */
        int k = op >> 5 & 0x3FFF, read = op >> 21 & 1;
        if (k == CNTPOFF) { where(u); end(1, "CNTPOFF_EL2 resets this chip"); }
        if (k >> 11 == 4 && el != 2) { where(u); end(1, "EL2 register used in EL1"); }
        static const int vhe[] = { SCTLR, VBAR, ESR, ELR, SPSR, FAR_, TCR };                       /* EL1 names that mean EL2 */
        if (el == 2 && reg[HCR] >> 34 & 1) for (unsigned i = 0; i < sizeof vhe / sizeof *vhe; i++) if (k == EL1(vhe[i])) k = vhe[i];
        if (kernel) {
            if (!read && (k == PMCNTENCLR || k == PMINTENCLR || k == PMOVSCLR)) { if (k != PMOVSCLR) reg[k == PMCNTENCLR ? PMCNTENSET : PMINTENSET] &= ~*t; goto next; }
            static const int more[] = { VTTBR, MDSCR, AP1R0, CNTVOFF, HSTR, PMCR, P_CTL02, V_CTL02, TPIDRRO, TTBR0, TTBR1, MAIR, OSLAR }; int e2h = reg[HCR] >> 34 & 1, m = k >> 7 == 2 && (k >> 3 & 15) >= 1 && (k >> 3 & 15) <= 3;   /* pointer authentication keys */
            if (e2h && k == EL1(TTBR0)) k = TTBR0; if (e2h && k == EL1(TTBR1)) k = TTBR1; if (e2h && k == EL1(MAIR)) k = MAIR; if (e2h && k == CPACR) k = CPTR; if (e2h && k == EL1(CNTHCTL)) k = CNTHCTL;
            if (!e2h && (k >> 11 == 5 || (!read && (k == CPTR || k == CNTHCTL)))) { where(u); end(1, "needs E2H to be set first"); }
            if (k == HCR && !read && reg[DAIF] != 0x3C0) { where(u); end(1, "HCR_EL2 written with interrupts open"); }
            if (k == SCTLR && !read && *t & 1) mmu_on(u);
            for (unsigned i = 0; i < sizeof more / sizeof *more; i++) m |= k == more[i];
            if (k == ICH_HCR && !read) { reg[k] = *t; goto next; }
            if (m) { if (read) *t = reg[k]; else reg[k] = *t; goto next; }
        }
        if (cpu && k == ICC_SRE && getenv("CPUFAULT")) { raise_(u, 0x02000000, 0); return; }
        if (fault && k == MDCR) { raise_(u, 0x02000000, 0); return; }
        int known = 0; static const int ok[] = { SPSEL, DAIF, SCTLR, HCR, MDCR, CPTR, CNTHCTL, HP_TVAL, HP_CTL, HV_CTL, V_TVAL, V_CTL, VBAR, ESR, ELR, SPSR, FAR_, TCR, ISR, CURRENTEL, ICC_SRE, ICC_SRE1, ICH_HCR, ICH_VTR, PMR, BPR1, ICC_CTLR, IGRPEN1, IAR1, EOIR1, MPIDR, CPACR };
        for (unsigned i = 0; i < sizeof ok / sizeof *ok; i++) known |= k == ok[i] || (k == EL1(ok[i]) && ok[i] >> 11 == 4);
        if (!known) { where(u); printf("[op1=%d n=%d m=%d op2=%d]", k >> 11, k >> 7 & 15, k >> 3 & 15, k & 7); end(1, "register the harness does not know"); }
        if (read) {
            if (k == CURRENTEL) *t = el << 2;
            else if (k == HP_CTL || k == V_CTL) *t = reg[k] | (reg[k] & 1 && ticks() >= due[k == V_CTL]) << 2;
            else if (k == IAR1) *t = active;
            else *t = reg[k];
        } else {
            if (k == HCR && *t != reg[HCR] && reg[SCTLR] & 1) { where(u); end(1, "HCR_EL2 changed with the MMU on"); }
            if (k == SCTLR || k == HCR || k == EL1(SCTLR)) printf("[%s = 0x%llx]", k == HCR ? "HCR_EL2" : k == SCTLR ? "SCTLR_EL2" : "SCTLR_EL1", (unsigned long long)*t);
            if ((k == ICH_HCR || k == ICH_VTR) || k == IAR1 || k == MPIDR) { where(u); end(1, "write to a register that is only read"); }
            if (k == EOIR1) { if ((int)*t != active) end(1, "end of an interrupt that is not active"); if (active == 40 && stray == 40) end(1, "stray interrupt not switched off"); active = 1023; }
            if (k == HP_TVAL || k == V_TVAL) due[k == V_TVAL] = ticks() + (INT32)*t;
            reg[k] = *t;
        }
    } else if ((op & 0xFFFFF0FF) == 0xd50340df) reg[DAIF] |= (op >> 8 & 15) << 6;     /* msr daifset */
    else if ((op & 0xFFFFF0FF) == 0xd50340ff) reg[DAIF] &= ~((op >> 8 & 15) << 6);    /* msr daifclr */
    else if ((op & 0xFFFFF0FF) == 0xd50040bf) reg[SPSEL] = op >> 8 & 1;
    else if ((op & 0xFFF80000) == 0xd5080000) {                                        /* tlbi, ic */
        if ((op >> 16 & 7) == 4 && el != 2) { where(u); end(1, "EL2 maintenance in EL1"); }
    } else if (op == 0xd69f03e0) { u->uc_mcontext.pc = reg[el == 2 ? ELR : EL1(ELR)]; reg[DAIF] = reg[el == 2 ? SPSR : EL1(SPSR)] & 0x3C0; return; }
    else if (op == 0xd4000003 && exited && ((UINT32)r[0] == 0xC4000003 || (UINT32)r[0] == 0xC4000004 || (UINT32)r[0] == 0x84000002)) {
        if ((UINT32)r[0] == 0x84000002) {                                              /* CPU_OFF */
            end(1, "CPU_OFF resets the machine when it empties a cluster");
        } else {
            int n = number(r[1]); if (n < 1 || n > 11) { printf("[cpu 0x%llx]", (unsigned long long)r[1]); end(1, "PSCI call for a CPU that does not exist"); }
            if ((UINT32)r[0] == 0xC4000004) r[0] = !on[n];
            else if (getenv("NOCPU")) r[0] = -2;
            else if (on[n]) r[0] = -4;
            else { static struct start s[12]; s[n] = (struct start){ n, r[2], r[3], getenv("CPUEL") ? 1 : el }; on[n] = 1; cpus++; pthread_t t; if (pthread_create(&t, 0, other, &s[n])) end(1, "thread"); r[0] = 0; }
        }
    } else if (op == 0xd4000003) {
        if ((UINT32)r[0] != 0x84000009) { where(u); printf("[smc 0x%llx]", (unsigned long long)r[0]); end(1, "unexpected SMC"); }
        if (++resets > 1) end(1, "more than one restart call");
        if (!refuse) { end(0, "restart"); }
        r[0] = -1; alarm(2);
    } else { where(u); printf("[op %08x]", op); end(1, "undefined instruction"); }
next:
    u->uc_mcontext.pc += 4;
}

static EFI_LOADED_IMAGE li; static EFI_HANDLE HI = (EFI_HANDLE)0x1111, VOL = (EFI_HANDLE)0x2222; static EFI_BOOT_SERVICES bs;
static EFI_GUID g_li = LOADED_IMAGE_PROTOCOL, g_fs = SIMPLE_FILE_SYSTEM_PROTOCOL, g_gop = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
static EFI_GRAPHICS_OUTPUT_PROTOCOL gop; static EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE gm; static EFI_GRAPHICS_OUTPUT_MODE_INFORMATION gi;
static EFI_FILE file, root; static EFI_FILE_IO_INTERFACE fs; static FILE *fh; static UINTN key = 7; static EFI_EVENT_NOTIFY leaving; static void *leaving_context;
#define LIVE if (exited) end(1, "boot service after ExitBootServices")
static EFI_STATUS EFIAPI out(void *t, CHAR16 *s) { (void)t; LIVE; for (; *s; s++) if (*s != '\r') { putchar(*s < 128 ? *s : '?'); }
    return 0; }
static EFI_STATUS EFIAPI apool(EFI_MEMORY_TYPE t, UINTN n, VOID **p) { (void)t; LIVE; key++; *p = malloc(n); return 0; }
static EFI_STATUS EFIAPI fpool(VOID *p) { LIVE; key++; free(p); return 0; }
static void *map(UINT64 at, UINT64 n, int prot);
static EFI_STATUS EFIAPI apages(EFI_ALLOCATE_TYPE t, EFI_MEMORY_TYPE m, UINTN n, EFI_PHYSICAL_ADDRESS *a) { LIVE; key++;
    printf("[AllocatePages type %d mem %d 0x%llx + %llu pages]\n", t, m, (unsigned long long)*a, (unsigned long long)n);
    if (t == AllocateAnyPages && m == EfiReservedMemoryType && n * 4096 >= MON_SIZE_MIN && n * 4096 <= MON_SIZE_MAX && !monitor && !getenv("NOMON")) { monitor = 1; mon_size = n * 4096; *a = (UINT64)map(MON, mon_size, 7); memset((void *)MON, 0xAA, mon_size); return 0; }
    if (t != AllocateAddress || used || *a < PA || *a + n * 4096 > PA + window_pages * 4096) return EFI_NOT_FOUND; used = *a; return 0; }
static EFI_STATUS EFIAPI fpages(EFI_PHYSICAL_ADDRESS a, UINTN n) { (void)n; LIVE; key++; if (a == MON && monitor) { monitor = 0; return 0; } if (a != used) end(1, "wrong FreePages"); used = 0; return 0; }
static EFI_STATUS EFIAPI gmm(UINTN *n, EFI_MEMORY_DESCRIPTOR *m, UINTN *k, UINTN *d, UINT32 *v) { LIVE; *d = 48; *v = 1; if (*n < 96) { *n = 96; return EFI_BUFFER_TOO_SMALL; }
    memset(m, 0, 96); m->Type = EfiReservedMemoryType; m->PhysicalStart = 0x80000000; m->NumberOfPages = 1; m = (void *)((char *)m + 48);
    m->Type = EfiConventionalMemory; m->PhysicalStart = PA; m->NumberOfPages = window_pages; *n = 96; *k = key; return 0; }
static EFI_STATUS EFIAPI ebs(EFI_HANDLE h, UINTN k) { LIVE; if (h != HI) end(1, "ExitBootServices for another image");
    if (getenv("STALE") && after != 0 && !getenv("DONE")) { setenv("DONE", "1", 1); key++; puts("[ExitBootServices: stale key]"); return EFI_INVALID_PARAMETER; }
    if (k != key) return EFI_INVALID_PARAMETER;
    if (leaving) leaving(0, leaving_context);          /* still in EL1, as on the machine */
    /* Linux answers reads of MPIDR_EL1 itself, with a constant. Make that one instruction trap here instead. */
    for (UINT32 *w = (UINT32 *)used, *e = w + (64 << 10); used && !getenv("DUMP") && w < e; w++) if ((*w & ~31u) == 0xd53800a0) *w = 0x5A00 | (*w & 31);
    __builtin___clear_cache((char *)used, (char *)used + (256 << 10));
    if (kernel && !getenv("DUMP")) {      /* same for the ID registers, and for TPIDR_EL0, which this program needs itself */
        for (UINT32 *w = (UINT32 *)used, *e = w + (24 << 20); w < e; w++) if ((*w & 0xFFFFF000) == 0xd5380000 && (*w & ~31u) != 0xd53800a0) *w = 0x6000 | (*w & 0xFFF); else if ((*w & ~31u) == 0xd51bd040) *w = 0x5A20 | (*w & 31); else if ((*w & ~31u) == 0xd53800a0) *w = 0x5A00 | (*w & 31);
        __builtin___clear_cache((char *)used, (char *)used + (128 << 20)); for (unsigned i = 0; i < sizeof host / sizeof *host; i++) if (host[i].r != HCR && host[i].r != HP_CTL && host[i].r != HV_CTL) reg[host[i].r] = host[i].cpu1; reg[PMCR] = 12 << 11; }
    printf("[ExitBootServices ok, now EL%d]", after); el = after; exited = 1; return 0; }
static EFI_STATUS EFIAPI event(UINT32 type, UINTN tpl, EFI_EVENT_NOTIFY f, VOID *x, EFI_EVENT *e) { (void)tpl; LIVE;
    if (type != 0x201 || leaving) { end(1, "unexpected event"); } leaving = f; leaving_context = x; *e = (EFI_EVENT)1; return 0; }
static EFI_STATUS EFIAPI stall(UINTN us) { LIVE; printf("[stall %lu ms]\n", (unsigned long)us / 1000); return 0; }
static EFI_STATUS EFIAPI closed(EFI_EVENT e) { (void)e; LIVE; leaving = 0; return 0; }
static EFI_STATUS EFIAPI hprot(EFI_HANDLE h, EFI_GUID *g, VOID **i) { LIVE; if (h == HI && !memcmp(g, &g_li, 16)) *i = &li; else if (h == VOL && !memcmp(g, &g_fs, 16)) *i = &fs; else return EFI_UNSUPPORTED; return 0; }
static EFI_STATUS EFIAPI lprot(EFI_GUID *g, VOID *r, VOID **i) { (void)r; LIVE; if (memcmp(g, &g_gop, 16)) return EFI_NOT_FOUND; *i = &gop; return 0; }
static EFI_STATUS EFIAPI nope() { printf("[caller loader+0x%llx]", (unsigned long long)((UINT64)__builtin_return_address(0) - (UINT64)img)); end(1, "unexpected UEFI call"); return 0; }
static EFI_STATUS EFIAPI fopen_(EFI_FILE_HANDLE f, EFI_FILE_HANDLE *n, CHAR16 *name, UINT64 mode, UINT64 at) { (void)f; (void)at; LIVE;
    char b[512]; int i = 0, s = 0; for (; name[i] && i < 255; i++) { b[i] = name[i]; if (b[i] == '\\') s = i + 1; } b[i] = 0;
    char p[1024]; snprintf(p, sizeof p, "%s/%s", dir, b + s); if (mode != EFI_FILE_MODE_READ) end(1, "file opened for writing");
    fh = b[0] == '\\' ? fopen(p, "rb") : 0; printf("[open %s: %s]\n", b, fh ? "ok" : "not found"); *n = &file; return fh ? 0 : EFI_NOT_FOUND; }
static EFI_STATUS EFIAPI fclose_(EFI_FILE_HANDLE f) { LIVE; if (f == &file) fclose(fh); return 0; }
static EFI_STATUS EFIAPI fread_(EFI_FILE_HANDLE f, UINTN *n, VOID *b) { (void)f; LIVE; *n = fread(b, 1, *n, fh); return 0; }
static EFI_STATUS EFIAPI finfo(EFI_FILE_HANDLE f, EFI_GUID *t, UINTN *n, VOID *b) { (void)f; (void)t; LIVE; UINTN need = SIZE_OF_EFI_FILE_INFO + 64; if (*n < need) { *n = need; return EFI_BUFFER_TOO_SMALL; }
    EFI_FILE_INFO *i = b; memset(i, 0, need); i->Size = need; fseek(fh, 0, SEEK_END); i->FileSize = ftell(fh); rewind(fh); return 0; }
static EFI_STATUS EFIAPI fsopen(EFI_FILE_IO_INTERFACE *t, EFI_FILE_HANDLE *r) { (void)t; LIVE; *r = &root; return 0; }

static void *map(UINT64 at, UINT64 n, int prot) { void *p = mmap((void *)at, n, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (at ? MAP_FIXED_NOREPLACE : 0), -1, 0); if (p == MAP_FAILED) { perror("mmap"); _exit(3); } return p; }
int main(int c, char **v) {
    if (c != 6) { fputs("usage: harness efi folder 'load options' level-after screen.ppm\n", stderr); return 2; }
    dir = v[2]; after = atoi(v[4]); ppm = v[5]; refuse = !!getenv("REFUSE"); fault = !!getenv("FAULT"); if (getenv("SMALL")) window_pages = 100 * 256;
    screen = map(getenv("KERNEL") ? 0x880000000 : 0, STRIDE * 4 * H, 3); memset(screen, 0x40, STRIDE * 4 * H); if (getenv("KERNEL")) { kernel = strtoull(getenv("KERNEL"), 0, 0); UINT64 wg = getenv("WINDOW_GIB") ? strtoull(getenv("WINDOW_GIB"), 0, 0) : 5ull; if (wg < 5ull) wg = 5ull; window_pages = wg << 18; } if (getenv("RESET")) reset_va = strtoull(getenv("RESET"), 0, 0); map(PA, window_pages < 320 * 256 ? 320 << 20 : window_pages * 4096, 7); memset((void *)PA, 0xAA, 64 << 20);
    static UINT8 raw[1 << 22]; FILE *f = fopen(v[1], "rb"); if (!f) end(1, "no image"); UINT32 len = fread(raw, 1, sizeof raw, f), nt = *(UINT32 *)(raw + 0x3c), o = nt + 24;
#define U16(x) (*(UINT16 *)(raw + (x)))
#define U32(x) (*(UINT32 *)(raw + (x)))
    if (memcmp(raw, "MZ", 2) || nt + 0x108 > len || memcmp(raw + nt, "PE\0\0", 4) || U16(nt + 4) != 0xaa64 || U16(o) != 0x20b || U16(o + 68) != 10) end(1, "not an arm64 EFI application");
    img_size = U32(o + 56); img = map(0, img_size, 7); memcpy(img, raw, U32(o + 60));
    for (int i = 0; i < U16(nt + 6); i++) { UINT32 s = o + U16(nt + 20) + 40 * i, vs = U32(s + 8), va = U32(s + 12), rs = U32(s + 16), rp = U32(s + 20);
        if (va % 4096 || va + vs > img_size || rp + rs > len) end(1, "section outside image or file");
        memcpy(img + va, raw + rp, vs && vs < rs ? vs : rs); }
    UINT64 delta = (UINT64)img - *(UINT64 *)(raw + o + 24); int fixed = 0;
    for (UINT8 *b = img + U32(o + 112 + 40), *e = b + U32(o + 112 + 44); b < e; b += ((UINT32 *)b)[1]) for (UINT32 i = 8; i < ((UINT32 *)b)[1]; i += 2) { UINT16 w = *(UINT16 *)(b + i);
        if (w >> 12 == 10) { *(UINT64 *)(img + *(UINT32 *)b + (w & 4095)) += delta; fixed++; } else if (w >> 12) end(1, "relocation type"); }
    __builtin___clear_cache((char *)img, (char *)img + img_size); printf("[%u bytes loaded, %d relocations]\n", img_size, fixed);

    stack_t ss = { .ss_sp = malloc(1 << 18), .ss_size = 1 << 18 }; sigaltstack(&ss, 0);
    struct sigaction sa = { .sa_sigaction = onsig, .sa_flags = SA_SIGINFO | SA_ONSTACK }; sigaddset(&sa.sa_mask, SIGVTALRM); int sigs[] = { SIGILL, SIGTRAP, SIGSEGV, SIGBUS, SIGALRM, SIGVTALRM }; for (int i = 0; i < 6; i++) sigaction(sigs[i], &sa, 0);
    reg[SCTLR] = reg[EL1(SCTLR)] = 0x30D0198D; reg[HCR] = 1ull << 34 | 1 << 27; reg[CNTHCTL] = 3; reg[CPTR] = 3 << 20; reg[SPSEL] = 1; reg[HP_CTL] = 1; reg[HV_CTL] = 1; reg[DAIF] = 0; reg[ICC_SRE] = 0xF; reg[ICC_SRE1] = 7; reg[ICH_VTR] = 0x90180004;
    if (getenv("ASLEEP")) { dctlr = 0; waker = 6; } if (getenv("STRAY")) stray = 40;
    struct itimerval tick = { { 0, 5000 }, { 0, 5000 } }; setitimer(ITIMER_VIRTUAL, &tick, 0);
    static EFI_RUNTIME_SERVICES rs; static EFI_SYSTEM_TABLE st; static SIMPLE_TEXT_OUTPUT_INTERFACE co; static SIMPLE_TEXT_OUTPUT_MODE cm;
    for (void **p = (void **)((char *)&bs + sizeof(EFI_TABLE_HEADER)); (char *)p < (char *)(&bs + 1); p++) *p = (void *)nope;
    for (void **p = (void **)((char *)&rs + sizeof(EFI_TABLE_HEADER)); (char *)p < (char *)(&rs + 1); p++) *p = (void *)nope;
    bs.AllocatePool = apool; bs.FreePool = fpool; bs.AllocatePages = apages; bs.FreePages = fpages; bs.HandleProtocol = (void *)hprot; bs.LocateProtocol = (void *)lprot;
    bs.GetMemoryMap = (void *)gmm; bs.ExitBootServices = (void *)ebs; bs.Stall = (void *)stall; bs.CreateEvent = (void *)event; bs.CloseEvent = (void *)closed;
    co.OutputString = (void *)out; co.Mode = &cm; st.ConOut = st.StdErr = &co; st.BootServices = &bs; st.RuntimeServices = &rs;
    fs.OpenVolume = (void *)fsopen; root.Open = (void *)fopen_; root.Close = file.Close = (void *)fclose_; file.Read = (void *)fread_; file.GetInfo = (void *)finfo;
    gm.Info = &gi; gm.MaxMode = 1; gm.SizeOfInfo = sizeof gi; gm.FrameBufferBase = (UINT64)screen; gm.FrameBufferSize = STRIDE * 4 * H; gi.HorizontalResolution = W; gi.VerticalResolution = H; gi.PixelsPerScanLine = STRIDE; gi.PixelFormat = PixelBlueGreenRedReserved8BitPerColor; gop.Mode = &gm;
    static CHAR16 opts[2048]; int n = 0; for (; v[3][n] && n < 2047; n++) opts[n] = v[3][n];
    li.LoadOptions = n ? opts : 0; li.LoadOptionsSize = n ? (n + 1) * 2 : 0; li.DeviceHandle = VOL; li.ImageBase = img; li.ImageSize = img_size;
    alarm(getenv("LIMIT") ? atoi(getenv("LIMIT")) : 60);
    EFI_STATUS r = ((EFI_STATUS (*)(EFI_HANDLE, EFI_SYSTEM_TABLE *))(img + U32(o + 16)))(HI, &st);
    printf("[returned to the caller: 0x%lx]", (unsigned long)r); end(exited || used || monitor ? 1 : 0, "back in UEFI");
}
