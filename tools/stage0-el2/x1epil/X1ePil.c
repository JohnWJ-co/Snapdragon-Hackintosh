// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1ePil.c: Clean-room UEFI driver for pre-EL2 ADSP bring-up on Yoga Slim 7x (83ED).
//
// Design & safety invariants:
//   - Follows specs only (Linux 8ba94ea5c001, own X1EAdspPas.h / QcomScm.h / QcomMdt.h).
//   - Zero GPL code copied (did not copy qebspil).
//   - Does NOT modify el2boot.efi, tcblaunch, or DarwinBoot.efi.
//   - Strictly checks CurrentEL == 1; strictly allows ONLY fixed PAS SCM IDs for ADSP.
//   - Pre-reads \EFI\UniXNU\EL2B\{adsp-dtbs.elf,qcadsp8380.mbn} during DriverEntry AND
//     requires \EFI\UniXNU\EL2B\x1epil.arm opt-in marker file before touching TZ/SMC.
//   - All SCM work runs in EVT_SIGNAL_EXIT_BOOT_SERVICES (inside slbounce real_ExitBootServices,
//     still EL1 before Secure Launch), with explicit dc civac + dsb sy before every PAS call
//     and bounded CNTPCT_EL0 timeouts.
//   - NEVER halts boot: every failure only logs and returns EFI_SUCCESS.

#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/PrintLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiLib.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/EventGroup.h>
#include <Guid/FileInfo.h>

#define QCOM_SCM_PAS_INIT_IMAGE      0x42000201ULL
#define QCOM_SCM_PAS_MEM_SETUP       0x42000202ULL
#define QCOM_SCM_PAS_AUTH_AND_RESET  0x42000205ULL
#define QCOM_SCM_PAS_SHUTDOWN        0x42000206ULL
#define QCOM_SCM_PAS_IS_SUPPORTED    0x42000207ULL

#define QCOM_SCM_VAL                 0u
#define QCOM_SCM_RW                  2u
#define QCOM_SCM_INTERRUPTED         1
#define QCOM_SCM_V2_EBUSY            (-12)

#define PAS_ADSP_FULL                1u
#define PAS_ADSP_LITE                31u
#define PAS_DTB_FULL                 36u
#define PAS_DTB_LITE                 41u

#define ADSP_PHYS_BASE               0x87E00000ULL
#define ADSP_PHYS_SIZE               0x03A00000ULL  // 58 MiB
#define DTB_PHYS_BASE                0x8B800000ULL
#define DTB_PHYS_SIZE                0x00080000ULL  // 512 KiB

#define MAX_FW_BYTES                 (32u * 1024u * 1024u)
#define MAX_DTB_BYTES                (512u * 1024u)
#define MAX_META_BYTES               (1024u * 1024u)

#define PT_LOAD                      1u
#define MDT_TYPE_MASK                (7u << 24)
#define MDT_TYPE_HASH                (2u << 24)
#define MDT_RELOCATABLE              (1u << 27)

extern INT64  X1ePilSmcCall (UINT64 Fn, UINT64 ArgInfo, UINT64 A0, UINT64 A1, UINT64 A2, UINT64 A3, UINT64 Session, UINT64 *OutX1);
extern UINT64 X1ePilReadCurrentEl (VOID);
extern UINT64 X1ePilReadCntPct (VOID);
extern UINT64 X1ePilReadCntFrq (VOID);
extern VOID   X1ePilCleanInvRange (VOID *Addr, UINTN Len);

typedef struct {
  UINT8  *Buf;
  UINTN   Size;
  UINT8  *Meta;
  UINTN   MetaSize;
  UINT64  Span;
} FW_IMAGE;

typedef struct {
  UINT32  Magic;
  UINT32  Status;
  UINT32  StepsOk;
  UINT32  LastCmd;
  INT64   LastX0;
  UINT64  LastX1;
} X1EPIL_TRACE;

