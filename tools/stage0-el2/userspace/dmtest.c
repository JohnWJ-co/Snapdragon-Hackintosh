/* Local test: PID 1 checks that guest memory of /dev/x1evm comes on demand and that the host can take it back. Boot argument dm-press=1: only the test under memory pressure; 2: only a Linux guest under memory pressure; 4: no guest, one program with three times the memory; 9: only several large machines at once. */
#include "e4_common.h"
#include "x1e_vm_uapi.h"
#define MIB 0x100000ull
#define IPA 0x40000000ull
#define NV 4
enum { SYS_mprotect_ = 74, SYS_madvise_ = 75 };
static int cons, bad, checks; static struct line l;
extern char g_count[], g_count_end[], g_sum[], g_sum_end[];
/* count: every page of [x0, x1): word at x2 += 1, x3 times. sum: x4 = sum of the words at x2. */
__asm__(".text\n.p2align 2\n.globl _g_count\n_g_count:\n1:\tmov x4, x0\n2:\tldr x5, [x4, x2]\n\tadd x5, x5, #1\n\tstr x5, [x4, x2]\n\tadd x4, x4, #4096\n\tcmp x4, x1\n\tb.lo 2b\n\tadd x6, x6, #1\n\tsubs x3, x3, #1\n\tb.ne 1b\n\thvc #1\n\tb .\n.globl _g_count_end\n_g_count_end:\n"
        ".globl _g_sum\n_g_sum:\n\tmov x4, #0\n1:\tldr x5, [x0, x2]\n\tadd x4, x4, x5\n\tadd x0, x0, #4096\n\tcmp x0, x1\n\tb.lo 1b\n\thvc #2\n\tb .\n.globl _g_sum_end\n_g_sum_end:\n");
static uint64_t sysc(const char *n) { uint64_t v = 0; size_t len = 8; int e = 0; (void)darwin_syscall6(SYS_sysctlbyname, (uint64_t)n, x1e_strlen(n), (uint64_t)&v, (uint64_t)&len, 0, 0, &e); return e ? ~0ull : v; }
static uint64_t pages(void) { return sysc("debug.x1e_vm_guest_pages"); }
static void check(const char *what, uint64_t is, uint64_t lo, uint64_t hi) { int ok = is >= lo && is <= hi; checks++; if (!ok) bad++; put(&l, ok ? "[dm] ok    " : "[dm] WRONG "); put(&l, what); put(&l, ": "); num(&l, is); if (!ok) { put(&l, " want "); num(&l, lo); put(&l, ".."); num(&l, hi); } say(cons, &l); }
static int io(int fd, unsigned long c, void *a) { int e = 0; (void)darwin_syscall6(54, (uint64_t)fd, c, (uint64_t)a, 0, 0, 0, &e); return e; }
static int sysv(int n, uint64_t a, uint64_t b, uint64_t c) { int e = 0; (void)darwin_syscall6(n, a, b, c, 0, 0, 0, &e); return e; }
struct vm { int fd; uint8_t *ram, *code; uint64_t size; struct x1e_uapi_vcpu *v[NV]; };
static int map(struct vm *m, uint64_t ipa, void *va, uint64_t size, uint32_t prot) { struct x1e_vm_map_req r = { ipa, (uint64_t)va, size, prot, 0 }; return io(m->fd, X1E_VM_IOC_MAP_USER, &r); }
static int make(struct vm *m, uint64_t size, int nv) {
    uint64_t id = 0; m->size = size; m->fd = sys_open("/dev/x1evm", O_RDWR, 0); if (m->fd < 0) return 1;
    int e = io(m->fd, X1E_VM_IOC_CREATE, &id); if (e) return 1000 + e;
    m->ram = map_pages(size, 0); m->code = map_pages(65536, 0); if (!m->ram || !m->code) return 2;
    memcpy(m->code, g_count, (size_t)(g_count_end - g_count)); memcpy(m->code + 4096, g_sum, (size_t)(g_sum_end - g_sum));
    if ((e = map(m, 0, m->code, 65536, 5))) return 2000 + e;
    if ((e = map(m, IPA, m->ram, size, 7))) return 3000 + e;
    for (int i = 0; i < nv; i++) { m->v[i] = map_pages(4096, 1); if (!m->v[i]) return 3; memset(m->v[i], 0, 4096); struct x1e_vm_vcpu_add_req a = { (uint32_t)i, 0, (uint64_t)m->v[i] }; if ((e = io(m->fd, X1E_VM_IOC_VCPU_ADD, &a))) return 4000 + e; }
    return 0;
}
static void drop(struct vm *m, int nv) { (void)sys_close(m->fd); unmap_pages(m->ram, m->size); unmap_pages(m->code, 65536); for (int i = 0; i < nv; i++) unmap_pages(m->v[i], 4096); }
static void start(struct vm *m, int i, uint64_t pc, uint64_t a, uint64_t b, uint64_t lane, uint64_t rounds) {
    struct x1e_uapi_vcpu *v = m->v[i]; v->pc = pc; v->pstate = 0x3c5; v->sctlr = 0x30d00800; v->mpidr = 0x80000000u | (unsigned)i; v->x[0] = a; v->x[1] = b; v->x[2] = lane; v->x[3] = rounds; v->x[6] = 0;
}
static uint32_t run(struct vm *m, int i) { for (;;) { uint32_t r = (uint32_t)i; int e = io(m->fd, X1E_VM_IOC_VCPU_RUN, &r); if (e) return 10000u + (uint32_t)e; if (r != 1 && r != 100) return r; } }
static uint64_t ms(void) { return counter() / (counter_hz() / 1000); }
/* The host's view: words that are not "want" */
static uint64_t wrong(struct vm *m, uint64_t size, uint64_t lane, uint64_t want) { uint64_t n = 0; for (uint64_t o = 0; o < size; o += 4096) n += *(volatile uint64_t *)(m->ram + o + lane) != want; return n; }

