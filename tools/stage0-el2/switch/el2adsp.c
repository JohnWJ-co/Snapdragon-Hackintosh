// SPDX-License-Identifier: BSD-3-Clause
/* The UEFI side of adsp_start.h: files, mappings, TrustZone calls. For X1E80100 (addresses as in native-display/X1EAdspPas.h). */
#include <stdint.h>
#include <efi.h>
#include <efilib.h>
#include "arch.h"
#include "adsp_start.h"
#include "el2adsp.h"

#define PAGES(bytes) (((bytes) + 4095) / 4096)
enum {
	SMEM = 0xffe00000u, SMEM_BYTES = 0x200000, IPCC = 0x408000, AOSS = 0xc300000, RSC = 0x17520000, CMD_DB = 0x81c60000u,
	CMD_DB_BYTES = 0x20000, MAIN = 0x87e00000u, MAIN_BYTES = 0x3a00000, TREE = 0x8b800000u, TREE_BYTES = 0x80000,
	MAIN_FILE_MAX = 32 << 20,
};

static struct adsp adsp;
static int prepared;

static int64_t scm(void *ctx, uint32_t cmd, uint32_t args, uint64_t a, uint64_t b, uint64_t c, uint64_t *out)
{
	uint64_t fn, session, tries, busy;

	(void)ctx;
	for (busy = 0;; busy++) {
		fn = qcom_scm_fn(QCOM_SCM_SVC_PIL, cmd);
		session = 0;
		for (tries = 0;; tries++) {
			register uint64_t x0 __asm__("x0") = fn;
			register uint64_t x1 __asm__("x1") = args;
			register uint64_t x2 __asm__("x2") = a;
			register uint64_t x3 __asm__("x3") = b;
			register uint64_t x4 __asm__("x4") = c;
			register uint64_t x5 __asm__("x5") = 0;
			register uint64_t x6 __asm__("x6") = session;
			register uint64_t x7 __asm__("x7") = 0;

			__asm__ volatile("smc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7) : :
					 "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
			fn = x0;
			*out = x1;
			session = x6;
			if ((int64_t)fn != QCOM_SCM_INTERRUPTED || tries >= 100000)
				break;
		}
		if ((int64_t)fn != QCOM_SCM_V2_EBUSY || busy >= 20)
			return (int64_t)fn;
		adsp.delay(NULL, 30000);
	}
}

/* Boot services are gone when most of this runs. */
static void delay(void *ctx, uint32_t us)
{
	uint64_t f, start, now;

	(void)ctx;
	__asm__ volatile("mrs %0, cntfrq_el0\n\tisb\n\tmrs %1, cntvct_el0" : "=r"(f), "=r"(start));
	do
		__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now));
	while (now - start < f * us / 1000000);
}

/* The memory shared with the DSP is mapped uncached (0x44, measured): there a barrier is all it takes. */
static void sync(void *ctx, const volatile void *at, uint64_t bytes)
{
	uint64_t par;

	(void)ctx;
	__asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(at));
	if (!(par & 1) && (par >> 60) && (par >> 56) != 0x44)
		clear_dcache_range((uint64_t)at, bytes);
	__asm__ volatile("dsb sy");
}

/* While UEFI still runs. Slow enough to read, or to film should the machine reset. */
static void tell(void *ctx, const char *text, uint32_t cmd, uint32_t id)
{
	(void)ctx;
	if (text)
		Print(L"  adsp: %a %d/%d\n", text, cmd, id);
	else
		Print(L"        -> %ld, %lx\n", adsp.x0, adsp.x1);
	uefi_call_wrapper(BS->Stall, 1, 400 * 1000);
}

static void copy(void *to, const void *from, uint64_t bytes) { uefi_call_wrapper(BS->CopyMem, 3, to, (void *)from, bytes); }
static void zero(void *to, uint64_t bytes) { uefi_call_wrapper(BS->SetMem, 3, to, bytes, 0); }

/* The firmware's own page tables stay in use: whatever is touched has to be writable in them. */
static int writable(uint64_t start, uint64_t bytes, const char *what)
{
	uint64_t at, par = 0;

	for (at = start & ~4095ull; at < start + bytes; at += 4096) {
		__asm__ volatile("at s1e1w, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(at));
		if ((par & 1) || (par & 0xfffffff000ull) != at) {
			Print(L"  adsp: %a: %lx is not mapped (%lx)\n", what, at, par);
			return 0;
		}
	}
	Print(L"  adsp: %a: %lx mapped, attribute %x\n", what, start, (uint32_t)(par >> 56));
	return 1;
}

/* Nothing of UEFI's or of this program may lie in the DSP's memory. */
static int reserved(uint64_t start, uint64_t bytes)
{
	UINTN count, key, dsize, i;
	UINT32 ver;
	EFI_MEMORY_DESCRIPTOR *map = LibMemoryMap(&count, &key, &dsize, &ver);
	int ok = map != NULL;

	for (i = 0; ok && i < count; i++) {
		EFI_MEMORY_DESCRIPTOR *m = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)map + i * dsize);

		if (m->PhysicalStart < start + bytes && start < m->PhysicalStart + m->NumberOfPages * 4096 &&
		    m->Type != EfiReservedMemoryType && m->Type != EfiMemoryMappedIO) {
			Print(L"  adsp: %lx is used by UEFI (type %d)\n", m->PhysicalStart, m->Type);
			ok = 0;
		}
	}
	if (map)
		FreePool(map);
	return ok;
}