STATIC FW_IMAGE      mDtbImg;
STATIC FW_IMAGE      mAdspImg;
STATIC EFI_EVENT     mEbsEvent = NULL;
STATIC X1EPIL_TRACE  mTrace;
STATIC BOOLEAN       mPrepared = FALSE;

STATIC UINT64
ScmArgs (UINT32 Count, UINT32 T0, UINT32 T1, UINT32 T2)
{
  return (Count & 0xfu) | ((T0 & 3u) << 4) | ((T1 & 3u) << 6) | ((T2 & 3u) << 8);
}

STATIC BOOLEAN
IsAllowedPasCall (UINT64 Fn, UINT32 PasId)
{
  if (Fn != QCOM_SCM_PAS_IS_SUPPORTED &&
      Fn != QCOM_SCM_PAS_INIT_IMAGE &&
      Fn != QCOM_SCM_PAS_MEM_SETUP &&
      Fn != QCOM_SCM_PAS_AUTH_AND_RESET &&
      Fn != QCOM_SCM_PAS_SHUTDOWN) {
    return FALSE;
  }
  return (PasId == PAS_ADSP_FULL || PasId == PAS_DTB_FULL ||
          PasId == PAS_ADSP_LITE || PasId == PAS_DTB_LITE);
}

STATIC VOID
BusyWaitUs (UINT64 Micros)
{
  UINT64 Frq = X1ePilReadCntFrq ();
  if (Frq == 0) {
    Frq = 19200000ULL;
  }
  UINT64 Start = X1ePilReadCntPct ();
  UINT64 Ticks = (Frq * Micros) / 1000000ULL;
  while ((X1ePilReadCntPct () - Start) < Ticks) {
    CpuPause ();
  }
}

STATIC INT64
DoPasSmc (UINT64 Fn, UINT64 ArgInfo, UINT32 PasId, UINT64 A1, UINT64 A2, UINT64 TimeoutMs)
{
  if (!IsAllowedPasCall (Fn, PasId)) {
    return -1;
  }
  UINT64 Frq = X1ePilReadCntFrq ();
  if (Frq == 0) {
    Frq = 19200000ULL;
  }
  UINT64 Start = X1ePilReadCntPct ();
  UINT64 Deadline = Start + (Frq * TimeoutMs) / 1000ULL;
  UINT64 Session = 0;
  UINT64 X1 = 0;
  INT64  X0 = 0;
  UINT32 Resumes = 0;

  mTrace.LastCmd = (UINT32)Fn;
  for (;;) {
    X1 = 0;
    X0 = X1ePilSmcCall (Fn, ArgInfo, PasId, A1, A2, 0, Session, &X1);
    mTrace.LastX0 = X0;
    mTrace.LastX1 = X1;
    if (X0 == QCOM_SCM_INTERRUPTED && Resumes < 256) {
      Session = X1;
      Resumes++;
      if (X1ePilReadCntPct () >= Deadline) {
        return -110;
      }
      continue;
    }
    if (X0 == QCOM_SCM_V2_EBUSY && X1ePilReadCntPct () < Deadline) {
      BusyWaitUs (2000);
      continue;
    }
    return X0;
  }
}

STATIC BOOLEAN
RangeOverlapsReserved (UINT64 Base, UINT64 Size)
{
  UINT64 End = Base + Size;
  if (End < Base) {
    return TRUE;
  }
  if (Base < (ADSP_PHYS_BASE + ADSP_PHYS_SIZE) && ADSP_PHYS_BASE < End) {
    return TRUE;
  }
  if (Base < (DTB_PHYS_BASE + DTB_PHYS_SIZE) && DTB_PHYS_BASE < End) {
    return TRUE;
  }
  return FALSE;
}

