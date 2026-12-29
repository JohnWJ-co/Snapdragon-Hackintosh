/* Clean-room libx1ehv: implements the public Apple Hypervisor.h API on top of /dev/x1evm.
 * Supports both freestanding static builds (-DX1E_FREESTANDING, for X1E test RAM disk)
 * and macOS Hypervisor.framework dylib builds (-DX1E_HV_FRAMEWORK).
 *
 * Key documented differences from Apple Hypervisor.framework:
 *  - IPA granule: 4 KiB only. Requesting 16 KiB returns HV_UNSUPPORTED.
 *  - Guest memory is wired (mlocked) in full via /dev/x1evm (not faulted on demand).
 *  - Nested EL2 is not exposed (hv_vm_config_get_el2_supported -> false).
 *  - Supports both hardware vGICv3 (hv_gic_create) and non-VGIC userspace GIC
 *    (hv_vcpu_set_pending_interrupt via HCR_EL2.{VI,VF} + VTIMER_MASK).
 */
#ifdef X1E_FREESTANDING
#define X1E_NO_MEM_DEFS 1
#include "../userspace/e4_common.h"
#include <stdbool.h>
#ifndef SYS_ioctl
#define SYS_ioctl 54
#endif
#ifndef SYS_bsdthread_create
#define SYS_bsdthread_create 360
#endif
#ifndef SYS_bsdthread_terminate
#define SYS_bsdthread_terminate 361
#endif
#ifndef SYS_bsdthread_register
#define SYS_bsdthread_register 366
#endif
#ifndef NULL
#define NULL ((void *)0)
#endif
#ifndef EINVAL
#define EINVAL 22
#define EBUSY  16
#define EFAULT 14
#define ENOMEM 12
#define ENOSPC 28
#define ENXIO  6
#define ENOENT 2
#define EPERM  1
#define EACCES 13
#endif
#include "Hypervisor/Hypervisor.h"
#else
#include "Hypervisor/Hypervisor.h"
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <mach-o/dyld.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include "../userspace/x1e_vm_uapi.h"

struct x1e_vm_cfg_data {
    uint32_t ipa_bits;
    hv_ipa_granule_t granule;
    bool el2_enabled;
};

#ifdef X1E_HV_FRAMEWORK
extern void *x1e_hv_objc_vm_cfg_create(void);
extern struct x1e_vm_cfg_data *x1e_hv_objc_vm_cfg_data(void *obj);
extern void x1e_hv_objc_release(void *obj);
extern void *x1e_hv_objc_vcpu_cfg_create(void);
#else
struct hv_vm_config_s {
    struct x1e_vm_cfg_data data;
    int used;
};
struct hv_vcpu_config_s {
    int used;
};
#endif

/* Per-vCPU state. EL2 Monitor.S provides 16 vCPU slots per VM. */
#define HV_MAX_VCPUS   16U
#define HV_MAX_CFGS    16U
#define HV_MAX_REGIONS 64U

struct x1e_hv_region {
    int active;
    uint64_t va;
    uint64_t ipa;
    uint64_t size;
    uint64_t flags;
};

struct x1e_hv_vcpu {
    int active;
    uint32_t id;
    struct x1e_uapi_vcpu *state;
    hv_vcpu_exit_t exit;
    bool vtimer_mask;
    uint64_t vtimer_offset;
    uint64_t mpidr;
    uint64_t exec_time_ticks;
    uint32_t pending_irq;
    uint32_t pending_fiq;
    uint32_t running;
    uint32_t internal_kick;
    uint32_t external_cancel;
    /* Software shadows for optional EL1/debug/timer sysregs not in Monitor.S V_SYS. */
    uint64_t actlr_el1;
    uint64_t mdscr_el1;
    uint64_t mdccint_el1;
    uint64_t dbgbvr[16];
    uint64_t dbgbcr[16];
    uint64_t dbgwvr[16];
    uint64_t dbgwcr[16];
    uint64_t cntp_ctl_el0;
    uint64_t cntp_cval_el0;
    uint64_t scxtnum_el0;
    uint64_t scxtnum_el1;
    /* ID registers op0=3 op1=0 CRn=0 CRm=0..7: values written by the VMM. */
    uint64_t id_val[64];
    uint64_t id_set;
    /* Last CNTV_CVAL handed to the VMM and the guest value it stands for, so that
     * a plain save/restore of the register does not move the deadline. */
    uint64_t cval_host;
    uint64_t cval_guest;
    bool cval_valid;
    uint32_t os_lock;
    bool trap_debug_exceptions;
    bool trap_debug_reg_accesses;
    uint64_t dbg_exits;
    uint64_t dbg_sysreg_abs;
    uint64_t dbg_vtimer_act;
    uint64_t dbg_last_tick;
    uint64_t dbg_last_sysreg, dbg_last_sysreg_pc;
    bool dbg_dumped;
    /* Compatibility scratchpad for _hv_vcpu_get_context() callers probing SCTLR_EL1/ACTLR_EL1.
     * Layout: hv_ctx[1] = ACTLR_EL1 shadow, hv_ctx[2] = SCTLR_EL1 mirror. */
    uint64_t hv_ctx[16];
};

/* GIC hooks provided by x1e_hv_gic.c */
extern bool x1e_hv_gic_is_enabled(void);
extern void x1e_hv_gic_vcpu_prepare(uint32_t vcpu_id, struct x1e_uapi_vcpu *vc);
extern void x1e_hv_gic_vcpu_sync(uint32_t vcpu_id, struct x1e_uapi_vcpu *vc);
extern bool x1e_hv_gic_handle_mmio(uint32_t vcpu_id, struct x1e_uapi_vcpu *vc, uint64_t ipa, uint64_t esr);
extern bool x1e_hv_gic_handle_sgi(uint32_t src_vcpu_id, uint64_t val);
extern void x1e_hv_gic_reset_internal(void);
extern bool x1e_hv_gic_has_pending(uint32_t vcpu_id, const struct x1e_uapi_vcpu *vc);
extern bool x1e_hv_gic_vtimer_wakes(uint32_t vcpu_id, const struct x1e_uapi_vcpu *vc);

#ifndef X1E_HV_FRAMEWORK
static struct hv_vm_config_s g_vm_cfgs[HV_MAX_CFGS];
static struct hv_vcpu_config_s g_vcpu_cfgs[HV_MAX_CFGS];
#endif
static int g_vm_fd = -1;
static struct x1e_vm_info g_vm_info;
static uint32_t g_vm_lock = 0;
static struct x1e_hv_vcpu g_vcpus[HV_MAX_VCPUS];
static struct x1e_hv_region g_regions[HV_MAX_REGIONS];

#ifndef X1E_FREESTANDING
/* Where a vCPU sleeps in WFI while the in-library GIC is on. Outside struct x1e_hv_vcpu,
 * which is wiped when a vCPU is created. */
static struct x1e_hv_park {
    pthread_mutex_t mtx;
    pthread_cond_t cv;
    bool parked;
    bool woken;
} g_park[HV_MAX_VCPUS] = {
    [0 ... HV_MAX_VCPUS - 1] = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, false },
};

/* Wake a vCPU that sleeps in WFI. False: it is not sleeping, the caller has to interrupt it. */
static bool x1e_unpark(uint32_t id) {
    struct x1e_hv_park *k = &g_park[id];
    pthread_mutex_lock(&k->mtx);
    bool was = k->parked;
    if (was) {
        k->woken = true;
        pthread_cond_signal(&k->cv);
    }
    pthread_mutex_unlock(&k->mtx);
    return was;
}
#endif

struct x1e_uapi_vcpu *x1e_hv_vcpu_state(uint32_t id) {
    return id < HV_MAX_VCPUS && g_vcpus[id].active ? g_vcpus[id].state : NULL;
}

#ifndef X1E_FREESTANDING
/* Host mach_absolute_time() (24 MHz on macOS arm64) <-> Guest CNTPCT_EL0 (19.2 MHz on X1E80100)
 * calibration anchor so VMM WFI timer deadlines match real hardware CNTVCT_EL0. */
static bool g_clk_calibrated = false;
static uint64_t g_clk_p0 = 0;
static uint64_t g_clk_m0 = 0;
static uint64_t g_clk_host_hz = 24000000ULL;
static uint64_t g_clk_guest_hz = 19200000ULL;
#endif

#ifndef X1E_FREESTANDING
static int g_hv_debug = -1;
static FILE *g_hv_log = NULL;
static uint32_t g_hv_log_lock = 0;

static void hv_dbg_init(void) {
    if (g_hv_debug >= 0) return;
    const char *e = getenv("X1E_HV_DEBUG");
    if (e && e[0] && e[0] != '0') {
        g_hv_debug = 1;
        const char *p = getenv("X1E_HV_LOG");
        g_hv_log = fopen(p && p[0] ? p : "/tmp/x1e_hv.log", "a");
        if (g_hv_log) setvbuf(g_hv_log, NULL, _IOLBF, 0);
    } else {
        g_hv_debug = 0;
    }
}

static void hv_dbg(const char *fmt, ...) {
    if (g_hv_debug < 0) hv_dbg_init();
    if (!g_hv_debug || !g_hv_log) return;
    while (__atomic_exchange_n(&g_hv_log_lock, 1u, __ATOMIC_ACQ_REL) != 0u)
        __asm__ volatile("yield");
    va_list ap;
    va_start(ap, fmt);
    fprintf(g_hv_log, "[x1e-hv pid=%d] ", (int)getpid());
    vfprintf(g_hv_log, fmt, ap);
    fprintf(g_hv_log, "\n");
    va_end(ap);
    __atomic_store_n(&g_hv_log_lock, 0u, __ATOMIC_RELEASE);
}
#else
#define hv_dbg(...) ((void)0)
#endif

static void hv_lock(volatile uint32_t *l) {
    while (__atomic_exchange_n(l, 1u, __ATOMIC_ACQ_REL) != 0u) {
        __asm__ volatile("yield");
    }
}
static void hv_unlock(volatile uint32_t *l) {
    __atomic_store_n(l, 0u, __ATOMIC_RELEASE);
}

static void hv_zero(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; i++) b[i] = 0;
}

static void hv_copy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; i++) d[i] = s[i];
}

