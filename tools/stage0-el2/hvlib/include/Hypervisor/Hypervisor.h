#pragma once
/* Clean-room public-API-compatible Hypervisor.h for X1E80100 EL1 host + EL2 monitor (libx1ehv).
 * Written from scratch using only the documented Apple Hypervisor.framework public API signatures
 * and ARM Architecture Reference Manual definitions. Contains zero copied Apple code.
 */
#ifndef X1E_FREESTANDING
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#else
#ifndef _UINT16_T_X1E_HV
#define _UINT16_T_X1E_HV
typedef unsigned short uint16_t;
typedef short int16_t;
typedef unsigned long uintptr_t;
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t hv_ipa_t;
typedef uint64_t hv_vcpu_t;
typedef uint64_t hv_memory_flags_t;
typedef int32_t  hv_return_t;

typedef struct hv_vm_config_s *hv_vm_config_t;
typedef struct hv_vcpu_config_s *hv_vcpu_config_t;
typedef struct hv_gic_config_s *hv_gic_config_t;
typedef struct hv_gic_state_s *hv_gic_state_t;

/* Error codes matching Hypervisor.framework public constants. */
enum {
    HV_SUCCESS      = 0,
    HV_ERROR        = (int32_t)0xfae94001U,
    HV_BUSY         = (int32_t)0xfae94002U,
    HV_BAD_ARGUMENT = (int32_t)0xfae94003U,
    HV_ILLEGAL_GUEST_STATE = (int32_t)0xfae94004U,
    HV_NO_RESOURCES = (int32_t)0xfae94005U,
    HV_NO_DEVICE    = (int32_t)0xfae94006U,
    HV_DENIED       = (int32_t)0xfae94007U,
    HV_UNSUPPORTED  = (int32_t)0xfae9400fU,
};

enum {
    HV_MEMORY_READ  = (1ULL << 0),
    HV_MEMORY_WRITE = (1ULL << 1),
    HV_MEMORY_EXEC  = (1ULL << 2),
};

typedef uint32_t hv_ipa_granule_t;
enum {
    HV_IPA_GRANULE_4KB  = 0,
    HV_IPA_GRANULE_16KB = 1,
};

typedef uint32_t hv_interrupt_type_t;
enum {
    HV_INTERRUPT_TYPE_IRQ = 0,
    HV_INTERRUPT_TYPE_FIQ = 1,
};

typedef uint32_t hv_feature_reg_t;
enum {
    HV_FEATURE_REG_ID_AA64DFR0_EL1  = 0,
    HV_FEATURE_REG_ID_AA64DFR1_EL1  = 1,
    HV_FEATURE_REG_ID_AA64ISAR0_EL1 = 2,
    HV_FEATURE_REG_ID_AA64ISAR1_EL1 = 3,
    HV_FEATURE_REG_ID_AA64MMFR0_EL1 = 4,
    HV_FEATURE_REG_ID_AA64MMFR1_EL1 = 5,
    HV_FEATURE_REG_ID_AA64MMFR2_EL1 = 6,
    HV_FEATURE_REG_ID_AA64PFR0_EL1  = 7,
    HV_FEATURE_REG_ID_AA64PFR1_EL1  = 8,
    HV_FEATURE_REG_CTR_EL0          = 9,
    HV_FEATURE_REG_CLIDR_EL1        = 10,
    HV_FEATURE_REG_DCZID_EL0        = 11,
    HV_FEATURE_REG_ID_AA64SMFR0_EL1 = 12,
    HV_FEATURE_REG_ID_AA64ZFR0_EL1  = 13,
    HV_FEATURE_REG_ID_AA64ISAR2_EL1 = 14,
    HV_FEATURE_REG_ID_AA64PFR2_EL1  = 15,
    HV_FEATURE_REG_ID_AA64MMFR3_EL1 = 16,
    HV_FEATURE_REG_ID_AA64MMFR4_EL1 = 17,
};

typedef uint32_t hv_exit_reason_t;
enum {
    HV_EXIT_REASON_CANCELED         = 0,
    HV_EXIT_REASON_EXCEPTION        = 1,
    HV_EXIT_REASON_VTIMER_ACTIVATED = 2,
    HV_EXIT_REASON_UNKNOWN          = 3,
};

