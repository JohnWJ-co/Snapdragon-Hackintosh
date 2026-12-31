// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAdrenoCp: Stage 4.3b clean-room GPU SMMU CB0, A740/X1-85 hw_init, SQE,
// PM4 ring execution (CP_ME_INIT + CP_MEM_WRITE), and SCM PAS 13 ZAP load
// for Qualcomm X1E80100 Adreno X1-85 (0x43050c01) on bare-metal macOS 27.
//
// Register tables and PM4 encoding derived from MIT UniXNU_Adreno740 / AdrenoPM4
// and upstream Linux a7xx_catalog.c / a6xx_gpu.c specifications.

#include "X1EAdrenoCp.h"
#include "NativeAdrenoABI.h"
#include "X1EAdrenoGmu.h"
#include "X1EAdrenoPreempt.h"
#include "X1EAdrenoService.h"
#include "X1EGpuPageTable.h"
#include "X1EGpuPtRecycle.h"
#include "X1EGpuSlumberPolicy.h"
#include "X1EGpuTlbBatch.h"
#include "X1EPlatformShared.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include "X1ERingDeps.h"

extern "C" {
extern const uint8_t x1e_sqe_fw[];
extern const uint32_t x1e_sqe_fw_size;
extern const uint8_t x1e_zap_fw[];
extern const uint32_t x1e_zap_fw_size;
extern boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
// ArmCpu GICv3 SPI attach (provided by ArmCpu kext in KC; BSD-2-Clause-Patent UniXNU)
extern IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                  uint32_t *readback, uint64_t *router);
}

namespace {

static constexpr uint32_t kGmuGpuDelta = 0x6A000u;
static constexpr IOPhysicalAddress kZapPhys = 0x8D9FE000ULL; // X1E80100 DT gpu-microcode
static constexpr uint32_t kZapBytes = 0x2000u;
static constexpr uint32_t kGpuPasId = 13u;

// GPU SMMU CB0 TTBR1 (39-bit upper VA: T1SZ=25 -> L1/L2/L3, base 0xFFFFFF80_00000000)
static constexpr uint64_t kGpuIovaBase     = 0xFFFFFF8000100000ULL;
static constexpr uint64_t kIovaSqe         = kGpuIovaBase + 0x00000ULL; // 128 KiB
static constexpr uint32_t kSizeSqe         = 0x20000u;
static constexpr uint64_t kIovaRing0       = kGpuIovaBase + 0x20000ULL; // 32 KiB
static constexpr uint64_t kIovaRing1       = kGpuIovaBase + 0x28000ULL; // 32 KiB
static constexpr uint32_t kSizeRing        = 0x08000u;
static constexpr uint64_t kIovaMemptrs0    = kGpuIovaBase + 0x30000ULL; // 4 KiB
static constexpr uint32_t kSizeMemptrs     = 0x01000u;
static constexpr uint64_t kIovaPwrup       = kGpuIovaBase + 0x31000ULL; // 4 KiB
static constexpr uint32_t kSizePwrup       = 0x01000u;
static constexpr uint64_t kIovaScratch     = kGpuIovaBase + 0x32000ULL; // 4 KiB
static constexpr uint32_t kSizeScratch     = 0x01000u;
static constexpr uint64_t kIovaMemptrs1    = kGpuIovaBase + 0x34000ULL; // 4 KiB
static constexpr uint64_t kIovaSmmuInfo0   = kGpuIovaBase + 0x35000ULL; // 4 KiB
static constexpr uint64_t kIovaSmmuInfo1   = kGpuIovaBase + 0x36000ULL; // 4 KiB
static constexpr uint32_t kSizeSmmuInfo    = 0x01000u;
static constexpr uint64_t kIovaPreemptRec0 = kGpuIovaBase + 0x100000ULL; // 4192 KiB
static constexpr uint64_t kIovaPreemptRec1 = kGpuIovaBase + 0x520000ULL; // 4192 KiB

// A740 / X1-85 dword register offsets (from MIT NativeAdrenoA740HwInit.h / NativeAdrenoPreempt.cpp)
static constexpr uint32_t kRegRbbmGbifClientQos   = 0x00011u;
static constexpr uint32_t kRegRbbmGbifHalt        = 0x00016u;
static constexpr uint32_t kRegRbbmGbifHaltAck     = 0x00017u;
static constexpr uint32_t kRegRbbmHangIntCntl     = 0x0001Fu;
static constexpr uint32_t kRegRbbmIntClearCmd     = 0x00037u;
static constexpr uint32_t kRegRbbmInt0Mask        = 0x00038u;
static constexpr uint32_t kRegRbbmSwResetCmd      = 0x00043u;
static constexpr uint32_t kRegRbbmClockCntl       = 0x000AEu;
static constexpr uint32_t kRegRbbmInt0Status      = 0x00201u;

static constexpr uint32_t kGpuSpiIntid            = 332u;       // GIC SPI 300 (level-high)
static constexpr uint32_t kIrqBitCpSw             = 1u << 8;    // CP_SW (preemption switch complete)
static constexpr uint32_t kIrqBitCpFence          = 1u << 20;   // CP_CACHE_FLUSH_TS
static constexpr uint32_t kIrqBitHang             = 1u << 23;   // RBBM_HANG_DETECT
static constexpr uint32_t kRegRbbmStatus          = 0x00210u;
static constexpr uint32_t kRegRbbmStatus3         = 0x00213u;
static constexpr uint32_t kRegRbbmPerfctrCntl     = 0x00500u;
static constexpr uint32_t kRegRbbmPerfctrBusyMask = 0x0050Bu;
static constexpr uint32_t kRegRbbmPerfctrSramInit = 0x0050Eu;
static constexpr uint32_t kRegRbbmPerfctrSramStat = 0x0050Fu;
static constexpr uint32_t kRegRbbmNcModeCntl      = 0x00534u;
static constexpr uint32_t kRegCpRbBase            = 0x00800u;
static constexpr uint32_t kRegCpRbCntl            = 0x00802u;
static constexpr uint32_t kRegCpRbRptrAddr        = 0x00804u;
static constexpr uint32_t kRegCpRbRptr            = 0x00806u;
static constexpr uint32_t kRegCpRbWptr            = 0x00807u;
static constexpr uint32_t kRegCpSqeCntl           = 0x00808u;
static constexpr uint32_t kRegCpHwFault           = 0x00821u;
static constexpr uint32_t kRegCpSqeInstrBase      = 0x00830u;
static constexpr uint32_t kRegCpAprivCntl         = 0x00844u;
static constexpr uint32_t kRegCpProtectCntl       = 0x0084Fu;
static constexpr uint32_t kRegCpProtect           = 0x00850u;
static constexpr uint32_t kRegCpScratch2          = 0x00885u;
static constexpr uint32_t kRegCpCtxSwitchCntl     = 0x008A0u;
static constexpr uint32_t kRegCpCtxSwitchSmmuInfo = 0x008A1u;
static constexpr uint32_t kRegCpCtxSwitchPrivNs   = 0x008A3u;
static constexpr uint32_t kRegCpAlwaysOnCounter   = 0x00980u;
static constexpr uint32_t kRegCpAhbCntl           = 0x0098Du;
static constexpr uint32_t kRegCpApertureHost      = 0x00A00u;
static constexpr uint32_t kRegCpBvRbRptrAddr      = 0x00A98u;
static constexpr uint32_t kRegCpBvAprivCntl       = 0x00AD0u;
static constexpr uint32_t kRegCpLpacAprivCntl     = 0x00B31u;
static constexpr uint32_t kRegUcheModeCntl        = 0x00E01u;
static constexpr uint32_t kRegUcheWriteThruBase   = 0x00E07u;
static constexpr uint32_t kRegUcheTrapBase        = 0x00E09u;
static constexpr uint32_t kRegUcheGmemMin         = 0x00E0Bu;
static constexpr uint32_t kRegUcheGmemMax         = 0x00E0Du;
static constexpr uint32_t kRegUcheCacheWays       = 0x00E17u;
static constexpr uint32_t kRegUcheClientPf        = 0x00E19u;
static constexpr uint32_t kRegUcheGbifGxConfig    = 0x00E3Au;
static constexpr uint32_t kRegUcheCmdqConfig      = 0x00E3Cu;
static constexpr uint32_t kRegGbifScacheCntl0     = 0x03C01u;
static constexpr uint32_t kRegGbifScacheCntl1     = 0x03C02u;
static constexpr uint32_t kRegGbifHalt            = 0x03C45u;
static constexpr uint32_t kRegGbifHaltAck         = 0x03C46u;
// X1E80100 LLCC_GPU SCID=9 (5x 6-bit fields in CNTL1, 3x 6-bit fields + BIT(8) in CNTL0)
static constexpr uint32_t kGbifScacheCntl1Scid9   = 0x09249249u;
static constexpr uint32_t kGbifScacheCntl0Scid9   = 0x02492500u;
static constexpr uint32_t kRegGrasNcModeCntl      = 0x08602u;
static constexpr uint32_t kRegRbNcModeCntl        = 0x08E08u;
static constexpr uint32_t kRegRbCmpDbgEcoCntl     = 0x08E28u;
static constexpr uint32_t kRegRbCtxSwitchGmem     = 0x08E50u;
static constexpr uint32_t kRegSpNcModeCntl        = 0x0AE02u;
static constexpr uint32_t kRegTpl1NcModeCntl      = 0x0B604u;
static constexpr uint32_t kRegSecvidTsbBase       = 0x0F800u;
static constexpr uint32_t kRegSecvidTsbSize       = 0x0F802u;
static constexpr uint32_t kRegSecvidTsbCntl       = 0x0F803u;
static constexpr uint32_t kRegGmuPreemptKeepalive = 0x1F8C4u;
static constexpr uint32_t kRegGmuCgcMode          = 0x23B09u;
static constexpr uint32_t kRegGmuCgcDelay         = 0x23B0Au;
static constexpr uint32_t kRegGmuCgcHyst          = 0x23B0Bu;
static constexpr uint32_t kRegGmuAhbFenceStatus   = 0x23B13u;

static const uint32_t kA740Hwcg[][2] = {
    {0x000b0,0x02222222}, {0x000b4,0x22022222}, {0x000bc,0x003cf3cf}, {0x000b8,0x00000080},
    {0x000c0,0x22222220}, {0x000c4,0x22222222}, {0x000c8,0x22222222}, {0x000cc,0x00222222},
    {0x000e0,0x77777777}, {0x000e4,0x77777777}, {0x000e8,0x77777777}, {0x000ec,0x00077777},
    {0x000d0,0x11111111}, {0x000d4,0x11111111}, {0x000d8,0x11111111}, {0x000dc,0x00011111},
    {0x0010b,0x22222222}, {0x0010c,0x00222222}, {0x00110,0x00000444}, {0x0010f,0x00000222},
    {0x000f0,0x22222222}, {0x000f4,0x01002222}, {0x000f8,0x00002220}, {0x00100,0x44000f00},
    {0x00104,0x25222022}, {0x00105,0x00555555}, {0x00106,0x00000011}, {0x00107,0x00440044},
    {0x00108,0x04222222}, {0x00286,0x00000222}, {0x00285,0x00222222}, {0x00114,0x02222223},
    {0x00111,0x00222222}, {0x00288,0x00222222}, {0x00287,0x00002222}, {0x0010a,0x00000000},
    {0x00116,0x04104004}, {0x00113,0x00000000}, {0x00109,0x00000000}, {0x00115,0x00000200},
    {0x00112,0x00000000}, {0x0011b,0x00002222}, {0x0011c,0x00000000}, {0x0011d,0x00000000},
    {0x00284,0x55555552}, {0x0012f,0x00000000}, {0x00260,0x00000222}, {0x000ae,0x8aa8aa82},
    {0x00533,0x00000182}, {0x00044,0x00000000}, {0x00042,0x00000000}, {0x00118,0x00000222},
    {0x00119,0x00000111}, {0x0011a,0x00000555},
};

static const uint32_t kA730Protect[][2] = {
    { 0,0x13fc0000}, { 1,0x0160050b}, { 2,0x8000050e}, { 3,0x80000510},
    { 4,0x80000534}, { 5,0x027405fb}, { 6,0x87a40699}, { 7,0x802008a0},
    { 8,0x809008ab}, { 9,0x800408de}, {10,0x052c08e7}, {11,0x81340900},
    {12,0x82c8098d}, {13,0x86f80a41}, {14,0x80040df0}, {15,0x80000e01},
    {16,0x80200e07}, {17,0x830c3c00}, {18,0x7ffc3cc4}, {19,0x873c8630},
    {20,0x80008e00}, {21,0x80008e08}, {22,0x807c8e50}, {23,0x8a008e80},
    {24,0x876c9624}, {25,0x80009e40}, {26,0x80349e64}, {27,0x861c9e78},
    {28,0x873ca630}, {29,0x8000ae02}, {30,0x803cae50}, {31,0x800cae66},
    {32,0x800cae6f}, {33,0x800cb604}, {34,0xbffcec00}, {35,0x7ffcfc00},
    {36,0x814d8400}, {37,0x00118454}, {38,0xfffd8459}, {39,0xfffda459},
    {40,0xfffdc459}, {41,0x910df400}, {42,0x01edf844}, {43,0x8001f860},
    {44,0x80a9f878}, {47,0x8001f8c0},
};

static const uint32_t kA740PwrupRegs[] = {
    0x0e09, 0x0e0a, 0x0e07, 0x0e08, 0x0e0b, 0x0e0c, 0x0e0d, 0x0e0e,
    0x0e17, 0x0e01, 0x8e08, 0x8e28, 0x8e50, 0x0e3a, 0x0e19, 0xb602,
};

static inline uint32_t rd32(volatile uint32_t *base, uint32_t byteOff)
{
    uint32_t v = base[byteOff / 4u];
    __asm__ volatile("dsb sy" ::: "memory");
    return v;
}

static inline void wr32(volatile uint32_t *base, uint32_t byteOff, uint32_t val)
{
    base[byteOff / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void wr64(volatile uint8_t *base, uint32_t byteOff, uint64_t val)
{
    *reinterpret_cast<volatile uint64_t *>(base + byteOff) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t gpuRd(volatile uint32_t *gpu, uint32_t dw) { return rd32(gpu, dw * 4u); }
static inline void gpuWr(volatile uint32_t *gpu, uint32_t dw, uint32_t v) { wr32(gpu, dw * 4u, v); }
static inline void gpuWr64(volatile uint32_t *gpu, uint32_t dw, uint64_t v)
{
    gpuWr(gpu, dw, static_cast<uint32_t>(v));
    gpuWr(gpu, dw + 1u, static_cast<uint32_t>(v >> 32));
}
static inline uint32_t gmuRd(volatile uint32_t *gmu, uint32_t dw)
{
    return rd32(gmu, (dw << 2) - kGmuGpuDelta);
}
static inline void gmuWr(volatile uint32_t *gmu, uint32_t dw, uint32_t v)
{
    wr32(gmu, (dw << 2) - kGmuGpuDelta, v);
}

static inline uint16_t u16le(const uint8_t *p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
static inline uint32_t u32le(const uint8_t *p)
{
    return static_cast<uint32_t>(u16le(p)) | (static_cast<uint32_t>(u16le(p + 2)) << 16);
}

static inline uint32_t oddParity(uint32_t x)
{
    uint32_t p = 1u;
    while (x) { p ^= 1u; x &= x - 1u; }
    return p;
}

static inline uint32_t pm4Type7(uint32_t opcode, uint32_t count)
{
    return 0x70000000u | (count & 0x3FFFu) | (oddParity(count) << 15) |
           ((opcode & 0x7Fu) << 16) | (oddParity(opcode) << 23);
}

struct GpuBuf {
    IOBufferMemoryDescriptor *md = nullptr;
    IOMemoryMap *wcMap = nullptr;
    volatile uint32_t *cpu = nullptr;
    uint64_t iova = 0;
    uint32_t bytes = 0;

    bool alloc(uint64_t targetIova, uint32_t sizeBytes)
    {
        iova = targetIova;
        bytes = sizeBytes;
        md = IOBufferMemoryDescriptor::withOptions(
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
            sizeBytes, 4096u);
        if (!md) return false;
        if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) return false;
        wcMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        if (!wcMap) wcMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        if (!wcMap) return false;
        cpu = reinterpret_cast<volatile uint32_t *>(wcMap->getVirtualAddress());
        for (uint32_t i = 0; i < sizeBytes / 4u; i++) cpu[i] = 0;
        __asm__ volatile("dsb sy" ::: "memory");
        return true;
    }
};

// WindowServer owns ring 0 and can preempt a client between two of its
// submissions, so a read of an imported page must wait for the other ring's
// pending write or it composites a recycled surface. The wait is bounded: when
// it runs out, the submission proceeds and is counted, never rejected.
// x1e-gpu-raw=0 turns the tracking off.
static bool gRawEnabled = true;
static uint64_t gRawBatches = 0, gRawWaits[2]{}, gRawUs = 0, gRawErrors = 0, gRawIncomplete = 0;
static uint64_t gR1Lease = 0;
static X1ER1Stats gR1Stats{};
static X1ERawDiag gRawDiag{};
static inline void rawCount(uint64_t &v) { __atomic_add_fetch(&v,1ULL,__ATOMIC_RELAXED); }
static inline IOReturn rawReject(uint64_t &reason, IOReturn code)
{
    rawCount(reason);
    rawCount(gRawErrors);
    return code;
}
static volatile int32_t gX1EGpu2mPages = 1;
static volatile int32_t gX1EGpuLlcc = 1;
static volatile int32_t gX1EGpuPtWb = 1;
static volatile int32_t gX1EGpuTlbVa = 1;
static volatile int32_t gX1EGpuTlbBatch = 1;

struct IoMdSegProvider {
    IOMemoryDescriptor *desc = nullptr;
    bool nextSegment(uint64_t off, uint64_t *outPa, uint64_t *outLen)
    {
        if (!desc)
            return false;
        IOByteCount segLen = 0;
        IOPhysicalAddress pa = desc->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
        if (!pa || segLen == 0)
            return false;
        *outPa = static_cast<uint64_t>(pa);
        *outLen = static_cast<uint64_t>(segLen);
        return true;
    }
};

template <uint32_t MaxPages>
struct GpuPtArena {
    IOBufferMemoryDescriptor *md = nullptr;
    IOMemoryMap *ncMap = nullptr;
    uint64_t *base = nullptr;
    uint64_t pagePhys[MaxPages];
    uint32_t used = 0;
    uint64_t l2Blocks = 0;

    bool init(bool writebackMap = false)
    {
        md = IOBufferMemoryDescriptor::withOptions(
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
            MaxPages * 4096u, 4096u);
        if (!md) return false;
        if (md->prepare(kIODirectionInOut) != kIOReturnSuccess) return false;
        const IOOptionBits mapCache = writebackMap ? kIOMapCopybackCache : kIOMapInhibitCache;
        ncMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | mapCache);
        if (!ncMap) return false;
        base = reinterpret_cast<uint64_t *>(ncMap->getVirtualAddress());
        memset(base, 0, MaxPages * 4096u);
        for (uint32_t i = 0; i < MaxPages; i++) {
            IOByteCount segLen = 0;
            IOPhysicalAddress pa = md->getPhysicalSegment(i * 4096u, &segLen);
            if (!pa || (pa & 4095ULL)) return false;
            pagePhys[i] = static_cast<uint64_t>(pa);
        }
        used = 1; // page 0 = L1 root for 39-bit VA (T0SZ/T1SZ=25)
        l2Blocks = 0;
        __asm__ volatile("dsb sy" ::: "memory");
        return true;
    }

    int allocPage() { return (used < MaxPages) ? static_cast<int>(used++) : -1; }
    uint64_t *pageVa(int idx) { return base + static_cast<size_t>(idx) * 512u; }
    uint64_t pagePhysAt(int idx) const { return pagePhys[idx]; }
    void dsbSy() { __asm__ volatile("dsb sy" ::: "memory"); }

    int findPageByPhys(uint64_t p) const
    {
        for (uint32_t k = 0; k < used; k++) {
            if (pagePhys[k] == p) return static_cast<int>(k);
        }
        return -1;
    }

    bool mapDescriptor(uint64_t iova, IOMemoryDescriptor *desc, uint64_t bytes,
                       bool writeback, uint32_t shareability,
                       bool userAccessible = false, bool readOnly = false, bool allow2m = false)
    {
        IoMdSegProvider segs{desc};
        return x1e_gpu_pt::mapRange(*this, segs, iova, bytes, writeback, shareability,
                                    userAccessible, readOnly, allow2m);
    }

    bool mapBuffer(const GpuBuf &buf)
    {
        return mapDescriptor(buf.iova, buf.md, buf.bytes, false, 2u, false, false, false);
    }

    void unmapRange(uint64_t iova, uint64_t bytes)
    {
        x1e_gpu_pt::unmapRange(*this, iova, bytes);
    }
};

struct CpState {
    GpuPtArena<32>   kernPt;   // TTBR1: kernel SQE / Rings[2] / Memptrs[2] / Pwrup / Scratch / SmmuInfo[2] / PreemptRec[2]
    x1e_gpu_pt::ClientArena<GpuPtArena<8192>, 8192> clientPt; // TTBR0: client BOs (up to ~16 GiB mapped across clients; 2026-12-04: was 4096, slices grew to 4 GiB)
    GpuBuf sqe, ring[2], memptrs[2], pwrup, scratch, smmuInfo[2], preemptRec[2];
    volatile uint32_t *smmu = nullptr;
    volatile uint32_t *gpu  = nullptr;
    volatile uint32_t *gmuCore = nullptr;
    uint32_t cb0Off = 0x20000u;
    uint32_t wptr[2]{};
    bool     currentRing[2]{true, false};
    bool     restoreWptr[2]{};
    uint64_t seqno = 0;
    uint64_t faults = 0;
    uint64_t slowWaits = 0;   // fence waits that expired without a hang (2026-12-04: no longer counted as faults)
    uint64_t suspends = 0;
    IOLock *lock = nullptr;
    IOLock *ptLock = nullptr; // Dedicated lock for clientPt & CB0 TLB maintenance (decoupled from Ring submit lock)
    bool ready = false;
    bool zapLoaded = false;

    // 5.12 & Route 2: CB0 TLB invalidation telemetry & bounded deferred TLB batch
    volatile uint64_t tlbAllCount = 0ULL;
    volatile uint64_t tlbVaCalls = 0ULL;
    volatile uint64_t tlbVaPages = 0ULL;
    volatile uint64_t tlbSyncPolls = 0ULL;
    volatile uint64_t tlbSyncMaxPolls = 0ULL;
    x1e_gpu::TlbBatchQueue<IOMemoryDescriptor> tlbBatch{};
    volatile uint64_t tlbBatchFlushes = 0ULL;
    volatile uint64_t tlbBatchDrained = 0ULL;
    volatile uint64_t tlbBatchOverlapFlushes = 0ULL;

    // 4.52: Dual-ring preemption state
    uint32_t preemptBootMode = 0u;
    volatile uint32_t preemptMode = 0u;
    bool     preemptAllocated = false;
    bool     preemptReady = false;
    uint32_t apertureAvail = 0u;
    uint32_t apertureRet = 0xFFFFFFFFu;
    uint64_t ringSubmits[2]{};
    volatile uint64_t irqCpSw = 0ULL;
    thread_call_t preemptCall = nullptr;
    thread_call_t preemptTimerCall = nullptr;
    volatile uint64_t irqWaitPreemptSlices = 0;
    x1e_gpu::PreemptScheduler   preempt{};
    x1e_gpu::DualRingFenceState *dualRing = nullptr;
    x1e_gpu::FenceRingMap       *fenceRingMap = nullptr;
    x1e_gpu::QueueRingTracker   *queueTracker = nullptr;

    // G2: GPU fence interrupt (GIC SPI 300 / INTID 332) state & telemetry
    volatile bool     irqEnabled = false;
    bool              irqAttached = false;
    volatile bool     irqStormMasked = false;
    volatile uint32_t irqEpoch = 0;
    volatile uint32_t irqEmpty = 0;
    volatile uint32_t irqSeenMask = 0;
    volatile uint64_t irqTotal = 0;
    volatile uint64_t irqFence = 0;
    volatile uint64_t irqWaitSleeps = 0;
    volatile uint64_t irqWaitWakes = 0;
    volatile uint64_t irqWaitTimeouts = 0;

    // G2: Hang recovery & RO 'STAT' shared status page (M4.9 R2-1)
    bool              recoverEnabled = true;
    volatile bool     poisoned = false;
    volatile uint32_t recoveryEpoch = 0;
    volatile uint64_t recoveries = 0;
    volatile uint64_t recoveryFailures = 0;
    IOSimpleLock     *statusLock = nullptr;
    IOBufferMemoryDescriptor *statusMd = nullptr;
    volatile NativeAdrenoSharedStatus *statusPage = nullptr;
    volatile uint32_t scanoutUbwcFlag = 0u;

    // G-2a / G-2b: GMU Slumber runtime power collapse state & telemetry
    volatile bool     slumbering = false;
    volatile bool     systemSleepBlocked = false;
    uint64_t          savedAlwaysOnTicks = 0ULL;
    uint64_t          slumberEnterCntvct = 0ULL;
    volatile uint64_t slumberEntries = 0ULL;
    volatile uint64_t slumberWakes = 0ULL;
    volatile uint64_t slumberWarmWakes = 0ULL;
    volatile uint64_t slumberColdFallbackWakes = 0ULL;
    volatile uint64_t slumberFailures = 0ULL;
    volatile uint64_t slumberLastSleepMs = 0ULL;
    volatile uint64_t slumberTotalSleepMs = 0ULL;
    volatile uint64_t slumberLastWakeUs = 0ULL;
    volatile uint64_t slumberMaxWakeUs = 0ULL;
};
static CpState gCp;

static inline uint64_t readCntvctEl0()
{
    uint64_t v = 0;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v));
    return v;
}

static inline uint64_t readAlwaysOnRawLocked()
{
    uint32_t hi1, lo, hi2;
    do {
        hi1 = gpuRd(gCp.gpu, kRegCpAlwaysOnCounter + 1u);
        lo  = gpuRd(gCp.gpu, kRegCpAlwaysOnCounter);
        hi2 = gpuRd(gCp.gpu, kRegCpAlwaysOnCounter + 1u);
    } while (hi1 != hi2);
    return (static_cast<uint64_t>(hi1) << 32) | lo;
}

static inline bool ringBusyLocked()
{
    if (!gCp.ready || __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE))
        return false;
    if (gCp.memptrs[0].cpu[0] != gCp.wptr[0])
        return true;
    if (gCp.preemptReady) {
        if (gCp.memptrs[1].cpu[0] != gCp.wptr[1])
            return true;
        if (gCp.preempt.armed)
            return true;
    }
    return false;
}

