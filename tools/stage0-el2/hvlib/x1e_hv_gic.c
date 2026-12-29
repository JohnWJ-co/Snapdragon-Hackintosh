/* Clean-room minimal GICv3 emulation layer for libx1ehv (reusing the design validated in vmm.c).
 * Exposes public Hypervisor.framework hv_gic_* APIs and handles GICD/GICR MMIO + ICH_LR injection.
 */
#ifdef X1E_FREESTANDING
#define X1E_NO_MEM_DEFS 1
#include "../userspace/e4_common.h"
#include <stdbool.h>
#ifndef NULL
#define NULL ((void *)0)
#endif
#endif
#include "Hypervisor/Hypervisor.h"
#include "../userspace/x1e_vm_uapi.h"

#define HV_GIC_MAX_VCPUS  16U
#define HV_GIC_DIST_SIZE  0x10000ULL
#define HV_GIC_REDIST_SZ  0x20000ULL
#define HV_GIC_REDIST_REG (HV_GIC_MAX_VCPUS * HV_GIC_REDIST_SZ)
#define HV_GIC_NUM_IRQS   1024U
#define HV_GIC_SPI_BASE   32U
#define HV_GIC_SPI_COUNT  988U      /* 32..1019, as Hypervisor.framework reports */
#define HV_GIC_MSI_SIZE   0x10000ULL
#define HV_GIC_NWORDS     (HV_GIC_NUM_IRQS / 32U)

extern void x1e_hv_kick_aff0(uint32_t aff0);
extern struct x1e_uapi_vcpu *x1e_hv_vcpu_state(uint32_t vcpu_id);

struct x1e_gic_cfg_data {
    hv_ipa_t gicd_base;
    hv_ipa_t gicr_base;
    hv_ipa_t msi_base;
    uint32_t msi_intid_base;
    uint32_t msi_intid_count;
};

#ifdef X1E_HV_FRAMEWORK
extern void *x1e_hv_objc_gic_cfg_create(void);
extern struct x1e_gic_cfg_data *x1e_hv_objc_gic_cfg_data(void *obj);
#else
struct hv_gic_config_s {
    struct x1e_gic_cfg_data data;
};
static struct hv_gic_config_s g_gic_cfg_obj;
#endif

static struct x1e_gic_cfg_data g_gic_cfg;
static bool g_gic_enabled = false;
static uint32_t g_gicd_ctlr = 0;
static uint32_t g_gicd_igroup[HV_GIC_NUM_IRQS / 32];
static uint32_t g_gicd_igrpmod[HV_GIC_NUM_IRQS / 32];
static uint32_t g_gicd_isenabler[HV_GIC_NUM_IRQS / 32];
static uint32_t g_gicd_ispendr[HV_GIC_NUM_IRQS / 32];
static uint32_t g_gicd_icfgr[HV_GIC_NUM_IRQS / 16];
static uint8_t  g_gicd_prio[HV_GIC_NUM_IRQS];
static uint64_t g_gicd_irouter[HV_GIC_NUM_IRQS];

static uint32_t g_gicr_igroup0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_igrpmod0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_isenabler0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_ispendr0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_isactiver0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_icfgr[HV_GIC_MAX_VCPUS][2];
static uint8_t  g_gicr_prio[HV_GIC_MAX_VCPUS][32];
static uint32_t g_gic_lock = 0;

/* MSI support needs both the region and the interrupt range. */
static bool gic_msi_on(void) {
    return g_gic_cfg.msi_base != 0 && g_gic_cfg.msi_intid_count != 0;
}
static bool gic_is_msi(uint32_t intid) {
    return gic_msi_on() && intid >= g_gic_cfg.msi_intid_base &&
           intid - g_gic_cfg.msi_intid_base < g_gic_cfg.msi_intid_count;
}
/* Edge interrupts are latched: delivered once, whatever the line does afterwards. */
static bool gic_is_edge(uint32_t intid) {
    return gic_is_msi(intid) || ((g_gicd_icfgr[intid / 16] >> ((intid % 16) * 2 + 1)) & 1u) != 0;
}

static struct x1e_gic_cfg_data *gic_cfg_data(hv_gic_config_t cfg) {
    if (!cfg) return NULL;
#ifdef X1E_HV_FRAMEWORK
    return x1e_hv_objc_gic_cfg_data((void *)cfg);
#else
    return &cfg->data;
#endif
}

