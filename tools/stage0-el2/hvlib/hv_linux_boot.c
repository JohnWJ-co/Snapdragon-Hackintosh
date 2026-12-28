/* Minimal Linux 7.3.8 bootloader using ONLY the public Hypervisor.h API (libx1ehv).
 * Supports 1 or 4 vCPUs via argv[1], PL011 UART console (SPI 33), PSCI/SMCCC,
 * and GICv3 via hv_gic_*. Proves L3: a program written strictly against Hypervisor.h boots real Linux.
 */
#ifdef X1E_FREESTANDING
#define X1E_NO_MEM_DEFS 1
#include "../userspace/e4_common.h"
#include <stdbool.h>
#ifndef SYS_bsdthread_create
#define SYS_bsdthread_create    360
#define SYS_bsdthread_terminate 361
#define SYS_bsdthread_register  366
#endif
#else
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static inline void yield_cpu(void) { __asm__ volatile("yield"); }
static inline void *map_pages(size_t sz, int unused) {
    (void)unused;
    void *p = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    return (p == MAP_FAILED) ? NULL : p;
}
static inline void unmap_pages(void *p, size_t sz) { munmap(p, sz); }
#endif
#include "Hypervisor/Hypervisor.h"
#include "../userspace/gunzip.h"
#include "../userspace/fdt.h"

#define RAM_BASE   0x40000000ULL
#define RAM_SIZE   (256ULL * 1024ULL * 1024ULL)
#define KERN_OFF   0x00200000ULL
#define INITRD_OFF 0x08000000ULL   /* 128 MiB */
#define DTB_OFF    (RAM_SIZE - 0x00400000ULL) /* 252 MiB */
#define PL011_BASE 0x09000000ULL
#define PL011_IRQ  33U
#define GICD_BASE  0x08000000ULL
#define GICR_BASE  0x080A0000ULL
#define MAX_VCPUS  4U

static uint8_t *g_ram = 0;
static uint32_t g_ncpus = 1;
static volatile uint32_t g_stop = 0;
static volatile uint32_t g_saw_pass = 0;
static hv_vcpu_t g_hv_vcpu[MAX_VCPUS];
static hv_vcpu_exit_t *g_hv_exit[MAX_VCPUS];
static volatile uint32_t g_cpu_started[MAX_VCPUS];
static volatile uint32_t g_cpu_done[MAX_VCPUS];
static uint64_t g_cpu_entry[MAX_VCPUS];
static uint64_t g_cpu_ctx[MAX_VCPUS];
#ifdef X1E_FREESTANDING
static uint64_t g_cpu_tsd[MAX_VCPUS][64];
static int g_thread_reg = 0;
#else
static pthread_t g_cpu_tid[MAX_VCPUS];
#endif

static volatile uint32_t g_uart_lock = 0;
static char g_uart_line[256];
static size_t g_uart_len = 0;
static uint32_t g_uart_ibrd = 0, g_uart_fbrd = 0, g_uart_lcrh = 0;
static uint32_t g_uart_cr = 0x300, g_uart_ifls = 0, g_uart_imsc = 0, g_uart_ris = 0;

static void ulock(volatile uint32_t *l) {
    while (__atomic_exchange_n(l, 1u, __ATOMIC_ACQ_REL) != 0u) __asm__ volatile("yield");
}
static void uunlock(volatile uint32_t *l) { __atomic_store_n(l, 0u, __ATOMIC_RELEASE); }

#ifdef X1E_FREESTANDING
static void puts_c(const char *s) { (void)sys_write(1, s, x1e_strlen(s)); }
static void putu_c(uint64_t v) { fd_put_u64(1, v); }
static void putx_c(uint64_t v) {
    const char *hx = "0123456789abcdef";
    char b[19]; b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) b[2 + i] = hx[(v >> (60 - i * 4)) & 0xf];
    b[18] = 0;
    puts_c(b);
}

void bzero(void *s, size_t n) {
    volatile uint8_t *p = (volatile uint8_t *)s;
    for (size_t i = 0; i < n; i++) p[i] = 0;
}