static inline uint64_t nowUs()
{
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

// Update the 64-byte seqlock record in the RO 'STAT' shared status page.
// Safe to call from both thread context and hard-IRQ context (gpuIrqHandler).
static void updateSharedStatus()
{
    volatile NativeAdrenoSharedStatus *st = gCp.statusPage;
    IOSimpleLock *sl = gCp.statusLock;
    if (!st || !sl) return;

    IOInterruptState istate = IOSimpleLockLockDisableInterrupt(sl);
    uint32_t seq = __atomic_load_n(&st->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&st->seq, seq + 1u, __ATOMIC_RELEASE); // odd = write in progress

    uint32_t flags = 0u;
    if (__atomic_load_n(&gCp.irqEnabled, __ATOMIC_RELAXED))
        flags |= NativeAdrenoStatusFlagIrqRetire;
    if (__atomic_load_n(&gCp.poisoned, __ATOMIC_RELAXED))
        flags |= NativeAdrenoStatusFlagPoisoned;
    const bool preemptActive = gCp.preemptReady && !gCp.preempt.dead &&
                               (__atomic_load_n(&gCp.preemptMode, __ATOMIC_RELAXED) > 0u);
    if (preemptActive)
        flags |= NativeAdrenoStatusFlagPreemption;
    if (__atomic_load_n(&gCp.scanoutUbwcFlag, __ATOMIC_ACQUIRE) != 0u)
        flags |= NativeAdrenoStatusFlagScanoutUbwc;

    uint32_t submitted = static_cast<uint32_t>(__atomic_load_n(&gCp.seqno, __ATOMIC_RELAXED));
    uint32_t r0 = gCp.memptrs[0].cpu ? gCp.memptrs[0].cpu[1] : 0u;
    uint32_t r1 = (gCp.preemptAllocated && gCp.memptrs[1].cpu) ? gCp.memptrs[1].cpu[1] : 0u;
    uint32_t globalRet = r0;
    if (gCp.preemptAllocated && gCp.dualRing) {
        gCp.dualRing->retireUpTo(0u, r0);
        gCp.dualRing->retireUpTo(1u, r1);
        __atomic_store_n(&gR1Stats.depth,gCp.dualRing->pendingDepth(1u),__ATOMIC_RELAXED);
        r0 = gCp.dualRing->ringRetired(0u);
        r1 = gCp.dualRing->ringRetired(1u);
        globalRet = gCp.dualRing->globalRetired();
    }

    __atomic_store_n(&st->magic, NativeAdrenoStatusPageMagic, __ATOMIC_RELAXED);
    __atomic_store_n(&st->version, NativeAdrenoStatusPageVersion, __ATOMIC_RELAXED);
    __atomic_store_n(&st->flags, flags, __ATOMIC_RELAXED);
    __atomic_store_n(&st->submitted, submitted, __ATOMIC_RELAXED);
    __atomic_store_n(&st->global_retired, globalRet, __ATOMIC_RELAXED);
    __atomic_store_n(&st->ring_retired[0], r0, __ATOMIC_RELAXED);
    __atomic_store_n(&st->ring_retired[1], r1, __ATOMIC_RELAXED);
    __atomic_store_n(&st->fault_epoch, static_cast<uint32_t>(__atomic_load_n(&gCp.faults, __ATOMIC_RELAXED)), __ATOMIC_RELAXED);
    __atomic_store_n(&st->suspends, static_cast<uint32_t>(__atomic_load_n(&gCp.suspends, __ATOMIC_RELAXED)), __ATOMIC_RELAXED);
    __atomic_store_n(&st->recovery_epoch, __atomic_load_n(&gCp.recoveryEpoch, __ATOMIC_RELAXED), __ATOMIC_RELAXED);

    __atomic_store_n(&st->seq, seq + 2u, __ATOMIC_RELEASE); // even = stable snapshot
    IOSimpleLockUnlockEnableInterrupt(sl, istate);
}

static bool initSharedStatusPage()
{
    gCp.statusLock = IOSimpleLockAlloc();
    if (!gCp.statusLock) return false;

    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryKernelUserShared),
        4096u, 4096u);
    if (!md) {
        IOLog("[x1e-gpu] STAT shared status page alloc failed\n");
        return false;
    }
    void *va = md->getBytesNoCopy();
    if (!va) {
        md->release();
        return false;
    }
    memset(va, 0, 4096u);
    gCp.statusMd = md;
    gCp.statusPage = static_cast<volatile NativeAdrenoSharedStatus *>(va);
    updateSharedStatus();
    IOLog("[x1e-gpu] RO STAT shared status page ready (magic=%#x v%u)\n",
          NativeAdrenoStatusPageMagic, NativeAdrenoStatusPageVersion);
    return true;
}

// Hard-IRQ handler for GIC SPI 300 (INTID 332, level-high).
// Must not take sleeping locks. Clears RBBM_INT_0_STATUS before EOI and
// wakes fence waiters via thread_wakeup() (inspired by BSD-2-Clause-Patent UniXNU GpuPowerProbe).
static void gpuIrqHandler(void *)
{
    volatile uint32_t *gpu = gCp.gpu;
    if (!gpu || __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE))
        return;

    uint32_t status = gpuRd(gpu, kRegRbbmInt0Status);
    if (status) {
        gpuWr(gpu, kRegRbbmIntClearCmd, status);
        gCp.irqEmpty = 0;
        gCp.irqSeenMask = gCp.irqSeenMask | status;
    } else {
        uint32_t empty = gCp.irqEmpty + 1u;
        gCp.irqEmpty = empty;
        if (empty > 100000u) {
            gpuWr(gpu, kRegRbbmInt0Mask, 0u);
            __atomic_store_n(&gCp.irqEnabled, false, __ATOMIC_RELEASE);
            gCp.irqStormMasked = true;
            updateSharedStatus();
            thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gCp.irqEpoch)));
            return;
        }
    }

    __atomic_add_fetch(&gCp.irqTotal, 1ULL, __ATOMIC_RELAXED);
    if (status & kIrqBitCpSw) {
        __atomic_add_fetch(&gCp.irqCpSw, 1ULL, __ATOMIC_RELAXED);
    }
    if (status & kIrqBitCpFence) {
        __atomic_add_fetch(&gCp.irqFence, 1ULL, __ATOMIC_RELAXED);
        updateSharedStatus();
    }
    if (status & (kIrqBitCpFence | kIrqBitHang)) {
        __atomic_add_fetch(&gCp.irqEpoch, 1u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gCp.irqEpoch)));
    }
    if (gCp.preemptCall && gCp.preemptReady && !gCp.preempt.dead &&
        (status & (kIrqBitCpSw | kIrqBitCpFence))) {
        thread_call_enter(gCp.preemptCall);
    }
}

