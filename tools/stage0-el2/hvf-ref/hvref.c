/* Comprehensive reference suite for our clean-room Hypervisor.h library (libx1ehv).
 * Uses Apple's PUBLIC Hypervisor.framework API ONLY.
 * Run on a real Apple Silicon Mac first to capture the golden baseline, then compile
 * the exact same source against libx1ehv on our EL1/EL2 target/QEMU and compare.
 * Touches no files and no network.
 */
#include <Hypervisor/Hypervisor.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define IPA_CODE  0x40000000ULL
#define IPA_DATA  0x40100000ULL
#define IPA_RO    0x40200000ULL
#define IPA_GICD  0x08000000ULL
#define IPA_GICR  0x080A0000ULL

static int bad;
#define CHECK(name, cond) do { \
	int ok_ = (cond); \
	if (!ok_) bad++; \
	printf("%-4s %s\n", ok_ ? "ok" : "FAIL", name); \
} while (0)

/* +0x000: mov x0, #42; hvc #1; mov x1, #0x09000000; str w0, [x1]; b . */
static const uint32_t guest_basic[] = {
	0xD2800540, /* mov x0, #42          */
	0xD4000022, /* hvc #1               */
	0xD2A12001, /* mov x1, #0x09000000  */
	0xB9000020, /* str w0, [x1]         */
	0x17FFFFFD, /* b back               */
};
/* +0x400: str w1, [x0]; hvc #2  (memory write test for unmap/protect) */
static const uint32_t guest_store[] = {
	0xB9000001, /* str w1, [x0]         */
	0xD4000042, /* hvc #2               */
};
/* +0x440: ldr w2, [x0]; hvc #3  (memory read test for unmap) */
static const uint32_t guest_load[] = {
	0xB9400002, /* ldr w2, [x0]         */
	0xD4000062, /* hvc #3               */
};
/* +0x480: counter loop: x0=addr, x1=count; plain ldr/add/str then hvc #4 (works with MMU off) */
static const uint32_t guest_atomic[] = {
	0xB9400002, /* ldr  w2, [x0]        */
	0x11000442, /* add  w2, w2, #1      */
	0xB9000002, /* str  w2, [x0]        */
	0xF1000421, /* subs x1, x1, #1      */
	0x54FFFF81, /* b.ne -16             */
	0xD4000082, /* hvc #4               */
};
/* +0x500: SIMD q0/q1 test: add v2.4s, v0.4s, v1.4s; hvc #5 */
static const uint32_t guest_simd[] = {
	0x4EA18402, /* add v2.4s, v0.4s, v1.4s */
	0xD40000A2, /* hvc #5               */
};
/* +0x540: WFI; hvc #6 */
static const uint32_t guest_wfi[] = {
	0xD503207F, /* wfi                  */
	0xD40000C2, /* hvc #6               */
};
/* +0x800: spin forever */
static const uint32_t guest_spin[] = {
	0x14000000, /* b .                  */
};

struct kick_arg { hv_vcpu_t v; useconds_t delay_us; };
static void *kick_fn(void *p) {
	struct kick_arg *a = (struct kick_arg *)p;
	if (a->delay_us) usleep(a->delay_us);
	hv_vcpus_exit(&a->v, 1);
	return NULL;
}

struct mp_arg { uint64_t ipa_cnt; int iters; int ok; uint64_t mpidr; uint64_t id; };
static void *mp_worker(void *p) {
	struct mp_arg *a = (struct mp_arg *)p;
	hv_vcpu_t v; hv_vcpu_exit_t *e;
	if (hv_vcpu_create(&v, &e, NULL) != HV_SUCCESS) return NULL;
	hv_vcpu_set_sys_reg(v, HV_SYS_REG_MPIDR_EL1, 0x80000000ULL | a->id);
	hv_vcpu_get_sys_reg(v, HV_SYS_REG_MPIDR_EL1, &a->mpidr);
	hv_vcpu_set_reg(v, HV_REG_CPSR, 0x3c5);
	hv_vcpu_set_reg(v, HV_REG_X0, a->ipa_cnt);
	hv_vcpu_set_reg(v, HV_REG_X1, (uint64_t)a->iters);
	hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x480);
	hv_return_t r = hv_vcpu_run(v);
	printf("  mp worker %llu exit: r=0x%x reason=%u esr=0x%llx ipa=0x%llx\n",
	       (unsigned long long)a->id, (unsigned)r, e->reason, e->exception.syndrome, e->exception.physical_address);
	a->ok = (r == HV_SUCCESS && e->reason == HV_EXIT_REASON_EXCEPTION &&
	         (e->exception.syndrome >> 26) == 0x16 && (e->exception.syndrome & 0xffff) == 4);
	hv_vcpu_destroy(v);
	return NULL;
}