#ifdef X1E_FREESTANDING
static void *hv_alloc_page(void) { return map_pages(4096, 0); }
static void hv_free_page(void *p) { if (p) unmap_pages(p, 4096); }
static int hv_open_dev(void) { return sys_open("/dev/x1evm", 2 /* O_RDWR */, 0); }
static void hv_close_dev(int fd) { (void)sys_close(fd); }
static int hv_ioctl(int fd, unsigned long cmd, void *arg) {
    int err = 0;
    int64_t r = darwin_syscall6(SYS_ioctl, (uint64_t)fd, (uint64_t)cmd, (uint64_t)arg, 0, 0, 0, &err);
    return (err != 0 || r < 0) ? -(err ? err : (int)(-r)) : 0;
}
static int hv_err_code(int rc) { return rc < 0 ? -rc : rc; }
static uint64_t hv_now_ticks(void) {
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}
#else
static void *hv_alloc_page(void) {
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void hv_free_page(void *p) { if (p) munmap(p, 4096); }
static int hv_open_dev(void) { return open("/dev/x1evm", O_RDWR); }
static void hv_close_dev(int fd) { close(fd); }
static int hv_ioctl(int fd, unsigned long cmd, void *arg) { return ioctl(fd, cmd, arg); }
static int hv_err_code(int rc) { (void)rc; return errno; }
static uint64_t hv_now_ticks(void) { return mach_absolute_time(); }
#endif

static uint64_t hv_read_cntvct(void) {
#ifdef X1E_FREESTANDING
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    /* On macOS arm64 EL0, raw `mrs cntvct_el0` is not guaranteed readable as the
     * 19.2 MHz physical counter (XNU exposes time via mach_absolute_time()). */
    return mach_absolute_time();
#endif
}

static bool x1e_vtimer_fired(const struct x1e_uapi_vcpu *vc) {
    /* Hardware CNTV_CTL_EL0 saved by EL2 Monitor.S on GuestExit:
     * bit 0 = ENABLE, bit 1 = IMASK, bit 2 = ISTATUS (asserted by hardware when CNTVCT >= CVAL). */
    if ((vc->cntv_ctl & 7ULL) == 5ULL) {
        return true;
    }
#ifdef X1E_FREESTANDING
    if ((vc->cntv_ctl & 3ULL) == 1ULL && hv_read_cntvct() >= vc->cntv_cval) {
        return true;
    }
#endif
    return false;
}

#ifndef X1E_FREESTANDING
/* Run a 2-instruction EL1 guest probe (`mrs x0, cntpct_el0; hvc #0`) on a temporary
 * /dev/x1evm fd to anchor hardware CNTPCT_EL0 against macOS mach_absolute_time(). */
static void x1e_calibrate_clock(uint64_t guest_hz) {
    if (g_clk_calibrated) return;
    mach_timebase_info_data_t tb = { 125, 3 };
    (void)mach_timebase_info(&tb);
    if (tb.numer != 0 && tb.denom != 0) {
        g_clk_host_hz = (1000000000ULL * (uint64_t)tb.denom) / (uint64_t)tb.numer;
    }
    if (guest_hz != 0) {
        g_clk_guest_hz = guest_hz;
    }
    int fd = open("/dev/x1evm", O_RDWR);
    if (fd < 0) return;
    uint64_t vm_id = 0;
    if (ioctl(fd, X1E_VM_IOC_CREATE, &vm_id) != 0) {
        close(fd);
        return;
    }
    uint32_t *code = (uint32_t *)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANON, -1, 0);
    struct x1e_uapi_vcpu *vc = (struct x1e_uapi_vcpu *)mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                                            MAP_PRIVATE | MAP_ANON, -1, 0);
    if (code != MAP_FAILED && vc != MAP_FAILED) {
        code[0] = 0xd53be020U; /* mrs x0, cntpct_el0 */
        code[1] = 0xd4000002U; /* hvc #0 */
        struct x1e_vm_map_req mreq = {
            .ipa = 0x40000000ULL,
            .user_va = (uint64_t)(uintptr_t)code,
            .size = 4096ULL,
            .prot = 5U, /* READ | EXEC */
            .pad = 0,
        };
        struct x1e_vm_flush_req freq = { mreq.user_va, mreq.size };
        memset(vc, 0, 4096);
        vc->pc = 0x40000000ULL;
        vc->pstate = 0x3c5ULL;
        vc->mpidr = 0x80000000ULL;
        struct x1e_vm_vcpu_add_req vreq = { 0, 0, (uint64_t)(uintptr_t)vc };
        if (ioctl(fd, X1E_VM_IOC_MAP_USER, &mreq) == 0 &&
            ioctl(fd, X1E_VM_IOC_FLUSH_ICACHE, &freq) == 0 &&
            ioctl(fd, X1E_VM_IOC_VCPU_ADD, &vreq) == 0) {
            uint64_t m_before = mach_absolute_time();
            uint32_t id = 0;
            int rc = ioctl(fd, X1E_VM_IOC_VCPU_RUN, &id);
            uint64_t m_after = mach_absolute_time();
            if (rc == 0 && vc->x[0] != 0) {
                g_clk_p0 = vc->x[0];
                g_clk_m0 = m_before + ((m_after - m_before) >> 1);
                g_clk_calibrated = true;
                hv_dbg("clock calibrated: p0=0x%llx (%llu Hz) <-> m0=0x%llx (%llu Hz) dt=%llu",
                       (unsigned long long)g_clk_p0, (unsigned long long)g_clk_guest_hz,
                       (unsigned long long)g_clk_m0, (unsigned long long)g_clk_host_hz,
                       (unsigned long long)(m_after - m_before));
            }
            uint32_t rem = 0;
            (void)ioctl(fd, X1E_VM_IOC_VCPU_REMOVE, &rem);
        }
    }
    (void)ioctl(fd, X1E_VM_IOC_DESTROY, NULL);
    if (vc != MAP_FAILED) munmap(vc, 4096);
    if (code != MAP_FAILED) munmap(code, 4096);
    close(fd);
}

static uint64_t x1e_guest_cval_to_host(uint64_t guest_cval) {
    if (!g_clk_calibrated || guest_cval == 0) return guest_cval;
    /* Add +1500 host ticks (~62 us) guard margin so VMM WFI sleep never wakes before
     * real 19.2 MHz hardware CNTVCT_EL0 reaches guest_cval (preserving ISTATUS=1). */
    __int128 dp = (__int128)(int64_t)(guest_cval - g_clk_p0);
    __int128 dm = (dp * (__int128)g_clk_host_hz) / (__int128)g_clk_guest_hz;
    __int128 res = (__int128)g_clk_m0 + dm + 1500;
    if (res <= 0) return 1ULL;
    if (res > (__int128)UINT64_MAX) return UINT64_MAX;
    return (uint64_t)res;
}

static uint64_t x1e_host_cval_to_guest(uint64_t host_cval) {
    if (!g_clk_calibrated || host_cval == 0) return host_cval;
    __int128 dm = (__int128)(int64_t)(host_cval - g_clk_m0);
    __int128 dp = (dm * (__int128)g_clk_guest_hz) / (__int128)g_clk_host_hz;
    __int128 res = (__int128)g_clk_p0 + dp;
    if (res <= 0) return 1ULL;
    if (res > (__int128)UINT64_MAX) return UINT64_MAX;
    return (uint64_t)res;
}
#endif

#ifndef X1E_FREESTANDING
/* QEMU converts timer ticks with CNTFRQ_EL0 (19.2 MHz here) instead of mach_timebase_info(),
 * and places devices by PARange, so report 36 bits like the M1 does. Recognized by the name of
 * a loaded image (libqemu-aarch64-softmmu.dylib, qemu-system-aarch64, ...); X1E_HV_PROFILE
 * overrides that ("qemu", anything else = generic). */
static bool x1e_profile_qemu(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("X1E_HV_PROFILE");
        int found = 0;
        if (e && e[0]) {
            found = strcmp(e, "qemu") == 0;
        } else {
            uint32_t n = _dyld_image_count();
            for (uint32_t i = 0; i < n && !found; i++) {
                const char *name = _dyld_get_image_name(i);
                const char *base = name ? strrchr(name, '/') : NULL;
                base = base ? base + 1 : name;
                if (base && (strncmp(base, "libqemu-", 8) == 0 || strncmp(base, "qemu-", 5) == 0)) found = 1;
            }
        }
        cached = found;
    }
    return cached == 1;
}

/* QEMU: value = (mach_absolute_time() - vtimer_offset) + ticks left in CNTFRQ_EL0 units. */
static uint64_t x1e_qemu_cval_get(struct x1e_hv_vcpu *v, uint64_t guest_cval) {
    uint64_t m = mach_absolute_time();
    int64_t left = (int64_t)(guest_cval - x1e_host_cval_to_guest(m));
    if (left > (1LL << 56)) left = 1LL << 56;
    if (left < -(1LL << 56)) left = -(1LL << 56);
    v->cval_host = m - v->vtimer_offset + (uint64_t)left;
    v->cval_guest = guest_cval;
    v->cval_valid = true;
    return v->cval_host;
}

static uint64_t x1e_qemu_cval_set(struct x1e_hv_vcpu *v, uint64_t value) {
    if (v->cval_valid && value == v->cval_host) return v->cval_guest;
    if (value == 0) return 0;
    uint64_t m = mach_absolute_time();
    return x1e_host_cval_to_guest(m) + (value - (m - v->vtimer_offset));
}
#else
static bool x1e_profile_qemu(void) { return false; }
#endif

static hv_return_t errno_to_hv(int e) {
    if (e == 0) return HV_SUCCESS;
    if (e == EBUSY) return HV_BUSY;
    if (e == EINVAL || e == EFAULT) return HV_BAD_ARGUMENT;
    if (e == ENOMEM || e == ENOSPC) return HV_NO_RESOURCES;
    if (e == ENXIO || e == ENOENT) return HV_NO_DEVICE;
    if (e == EPERM || e == EACCES) return HV_DENIED;
    return HV_ERROR;
}

/* Safe EL0-readable ARMv8 feature register synthesis matching X1E80100 + EL2 4K stage-2 monitor.
 * Never execute `mrs id_aa64*_el1` in macOS EL0 (would raise SIGILL). */