static inline bool syncCb0TlbWaitLocked()
{
    wr32(gCp.smmu, gCp.cb0Off + 0x7F0u, 0xFFFFFFFFu); // TLBSYNC
    uint64_t polls = 0ULL;
    for (unsigned i = 0; i < 10000u && (rd32(gCp.smmu, gCp.cb0Off + 0x7F4u) & 1u); i++) {
        polls++;
        IODelay(1);
    }
    if (polls) {
        __atomic_add_fetch(&gCp.tlbSyncPolls, polls, __ATOMIC_RELAXED);
        uint64_t curMax = __atomic_load_n(&gCp.tlbSyncMaxPolls, __ATOMIC_RELAXED);
        while (polls > curMax &&
               !__atomic_compare_exchange_n(&gCp.tlbSyncMaxPolls, &curMax, polls, true,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
    }
    return polls < 10000ULL;
}

static bool syncCb0TlbAllLocked()
{
    wr32(gCp.smmu, gCp.cb0Off + 0x618u, 0u);          // TLBIALL
    const bool done = syncCb0TlbWaitLocked();
    __atomic_add_fetch(&gCp.tlbAllCount, 1ULL, __ATOMIC_RELAXED);
    return done;
}

// Only called with ptLock, before the mapper has cached any table pointers.
// Do not drain deferred descriptors here or dispose any IOKit objects in-lock.
static bool recycleSyncLocked()
{
    if (!gCp.smmu) return false;
    const uint32_t ctl = rd32(gCp.smmu, gCp.cb0Off);
    if (ctl == UINT32_MAX || !(ctl & 1u) || !syncCb0TlbAllLocked())
        return false;
    return rd32(gCp.smmu, gCp.cb0Off) == ctl;
}

// Per-VA invalidation via ARM SMMUv2 CB0_TLBIVA (+0x600, AArch64 Stage-1 64-bit format:
// bits[63:48]=ASID, bits[43:0]=VA[55:12]). Invalidates both L2 2 MiB block and L3 4 KiB
// leaf entries in the target range while preserving all unrelated TLB entries (e.g.
// WindowServer 3K/4K compositor surfaces). Ranges <= 4 MiB use CB0_TLBIVA; larger ranges
// fall back to CB0_TLBIALL. Caller must hold gCp.ptLock.
static void emitCb0TlbVaNoSyncLocked(uint64_t iova, uint64_t pages)
{
    constexpr uint64_t kAsid = 2ULL;
    volatile uint8_t *smmu8 = reinterpret_cast<volatile uint8_t *>(gCp.smmu);
    volatile uint64_t *tlbiva =
        reinterpret_cast<volatile uint64_t *>(smmu8 + gCp.cb0Off + 0x600u);
    uint64_t va = iova & ~4095ULL;
    const uint64_t asidBits = kAsid << 48;
    for (uint64_t p = 0ULL; p < pages; p++, va += 4096ULL) {
        *tlbiva = asidBits | ((va >> 12) & 0xFFFFFFFFFFFULL);
    }
}

static void syncCb0TlbRangeLocked(uint64_t iova, uint64_t bytes)
{
    constexpr uint64_t kTlbVaMaxPages = 1024ULL; // 4 MiB (covers 3K/4K offscreen surfaces)
    const uint64_t pages = (bytes + 4095ULL) >> 12;
    if (__atomic_load_n(&gX1EGpuTlbVa, __ATOMIC_ACQUIRE) != 0 &&
        pages > 0ULL && pages <= kTlbVaMaxPages &&
        iova < (1ULL << 39) && bytes <= (1ULL << 39) - iova) {
        emitCb0TlbVaNoSyncLocked(iova, pages);
        __asm__ volatile("dsb sy" ::: "memory");
        syncCb0TlbWaitLocked();
        __atomic_add_fetch(&gCp.tlbVaCalls, 1ULL, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gCp.tlbVaPages, pages, __ATOMIC_RELAXED);
        return;
    }
    syncCb0TlbAllLocked();
}

using TlbBatchEntry = x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::Entry;

static void releaseDrainedTlbEntries(const TlbBatchEntry *entries, uint32_t count)
{
    for (uint32_t i = 0u; i < count; ++i) {
        if (entries[i].md) {
            entries[i].md->complete(entries[i].readOnly ? kIODirectionOut : kIODirectionInOut);
            entries[i].md->release();
        }
    }
}

// Unwiring and freeing the pages of one batch (up to 32 buffers, 64 MiB) takes up to 8 ms. The batch is released by whoever
// happens to fill it or to map over it, often the main thread of WindowServer, and that is most of a 90 Hz frame. Hand large
// batches to a thread call. The TLB is already clean at this point, so nothing but the memory itself is waiting.
struct ReleaseNode {
    ReleaseNode   *next;
    uint64_t       bytes;
    uint32_t       count;
    TlbBatchEntry  entries[x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries];
};
static constexpr uint64_t kReleaseLaterMinBytes = 1ULL << 20;   // below this it is cheaper to do it here
static constexpr uint64_t kReleaseLaterMaxBytes = 128ULL << 20; // memory that may wait; above it the caller releases
static IOLock       *gReleaseLock = nullptr;
static thread_call_t gReleaseCall = nullptr;
static ReleaseNode  *gReleaseHead = nullptr;
static uint64_t      gReleaseBytes = 0ULL;
static uint32_t      gReleaseBusy = 0u;

// wait: also give the releases that another thread is running right now time to finish.
static void runReleaseQueue(bool wait)
{
    if (!gReleaseLock) return;
    IOLockLock(gReleaseLock);
    while (ReleaseNode *node = gReleaseHead) {
        gReleaseHead = node->next;
        ++gReleaseBusy;
        IOLockUnlock(gReleaseLock);
        const uint64_t bytes = node->bytes;
        releaseDrainedTlbEntries(node->entries, node->count);
        IOFree(node, sizeof(*node));
        IOLockLock(gReleaseLock);
        gReleaseBytes -= bytes;
        if (--gReleaseBusy == 0u) IOLockWakeup(gReleaseLock, &gReleaseBusy, false);
    }
    if (wait && gReleaseBusy) {
        AbsoluteTime deadline;
        clock_interval_to_deadline(100u, kMillisecondScale, &deadline);
        while (gReleaseBusy &&
               IOLockSleepDeadline(gReleaseLock, &gReleaseBusy, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
        }
    }
    IOLockUnlock(gReleaseLock);
}

static void releaseCallThunk(thread_call_param_t, thread_call_param_t)
{
    runReleaseQueue(false);
}

static void initReleaseQueue()
{
    if (gReleaseCall) return;
    if (!gReleaseLock) gReleaseLock = IOLockAlloc();
    if (gReleaseLock)
        gReleaseCall = thread_call_allocate_with_options(releaseCallThunk, nullptr, THREAD_CALL_PRIORITY_KERNEL,
                                                         THREAD_CALL_OPTIONS_ONCE);
}

static void releaseDrainedLater(const TlbBatchEntry *entries, uint32_t count)
{
    uint64_t bytes = 0ULL;
    for (uint32_t i = 0u; i < count; ++i)
        if (entries[i].md) bytes += entries[i].bytes;
    ReleaseNode *node = nullptr;
    if (gReleaseCall && bytes >= kReleaseLaterMinBytes)
        node = static_cast<ReleaseNode *>(IOMallocZero(sizeof(ReleaseNode)));
    if (node) {
        node->bytes = bytes;
        node->count = count;
        for (uint32_t i = 0u; i < count; ++i) node->entries[i] = entries[i];
        IOLockLock(gReleaseLock);
        const bool fits = gReleaseBytes + bytes <= kReleaseLaterMaxBytes;
        if (fits) {
            node->next = gReleaseHead;
            gReleaseHead = node;
            gReleaseBytes += bytes;
        }
        IOLockUnlock(gReleaseLock);
        if (fits) {
            thread_call_enter(gReleaseCall);
            return;
        }
        IOFree(node, sizeof(*node));
    }
    releaseDrainedTlbEntries(entries, count);
}

static uint32_t flushTlbBatchLocked(TlbBatchEntry *outDrained, uint32_t cap)
{
    if (gCp.tlbBatch.count == 0u)
        return 0u;
    uint64_t totalPages = 0ULL;
    const uint32_t n = gCp.tlbBatch.drain(outDrained, cap, &totalPages);
    if (n == 0u)
        return 0u;

    bool usedVa = false;
    if (__atomic_load_n(&gX1EGpuTlbVa, __ATOMIC_ACQUIRE) != 0 &&
        totalPages > 0ULL &&
        totalPages <= x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kVaFlushMaxPages) {
        bool allValid = true;
        for (uint32_t i = 0u; i < n; ++i) {
            if (outDrained[i].iova >= (1ULL << 39) ||
                outDrained[i].bytes > (1ULL << 39) - outDrained[i].iova) {
                allValid = false;
                break;
            }
        }
        if (allValid) {
            for (uint32_t i = 0u; i < n; ++i) {
                const uint64_t pages = x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::pagesFor(outDrained[i].bytes);
                if (pages > 0ULL)
                    emitCb0TlbVaNoSyncLocked(outDrained[i].iova, pages);
            }
            __asm__ volatile("dsb sy" ::: "memory");
            syncCb0TlbWaitLocked();
            __atomic_add_fetch(&gCp.tlbVaCalls, 1ULL, __ATOMIC_RELAXED);
            __atomic_add_fetch(&gCp.tlbVaPages, totalPages, __ATOMIC_RELAXED);
            usedVa = true;
        }
    }
    if (!usedVa) {
        syncCb0TlbAllLocked();
    }
    __atomic_add_fetch(&gCp.tlbBatchFlushes, 1ULL, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gCp.tlbBatchDrained, n, __ATOMIC_RELAXED);
    return n;
}

static bool setupGpuSmmuCb0(volatile uint32_t *smmu, bool allocPreempt)
{
    const bool ptWb = (__atomic_load_n(&gX1EGpuPtWb, __ATOMIC_ACQUIRE) != 0);
    // CPU-only scratch has the same lifetime as the boot GPU arena. Keep
    // the 48 KiB workspace out of the fixed-size KC __DATA segment.
    if (!gCp.clientPt.idle) {
        auto *workspace = static_cast<uint32_t *>(IOMallocZero(8192u * (sizeof(uint32_t) + sizeof(uint16_t))));
        if (!workspace) return false;
        gCp.clientPt.owner = workspace;
        gCp.clientPt.idle = reinterpret_cast<uint16_t *>(workspace + 8192u);
    }
    gCp.clientPt.count = 0;
    if (!gCp.kernPt.init(ptWb) || !gCp.clientPt.init(ptWb)) {
        IOLog("[x1e-gpu] GPU CB0 PT init failed\n");
        return false;
    }
    if (!gCp.sqe.alloc(kIovaSqe, kSizeSqe) ||
        !gCp.ring[0].alloc(kIovaRing0, kSizeRing) ||
        !gCp.memptrs[0].alloc(kIovaMemptrs0, kSizeMemptrs) ||
        !gCp.pwrup.alloc(kIovaPwrup, kSizePwrup) ||
        !gCp.scratch.alloc(kIovaScratch, kSizeScratch)) {
        IOLog("[x1e-gpu] GPU CB0 buffer alloc failed\n");
        return false;
    }
    if (!gCp.kernPt.mapBuffer(gCp.sqe) ||
        !gCp.kernPt.mapBuffer(gCp.ring[0]) ||
        !gCp.kernPt.mapBuffer(gCp.memptrs[0]) ||
        !gCp.kernPt.mapBuffer(gCp.pwrup) ||
        !gCp.kernPt.mapBuffer(gCp.scratch)) {
        IOLog("[x1e-gpu] GPU CB0 PT map failed\n");
        return false;
    }
    if (allocPreempt) {
        if (!gCp.ring[1].alloc(kIovaRing1, kSizeRing) ||
            !gCp.memptrs[1].alloc(kIovaMemptrs1, kSizeMemptrs) ||
            !gCp.smmuInfo[0].alloc(kIovaSmmuInfo0, kSizeSmmuInfo) ||
            !gCp.smmuInfo[1].alloc(kIovaSmmuInfo1, kSizeSmmuInfo) ||
            !gCp.preemptRec[0].alloc(kIovaPreemptRec0, x1e_gpu::kPreemptRecordBytes) ||
            !gCp.preemptRec[1].alloc(kIovaPreemptRec1, x1e_gpu::kPreemptRecordBytes) ||
            !gCp.kernPt.mapBuffer(gCp.ring[1]) ||
            !gCp.kernPt.mapBuffer(gCp.memptrs[1]) ||
            !gCp.kernPt.mapBuffer(gCp.smmuInfo[0]) ||
            !gCp.kernPt.mapBuffer(gCp.smmuInfo[1]) ||
            !gCp.kernPt.mapBuffer(gCp.preemptRec[0]) ||
            !gCp.kernPt.mapBuffer(gCp.preemptRec[1])) {
            IOLog("[x1e-gpu] Dual-ring preempt buffer alloc/map failed -> staying single-ring\n");
        } else {
            gCp.dualRing = static_cast<x1e_gpu::DualRingFenceState *>(
                IOMallocZero(sizeof(x1e_gpu::DualRingFenceState)));
            gCp.fenceRingMap = static_cast<x1e_gpu::FenceRingMap *>(
                IOMallocZero(sizeof(x1e_gpu::FenceRingMap)));
            gCp.queueTracker = static_cast<x1e_gpu::QueueRingTracker *>(
                IOMallocZero(sizeof(x1e_gpu::QueueRingTracker)));
            if (!gCp.dualRing || !gCp.fenceRingMap || !gCp.queueTracker) {
                IOLog("[x1e-gpu] Dual-ring preempt heap tables alloc failed -> staying single-ring\n");
            } else {
                gCp.dualRing->reset(0u);
                gCp.fenceRingMap->reset();
                gCp.queueTracker->reset();
                gCp.preemptAllocated = true;
            }
        }
    }

    volatile uint8_t *smmu8 = reinterpret_cast<volatile uint8_t *>(smmu);
    uint32_t idr1 = rd32(smmu, 0x24u);
    uint32_t idr2 = rd32(smmu, 0x28u);
    uint32_t stride = (idr1 >> 31) ? 0x10000u : 0x1000u;
    uint32_t pages  = 1u << (((idr1 >> 28) & 7u) + 1u);
    uint32_t gr1    = stride;
    uint32_t cb0    = pages * stride; // 0x20000
    gCp.cb0Off = cb0;
    uint32_t paCode = (idr2 >> 4) & 0xFu;
    constexpr uint32_t kAsid = 2u;

    wr32(smmu, cb0 + 0x00u, 0u);
    wr32(smmu, cb0 + 0x58u, 0xFFFFFFFFu);

    wr32(smmu, gr1 + 0u, 0x0001F300u);       // CBAR[0]
    wr32(smmu, gr1 + 0x800u, 0x00000001u);   // CBA2R[0]: VA64
    // TCR: both TTBR0 (39-bit client) and TTBR1 (39-bit kernel) active!
    // When x1e-gpu-pt-wb=1: IRGN=WBWA (1<<8), ORGN=WBWA (1<<10), SH=Inner (3<<12) so SMMU page-table
    // walks stay cache-coherent with CPU WB page tables and hit LLCC_GPUHTW instead of bypassing to DRAM.
    // Fallback (x1e-gpu-pt-wb=0): NC walks + Outer Shareable (0x2000).
    const uint32_t tcrHalf = ptWb ? (0x3500u | 25u) : (0x2000u | 25u);
    uint32_t tcr = (2u << 30) | (tcrHalf << 16) | tcrHalf;
    wr32(smmu, cb0 + 0x30u, tcr);
    wr32(smmu, cb0 + 0x10u, (7u << 15) | (1u << 4) | paCode);
    wr64(smmu8, cb0 + 0x20u, (static_cast<uint64_t>(kAsid) << 48) | gCp.clientPt.pagePhys[0]); // TTBR0 client
    wr64(smmu8, cb0 + 0x28u, (static_cast<uint64_t>(kAsid) << 48) | gCp.kernPt.pagePhys[0]);   // TTBR1 kernel
    // MAIR0: idx0=0x44 (NC), idx1=0xFF (WBWA), idx2=0x04 (Device), idx3=0xF4 (Inner-NC Outer-WBRWA / LLCC)
    wr32(smmu, cb0 + 0x38u, 0xF404FF44u);
    wr32(smmu, cb0 + 0x3Cu, 0u);

    wr32(smmu, cb0 + 0x618u, 0u);          // TLBIALL
    wr32(smmu, cb0 + 0x7F0u, 0xFFFFFFFFu); // TLBSYNC
    for (unsigned i = 0; i < 10000u && (rd32(smmu, cb0 + 0x7F4u) & 1u); i++) IODelay(1);

    wr32(smmu, cb0 + 0x00u, 0x00001167u);  // Enable CB0

    // Set CB0 ACTLR = 0x301 by default (optional x1e-gpu-actlr boot-arg for A/B experiments) and sync TLB
    uint32_t actlrVal = 0x301u;
    PE_parse_boot_argn("x1e-gpu-actlr", &actlrVal, sizeof(actlrVal));
    wr32(smmu, cb0 + 0x04u, actlrVal);
    wr32(smmu, cb0 + 0x618u, 0u);
    wr32(smmu, cb0 + 0x7F0u, 0xFFFFFFFFu);
    for (unsigned i = 0; i < 10000u && (rd32(smmu, cb0 + 0x7F4u) & 1u); i++) IODelay(1);

    // Route SID 0 & SID 1 -> CB0 via SMR[0/1] + S2CR[0/1]
    for (uint32_t s = 0; s < 2u; s++) {
        wr32(smmu, 0xC00u + s * 4u, 0u);                 // S2CR: Translation -> CB0
        wr32(smmu, 0x800u + s * 4u, 0x80000000u | s);    // SMR: VALID | SID=s
    }

    IOLog("[x1e-gpu] GPU_SMMU CB0 ready (kPt=%u cPt=%u): SCTLR=%#x ACTLR=%#x TCR=%#x TTBR0=%#llx TTBR1=%#llx\n",
          gCp.kernPt.used, gCp.clientPt.used, rd32(smmu, cb0 + 0x00u), rd32(smmu, cb0 + 0x04u),
          rd32(smmu, cb0 + 0x30u),
          (unsigned long long)((static_cast<uint64_t>(kAsid) << 48) | gCp.clientPt.pagePhys[0]),
          (unsigned long long)((static_cast<uint64_t>(kAsid) << 48) | gCp.kernPt.pagePhys[0]));
    return true;
}

static void ringEmitOn(uint32_t r, const uint32_t *words, uint32_t count)
{
    constexpr uint32_t kRingDwords = kSizeRing / 4u;
    uint32_t w = gCp.wptr[r];
    volatile uint32_t *buf = gCp.ring[r].cpu;
    for (uint32_t i = 0; i < count; i++) {
        buf[w] = words[i];
        w = (w + 1u) % kRingDwords;
    }
    gCp.wptr[r] = w;
}

static void ringEmit(const uint32_t *words, uint32_t count)
{
    ringEmitOn(0u, words, count);
}

static bool ringSubmitAndWait(volatile uint32_t *gpu, volatile uint32_t *smmu,
                              const uint32_t *words, uint32_t count, const char *label)
{
    uint32_t fence = static_cast<uint32_t>(++gCp.seqno);
    ringEmit(words, count);

    // Append CP_MEM_WRITE (0x3d) to memptrs[0] + 4 (fence slot) + CP_WAIT_MEM_WRITES (0x12)
    uint32_t tail[5];
    tail[0] = pm4Type7(0x3Du, 3u);
    tail[1] = static_cast<uint32_t>(kIovaMemptrs0 + 4u);
    tail[2] = static_cast<uint32_t>((kIovaMemptrs0 + 4u) >> 32);
    tail[3] = fence;
    tail[4] = pm4Type7(0x12u, 0u);
    ringEmit(tail, 5u);

    __asm__ volatile("dsb sy" ::: "memory");
    gpuWr(gpu, kRegCpRbWptr, gCp.wptr[0]);

    for (unsigned t = 0; t < 2000u; t++) {
        uint32_t done = gCp.memptrs[0].cpu[1];
        if (done == fence) {
            IOLog("[x1e-gpu] CP[%s] FENCE=%u DONE (%u00us) rptr=%u wptr=%u RBBM=%#x\n",
                  label, fence, t, gCp.memptrs[0].cpu[0], gCp.wptr[0], gpuRd(gpu, kRegRbbmStatus));
            return true;
        }
        IODelay(100);
    }

    IOLog("[x1e-gpu] CP[%s] TIMEOUT fence=%u got=%u rptr=%u hw_rptr=%u wptr=%u RBBM=%#x INT0=%#x CP_FLT=%#x CB0_FSR=%#x\n",
          label, fence, gCp.memptrs[0].cpu[1], gCp.memptrs[0].cpu[0], gpuRd(gpu, kRegCpRbRptr), gCp.wptr[0],
          gpuRd(gpu, kRegRbbmStatus), gpuRd(gpu, kRegRbbmInt0Status), gpuRd(gpu, kRegCpHwFault),
          rd32(smmu, 0x20000u + 0x58u));
    return false;
}

// ---------------------------------------------------------------------------
// SCM PAS 13 ZAP shader load (qcom_mdt_load) & CP SMMU aperture
// ---------------------------------------------------------------------------
struct ScmRes { int64_t a0; uint64_t a1; uint32_t resumes; };

static ScmRes scmCall(uint64_t fn, uint64_t arginfo, uint64_t p0, uint64_t p1, uint64_t p2, uint64_t p3 = 0)
{
    uint64_t first = fn, a6 = 0;
    uint32_t resumes = 0, busy = 0;
    for (unsigned i = 0; i < 10000u; i++) {
        register uint64_t x0 __asm__("x0") = first;
        register uint64_t x1 __asm__("x1") = arginfo;
        register uint64_t x2 __asm__("x2") = p0;
        register uint64_t x3 __asm__("x3") = p1;
        register uint64_t x4 __asm__("x4") = p2;
        register uint64_t x5 __asm__("x5") = p3;
        register uint64_t x6 __asm__("x6") = a6;
        register uint64_t x7 __asm__("x7") = 0;
        __asm__ volatile("smc #0"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                         :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
        if (x0 == 1) { first = 1; a6 = x6; resumes++; continue; }
        if (static_cast<int64_t>(x0) == -12 && busy++ < 20) { first = fn; a6 = 0; IOSleep(30); continue; }
        return { static_cast<int64_t>(x0), x1, resumes };
    }
    return { -1000, 0, resumes };
}

static bool loadZapAndExitSecureMode(volatile uint32_t *gpu, volatile uint32_t *smmu)
{
    if (x1e_zap_fw_size < 52u || x1e_zap_fw[0] != 0x7F || x1e_zap_fw[1] != 'E' ||
        x1e_zap_fw[2] != 'L' || x1e_zap_fw[3] != 'F') {
        IOLog("[x1e-gpu] ZAP fw not embedded or invalid (%u bytes)\n", x1e_zap_fw_size);
        return false;
    }
    uint32_t phoff = u32le(x1e_zap_fw + 28);
    uint16_t phent = u16le(x1e_zap_fw + 42), phnum = u16le(x1e_zap_fw + 44);
    if (phent != 32u || phnum < 2u || phnum > 16u || phoff + phnum * 32u > x1e_zap_fw_size)
        return false;

    auto ph = [&](uint32_t i, uint32_t f) { return u32le(x1e_zap_fw + phoff + i * 32u + f * 4u); };
    uint32_t hashIdx = 0;
    for (uint32_t i = 1; i < phnum; i++) {
        if (((ph(i, 6) >> 24) & 7u) == 2u) { hashIdx = i; break; }
    }
    if (!hashIdx) return false;

    uint64_t lo = ~0ULL, hi = 0;
    bool relocate = false;
    for (uint32_t i = 0; i < phnum; i++) {
        if (ph(i, 0) != 1u || ((ph(i, 6) >> 24) & 7u) == 2u || !ph(i, 5)) continue;
        if (ph(i, 6) & (1u << 27)) relocate = true;
        if (ph(i, 3) < lo) lo = ph(i, 3);
        uint64_t end = (static_cast<uint64_t>(ph(i, 3)) + ph(i, 5) + 0xFFFULL) & ~0xFFFULL;
        if (end > hi) hi = end;
    }
    if (lo >= hi || hi - lo > kZapBytes) return false;

    uint32_t ehdrBytes = ph(0, 4), hashBytes = ph(hashIdx, 4), hashOff = ph(hashIdx, 1);
    uint32_t metaBytes = (ehdrBytes + hashBytes + 0xFFFu) & ~0xFFFu;

    // Allocate 4K-aligned physically contiguous metadata page (NC so TZ sees it immediately)
    IOBufferMemoryDescriptor *metaMd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        metaBytes, 0x000000FFFFFFF000ULL);
    if (!metaMd) {
        IOLog("[x1e-gpu] ZAP metadata alloc failed\n");
        return false;
    }
    metaMd->prepare(kIODirectionInOut);
    IOMemoryMap *metaMap = metaMd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!metaMap) { metaMd->release(); return false; }
    volatile uint8_t *metaCpu = reinterpret_cast<volatile uint8_t *>(metaMap->getVirtualAddress());
    for (uint32_t i = 0; i < metaBytes; i++) metaCpu[i] = 0;
    for (uint32_t i = 0; i < ehdrBytes; i++) metaCpu[i] = x1e_zap_fw[i];
    for (uint32_t i = 0; i < hashBytes; i++) metaCpu[ehdrBytes + i] = x1e_zap_fw[hashOff + i];
    __asm__ volatile("dsb sy" ::: "memory");
    IOByteCount segLen = 0;
    IOPhysicalAddress metaPhys = metaMd->getPhysicalSegment(0, &segLen);

    auto scmPil = [](uint32_t cmd) -> uint64_t { return 0x42000000ULL | (0x02ULL << 8) | cmd; };

    // G-1: serialize TrustZone PAS calls across kexts via global X1EScmLockGuard.
    X1EScmLockGuard scmGuard(0x47505501u /* 'GPU1' */);

    // 1. PAS_INIT_IMAGE (0x01)
    ScmRes r1 = scmCall(scmPil(0x01u), 2u | (2u << 6), kGpuPasId, metaPhys, 0);
    IOLog("[x1e-gpu] ZAP PAS_INIT_IMAGE: a0=%lld a1=%#llx resumes=%u\n",
          (long long)r1.a0, (unsigned long long)r1.a1, r1.resumes);
    if (r1.a0 || r1.a1) { metaMap->release(); metaMd->release(); return false; }

    // 2. PAS_MEM_SETUP (0x02)
    if (relocate) {
        ScmRes r2 = scmCall(scmPil(0x02u), 3u, kGpuPasId, kZapPhys, hi - lo);
        IOLog("[x1e-gpu] ZAP PAS_MEM_SETUP(%#llx, %#llx): a0=%lld a1=%#llx resumes=%u\n",
              (unsigned long long)kZapPhys, (unsigned long long)(hi - lo),
              (long long)r2.a0, (unsigned long long)r2.a1, r2.resumes);
        if (r2.a0 || r2.a1) { metaMap->release(); metaMd->release(); return false; }
    }

    // 3. Copy PT_LOAD segments into gpu-microcode reserved memory, then unmap CPU view
    {
        IODeviceMemory *zm = IODeviceMemory::withRange(kZapPhys, kZapBytes);
        IOMemoryMap *zmap = zm ? zm->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        if (zm) zm->release();
        if (!zmap) { metaMap->release(); metaMd->release(); return false; }
        volatile uint8_t *dst = reinterpret_cast<volatile uint8_t *>(zmap->getVirtualAddress());
        uint64_t base = relocate ? lo : kZapPhys;
        for (uint32_t i = 0; i < phnum; i++) {
            if (ph(i, 0) != 1u || ((ph(i, 6) >> 24) & 7u) == 2u || !ph(i, 5)) continue;
            uint64_t at = ph(i, 3) - base;
            uint32_t fsz = ph(i, 4), msz = ph(i, 5), foff = ph(i, 1);
            for (uint32_t b = 0; b < fsz; b++) dst[at + b] = x1e_zap_fw[foff + b];
            for (uint32_t b = fsz; b < msz; b++) dst[at + b] = 0;
        }
        __asm__ volatile("dsb sy" ::: "memory");
        zmap->release();
    }

    // 4. PAS_AUTH_AND_RESET (0x05)
    ScmRes r3 = scmCall(scmPil(0x05u), 1u, kGpuPasId, 0, 0);
    IOLog("[x1e-gpu] ZAP PAS_AUTH_AND_RESET: a0=%lld a1=%#llx resumes=%u\n",
          (long long)r3.a0, (unsigned long long)r3.a1, r3.resumes);
    metaMap->release();
    metaMd->release();
    if (r3.a0 || r3.a1) return false;

    // 5. CP_SET_SECURE_MODE (0x66) 0 -> exit secure mode!
    uint32_t secWords[2] = { pm4Type7(0x66u, 1u), 0u };
    bool ok = ringSubmitAndWait(gpu, smmu, secWords, 2u, "SET_SECURE_MODE_0");
    IOLog("[x1e-gpu] ZAP + non-secure mode: %s (RBBM_STATUS3=%#x)\n",
          ok ? "SUCCESS" : "FAILED", gpuRd(gpu, kRegRbbmStatus3));
    return ok;
}

static void attachGpuIrq(volatile uint32_t *gpuVa)
{
    uint32_t wantIrq = 0u;
    PE_parse_boot_argn("x1e-gpu-irq", &wantIrq, sizeof(wantIrq));
    if (!wantIrq) {
        IOLog("[x1e-gpu] GPU fence IRQ disabled (x1e-gpu-irq=0, using poll)\n");
        return;
    }

    // Clear any stale pending interrupt bits before unmasking SPI 300 in GICD
    uint32_t stale = gpuRd(gpuVa, kRegRbbmInt0Status);
    if (stale) gpuWr(gpuVa, kRegRbbmIntClearCmd, stale);

    uint32_t readback = 0;
    uint64_t router = ~0ULL;
    IOReturn rc = armcpu_spi_attach(kGpuSpiIntid, false, gpuIrqHandler, nullptr, &readback, &router);
    if (rc != kIOReturnSuccess) {
        IOLog("[x1e-gpu] GPU SPI %u attach FAILED rc=%#x -> fallback to poll\n", kGpuSpiIntid, rc);
        return;
    }
    gCp.irqAttached = true;

    // Self-test: emit a CP_NOP + CACHE_CLEAN fence with IRQ bit (bit 31) set and verify SPI 300 fires.
    uint64_t beforeIrq = __atomic_load_n(&gCp.irqFence, __ATOMIC_ACQUIRE);
    uint64_t fence = gCp.seqno + 1ULL;
    __atomic_store_n(&gCp.seqno, fence, __ATOMIC_RELEASE);
    uint32_t probe[7] = {
        pm4Type7(0x10u, 0u),                  // CP_NOP
        pm4Type7(0x46u, 4u),                  // CP_EVENT_WRITE7 CACHE_CLEAN | WRITE_ENABLED | IRQ
        0x31u | (1u << 27) | (1u << 31),
        static_cast<uint32_t>(kIovaMemptrs0 + 4u),
        static_cast<uint32_t>((kIovaMemptrs0 + 4u) >> 32),
        static_cast<uint32_t>(fence),
        pm4Type7(0x12u, 0u),                  // CP_WAIT_MEM_WRITES
    };
    ringEmit(probe, 7u);
    __asm__ volatile("dsb sy" ::: "memory");
    gpuWr(gpuVa, kRegCpRbWptr, gCp.wptr[0]);

    bool fired = false;
    for (unsigned t = 0; t < 500u; t++) {
        if (__atomic_load_n(&gCp.irqFence, __ATOMIC_ACQUIRE) > beforeIrq) {
            fired = true;
            break;
        }
        IODelay(100);
    }

    if (fired) {
        __atomic_store_n(&gCp.irqEnabled, true, __ATOMIC_RELEASE);
        IOLog("[x1e-gpu] *** GPU fence IRQ ACTIVE: INTID=%u rb=%#x router=%#llx total=%llu fence=%llu seen=%#x ***\n",
              kGpuSpiIntid, readback, static_cast<unsigned long long>(router),
              static_cast<unsigned long long>(gCp.irqTotal),
              static_cast<unsigned long long>(gCp.irqFence), gCp.irqSeenMask);
    } else {
        __atomic_store_n(&gCp.irqEnabled, false, __ATOMIC_RELEASE);
        IOLog("[x1e-gpu] GPU fence IRQ self-test NO IRQ (INTID=%u rb=%#x router=%#llx INT0=%#x done=%u/%u) -> fallback to poll\n",
              kGpuSpiIntid, readback, static_cast<unsigned long long>(router),
              gpuRd(gpuVa, kRegRbbmInt0Status), gCp.memptrs[0].cpu[1], static_cast<uint32_t>(fence));
    }
}

static bool programA740HwAndRingLocked(volatile uint32_t *gpuVa,
                                       volatile uint32_t *smmuVa,
                                       volatile uint32_t *gmuCoreVa,
                                       bool isRecovery)
{
    // A740 / X1-85 hw_init
    gpuWr(gpuVa, kRegGbifHalt, 0); (void)gpuRd(gpuVa, kRegGbifHalt);
    gpuWr(gpuVa, kRegRbbmGbifHalt, 0); (void)gpuRd(gpuVa, kRegRbbmGbifHalt);
    gpuWr(gpuVa, kRegSecvidTsbCntl, 0);
    gpuWr64(gpuVa, kRegSecvidTsbBase, 0);
    gpuWr(gpuVa, kRegSecvidTsbSize, 0);

    gmuWr(gmuCoreVa, kRegGmuCgcMode, 0x00020202u);
    gmuWr(gmuCoreVa, kRegGmuCgcDelay, 0x00010111u);
    gmuWr(gmuCoreVa, kRegGmuCgcHyst, 0x00005555u);
    if (gpuRd(gpuVa, kRegRbbmClockCntl) != 0x8AA8AA82u) {
        for (unsigned i = 0; i < sizeof(kA740Hwcg) / sizeof(kA740Hwcg[0]); i++)
            gpuWr(gpuVa, kA740Hwcg[i][0], kA740Hwcg[i][1]);
        gpuWr(gpuVa, kRegRbbmClockCntl, 0x8AA8AA82u);
    }

    gpuWr(gpuVa, kRegRbbmGbifClientQos, 0x02120212u);
    gpuWr(gpuVa, kRegUcheGbifGxConfig, 0x010240E0u);
    if (__atomic_load_n(&gX1EGpuLlcc, __ATOMIC_ACQUIRE) != 0) {
        // Activate GPU-side LLCC system cache tagging (SCID=9 = LLCC_GPU) inside GX GPU MMIO.
        gpuWr(gpuVa, kRegGbifScacheCntl1, kGbifScacheCntl1Scid9);
        gpuWr(gpuVa, kRegGbifScacheCntl0, kGbifScacheCntl0Scid9);
        if (!isRecovery) {
            IOLog("[x1e-gpu] LLCC GPU SCID=9 active: GBIF_SCACHE_CNTL0=%#x CNTL1=%#x\n",
                  gpuRd(gpuVa, kRegGbifScacheCntl0), gpuRd(gpuVa, kRegGbifScacheCntl1));
        }
    } else {
        gpuWr(gpuVa, kRegGbifScacheCntl1, 0u);
        gpuWr(gpuVa, kRegGbifScacheCntl0, 0u);
    }
    gpuWr(gpuVa, kRegRbbmPerfctrBusyMask, 0xFFFFFFFFu);
    gpuWr64(gpuVa, kRegUcheTrapBase, 0x1FFFFFFFFF000ULL);
    gpuWr64(gpuVa, kRegUcheWriteThruBase, 0x1FFFFFFFFF000ULL);
    gpuWr64(gpuVa, kRegUcheGmemMin, 0x01000000ULL);
    gpuWr64(gpuVa, kRegUcheGmemMax, 0x01000000ULL + 3ULL * 0x100000ULL - 1ULL); // 3 MiB GMEM
    gpuWr(gpuVa, kRegUcheCacheWays, 1u << 23);
    gpuWr(gpuVa, kRegCpAhbCntl, 1u);
    gpuWr(gpuVa, kRegRbbmPerfctrCntl, 1u);
    gpuWr(gpuVa, kRegRbbmHangIntCntl, (1u << 30) | 0xCFFFFFu);
    gpuWr(gpuVa, kRegUcheClientPf, (1u << 7) | 1u);

    gpuWr(gpuVa, kRegCpProtectCntl, (1u << 0) | (1u << 1) | (1u << 3));
    for (unsigned i = 0; i < sizeof(kA730Protect) / sizeof(kA730Protect[0]); i++)
        gpuWr(gpuVa, kRegCpProtect + kA730Protect[i][0], kA730Protect[i][1]);

    gpuWr(gpuVa, kRegUcheCmdqConfig, (6u << 16) | (6u << 12) | (9u << 8) | (1u << 3) | (1u << 2) | 2u);
    gpuWr(gpuVa, kRegCpAprivCntl, 0x6Fu);
    gpuWr(gpuVa, kRegCpBvAprivCntl, 0x0Fu);
    gpuWr(gpuVa, kRegCpLpacAprivCntl, 0x0Fu);
    gpuWr(gpuVa, kRegRbCmpDbgEcoCntl, gpuRd(gpuVa, kRegRbCmpDbgEcoCntl) | (1u << 11));

    // UBWC 4.0 config
    gpuWr(gpuVa, kRegRbNcModeCntl, (1u << 11) | (1u << 4) | (3u << 1));
    gpuWr(gpuVa, kRegTpl1NcModeCntl, 3u << 1);
    gpuWr(gpuVa, kRegSpNcModeCntl, (2u << 4) | (3u << 1));
    for (uint32_t pipe = 1u; pipe <= 2u; pipe++) {
        gpuWr(gpuVa, kRegCpApertureHost, pipe << 12);
        gpuWr(gpuVa, kRegGrasNcModeCntl, 3u << 5);
    }
    gpuWr(gpuVa, kRegCpApertureHost, 0u);
    gpuWr(gpuVa, kRegUcheModeCntl, 3u << 21);
    gpuWr(gpuVa, kRegRbbmNcModeCntl, 1u);
    gpuWr(gpuVa, kRegRbbmInt0Mask, 0x33D283C2u);
    gpuWr64(gpuVa, kRegCpSqeInstrBase, kIovaSqe);

    // Program Ring 0 (32 KiB, block=32 -> CP_RB_CNTL = (2<<8)|12 = 0x20c)
    gCp.wptr[0] = 0u;
    gCp.wptr[1] = 0u;
    gCp.currentRing[0] = true;
    gCp.currentRing[1] = false;
    gCp.restoreWptr[0] = false;
    gCp.restoreWptr[1] = false;
    gCp.memptrs[0].cpu[0] = 0u;
    if (gCp.preemptAllocated) {
        gCp.memptrs[1].cpu[0] = 0u;
        for (uint32_t i = 0; i < (kSizeRing / 4u); i++)
            gCp.ring[1].cpu[i] = 0u;
        gpuWr(gpuVa, kRegRbCtxSwitchGmem, 1u);
        gpuWr(gpuVa, kRegCpCtxSwitchSmmuInfo, 0u);
        gpuWr(gpuVa, kRegCpCtxSwitchSmmuInfo + 1u, 0u);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    gpuWr64(gpuVa, kRegCpRbBase, kIovaRing0);
    gpuWr(gpuVa, kRegCpRbCntl, 0x020Cu);
    gpuWr64(gpuVa, kRegCpRbRptrAddr, kIovaMemptrs0);
    gpuWr64(gpuVa, kRegCpBvRbRptrAddr, kIovaMemptrs0 + 8u);
    gpuWr(gpuVa, kRegCpRbWptr, 0u);
    gpuWr(gpuVa, kRegCpScratch2, 0u);

    // Build pwrup_reglist (16-byte header + 16 {reg, val} preemption pairs)
    volatile uint8_t *pwBytes = reinterpret_cast<volatile uint8_t *>(gCp.pwrup.cpu);
    for (uint32_t i = 0; i < 16u; i++) pwBytes[i] = 0;
    uint32_t pwCount = sizeof(kA740PwrupRegs) / sizeof(kA740PwrupRegs[0]);
    pwBytes[13] = static_cast<uint8_t>(pwCount); // preemption count
    for (uint32_t i = 0; i < pwCount; i++) {
        gCp.pwrup.cpu[4u + i * 2u]     = kA740PwrupRegs[i];
        gCp.pwrup.cpu[4u + i * 2u + 1] = gpuRd(gpuVa, kA740PwrupRegs[i]);
    }
    __asm__ volatile("dsb sy" ::: "memory");

    // Start SQE microcontroller!
    gpuWr(gpuVa, kRegCpSqeCntl, 1u);

    // Submit CP_THREAD_CONTROL (0x17) + CP_ME_INIT (0x48)
    uint32_t cpInit[10] = {
        pm4Type7(0x17u, 1u),
        1u << 27, // CONCURRENT_BIN_DISABLE
        pm4Type7(0x48u, 7u),
        (1u << 0) | (1u << 1) | (1u << 3) | (1u << 6) | (1u << 8),
        0x00000003u,
        0x20000000u,
        0x00000002u,
        static_cast<uint32_t>(kIovaPwrup),
        static_cast<uint32_t>(kIovaPwrup >> 32),
        1u << 31,
    };
    if (!ringSubmitAndWait(gpuVa, smmuVa, cpInit, 10u, isRecovery ? "REC_ME_INIT" : "ME_INIT"))
        return false;

    // Submit real hardware CP_MEM_WRITE (0x3d) into scratch buffer!
    const uint32_t magic = isRecovery ? (0x5E9A7501u ^ static_cast<uint32_t>(gCp.recoveries + 1u)) : 0x5E9A7501u;
    gCp.scratch.cpu[0] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t wrCmd[4] = {
        pm4Type7(0x3Du, 3u),
        static_cast<uint32_t>(kIovaScratch),
        static_cast<uint32_t>(kIovaScratch >> 32),
        magic,
    };
    if (!ringSubmitAndWait(gpuVa, smmuVa, wrCmd, 4u, isRecovery ? "REC_MEM_WRITE" : "MEM_WRITE"))
        return false;

    uint32_t got = gCp.scratch.cpu[0];
    IOLog("[x1e-gpu] *** GPU HARDWARE PM4 EXECUTION (%s): scratch=%#x (expect %#x -> %s) ***\n",
          isRecovery ? "RECOVERY" : "BOOT", got, magic, (got == magic) ? "MATCH!" : "MISMATCH");
    return (got == magic);
}

// G2 Hang Recovery: snapshot GPU/SMMU state, halt GBIF, clear CB0 faults,
// pulse RBBM_SW_RESET_CMD, re-initialize A740/X1-85 hardware & Ring 0, and
// wake any waiters blocked on stale fences. Caller must hold gCp.lock.
static bool recoverHungGpuLocked(const char *reason)
{
    volatile uint32_t *gpu = gCp.gpu;
    volatile uint32_t *smmu = gCp.smmu;
    volatile uint32_t *gmuCore = gCp.gmuCore;
    if (!gpu || !smmu || !gmuCore) return false;

    uint32_t fsr = rd32(smmu, gCp.cb0Off + 0x58u);
    uint64_t far = static_cast<uint64_t>(rd32(smmu, gCp.cb0Off + 0x60u)) |
                   (static_cast<uint64_t>(rd32(smmu, gCp.cb0Off + 0x64u)) << 32);
    uint32_t fsynr0 = rd32(smmu, gCp.cb0Off + 0x68u);
    IOLog("[x1e-gpu] HANG RECOVERY START (reason=%s): seqno=%llu done=%u/%u rptr=%u/%u wptr=%u/%u loaded=%u armed=%u RBBM=%#x STATUS3=%#x INT0=%#x CP_FLT=%#x CB0_FSR=%#x FAR=%#llx FSYNR0=%#x\n",
          reason ? reason : "unknown",
          static_cast<unsigned long long>(gCp.seqno),
          gCp.memptrs[0].cpu[1], gCp.preemptAllocated ? gCp.memptrs[1].cpu[1] : 0u,
          gCp.memptrs[0].cpu[0], gpuRd(gpu, kRegCpRbRptr), gCp.wptr[0],
          gCp.preemptAllocated ? gCp.wptr[1] : 0u, gCp.preempt.loadedRing, gCp.preempt.armed ? 1u : 0u,
          gpuRd(gpu, kRegRbbmStatus), gpuRd(gpu, kRegRbbmStatus3),
          gpuRd(gpu, kRegRbbmInt0Status), gpuRd(gpu, kRegCpHwFault),
          fsr, static_cast<unsigned long long>(far), fsynr0);

    // 0. Release preemption keepalive before reset
    if (gCp.preemptAllocated) {
        gmuWr(gmuCore, kRegGmuPreemptKeepalive, 0u);
        __asm__ volatile("dsb sy" ::: "memory");
    }

    // 1. Mask RBBM interrupts during reset and halt SQE
    gpuWr(gpu, kRegRbbmInt0Mask, 0u);
    gpuWr(gpu, kRegCpSqeCntl, 0u);

    // 2. Halt GBIF pending transactions (GX side + client + arbiter; cf. MIT UniXNU_Adreno740 busHalt)
    gpuWr(gpu, kRegRbbmGbifHalt, 1u);
    for (unsigned i = 0; i < 5000u && !(gpuRd(gpu, kRegRbbmGbifHaltAck) & 1u); i++)
        IODelay(10);
    gpuWr(gpu, kRegGbifHalt, 1u);
    for (unsigned i = 0; i < 5000u && !(gpuRd(gpu, kRegGbifHaltAck) & 1u); i++)
        IODelay(10);
    gpuWr(gpu, kRegGbifHalt, 3u);
    for (unsigned i = 0; i < 5000u && ((gpuRd(gpu, kRegGbifHaltAck) & 3u) != 3u); i++)
        IODelay(10);

    // 3. Clear any stalled / pending GPU SMMU CB0 fault and flush TLB (lock order: gCp.lock -> gCp.ptLock)
    if (gCp.ptLock)
        IOLockLock(gCp.ptLock);
    uint32_t curFsr = rd32(smmu, gCp.cb0Off + 0x58u);
    if (curFsr) {
        wr32(smmu, gCp.cb0Off + 0x08u, 1u); // CB0_RESUME: TNR=1 (terminate stalled tx)
        wr32(smmu, gCp.cb0Off + 0x58u, curFsr);
    }
    syncCb0TlbAllLocked();
    if (gCp.ptLock)
        IOLockUnlock(gCp.ptLock);

    // 4. Pulse RBBM_SW_RESET_CMD (dword 0x00043)
    gpuWr(gpu, kRegRbbmSwResetCmd, 1u);
    (void)gpuRd(gpu, kRegRbbmSwResetCmd);
    IODelay(200);
    gpuWr(gpu, kRegRbbmSwResetCmd, 0u);
    (void)gpuRd(gpu, kRegRbbmSwResetCmd);
    IODelay(200);

    // 5. Re-initialize A740/X1-85 hardware, Ring 0, SQE, ME_INIT, and MEM_WRITE self-test
    bool ok = programA740HwAndRingLocked(gpu, smmu, gmuCore, true);

    // 6. Re-exit secure mode if ZAP was previously authenticated
    if (ok && gCp.zapLoaded) {
        uint32_t secWords[2] = { pm4Type7(0x66u, 1u), 0u };
        ok = ringSubmitAndWait(gpu, smmu, secWords, 2u, "REC_SET_SECURE_MODE_0");
    }

    // 7. Clear stale RBBM interrupts and restore mask
    uint32_t stale = gpuRd(gpu, kRegRbbmInt0Status);
    if (stale) gpuWr(gpu, kRegRbbmIntClearCmd, stale);
    gpuWr(gpu, kRegRbbmInt0Mask, 0x33D283C2u);

    if (ok) {
        // Re-initialize preemption records/SMMU info and reset scheduler (keep dead flag)
        if (gCp.preemptAllocated) {
            const uint32_t curSeq = static_cast<uint32_t>(gCp.seqno);
            for (uint32_t r = 0; r < 2u; r++) {
                gCp.memptrs[r].cpu[1] = curSeq;
                gCp.memptrs[r].cpu[3] = curSeq;
                x1e_gpu::writePreemptRecord(
                    reinterpret_cast<uint8_t *>(const_cast<uint32_t *>(gCp.preemptRec[r].cpu)),
                    (r == 0u) ? kIovaRing0 : kIovaRing1,
                    (r == 0u) ? kIovaMemptrs0 : kIovaMemptrs1,
                    ((r == 0u) ? kIovaMemptrs0 : kIovaMemptrs1) + 8u,
                    0x020Cu, 0u);
            }
            __asm__ volatile("dsb sy" ::: "memory");
            gCp.preempt.reset(0u, true);
            if (gCp.queueTracker)
                gCp.queueTracker->reset();
            if (gCp.statusLock && gCp.dualRing) {
                IOInterruptState ist = IOSimpleLockLockDisableInterrupt(gCp.statusLock);
                gCp.dualRing->reset(curSeq);
                IOSimpleLockUnlockEnableInterrupt(gCp.statusLock, ist);
            }
        }
        __atomic_add_fetch(&gCp.recoveries, 1ULL, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gCp.suspends, 1ULL, __ATOMIC_RELAXED);
        uint32_t ep = __atomic_add_fetch(&gCp.recoveryEpoch, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&gCp.poisoned, false, __ATOMIC_RELEASE);
        updateSharedStatus();
        __atomic_add_fetch(&gCp.irqEpoch, 1u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gCp.irqEpoch)));
        IOLog("[x1e-gpu] *** GPU HANG RECOVERY SUCCEEDED (reason=%s, resets=%llu, epoch=%u, RBBM_STATUS3=%#x) ***\n",
              reason ? reason : "unknown",
              static_cast<unsigned long long>(gCp.recoveries), ep,
              gpuRd(gpu, kRegRbbmStatus3));
        return true;
    }

    __atomic_add_fetch(&gCp.recoveryFailures, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&gCp.poisoned, true, __ATOMIC_RELEASE);
    updateSharedStatus();
    __atomic_add_fetch(&gCp.irqEpoch, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gCp.irqEpoch)));
    IOLog("[x1e-gpu] *** GPU HANG RECOVERY FAILED (reason=%s, failures=%llu) ***\n",
          reason ? reason : "unknown",
          static_cast<unsigned long long>(gCp.recoveryFailures));
    return false;
}

