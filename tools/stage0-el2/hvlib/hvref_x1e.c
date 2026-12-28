/* Standalone freestanding test harness for libx1ehv (Hypervisor.h clean-room library).
 * Mirrors tools/stage0-el2/hvf-ref/hvref.c against libx1ehv on X1E EL1/EL2.
 */
#include "../userspace/e4_common.h"
#include <stdbool.h>
#include "Hypervisor/Hypervisor.h"

#ifndef SYS_bsdthread_create
#define SYS_bsdthread_create    360
#define SYS_bsdthread_terminate 361
#define SYS_bsdthread_register  366
#endif

#define IPA_CODE  0x40000000ULL
#define IPA_DATA  0x40100000ULL
#define IPA_RO    0x40200000ULL
#define IPA_GICD  0x08000000ULL
#define IPA_GICR  0x080A0000ULL

static int g_bad = 0;

static void hv_puts(const char *s) { (void)sys_write(1, s, x1e_strlen(s)); }
static void hv_putu(uint64_t v) { fd_put_u64(1, v); }
static void hv_putx(uint64_t v) { fd_put_hex64(1, v); }

#define CHECK(name, cond) do { \
    int ok_ = (cond); \
    if (!ok_) g_bad++; \
    hv_puts(ok_ ? "ok   " : "FAIL "); \
    hv_puts(name); \
    hv_puts("\n"); \
} while (0)

static void copy_words(void *dst, const uint32_t *src, uint32_t count) {
    uint32_t *d = (uint32_t *)dst;
    for (uint32_t i = 0; i < count; i++) d[i] = src[i];
}

static const uint32_t guest_basic[] = {
    0xD2800540, 0xD4000022, 0xD2A12001, 0xB9000020, 0x17FFFFFD,
};
static const uint32_t guest_store[] = { 0xB9000001, 0xD4000042 };
static const uint32_t guest_load[]  = { 0xB9400002, 0xD4000062 };
static const uint32_t guest_cnt[]   = {
    0xB9400002, 0x11000442, 0xB9000002, 0xF1000421, 0x54FFFF81, 0xD4000082,
};
static const uint32_t guest_simd[]  = { 0x4EA18402, 0xD40000A2 };
static const uint32_t guest_wfi[]   = { 0xD503207F, 0xD40000C2 };
static const uint32_t guest_spin[]  = { 0x14000000 };

static volatile int g_kick_done = 0;
static hv_vcpu_t g_kick_vcpu = 0;
static uint32_t g_kick_delay_us = 10000;
static void spin_wait_us(uint32_t us) {
    uint64_t frq = counter_hz(), t0 = counter();
    uint64_t wait = (frq * us) / 1000000ULL;
    while (counter() - t0 < wait) __asm__ volatile("yield");
}
static void kick_thread_fn(void *arg, uint64_t tid, void *stack, void *ctx, unsigned int flags) {
    (void)arg; (void)tid; (void)stack; (void)ctx; (void)flags;
    spin_wait_us(g_kick_delay_us);
    (void)hv_vcpus_exit(&g_kick_vcpu, 1);
    __atomic_store_n(&g_kick_done, 1, __ATOMIC_RELEASE);
    int err = 0;
    (void)darwin_syscall6(SYS_bsdthread_terminate, 0, 0, 0, 0, 0, 0, &err);
    for (;;) {}
}

