/* Clean-room freestanding ARM64 VMM for XNU (EL1) on our EL2 monitor (V3).
 * Loads an ARM64 Linux Image or Image.gz, initrd, and builds a minimal FDT.
 * Emulates GICv3 (GICD/GICR + LR injection), PL011 UART, PSCI 1.0/0.2 + SMCCC 1.1,
 * TID3 ID register filtering, trapped sysregs, and multi-vCPU (via bsdthread_create).
 * Never forwards guest SMC/HVC to firmware.
 */
#include "e4_common.h"
#include "x1e_vm_uapi.h"
#include "gunzip.h"
#include "fdt.h"

#define VMM_TAG "[x1e-vmm] "
#define SYS_ioctl 54
#define SYS_lseek 199
#define SYS_kill  37
#define SYS_ulock_wait 515
#define SYS_ulock_wake 516
#define SYS_bsdthread_terminate 361
#define UL_COMPARE_AND_WAIT 1U
#define ULF_WAKE_ALL        0x00000100U
#define ULF_NO_ERRNO        0x01000000U
#define SEEK_END  2

#define GUEST_RAM_BASE   0x40000000ULL
#ifndef GUEST_RAM_SIZE
#define GUEST_RAM_SIZE   0x10000000ULL   /* 256 MiB */
#endif
#define GUEST_INITRD_OFF 0x08000000ULL   /* 128 MiB */
#define GUEST_DTB_OFF    (GUEST_RAM_SIZE - 0x00400000ULL)   /* 4 MiB below top of RAM */

#define GICD_BASE        0x08000000ULL
#define GICD_SIZE        0x00010000ULL
#define GICR_BASE        0x080A0000ULL
#define GICR_STRIDE      0x00020000ULL
#define GICR_TOTAL_SIZE  (GICR_STRIDE * X1E_VM_MAX_VCPUS)

#define PL011_BASE       0x09000000ULL
#define PL011_SIZE       0x00001000ULL
#define PL011_IRQ        33U

#define VIRTIO_BASE      0x0A000000ULL
#define VIRTIO_SIZE      0x00001000ULL
#define VIRTIO_IRQ       48U

#define VIRTIO_BLK_BASE  0x0A001000ULL
#define VIRTIO_BLK_SIZE  0x00001000ULL
#define VIRTIO_BLK_IRQ   49U

#define VIRTIO_FS_BASE   0x0A002000ULL
#define VIRTIO_FS_SIZE   0x00001000ULL
#define VIRTIO_FS_IRQ    50U

#define GIC_MAX_IRQS     128U

/* Optional hook compiled in for Stage C (virtio-vsock). */
#ifdef VMM_WITH_VSOCK
extern void vsock_init(uint8_t *ram, uint64_t ram_base, uint64_t ram_size, int cons_fd);
extern uint64_t vsock_mmio_read(uint64_t off, unsigned size);
extern void vsock_mmio_write(uint64_t off, unsigned size, uint64_t val);
extern int vsock_irq_level(void);
extern int vsock_has_active_conns(void);
extern void vsock_add_forward(uint16_t host_port, uint32_t guest_port);
extern void vsock_poll(void);
extern void vsock_shutdown(void);
#endif

/* Optional hooks compiled in for Stage D3 (virtio-blk + virtio-fs). */
#ifdef VMM_WITH_D3
extern void vblk_init(uint8_t *ram, uint64_t ram_base, uint64_t ram_size, int cons_fd);
extern uint64_t vblk_mmio_read(uint64_t off, unsigned size);
extern void vblk_mmio_write(uint64_t off, unsigned size, uint64_t val);
extern int vblk_irq_level(void);
extern void vblk_shutdown_stats(void);
extern void vfs_init(uint8_t *ram, uint64_t ram_base, uint64_t ram_size, int cons_fd);
extern uint64_t vfs_mmio_read(uint64_t off, unsigned size);
extern void vfs_mmio_write(uint64_t off, unsigned size, uint64_t val);
extern int vfs_irq_level(void);
extern int vfs_verify_host_view(void);
#endif

static int g_cons = 1;
static int g_vmfd = -1;
static uint64_t g_vm_id = 0;
static uint8_t *g_ram = 0;
static uint32_t g_ncpus = 1;
static uint32_t g_n_lr = 4;
static uint64_t g_cntfrq = 19200000ULL;
static uint64_t g_host_midr = 0;
static uint64_t g_host_isar0 = 0;
static volatile int g_vm_exit = 0;       /* 1 = SYSTEM_OFF, 2 = SYSTEM_RESET, 3 = error */
static uint64_t g_total_exits = 0;
static volatile int g_unhandled_logs = 0;
static uint32_t g_io_lock = 0;
static uint32_t g_gic_lock = 0;
static uint32_t g_gicd_spi_dirty = 0;
static uint32_t g_uart_lock = 0;

/* vCPU state */
struct vcpu_ctx {
    uint32_t id;
    volatile uint32_t started;
    volatile uint32_t exited;
    uint32_t gicr_lock;
    uint32_t wake_seq;
    struct x1e_uapi_vcpu *regs;
    uint32_t gicr_isenabler0;
    uint32_t gicr_igroup0;
    uint32_t gicr_igrpmod0;
    uint32_t gicr_ispendr0;
    uint32_t gicr_icfgr[2];
    uint8_t  gicr_prio[32];
    uint8_t  lr_active_intid[8]; /* 0 = free slot */
    uint8_t  pad[8];
    uint64_t lr_active_id[8];
    uint64_t last_pc;
    uint64_t same_pc_tick;
    int      stall_logged;
    uint8_t  stack[65536] __attribute__((aligned(16)));
    uint8_t  tsd[512] __attribute__((aligned(16)));
} __attribute__((aligned(64)));
static struct vcpu_ctx g_vcpus[X1E_VM_MAX_VCPUS];

/* GICD state */
static uint32_t g_gicd_ctlr = 0x10; /* ARE_NS = 1 */
static uint32_t g_gicd_igroup[GIC_MAX_IRQS / 32];
static uint32_t g_gicd_isenabler[GIC_MAX_IRQS / 32];
static uint32_t g_gicd_ispendr[GIC_MAX_IRQS / 32];
static uint32_t g_gicd_icfgr[GIC_MAX_IRQS / 16];
static uint32_t g_gicd_igrpmod[GIC_MAX_IRQS / 32];
static uint8_t  g_gicd_prio[GIC_MAX_IRQS];
static uint64_t g_gicd_irouter[GIC_MAX_IRQS];

/* PL011 state */
static uint32_t g_uart_cr = 0x300;
static uint32_t g_uart_imsc = 0;
static uint32_t g_uart_ris = 0;
static uint32_t g_uart_lcrh = 0;
static uint32_t g_uart_ibrd = 0;
static uint32_t g_uart_fbrd = 0;
static uint32_t g_uart_ifls = 0;
static char g_uart_line[192];
static size_t g_uart_len = 0;
static int g_saw_guest_pass = 0;

static inline void spin_lock(volatile uint32_t *lk) {
    while (__atomic_exchange_n(lk, 1U, __ATOMIC_ACQUIRE)) yield_cpu();
}
static inline void spin_unlock(volatile uint32_t *lk) {
    __atomic_store_n(lk, 0U, __ATOMIC_RELEASE);
}

static inline void vcpu_wake(struct vcpu_ctx *vc) {
    __atomic_add_fetch(&vc->wake_seq, 1U, __ATOMIC_RELEASE);
    (void)darwin_syscall6(SYS_ulock_wake,
                          UL_COMPARE_AND_WAIT | ULF_WAKE_ALL | ULF_NO_ERRNO,
                          (uint64_t)&vc->wake_seq, 0, 0, 0, 0, 0);
}

static inline void vcpu_wake_all(void) {
    for (uint32_t i = 0; i < g_ncpus; i++) {
        vcpu_wake(&g_vcpus[i]);
    }
}

static int64_t sys_ioctl(int fd, unsigned long req, void *arg) {
    int err = 0;
    int64_t r = darwin_syscall6(SYS_ioctl, (uint64_t)fd, (uint64_t)req, (uint64_t)arg, 0, 0, 0, &err);
    return r < 0 ? -err : r;
}

static int64_t sys_lseek(int fd, int64_t off, int whence) {
    int err = 0;
    int64_t r = darwin_syscall6(SYS_lseek, (uint64_t)fd, (uint64_t)off, (uint64_t)whence, 0, 0, 0, &err);
    return r < 0 ? -err : r;
}

static void vmm_log(struct line *l) {
    spin_lock(&g_io_lock);
    say(g_cons, l);
    spin_unlock(&g_io_lock);
}

static void vmm_puts(const char *s) {
    spin_lock(&g_io_lock);
    fd_puts(g_cons, s);
    spin_unlock(&g_io_lock);
}

static int str_contains(const char *hay, const char *needle) {
    size_t nl = x1e_strlen(needle);
    if (!nl) return 1;
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (j < nl && hay[i + j] == needle[j]) j++;
        if (j == nl) return 1;
    }
    return 0;
}