static void initPreemptPagesLocked();
static void servicePreemptLocked();

// G-2a: Fast transparent resume from GMU Slumber power collapse (caller holds gCp.lock).
// Does NOT touch faults/recoveryEpoch/poisoned and preserves monotonic gCp.seqno & completed fences.
static bool wakeFromSlumberLocked()
{
    if (!__atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE))
        return true;

    volatile uint32_t *gpu = gCp.gpu;
    volatile uint32_t *smmu = gCp.smmu;
    volatile uint32_t *gmuCore = gCp.gmuCore;
    if (!gpu || !smmu || !gmuCore)
        return false;

    const uint64_t tWakeStart = readCntvctEl0();
    bool coldFallback = false;
    if (!x1eGmuPowerUpFromSlumber(6u, &coldFallback)) {
        __atomic_add_fetch(&gCp.slumberFailures, 1ULL, __ATOMIC_RELAXED);
        return false;
    }

    const uint64_t curSeq = gCp.seqno;
    const uint32_t curSeq32 = static_cast<uint32_t>(curSeq);

    bool ok = programA740HwAndRingLocked(gpu, smmu, gmuCore, false);
    if (ok && gCp.zapLoaded) {
        uint32_t secWords[2] = { pm4Type7(0x66u, 1u), 0u };
        ok = ringSubmitAndWait(gpu, smmu, secWords, 2u, "SLUMBER_SET_SECURE_MODE_0");
    }
    if (!ok) {
        IOLog("[x1e-gpu] Slumber wake CP/Ring init FAILED\n");
        __atomic_add_fetch(&gCp.slumberFailures, 1ULL, __ATOMIC_RELAXED);
        return false;
    }

    // Clear stale interrupts & restore mask
    uint32_t stale = gpuRd(gpu, kRegRbbmInt0Status);
    if (stale)
        gpuWr(gpu, kRegRbbmIntClearCmd, stale);
    gpuWr(gpu, kRegRbbmInt0Mask, 0x33D283C2u);

    // Sync ring completion counters & dual-ring state back to curSeq without touching faults/epoch
    gCp.seqno = curSeq;
    gCp.memptrs[0].cpu[1] = curSeq32;
    gCp.memptrs[0].cpu[3] = curSeq32;
    if (gCp.preemptAllocated) {
        gCp.memptrs[1].cpu[1] = curSeq32;
        gCp.memptrs[1].cpu[3] = curSeq32;
        initPreemptPagesLocked();
        if (gCp.preemptReady && !gCp.preempt.dead) {
            const uint64_t post0 = kIovaMemptrs0 + 64u;
            uint32_t primeRing0[22] = {
                pm4Type7(0x56u, 12u),
                0u, 0u, 0u,
                1u, static_cast<uint32_t>(kIovaPreemptRec0), static_cast<uint32_t>(kIovaPreemptRec0 >> 32),
                3u, 0u, 0u,
                4u, 0u, 0u,
                pm4Type7(0x55u, 3u),
                static_cast<uint32_t>(post0), static_cast<uint32_t>(post0 >> 32), 11u | (3u << 20),
                pm4Type7(0x6Bu, 4u), 0u, 0u, 1u, 0u,
            };
            ringSubmitAndWait(gpu, smmu, primeRing0, 22u, "SLUMBER_PREEMPT_PRIME");
            initPreemptPagesLocked();
        }
        gCp.preempt.reset(0u, true);
        if (gCp.queueTracker)
            gCp.queueTracker->reset();
        if (gCp.statusLock && gCp.dualRing) {
            IOInterruptState ist = IOSimpleLockLockDisableInterrupt(gCp.statusLock);
            gCp.dualRing->reset(curSeq32);
            IOSimpleLockUnlockEnableInterrupt(gCp.statusLock, ist);
        }
    }

    __asm__ volatile("dsb sy" ::: "memory");
    __atomic_store_n(&gCp.slumbering, false, __ATOMIC_RELEASE);
    updateSharedStatus();

    const uint64_t tWakeEnd = readCntvctEl0();
    const uint64_t sleepMs = (tWakeStart > gCp.slumberEnterCntvct)
        ? (((tWakeStart - gCp.slumberEnterCntvct) * 1000ULL) / 19200000ULL)
        : 0ULL;
    const uint64_t wakeUs = (tWakeEnd > tWakeStart)
        ? (((tWakeEnd - tWakeStart) * 1000000ULL) / 19200000ULL)
        : 0ULL;

    __atomic_add_fetch(&gCp.slumberWakes, 1ULL, __ATOMIC_RELAXED);
    if (coldFallback)
        __atomic_add_fetch(&gCp.slumberColdFallbackWakes, 1ULL, __ATOMIC_RELAXED);
    else
        __atomic_add_fetch(&gCp.slumberWarmWakes, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&gCp.slumberLastSleepMs, sleepMs, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gCp.slumberTotalSleepMs, sleepMs, __ATOMIC_RELAXED);
    __atomic_store_n(&gCp.slumberLastWakeUs, wakeUs, __ATOMIC_RELAXED);
    if (wakeUs > __atomic_load_n(&gCp.slumberMaxWakeUs, __ATOMIC_RELAXED))
        __atomic_store_n(&gCp.slumberMaxWakeUs, wakeUs, __ATOMIC_RELAXED);

    return true;
}

// G-2a: Drain/verify idle GPU and enter GMU Slumber (caller holds gCp.lock).
static bool enterSlumberLocked(bool forceWaitIdle)
{
    if (!gCp.ready || !gCp.gpu || !gCp.gmuCore)
        return false;
    if (__atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE))
        return true;

    if (ringBusyLocked()) {
        if (!forceWaitIdle)
            return false;
        for (unsigned i = 0; i < 500u && ringBusyLocked(); i++) {
            if (gCp.preemptReady && !gCp.preempt.dead)
                servicePreemptLocked();
            IOLockUnlock(gCp.lock);
            IOSleep(1);
            IOLockLock(gCp.lock);
            if (__atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE))
                return true;
        }
        if (ringBusyLocked()) {
            IOLog("[x1e-gpu] Slumber entry aborted: GPU ring still busy after 500ms drain\n");
            return false;
        }
    }

    // Wait briefly for in-flight hardware execution to reach idle
    if (forceWaitIdle) {
        for (unsigned i = 0; i < 200u && (gpuRd(gCp.gpu, kRegRbbmStatus) & ~1u); i++)
            IODelay(100);
    } else if (gpuRd(gCp.gpu, kRegRbbmStatus) & ~1u) {
        return false;
    }

    gCp.savedAlwaysOnTicks = readAlwaysOnRawLocked();
    gCp.slumberEnterCntvct = readCntvctEl0();

    if (gCp.preemptAllocated)
        gmuWr(gCp.gmuCore, kRegGmuPreemptKeepalive, 0u);
    gpuWr(gCp.gpu, kRegRbbmInt0Mask, 0u);
    gpuWr(gCp.gpu, kRegRbbmIntClearCmd, 0xFFFFFFFFu);
    gpuWr(gCp.gpu, kRegCpSqeCntl, 0u);
    __asm__ volatile("dsb sy" ::: "memory");

    // Set slumbering BEFORE GX_GDSC drops so gpuIrqHandler/readTimestamp never touch GX MMIO
    __atomic_store_n(&gCp.slumbering, true, __ATOMIC_RELEASE);

    if (!x1eGmuPowerDownToSlumber()) {
        __atomic_add_fetch(&gCp.slumberFailures, 1ULL, __ATOMIC_RELAXED);
        wakeFromSlumberLocked();
        return false;
    }

    __atomic_add_fetch(&gCp.slumberEntries, 1ULL, __ATOMIC_RELAXED);
    return true;
}