STATIC BOOLEAN
BuildMdtMetadata (const UINT8 *Elf, UINTN ElfLen, UINT8 *MetaBuf, UINTN MetaCap, UINTN *OutMetaLen, UINT64 *OutSpan)
{
  if (ElfLen < 64 || Elf[0] != 0x7f || Elf[1] != 'E' || Elf[2] != 'L' || Elf[3] != 'F') {
    return FALSE;
  }
  BOOLEAN Elf64 = (Elf[4] == 2);
  UINTN   Phoff = 0, PhSize = 0, PhNum = 0;
  if (Elf64) {
    CopyMem (&Phoff, Elf + 32, 8);
    PhSize = Elf[54] | ((UINTN)Elf[55] << 8);
    PhNum  = Elf[56] | ((UINTN)Elf[57] << 8);
    if (PhSize < 56) {
      return FALSE;
    }
  } else {
    UINT32 Off32 = 0;
    CopyMem (&Off32, Elf + 28, 4);
    Phoff = Off32;
    PhSize = Elf[42] | ((UINTN)Elf[43] << 8);
    PhNum  = Elf[44] | ((UINTN)Elf[45] << 8);
    if (PhSize < 32) {
      return FALSE;
    }
  }
  if (PhNum == 0 || PhNum > 96 || Phoff + PhNum * PhSize > ElfLen) {
    return FALSE;
  }
  UINT64 HdrSize = 0, HashOff = 0, HashSize = 0;
  UINT64 MinPa = ~0ULL, MaxEnd = 0;
  BOOLEAN HasHash = FALSE, HasLoad = FALSE;
  for (UINTN I = 0; I < PhNum; I++) {
    const UINT8 *Ph = Elf + Phoff + I * PhSize;
    UINT32 Type = 0, Flags = 0;
    UINT64 Off = 0, Paddr = 0, FileSz = 0, MemSz = 0;
    CopyMem (&Type, Ph, 4);
    if (Elf64) {
      CopyMem (&Flags, Ph + 4, 4);
      CopyMem (&Off, Ph + 8, 8);
      CopyMem (&Paddr, Ph + 24, 8);
      CopyMem (&FileSz, Ph + 32, 8);
      CopyMem (&MemSz, Ph + 40, 8);
    } else {
      UINT32 O = 0, Pa = 0, Fs = 0, Ms = 0;
      CopyMem (&O, Ph + 4, 4);
      CopyMem (&Pa, Ph + 12, 4);
      CopyMem (&Fs, Ph + 16, 4);
      CopyMem (&Ms, Ph + 20, 4);
      CopyMem (&Flags, Ph + 24, 4);
      Off = O;
      Paddr = Pa;
      FileSz = Fs;
      MemSz = Ms;
    }
    if (I == 0) {
      HdrSize = FileSz;
    }
    if ((Flags & MDT_TYPE_MASK) == MDT_TYPE_HASH && FileSz > 0) {
      HashOff = Off;
      HashSize = FileSz;
      HasHash = TRUE;
    }
    if (Type == PT_LOAD && (Flags & MDT_TYPE_MASK) != MDT_TYPE_HASH && MemSz > 0) {
      HasLoad = TRUE;
      if (Paddr < MinPa) {
        MinPa = Paddr;
      }
      if (Paddr + MemSz > MaxEnd) {
        MaxEnd = Paddr + MemSz;
      }
    }
  }
  if (!HasHash || !HasLoad || MaxEnd <= MinPa || HdrSize == 0 || HdrSize > ElfLen || HashOff + HashSize > ElfLen) {
    return FALSE;
  }
  if (HdrSize + HashSize > MetaCap) {
    return FALSE;
  }
  CopyMem (MetaBuf, Elf, (UINTN)HdrSize);
  CopyMem (MetaBuf + HdrSize, Elf + HashOff, (UINTN)HashSize);
  *OutMetaLen = (UINTN)(HdrSize + HashSize);
  *OutSpan = ((MaxEnd - MinPa) + 0xFFFull) & ~0xFFFull;
  return TRUE;
}

