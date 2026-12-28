/* Shared userspace/kernel ABI for /dev/x1evm (EL2 monitor V3). */
#pragma once

#if defined(KERNEL) || defined(XNU_KERNEL_PRIVATE)
#include <stdint.h>
#include <sys/ioccom.h>
#else
#ifndef _SIZE_T
typedef unsigned short uint16_t;
typedef short int16_t;
#endif
#ifndef _IOC
#define _IOCPARM_MASK   0x1fff
#define _IOC_VOID       0x20000000U
#define _IOC_OUT        0x40000000U
#define _IOC_IN         0x80000000U
#define _IOC_INOUT      (_IOC_IN | _IOC_OUT)
#define _IOC(inout, group, num, len) \
	((unsigned long)(inout) | (((unsigned long)(len) & _IOCPARM_MASK) << 16) | ((unsigned long)(group) << 8) | (unsigned long)(num))
#define _IO(g, n)       _IOC(_IOC_VOID, (g), (n), 0)
#define _IOR(g, n, t)   _IOC(_IOC_OUT, (g), (n), sizeof(t))
#define _IOW(g, n, t)   _IOC(_IOC_IN, (g), (n), sizeof(t))
#define _IOWR(g, n, t)  _IOC(_IOC_INOUT, (g), (n), sizeof(t))
#endif
#endif

#define X1E_VCPU_FLAG_VGIC        (1ULL << 0)
#define X1E_VCPU_FLAG_TID3        (1ULL << 1)
#define X1E_VCPU_FLAG_VIRQ        (1ULL << 2) /* Non-VGIC mode: assert HCR_EL2.VI */
#define X1E_VCPU_FLAG_VFIQ        (1ULL << 3) /* Non-VGIC mode: assert HCR_EL2.VF */
#define X1E_VCPU_FLAG_VTIMER_MASK (1ULL << 4) /* Mask guest CNTV PPI 27 in EL2 while running */
#define X1E_VCPU_FLAG_VSE         (1ULL << 5) /* Assert HCR_EL2.VSE (virtual SError) */

/* Exact layout matching Monitor.S (4 KiB page). */
struct x1e_uapi_vcpu {
	uint64_t x[31], pc, pstate;
	uint64_t sp_el0, sp_el1, elr, spsr, sctlr, cpacr, ttbr0, ttbr1, tcr, mair, amair, vbar;
	uint64_t esr, far, afsr0, afsr1, contextidr, par, tpidr_el0, tpidrro, tpidr_el1, cntkctl, csselr, mpidr;
	uint64_t keys[10], fpcr, fpsr, pad, q[64];
	uint64_t reason, exit_esr, exit_far, exit_ipa;
	uint64_t cntv_ctl, cntv_cval;
	uint64_t ctrl_flags, ctrl_running;
	uint64_t ich_hcr, ich_vmcr, ich_ap0r0, ich_ap1r0, ich_vtr, ich_misr, ich_eisr, ich_elrsr;
	uint64_t ich_lr[8];
};

_Static_assert(__builtin_offsetof(struct x1e_uapi_vcpu, keys) == 0x1C8, "keys offset");
_Static_assert(__builtin_offsetof(struct x1e_uapi_vcpu, q) == 0x230, "q offset");
_Static_assert(__builtin_offsetof(struct x1e_uapi_vcpu, reason) == 0x430, "reason offset");
_Static_assert(__builtin_offsetof(struct x1e_uapi_vcpu, cntv_ctl) == 0x450, "cntv_ctl offset");
_Static_assert(__builtin_offsetof(struct x1e_uapi_vcpu, ctrl_flags) == 0x460, "ctrl_flags offset");
_Static_assert(__builtin_offsetof(struct x1e_uapi_vcpu, ich_hcr) == 0x470, "ich_hcr offset");
_Static_assert(__builtin_offsetof(struct x1e_uapi_vcpu, ich_lr) == 0x4B0, "ich_lr offset");
_Static_assert(sizeof(struct x1e_uapi_vcpu) <= 0x1000, "vcpu fits in 4 KiB");

struct x1e_vm_info {
	uint64_t version;
	uint64_t features;
	uint64_t ipa_bits;
	uint64_t ich_vtr;
	uint64_t cntfrq;
	uint64_t midr;
	uint64_t isar0;
};

struct x1e_vm_map_req {
	uint64_t ipa;
	uint64_t user_va;
	uint64_t size;
	uint32_t prot;      /* bit 0: R, bit 1: W, bit 2: X */
	uint32_t pad;
};

struct x1e_vm_vcpu_add_req {
	uint32_t vcpu_id;
	uint32_t pad;
	uint64_t user_vcpu_va;
};

struct x1e_vm_flush_req {
	uint64_t user_va;
	uint64_t size;
};

#define X1E_VM_MAX_VCPUS    16
#define X1E_VM_EXIT_CANCELED 100U

struct x1e_vm_unmap_req {
	uint64_t ipa;
	uint64_t size;
};

struct x1e_vm_protect_req {
	uint64_t ipa;
	uint64_t size;
	uint32_t prot;      /* bit 0: R, bit 1: W, bit 2: X */
	uint32_t pad;
};

#define X1E_VM_IOC_INFO         _IOR('V', 1, struct x1e_vm_info)
#define X1E_VM_IOC_CREATE       _IOWR('V', 2, uint64_t)
#define X1E_VM_IOC_MAP_USER     _IOW('V', 3, struct x1e_vm_map_req)
#define X1E_VM_IOC_VCPU_ADD     _IOW('V', 4, struct x1e_vm_vcpu_add_req)
#define X1E_VM_IOC_VCPU_RUN     _IOWR('V', 5, uint32_t)
#define X1E_VM_IOC_FLUSH_ICACHE _IOW('V', 6, struct x1e_vm_flush_req)
#define X1E_VM_IOC_UNMAP_USER   _IOW('V', 7, struct x1e_vm_unmap_req)
#define X1E_VM_IOC_PROTECT_USER _IOW('V', 8, struct x1e_vm_protect_req)
#define X1E_VM_IOC_VCPU_REMOVE  _IOW('V', 9, uint32_t)
#define X1E_VM_IOC_VCPU_EXIT    _IOW('V', 10, uint32_t)
#define X1E_VM_IOC_DESTROY      _IO('V', 11)