// ---------------------------------------------------------------------------
// 4.52 Dual-Ring Hardware Preemption helpers (caller holds gCp.lock unless noted)
// ---------------------------------------------------------------------------

static void openCpAperture()
{
    // QCOM_SCM_INFO_IS_CALL_AVAIL (0x42000601) for QCOM_SCM_MP_CP_SMMU_APERTURE_ID (0x42000c1b)
    ScmRes avail = scmCall(0x42000601ULL, 1ULL, 0x42000C1BULL, 0ULL, 0ULL, 0ULL);
    gCp.apertureAvail = avail.a0 ? (0x80000000u | static_cast<uint32_t>(avail.a0))
                                 : static_cast<uint32_t>(avail.a1);
    if (avail.a0 || !avail.a1) {
        gCp.apertureRet = 0xFFFFFFFFu;
        IOLog("[x1e-gpu] CP_SMMU_APERTURE unavailable (avail=%#x)\n", gCp.apertureAvail);
        return;
    }
    ScmRes r = scmCall(0x42000C1BULL, 4ULL, 0xFFFF0000ULL, 0xFFFFFFFFULL, 0xFFFFFFFFULL, 0xFFFFFFFFULL);
    gCp.apertureRet = static_cast<uint32_t>(r.a0);
    IOLog("[x1e-gpu] CP_SMMU_APERTURE(cb0): avail=%#x ret=%#x\n", gCp.apertureAvail, gCp.apertureRet);
}

static bool writeWptrFenced(uint32_t value)
{
    gpuWr(gCp.gpu, kRegCpRbWptr, value);
    if (!gCp.gmuCore)
        return true;
    for (unsigned tries = 0u; tries < 200u; tries++) {
        __asm__ volatile("dsb sy" ::: "memory");
        uint32_t st = gmuRd(gCp.gmuCore, kRegGmuAhbFenceStatus);
        if (!(st & 1u))
            return true;
        gmuWr(gCp.gmuCore, kRegGmuAhbFenceStatus, 1u);
        IODelay(10);
        gpuWr(gCp.gpu, kRegCpRbWptr, value);
    }
    return false;
}

static bool preemptWr32(uint32_t regDw, uint32_t value)
{
    for (unsigned attempt = 0u; attempt < 200u; attempt++) {
        gpuWr(gCp.gpu, regDw, value);
        __asm__ volatile("dsb sy" ::: "memory");
        uint32_t st = gCp.gmuCore ? gmuRd(gCp.gmuCore, kRegGmuAhbFenceStatus) : 0u;
        if (!(st & 2u))
            return true;
        IODelay(10);
    }
    return false;
}

static void initPreemptPagesLocked()
{
    if (!gCp.preemptAllocated)
        return;
    constexpr uint32_t kPostambleOff = 64u; // dwords offset: 64 / 4 = 16
    const uint64_t ttbr0 = (2ULL << 48) | gCp.clientPt.pagePhys[0];

    for (uint32_t r = 0u; r < 2u; r++) {
        const uint64_t rIova = (r == 0u) ? kIovaRing0 : kIovaRing1;
        const uint64_t mIova = (r == 0u) ? kIovaMemptrs0 : kIovaMemptrs1;
        // Write 11-dword KMD postamble at memptrs[r] + 64:
        //   CP_REG_RMW(0x050E, ~0, 1) + CP_WAIT_REG_MEM(EQ, 0x050F, 1, 1)
        volatile uint32_t *post = gCp.memptrs[r].cpu + (kPostambleOff / 4u);
        post[0]  = pm4Type7(0x21u, 3u);
        post[1]  = kRegRbbmPerfctrSramInit;
        post[2]  = 0u;
        post[3]  = 1u;
        post[4]  = pm4Type7(0x3Cu, 6u);
        post[5]  = 3u; // WRITE_EQ
        post[6]  = kRegRbbmPerfctrSramStat;
        post[7]  = 0u;
        post[8]  = 1u;
        post[9]  = 1u;
        post[10] = 0u;

        x1e_gpu::writePreemptRecord(
            reinterpret_cast<uint8_t *>(const_cast<uint32_t *>(gCp.preemptRec[r].cpu)),
            rIova, mIova, mIova + 8u, 0x020Cu, gCp.wptr[r]);
        x1e_gpu::writeSmmuInfo(
            reinterpret_cast<uint8_t *>(const_cast<uint32_t *>(gCp.smmuInfo[r].cpu)),
            ttbr0, 2u, 0u, 0u);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool isHwIdleAtWptrLocked(uint32_t *outHwWptr)
{
    uint32_t rbbm = gpuRd(gCp.gpu, kRegRbbmStatus);
    if (rbbm & ~1u)
        return false;
    uint32_t hwRptr = gpuRd(gCp.gpu, kRegCpRbRptr);
    uint32_t hwWptr = gpuRd(gCp.gpu, kRegCpRbWptr);
    if (hwRptr != hwWptr)
        return false;
    if (outHwWptr)
        *outHwWptr = hwWptr;
    return true;
}

static void nudgePreemptYieldLocked(uint32_t hwWptr)
{
    const uint32_t r = gCp.preempt.loadedRing;
    constexpr uint32_t kRingDwords = kSizeRing / 4u;
    if (hwWptr >= kRingDwords)
        return;
    if (gCp.wptr[r] != hwWptr) {
        __asm__ volatile("dsb sy" ::: "memory");
        writeWptrFenced(gCp.wptr[r]);
        gCp.restoreWptr[r] = false;
        return;
    }
    uint32_t rptr = gCp.memptrs[r].cpu[0];
    uint32_t used = (gCp.wptr[r] - rptr) & (kRingDwords - 1u);
    if (kRingDwords - 1u - used < 13u)
        return;
    uint32_t yieldPkt[5] = { pm4Type7(0x6Bu, 4u), 0u, 0u, 1u, 0u };
    ringEmitOn(r, yieldPkt, 5u);
    __asm__ volatile("dsb sy" ::: "memory");
    writeWptrFenced(gCp.wptr[r]);
    gCp.restoreWptr[r] = false;
}

static void markPreemptDeadLocked(const char *why)
{
    gmuWr(gCp.gmuCore, kRegGmuPreemptKeepalive, 0u);
    __asm__ volatile("dsb sy" ::: "memory");
    gCp.preempt.dead = true;
    gCp.preempt.armed = false;
    gCp.currentRing[0] = (gCp.preempt.loadedRing == 0u);
    gCp.currentRing[1] = (gCp.preempt.loadedRing == 1u);
    updateSharedStatus();
    IOLog("[x1e-gpu] PREEMPTION DISABLED (%s): loaded=%u cntl=%#x rbbm=%#x int0=%#x cp_flt=%#x trig=%llu comp=%llu tmo=%llu\n",
          why, gCp.preempt.loadedRing, gpuRd(gCp.gpu, kRegCpCtxSwitchCntl),
          gpuRd(gCp.gpu, kRegRbbmStatus), gpuRd(gCp.gpu, kRegRbbmInt0Status),
          gpuRd(gCp.gpu, kRegCpHwFault),
          static_cast<unsigned long long>(gCp.preempt.triggers),
          static_cast<unsigned long long>(gCp.preempt.completions),
          static_cast<unsigned long long>(gCp.preempt.timeouts));
}

static bool triggerSwitchLocked(uint32_t targetRing, bool usesGmem)
{
    targetRing &= 1u;
    if (!gCp.preemptReady || gCp.preempt.armed || gCp.preempt.dead || targetRing == gCp.preempt.loadedRing)
        return false;

    gmuWr(gCp.gmuCore, kRegGmuPreemptKeepalive, 1u);
    __asm__ volatile("dsb sy" ::: "memory");

    x1e_gpu::setRecordWptr(
        reinterpret_cast<uint8_t *>(const_cast<uint32_t *>(gCp.preemptRec[targetRing].cpu)),
        gCp.wptr[targetRing]);
    __asm__ volatile("dsb sy" ::: "memory");

    const uint64_t infoIova = (targetRing == 0u) ? kIovaSmmuInfo0 : kIovaSmmuInfo1;
    const uint64_t recIova  = (targetRing == 0u) ? kIovaPreemptRec0 : kIovaPreemptRec1;
    if (!preemptWr32(kRegCpCtxSwitchSmmuInfo, static_cast<uint32_t>(infoIova)) ||
        !preemptWr32(kRegCpCtxSwitchSmmuInfo + 1u, static_cast<uint32_t>(infoIova >> 32)) ||
        !preemptWr32(kRegCpCtxSwitchPrivNs, static_cast<uint32_t>(recIova)) ||
        !preemptWr32(kRegCpCtxSwitchPrivNs + 1u, static_cast<uint32_t>(recIova >> 32))) {
        gmuWr(gCp.gmuCore, kRegGmuPreemptKeepalive, 0u);
        return false;
    }
    __asm__ volatile("dsb sy" ::: "memory");

    const uint32_t cntl = (1u << 0) | (1u << 6) | (1u << 9) | (usesGmem ? (1u << 8) : 0u); // 0x341
    if (!preemptWr32(kRegCpCtxSwitchCntl, cntl)) {
        gmuWr(gCp.gmuCore, kRegGmuPreemptKeepalive, 0u);
        return false;
    }

    gCp.currentRing[0] = false;
    gCp.currentRing[1] = false;
    gCp.preempt.beginSwitch(targetRing, nowUs());
    return true;
}

static void driveSwitchLocked()
{
    if (!gCp.preemptReady || gCp.preempt.armed || gCp.preempt.dead)
        return;
    const uint32_t d0 = gCp.memptrs[0].cpu[1];
    const uint32_t d1 = gCp.memptrs[1].cpu[1];
    bool r0Pend = false, r1Pend = false;
    if (gCp.statusLock && gCp.dualRing) {
        IOInterruptState ist = IOSimpleLockLockDisableInterrupt(gCp.statusLock);
        gCp.dualRing->retireUpTo(0u, d0);
        gCp.dualRing->retireUpTo(1u, d1);
        r0Pend = gCp.dualRing->hasPending(0u);
        r1Pend = gCp.dualRing->hasPending(1u);
        IOSimpleLockUnlockEnableInterrupt(gCp.statusLock, ist);
    }
    uint32_t target = 0u;
    const uint64_t now = nowUs();
    if (gCp.preempt.chooseTargetRing(r0Pend, r1Pend, now, &target)) {
        triggerSwitchLocked(target, true);
    } else if (gCp.preemptTimerCall) {
        const uint64_t delayUs = gCp.preempt.nextSwitchDelayUs(r0Pend, r1Pend, now);
        if (delayUs > 0ULL) {
            uint64_t dl = 0ULL;
            clock_interval_to_deadline(static_cast<uint32_t>(delayUs < 50000ULL ? delayUs : 50000ULL),
                                       NSEC_PER_USEC, &dl);
            thread_call_enter_delayed(gCp.preemptTimerCall, dl);
        }
    }
}

static void servicePreemptLocked()
{
    if (!gCp.preemptReady)
        return;
    updateSharedStatus();

    if (gCp.preempt.armed) {
        const uint32_t cntl = gpuRd(gCp.gpu, kRegCpCtxSwitchCntl);
        const bool stopCleared = !(cntl & 1u);
        uint32_t hwWptr = 0u;
        const bool idleAtWptr = !stopCleared && isHwIdleAtWptrLocked(&hwWptr);
        const x1e_gpu::PreemptAction act = gCp.preempt.checkInFlight(nowUs(), stopCleared, idleAtWptr);
        if (act == x1e_gpu::PreemptAction::Completed) {
            const uint32_t loaded = gCp.preempt.loadedRing;
            gCp.currentRing[loaded] = true;
            gCp.currentRing[loaded ^ 1u] = false;
            if (gCp.restoreWptr[loaded]) {
                __asm__ volatile("dsb sy" ::: "memory");
                writeWptrFenced(gCp.wptr[loaded]);
                gCp.restoreWptr[loaded] = false;
            }
            gmuWr(gCp.gmuCore, kRegGmuPreemptKeepalive, 0u);
            __asm__ volatile("dsb sy" ::: "memory");
        } else if (act == x1e_gpu::PreemptAction::Nudge) {
            nudgePreemptYieldLocked(hwWptr);
        } else if (act == x1e_gpu::PreemptAction::TimeoutDead) {
            const uint32_t loadedRing = gCp.preempt.loadedRing;
            markPreemptDeadLocked("switch-timeout-1s");
            // 若超时时硬件仍停在 Ring 1 或 CONTEXT_SWITCH_CNTL.STOP 仍置位，
            // 必须触发复位回到 Ring 0，避免后续提交与硬件状态失步。
            if (loadedRing != 0u || (cntl & 1u))
                recoverHungGpuLocked("preempt-switch-timeout");
            return;
        }
    }

    if (!gCp.preempt.armed && !gCp.preempt.dead)
        driveSwitchLocked();
}

static void preemptCallThunk(thread_call_param_t, thread_call_param_t)
{
    if (!gCp.ready || !gCp.lock)
        return;
    IOLockLock(gCp.lock);
    if (!__atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&gCp.systemSleepBlocked, __ATOMIC_ACQUIRE)) {
        servicePreemptLocked();
    }
    IOLockUnlock(gCp.lock);
}

static bool runPreemptBringupSelftestLocked()
{
    if (!gCp.preemptAllocated || !__atomic_load_n(&gCp.irqEnabled, __ATOMIC_ACQUIRE)) {
        IOLog("[x1e-gpu] Preempt selftest skipped (alloc=%d irq=%d)\n",
              gCp.preemptAllocated ? 1 : 0, gCp.irqEnabled ? 1 : 0);
        return false;
    }

    // Step 1: Prime Ring 0 with CP_SET_PSEUDO_REG + CP_SET_AMBLE + CP_CONTEXT_SWITCH_YIELD
    {
        uint32_t f0 = static_cast<uint32_t>(++gCp.seqno);
        const uint64_t post0 = kIovaMemptrs0 + 64u;
        uint32_t pkt0[25] = {
            pm4Type7(0x56u, 12u),
            0u, 0u, 0u,
            1u, static_cast<uint32_t>(kIovaPreemptRec0), static_cast<uint32_t>(kIovaPreemptRec0 >> 32),
            3u, 0u, 0u,
            4u, 0u, 0u,
            pm4Type7(0x55u, 3u),
            static_cast<uint32_t>(post0), static_cast<uint32_t>(post0 >> 32), 11u | (3u << 20),
            pm4Type7(0x46u, 4u),
            0x31u | (1u << 27) | (1u << 31),
            static_cast<uint32_t>(kIovaMemptrs0 + 4u), static_cast<uint32_t>((kIovaMemptrs0 + 4u) >> 32), f0,
            pm4Type7(0x12u, 0u),
        };
        uint32_t y0[5] = { pm4Type7(0x6Bu, 4u), 0u, 0u, 1u, 0u };
        ringEmitOn(0u, pkt0, 23u);
        ringEmitOn(0u, y0, 5u);
        __asm__ volatile("dsb sy" ::: "memory");
        writeWptrFenced(gCp.wptr[0]);
        bool ok0 = false;
        for (unsigned t = 0u; t < 1000u; t++) {
            if (gCp.memptrs[0].cpu[1] == f0) { ok0 = true; break; }
            IODelay(100);
        }
        if (!ok0) {
            IOLog("[x1e-gpu] Preempt selftest Ring 0 prime TIMEOUT\n");
            return false;
        }
    }

    // Step 2: Queue a CP_MEM_WRITE(0x5E9A7511) on Ring 1 and switch Ring 0 -> Ring 1
    gCp.scratch.cpu[0] = 0u;
    uint32_t f1 = static_cast<uint32_t>(++gCp.seqno);
    const uint64_t post1 = kIovaMemptrs1 + 64u;
    constexpr uint32_t kMagic = 0x5E9A7511u;
    uint32_t pkt1[32] = {
        pm4Type7(0x56u, 12u),
        0u, 0u, 0u,
        1u, static_cast<uint32_t>(kIovaPreemptRec1), static_cast<uint32_t>(kIovaPreemptRec1 >> 32),
        3u, 0u, 0u,
        4u, 0u, 0u,
        pm4Type7(0x55u, 3u),
        static_cast<uint32_t>(post1), static_cast<uint32_t>(post1 >> 32), 11u | (3u << 20),
        pm4Type7(0x3Du, 3u),
        static_cast<uint32_t>(kIovaScratch), static_cast<uint32_t>(kIovaScratch >> 32), kMagic,
        pm4Type7(0x46u, 4u),
        0x31u | (1u << 27) | (1u << 31),
        static_cast<uint32_t>(kIovaMemptrs1 + 4u), static_cast<uint32_t>((kIovaMemptrs1 + 4u) >> 32), f1,
        pm4Type7(0x12u, 0u),
        pm4Type7(0x6Bu, 4u), 0u, 0u, 1u, 0u,
    };
    ringEmitOn(1u, pkt1, 32u);
    __asm__ volatile("dsb sy" ::: "memory");

    gCp.preemptReady = true;
    gCp.preempt.reset(0u, false);
    if (!triggerSwitchLocked(1u, true)) {
        IOLog("[x1e-gpu] Preempt selftest trigger 0->1 FAILED\n");
        gCp.preemptReady = false;
        return false;
    }

    bool sw1Ok = false;
    for (unsigned t = 0u; t < 2000u; t++) {
        uint32_t cntl = gpuRd(gCp.gpu, kRegCpCtxSwitchCntl);
        if (!(cntl & 1u)) {
            gCp.preempt.checkInFlight(nowUs(), true, false);
            gCp.currentRing[1] = true;
            gmuWr(gCp.gmuCore, kRegGmuPreemptKeepalive, 0u);
            sw1Ok = true;
            break;
        }
        uint32_t hwWptr = 0u;
        if (isHwIdleAtWptrLocked(&hwWptr)) {
            if (gCp.preempt.checkInFlight(nowUs(), false, true) == x1e_gpu::PreemptAction::Nudge)
                nudgePreemptYieldLocked(hwWptr);
        }
        IODelay(100);
    }

    bool r1Done = false;
    if (sw1Ok) {
        for (unsigned t = 0u; t < 1000u; t++) {
            if (gCp.memptrs[1].cpu[1] == f1 && gCp.scratch.cpu[0] == kMagic) {
                r1Done = true;
                break;
            }
            IODelay(100);
        }
    }

    if (!sw1Ok || !r1Done) {
        IOLog("[x1e-gpu] Preempt selftest 0->1 FAIL (sw1=%d r1Done=%d scratch=%#x f1=%u/%u cntl=%#x cp_flt=%#x)\n",
              sw1Ok ? 1 : 0, r1Done ? 1 : 0, gCp.scratch.cpu[0], gCp.memptrs[1].cpu[1], f1,
              gpuRd(gCp.gpu, kRegCpCtxSwitchCntl), gpuRd(gCp.gpu, kRegCpHwFault));
        markPreemptDeadLocked("selftest-0to1-fail");
        gCp.preemptReady = false;
        recoverHungGpuLocked("preempt-selftest-fail");
        return false;
    }

    // Step 3: Switch back Ring 1 -> Ring 0
    bool sw0Ok = false;
    if (triggerSwitchLocked(0u, true)) {
        for (unsigned t = 0u; t < 2000u; t++) {
            uint32_t cntl = gpuRd(gCp.gpu, kRegCpCtxSwitchCntl);
            if (!(cntl & 1u)) {
                gCp.preempt.checkInFlight(nowUs(), true, false);
                gCp.currentRing[0] = true;
                gmuWr(gCp.gmuCore, kRegGmuPreemptKeepalive, 0u);
                sw0Ok = true;
                break;
            }
            uint32_t hwWptr = 0u;
            if (isHwIdleAtWptrLocked(&hwWptr)) {
                if (gCp.preempt.checkInFlight(nowUs(), false, true) == x1e_gpu::PreemptAction::Nudge)
                    nudgePreemptYieldLocked(hwWptr);
            }
            IODelay(100);
        }
    }

    if (!sw0Ok) {
        IOLog("[x1e-gpu] Preempt selftest 1->0 FAIL (cntl=%#x cp_flt=%#x)\n",
              gpuRd(gCp.gpu, kRegCpCtxSwitchCntl), gpuRd(gCp.gpu, kRegCpHwFault));
        markPreemptDeadLocked("selftest-1to0-fail");
        gCp.preemptReady = false;
        recoverHungGpuLocked("preempt-selftest-fail");
        return false;
    }

    // Sync dual-ring baseline fence counter
    const uint32_t curSeq = static_cast<uint32_t>(gCp.seqno);
    gCp.memptrs[0].cpu[1] = curSeq;
    gCp.memptrs[0].cpu[3] = curSeq;
    gCp.memptrs[1].cpu[1] = curSeq;
    gCp.memptrs[1].cpu[3] = curSeq;
    if (gCp.statusLock && gCp.dualRing) {
        IOInterruptState ist = IOSimpleLockLockDisableInterrupt(gCp.statusLock);
        gCp.dualRing->reset(curSeq);
        IOSimpleLockUnlockEnableInterrupt(gCp.statusLock, ist);
    }
    IOLog("[x1e-gpu] *** DUAL-RING LEVEL-1 PREEMPTION SELFTEST PASS (0->1->0, scratch=%#x, cpSw=%llu, lastUs=%u) ***\n",
          gCp.scratch.cpu[0], static_cast<unsigned long long>(gCp.irqCpSw), gCp.preempt.lastSwitchUs);
    return true;
}

} // namespace