static uint64_t x1e_synth_feature_reg(hv_feature_reg_t reg) {
    uint64_t isar0 = g_vm_info.isar0 ? g_vm_info.isar0 : 0x0000102111112120ULL;
    bool gic_on = x1e_hv_gic_is_enabled();
    switch (reg) {
    case HV_FEATURE_REG_ID_AA64DFR0_EL1:
        /* DebugVer=6 (v8), BRPs=5 (6 breakpoints), WRPs=3 (4 watchpoints), PMUVer=0 (trapped/disabled) */
        return 0x0000000010305006ULL;
    case HV_FEATURE_REG_ID_AA64DFR1_EL1:
        return 0ULL;
    case HV_FEATURE_REG_ID_AA64ISAR0_EL1:
        return isar0;
    case HV_FEATURE_REG_ID_AA64ISAR1_EL1:
        /* DPB=1, APA/API=0 (conservative; monitor still saves keys), JSCVT=1, FCMA=1, LRCPC=2, FRINTTS=1, SB=1, SPECRES=1 */
        return 0x0000001100211001ULL;
    case HV_FEATURE_REG_ID_AA64ISAR2_EL1:
        return 0ULL;
    case HV_FEATURE_REG_ID_AA64MMFR0_EL1:
        /* PARange=2 (40-bit), ASIDBits=2 (16-bit), TGran4=0 (supported), TGran64=0xf (unsupported), TGran16=0 (unsupported) */
        return x1e_profile_qemu() ? 0x000000000F000021ULL : 0x000000000F000022ULL;
    case HV_FEATURE_REG_ID_AA64MMFR1_EL1:
        /* HAFDBS=0: X1E80100 has no hardware update of the access flag and dirty state (the register reads
         * 0x0000111111312120), and Windows leaves the access flag to a CPU that claims it.
         * VMIDBits=0, VH=0, HPDS=1, LO=0, PAN=2, SpecSEI=1 as the hardware */
        return 0x0000000001201000ULL;
    case HV_FEATURE_REG_ID_AA64MMFR2_EL1:
        /* CnP=1, UAO=1, LSM=0 (not in this CPU), IESB=1, CCIDX=1 (CCSIDR_EL1 is not trapped), AT=1, IDS=0 */
        return 0x0000000100101011ULL;
    case HV_FEATURE_REG_ID_AA64PFR0_EL1:
        /* EL0=1 (64b), EL1=1 (64b), EL2=0, EL3=0, FP=0, AdvSIMD=0, GIC=(gic_on?1:0), CSV2=1 (2 would
         * promise SCXTNUM_EL1, which traps), CSV3=1, DIT=1 */
        return 0x1101000000000011ULL | (gic_on ? (1ULL << 24) : 0ULL);
    case HV_FEATURE_REG_ID_AA64PFR1_EL1:
        /* BT=1, SSBS=2, MTE=0 */
        return 0x0000000000000021ULL;
    case HV_FEATURE_REG_CTR_EL0: {
        uint64_t v = 0x8444c004ULL;
        __asm__ volatile("mrs %0, ctr_el0" : "=r"(v));
        return v;
    }
    case HV_FEATURE_REG_CLIDR_EL1:
        /* L1 separate I/D (3), L2 unified (4), LoUIS=1, LoC=2, LoUU=1 */
        return 0x0a200023ULL;
    case HV_FEATURE_REG_DCZID_EL0: {
        uint64_t v = 4ULL;
        __asm__ volatile("mrs %0, dczid_el0" : "=r"(v));
        return v;
    }
    case HV_FEATURE_REG_ID_AA64SMFR0_EL1:
    case HV_FEATURE_REG_ID_AA64ZFR0_EL1:
    case HV_FEATURE_REG_ID_AA64PFR2_EL1:
    case HV_FEATURE_REG_ID_AA64MMFR3_EL1:
    case HV_FEATURE_REG_ID_AA64MMFR4_EL1:
        return 0ULL;
    default:
        return 0ULL;
    }
}

/* ---- VM config ---- */
static struct x1e_vm_cfg_data *vm_cfg_data(hv_vm_config_t config) {
    if (!config) return NULL;
#ifdef X1E_HV_FRAMEWORK
    return x1e_hv_objc_vm_cfg_data((void *)config);
#else
    return &config->data;
#endif
}

hv_vm_config_t hv_vm_config_create(void) {
#ifdef X1E_HV_FRAMEWORK
    hv_dbg("hv_vm_config_create()");
    return (hv_vm_config_t)x1e_hv_objc_vm_cfg_create();
#else
    hv_lock(&g_vm_lock);
    for (uint32_t i = 0; i < HV_MAX_CFGS; i++) {
        if (!g_vm_cfgs[i].used) {
            g_vm_cfgs[i].used = 1;
            g_vm_cfgs[i].data.ipa_bits = 39;
            g_vm_cfgs[i].data.granule = HV_IPA_GRANULE_4KB;
            g_vm_cfgs[i].data.el2_enabled = false;
            hv_unlock(&g_vm_lock);
            return &g_vm_cfgs[i];
        }
    }
    hv_unlock(&g_vm_lock);
    return NULL;
#endif
}

void hv_vm_config_release(hv_vm_config_t config) {
    if (!config) return;
#ifdef X1E_HV_FRAMEWORK
    x1e_hv_objc_release((void *)config);
#else
    hv_lock(&g_vm_lock);
    config->used = 0;
    hv_unlock(&g_vm_lock);
#endif
}

hv_return_t hv_vm_config_get_default_ipa_granule(hv_ipa_granule_t *granule) {
    if (!granule) return HV_BAD_ARGUMENT;
    *granule = HV_IPA_GRANULE_4KB;
    return HV_SUCCESS;
}

hv_return_t hv_vm_config_get_ipa_granule(hv_vm_config_t config, hv_ipa_granule_t *granule) {
    struct x1e_vm_cfg_data *d = vm_cfg_data(config);
    if (!d || !granule) return HV_BAD_ARGUMENT;
    *granule = d->granule;
    return HV_SUCCESS;
}

hv_return_t hv_vm_config_set_ipa_granule(hv_vm_config_t config, hv_ipa_granule_t granule) {
    struct x1e_vm_cfg_data *d = vm_cfg_data(config);
    if (!d) return HV_BAD_ARGUMENT;
    if (granule == HV_IPA_GRANULE_16KB) return HV_UNSUPPORTED;
    if (granule != HV_IPA_GRANULE_4KB) return HV_BAD_ARGUMENT;
    d->granule = granule;
    return HV_SUCCESS;
}

hv_return_t hv_vm_config_get_max_ipa_size(uint32_t *ipa_bit_length) {
    if (!ipa_bit_length) return HV_BAD_ARGUMENT;
    *ipa_bit_length = 39;
    hv_dbg("hv_vm_config_get_max_ipa_size -> 39");
    return HV_SUCCESS;
}

hv_return_t hv_vm_config_get_default_ipa_size(uint32_t *ipa_bit_length) {
    if (!ipa_bit_length) return HV_BAD_ARGUMENT;
    *ipa_bit_length = 39;
    hv_dbg("hv_vm_config_get_default_ipa_size -> 39");
    return HV_SUCCESS;
}

hv_return_t hv_vm_config_set_ipa_size(hv_vm_config_t config, uint32_t ipa_bit_length) {
    struct x1e_vm_cfg_data *d = vm_cfg_data(config);
    if (!d) return HV_BAD_ARGUMENT;
    if (ipa_bit_length < 32 || ipa_bit_length > 39) return HV_BAD_ARGUMENT;
    d->ipa_bits = ipa_bit_length;
    hv_dbg("hv_vm_config_set_ipa_size(%u) -> OK", ipa_bit_length);
    return HV_SUCCESS;
}

hv_return_t hv_vm_config_get_ipa_size(hv_vm_config_t config, uint32_t *ipa_bit_length) {
    struct x1e_vm_cfg_data *d = vm_cfg_data(config);
    if (!d || !ipa_bit_length) return HV_BAD_ARGUMENT;
    *ipa_bit_length = d->ipa_bits;
    return HV_SUCCESS;
}

hv_return_t hv_vm_config_get_el2_supported(bool *el2_supported) {
    if (!el2_supported) return HV_BAD_ARGUMENT;
    *el2_supported = false;
    return HV_SUCCESS;
}

hv_return_t hv_vm_config_get_el2_enabled(hv_vm_config_t config, bool *el2_enabled) {
    struct x1e_vm_cfg_data *d = vm_cfg_data(config);
    if (!d || !el2_enabled) return HV_BAD_ARGUMENT;
    *el2_enabled = d->el2_enabled;
    return HV_SUCCESS;
}

hv_return_t hv_vm_config_set_el2_enabled(hv_vm_config_t config, bool el2_enabled) {
    struct x1e_vm_cfg_data *d = vm_cfg_data(config);
    if (!d) return HV_BAD_ARGUMENT;
    if (el2_enabled) return HV_UNSUPPORTED;
    d->el2_enabled = false;
    return HV_SUCCESS;
}

/* ---- vCPU config ---- */
hv_vcpu_config_t hv_vcpu_config_create(void) {
#ifdef X1E_HV_FRAMEWORK
    hv_dbg("hv_vcpu_config_create()");
    return (hv_vcpu_config_t)x1e_hv_objc_vcpu_cfg_create();
#else
    hv_lock(&g_vm_lock);
    for (uint32_t i = 0; i < HV_MAX_CFGS; i++) {
        if (!g_vcpu_cfgs[i].used) {
            g_vcpu_cfgs[i].used = 1;
            hv_unlock(&g_vm_lock);
            return &g_vcpu_cfgs[i];
        }
    }
    hv_unlock(&g_vm_lock);
    return NULL;
#endif
}