STATIC BOOLEAN
LoadMdtSegmentsToCarveout (const UINT8 *Elf, UINTN ElfLen, UINT64 RegionBase, UINT64 RegionSize)
{
  if (ElfLen < 64) {
    return FALSE;
  }
  BOOLEAN Elf64 = (Elf[4] == 2);
  UINTN Phoff = 0, PhSize = 0, PhNum = 0;
  if (Elf64) {
    CopyMem (&Phoff, Elf + 32, 8);
    PhSize = Elf[54] | ((UINTN)Elf[55] << 8);
    PhNum  = Elf[56] | ((UINTN)Elf[57] << 8);
  } else {
    UINT32 Off32 = 0;
    CopyMem (&Off32, Elf + 28, 4);
    Phoff = Off32;
    PhSize = Elf[42] | ((UINTN)Elf[43] << 8);
    PhNum  = Elf[44] | ((UINTN)Elf[45] << 8);
  }
  UINT64 MinAddr = ~0ULL;
  BOOLEAN Reloc = FALSE;
  UINT32 LoadCount = 0;
  for (UINTN I = 0; I < PhNum; I++) {
    const UINT8 *Ph = Elf + Phoff + I * PhSize;
    UINT32 Type = 0, Flags = 0;
    UINT64 Paddr = 0, MemSz = 0;
    CopyMem (&Type, Ph, 4);
    if (Elf64) {
      CopyMem (&Flags, Ph + 4, 4);
      CopyMem (&Paddr, Ph + 24, 8);
      CopyMem (&MemSz, Ph + 40, 8);
    } else {
      UINT32 Pa = 0, Ms = 0;
      CopyMem (&Pa, Ph + 12, 4);
      CopyMem (&Ms, Ph + 20, 4);
      CopyMem (&Flags, Ph + 24, 4);
      Paddr = Pa;
      MemSz = Ms;
    }
    if (Type != PT_LOAD || (Flags & MDT_TYPE_MASK) == MDT_TYPE_HASH || MemSz == 0) {
      continue;
    }
    LoadCount++;
    if (Flags & MDT_RELOCATABLE) {
      Reloc = TRUE;
    }
    if (Paddr < MinAddr) {
      MinAddr = Paddr;
    }
  }
  if (LoadCount == 0) {
    return FALSE;
  }
  for (UINTN I = 0; I < PhNum; I++) {
    const UINT8 *Ph = Elf + Phoff + I * PhSize;
    UINT32 Type = 0, Flags = 0;
    UINT64 Off = 0, Paddr = 0, FileSz = 0, MemSz = 0;
    CopyMem (&Type, Ph, 4);
    if (Elf64) {
      CopyMem (&Flags, Ph + 4, 4);
      CopyMem (&Off, Ph + 8, 8);
      CopyMem (&Paddr, Ph + 24, 8);
      CopyMem (&FileSz, Ph + 32, 8);
      CopyMem (&MemSz, Ph + 40, 8);
    } else {
      UINT32 O = 0, Pa = 0, Fs = 0, Ms = 0;
      CopyMem (&O, Ph + 4, 4);
      CopyMem (&Pa, Ph + 12, 4);
      CopyMem (&Fs, Ph + 16, 4);
      CopyMem (&Ms, Ph + 20, 4);
      CopyMem (&Flags, Ph + 24, 4);
      Off = O;
      Paddr = Pa;
      FileSz = Fs;
      MemSz = Ms;
    }
    if (Type != PT_LOAD || (Flags & MDT_TYPE_MASK) == MDT_TYPE_HASH || MemSz == 0) {
      continue;
    }
    UINT64 DstOff = Reloc ? (Paddr - MinAddr) : (Paddr - RegionBase);
    if (DstOff + MemSz > RegionSize || Off + FileSz > ElfLen || FileSz > MemSz) {
      return FALSE;
    }
    UINT8 *Dst = (UINT8 *)(UINTN)(RegionBase + DstOff);
    if (FileSz > 0) {
      CopyMem (Dst, Elf + Off, (UINTN)FileSz);
    }
    if (MemSz > FileSz) {
      ZeroMem (Dst + FileSz, (UINTN)(MemSz - FileSz));
    }
  }
  return TRUE;
}