bool x1eAdrenoCpBringup(volatile uint32_t *smmuVa,
                        volatile uint32_t *gpuVa,
                        volatile uint32_t *gmuCoreVa)
{
    uint32_t rawArg = 0u;
    gRawEnabled = !PE_parse_boot_argn("x1e-gpu-raw", &rawArg, sizeof(rawArg)) || rawArg != 0u;
    uint32_t preemptArg = 0u;
    PE_parse_boot_argn("x1e-gpu-preempt", &preemptArg, sizeof(preemptArg));
    if (preemptArg > 3u)
        preemptArg = 3u;
    gCp.preemptBootMode = preemptArg;
    __atomic_store_n(&gCp.preemptMode, preemptArg, __ATOMIC_RELEASE);

    uint32_t agingArg = x1e_gpu::kPreemptAgingDefaultUs;
    PE_parse_boot_argn("x1e-gpu-preempt-aging-us", &agingArg, sizeof(agingArg));
    if (agingArg >= 1000u && agingArg <= 500000u)
        gCp.preempt.agingUs = agingArg;

    uint32_t pages2mArg = 1u;
    PE_parse_boot_argn("x1e-gpu-2m-pages", &pages2mArg, sizeof(pages2mArg));
    __atomic_store_n(&gX1EGpu2mPages, pages2mArg ? 1 : 0, __ATOMIC_RELEASE);

    uint32_t llccArg = 1u;
    PE_parse_boot_argn("x1e-gpu-llcc", &llccArg, sizeof(llccArg));
    __atomic_store_n(&gX1EGpuLlcc, llccArg ? 1 : 0, __ATOMIC_RELEASE);

    uint32_t ptWbArg = 1u;
    PE_parse_boot_argn("x1e-gpu-pt-wb", &ptWbArg, sizeof(ptWbArg));
    __atomic_store_n(&gX1EGpuPtWb, ptWbArg ? 1 : 0, __ATOMIC_RELEASE);

    uint32_t tlbVaArg = 1u;
    PE_parse_boot_argn("x1e-gpu-tlb-va", &tlbVaArg, sizeof(tlbVaArg));
    __atomic_store_n(&gX1EGpuTlbVa, tlbVaArg ? 1 : 0, __ATOMIC_RELEASE);

    uint32_t tlbBatchArg = 1u;
    PE_parse_boot_argn("x1e-gpu-tlb-batch", &tlbBatchArg, sizeof(tlbBatchArg));
    __atomic_store_n(&gX1EGpuTlbBatch, tlbBatchArg ? 1 : 0, __ATOMIC_RELEASE);

    IOLog("[x1e-gpu] === Stage 4.3b GPU CP/SQE/PM4 Bring-up (sqe=%u zap=%u preempt=%u pages2m=%d llcc=%d ptWb=%d tlbVa=%d tlbBatch=%d) ===\n",
          x1e_sqe_fw_size, x1e_zap_fw_size, preemptArg, gX1EGpu2mPages, gX1EGpuLlcc, gX1EGpuPtWb, gX1EGpuTlbVa, gX1EGpuTlbBatch);
    if (x1e_sqe_fw_size < 64u || x1e_sqe_fw_size > kSizeSqe) {
        IOLog("[x1e-gpu] Invalid SQE firmware size %u\n", x1e_sqe_fw_size);
        return false;
    }
    if (!setupGpuSmmuCb0(smmuVa, preemptArg > 0u))
        return false;

    // Copy SQE firmware (strip 4-byte leading dword header like Linux a6xx_ucode_load_fw)
    uint32_t sqeBody = x1e_sqe_fw_size - 4u;
    volatile uint8_t *sqeDst = reinterpret_cast<volatile uint8_t *>(gCp.sqe.cpu);
    for (uint32_t i = 0; i < sqeBody; i++) sqeDst[i] = x1e_sqe_fw[i + 4u];
    __asm__ volatile("dsb sy" ::: "memory");

    if (!programA740HwAndRingLocked(gpuVa, smmuVa, gmuCoreVa, false))
        return false;

    // Load ZAP shader via SCM PAS 13 and exit secure mode!
    gCp.zapLoaded = loadZapAndExitSecureMode(gpuVa, smmuVa);

    if (preemptArg > 0u)
        openCpAperture();

    gCp.smmu    = smmuVa;
    gCp.gpu     = gpuVa;
    gCp.gmuCore = gmuCoreVa;
    gCp.lock    = IOLockAlloc();
    gCp.ptLock  = IOLockAlloc();
    initReleaseQueue();
    gCp.ready   = (gCp.lock != nullptr && gCp.ptLock != nullptr);
    if (gCp.ready) {
        uint32_t wantRecover = 1u;
        PE_parse_boot_argn("x1e-gpu-recover", &wantRecover, sizeof(wantRecover));
        gCp.recoverEnabled = (wantRecover != 0u);

        initSharedStatusPage();
        attachGpuIrq(gpuVa);

        if (gCp.preemptAllocated) {
            IOLockLock(gCp.lock);
            initPreemptPagesLocked();
            if (runPreemptBringupSelftestLocked()) {
                gCp.preemptCall = thread_call_allocate_with_options(
                    preemptCallThunk, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
                gCp.preemptTimerCall = thread_call_allocate_with_options(
                    preemptCallThunk, nullptr, THREAD_CALL_PRIORITY_HIGH, THREAD_CALL_OPTIONS_ONCE);
                gCp.preemptReady = (gCp.preemptCall != nullptr);
                if (!gCp.preemptReady)
                    gCp.preempt.dead = true;
            } else {
                gCp.preemptReady = false;
                gCp.preempt.dead = true;
            }
            IOLockUnlock(gCp.lock);
        }
        updateSharedStatus();

        // Optional boot-time soft-reset selftest (x1e-gpu-recover-selftest=1)
        uint32_t recoverSelftest = 0u;
        PE_parse_boot_argn("x1e-gpu-recover-selftest", &recoverSelftest, sizeof(recoverSelftest));
        if (recoverSelftest) {
            IOLockLock(gCp.lock);
            bool recOk = recoverHungGpuLocked("boot-selftest");
            IOLockUnlock(gCp.lock);
            if (recOk && __atomic_load_n(&gCp.irqEnabled, __ATOMIC_ACQUIRE)) {
                // Verify SPI 300 fence IRQ still fires cleanly after RBBM soft reset
                uint64_t beforeIrq = __atomic_load_n(&gCp.irqFence, __ATOMIC_ACQUIRE);
                IOLockLock(gCp.lock);
                uint64_t fence = gCp.seqno + 1ULL;
                __atomic_store_n(&gCp.seqno, fence, __ATOMIC_RELEASE);
                uint32_t probe[7] = {
                    pm4Type7(0x10u, 0u),
                    pm4Type7(0x46u, 4u),
                    0x31u | (1u << 27) | (1u << 31),
                    static_cast<uint32_t>(kIovaMemptrs0 + 4u),
                    static_cast<uint32_t>((kIovaMemptrs0 + 4u) >> 32),
                    static_cast<uint32_t>(fence),
                    pm4Type7(0x12u, 0u),
                };
                ringEmit(probe, 7u);
                __asm__ volatile("dsb sy" ::: "memory");
                gpuWr(gpuVa, kRegCpRbWptr, gCp.wptr[0]);
                IOLockUnlock(gCp.lock);
                bool postIrqOk = false;
                for (unsigned t = 0; t < 500u; t++) {
                    if (__atomic_load_n(&gCp.irqFence, __ATOMIC_ACQUIRE) > beforeIrq) {
                        postIrqOk = true;
                        break;
                    }
                    IODelay(100);
                }
                IOLog("[x1e-gpu] Post-recovery IRQ verification: %s (irqFence=%llu)\n",
                      postIrqOk ? "PASS" : "FAIL",
                      static_cast<unsigned long long>(gCp.irqFence));
            }
        }

        if (X1EPlatformShared *shared = x1ePlatformSharedInit()) {
            __atomic_store_n(&shared->gpuPreSleepFn, x1eGpuPrepareForSystemSleep, __ATOMIC_RELEASE);
            __atomic_store_n(&shared->gpuPostWakeFn, x1eGpuResumeFromSystemSleep, __ATOMIC_RELEASE);
        }

        x1eAdrenoServicePublish();
        x1eGmuStartDcvs();
    }
    return gCp.ready;
}

bool x1eGpuIsReady()
{
    return gCp.ready;
}

IOReturn x1eGpuMapClientPages(uint64_t iova, IOMemoryDescriptor *md, uint64_t bytes,
                              bool writeback, uint32_t shareability, bool readOnly)
{
    if (!gCp.ready || !md || !bytes || (iova & 4095ULL) || (bytes & 4095ULL))
        return kIOReturnBadArgument;
    if (iova >= (1ULL << 39) || bytes > (1ULL << 39) - iova)
        return kIOReturnBadArgument;

    const bool allow2m = (__atomic_load_n(&gX1EGpu2mPages, __ATOMIC_RELAXED) != 0);
    TlbBatchEntry drained[x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries];
    uint32_t drainedN = 0u;
    IoMdSegProvider segs{md};
    IOLockLock(gCp.ptLock);
    if (!gCp.clientPt.prepare(segs, iova, bytes, allow2m, recycleSyncLocked)) {
        IOLockUnlock(gCp.ptLock);
        return kIOReturnNoMemory;
    }
    if (gCp.tlbBatch.overlaps(iova, bytes)) {
        drainedN = flushTlbBatchLocked(drained, x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries);
        if (drainedN)
            __atomic_add_fetch(&gCp.tlbBatchOverlapFlushes, 1ULL, __ATOMIC_RELAXED);
    }
    bool ok = x1e_gpu_pt::mapRange(gCp.clientPt, segs, iova, bytes, writeback, shareability, true, readOnly, allow2m);
    if (!ok) {
        IOLog("[x1e-gpu] clientPt mapDescriptor failed: used=%u iova=%#llx bytes=%#llx\n",
              gCp.clientPt.inUse(), static_cast<unsigned long long>(iova),
              static_cast<unsigned long long>(bytes));
    }
    IOLockUnlock(gCp.ptLock);
    if (drainedN)
        releaseDrainedLater(drained, drainedN);
    return ok ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn x1eGpuRemapClientPagesNonCoherent(uint64_t iova, IOMemoryDescriptor *md, uint64_t bytes)
{
    if (!gCp.ready || !md || !bytes || (iova & 4095ULL) || (bytes & 4095ULL))
        return kIOReturnBadArgument;
    if (iova >= (1ULL << 39) || bytes > (1ULL << 39) - iova)
        return kIOReturnBadArgument;

    const bool allow2m = (__atomic_load_n(&gX1EGpu2mPages, __ATOMIC_RELAXED) != 0);
    TlbBatchEntry drained[x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries];
    uint32_t drainedN = 0u;
    IoMdSegProvider segs{md};
    IOLockLock(gCp.ptLock);
    if (!gCp.clientPt.prepare(segs, iova, bytes, allow2m, recycleSyncLocked)) {
        IOLockUnlock(gCp.ptLock);
        return kIOReturnNoMemory;
    }
    if (gCp.tlbBatch.overlaps(iova, bytes)) {
        drainedN = flushTlbBatchLocked(drained, x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries);
        if (drainedN)
            __atomic_add_fetch(&gCp.tlbBatchOverlapFlushes, 1ULL, __ATOMIC_RELAXED);
    }
    const bool ok = x1e_gpu_pt::mapRange(gCp.clientPt, segs, iova, bytes, /*writeback=*/false,
                                               /*shareability=*/2u, /*user=*/true, /*readOnly=*/false,
                                               allow2m);
    if (ok)
        syncCb0TlbRangeLocked(iova, bytes);
    IOLockUnlock(gCp.ptLock);
    if (drainedN)
        releaseDrainedLater(drained, drainedN);
    return ok ? kIOReturnSuccess : kIOReturnNoMemory;
}

void x1eGpuUnmapClientPages(uint64_t iova, uint64_t bytes)
{
    if (!gCp.ready || !bytes || (iova & 4095ULL) || (bytes & 4095ULL))
        return;
    if (iova >= (1ULL << 39) || bytes > (1ULL << 39) - iova)
        return;

    TlbBatchEntry drained[x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries];
    uint32_t drainedN = 0u;
    IOLockLock(gCp.ptLock);
    if (gCp.tlbBatch.overlaps(iova, bytes)) {
        drainedN = flushTlbBatchLocked(drained, x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries);
        if (drainedN)
            __atomic_add_fetch(&gCp.tlbBatchOverlapFlushes, 1ULL, __ATOMIC_RELAXED);
    }
    gCp.clientPt.unmapRange(iova, bytes);
    syncCb0TlbRangeLocked(iova, bytes);
    IOLockUnlock(gCp.ptLock);
    if (drainedN)
        releaseDrainedLater(drained, drainedN);
}

void x1eGpuUnmapClientPagesDeferred(uint64_t iova, uint64_t bytes,
                                    IOMemoryDescriptor *md, bool readOnly)
{
    auto releaseDirect = [&]() {
        TlbBatchEntry one;
        one.bytes = bytes;
        one.md = md;
        one.readOnly = readOnly;
        releaseDrainedLater(&one, 1u);
    };
    if (!gCp.ready || !bytes || (iova & 4095ULL) || (bytes & 4095ULL) ||
        iova >= (1ULL << 39) || bytes > (1ULL << 39) - iova) {
        releaseDirect();
        return;
    }

    TlbBatchEntry drained[x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries];
    uint32_t drainedN = 0u;
    bool mdQueued = false;

    IOLockLock(gCp.ptLock);
    gCp.clientPt.unmapRange(iova, bytes);
    const bool batchOn = (__atomic_load_n(&gX1EGpuTlbBatch, __ATOMIC_ACQUIRE) != 0);
    if (!batchOn || !md ||
        bytes >= x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxBytes) {
        if (gCp.tlbBatch.count > 0u) {
            drainedN = gCp.tlbBatch.drain(drained, x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries, nullptr);
            syncCb0TlbAllLocked();
            __atomic_add_fetch(&gCp.tlbBatchFlushes, 1ULL, __ATOMIC_RELAXED);
            __atomic_add_fetch(&gCp.tlbBatchDrained, drainedN, __ATOMIC_RELAXED);
        } else {
            syncCb0TlbRangeLocked(iova, bytes);
        }
    } else if (gCp.tlbBatch.shouldFlushAfterPush(bytes)) {
        if (gCp.tlbBatch.count >= x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries) {
            drainedN = flushTlbBatchLocked(drained, x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries);
            (void)gCp.tlbBatch.push(iova, bytes, md, readOnly);
            mdQueued = true;
        } else {
            (void)gCp.tlbBatch.push(iova, bytes, md, readOnly);
            mdQueued = true;
            drainedN = flushTlbBatchLocked(drained, x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries);
        }
    } else {
        mdQueued = gCp.tlbBatch.push(iova, bytes, md, readOnly);
        if (!mdQueued) {
            drainedN = flushTlbBatchLocked(drained, x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries);
            mdQueued = gCp.tlbBatch.push(iova, bytes, md, readOnly);
        }
    }
    IOLockUnlock(gCp.ptLock);

    if (drainedN)
        releaseDrainedLater(drained, drainedN);
    if (!mdQueued)
        releaseDirect();
}

void x1eGpuFlushPendingTlb(bool now)
{
    if (!gCp.ready || !gCp.ptLock)
        return;
    TlbBatchEntry drained[x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries];
    IOLockLock(gCp.ptLock);
    const uint32_t drainedN = flushTlbBatchLocked(drained, x1e_gpu::TlbBatchQueue<IOMemoryDescriptor>::kMaxEntries);
    IOLockUnlock(gCp.ptLock);
    if (drainedN)
        releaseDrainedLater(drained, drainedN);
    if (now)
        runReleaseQueue(true);
}

// Temporary pacing must stop even if the diagnostic shell never returns.
// One atomic snapshot: expiry in uptime milliseconds, pace byte, depth byte.
// A zero word is the normal fast path. Reads and submits never renew it.
static constexpr uint32_t kR1Default = 4u << 8;
static inline uint32_t r1Settings()
{
    uint64_t value = __atomic_load_n(&gR1Lease,__ATOMIC_ACQUIRE);
    if (!value) return kR1Default;
    if (nowUs()/1000ULL < (value >> 16)) return uint32_t(value & 0xffffu);
    // Expiry must not clear a concurrent operator update.
    __atomic_compare_exchange_n(&gR1Lease,&value,0ULL,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED);
    return kR1Default;
}

static void setR1Field(uint32_t mask, uint32_t field)
{
    uint64_t old = __atomic_load_n(&gR1Lease,__ATOMIC_RELAXED);
    for (;;) {
        const uint64_t now = nowUs()/1000ULL;
        const uint32_t current = now < (old >> 16) ? uint32_t(old & 0xffffu) : kR1Default;
        const uint32_t next = (current & ~mask) | field;
        const uint64_t value = next == kR1Default ? 0ULL : ((now + 90000ULL) << 16) | next;
        if (__atomic_compare_exchange_n(&gR1Lease,&old,value,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED))
            return;
    }
}

uint32_t x1eGpuGetR1PaceMs()
{
    return r1Settings() >> 8;
}
void x1eGpuSetR1PaceMs(uint32_t ms)
{
    if (ms == 4u || ms == 16u || ms == 40u)
        setR1Field(0xff00u,ms << 8);
}
uint32_t x1eGpuGetR1DepthLimit()
{
    return r1Settings() & 0xffu;
}
void x1eGpuSetR1DepthLimit(uint32_t limit)
{
    if (limit <= 64u) setR1Field(0xffu,limit);
}

void x1eGpuGetR1Stats(X1ER1Stats *out)
{
    auto load = [](const uint64_t *v) { return __atomic_load_n(v,__ATOMIC_RELAXED); };
    *out = X1ER1Stats{load(&gR1Stats.depth),load(&gR1Stats.peak),load(&gR1Stats.samples),
                      load(&gR1Stats.depthSum),load(&gR1Stats.waits),load(&gR1Stats.us),
                      load(&gR1Stats.peakUs),load(&gR1Stats.pending),load(&gR1Stats.changed)};
}

// The command stream and all writer metadata are already visible to readers.
// Hold neither the client lock nor a GPU lock while waiting. Never chase a
// newer fence or turn a pacing miss into a failed or repeated submission.
void x1eGpuPaceR1(const X1ER1Pace &pace)
{
    auto valid = [&]() {
        return pace.limit && x1eGpuGetR1PaceMs() == pace.ms && x1eGpuGetR1DepthLimit() == pace.limit &&
               __atomic_load_n(&gCp.preemptMode,__ATOMIC_ACQUIRE) == 3u &&
               __atomic_load_n(&gCp.recoveryEpoch,__ATOMIC_ACQUIRE) == pace.epoch &&
               __atomic_load_n(&gCp.ready,__ATOMIC_ACQUIRE) &&
               __atomic_load_n(&gCp.preemptReady,__ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&gCp.preempt.dead,__ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&gCp.systemSleepBlocked,__ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&gCp.slumbering,__ATOMIC_ACQUIRE) &&
               !__atomic_load_n(&gCp.poisoned,__ATOMIC_ACQUIRE);
    };
    auto pending = [&]() {
        return static_cast<int32_t>(gCp.memptrs[1].cpu[1]-pace.oldest) < 0;
    };
    if (!valid() || !pending()) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(pace.ms,NSEC_PER_MSEC,&deadline);
    const uint64_t start = nowUs();
    rawCount(gR1Stats.waits);
    while (valid() && pending() && mach_absolute_time() < deadline) {
        if (!__atomic_load_n(&gCp.irqEnabled,__ATOMIC_ACQUIRE)) {
            IOSleep(1);
            continue;
        }
        uint64_t slice = 0;
        clock_interval_to_deadline(4u,NSEC_PER_MSEC,&slice);
        if (slice > deadline) slice = deadline;
        assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gCp.irqEpoch)),
                             THREAD_UNINT,slice);
        __asm__ volatile("dsb sy" ::: "memory");
        if (!valid() || !pending()) {
            clear_wait(current_thread(),THREAD_AWAKENED);
            break;
        }
        (void)thread_block(THREAD_CONTINUE_NULL);
    }
    const uint64_t elapsed = nowUs()-start;
    __atomic_add_fetch(&gR1Stats.us,elapsed,__ATOMIC_RELAXED);
    uint64_t peak = __atomic_load_n(&gR1Stats.peakUs,__ATOMIC_RELAXED);
    while (elapsed > peak && !__atomic_compare_exchange_n(&gR1Stats.peakUs,&peak,
           elapsed,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    // Same lock as dualRing->onSubmit / retireUpTo. No CP mutex acquisition.
    IOInterruptState ist = IOSimpleLockLockDisableInterrupt(gCp.statusLock);
    if (!valid()) {
        rawCount(gR1Stats.changed);
    } else {
        const uint32_t done = gCp.memptrs[1].cpu[1];
        gCp.dualRing->retireUpTo(1u,done);
        __atomic_store_n(&gR1Stats.depth,gCp.dualRing->pendingDepth(1u),__ATOMIC_RELAXED);
        if (static_cast<int32_t>(done-pace.oldest) < 0) rawCount(gR1Stats.pending);
    }
    IOSimpleLockUnlockEnableInterrupt(gCp.statusLock,ist);
}

// Allocation is a boot-time property. Keep tracking ring 0 writes when
// the runtime mode is temporarily zero: the next submit can change rings.
bool x1eGpuTracksRingDeps() { return gRawEnabled && gCp.preemptAllocated; }
void x1eGpuCountIncompleteManifest() { __atomic_add_fetch(&gRawIncomplete,1ULL,__ATOMIC_RELAXED); }
void x1eGpuGetRawStats(X1ERawStats *out)
{
    auto load = [](const uint64_t *v) { return __atomic_load_n(v,__ATOMIC_RELAXED); };
    *out = X1ERawStats{load(&gRawBatches),load(&gRawWaits[0]),load(&gRawWaits[1]),
                       load(&gRawUs),load(&gRawErrors),load(&gRawIncomplete),{}};
    out->diag.ledgerFull = load(&gRawDiag.ledgerFull);
    out->diag.compareLimit = load(&gRawDiag.compareLimit);
    out->diag.compareFallback = load(&gRawDiag.compareFallback);
    out->diag.compareFallbackTimeout = load(&gRawDiag.compareFallbackTimeout);
    out->diag.waitTimeout = load(&gRawDiag.waitTimeout);
    out->diag.waitOther = load(&gRawDiag.waitOther);
    out->diag.stateChanged = load(&gRawDiag.stateChanged);
    out->diag.chase = load(&gRawDiag.chase);
    out->diag.chaseBudget = load(&gRawDiag.chaseBudget);
    out->diag.spinLimit = load(&gRawDiag.spinLimit);
    out->diag.timeoutChased = load(&gRawDiag.timeoutChased);
    out->diag.timeoutProgress = load(&gRawDiag.timeoutProgress);
    out->diag.timeoutLoaded = load(&gRawDiag.timeoutLoaded);
    out->diag.timeoutArmed = load(&gRawDiag.timeoutArmed);
    out->diag.kicks = load(&gRawDiag.kicks);
    out->diag.slices = load(&gRawDiag.slices);
    out->diag.extensions = load(&gRawDiag.extensions);
    out->diag.extendedSuccess = load(&gRawDiag.extendedSuccess);
    out->diag.waitPeakUs = load(&gRawDiag.waitPeakUs);
    out->diag.proceeded = load(&gRawDiag.proceeded);
}

static IOReturn waitFenceImpl(uint64_t fence, uint64_t timeoutNs, uint32_t knownRing, uint64_t rawLimit);
IOReturn x1eGpuSubmitIbs(const uint64_t *iovas, const uint32_t *dwords,
                         uint32_t count, uint64_t *outFence,
                         uint64_t queueId, int32_t effPriority,
                         uint32_t *outRing, const uint64_t *writePages,
                         uint32_t writeCount, bool writesComplete,
                         const x1e_raw::Batch *batch, X1ER1Pace *pace)
{
    if (pace) pace->limit = 0;
    x1e_raw::Reap reap;
    uint64_t rawDeadlineUs = 0, rawLimit = 0;
    uint64_t previousRawTarget = 0;
    uint64_t fallbackEndUs = 0, fallbackLimit = 0;
    bool chased = false;
    bool stopWaiting = false; // Dependency wait given up: submit as if untracked.
    auto giveUp = [&](uint64_t &reason) {
        rawCount(reason);
        rawCount(gRawDiag.proceeded);
        stopWaiting = true;
    };
    if (!gCp.ready || !iovas || !dwords || !count || !outFence)
        return kIOReturnBadArgument;

    IOLockLock(gCp.lock);
    for (unsigned i = 0; i < 20u && __atomic_load_n(&gCp.systemSleepBlocked, __ATOMIC_ACQUIRE); i++) {
        IOLockUnlock(gCp.lock);
        IOSleep(5);
        IOLockLock(gCp.lock);
    }
    if (__atomic_load_n(&gCp.systemSleepBlocked, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gCp.lock);
        return kIOReturnNotReady;
    }
    if (__atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE)) {
        if (!wakeFromSlumberLocked()) {
            IOLockUnlock(gCp.lock);
            return kIOReturnNotReady;
        }
    }
    const bool usePreempt = gCp.preemptReady && !gCp.preempt.dead;
    const uint32_t epoch = __atomic_load_n(&gCp.recoveryEpoch, __ATOMIC_ACQUIRE);
    uint32_t r = 0u;

    constexpr uint32_t kRingDwords = kSizeRing / 4u;
    const uint64_t needed = (usePreempt ? 72u : 28u) + count * 4ULL;
    if (needed >= kRingDwords) {
        IOLockUnlock(gCp.lock);
        return kIOReturnNoSpace;
    }

    if (batch) __atomic_add_fetch(&gRawBatches,1ULL,__ATOMIC_RELAXED);
    // Wait for ring space WITHOUT holding gCp.lock across sleep/delay so preemptCallThunk can switch rings!
    for (unsigned spin = 0; ; ++spin) {
        const uint32_t mode = usePreempt ? __atomic_load_n(&gCp.preemptMode, __ATOMIC_ACQUIRE) : 0u;
        if (usePreempt && gCp.queueTracker) {
            const uint32_t desired = mode ? x1e_gpu::priorityToRing(mode, effPriority) : 0u;
            const uint32_t hwDone[2] = { gCp.memptrs[0].cpu[1], gCp.memptrs[1].cpu[1] };
            r = gCp.queueTracker->resolveRing(queueId, desired, hwDone);
        }
        uint32_t rptr = gCp.memptrs[r].cpu[0];
        uint32_t used = (gCp.wptr[r] - rptr) & (kRingDwords - 1u);
        if (kRingDwords - 1u - used >= needed) {
            if (!batch) break;
            if (!batch->ledger) { IOLockUnlock(gCp.lock); return kIOReturnBadArgument; }
            if (__atomic_load_n(&gCp.poisoned, __ATOMIC_ACQUIRE)) {
                IOLockUnlock(gCp.lock);
                if (previousRawTarget)
                    return rawReject(gRawDiag.stateChanged,kIOReturnNotReady);
                return kIOReturnNotReady;
            }
            // The chosen ring can differ from priorityToRing. Use the actual
            // queue binding, including a previous binding that has not drained.
            const uint32_t other = r ^ 1u;
            batch->ledger->retire(0, gCp.memptrs[0].cpu[1], reap);
            batch->ledger->retire(1, gCp.memptrs[1].cpu[1], reap);
            if (stopWaiting) break;
            uint64_t target = 0;
            bool conservative = false;
            if (!batch->ledger->dependency(r,*batch,target,&conservative) ||
                (conservative && (!target || target > gCp.seqno))) {
                giveUp(gRawDiag.compareLimit);
                break;
            }
            if (!target) break;
            // Sample scheduler state while locked. Progress is observed on
            // this specific ring; never substitute the global retirement value.
            uint32_t before = gCp.memptrs[other].cpu[1];
            bool wasLoaded = gCp.preempt.loadedRing == other;
            bool wasArmed = gCp.preempt.armed;
            IOLockUnlock(gCp.lock);
            // Only this first dependency may extend. Keep the original deadline
            // intact for all later dependency checks, even on the same ring.
            constexpr uint64_t windowUs = 80000ULL;
            const bool first = !previousRawTarget;
            if (first)
                clock_interval_to_deadline(240u,NSEC_PER_MSEC,&rawLimit);
            const uint64_t start = nowUs();
            if (first) rawDeadlineUs = start + windowUs;
            if (previousRawTarget && target > previousRawTarget) {
                rawCount(gRawDiag.chase);
                chased = true;
            }
            previousRawTarget = target;
            // Unknown overlap: allow at most four 4 ms review slices total
            // across all speculative waits. Release gCp.lock as usual, and
            // never enqueue a hardware wait behind a possible signaler.
            if (conservative && !fallbackEndUs) {
                fallbackEndUs = start + 16000ULL;
                clock_interval_to_deadline(16u, NSEC_PER_MSEC, &fallbackLimit);
            }
            const uint64_t endUs = conservative && fallbackEndUs < rawDeadlineUs ?
                                   fallbackEndUs : rawDeadlineUs;
            if (start >= endUs || spin >= 2000u) {
                giveUp(start >= endUs ? gRawDiag.chaseBudget : gRawDiag.spinLimit);
                IOLockLock(gCp.lock);
                if (!gCp.ready || __atomic_load_n(&gCp.systemSleepBlocked, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&gCp.poisoned, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&gCp.recoveryEpoch, __ATOMIC_ACQUIRE) != epoch ||
                    usePreempt != (gCp.preemptReady && !gCp.preempt.dead)) {
                    IOLockUnlock(gCp.lock);
                    return rawReject(gRawDiag.stateChanged,kIOReturnNotReady);
                }
                continue;
            }
            uint64_t windowStart = start;
            for (unsigned attempt = 0; ; ++attempt) {
                const uint64_t end = endUs + windowUs * attempt;
                const uint64_t left = end - windowStart;
                if (attempt) rawCount(gRawDiag.extensions);
                if (conservative) rawCount(gRawDiag.compareFallback);
                rawCount(gRawWaits[other]);
                const IOReturn rc = waitFenceImpl(target,(left < windowUs ? left : windowUs)*1000ULL,
                                                  other,conservative && fallbackLimit < rawLimit ?
                                                  fallbackLimit : rawLimit);
                const uint64_t finish = nowUs();
                __atomic_add_fetch(&gRawUs,finish-windowStart,__ATOMIC_RELAXED);
                const uint64_t elapsed = finish - (rawDeadlineUs-windowUs);
                uint64_t peak = __atomic_load_n(&gRawDiag.waitPeakUs,__ATOMIC_RELAXED);
                while (elapsed > peak && !__atomic_compare_exchange_n(&gRawDiag.waitPeakUs,
                       &peak,elapsed,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
                if (rc != kIOReturnSuccess && rc != kIOReturnTimeout)
                    return rawReject(gRawDiag.waitOther,rc);
                IOLockLock(gCp.lock);
                if (!gCp.ready || __atomic_load_n(&gCp.systemSleepBlocked, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&gCp.poisoned, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&gCp.recoveryEpoch, __ATOMIC_ACQUIRE) != epoch ||
                    usePreempt != (gCp.preemptReady && !gCp.preempt.dead)) {
                    IOLockUnlock(gCp.lock);
                    return rawReject(gRawDiag.stateChanged,kIOReturnNotReady);
                }
                const uint32_t done = gCp.memptrs[other].cpu[1];
                if (rc == kIOReturnSuccess && static_cast<int32_t>(done-uint32_t(target)) >= 0 &&
                    (!conservative || (nowUs() < endUs && mach_absolute_time() < fallbackLimit))) {
                    if (attempt) rawCount(gRawDiag.extendedSuccess);
                    break; // Lock held: repeat ring selection and the full ledger check.
                }
                const bool progress = static_cast<int32_t>(done-before) > 0;
                if (conservative) rawCount(gRawDiag.compareFallbackTimeout);
                if (rc == kIOReturnTimeout && !conservative && first && attempt < 2u && progress &&
                    usePreempt && __atomic_load_n(&gCp.preemptMode,__ATOMIC_ACQUIRE) == mode &&
                    static_cast<int32_t>(done-uint32_t(target)) < 0) {
                    uint64_t latest = 0;
                    bool uncertain = false;
                    if (!batch->ledger->dependency(r,*batch,latest,&uncertain)) {
                        giveUp(gRawDiag.compareLimit);
                        break;
                    }
                    if (!uncertain && latest == target) {
                        windowStart = nowUs();
                        if (windowStart < end + windowUs && mach_absolute_time() < rawLimit) {
                            before = done;
                            wasLoaded = gCp.preempt.loadedRing == other;
                            wasArmed = gCp.preempt.armed;
                            IOLockUnlock(gCp.lock);
                            continue;
                        }
                    }
                }
                if (chased) rawCount(gRawDiag.timeoutChased);
                if (wasLoaded) rawCount(gRawDiag.timeoutLoaded);
                if (wasArmed) rawCount(gRawDiag.timeoutArmed);
                if (progress) rawCount(gRawDiag.timeoutProgress);
                giveUp(gRawDiag.waitTimeout);
                break; // Lock held, state checked above.
            }
            // A writer could have submitted while unlocked. Recheck ring space,
            // ring selection and the live dependency set before emitting PM4.
            continue;
        }
        if (spin >= 2000u) {
            IOLockUnlock(gCp.lock);
            return kIOReturnTimeout;
        }
        if (usePreempt)
            servicePreemptLocked();
        IOLockUnlock(gCp.lock);
        IODelay(50);
        IOLockLock(gCp.lock);
        if (__atomic_load_n(&gCp.systemSleepBlocked, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&gCp.recoveryEpoch, __ATOMIC_ACQUIRE) != epoch ||
            usePreempt != (gCp.preemptReady && !gCp.preempt.dead)) {
            IOLockUnlock(gCp.lock);
            return kIOReturnNotReady;
        }
    }

    const uint64_t mIova = (r == 0u) ? kIovaMemptrs0 : kIovaMemptrs1;
    const uint64_t recIova = (r == 0u) ? kIovaPreemptRec0 : kIovaPreemptRec1;

    // Prologue: BR sync + UCHE flush/invalidate + WFI (+ preemption pseudo-regs & amble) + BOTH threads + IFPC disable
    uint32_t prologue[11] = {
        pm4Type7(0x17u, 1u), (1u << 31) | 1u, // CP_THREAD_CONTROL SYNC|BR
        pm4Type7(0x46u, 1u), 0x32u,           // CP_EVENT_WRITE7 CACHE_FLUSH7
        pm4Type7(0x46u, 1u), 0x33u,           // CP_EVENT_WRITE7 CACHE_INVALIDATE7
        pm4Type7(0x26u, 0u),                  // CP_WAIT_FOR_IDLE
        pm4Type7(0x17u, 1u), 3u,              // CP_THREAD_CONTROL BOTH
        pm4Type7(0x65u, 1u), 0x101u,          // CP_SET_MARKER IFPC off
    };
    if (usePreempt) {
        ringEmitOn(r, prologue, 7u);
        const uint64_t postIova = mIova + 64u;
        uint32_t preemptPrologue[17] = {
            pm4Type7(0x56u, 12u),
            0u, 0u, 0u,
            1u, static_cast<uint32_t>(recIova), static_cast<uint32_t>(recIova >> 32),
            3u, 0u, 0u,
            4u, 0u, 0u,
            pm4Type7(0x55u, 3u),
            static_cast<uint32_t>(postIova), static_cast<uint32_t>(postIova >> 32), 11u | (3u << 20),
        };
        ringEmitOn(r, preemptPrologue, 17u);
        ringEmitOn(r, prologue + 7u, 4u);
    } else {
        ringEmitOn(r, prologue, 11u);
    }

    // Emit each user IB1
    for (uint32_t i = 0; i < count; i++) {
        uint32_t ib[4] = {
            pm4Type7(0x3Fu, 3u),
            static_cast<uint32_t>(iovas[i]),
            static_cast<uint32_t>(iovas[i] >> 32),
            dwords[i],
        };
        ringEmitOn(r, ib, 4u);
    }

    // Epilogue: sync BR + CACHE_CLEAN timestamp fence to memptrs[r]+4 + marker restore (+ yield)
    uint64_t fence = gCp.seqno + 1ULL;
    const uint32_t f32 = static_cast<uint32_t>(fence);
    uint32_t fenceCtrl = 0x31u | (1u << 27) |
                         (__atomic_load_n(&gCp.irqEnabled, __ATOMIC_ACQUIRE) ? (1u << 31) : 0u);

    if (usePreempt) {
        const uint64_t bvAddr = mIova + 12u;
        const uint64_t fAddr  = mIova + 4u;
        uint32_t epilogue[34] = {
            pm4Type7(0x17u, 1u), 1u,              // CP_THREAD_CONTROL BR
            pm4Type7(0x46u, 1u), 0x18u,           // CCU_INVALIDATE_DEPTH
            pm4Type7(0x46u, 1u), 0x19u,           // CCU_INVALIDATE_COLOR
            pm4Type7(0x17u, 1u), 2u,              // CP_THREAD_CONTROL BV
            pm4Type7(0x46u, 4u), 0x31u | (1u << 27),
            static_cast<uint32_t>(bvAddr), static_cast<uint32_t>(bvAddr >> 32), f32,
            pm4Type7(0x17u, 1u), 1u,              // CP_THREAD_CONTROL BR
            pm4Type7(0x14u, 4u), 0u,              // CP_WAIT_TIMESTAMP
            static_cast<uint32_t>(bvAddr), static_cast<uint32_t>(bvAddr >> 32), f32,
            pm4Type7(0x46u, 4u), fenceCtrl,
            static_cast<uint32_t>(fAddr), static_cast<uint32_t>(fAddr >> 32), f32,
            pm4Type7(0x17u, 1u), 3u,              // CP_THREAD_CONTROL BOTH
            pm4Type7(0x65u, 1u), 0x100u,          // CP_SET_MARKER IFPC on
            pm4Type7(0x6Bu, 4u), 0u, 0u, 1u, 0u,  // CP_CONTEXT_SWITCH_YIELD
        };
        ringEmitOn(r, epilogue, 34u);
    } else {
        uint32_t epilogue[10] = {
            pm4Type7(0x17u, 1u), (1u << 31) | 1u, // CP_THREAD_CONTROL SYNC|BR
            pm4Type7(0x46u, 4u),                  // CP_EVENT_WRITE7 CACHE_CLEAN + WRITE_ENABLED (+ IRQ)
            fenceCtrl,
            static_cast<uint32_t>(mIova + 4u),
            static_cast<uint32_t>((mIova + 4u) >> 32),
            f32,
            pm4Type7(0x12u, 0u),                  // CP_WAIT_MEM_WRITES
            pm4Type7(0x65u, 1u), 0x100u,          // CP_SET_MARKER IFPC on
        };
        ringEmitOn(r, epilogue, 10u);
    }

    __asm__ volatile("dsb sy" ::: "memory");
    gCp.ringSubmits[r]++;
    if (gCp.fenceRingMap)
        gCp.fenceRingMap->record(f32, r);
    if (usePreempt) {
        if (gCp.queueTracker)
            gCp.queueTracker->record(queueId, r, f32);
        if (gCp.statusLock && gCp.dualRing) {
            IOInterruptState ist = IOSimpleLockLockDisableInterrupt(gCp.statusLock);
            gCp.dualRing->onSubmit(r, f32);
            if (r == 1u && __atomic_load_n(&gCp.preemptMode,__ATOMIC_ACQUIRE) == 3u) {
                gCp.dualRing->retireUpTo(1u,gCp.memptrs[1].cpu[1]);
                uint32_t oldest = 0;
                const uint32_t depth = gCp.dualRing->pendingDepth(1u,&oldest);
                __atomic_store_n(&gR1Stats.depth,depth,__ATOMIC_RELAXED);
                if (depth > __atomic_load_n(&gR1Stats.peak,__ATOMIC_RELAXED))
                    __atomic_store_n(&gR1Stats.peak,depth,__ATOMIC_RELAXED);
                rawCount(gR1Stats.samples);
                __atomic_add_fetch(&gR1Stats.depthSum,depth,__ATOMIC_RELAXED);
                const uint32_t limit = x1eGpuGetR1DepthLimit();
                if (limit && depth > limit && pace && !previousRawTarget &&
                    x1e_gpu::priorityToRing(3u,effPriority) == 1u)
                    *pace = X1ER1Pace{oldest,epoch,limit,x1eGpuGetR1PaceMs()};
            }
            IOSimpleLockUnlockEnableInterrupt(gCp.statusLock, ist);
        }
    }
    if (batch && !batch->ledger->record(r,*batch,fence))
        rawCount(gRawDiag.ledgerFull);
    x1eAdrenoRecordSurfaceWrites(writePages, writeCount, writesComplete, fence, r);
    __atomic_store_n(&gCp.seqno, fence, __ATOMIC_RELEASE);
    if (usePreempt) {
        if (gCp.currentRing[r] && !gCp.preempt.armed) {
            writeWptrFenced(gCp.wptr[r]);
        } else {
            gCp.restoreWptr[r] = true;
            driveSwitchLocked();
        }
    } else {
        gpuWr(gCp.gpu, kRegCpRbWptr, gCp.wptr[0]);
    }
    updateSharedStatus();
    *outFence = fence;
    if (outRing)
        *outRing = r;
    IOLockUnlock(gCp.lock);
    x1eGmuNotifyActivity();
    return kIOReturnSuccess;
}

static inline uint32_t readDoneForFence(uint32_t target, uint32_t *outRing)
{
    if (!gCp.preemptAllocated) {
        if (outRing) *outRing = 0u;
        return gCp.memptrs[0].cpu[1];
    }
    uint32_t r = 0u;
    if (gCp.fenceRingMap && gCp.fenceRingMap->ringOf(target, &r)) {
        if (outRing) *outRing = r;
        return gCp.memptrs[r].cpu[1];
    }
    if (outRing) *outRing = 0u;
    if (gCp.statusLock && gCp.dualRing) {
        IOInterruptState ist = IOSimpleLockLockDisableInterrupt(gCp.statusLock);
        gCp.dualRing->retireUpTo(0u, gCp.memptrs[0].cpu[1]);
        gCp.dualRing->retireUpTo(1u, gCp.memptrs[1].cpu[1]);
        uint32_t gr = gCp.dualRing->globalRetired();
        IOSimpleLockUnlockEnableInterrupt(gCp.statusLock, ist);
        return gr;
    }
    return gCp.memptrs[0].cpu[1];
}

IOReturn x1eGpuWaitFence(uint64_t fence, uint64_t timeoutNs)
{
    return waitFenceImpl(fence,timeoutNs,2u,0);
}

static IOReturn waitFenceImpl(uint64_t fence, uint64_t timeoutNs, uint32_t knownRing, uint64_t rawLimit)
{
    if (!gCp.ready) return kIOReturnNotReady;
    uint32_t target = static_cast<uint32_t>(fence);
    uint32_t ringIdx = knownRing < 2u ? knownRing : 0u;
    // Explicit dependencies retain their ring even after FenceRingMap wraps.
    auto readDone = [&]() -> uint32_t {
        return knownRing < 2u ? gCp.memptrs[knownRing].cpu[1] : readDoneForFence(target,&ringIdx);
    };

    // Fast path: already completed
    uint32_t done = readDone();
    if (static_cast<int32_t>(done - target) >= 0)
        return kIOReturnSuccess;
    if (timeoutNs == 0)
        return kIOReturnTimeout;

    uint64_t capNs = (timeoutNs > 60000000000ULL) ? 60000000000ULL : timeoutNs;
    uint64_t deadline = 0;
    clock_interval_to_deadline(static_cast<uint32_t>(capNs / 1000ULL ? capNs / 1000ULL : 1ULL),
                               NSEC_PER_USEC, &deadline);

    if (rawLimit && deadline > rawLimit) deadline = rawLimit;

    // Only the cross-ring dependency path supplies a known ring. The
    // submitter has released gCp.lock. Request ordinary scheduler service,
    // never force a ring switch or re-arm hardware from the waiting thread.
    const bool raw = knownRing < 2u;
    uint64_t reviewAt = 0;
    auto review = [&](uint64_t now) {
        if (!raw || now >= deadline || now < reviewAt) return;
        if (reviewAt) rawCount(gRawDiag.slices);
        clock_interval_to_deadline(4u,NSEC_PER_MSEC,&reviewAt);
        if (gCp.preemptCall && gCp.preemptReady &&
            !__atomic_load_n(&gCp.preempt.dead,__ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&gCp.systemSleepBlocked,__ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&gCp.slumbering,__ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&gCp.poisoned,__ATOMIC_ACQUIRE) &&
            static_cast<int32_t>(readDone()-target) < 0) {
            rawCount(gRawDiag.kicks);
            thread_call_enter(gCp.preemptCall);
        }
    };
    if (raw) review(mach_absolute_time());

    // G2: Interrupt-driven wait path (x1e-gpu-irq=1)
    if (__atomic_load_n(&gCp.irqEnabled, __ATOMIC_ACQUIRE)) {
        // Brief 50 us spin for very short submissions before sleeping
        for (unsigned spin = 0; spin < 10u; spin++) {
            done = readDone();
            if (static_cast<int32_t>(done - target) >= 0)
                return kIOReturnSuccess;
            if (mach_absolute_time() >= deadline)
                break;
            IODelay(5);
        }

        while (__atomic_load_n(&gCp.irqEnabled, __ATOMIC_ACQUIRE)) {
            done = readDone();
            if (static_cast<int32_t>(done - target) >= 0)
                return kIOReturnSuccess;
            if (mach_absolute_time() >= deadline) {
                if (timeoutNs >= 100000000ULL) {
                    __atomic_add_fetch(&gCp.slowWaits, 1ULL, __ATOMIC_RELAXED);
                    uint32_t fsr = rd32(gCp.smmu, gCp.cb0Off + 0x58u);
                    uint64_t far = static_cast<uint64_t>(rd32(gCp.smmu, gCp.cb0Off + 0x60u)) |
                                   (static_cast<uint64_t>(rd32(gCp.smmu, gCp.cb0Off + 0x64u)) << 32);
                    uint32_t fsynr0 = rd32(gCp.smmu, gCp.cb0Off + 0x68u);
                    const bool asleep = __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE);
                    IOLog("[x1e-gpu] WaitFence(IRQ) TIMEOUT r=%u target=%u done=%u rptr=%u wptr=%u RBBM=%#x CP_FLT=%#x CB0_FSR=%#x FAR=%#llx FSYNR0=%#x irq=%llu/%llu slow=%llu (slumber=%d)\n",
                          ringIdx, target, done, gCp.memptrs[ringIdx].cpu[0], gCp.wptr[ringIdx],
                          asleep ? 0u : gpuRd(gCp.gpu, kRegRbbmStatus),
                          asleep ? 0u : gpuRd(gCp.gpu, kRegCpHwFault),
                          fsr, static_cast<unsigned long long>(far), fsynr0,
                          static_cast<unsigned long long>(gCp.irqTotal),
                          static_cast<unsigned long long>(gCp.irqFence),
                          static_cast<unsigned long long>(gCp.slowWaits),
                          asleep ? 1 : 0);
                    if (timeoutNs >= 500000000ULL && gCp.recoverEnabled) {
                        IOLockLock(gCp.lock);
                        if (static_cast<int32_t>(readDoneForFence(target, nullptr) - target) < 0) {
                            const uint32_t cb0Fsr = rd32(gCp.smmu, gCp.cb0Off + 0x58u);
                            const uint64_t failuresBefore = gCp.recoveryFailures;
                            recoverHungGpuLocked("fence-timeout-irq");
                            // 仅当存在 SMMU fault 或恢复失败/进入 poisoned 时递增 fault_epoch，
                            // 避免可恢复超时误触发 WindowServer StaleGeneration 死锁。
                            if (cb0Fsr != 0u || gCp.recoveryFailures > failuresBefore ||
                                __atomic_load_n(&gCp.poisoned, __ATOMIC_RELAXED)) {
                                __atomic_add_fetch(&gCp.faults, 1ULL, __ATOMIC_RELAXED);
                                updateSharedStatus();
                            }
                        }
                        IOLockUnlock(gCp.lock);
                    }
                }
                return kIOReturnTimeout;
            }

            // Safety net against missed IRQs (50 ms). Preemption timing is now driven precisely by
            // gCp.preemptTimerCall so heavy compute kernels don't churn 10 ms wakeups and lock contention.
            uint64_t sliceDeadline = deadline;
            uint64_t maxSlice = 0;
            if (raw) {
                // A stream of unrelated IRQs must not postpone the review.
                review(mach_absolute_time());
                maxSlice = reviewAt;
            } else {
                clock_interval_to_deadline(50u, NSEC_PER_MSEC, &maxSlice);
            }
            bool sliced = false;
            if (sliceDeadline > maxSlice) {
                sliceDeadline = maxSlice;
                sliced = true;
            }
            const uint64_t irqBefore = __atomic_load_n(&gCp.irqTotal, __ATOMIC_RELAXED);

            assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gCp.irqEpoch)),
                                 THREAD_UNINT, sliceDeadline);
            __asm__ volatile("dsb sy" ::: "memory");
            done = readDone();
            if (static_cast<int32_t>(done - target) >= 0) {
                clear_wait(current_thread(), THREAD_AWAKENED);
                return kIOReturnSuccess;
            }
            __atomic_add_fetch(&gCp.irqWaitSleeps, 1ULL, __ATOMIC_RELAXED);
            wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
            if (wr == THREAD_TIMED_OUT) {
                // Count 4 ms reviews separately from legacy 50 ms missed-IRQ
                // diagnostics. Recheck completion and deadline before a kick.
                if (raw) continue;
                if (sliced) {
                    const uint64_t irqAfter = __atomic_load_n(&gCp.irqTotal, __ATOMIC_RELAXED);
                    if (irqAfter == irqBefore && !x1eGpuRingBusy()) {
                        __atomic_add_fetch(&gCp.irqWaitTimeouts, 1ULL, __ATOMIC_RELAXED);
                    } else {
                        __atomic_add_fetch(&gCp.irqWaitPreemptSlices, 1ULL, __ATOMIC_RELAXED);
                    }
                }
                if (gCp.preemptCall && gCp.preemptReady && !gCp.preempt.dead)
                    thread_call_enter(gCp.preemptCall);
            } else {
                __atomic_add_fetch(&gCp.irqWaitWakes, 1ULL, __ATOMIC_RELAXED);
            }
        }
    }

    // Fallback polling path (x1e-gpu-irq=0 or after storm fallback)
    uint64_t waitedUs = 0;
    for (;;) {
        done = readDone();
        if (static_cast<int32_t>(done - target) >= 0)
            return kIOReturnSuccess;
        if (mach_absolute_time() >= deadline) {
            if (timeoutNs >= 100000000ULL) {
                __atomic_add_fetch(&gCp.slowWaits, 1ULL, __ATOMIC_RELAXED);   // not a fault, see the IRQ path
                const bool asleep = __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE);
                IOLog("[x1e-gpu] WaitFence TIMEOUT r=%u target=%u done=%u rptr=%u wptr=%u RBBM=%#x CP_FLT=%#x CB0_FSR=%#x (slumber=%d)\n",
                      ringIdx, target, done, gCp.memptrs[ringIdx].cpu[0], gCp.wptr[ringIdx],
                      asleep ? 0u : gpuRd(gCp.gpu, kRegRbbmStatus),
                      asleep ? 0u : gpuRd(gCp.gpu, kRegCpHwFault),
                      rd32(gCp.smmu, gCp.cb0Off + 0x58u),
                      asleep ? 1 : 0);
                if (timeoutNs >= 500000000ULL && gCp.recoverEnabled) {
                    IOLockLock(gCp.lock);
                    if (static_cast<int32_t>(readDoneForFence(target, nullptr) - target) < 0) {
                        const uint32_t cb0Fsr = rd32(gCp.smmu, gCp.cb0Off + 0x58u);
                        const uint64_t failuresBefore = gCp.recoveryFailures;
                        recoverHungGpuLocked("fence-timeout-poll");
                        if (cb0Fsr != 0u || gCp.recoveryFailures > failuresBefore ||
                            __atomic_load_n(&gCp.poisoned, __ATOMIC_RELAXED)) {
                            __atomic_add_fetch(&gCp.faults, 1ULL, __ATOMIC_RELAXED);
                            updateSharedStatus();
                        }
                    }
                    IOLockUnlock(gCp.lock);
                }
            }
            return kIOReturnTimeout;
        }
        if (raw) review(mach_absolute_time());
        if (waitedUs < 250ULL) {
            IODelay(5);
            waitedUs += 5ULL;
        } else if (waitedUs < 2000ULL) {
            IODelay(25);
            waitedUs += 25ULL;
        } else {
            IOSleep(1);
            waitedUs += 1000ULL;
        }
    }
}

