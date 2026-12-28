/* E4: the arm64e test program (/probe.bin). Exit code 42 means that everything was right.
 *   check                sign and authenticate with every key, a signed function pointer, signed return addresses, time, second thread
 *   bad-ia, bad-db       use a damaged signature: the process has to be killed
 *   bad-entry            hand the kernel an unsigned thread entry: the kernel has to survive that, and the process has to be killed when the thread starts
 *   load <s> <cpus>      two processes with two threads each per CPU, for s seconds, over system calls, sleeps and moves between CPUs
 * What the load looks for: signatures that differ between CPUs, wrong register contents after a switch, lost atomic operations, time that runs
 * backwards between CPUs or differs from the counter, and wrong page contents. */
#include "e4_common.h"
enum { PER_CPU = 2, THREADS = 2, MAX_CPUS = 16, STACK = 32768, PAGES = 4 };
enum { E_SIGN, E_AUTH, E_RETURN, E_REGS, E_TIME_BACK, E_TIME_USER, E_PAGE, E_CHILD, E_KINDS };
static const char kinds[E_KINDS][20] = { "signature differs", "authentication", "return address", "registers", "time backwards", "time user/kernel", "page contents", "process ended" };

struct shared {
    uint64_t lse, exclusive, locked, own, loops, moves, cpus, last, stop, threads, errors[E_KINDS], first[E_KINDS][3];
    uint32_t lock;
};
static struct shared *S; static int cons; static uint64_t t_num, t_den, t_off; static uint8_t stacks[THREADS][STACK] __attribute__((aligned(16))); static uint8_t tsd[THREADS][512] __attribute__((aligned(16)));

static void wrong(int kind, uint64_t a, uint64_t b) {
    if (__atomic_fetch_add(&S->errors[kind], 1, __ATOMIC_RELAXED) == 0) { S->first[kind][0] = a; S->first[kind][1] = b; S->first[kind][2] = this_cpu(); }
}
#define SIGN(key) ({ uint64_t v_ = value; __asm__("pac" key " %0, %1" : "+r"(v_) : "r"(context)); v_; })
#define AUTH(key, p) ({ uint64_t v_ = (p); __asm__("aut" key " %0, %1" : "+r"(v_) : "r"(context)); v_; })
static void sign_all(uint64_t value, uint64_t context, uint64_t s[5]) {
    s[0] = SIGN("ia"); s[1] = SIGN("ib"); s[2] = SIGN("da"); s[3] = SIGN("db"); __asm__("pacga %0, %1, %2" : "=r"(s[4]) : "r"(value), "r"(context));
}
static void signatures(uint64_t value, uint64_t context, const uint64_t s[5]) {
    uint64_t now[5]; sign_all(value, context, now); for (int k = 0; k < 5; k++) if (now[k] != s[k]) wrong(E_SIGN, now[k], s[k]);
    if (AUTH("ia", s[0]) != value || AUTH("ib", s[1]) != value || AUTH("da", s[2]) != value || AUTH("db", s[3]) != value) wrong(E_AUTH, value, context);
}
/* Every level returns through a signed return address (pacibsp ... retab); the deepest one lets another thread run first. */
static NOINLINE uint64_t deep(uint64_t n) { if (n == 0) { yield_cpu(); return 1; } uint64_t r = deep(n - 1); __asm__ volatile("" : "+r"(r)); return r + 1; }
static NOINLINE uint64_t twice(uint64_t v) { return 2 * v; }