static void uart_flush_locked(void) {
    if (g_uart_len == 0) return;
    g_uart_line[g_uart_len] = 0;
    if (str_contains(g_uart_line, "V3A GUEST RESULT: PASS") ||
        str_contains(g_uart_line, "V3B RESULT: PASS") ||
        str_contains(g_uart_line, "V3C DOCKERD READY") ||
        str_contains(g_uart_line, "V3D2 DOCKERD READY") ||
        str_contains(g_uart_line, "V3D3 DOCKERD READY")) {
        g_saw_guest_pass = 1;
    }
    struct line l = { .n = 0 };
    put(&l, "[linux-vm] ");
    put(&l, g_uart_line);
    vmm_log(&l);
    g_uart_len = 0;
}

static void uart_putc(char ch) {
    if (ch == '\r') return;
    spin_lock(&g_uart_lock);
    if (ch == '\n') {
        uart_flush_locked();
    } else {
        if (ch >= 0x20 && ch <= 0x7E) {
            if (g_uart_len >= sizeof(g_uart_line) - 1) uart_flush_locked();
            g_uart_line[g_uart_len++] = ch;
        }
    }
    spin_unlock(&g_uart_lock);
}

static int pl011_irq_level(void) {
    return (g_uart_ris & g_uart_imsc) != 0;
}

static uint64_t pl011_read(uint64_t off) {
    switch (off) {
    case 0x000: return 0;
    case 0x018: return 0x90;    /* TXFE | RXFE */
    case 0x024: return g_uart_ibrd;
    case 0x028: return g_uart_fbrd;
    case 0x02C: return g_uart_lcrh;
    case 0x030: return g_uart_cr;
    case 0x034: return g_uart_ifls;
    case 0x038: return g_uart_imsc;
    case 0x03C: return g_uart_ris;
    case 0x040: return g_uart_ris & g_uart_imsc;
    case 0xFE0: return 0x11;
    case 0xFE4: return 0x10;
    case 0xFE8: return 0x14;
    case 0xFEC: return 0x00;
    case 0xFF0: return 0x0D;
    case 0xFF4: return 0xF0;
    case 0xFF8: return 0x05;
    case 0xFFC: return 0xB1;
    default:    return 0;
    }
}

static void pl011_write(uint64_t off, uint64_t val) {
    switch (off) {
    case 0x000:
        uart_putc((char)(val & 0xFF));
        g_uart_ris |= (1U << 5); /* TXRIS */
        __atomic_store_n(&g_gicd_spi_dirty, 1U, __ATOMIC_RELEASE);
        break;
    case 0x024: g_uart_ibrd = (uint32_t)val; break;
    case 0x028: g_uart_fbrd = (uint32_t)val; break;
    case 0x02C: g_uart_lcrh = (uint32_t)val; break;
    case 0x030: g_uart_cr = (uint32_t)val; break;
    case 0x034: g_uart_ifls = (uint32_t)val; break;
    case 0x038:
        g_uart_imsc = (uint32_t)val;
        if (g_uart_ris & g_uart_imsc) __atomic_store_n(&g_gicd_spi_dirty, 1U, __ATOMIC_RELEASE);
        break;
    case 0x044: g_uart_ris &= ~(uint32_t)val; break;
    default: break;
    }
}

/* ---- GICv3 Distributor & Redistributor ---- */
static uint64_t gicd_read(uint64_t off, unsigned size) {
    spin_lock(&g_gic_lock);
    uint64_t v = 0;
    if (off == 0x0000) v = 0x10U | (g_gicd_ctlr & 3U);
    else if (off == 0x0004) v = (GIC_MAX_IRQS / 32U - 1U); /* 128 IRQs */
    else if (off == 0x0008) v = 0x0102043BU;
    else if (off == 0xFFE8) v = 0x30U;                     /* GICv3 ArchRev=3 */
    else if (off >= 0x0080 && off < 0x0080 + 16) v = g_gicd_igroup[(off - 0x0080) / 4];
    else if (off >= 0x0100 && off < 0x0100 + 16) v = g_gicd_isenabler[(off - 0x0100) / 4];
    else if (off >= 0x0180 && off < 0x0180 + 16) v = g_gicd_isenabler[(off - 0x0180) / 4];
    else if (off >= 0x0200 && off < 0x0200 + 16) v = g_gicd_ispendr[(off - 0x0200) / 4];
    else if (off >= 0x0280 && off < 0x0280 + 16) v = g_gicd_ispendr[(off - 0x0280) / 4];
    else if (off >= 0x0400 && off < 0x0400 + GIC_MAX_IRQS) {
        size_t i = off - 0x0400;
        for (unsigned k = 0; k < size && i + k < GIC_MAX_IRQS; k++)
            v |= (uint64_t)g_gicd_prio[i + k] << (k * 8);
    } else if (off >= 0x0C00 && off < 0x0C00 + 32) {
        v = g_gicd_icfgr[(off - 0x0C00) / 4];
    } else if (off >= 0x0D00 && off < 0x0D00 + 16) {
        v = g_gicd_igrpmod[(off - 0x0D00) / 4];
    } else if (off >= 0x6000 && off < 0x6000 + GIC_MAX_IRQS * 8) {
        uint32_t idx = (uint32_t)((off - 0x6000) / 8);
        v = g_gicd_irouter[idx];
        if (off & 4) v >>= 32;
    }
    spin_unlock(&g_gic_lock);
    return v;
}

static void gicd_write(uint64_t off, unsigned size, uint64_t val) {
    spin_lock(&g_gic_lock);
    if (off == 0x0000) g_gicd_ctlr = (uint32_t)(val & 3U) | 0x10U;
    else if (off >= 0x0080 && off < 0x0080 + 16) g_gicd_igroup[(off - 0x0080) / 4] = (uint32_t)val;
    else if (off >= 0x0100 && off < 0x0100 + 16) { g_gicd_isenabler[(off - 0x0100) / 4] |= (uint32_t)val; __atomic_store_n(&g_gicd_spi_dirty, 1U, __ATOMIC_RELEASE); }
    else if (off >= 0x0180 && off < 0x0180 + 16) g_gicd_isenabler[(off - 0x0180) / 4] &= ~(uint32_t)val;
    else if (off >= 0x0200 && off < 0x0200 + 16) { g_gicd_ispendr[(off - 0x0200) / 4] |= (uint32_t)val; __atomic_store_n(&g_gicd_spi_dirty, 1U, __ATOMIC_RELEASE); }
    else if (off >= 0x0280 && off < 0x0280 + 16) g_gicd_ispendr[(off - 0x0280) / 4] &= ~(uint32_t)val;
    else if (off >= 0x0400 && off < 0x0400 + GIC_MAX_IRQS) {
        size_t i = off - 0x0400;
        for (unsigned k = 0; k < size && i + k < GIC_MAX_IRQS; k++)
            g_gicd_prio[i + k] = (uint8_t)((val >> (k * 8)) & 0xFF);
    } else if (off >= 0x0C00 && off < 0x0C00 + 32) {
        g_gicd_icfgr[(off - 0x0C00) / 4] = (uint32_t)val;
    } else if (off >= 0x0D00 && off < 0x0D00 + 16) {
        g_gicd_igrpmod[(off - 0x0D00) / 4] = (uint32_t)val;
    } else if (off >= 0x6000 && off < 0x6000 + GIC_MAX_IRQS * 8) {
        uint32_t idx = (uint32_t)((off - 0x6000) / 8);
        if (size == 8) g_gicd_irouter[idx] = val;
        else if (off & 4) g_gicd_irouter[idx] = (g_gicd_irouter[idx] & 0xFFFFFFFFULL) | (val << 32);
        else g_gicd_irouter[idx] = (g_gicd_irouter[idx] & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL);
        __atomic_store_n(&g_gicd_spi_dirty, 1U, __ATOMIC_RELEASE);
    }
    spin_unlock(&g_gic_lock);
}

static uint64_t gicr_read(uint64_t off, unsigned size) {
    uint32_t cpu = (uint32_t)(off / GICR_STRIDE);
    uint64_t roff = off % GICR_STRIDE;
    if (cpu >= g_ncpus) return 0;
    struct vcpu_ctx *vc = &g_vcpus[cpu];
    spin_lock(&vc->gicr_lock);
    uint64_t v = 0;
    if (roff < 0x10000) {
        if (roff == 0x0000) v = 0;
        else if (roff == 0x0004) v = 0x0102043BU;
        else if (roff == 0x0008 || roff == 0x000C) {
            uint64_t typer = ((uint64_t)cpu << 32) | ((uint64_t)cpu << 8) | (cpu == g_ncpus - 1 ? 0x10ULL : 0ULL);
            v = (roff == 0x000C) ? (typer >> 32) : typer;
        } else if (roff == 0x0014) v = 0;    /* WAKER: awake */
        else if (roff == 0xFFE8) v = 0x30U;  /* ArchRev=3 */
    } else {
        uint64_t soff = roff - 0x10000;
        if (soff == 0x0080) v = vc->gicr_igroup0;
        else if (soff == 0x0100 || soff == 0x0180) v = vc->gicr_isenabler0;
        else if (soff == 0x0200 || soff == 0x0280) v = __atomic_load_n(&vc->gicr_ispendr0, __ATOMIC_RELAXED);
        else if (soff >= 0x0400 && soff < 0x0420) {
            size_t i = soff - 0x0400;
            for (unsigned k = 0; k < size && i + k < 32; k++)
                v |= (uint64_t)vc->gicr_prio[i + k] << (k * 8);
        } else if (soff == 0x0C00) v = vc->gicr_icfgr[0];
        else if (soff == 0x0C04) v = vc->gicr_icfgr[1];
        else if (soff == 0x0D00) v = vc->gicr_igrpmod0;
    }
    spin_unlock(&vc->gicr_lock);
    return v;
}