typedef struct {
    uint64_t syndrome;
    uint64_t virtual_address;
    hv_ipa_t physical_address;
} hv_vcpu_exit_exception_t;

typedef struct {
    hv_exit_reason_t reason;
    hv_vcpu_exit_exception_t exception;
} hv_vcpu_exit_t;

typedef uint32_t hv_reg_t;
enum {
    HV_REG_X0 = 0, HV_REG_X1, HV_REG_X2, HV_REG_X3, HV_REG_X4, HV_REG_X5, HV_REG_X6, HV_REG_X7,
    HV_REG_X8, HV_REG_X9, HV_REG_X10, HV_REG_X11, HV_REG_X12, HV_REG_X13, HV_REG_X14, HV_REG_X15,
    HV_REG_X16, HV_REG_X17, HV_REG_X18, HV_REG_X19, HV_REG_X20, HV_REG_X21, HV_REG_X22, HV_REG_X23,
    HV_REG_X24, HV_REG_X25, HV_REG_X26, HV_REG_X27, HV_REG_X28, HV_REG_X29,
    HV_REG_FP = HV_REG_X29,
    HV_REG_X30,
    HV_REG_LR = HV_REG_X30,
    HV_REG_PC,
    HV_REG_FPCR,
    HV_REG_FPSR,
    HV_REG_CPSR,
};

typedef uint32_t hv_simd_fp_reg_t;
enum {
    HV_SIMD_FP_REG_Q0 = 0, HV_SIMD_FP_REG_Q1, HV_SIMD_FP_REG_Q2, HV_SIMD_FP_REG_Q3,
    HV_SIMD_FP_REG_Q4, HV_SIMD_FP_REG_Q5, HV_SIMD_FP_REG_Q6, HV_SIMD_FP_REG_Q7,
    HV_SIMD_FP_REG_Q8, HV_SIMD_FP_REG_Q9, HV_SIMD_FP_REG_Q10, HV_SIMD_FP_REG_Q11,
    HV_SIMD_FP_REG_Q12, HV_SIMD_FP_REG_Q13, HV_SIMD_FP_REG_Q14, HV_SIMD_FP_REG_Q15,
    HV_SIMD_FP_REG_Q16, HV_SIMD_FP_REG_Q17, HV_SIMD_FP_REG_Q18, HV_SIMD_FP_REG_Q19,
    HV_SIMD_FP_REG_Q20, HV_SIMD_FP_REG_Q21, HV_SIMD_FP_REG_Q22, HV_SIMD_FP_REG_Q23,
    HV_SIMD_FP_REG_Q24, HV_SIMD_FP_REG_Q25, HV_SIMD_FP_REG_Q26, HV_SIMD_FP_REG_Q27,
    HV_SIMD_FP_REG_Q28, HV_SIMD_FP_REG_Q29, HV_SIMD_FP_REG_Q30, HV_SIMD_FP_REG_Q31,
};

typedef struct {
    uint8_t bytes[16];
} hv_simd_fp_uchar16_t;