static void test_invalid_params(void) {
	printf("-- invalid params matrix\n");
	hv_vcpu_t bad_v = 9999;
	uint64_t val = 0;
	hv_return_t r;

	/* No VM created yet */
	r = hv_vm_map((void *)0x10000000, IPA_CODE, 0x4000, HV_MEMORY_READ);
	printf("map without VM: 0x%x\n", (unsigned)r);
	CHECK("map without VM fails", r != HV_SUCCESS);

	r = hv_vm_destroy();
	printf("destroy without VM: 0x%x\n", (unsigned)r);
	CHECK("destroy without VM fails", r != HV_SUCCESS);

	hv_vm_config_t cfg = hv_vm_config_create();
	hv_vm_config_set_ipa_granule(cfg, HV_IPA_GRANULE_4KB);
	CHECK("create VM for param tests", hv_vm_create(cfg) == HV_SUCCESS);

	r = hv_vm_create(cfg);
	printf("double hv_vm_create: 0x%x\n", (unsigned)r);
	CHECK("double hv_vm_create returns BUSY/err", r == HV_BUSY || r != HV_SUCCESS);

	uint8_t *mem = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	r = hv_vm_map(mem, IPA_CODE + 1, 0x1000, HV_MEMORY_READ);
	printf("unaligned IPA map: 0x%x\n", (unsigned)r);
	CHECK("unaligned IPA map returns BAD_ARGUMENT", r == HV_BAD_ARGUMENT);

	r = hv_vm_map(mem, IPA_CODE, 0, HV_MEMORY_READ);
	printf("zero-size map: 0x%x\n", (unsigned)r);
	CHECK("zero-size map fails", r != HV_SUCCESS);

	r = hv_vm_map(mem, IPA_CODE, 0x1001, HV_MEMORY_READ);
	printf("unaligned size map: 0x%x\n", (unsigned)r);
	CHECK("unaligned size map returns BAD_ARGUMENT", r == HV_BAD_ARGUMENT);

	r = hv_vcpu_get_reg(bad_v, HV_REG_X0, &val);
	printf("get_reg bad vcpu: 0x%x\n", (unsigned)r);
	CHECK("get_reg bad vcpu fails", r != HV_SUCCESS);

	hv_vcpu_t v; hv_vcpu_exit_t *e;
	CHECK("vcpu create for bad reg", hv_vcpu_create(&v, &e, NULL) == HV_SUCCESS);
	r = hv_vcpu_get_reg(v, (hv_reg_t)0xDEAD, &val);
	printf("get_reg bad reg id: 0x%x\n", (unsigned)r);
	CHECK("get_reg bad reg id returns BAD_ARGUMENT", r == HV_BAD_ARGUMENT);
	r = hv_vcpu_get_sys_reg(v, (hv_sys_reg_t)0x1234, &val);
	printf("get_sys_reg bad id: 0x%x\n", (unsigned)r);
	CHECK("get_sys_reg bad id fails", r != HV_SUCCESS);
	CHECK("vcpu destroy after bad reg", hv_vcpu_destroy(v) == HV_SUCCESS);
	CHECK("vm destroy after param tests", hv_vm_destroy() == HV_SUCCESS);
	munmap(mem, 0x10000);
}

static void test_create_destroy_loop(void) {
	printf("-- create/destroy loop (8 rounds)\n");
	hv_vm_config_t cfg = hv_vm_config_create();
	hv_vm_config_set_ipa_granule(cfg, HV_IPA_GRANULE_4KB);
	uint8_t *mem = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	memcpy(mem, guest_basic, sizeof(guest_basic));
	int ok = 1;
	for (int i = 0; i < 8; i++) {
		hv_vcpu_t v; hv_vcpu_exit_t *e; uint64_t x0 = 0;
		if (hv_vm_create(cfg) != HV_SUCCESS) { ok = 0; break; }
		if (hv_vm_map(mem, IPA_CODE, 0x4000, HV_MEMORY_READ | HV_MEMORY_EXEC) != HV_SUCCESS) { ok = 0; break; }
		if (hv_vcpu_create(&v, &e, NULL) != HV_SUCCESS) { ok = 0; break; }
		hv_vcpu_set_reg(v, HV_REG_CPSR, 0x3c5);
		hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE);
		if (hv_vcpu_run(v) != HV_SUCCESS || e->reason != HV_EXIT_REASON_EXCEPTION) { ok = 0; break; }
		hv_vcpu_get_reg(v, HV_REG_X0, &x0);
		if (x0 != 42) { ok = 0; break; }
		if (hv_vcpu_destroy(v) != HV_SUCCESS || hv_vm_destroy() != HV_SUCCESS) { ok = 0; break; }
	}
	munmap(mem, 0x10000);
	CHECK("8x VM create/map/run/destroy loop", ok);
}