hv_return_t hv_vcpu_config_get_feature_reg(hv_vcpu_config_t config,
                                           hv_feature_reg_t feature_register,
                                           uint64_t *value) {
    if (!config || !value) return HV_BAD_ARGUMENT;
    if (feature_register > HV_FEATURE_REG_ID_AA64MMFR4_EL1) return HV_BAD_ARGUMENT;
    *value = x1e_synth_feature_reg(feature_register);
    hv_dbg("hv_vcpu_config_get_feature_reg(%u) -> 0x%llx",
           (unsigned)feature_register, (unsigned long long)*value);
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_config_get_ccsidr_el1_sys_reg_values(hv_vcpu_config_t config,
                                                         uint32_t cache_type,
                                                         uint64_t values[8]) {
    if (!config || !values || cache_type > 1) return HV_BAD_ARGUMENT;
    hv_zero(values, sizeof(uint64_t) * 8);
    /* Minimal 64-byte line size cache geometry (L1=64KiB, L2=4MiB) */
    values[0] = 0x700fe01aULL;
    values[1] = 0x70ffe07aULL;
    return HV_SUCCESS;
}

/* ---- VM lifecycle ---- */
hv_return_t hv_vm_get_max_vcpu_count(uint32_t *max_vcpu_count) {
    if (!max_vcpu_count) return HV_BAD_ARGUMENT;
    *max_vcpu_count = HV_MAX_VCPUS;
    hv_dbg("hv_vm_get_max_vcpu_count -> %u", HV_MAX_VCPUS);
    return HV_SUCCESS;
}

hv_return_t hv_vm_create(hv_vm_config_t config) {
    struct x1e_vm_cfg_data *d = vm_cfg_data(config);
    if (d && d->granule != HV_IPA_GRANULE_4KB) return HV_UNSUPPORTED;
    if (d && d->el2_enabled) return HV_UNSUPPORTED;
    hv_lock(&g_vm_lock);
    if (g_vm_fd >= 0) {
        hv_unlock(&g_vm_lock);
        return HV_BUSY;
    }
    int fd = hv_open_dev();
    if (fd < 0) {
        int e = hv_err_code(fd);
        hv_unlock(&g_vm_lock);
        hv_dbg("hv_vm_create: open(/dev/x1evm) failed errno=%d", e);
        return (e == EPERM || e == EACCES) ? HV_DENIED : HV_NO_DEVICE;
    }
    hv_zero(&g_vm_info, sizeof(g_vm_info));
    if (hv_ioctl(fd, X1E_VM_IOC_INFO, &g_vm_info) != 0) {
        hv_close_dev(fd);
        hv_unlock(&g_vm_lock);
        return HV_NO_DEVICE;
    }
    uint64_t vm_id = 0;
    int rc = hv_ioctl(fd, X1E_VM_IOC_CREATE, &vm_id);
    if (rc != 0) {
        int err = hv_err_code(rc);
        hv_close_dev(fd);
        hv_unlock(&g_vm_lock);
        hv_dbg("hv_vm_create: IOC_CREATE failed errno=%d", err);
        return errno_to_hv(err);
    }
    g_vm_fd = fd;
    hv_zero(g_vcpus, sizeof(g_vcpus));
    hv_zero(g_regions, sizeof(g_regions));
    x1e_hv_gic_reset_internal();
    hv_unlock(&g_vm_lock);
#ifndef X1E_FREESTANDING
    x1e_calibrate_clock(g_vm_info.cntfrq);
#endif
    hv_dbg("hv_vm_create -> OK vm_id=%llu midr=0x%llx isar0=0x%llx cntfrq=%llu",
           (unsigned long long)vm_id, (unsigned long long)g_vm_info.midr,
           (unsigned long long)g_vm_info.isar0, (unsigned long long)g_vm_info.cntfrq);
    return HV_SUCCESS;
}

hv_return_t hv_vm_destroy(void) {
    hv_lock(&g_vm_lock);
    if (g_vm_fd < 0) {
        hv_unlock(&g_vm_lock);
        return HV_NO_DEVICE;
    }
    for (uint32_t i = 0; i < HV_MAX_VCPUS; i++) {
        if (g_vcpus[i].active) {
            hv_unlock(&g_vm_lock);
            return HV_BUSY;
        }
    }
    (void)hv_ioctl(g_vm_fd, X1E_VM_IOC_DESTROY, NULL);
    hv_close_dev(g_vm_fd);
    g_vm_fd = -1;
    hv_unlock(&g_vm_lock);
    hv_dbg("hv_vm_destroy -> OK");
    return HV_SUCCESS;
}

hv_return_t hv_vm_map(void *addr, hv_ipa_t ipa, size_t size, hv_memory_flags_t flags) {
    if (g_vm_fd < 0) return HV_NO_DEVICE;
    if (size == 0) return HV_ERROR;
    if (!addr || (((uintptr_t)addr | ipa | size) & 0xFFFULL) != 0) return HV_BAD_ARGUMENT;
    if (flags == 0 || (flags & ~7ULL) != 0 || !(flags & HV_MEMORY_READ)) return HV_BAD_ARGUMENT;
    uint64_t u_va = (uint64_t)(uintptr_t)addr;
    /* Fast path: if (ipa, size) is already covered at the exact same backing VA inside a
     * pinned parent region (e.g. balloon sub-page re-map after no-op sub-range unmap),
     * avoid fragmenting kernel u->maps[] slots. */
    hv_lock(&g_vm_lock);
    for (uint32_t i = 0; i < HV_MAX_REGIONS; i++) {
        if (g_regions[i].active &&
            ipa >= g_regions[i].ipa &&
            size <= g_regions[i].size &&
            (ipa - g_regions[i].ipa) <= (g_regions[i].size - size) &&
            u_va == g_regions[i].va + (ipa - g_regions[i].ipa)) {
            uint64_t rflags = g_regions[i].flags;
            hv_unlock(&g_vm_lock);
            if (flags != rflags) {
                struct x1e_vm_protect_req preq = { ipa, (uint64_t)size, (uint32_t)flags, 0 };
                (void)hv_ioctl(g_vm_fd, X1E_VM_IOC_PROTECT_USER, &preq);
            }
            return HV_SUCCESS;
        }
    }
    hv_unlock(&g_vm_lock);
    struct x1e_vm_map_req req = {
        .ipa = ipa,
        .user_va = u_va,
        .size = (uint64_t)size,
        .prot = (uint32_t)flags,
        .pad = 0,
    };
    int rc = hv_ioctl(g_vm_fd, X1E_VM_IOC_MAP_USER, &req);
    if (rc != 0) {
        int err = hv_err_code(rc);
        hv_dbg("hv_vm_map(va=%p ipa=0x%llx size=0x%zx flags=0x%llx) FAIL errno=%d",
               addr, (unsigned long long)ipa, size, (unsigned long long)flags, err);
        return errno_to_hv(err);
    }
    if (flags & HV_MEMORY_EXEC) {
        struct x1e_vm_flush_req freq = { req.user_va, req.size };
        (void)hv_ioctl(g_vm_fd, X1E_VM_IOC_FLUSH_ICACHE, &freq);
    }
    hv_lock(&g_vm_lock);
    for (uint32_t i = 0; i < HV_MAX_REGIONS; i++) {
        if (!g_regions[i].active) {
            g_regions[i].active = 1;
            g_regions[i].va = u_va;
            g_regions[i].ipa = ipa;
            g_regions[i].size = (uint64_t)size;
            g_regions[i].flags = (uint64_t)flags;
            break;
        }
    }
    hv_unlock(&g_vm_lock);
    hv_dbg("hv_vm_map(va=%p ipa=0x%llx size=0x%zx flags=0x%llx) -> OK",
           addr, (unsigned long long)ipa, size, (unsigned long long)flags);
    return HV_SUCCESS;
}

hv_return_t hv_vm_unmap(hv_ipa_t ipa, size_t size) {
    if (g_vm_fd < 0) return HV_NO_DEVICE;
    if (size == 0 || ((ipa | size) & 0xFFFULL) != 0) return HV_BAD_ARGUMENT;
    /* Because guest RAM is pinned in full via /dev/x1evm, keep strict sub-range unmaps
     * (e.g. 4 KiB memory balloon page-outs) as a clean no-op so re-maps never exhaust
     * kernel u->maps[] slots. Full-region unmaps still teardown and unwire normally. */
    hv_lock(&g_vm_lock);
    int exact = -1;
    bool strict_sub = false;
    for (uint32_t i = 0; i < HV_MAX_REGIONS; i++) {
        if (!g_regions[i].active) continue;
        if (g_regions[i].ipa == ipa && g_regions[i].size == (uint64_t)size) {
            exact = (int)i;
            break;
        }
        if (ipa >= g_regions[i].ipa &&
            (uint64_t)size < g_regions[i].size &&
            (ipa - g_regions[i].ipa) <= (g_regions[i].size - (uint64_t)size)) {
            strict_sub = true;
        }
    }
    if (exact < 0 && strict_sub) {
        hv_unlock(&g_vm_lock);
        return HV_SUCCESS;
    }
    if (exact >= 0) {
        g_regions[exact].active = 0;
    }
    hv_unlock(&g_vm_lock);
    struct x1e_vm_unmap_req req = { ipa, (uint64_t)size };
    int rc = hv_ioctl(g_vm_fd, X1E_VM_IOC_UNMAP_USER, &req);
    hv_dbg("hv_vm_unmap(ipa=0x%llx size=0x%zx) -> rc=%d", (unsigned long long)ipa, size, rc);
    return rc == 0 ? HV_SUCCESS : errno_to_hv(hv_err_code(rc));
}

hv_return_t hv_vm_protect(hv_ipa_t ipa, size_t size, hv_memory_flags_t flags) {
    if (g_vm_fd < 0) return HV_NO_DEVICE;
    if (size == 0 || ((ipa | size) & 0xFFFULL) != 0) return HV_BAD_ARGUMENT;
    if (flags == 0 || (flags & ~7ULL) != 0 || !(flags & HV_MEMORY_READ)) return HV_BAD_ARGUMENT;
    struct x1e_vm_protect_req req = { ipa, (uint64_t)size, (uint32_t)flags, 0 };
    int rc = hv_ioctl(g_vm_fd, X1E_VM_IOC_PROTECT_USER, &req);
    return rc == 0 ? HV_SUCCESS : errno_to_hv(hv_err_code(rc));
}

/* ---- vCPU lifecycle ---- */
hv_return_t hv_vcpu_create(hv_vcpu_t *vcpu, hv_vcpu_exit_t **exit, hv_vcpu_config_t config) {
    (void)config;
    if (!vcpu || !exit) return HV_BAD_ARGUMENT;
    if (g_vm_fd < 0) return HV_NO_DEVICE;
    struct x1e_uapi_vcpu *page = (struct x1e_uapi_vcpu *)hv_alloc_page();
    if (!page) return HV_NO_RESOURCES;
    hv_zero(page, 4096);
    page->pstate = 0x3c5ULL; /* EL1h, DAIF masked */
    page->ich_vtr = g_vm_info.ich_vtr ? g_vm_info.ich_vtr : 3;
    /* Reset values of the CPU interface: everything masked and off, smallest binary points. */
    page->ich_vmcr = x1e_hv_gic_is_enabled() ? (2ULL << 21) | (3ULL << 18)
                                             : (0xFFULL << 24) | (1ULL << 1);

    hv_lock(&g_vm_lock);
    uint32_t slot = HV_MAX_VCPUS;
    for (uint32_t i = 0; i < HV_MAX_VCPUS; i++) {
        if (!g_vcpus[i].active) { slot = i; break; }
    }
    if (slot == HV_MAX_VCPUS) {
        hv_unlock(&g_vm_lock);
        hv_free_page(page);
        return HV_NO_RESOURCES;
    }
    struct x1e_vm_vcpu_add_req req = { slot, 0, (uint64_t)(uintptr_t)page };
    int rc = hv_ioctl(g_vm_fd, X1E_VM_IOC_VCPU_ADD, &req);
    if (rc != 0) {
        int err = hv_err_code(rc);
        hv_unlock(&g_vm_lock);
        hv_free_page(page);
        hv_dbg("hv_vcpu_create: IOC_VCPU_ADD slot=%u failed errno=%d", slot, err);
        return errno_to_hv(err);
    }
    hv_zero(&g_vcpus[slot], sizeof(g_vcpus[slot]));
    g_vcpus[slot].active = 1;
    g_vcpus[slot].id = slot;
    g_vcpus[slot].state = page;
    g_vcpus[slot].vtimer_mask = false;
    g_vcpus[slot].vtimer_offset = 0;
    g_vcpus[slot].mpidr = 0x80000000ULL | slot;
    page->mpidr = g_vcpus[slot].mpidr;
    *vcpu = slot;
    *exit = &g_vcpus[slot].exit;
    hv_unlock(&g_vm_lock);
    hv_dbg("hv_vcpu_create -> slot=%u mpidr=0x%llx", slot, (unsigned long long)page->mpidr);
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_destroy(hv_vcpu_t vcpu) {
    if (g_vm_fd < 0) return HV_NO_DEVICE;
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    uint32_t id = (uint32_t)vcpu;
    int rc = hv_ioctl(g_vm_fd, X1E_VM_IOC_VCPU_REMOVE, &id);
    if (rc != 0) return errno_to_hv(hv_err_code(rc));
    hv_lock(&g_vm_lock);
    struct x1e_uapi_vcpu *page = g_vcpus[id].state;
    g_vcpus[id].active = 0;
    g_vcpus[id].state = NULL;
    hv_unlock(&g_vm_lock);
    hv_free_page(page);
    hv_dbg("hv_vcpu_destroy(slot=%u) -> OK", id);
    return HV_SUCCESS;
}

hv_return_t hv_vcpus_exit(hv_vcpu_t *vcpus, uint32_t vcpu_count) {
    if (g_vm_fd < 0) return HV_NO_DEVICE;
    if (!vcpus) return HV_BAD_ARGUMENT;
    for (uint32_t i = 0; i < vcpu_count; i++) {
        if (vcpus[i] >= HV_MAX_VCPUS || !g_vcpus[vcpus[i]].active)
            return HV_BAD_ARGUMENT;
        uint32_t id = (uint32_t)vcpus[i];
        __atomic_store_n(&g_vcpus[id].external_cancel, 1u, __ATOMIC_RELEASE);
        int rc = hv_ioctl(g_vm_fd, X1E_VM_IOC_VCPU_EXIT, &id);
        if (rc != 0) return errno_to_hv(hv_err_code(rc));
#ifndef X1E_FREESTANDING
        (void)x1e_unpark(id);
#endif
    }
    return HV_SUCCESS;
}

void x1e_hv_kick_aff0(uint32_t aff0) {
    if (g_vm_fd < 0) return;
    for (uint32_t i = 0; i < HV_MAX_VCPUS; i++) {
        if (g_vcpus[i].active && (uint32_t)(g_vcpus[i].mpidr & 0xffu) == aff0) {
            uint32_t id = g_vcpus[i].id;
#ifndef X1E_FREESTANDING
            if (x1e_unpark(id)) return;
#endif
            __atomic_store_n(&g_vcpus[id].internal_kick, 1u, __ATOMIC_RELEASE);
            (void)hv_ioctl(g_vm_fd, X1E_VM_IOC_VCPU_EXIT, &id);
            return;
        }
    }
}

hv_return_t hv_vcpu_get_exec_time(hv_vcpu_t vcpu, uint64_t *time) {
    if (!time || vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    *time = __atomic_load_n(&g_vcpus[vcpu].exec_time_ticks, __ATOMIC_RELAXED);
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_set_pending_interrupt(hv_vcpu_t vcpu, hv_interrupt_type_t type, bool pending) {
    if (g_vm_fd < 0) return HV_NO_DEVICE;
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    if (type != HV_INTERRUPT_TYPE_IRQ && type != HV_INTERRUPT_TYPE_FIQ) return HV_BAD_ARGUMENT;
    struct x1e_hv_vcpu *v = &g_vcpus[vcpu];
    if (type == HV_INTERRUPT_TYPE_IRQ) {
        if (pending) __atomic_add_fetch(&v->pending_irq, 1u, __ATOMIC_RELEASE);
        else __atomic_store_n(&v->pending_irq, 0u, __ATOMIC_RELEASE);
    } else {
        if (pending) __atomic_add_fetch(&v->pending_fiq, 1u, __ATOMIC_RELEASE);
        else __atomic_store_n(&v->pending_fiq, 0u, __ATOMIC_RELEASE);
    }
    if (pending && __atomic_load_n(&v->running, __ATOMIC_ACQUIRE)) {
        uint32_t id = v->id;
        __atomic_store_n(&v->internal_kick, 1u, __ATOMIC_RELEASE);
        (void)hv_ioctl(g_vm_fd, X1E_VM_IOC_VCPU_EXIT, &id);
    }
    return HV_SUCCESS;
}

void *_hv_vcpu_get_context(hv_vcpu_t vcpu) {
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return NULL;
    g_vcpus[vcpu].hv_ctx[1] = g_vcpus[vcpu].actlr_el1;
    g_vcpus[vcpu].hv_ctx[2] = g_vcpus[vcpu].state->sctlr;
    return (void *)g_vcpus[vcpu].hv_ctx;
}

/* Emulate EL2-trapped debug / PMU / SPE / trace / AMU system registers internally so
 * Hypervisor.framework callers only see architectural sysreg traps they expect (such as
 * ICC_* / GIC / PSCI / custom registers), matching Apple Hypervisor.framework semantics. */
static bool x1e_hv_handle_trapped_sysreg(struct x1e_hv_vcpu *v, uint64_t esr) {
    struct x1e_uapi_vcpu *vc = v->state;
    unsigned op0 = (unsigned)((esr >> 20) & 3ULL);
    unsigned op2 = (unsigned)((esr >> 17) & 7ULL);
    unsigned op1 = (unsigned)((esr >> 14) & 7ULL);
    unsigned crn = (unsigned)((esr >> 10) & 15ULL);
    unsigned rt  = (unsigned)((esr >> 5)  & 31ULL);
    unsigned crm = (unsigned)((esr >> 1)  & 15ULL);
    unsigned is_read = (unsigned)(esr & 1ULL);
    uint64_t wval = (rt == 31) ? 0ULL : vc->x[rt];
    uint64_t rval = 0ULL;

    /* All ARMv8 debug system registers live in op0 == 2 (trapped by MDCR_EL2.TDA/TDOSA/TDRA). */
    if (op0 == 2) {
        if (op1 == 0 && crn == 0 && crm == 2 && op2 == 2) {
            /* MDSCR_EL1 */
            if (is_read) rval = v->mdscr_el1;
            else v->mdscr_el1 = wval;
        } else if (op1 == 0 && crn == 0 && crm == 2 && op2 == 0) {
            /* MDCCINT_EL1 */
            if (is_read) rval = v->mdccint_el1;
            else v->mdccint_el1 = wval;
        } else if (op1 == 0 && crn == 0 && op2 >= 4 && op2 <= 7) {
            /* DBGBVRn / DBGBCRn / DBGWVRn / DBGWCRn */
            uint64_t *slot = NULL;
            if (op2 == 4) slot = &v->dbgbvr[crm];
            else if (op2 == 5) slot = &v->dbgbcr[crm];
            else if (op2 == 6) slot = &v->dbgwvr[crm];
            else slot = &v->dbgwcr[crm];
            if (is_read) rval = *slot;
            else *slot = wval;
        } else if (op1 == 0 && crn == 1 && crm == 0 && op2 == 4) {
            /* OSLAR_EL1 (WO) */
            if (!is_read) v->os_lock = (uint32_t)(wval & 1ULL);
        } else if (op1 == 0 && crn == 1 && crm == 1 && op2 == 4) {
            /* OSLSR_EL1 (RO): OSLM=0b10 (implemented), OSLK=os_lock */
            rval = 0x8ULL | (v->os_lock ? 2ULL : 0ULL);
        } else {
            /* OSDLR_EL1, DBGPRCR_EL1, MDRAR_EL1, DBGCLAIM*, DBGAUTHSTATUS, MDCCSR, DBGDTR*: RAZ/WI */
            rval = 0ULL;
        }
        if (is_read && rt != 31) vc->x[rt] = rval;
        vc->pc += 4;
        return true;
    }

    /* Trapped EL1/EL0 sysregs under HCR_EL2.{TACR,TIDCP,TLOR,TERR}, MDCR_EL2, CPTR_EL2, CNTHCTL_EL2 */
    if (op0 == 3) {
        /* ACTLR_EL1 (HCR_EL2.TACR): op0=3, op1=0, crn=1, crm=0, op2=1 */
        if (op1 == 0 && crn == 1 && crm == 0 && op2 == 1) {
            if (is_read) {
                if (rt != 31) vc->x[rt] = v->actlr_el1;
            } else {
                v->actlr_el1 = wval;
                v->hv_ctx[1] = wval;
            }
            vc->pc += 4;
            return true;
        }
        /* Physical timer CNTP_*_EL0 (CNTHCTL_EL2.EL1PCEN=0): op0=3, op1=3, crn=14, crm=2 */
        if (op1 == 3 && crn == 14 && crm == 2 && op2 <= 2) {
            if (op2 == 0) { /* CNTP_TVAL_EL0 */
                if (is_read) {
                    if (rt != 31)
                        vc->x[rt] = (uint64_t)(int64_t)(int32_t)(v->cntp_cval_el0 - hv_read_cntvct());
                } else {
                    v->cntp_cval_el0 = hv_read_cntvct() + (uint64_t)(int64_t)(int32_t)wval;
                }
            } else if (op2 == 1) { /* CNTP_CTL_EL0 */
                if (is_read) {
                    uint64_t st = v->cntp_ctl_el0 & ~4ULL;
                    if ((st & 1ULL) && hv_read_cntvct() >= v->cntp_cval_el0) st |= 4ULL;
                    if (rt != 31) vc->x[rt] = st;
                } else {
                    v->cntp_ctl_el0 = wval & 3ULL;
                }
            } else { /* CNTP_CVAL_EL0 */
                if (is_read) {
                    if (rt != 31) vc->x[rt] = v->cntp_cval_el0;
                } else {
                    v->cntp_cval_el0 = wval;
                }
            }
            vc->pc += 4;
            return true;
        }
        /* The performance counters are the VMM's to emulate, as with Apple's Hypervisor.framework (measured):
         * PMCR_EL0 .. PMOVSSET_EL0, PMEVCNTRn_EL0, PMEVTYPERn_EL0, PMCCFILTR_EL0. Windows' boot manager
         * divides by what PMCCNTR_EL0 advanced, so it must not read as zero. */
        if ((crn == 9 && crm >= 12 && crm <= 14 && !(op1 == 0 && crm == 14 && op2 == 6)) ||
            (op1 == 3 && crn == 14 && crm >= 8)) {
            return false;
        }
        bool raz_wi = false;
        if (crn == 9 && crm >= 9 && crm <= 14) {
            /* SPE (crm=9..10), PMMIR_EL1 */
            raz_wi = true;
        } else if (op1 == 0 && crn == 1 && crm == 2 && op2 == 1) {
            /* TRFCR_EL1 */
            raz_wi = true;
        } else if (op1 == 3 && crn == 13 && crm >= 2 && crm <= 5) {
            /* Activity Monitors (AM*_EL0) */
            raz_wi = true;
        } else if (op1 == 0 && crn == 10 && crm == 4) {
            /* LOR* registers (HCR_EL2.TLOR) */
            raz_wi = true;
        } else if (op1 == 0 && crn == 5 && (crm == 3 || crm == 4)) {
            /* RAS ERR* registers (HCR_EL2.TERR) */
            raz_wi = true;
        } else if (crn == 11 || crn == 15) {
            /* IMPLEMENTATION DEFINED registers (HCR_EL2.TIDCP) */
            raz_wi = true;
        }
        if (raz_wi) {
            if (is_read && rt != 31) vc->x[rt] = 0ULL;
            vc->pc += 4;
            return true;
        }
    }
    return false;
}

#ifndef X1E_FREESTANDING
/* WFI with the in-library GIC: like Hypervisor.framework, sleep here instead of returning to the
 * VMM. Ends on an interrupt, on the virtual timer, or on a request to stop. */
static void x1e_wfi_park(struct x1e_hv_vcpu *v) {
    struct x1e_hv_park *k = &g_park[v->id];
    const struct x1e_uapi_vcpu *vc = v->state;
    mach_timebase_info_data_t tb = { 125, 3 };
    (void)mach_timebase_info(&tb);
    pthread_mutex_lock(&k->mtx);
    k->woken = false;
    k->parked = true;
    for (;;) {
        /* internal_kick stays set: the kernel has latched the same request for the next run. */
        if (k->woken || __atomic_load_n(&v->external_cancel, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&v->internal_kick, __ATOMIC_ACQUIRE) || x1e_hv_gic_has_pending(v->id, vc)) break;
        uint64_t ns = 1000000000ULL;
        if (x1e_hv_gic_vtimer_wakes(v->id, vc)) {
            uint64_t now = mach_absolute_time(), at = x1e_guest_cval_to_host(vc->cntv_cval);
            if (!g_clk_calibrated) ns = 1000000ULL;
            else if (at <= now) break;
            else {
                uint64_t left = at - now;
                if (left < 48000000ULL) ns = left * tb.numer / tb.denom;
            }
        }
        struct timespec ts = { (time_t)(ns / 1000000000ULL), (long)(ns % 1000000000ULL) };
        (void)pthread_cond_timedwait_relative_np(&k->cv, &k->mtx, &ts);
        if (!g_clk_calibrated) break;
    }
    k->parked = false;
    pthread_mutex_unlock(&k->mtx);
}
#endif

#ifndef X1E_FREESTANDING
/* Debugging: every system register that traps, and every other kind of trap, once for each machine. */
static void hv_dbg_note(struct x1e_hv_vcpu *v, const struct x1e_uapi_vcpu *vc, uint32_t reason, uint64_t ec, uint64_t esr) {
    static uint32_t seen[256], n;
    if (reason == 3U) return;
    uint32_t key = (uint32_t)(ec << 26);
    if (ec == 0x18ULL) {
        key = (uint32_t)(esr & 0xfffffc1fULL);              /* without the general register */
        v->dbg_last_sysreg = esr;
        v->dbg_last_sysreg_pc = vc->pc;
    }
    uint32_t have = __atomic_load_n(&n, __ATOMIC_ACQUIRE);
    if (have > 256U) have = 256U;
    for (uint32_t i = 0; i < have; i++) if (seen[i] == key) return;
    uint32_t at = __atomic_fetch_add(&n, 1U, __ATOMIC_ACQ_REL);
    if (at >= 256U) return;
    seen[at] = key;
    if (ec == 0x18ULL) {
        unsigned rt = (unsigned)((esr >> 5) & 31ULL);
        hv_dbg("vcpu%u first %s S%u_%u_C%u_C%u_%u pc=0x%llx x%u=0x%llx", v->id, (esr & 1ULL) ? "mrs" : "msr",
               (unsigned)(esr >> 20) & 3U, (unsigned)(esr >> 14) & 7U, (unsigned)(esr >> 10) & 15U,
               (unsigned)(esr >> 1) & 15U, (unsigned)(esr >> 17) & 7U, (unsigned long long)vc->pc,
               rt, (unsigned long long)(rt == 31U ? 0ULL : vc->x[rt]));
    } else {
        hv_dbg("vcpu%u first trap r=%u ec=0x%llx esr=0x%llx far=0x%llx pc=0x%llx x0=0x%llx x1=0x%llx", v->id, reason,
               (unsigned long long)ec, (unsigned long long)esr, (unsigned long long)vc->exit_far,
               (unsigned long long)vc->pc, (unsigned long long)vc->x[0], (unsigned long long)vc->x[1]);
    }
}
#endif

#ifndef X1E_FREESTANDING
#include "x1e_hv_dump.inc"
#endif

/* The monitor enters the guest with CNTV_CTL_EL0.IMASK set while an expired timer is being delivered and
 * takes it back on exit, unless CNTV_CVAL_EL0 changed. A guest that re-arms the timer by writing only CVAL
 * or TVAL (Windows does) never clears IMASK itself, so its timer would stay silent for good. */
static void x1e_vtimer_unmask_rearmed(struct x1e_uapi_vcpu *vc, uint64_t pre_ctl, uint64_t pre_cval, bool masked) {
    uint64_t now;
    if ((pre_ctl & 3ULL) != 1ULL || (vc->cntv_ctl & 3ULL) != 3ULL || vc->cntv_cval == pre_cval) return;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now));
    if (masked || now >= pre_cval) vc->cntv_ctl &= ~2ULL;
}

hv_return_t hv_vcpu_run(hv_vcpu_t vcpu) {
    if (g_vm_fd < 0) return HV_NO_DEVICE;
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    struct x1e_hv_vcpu *v = &g_vcpus[vcpu];
    struct x1e_uapi_vcpu *vc = v->state;

    for (;;) {
        bool gic_on = x1e_hv_gic_is_enabled();
        uint64_t flags = 0;
        uint32_t irq_gen = 0;
        uint32_t fiq_gen = 0;
        if (gic_on) {
            flags |= X1E_VCPU_FLAG_VGIC | X1E_VCPU_FLAG_TID3;
            x1e_hv_gic_vcpu_prepare(v->id, vc);
        } else {
            flags |= X1E_VCPU_FLAG_TID3;
            irq_gen = __atomic_load_n(&v->pending_irq, __ATOMIC_ACQUIRE);
            fiq_gen = __atomic_load_n(&v->pending_fiq, __ATOMIC_ACQUIRE);
            if (irq_gen) flags |= X1E_VCPU_FLAG_VIRQ;
            if (fiq_gen) flags |= X1E_VCPU_FLAG_VFIQ;
            /* Check virtual timer firing before entering guest when unmasked. */
            if (!v->vtimer_mask && x1e_vtimer_fired(vc)) {
                v->vtimer_mask = true;
                v->dbg_vtimer_act++;
                flags |= X1E_VCPU_FLAG_VTIMER_MASK;
                vc->ctrl_flags = flags;
                v->exit.reason = HV_EXIT_REASON_VTIMER_ACTIVATED;
                hv_zero(&v->exit.exception, sizeof(v->exit.exception));
                return HV_SUCCESS;
            }
            if (v->vtimer_mask) {
                flags |= X1E_VCPU_FLAG_VTIMER_MASK;
            }
        }
        vc->ctrl_flags = flags;
        uint64_t pre_pstate = vc->pstate;
        uint64_t pre_elr = vc->elr;
        uint64_t pre_spsr = vc->spsr;
        uint64_t pre_ctl = vc->cntv_ctl, pre_cval = vc->cntv_cval;

        __atomic_store_n(&v->running, 1u, __ATOMIC_RELEASE);
        uint64_t t0 = hv_now_ticks();
        uint32_t id_or_reason = v->id;
        int rc = hv_ioctl(g_vm_fd, X1E_VM_IOC_VCPU_RUN, &id_or_reason);
        uint64_t t1 = hv_now_ticks();
        __atomic_store_n(&v->running, 0u, __ATOMIC_RELEASE);
        if (t1 >= t0) {
            __atomic_fetch_add(&v->exec_time_ticks, t1 - t0, __ATOMIC_RELAXED);
        }
        if (rc != 0) return errno_to_hv(hv_err_code(rc));
        x1e_vtimer_unmask_rearmed(vc, pre_ctl, pre_cval, (flags & X1E_VCPU_FLAG_VTIMER_MASK) != 0);
        /* Auto-clear pending virtual IRQ/FIQ once delivered (Apple Hypervisor.framework semantics)
         * using CAS against generation count so concurrent injections are never lost. */
        if (irq_gen && (!(pre_pstate & (1ULL << 7)) || vc->elr != pre_elr || vc->spsr != pre_spsr)) {
            uint32_t exp = irq_gen;
            (void)__atomic_compare_exchange_n(&v->pending_irq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            irq_gen = 0;
        }
        if (fiq_gen && (!(pre_pstate & (1ULL << 6)) || vc->elr != pre_elr || vc->spsr != pre_spsr)) {
            uint32_t exp = fiq_gen;
            (void)__atomic_compare_exchange_n(&v->pending_fiq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            fiq_gen = 0;
        }
        if (gic_on) {
            x1e_hv_gic_vcpu_sync(v->id, vc);
        }

        if (id_or_reason == X1E_VM_EXIT_CANCELED) {
            uint32_t ext = __atomic_exchange_n(&v->external_cancel, 0u, __ATOMIC_ACQ_REL);
            uint32_t ik  = __atomic_exchange_n(&v->internal_kick, 0u, __ATOMIC_ACQ_REL);
            if (!ext && ik) {
                /* Woken internally to inject newly pending IRQ/FIQ or GIC interrupt: re-enter immediately. */
                continue;
            }
            if (irq_gen) { uint32_t exp = irq_gen; (void)__atomic_compare_exchange_n(&v->pending_irq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); }
            if (fiq_gen) { uint32_t exp = fiq_gen; (void)__atomic_compare_exchange_n(&v->pending_fiq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); }
            v->exit.reason = HV_EXIT_REASON_CANCELED;
            hv_zero(&v->exit.exception, sizeof(v->exit.exception));
            return HV_SUCCESS;
        }
        /* Reason 1: physical IRQ took CPU back to XNU; loop and re-check timer/cancel/GIC */
        if (id_or_reason == 1U) {
#ifndef X1E_FREESTANDING
            if (g_hv_debug > 0) {
                uint64_t now_t = hv_read_cntvct();
                if ((now_t - v->dbg_last_tick) >= 24000000ULL) {
                    v->dbg_last_tick = now_t;
                    hv_dump_frozen(v, vc);
                    hv_dbg("vcpu%u r=1 pc=0x%llx lr=0x%llx x0=0x%llx sctlr=0x%llx pstate=0x%llx "
                           "pirq=%u vm=%u cntv=%llx/%llx now=%llx exits=%llu abs=%llu vta=%llu "
                           "tcr=0x%llx esr1=0x%llx elr1=0x%llx far1=0x%llx vbar=0x%llx last ec18 0x%llx pc=0x%llx",
                           v->id, (unsigned long long)vc->pc, (unsigned long long)vc->x[30],
                           (unsigned long long)vc->x[0], (unsigned long long)vc->sctlr,
                           (unsigned long long)vc->pstate,
                           v->pending_irq, (unsigned)v->vtimer_mask,
                           (unsigned long long)vc->cntv_ctl, (unsigned long long)vc->cntv_cval,
                           (unsigned long long)now_t,
                           (unsigned long long)v->dbg_exits,
                           (unsigned long long)v->dbg_sysreg_abs,
                           (unsigned long long)v->dbg_vtimer_act,
                           (unsigned long long)vc->tcr, (unsigned long long)vc->esr, (unsigned long long)vc->elr,
                           (unsigned long long)vc->far, (unsigned long long)vc->vbar,
                           (unsigned long long)v->dbg_last_sysreg, (unsigned long long)v->dbg_last_sysreg_pc);
                }
            }
#endif
            if (!gic_on && !v->vtimer_mask && x1e_vtimer_fired(vc)) {
                v->vtimer_mask = true;
                v->dbg_vtimer_act++;
                if (irq_gen) { uint32_t exp = irq_gen; (void)__atomic_compare_exchange_n(&v->pending_irq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); }
                if (fiq_gen) { uint32_t exp = fiq_gen; (void)__atomic_compare_exchange_n(&v->pending_fiq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); }
                v->exit.reason = HV_EXIT_REASON_VTIMER_ACTIVATED;
                hv_zero(&v->exit.exception, sizeof(v->exit.exception));
                return HV_SUCCESS;
            }
            continue;
        }
        /* Reason 2: HVC; reason 3: Stage-2 fault; reason 4: trapped sysreg/WFI; reason 5: SError */
        uint64_t esr = vc->exit_esr;
        uint64_t ec = (esr >> 26) & 0x3fULL;
#ifndef X1E_FREESTANDING
        if (g_hv_debug > 0) hv_dbg_note(v, vc, id_or_reason, ec, esr);
#endif
        if (id_or_reason == 2U && ec == 0x16ULL) {
            if (irq_gen) { uint32_t exp = irq_gen; (void)__atomic_compare_exchange_n(&v->pending_irq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); }
            if (fiq_gen) { uint32_t exp = fiq_gen; (void)__atomic_compare_exchange_n(&v->pending_fiq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); }
            v->exit.reason = HV_EXIT_REASON_EXCEPTION;
            v->exit.exception.syndrome = esr;
            v->exit.exception.virtual_address = vc->exit_far;
            v->exit.exception.physical_address = 0;
            return HV_SUCCESS;
        }
        /* Internal GIC MMIO emulation when hv_gic_create() was called */
        if (id_or_reason == 3U && gic_on &&
            x1e_hv_gic_handle_mmio(v->id, vc, vc->exit_ipa, esr)) {
            vc->pc += 4;
            continue;
        }
        /* Internal GICv3 SGI & TID3 ID registers on trapped sysreg (EC=0x18) when GIC is enabled */
        if (gic_on && ec == 0x18ULL) {
            unsigned op0 = (unsigned)((esr >> 20) & 3ULL);
            unsigned op2 = (unsigned)((esr >> 17) & 7ULL);
            unsigned op1 = (unsigned)((esr >> 14) & 7ULL);
            unsigned crn = (unsigned)((esr >> 10) & 15ULL);
            unsigned rt  = (unsigned)((esr >> 5)  & 31ULL);
            unsigned crm = (unsigned)((esr >> 1)  & 15ULL);
            unsigned is_read = (unsigned)(esr & 1ULL);
            /* ICC_SGI1R_EL1: op0=3, op1=0, crn=12, crm=11, op2=5 */
            if (!is_read && op0 == 3 && op1 == 0 && crn == 12 && crm == 11 && op2 == 5) {
                uint64_t val = (rt == 31) ? 0ULL : vc->x[rt];
                (void)x1e_hv_gic_handle_sgi((uint32_t)(vc->mpidr & 0xffu), val);
                vc->pc += 4;
                continue;
            }
        }
#ifndef X1E_FREESTANDING
        if (gic_on && ec == 0x01ULL) {
            vc->pc += 4;
            if (!(esr & 1ULL)) x1e_wfi_park(v);   /* WFE just goes round again */
            continue;
        }
#endif
        /* A stage-2 permission fault whose guest translation changed before EL2 could look it
         * up carries no address: run the instruction again. */
        if (id_or_reason == 3U && vc->exit_ipa == ~0ULL) {
            continue;
        }
        /* ID registers trapped by TID3: op0=3 op1=0 CRn=0, reads only */
        if (ec == 0x18ULL && (esr & 1ULL) &&
            ((esr >> 20) & 3ULL) == 3 && ((esr >> 14) & 7ULL) == 0 &&
            ((esr >> 10) & 15ULL) == 0 && ((esr >> 1) & 15ULL) < 8) {
            unsigned rt = (unsigned)((esr >> 5) & 31ULL);
            uint64_t val = 0;
            (void)hv_vcpu_get_sys_reg(vcpu, (hv_sys_reg_t)(0xc000U |
                (((unsigned)(esr >> 1) & 15U) << 3) | ((unsigned)(esr >> 17) & 7U)), &val);
            if (gic_on && ((esr >> 1) & 15ULL) == 4 && ((esr >> 17) & 7ULL) == 0) val |= 1ULL << 24;
            if (rt != 31) vc->x[rt] = val;
            vc->pc += 4;
            v->dbg_sysreg_abs++;
            continue;
        }
        /* Emulate EL2-trapped debug / PMU / SPE / trace / AMU sysregs transparently */
        if (ec == 0x18ULL && x1e_hv_handle_trapped_sysreg(v, esr)) {
            v->dbg_sysreg_abs++;
            continue;
        }
        v->dbg_exits++;
#ifndef X1E_FREESTANDING
        if (g_hv_debug > 0) {
            uint64_t now_t = hv_read_cntvct();
            if (v->dbg_exits <= 25 || (now_t - v->dbg_last_tick) >= 19200000ULL) {
                v->dbg_last_tick = now_t;
                hv_dbg("vcpu%u exit#%llu r=%u ec=0x%llx esr=0x%llx pc=0x%llx x0=0x%llx ipa=0x%llx "
                       "pirq=%u vm=%u cntv=%llx/%llx now=%llx abs=%llu vta=%llu",
                       v->id, (unsigned long long)v->dbg_exits, id_or_reason,
                       (unsigned long long)ec, (unsigned long long)esr,
                       (unsigned long long)vc->pc, (unsigned long long)vc->x[0],
                       (unsigned long long)vc->exit_ipa,
                       v->pending_irq, (unsigned)v->vtimer_mask,
                       (unsigned long long)vc->cntv_ctl, (unsigned long long)vc->cntv_cval,
                       (unsigned long long)now_t,
                       (unsigned long long)v->dbg_sysreg_abs,
                       (unsigned long long)v->dbg_vtimer_act);
            }
        }
#endif
        if (irq_gen) { uint32_t exp = irq_gen; (void)__atomic_compare_exchange_n(&v->pending_irq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); }
        if (fiq_gen) { uint32_t exp = fiq_gen; (void)__atomic_compare_exchange_n(&v->pending_fiq, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED); }
        v->exit.reason = HV_EXIT_REASON_EXCEPTION;
        v->exit.exception.syndrome = esr;
        v->exit.exception.virtual_address = vc->exit_far;
        v->exit.exception.physical_address = vc->exit_ipa;
        return HV_SUCCESS;
    }
}

/* ---- Registers ---- */
hv_return_t hv_vcpu_get_reg(hv_vcpu_t vcpu, hv_reg_t reg, uint64_t *value) {
    if (!value || vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    struct x1e_uapi_vcpu *vc = g_vcpus[vcpu].state;
    if (reg <= HV_REG_X30) { *value = vc->x[reg]; return HV_SUCCESS; }
    if (reg == HV_REG_PC)   { *value = vc->pc; return HV_SUCCESS; }
    if (reg == HV_REG_FPCR) { *value = vc->fpcr; return HV_SUCCESS; }
    if (reg == HV_REG_FPSR) { *value = vc->fpsr; return HV_SUCCESS; }
    if (reg == HV_REG_CPSR) { *value = vc->pstate; return HV_SUCCESS; }
    return HV_BAD_ARGUMENT;
}

hv_return_t hv_vcpu_set_reg(hv_vcpu_t vcpu, hv_reg_t reg, uint64_t value) {
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    struct x1e_uapi_vcpu *vc = g_vcpus[vcpu].state;
    if (reg <= HV_REG_X30) { vc->x[reg] = value; return HV_SUCCESS; }
    if (reg == HV_REG_PC)   { vc->pc = value; return HV_SUCCESS; }
    if (reg == HV_REG_FPCR) { vc->fpcr = value; return HV_SUCCESS; }
    if (reg == HV_REG_FPSR) { vc->fpsr = value; return HV_SUCCESS; }
    if (reg == HV_REG_CPSR) { vc->pstate = value; return HV_SUCCESS; }
    return HV_BAD_ARGUMENT;
}

hv_return_t hv_vcpu_get_simd_fp_reg(hv_vcpu_t vcpu, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t *value) {
    if (!value || vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active || reg > HV_SIMD_FP_REG_Q31)
        return HV_BAD_ARGUMENT;
    hv_copy(value->bytes, &g_vcpus[vcpu].state->q[reg * 2], 16);
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_set_simd_fp_reg(hv_vcpu_t vcpu, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t value) {
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active || reg > HV_SIMD_FP_REG_Q31)
        return HV_BAD_ARGUMENT;
    hv_copy(&g_vcpus[vcpu].state->q[reg * 2], value.bytes, 16);
    return HV_SUCCESS;
}

static uint64_t *sys_reg_ptr(struct x1e_hv_vcpu *v, hv_sys_reg_t reg) {
    struct x1e_uapi_vcpu *vc = v->state;
    switch (reg) {
    case HV_SYS_REG_SP_EL0:         return &vc->sp_el0;
    case HV_SYS_REG_SP_EL1:         return &vc->sp_el1;
    case HV_SYS_REG_ELR_EL1:        return &vc->elr;
    case HV_SYS_REG_SPSR_EL1:       return &vc->spsr;
    case HV_SYS_REG_SCTLR_EL1:      return &vc->sctlr;
    case HV_SYS_REG_ACTLR_EL1:      return &v->actlr_el1;
    case HV_SYS_REG_CPACR_EL1:      return &vc->cpacr;
    case HV_SYS_REG_TTBR0_EL1:      return &vc->ttbr0;
    case HV_SYS_REG_TTBR1_EL1:      return &vc->ttbr1;
    case HV_SYS_REG_TCR_EL1:        return &vc->tcr;
    case HV_SYS_REG_MAIR_EL1:       return &vc->mair;
    case HV_SYS_REG_AMAIR_EL1:      return &vc->amair;
    case HV_SYS_REG_VBAR_EL1:       return &vc->vbar;
    case HV_SYS_REG_ESR_EL1:        return &vc->esr;
    case HV_SYS_REG_FAR_EL1:        return &vc->far;
    case HV_SYS_REG_AFSR0_EL1:      return &vc->afsr0;
    case HV_SYS_REG_AFSR1_EL1:      return &vc->afsr1;
    case HV_SYS_REG_CONTEXTIDR_EL1: return &vc->contextidr;
    case HV_SYS_REG_PAR_EL1:        return &vc->par;
    case HV_SYS_REG_TPIDR_EL0:      return &vc->tpidr_el0;
    case HV_SYS_REG_TPIDRRO_EL0:    return &vc->tpidrro;
    case HV_SYS_REG_TPIDR_EL1:      return &vc->tpidr_el1;
    case HV_SYS_REG_CNTKCTL_EL1:    return &vc->cntkctl;
    case HV_SYS_REG_CSSELR_EL1:     return &vc->csselr;
    case HV_SYS_REG_MPIDR_EL1:      return &vc->mpidr;
    case HV_SYS_REG_CNTV_CTL_EL0:   return &vc->cntv_ctl;
    case HV_SYS_REG_CNTV_CVAL_EL0:  return &vc->cntv_cval;
    /* Hardware PAuth keys saved/restored directly by EL2 Monitor.S StateSave/StateLoad */
    case HV_SYS_REG_APIAKEYLO_EL1:  return &vc->keys[0];
    case HV_SYS_REG_APIAKEYHI_EL1:  return &vc->keys[1];
    case HV_SYS_REG_APIBKEYLO_EL1:  return &vc->keys[2];
    case HV_SYS_REG_APIBKEYHI_EL1:  return &vc->keys[3];
    case HV_SYS_REG_APDAKEYLO_EL1:  return &vc->keys[4];
    case HV_SYS_REG_APDAKEYHI_EL1:  return &vc->keys[5];
    case HV_SYS_REG_APDBKEYLO_EL1:  return &vc->keys[6];
    case HV_SYS_REG_APDBKEYHI_EL1:  return &vc->keys[7];
    case HV_SYS_REG_APGAKEYLO_EL1:  return &vc->keys[8];
    case HV_SYS_REG_APGAKEYHI_EL1:  return &vc->keys[9];
    /* Debug & shadow registers */
    case HV_SYS_REG_MDSCR_EL1:      return &v->mdscr_el1;
    case HV_SYS_REG_MDCCINT_EL1:    return &v->mdccint_el1;
    case HV_SYS_REG_CNTP_CTL_EL0:   return &v->cntp_ctl_el0;
    case HV_SYS_REG_CNTP_CVAL_EL0:  return &v->cntp_cval_el0;
    case HV_SYS_REG_SCXTNUM_EL0:    return &v->scxtnum_el0;
    case HV_SYS_REG_SCXTNUM_EL1:    return &v->scxtnum_el1;
    default: break;
    }
    /* DBGBVRn/DBGBCRn/DBGWVRn/DBGWCRn (n=0..15): 0x8004 + (n<<3) + {0,1,2,3} */
    if ((reg & 0xff00U) == 0x8000U) {
        uint32_t low = reg & 0x7U;
        uint32_t idx = (reg >> 3) & 0xFU;
        if (low == 4) return &v->dbgbvr[idx];
        if (low == 5) return &v->dbgbcr[idx];
        if (low == 6) return &v->dbgwvr[idx];
        if (low == 7) return &v->dbgwcr[idx];
    }
    return NULL;
}

hv_return_t hv_vcpu_get_sys_reg(hv_vcpu_t vcpu, hv_sys_reg_t reg, uint64_t *value) {
    if (!value || vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    struct x1e_hv_vcpu *v = &g_vcpus[vcpu];
    uint64_t *p = sys_reg_ptr(v, reg);
    if (p) {
#ifndef X1E_FREESTANDING
        if (reg == HV_SYS_REG_CNTV_CVAL_EL0) {
            if (x1e_profile_qemu()) {
                *value = x1e_qemu_cval_get(v, *p);
                return HV_SUCCESS;
            }
            *value = x1e_guest_cval_to_host(*p);
            return HV_SUCCESS;
        }
#endif
        *value = *p;
        return HV_SUCCESS;
    }
    if ((uint32_t)reg >= 0xc008U && (uint32_t)reg < 0xc040U && ((v->id_set >> (reg & 63U)) & 1ULL)) {
        *value = v->id_val[reg & 63U];
        return HV_SUCCESS;
    }
    switch (reg) {
    case HV_SYS_REG_MIDR_EL1:         *value = g_vm_info.midr ? g_vm_info.midr : 0x511f0011ULL; return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64PFR0_EL1:  *value = x1e_synth_feature_reg(HV_FEATURE_REG_ID_AA64PFR0_EL1); return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64PFR1_EL1:  *value = x1e_synth_feature_reg(HV_FEATURE_REG_ID_AA64PFR1_EL1); return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64PFR2_EL1:  *value = 0ULL; return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64DFR0_EL1:  *value = x1e_synth_feature_reg(HV_FEATURE_REG_ID_AA64DFR0_EL1); return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64DFR1_EL1:  *value = 0ULL; return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64ISAR0_EL1: *value = x1e_synth_feature_reg(HV_FEATURE_REG_ID_AA64ISAR0_EL1); return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64ISAR1_EL1: *value = x1e_synth_feature_reg(HV_FEATURE_REG_ID_AA64ISAR1_EL1); return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64ISAR2_EL1: *value = 0ULL; return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64MMFR0_EL1: *value = x1e_synth_feature_reg(HV_FEATURE_REG_ID_AA64MMFR0_EL1); return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64MMFR1_EL1: *value = x1e_synth_feature_reg(HV_FEATURE_REG_ID_AA64MMFR1_EL1); return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64MMFR2_EL1: *value = x1e_synth_feature_reg(HV_FEATURE_REG_ID_AA64MMFR2_EL1); return HV_SUCCESS;
    case HV_SYS_REG_ID_AA64MMFR3_EL1:
    case HV_SYS_REG_ID_AA64MMFR4_EL1:
    case HV_SYS_REG_ID_AA64ZFR0_EL1:
    case HV_SYS_REG_ID_AA64SMFR0_EL1: *value = 0ULL; return HV_SUCCESS;
    case HV_SYS_REG_CNTP_TVAL_EL0: {
        uint64_t now = hv_read_cntvct();
        *value = (uint64_t)(int64_t)(int32_t)(v->cntp_cval_el0 - now);
        return HV_SUCCESS;
    }
    default:
        hv_dbg("hv_vcpu_get_sys_reg UNSUPPORTED reg=0x%x", (unsigned)reg);
        return HV_BAD_ARGUMENT;
    }
}

hv_return_t hv_vcpu_set_sys_reg(hv_vcpu_t vcpu, hv_sys_reg_t reg, uint64_t value) {
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    struct x1e_hv_vcpu *v = &g_vcpus[vcpu];
    uint64_t *p = sys_reg_ptr(v, reg);
    if (!p) {
        if (reg == HV_SYS_REG_CNTP_TVAL_EL0) {
            v->cntp_cval_el0 = hv_read_cntvct() + (uint64_t)(int64_t)(int32_t)value;
            return HV_SUCCESS;
        }
        /* Allow harmless writes to MIDR/ID registers used during VMM setup if any */
        if (reg == HV_SYS_REG_MIDR_EL1) return HV_SUCCESS;
        /* ID registers are writable per vCPU, as in Hypervisor.framework; guests see the
         * value through the TID3 trap. QEMU adds the GIC field to ID_AA64PFR0_EL1 this way. */
        if ((uint32_t)reg >= 0xc008U && (uint32_t)reg < 0xc040U) {
            v->id_val[reg & 63U] = value;
            v->id_set |= 1ULL << (reg & 63U);
            return HV_SUCCESS;
        }
        hv_dbg("hv_vcpu_set_sys_reg UNSUPPORTED reg=0x%x val=0x%llx",
               (unsigned)reg, (unsigned long long)value);
        return HV_BAD_ARGUMENT;
    }
#ifndef X1E_FREESTANDING
    if (reg == HV_SYS_REG_CNTV_CVAL_EL0 && x1e_profile_qemu()) {
        value = x1e_qemu_cval_set(v, value);
    } else if (reg == HV_SYS_REG_CNTV_CVAL_EL0 && value != 0) {
        value = x1e_host_cval_to_guest(value);
    }
#endif
    *p = value;
    if (reg == HV_SYS_REG_MPIDR_EL1) v->mpidr = value;
    if (reg == HV_SYS_REG_SCTLR_EL1) v->hv_ctx[2] = value;
    if (reg == HV_SYS_REG_ACTLR_EL1) v->hv_ctx[1] = value;
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_get_vtimer_mask(hv_vcpu_t vcpu, bool *vtimer_is_masked) {
    if (!vtimer_is_masked || vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    *vtimer_is_masked = g_vcpus[vcpu].vtimer_mask;
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_set_vtimer_mask(hv_vcpu_t vcpu, bool vtimer_is_masked) {
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    g_vcpus[vcpu].vtimer_mask = vtimer_is_masked;
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_get_vtimer_offset(hv_vcpu_t vcpu, uint64_t *vtimer_offset) {
    if (!vtimer_offset || vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    *vtimer_offset = g_vcpus[vcpu].vtimer_offset;
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_set_vtimer_offset(hv_vcpu_t vcpu, uint64_t vtimer_offset) {
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    g_vcpus[vcpu].vtimer_offset = vtimer_offset;
    if (vtimer_offset != 0) hv_dbg("hv_vcpu_set_vtimer_offset(%llu, 0x%llx)",
                                   (unsigned long long)vcpu, (unsigned long long)vtimer_offset);
    return HV_SUCCESS;
}

/* The monitor always traps the debug registers and never the debug exceptions, so these only
 * remember what the VMM asked for. */
hv_return_t hv_vcpu_get_trap_debug_exceptions(hv_vcpu_t vcpu, bool *value) {
    if (!value || vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    *value = g_vcpus[vcpu].trap_debug_exceptions;
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_set_trap_debug_exceptions(hv_vcpu_t vcpu, bool value) {
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    g_vcpus[vcpu].trap_debug_exceptions = value;
    if (value) hv_dbg("vcpu%u: debug exceptions are not trapped by this monitor", (unsigned)vcpu);
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_get_trap_debug_reg_accesses(hv_vcpu_t vcpu, bool *value) {
    if (!value || vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    *value = g_vcpus[vcpu].trap_debug_reg_accesses;
    return HV_SUCCESS;
}

hv_return_t hv_vcpu_set_trap_debug_reg_accesses(hv_vcpu_t vcpu, bool value) {
    if (vcpu >= HV_MAX_VCPUS || !g_vcpus[vcpu].active) return HV_BAD_ARGUMENT;
    g_vcpus[vcpu].trap_debug_reg_accesses = value;
    return HV_SUCCESS;
}