typedef uint32_t hv_sys_reg_t;
enum {
    HV_SYS_REG_DBGBVR0_EL1      = 0x8004,
    HV_SYS_REG_DBGBCR0_EL1      = 0x8005,
    HV_SYS_REG_DBGWVR0_EL1      = 0x8006,
    HV_SYS_REG_DBGWCR0_EL1      = 0x8007,
    HV_SYS_REG_MDCCINT_EL1      = 0x8010,
    HV_SYS_REG_MDSCR_EL1        = 0x8012,
    HV_SYS_REG_MIDR_EL1         = 0xc000,
    HV_SYS_REG_MPIDR_EL1        = 0xc005,
    HV_SYS_REG_ID_AA64PFR0_EL1  = 0xc020,
    HV_SYS_REG_ID_AA64PFR1_EL1  = 0xc021,
    HV_SYS_REG_ID_AA64PFR2_EL1  = 0xc022,
    HV_SYS_REG_ID_AA64ZFR0_EL1  = 0xc024,
    HV_SYS_REG_ID_AA64SMFR0_EL1 = 0xc025,
    HV_SYS_REG_ID_AA64DFR0_EL1  = 0xc028,
    HV_SYS_REG_ID_AA64DFR1_EL1  = 0xc029,
    HV_SYS_REG_ID_AA64ISAR0_EL1 = 0xc030,
    HV_SYS_REG_ID_AA64ISAR1_EL1 = 0xc031,
    HV_SYS_REG_ID_AA64ISAR2_EL1 = 0xc032,
    HV_SYS_REG_ID_AA64MMFR0_EL1 = 0xc038,
    HV_SYS_REG_ID_AA64MMFR1_EL1 = 0xc039,
    HV_SYS_REG_ID_AA64MMFR2_EL1 = 0xc03a,
    HV_SYS_REG_ID_AA64MMFR3_EL1 = 0xc03b,
    HV_SYS_REG_ID_AA64MMFR4_EL1 = 0xc03c,
    HV_SYS_REG_SCTLR_EL1        = 0xc080,
    HV_SYS_REG_ACTLR_EL1        = 0xc081,
    HV_SYS_REG_CPACR_EL1        = 0xc082,
    HV_SYS_REG_TTBR0_EL1        = 0xc100,
    HV_SYS_REG_TTBR1_EL1        = 0xc101,
    HV_SYS_REG_TCR_EL1          = 0xc102,
    HV_SYS_REG_APIAKEYLO_EL1    = 0xc108,
    HV_SYS_REG_APIAKEYHI_EL1    = 0xc109,
    HV_SYS_REG_APIBKEYLO_EL1    = 0xc10a,
    HV_SYS_REG_APIBKEYHI_EL1    = 0xc10b,
    HV_SYS_REG_APDAKEYLO_EL1    = 0xc110,
    HV_SYS_REG_APDAKEYHI_EL1    = 0xc111,
    HV_SYS_REG_APDBKEYLO_EL1    = 0xc112,
    HV_SYS_REG_APDBKEYHI_EL1    = 0xc113,
    HV_SYS_REG_APGAKEYLO_EL1    = 0xc118,
    HV_SYS_REG_APGAKEYHI_EL1    = 0xc119,
    HV_SYS_REG_SPSR_EL1         = 0xc200,
    HV_SYS_REG_ELR_EL1          = 0xc201,
    HV_SYS_REG_SP_EL0           = 0xc208,
    HV_SYS_REG_AFSR0_EL1        = 0xc288,
    HV_SYS_REG_AFSR1_EL1        = 0xc289,
    HV_SYS_REG_ESR_EL1          = 0xc290,
    HV_SYS_REG_FAR_EL1          = 0xc300,
    HV_SYS_REG_PAR_EL1          = 0xc3a0,
    HV_SYS_REG_MAIR_EL1         = 0xc510,
    HV_SYS_REG_AMAIR_EL1        = 0xc518,
    HV_SYS_REG_VBAR_EL1         = 0xc600,
    HV_SYS_REG_CONTEXTIDR_EL1   = 0xc681,
    HV_SYS_REG_TPIDR_EL1        = 0xc684,
    HV_SYS_REG_SCXTNUM_EL1      = 0xc687,
    HV_SYS_REG_CNTKCTL_EL1      = 0xc708,
    HV_SYS_REG_CSSELR_EL1       = 0xd000,
    HV_SYS_REG_TPIDR_EL0        = 0xde82,
    HV_SYS_REG_TPIDRRO_EL0      = 0xde83,
    HV_SYS_REG_SCXTNUM_EL0      = 0xde87,
    HV_SYS_REG_CNTP_TVAL_EL0    = 0xdf10,
    HV_SYS_REG_CNTP_CTL_EL0     = 0xdf11,
    HV_SYS_REG_CNTP_CVAL_EL0    = 0xdf12,
    HV_SYS_REG_CNTV_CTL_EL0     = 0xdf19,
    HV_SYS_REG_CNTV_CVAL_EL0    = 0xdf1a,
    HV_SYS_REG_SP_EL1           = 0xe208,
};