static void test_gic_basic(void) {
	printf("-- hv_gic basic flow\n");
	hv_vm_config_t cfg = hv_vm_config_create();
	hv_vm_config_set_ipa_granule(cfg, HV_IPA_GRANULE_4KB);
	if (hv_vm_create(cfg) != HV_SUCCESS) {
		CHECK("gic: vm create", 0);
		return;
	}
	size_t dsz = 0, rsz = 0, rregsz = 0, dalign = 0, ralign = 0;
	uint32_t spi_base = 0, spi_cnt = 0, vt_id = 0;
	hv_return_t pr = hv_gic_get_distributor_size(&dsz);
	hv_gic_get_redistributor_size(&rsz);
	hv_gic_get_redistributor_region_size(&rregsz);
	hv_gic_get_distributor_base_alignment(&dalign);
	hv_gic_get_redistributor_base_alignment(&ralign);
	hv_gic_get_spi_interrupt_range(&spi_base, &spi_cnt);
	hv_gic_get_intid(HV_GIC_INT_EL1_VIRTUAL_TIMER, &vt_id);
	printf("gic params: r=0x%x dist=0x%zx(align 0x%zx) redist=0x%zx(region 0x%zx align 0x%zx) spi=%u+%u vtimer=%u\n",
	       (unsigned)pr, dsz, dalign, rsz, rregsz, ralign, spi_base, spi_cnt, vt_id);
	CHECK("gic params valid", pr == HV_SUCCESS && dsz > 0 && rsz > 0 && vt_id == 27);

	hv_gic_config_t gcfg = hv_gic_config_create();
	hv_return_t r1 = hv_gic_config_set_distributor_base(gcfg, IPA_GICD);
	hv_return_t r2 = hv_gic_config_set_redistributor_base(gcfg, IPA_GICR);
	hv_return_t r3 = hv_gic_create(gcfg);
	printf("hv_gic_create: dist=0x%x redist=0x%x create=0x%x\n", (unsigned)r1, (unsigned)r2, (unsigned)r3);
	CHECK("hv_gic_create", r1 == HV_SUCCESS && r2 == HV_SUCCESS && r3 == HV_SUCCESS);
	if (r3 == HV_SUCCESS) {
		uint64_t typer = 0;
		hv_return_t gr = hv_gic_get_distributor_reg(HV_GIC_DISTRIBUTOR_REG_GICD_TYPER, &typer);
		printf("GICD_TYPER: r=0x%x val=0x%llx\n", (unsigned)gr, (unsigned long long)typer);
		CHECK("hv_gic_get_distributor_reg(TYPER)", gr == HV_SUCCESS && typer != 0);
		hv_return_t sr = hv_gic_set_spi(spi_base, true);
		hv_return_t cr = hv_gic_set_spi(spi_base, false);
		printf("hv_gic_set_spi(%u): assert=0x%x clear=0x%x\n", spi_base, (unsigned)sr, (unsigned)cr);
		CHECK("hv_gic_set_spi assert/clear", sr == HV_SUCCESS && cr == HV_SUCCESS);
	}
	CHECK("gic: vm destroy", hv_vm_destroy() == HV_SUCCESS);
}