static void *pages(uint64_t bytes)
{
	EFI_PHYSICAL_ADDRESS at = 0;

	return EFI_ERROR(uefi_call_wrapper(BS->AllocatePages, 4, AllocateAnyPages, EfiLoaderData, PAGES(bytes), &at)) ? NULL : (void *)at;
}

static int read_file(EFI_FILE_HANDLE root, const CHAR16 *dir, const CHAR16 *name, uint64_t max, struct adsp_image *i)
{
	EFI_FILE_HANDLE f;
	EFI_FILE_INFO *info;
	CHAR16 path[128];
	UINTN size;
	uint8_t *to;
	int ok = 0;

	if (StrLen(dir) + StrLen(name) + 2 > 128)
		return 0;
	SPrint(path, sizeof(path), L"%s\\%s", dir, name);
	if (EFI_ERROR(uefi_call_wrapper(root->Open, 5, root, &f, path, EFI_FILE_MODE_READ, 0))) {
		Print(L"  adsp: no %s\n", path);
		return 0;
	}
	info = LibFileInfo(f);
	if (info && info->FileSize && info->FileSize <= max && (to = pages(info->FileSize))) {
		size = info->FileSize;
		ok = !EFI_ERROR(uefi_call_wrapper(f->Read, 3, f, &size, to)) && size == info->FileSize;
		i->file = to;
		i->size = size;
	}
	if (info)
		FreePool(info);
	uefi_call_wrapper(f->Close, 1, f);
	if (!ok)
		Print(L"  adsp: cannot read %s\n", path);
	return ok;
}

int el2adsp_prepare(EFI_FILE_HANDLE root, const CHAR16 *dir)
{
	uint32_t *db;
	unsigned n;
	enum adsp_result r;

	Print(L"el2boot: loading the full audio DSP firmware\n");
	adsp.scm = scm;
	adsp.delay = delay;
	adsp.sync = sync;
	adsp.tell = tell;
	adsp.copy = copy;
	adsp.zero = zero;
	adsp.smem = (volatile uint8_t *)(uint64_t)SMEM;
	adsp.smem_bytes = SMEM_BYTES;
	adsp.aoss = (volatile uint32_t *)(uint64_t)AOSS;
	adsp.rsc = (volatile uint32_t *)(uint64_t)RSC;
	adsp.ipcc = (volatile uint32_t *)(uint64_t)IPCC;
	adsp.main.to = (uint8_t *)(uint64_t)MAIN;
	adsp.main.phys = MAIN;
	adsp.main.room = MAIN_BYTES;
	adsp.dtb.to = (uint8_t *)(uint64_t)TREE;
	adsp.dtb.phys = TREE;
	adsp.dtb.room = TREE_BYTES;

	if (!read_file(root, dir, L"adsp_dtbs.elf", TREE_BYTES, &adsp.dtb) || !read_file(root, dir, L"qcadsp8380.mbn", MAIN_FILE_MAX, &adsp.main))
		return 0;
	if (!writable(SMEM, SMEM_BYTES, "shared memory") || !writable(IPCC, 0x1000, "doorbell") || !writable(AOSS, 0x400, "always-on") ||
	    !writable(RSC, 0x3000, "supply votes") || !writable(CMD_DB, CMD_DB_BYTES, "supply names") ||
	    !writable(MAIN, MAIN_BYTES, "firmware memory") || !writable(TREE, TREE_BYTES, "device tree memory") ||
	    !reserved(MAIN, MAIN_BYTES) || !reserved(TREE, TREE_BYTES))
		return 0;
	tell(NULL, "memory is reserved", 0, 0);
	db = pages(CMD_DB_BYTES);
	adsp.main.meta = pages(ADSP_META_MAX);
	adsp.dtb.meta = pages(ADSP_META_MAX);
	if (!db || !adsp.main.meta || !adsp.dtb.meta) {
		Print(L"  adsp: memory\n");
		return 0;
	}
	for (n = 0; n < CMD_DB_BYTES / 4; n++)
		db[n] = ((volatile uint32_t *)(uint64_t)CMD_DB)[n];
	adsp.cmd_db = (uint8_t *)db;
	adsp.cmd_db_bytes = CMD_DB_BYTES;

	r = adsp_prepare(&adsp);
	Print(L"  adsp: %a (x0=%ld x1=%lx lcx=%x/%d lmx=%x/%d)\n", adsp_result_text(r), adsp.x0, adsp.x1, adsp.lcx, adsp.lcx_level,
	      adsp.lmx, adsp.lmx_level);
	adsp.tell = NULL;
	prepared = r == ADSP_OK;
	return prepared;
}

static void (*next)(void);
static void count(void *ctx, const char *text, uint32_t cmd, uint32_t id) { next(); }

/* tick is called for every step: two before the first TrustZone call, then two for each of the four calls of a good run.
 * After ExitBootServices, still in EL1. 0: nothing to do, 1: the full firmware runs, -1: the reduced one still does, -2: none does. */
int el2adsp_switch(void (*tick)(void))
{
	enum adsp_result r;
	uint64_t sp;

	if (!prepared)
		return 0;
	prepared = 0;
	next = tick;
	adsp.tell = count;
	r = adsp_switch(&adsp);
	/* the switch to EL2 drops what is only in the cache */
	__asm__ volatile("mov %0, sp" : "=r"(sp));
	clear_dcache_range((uint64_t)&adsp, sizeof(adsp));
	clear_dcache_range((uint64_t)&prepared, sizeof(prepared));
	clear_dcache_range(sp - 8192, 16384);
	return r == ADSP_OK ? 1 : adsp.lite_stopped ? -2 : -1;
}