static int run_hvref_v2(void) {
    hv_ipa_granule_t g = 99; uint32_t n = 0, ipa = 0;
    hv_vm_config_get_default_ipa_granule(&g);
    hv_vm_get_max_vcpu_count(&n);
    hv_vm_config_get_max_ipa_size(&ipa);
    hv_puts("host page 4096, default granule ");
    hv_puts(g == HV_IPA_GRANULE_4KB ? "4K" : "?");
    hv_puts(", max vCPUs "); hv_putu(n);
    hv_puts(", max IPA bits "); hv_putu(ipa); hv_puts("\n");

    hv_puts("-- invalid params matrix\n");
    hv_return_t r = hv_vm_map((void *)0x10000000, IPA_CODE, 0x4000, HV_MEMORY_READ);
    hv_puts("map without VM: "); hv_putx((uint32_t)r); hv_puts("\n");
    CHECK("map without VM fails", r != HV_SUCCESS);

    r = hv_vm_destroy();
    hv_puts("destroy without VM: "); hv_putx((uint32_t)r); hv_puts("\n");
    CHECK("destroy without VM fails", r != HV_SUCCESS);

    hv_vm_config_t cfg = hv_vm_config_create();
    r = hv_vm_config_set_ipa_granule(cfg, HV_IPA_GRANULE_16KB);
    hv_puts("16K granule: "); hv_putx((uint32_t)r); hv_puts("\n");
    CHECK("16K granule returns HV_UNSUPPORTED", r == HV_UNSUPPORTED);

    CHECK("4K granule accepted", hv_vm_config_set_ipa_granule(cfg, HV_IPA_GRANULE_4KB) == HV_SUCCESS);
    CHECK("create VM for param tests", hv_vm_create(cfg) == HV_SUCCESS);
    r = hv_vm_create(cfg);
    hv_puts("double hv_vm_create: "); hv_putx((uint32_t)r); hv_puts("\n");
    CHECK("double hv_vm_create returns BUSY/err", r == HV_BUSY);

    uint8_t *mem = (uint8_t *)map_pages(0x10000, 0);
    CHECK("unaligned IPA map returns BAD_ARGUMENT", hv_vm_map(mem, IPA_CODE + 1, 0x1000, HV_MEMORY_READ) == HV_BAD_ARGUMENT);
    CHECK("zero-size map fails", hv_vm_map(mem, IPA_CODE, 0, HV_MEMORY_READ) != HV_SUCCESS);
    CHECK("unaligned size map returns BAD_ARGUMENT", hv_vm_map(mem, IPA_CODE, 0x1001, HV_MEMORY_READ) == HV_BAD_ARGUMENT);

    uint64_t val = 0;
    CHECK("get_reg bad vcpu fails", hv_vcpu_get_reg(9999, HV_REG_X0, &val) != HV_SUCCESS);
    hv_vcpu_t v; hv_vcpu_exit_t *e;
    CHECK("vcpu create for bad reg", hv_vcpu_create(&v, &e, 0) == HV_SUCCESS);
    CHECK("get_reg bad reg id returns BAD_ARGUMENT", hv_vcpu_get_reg(v, (hv_reg_t)0xDEAD, &val) == HV_BAD_ARGUMENT);
    CHECK("get_sys_reg bad id fails", hv_vcpu_get_sys_reg(v, (hv_sys_reg_t)0x1234, &val) != HV_SUCCESS);
    CHECK("vcpu destroy after bad reg", hv_vcpu_destroy(v) == HV_SUCCESS);
    CHECK("vm destroy after param tests", hv_vm_destroy() == HV_SUCCESS);

    hv_puts("-- create/destroy loop (8 rounds)\n");
    copy_words(mem, guest_basic, sizeof(guest_basic) / 4);
    int loop_ok = 1;
    for (int i = 0; i < 8; i++) {
        uint64_t x0 = 0;
        if (hv_vm_create(cfg) != HV_SUCCESS) { loop_ok = 0; break; }
        if (hv_vm_map(mem, IPA_CODE, 0x4000, HV_MEMORY_READ | HV_MEMORY_EXEC) != HV_SUCCESS) { loop_ok = 0; break; }
        if (hv_vcpu_create(&v, &e, 0) != HV_SUCCESS) { loop_ok = 0; break; }
        hv_vcpu_set_reg(v, HV_REG_CPSR, 0x3c5);
        hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE);
        if (hv_vcpu_run(v) != HV_SUCCESS || e->reason != HV_EXIT_REASON_EXCEPTION) { loop_ok = 0; break; }
        hv_vcpu_get_reg(v, HV_REG_X0, &x0);
        if (x0 != 42) { loop_ok = 0; break; }
        if (hv_vcpu_destroy(v) != HV_SUCCESS || hv_vm_destroy() != HV_SUCCESS) { loop_ok = 0; break; }
    }
    CHECK("8x VM create/map/run/destroy loop", loop_ok);

    hv_puts("-- hv_gic basic flow\n");
    if (hv_vm_create(cfg) == HV_SUCCESS) {
        size_t dsz = 0, rsz = 0;
        uint32_t spi_base = 0, spi_cnt = 0, vt_id = 0;
        hv_return_t pr = hv_gic_get_distributor_size(&dsz);
        hv_gic_get_redistributor_size(&rsz);
        hv_gic_get_spi_interrupt_range(&spi_base, &spi_cnt);
        hv_gic_get_intid(HV_GIC_INT_EL1_VIRTUAL_TIMER, &vt_id);
        hv_puts("gic params: dist="); hv_putx(dsz); hv_puts(" redist="); hv_putx(rsz);
        hv_puts(" spi="); hv_putu(spi_base); hv_puts("+"); hv_putu(spi_cnt);
        hv_puts(" vtimer="); hv_putu(vt_id); hv_puts("\n");
        CHECK("gic params valid", pr == HV_SUCCESS && dsz > 0 && rsz > 0 && vt_id == 27);
        hv_gic_config_t gcfg = hv_gic_config_create();
        hv_return_t r1 = hv_gic_config_set_distributor_base(gcfg, IPA_GICD);
        hv_return_t r2 = hv_gic_config_set_redistributor_base(gcfg, IPA_GICR);
        hv_return_t r3 = hv_gic_create(gcfg);
        CHECK("hv_gic_create", r1 == HV_SUCCESS && r2 == HV_SUCCESS && r3 == HV_SUCCESS);
        uint64_t typer = 0;
        CHECK("hv_gic_get_distributor_reg(TYPER)", hv_gic_get_distributor_reg(HV_GIC_DISTRIBUTOR_REG_GICD_TYPER, &typer) == HV_SUCCESS && typer != 0);
        CHECK("hv_gic_set_spi assert/clear", hv_gic_set_spi(spi_base, true) == HV_SUCCESS && hv_gic_set_spi(spi_base, false) == HV_SUCCESS);
        CHECK("gic: vm destroy", hv_vm_destroy() == HV_SUCCESS);
    }

    hv_puts("== 4K granule\n");
    CHECK("hv_vm_create 4K", hv_vm_create(cfg) == HV_SUCCESS);
    uint8_t *code = (uint8_t *)map_pages(0x10000, 0);
    uint8_t *data = (uint8_t *)map_pages(0x10000, 0);
    uint8_t *ro   = (uint8_t *)map_pages(0x10000, 0);
    copy_words(code, guest_basic, sizeof(guest_basic) / 4);
    copy_words(code + 0x400, guest_store, sizeof(guest_store) / 4);
    copy_words(code + 0x440, guest_load, sizeof(guest_load) / 4);
    copy_words(code + 0x480, guest_cnt, sizeof(guest_cnt) / 4);
    copy_words(code + 0x500, guest_simd, sizeof(guest_simd) / 4);
    copy_words(code + 0x540, guest_wfi, sizeof(guest_wfi) / 4);
    copy_words(code + 0x800, guest_spin, sizeof(guest_spin) / 4);

    CHECK("map code (RX)", hv_vm_map(code, IPA_CODE, 0x1000, HV_MEMORY_READ | HV_MEMORY_EXEC) == HV_SUCCESS);
    CHECK("map data (RW)", hv_vm_map(data, IPA_DATA, 0x1000, HV_MEMORY_READ | HV_MEMORY_WRITE) == HV_SUCCESS);
    CHECK("map ro   (R)",  hv_vm_map(ro,   IPA_RO,   0x1000, HV_MEMORY_READ) == HV_SUCCESS);
    CHECK("hv_vcpu_create", hv_vcpu_create(&v, &e, 0) == HV_SUCCESS);
    hv_vcpu_set_reg(v, HV_REG_CPSR, 0x3c5);
    hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE);

    CHECK("run to HVC", hv_vcpu_run(v) == HV_SUCCESS && e->reason == HV_EXIT_REASON_EXCEPTION);
    uint64_t x0 = 0, pc = 0;
    hv_vcpu_get_reg(v, HV_REG_X0, &x0); hv_vcpu_get_reg(v, HV_REG_PC, &pc);
    hv_puts("HVC exit: syndrome "); hv_putx(e->exception.syndrome);
    hv_puts(" x0 "); hv_putu(x0); hv_puts(" pc +"); hv_putx(pc - IPA_CODE); hv_puts("\n");
    CHECK("HVC: EC 0x16, imm 1, PC after it", (e->exception.syndrome >> 26) == 0x16 && (e->exception.syndrome & 0xffff) == 1 && x0 == 42 && pc == IPA_CODE + 8);

    CHECK("run to MMIO", hv_vcpu_run(v) == HV_SUCCESS && e->reason == HV_EXIT_REASON_EXCEPTION);
    hv_vcpu_get_reg(v, HV_REG_PC, &pc);
    hv_puts("MMIO exit: syndrome "); hv_putx(e->exception.syndrome);
    hv_puts(" ipa "); hv_putx(e->exception.physical_address);
    hv_puts(" pc +"); hv_putx(pc - IPA_CODE); hv_puts("\n");
    CHECK("MMIO: EC 0x24, ISV, address, PC on it", (e->exception.syndrome >> 26) == 0x24 && ((e->exception.syndrome >> 24) & 1) && e->exception.physical_address == 0x09000000 && pc == IPA_CODE + 12);

    hv_vcpu_set_reg(v, HV_REG_X0, IPA_RO);
    hv_vcpu_set_reg(v, HV_REG_X1, 0x12345678);
    hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x400);
    r = hv_vcpu_run(v);
    CHECK("write RO triggers EC 0x24 abort", r == HV_SUCCESS && e->reason == HV_EXIT_REASON_EXCEPTION && (e->exception.syndrome >> 26) == 0x24 && e->exception.physical_address == IPA_RO);
    CHECK("hv_vm_protect RO->RW", hv_vm_protect(IPA_RO, 0x1000, HV_MEMORY_READ | HV_MEMORY_WRITE) == HV_SUCCESS);
    hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x400);
    r = hv_vcpu_run(v);
    CHECK("write after RO->RW succeeds", r == HV_SUCCESS && (e->exception.syndrome >> 26) == 0x16 && *(volatile uint32_t *)ro == 0x12345678);

    CHECK("hv_vm_unmap RO", hv_vm_unmap(IPA_RO, 0x1000) == HV_SUCCESS);
    hv_vcpu_set_reg(v, HV_REG_X0, IPA_RO);
    hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x440);
    r = hv_vcpu_run(v);
    CHECK("load unmapped triggers EC 0x24 abort", r == HV_SUCCESS && e->reason == HV_EXIT_REASON_EXCEPTION && (e->exception.syndrome >> 26) == 0x24 && e->exception.physical_address == IPA_RO);

    hv_vcpu_set_sys_reg(v, HV_SYS_REG_CPACR_EL1, 0x300000ULL);
    hv_simd_fp_uchar16_t q0, q1, q2;
    uint32_t w0[4] = { 1, 2, 3, 4 }, w1[4] = { 10, 20, 30, 40 }, w2[4] = { 0 };
    for (int i = 0; i < 16; i++) { q0.bytes[i] = ((uint8_t *)w0)[i]; q1.bytes[i] = ((uint8_t *)w1)[i]; }
    CHECK("set q0/q1", hv_vcpu_set_simd_fp_reg(v, HV_SIMD_FP_REG_Q0, q0) == HV_SUCCESS &&
                       hv_vcpu_set_simd_fp_reg(v, HV_SIMD_FP_REG_Q1, q1) == HV_SUCCESS);
    hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x500);
    r = hv_vcpu_run(v);
    CHECK("SIMD run to HVC #5", r == HV_SUCCESS && (e->exception.syndrome >> 26) == 0x16 && (e->exception.syndrome & 0xffff) == 5);
    CHECK("get q2", hv_vcpu_get_simd_fp_reg(v, HV_SIMD_FP_REG_Q2, &q2) == HV_SUCCESS);
    for (int i = 0; i < 16; i++) ((uint8_t *)w2)[i] = q2.bytes[i];
    CHECK("SIMD q2 == {11,22,33,44}", w2[0] == 11 && w2[1] == 22 && w2[2] == 33 && w2[3] == 44);

    uint64_t sr_out = 0;
    CHECK("TPIDR_EL0 round-trip", hv_vcpu_set_sys_reg(v, HV_SYS_REG_TPIDR_EL0, 0x123456789ABCDEF0ULL) == HV_SUCCESS &&
                                  hv_vcpu_get_sys_reg(v, HV_SYS_REG_TPIDR_EL0, &sr_out) == HV_SUCCESS && sr_out == 0x123456789ABCDEF0ULL);
    CHECK("TPIDR_EL1 round-trip", hv_vcpu_set_sys_reg(v, HV_SYS_REG_TPIDR_EL1, 0xCAFEBABE00001000ULL) == HV_SUCCESS &&
                                  hv_vcpu_get_sys_reg(v, HV_SYS_REG_TPIDR_EL1, &sr_out) == HV_SUCCESS && sr_out == 0xCAFEBABE00001000ULL);
    CHECK("VBAR_EL1 round-trip", hv_vcpu_set_sys_reg(v, HV_SYS_REG_VBAR_EL1, 0x40008000ULL) == HV_SUCCESS &&
                                 hv_vcpu_get_sys_reg(v, HV_SYS_REG_VBAR_EL1, &sr_out) == HV_SUCCESS && sr_out == 0x40008000ULL);
    CHECK("MAIR_EL1 round-trip", hv_vcpu_set_sys_reg(v, HV_SYS_REG_MAIR_EL1, 0x0000000000FF4400ULL) == HV_SUCCESS &&
                                 hv_vcpu_get_sys_reg(v, HV_SYS_REG_MAIR_EL1, &sr_out) == HV_SUCCESS && sr_out == 0x0000000000FF4400ULL);

    hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x540);
    r = hv_vcpu_run(v);
    hv_puts("WFI exit: r="); hv_putx((uint32_t)r); hv_puts(" reason="); hv_putu(e->reason);
    hv_puts(" esr="); hv_putx(e->exception.syndrome); hv_puts("\n");
    CHECK("WFI returns cleanly (EXCEPTION or CANCELED)", r == HV_SUCCESS && (e->reason == HV_EXIT_REASON_EXCEPTION || e->reason == HV_EXIT_REASON_CANCELED));

    static uint64_t g_kick_tsd[64];
    int kick_ok = 1;
    int err = 0;
    uint64_t fn = (uint64_t)(uintptr_t)kick_thread_fn;
    (void)darwin_syscall6(SYS_bsdthread_register, fn, fn, 4096, 0, 0, 0, &err);
    for (int i = 0; i < 20; i++) {
        g_kick_vcpu = v;
        g_kick_delay_us = (uint32_t)(500 + (i * 250));
        __atomic_store_n(&g_kick_done, 0, __ATOMIC_RELEASE);
        hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x800);
        uint8_t *stk = (uint8_t *)map_pages(0x20000, 0);
        err = 0;
        /* PTHREAD_START_CUSTOM = 0x01000000 + valid TSD pointer (matches vmm.c) */
        int64_t rc = darwin_syscall6(SYS_bsdthread_create, fn, 0, (uint64_t)(uintptr_t)(stk + 0x20000), (uint64_t)(uintptr_t)&g_kick_tsd[0], 0x01000000ULL, 0, &err);
        if (err != 0 || rc < 0) { kick_ok = 0; unmap_pages(stk, 0x20000); break; }
        r = hv_vcpu_run(v);
        while (!__atomic_load_n(&g_kick_done, __ATOMIC_ACQUIRE)) __asm__ volatile("yield");
        unmap_pages(stk, 0x20000);
        if (r != HV_SUCCESS || e->reason != HV_EXIT_REASON_CANCELED) { kick_ok = 0; break; }
    }
    CHECK("hv_vcpus_exit 20-round race stress", kick_ok);

    bool masked = false;
    hv_vcpu_set_vtimer_mask(v, false);
    hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x800);
    hv_vcpu_set_sys_reg(v, HV_SYS_REG_CNTV_CVAL_EL0, 0);
    hv_vcpu_set_sys_reg(v, HV_SYS_REG_CNTV_CTL_EL0, 1);
    r = hv_vcpu_run(v);
    hv_vcpu_get_vtimer_mask(v, &masked);
    CHECK("expired timer: VTIMER_ACTIVATED, mask set", r == HV_SUCCESS && e->reason == HV_EXIT_REASON_VTIMER_ACTIVATED && masked);

    hv_vcpu_set_sys_reg(v, HV_SYS_REG_CNTV_CTL_EL0, 0);
    uint64_t frq = counter_hz(), t0 = counter();
    int wrong = 0;
    for (int i = 0; i < 2000; i++) {
        hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 4);
        if (hv_vcpu_run(v) != HV_SUCCESS || e->reason != HV_EXIT_REASON_EXCEPTION) wrong++;
    }
    uint64_t dt_ns = ((counter() - t0) * 1000000000ULL) / (frq ? frq : 24000000ULL) / 2000ULL;
    hv_puts("one run (set PC, enter, HVC, exit): "); hv_putu(dt_ns); hv_puts(" ns, wrong "); hv_putu(wrong); hv_puts("\n");

    CHECK("destroy primary vcpu", hv_vcpu_destroy(v) == HV_SUCCESS);

    *(volatile uint32_t *)data = 0;
    *(volatile uint32_t *)(data + 64) = 0;
    hv_vcpu_t v0 = 0, v1 = 0; hv_vcpu_exit_t *e0 = 0, *e1 = 0;
    CHECK("create v0 & v1", hv_vcpu_create(&v0, &e0, 0) == HV_SUCCESS && hv_vcpu_create(&v1, &e1, 0) == HV_SUCCESS);
    hv_vcpu_set_reg(v0, HV_REG_CPSR, 0x3c5); hv_vcpu_set_reg(v0, HV_REG_X0, IPA_DATA); hv_vcpu_set_reg(v0, HV_REG_X1, 50000); hv_vcpu_set_reg(v0, HV_REG_PC, IPA_CODE + 0x480);
    hv_vcpu_set_reg(v1, HV_REG_CPSR, 0x3c5); hv_vcpu_set_reg(v1, HV_REG_X0, IPA_DATA + 64); hv_vcpu_set_reg(v1, HV_REG_X1, 50000); hv_vcpu_set_reg(v1, HV_REG_PC, IPA_CODE + 0x480);
    CHECK("run v0 & v1", hv_vcpu_run(v0) == HV_SUCCESS && hv_vcpu_run(v1) == HV_SUCCESS);
    CHECK("2-vCPU sum == 100000", (*(volatile uint32_t *)data + *(volatile uint32_t *)(data + 64)) == 100000u);
    CHECK("destroy v0 & v1", hv_vcpu_destroy(v0) == HV_SUCCESS && hv_vcpu_destroy(v1) == HV_SUCCESS);

    CHECK("destroy VM", hv_vm_destroy() == HV_SUCCESS);
    unmap_pages(code, 0x10000); unmap_pages(data, 0x10000); unmap_pages(ro, 0x10000); unmap_pages(mem, 0x10000);

    hv_puts("HVREF V2 RESULT: ");
    hv_puts(g_bad == 0 ? "PASS" : "FAIL");
    hv_puts(" (failures "); hv_putu((uint64_t)g_bad); hv_puts(")\n");
    return g_bad;
}

void start(void) {
    int rc = run_hvref_v2();
    int err = 0;
    (void)darwin_syscall6(SYS_exit, (uint64_t)(rc ? 1 : 0), 0, 0, 0, 0, 0, &err);
    for (;;) {}
}
