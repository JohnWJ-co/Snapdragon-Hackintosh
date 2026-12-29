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
#define HV_GIC_NUM_IRQS   256U

extern void x1e_hv_kick_aff0(uint32_t aff0);

struct x1e_gic_cfg_data {
    hv_ipa_t gicd_base;
    hv_ipa_t gicr_base;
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
static uint32_t g_gicd_spi_dirty = 0;

static uint32_t g_gicr_igroup0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_igrpmod0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_isenabler0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_ispendr0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_isactiver0[HV_GIC_MAX_VCPUS];
static uint32_t g_gicr_icfgr[HV_GIC_MAX_VCPUS][2];
static uint8_t  g_gicr_prio[HV_GIC_MAX_VCPUS][32];
static uint32_t g_gic_lock = 0;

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
    __asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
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
    g_gicd_spi_dirty = 0;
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
    *spi_intid_base = 32;
    *spi_intid_count = HV_GIC_NUM_IRQS - 32;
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
    g_gic_cfg_obj.data.gicd_base = 0;
    g_gic_cfg_obj.data.gicr_base = 0;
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

hv_return_t hv_gic_set_spi(uint32_t intid, bool level) {
    if (!x1e_hv_gic_is_enabled()) return HV_NO_DEVICE;
    if (intid < 32 || intid >= HV_GIC_NUM_IRQS) return HV_BAD_ARGUMENT;
    uint32_t target = 0;
    bool kick = false;
    gic_lock();
    if (level) {
        g_gicd_ispendr[intid / 32] |= (1u << (intid % 32));
        __atomic_store_n(&g_gicd_spi_dirty, 1u, __ATOMIC_RELEASE);
        if ((g_gicd_ctlr & 2u) && (g_gicd_isenabler[intid / 32] & (1u << (intid % 32)))) {
            target = (uint32_t)(g_gicd_irouter[intid] & 0xffu);
            kick = true;
        }
    } else {
        g_gicd_ispendr[intid / 32] &= ~(1u << (intid % 32));
    }
    gic_unlock();
    if (kick) x1e_hv_kick_aff0(target);
    return HV_SUCCESS;
}

hv_return_t hv_gic_get_distributor_reg(hv_gic_distributor_reg_t reg, uint64_t *value) {
    if (!value || !x1e_hv_gic_is_enabled()) return HV_BAD_ARGUMENT;
    uint32_t off = (uint32_t)reg;
    uint32_t nwords = HV_GIC_NUM_IRQS / 32u;
    gic_lock();
    hv_return_t rc = HV_SUCCESS;
    if (off == 0x0000) *value = 0x10u | (g_gicd_ctlr & 3u);
    else if (off == 0x0004) *value = nwords - 1u;
    else if (off >= 0x0080 && off < 0x0080 + nwords * 4) *value = g_gicd_igroup[(off - 0x0080) / 4];
    else if (off >= 0x0100 && off < 0x0100 + nwords * 4) *value = g_gicd_isenabler[(off - 0x0100) / 4];
    else if (off >= 0x0180 && off < 0x0180 + nwords * 4) *value = g_gicd_isenabler[(off - 0x0180) / 4];
    else if (off >= 0x0200 && off < 0x0200 + nwords * 4) *value = g_gicd_ispendr[(off - 0x0200) / 4];
    else if (off >= 0x0280 && off < 0x0280 + nwords * 4) *value = g_gicd_ispendr[(off - 0x0280) / 4];
    else rc = HV_BAD_ARGUMENT;
    gic_unlock();
    return rc;
}

hv_return_t hv_gic_set_distributor_reg(hv_gic_distributor_reg_t reg, uint64_t value) {
    if (!x1e_hv_gic_is_enabled()) return HV_BAD_ARGUMENT;
    uint32_t off = (uint32_t)reg;
    uint32_t nwords = HV_GIC_NUM_IRQS / 32u;
    uint32_t kick_mask = 0;
    gic_lock();
    hv_return_t rc = HV_SUCCESS;
    if (off == 0x0000) {
        g_gicd_ctlr = (uint32_t)(value & 3u) | 0x10u;
    } else if (off >= 0x0080 && off < 0x0080 + nwords * 4) {
        g_gicd_igroup[(off - 0x0080) / 4] = (uint32_t)value;
    } else if (off >= 0x0100 && off < 0x0100 + nwords * 4) {
        g_gicd_isenabler[(off - 0x0100) / 4] |= (uint32_t)value;
        __atomic_store_n(&g_gicd_spi_dirty, 1u, __ATOMIC_RELEASE);
    } else if (off >= 0x0180 && off < 0x0180 + nwords * 4) {
        g_gicd_isenabler[(off - 0x0180) / 4] &= ~(uint32_t)value;
    } else if (off >= 0x0200 && off < 0x0200 + nwords * 4) {
        uint32_t w = (off - 0x0200) / 4;
        uint32_t bits = (uint32_t)value;
        g_gicd_ispendr[w] |= bits;
        __atomic_store_n(&g_gicd_spi_dirty, 1u, __ATOMIC_RELEASE);
        for (uint32_t b = 0; b < 32; b++) {
            if (bits & (1u << b)) {
                uint32_t id = w * 32u + b;
                if (id >= 32u && id < HV_GIC_NUM_IRQS) {
                    uint32_t tgt = (uint32_t)(g_gicd_irouter[id] & 0xffu);
                    if (tgt < HV_GIC_MAX_VCPUS) kick_mask |= (1u << tgt);
                }
            }
        }
    } else if (off >= 0x0280 && off < 0x0280 + nwords * 4) {
        g_gicd_ispendr[(off - 0x0280) / 4] &= ~(uint32_t)value;
    } else {
        rc = HV_BAD_ARGUMENT;
    }
    gic_unlock();
    for (uint32_t i = 0; i < HV_GIC_MAX_VCPUS; i++) {
        if (kick_mask & (1u << i)) x1e_hv_kick_aff0(i);
    }
    return rc;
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

/* ---- ICH_LR injection, SGI & MMIO dispatch ---- */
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
        (void)vgic_queue_lr(vc, n_lr, 27, g_gicr_prio[cpu][27] ? g_gicr_prio[cpu][27] : 0x80u, 0, 1);
    }
    uint32_t pend0 = __atomic_load_n(&g_gicr_ispendr0[cpu], __ATOMIC_ACQUIRE);
    uint32_t deliver0 = pend0 & en0;
    if (deliver0) {
        for (uint32_t id = 0; id < 32; id++) {
            if (deliver0 & (1u << id)) {
                int is_sgi = (id < 16u);
                if (vgic_queue_lr(vc, n_lr, id,
                                  g_gicr_prio[cpu][id] ? g_gicr_prio[cpu][id] : 0x80u,
                                  is_sgi, is_sgi)) {
                    __atomic_fetch_and(&g_gicr_ispendr0[cpu], ~(1u << id), __ATOMIC_RELEASE);
                }
            }
        }
    }
    if (g_gicd_ctlr & 2u) {
        int any_spi = 0;
        for (uint32_t id = 32; id < HV_GIC_NUM_IRQS; id++) {
            uint32_t w = id / 32, b = 1u << (id % 32);
            if (!(g_gicd_isenabler[w] & b) || !(g_gicd_ispendr[w] & b)) continue;
            any_spi = 1;
            uint32_t target = (uint32_t)(g_gicd_irouter[id] & 0xffu);
            if (target != cpu) continue;
            (void)vgic_queue_lr(vc, n_lr, id, g_gicd_prio[id] ? g_gicd_prio[id] : 0xA0u, 0, 0);
        }
        if (!any_spi) __atomic_store_n(&g_gicd_spi_dirty, 0u, __ATOMIC_RELEASE);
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
    uint32_t nwords = HV_GIC_NUM_IRQS / 32u;

    if (ipa >= g_gic_cfg.gicd_base && ipa < g_gic_cfg.gicd_base + HV_GIC_DIST_SIZE) {
        uint64_t off = ipa - g_gic_cfg.gicd_base;
        gic_lock();
        if (is_write) {
            if (off == 0x0000) g_gicd_ctlr = (uint32_t)(wval & 3u) | 0x10u;
            else if (off >= 0x0080 && off < 0x0080 + nwords * 4) g_gicd_igroup[(off - 0x0080) / 4] = (uint32_t)wval;
            else if (off >= 0x0100 && off < 0x0100 + nwords * 4) {
                g_gicd_isenabler[(off - 0x0100) / 4] |= (uint32_t)wval;
                __atomic_store_n(&g_gicd_spi_dirty, 1u, __ATOMIC_RELEASE);
            } else if (off >= 0x0180 && off < 0x0180 + nwords * 4) {
                g_gicd_isenabler[(off - 0x0180) / 4] &= ~(uint32_t)wval;
            } else if (off >= 0x0200 && off < 0x0200 + nwords * 4) {
                g_gicd_ispendr[(off - 0x0200) / 4] |= (uint32_t)wval;
                __atomic_store_n(&g_gicd_spi_dirty, 1u, __ATOMIC_RELEASE);
            } else if (off >= 0x0280 && off < 0x0280 + nwords * 4) {
                g_gicd_ispendr[(off - 0x0280) / 4] &= ~(uint32_t)wval;
            } else if (off >= 0x0400 && off < 0x0400 + HV_GIC_NUM_IRQS) {
                size_t i = (size_t)(off - 0x0400);
                for (unsigned k = 0; k < size && i + k < HV_GIC_NUM_IRQS; k++)
                    g_gicd_prio[i + k] = (uint8_t)((wval >> (k * 8)) & 0xffu);
            } else if (off >= 0x0C00 && off < 0x0C00 + (HV_GIC_NUM_IRQS / 16u) * 4) {
                g_gicd_icfgr[(off - 0x0C00) / 4] = (uint32_t)wval;
            } else if (off >= 0x0D00 && off < 0x0D00 + nwords * 4) {
                g_gicd_igrpmod[(off - 0x0D00) / 4] = (uint32_t)wval;
            } else if (off >= 0x6000 && off < 0x6000 + HV_GIC_NUM_IRQS * 8) {
                uint32_t idx = (uint32_t)((off - 0x6000) / 8);
                if (size == 8) g_gicd_irouter[idx] = wval;
                else if (off & 4) g_gicd_irouter[idx] = (g_gicd_irouter[idx] & 0xFFFFFFFFULL) | (wval << 32);
                else g_gicd_irouter[idx] = (g_gicd_irouter[idx] & 0xFFFFFFFF00000000ULL) | (wval & 0xFFFFFFFFULL);
                __atomic_store_n(&g_gicd_spi_dirty, 1u, __ATOMIC_RELEASE);
            }
        } else {
            if (off == 0x0000) rval = 0x10u | (g_gicd_ctlr & 3u);
            else if (off == 0x0004) rval = nwords - 1u;
            else if (off == 0x0008) rval = 0x0102043Bu;
            else if (off == 0xFFE8) rval = 0x30u;
            else if (off >= 0x0080 && off < 0x0080 + nwords * 4) rval = g_gicd_igroup[(off - 0x0080) / 4];
            else if (off >= 0x0100 && off < 0x0100 + nwords * 4) rval = g_gicd_isenabler[(off - 0x0100) / 4];
            else if (off >= 0x0180 && off < 0x0180 + nwords * 4) rval = g_gicd_isenabler[(off - 0x0180) / 4];
            else if (off >= 0x0200 && off < 0x0200 + nwords * 4) rval = g_gicd_ispendr[(off - 0x0200) / 4];
            else if (off >= 0x0280 && off < 0x0280 + nwords * 4) rval = g_gicd_ispendr[(off - 0x0280) / 4];
            else if (off >= 0x0400 && off < 0x0400 + HV_GIC_NUM_IRQS) {
                size_t i = (size_t)(off - 0x0400);
                for (unsigned k = 0; k < size && i + k < HV_GIC_NUM_IRQS; k++)
                    rval |= (uint64_t)g_gicd_prio[i + k] << (k * 8);
            } else if (off >= 0x0C00 && off < 0x0C00 + (HV_GIC_NUM_IRQS / 16u) * 4) {
                rval = g_gicd_icfgr[(off - 0x0C00) / 4];
            } else if (off >= 0x0D00 && off < 0x0D00 + nwords * 4) {
                rval = g_gicd_igrpmod[(off - 0x0D00) / 4];
            } else if (off >= 0x6000 && off < 0x6000 + HV_GIC_NUM_IRQS * 8) {
                uint32_t idx = (uint32_t)((off - 0x6000) / 8);
                rval = g_gicd_irouter[idx];
                if (off & 4) rval >>= 32;
            }
        }
        gic_unlock();
        if (!is_write && srt != 31) vc->x[srt] = rval;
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
        if (!is_write && srt != 31) vc->x[srt] = rval;
        return true;
    }
    return false;
}
