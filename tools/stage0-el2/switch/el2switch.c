// SPDX-License-Identifier: BSD-3-Clause
/* The EL2 switch, adapted from slbounce src/bounce_main.c (Copyright (c) 2024 Nikita Travkin).
 * Replaces that file in our build. What is different, and why:
 *  - The original cleans the cache for every boot-services range. On a Surface Pro 12 that crashed the
 *    firmware before AUTH (franzelverbier/surface-pro-12-linux, EL2-KVM.md). Only the loader's own memory,
 *    ACPI tables and the live stack are cleaned here, page by page, and unmapped pages are skipped.
 *  - The memory map is read again inside the hook, so GetMemoryMap needs no hook.
 *  - Every step paints a block on the right edge of the screen; a failure stays visible for 15 s.
 */
#include <stdint.h>
#include <efi.h>
#include <efilib.h>
#include <libfdt.h>
#include <string.h>
#include "arch.h"
#include "sl.h"
#include "el2adsp.h"

#define MAP_BYTES (128 * 1024)
#define STACK_BYTES (128 * 1024)
enum { WHITE = 0xffffff, BLUE = 0x3060ff, CYAN = 0x00d0d0, YELLOW = 0xffd000, GREEN = 0x00c000, RED = 0xff0000 };

static struct sl_smc_params *smc_data;
static uint64_t pe_data, pe_size, arg_data, arg_size;
static uint32_t *fb;
static uint32_t fb_w, fb_h, fb_stride;
static UINT8 *map;
EFI_EXIT_BOOT_SERVICES real_ExitBootServices;

/* An EL2 device tree has the GPU zap-shader node disabled. */
EFI_STATUS sl_is_allowed_by_fdt(void)
{
	EFI_GUID guid = EFI_DTB_TABLE_GUID;
	const char *status;
	void *dtb;
	int n, off;

	if (EFI_ERROR(LibGetSystemConfigurationTable(&guid, &dtb)) || fdt_check_header(dtb))
		return EFI_UNSUPPORTED;
	off = fdt_node_offset_by_compatible(dtb, 0, "qcom,adreno");
	if (off <= 0 || (off = fdt_subnode_offset(dtb, off, "zap-shader")) <= 0)
		return EFI_UNSUPPORTED;
	status = fdt_getprop(dtb, off, "status", &n);
	return status && n > 0 && !strncmp(status, "disabled", n) ? EFI_SUCCESS : EFI_UNSUPPORTED;
}

static void block(int step, uint32_t colour)
{
	uint32_t x, y, y0 = 40 + step * 100;

	if (!fb || fb_w < 200 || y0 + 80 > fb_h)
		return;
	for (y = y0; y < y0 + 80; y++) {
		for (x = fb_w - 160; x < fb_w - 40; x++)
			((volatile uint32_t *)fb)[y * fb_stride + x] = colour;
		clear_dcache_range((uint64_t)&fb[y * fb_stride + fb_w - 160], 120 * 4);
	}
}

/* One narrow bar more in the row that starts at y0. */
static void bar(uint32_t n, uint32_t y0)
{
	uint32_t x, y, x0 = fb_w - 160 + n * 10;

	if (!fb || fb_w < 200 || fb_h < y0 + 50 || x0 + 7 > fb_w)
		return;
	for (y = y0; y < y0 + 40; y++) {
		for (x = x0; x < x0 + 7; x++)
			((volatile uint32_t *)fb)[y * fb_stride + x] = WHITE;
		clear_dcache_range((uint64_t)&fb[y * fb_stride + x0], 7 * 4);
	}
}

static void tick(void)
{
	static uint32_t n;

	bar(n++, 730);				/* below the block of step 6 */
}

static void cdsp_tick(void)
{
	static uint32_t n;

	bar(n++, 780);				/* above the block of step 8 */
}

static void fail_reboot(int step)
{
	uint64_t f, t0, t;

	block(step, RED);
	__asm__ volatile("mrs %0, cntfrq_el0\n\tisb\n\tmrs %1, cntvct_el0" : "=r"(f), "=r"(t0));
	do
		__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(t));
	while (t - t0 < 15 * f);
	psci_reboot();
	for (;;) ;
}

static void clean_mapped(uint64_t start, uint64_t end)
{
	uint64_t par;

	for (start &= ~4095ull; start < end; start += 4096) {
		__asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1" : "=r"(par) : "r"(start));
		if (!(par & 1))
			clear_dcache_range(start, 4096);
	}
}