static void lazy(void) {
    struct vm m; const uint64_t mem = sysc("hw.memsize"), base = pages(); uint64_t t = ms();
    check("no guest pages at the start", base, 0, 0);
    check("a guest with all of the machine's memory", (uint64_t)make(&m, mem & ~(MIB - 1), 1), 0, 0);
    check("it takes ms", ms() - t, 0, 3000); check("guest pages before it runs", pages(), 0, 0);
    start(&m, 0, 0, IPA, IPA + 64 * MIB, 8, 1); t = ms(); check("write 64 MiB: ends with HVC", run(&m, 0), 2, 2);
    put(&l, "[dm] 64 MiB touched for the first time in ms "); num(&l, ms() - t); put(&l, ", faults "); num(&l, sysc("debug.x1e_vm_guest_faults")); say(cons, &l);
    /* The kernel clears the reference bits behind a program that goes through memory in order, and that unmaps a page here too. */ check("guest pages now", pages(), 8192, 16384 + 32); check("host sees wrong words", wrong(&m, 64 * MIB, 8, 1), 0, 0);
    start(&m, 0, 0, IPA + m.size - MIB, IPA + m.size, 8, 3); check("the last MiB of its memory", run(&m, 0), 2, 2); check("words", *(uint64_t *)(m.ram + m.size - 4096 + 8), 3, 3);
    start(&m, 0, 0, IPA + m.size, IPA + m.size + 4096, 0, 1); check("behind its memory: the process gets the fault", run(&m, 0), 3, 3); check("where", m.v[0]->exit_ipa, IPA + m.size, IPA + m.size);
    /* The host puts new memory in the place of a part; the guest finds zeros there. */
    uint64_t before = pages(); int e = 0; int64_t p = darwin_syscall6(SYS_mmap, (uint64_t)m.ram + 16 * MIB, 16 * MIB, 3, 0x1012, (uint64_t)-1, 0, &e); check("new memory at the same place", p == (int64_t)(m.ram + 16 * MIB), 1, 1);
    check("pages that it took from the guest", before - pages(), 2048, 4096);
    start(&m, 0, 0, IPA + 16 * MIB, IPA + 17 * MIB, 8, 1); check("the guest goes on", run(&m, 0), 2, 2); check("in the new memory", *(uint64_t *)(m.ram + 16 * MIB + 8), 1, 1); check("the rest is as it was", *(uint64_t *)(m.ram + 32 * MIB + 8), 1, 1);
    check("munmap", (uint64_t)sysv(SYS_munmap, (uint64_t)m.ram + 48 * MIB, 16 * MIB, 0), 0, 0); start(&m, 0, 0, IPA + 48 * MIB, IPA + 49 * MIB, 0, 1); check("no memory behind it: the process gets the fault", run(&m, 0), 3, 3); check("where", m.v[0]->exit_ipa, IPA + 48 * MIB, IPA + 48 * MIB);
    unmap_pages(m.ram + 64 * MIB, m.size - 64 * MIB); m.size = 48 * MIB;
    drop(&m, 1); check("guest pages after close", pages(), 0, 0);
}
static void edges(void) {
    struct vm m; check("make", (uint64_t)make(&m, 64 * MIB, 1), 0, 0); struct x1e_vm_unmap_req u = { IPA + 4 * MIB + 4096, 2 * MIB }; struct x1e_vm_protect_req p = { IPA + 8 * MIB, 3 * 4096, 1, 0 };
    check("overlap refused", (uint64_t)map(&m, IPA + 63 * MIB, m.ram, 2 * MIB, 7), 17, 17); check("no such host memory", (uint64_t)map(&m, 0x20000000, (void *)0x10000, 4096, 7) != 0, 1, 1);
    start(&m, 0, 0, IPA, IPA + 64 * MIB, 0, 1); check("touch all", run(&m, 0), 2, 2);
    check("unmap 2 MiB in the middle", (uint64_t)io(m.fd, X1E_VM_IOC_UNMAP_USER, &u), 0, 0); check("guest pages", pages(), 8192, 16384 - 512 + 32);
    start(&m, 0, 0, IPA, IPA + 64 * MIB, 0, 1); check("the guest stops there", run(&m, 0), 3, 3); check("where", m.v[0]->exit_ipa, u.ipa, u.ipa);
    check("map it again", (uint64_t)map(&m, u.ipa, m.ram + 4 * MIB + 4096, u.size, 7), 0, 0); check("and go on", run(&m, 0), 2, 2); check("wrong words", wrong(&m, 64 * MIB, 0, 2), 0, 0);
    check("read only", (uint64_t)io(m.fd, X1E_VM_IOC_PROTECT_USER, &p), 0, 0); start(&m, 0, 0, IPA, IPA + 64 * MIB, 0, 1); check("a write stops", run(&m, 0), 3, 3); check("where", m.v[0]->exit_ipa, p.ipa, p.ipa);
    start(&m, 0, 4096, IPA, IPA + 64 * MIB, 0, 0); check("a read does not", run(&m, 0), 2, 2); check("its sum", m.v[0]->x[4], 2 * 16384 + 2048, 2 * 16384 + 2048);
    p.prot = 7; check("writable again", (uint64_t)io(m.fd, X1E_VM_IOC_PROTECT_USER, &p), 0, 0); start(&m, 0, 0, IPA + 8 * MIB, IPA + 64 * MIB, 0, 1); check("a write works", run(&m, 0), 2, 2); check("wrong words", wrong(&m, 64 * MIB, 0, 3), 0, 0);
    /* Code in RAM, and other code in the same place after the page went away. */
    memcpy(m.ram, g_count, (size_t)(g_count_end - g_count)); start(&m, 0, IPA, IPA + MIB, IPA + 2 * MIB, 16, 1); check("run code in RAM", run(&m, 0), 2, 2); check("HVC number", m.v[0]->exit_esr & 0xffff, 1, 1);
    int e = 0; (void)darwin_syscall6(SYS_mmap, (uint64_t)m.ram, 4096, 3, 0x1012, (uint64_t)-1, 0, &e); memcpy(m.ram, g_sum, (size_t)(g_sum_end - g_sum));
    start(&m, 0, IPA, IPA + MIB, IPA + 2 * MIB, 16, 1); check("run what replaced it", run(&m, 0), 2, 2); check("HVC number", m.v[0]->exit_esr & 0xffff, 2, 2); check("its sum", m.v[0]->x[4], 256, 256);
    drop(&m, 1); check("guest pages after close", pages(), 0, 0);
}
/* NV vCPUs count in the same pages at the same time while the process loses its pages to copy on write again and again. */
static void race(uint64_t size, uint64_t rounds, int forks) {
    struct vm m; int pid[NV], st; uint64_t t = ms(), taken = sysc("debug.x1e_vm_guest_taken"); check("make", (uint64_t)make(&m, size, NV), 0, 0);
    for (int i = 0; i < NV; i++) { start(&m, i, 0, IPA, IPA + size, (uint64_t)i * 8 + 64, rounds); if (!(pid[i] = sys_fork())) { uint32_t r = run(&m, i); sys_exit(r == 2 ? 42 : 1); } }
    int n = 0; for (; n < forks && (m.v[0]->x[6] < rounds || n < 3); n++) { int c = sys_fork(); if (!c) { *(volatile uint64_t *)(m.ram + 4096) = 0; sys_exit(0); } if (c > 0) (void)sys_wait4(c, &st, 0); }
    for (int i = 0; i < NV; i++) { st = 0; (void)sys_wait4(pid[i], &st, 0); check("vCPU ended well", (uint64_t)((st >> 8) & 255), 42, 42); }
    put(&l, "[dm] race: ms "); num(&l, ms() - t); put(&l, ", copies on write of everything "); num(&l, (uint64_t)n); put(&l, ", pages taken back "); num(&l, sysc("debug.x1e_vm_guest_taken") - taken); say(cons, &l);
    for (int i = 0; i < NV; i++) check("lost counts", wrong(&m, size, (uint64_t)i * 8 + 64, rounds), 0, 0);
    drop(&m, NV); check("guest pages after close", pages(), 0, 0);
}
static void cycles(void) {
    uint64_t t = ms(), first = 0; int e = 0; for (int i = 0; i < 60 && !e; i++) { struct vm m; e = make(&m, 256 * MIB, 1); if (e) break; start(&m, 0, 0, IPA, IPA + 2 * MIB, 0, 1); if (run(&m, 0) != 2) e = 9; drop(&m, 1); if (i == 9) first = sysc("vm.page_free_count") & 0xffffffff; }
    check("60 machines one after another", (uint64_t)e, 0, 0); uint64_t now = sysc("vm.page_free_count") & 0xffffffff; check("free pages lost in the last 50", first > now ? first - now : 0, 0, 4000); put(&l, "[dm] ms "); num(&l, ms() - t); say(cons, &l);
    struct vm a, b; check("two machines at once, all memory each", (uint64_t)make(&a, sysc("hw.memsize") & ~(MIB - 1), 1), 0, 0); check("second", (uint64_t)make(&b, sysc("hw.memsize") & ~(MIB - 1), 1), 0, 0);
    start(&a, 0, 0, IPA, IPA + 4 * MIB, 0, 1); start(&b, 0, 0, IPA, IPA + 4 * MIB, 0, 2); check("first runs", run(&a, 0), 2, 2); check("second runs", run(&b, 0), 2, 2); drop(&a, 1);
    check("wrong words in the second", wrong(&b, 4 * MIB, 0, 2), 0, 0); start(&b, 0, 0, IPA, IPA + 4 * MIB, 0, 1); check("second goes on", run(&b, 0), 2, 2); check("wrong words", wrong(&b, 4 * MIB, 0, 3), 0, 0); drop(&b, 1); check("guest pages after close", pages(), 0, 0);
}
/* Three machines at once with four times the memory each, and TOUCH pages all over it: each needs a table of its own, and 4 vCPUs at a time run out of them. */
#define TOUCH 4096ull
static uint32_t touch(struct vm *m, int i) { const uint64_t step = m->size / TOUCH & ~(MIB - 1); for (uint64_t n = 0; n < TOUCH; n++) { start(m, i, 0, IPA + n * step, IPA + n * step + 4096, (uint64_t)i * 8, 1); uint32_t r = run(m, i); if (r != 2) return r; } return 2; }
static void several(void) {
    const uint64_t size = (sysc("hw.memsize") * 4) & ~(MIB - 1), step = size / TOUCH & ~(MIB - 1), before = sysc("vm.page_free_count") & 0xffffffff; struct vm m[3]; int n = 0, pid[3][NV], st; uint64_t t = ms(), w = 0;
    for (; n < 3; n++) { int e = make(&m[n], size, NV); check("a machine with four times the memory", (uint64_t)e, 0, 0); if (e) return; }
    for (int k = 0; k < n; k++) for (int i = 0; i < NV; i++) if (!(pid[k][i] = sys_fork())) sys_exit(touch(&m[k], i) == 2 ? 42 : 1);
    for (int k = 0; k < n; k++) for (int i = 0; i < NV; i++) { st = 0; (void)sys_wait4(pid[k][i], &st, 0); check("vCPU ended well", (uint64_t)((st >> 8) & 255), 42, 42); }
    for (int k = 0; k < n; k++) for (uint64_t o = 0; o < TOUCH; o++) for (int i = 0; i < NV; i++) w += *(volatile uint64_t *)(m[k].ram + o * step + i * 8) != 1;
    check("wrong words", w, 0, 0); check("guest pages", pages(), 3 * TOUCH, 3 * TOUCH * 16 + 96); put(&l, "[dm] ms "); num(&l, ms() - t); say(cons, &l);
    while (n) drop(&m[--n], NV); check("guest pages after close", pages(), 0, 0); uint64_t now = sysc("vm.page_free_count") & 0xffffffff; check("free pages lost", before > now ? before - now : 0, 0, 6000);
}
/* More memory in use than there is: the guest's pages have to go to the compressor and come back. */
static void pressure(void) {
    const uint64_t mem = sysc("hw.memsize"), size = (mem / 2) & ~(MIB - 1), hog = (mem * 5 / 8) & ~(MIB - 1); struct vm m; uint64_t t = ms(); int st = 0;
    put(&l, "[dm] memory MiB "); num(&l, mem >> 20); put(&l, ", guest "); num(&l, size >> 20); put(&l, ", host program "); num(&l, hog >> 20); say(cons, &l);
    check("make", (uint64_t)make(&m, size, 2), 0, 0); start(&m, 0, 0, IPA, IPA + size, 8, 1); check("guest fills its memory", run(&m, 0), 2, 2); check("guest pages", pages(), size >> 14, (size >> 12) + 32);
    put(&l, "[dm] filled, ms "); num(&l, ms() - t); say(cons, &l); uint64_t taken = sysc("debug.x1e_vm_guest_taken");
    int pid = sys_fork(); if (!pid) { start(&m, 1, 0, IPA, IPA + size, 16, 3); uint32_t r = run(&m, 1); sys_exit(r == 2 ? 42 : 1); }
    uint8_t *h = map_pages(hog, 0); for (uint64_t o = 0; o < hog; o += 4096) *(volatile uint64_t *)(h + o) = o; uint64_t w = 0; for (uint64_t o = 0; o < hog; o += 4096) w += *(volatile uint64_t *)(h + o) != o;
    check("the host program's wrong words", w, 0, 0); (void)sys_wait4(pid, &st, 0); check("vCPU under pressure ended well", (uint64_t)((st >> 8) & 255), 42, 42);
    taken = sysc("debug.x1e_vm_guest_taken") - taken; check("pages the host took from the guest", taken, 1000, ~0ull); put(&l, "[dm] guest pages now "); num(&l, pages()); put(&l, ", ms "); num(&l, ms() - t); say(cons, &l);
    start(&m, 0, 4096, IPA, IPA + size, 8, 0); check("the guest reads it all", run(&m, 0), 2, 2); check("its sum", m.v[0]->x[4], size >> 12, size >> 12); check("wrong words", wrong(&m, size, 16, 3), 0, 0);
    unmap_pages(h, hog); drop(&m, 2); check("guest pages after close", pages(), 0, 0);
}
/* Three times the machine's memory, which compresses well, in one program: the compressor has to take more than the machine has memory. */
static void compressor(void) {
    const uint64_t mem = sysc("hw.memsize"), size = (mem * 3) & ~(MIB - 1); uint64_t t = ms(), w = 0;
    put(&l, "[dm] memory MiB "); num(&l, mem >> 20); put(&l, ", compressor MiB "); num(&l, sysc("vm.compressor_pool_size") >> 20); put(&l, ", limit in pages "); num(&l, sysc("vm.compressor.pages_compressed_limit")); put(&l, ", segments "); num(&l, sysc("vm.compressor.segment.limit") & 0xffffffff); say(cons, &l);
    uint64_t *h = map_pages(size, 0); check("map", h != 0, 1, 1); if (!h) return;
    for (uint64_t o = 0; o < size / 8; o += 512) { h[o] = o ^ 0x5a5a; h[o + 300] = ~o; if (o && !(o % (256 * MIB / 8))) { put(&l, "[dm] filled MiB "); num(&l, o >> 17); put(&l, ", pages in the compressor "); num(&l, sysc("vm.compressor.pages_compressed")); say(cons, &l); } }
    check("pages in the compressor", sysc("vm.compressor.pages_compressed") & 0xffffffff, (mem >> 12) * 3 / 2, ~0ull); put(&l, "[dm] ms "); num(&l, ms() - t); say(cons, &l);
    for (uint64_t o = 0; o < size / 8; o += 512) w += (h[o] != (o ^ 0x5a5a)) + (h[o + 300] != ~o) + (h[o + 1] != 0); check("wrong words", w, 0, 0); put(&l, "[dm] ms "); num(&l, ms() - t); say(cons, &l); unmap_pages(h, size);
}
/* Control without any guest: two host programs with 5/4 of the memory. */
static void host_only(void) {
    const uint64_t hog = (sysc("hw.memsize") * 5 / 8) & ~(MIB - 1); int pid[2], st;
    for (int i = 0; i < 2; i++) if (!(pid[i] = sys_fork())) { uint64_t *h = map_pages(hog, 0), w = 0; for (int k = 1; k < 4; k++) { for (uint64_t o = 0; o < hog / 8; o += 512) h[o] = o * (uint64_t)k; for (uint64_t o = 0; o < hog / 8; o += 512) w += h[o] != o * (uint64_t)k; } sys_exit(w ? 1 : 42); }
    for (int i = 0; i < 2; i++) { st = 0; (void)sys_wait4(pid[i], &st, 0); check("host program ended well", (uint64_t)((st >> 8) & 255), 42, 42); }
}
/* A Linux guest that checks its memory while host programs take more memory than there is, again and again. */
static void linux_guest(char *ncpus, int hogs) {
    const uint64_t mem = sysc("hw.memsize"), hog = (mem * 5 / 8) & ~(MIB - 1); uint64_t t = ms(), taken = sysc("debug.x1e_vm_guest_taken"), most = 0; int st = 0, n = 0, done = 0;
    int pid = sys_fork(); if (!pid) { char *const av[] = { "/vmm", "/guest-Image.gz", "/guest-initrd.gz", "earlycon=pl011,0x9000000 console=ttyAMA0 loglevel=4 rdinit=/init panic=1", ncpus, 0 }, *const ev[] = { 0 }; int rc = sys_execve("/vmm", av, ev); put(&l, "[dm] exec /vmm errno "); num(&l, (uint64_t)-rc); say(cons, &l); sys_exit(9); }
    while (!done) {
        int c = sys_fork(); if (!c) { if (!hogs) sys_exit(0); uint8_t *h = map_pages(hog, 0); for (int k = 0; h && k < 2; k++) for (uint64_t o = 0; o < hog; o += 4096) *(volatile uint64_t *)(h + o) = o; sys_exit(0); }
        while (!done) { int cs, r = sys_wait4(c, &cs, WNOHANG); if (r == c) break; uint64_t p = pages(); if (p > most) most = p; if (sys_wait4(pid, &st, WNOHANG) == pid) done = 1; sleep_us(100000); } n++; sleep_us(1500000); if (!done && sys_wait4(pid, &st, WNOHANG) == pid) done = 1;
    }
    check("the Linux machine ended well", (uint64_t)st, 0, 0); put(&l, "[dm] memory MiB "); num(&l, mem >> 20); put(&l, ", host programs of MiB "); num(&l, hog >> 20); put(&l, " times "); num(&l, (uint64_t)n); put(&l, ", most guest pages "); num(&l, most); put(&l, ", taken back "); num(&l, sysc("debug.x1e_vm_guest_taken") - taken); put(&l, ", ms "); num(&l, ms() - t); say(cons, &l); check("guest pages after it", pages(), 0, 0);
}
/* Instances of a work interval, as AppKit's scrolling thread uses them: it aborts if starting one fails. */
static int wi(uint32_t op, uint64_t id, void *arg, uint64_t len) { int e = 0; (void)darwin_syscall6(499, op, id, (uint64_t)arg, len, 0, 0, &e); return e; }
static void intervals(void) {
    struct { uint64_t id; uint32_t port, flags; } c = { 0, 0, 1 }; struct { uint64_t id, inst, start, finish, deadline, complexity; uint32_t flags, pad; uint64_t telemetry[5]; } n; uint64_t first; memset(&n, 0, sizeof n);
    check("size of an instance", sizeof n, 0x60, 0x60); check("make a work interval", (uint64_t)wi(4, 0, &c, sizeof c), 0, 0); check("it has an ID", c.id != 0, 1, 1); n.id = c.id; n.start = counter(); n.deadline = n.start + counter_hz() / 60; n.flags = 1;
    check("start before joining", (uint64_t)wi(6, c.id, &n, sizeof n), 22, 22); check("join", (uint64_t)wi(5, c.port, 0, 0), 0, 0);
    check("update without an instance", (uint64_t)wi(7, c.id, &n, sizeof n), 22, 22); check("start", (uint64_t)wi(6, c.id, &n, sizeof n), 0, 0); first = n.inst; check("instance ID given", first != 0, 1, 1); check("the rest is as it was", n.id == c.id && n.deadline > n.start && !n.finish && n.flags == 1 && !n.telemetry[0] && !n.telemetry[4], 1, 1);
    n.deadline += 1000; check("update", (uint64_t)wi(7, c.id, &n, sizeof n), 0, 0); n.finish = counter(); check("finish", (uint64_t)wi(8, c.id, &n, sizeof n), 0, 0);
    int e = 0; for (int i = 0; i < 1000 && !e; i++) { n.inst = 0; n.start = counter(); e = wi(6, c.id, &n, sizeof n); if (!e && n.inst <= first) e = 999; first = n.inst; if (!e) { n.finish = counter(); e = wi(8, c.id, &n, sizeof n); } } check("1000 more", (uint64_t)e, 0, 0);
    check("another ID refused", (uint64_t)wi(6, c.id + 77, &n, sizeof n), 22, 22); check("ID 0 refused", (uint64_t)wi(6, 0, &n, sizeof n), 22, 22); check("short refused", (uint64_t)wi(6, c.id, &n, sizeof n - 8), 22, 22); check("no argument refused", (uint64_t)wi(6, c.id, 0, sizeof n), 22, 22); check("bad address refused", (uint64_t)wi(6, c.id, (void *)0x10000, sizeof n), 14, 14);
    check("leave", (uint64_t)wi(5, 0, 0, 0), 0, 0); check("start after leaving", (uint64_t)wi(6, c.id, &n, sizeof n), 22, 22); check("unknown operation", (uint64_t)wi(12, c.id, &n, sizeof n), 45, 45);
}
__attribute__((used)) static void dm_main(uint64_t *sp) {
    (void)sp; cons = sys_open("/dev/console", O_RDWR, 0); if (cons < 0) cons = 1; l.n = 0;
    static char args[1024]; size_t len = sizeof args - 1; (void)darwin_syscall6(SYS_sysctlbyname, (uint64_t)"kern.bootargs", 13, (uint64_t)args, (uint64_t)&len, 0, 0, 0); int press = 0; for (char *c = args; *c; c++) { const char *w = "dm-press="; int i = 0; while (w[i] && c[i] == w[i]) i++; if (!w[i]) press = c[i] - '0'; }
    if (press == 1) pressure(); else if (press == 2) linux_guest("4", 1); else if (press == 5) linux_guest("12", 1); else if (press == 6) linux_guest("12", 0); else if (press == 7) linux_guest("8", 0); else if (press == 8) linux_guest("4", 0); else if (press == 3) host_only(); else if (press == 4) compressor(); else if (press == 9) several(); else { intervals(); lazy(); edges(); race(16 * MIB, 40, 400); cycles(); several(); }
    put(&l, "[dm] RESULT "); put(&l, bad ? "FAIL" : "PASS"); put(&l, ", checks "); num(&l, (uint64_t)checks); put(&l, ", wrong "); num(&l, (uint64_t)bad); say(cons, &l);
    fd_puts(cons, "[dm] DONE\n"); sleep_us(2000000); (void)darwin_syscall6(SYS_reboot, 0x404, 0, 0, 0, 0, 0, 0); for (;;) sys_sleep_seconds(5);
}
ENTRY("_dm_main")