STATIC VOID
EFIAPI
OnExitBootServices (IN EFI_EVENT Event, IN VOID *Context)
{
  (VOID)Event;
  (VOID)Context;
  if (!mPrepared || X1ePilReadCurrentEl () != 1) {
    mTrace.Status = 10;
    return;
  }

  // 1. Stop UEFI lite-ADSP in reverse order (PAS 31 -> PAS 41) before INIT/MEM_SETUP (X1EAdspPas.h:788)
  (VOID)DoPasSmc (QCOM_SCM_PAS_SHUTDOWN, ScmArgs (1, QCOM_SCM_VAL, 0, 0), PAS_ADSP_LITE, 0, 0, 1000);
  (VOID)DoPasSmc (QCOM_SCM_PAS_SHUTDOWN, ScmArgs (1, QCOM_SCM_VAL, 0, 0), PAS_DTB_LITE, 0, 0, 1000);
  BusyWaitUs (20000);

  // 2. Flush metadata buffers before handing physical addresses to TZ
  X1ePilCleanInvRange (mDtbImg.Meta, mDtbImg.MetaSize);
  X1ePilCleanInvRange (mAdspImg.Meta, mAdspImg.MetaSize);

  // 3. DTB (PAS 36): INIT_IMAGE -> MEM_SETUP(Span) -> load segments -> dc civac
  if (DoPasSmc (QCOM_SCM_PAS_INIT_IMAGE, ScmArgs (2, QCOM_SCM_VAL, QCOM_SCM_RW, 0),
                PAS_DTB_FULL, (UINTN)mDtbImg.Meta, 0, 3000) != 0) {
    mTrace.Status = 4;
    goto done;
  }
  if (DoPasSmc (QCOM_SCM_PAS_MEM_SETUP, ScmArgs (3, QCOM_SCM_VAL, QCOM_SCM_VAL, QCOM_SCM_VAL),
                PAS_DTB_FULL, DTB_PHYS_BASE, mDtbImg.Span, 3000) != 0) {
    mTrace.Status = 5;
    goto done;
  }
  if (!LoadMdtSegmentsToCarveout (mDtbImg.Buf, mDtbImg.Size, DTB_PHYS_BASE, DTB_PHYS_SIZE)) {
    mTrace.Status = 2;
    goto done;
  }
  X1ePilCleanInvRange ((VOID *)(UINTN)DTB_PHYS_BASE, DTB_PHYS_SIZE);
  mTrace.StepsOk |= (1u << 0);

  // 4. Full ADSP (PAS 1): INIT_IMAGE -> MEM_SETUP(Span) -> load segments -> dc civac
  if (DoPasSmc (QCOM_SCM_PAS_INIT_IMAGE, ScmArgs (2, QCOM_SCM_VAL, QCOM_SCM_RW, 0),
                PAS_ADSP_FULL, (UINTN)mAdspImg.Meta, 0, 3000) != 0) {
    mTrace.Status = 7;
    goto done;
  }
  if (DoPasSmc (QCOM_SCM_PAS_MEM_SETUP, ScmArgs (3, QCOM_SCM_VAL, QCOM_SCM_VAL, QCOM_SCM_VAL),
                PAS_ADSP_FULL, ADSP_PHYS_BASE, mAdspImg.Span, 3000) != 0) {
    mTrace.Status = 8;
    goto done;
  }
  if (!LoadMdtSegmentsToCarveout (mAdspImg.Buf, mAdspImg.Size, ADSP_PHYS_BASE, ADSP_PHYS_SIZE)) {
    mTrace.Status = 3;
    goto done;
  }
  X1ePilCleanInvRange ((VOID *)(UINTN)ADSP_PHYS_BASE, ADSP_PHYS_SIZE);
  mTrace.StepsOk |= (1u << 1);

  // 5. Authenticate and release reset together: DTB (PAS 36) -> ADSP (PAS 1) (X1EAdspPas.h:864-879)
  if (DoPasSmc (QCOM_SCM_PAS_AUTH_AND_RESET, ScmArgs (1, QCOM_SCM_VAL, 0, 0),
                PAS_DTB_FULL, 0, 0, 3000) != 0) {
    mTrace.Status = 6;
    goto done;
  }
  mTrace.StepsOk |= (1u << 2);

  if (DoPasSmc (QCOM_SCM_PAS_AUTH_AND_RESET, ScmArgs (1, QCOM_SCM_VAL, 0, 0),
                PAS_ADSP_FULL, 0, 0, 5000) != 0) {
    mTrace.Status = 9;
    goto done;
  }
  mTrace.StepsOk |= (1u << 3);
  mTrace.Status = 0;

done:
  X1ePilCleanInvRange (&mTrace, sizeof (mTrace));
}