static void gicr_write(uint64_t off, unsigned size, uint64_t val) {
    uint32_t cpu = (uint32_t)(off / GICR_STRIDE);
    uint64_t roff = off % GICR_STRIDE;
    if (cpu >= g_ncpus) return;
    struct vcpu_ctx *vc = &g_vcpus[cpu];
    int wake = 0;
    spin_lock(&vc->gicr_lock);
    if (roff >= 0x10000) {
        uint64_t soff = roff - 0x10000;
        if (soff == 0x0080) vc->gicr_igroup0 = (uint32_t)val;
        else if (soff == 0x0100) { vc->gicr_isenabler0 |= (uint32_t)val; wake = 1; }
        else if (soff == 0x0180) vc->gicr_isenabler0 &= ~(uint32_t)val;
        else if (soff == 0x0200) { __atomic_fetch_or(&vc->gicr_ispendr0, (uint32_t)val, __ATOMIC_RELEASE); wake = 1; }
        else if (soff == 0x0280) __atomic_fetch_and(&vc->gicr_ispendr0, ~(uint32_t)val, __ATOMIC_RELEASE);
        else if (soff >= 0x0400 && soff < 0x0420) {
            size_t i = soff - 0x0400;
            for (unsigned k = 0; k < size && i + k < 32; k++)
                vc->gicr_prio[i + k] = (uint8_t)((val >> (k * 8)) & 0xFF);
        } else if (soff == 0x0C00) vc->gicr_icfgr[0] = (uint32_t)val;
        else if (soff == 0x0C04) vc->gicr_icfgr[1] = (uint32_t)val;
        else if (soff == 0x0D00) vc->gicr_igrpmod0 = (uint32_t)val;
    }
    spin_unlock(&vc->gicr_lock);
    if (wake && cpu != 0) vcpu_wake(vc);
}

static inline uint64_t make_lr(uint32_t intid, uint8_t prio) {
    return (1ULL << 62) | (1ULL << 60) | ((uint64_t)prio << 48) | intid;
}

static int vgic_evict_pending_spi(struct x1e_uapi_vcpu *r, uint32_t nlr) {
    for (uint32_t i = 0; i < nlr; i++) {
        uint64_t lr = r->ich_lr[i];
        if ((lr >> 62) == 1ULL && (uint32_t)(lr & 0xFFFFFFFFU) >= 32U) {
            r->ich_lr[i] = 0;
            return (int)i;
        }
    }
    return -1;
}

static int vgic_queue_lr(struct x1e_uapi_vcpu *r, uint32_t nlr, uint32_t intid, uint8_t prio, int allow_pa, int evict_spi) {
    for (uint32_t i = 0; i < nlr; i++) {
        uint64_t lr = r->ich_lr[i];
        uint64_t st = lr >> 62;
        if (st != 0 && (uint32_t)(lr & 0xFFFFFFFFU) == intid) {
            if (allow_pa) {
                if (st == 2ULL) {
                    /* Active -> Pending+Active (3) for edge-triggered SGIs. */
                    r->ich_lr[i] = lr | (1ULL << 62);
                    return 1;
                }
                if (st == 1ULL || st == 3ULL) {
                    /* Edge-triggered SGI already pending in LR: coalesce and clear ispendr0. */
                    return 1;
                }
            }
            return 0;
        }
    }
    for (uint32_t i = 0; i < nlr; i++) {
        if ((r->ich_lr[i] >> 62) == 0) {
            r->ich_lr[i] = make_lr(intid, prio);
            return 1;
        }
    }
    if (evict_spi) {
        int slot = vgic_evict_pending_spi(r, nlr);
        if (slot >= 0) {
            r->ich_lr[slot] = make_lr(intid, prio);
            return 1;
        }
    }
    return 0;
}

static void vgic_reap(struct vcpu_ctx *vc) {
    struct x1e_uapi_vcpu *r = vc->regs;
    uint32_t nlr = __atomic_load_n(&g_n_lr, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < nlr; i++) {
        if ((r->ich_lr[i] >> 62) == 0) r->ich_lr[i] = 0;
    }
}

static int vgic_sync(struct vcpu_ctx *vc) {
    struct x1e_uapi_vcpu *r = vc->regs;
    uint32_t nlr = __atomic_load_n(&g_n_lr, __ATOMIC_ACQUIRE);
    int queued = 0;

    /* Virtual timer (PPI 27): evaluate against physical counter (CNTVOFF_EL2 = 0). */
    int vtimer_fired = ((r->cntv_ctl & 3ULL) == 1ULL) &&
                       (((r->cntv_ctl & 4ULL) != 0ULL) || counter() >= r->cntv_cval);

    /* Fast per-vCPU GICR path: priority order (1) PPI 27, (2) SGIs/other PPIs. */
    spin_lock(&vc->gicr_lock);
    uint32_t en0 = vc->gicr_isenabler0;
    if (vtimer_fired && (en0 & (1U << 27))) {
        if (vgic_queue_lr(r, nlr, 27, vc->gicr_prio[27] ? vc->gicr_prio[27] : 0x80, 0, 1))
            queued++;
    }
    uint32_t pend0 = __atomic_load_n(&vc->gicr_ispendr0, __ATOMIC_ACQUIRE);
    uint32_t deliver0 = pend0 & en0;
    if (deliver0) {
        for (uint32_t id = 0; id < 32; id++) {
            if (deliver0 & (1U << id)) {
                int is_sgi = (id < 16U);
                if (vgic_queue_lr(r, nlr, id, vc->gicr_prio[id] ? vc->gicr_prio[id] : 0x80, is_sgi, is_sgi)) {
                    __atomic_fetch_and(&vc->gicr_ispendr0, ~(1U << id), __ATOMIC_RELEASE);
                    queued++;
                }
            }
        }
    }
    spin_unlock(&vc->gicr_lock);

    /* (3) Deliver SPIs routed to this vCPU (when GICD EnableGrp1NS is on). */
    int need_spi = (__atomic_load_n(&g_gicd_ctlr, __ATOMIC_RELAXED) & 2U) &&
                   (pl011_irq_level() ||
#ifdef VMM_WITH_VSOCK
                    vsock_irq_level() ||
#endif
#ifdef VMM_WITH_D3
                    vblk_irq_level() || vfs_irq_level() ||
#endif
                    __atomic_load_n(&g_gicd_spi_dirty, __ATOMIC_ACQUIRE) != 0);
    if (need_spi) {
        spin_lock(&g_gic_lock);
        if (g_gicd_ctlr & 2U) {
            if (pl011_irq_level()) g_gicd_ispendr[PL011_IRQ / 32] |= (1U << (PL011_IRQ % 32));
            else g_gicd_ispendr[PL011_IRQ / 32] &= ~(1U << (PL011_IRQ % 32));
#ifdef VMM_WITH_VSOCK
            if (vsock_irq_level()) g_gicd_ispendr[VIRTIO_IRQ / 32] |= (1U << (VIRTIO_IRQ % 32));
            else g_gicd_ispendr[VIRTIO_IRQ / 32] &= ~(1U << (VIRTIO_IRQ % 32));
#endif
#ifdef VMM_WITH_D3
            if (vblk_irq_level()) g_gicd_ispendr[VIRTIO_BLK_IRQ / 32] |= (1U << (VIRTIO_BLK_IRQ % 32));
            else g_gicd_ispendr[VIRTIO_BLK_IRQ / 32] &= ~(1U << (VIRTIO_BLK_IRQ % 32));
            if (vfs_irq_level()) g_gicd_ispendr[VIRTIO_FS_IRQ / 32] |= (1U << (VIRTIO_FS_IRQ % 32));
            else g_gicd_ispendr[VIRTIO_FS_IRQ / 32] &= ~(1U << (VIRTIO_FS_IRQ % 32));
#endif
            int any_spi = 0;
            for (uint32_t id = 32; id < GIC_MAX_IRQS; id++) {
                uint32_t w = id / 32, b = 1U << (id % 32);
                if (!(g_gicd_isenabler[w] & b) || !(g_gicd_ispendr[w] & b)) continue;
                any_spi = 1;
                uint32_t target = (uint32_t)(g_gicd_irouter[id] & 0xFF);
                if (target != vc->id) continue;
                if (vgic_queue_lr(r, nlr, id, g_gicd_prio[id] ? g_gicd_prio[id] : 0xA0, 0, 0))
                    queued++;
            }
            if (!any_spi) __atomic_store_n(&g_gicd_spi_dirty, 0U, __ATOMIC_RELEASE);
        }
        spin_unlock(&g_gic_lock);
    }

    for (uint32_t i = 0; i < nlr; i++) {
        if ((r->ich_lr[i] >> 62) != 0) return 1;
    }
    return queued > 0;
}