static int str_has(const char *hay, const char *needle) {
    size_t nl = x1e_strlen(needle);
    if (!nl) return 1;
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (j < nl && hay[i + j] == needle[j]) j++;
        if (j == nl) return 1;
    }
    return 0;
}
#else
static void puts_c(const char *s) { (void)write(1, s, strlen(s)); }
static void putu_c(uint64_t v) {
    char b[32];
    int n = snprintf(b, sizeof(b), "%llu", (unsigned long long)v);
    if (n > 0) (void)write(1, b, (size_t)n);
}
static void putx_c(uint64_t v) {
    char b[32];
    int n = snprintf(b, sizeof(b), "0x%016llx", (unsigned long long)v);
    if (n > 0) (void)write(1, b, (size_t)n);
}
static int str_has(const char *hay, const char *needle) {
    return strstr(hay, needle) != NULL;
}
#endif

static void uart_flush_locked(void) {
    if (g_uart_len == 0) return;
    g_uart_line[g_uart_len] = 0;
    if (str_has(g_uart_line, "V3A GUEST RESULT: PASS"))
        __atomic_store_n(&g_saw_pass, 1u, __ATOMIC_RELEASE);
    puts_c("[hv-linux] ");
    puts_c(g_uart_line);
    puts_c("\n");
    g_uart_len = 0;
}

static void uart_putc(char ch) {
    if (ch == '\r') return;
    ulock(&g_uart_lock);
    if (ch == '\n') {
        uart_flush_locked();
    } else if (ch >= 0x20 && ch <= 0x7e) {
        if (g_uart_len >= sizeof(g_uart_line) - 1) uart_flush_locked();
        g_uart_line[g_uart_len++] = ch;
    }
    uunlock(&g_uart_lock);
}

static int read_file_into(const char *path, uint8_t *dst, size_t max_len, size_t *out_len) {
#ifdef X1E_FREESTANDING
    int fd = sys_open(path, 0, 0);
#else
    int fd = open(path, O_RDONLY);
#endif
    if (fd < 0) return -1;
    size_t tot = 0;
    while (tot < max_len) {
#ifdef X1E_FREESTANDING
        ssize_t n = sys_read(fd, dst + tot, max_len - tot);
#else
        ssize_t n = read(fd, dst + tot, max_len - tot);
#endif
        if (n <= 0) break;
        tot += (size_t)n;
    }
#ifdef X1E_FREESTANDING
    sys_close(fd);
#else
    close(fd);
#endif
    *out_len = tot;
    return 0;
}

static void run_vcpu_loop(uint32_t id, uint64_t entry, uint64_t x0_arg);

#ifdef X1E_FREESTANDING
__attribute__((used)) static void vcpu_thread_main(uint64_t arg) {
    uint32_t id = (uint32_t)arg;
    run_vcpu_loop(id, g_cpu_entry[id], g_cpu_ctx[id]);
    __atomic_store_n(&g_cpu_done[id], 1u, __ATOMIC_RELEASE);
    int err = 0;
    (void)darwin_syscall6(SYS_bsdthread_terminate, 0, 0, 0, 0, 0, 0, &err);
    for (;;) {}
}
__asm__(".text\n.p2align 2\n_hv_vcpu_thread_entry:\n\tmov x0, x3\n\tmov x29, #0\n\tmov x30, #0\n\tbl _vcpu_thread_main\n\tbrk #2\n");
extern void hv_vcpu_thread_entry(void);
#else
static void *vcpu_pthread_main(void *arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;
    run_vcpu_loop(id, g_cpu_entry[id], g_cpu_ctx[id]);
    __atomic_store_n(&g_cpu_done[id], 1u, __ATOMIC_RELEASE);
    return NULL;
}
#endif