/* All 32 vector registers keep their contents while this thread is interrupted and others run. */
static void registers(uint64_t seed) {
    uint64_t in[64], out[64]; for (int i = 0; i < 64; i++) in[i] = seed * 0x9e3779b97f4a7c15ull + (uint64_t)i; uint64_t n = 20000;
    __asm__ volatile("ld1 {v0.2d-v3.2d}, [%0], #64\n\tld1 {v4.2d-v7.2d}, [%0], #64\n\tld1 {v8.2d-v11.2d}, [%0], #64\n\tld1 {v12.2d-v15.2d}, [%0], #64\n\tld1 {v16.2d-v19.2d}, [%0], #64\n\tld1 {v20.2d-v23.2d}, [%0], #64\n\tld1 {v24.2d-v27.2d}, [%0], #64\n\tld1 {v28.2d-v31.2d}, [%0]\n"
        "1:\tsubs %2, %2, #1\n\tb.ne 1b\n\t"
        "st1 {v0.2d-v3.2d}, [%1], #64\n\tst1 {v4.2d-v7.2d}, [%1], #64\n\tst1 {v8.2d-v11.2d}, [%1], #64\n\tst1 {v12.2d-v15.2d}, [%1], #64\n\tst1 {v16.2d-v19.2d}, [%1], #64\n\tst1 {v20.2d-v23.2d}, [%1], #64\n\tst1 {v24.2d-v27.2d}, [%1], #64\n\tst1 {v28.2d-v31.2d}, [%1]"
        : "+r"((uint64_t *){in}), "+r"((uint64_t *){out}), "+r"(n) : : "memory", "cc", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
    for (int i = 0; i < 64; i++) if (in[i] != out[i]) { wrong(E_REGS, (uint64_t)i, out[i]); break; }
}
/* The kernel's time (a system call) must lie between two readings of the counter, converted the same way, on whatever CPU this runs. */
static uint64_t scaled(uint64_t c) { return c * t_num / t_den + t_off; }
static void times(void) {
    uint64_t before = __atomic_load_n(&S->last, __ATOMIC_SEQ_CST), a = scaled(counter()), t = abs_time(), b = scaled(counter());
    if (t < before) wrong(E_TIME_BACK, before, t); if (t + 2 < a || t > b + 2) wrong(E_TIME_USER, a, t);
    for (uint64_t old = before; old < t && !__atomic_compare_exchange_n(&S->last, &old, t, 1, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);) ;
}
/* The kernel's zero is the moment it started, not the counter's; it tells user space the difference in the commpage (libsystem's mach_absolute_time uses it too). */
#define COMMPAGE_TIMEBASE_OFFSET 0xfffffc088ull
static void calibrate(void) { t_num = timebase_hz(); t_den = counter_hz(); uint64_t x = t_num, y = t_den; while (y) { uint64_t z = x % y; x = y; y = z; } t_num /= x; t_den /= x; t_off = *(volatile uint64_t *)COMMPAGE_TIMEBASE_OFFSET; }
static void pages(uint64_t seed) {
    size_t len = PAGES * 4096; uint64_t *p = map_pages(len, 0); if (!p) { wrong(E_PAGE, 0, 0); return; }
    for (size_t i = 0; i < len / 8; i += 32) p[i] = seed + i; yield_cpu(); for (size_t i = 0; i < len / 8; i += 32) if (p[i] != seed + i || p[i + 1]) { wrong(E_PAGE, seed + i, p[i]); break; } unmap_pages(p, len);
}
static void shared_counts(void) {
    __asm__ volatile(".arch_extension lse\n\tldadd %0, xzr, [%1]" : : "r"(1ull), "r"(&S->lse) : "memory");
    uint64_t v; uint32_t f; __asm__ volatile("1:\tldxr %0, [%2]\n\tadd %0, %0, #1\n\tstxr %w1, %0, [%2]\n\tcbnz %w1, 1b" : "=&r"(v), "=&r"(f) : "r"(&S->exclusive) : "memory");
    while (__atomic_exchange_n(&S->lock, 1, __ATOMIC_ACQUIRE)) yield_cpu(); S->locked++; __atomic_store_n(&S->lock, 0, __ATOMIC_RELEASE);
}
static void work(uint64_t id) {
    uint64_t value = (uint64_t)&stacks[0][0] + id * 8, context = 0x1234 + id, s[5], n = 0, moves = 0, seen = 0; unsigned cpu = this_cpu(); sign_all(value, context, s);
    while (!__atomic_load_n(&S->stop, __ATOMIC_RELAXED)) {
        signatures(value, context, s); if (sys_getppid() <= 0) wrong(E_CHILD, 1, 0); if (deep(12) != 13) wrong(E_RETURN, 0, 0);
        registers(id * 1000003 + n); times(); shared_counts(); if (n % 16 == 0) pages(id << 32 | n); if (n % 8 == id % 8) sleep_us(300);
        unsigned now = this_cpu(); if (now != cpu) { moves++; cpu = now; } seen |= 1ull << (now & 63); n++; __atomic_fetch_or(&S->cpus, seen, __ATOMIC_RELAXED); __atomic_fetch_add(&S->loops, 1, __ATOMIC_RELAXED);
    }
    __atomic_fetch_add(&S->own, n, __ATOMIC_SEQ_CST); __atomic_fetch_add(&S->moves, moves, __ATOMIC_SEQ_CST); __atomic_fetch_add(&S->threads, 1, __ATOMIC_SEQ_CST);
}
/* A second thread without libpthread: the kernel enters thread_start with the argument in x3 and sp at the top of our own stack. */
static uint64_t ran[THREADS];
__attribute__((used)) static void thread_main(uint64_t arg) { if (arg >> 32) work(arg & 0xffffffff); __atomic_store_n(&ran[arg % THREADS], 1, __ATOMIC_SEQ_CST); for (;;) sleep_us(1000000); }
__asm__(".text\n.p2align 2\n_thread_start:\n\tmov x0, x3\n\tmov x29, #0\n\tmov x30, #0\n\tbl _thread_main\n\tbrk #2\n");
extern void thread_start(void);
static int second_thread(uint64_t arg, int sign) {   /* the kernel wants these two entry points signed as C function pointers are: key IA, context 0 */
    int err = 0; uint64_t entry, given; __asm__("adrp %0, _thread_start@PAGE\n\tadd %0, %0, _thread_start@PAGEOFF" : "=r"(entry)); given = entry; if (sign) __asm__("paciza %0" : "+r"(given));
    if (darwin_syscall6(SYS_bsdthread_register, given, given, 4096, 0, 0, 0, &err) == -1) return err;
    return darwin_syscall6(SYS_bsdthread_create, entry, arg, (uint64_t)&stacks[1][STACK], (uint64_t)&tsd[1][0], 0x01000000, 0, &err) == -1 ? err : 0;
}
static int report(const char *title) {
    int bad = 0; struct line l = { .n = 0 };
    for (int k = 0; k < E_KINDS; k++) if (S->errors[k]) { bad++; put(&l, TAG "WRONG "); put(&l, kinds[k]); put(&l, ": "); num(&l, S->errors[k]); put(&l, " times, first "); hex(&l, S->first[k][0]); put(&l, " "); hex(&l, S->first[k][1]); put(&l, " on CPU "); num(&l, S->first[k][2]); say(cons, &l); }
    if (title) { put(&l, TAG); put(&l, title); put(&l, bad ? ": WRONG" : ": ok"); say(cons, &l); } return bad;
}
static int check(void) {
    struct line l = { .n = 0 }; uint64_t value = (uint64_t)&stacks[0][0], s[5]; sign_all(value, 77, s);
    put(&l, TAG "signatures IA "); hex(&l, s[0]); put(&l, " IB "); hex(&l, s[1]); put(&l, " DA "); hex(&l, s[2]); put(&l, " DB "); hex(&l, s[3]); put(&l, " GA "); hex(&l, s[4]); say(cons, &l);
    int bad = 0; for (int k = 0; k < 4; k++) bad |= s[k] == value; if (bad || !s[4]) { fd_puts(cons, TAG "WRONG: a key is off, the value came back unsigned\n"); return 1; }
    signatures(value, 77, s); if (deep(50) != 51) wrong(E_RETURN, 0, 0);
    uint64_t (*volatile f)(uint64_t) = twice; if (f(21) != 42) wrong(E_AUTH, 21, 0);                    /* arm64e: signed here, called with blraaz */
    put(&l, TAG "time: counter "); num(&l, counter_hz()); put(&l, " Hz, kernel "); num(&l, timebase_hz()); put(&l, " Hz, counter at the kernel's zero "); num(&l, 0 - t_off); say(cons, &l);
    uint64_t c = counter(), t = abs_time(); sleep_us(200000); c = counter() - c; t = abs_time() - t; if (c < counter_hz() / 5 || c > counter_hz() * 2 || t * 1000 / timebase_hz() > c * 1000 / counter_hz() + 1 || t * 1000 / timebase_hz() + 1 < c * 1000 / counter_hz()) wrong(E_TIME_USER, c, t);
    put(&l, TAG "asked for 200 ms, counter "); num(&l, c * 1000 / counter_hz()); put(&l, " ms, kernel "); num(&l, t * 1000 / timebase_hz()); put(&l, " ms"); say(cons, &l);
    for (int i = 0; i < 1000; i++) times(); registers(5); pages(9);
    int err = second_thread(1, 1); for (int i = 0; i < 200 && !err && !__atomic_load_n(&ran[1], __ATOMIC_SEQ_CST); i++) sleep_us(10000);
    if (err || !ran[1]) { put(&l, TAG "WRONG: second thread, errno "); num(&l, (uint64_t)err); say(cons, &l); return 1; }
    return report("signatures, calls, returns, time, registers, second thread");
}
static int load(uint64_t seconds, unsigned cpus) {
    struct line l = { .n = 0 }; int pids[PER_CPU * MAX_CPUS], n = (int)(cpus * PER_CPU); if (!cpus || cpus > MAX_CPUS) return 1; uint64_t from = abs_time(), hz = timebase_hz(), next = seconds > 300 ? 60 : 10;
    for (int i = 0; i < n; i++) {
        pids[i] = sys_fork(); if (pids[i] > 0) continue; if (pids[i] < 0) { fd_puts(cons, TAG "WRONG: fork failed\n"); return 1; }
        int err = second_thread(1ull << 32 | (uint64_t)(i * THREADS + 1), 1); if (err) wrong(E_CHILD, 2, (uint64_t)err);
        work((uint64_t)(i * THREADS)); for (int k = 0; !err && k < 3000 && !__atomic_load_n(&ran[1], __ATOMIC_SEQ_CST); k++) sleep_us(10000); sys_exit(err || !ran[1] ? 1 : 42);
    }
    for (uint64_t step = next, t; (t = (abs_time() - from) / hz) < seconds; sleep_us(200000)) if (t >= step) {
        step = t + next; put(&l, TAG "load "); num(&l, t); put(&l, " of "); num(&l, seconds); put(&l, " s, rounds "); num(&l, S->loops); put(&l, ", CPUs used "); hex(&l, S->cpus); uint64_t e = 0; for (int k = 0; k < E_KINDS; k++) e += S->errors[k]; put(&l, ", errors "); num(&l, e); say(cons, &l);
    }
    __atomic_store_n(&S->stop, 1, __ATOMIC_SEQ_CST);
    for (int i = 0; i < n; i++) { int st = 0, p = sys_wait4(pids[i], &st, 0); if (p != pids[i] || st != 42 << 8) wrong(E_CHILD, (uint64_t)(unsigned)st, (uint64_t)i); }
    int bad = report(0), counts = S->lse == S->own && S->exclusive == S->own && S->locked == S->own && S->own, all = S->cpus == (1ull << cpus) - 1 && S->threads == (uint64_t)n * THREADS;
    put(&l, TAG "threads "); num(&l, S->threads); put(&l, ", rounds "); num(&l, S->own); put(&l, ", moves between CPUs "); num(&l, S->moves); put(&l, ", CPUs used "); hex(&l, S->cpus); put(&l, all ? " ok" : " WRONG"); say(cons, &l);
    put(&l, TAG "atomic add "); num(&l, S->lse); put(&l, ", exclusive "); num(&l, S->exclusive); put(&l, ", with a lock "); num(&l, S->locked); put(&l, counts ? " ok" : " WRONG"); say(cons, &l);
    return bad || !counts || !all;
}
__attribute__((used)) static void probe_main(uint64_t *sp) {
    char **argv = (char **)(sp + 1); const char *mode = sp[0] > 1 ? argv[1] : ""; cons = sys_open("/dev/console", O_WRONLY, 0); if (cons < 0) cons = 1;
    S = map_pages(sizeof *S, 1); if (!S) { fd_puts(cons, TAG "WRONG: no shared memory\n"); sys_exit(1); } calibrate();
    uint64_t value = (uint64_t)&stacks[0][0], context = 5; int rc = 1;
    if (same(mode, "bad-ia")) { uint64_t p = AUTH("ia", SIGN("ia") ^ 1ull << 53); *(volatile uint64_t *)p; fd_puts(cons, TAG "WRONG: a damaged signature was accepted\n"); }
    else if (same(mode, "bad-db")) { uint64_t p = AUTH("db", SIGN("db") ^ 1ull << 53); *(volatile uint64_t *)p; fd_puts(cons, TAG "WRONG: a damaged signature was accepted\n"); }
    else if (same(mode, "bad-entry")) { (void)second_thread(1, 0); sleep_us(1000000); fd_puts(cons, TAG "WRONG: an unsigned thread entry was accepted\n"); }
    else if (same(mode, "check")) rc = check(); else if (same(mode, "load") && sp[0] > 3) rc = load(parse(argv[2]), (unsigned)parse(argv[3]));
    sys_exit(rc ? 1 : 42);
}
ENTRY("_probe_main")