/* ---- Guest register accessors ---- */
static uint64_t get_x(struct x1e_uapi_vcpu *r, unsigned rt) {
    return rt < 31 ? r->x[rt] : 0;
}
static void set_x(struct x1e_uapi_vcpu *r, unsigned rt, uint64_t val) {
    if (rt < 31) r->x[rt] = val;
}

/* ---- Multi-vCPU thread startup (PSCI CPU_ON) ---- */
static void vcpu_run_loop(struct vcpu_ctx *vc);
__attribute__((used)) static void vcpu_thread_main(uint64_t arg) {
    struct vcpu_ctx *vc = &g_vcpus[arg];
    vcpu_run_loop(vc);
    __atomic_store_n(&vc->exited, 1U, __ATOMIC_RELEASE);
    (void)darwin_syscall6(SYS_bsdthread_terminate, 0, 0, 0, 0, 0, 0, 0);
    for (;;) sleep_us(100000);
}
__asm__(".text\n.p2align 2\n_vcpu_thread_entry:\n\tmov x0, x3\n\tmov x29, #0\n\tmov x30, #0\n\tbl _vcpu_thread_main\n\tbrk #2\n");
extern void vcpu_thread_entry(void);
static int g_thread_reg = 0;

static int64_t start_secondary_vcpu(uint64_t mpidr, uint64_t entry, uint64_t ctx) {
    if (mpidr >= g_ncpus || mpidr == 0) return -2; /* INVALID_PARAMETERS */
    struct vcpu_ctx *vc = &g_vcpus[mpidr];
    if (__atomic_exchange_n(&vc->started, 1U, __ATOMIC_ACQ_REL)) return -4; /* ALREADY_ON */

    if (!g_thread_reg) {
        uint64_t fn;
        __asm__("adrp %0, _vcpu_thread_entry@PAGE\n\tadd %0, %0, _vcpu_thread_entry@PAGEOFF" : "=r"(fn));
        int err = 0;
        (void)darwin_syscall6(SYS_bsdthread_register, fn, fn, 4096, 0, 0, 0, &err);
        g_thread_reg = 1;
    }

    struct x1e_uapi_vcpu *r = vc->regs;
    memset(r, 0, sizeof(*r));
    r->x[0] = ctx;
    r->pc = entry;
    r->pstate = 0x3C5;
    r->sctlr = 0x30D00980ULL;
    r->cpacr = 3ULL << 20;
    r->mpidr = 0x80000000ULL | mpidr;
    r->ctrl_flags = X1E_VCPU_FLAG_VGIC | X1E_VCPU_FLAG_TID3;
    r->ich_vmcr = (0xFFULL << 24) | 2ULL;

    struct x1e_vm_vcpu_add_req add = { .vcpu_id = (uint32_t)mpidr, .user_vcpu_va = (uint64_t)r };
    if (sys_ioctl(g_vmfd, X1E_VM_IOC_VCPU_ADD, &add) < 0) {
        __atomic_store_n(&vc->started, 0U, __ATOMIC_RELEASE);
        return -3;
    }

    uint64_t fn;
    __asm__("adrp %0, _vcpu_thread_entry@PAGE\n\tadd %0, %0, _vcpu_thread_entry@PAGEOFF" : "=r"(fn));
    uint8_t *tstack = (uint8_t *)map_pages(65536ULL, 0);
    if (!tstack) tstack = vc->stack;
    int err = 0;
    int64_t rc = darwin_syscall6(SYS_bsdthread_create, fn, mpidr,
                                 (uint64_t)(tstack + 65536ULL),
                                 (uint64_t)&vc->tsd[0], 0x01000000, 0, &err);
    if (rc == -1) {
        __atomic_store_n(&vc->started, 0U, __ATOMIC_RELEASE);
        return -3;
    }
    return 0;
}

/* ---- PSCI / SMCCC handler ---- */
static int handle_hypercall(struct vcpu_ctx *vc, int is_smc) {
    struct x1e_uapi_vcpu *r = vc->regs;
    uint32_t fn = (uint32_t)r->x[0];
    int64_t ret = -1; /* NOT_SUPPORTED */

    switch (fn) {
    case 0x80000000U: ret = 0x00010001; break;             /* SMCCC_VERSION 1.1 */
    case 0x80000001U: ret = -1; break;                     /* SMCCC_ARCH_FEATURES */
    case 0x84000000U: ret = 0x00010000; break;             /* PSCI_VERSION 1.0 */
    case 0x8400000AU: {                                    /* PSCI_FEATURES */
        uint32_t q = (uint32_t)r->x[1];
        if (q == 0x84000000U || q == 0x84000002U || q == 0xC4000003U || q == 0x84000003U ||
            q == 0xC4000004U || q == 0x84000004U || q == 0x84000006U ||
            q == 0x84000008U || q == 0x84000009U || q == 0xC4000001U || q == 0x80000000U)
            ret = 0;
        else
            ret = -1;
        break;
    }
    case 0x84000006U: ret = 2; break;                      /* MIGRATE_INFO_TYPE: TOS absent */
    case 0xC4000001U:
    case 0x84000001U: ret = 0; break;                      /* CPU_SUSPEND: no-op */
    case 0x84000002U:                                      /* CPU_OFF */
        __atomic_store_n(&vc->exited, 1U, __ATOMIC_RELEASE);
        return 1;
    case 0xC4000003U:
    case 0x84000003U:                                      /* CPU_ON */
        ret = start_secondary_vcpu(r->x[1], r->x[2], r->x[3]);
        break;
    case 0xC4000004U:
    case 0x84000004U: {                                    /* AFFINITY_INFO */
        uint64_t t = r->x[1];
        if (t >= g_ncpus) ret = -2;
        else ret = __atomic_load_n(&g_vcpus[t].started, __ATOMIC_ACQUIRE) ? 0 : 1;
        break;
    }
    case 0x84000008U:                                      /* SYSTEM_OFF */
        spin_lock(&g_uart_lock); uart_flush_locked(); spin_unlock(&g_uart_lock);
        __atomic_store_n(&g_vm_exit, 1, __ATOMIC_RELEASE);
        vcpu_wake_all();
        return 1;
    case 0x84000009U:                                      /* SYSTEM_RESET */
    case 0xC4000012U:                                      /* SYSTEM_RESET2 */
        spin_lock(&g_uart_lock); uart_flush_locked(); spin_unlock(&g_uart_lock);
        __atomic_store_n(&g_vm_exit, 2, __ATOMIC_RELEASE);
        vcpu_wake_all();
        return 1;
    default:
        ret = -1;
        break;
    }
    r->x[0] = (uint64_t)ret;
    if (is_smc) r->pc += 4;
    return 0;
}

/* ---- System register trap handler (EC = 0x18) ---- */
static void handle_sysreg(struct vcpu_ctx *vc, uint64_t esr) {
    struct x1e_uapi_vcpu *r = vc->regs;
    unsigned op0 = (esr >> 20) & 3;
    unsigned op2 = (esr >> 17) & 7;
    unsigned op1 = (esr >> 14) & 7;
    unsigned crn = (esr >> 10) & 15;
    unsigned rt  = (esr >> 5)  & 31;
    unsigned crm = (esr >> 1)  & 15;
    unsigned is_read = (esr & 1);

    /* ICC_SGI1R_EL1: op0=3, op1=0, crn=12, crm=11, op2=5 */
    if (!is_read && op0 == 3 && op1 == 0 && crn == 12 && crm == 11 && op2 == 5) {
        uint64_t val = get_x(r, rt);
        uint32_t intid = (uint32_t)((val >> 24) & 15U);
        uint32_t tlist = (uint32_t)(val & 0xFFFFU);
        uint32_t irm   = (uint32_t)((val >> 40) & 1U);
        if (irm || ((val & 0x00FF00FF00FF0000ULL) == 0)) {
            for (uint32_t i = 0; i < g_ncpus; i++) {
                if (irm ? (i != vc->id) : ((tlist & (1U << i)) != 0)) {
                    __atomic_fetch_or(&g_vcpus[i].gicr_ispendr0, 1U << intid, __ATOMIC_RELEASE);
                    vcpu_wake(&g_vcpus[i]);
                }
            }
        }
        r->pc += 4;
        return;
    }

    /* TID3 ID registers: op0=3, op1=0, crn=0, is_read=1 */
    if (is_read && op0 == 3 && op1 == 0 && crn == 0) {
        uint64_t v = 0;
        if (crm == 0 && op2 == 0) {
            v = g_host_midr;
        } else if (crm == 4 && op2 == 0) {
            /* ID_AA64PFR0_EL1: EL0/EL1 AArch64, FP/AdvSIMD=0, GIC=1; no SVE/AMU/RAS/CSV/DIT/MPAM. */
            v = 0x01000011ULL;
        } else if (crm == 5 && op2 == 0) {
            /* ID_AA64DFR0_EL1: DebugVer=6, PMUVer=0, no trace/SPE. */
            v = 0x00000006ULL;
        } else if (crm == 6 && op2 == 0) {
            /* ID_AA64ISAR0_EL1: expose basic CRC32/AES/SHA/Atomics(LSE) from host. */
            v = g_host_isar0;
        } else if (crm == 7 && op2 == 0) {
            /* ID_AA64MMFR0_EL1: PARange=2 (40-bit), ASIDBits=2 (16-bit), TGran16=0 (no), TGran64=0xF (no), TGran4=0 (yes), ECV=0. */
            v = 0x000000000F000022ULL;
        } else if (crm == 0 && op2 == 5) {
            v = r->mpidr;
        }
        set_x(r, rt, v);
        r->pc += 4;
        return;
    }

    /* All other trapped sysregs (debug, PMU, CNTP_*, ACTLR, vendor): RAZ/WI. */
    if (is_read) set_x(r, rt, 0);
    r->pc += 4;
}