uint64_t x1eGpuLastSubmittedFence()
{
    if (!gCp.ready) return 0;
    return __atomic_load_n(&gCp.seqno, __ATOMIC_ACQUIRE);
}

uint64_t x1eGpuReadTimestamp()
{
    if (!gCp.ready || !gCp.lock) return 0;
    IOLockLock(gCp.lock);
    uint64_t ts = 0ULL;
    if (__atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE)) {
        ts = x1e_slumber::interpolateAlwaysOnCounter(
            gCp.savedAlwaysOnTicks, gCp.slumberEnterCntvct, readCntvctEl0());
    } else {
        ts = readAlwaysOnRawLocked();
    }
    IOLockUnlock(gCp.lock);
    return ts;
}

uint64_t x1eGpuFaultCount()
{
    return __atomic_load_n(&gCp.faults, __ATOMIC_ACQUIRE);
}

uint64_t x1eGpuSuspendCount()
{
    return __atomic_load_n(&gCp.suspends, __ATOMIC_ACQUIRE);
}

IOMemoryDescriptor *x1eGpuGetStatusPageMd()
{
    return gCp.statusMd;
}

bool x1eGpuRingBusy()
{
    if (!gCp.ready || __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE))
        return false;
    if (gCp.memptrs[0].cpu[0] != __atomic_load_n(&gCp.wptr[0], __ATOMIC_ACQUIRE))
        return true;
    if (gCp.preemptReady) {
        if (gCp.memptrs[1].cpu[0] != __atomic_load_n(&gCp.wptr[1], __ATOMIC_ACQUIRE))
            return true;
        if (gCp.preempt.armed)
            return true;
    }
    return false;
}

