// SPDX-License-Identifier: BSD-3-Clause
/* Boots one Linux kernel in EL2. Built with slbounce's sources (Copyright (c) 2024 Nikita Travkin).
 *
 * slbounce.efi is meant to be loaded as a driver, which would hook ExitBootServices for every menu
 * entry, macOS included. This program installs the same hook only for the kernel it starts itself.
 *
 * Load options: el2boot.efi [adsp=<directory> | dsp=<directory>] <tcblaunch path> <kernel path> [kernel command line...]
 * With adsp=, the full audio DSP firmware in that directory replaces UEFI's reduced one before the switch. If that cannot be prepared,
 * the reduced one stays and the kernel starts all the same.
 * dsp= does that and also starts the compute DSP (the NPU), which nothing can start later; without it the NPU stays off.
 */
#include <efi.h>
#include <efilib.h>
#include <sysreg/currentel.h>
#include "util.h"
#include "el2adsp.h"

EFI_STATUS sl_install(EFI_FILE_HANDLE tcblaunch);
EFI_STATUS sl_is_allowed_by_fdt(void);
extern EFI_EXIT_BOOT_SERVICES real_ExitBootServices;

static CHAR16 *word(CHAR16 **p)
{
	CHAR16 *s = *p, *e;
	while (*s == L' ') s++;
	for (e = s; *e && *e != L' '; e++) ;
	if (*e) *e++ = 0;
	*p = e;
	return s;
}

static EFI_STATUS fail(const CHAR16 *what, EFI_STATUS st)
{
	Print(L"el2boot: %s: %r\nNothing was switched. Back to the menu in 10 s.\n", what, st);
	uefi_call_wrapper(BS->Stall, 1, 10 * 1000 * 1000);
	return st ? st : EFI_LOAD_ERROR;
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab)
{
	EFI_LOADED_IMAGE *self, *child;
	EFI_HANDLE kernel = NULL;
	EFI_DEVICE_PATH *path;
	EFI_FILE_HANDLE root, file;
	CHAR16 *opts, *tcb, *kpath, *cmdline, *adsp = NULL, *cdsp = NULL;
	EFI_STATUS st;

	InitializeLib(image, systab);
	Print(L"el2boot: running in EL%d\n", (int)read_currentel().el);
	if (read_currentel().el != 1)
		return fail(L"not in EL1", EFI_UNSUPPORTED);

	st = uefi_call_wrapper(BS->HandleProtocol, 3, image, &LoadedImageProtocol, (void **)&self);
	if (EFI_ERROR(st))
		return fail(L"loaded image", st);
	if (!self->LoadOptions || self->LoadOptionsSize < 4)
		return fail(L"no load options", EFI_INVALID_PARAMETER);
	opts = AllocateZeroPool(self->LoadOptionsSize + 2);
	if (!opts)
		return fail(L"memory", EFI_OUT_OF_RESOURCES);
	CopyMem(opts, self->LoadOptions, self->LoadOptionsSize);
	word(&opts);
	tcb = word(&opts);
	if (!StrnCmp(tcb, L"adsp=", 5)) {
		adsp = tcb + 5;
		tcb = word(&opts);
	} else if (!StrnCmp(tcb, L"dsp=", 4)) {
		adsp = cdsp = tcb + 4;
		tcb = word(&opts);
	}
	kpath = word(&opts);
	cmdline = opts;
	Print(L"  tcblaunch: %s\n  kernel:    %s\n  options:   %s\n", tcb, kpath, cmdline);
	if (!*tcb || !*kpath)
		return fail(L"missing arguments", EFI_INVALID_PARAMETER);

	/* Refuse a device tree that was not prepared for EL2 (or none at all). */
	st = sl_is_allowed_by_fdt();
	if (EFI_ERROR(st))
		return fail(L"device tree is not an EL2 one", st);

	root = LibOpenRoot(self->DeviceHandle);
	if (!root)
		return fail(L"volume", EFI_NOT_FOUND);
	st = uefi_call_wrapper(root->Open, 5, root, &file, tcb, EFI_FILE_MODE_READ, 0);
	if (EFI_ERROR(st))
		return fail(L"open tcblaunch", st);

	path = FileDevicePath(self->DeviceHandle, kpath);
	st = uefi_call_wrapper(BS->LoadImage, 6, FALSE, image, path, NULL, 0, &kernel);
	if (EFI_ERROR(st))
		return fail(L"load kernel", st);
	st = uefi_call_wrapper(BS->HandleProtocol, 3, kernel, &LoadedImageProtocol, (void **)&child);
	if (EFI_ERROR(st))
		return fail(L"kernel image", st);
	child->LoadOptions = cmdline;
	child->LoadOptionsSize = (StrLen(cmdline) + 1) * 2;

	st = sl_install(file);
	if (EFI_ERROR(st))
		return fail(L"install the EL2 hook", st);
	if (adsp && !el2adsp_prepare(root, adsp)) {
		Print(L"el2boot: the audio DSP keeps UEFI's firmware. Going on in 15 s.\n");
		uefi_call_wrapper(BS->Stall, 1, 15 * 1000 * 1000);
	}
	if (cdsp && !el2cdsp_prepare(root, cdsp)) {
		Print(L"el2boot: the NPU stays off. Going on in 15 s.\n");
		uefi_call_wrapper(BS->Stall, 1, 15 * 1000 * 1000);
	}

	Print(L"el2boot: starting Linux; EL2 switch happens when it leaves UEFI\n");
	st = uefi_call_wrapper(BS->StartImage, 3, kernel, NULL, NULL);

	/* Only reached if the kernel gave up before leaving UEFI: take the hook out again. */
	BS->ExitBootServices = real_ExitBootServices;
	return fail(L"kernel returned", st);
}