/* ---- Stage-2 MMIO dispatcher ---- */
static void handle_data_abort(struct vcpu_ctx *vc, uint64_t esr, uint64_t ipa) {
    struct x1e_uapi_vcpu *r = vc->regs;
    unsigned isv = (esr >> 24) & 1;
    unsigned sas = (esr >> 22) & 3;
    unsigned srt = (esr >> 16) & 31;
    unsigned wnr = (esr >> 6)  & 1;
    unsigned size = 1U << sas;

    if (!isv) {
        if (__atomic_fetch_add(&g_unhandled_logs, 1, __ATOMIC_RELAXED) < 16) {
            struct line l = { .n = 0 };
            put(&l, VMM_TAG "data abort without ISV at IPA "); hex(&l, ipa); put(&l, " ESR "); hex(&l, esr);
            vmm_log(&l);
        }
        r->pc += 4;
        return;
    }

    uint64_t wval = wnr ? get_x(r, srt) : 0;
    uint64_t rval = 0;
    int kick_cpu0 = 0;

    if (ipa >= GICD_BASE && ipa < GICD_BASE + GICD_SIZE) {
        if (wnr) gicd_write(ipa - GICD_BASE, size, wval);
        else rval = gicd_read(ipa - GICD_BASE, size);
    } else if (ipa >= GICR_BASE && ipa < GICR_BASE + GICR_TOTAL_SIZE) {
        if (wnr) gicr_write(ipa - GICR_BASE, size, wval);
        else rval = gicr_read(ipa - GICR_BASE, size);
    } else if (ipa >= PL011_BASE && ipa < PL011_BASE + PL011_SIZE) {
        if (wnr) pl011_write(ipa - PL011_BASE, wval);
        else rval = pl011_read(ipa - PL011_BASE);
#ifdef VMM_WITH_VSOCK
    } else if (ipa >= VIRTIO_BASE && ipa < VIRTIO_BASE + VIRTIO_SIZE) {
        if (wnr) {
            vsock_mmio_write(ipa - VIRTIO_BASE, size, wval);
            if (vc->id != 0 && vsock_irq_level()) kick_cpu0 = 1;
        } else rval = vsock_mmio_read(ipa - VIRTIO_BASE, size);
#endif
#ifdef VMM_WITH_D3
    } else if (ipa >= VIRTIO_BLK_BASE && ipa < VIRTIO_BLK_BASE + VIRTIO_BLK_SIZE) {
        if (wnr) {
            vblk_mmio_write(ipa - VIRTIO_BLK_BASE, size, wval);
            if (vc->id != 0 && vblk_irq_level()) kick_cpu0 = 1;
        } else rval = vblk_mmio_read(ipa - VIRTIO_BLK_BASE, size);
    } else if (ipa >= VIRTIO_FS_BASE && ipa < VIRTIO_FS_BASE + VIRTIO_FS_SIZE) {
        if (wnr) {
            vfs_mmio_write(ipa - VIRTIO_FS_BASE, size, wval);
            if (vc->id != 0 && vfs_irq_level()) kick_cpu0 = 1;
        } else rval = vfs_mmio_read(ipa - VIRTIO_FS_BASE, size);
#endif
    } else {
        if (__atomic_fetch_add(&g_unhandled_logs, 1, __ATOMIC_RELAXED) < 16) {
            struct line l = { .n = 0 };
            put(&l, VMM_TAG "unmapped MMIO "); put(&l, wnr ? "W " : "R "); hex(&l, ipa);
            vmm_log(&l);
        }
    }
    if (kick_cpu0) vcpu_wake(&g_vcpus[0]);

    if (!wnr) {
        if (size == 1) rval &= 0xFFULL;
        else if (size == 2) rval &= 0xFFFFULL;
        else if (size == 4) rval &= 0xFFFFFFFFULL;
        set_x(r, srt, rval);
    }
    r->pc += 4;
}

/* ---- Main vCPU execution loop ---- */
static void vcpu_run_loop(struct vcpu_ctx *vc) {
    struct x1e_uapi_vcpu *r = vc->regs;
    uint32_t id = vc->id;
    uint64_t exits = 0;

    while (__atomic_load_n(&g_vm_exit, __ATOMIC_ACQUIRE) == 0) {
#ifdef VMM_WITH_VSOCK
        if (id == 0) vsock_poll();
#endif
        (void)vgic_sync(vc);
        uint32_t run_arg = id;
        int64_t rc = sys_ioctl(g_vmfd, X1E_VM_IOC_VCPU_RUN, &run_arg);
        if (rc < 0) {
            if (rc == -4) continue; /* EINTR */
            struct line l = { .n = 0 };
            put(&l, VMM_TAG "VCPU_RUN failed, cpu "); num(&l, id); put(&l, " err "); num(&l, (uint64_t)(-rc));
            vmm_log(&l);
            __atomic_store_n(&g_vm_exit, 3, __ATOMIC_RELEASE);
            break;
        }
        exits++;
        if (r->ich_vtr != 0) {
            uint32_t hw_lr = (uint32_t)((r->ich_vtr & 0x1FU) + 1U);
            if (hw_lr > 8U) hw_lr = 8U;
            if (hw_lr > __atomic_load_n(&g_n_lr, __ATOMIC_RELAXED)) {
                __atomic_store_n(&g_n_lr, hw_lr, __ATOMIC_RELEASE);
            }
        }
        vgic_reap(vc);
        uint64_t reason = r->reason;
        uint64_t esr = r->exit_esr;
        uint32_t ec = (uint32_t)((esr >> 26) & 0x3F);

        if (reason == 1) {
            uint64_t now = counter();
            if (r->pc == vc->last_pc) {
                if (vc->same_pc_tick == 0) {
                    vc->same_pc_tick = now;
                } else if (!vc->stall_logged && (now - vc->same_pc_tick) > 10ULL * g_cntfrq) {
                    vc->stall_logged = 1;
                    struct line l = { .n = 0 };
                    put(&l, VMM_TAG "STALL vCPU "); num(&l, id);
                    put(&l, " exits="); num(&l, exits);
                    put(&l, " pc="); hex(&l, r->pc);
                    put(&l, " pstate="); hex(&l, r->pstate);
                    put(&l, " cntv_ctl="); hex(&l, r->cntv_ctl);
                    put(&l, " cntv_cval="); hex(&l, r->cntv_cval);
                    vmm_log(&l);
                    put(&l, VMM_TAG "STALL gic hcr="); hex(&l, r->ich_hcr);
                    put(&l, " vmcr="); hex(&l, r->ich_vmcr);
                    put(&l, " ap1r0="); hex(&l, r->ich_ap1r0);
                    put(&l, " pend0="); hex(&l, __atomic_load_n(&vc->gicr_ispendr0, __ATOMIC_RELAXED));
                    put(&l, " en0="); hex(&l, vc->gicr_isenabler0);
                    vmm_log(&l);
                    put(&l, VMM_TAG "STALL lr0..3="); hex(&l, r->ich_lr[0]); put(&l, " "); hex(&l, r->ich_lr[1]);
                    put(&l, " "); hex(&l, r->ich_lr[2]); put(&l, " "); hex(&l, r->ich_lr[3]);
                    vmm_log(&l);
                }
            } else {
                vc->last_pc = r->pc;
                vc->same_pc_tick = now;
                vc->stall_logged = 0;
            }
            /* Physical interrupt for XNU; yield briefly only if nothing urgent. */
            continue;
        } else {
            vc->last_pc = r->pc;
            vc->same_pc_tick = 0;
            vc->stall_logged = 0;
        }
        if (reason == 2) {
            if (handle_hypercall(vc, 0)) break;
        } else if (reason == 3) {
            handle_data_abort(vc, esr, r->exit_ipa);
        } else if (reason == 4) {
            if (ec == 0x17) {
                if (handle_hypercall(vc, 1)) break;
            } else if (ec == 0x18) {
                handle_sysreg(vc, esr);
            } else if (ec == 0x01) {
                /* WFI: block on ulock_wait so SGIs and shutdown wake us immediately without burning a host core. */
                r->pc += 4;
                uint32_t seq = __atomic_load_n(&vc->wake_seq, __ATOMIC_ACQUIRE);
                if (!vgic_sync(vc) && __atomic_load_n(&g_vm_exit, __ATOMIC_ACQUIRE) == 0) {
                    uint64_t us = 2000;
#ifdef VMM_WITH_VSOCK
                    if (id == 0) us = vsock_has_active_conns() ? 100 : 500;
#endif
                    if ((r->cntv_ctl & 3ULL) == 1ULL) {
                        uint64_t now = counter();
                        if (now >= r->cntv_cval) us = 0;
                        else {
                            uint64_t max_ticks = (us * g_cntfrq) / 1000000ULL;
                            uint64_t dt = r->cntv_cval - now;
                            if (dt < max_ticks) us = (dt * 1000000ULL) / g_cntfrq;
                        }
                    }
                    if (us > 20) {
                        (void)darwin_syscall6(SYS_ulock_wait,
                                              UL_COMPARE_AND_WAIT | ULF_NO_ERRNO,
                                              (uint64_t)&vc->wake_seq, (uint64_t)seq,
                                              (uint64_t)(uint32_t)us, 0, 0, 0);
                    }
                }
            } else {
                struct line l = { .n = 0 };
                put(&l, VMM_TAG "unexpected trap ec="); hex(&l, ec); put(&l, " esr="); hex(&l, esr); put(&l, " pc="); hex(&l, r->pc);
                vmm_log(&l);
                r->pc += 4;
            }
        } else if (reason == 5) {
            struct line l = { .n = 0 };
            put(&l, VMM_TAG "guest SError at pc="); hex(&l, r->pc);
            vmm_log(&l);
            __atomic_store_n(&g_vm_exit, 3, __ATOMIC_RELEASE);
            break;
        }
    }
    __atomic_add_fetch(&g_total_exits, exits, __ATOMIC_RELAXED);
    struct line l = { .n = 0 };
    put(&l, VMM_TAG "vCPU "); num(&l, id); put(&l, " stopped after "); num(&l, exits); put(&l, " exits");
    vmm_log(&l);
}