STATIC EFI_STATUS
ReadFileIntoBuf (EFI_FILE_PROTOCOL *Root, CONST CHAR16 *Path, UINTN MaxBytes, UINT8 **OutBuf, UINTN *OutSize)
{
  EFI_FILE_PROTOCOL *File = NULL;
  EFI_STATUS St = Root->Open (Root, &File, (CHAR16 *)Path, EFI_FILE_MODE_READ, 0);
  if (EFI_ERROR (St)) {
    return St;
  }
  UINT8 InfoBuf[256];
  UINTN InfoSz = sizeof (InfoBuf);
  St = File->GetInfo (File, &gEfiFileInfoGuid, &InfoSz, InfoBuf);
  if (EFI_ERROR (St)) {
    File->Close (File);
    return St;
  }
  EFI_FILE_INFO *Info = (EFI_FILE_INFO *)InfoBuf;
  if (Info->FileSize == 0 || Info->FileSize > MaxBytes) {
    File->Close (File);
    return EFI_BAD_BUFFER_SIZE;
  }
  UINTN Pages = EFI_SIZE_TO_PAGES ((UINTN)Info->FileSize);
  EFI_PHYSICAL_ADDRESS Addr = 0;
  St = gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, Pages, &Addr);
  if (EFI_ERROR (St)) {
    File->Close (File);
    return St;
  }
  if (RangeOverlapsReserved ((UINT64)Addr, (UINT64)Pages * EFI_PAGE_SIZE)) {
    gBS->FreePages (Addr, Pages);
    File->Close (File);
    return EFI_OUT_OF_RESOURCES;
  }
  UINTN ReadSz = (UINTN)Info->FileSize;
  St = File->Read (File, &ReadSz, (VOID *)(UINTN)Addr);
  File->Close (File);
  if (EFI_ERROR (St) || ReadSz != (UINTN)Info->FileSize) {
    gBS->FreePages (Addr, Pages);
    return EFI_DEVICE_ERROR;
  }
  *OutBuf = (UINT8 *)(UINTN)Addr;
  *OutSize = ReadSz;
  return EFI_SUCCESS;
}

STATIC BOOLEAN
AllocMetaBuf (UINT8 **OutMeta)
{
  UINTN Pages = EFI_SIZE_TO_PAGES (MAX_META_BYTES);
  EFI_PHYSICAL_ADDRESS Addr = 0;
  if (EFI_ERROR (gBS->AllocatePages (AllocateAnyPages, EfiBootServicesData, Pages, &Addr))) {
    return FALSE;
  }
  if (RangeOverlapsReserved ((UINT64)Addr, (UINT64)Pages * EFI_PAGE_SIZE)) {
    gBS->FreePages (Addr, Pages);
    return FALSE;
  }
  *OutMeta = (UINT8 *)(UINTN)Addr;
  return TRUE;
}