void x1eGpuGetIrqStats(X1EGpuIrqStats *out)
{
    if (!out) return;
    out->enabled      = __atomic_load_n(&gCp.irqEnabled, __ATOMIC_ACQUIRE);
    out->attached     = gCp.irqAttached;
    out->stormMasked  = gCp.irqStormMasked;
    out->seenMask     = gCp.irqSeenMask;
    out->irqTotal     = __atomic_load_n(&gCp.irqTotal, __ATOMIC_RELAXED);
    out->irqFence     = __atomic_load_n(&gCp.irqFence, __ATOMIC_RELAXED);
    out->waitSleeps   = __atomic_load_n(&gCp.irqWaitSleeps, __ATOMIC_RELAXED);
    out->waitWakes    = __atomic_load_n(&gCp.irqWaitWakes, __ATOMIC_RELAXED);
    out->waitTimeouts = __atomic_load_n(&gCp.irqWaitTimeouts, __ATOMIC_RELAXED);
}

void x1eGpuGetRecoveryStats(X1EGpuRecoveryStats *out)
{
    if (!out) return;
    out->enabled         = gCp.recoverEnabled;
    out->statusPageReady = (gCp.statusMd != nullptr);
    out->poisoned        = __atomic_load_n(&gCp.poisoned, __ATOMIC_ACQUIRE);
    out->recoveryEpoch   = __atomic_load_n(&gCp.recoveryEpoch, __ATOMIC_ACQUIRE);
    out->resets          = __atomic_load_n(&gCp.recoveries, __ATOMIC_RELAXED);
    out->failures        = __atomic_load_n(&gCp.recoveryFailures, __ATOMIC_RELAXED);
}

void x1eGpuGetPreemptStats(X1EGpuPreemptStats *out)
{
    if (!out) return;
    out->bootMode       = gCp.preemptBootMode;
    out->mode           = __atomic_load_n(&gCp.preemptMode, __ATOMIC_RELAXED);
    out->allocated      = gCp.preemptAllocated;
    out->active         = gCp.preemptReady && !gCp.preempt.dead && (out->mode > 0u);
    out->dead           = gCp.preempt.dead;
    out->loadedRing     = gCp.preempt.loadedRing;
    out->armed          = gCp.preempt.armed;
    out->agingUs        = gCp.preempt.agingUs;
    out->lastSwitchUs   = gCp.preempt.lastSwitchUs;
    out->apertureAvail  = gCp.apertureAvail;
    out->apertureRet    = gCp.apertureRet;
    out->ringSubmits[0] = gCp.ringSubmits[0];
    out->ringSubmits[1] = gCp.ringSubmits[1];
    out->triggers       = gCp.preempt.triggers;
    out->completions    = gCp.preempt.completions;
    out->nudges         = gCp.preempt.nudges;
    out->timeouts       = gCp.preempt.timeouts;
    out->irqCpSw        = __atomic_load_n(&gCp.irqCpSw, __ATOMIC_RELAXED);
}

void x1eGpuSetPreemptMode(uint32_t mode)
{
    if (mode > 3u) mode = 3u;
    __atomic_store_n(&gCp.preemptMode, mode, __ATOMIC_RELEASE);
    updateSharedStatus();
}

uint32_t x1eGpuGetPreemptMode()
{
    return __atomic_load_n(&gCp.preemptMode, __ATOMIC_RELAXED);
}

void x1eGpuSetPreemptAgingUs(uint32_t us)
{
    if (us < 1000u) us = 1000u;
    if (us > 500000u) us = 500000u;
    if (gCp.lock) {
        IOLockLock(gCp.lock);
        gCp.preempt.agingUs = us;
        IOLockUnlock(gCp.lock);
    } else {
        gCp.preempt.agingUs = us;
    }
}

uint32_t x1eGpuGetPreemptAgingUs()
{
    return gCp.preempt.agingUs;
}

void x1eGpuSetScanoutUbwcEnabled(bool enabled)
{
    __atomic_store_n(&gCp.scanoutUbwcFlag, enabled ? 1u : 0u, __ATOMIC_RELEASE);
    updateSharedStatus();
}

bool x1eGpuGetScanoutUbwcEnabled()
{
    return __atomic_load_n(&gCp.scanoutUbwcFlag, __ATOMIC_RELAXED) != 0u;
}

void x1eGpuGetPtStats(uint32_t *outUsed, uint32_t *outMax, uint64_t *outL2Blocks)
{
    if (gCp.ptLock)
        IOLockLock(gCp.ptLock);
    if (outUsed)
        *outUsed = gCp.clientPt.inUse();
    if (outMax)
        *outMax = 8192u;
    if (outL2Blocks)
        *outL2Blocks = gCp.clientPt.l2Blocks;
    if (gCp.ptLock)
        IOLockUnlock(gCp.ptLock);
}

bool x1eGpuGet2mPages()
{
    return __atomic_load_n(&gX1EGpu2mPages, __ATOMIC_RELAXED) != 0;
}

void x1eGpuSet2mPages(bool enable)
{
    __atomic_store_n(&gX1EGpu2mPages, enable ? 1 : 0, __ATOMIC_RELEASE);
}

void x1eGpuGetTlbStats(X1EGpuTlbStats *out)
{
    if (!out) return;
    out->tlbVaEnabled        = (__atomic_load_n(&gX1EGpuTlbVa, __ATOMIC_ACQUIRE) != 0);
    out->tlbBatchEnabled     = (__atomic_load_n(&gX1EGpuTlbBatch, __ATOMIC_ACQUIRE) != 0);
    out->tlbAllCount         = __atomic_load_n(&gCp.tlbAllCount, __ATOMIC_RELAXED);
    out->tlbVaCalls          = __atomic_load_n(&gCp.tlbVaCalls, __ATOMIC_RELAXED);
    out->tlbVaPages          = __atomic_load_n(&gCp.tlbVaPages, __ATOMIC_RELAXED);
    out->tlbSyncPolls        = __atomic_load_n(&gCp.tlbSyncPolls, __ATOMIC_RELAXED);
    out->tlbSyncMaxPolls     = __atomic_load_n(&gCp.tlbSyncMaxPolls, __ATOMIC_RELAXED);
    out->batchFlushes        = __atomic_load_n(&gCp.tlbBatchFlushes, __ATOMIC_RELAXED);
    out->batchDrained        = __atomic_load_n(&gCp.tlbBatchDrained, __ATOMIC_RELAXED);
    out->batchOverlapFlushes = __atomic_load_n(&gCp.tlbBatchOverlapFlushes, __ATOMIC_RELAXED);
    uint32_t pendCnt = 0u;
    uint64_t pendBytes = 0ULL;
    if (gCp.ptLock) {
        IOLockLock(gCp.ptLock);
        pendCnt   = gCp.tlbBatch.count;
        pendBytes = gCp.tlbBatch.totalBytes;
        IOLockUnlock(gCp.ptLock);
    }
    out->pendingCount = pendCnt;
    out->pendingBytes = pendBytes;
}

bool x1eGpuGetTlbVa()
{
    return __atomic_load_n(&gX1EGpuTlbVa, __ATOMIC_ACQUIRE) != 0;
}

void x1eGpuSetTlbVa(bool enable)
{
    __atomic_store_n(&gX1EGpuTlbVa, enable ? 1 : 0, __ATOMIC_RELEASE);
}

bool x1eGpuGetTlbBatch()
{
    return __atomic_load_n(&gX1EGpuTlbBatch, __ATOMIC_ACQUIRE) != 0;
}

void x1eGpuSetTlbBatch(bool enable)
{
    __atomic_store_n(&gX1EGpuTlbBatch, enable ? 1 : 0, __ATOMIC_RELEASE);
    if (!enable)
        x1eGpuFlushPendingTlb();
}

bool x1eGpuGetLlcc()
{
    return __atomic_load_n(&gX1EGpuLlcc, __ATOMIC_ACQUIRE) != 0;
}

void x1eGpuSetLlcc(bool enable)
{
    __atomic_store_n(&gX1EGpuLlcc, enable ? 1 : 0, __ATOMIC_RELEASE);
    if (!gCp.ready || !gCp.lock || !gCp.gpu)
        return;
    IOLockLock(gCp.lock);
    if (!__atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE) && x1eGmuIsGxPowered()) {
        gpuWr(gCp.gpu, kRegGbifScacheCntl1, enable ? kGbifScacheCntl1Scid9 : 0u);
        gpuWr(gCp.gpu, kRegGbifScacheCntl0, enable ? kGbifScacheCntl0Scid9 : 0u);
        IOLog("[x1e-gpu] runtime LLCC=%d -> GBIF_SCACHE_CNTL0=%#x CNTL1=%#x\n",
              enable ? 1 : 0,
              gpuRd(gCp.gpu, kRegGbifScacheCntl0),
              gpuRd(gCp.gpu, kRegGbifScacheCntl1));
    }
    IOLockUnlock(gCp.lock);
}

void x1eGpuReadScacheRegs(uint32_t *outCntl0, uint32_t *outCntl1)
{
    uint32_t c0 = 0u, c1 = 0u;
    if (gCp.ready && gCp.lock && gCp.gpu) {
        IOLockLock(gCp.lock);
        if (!__atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE) && x1eGmuIsGxPowered()) {
            c0 = gpuRd(gCp.gpu, kRegGbifScacheCntl0);
            c1 = gpuRd(gCp.gpu, kRegGbifScacheCntl1);
        }
        IOLockUnlock(gCp.lock);
    }
    if (outCntl0) *outCntl0 = c0;
    if (outCntl1) *outCntl1 = c1;
}

int x1eGpuProbeLlcc(char *buf, size_t len)
{
    if (!buf || len == 0)
        return 0;

    // M2a 실测定论: 在 DarwinBoot + Gunyah EL2 下直接映射读取 0x25000000/0x26000000 会触发 Stage-2 / XPU 保护异常冻结；
    // 故不再触碰 LLCC MMIO，仅返回安全状态说明。
    return snprintf(buf, len, "blocked_by_gunyah_el2 (0x25000000/0x26000000 stage2 fault confirmed in M2a)");
}

void x1eGpuGetSlumberStats(X1EGpuSlumberStats *out)
{
    if (!out) return;
    out->enabled           = (__atomic_load_n(&gX1EGpuSlumberMode, __ATOMIC_ACQUIRE) > 0);
    out->slumbering        = __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE);
    out->gxPowered         = x1eGmuIsGxPowered();
    out->entries           = __atomic_load_n(&gCp.slumberEntries, __ATOMIC_RELAXED);
    out->wakes             = __atomic_load_n(&gCp.slumberWakes, __ATOMIC_RELAXED);
    out->warmWakes         = __atomic_load_n(&gCp.slumberWarmWakes, __ATOMIC_RELAXED);
    out->coldFallbackWakes = __atomic_load_n(&gCp.slumberColdFallbackWakes, __ATOMIC_RELAXED);
    out->failures          = __atomic_load_n(&gCp.slumberFailures, __ATOMIC_RELAXED);
    out->lastSleepMs       = __atomic_load_n(&gCp.slumberLastSleepMs, __ATOMIC_RELAXED);
    out->totalSleepMs      = __atomic_load_n(&gCp.slumberTotalSleepMs, __ATOMIC_RELAXED);
    out->lastWakeUs        = __atomic_load_n(&gCp.slumberLastWakeUs, __ATOMIC_RELAXED);
    out->maxWakeUs         = __atomic_load_n(&gCp.slumberMaxWakeUs, __ATOMIC_RELAXED);
}

bool x1eGpuIsSlumbering()
{
    return __atomic_load_n(&gCp.slumbering, __ATOMIC_ACQUIRE);
}

bool x1eGpuTryEnterSlumber(bool forceWaitIdle)
{
    if (!gCp.ready || !gCp.lock)
        return false;
    x1eGpuFlushPendingTlb();
    IOLockLock(gCp.lock);
    bool ok = enterSlumberLocked(forceWaitIdle);
    IOLockUnlock(gCp.lock);
    return ok;
}

bool x1eGpuWakeFromSlumber()
{
    if (!gCp.ready || !gCp.lock)
        return false;
    IOLockLock(gCp.lock);
    bool ok = wakeFromSlumberLocked();
    IOLockUnlock(gCp.lock);
    return ok;
}

void x1eGpuPrepareForSystemSleep()
{
    x1eGmuPreSystemSleep();
    if (!gCp.ready || !gCp.lock)
        return;
    x1eGpuFlushPendingTlb();
    IOLockLock(gCp.lock);
    __atomic_store_n(&gCp.systemSleepBlocked, true, __ATOMIC_RELEASE);
    bool ok = enterSlumberLocked(true);
    IOLockUnlock(gCp.lock);
    IOLog("[x1e-gpu] PrepareForSystemSleep -> slumber=%d gxPowered=%d\n",
          ok ? 1 : 0, x1eGmuIsGxPowered() ? 1 : 0);
}

void x1eGpuResumeFromSystemSleep()
{
    if (gCp.ready && gCp.lock) {
        IOLockLock(gCp.lock);
        bool ok = wakeFromSlumberLocked();
        __atomic_store_n(&gCp.systemSleepBlocked, false, __ATOMIC_RELEASE);
        IOLockUnlock(gCp.lock);
        IOLog("[x1e-gpu] ResumeFromSystemSleep -> wake=%d gxPowered=%d\n",
              ok ? 1 : 0, x1eGmuIsGxPowered() ? 1 : 0);
    }
    x1eGmuPostSystemWake();
}