typedef uint16_t hv_gic_intid_t;
enum {
    HV_GIC_INT_PERFORMANCE_MONITOR = 23,
    HV_GIC_INT_MAINTENANCE         = 25,
    HV_GIC_INT_EL2_PHYSICAL_TIMER  = 26,
    HV_GIC_INT_EL1_VIRTUAL_TIMER   = 27,
    HV_GIC_INT_EL1_PHYSICAL_TIMER  = 30,
};

typedef uint16_t hv_gic_distributor_reg_t;
enum {
    HV_GIC_DISTRIBUTOR_REG_GICD_CTLR     = 0x0000,
    HV_GIC_DISTRIBUTOR_REG_GICD_TYPER    = 0x0004,
    HV_GIC_DISTRIBUTOR_REG_GICD_IGROUPR0 = 0x0080,
    HV_GIC_DISTRIBUTOR_REG_GICD_ISENABLER0 = 0x0100,
    HV_GIC_DISTRIBUTOR_REG_GICD_ICENABLER0 = 0x0180,
    HV_GIC_DISTRIBUTOR_REG_GICD_ISPENDR0 = 0x0200,
    HV_GIC_DISTRIBUTOR_REG_GICD_ICPENDR0 = 0x0280,
};

typedef uint32_t hv_gic_redistributor_reg_t;
enum {
    HV_GIC_REDISTRIBUTOR_REG_GICR_TYPER      = 0x0008,
    HV_GIC_REDISTRIBUTOR_REG_GICR_PIDR2      = 0xffe8,
    HV_GIC_REDISTRIBUTOR_REG_GICR_IGROUPR0   = 0x10080,
    HV_GIC_REDISTRIBUTOR_REG_GICR_ISENABLER0 = 0x10100,
    HV_GIC_REDISTRIBUTOR_REG_GICR_ICENABLER0 = 0x10180,
    HV_GIC_REDISTRIBUTOR_REG_GICR_ISPENDR0   = 0x10200,
    HV_GIC_REDISTRIBUTOR_REG_GICR_ICPENDR0   = 0x10280,
    HV_GIC_REDISTRIBUTOR_REG_GICR_ISACTIVER0 = 0x10300,
    HV_GIC_REDISTRIBUTOR_REG_GICR_ICACTIVER0 = 0x10380,
};

/* VM configuration & lifecycle */
hv_vm_config_t hv_vm_config_create(void);
void           hv_vm_config_release(hv_vm_config_t config);
hv_return_t    hv_vm_config_get_default_ipa_granule(hv_ipa_granule_t *granule);
hv_return_t    hv_vm_config_get_ipa_granule(hv_vm_config_t config, hv_ipa_granule_t *granule);
hv_return_t    hv_vm_config_set_ipa_granule(hv_vm_config_t config, hv_ipa_granule_t granule);
hv_return_t    hv_vm_config_get_max_ipa_size(uint32_t *ipa_bit_length);
hv_return_t    hv_vm_config_get_default_ipa_size(uint32_t *ipa_bit_length);
hv_return_t    hv_vm_config_set_ipa_size(hv_vm_config_t config, uint32_t ipa_bit_length);
hv_return_t    hv_vm_config_get_ipa_size(hv_vm_config_t config, uint32_t *ipa_bit_length);
hv_return_t    hv_vm_config_get_el2_supported(bool *el2_supported);
hv_return_t    hv_vm_config_get_el2_enabled(hv_vm_config_t config, bool *el2_enabled);
hv_return_t    hv_vm_config_set_el2_enabled(hv_vm_config_t config, bool el2_enabled);

hv_return_t hv_vm_get_max_vcpu_count(uint32_t *max_vcpu_count);
hv_return_t hv_vm_create(hv_vm_config_t config);
hv_return_t hv_vm_destroy(void);
hv_return_t hv_vm_map(void *addr, hv_ipa_t ipa, size_t size, hv_memory_flags_t flags);
hv_return_t hv_vm_unmap(hv_ipa_t ipa, size_t size);
hv_return_t hv_vm_protect(hv_ipa_t ipa, size_t size, hv_memory_flags_t flags);