static EFI_STATUS clean_loader_memory(void)
{
	UINTN size = MAP_BYTES, key, dsize = 0, i;
	UINT32 ver;
	uint64_t sp;
	EFI_STATUS st = uefi_call_wrapper(BS->GetMemoryMap, 5, &size, (EFI_MEMORY_DESCRIPTOR *)map, &key, &dsize, &ver);

	if (EFI_ERROR(st) || dsize < sizeof(EFI_MEMORY_DESCRIPTOR))
		return EFI_ERROR(st) ? st : EFI_LOAD_ERROR;
	__asm__ volatile("mov %0, sp" : "=r"(sp));
	for (i = 0; i < size / dsize; i++) {
		EFI_MEMORY_DESCRIPTOR *m = (EFI_MEMORY_DESCRIPTOR *)(map + i * dsize);
		uint64_t start = m->PhysicalStart, end = start + m->NumberOfPages * 4096;

		if (m->Type == EfiLoaderCode || m->Type == EfiLoaderData || m->Type == EfiACPIReclaimMemory)
			clean_mapped(start, end);
		else if (sp >= start && sp < end)
			clean_mapped(sp, end - sp > STACK_BYTES ? sp + STACK_BYTES : end);
	}
	return EFI_SUCCESS;
}

static EFI_STATUS sl_ExitBootServices(EFI_HANDLE image, UINTN key)
{
	EFI_STATUS st;
	int adsp, cdsp;

	block(0, WHITE);			/* 1: the kernel is leaving UEFI */
	st = clean_loader_memory();
	if (EFI_ERROR(st))
		return st;			/* still in UEFI, nothing switched */
	block(1, BLUE);				/* 2: cache cleaned */
	st = uefi_call_wrapper(real_ExitBootServices, 2, image, key);
	if (EFI_ERROR(st))
		return st;			/* stale key: the kernel asks again */
	block(2, CYAN);				/* 3: out of UEFI */
	adsp = el2adsp_switch(tick);
	if (adsp)				/* 7: the audio DSP: full firmware, UEFI's, none */
		block(6, adsp == 1 ? GREEN : adsp == -1 ? YELLOW : RED);
	cdsp = el2cdsp_switch(cdsp_tick);
	if (cdsp)				/* 8: the compute DSP (NPU): runs, does not */
		block(8, cdsp == 1 ? GREEN : RED);
	if (sl_smc(smc_data, SL_CMD_AUTH, pe_data, pe_size, arg_data, arg_size))
		fail_reboot(3);
	block(3, YELLOW);			/* 4: AUTH accepted */
	if (tb_setjmp(tb_jmp_buf) == 0) {
		uint64_t sp;

		__asm__ volatile("mov %0, sp" : "=r"(sp));
		clear_dcache_range((uint64_t)tb_jmp_buf, 8 * 21);
		clear_dcache_range(sp, 4096);
		sl_smc(smc_data, SL_CMD_LAUNCH, pe_data, pe_size, arg_data, arg_size);
		fail_reboot(4);			/* a launch that works comes back through tb_setjmp */
	}
	block(4, GREEN);			/* 5: back, now in EL2 */
	return EFI_SUCCESS;
}

EFI_STATUS sl_install(EFI_FILE_HANDLE tcblaunch)
{
	EFI_GUID guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
	EFI_GRAPHICS_OUTPUT_PROTOCOL *gop = NULL;
	EFI_STATUS st = sl_create_data(tcblaunch, &smc_data, &pe_data, &pe_size, &arg_data, &arg_size);

	if (EFI_ERROR(st))
		return st;
	if (sl_smc(smc_data, SL_CMD_IS_AVAILABLE, pe_data, pe_size, arg_data, arg_size)) {
		Print(L"This device does not support Secure-Launch.\n");
		return EFI_UNSUPPORTED;
	}
	map = AllocatePool(MAP_BYTES);
	if (!map)
		return EFI_OUT_OF_RESOURCES;
	if (!EFI_ERROR(uefi_call_wrapper(BS->LocateProtocol, 3, &guid, NULL, (void **)&gop)) && gop && gop->Mode &&
	    gop->Mode->Info->PixelFormat <= PixelBlueGreenRedReserved8BitPerColor) {
		fb = (uint32_t *)gop->Mode->FrameBufferBase;
		fb_w = gop->Mode->Info->HorizontalResolution;
		fb_h = gop->Mode->Info->VerticalResolution;
		fb_stride = gop->Mode->Info->PixelsPerScanLine;
	}
	real_ExitBootServices = BS->ExitBootServices;
	BS->ExitBootServices = sl_ExitBootServices;
	return EFI_SUCCESS;
}