static inline uint64_t gic_read_cntvct(void) {
    uint64_t v;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static void gic_lock(void) {
    while (__atomic_exchange_n(&g_gic_lock, 1u, __ATOMIC_ACQ_REL) != 0u)
        __asm__ volatile("yield");
}
static void gic_unlock(void) {
    __atomic_store_n(&g_gic_lock, 0u, __ATOMIC_RELEASE);
}

static inline uint64_t make_lr(uint32_t intid, uint8_t prio) {
    return (1ULL << 62) | (1ULL << 60) | ((uint64_t)prio << 48) | (uint64_t)intid;
}

static int vgic_evict_pending_spi(struct x1e_uapi_vcpu *vc, uint32_t nlr) {
    for (uint32_t i = 0; i < nlr; i++) {
        uint64_t lr = vc->ich_lr[i];
        if ((lr >> 62) == 1ULL && (uint32_t)(lr & 0xFFFFFFFFU) >= 32U) {
            /* A level interrupt is still pending in the distributor, an edge one is not. */
            uint32_t id = (uint32_t)(lr & 0xFFFFFFFFU);
            if (id < HV_GIC_NUM_IRQS && gic_is_edge(id)) g_gicd_ispendr[id / 32] |= 1u << (id % 32);
            vc->ich_lr[i] = 0;
            return (int)i;
        }
    }
    return -1;
}

static int vgic_queue_lr(struct x1e_uapi_vcpu *vc, uint32_t nlr,
                         uint32_t intid, uint8_t prio, int allow_pa, int evict_spi) {
    for (uint32_t i = 0; i < nlr; i++) {
        uint64_t lr = vc->ich_lr[i];
        uint64_t st = lr >> 62;
        if (st != 0 && (uint32_t)(lr & 0xFFFFFFFFU) == intid) {
            if (allow_pa) {
                if (st == 2ULL) {
                    vc->ich_lr[i] = lr | (1ULL << 62);
                    return 1;
                }
                if (st == 1ULL || st == 3ULL) {
                    return 1;
                }
            }
            return 0;
        }
    }
    for (uint32_t i = 0; i < nlr; i++) {
        if ((vc->ich_lr[i] >> 62) == 0) {
            vc->ich_lr[i] = make_lr(intid, prio);
            return 1;
        }
    }
    if (evict_spi) {
        int slot = vgic_evict_pending_spi(vc, nlr);
        if (slot >= 0) {
            vc->ich_lr[slot] = make_lr(intid, prio);
            return 1;
        }
    }
    return 0;
}

bool x1e_hv_gic_is_enabled(void) {
    return __atomic_load_n(&g_gic_enabled, __ATOMIC_ACQUIRE);
}

void x1e_hv_gic_reset_internal(void) {
    gic_lock();
    g_gic_enabled = false;
    g_gicd_ctlr = 0;
    for (uint32_t i = 0; i < HV_GIC_NUM_IRQS / 32; i++) {
        g_gicd_igroup[i] = 0;
        g_gicd_igrpmod[i] = 0;
        g_gicd_isenabler[i] = 0;
        g_gicd_ispendr[i] = 0;
    }
    for (uint32_t i = 0; i < HV_GIC_NUM_IRQS / 16; i++) g_gicd_icfgr[i] = 0;
    for (uint32_t i = 0; i < HV_GIC_NUM_IRQS; i++) {
        g_gicd_prio[i] = 0;
        g_gicd_irouter[i] = 0;
    }
    for (uint32_t i = 0; i < HV_GIC_MAX_VCPUS; i++) {
        g_gicr_igroup0[i] = 0;
        g_gicr_igrpmod0[i] = 0;
        g_gicr_isenabler0[i] = 0;
        g_gicr_ispendr0[i] = 0;
        g_gicr_isactiver0[i] = 0;
        g_gicr_icfgr[i][0] = 0;
        g_gicr_icfgr[i][1] = 0;
        for (uint32_t k = 0; k < 32; k++) g_gicr_prio[i][k] = 0;
    }
    gic_unlock();
}

/* ---- Parameters ---- */
hv_return_t hv_gic_get_distributor_size(size_t *distributor_size) {
    if (!distributor_size) return HV_BAD_ARGUMENT;
    *distributor_size = (size_t)HV_GIC_DIST_SIZE;
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_distributor_base_alignment(size_t *distributor_base_alignment) {
    if (!distributor_base_alignment) return HV_BAD_ARGUMENT;
    *distributor_base_alignment = 0x10000;
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_redistributor_region_size(size_t *redistributor_region_size) {
    if (!redistributor_region_size) return HV_BAD_ARGUMENT;
    *redistributor_region_size = (size_t)HV_GIC_REDIST_REG;
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_redistributor_size(size_t *redistributor_size) {
    if (!redistributor_size) return HV_BAD_ARGUMENT;
    *redistributor_size = (size_t)HV_GIC_REDIST_SZ;
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_redistributor_base_alignment(size_t *redistributor_base_alignment) {
    if (!redistributor_base_alignment) return HV_BAD_ARGUMENT;
    *redistributor_base_alignment = 0x10000;
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_spi_interrupt_range(uint32_t *spi_intid_base, uint32_t *spi_intid_count) {
    if (!spi_intid_base || !spi_intid_count) return HV_BAD_ARGUMENT;
    *spi_intid_base = HV_GIC_SPI_BASE;
    *spi_intid_count = HV_GIC_SPI_COUNT;
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_msi_region_size(size_t *msi_region_size) {
    if (!msi_region_size) return HV_BAD_ARGUMENT;
    *msi_region_size = (size_t)HV_GIC_MSI_SIZE;
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_msi_region_base_alignment(size_t *msi_region_base_alignment) {
    if (!msi_region_base_alignment) return HV_BAD_ARGUMENT;
    *msi_region_base_alignment = (size_t)HV_GIC_MSI_SIZE;
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_intid(hv_gic_intid_t interrupt, uint32_t *intid) {
    if (!intid) return HV_BAD_ARGUMENT;
    *intid = (uint32_t)interrupt;
    return HV_SUCCESS;
}

/* ---- Config & lifecycle ---- */
hv_gic_config_t hv_gic_config_create(void) {
#ifdef X1E_HV_FRAMEWORK
    return (hv_gic_config_t)x1e_hv_objc_gic_cfg_create();
#else
    g_gic_cfg_obj.data = (struct x1e_gic_cfg_data){ 0, 0, 0, 0, 0 };
    return &g_gic_cfg_obj;
#endif
}

hv_return_t hv_gic_config_set_distributor_base(hv_gic_config_t config, hv_ipa_t distributor_base_address) {
    struct x1e_gic_cfg_data *d = gic_cfg_data(config);
    if (!d || (distributor_base_address & 0xFFFFULL) != 0) return HV_BAD_ARGUMENT;
    d->gicd_base = distributor_base_address;
    return HV_SUCCESS;
}

hv_return_t hv_gic_config_set_redistributor_base(hv_gic_config_t config, hv_ipa_t redistributor_base_address) {
    struct x1e_gic_cfg_data *d = gic_cfg_data(config);
    if (!d || (redistributor_base_address & 0xFFFFULL) != 0) return HV_BAD_ARGUMENT;
    d->gicr_base = redistributor_base_address;
    return HV_SUCCESS;
}

hv_return_t hv_gic_config_set_msi_region_base(hv_gic_config_t config, hv_ipa_t msi_region_base_address) {
    struct x1e_gic_cfg_data *d = gic_cfg_data(config);
    if (!d || (msi_region_base_address & (HV_GIC_MSI_SIZE - 1)) != 0) return HV_BAD_ARGUMENT;
    d->msi_base = msi_region_base_address;
    return HV_SUCCESS;
}

hv_return_t hv_gic_config_set_msi_interrupt_range(hv_gic_config_t config, uint32_t msi_intid_base, uint32_t msi_intid_count) {
    struct x1e_gic_cfg_data *d = gic_cfg_data(config);
    if (!d || msi_intid_count == 0 || msi_intid_base < HV_GIC_SPI_BASE ||
        msi_intid_count > HV_GIC_SPI_COUNT ||
        msi_intid_base - HV_GIC_SPI_BASE > HV_GIC_SPI_COUNT - msi_intid_count) return HV_BAD_ARGUMENT;
    d->msi_intid_base = msi_intid_base;
    d->msi_intid_count = msi_intid_count;
    return HV_SUCCESS;
}

hv_return_t hv_gic_create(hv_gic_config_t gic_config) {
    struct x1e_gic_cfg_data *d = gic_cfg_data(gic_config);
    if (!d || d->gicd_base == 0 || d->gicr_base == 0)
        return HV_BAD_ARGUMENT;
    struct x1e_gic_cfg_data copy = *d;
    x1e_hv_gic_reset_internal();
    gic_lock();
    g_gic_cfg = copy;
    __atomic_store_n(&g_gic_enabled, true, __ATOMIC_RELEASE);
    gic_unlock();
    return HV_SUCCESS;
}

hv_return_t hv_gic_reset(void) {
    bool was_enabled = x1e_hv_gic_is_enabled();
    struct x1e_gic_cfg_data saved = g_gic_cfg;
    x1e_hv_gic_reset_internal();
    if (was_enabled) {
        gic_lock();
        g_gic_cfg = saved;
        __atomic_store_n(&g_gic_enabled, true, __ATOMIC_RELEASE);
        gic_unlock();
    }
    return HV_SUCCESS;
}

/* Latch or lower one SPI; returns the vCPU to kick or -1. Called with the lock held. */
static int gic_spi_line(uint32_t intid, bool level) {
    uint32_t w = intid / 32, b = 1u << (intid % 32);
    if (!level) {
        if (!gic_is_edge(intid)) g_gicd_ispendr[w] &= ~b;
        return -1;
    }
    g_gicd_ispendr[w] |= b;
    if ((g_gicd_ctlr & 2u) && (g_gicd_isenabler[w] & b)) return (int)(g_gicd_irouter[intid] & 0xffu);
    return -1;
}

hv_return_t hv_gic_set_spi(uint32_t intid, bool level) {
    if (!x1e_hv_gic_is_enabled()) return HV_NO_DEVICE;
    if (intid < HV_GIC_SPI_BASE || intid >= HV_GIC_SPI_BASE + HV_GIC_SPI_COUNT || gic_is_msi(intid))
        return HV_BAD_ARGUMENT;
    gic_lock();
    int target = gic_spi_line(intid, level);
    gic_unlock();
    if (target >= 0) x1e_hv_kick_aff0((uint32_t)target);
    return HV_SUCCESS;
}

hv_return_t hv_gic_send_msi(hv_ipa_t address, uint32_t intid) {
    if (!x1e_hv_gic_is_enabled()) return HV_NO_DEVICE;
    if (!gic_is_msi(intid) || address != g_gic_cfg.msi_base + HV_GIC_REG_GICM_SET_SPI_NSR)
        return HV_BAD_ARGUMENT;
    gic_lock();
    int target = gic_spi_line(intid, true);
    gic_unlock();
    if (target >= 0) x1e_hv_kick_aff0((uint32_t)target);
    return HV_SUCCESS;
}

/* GICv2m style frame, same layout as Hypervisor.framework shows to a guest. */
static uint64_t gic_msi_typer(void) {
    return (1ULL << 31) | ((uint64_t)g_gic_cfg.msi_intid_base << 16) | g_gic_cfg.msi_intid_count;
}

hv_return_t hv_gic_get_msi_reg(hv_gic_msi_reg_t reg, uint64_t *value) {
    if (!value || !x1e_hv_gic_is_enabled() || !gic_msi_on()) return HV_BAD_ARGUMENT;
    if (reg != HV_GIC_REG_GICM_TYPER) return HV_BAD_ARGUMENT;
    *value = gic_msi_typer();
    return HV_SUCCESS;
}

hv_return_t hv_gic_set_msi_reg(hv_gic_msi_reg_t reg, uint64_t value) {
    if (reg != HV_GIC_REG_GICM_SET_SPI_NSR) return HV_BAD_ARGUMENT;
    return hv_gic_send_msi(g_gic_cfg.msi_base + HV_GIC_REG_GICM_SET_SPI_NSR, (uint32_t)value);
}

/* vCPUs that have to look at the distributor again after a write to word w. */
static uint32_t gicd_targets(uint32_t w, uint32_t bits) {
    uint32_t mask = 0;
    if (w == 0 || !(g_gicd_ctlr & 2u)) return 0;
    bits &= g_gicd_isenabler[w] & g_gicd_ispendr[w];
    while (bits) {
        uint32_t id = w * 32u + (uint32_t)__builtin_ctz(bits);
        uint32_t t = (uint32_t)(g_gicd_irouter[id] & 0xffu);
        if (t < HV_GIC_MAX_VCPUS) mask |= 1u << t;
        bits &= bits - 1;
    }
    return mask;
}

/* Distributor registers, for guest MMIO and for the API. Called with the lock held. */
static bool gicd_read(uint64_t off, unsigned size, uint64_t *out) {
    uint64_t v = 0;
    uint32_t w = (uint32_t)((off & 0x7fu) / 4u);
    if (off == 0x0000) v = 0x50u | (g_gicd_ctlr & 3u);              /* DS, ARE */
    else if (off == 0x0004) v = (15u << 19) | (HV_GIC_NWORDS - 1u); /* 16 bit INTIDs */
    else if (off == 0x0008) v = 0x0102043Bu;
    else if (off == 0xFFE8) v = 0x30u;
    else if (off >= 0x0080 && off < 0x0100) v = g_gicd_igroup[w];
    else if (off >= 0x0100 && off < 0x0200) v = g_gicd_isenabler[w];
    else if (off >= 0x0200 && off < 0x0300) v = g_gicd_ispendr[w];
    else if (off >= 0x0400 && off < 0x0400 + HV_GIC_NUM_IRQS) {
        for (unsigned k = 0; k < size && off - 0x0400 + k < HV_GIC_NUM_IRQS; k++)
            v |= (uint64_t)g_gicd_prio[off - 0x0400 + k] << (k * 8);
    } else if (off >= 0x0C00 && off < 0x0D00) v = g_gicd_icfgr[(off - 0x0C00) / 4];
    else if (off >= 0x0D00 && off < 0x0D80) v = g_gicd_igrpmod[(off - 0x0D00) / 4];
    else if (off >= 0x6000 && off < 0x6000 + HV_GIC_NUM_IRQS * 8u) {
        v = g_gicd_irouter[(off - 0x6000) / 8];
        if (off & 4) v >>= 32;
    } else { *out = 0; return false; }
    *out = v;
    return true;
}

static bool gicd_write(uint64_t off, unsigned size, uint64_t val, uint32_t *kick_mask) {
    uint32_t w = (uint32_t)((off & 0x7fu) / 4u);
    if (off == 0x0000) g_gicd_ctlr = (uint32_t)(val & 3u);
    else if (off >= 0x0080 && off < 0x0100) g_gicd_igroup[w] = (uint32_t)val;
    else if (off >= 0x0100 && off < 0x0180) {
        g_gicd_isenabler[w] |= (uint32_t)val;
        *kick_mask |= gicd_targets(w, (uint32_t)val);
    } else if (off >= 0x0180 && off < 0x0200) g_gicd_isenabler[w] &= ~(uint32_t)val;
    else if (off >= 0x0200 && off < 0x0280) {
        g_gicd_ispendr[w] |= (uint32_t)val;
        *kick_mask |= gicd_targets(w, (uint32_t)val);
    } else if (off >= 0x0280 && off < 0x0300) g_gicd_ispendr[w] &= ~(uint32_t)val;
    else if (off >= 0x0400 && off < 0x0400 + HV_GIC_NUM_IRQS) {
        for (unsigned k = 0; k < size && off - 0x0400 + k < HV_GIC_NUM_IRQS; k++)
            g_gicd_prio[off - 0x0400 + k] = (uint8_t)(val >> (k * 8));
    } else if (off >= 0x0C00 && off < 0x0D00) g_gicd_icfgr[(off - 0x0C00) / 4] = (uint32_t)val;
    else if (off >= 0x0D00 && off < 0x0D80) g_gicd_igrpmod[(off - 0x0D00) / 4] = (uint32_t)val;
    else if (off >= 0x6000 && off < 0x6000 + HV_GIC_NUM_IRQS * 8u) {
        uint32_t id = (uint32_t)((off - 0x6000) / 8);
        if (size == 8) g_gicd_irouter[id] = val;
        else if (off & 4) g_gicd_irouter[id] = (g_gicd_irouter[id] & 0xFFFFFFFFULL) | (val << 32);
        else g_gicd_irouter[id] = (g_gicd_irouter[id] & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL);
        *kick_mask |= gicd_targets(id / 32u, 1u << (id % 32u));
    } else return false;
    return true;
}

static void gic_kick_mask(uint32_t mask) {
    for (uint32_t i = 0; i < HV_GIC_MAX_VCPUS; i++) {
        if (mask & (1u << i)) x1e_hv_kick_aff0(i);
    }
}

hv_return_t hv_gic_get_distributor_reg(hv_gic_distributor_reg_t reg, uint64_t *value) {
    if (!value || !x1e_hv_gic_is_enabled()) return HV_BAD_ARGUMENT;
    gic_lock();
    bool ok = gicd_read(reg, reg >= 0x6000 && reg < 0x8000 ? 8 : 4, value);
    gic_unlock();
    return ok ? HV_SUCCESS : HV_BAD_ARGUMENT;
}

hv_return_t hv_gic_set_distributor_reg(hv_gic_distributor_reg_t reg, uint64_t value) {
    if (!x1e_hv_gic_is_enabled()) return HV_BAD_ARGUMENT;
    uint32_t kick = 0;
    gic_lock();
    bool ok = gicd_write(reg, reg >= 0x6000 && reg < 0x8000 ? 8 : 4, value, &kick);
    gic_unlock();
    gic_kick_mask(kick);
    return ok ? HV_SUCCESS : HV_BAD_ARGUMENT;
}

hv_return_t hv_gic_get_redistributor_base(hv_vcpu_t vcpu, hv_ipa_t *redistributor_base_address) {
    struct x1e_uapi_vcpu *vc = x1e_hv_vcpu_state((uint32_t)vcpu);
    if (!vc || !redistributor_base_address || !x1e_hv_gic_is_enabled()) return HV_BAD_ARGUMENT;
    *redistributor_base_address = g_gic_cfg.gicr_base + (vc->mpidr & 0xffu) * HV_GIC_REDIST_SZ;
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_redistributor_reg(hv_vcpu_t vcpu, hv_gic_redistributor_reg_t reg, uint64_t *value) {
    if (!value || !x1e_hv_gic_is_enabled() || vcpu >= HV_GIC_MAX_VCPUS) return HV_BAD_ARGUMENT;
    uint32_t cpu = (uint32_t)vcpu;
    gic_lock();
    hv_return_t rc = HV_SUCCESS;
    switch (reg) {
    case HV_GIC_REDISTRIBUTOR_REG_GICR_TYPER:
        *value = ((uint64_t)cpu << 32) | ((uint64_t)cpu << 8) | (cpu == HV_GIC_MAX_VCPUS - 1 ? 0x10ULL : 0ULL);
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_PIDR2:
        *value = 0x30u;
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_IGROUPR0:
        *value = g_gicr_igroup0[cpu];
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ISENABLER0:
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ICENABLER0:
        *value = g_gicr_isenabler0[cpu];
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ISPENDR0:
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ICPENDR0:
        *value = __atomic_load_n(&g_gicr_ispendr0[cpu], __ATOMIC_ACQUIRE);
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ISACTIVER0:
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ICACTIVER0:
        *value = __atomic_load_n(&g_gicr_isactiver0[cpu], __ATOMIC_ACQUIRE);
        break;
    default:
        rc = HV_BAD_ARGUMENT;
        break;
    }
    gic_unlock();
    return rc;
}

hv_return_t hv_gic_set_redistributor_reg(hv_vcpu_t vcpu, hv_gic_redistributor_reg_t reg, uint64_t value) {
    if (!x1e_hv_gic_is_enabled() || vcpu >= HV_GIC_MAX_VCPUS) return HV_BAD_ARGUMENT;
    uint32_t cpu = (uint32_t)vcpu;
    bool kick = false;
    gic_lock();
    hv_return_t rc = HV_SUCCESS;
    switch (reg) {
    case HV_GIC_REDISTRIBUTOR_REG_GICR_IGROUPR0:
        g_gicr_igroup0[cpu] = (uint32_t)value;
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ISENABLER0:
        g_gicr_isenabler0[cpu] |= (uint32_t)value;
        kick = true;
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ICENABLER0:
        g_gicr_isenabler0[cpu] &= ~(uint32_t)value;
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ISPENDR0:
        __atomic_fetch_or(&g_gicr_ispendr0[cpu], (uint32_t)value, __ATOMIC_RELEASE);
        kick = true;
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ICPENDR0:
        __atomic_fetch_and(&g_gicr_ispendr0[cpu], ~(uint32_t)value, __ATOMIC_RELEASE);
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ISACTIVER0:
        __atomic_fetch_or(&g_gicr_isactiver0[cpu], (uint32_t)value, __ATOMIC_RELEASE);
        break;
    case HV_GIC_REDISTRIBUTOR_REG_GICR_ICACTIVER0:
        __atomic_fetch_and(&g_gicr_isactiver0[cpu], ~(uint32_t)value, __ATOMIC_RELEASE);
        break;
    default:
        rc = HV_BAD_ARGUMENT;
        break;
    }
    gic_unlock();
    if (kick) x1e_hv_kick_aff0(cpu);
    return rc;
}

/* ---- CPU interface: the guest's ICC_* view lives in ICH_VMCR / ICH_AP* of the saved vCPU ---- */
#define VMCR_PMR(v)  (((v) >> 24) & 0xffULL)

hv_return_t hv_gic_get_icc_reg(hv_vcpu_t vcpu, hv_gic_icc_reg_t reg, uint64_t *value) {
    struct x1e_uapi_vcpu *vc = x1e_hv_vcpu_state((uint32_t)vcpu);
    if (!vc || !value || !x1e_hv_gic_is_enabled()) return HV_BAD_ARGUMENT;
    uint64_t m = vc->ich_vmcr, t = vc->ich_vtr;
    switch (reg) {
    case HV_GIC_ICC_REG_PMR_EL1:     *value = VMCR_PMR(m); return HV_SUCCESS;
    case HV_GIC_ICC_REG_BPR0_EL1:    *value = (m >> 21) & 7ULL; return HV_SUCCESS;
    case HV_GIC_ICC_REG_BPR1_EL1:    *value = (m >> 18) & 7ULL; return HV_SUCCESS;
    case HV_GIC_ICC_REG_AP0R0_EL1:   *value = vc->ich_ap0r0; return HV_SUCCESS;
    case HV_GIC_ICC_REG_AP1R0_EL1:   *value = vc->ich_ap1r0; return HV_SUCCESS;
    case HV_GIC_ICC_REG_IGRPEN0_EL1: *value = m & 1ULL; return HV_SUCCESS;
    case HV_GIC_ICC_REG_IGRPEN1_EL1: *value = (m >> 1) & 1ULL; return HV_SUCCESS;
    case HV_GIC_ICC_REG_SRE_EL1:     *value = 7ULL; return HV_SUCCESS;
    case HV_GIC_ICC_REG_CTLR_EL1:
        /* CBPR, EOImode from VMCR; PRIbits, IDbits, SEIS, A3V from VTR */
        *value = ((m >> 4) & 1ULL) | (((m >> 9) & 1ULL) << 1) | (((t >> 29) & 7ULL) << 8) |
                 (((t >> 23) & 7ULL) << 11) | (((t >> 22) & 1ULL) << 14) | (((t >> 21) & 1ULL) << 15);
        return HV_SUCCESS;
    case HV_GIC_ICC_REG_RPR_EL1: {
        uint32_t ap = (uint32_t)(vc->ich_ap0r0 | vc->ich_ap1r0);
        *value = ap ? (uint64_t)__builtin_ctz(ap) << 3 : 0xffULL;
        return HV_SUCCESS;
    }
    case HV_GIC_ICC_REG_SRE_EL2:     return HV_UNSUPPORTED;
    default:                         return HV_BAD_ARGUMENT;
    }
}

hv_return_t hv_gic_set_icc_reg(hv_vcpu_t vcpu, hv_gic_icc_reg_t reg, uint64_t value) {
    struct x1e_uapi_vcpu *vc = x1e_hv_vcpu_state((uint32_t)vcpu);
    if (!vc || !x1e_hv_gic_is_enabled()) return HV_BAD_ARGUMENT;
    uint64_t *m = &vc->ich_vmcr;
    switch (reg) {
    case HV_GIC_ICC_REG_PMR_EL1:     *m = (*m & ~(0xffULL << 24)) | ((value & 0xffULL) << 24); return HV_SUCCESS;
    case HV_GIC_ICC_REG_BPR0_EL1:    *m = (*m & ~(7ULL << 21)) | ((value & 7ULL) << 21); return HV_SUCCESS;
    case HV_GIC_ICC_REG_BPR1_EL1:    *m = (*m & ~(7ULL << 18)) | ((value & 7ULL) << 18); return HV_SUCCESS;
    case HV_GIC_ICC_REG_AP0R0_EL1:   vc->ich_ap0r0 = value; return HV_SUCCESS;
    case HV_GIC_ICC_REG_AP1R0_EL1:   vc->ich_ap1r0 = value; return HV_SUCCESS;
    case HV_GIC_ICC_REG_IGRPEN0_EL1: *m = (*m & ~1ULL) | (value & 1ULL); return HV_SUCCESS;
    case HV_GIC_ICC_REG_IGRPEN1_EL1: *m = (*m & ~2ULL) | ((value & 1ULL) << 1); return HV_SUCCESS;
    case HV_GIC_ICC_REG_CTLR_EL1:
        *m = (*m & ~((1ULL << 4) | (1ULL << 9))) | ((value & 1ULL) << 4) | (((value >> 1) & 1ULL) << 9);
        return HV_SUCCESS;
    case HV_GIC_ICC_REG_SRE_EL1:     return HV_SUCCESS;
    case HV_GIC_ICC_REG_RPR_EL1:     return HV_DENIED;
    case HV_GIC_ICC_REG_SRE_EL2:     return HV_UNSUPPORTED;
    default:                         return HV_BAD_ARGUMENT;
    }
}

/* ICH_* and ICV_* exist for guests that run at EL2 themselves, which the monitor does not offer. */
hv_return_t hv_gic_get_ich_reg(hv_vcpu_t vcpu, hv_gic_ich_reg_t reg, uint64_t *value) {
    (void)vcpu; (void)reg; (void)value; return HV_UNSUPPORTED;
}
hv_return_t hv_gic_set_ich_reg(hv_vcpu_t vcpu, hv_gic_ich_reg_t reg, uint64_t value) {
    (void)vcpu; (void)reg; (void)value; return HV_UNSUPPORTED;
}
hv_return_t hv_gic_get_icv_reg(hv_vcpu_t vcpu, hv_gic_icv_reg_t reg, uint64_t *value) {
    (void)vcpu; (void)reg; (void)value; return HV_UNSUPPORTED;
}
hv_return_t hv_gic_set_icv_reg(hv_vcpu_t vcpu, hv_gic_icv_reg_t reg, uint64_t value) {
    (void)vcpu; (void)reg; (void)value; return HV_UNSUPPORTED;
}

/* ---- Saved state. Interrupts that already sit in list registers are part of it. ---- */
#define X1E_GIC_STATE_MAGIC 0x3230434947453158ULL   /* "X1EGIC02" */
struct x1e_gic_state {
    uint64_t magic, size;
    uint64_t irouter[HV_GIC_NUM_IRQS];
    uint64_t lr[HV_GIC_MAX_VCPUS][8];
    uint32_t ctlr, reserved;
    uint32_t igroup[HV_GIC_NWORDS], igrpmod[HV_GIC_NWORDS], isenabler[HV_GIC_NWORDS], ispendr[HV_GIC_NWORDS];
    uint32_t icfgr[HV_GIC_NUM_IRQS / 16];
    uint32_t r_igroup0[HV_GIC_MAX_VCPUS], r_igrpmod0[HV_GIC_MAX_VCPUS], r_isenabler0[HV_GIC_MAX_VCPUS];
    uint32_t r_ispendr0[HV_GIC_MAX_VCPUS], r_isactiver0[HV_GIC_MAX_VCPUS], r_icfgr[HV_GIC_MAX_VCPUS][2];
    uint8_t prio[HV_GIC_NUM_IRQS], r_prio[HV_GIC_MAX_VCPUS][32];
};

size_t x1e_hv_gic_state_size(void) { return sizeof(struct x1e_gic_state); }

static void gic_copy(void *dst, const void *src, size_t n) {
    for (size_t i = 0; i < n; i++) ((uint8_t *)dst)[i] = ((const uint8_t *)src)[i];
}

static void gic_state_move(struct x1e_gic_state *st, bool save) {
#define MOVE(field, live) do { if (save) gic_copy(&st->field, &live, sizeof(live)); \
                               else gic_copy(&live, &st->field, sizeof(live)); \
                               _Static_assert(sizeof(st->field) == sizeof(live), #field); } while (0)
    MOVE(irouter, g_gicd_irouter); MOVE(ctlr, g_gicd_ctlr);
    MOVE(igroup, g_gicd_igroup); MOVE(igrpmod, g_gicd_igrpmod);
    MOVE(isenabler, g_gicd_isenabler); MOVE(ispendr, g_gicd_ispendr);
    MOVE(icfgr, g_gicd_icfgr); MOVE(prio, g_gicd_prio);
    MOVE(r_igroup0, g_gicr_igroup0); MOVE(r_igrpmod0, g_gicr_igrpmod0);
    MOVE(r_isenabler0, g_gicr_isenabler0); MOVE(r_ispendr0, g_gicr_ispendr0);
    MOVE(r_isactiver0, g_gicr_isactiver0); MOVE(r_icfgr, g_gicr_icfgr); MOVE(r_prio, g_gicr_prio);
#undef MOVE
    for (uint32_t i = 0; i < HV_GIC_MAX_VCPUS; i++) {
        struct x1e_uapi_vcpu *vc = x1e_hv_vcpu_state(i);
        uint32_t cpu = vc ? (uint32_t)(vc->mpidr & 0xffu) : HV_GIC_MAX_VCPUS;
        if (cpu >= HV_GIC_MAX_VCPUS) continue;
        for (uint32_t k = 0; k < 8; k++) {
            if (save) st->lr[cpu][k] = vc->ich_lr[k];
            else vc->ich_lr[k] = st->lr[cpu][k];
        }
    }
}

bool x1e_hv_gic_state_save(void *buf) {
    struct x1e_gic_state *st = (struct x1e_gic_state *)buf;
    if (!x1e_hv_gic_is_enabled()) return false;
    for (size_t i = 0; i < sizeof(*st); i++) ((uint8_t *)buf)[i] = 0;
    st->magic = X1E_GIC_STATE_MAGIC;
    st->size = sizeof(*st);
    gic_lock();
    gic_state_move(st, true);
    gic_unlock();
    return true;
}

hv_return_t hv_gic_set_state(const void *gic_state_data, size_t gic_state_size) {
    const struct x1e_gic_state *st = (const struct x1e_gic_state *)gic_state_data;
    uint64_t head[2];
    if (!x1e_hv_gic_is_enabled()) return HV_NO_DEVICE;
    if (!st || gic_state_size < sizeof(*st)) return HV_BAD_ARGUMENT;
    gic_copy(head, gic_state_data, sizeof(head));
    if (head[0] != X1E_GIC_STATE_MAGIC || head[1] != sizeof(*st)) return HV_BAD_ARGUMENT;
    gic_lock();
    gic_state_move((struct x1e_gic_state *)(uintptr_t)st, false);
    gic_unlock();
    return HV_SUCCESS;
}

/* ---- ICH_LR injection, SGI & MMIO dispatch ---- */
/* Does this vCPU have an interrupt that would end a WFI? The virtual timer is the caller's. */
bool x1e_hv_gic_has_pending(uint32_t vcpu_id, const struct x1e_uapi_vcpu *vc) {
    uint32_t cpu = (uint32_t)(vc->mpidr & 0xffu);
    uint64_t pmr = VMCR_PMR(vc->ich_vmcr);
    bool hit = false;
    if (cpu >= HV_GIC_MAX_VCPUS) cpu = vcpu_id;
    if (cpu >= HV_GIC_MAX_VCPUS) return true;
    if (!(vc->ich_vmcr & 2ULL)) return false;
    for (uint32_t i = 0; i < 8; i++) {
        uint64_t lr = vc->ich_lr[i];
        if (((lr >> 62) & 1ULL) && ((lr >> 48) & 0xffULL) < pmr) return true;
    }
    gic_lock();
    uint32_t m = __atomic_load_n(&g_gicr_ispendr0[cpu], __ATOMIC_ACQUIRE) & g_gicr_isenabler0[cpu];
    for (; m && !hit; m &= m - 1) hit = g_gicr_prio[cpu][__builtin_ctz(m)] < pmr;
    if (g_gicd_ctlr & 2u) {
        for (uint32_t w = 1; w < HV_GIC_NWORDS && !hit; w++) {
            for (m = g_gicd_isenabler[w] & g_gicd_ispendr[w]; m && !hit; m &= m - 1) {
                uint32_t id = w * 32u + (uint32_t)__builtin_ctz(m);
                hit = (g_gicd_irouter[id] & 0xffu) == cpu && g_gicd_prio[id] < pmr;
            }
        }
    }
    gic_unlock();
    return hit;
}

bool x1e_hv_gic_vtimer_wakes(uint32_t vcpu_id, const struct x1e_uapi_vcpu *vc) {
    uint32_t cpu = (uint32_t)(vc->mpidr & 0xffu);
    if (cpu >= HV_GIC_MAX_VCPUS) cpu = vcpu_id;
    return cpu < HV_GIC_MAX_VCPUS && (vc->cntv_ctl & 3ULL) == 1ULL && (vc->ich_vmcr & 2ULL) &&
           (g_gicr_isenabler0[cpu] & (1u << 27)) && g_gicr_prio[cpu][27] < VMCR_PMR(vc->ich_vmcr);
}

bool x1e_hv_gic_handle_sgi(uint32_t src_vcpu_id, uint64_t val) {
    uint32_t intid = (uint32_t)((val >> 24) & 15u);
    uint32_t tlist = (uint32_t)(val & 0xFFFFu);
    uint32_t irm   = (uint32_t)((val >> 40) & 1u);
    if (!irm && ((val & 0x00FF00FF00FF0000ULL) != 0)) return true;

    uint32_t kick_mask = 0;
    gic_lock();
    for (uint32_t i = 0; i < HV_GIC_MAX_VCPUS; i++) {
        bool match = irm ? (i != src_vcpu_id) : ((tlist & (1u << i)) != 0);
        if (match) {
            __atomic_fetch_or(&g_gicr_ispendr0[i], (1u << intid), __ATOMIC_RELEASE);
            kick_mask |= (1u << i);
        }
    }
    gic_unlock();
    for (uint32_t i = 0; i < HV_GIC_MAX_VCPUS; i++) {
        if (kick_mask & (1u << i)) x1e_hv_kick_aff0(i);
    }
    return true;
}

void x1e_hv_gic_vcpu_prepare(uint32_t vcpu_id, struct x1e_uapi_vcpu *vc) {
    uint32_t cpu = (uint32_t)(vc->mpidr & 0xffu);
    if (cpu >= HV_GIC_MAX_VCPUS) cpu = vcpu_id;
    if (cpu >= HV_GIC_MAX_VCPUS) return;

    vc->ich_hcr |= 1ULL;
    uint32_t n_lr = (uint32_t)((vc->ich_vtr & 0x1fu) + 1u);
    if (n_lr > 8u) n_lr = 8u;

    for (uint32_t i = 0; i < n_lr; i++) {
        if ((vc->ich_lr[i] >> 62) == 0) vc->ich_lr[i] = 0;
    }

    int vtimer_fired = ((vc->cntv_ctl & 3ULL) == 1ULL) &&
                       (((vc->cntv_ctl & 4ULL) != 0ULL) || gic_read_cntvct() >= vc->cntv_cval);

    gic_lock();
    uint32_t en0 = g_gicr_isenabler0[cpu];
    if (vtimer_fired && (en0 & (1u << 27))) {
        (void)vgic_queue_lr(vc, n_lr, 27, g_gicr_prio[cpu][27], 0, 1);
    }
    uint32_t pend0 = __atomic_load_n(&g_gicr_ispendr0[cpu], __ATOMIC_ACQUIRE);
    uint32_t deliver0 = pend0 & en0;
    if (deliver0) {
        for (uint32_t id = 0; id < 32; id++) {
            if (deliver0 & (1u << id)) {
                int is_sgi = (id < 16u);
                if (vgic_queue_lr(vc, n_lr, id, g_gicr_prio[cpu][id], is_sgi, is_sgi)) {
                    __atomic_fetch_and(&g_gicr_ispendr0[cpu], ~(1u << id), __ATOMIC_RELEASE);
                }
            }
        }
    }
    if (g_gicd_ctlr & 2u) {
        for (uint32_t w = 1; w < HV_GIC_NWORDS; w++) {
            for (uint32_t m = g_gicd_isenabler[w] & g_gicd_ispendr[w]; m; m &= m - 1) {
                uint32_t id = w * 32u + (uint32_t)__builtin_ctz(m);
                if ((uint32_t)(g_gicd_irouter[id] & 0xffu) != cpu) continue;
                bool edge = gic_is_edge(id);
                if (vgic_queue_lr(vc, n_lr, id, g_gicd_prio[id], edge, 0) && edge)
                    g_gicd_ispendr[w] &= ~(1u << (id % 32u));
            }
        }
    }
    gic_unlock();
}

void x1e_hv_gic_vcpu_sync(uint32_t vcpu_id, struct x1e_uapi_vcpu *vc) {
    uint32_t cpu = (uint32_t)(vc->mpidr & 0xffu);
    if (cpu >= HV_GIC_MAX_VCPUS) cpu = vcpu_id;
    uint32_t n_lr = (uint32_t)((vc->ich_vtr & 0x1fu) + 1u);
    if (n_lr > 8u) n_lr = 8u;
    uint32_t active0 = 0;
    for (uint32_t i = 0; i < n_lr; i++) {
        uint64_t lr = vc->ich_lr[i];
        uint64_t st = lr >> 62;
        if (st == 0) {
            vc->ich_lr[i] = 0;
        } else if (st == 2ULL || st == 3ULL) {
            uint32_t id = (uint32_t)(lr & 0xFFFFFFFFU);
            if (id < 32u) active0 |= (1u << id);
        }
    }
    if (cpu < HV_GIC_MAX_VCPUS) {
        __atomic_store_n(&g_gicr_isactiver0[cpu], active0, __ATOMIC_RELEASE);
    }
}

bool x1e_hv_gic_handle_mmio(uint32_t vcpu_id, struct x1e_uapi_vcpu *vc, uint64_t ipa, uint64_t esr) {
    if (((esr >> 26) & 0x3fULL) != 0x24ULL || !((esr >> 24) & 1ULL)) return false;
    bool is_write = ((esr >> 6) & 1ULL) != 0;
    uint32_t srt = (uint32_t)((esr >> 16) & 0x1fULL);
    unsigned sas = (unsigned)((esr >> 22) & 3ULL);
    unsigned size = 1u << sas;
    uint64_t wval = (srt == 31) ? 0ULL : vc->x[srt];
    uint64_t rval = 0ULL;
    uint64_t rmask = size == 8 ? ~0ULL : (1ULL << (size * 8)) - 1ULL;

    if (ipa >= g_gic_cfg.gicd_base && ipa < g_gic_cfg.gicd_base + HV_GIC_DIST_SIZE) {
        uint64_t off = ipa - g_gic_cfg.gicd_base;
        uint32_t kick = 0;
        gic_lock();
        if (is_write) (void)gicd_write(off, size, wval, &kick);
        else (void)gicd_read(off, size, &rval);
        gic_unlock();
        /* This vCPU looks again before it re-enters the guest anyway. */
        gic_kick_mask(kick & ~(1u << (vc->mpidr & 0x1fu)));
        if (!is_write && srt != 31) vc->x[srt] = rval & rmask;
        return true;
    }

    if (gic_msi_on() && ipa >= g_gic_cfg.msi_base && ipa < g_gic_cfg.msi_base + HV_GIC_MSI_SIZE) {
        uint64_t off = ipa - g_gic_cfg.msi_base;
        if (is_write) {
            if (off == HV_GIC_REG_GICM_SET_SPI_NSR)
                (void)hv_gic_send_msi(ipa, (uint32_t)wval);
        } else {
            if (off == HV_GIC_REG_GICM_TYPER) rval = gic_msi_typer();
            else if (off == 0xFE8) rval = 0x20u;
            if (srt != 31) vc->x[srt] = rval & rmask;
        }
        return true;
    }

    if (ipa >= g_gic_cfg.gicr_base && ipa < g_gic_cfg.gicr_base + HV_GIC_REDIST_REG) {
        uint64_t rel = ipa - g_gic_cfg.gicr_base;
        uint32_t target = (uint32_t)(rel / HV_GIC_REDIST_SZ);
        uint64_t roff = rel % HV_GIC_REDIST_SZ;
        if (target >= HV_GIC_MAX_VCPUS) {
            if (!is_write && srt != 31) vc->x[srt] = 0;
            return true;
        }
        bool wake = false;
        gic_lock();
        if (roff < 0x10000) {
            if (!is_write) {
                if (roff == 0x0000) rval = 0;
                else if (roff == 0x0004) rval = 0x0102043Bu;
                else if (roff == 0x0008 || roff == 0x000C) {
                    uint64_t typer = ((uint64_t)target << 32) | ((uint64_t)target << 8) |
                                     (target == HV_GIC_MAX_VCPUS - 1 ? 0x10ULL : 0ULL);
                    rval = (roff == 0x000C) ? (typer >> 32) : typer;
                } else if (roff == 0x0014) rval = 0;
                else if (roff == 0xFFE8) rval = 0x30u;
            }
        } else {
            uint64_t soff = roff - 0x10000;
            if (is_write) {
                if (soff == 0x0080) g_gicr_igroup0[target] = (uint32_t)wval;
                else if (soff == 0x0100) { g_gicr_isenabler0[target] |= (uint32_t)wval; wake = true; }
                else if (soff == 0x0180) g_gicr_isenabler0[target] &= ~(uint32_t)wval;
                else if (soff == 0x0200) {
                    __atomic_fetch_or(&g_gicr_ispendr0[target], (uint32_t)wval, __ATOMIC_RELEASE);
                    wake = true;
                } else if (soff == 0x0280) {
                    __atomic_fetch_and(&g_gicr_ispendr0[target], ~(uint32_t)wval, __ATOMIC_RELEASE);
                } else if (soff >= 0x0400 && soff < 0x0420) {
                    size_t i = (size_t)(soff - 0x0400);
                    for (unsigned k = 0; k < size && i + k < 32; k++)
                        g_gicr_prio[target][i + k] = (uint8_t)((wval >> (k * 8)) & 0xffu);
                } else if (soff == 0x0C00) g_gicr_icfgr[target][0] = (uint32_t)wval;
                else if (soff == 0x0C04) g_gicr_icfgr[target][1] = (uint32_t)wval;
                else if (soff == 0x0D00) g_gicr_igrpmod0[target] = (uint32_t)wval;
            } else {
                if (soff == 0x0080) rval = g_gicr_igroup0[target];
                else if (soff == 0x0100 || soff == 0x0180) rval = g_gicr_isenabler0[target];
                else if (soff == 0x0200 || soff == 0x0280) rval = __atomic_load_n(&g_gicr_ispendr0[target], __ATOMIC_RELAXED);
                else if (soff >= 0x0400 && soff < 0x0420) {
                    size_t i = (size_t)(soff - 0x0400);
                    for (unsigned k = 0; k < size && i + k < 32; k++)
                        rval |= (uint64_t)g_gicr_prio[target][i + k] << (k * 8);
                } else if (soff == 0x0C00) rval = g_gicr_icfgr[target][0];
                else if (soff == 0x0C04) rval = g_gicr_icfgr[target][1];
                else if (soff == 0x0D00) rval = g_gicr_igrpmod0[target];
            }
        }
        gic_unlock();
        if (wake && target != (uint32_t)(vc->mpidr & 0xffu)) {
            (void)vcpu_id;
            x1e_hv_kick_aff0(target);
        }
        if (!is_write && srt != 31) vc->x[srt] = rval & rmask;
        return true;
    }
    return false;
}