/* vCPU config, lifecycle & execution */
hv_vcpu_config_t hv_vcpu_config_create(void);
hv_return_t      hv_vcpu_config_get_feature_reg(hv_vcpu_config_t config, hv_feature_reg_t feature_register, uint64_t *value);
hv_return_t      hv_vcpu_config_get_ccsidr_el1_sys_reg_values(hv_vcpu_config_t config, uint32_t cache_type, uint64_t values[8]);

hv_return_t hv_vcpu_create(hv_vcpu_t *vcpu, hv_vcpu_exit_t **exit, hv_vcpu_config_t config);
hv_return_t hv_vcpu_destroy(hv_vcpu_t vcpu);
hv_return_t hv_vcpu_run(hv_vcpu_t vcpu);
hv_return_t hv_vcpus_exit(hv_vcpu_t *vcpus, uint32_t vcpu_count);
hv_return_t hv_vcpu_get_exec_time(hv_vcpu_t vcpu, uint64_t *time);
hv_return_t hv_vcpu_set_pending_interrupt(hv_vcpu_t vcpu, hv_interrupt_type_t type, bool pending);
hv_return_t hv_vcpu_get_reg(hv_vcpu_t vcpu, hv_reg_t reg, uint64_t *value);
hv_return_t hv_vcpu_set_reg(hv_vcpu_t vcpu, hv_reg_t reg, uint64_t value);
hv_return_t hv_vcpu_get_simd_fp_reg(hv_vcpu_t vcpu, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t *value);
hv_return_t hv_vcpu_set_simd_fp_reg(hv_vcpu_t vcpu, hv_simd_fp_reg_t reg, hv_simd_fp_uchar16_t value);
hv_return_t hv_vcpu_get_sys_reg(hv_vcpu_t vcpu, hv_sys_reg_t reg, uint64_t *value);
hv_return_t hv_vcpu_set_sys_reg(hv_vcpu_t vcpu, hv_sys_reg_t reg, uint64_t value);
hv_return_t hv_vcpu_get_vtimer_mask(hv_vcpu_t vcpu, bool *vtimer_is_masked);
hv_return_t hv_vcpu_set_vtimer_mask(hv_vcpu_t vcpu, bool vtimer_is_masked);
hv_return_t hv_vcpu_get_vtimer_offset(hv_vcpu_t vcpu, uint64_t *vtimer_offset);
hv_return_t hv_vcpu_set_vtimer_offset(hv_vcpu_t vcpu, uint64_t vtimer_offset);
void       *_hv_vcpu_get_context(hv_vcpu_t vcpu);

/* GICv3 API */
hv_return_t     hv_gic_get_distributor_size(size_t *distributor_size);
hv_return_t     hv_gic_get_distributor_base_alignment(size_t *distributor_base_alignment);
hv_return_t     hv_gic_get_redistributor_region_size(size_t *redistributor_region_size);
hv_return_t     hv_gic_get_redistributor_size(size_t *redistributor_size);
hv_return_t     hv_gic_get_redistributor_base_alignment(size_t *redistributor_base_alignment);
hv_return_t     hv_gic_get_spi_interrupt_range(uint32_t *spi_intid_base, uint32_t *spi_intid_count);
hv_return_t     hv_gic_get_intid(hv_gic_intid_t interrupt, uint32_t *intid);
hv_gic_config_t hv_gic_config_create(void);
hv_return_t     hv_gic_config_set_distributor_base(hv_gic_config_t config, hv_ipa_t distributor_base_address);
hv_return_t     hv_gic_config_set_redistributor_base(hv_gic_config_t config, hv_ipa_t redistributor_base_address);
hv_return_t     hv_gic_create(hv_gic_config_t gic_config);
hv_return_t     hv_gic_set_spi(uint32_t intid, bool level);
hv_return_t     hv_gic_get_distributor_reg(hv_gic_distributor_reg_t reg, uint64_t *value);
hv_return_t     hv_gic_set_distributor_reg(hv_gic_distributor_reg_t reg, uint64_t value);
hv_return_t     hv_gic_get_redistributor_reg(hv_vcpu_t vcpu, hv_gic_redistributor_reg_t reg, uint64_t *value);
hv_return_t     hv_gic_set_redistributor_reg(hv_vcpu_t vcpu, hv_gic_redistributor_reg_t reg, uint64_t value);
hv_return_t     hv_gic_reset(void);

