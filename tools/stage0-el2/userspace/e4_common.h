/* E4: what the two user space programs share. No libc, no dyld: system calls only (clean room, helpers from stage 1). */
#pragma once
#include "../../stage1-kc/userspace/darwin_syscalls.h"
#define NOINLINE __attribute__((noinline))
#define TAG "[x1e-e4] "
enum { SYS_reboot = 55, SYS_munmap = 73, SYS_mmap = 197, SYS_sysctlbyname = 274, SYS_bsdthread_create = 360, SYS_bsdthread_register = 366, WNOHANG = 1 };

#ifndef X1E_NO_MEM_DEFS
__attribute__((used, no_builtin)) void *memset(void *d, int c, size_t n) { for (size_t i = 0; i < n; i++) ((volatile uint8_t *)d)[i] = (uint8_t)c; return d; }
__attribute__((used, no_builtin)) void bzero(void *d, size_t n) { memset(d, 0, n); }
__attribute__((used, no_builtin)) void *memcpy(void *d, const void *s, size_t n) { for (size_t i = 0; i < n; i++) ((volatile uint8_t *)d)[i] = ((const uint8_t *)s)[i]; return d; }
#else
extern void *memset(void *d, int c, size_t n);
extern void bzero(void *d, size_t n);
extern void *memcpy(void *d, const void *s, size_t n);
#endif

static inline uint64_t mach_trap(int64_t number, uint64_t a0, uint64_t a1, uint64_t a2) {
    register uint64_t x16 __asm__("x16") = (uint64_t)number, x0 __asm__("x0") = a0, x1 __asm__("x1") = a1, x2 __asm__("x2") = a2;
    __asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(x16), "r"(x2) : "memory", "cc");
    return x0;
}
static inline uint64_t abs_time(void) { return mach_trap(-3, 0, 0, 0); }
static inline void yield_cpu(void) { (void)mach_trap(-59, 0, 0, 0); }                         /* swtch_pri */
static inline uint64_t counter(void) { uint64_t v; __asm__ volatile("isb\n\tmrs %0, CNTVCT_EL0" : "=r"(v)); return v; }
static inline uint64_t counter_hz(void) { uint64_t v; __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(v)); return v; }
static inline uint64_t timebase_hz(void) { uint32_t i[2] = {0, 0}; (void)mach_trap(-89, (uint64_t)i, 0, 0); return i[0] ? 1000000000ull * i[1] / i[0] : 0; }
static inline unsigned this_cpu(void) { uint64_t v; __asm__ volatile("mrs %0, TPIDR_EL0" : "=r"(v)); return v & 0xff; }   /* the kernel keeps the CPU number in the low byte */

static inline void *map_pages(size_t len, int shared) {
    int err = 0; int64_t p = darwin_syscall6(SYS_mmap, 0, len, 3, 0x1000u | (shared ? 1u : 2u), (uint64_t)-1, 0, &err); return p == -1 || err ? 0 : (void *)p;
}
static inline void unmap_pages(void *p, size_t len) { (void)darwin_syscall6(SYS_munmap, (uint64_t)p, len, 0, 0, 0, 0, 0); }
static inline void sleep_us(uint64_t us) { struct darwin_timeval tv = { (int64_t)(us / 1000000), (int32_t)(us % 1000000), 0 }; (void)darwin_syscall6(SYS_select, 0, 0, 0, 0, (uint64_t)&tv, 0, 0); }

/* One line at a time goes to the console, so that lines of several processes do not mix. */
struct line { char s[240]; size_t n; };
static inline void put(struct line *l, const char *s) { while (*s && l->n < sizeof l->s - 2) l->s[l->n++] = *s++; }
static inline void num(struct line *l, uint64_t v) { char b[21]; int i = 20; b[20] = 0; do b[--i] = (char)('0' + v % 10); while (v /= 10); put(l, &b[i]); }
static inline void hex(struct line *l, uint64_t v) { char b[17]; int i = 16; b[16] = 0; do b[--i] = "0123456789abcdef"[v & 15]; while (v >>= 4); put(l, "0x"); put(l, &b[i]); }
static inline void say(int fd, struct line *l) { l->s[l->n++] = '\n'; (void)sys_write(fd, l->s, l->n); l->n = 0; }
static inline uint64_t parse(const char *s) { uint64_t v = 0; while (*s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0'); return v; }
static inline int same(const char *a, const char *b) { while (*a && *a == *b) a++, b++; return *a == *b; }

/* The kernel enters with sp at argc, only 8-byte aligned; hand that address over and align. */
#define ENTRY(main_symbol) __asm__(".text\n.globl _start\n.p2align 2\n_start:\n\tmov x0, sp\n\tand x9, x0, #0xfffffffffffffff0\n\tmov sp, x9\n\tmov x29, #0\n\tmov x30, #0\n\tbl " main_symbol "\n\tbrk #1\n");