static int64_t load_file_to_mem(const char *path, uint8_t *dst, size_t max_len) {
    int fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    int64_t sz = sys_lseek(fd, 0, SEEK_END);
    if (sz <= 0 || (uint64_t)sz > max_len) { sys_close(fd); return -2; }
    (void)sys_lseek(fd, 0, 0);
    size_t got = 0;
    while (got < (size_t)sz) {
        size_t chunk = (size_t)sz - got;
        if (chunk > (1024U * 1024U)) chunk = 1024U * 1024U;
        ssize_t n = sys_read(fd, dst + got, chunk);
        if (n <= 0) { sys_close(fd); return -3; }
        got += (size_t)n;
    }
    sys_close(fd);
    return (int64_t)got;
}

static int run_selftest(void) {
    struct line l = { .n = 0 };
    int bad = 0;

    /* Subtest A: 64 create/map/vcpu_add/run/close rounds (> 32 VM slot limit). */
    uint8_t *ram = map_pages(2U * 1024U * 1024U, 0);
    uint8_t *vpage = map_pages(4096ULL, 0);
    if (!ram || !vpage) {
        vmm_puts(VMM_TAG "SELFTEST FAIL: mmap failed\n");
        return 1;
    }
    *(uint32_t *)(void *)ram = 0xD4000542U; /* hvc #42 */
    for (int i = 0; i < 64; i++) {
        int fd = sys_open("/dev/x1evm", O_RDWR, 0);
        if (fd < 0) { put(&l, VMM_TAG "SELFTEST A FAIL: open at "); num(&l, (uint64_t)i); vmm_log(&l); bad++; break; }
        uint64_t vmid = 0;
        if (sys_ioctl(fd, X1E_VM_IOC_CREATE, &vmid) < 0 || vmid == 0) {
            put(&l, VMM_TAG "SELFTEST A FAIL: create at "); num(&l, (uint64_t)i); vmm_log(&l);
            sys_close(fd); bad++; break;
        }
        struct x1e_vm_map_req mr = { .ipa = GUEST_RAM_BASE, .user_va = (uint64_t)ram, .size = 2U * 1024U * 1024U, .prot = 7 };
        if (sys_ioctl(fd, X1E_VM_IOC_MAP_USER, &mr) < 0) {
            put(&l, VMM_TAG "SELFTEST A FAIL: map at "); num(&l, (uint64_t)i); vmm_log(&l);
            sys_close(fd); bad++; break;
        }
        struct x1e_vm_flush_req fr = { .user_va = (uint64_t)ram, .size = 4096ULL };
        (void)sys_ioctl(fd, X1E_VM_IOC_FLUSH_ICACHE, &fr);
        struct x1e_uapi_vcpu *vr = (struct x1e_uapi_vcpu *)(void *)vpage;
        memset(vr, 0, sizeof(*vr));
        vr->pc = GUEST_RAM_BASE;
        vr->pstate = 0x3C5;
        vr->sctlr = 0x30D00980ULL;
        vr->cpacr = 3ULL << 20;
        vr->mpidr = 0x80000000ULL;
        struct x1e_vm_vcpu_add_req ar = { .vcpu_id = 0, .user_vcpu_va = (uint64_t)vpage };
        if (sys_ioctl(fd, X1E_VM_IOC_VCPU_ADD, &ar) < 0) {
            put(&l, VMM_TAG "SELFTEST A FAIL: vcpu_add at "); num(&l, (uint64_t)i); vmm_log(&l);
            sys_close(fd); bad++; break;
        }
        uint32_t arg = 0;
        int64_t rrc = -1;
        for (int t = 0; t < 100; t++) {
            arg = 0;
            rrc = sys_ioctl(fd, X1E_VM_IOC_VCPU_RUN, &arg);
            if (rrc == 0 && arg != 1) break;
        }
        if (rrc < 0 || vr->reason != 2) {
            put(&l, VMM_TAG "SELFTEST A FAIL: run reason="); num(&l, vr->reason); put(&l, " at "); num(&l, (uint64_t)i); vmm_log(&l);
            sys_close(fd); bad++; break;
        }
        sys_close(fd);
    }
    put(&l, VMM_TAG "selftest A (64 create/map/run/close cycles): "); put(&l, bad ? "FAIL" : "ok"); vmm_log(&l);

    /* Subtest B: security refusals (mapping vCPU page, cross-VM vCPU sharing, overflow). */
    int bad_b = 0;
    int fd1 = sys_open("/dev/x1evm", O_RDWR, 0);
    int fd2 = sys_open("/dev/x1evm", O_RDWR, 0);
    uint64_t id1 = 0, id2 = 0;
    if (fd1 < 0 || fd2 < 0 || sys_ioctl(fd1, X1E_VM_IOC_CREATE, &id1) < 0 || sys_ioctl(fd2, X1E_VM_IOC_CREATE, &id2) < 0) {
        bad_b++;
    } else {
        struct x1e_vm_vcpu_add_req ar = { .vcpu_id = 0, .user_vcpu_va = (uint64_t)vpage };
        if (sys_ioctl(fd1, X1E_VM_IOC_VCPU_ADD, &ar) < 0) bad_b++;
        struct x1e_vm_map_req mr_vcpu = { .ipa = GUEST_RAM_BASE, .user_va = (uint64_t)vpage, .size = 4096ULL, .prot = 3 };
        if (sys_ioctl(fd1, X1E_VM_IOC_MAP_USER, &mr_vcpu) >= 0) bad_b++;
        if (sys_ioctl(fd2, X1E_VM_IOC_VCPU_ADD, &ar) >= 0) bad_b++;
        struct x1e_vm_map_req mr_ovf = { .ipa = GUEST_RAM_BASE, .user_va = ~0xFFFULL, .size = 0x2000ULL, .prot = 3 };
        if (sys_ioctl(fd1, X1E_VM_IOC_MAP_USER, &mr_ovf) >= 0) bad_b++;
    }
    if (fd2 >= 0) sys_close(fd2);
    if (fd1 >= 0) sys_close(fd1);
    bad += bad_b;
    put(&l, VMM_TAG "selftest B (security refusals): "); put(&l, bad_b ? "FAIL" : "ok"); vmm_log(&l);

    /* Subtest C: SIGKILL abnormal exit reclamation + full 32/32 VM slot allocation. */
    int bad_c = 0;
    int pid = sys_fork();
    if (pid == 0) {
        int cfd = sys_open("/dev/x1evm", O_RDWR, 0);
        uint64_t cvm = 0;
        if (cfd < 0 || sys_ioctl(cfd, X1E_VM_IOC_CREATE, &cvm) < 0) sys_exit(2);
        uint8_t *cram = map_pages(4U * 1024U * 1024U, 0);
        uint8_t *cvp  = map_pages(4096ULL, 0);
        if (!cram || !cvp) sys_exit(3);
        *(uint32_t *)(void *)cram = 0x14000000U; /* b . */
        struct x1e_vm_map_req cmr = { .ipa = GUEST_RAM_BASE, .user_va = (uint64_t)cram, .size = 4U * 1024U * 1024U, .prot = 7 };
        if (sys_ioctl(cfd, X1E_VM_IOC_MAP_USER, &cmr) < 0) sys_exit(4);
        struct x1e_vm_flush_req cfr = { .user_va = (uint64_t)cram, .size = 4096ULL };
        (void)sys_ioctl(cfd, X1E_VM_IOC_FLUSH_ICACHE, &cfr);
        struct x1e_uapi_vcpu *cvr = (struct x1e_uapi_vcpu *)(void *)cvp;
        memset(cvr, 0, sizeof(*cvr));
        cvr->pc = GUEST_RAM_BASE;
        cvr->pstate = 0x3C5;
        cvr->sctlr = 0x30D00980ULL;
        cvr->cpacr = 3ULL << 20;
        struct x1e_vm_vcpu_add_req car = { .vcpu_id = 0, .user_vcpu_va = (uint64_t)cvp };
        if (sys_ioctl(cfd, X1E_VM_IOC_VCPU_ADD, &car) < 0) sys_exit(5);
        for (;;) {
            uint32_t carg = 0;
            (void)sys_ioctl(cfd, X1E_VM_IOC_VCPU_RUN, &carg);
        }
    }
    if (pid < 0) {
        bad_c++;
    } else {
        sleep_us(50000);
        (void)darwin_syscall6(SYS_kill, (uint64_t)pid, 9, 0, 0, 0, 0, 0);
        int st = 0;
        (void)sys_wait4(pid, &st, 0);
        /* Verify all 32 VM slots are reclaimed and usable simultaneously. */
        int fds[32];
        int got = 0;
        for (int i = 0; i < 32; i++) fds[i] = -1;
        for (int i = 0; i < 32; i++) {
            int sfd = sys_open("/dev/x1evm", O_RDWR, 0);
            uint64_t svm = 0;
            if (sfd < 0) break;
            if (sys_ioctl(sfd, X1E_VM_IOC_CREATE, &svm) < 0 || svm == 0) { sys_close(sfd); break; }
            fds[i] = sfd;
            got++;
        }
        for (int i = 0; i < 32; i++) if (fds[i] >= 0) sys_close(fds[i]);
        if (got != 32) {
            put(&l, VMM_TAG "SELFTEST C FAIL: only got "); num(&l, (uint64_t)got); put(&l, "/32 VM slots"); vmm_log(&l);
            bad_c++;
        } else {
            put(&l, VMM_TAG "selftest C (SIGKILL reclaim, 32/32 slots free): ok"); vmm_log(&l);
        }
    }
    bad += bad_c;
    unmap_pages(vpage, 4096ULL);
    unmap_pages(ram, 2U * 1024U * 1024U);
    put(&l, VMM_TAG "SELFTEST RESULT: "); put(&l, bad ? "FAIL" : "PASS"); vmm_log(&l);
    return bad ? 1 : 0;
}