static int64_t launch_secondary(uint64_t mpidr, uint64_t entry, uint64_t ctx) {
    uint32_t id = (uint32_t)(mpidr & 0xffu);
    if (id == 0 || id >= g_ncpus) return -2; /* INVALID_PARAMETERS */
    if (__atomic_exchange_n(&g_cpu_started[id], 1u, __ATOMIC_ACQ_REL) != 0) return -4; /* ALREADY_ON */

    g_cpu_entry[id] = entry;
    g_cpu_ctx[id] = ctx;
#ifdef X1E_FREESTANDING
    uint64_t fn;
    __asm__("adrp %0, _hv_vcpu_thread_entry@PAGE\n\tadd %0, %0, _hv_vcpu_thread_entry@PAGEOFF" : "=r"(fn));
    if (!g_thread_reg) {
        int err = 0;
        (void)darwin_syscall6(SYS_bsdthread_register, fn, fn, 4096, 0, 0, 0, &err);
        g_thread_reg = 1;
    }
    uint8_t *stk = (uint8_t *)map_pages(0x20000, 0);
    if (!stk) {
        __atomic_store_n(&g_cpu_started[id], 0u, __ATOMIC_RELEASE);
        return -3;
    }
    int err = 0;
    int64_t rc = darwin_syscall6(SYS_bsdthread_create, fn, (uint64_t)id,
                                 (uint64_t)(uintptr_t)(stk + 0x20000),
                                 (uint64_t)(uintptr_t)&g_cpu_tsd[id][0],
                                 0x01000000ULL, 0, &err);
    if (rc == -1) {
        __atomic_store_n(&g_cpu_started[id], 0u, __ATOMIC_RELEASE);
        return -3;
    }
#else
    if (pthread_create(&g_cpu_tid[id], NULL, vcpu_pthread_main, (void *)(uintptr_t)id) != 0) {
        __atomic_store_n(&g_cpu_started[id], 0u, __ATOMIC_RELEASE);
        return -3;
    }
#endif
    return 0;
}

static int handle_psci(hv_vcpu_t v, uint32_t id, int is_smc) {
    uint64_t fn = 0, a1 = 0, a2 = 0, a3 = 0;
    hv_vcpu_get_reg(v, HV_REG_X0, &fn);
    hv_vcpu_get_reg(v, HV_REG_X1, &a1);
    hv_vcpu_get_reg(v, HV_REG_X2, &a2);
    hv_vcpu_get_reg(v, HV_REG_X3, &a3);
    uint32_t fid = (uint32_t)fn;
    int64_t ret = -1;
    switch (fid) {
    case 0x80000000u: ret = 0x00010001; break; /* SMCCC_VERSION 1.1 */
    case 0x80000001u: ret = -1; break;         /* SMCCC_ARCH_FEATURES */
    case 0x84000000u: ret = 0x00010000; break; /* PSCI_VERSION 1.0 */
    case 0x8400000Au: {
        uint32_t q = (uint32_t)a1;
        if (q == 0x84000000u || q == 0x84000002u || q == 0xC4000003u || q == 0x84000003u ||
            q == 0xC4000004u || q == 0x84000004u || q == 0x84000006u ||
            q == 0x84000008u || q == 0x84000009u || q == 0xC4000001u || q == 0x80000000u)
            ret = 0;
        else
            ret = -1;
        break;
    }
    case 0x84000006u: ret = 2; break; /* MIGRATE_INFO_TYPE: TOS absent */
    case 0xC4000001u:
    case 0x84000001u: ret = 0; break; /* CPU_SUSPEND: no-op */
    case 0x84000002u:                 /* CPU_OFF */
        return 1;
    case 0xC4000003u:
    case 0x84000003u:                 /* CPU_ON */
        ret = launch_secondary(a1, a2, a3);
        break;
    case 0xC4000004u:
    case 0x84000004u: {               /* AFFINITY_INFO */
        uint32_t t = (uint32_t)(a1 & 0xffu);
        ret = (t >= g_ncpus) ? -2 : (__atomic_load_n(&g_cpu_started[t], __ATOMIC_ACQUIRE) ? 0 : 1);
        break;
    }
    case 0x84000008u:
    case 0x84000009u:
    case 0xC4000012u:
        ulock(&g_uart_lock); uart_flush_locked(); uunlock(&g_uart_lock);
        puts_c("[hv-linux] PSCI SYSTEM_OFF/RESET on vCPU "); putu_c(id); puts_c("\n");
        __atomic_store_n(&g_stop, 1u, __ATOMIC_RELEASE);
        for (uint32_t k = 0; k < g_ncpus; k++) {
            if (k != id && g_cpu_started[k]) (void)hv_vcpus_exit(&g_hv_vcpu[k], 1);
        }
        return 1;
    default:
        ret = -1;
        break;
    }
    hv_vcpu_set_reg(v, HV_REG_X0, (uint64_t)ret);
    if (is_smc) {
        uint64_t pc = 0;
        hv_vcpu_get_reg(v, HV_REG_PC, &pc);
        hv_vcpu_set_reg(v, HV_REG_PC, pc + 4);
    }
    return 0;
}

