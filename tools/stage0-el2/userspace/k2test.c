/* Local test: PID 1 checks the /dev/x1evm slot handling, the wire limits and the injected environment. */
#include "e4_common.h"
static int cons;
static int64_t stat_dev(void) { static uint8_t st[256]; int e = 0; (void)darwin_syscall6(338, (uint64_t)"/dev/x1evm", (uint64_t)st, 0, 0, 0, 0, &e); return e; }
static void sysc(const char *n, size_t nl) { uint64_t v = 0; size_t len = 8; int e = 0; (void)darwin_syscall6(SYS_sysctlbyname, (uint64_t)n, nl, (uint64_t)&v, (uint64_t)&len, 0, 0, &e); struct line l = {.n = 0}; put(&l, "[k2] "); put(&l, n); put(&l, " = "); num(&l, v); put(&l, " err "); num(&l, (uint64_t)e); say(cons, &l); }
/* A guest at EL0 reads PMCCNTR_EL0, then PMCR_EL0: the VMM has to see it (reason 4), not the guest's EL1 (the HVC at VBAR + 0x400). */
static uint8_t pg[2][4096] __attribute__((aligned(4096)));
static int64_t io(int f, uint64_t c, void *a) { int e = 0; (void)darwin_syscall6(54, (uint64_t)f, c, (uint64_t)a, 0, 0, 0, &e); return e; }
static void pmu_el0(void) {
    struct line l = {.n = 0}; int f = sys_open("/dev/x1evm", O_RDWR, 0); uint64_t id = 0, *v = (uint64_t *)pg[1]; uint32_t *c = (uint32_t *)pg[0], n = 0;
    uint64_t map[4] = {0x40000000ull, (uint64_t)pg[0], 4096, 5}, flush[2] = {(uint64_t)pg[0], 4096}, add[2] = {0, (uint64_t)pg[1]}; int seen = 0, refused = 0, other = 0;
    c[0] = 0xd53b9d08u; c[1] = 0xd53b9c08u; c[2] = 0xd4000001u; c[0x100] = 0xd4000042u; v[31] = 0x40000000ull;
    int64_t e = io(f, 0xc0085602ull, &id); if (!e) e = io(f, 0x80205603ull, map); if (!e) e = io(f, 0x80105606ull, flush); if (!e) e = io(f, 0x80105604ull, add);
    for (int i = 0; !e && i < 2000; i++) {
        v[31] = 0x40000000ull + (i & 1) * 4; v[32] = 0x3c0; v[0x108 / 8 + 11] = 0x40000000ull; uint32_t why = 0;
        for (n = 0; n < 1000; n++) { why = 0; e = io(f, 0xc0045605ull, &why); if (e || why != 1) break; }
        if (why == 4 && (v[0x438 / 8] >> 26) == 0x18) seen++; else if (why == 2) refused++; else other++;
    }
    put(&l, "[k2] EL0 counter reads: to the VMM "); num(&l, (uint64_t)seen); put(&l, " refused "); num(&l, (uint64_t)refused); put(&l, " other "); num(&l, (uint64_t)other); put(&l, " errno "); num(&l, (uint64_t)e); say(cons, &l);
    (void)sys_close(f);
}
__attribute__((used)) static void k2_main(uint64_t *sp) {
    int argc = (int)sp[0]; char **argv = (char **)(sp + 1); cons = sys_open("/dev/console", O_RDWR, 0); if (cons < 0) cons = 1; struct line l = {.n = 0};
    if (argc > 1 && same(argv[1], "show")) {
        char **e = argv + argc + 1; int n = 0; put(&l, "[k2] argc "); num(&l, (uint64_t)argc); put(&l, " env");
        for (; e[n]; n++) { put(&l, " ["); put(&l, e[n]); put(&l, "]"); }
        char **a = e + n + 1; put(&l, " apple ["); put(&l, a[0] ? a[0] : "NULL"); put(&l, "] ["); put(&l, a[0] && a[1] ? a[1] : "NULL"); put(&l, "]"); say(cons, &l); sys_exit(42);
    }
    int bad = 0; for (int i = 0; i < 200; i++) if (stat_dev() != 0) bad++;
    put(&l, "[k2] 200 stats, failed "); num(&l, (uint64_t)bad); say(cons, &l);
    int fd[40], ok = 0, last = 0; for (int i = 0; i < 40; i++) { fd[i] = sys_open("/dev/x1evm", O_RDWR, 0); if (fd[i] >= 0) ok++; else last = -fd[i]; }
    put(&l, "[k2] 40 opens, ok "); num(&l, (uint64_t)ok); put(&l, " last errno "); num(&l, (uint64_t)last); say(cons, &l);
    uint64_t id = 0; int e1 = 0, e2 = 0; (void)darwin_syscall6(54, (uint64_t)fd[0], 0xc0085602ull, (uint64_t)&id, 0, 0, 0, &e1); uint64_t id0 = id; (void)darwin_syscall6(54, (uint64_t)fd[1], 0xc0085602ull, (uint64_t)&id, 0, 0, 0, &e2);
    put(&l, "[k2] create on two fds: ids "); num(&l, id0); put(&l, " "); num(&l, id); put(&l, " err "); num(&l, (uint64_t)e1); put(&l, " "); num(&l, (uint64_t)e2); say(cons, &l);
    for (int i = 0; i < 40; i++) if (fd[i] >= 0) (void)sys_close(fd[i]);
    ok = 0; for (int i = 0; i < 300; i++) { int f = sys_open("/dev/x1evm", O_RDWR, 0); if (f >= 0) { int e = 0; if (i % 10 == 0) { (void)darwin_syscall6(54, (uint64_t)f, 0xc0085602ull, (uint64_t)&id, 0, 0, 0, &e); } if (!e) ok++; (void)sys_close(f); } (void)stat_dev(); }
    put(&l, "[k2] 300 open+close with stats between, ok "); num(&l, (uint64_t)ok); say(cons, &l);
    sysc("vm.global_user_wire_limit", 25); sysc("vm.user_wire_limit", 18); sysc("debug.x1e_vm_max_total_mib", 26); sysc("hw.memsize", 10);
    static char *const envs[][5] = { {0}, {"A=1", 0}, {"A=1", "BB=22", 0}, {"A=1", "BB=22", "CCC=333", 0}, {"DDDDDDD=4444444", 0}, {"DDDDDDD=44444444", 0}, {"DYLD_FRAMEWORK_PATH=/x", "A=1", 0}, {"A=1", "", 0} };
    for (unsigned i = 0; i < sizeof envs / sizeof envs[0]; i++) {
        int pid = sys_fork(); if (!pid) { char *const av[] = {"launchd", "show", 0}; int rc = sys_execve("/sbin/launchd", av, envs[i]); put(&l, "[k2] exec errno "); num(&l, (uint64_t)-rc); say(cons, &l); sys_exit(1); }
        int st = 0; (void)sys_wait4(pid, &st, 0); if (((st >> 8) & 255) != 42) { put(&l, "[k2] child status "); hex(&l, (uint64_t)st); say(cons, &l); }
    }
    pmu_el0();
    fd_puts(cons, "[k2] DONE\n"); (void)darwin_syscall6(SYS_reboot, 0x404, 0, 0, 0, 0, 0, 0); for (;;) sys_sleep_seconds(5);
}
ENTRY("_k2_main")