__attribute__((used)) static void vmm_main(uint64_t *sp) {
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    g_cons = sys_open("/dev/console", O_RDWR, 0);
    if (g_cons < 0) g_cons = 1;

    if (argc > 1 && same(argv[1], "--selftest")) {
        sys_exit(run_selftest());
    }

    const char *kernel_path = argc > 1 ? argv[1] : "/guest-Image.gz";
    const char *initrd_path = argc > 2 ? argv[2] : "/guest-initrd.gz";
    const char *bootargs    = argc > 3 ? argv[3] : "earlycon=pl011,0x9000000 console=ttyAMA0 loglevel=6 rdinit=/init panic=1";
    if (argc > 4) {
        uint64_t n = parse(argv[4]);
        if (n >= 1 && n <= X1E_VM_MAX_VCPUS) g_ncpus = (uint32_t)n;
    }

    struct line l = { .n = 0 };
    put(&l, VMM_TAG "starting Linux VM: cpus="); num(&l, g_ncpus); put(&l, ", ram MiB="); num(&l, GUEST_RAM_SIZE >> 20);
    vmm_log(&l);

    g_vmfd = sys_open("/dev/x1evm", O_RDWR, 0);
    if (g_vmfd < 0) {
        vmm_puts(VMM_TAG "ERROR: cannot open /dev/x1evm\n");
        sys_exit(10);
    }

    struct x1e_vm_info info;
    memset(&info, 0, sizeof(info));
    if (sys_ioctl(g_vmfd, X1E_VM_IOC_INFO, &info) < 0) {
        vmm_puts(VMM_TAG "ERROR: X1E_VM_IOC_INFO failed\n");
        sys_exit(11);
    }
    g_cntfrq = info.cntfrq ? info.cntfrq : counter_hz();
    g_host_midr = info.midr;
    g_host_isar0 = info.isar0;
    g_n_lr = (uint32_t)((info.ich_vtr & 0x1F) + 1);
    if (g_n_lr > 8) g_n_lr = 8;
    if (g_n_lr == 0) g_n_lr = 4;
    put(&l, VMM_TAG "monitor v"); num(&l, info.version); put(&l, ", LRs="); num(&l, g_n_lr); put(&l, ", cntfrq="); num(&l, g_cntfrq);
    vmm_log(&l);

    g_ram = map_pages(GUEST_RAM_SIZE, 0);
    if (!g_ram) {
        vmm_puts(VMM_TAG "ERROR: mmap guest RAM failed\n");
        sys_exit(13);
    }
    /* Allocate 4 KiB-aligned vCPU pages once. */
    uint8_t *vpages = map_pages(4096ULL * g_ncpus, 0);
    if (!vpages) {
        vmm_puts(VMM_TAG "ERROR: mmap vCPU pages failed\n");
        sys_exit(20);
    }

    int with_virtio = 0;
#ifdef VMM_WITH_VSOCK
    for (int i = 5; i + 1 < argc; i++) {
        if (same(argv[i], "-p")) {
            const char *spec = argv[i + 1];
            uint64_t hp = parse(spec);
            while (*spec && *spec != ':') spec++;
            if (*spec == ':' && hp > 0 && hp < 65536) {
                uint64_t gp = parse(spec + 1);
                if (gp > 0 && gp < 65536) vsock_add_forward((uint16_t)hp, (uint32_t)gp);
            }
            i++;
        }
    }
    with_virtio |= 1;
#endif
#ifdef VMM_WITH_D3
    with_virtio |= 6; /* bit 1: virtio-blk, bit 2: virtio-fs */
    const int max_boots = 2;
#else
    const int max_boots = 1;
#endif

    /* Pre-register bsdthread entry before launching guest CPUs so PSCI CPU_ON is fast and race-free. */
    if (g_ncpus > 1 && !g_thread_reg) {
        uint64_t fn;
        __asm__("adrp %0, _vcpu_thread_entry@PAGE\n\tadd %0, %0, _vcpu_thread_entry@PAGEOFF" : "=r"(fn));
        int err = 0;
        (void)darwin_syscall6(SYS_bsdthread_register, fn, fn, 4096, 0, 0, 0, &err);
        g_thread_reg = 1;
    }

    for (int boot = 0; boot < max_boots; boot++) {
        if (boot > 0) {
            put(&l, VMM_TAG "guest reboot #"); num(&l, (uint64_t)boot);
            put(&l, ": preserving virtio-blk & virtio-fs backends");
            vmm_log(&l);
            g_vmfd = sys_open("/dev/x1evm", O_RDWR, 0);
            if (g_vmfd < 0) { vmm_puts(VMM_TAG "ERROR: reopen /dev/x1evm failed\n"); sys_exit(10); }
            if (sys_ioctl(g_vmfd, X1E_VM_IOC_CREATE, &g_vm_id) < 0) {
                vmm_puts(VMM_TAG "ERROR: X1E_VM_IOC_CREATE on reboot failed\n"); sys_exit(12);
            }
            /* Reset guest RAM area we touch (kernel + initrd + dtb) and virtual devices state. */
            memset(g_ram + 0x00200000ULL, 0, 0x04000000ULL);
            memset(g_ram + GUEST_DTB_OFF, 0, 0x10000ULL);
            g_vm_exit = 0;
            g_saw_guest_pass = 0;
            g_gicd_ctlr = 0x10;
            g_gicd_spi_dirty = 0;
            memset(g_gicd_igroup, 0, sizeof(g_gicd_igroup));
            memset(g_gicd_isenabler, 0, sizeof(g_gicd_isenabler));
            memset(g_gicd_ispendr, 0, sizeof(g_gicd_ispendr));
            memset(g_gicd_icfgr, 0, sizeof(g_gicd_icfgr));
            memset(g_gicd_igrpmod, 0, sizeof(g_gicd_igrpmod));
            memset(g_gicd_prio, 0, sizeof(g_gicd_prio));
            memset(g_gicd_irouter, 0, sizeof(g_gicd_irouter));
            g_uart_cr = 0x300; g_uart_imsc = 0; g_uart_ris = 0; g_uart_len = 0;
            for (uint32_t i = 0; i < g_ncpus; i++) {
                g_vcpus[i].started = 0;
                g_vcpus[i].exited = 0;
                g_vcpus[i].gicr_lock = 0;
                g_vcpus[i].wake_seq = 0;
                g_vcpus[i].gicr_isenabler0 = 0;
                g_vcpus[i].gicr_igroup0 = 0;
                g_vcpus[i].gicr_igrpmod0 = 0;
                g_vcpus[i].gicr_ispendr0 = 0;
                g_vcpus[i].gicr_icfgr[0] = g_vcpus[i].gicr_icfgr[1] = 0;
                memset(g_vcpus[i].gicr_prio, 0, sizeof(g_vcpus[i].gicr_prio));
                memset(g_vcpus[i].lr_active_intid, 0, sizeof(g_vcpus[i].lr_active_intid));
                memset(g_vcpus[i].lr_active_id, 0, sizeof(g_vcpus[i].lr_active_id));
                g_vcpus[i].last_pc = 0;
                g_vcpus[i].same_pc_tick = 0;
                g_vcpus[i].stall_logged = 0;
            }
        } else {
            if (sys_ioctl(g_vmfd, X1E_VM_IOC_CREATE, &g_vm_id) < 0) {
                vmm_puts(VMM_TAG "ERROR: X1E_VM_IOC_CREATE failed\n");
                sys_exit(12);
            }
        }

        struct x1e_vm_map_req mreq = {
            .ipa = GUEST_RAM_BASE,
            .user_va = (uint64_t)g_ram,
            .size = GUEST_RAM_SIZE,
            .prot = 7 /* RWX */
        };
        if (sys_ioctl(g_vmfd, X1E_VM_IOC_MAP_USER, &mreq) < 0) {
            vmm_puts(VMM_TAG "ERROR: X1E_VM_IOC_MAP_USER failed\n");
            sys_exit(14);
        }

        /* Load kernel (raw Image or gzip-compressed Image.gz). Put compressed temp at initrd area temporarily. */
        int64_t ksz = load_file_to_mem(kernel_path, g_ram + GUEST_INITRD_OFF, GUEST_DTB_OFF - GUEST_INITRD_OFF);
        if (ksz <= 0) {
            put(&l, VMM_TAG "ERROR: cannot load kernel "); put(&l, kernel_path); put(&l, " rc="); num(&l, (uint64_t)(-ksz));
            vmm_log(&l);
            sys_exit(15);
        }
        uint64_t kernel_ipa = GUEST_RAM_BASE + 0x00200000ULL;
        uint8_t *kdst = g_ram + 0x00200000ULL;
        if (ksz >= 2 && g_ram[GUEST_INITRD_OFF] == 0x1F && g_ram[GUEST_INITRD_OFF + 1] == 0x8B) {
            int64_t dsz = gunzip_mem(g_ram + GUEST_INITRD_OFF, (size_t)ksz, kdst, GUEST_INITRD_OFF - 0x00200000ULL);
            if (dsz <= 0) {
                put(&l, VMM_TAG "ERROR: gunzip failed rc="); num(&l, (uint64_t)(-dsz));
                vmm_log(&l);
                sys_exit(16);
            }
            if (boot == 0) {
                put(&l, VMM_TAG "decompressed kernel "); num(&l, (uint64_t)ksz); put(&l, " -> "); num(&l, (uint64_t)dsz); put(&l, " bytes");
                vmm_log(&l);
            }
            ksz = dsz;
        } else {
            memcpy(kdst, g_ram + GUEST_INITRD_OFF, (size_t)ksz);
        }
        memset(g_ram + GUEST_INITRD_OFF, 0, 4096);

        uint32_t magic = *(uint32_t *)(void *)(kdst + 56);
        if (magic != 0x644D5241U) {
            put(&l, VMM_TAG "ERROR: bad ARM64 kernel magic "); hex(&l, magic);
            vmm_log(&l);
            sys_exit(17);
        }

        int64_t isz = load_file_to_mem(initrd_path, g_ram + GUEST_INITRD_OFF, GUEST_DTB_OFF - GUEST_INITRD_OFF);
        if (isz <= 0) {
            put(&l, VMM_TAG "ERROR: cannot load initrd "); put(&l, initrd_path);
            vmm_log(&l);
            sys_exit(18);
        }
        if (boot == 0) {
            put(&l, VMM_TAG "loaded initrd "); num(&l, (uint64_t)isz); put(&l, " bytes");
            vmm_log(&l);
        }

#ifdef VMM_WITH_VSOCK
        vsock_init(g_ram, GUEST_RAM_BASE, GUEST_RAM_SIZE, g_cons);
#endif
#ifdef VMM_WITH_D3
        vblk_init(g_ram, GUEST_RAM_BASE, GUEST_RAM_SIZE, g_cons);
        vfs_init(g_ram, GUEST_RAM_BASE, GUEST_RAM_SIZE, g_cons);
#endif
        size_t dtbsz = build_guest_fdt(g_ram + GUEST_DTB_OFF, 0x10000,
                                       GUEST_RAM_BASE, GUEST_RAM_SIZE, g_ncpus,
                                       GUEST_RAM_BASE + GUEST_INITRD_OFF,
                                       GUEST_RAM_BASE + GUEST_INITRD_OFF + (uint64_t)isz,
                                       bootargs, with_virtio);
        if (!dtbsz) {
            vmm_puts(VMM_TAG "ERROR: build_guest_fdt failed\n");
            sys_exit(19);
        }

        struct x1e_vm_flush_req freq = { .user_va = (uint64_t)g_ram, .size = GUEST_RAM_SIZE };
        (void)sys_ioctl(g_vmfd, X1E_VM_IOC_FLUSH_ICACHE, &freq);

        for (uint32_t i = 0; i < g_ncpus; i++) {
            g_vcpus[i].id = i;
            g_vcpus[i].regs = (struct x1e_uapi_vcpu *)(void *)(vpages + i * 4096ULL);
        }

        struct x1e_uapi_vcpu *v0 = g_vcpus[0].regs;
        memset(v0, 0, sizeof(*v0));
        v0->x[0] = GUEST_RAM_BASE + GUEST_DTB_OFF;
        v0->pc = kernel_ipa;
        v0->pstate = 0x3C5;
        v0->sctlr = 0x30D00980ULL;
        v0->cpacr = 3ULL << 20;
        v0->mpidr = 0x80000000ULL;
        v0->ctrl_flags = X1E_VCPU_FLAG_VGIC | X1E_VCPU_FLAG_TID3;
        v0->ich_vmcr = (0xFFULL << 24) | 2ULL;

        struct x1e_vm_vcpu_add_req add0 = { .vcpu_id = 0, .user_vcpu_va = (uint64_t)v0 };
        if (sys_ioctl(g_vmfd, X1E_VM_IOC_VCPU_ADD, &add0) < 0) {
            vmm_puts(VMM_TAG "ERROR: VCPU_ADD 0 failed\n");
            sys_exit(21);
        }
        g_vcpus[0].started = 1;

        vmm_puts(VMM_TAG "entering guest Linux...\n");
        vcpu_run_loop(&g_vcpus[0]);

        /* Wait for any secondary vCPUs to exit before closing g_vmfd. */
        for (uint32_t i = 1; i < g_ncpus; i++) {
            if (g_vcpus[i].started) {
                for (int w = 0; w < 200 && !__atomic_load_n(&g_vcpus[i].exited, __ATOMIC_ACQUIRE); w++)
                    sleep_us(10000);
            }
        }
        sys_close(g_vmfd);
        g_vmfd = -1;

        if (g_vm_exit != 2 || boot + 1 >= max_boots) break;
    }

#ifdef VMM_WITH_VSOCK
    vsock_shutdown();
#endif
    int host_verify_ok = 1;
#ifdef VMM_WITH_D3
    vblk_shutdown_stats();
    host_verify_ok = vfs_verify_host_view();
#endif

    int ok = (g_vm_exit == 1) && g_saw_guest_pass && host_verify_ok;
    put(&l, VMM_TAG "perf: guest_ram_mib="); num(&l, GUEST_RAM_SIZE >> 20);
#ifdef VMM_WITH_D3
    put(&l, " vblk_mib=96 vfs_pool_mib=8");
#endif
#ifdef VMM_WITH_VSOCK
    put(&l, " vsock_pool_mib=8");
#endif
    put(&l, " total_exits="); num(&l, __atomic_load_n(&g_total_exits, __ATOMIC_RELAXED));
    vmm_log(&l);
    put(&l, VMM_TAG "VM exit reason="); num(&l, (uint64_t)g_vm_exit);
    put(&l, ", guest_pass="); num(&l, (uint64_t)g_saw_guest_pass);
#ifdef VMM_WITH_D3
    put(&l, ", host_verify="); num(&l, (uint64_t)host_verify_ok);
#endif
    put(&l, ok ? " -> OK" : " -> FAIL");
    vmm_log(&l);
    sys_exit(ok ? 0 : 1);
}
ENTRY("_vmm_main")