typedef uint16_t hv_gic_icc_reg_t;
enum {
    HV_GIC_ICC_REG_PMR_EL1 = 0xc230,
    HV_GIC_ICC_REG_BPR0_EL1 = 0xc643,
    HV_GIC_ICC_REG_AP0R0_EL1 = 0xc644,
    HV_GIC_ICC_REG_AP1R0_EL1 = 0xc648,
    HV_GIC_ICC_REG_RPR_EL1 = 0xc65b,
    HV_GIC_ICC_REG_BPR1_EL1 = 0xc663,
    HV_GIC_ICC_REG_CTLR_EL1 = 0xc664,
    HV_GIC_ICC_REG_SRE_EL1 = 0xc665,
    HV_GIC_ICC_REG_IGRPEN0_EL1 = 0xc666,
    HV_GIC_ICC_REG_IGRPEN1_EL1 = 0xc667,
    HV_GIC_ICC_REG_SRE_EL2 = 0xe64d,
};
typedef uint16_t hv_gic_ich_reg_t;
typedef uint16_t hv_gic_icv_reg_t;
typedef uint16_t hv_gic_msi_reg_t;
enum {
    HV_GIC_REG_GICM_TYPER       = 0x0008,
    HV_GIC_REG_GICM_SET_SPI_NSR = 0x0040,
};
hv_return_t     hv_gic_get_msi_region_size(size_t *msi_region_size);
hv_return_t     hv_gic_get_msi_region_base_alignment(size_t *msi_region_base_alignment);
hv_return_t     hv_gic_config_set_msi_region_base(hv_gic_config_t config, hv_ipa_t msi_region_base_address);
hv_return_t     hv_gic_config_set_msi_interrupt_range(hv_gic_config_t config, uint32_t msi_intid_base, uint32_t msi_intid_count);
hv_return_t     hv_gic_send_msi(hv_ipa_t address, uint32_t intid);
hv_return_t     hv_gic_get_msi_reg(hv_gic_msi_reg_t reg, uint64_t *value);
hv_return_t     hv_gic_set_msi_reg(hv_gic_msi_reg_t reg, uint64_t value);
hv_return_t     hv_gic_get_redistributor_base(hv_vcpu_t vcpu, hv_ipa_t *redistributor_base_address);
hv_return_t     hv_gic_get_icc_reg(hv_vcpu_t vcpu, hv_gic_icc_reg_t reg, uint64_t *value);
hv_return_t     hv_gic_set_icc_reg(hv_vcpu_t vcpu, hv_gic_icc_reg_t reg, uint64_t value);
hv_return_t     hv_gic_get_ich_reg(hv_vcpu_t vcpu, hv_gic_ich_reg_t reg, uint64_t *value);
hv_return_t     hv_gic_set_ich_reg(hv_vcpu_t vcpu, hv_gic_ich_reg_t reg, uint64_t value);
hv_return_t     hv_gic_get_icv_reg(hv_vcpu_t vcpu, hv_gic_icv_reg_t reg, uint64_t *value);
hv_return_t     hv_gic_set_icv_reg(hv_vcpu_t vcpu, hv_gic_icv_reg_t reg, uint64_t value);
hv_gic_state_t  hv_gic_state_create(void);
hv_return_t     hv_gic_state_get_size(hv_gic_state_t state, size_t *gic_state_size);
hv_return_t     hv_gic_state_get_data(hv_gic_state_t state, void *gic_state_data);
hv_return_t     hv_gic_set_state(const void *gic_state_data, size_t gic_state_size);
hv_return_t     hv_vcpu_get_trap_debug_exceptions(hv_vcpu_t vcpu, bool *value);
hv_return_t     hv_vcpu_set_trap_debug_exceptions(hv_vcpu_t vcpu, bool value);
hv_return_t     hv_vcpu_get_trap_debug_reg_accesses(hv_vcpu_t vcpu, bool *value);
hv_return_t     hv_vcpu_set_trap_debug_reg_accesses(hv_vcpu_t vcpu, bool value);

#ifdef __cplusplus
}
#endif
