/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef EL2ADSP_H
#define EL2ADSP_H
int el2adsp_prepare(EFI_FILE_HANDLE root, const CHAR16 *dir);
int el2adsp_switch(void (*tick)(void));
#endif