static int run_granule(hv_ipa_granule_t want, const char *label, size_t unit) {
	hv_vm_config_t cfg = hv_vm_config_create();
	hv_return_t r = hv_vm_config_set_ipa_granule(cfg, want);
	printf("== %s: set_ipa_granule 0x%x\n", label, (unsigned)r);
	if (r != HV_SUCCESS) return -1;
	r = hv_vm_create(cfg);
	printf("hv_vm_create 0x%x\n", (unsigned)r);
	if (r != HV_SUCCESS) { bad++; return -1; }

	uint8_t *code = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	uint8_t *data = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	uint8_t *ro   = mmap(NULL, 0x10000, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
	memcpy(code, guest_basic, sizeof(guest_basic));
	memcpy(code + 0x400, guest_store, sizeof(guest_store));
	memcpy(code + 0x440, guest_load, sizeof(guest_load));
	memcpy(code + 0x480, guest_atomic, sizeof(guest_atomic));
	memcpy(code + 0x500, guest_simd, sizeof(guest_simd));
	memcpy(code + 0x540, guest_wfi, sizeof(guest_wfi));
	memcpy(code + 0x800, guest_spin, sizeof(guest_spin));

	/* Multi-segment map */
	CHECK("map code (RX)", hv_vm_map(code, IPA_CODE, unit, HV_MEMORY_READ | HV_MEMORY_EXEC) == HV_SUCCESS);
	CHECK("map data (RW)", hv_vm_map(data, IPA_DATA, unit, HV_MEMORY_READ | HV_MEMORY_WRITE) == HV_SUCCESS);
	CHECK("map ro   (R)",  hv_vm_map(ro,   IPA_RO,   unit, HV_MEMORY_READ) == HV_SUCCESS);

	hv_vcpu_t v; hv_vcpu_exit_t *e; uint64_t x, pc;
	CHECK("hv_vcpu_create", hv_vcpu_create(&v, &e, NULL) == HV_SUCCESS);
	hv_vcpu_set_reg(v, HV_REG_CPSR, 0x3c5);
	hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE);

	/* HVC + MMIO */
	CHECK("run to HVC", hv_vcpu_run(v) == HV_SUCCESS && e->reason == HV_EXIT_REASON_EXCEPTION);
	hv_vcpu_get_reg(v, HV_REG_X0, &x); hv_vcpu_get_reg(v, HV_REG_PC, &pc);
	printf("HVC exit: syndrome 0x%llx x0 %llu pc +0x%llx\n", e->exception.syndrome, x, pc - IPA_CODE);
	CHECK("HVC: EC 0x16, imm 1, PC after it", (e->exception.syndrome >> 26) == 0x16 && (e->exception.syndrome & 0xffff) == 1 && x == 42 && pc == IPA_CODE + 8);

	CHECK("run to MMIO", hv_vcpu_run(v) == HV_SUCCESS && e->reason == HV_EXIT_REASON_EXCEPTION);
	hv_vcpu_get_reg(v, HV_REG_PC, &pc);
	printf("MMIO exit: syndrome 0x%llx ipa 0x%llx pc +0x%llx\n", e->exception.syndrome, e->exception.physical_address, pc - IPA_CODE);
	CHECK("MMIO: EC 0x24, ISV, address, PC on it", (e->exception.syndrome >> 26) == 0x24 && ((e->exception.syndrome >> 24) & 1) && e->exception.physical_address == 0x09000000 && pc == IPA_CODE + 12);

	/* Protect: write to RO -> data abort; protect RO->RW -> write succeeds */
	hv_vcpu_set_reg(v, HV_REG_X0, IPA_RO);
	hv_vcpu_set_reg(v, HV_REG_X1, 0x12345678);
	hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x400);
	r = hv_vcpu_run(v);
	printf("write RO exit: reason=%u esr=0x%llx ipa=0x%llx\n", e->reason, e->exception.syndrome, e->exception.physical_address);
	CHECK("write RO triggers EC 0x24 abort", r == HV_SUCCESS && e->reason == HV_EXIT_REASON_EXCEPTION && (e->exception.syndrome >> 26) == 0x24 && e->exception.physical_address == IPA_RO);
	CHECK("hv_vm_protect RO->RW", hv_vm_protect(IPA_RO, unit, HV_MEMORY_READ | HV_MEMORY_WRITE) == HV_SUCCESS);
	hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x400);
	r = hv_vcpu_run(v);
	CHECK("write after RO->RW succeeds", r == HV_SUCCESS && (e->exception.syndrome >> 26) == 0x16 && *(uint32_t *)ro == 0x12345678);

	/* Unmap: load from unmapped IPA -> data abort */
	CHECK("hv_vm_unmap RO", hv_vm_unmap(IPA_RO, unit) == HV_SUCCESS);
	hv_vcpu_set_reg(v, HV_REG_X0, IPA_RO);
	hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x440);
	r = hv_vcpu_run(v);
	printf("load unmapped exit: reason=%u esr=0x%llx ipa=0x%llx\n", e->reason, e->exception.syndrome, e->exception.physical_address);
	CHECK("load unmapped triggers EC 0x24 abort", r == HV_SUCCESS && e->reason == HV_EXIT_REASON_EXCEPTION && (e->exception.syndrome >> 26) == 0x24 && e->exception.physical_address == IPA_RO);

	/* SIMD q0 + q1 -> q2 (enable CPACR_EL1.FPEN=0b11 first!) */
	hv_vcpu_set_sys_reg(v, HV_SYS_REG_CPACR_EL1, 0x300000ULL);
	hv_simd_fp_uchar16_t q0, q1, q2;
	uint32_t w0[4] = { 1, 2, 3, 4 }, w1[4] = { 10, 20, 30, 40 }, w2[4] = { 0 };
	memcpy(&q0, w0, 16); memcpy(&q1, w1, 16);
	CHECK("set q0/q1", hv_vcpu_set_simd_fp_reg(v, HV_SIMD_FP_REG_Q0, q0) == HV_SUCCESS &&
	                   hv_vcpu_set_simd_fp_reg(v, HV_SIMD_FP_REG_Q1, q1) == HV_SUCCESS);
	hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x500);
	r = hv_vcpu_run(v);
	printf("SIMD exit: r=0x%x reason=%u esr=0x%llx\n", (unsigned)r, e->reason, e->exception.syndrome);
	CHECK("SIMD run to HVC #5", r == HV_SUCCESS && (e->exception.syndrome >> 26) == 0x16 && (e->exception.syndrome & 0xffff) == 5);
	CHECK("get q2", hv_vcpu_get_simd_fp_reg(v, HV_SIMD_FP_REG_Q2, &q2) == HV_SUCCESS);
	memcpy(w2, &q2, 16);
	CHECK("SIMD q2 == {11,22,33,44}", w2[0] == 11 && w2[1] == 22 && w2[2] == 33 && w2[3] == 44);

	/* Sys regs round-trip */
	uint64_t sr_in = 0x123456789ABCDEF0ULL, sr_out = 0;
	CHECK("TPIDR_EL0 round-trip", hv_vcpu_set_sys_reg(v, HV_SYS_REG_TPIDR_EL0, sr_in) == HV_SUCCESS &&
	                              hv_vcpu_get_sys_reg(v, HV_SYS_REG_TPIDR_EL0, &sr_out) == HV_SUCCESS && sr_out == sr_in);
	CHECK("TPIDR_EL1 round-trip", hv_vcpu_set_sys_reg(v, HV_SYS_REG_TPIDR_EL1, 0xCAFEBABE00001000ULL) == HV_SUCCESS &&
	                              hv_vcpu_get_sys_reg(v, HV_SYS_REG_TPIDR_EL1, &sr_out) == HV_SUCCESS && sr_out == 0xCAFEBABE00001000ULL);
	CHECK("VBAR_EL1 round-trip", hv_vcpu_set_sys_reg(v, HV_SYS_REG_VBAR_EL1, 0x40008000ULL) == HV_SUCCESS &&
	                             hv_vcpu_get_sys_reg(v, HV_SYS_REG_VBAR_EL1, &sr_out) == HV_SUCCESS && sr_out == 0x40008000ULL);
	CHECK("MAIR_EL1 round-trip", hv_vcpu_set_sys_reg(v, HV_SYS_REG_MAIR_EL1, 0x0000000000FF4400ULL) == HV_SUCCESS &&
	                             hv_vcpu_get_sys_reg(v, HV_SYS_REG_MAIR_EL1, &sr_out) == HV_SUCCESS && sr_out == 0x0000000000FF4400ULL);

	/* WFI behavior: kick if it stays inside WFI */
	{
		pthread_t t;
		struct kick_arg ka = { v, 20000 };
		hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x540);
		pthread_create(&t, NULL, kick_fn, &ka);
		r = hv_vcpu_run(v);
		pthread_join(t, NULL);
		printf("WFI exit: r=0x%x reason=%u esr=0x%llx\n", (unsigned)r, e->reason, e->exception.syndrome);
		CHECK("WFI returns cleanly (EXCEPTION or CANCELED)", r == HV_SUCCESS && (e->reason == HV_EXIT_REASON_EXCEPTION || e->reason == HV_EXIT_REASON_CANCELED));
	}

	/* hv_vcpus_exit kick race stress (50 rounds) */
	{
		int kick_ok = 1;
		for (int i = 0; i < 50; i++) {
			pthread_t t;
			struct kick_arg ka = { v, (useconds_t)((i * 37) % 1000) };
			hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x800);
			pthread_create(&t, NULL, kick_fn, &ka);
			r = hv_vcpu_run(v);
			pthread_join(t, NULL);
			if (r != HV_SUCCESS || e->reason != HV_EXIT_REASON_CANCELED) { kick_ok = 0; break; }
		}
		CHECK("hv_vcpus_exit 50-round race stress", kick_ok);
	}

	/* Virtual timer (clear prior WFI/cancel state first!) */
	bool m = false;
	hv_vcpu_set_vtimer_mask(v, false);
	hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 0x800);
	hv_vcpu_set_sys_reg(v, HV_SYS_REG_CNTV_CVAL_EL0, 0);
	hv_vcpu_set_sys_reg(v, HV_SYS_REG_CNTV_CTL_EL0, 1);
	for (int tr = 0; tr < 3; tr++) {
		r = hv_vcpu_run(v);
		if (e->reason == HV_EXIT_REASON_VTIMER_ACTIVATED) break;
	}
	hv_vcpu_get_vtimer_mask(v, &m);
	printf("vtimer exit: r=0x%x reason=%u mask=%d\n", (unsigned)r, e->reason, m);
	CHECK("expired timer: VTIMER_ACTIVATED, mask set", r == HV_SUCCESS && e->reason == HV_EXIT_REASON_VTIMER_ACTIVATED && m);

	/* Exit latency benchmark */
	hv_vcpu_set_sys_reg(v, HV_SYS_REG_CNTV_CTL_EL0, 0);
	mach_timebase_info_data_t tb; mach_timebase_info(&tb);
	uint64_t t0 = mach_absolute_time(); int n = 100000, wrong = 0;
	for (int i = 0; i < n; i++) {
		hv_vcpu_set_reg(v, HV_REG_PC, IPA_CODE + 4);
		if (hv_vcpu_run(v) != HV_SUCCESS || e->reason != HV_EXIT_REASON_EXCEPTION) wrong++;
	}
	printf("one run (set PC, enter, HVC, exit): %.0f ns, wrong %d\n",
	       (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / n, wrong);

	CHECK("destroy primary vcpu", hv_vcpu_destroy(v) == HV_SUCCESS);

	/* 2-vCPU concurrent shared atomic counter (note: ldxr/stxr require MMU+cache on AppleHV;
	 * test separate-slot writes + store barrier with MMU off? Wait: check with SCTLR_EL1.M=0 and plain add/str!) */
	uint32_t *slot0 = (uint32_t *)data;
	uint32_t *slot1 = (uint32_t *)(data + 64);
	*slot0 = 0; *slot1 = 0;
	struct mp_arg a0 = { IPA_DATA, 50000, 0, 0, 0 }, a1 = { IPA_DATA + 64, 50000, 0, 0, 1 };
	pthread_t th0, th1;
	pthread_create(&th0, NULL, mp_worker, &a0);
	pthread_create(&th1, NULL, mp_worker, &a1);
	pthread_join(th0, NULL); pthread_join(th1, NULL);
	printf("2-vCPU counters: slot0=%u slot1=%u (mpidr 0x%llx / 0x%llx)\n",
	       *slot0, *slot1, (unsigned long long)a0.mpidr, (unsigned long long)a1.mpidr);
	CHECK("2-vCPU concurrent sum == 100000", a0.ok && a1.ok && (*slot0 + *slot1) == 100000u);

	CHECK("destroy VM", hv_vm_destroy() == HV_SUCCESS);
	munmap(code, 0x10000); munmap(data, 0x10000); munmap(ro, 0x10000);
	return 0;
}

int main(void) {
	hv_ipa_granule_t g = 99; uint32_t n = 0, ipa = 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	hv_vm_config_get_default_ipa_granule(&g);
	hv_vm_get_max_vcpu_count(&n);
	hv_vm_config_get_max_ipa_size(&ipa);
	printf("host page %d, default granule %s, max vCPUs %u, max IPA bits %u\n",
	       getpagesize(), g == HV_IPA_GRANULE_4KB ? "4K" : g == HV_IPA_GRANULE_16KB ? "16K" : "?", n, ipa);
	test_invalid_params();
	test_create_destroy_loop();
	test_gic_basic();
	int b = run_granule(HV_IPA_GRANULE_4KB, "4K granule", 0x1000);
	int a = run_granule(HV_IPA_GRANULE_16KB, "16K granule", 0x4000);
	printf("HVREF V2 RESULT: %s (4K %s, 16K %s, failures %d)\n",
	       !bad && !b ? "PASS" : "FAIL", b ? "not run" : "run", a ? "unsupported/not run" : "run", bad);
	return bad || b;
}
