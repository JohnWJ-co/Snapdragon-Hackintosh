/* Local test: PID 1 checks the holes in the user address space. A 512 GB disk makes OrbStack map 174 GiB in one piece. */
#include "e4_common.h"
static int cons, bad, checks; static struct line l;
#define GIB (1ull << 30)
#define IMAGE 186956923392ull
static void check(const char *w, uint64_t v, uint64_t lo, uint64_t hi) { int ok = v >= lo && v <= hi; checks++; bad += !ok; put(&l, ok ? "[dm] ok   " : "[dm] FAIL "); put(&l, w); put(&l, " = "); hex(&l, v); say(cons, &l); }
static uint64_t reserve(uint64_t at, uint64_t len, uint32_t flags, int prot) { int e = 0; int64_t p = darwin_syscall6(SYS_mmap, at, len, (uint64_t)prot, 0x1002u | flags, (uint64_t)-1, 0, &e); return e ? 0 : (uint64_t)p; }
static void drop(uint64_t p, uint64_t n) { unmap_pages((void *)p, n); }
__attribute__((used)) static void va_main(uint64_t *sp) {
    (void)sp; cons = sys_open("/dev/console", O_RDWR, 0); if (cons < 0) cons = 1; l.n = 0;
    uint64_t p[4] = {0}, n = 0; while (n < 4 && (p[n] = reserve(0, IMAGE, 0, 0))) { put(&l, "[dm] image at "); hex(&l, p[n]); say(cons, &l); n++; }
    check("174 GiB pieces that fit", n, 2, 3); for (uint64_t i = 0; i < n; i++) drop(p[i], IMAGE);
    /* Go's heap in the middle of the old hole, every 8 GiB */
    uint64_t lost = 0, placed = 0; for (uint64_t at = 66 * GIB; at < 440 * GIB; at += 8 * GIB) { uint64_t h = reserve(at, 64ull << 20, 0, 3), q; if (h != at) { if (h) drop(h, 64ull << 20); continue; } placed++; *(volatile uint64_t *)h = at; q = reserve(0, IMAGE, 0, 0); if (q) drop(q, IMAGE); else lost++; if (*(volatile uint64_t *)h != at) lost += 100000; drop(h, 64ull << 20); }
    check("places of a heap tried", placed, 40, 47); check("places of a heap that leave no room", lost, 0, 0);
    /* the commpage and its gigabyte stay */
    check("commpage signature", *(volatile uint64_t *)0xFFFFFC000ull != 0, 1, 1); uint64_t c = reserve(0xFC0000000ull, 4096, 0, 3); check("a mapping in the commpage's gigabyte", c >= 0xFC0000000ull && c < 0x1000000000ull, 0, 0); if (c) drop(c, 4096);
    check("commpage still there", *(volatile uint64_t *)0xFFFFFC000ull != 0, 1, 1);
    /* pages at both ends of the freed range, through fork and exit */
    uint64_t a = reserve(64 * GIB, 16ull << 20, 0, 3), b = reserve(256 * GIB - (16ull << 20), 32ull << 20, 0, 3); check("at 64 GiB", a, 64 * GIB, 64 * GIB); check("across 256 GiB", b, 256 * GIB - (16ull << 20), 256 * GIB);
    if (a == 64 * GIB && b == 256 * GIB - (16ull << 20)) { uint64_t w = 0; for (int r = 0; r < 20; r++) { for (uint64_t o = 0; o < 16ull << 20; o += 4096) { *(volatile uint64_t *)(a + o) = o + (uint64_t)r; *(volatile uint64_t *)(b + 2 * o) = ~o; } int st = 0, k = sys_fork(); if (!k) { uint64_t x = 0; for (uint64_t o = 0; o < 16ull << 20; o += 4096) { x += *(volatile uint64_t *)(a + o) != o + (uint64_t)r; *(volatile uint64_t *)(a + o) = 7; } sys_exit(x ? 1 : 42); } (void)sys_wait4(k, &st, 0); w += ((st >> 8) & 255) != 42; for (uint64_t o = 0; o < 16ull << 20; o += 4096) w += *(volatile uint64_t *)(a + o) != o + (uint64_t)r || *(volatile uint64_t *)(b + 2 * o) != ~o; } check("wrong words after 20 forks", w, 0, 0); }
    put(&l, "[dm] RESULT "); put(&l, bad ? "FAIL" : "PASS"); put(&l, ", checks "); num(&l, (uint64_t)checks); put(&l, ", wrong "); num(&l, (uint64_t)bad); say(cons, &l);
    fd_puts(cons, "[dm] DONE\n"); sleep_us(25000000); (void)darwin_syscall6(SYS_reboot, 0x404, 0, 0, 0, 0, 0, 0); for (;;) sys_sleep_seconds(5);
}
ENTRY("_va_main")