EFI_STATUS
EFIAPI
X1ePilEntry (IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable)
{
  (VOID)SystemTable;
  mTrace.Magic = 0x58315049u; // 'X1PI'
  mTrace.Status = 1;
  mTrace.StepsOk = 0;

  if (X1ePilReadCurrentEl () != 1) {
    Print (L"[x1epil] not in EL1; skipping pre-EL2 ADSP bring-up\n");
    return EFI_SUCCESS;
  }

  EFI_LOADED_IMAGE_PROTOCOL *Loaded = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Loaded)) || !Loaded->DeviceHandle) {
    Print (L"[x1epil] no LoadedImage device handle; skipping\n");
    return EFI_SUCCESS;
  }

  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs = NULL;
  if (EFI_ERROR (gBS->HandleProtocol (Loaded->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs))) {
    Print (L"[x1epil] no SimpleFileSystem; skipping\n");
    return EFI_SUCCESS;
  }

  EFI_FILE_PROTOCOL *Root = NULL;
  if (EFI_ERROR (Fs->OpenVolume (Fs, &Root))) {
    Print (L"[x1epil] OpenVolume failed; skipping\n");
    return EFI_SUCCESS;
  }

  // Opt-in safety gate: only arm if \EFI\UniXNU\EL2B\x1epil.arm marker exists!
  EFI_FILE_PROTOCOL *ArmFile = NULL;
  if (EFI_ERROR (Root->Open (Root, &ArmFile, L"\\EFI\\UniXNU\\EL2B\\x1epil.arm", EFI_FILE_MODE_READ, 0))) {
    Root->Close (Root);
    Print (L"[x1epil] marker missing (best-effort idle); continuing boot\n");
    return EFI_SUCCESS;
  }
  ArmFile->Close (ArmFile);

  if (EFI_ERROR (ReadFileIntoBuf (Root, L"\\EFI\\UniXNU\\EL2B\\adsp-dtbs.elf", MAX_DTB_BYTES, &mDtbImg.Buf, &mDtbImg.Size)) ||
      EFI_ERROR (ReadFileIntoBuf (Root, L"\\EFI\\UniXNU\\EL2B\\qcadsp8380.mbn", MAX_FW_BYTES, &mAdspImg.Buf, &mAdspImg.Size))) {
    Root->Close (Root);
    Print (L"[x1epil] ADSP firmware files not present in EL2B; continuing boot\n");
    return EFI_SUCCESS;
  }
  Root->Close (Root);

  if (!AllocMetaBuf (&mDtbImg.Meta) || !AllocMetaBuf (&mAdspImg.Meta)) {
    Print (L"[x1epil] metadata buffer alloc failed; continuing boot\n");
    return EFI_SUCCESS;
  }
  if (!BuildMdtMetadata (mDtbImg.Buf, mDtbImg.Size, mDtbImg.Meta, MAX_META_BYTES, &mDtbImg.MetaSize, &mDtbImg.Span) ||
      !BuildMdtMetadata (mAdspImg.Buf, mAdspImg.Size, mAdspImg.Meta, MAX_META_BYTES, &mAdspImg.MetaSize, &mAdspImg.Span)) {
    Print (L"[x1epil] MDT metadata parse failed; continuing boot\n");
    return EFI_SUCCESS;
  }

  if (EFI_ERROR (gBS->CreateEventEx (EVT_NOTIFY_SIGNAL, TPL_CALLBACK, OnExitBootServices,
                                     NULL, &gEfiEventExitBootServicesGuid, &mEbsEvent))) {
    Print (L"[x1epil] CreateEventEx failed; continuing boot\n");
    return EFI_SUCCESS;
  }

  mPrepared = TRUE;
  Print (L"[x1epil] armed ADSP pre-EL2 bring-up (dtb=%uB, adsp=%uB)\n", (UINT32)mDtbImg.Size, (UINT32)mAdspImg.Size);
  return EFI_SUCCESS;
}