static void run_vcpu_loop(uint32_t id, uint64_t entry, uint64_t x0_arg) {
    hv_vcpu_t v = 0;
    hv_vcpu_exit_t *e = 0;
    if (hv_vcpu_create(&v, &e, 0) != HV_SUCCESS) {
        puts_c("[hv-linux] hv_vcpu_create failed\n");
        __atomic_store_n(&g_stop, 1u, __ATOMIC_RELEASE);
        return;
    }
    g_hv_vcpu[id] = v;
    g_hv_exit[id] = e;
    hv_vcpu_set_sys_reg(v, HV_SYS_REG_MPIDR_EL1, 0x80000000ULL | id);
    hv_vcpu_set_sys_reg(v, HV_SYS_REG_SCTLR_EL1, 0x30D00980ULL);
    hv_vcpu_set_sys_reg(v, HV_SYS_REG_CPACR_EL1, 3ULL << 20);
    hv_vcpu_set_reg(v, HV_REG_CPSR, 0x3c5);
    hv_vcpu_set_reg(v, HV_REG_X0, x0_arg);
    hv_vcpu_set_reg(v, HV_REG_PC, entry);

    puts_c("[hv-linux] vCPU "); putu_c(id); puts_c(" entering pc="); putx_c(entry); puts_c(" x0="); putx_c(x0_arg); puts_c("\n");

    uint64_t exits = 0;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        hv_return_t r = hv_vcpu_run(v);
        exits++;
        if (r != HV_SUCCESS) {
            puts_c("[hv-linux] hv_vcpu_run err="); putx_c(r); puts_c("\n");
            break;
        }
        if (e->reason == HV_EXIT_REASON_CANCELED) continue;
        if (e->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) {
            hv_vcpu_set_vtimer_mask(v, false);
            continue;
        }
        uint64_t esr = e->exception.syndrome;
        uint64_t ec = (esr >> 26) & 0x3fULL;
        if (exits == 1) {
            uint64_t pc = 0;
            hv_vcpu_get_reg(v, HV_REG_PC, &pc);
            puts_c("[hv-linux] vCPU "); putu_c(id); puts_c(" first exit ec="); putx_c(ec);
            puts_c(" pc="); putx_c(pc); puts_c("\n");
        }
        if (ec == 0x16ULL || ec == 0x17ULL) {
            if (handle_psci(v, id, ec == 0x17ULL)) break;
            continue;
        }
        if (ec == 0x24ULL) {
            uint64_t ipa = e->exception.physical_address;
            uint64_t pc = 0;
            hv_vcpu_get_reg(v, HV_REG_PC, &pc);
            bool is_w = ((esr >> 6) & 1ULL) != 0;
            uint32_t srt = (uint32_t)((esr >> 16) & 0x1fULL);
            if (ipa >= PL011_BASE && ipa < PL011_BASE + 0x1000) {
                uint64_t off = ipa - PL011_BASE;
                if (is_w) {
                    uint64_t wval = 0;
                    if (srt != 31) hv_vcpu_get_reg(v, (hv_reg_t)srt, &wval);
                    switch (off) {
                    case 0x000:
                        uart_putc((char)(wval & 0xffu));
                        g_uart_ris |= (1u << 5);
                        (void)hv_gic_set_spi(PL011_IRQ, (g_uart_ris & g_uart_imsc) != 0);
                        break;
                    case 0x024: g_uart_ibrd = (uint32_t)wval; break;
                    case 0x028: g_uart_fbrd = (uint32_t)wval; break;
                    case 0x02c: g_uart_lcrh = (uint32_t)wval; break;
                    case 0x030: g_uart_cr = (uint32_t)wval; break;
                    case 0x034: g_uart_ifls = (uint32_t)wval; break;
                    case 0x038:
                        g_uart_imsc = (uint32_t)wval;
                        (void)hv_gic_set_spi(PL011_IRQ, (g_uart_ris & g_uart_imsc) != 0);
                        break;
                    case 0x044:
                        g_uart_ris &= ~(uint32_t)wval;
                        (void)hv_gic_set_spi(PL011_IRQ, (g_uart_ris & g_uart_imsc) != 0);
                        break;
                    default: break;
                    }
                } else if (srt != 31) {
                    uint64_t rval = 0;
                    switch (off) {
                    case 0x018: rval = 0x90; break;
                    case 0x024: rval = g_uart_ibrd; break;
                    case 0x028: rval = g_uart_fbrd; break;
                    case 0x02c: rval = g_uart_lcrh; break;
                    case 0x030: rval = g_uart_cr; break;
                    case 0x034: rval = g_uart_ifls; break;
                    case 0x038: rval = g_uart_imsc; break;
                    case 0x03c: rval = g_uart_ris; break;
                    case 0x040: rval = g_uart_ris & g_uart_imsc; break;
                    case 0xfe0: rval = 0x11; break; case 0xfe4: rval = 0x10; break;
                    case 0xfe8: rval = 0x14; break; case 0xfec: rval = 0x00; break;
                    case 0xff0: rval = 0x0d; break; case 0xff4: rval = 0xf0; break;
                    case 0xff8: rval = 0x05; break; case 0xffc: rval = 0xb1; break;
                    default: break;
                    }
                    hv_vcpu_set_reg(v, (hv_reg_t)srt, rval);
                }
                hv_vcpu_set_reg(v, HV_REG_PC, pc + 4);
                continue;
            }
            if (exits <= 20) {
                puts_c("[hv-linux] unhandled MMIO ipa="); putx_c(ipa); puts_c(" pc="); putx_c(pc); puts_c("\n");
            }
            hv_vcpu_set_reg(v, HV_REG_PC, pc + 4);
            continue;
        }
        if (ec == 0x01ULL) { /* WFI/WFE */
            uint64_t pc = 0;
            hv_vcpu_get_reg(v, HV_REG_PC, &pc);
            hv_vcpu_set_reg(v, HV_REG_PC, pc + 4);
            yield_cpu();
            continue;
        }
        if (ec == 0x18ULL) { /* fallback RAZ/WI trapped sysreg */
            uint64_t pc = 0;
            hv_vcpu_get_reg(v, HV_REG_PC, &pc);
            bool is_rd = (esr & 1ULL) != 0;
            uint32_t rt = (uint32_t)((esr >> 5) & 0x1fULL);
            if (is_rd && rt != 31) hv_vcpu_set_reg(v, (hv_reg_t)rt, 0);
            hv_vcpu_set_reg(v, HV_REG_PC, pc + 4);
            continue;
        }
        puts_c("[hv-linux] unexpected exit ec="); putx_c(ec); puts_c(" esr="); putx_c(esr); puts_c("\n");
        break;
    }
    puts_c("[hv-linux] vCPU "); putu_c(id); puts_c(" exits="); putu_c(exits); puts_c("\n");
    (void)hv_vcpu_destroy(v);
}

static int hv_linux_run(int argc, char **argv) {
    const char *img_path = "/guest-Image.gz";
    const char *ird_path = "/guest-initrd.gz";
    if (argc > 1 && argv[1] && argv[1][0] >= '1' && argv[1][0] <= '4')
        g_ncpus = (uint32_t)(argv[1][0] - '0');
    if (argc > 2 && argv[2] && argv[2][0]) img_path = argv[2];
    if (argc > 3 && argv[3] && argv[3][0]) ird_path = argv[3];

    puts_c("[hv-linux] booting Linux 7.3.8 via public Hypervisor.h (libx1ehv), cpus=");
    putu_c(g_ncpus);
    puts_c("\n");

    g_ram = (uint8_t *)map_pages(RAM_SIZE, 0);
    if (!g_ram) {
        puts_c("[hv-linux] map_pages failed\n");
        return 1;
    }

    /* Load kernel, initrd, and FDT BEFORE hv_vm_map(..., R|W|X) so FLUSH_ICACHE runs cleanly. */
    uint8_t *gz = (uint8_t *)map_pages(32ULL * 1024ULL * 1024ULL, 0);
    size_t gz_len = 0, initrd_len = 0;
    if (read_file_into(img_path, gz, 32ULL * 1024ULL * 1024ULL, &gz_len) != 0) {
        puts_c("[hv-linux] missing kernel image\n");
        return 1;
    }
    int64_t img_rc = gunzip_mem(gz, gz_len, g_ram + KERN_OFF, INITRD_OFF - KERN_OFF);
    if (img_rc <= 0) {
        puts_c("[hv-linux] gunzip_mem Image.gz failed\n");
        return 1;
    }
    unmap_pages(gz, 32ULL * 1024ULL * 1024ULL);
    uint32_t magic = *(uint32_t *)(void *)(g_ram + KERN_OFF + 56);
    puts_c("[hv-linux] kernel decompressed "); putu_c((uint64_t)img_rc); puts_c(" B, magic="); putx_c(magic); puts_c("\n");
    if (magic != 0x644D5241U) {
        puts_c("[hv-linux] bad ARM64 kernel magic\n");
        return 1;
    }
    if (read_file_into(ird_path, g_ram + INITRD_OFF, DTB_OFF - INITRD_OFF, &initrd_len) != 0) {
        puts_c("[hv-linux] missing initrd image\n");
        return 1;
    }
    size_t dtb_len = build_guest_fdt(g_ram + DTB_OFF, 0x10000, RAM_BASE, RAM_SIZE,
                                     g_ncpus, RAM_BASE + INITRD_OFF,
                                     RAM_BASE + INITRD_OFF + initrd_len,
                                     "console=ttyAMA0 earlycon=pl011,0x09000000 rdinit=/init quiet",
                                     0);
    if (dtb_len == 0) {
        puts_c("[hv-linux] build_guest_fdt failed\n");
        return 1;
    }
    puts_c("[hv-linux] initrd="); putu_c(initrd_len); puts_c(" B, dtb="); putu_c(dtb_len); puts_c(" B\n");

    hv_vm_config_t cfg = hv_vm_config_create();
    hv_vm_config_set_ipa_granule(cfg, HV_IPA_GRANULE_4KB);
    if (hv_vm_create(cfg) != HV_SUCCESS) {
        puts_c("[hv-linux] hv_vm_create failed\n");
        return 1;
    }
    hv_gic_config_t gcfg = hv_gic_config_create();
    hv_gic_config_set_distributor_base(gcfg, GICD_BASE);
    hv_gic_config_set_redistributor_base(gcfg, GICR_BASE);
    if (hv_gic_create(gcfg) != HV_SUCCESS) {
        puts_c("[hv-linux] hv_gic_create failed\n");
        return 1;
    }
    if (hv_vm_map(g_ram, RAM_BASE, RAM_SIZE, HV_MEMORY_READ | HV_MEMORY_WRITE | HV_MEMORY_EXEC) != HV_SUCCESS) {
        puts_c("[hv-linux] hv_vm_map failed\n");
        return 1;
    }

#ifdef X1E_FREESTANDING
    int err = 0;
    uint64_t fn;
    __asm__("adrp %0, _hv_vcpu_thread_entry@PAGE\n\tadd %0, %0, _hv_vcpu_thread_entry@PAGEOFF" : "=r"(fn));
    (void)darwin_syscall6(SYS_bsdthread_register, fn, fn, 4096, 0, 0, 0, &err);
    g_thread_reg = 1;
#endif

    g_cpu_started[0] = 1;
    run_vcpu_loop(0, RAM_BASE + KERN_OFF, RAM_BASE + DTB_OFF);

    for (uint32_t i = 1; i < g_ncpus; i++) {
        if (g_cpu_started[i]) {
#ifdef X1E_FREESTANDING
            while (!__atomic_load_n(&g_cpu_done[i], __ATOMIC_ACQUIRE)) yield_cpu();
#else
            pthread_join(g_cpu_tid[i], NULL);
#endif
        }
    }
    (void)hv_vm_destroy();
    if (__atomic_load_n(&g_saw_pass, __ATOMIC_ACQUIRE)) {
        puts_c("HVLIB LINUX RESULT: PASS (cpus="); putu_c(g_ncpus); puts_c(")\n");
        return 0;
    } else {
        puts_c("HVLIB LINUX RESULT: FAIL (no guest pass marker, cpus="); putu_c(g_ncpus); puts_c(")\n");
        return 1;
    }
}

#ifdef X1E_FREESTANDING
__attribute__((used)) static void hv_linux_main(uint64_t *sp) {
    int err = 0;
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    int rc = hv_linux_run(argc, argv);
    (void)darwin_syscall6(SYS_exit, (uint64_t)rc, 0, 0, 0, 0, 0, &err);
    for (;;) {}
}
ENTRY("_hv_linux_main")
#else
int main(int argc, char **argv) {
    return hv_linux_run(argc, argv);
}
#endif
