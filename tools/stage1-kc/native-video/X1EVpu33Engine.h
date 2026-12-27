/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1EVpu33Engine.h — Clean-room Qualcomm Iris VPU33 (X1E80100) hardware HEVC/AVC
 * encoder kernel engine for macOS 27 on Lenovo Yoga Slim 7x.
 *
 * Responsibilities:
 *   1. Power & Clocks: RPMh ARC votes (mxc.lvl / mmcx.lvl), GCC video AHB/AXI0/XO,
 *      VIDEO_CC Lucid OLE PLL0 (1098..1443 MHz -> vcodec0 366..481 MHz), MVS0C/MVS0
 *      GDSCs and branch clocks.
 *   2. APPS SMMU (0x15000000): Dynamically allocates an unused Stage-1 Context Bank
 *      with 36-bit 4 KiB L1->L2->L3 page tables covering Non-Pixel (0x01000000..0x257FFFFF)
 *      and Pixel (0x26000000..0x3FFFFFFF) apertures, routing SIDs 0x1940 & 0x1947.
 *   3. Firmware & TrustZone: Loads qcvss8380.mbn ELF MDT to 0x87700000 (7 MiB carveout),
 *      runs PAS 9 (INIT_IMAGE / MEM_SETUP / AUTH_AND_RESET) and MP_VIDEO_VAR (0x0c/0x08).
 *   4. VPU33 HFI Gen2 Encoder: Boots firmware, performs SYS_INIT (UBWC 4.0 HBB=16),
 *      supports up to 4 concurrent persistent hardware HEVC/AVC encoder sessions, and
 *      includes a built-in 3840x544 self-test (debug.x1e_vpu_ctrl=3).
 */
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/OSDebug.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <stdint.h>
#include <string.h>

#include "../native-display/QcomMdt.h"
#include "../native-display/QcomRpmh.h"
#include "../native-display/QcomScm.h"
#include "../native-display/X1EPlatformShared.h"
#include "X1EDecSlots.h"
#include "X1EVpu33Hfi.h"

extern "C" {
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
int  x1e_adsp_fw_open(const char *path, void **handle, uint64_t *size);
int  x1e_adsp_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void x1e_adsp_fw_close(void *handle);
}

namespace x1e_vpu33 {

static constexpr const char *kDefaultFwPath =
    "/private/var/firmware/qcom/x1e80100/LENOVO/83ED/qcvss8380.mbn";

static constexpr uint64_t kAppsSmmuPhys = 0x15000000ULL;
static constexpr uint64_t kAppsSmmuSize = 0x00100000ULL;
static constexpr uint64_t kCmdDbPhys    = 0x81C60000ULL; /* verified X1E80100 aop-cmd-db@81c60000 */
static constexpr uint64_t kCmdDbSize    = 0x00020000ULL;
static constexpr uint64_t kAppsRscPhys  = 0x17520000ULL; /* APPS RSC DRV-2 */
static constexpr uint64_t kAppsRscSize  = 0x00010000ULL;

/* GCC video branch offsets (verified on live X1E80100 gcc-x1e80100.ko) */
static constexpr uint32_t kGccVideoAhbCbcr       = 0x32004u;
static constexpr uint32_t kGccVideoQmipVcodecAhb = 0x3200Cu;
static constexpr uint32_t kGccVideoQmipVCpuAhb   = 0x32010u;
static constexpr uint32_t kGccVideoAxi0Cbcr      = 0x32018u;
static constexpr uint32_t kGccVideoAxi1Cbcr      = 0x32024u;
static constexpr uint32_t kGccVideoXoCbcr        = 0x32030u;

/* VIDEO_CC offsets (verified on live X1E80100 videocc-sm8550.ko) */
static constexpr uint32_t kVccPll0           = 0x0000u;
static constexpr uint32_t kVccMvs0Rcg        = 0x8000u;
static constexpr uint32_t kVccMvs0cGdsc      = 0x804Cu;
static constexpr uint32_t kVccMvs0cCbcr      = 0x8064u;
static constexpr uint32_t kVccMvs0cDiv       = 0x8070u;
static constexpr uint32_t kVccMvs0Gdsc       = 0x80A4u;
static constexpr uint32_t kVccMvs0Cbcr       = 0x80B8u;
static constexpr uint32_t kVccMvs0Div        = 0x80C4u;
static constexpr uint32_t kVccAhbCbcr        = 0x80F4u;
static constexpr uint32_t kVccXoCbcr         = 0x8124u;
static constexpr uint32_t kVccMvs0ShiftCbcr  = 0x8128u;
static constexpr uint32_t kVccMvs0cShiftCbcr = 0x812Cu;
static constexpr uint32_t kVccSleepCbcr      = 0x8140u;

static constexpr uint32_t kMaxOppPllHz       = 1443000000u; /* L=75, alpha=0x2800 -> MVS0 481 MHz (DT opp-481000000) */
static constexpr uint32_t kMidOppPllHz       = 1098000000u; /* L=57, alpha=0x3000 -> MVS0 366 MHz (DT opp-366000000) */
static constexpr uint32_t kBootOppPllHz      = 576000000u;  /* L=30, alpha=0x0000 -> MVS0 192 MHz (DT opp-192000000) */
static constexpr uint32_t kDefaultBootPllHz  = kMaxOppPllHz;

/* Lucid OLE PLL offsets */
static constexpr uint32_t kPllMode       = 0x00u;
static constexpr uint32_t kPllOpmode     = 0x04u;
static constexpr uint32_t kPllLVal       = 0x10u;
static constexpr uint32_t kPllAlpha      = 0x14u;
static constexpr uint32_t kPllUserCtl    = 0x18u;
static constexpr uint32_t kPllUserCtlU   = 0x1Cu;
static constexpr uint32_t kPllCfgCtl     = 0x20u;
static constexpr uint32_t kPllCfgCtlU    = 0x24u;
static constexpr uint32_t kPllCfgCtlU1   = 0x28u;
static constexpr uint32_t kPllTestCtl    = 0x2Cu;
static constexpr uint32_t kPllTestCtlU   = 0x30u;
static constexpr uint32_t kPllTestCtlU1  = 0x34u;
static constexpr uint32_t kPllTestCtlU2  = 0x38u;

static constexpr uint32_t kMaxSessions    = 4u;
static constexpr uint32_t kNumL2Tables    = 3u;     /* L1[1], L1[2], L1[3] */
static constexpr uint32_t kMaxL3Tables    = 1280u;  /* [0x40000000..0xE0000000) = 2560 MiB / 2 MiB */
static constexpr uint32_t kNonPixSlotBase = 0x81000000u; /* [0x80000000..0x80400000) UC region */
static constexpr uint32_t kNonPixSlotSpan = 0x06000000u; /* 96 MiB x 4 = 384 MiB (covers 4K AVC 84 MiB & HEVC 70 MiB) */
static constexpr uint32_t kPixSlotBase    = 0x99000000u; /* [0x99000000..0xAA000000) 4x68 MiB pixel slots (covers 4K 60 MiB) */
static constexpr uint32_t kPixSlotSpan    = 0x04400000u; /* 68 MiB per encoder slot */
static_assert(X1E_VPU33_IOVA_WIN_BASE == 0x40000000u && X1E_VPU33_IOVA_WIN_END == 0xE0000000u);
static_assert(kDecWinBase[0] >= X1E_VPU33_IOVA_WIN_BASE && kDecWinEnd[0] <= X1E_VPU33_UC_IOVA_BASE);
static_assert(X1E_VPU33_UC_IOVA_BASE + X1E_HFI_UC_REGION_BYTES <= kNonPixSlotBase);
static_assert(kNonPixSlotBase + kMaxSessions * kNonPixSlotSpan <= kPixSlotBase);
static_assert(kPixSlotBase + kMaxSessions * kPixSlotSpan <= kDecWinBase[1]);
static_assert(kDecWinEnd[1] <= X1E_VPU33_IOVA_WIN_END);

struct MmioWin {
    IOMemoryMap      *map  = nullptr;
    volatile uint8_t *va   = nullptr;
    uint64_t          size = 0;

    bool open(uint64_t phys, uint64_t sz, IOOptionBits cacheMode = kIOMapInhibitCache) {
        close();
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, sz, kIODirectionInOut);
        if (!md) return false;
        map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | cacheMode);
        md->release();
        if (!map) return false;
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        size = sz;
        return va != nullptr;
    }
    void close() {
        if (map) { map->release(); map = nullptr; }
        va = nullptr;
        size = 0;
    }
    inline uint32_t rd32(uint32_t off) const {
        uint32_t v = *reinterpret_cast<volatile uint32_t *>(va + off);
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    inline void wr32(uint32_t off, uint32_t v) const {
        __asm__ volatile("dsb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(va + off) = v;
        __asm__ volatile("dsb st" ::: "memory");
    }
    inline void upd32(uint32_t off, uint32_t mask, uint32_t val) const {
        wr32(off, (rd32(off) & ~mask) | (val & mask));
    }
};

struct DmaBuf {
    IOBufferMemoryDescriptor *desc  = nullptr;
    uint8_t                  *va    = nullptr;
    uint32_t                  iova  = 0;
    uint32_t                  bytes = 0;
    bool                      prepared = false;

    void release() {
        if (desc) {
            if (prepared) {
                desc->complete(kIODirectionInOut);
                prepared = false;
            }
            desc->release();
            desc = nullptr;
        }
        va = nullptr;
        iova = 0;
        bytes = 0;
    }
};

struct EncSession {
    bool     active    = false;
    bool     quarantined = false;
    bool     inFlight = false;
    bool     bwVoted  = false;
    uint32_t sessionId = 0; /* non-zero HFI session_id */
    uint32_t width     = 0;
    uint32_t height    = 0;
    uint32_t fps       = 60;
    uint32_t bitrate   = 8000000;
    uint32_t qpInit    = 28;
    uint32_t qpMin     = 18;
    uint32_t qpMax     = 44;
    uint32_t gopFrames = 120;
    bool     isHevc    = true;
    uint32_t framesOut = 0;
    X1EHfiEncBufSizes sz{};

    static constexpr uint32_t kNumBitstreams = 4u;

    /* Non-Pixel DMA buffers */
    DmaBuf arp{};
    DmaBuf vpss{};
    DmaBuf bin{};
    DmaBuf comv{};
    DmaBuf nonComv{};
    DmaBuf line{};
    DmaBuf bitstream[kNumBitstreams]{};

    /* Pixel DMA buffers */
    DmaBuf dpb[2]{};
    DmaBuf raw{};

    void freeBuffers() {
        arp.release();
        vpss.release();
        bin.release();
        comv.release();
        nonComv.release();
        line.release();
        for (uint32_t i = 0; i < kNumBitstreams; ++i)
            bitstream[i].release();
        dpb[0].release();
        dpb[1].release();
        raw.release();
    }
};

struct EngineState {
    IOLock *lock = nullptr;
    volatile int32_t  stage      = 0;   /* 0=idle, 1=probed, 10=fw_ready, 20=sys_init_ok, <0=err */
    volatile int32_t  lastErr    = 0;
    volatile uint32_t smmuBank   = 0xFFFFFFFFu;
    volatile uint32_t smmuMask   = 0u;
    volatile uint32_t mvs0Mhz    = 0u;
    volatile uint32_t ctrlStatus = 0u;
    volatile uint64_t encFrames  = 0u;
    volatile uint64_t encTotalUs = 0u;
    volatile uint32_t lastEncUs  = 0u;
    volatile uint32_t lastEncSz  = 0u;
    volatile uint32_t lastPicTyp = 0u;
    volatile uint32_t selfTestOk = 0u;
    volatile uint64_t decFrames  = 0u;
    volatile uint32_t decSelfTestOk = 0u;
    volatile uint32_t sysErrCode = 0u;
    uint32_t          resetCount = 0u;
    uint32_t          consecResetFail = 0u;
    uint64_t          resetTriedSec = 0u;
    /* Power-off for a system sleep: control and telemetry (0 = stays on) */
    volatile uint32_t sleepMode     = 0u;
    volatile uint32_t sleeping      = 0u;
    volatile uint64_t sleepOffOk    = 0u;
    volatile uint64_t sleepSkipBusy = 0u;
    volatile uint64_t sleepFail     = 0u;
    volatile uint64_t lastSleepMs   = 0u;
    uint8_t           sampleHdr[24] = {};
    char              fwVersion[96] = {};
    char              detail[192]   = {};

    bool     clocksUp  = false;
    bool     smmuReady = false;
    bool     fwAuthed  = false;
    bool     ucMapped  = false;
    bool     ctrlInited = false;
    bool     fwBooted  = false;
    bool     sysReady  = false;
    bool     systemSuspended = false;
    bool     idleOff = false; /* suspended for lack of sessions, the next open powers it up again */
    uint32_t hdrId     = 1u;
    uint32_t pktId     = 1u;
    uint32_t nextSid   = 0x100u;
    uint8_t *msgScratch = nullptr; /* heap-allocated 4 KiB HFI RX buffer (keep off XNU kernel stack) */

    MmioWin vpu{};
    MmioWin vcc{};
    MmioWin gcc{};
    MmioWin smmu{};
    uint32_t smmuPages = 0;
    uint32_t smmuPgSz  = 0;

    /* 3-level 4K APPS SMMU page tables covering 2560 MiB (L1[1]+L1[2]+L1[3]: 0x40000000..0xDFFFFFFF) */
    IOBufferMemoryDescriptor *ptL1 = nullptr;
    IOBufferMemoryDescriptor *ptL2[kNumL2Tables] = {};
    uint64_t *l1Va = nullptr;
    uint64_t *l2Va[kNumL2Tables] = {};
    uint64_t  l1Pa = 0;
    uint64_t  l2Pa[kNumL2Tables] = {};
    IOBufferMemoryDescriptor **ptL3 = nullptr; /* heap-allocated [kMaxL3Tables] to keep kext __DATA tiny */
    uint64_t                 **l3Va = nullptr;

    /* Queue + SFR buffers */
    DmaBuf queueBuf{};
    DmaBuf sfrBuf{};
    X1EHfiQueueCtx qctx{};

    /* Active sessions */
    EncSession sess[kMaxSessions]{};

    /* Per-session HFI RX mailboxes (prevents dropping packets across concurrent enc/dec) */
    static constexpr uint32_t kMaxMailboxes = 12u;
    static_assert(kMaxMailboxes >= kMaxSessions + kMaxDecSessions);
    static constexpr uint32_t kMboxCap      = 24u;
    struct HfiMailbox {
        bool     inUse = false;
        uint32_t sid   = 0u;
        uint16_t head  = 0u;
        uint16_t tail  = 0u;
        uint16_t count = 0u;
        uint16_t lens[kMboxCap]{};
        uint8_t *ring  = nullptr;
    };
    HfiMailbox mboxes[kMaxMailboxes]{};
};

static EngineState *gVpuPtr = nullptr;

static inline EngineState *vpuState()
{
    EngineState *p = __atomic_load_n(&gVpuPtr, __ATOMIC_ACQUIRE);
    if (__builtin_expect(p != nullptr, 1)) return p;
    EngineState *n = new EngineState();
    if (n) n->lock = IOLockAlloc();
    EngineState *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gVpuPtr, &expected, n, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (n) {
            if (n->lock) IOLockFree(n->lock);
            delete n;
        }
        return expected;
    }
    return n;
}

#define gVpu (*x1e_vpu33::vpuState())

/* Whether the firmware's messages raise an interrupt here. Otherwise the wrapper keeps them masked, and waits poll. */
static bool gVpuIrqOn, gVpuIrqTried;

static uint32_t maskIntrLocked()
{
    const uint32_t both = X1E_VPU_INTR_A2H | X1E_VPU_INTR_A2HWD, raw = gVpu.vpu.rd32(X1E_VPU_INTR_MASK);
    gVpu.vpu.wr32(X1E_VPU_INTR_MASK, gVpuIrqOn ? raw & ~both : raw | both);
    return raw;
}

static inline void vpuSyncBwFloor(bool &flag, bool want)
{
    if (flag == want) return;
    flag = want;
    X1EPlatformShared *shared = x1ePlatformShared();
    if (!shared) return;
    if (want) {
        __atomic_add_fetch(&shared->vpuActiveCount, 1u, __ATOMIC_RELEASE);
    } else {
        uint32_t cur = __atomic_load_n(&shared->vpuActiveCount, __ATOMIC_ACQUIRE);
        while (cur > 0u &&
               !__atomic_compare_exchange_n(&shared->vpuActiveCount, &cur, cur - 1u,
                                            true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {}
    }
}

static inline int32_t currentStage()
{
    EngineState *p = __atomic_load_n(&gVpuPtr, __ATOMIC_ACQUIRE);
    return p ? p->stage : 0;
}

static inline uint64_t nowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

static inline void cacheCleanRange(const void *va, size_t bytes)
{
    if (!va || bytes == 0u) return;
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~63ULL;
    uintptr_t e = reinterpret_cast<uintptr_t>(va) + bytes;
    for (; p < e; p += 64u)
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void cacheInvRange(const void *va, size_t bytes)
{
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~63ULL;
    uintptr_t e = reinterpret_cast<uintptr_t>(va) + bytes;
    for (; p < e; p += 64u)
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static void mmioCopySafe(volatile uint8_t *dst, const uint8_t *src, size_t n)
{
    size_t i = 0;
    while (i < n && (reinterpret_cast<uintptr_t>(dst + i) & 7u) != 0u) {
        dst[i] = src[i];
        ++i;
    }
    while (i + 8u <= n) {
        uint64_t v = 0;
        memcpy(&v, src + i, 8u);
        *reinterpret_cast<volatile uint64_t *>(dst + i) = v;
        i += 8u;
    }
    while (i < n) {
        dst[i] = src[i];
        ++i;
    }
}

static void mmioZeroSafe(volatile uint8_t *dst, size_t n)
{
    size_t i = 0;
    while (i < n && (reinterpret_cast<uintptr_t>(dst + i) & 7u) != 0u) {
        dst[i] = 0;
        ++i;
    }
    while (i + 8u <= n) {
        *reinterpret_cast<volatile uint64_t *>(dst + i) = 0ULL;
        i += 8u;
    }
    while (i < n) {
        dst[i] = 0;
        ++i;
    }
}

struct ScmResult {
    int64_t  x0;
    uint64_t x1;
};

static ScmResult scmCall4(uint32_t svc, uint32_t cmd, uint32_t arginfo,
                          uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3)
{
    ScmResult r = { -1, 0 };
    X1EScmLockGuard scmGuard(5u); /* ownerTag 5 = VPU33 */
    for (unsigned busy = 0; busy < 20u; ++busy) {
        uint64_t fn = qcom_scm_fn(svc, cmd);
        uint64_t session = 0;
        uint32_t resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = fn;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = a0;
            register uint64_t x3 __asm__("x3") = a1;
            register uint64_t x4 __asm__("x4") = a2;
            register uint64_t x5 __asm__("x5") = a3;
            register uint64_t x6 __asm__("x6") = session;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                               "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :
                             : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            r.x0 = static_cast<int64_t>(x0);
            r.x1 = x1;
            if (r.x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000u)
                break;
            fn = static_cast<uint64_t>(QCOM_SCM_INTERRUPTED);
            session = x6;
        }
        if (r.x0 != QCOM_SCM_V2_EBUSY)
            break;
        IOSleep(30);
    }
    IOLog("[x1e-vpu33] SCM svc=%#x cmd=%#x a=(%#llx,%#llx,%#llx,%#llx) -> x0=%lld x1=%#llx\n",
          svc, cmd, (unsigned long long)a0, (unsigned long long)a1,
          (unsigned long long)a2, (unsigned long long)a3,
          (long long)r.x0, (unsigned long long)r.x1);
    return r;
}

static inline bool scmOk(const ScmResult &r) { return r.x0 == 0 && r.x1 == 0; }

static void setFail(int32_t st, int32_t err, const char *msg)
{
    gVpu.stage = -st;
    gVpu.lastErr = err;
    strlcpy(gVpu.detail, msg ? msg : "", sizeof(gVpu.detail));
    IOLog("[x1e-vpu33] FAIL stage=%d err=%d (%s)\n", st, err, gVpu.detail);
}

static int fwReadAdapter(void *ctx, uint64_t off, void *to, size_t len)
{
    return x1e_adsp_fw_read(ctx, off, to, len);
}

/* =========================================================================
 * 1. RPMh power rails (mxc.lvl / mmcx.lvl) + GCC + VIDEO_CC clocks/GDSCs
 * ========================================================================= */
static bool sendRpmhActiveBatch(const MmioWin &rscW, const QcomRscLayout &layout,
                                unsigned tcs, const uint32_t *addrs, const uint32_t *vals, uint32_t cnt)
{
    if (!cnt || cnt > 4u) return false;
    constexpr uint32_t kRscTcsOff = 0x00000D00u;
    const uint32_t irqBit = 1u << tcs;
    QcomRpmhWrite writes[24]{};
    const unsigned nw = qcom_rpmh_active_request(&layout, tcs, addrs, vals, cnt, writes, 24u);
    if (!nw) return false;
    const uint32_t irqEn = rscW.rd32(kRscTcsOff + 0u);
    if ((irqEn & irqBit) == 0u)
        rscW.wr32(kRscTcsOff + 0u, irqEn | irqBit);
    rscW.wr32(kRscTcsOff + layout.irq_clear, irqBit);
    for (unsigned i = 0; i < nw; ++i)
        rscW.wr32(kRscTcsOff + writes[i].offset, writes[i].value);

    bool done = false;
    for (unsigned i = 0; i < 200u; ++i) {
        if (rscW.rd32(kRscTcsOff + layout.irq_status) & irqBit) {
            done = true;
            break;
        }
        IODelay(500);
    }
    const unsigned nf = qcom_rpmh_finish(&layout, tcs, writes, 24u);
    for (unsigned i = 0; i < nf; ++i)
        rscW.wr32(kRscTcsOff + writes[i].offset, writes[i].value);
    return done;
}

static bool voteRpmhVideoRails(bool enable)
{
    if (!enable) {
        /* APPS RSC 按资源地址覆盖写，无跨驱动引用计数聚合；mxc.lvl/mmcx.lvl/MM1 与 MDSS/DPU 共享，禁止撤票 */
        IOLog("[x1e-vpu33] rpmh skip unvote: shared mxc/mmcx/MM1 rails kept alive for MDSS\n");
        return true;
    }
    MmioWin dbW{};
    if (!dbW.open(kCmdDbPhys, kCmdDbSize, kIOMapInhibitCache)) {
        snprintf(gVpu.detail, sizeof(gVpu.detail), "rpmh: cmd-db map failed");
        return false;
    }
    uint8_t *dbCopy = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
    if (!dbCopy) { dbW.close(); return false; }
    for (uint32_t i = 0; i < kCmdDbSize; i += 4u) {
        const uint32_t w = dbW.rd32(i);
        memcpy(dbCopy + i, &w, 4u);
    }
    dbW.close();

    QcomRpmhResource mxc{}, mmcx{}, mm1{};
    uint32_t mxcIdx = 0, mmcxIdx = 0;
    const bool hasMxc  = (qcom_cmd_db_find(dbCopy, kCmdDbSize, "mxc.lvl", &mxc) == 0 &&
                          qcom_rpmh_level_index(&mxc, 0xFFFFFFFFu, &mxcIdx) == 0);
    const bool hasMmcx = (qcom_cmd_db_find(dbCopy, kCmdDbSize, "mmcx.lvl", &mmcx) == 0 &&
                          qcom_rpmh_level_index(&mmcx, 0xFFFFFFFFu, &mmcxIdx) == 0);
    static const char *const kBcmNames[1] = { "MM1" };
    QcomRpmhResource bcms[1]{};
    uint32_t bcmMask = 0u;
    for (unsigned i = 0; i < 1u; ++i) {
        if (qcom_cmd_db_find(dbCopy, kCmdDbSize, kBcmNames[i], &bcms[i]) == 0 && bcms[i].address != 0u)
            bcmMask |= (1u << i);
    }
    mm1 = bcms[0];
    const bool hasMm1 = (bcmMask & 1u) != 0u;
    IOFree(dbCopy, kCmdDbSize);

    if (!hasMxc && !hasMmcx && bcmMask == 0u) {
        snprintf(gVpu.detail, sizeof(gVpu.detail), "rpmh: mxc/mmcx/BCMs missing in cmd-db");
        IOLog("[x1e-vpu33] %s\n", gVpu.detail);
        return false;
    }

    MmioWin rscW{};
    if (!rscW.open(kAppsRscPhys, kAppsRscSize, kIOMapInhibitCache)) {
        snprintf(gVpu.detail, sizeof(gVpu.detail), "rpmh: APPS RSC map failed");
        return false;
    }

    // CDSP uses the same APPS RSC TCS. Serialize the vote and publication
    // of the floor so a simultaneous handover cannot drop the video rail.
    X1ERpmhLockGuard rpmhGuard;
    constexpr unsigned kTcs = 1u;
    const QcomRscLayout layout = qcom_rsc_layout(rscW.rd32(0x00u));

    bool railDone = true;
    uint32_t addrs[4] = {};
    uint32_t vals[4]  = {};
    uint32_t cnt = 0;
    if (hasMxc)  { addrs[cnt] = mxc.address;  vals[cnt] = enable ? mxcIdx  : 0u; ++cnt; }
    if (hasMmcx) { addrs[cnt] = mmcx.address; vals[cnt] = enable ? mmcxIdx : 0u; ++cnt; }
    if (cnt > 0u) {
        railDone = sendRpmhActiveBatch(rscW, layout, kTcs, addrs, vals, cnt);
        if (railDone && hasMxc && rpmhGuard.locked)
            rpmhGuard.shared->vpuMxcFloor = mxcIdx;
    }

    /* BCM MM1 TCS vote: commit (bit 30) | valid (bit 29) | x=16 (bits 27:14) | y=0x41 (BIT(0) enable_mask + BW) */
    const uint32_t bcmVoteVal = enable ? 0x60040041u : 0x40000000u;
    bool mm1Done = true;
    uint32_t bcmDoneMask = 0u;
    for (unsigned base = 0; base < 1u; ) {
        cnt = 0;
        uint32_t batchBits[4] = {};
        while (base < 1u && cnt < 4u) {
            if ((bcmMask & (1u << base)) != 0u) {
                addrs[cnt] = bcms[base].address;
                vals[cnt]  = bcmVoteVal;
                batchBits[cnt] = base;
                ++cnt;
            }
            ++base;
        }
        if (cnt > 0u) {
            const bool ok = sendRpmhActiveBatch(rscW, layout, kTcs, addrs, vals, cnt);
            mm1Done = mm1Done && ok;
            if (ok) {
                for (uint32_t j = 0; j < cnt; ++j)
                    bcmDoneMask |= (1u << batchBits[j]);
            }
        }
    }

    rscW.close();
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "rpmh en=%u mxc=%u(%#x) mmcx=%u(%#x) bcm=%#x/%#x mm1=%u(%#x) done=%u/%u",
             enable ? 1u : 0u,
             hasMxc ? (enable ? mxcIdx : 0u) : 99u, mxc.address,
             hasMmcx ? (enable ? mmcxIdx : 0u) : 99u, mmcx.address,
             bcmMask, bcmDoneMask,
             hasMm1 ? 1u : 0u, mm1.address,
             railDone ? 1u : 0u, mm1Done ? 1u : 0u);
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return railDone && mm1Done;
}

static bool enableBranch(const MmioWin &w, uint32_t off, bool skipHalt)
{
    w.upd32(off, 1u, 1u); /* CBCR_ENABLE */
    if (skipHalt || (w.rd32(off) & (1u << 1))) return true; /* skip in HWCG mode */
    for (unsigned i = 0; i < 500u; ++i) {
        if ((w.rd32(off) & (1u << 31)) == 0u) return true;
        IODelay(2);
    }
    return (w.rd32(off) & (1u << 31)) == 0u;
}

static bool disableBranch(const MmioWin &w, uint32_t off, bool skipHalt)
{
    w.upd32(off, 1u, 0u); /* clear CBCR_ENABLE */
    if (skipHalt || (w.rd32(off) & (1u << 1))) return true;
    for (unsigned i = 0; i < 500u; ++i) {
        if ((w.rd32(off) & (1u << 31)) != 0u) return true; /* CLK_OFF asserted */
        IODelay(2);
    }
    return (w.rd32(off) & (1u << 31)) != 0u;
}

static void initGdsc(const MmioWin &w, uint32_t gdscrOff)
{
    /* Wait times from videocc-sm8550: en_rest=2, en_few=2, clk_dis=6; clear HW_CONTROL & SW_OVERRIDE */
    const uint32_t waitMask = (0xFu << 20) | (0xFu << 16) | (0xFu << 12);
    const uint32_t waitVal  = (2u << 20) | (2u << 16) | (6u << 12);
    w.upd32(gdscrOff, (1u << 1) | (1u << 2) | waitMask, waitVal);
}

static bool enableGdsc(const MmioWin &w, uint32_t gdscrOff)
{
    w.upd32(gdscrOff, 1u, 0u); /* clear SW_COLLAPSE */
    bool up = false;
    for (unsigned i = 0; i < 2000u; ++i) {
        if (w.rd32(gdscrOff + 4u) & (1u << 16)) { /* GDSC_CFG: POWER_UP_COMPLETE */
            up = true;
            break;
        }
        IODelay(2);
    }
    if (!up) {
        up = (w.rd32(gdscrOff) & (1u << 31)) != 0u;
    }
    if (up) {
        IODelay(2);
        w.upd32(gdscrOff, (1u << 11), (1u << 11)); /* RETAIN_FF_ENABLE */
    }
    return up;
}

static bool disableGdsc(const MmioWin &w, uint32_t gdscrOff)
{
    w.upd32(gdscrOff, 1u, 1u); /* set SW_COLLAPSE */
    for (unsigned i = 0; i < 1000u; ++i) {
        const uint32_t cfg = w.rd32(gdscrOff + 4u);
        const uint32_t reg = w.rd32(gdscrOff);
        if ((cfg & (1u << 17)) != 0u || (reg & (1u << 31)) == 0u) /* POWER_DOWN_COMPLETE or !PWR_ON */
            return true;
        IODelay(2);
    }
    return (w.rd32(gdscrOff) & (1u << 31)) == 0u;
}

static bool pollMmioMask(const MmioWin &w, uint32_t off, uint32_t mask, uint32_t want,
                         uint32_t stepUs, uint32_t maxUs)
{
    for (uint32_t waited = 0u; ; waited += stepUs) {
        if ((w.rd32(off) & mask) == want) return true;
        if (waited >= maxUs) return false;
        IODelay(stepUs);
    }
}

static bool parkMvs0RcgOnXoLocked()
{
    if (!gVpu.vcc.va) return false;
    gVpu.vcc.upd32(kVccMvs0Rcg, (1u << 1), (1u << 1)); /* CMD_ROOT_EN */
    const bool rootOk = pollMmioMask(gVpu.vcc, kVccMvs0Rcg, (1u << 31), 0u, 1u, 500u);
    if (rootOk) {
        gVpu.vcc.wr32(kVccMvs0Rcg + 4u, 0u); /* XO (parent 0, div 1) */
        gVpu.vcc.upd32(kVccMvs0Rcg, 1u, 1u); /* CMD_UPDATE */
        (void)pollMmioMask(gVpu.vcc, kVccMvs0Rcg, 1u, 0u, 1u, 500u);
    }
    gVpu.vcc.upd32(kVccMvs0Rcg, (1u << 1), 0u);
    return (gVpu.vcc.rd32(kVccMvs0Rcg) & 1u) == 0u;
}

static bool powerOffVpuLocked(uint32_t *outMvs0cGdsc, uint32_t *outMvs0Gdsc)
{
    uint32_t warns = 0u;
    if (!gVpu.vpu.va) (void)gVpu.vpu.open(X1E_VPU33_MMIO_BASE, X1E_VPU33_MMIO_SIZE);
    if (!gVpu.vcc.va) (void)gVpu.vcc.open(X1E_VPU33_VIDEO_CC_BASE, X1E_VPU33_VIDEO_CC_SIZE);
    if (!gVpu.gcc.va) (void)gVpu.gcc.open(X1E_VPU33_GCC_BASE, X1E_VPU33_GCC_SIZE);

    if (!gVpu.vcc.va || !gVpu.gcc.va) return false;

    /* Ensure GCC video AHB is on so VIDEO_CC & wrapper MMIO do not fault */
    (void)enableBranch(gVpu.gcc, kGccVideoAhbCbcr, false);
    (void)enableBranch(gVpu.vcc, kVccAhbCbcr, true);

    const uint32_t mvs0cBefore = gVpu.vcc.rd32(kVccMvs0cGdsc);
    const uint32_t mvs0Before  = gVpu.vcc.rd32(kVccMvs0Gdsc);
    const bool mvs0cUp = (mvs0cBefore & (1u << 31)) != 0u || (mvs0cBefore & 1u) == 0u;
    const bool mvs0Up  = (mvs0Before  & (1u << 31)) != 0u || (mvs0Before  & 1u) == 0u;

    /* Phase 1: Codec / Hardware quiesce + MVS0 GDSC collapse (VPU33 IrisVpu spec) */
    if (gVpu.vpu.va && mvs0cUp && mvs0Up) {
        if ((gVpu.vpu.rd32(X1E_VPU_CORE_PWR_STATUS) & 2u) != 0u) {
            if (gVpu.vpu.rd32(X1E_VPU_CORE_CLK_CFG) != 0u)
                gVpu.vpu.wr32(X1E_VPU_CORE_CLK_CFG, 0u);
            for (uint32_t i = 0u; i < X1E_VPU33_NUM_VPP_PIPE; ++i) {
                if (!pollMmioMask(gVpu.vpu, X1E_VPU_VCODEC_SS_IDLE0 + 4u * i, 0x400000u, 0x400000u, 100u, 20000u)) {
                    ++warns;
                    IOLog("[x1e-vpu33] power-off warn: VPP pipe%u not idle (%#x)\n",
                          i, gVpu.vpu.rd32(X1E_VPU_VCODEC_SS_IDLE0 + 4u * i));
                }
            }
            gVpu.vpu.wr32(X1E_VPU_AON_MVP_NOC_RST_REQ, 3u);
            if (!pollMmioMask(gVpu.vpu, X1E_VPU_AON_MVP_NOC_RST_ACK, 3u, 3u, 100u, 2000u)) ++warns;
            gVpu.vpu.wr32(X1E_VPU_AON_MVP_NOC_RST_REQ, 0u);
            if (!pollMmioMask(gVpu.vpu, X1E_VPU_AON_MVP_NOC_RST_ACK, 3u, 0u, 100u, 2000u)) ++warns;
            gVpu.vpu.wr32(X1E_VPU_AHB_BRIDGE_RST, 3u);
            IODelay(10);
            gVpu.vpu.wr32(X1E_VPU_AHB_BRIDGE_RST, 2u);
            IODelay(10);
            gVpu.vpu.wr32(X1E_VPU_AHB_BRIDGE_RST, 0u);
        }
    }

    /* Exit MVS0 HW_CONTROL if ever enabled, then collapse MVS0 GDSC and turn off MVS0 clocks */
    if (mvs0Before & (1u << 1)) {
        gVpu.vcc.upd32(kVccMvs0Gdsc, (1u << 1), 0u);
        IODelay(2);
        if (!pollMmioMask(gVpu.vcc, kVccMvs0Gdsc + 4u, (1u << 16), (1u << 16), 2u, 2000u)) ++warns;
    }
    if (mvs0Up && !disableGdsc(gVpu.vcc, kVccMvs0Gdsc)) {
        ++warns;
        IOLog("[x1e-vpu33] power-off warn: MVS0 collapse timeout gdscr=%#x cfg=%#x\n",
              gVpu.vcc.rd32(kVccMvs0Gdsc), gVpu.vcc.rd32(kVccMvs0Gdsc + 4u));
    }
    gVpu.vcc.upd32(kVccMvs0Cbcr, (1u << 1), 0u); /* clear HW_CTL before disable */
    if (!disableBranch(gVpu.vcc, kVccMvs0Cbcr, false)) ++warns;
    (void)disableBranch(gVpu.vcc, kVccMvs0ShiftCbcr, true);

    /* Phase 2: Controller quiesce (X2RPMH -> AON/CPU NoC LPI -> Debug Bridge LPI -> TZ AXI/QNS4) */
    if (gVpu.vpu.va && mvs0cUp) {
        gVpu.vpu.wr32(X1E_VPU_X2RPMH, 3u);

        bool aonDone = false;
        for (uint32_t n = 0u; n < 200u; ++n) {
            gVpu.vpu.wr32(X1E_VPU_AON_NOC_LPI_CTL, 1u);
            IODelay(10);
            const uint32_t st = gVpu.vpu.rd32(X1E_VPU_AON_NOC_LPI_ST);
            if ((st & 1u) != 0u || (st & 6u) == 0u) { aonDone = (st & 1u) != 0u; break; }
            gVpu.vpu.wr32(X1E_VPU_AON_NOC_LPI_CTL, 0u);
            IODelay(10);
        }
        if (!aonDone && !pollMmioMask(gVpu.vpu, X1E_VPU_AON_NOC_LPI_ST, 1u, 1u, 100u, 2000u)) ++warns;
        gVpu.vpu.wr32(X1E_VPU_AON_NOC_LPI_CTL, 0u); /* always clear LPI request to avoid poisoning next boot */

        gVpu.vpu.wr32(X1E_VPU_CPU_NOC_LPI_CTL, 1u);
        if (!pollMmioMask(gVpu.vpu, X1E_VPU_CPU_NOC_LPI_ST, 1u, 1u, 100u, 2000u)) ++warns;
        gVpu.vpu.wr32(X1E_VPU_CPU_NOC_LPI_CTL, 0u);

        gVpu.vpu.wr32(X1E_VPU_DBG_BRIDGE_LPI_CTL, 0u);
        if (!pollMmioMask(gVpu.vpu, X1E_VPU_DBG_BRIDGE_LPI_ST, 0xFFFFFFFFu, 0u, 100u, 2000u)) ++warns;

        gVpu.vpu.wr32(X1E_VPU_TZ_CTL_AXI_CLK, 3u); /* CTL_AXI_CLK_HALT | CTL_CLK_HALT */
        gVpu.vpu.wr32(X1E_VPU_TZ_QNS4PDX_RST, 1u);
        IODelay(10);
        gVpu.vpu.wr32(X1E_VPU_TZ_QNS4PDX_RST, 0u);
        gVpu.vpu.wr32(X1E_VPU_TZ_CTL_AXI_CLK, 0u);
    }

    if (!disableBranch(gVpu.vcc, kVccMvs0cCbcr, false)) ++warns;
    (void)disableBranch(gVpu.vcc, kVccMvs0cShiftCbcr, true);
    if (!parkMvs0RcgOnXoLocked()) ++warns;

    gVpu.vcc.upd32(kVccPll0 + kPllMode, 1u, 0u);    /* OUTCTRL = 0 */
    gVpu.vcc.upd32(kVccPll0 + kPllUserCtl, 7u, 0u); /* OUT_MASK = 0 */
    gVpu.vcc.wr32(kVccPll0 + kPllOpmode, 0u);       /* STANDBY */

    (void)disableBranch(gVpu.gcc, kGccVideoAxi0Cbcr, true);
    (void)disableBranch(gVpu.gcc, kGccVideoAxi1Cbcr, true);

    if (mvs0cUp && !disableGdsc(gVpu.vcc, kVccMvs0cGdsc)) {
        ++warns;
        IOLog("[x1e-vpu33] power-off warn: MVS0C collapse timeout gdscr=%#x cfg=%#x\n",
              gVpu.vcc.rd32(kVccMvs0cGdsc), gVpu.vcc.rd32(kVccMvs0cGdsc + 4u));
    }

    /* Pulse AXI0/AXI1 ARES only AFTER MVS0C & MVS0 GDSCs are collapsed */
    gVpu.gcc.upd32(kGccVideoAxi0Cbcr, (1u << 2), (1u << 2));
    gVpu.gcc.upd32(kGccVideoAxi1Cbcr, (1u << 2), (1u << 2));
    IODelay(10);
    gVpu.gcc.upd32(kGccVideoAxi0Cbcr, (1u << 2), 0u);
    gVpu.gcc.upd32(kGccVideoAxi1Cbcr, (1u << 2), 0u);
    IODelay(10);

    const uint32_t cAfter = gVpu.vcc.rd32(kVccMvs0cGdsc);
    const uint32_t dAfter = gVpu.vcc.rd32(kVccMvs0Gdsc);
    if (outMvs0cGdsc) *outMvs0cGdsc = cAfter;
    if (outMvs0Gdsc)  *outMvs0Gdsc  = dAfter;

    const bool collapsedOk = ((cAfter & (1u << 31)) == 0u) && ((dAfter & (1u << 31)) == 0u);
    IOLog("[x1e-vpu33] power-off GDSCs mvs0c=%#x mvs0=%#x collapsed=%u warns=%u\n",
          cAfter, dAfter, collapsedOk ? 1u : 0u, warns);
    return collapsedOk;
}

static bool bringUpClocksAndPower(uint32_t pllHz)
{
    if (gVpu.clocksUp) return true;

    if (!voteRpmhVideoRails(true)) {
        IOLog("[x1e-vpu33] RPMh rail/MM1 vote failed, aborting before VIDEO_CC access\n");
        return false;
    }

    if (!gVpu.gcc.va && !gVpu.gcc.open(X1E_VPU33_GCC_BASE, X1E_VPU33_GCC_SIZE))
        return false;
    if (!gVpu.vcc.va && !gVpu.vcc.open(X1E_VPU33_VIDEO_CC_BASE, X1E_VPU33_VIDEO_CC_SIZE))
        return false;
    if (!gVpu.vpu.va && !gVpu.vpu.open(X1E_VPU33_MMIO_BASE, X1E_VPU33_MMIO_SIZE))
        return false;

    /* Step A: Configure (GCC AHB/XO -> strict halt check BEFORE any VIDEO_CC MMIO!) */
    if (!enableBranch(gVpu.gcc, kGccVideoAhbCbcr, false)) {
        IOLog("[x1e-vpu33] GCC_VIDEO_AHB halt timeout cbcr=%#x, aborting before VIDEO_CC access\n",
              gVpu.gcc.rd32(kGccVideoAhbCbcr));
        return false;
    }
    (void)enableBranch(gVpu.gcc, kGccVideoXoCbcr, true);
    (void)enableBranch(gVpu.gcc, kGccVideoQmipVcodecAhb, true);
    (void)enableBranch(gVpu.gcc, kGccVideoQmipVCpuAhb, true);

    const uint64_t xoHz = 19200000ULL;
    const uint32_t lVal = static_cast<uint32_t>(pllHz / xoHz);
    const uint32_t alpha = static_cast<uint32_t>(((static_cast<uint64_t>(pllHz) % xoHz) << 16) / xoHz);
    const bool alreadyLocked = ((gVpu.vcc.rd32(kVccPll0 + kPllOpmode) & 1u) != 0u &&
                                (gVpu.vcc.rd32(kVccPll0 + kPllMode) & 1u) != 0u &&
                                (gVpu.vcc.rd32(kVccPll0 + kPllMode) & (1u << 31)) != 0u);
    if (!alreadyLocked) {
        // The PLL takes a new divider when it leaves reset. Stopped alone, it goes on with the last one.
        gVpu.vcc.upd32(kVccPll0 + kPllMode, (1u << 2), 0u);
        const uint32_t calLVal = lVal | (0x44u << 16) | (0x44u << 24);
        gVpu.vcc.wr32(kVccPll0 + kPllLVal,      calLVal);
        gVpu.vcc.wr32(kVccPll0 + kPllAlpha,     alpha);
        gVpu.vcc.wr32(kVccPll0 + kPllCfgCtl,    0x20485699u);
        gVpu.vcc.wr32(kVccPll0 + kPllCfgCtlU,   0x00182261u);
        gVpu.vcc.wr32(kVccPll0 + kPllCfgCtlU1,  0x82AA299Cu);
        gVpu.vcc.wr32(kVccPll0 + kPllUserCtlU,  0x00000005u);
        gVpu.vcc.wr32(kVccPll0 + kPllTestCtlU,  0x00000003u);
        gVpu.vcc.wr32(kVccPll0 + kPllTestCtlU1, 0x00009000u);
        gVpu.vcc.wr32(kVccPll0 + kPllTestCtlU2, 0x00000034u);

        gVpu.vcc.upd32(kVccPll0 + kPllMode, 1u, 0u);       /* OUTCTRL = 0 */
        gVpu.vcc.wr32(kVccPll0 + kPllOpmode, 0u);          /* STANDBY */
        gVpu.vcc.upd32(kVccPll0 + kPllMode, (1u << 2), (1u << 2)); /* RESET_N = 1 */
    }

    if (!enableBranch(gVpu.vcc, kVccAhbCbcr, false)) {
        IOLog("[x1e-vpu33] VIDEO_CC_AHB halt timeout cbcr=%#x\n", gVpu.vcc.rd32(kVccAhbCbcr));
        return false;
    }
    (void)enableBranch(gVpu.vcc, kVccXoCbcr, true);
    (void)enableBranch(gVpu.vcc, kVccSleepCbcr, true);

    initGdsc(gVpu.vcc, kVccMvs0cGdsc);
    initGdsc(gVpu.vcc, kVccMvs0Gdsc);

    /* Step B: Controller ON (MVS0C GDSC -> AXI0 ARES pulse -> AXI0/AXI1 -> PLL0 -> RCG -> MVS0C) */
    if (!enableGdsc(gVpu.vcc, kVccMvs0cGdsc)) {
        IOLog("[x1e-vpu33] MVS0C GDSC timeout gdscr=%#x cfg=%#x\n",
              gVpu.vcc.rd32(kVccMvs0cGdsc), gVpu.vcc.rd32(kVccMvs0cGdsc + 4u));
        return false;
    }

    /* Match Sm8550VideoCc.c: pulse GCC_VIDEO_AXI0_CLK_ARES before enabling AXI0/AXI1 branches */
    gVpu.gcc.upd32(kGccVideoAxi0Cbcr, (1u << 2), (1u << 2));
    IODelay(1000);
    gVpu.gcc.upd32(kGccVideoAxi0Cbcr, (1u << 2), 0u);
    IODelay(1000);

    (void)enableBranch(gVpu.gcc, kGccVideoAxi0Cbcr, true);
    (void)enableBranch(gVpu.gcc, kGccVideoAxi1Cbcr, true);

    if (!alreadyLocked) {
        gVpu.vcc.upd32(kVccPll0 + kPllMode, (1u << 2), (1u << 2)); /* RESET_N = 1 */
        gVpu.vcc.wr32(kVccPll0 + kPllOpmode, 1u);                  /* RUN */
        bool locked = false;
        for (unsigned i = 0; i < 2000u; ++i) {
            if (gVpu.vcc.rd32(kVccPll0 + kPllMode) & (1u << 31)) { locked = true; break; }
            IODelay(1);
        }
        if (!locked) {
            IOLog("[x1e-vpu33] PLL0 lock failed pllHz=%u mode=%#x opmode=%#x user=%#x gccAhb=%#x vccAhb=%#x\n",
                  pllHz, gVpu.vcc.rd32(kVccPll0 + kPllMode), gVpu.vcc.rd32(kVccPll0 + kPllOpmode),
                  gVpu.vcc.rd32(kVccPll0 + kPllUserCtl), gVpu.gcc.rd32(kGccVideoAhbCbcr),
                  gVpu.vcc.rd32(kVccAhbCbcr));
            gVpu.vcc.upd32(kVccPll0 + kPllMode, 1u, 0u);
            gVpu.vcc.wr32(kVccPll0 + kPllOpmode, 0u);
            return false;
        }
        gVpu.vcc.upd32(kVccPll0 + kPllUserCtl, 7u, 7u); /* OUT_MASK */
        gVpu.vcc.upd32(kVccPll0 + kPllMode, 1u, 1u);    /* OUTCTRL = 1 */
    }

    /* video_cc_mvs0_clk_src RCG: force ROOT_EN, select parent 1 (PLL0_OUT_MAIN), hid_div=1 */
    gVpu.vcc.upd32(kVccMvs0Rcg, (1u << 1), (1u << 1)); /* CMD_ROOT_EN */
    for (unsigned i = 0; i < 500u && (gVpu.vcc.rd32(kVccMvs0Rcg) & (1u << 31)); ++i) IODelay(1);
    if (gVpu.vcc.rd32(kVccMvs0Rcg) & (1u << 31)) {
        IOLog("[x1e-vpu33] MVS0_RCG ROOT_OFF stuck cmd=%#x\n", gVpu.vcc.rd32(kVccMvs0Rcg));
        return false;
    }
    const uint32_t rcgMask = 0x1Fu | (7u << 8) | (3u << 12) | (1u << 20);
    const uint32_t rcgVal  = 1u | (1u << 8);
    gVpu.vcc.upd32(kVccMvs0Rcg + 4u, rcgMask, rcgVal);
    gVpu.vcc.upd32(kVccMvs0Rcg, 1u, 1u); /* CMD_UPDATE */
    for (unsigned i = 0; i < 500u && (gVpu.vcc.rd32(kVccMvs0Rcg) & 1u); ++i) IODelay(1);
    if (gVpu.vcc.rd32(kVccMvs0Rcg) & 1u) {
        IOLog("[x1e-vpu33] MVS0_RCG CMD_UPDATE stuck cmd=%#x cfg=%#x\n",
              gVpu.vcc.rd32(kVccMvs0Rcg), gVpu.vcc.rd32(kVccMvs0Rcg + 4u));
        return false;
    }
    gVpu.vcc.upd32(kVccMvs0Rcg, (1u << 1), 0u); /* release CMD_ROOT_EN */

    const uint32_t mvs0Div  = (gVpu.vcc.rd32(kVccMvs0Div) & 0xFu) + 1u;
    const uint32_t mvs0cDiv = (gVpu.vcc.rd32(kVccMvs0cDiv) & 0xFu) + 1u;
    gVpu.mvs0Mhz = (pllHz / 1000000u) / (mvs0Div ? mvs0Div : 1u);

    if (!enableBranch(gVpu.vcc, kVccMvs0cCbcr, false)) {
        IOLog("[x1e-vpu33] MVS0C CBCR halt timeout cbcr=%#x\n", gVpu.vcc.rd32(kVccMvs0cCbcr));
        return false;
    }
    (void)enableBranch(gVpu.vcc, kVccMvs0cShiftCbcr, true);

    /* Step C: Hardware ON (MVS0 GDSC -> MVS0 clk + HW_CTL bit 1 -> mask wrapper A2H/WD IRQs -> preset CORE_CLK_CFG=0) */
    if (!enableGdsc(gVpu.vcc, kVccMvs0Gdsc)) {
        IOLog("[x1e-vpu33] MVS0 GDSC timeout gdscr=%#x cfg=%#x\n",
              gVpu.vcc.rd32(kVccMvs0Gdsc), gVpu.vcc.rd32(kVccMvs0Gdsc + 4u));
        return false;
    }
    (void)enableBranch(gVpu.vcc, kVccMvs0Cbcr, true);
    gVpu.vcc.upd32(kVccMvs0Cbcr, (1u << 1), (1u << 1)); /* HW_CTL (videocc-sm8550 video_cc_mvs0_clk hwcg bit 1) */
    (void)enableBranch(gVpu.vcc, kVccMvs0ShiftCbcr, true);
    /* Only mask A2H + A2HWD bits (preserve other wrapper bits instead of writing 0xFFFFFFFF) */
    const uint32_t rawMask = maskIntrLocked();
    gVpu.vpu.wr32(X1E_VPU_CORE_CLK_CFG, 0u); /* CORE_CLK_RUN (preset before PAS auth) */

    gVpu.clocksUp = true;
    const uint32_t pwrSt = gVpu.vpu.rd32(X1E_VPU_CORE_PWR_STATUS);
    const uint32_t ctlSt = gVpu.vpu.rd32(X1E_VPU_CTRL_STATUS);
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "clks UP pll0=%uMHz mvs0Div=%u mvs0cDiv=%u core=%uMHz pwr=%#x ctl=%#x mvs0c=%#x mvs0=%#x rawMask=%#x",
             pllHz / 1000000u, mvs0Div, mvs0cDiv, gVpu.mvs0Mhz, pwrSt, ctlSt,
             gVpu.vcc.rd32(kVccMvs0cCbcr), gVpu.vcc.rd32(kVccMvs0Cbcr), rawMask);
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return true;
}

static bool bringUpClocksWithFallback()
{
    static constexpr uint32_t kOppTable[] = { kMaxOppPllHz, kMidOppPllHz, kBootOppPllHz };
    for (uint32_t pllHz : kOppTable) {
        if (bringUpClocksAndPower(pllHz)) return true;
        gVpu.clocksUp = false;
    }
    return false;
}

/* =========================================================================
 * 2. APPS SMMU (0x15000000) Stage-1 Context Bank & 4 KiB page mapper
 * ========================================================================= */
static bool allocPtPage(IOBufferMemoryDescriptor *&desc, uint64_t *&va, uint64_t &pa)
{
    desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
        4096u, 0x0000000FFFFFF000ULL);
    if (!desc) return false;
    if (desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        desc->release();
        desc = nullptr;
        return false;
    }
    va = reinterpret_cast<uint64_t *>(desc->getBytesNoCopy());
    pa = static_cast<uint64_t>(desc->getPhysicalAddress());
    if (!va || !pa) {
        desc->complete(kIODirectionInOut);
        desc->release();
        desc = nullptr;
        return false;
    }
    memset(va, 0, 4096u);
    cacheCleanRange(va, 4096u);
    return true;
}

static void smmuTlbiCb()
{
    if (!gVpu.smmu.va || gVpu.smmuBank == 0xFFFFFFFFu) return;
    const uint32_t cbOff = (gVpu.smmuPages + gVpu.smmuBank) * gVpu.smmuPgSz;
    gVpu.smmu.wr32(cbOff + 0x618u, 0xFFFFFFFFu); /* CB TLBIALL */
    gVpu.smmu.wr32(cbOff + 0x7F0u, 0xFFFFFFFFu); /* CB TLBSYNC */
    for (int i = 0; i < 1000 && (gVpu.smmu.rd32(cbOff + 0x7F4u) & 1u); ++i)
        IODelay(1);
}

static void smmuTlbiAll()
{
    smmuTlbiCb();
    if (!gVpu.smmu.va) return;
    gVpu.smmu.wr32(0x68u, 0xFFFFFFFFu);          /* Global TLBIALLNSNH */
    gVpu.smmu.wr32(0x70u, 0xFFFFFFFFu);          /* Global TLBGSYNC */
    for (int i = 0; i < 1000 && (gVpu.smmu.rd32(0x74u) & 1u); ++i)
        IODelay(1);
}

static bool setupAppsSmmu()
{
    if (gVpu.smmuReady) return true;
    if (!gVpu.smmu.va && !gVpu.smmu.open(kAppsSmmuPhys, kAppsSmmuSize))
        return false;

    const uint32_t idr0 = gVpu.smmu.rd32(0x20u);
    const uint32_t idr1 = gVpu.smmu.rd32(0x24u);
    const uint32_t idr2 = gVpu.smmu.rd32(0x28u);
    const uint32_t groups = idr0 & 0xFFu;
    const uint32_t banks  = idr1 & 0xFFu;
    const uint32_t pages  = 1u << (((idr1 >> 28) & 7u) + 1u);
    const uint32_t pgSz   = (idr1 & (1u << 31)) ? 65536u : 4096u;
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || groups == 0u || groups > 128u ||
        banks < 2u || banks > 128u || (uint64_t)(pages + banks) * pgSz > kAppsSmmuSize) {
        return false;
    }
    gVpu.smmuPages = pages;
    gVpu.smmuPgSz  = pgSz;

    if (!gVpu.ptL1 && !allocPtPage(gVpu.ptL1, gVpu.l1Va, gVpu.l1Pa)) return false;
    for (uint32_t t = 0; t < kNumL2Tables; ++t) {
        if (!gVpu.ptL2[t] && !allocPtPage(gVpu.ptL2[t], gVpu.l2Va[t], gVpu.l2Pa[t]))
            return false;
    }
    if (!gVpu.ptL3) {
        gVpu.ptL3 = static_cast<IOBufferMemoryDescriptor **>(
            IOMalloc(sizeof(IOBufferMemoryDescriptor *) * kMaxL3Tables));
        if (!gVpu.ptL3) return false;
        memset(gVpu.ptL3, 0, sizeof(IOBufferMemoryDescriptor *) * kMaxL3Tables);
    }
    if (!gVpu.l3Va) {
        gVpu.l3Va = static_cast<uint64_t **>(
            IOMalloc(sizeof(uint64_t *) * kMaxL3Tables));
        if (!gVpu.l3Va) return false;
        memset(gVpu.l3Va, 0, sizeof(uint64_t *) * kMaxL3Tables);
    }

    /* Clear [0x00000000..0x3FFFFFFF]; L1[1..3] cover [0x40000000..0xDFFFFFFF] within VPU3 dma_mask */
    gVpu.l1Va[0] = 0ULL;
    gVpu.l1Va[1] = (gVpu.l2Pa[0] & ~0xFFFULL) | 0x3ULL; /* 0x40000000..0x7FFFFFFF */
    gVpu.l1Va[2] = (gVpu.l2Pa[1] & ~0xFFFULL) | 0x3ULL; /* 0x80000000..0xBFFFFFFF */
    gVpu.l1Va[3] = (gVpu.l2Pa[2] & ~0xFFFULL) | 0x3ULL; /* 0xC0000000..0xDFFFFFFF (only <0xE0000000 mapped) */
    cacheCleanRange(gVpu.l1Va, 4096u);

    /* Find highest unused Context Bank (avoiding USB / MDSS / FastRPC cb=72 / AudioReach cb=71) */
    uint64_t usedBanks[2] = {0, 0};
    for (uint32_t i = 0; i < groups; ++i) {
        const uint32_t smr  = gVpu.smmu.rd32(0x800u + 4u * i);
        const uint32_t s2cr = gVpu.smmu.rd32(0xC00u + 4u * i);
        if (!(smr & 0x80000000u)) continue;
        if ((s2cr & 0x30000u) == 0u) {
            const uint32_t b = s2cr & 0xFFu;
            if (b < banks) usedBanks[b / 64u] |= (1ULL << (b % 64u));
        }
    }

    uint32_t bank = 0xFFFFFFFFu;
    for (int b = static_cast<int>(banks) - 1; b >= 1; --b) {
        if ((usedBanks[b / 64] >> (b % 64)) & 1ULL) continue;
        const uint32_t cbOff = (pages + static_cast<uint32_t>(b)) * pgSz;
        if (gVpu.smmu.rd32(cbOff + 0x00u) & 1u) continue;
        bank = static_cast<uint32_t>(b);
        break;
    }
    if (bank == 0xFFFFFFFFu) return false;

    const uint32_t cbOff = (pages + bank) * pgSz;
    const uint32_t asid  = bank & 0xFFu;
    gVpu.smmu.wr32(0x1800u + 4u * bank, 1u);          /* CBA2R: VA64=1 */
    gVpu.smmu.wr32(0x1000u + 4u * bank, 0x0001F300u); /* CBAR: Stage-1 + S2 bypass */
    gVpu.smmu.wr32(cbOff + 0x00u, 0u);                /* SCTLR = 0 */
    gVpu.smmu.wr32(cbOff + 0x38u, 0x000000FFu);       /* MAIR0[0] = WB-RWA */
    gVpu.smmu.wr32(cbOff + 0x3Cu, 0u);                /* MAIR1 = 0 */
    gVpu.smmu.wr32(cbOff + 0x10u, 0x00038002u);       /* TCR2: PASIZE=40b, AS=1, SEP=111 */
    gVpu.smmu.wr32(cbOff + 0x30u, 0x0080351Cu);       /* TCR: T0SZ=28, WB-RWA, IS, 4K, EPD1=1 */
    gVpu.smmu.wr32(cbOff + 0x20u, static_cast<uint32_t>(gVpu.l1Pa & 0xFFFFFFFFu));
    gVpu.smmu.wr32(cbOff + 0x24u, static_cast<uint32_t>(gVpu.l1Pa >> 32) | (asid << 16));
    gVpu.smmu.wr32(cbOff + 0x28u, 0u);
    gVpu.smmu.wr32(cbOff + 0x2Cu, asid << 16);
    gVpu.smmu.wr32(cbOff + 0x34u, 0u);
    gVpu.smmu.wr32(cbOff + 0x58u, 0xFFFFFFFFu);       /* Clear FSR */

    gVpu.smmuBank = bank;
    smmuTlbiAll();
    gVpu.smmu.wr32(cbOff + 0x00u, 0x00001027u);       /* SCTLR: M=1, TRE=1, AFE=1, CFRE=1 */

    /* Route VPU Stream IDs: 0x1940 and 0x1947 */
    const uint16_t kSids[2] = { X1E_VPU33_SMMU_SID_CORE, X1E_VPU33_SMMU_SID_AUX };
    uint32_t smMask = 0u;
    for (uint32_t s = 0; s < 2u; ++s) {
        uint32_t slot = 0xFFFFFFFFu, freeSlot = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < groups; ++i) {
            const uint32_t smr = gVpu.smmu.rd32(0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (freeSlot == 0xFFFFFFFFu) freeSlot = i;
                continue;
            }
            const uint32_t smrId   = smr & 0x7FFFu;
            const uint32_t smrMask = (smr >> 16) & 0x7FFFu;
            if (((smrId ^ kSids[s]) & ~smrMask) == 0u) {
                slot = i;
                break;
            }
        }
        if (slot == 0xFFFFFFFFu) slot = freeSlot;
        if (slot == 0xFFFFFFFFu) continue;
        gVpu.smmu.wr32(0xC00u + 4u * slot, bank & 0xFFu);             /* S2CR: translate via cb */
        gVpu.smmu.wr32(0x800u + 4u * slot, 0x80000000u | kSids[s]);   /* SMR: valid, exact SID */
        smMask |= (1u << s);
    }
    gVpu.smmuMask = smMask;
    smmuTlbiAll();

    gVpu.smmuReady = (smMask == 3u);
    IOLog("[x1e-vpu33] APPS SMMU ready=%u cb=%u mask=%#x l1Pa=%#llx l2Pa=%#llx SCR0=%#x GFSR=%#x CB_FSR=%#x (SIDs 0x1940,0x1947)\n",
          gVpu.smmuReady ? 1u : 0u, bank, smMask,
          (unsigned long long)gVpu.l1Pa, (unsigned long long)gVpu.l2Pa[1],
          gVpu.smmu.rd32(0x00u), gVpu.smmu.rd32(0x48u), gVpu.smmu.rd32(cbOff + 0x58u));
    return gVpu.smmuReady;
}

static bool smmuMapPage(uint32_t iova, uint64_t pa)
{
    if (iova < X1E_VPU33_IOVA_WIN_BASE || iova >= X1E_VPU33_IOVA_WIN_END ||
        (iova & 0xFFFu) != 0u || (pa & 0xFFFULL) != 0ULL)
        return false;
    const uint32_t rel     = iova - X1E_VPU33_IOVA_WIN_BASE;
    const uint32_t l2Idx   = rel >> 21;
    const uint32_t l3Idx   = (rel >> 12) & 0x1FFu;
    const uint32_t l2Table = l2Idx / 512u;
    const uint32_t l2Slot  = l2Idx % 512u;
    if (l2Idx >= kMaxL3Tables || l2Table >= kNumL2Tables) return false;
    if (!gVpu.l3Va[l2Idx]) {
        uint64_t l3Pa = 0;
        if (!allocPtPage(gVpu.ptL3[l2Idx], gVpu.l3Va[l2Idx], l3Pa))
            return false;
        uint64_t &l2Entry = gVpu.l2Va[l2Table][l2Slot];
        l2Entry = (l3Pa & ~0xFFFULL) | 0x3ULL;
        cacheCleanRange(&l2Entry, sizeof(uint64_t));
    }
    /* 4K page: AttrIndx=0 (WB-RWA), AP=RW(01), SH=IS(11), AF=1, Page(11) => 0x743 */
    gVpu.l3Va[l2Idx][l3Idx] = (pa & ~0xFFFULL) | 0x743ULL;
    return true;
}

/* Clean touched L3/L2 pages and flush SMMU TLB */
static void smmuPublish(uint32_t iovaBase, uint32_t bytes)
{
    const uint32_t l2Start = (iovaBase - X1E_VPU33_IOVA_WIN_BASE) >> 21;
    const uint32_t l2End   = ((iovaBase + bytes - 1u) - X1E_VPU33_IOVA_WIN_BASE) >> 21;
    for (uint32_t idx = l2Start; idx <= l2End && idx < kMaxL3Tables; ++idx) {
        if (gVpu.l3Va[idx]) cacheCleanRange(gVpu.l3Va[idx], 4096u);
    }
    const uint32_t tStart = l2Start / 512u;
    const uint32_t tEnd   = l2End / 512u;
    for (uint32_t t = tStart; t <= tEnd && t < kNumL2Tables; ++t) {
        if (gVpu.l2Va[t]) cacheCleanRange(gVpu.l2Va[t], 4096u);
    }
    smmuTlbiCb();
}

static void smmuUnmap(uint32_t iovaBase, uint32_t bytes)
{
    for (uint32_t off = 0; off < bytes; off += 4096u) {
        const uint32_t rel = iovaBase + off - X1E_VPU33_IOVA_WIN_BASE;
        if ((rel >> 21) < kMaxL3Tables && gVpu.l3Va[rel >> 21]) gVpu.l3Va[rel >> 21][(rel >> 12) & 0x1FFu] = 0u;
    }
    smmuPublish(iovaBase, bytes);
}

static bool allocAndMapDma(DmaBuf &buf, uint32_t iovaBase, uint32_t bytes)
{
    buf.release();
    bytes = (bytes + 4095u) & ~4095u;
    if (bytes <= (4u * 1024u * 1024u)) {
        buf.desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
            bytes, 0x0000000FFFFFF000ULL);
    }
    if (!buf.desc) {
        buf.desc = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut), bytes, 4096u);
    }
    if (!buf.desc) return false;
    if (buf.desc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        buf.release();
        return false;
    }
    buf.prepared = true;
    buf.va = static_cast<uint8_t *>(buf.desc->getBytesNoCopy());
    if (!buf.va) { buf.release(); return false; }
    memset(buf.va, 0, bytes);
    cacheCleanRange(buf.va, bytes);

    uint32_t off = 0, segCnt = 0;
    uint64_t minPa = ~0ULL, maxPa = 0ULL;
    while (off < bytes) {
        IOByteCount segLen = 0;
        const uint64_t pa = static_cast<uint64_t>(
            buf.desc->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone));
        if (!pa || segLen < 4096u) {
            buf.release();
            return false;
        }
        if (pa < minPa) minPa = pa;
        if (pa + segLen > maxPa) maxPa = pa + segLen;
        ++segCnt;
        uint32_t mapped = 0;
        while (mapped < segLen && off < bytes) {
            if (!smmuMapPage(iovaBase + off, pa + mapped)) {
                buf.release();
                return false;
            }
            mapped += 4096u;
            off += 4096u;
        }
    }

    smmuPublish(iovaBase, bytes);
    buf.iova  = iovaBase;
    buf.bytes = bytes;
    IOLog("[x1e-vpu33] mapDMA iova=%#x sz=%#x segs=%u pa=[%#llx..%#llx]\n",
          iovaBase, bytes, segCnt, (unsigned long long)minPa, (unsigned long long)maxPa);
    return true;
}

/* =========================================================================
 * 3. Firmware MDT load + PAS 9 + MP_VIDEO_VAR + VPU33 Boot & SYS_INIT
 * ========================================================================= */
/* The parsed headers take almost 4 KiB, a quarter of a kernel stack, and a file that is not in the cache yet needs most of the rest. */
struct HeapMdtImage {
    QcomMdtImage *image = static_cast<QcomMdtImage *>(IOMallocZero(sizeof(QcomMdtImage)));
    HeapMdtImage() = default;
    HeapMdtImage(const HeapMdtImage &) = delete;
    HeapMdtImage &operator=(const HeapMdtImage &) = delete;
    ~HeapMdtImage() { if (image) IOFree(image, sizeof(QcomMdtImage)); }
};
constexpr vm_offset_t kFileStackBytes = 9u * 1024u; /* below this a read from the disk may run over the end of the stack */

__attribute__((noinline)) static int loadAndAuthFirmwareLocked()
{
    if (gVpu.fwAuthed) return 0;

    const vm_offset_t stackLeft = OSKernelStackRemaining();
    IOLog("[x1e-vpu33] loading the firmware, %lu bytes of stack left\n", static_cast<unsigned long>(stackLeft));
    if (stackLeft < kFileStackBytes) {
        setFail(10, -12, "not enough kernel stack to read the firmware");
        return -12;
    }
    HeapMdtImage headers;
    if (!headers.image) {
        setFail(10, -12, "no memory for the firmware headers");
        return -12;
    }
    QcomMdtImage &mdt = *headers.image;

    void *file = nullptr;
    uint64_t fsz = 0;
    int rc = x1e_adsp_fw_open(kDefaultFwPath, &file, &fsz);
    if (rc != 0 || !file || fsz < 4096u) {
        setFail(10, rc ? rc : -2, "open qcvss8380.mbn failed");
        return -2;
    }

    rc = qcom_mdt_parse(&mdt, fsz, fwReadAdapter, file);
    if (rc != 0) {
        x1e_adsp_fw_close(file);
        setFail(11, rc, "qcom_mdt_parse failed");
        return -5;
    }

    /* Check PAS 9 support */
    ScmResult sup = scmCall4(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_IS_SUPPORTED,
                             qcom_scm_args(1, QCOM_SCM_VAL, 0, 0),
                             X1E_VPU33_PAS_ID, 0, 0, 0);
    if (sup.x0 != 0 || sup.x1 == 0) {
        x1e_adsp_fw_close(file);
        setFail(12, static_cast<int32_t>(sup.x0), "PAS 9 not supported");
        return -19;
    }

    /* 1. Authenticate metadata header via PAS_INIT_IMAGE */
    const uint64_t rawMeta = qcom_mdt_metadata_size(&mdt);
    const uint64_t metaBytes = (rawMeta + 4095ULL) & ~4095ULL;
    IOBufferMemoryDescriptor *metaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
        metaBytes, 0x000000FFFFFFF000ULL);
    if (!metaDesc || metaDesc->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (metaDesc) metaDesc->release();
        x1e_adsp_fw_close(file);
        setFail(13, -12, "meta alloc failed");
        return -12;
    }
    IOMemoryMap *ncMap = metaDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    uint8_t *tmpMeta = static_cast<uint8_t *>(IOMalloc(static_cast<size_t>(rawMeta)));
    if (!ncMap || !tmpMeta || qcom_mdt_metadata(&mdt, fwReadAdapter, file, tmpMeta, rawMeta) != 0) {
        if (tmpMeta) IOFree(tmpMeta, static_cast<size_t>(rawMeta));
        if (ncMap) ncMap->release();
        metaDesc->complete(kIODirectionInOut);
        metaDesc->release();
        x1e_adsp_fw_close(file);
        setFail(14, -5, "mdt metadata read failed");
        return -5;
    }
    volatile uint8_t *ncDst = reinterpret_cast<volatile uint8_t *>(ncMap->getVirtualAddress());
    mmioZeroSafe(ncDst, static_cast<size_t>(metaBytes));
    mmioCopySafe(ncDst, tmpMeta, static_cast<size_t>(rawMeta));
    __asm__ volatile("dsb sy" ::: "memory");
    IOFree(tmpMeta, static_cast<size_t>(rawMeta));
    ncMap->release();

    IOByteCount metaSegLen = 0;
    const uint64_t metaPa = static_cast<uint64_t>(metaDesc->getPhysicalSegment(0, &metaSegLen));
    ScmResult rInit = scmCall4(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE,
                               qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0),
                               X1E_VPU33_PAS_ID, metaPa, 0, 0);
    if (!scmOk(rInit)) {
        metaDesc->complete(kIODirectionInOut);
        metaDesc->release();
        x1e_adsp_fw_close(file);
        setFail(15, static_cast<int32_t>(rInit.x0), "PAS_INIT_IMAGE(9) failed");
        return -1;
    }

    /* 2. PAS_MEM_SETUP to video@87700000 (7 MiB) */
    const uint64_t span = qcom_mdt_span(&mdt);
    const uint64_t setupSpan = (span > X1E_VPU33_FW_CARVEOUT_SIZE) ? X1E_VPU33_FW_CARVEOUT_SIZE : span;
    if (mdt.relocatable) {
        ScmResult rMem = scmCall4(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_MEM_SETUP,
                                  qcom_scm_args(3, 0, 0, 0),
                                  X1E_VPU33_PAS_ID, X1E_VPU33_FW_CARVEOUT_PA, setupSpan, 0);
        if (!scmOk(rMem)) {
            metaDesc->complete(kIODirectionInOut);
            metaDesc->release();
            x1e_adsp_fw_close(file);
            setFail(16, static_cast<int32_t>(rMem.x0), "PAS_MEM_SETUP(9) failed");
            return -2;
        }
    }

    /* 3. Copy ELF load segments into video@87700000 carveout */
    MmioWin carveW{};
    if (!carveW.open(X1E_VPU33_FW_CARVEOUT_PA, X1E_VPU33_FW_CARVEOUT_SIZE, kIOMapWriteCombineCache)) {
        metaDesc->complete(kIODirectionInOut);
        metaDesc->release();
        x1e_adsp_fw_close(file);
        setFail(17, -12, "carveout map failed");
        return -12;
    }
    /* Match Linux iris_fw_load: zero the entire 7 MiB video carveout before loading ELF segments */
    mmioZeroSafe(carveW.va, X1E_VPU33_FW_CARVEOUT_SIZE);
    constexpr size_t kChunk = 256u * 1024u;
    uint8_t *bounce = static_cast<uint8_t *>(IOMalloc(kChunk));
    int loadRc = bounce ? 0 : -12;
    for (unsigned i = 0; !loadRc && i < mdt.count; ++i) {
        const QcomMdtSegment &s = mdt.segment[i];
        if (!s.load) continue;
        uint64_t at = 0;
        if (qcom_mdt_place(&mdt, i, X1E_VPU33_FW_CARVEOUT_PA, X1E_VPU33_FW_CARVEOUT_SIZE, &at) != 0) {
            loadRc = -7;
            break;
        }
        volatile uint8_t *to = carveW.va + at;
        for (uint64_t done = 0; !loadRc && done < s.file_size;) {
            const size_t n = (s.file_size - done < kChunk) ? static_cast<size_t>(s.file_size - done) : kChunk;
            if (x1e_adsp_fw_read(file, s.file_offset + done, bounce, n) != 0) { loadRc = -5; break; }
            mmioCopySafe(to + done, bounce, n);
            done += n;
        }
        if (!loadRc && s.memory_size > s.file_size)
            mmioZeroSafe(to + s.file_size, static_cast<size_t>(s.memory_size - s.file_size));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFree(bounce, kChunk);
    carveW.close();
    x1e_adsp_fw_close(file);

    if (loadRc != 0) {
        metaDesc->complete(kIODirectionInOut);
        metaDesc->release();
        setFail(18, loadRc, "segment load failed");
        return loadRc;
    }

    /* 4. PAS_AUTH_AND_RESET(9) */
    ScmResult rAuth = scmCall4(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET,
                               qcom_scm_args(1, QCOM_SCM_VAL, 0, 0),
                               X1E_VPU33_PAS_ID, 0, 0, 0);
    metaDesc->complete(kIODirectionInOut);
    metaDesc->release();
    if (!scmOk(rAuth)) {
        setFail(19, static_cast<int32_t>(rAuth.x0), "PAS_AUTH_AND_RESET(9) failed");
        return -3;
    }

    /* 5. TrustZone MP_VIDEO_VAR: define Non-Pixel vs Pixel aperture */
    ScmResult rMp = scmCall4(X1E_SCM_SVC_MP, X1E_SCM_MP_VIDEO_VAR,
                             4u, /* 4 VAL args */
                             X1E_VPU33_CP_START, X1E_VPU33_CP_SIZE,
                             X1E_VPU33_NONPIXEL_START, X1E_VPU33_NONPIXEL_SIZE);
    if (rMp.x0 != 0) {
        IOLog("[x1e-vpu33] WARNING: MP_VIDEO_VAR returned x0=%lld x1=%#llx (continuing)\n",
              (long long)rMp.x0, (unsigned long long)rMp.x1);
    }

    gVpu.fwAuthed = true;
    gVpu.stage = 9;
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "PAS9 AUTH OK mpVar=%lld",
             (long long)rMp.x0);
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return 0;
}

static int allocAndInitUcRegionLocked()
{
    if (gVpu.ucMapped) return 0;
    if (!gVpu.msgScratch) {
        gVpu.msgScratch = static_cast<uint8_t *>(IOMalloc(X1E_HFI_MAX_PKT_BYTES));
        if (!gVpu.msgScratch) { setFail(20, -12, "msgScratch alloc failed"); return -12; }
    }

    /* Map the entire 4 MiB UC Region contiguously in IOVA [0x80000000 .. 0x80400000) with zero holes */
    if (!allocAndMapDma(gVpu.queueBuf, X1E_VPU33_UC_IOVA_BASE, X1E_HFI_UC_REGION_BYTES)) {
        setFail(20, -12, "HFI UC region 4MiB DMA map failed");
        return -12;
    }

    const uint32_t sfrOff = X1E_HFI_TOTAL_QUEUE_BYTES;
    gVpu.qctx.base_va   = gVpu.queueBuf.va;
    gVpu.qctx.base_iova = gVpu.queueBuf.iova;
    gVpu.qctx.sfr_va    = reinterpret_cast<volatile uint32_t *>(gVpu.queueBuf.va + sfrOff);
    gVpu.qctx.sfr_iova  = gVpu.queueBuf.iova + sfrOff;
    x1e_hfi_queues_init(&gVpu.qctx);
    cacheCleanRange(gVpu.queueBuf.va, X1E_HFI_UC_REGION_BYTES);

    gVpu.ucMapped = true;
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "UC mapped 4MiB qIova=%#x sfrIova=%#x", gVpu.qctx.base_iova, gVpu.qctx.sfr_iova);
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return 0;
}

static int dumpPreCtrlInitLocked()
{
    if (!gVpu.fwAuthed) {
        int rc = loadAndAuthFirmwareLocked();
        if (rc != 0) return rc;
    }
    if (!gVpu.ucMapped) {
        int rc = allocAndInitUcRegionLocked();
        if (rc != 0) return rc;
    }

    (void)maskIntrLocked();
    gVpu.vpu.wr32(X1E_VPU_CORE_CLK_CFG, 0u); /* CORE_CLK_RUN */

    gVpu.vpu.wr32(X1E_VPU_UC_REGION_ADDR, gVpu.qctx.base_iova);
    gVpu.vpu.wr32(X1E_VPU_UC_REGION_SIZE, X1E_HFI_UC_REGION_BYTES);
    gVpu.vpu.wr32(X1E_VPU_QTBL_ADDR,      gVpu.qctx.base_iova);
    gVpu.vpu.wr32(X1E_VPU_QTBL_INFO,      1u);
    gVpu.vpu.wr32(X1E_VPU_SFR_ADDR,       gVpu.qctx.sfr_iova + X1E_VPU_ARCH_LX);
    gVpu.vpu.wr32(X1E_VPU_SCIACMDARG3,    1u);

    const uint32_t cbOff    = (gVpu.smmuPages + gVpu.smmuBank) * gVpu.smmuPgSz;
    const uint32_t ucAddr   = gVpu.vpu.rd32(X1E_VPU_UC_REGION_ADDR);
    const uint32_t ucSize   = gVpu.vpu.rd32(X1E_VPU_UC_REGION_SIZE);
    const uint32_t qtblAddr = gVpu.vpu.rd32(X1E_VPU_QTBL_ADDR);
    const uint32_t sfrAddr  = gVpu.vpu.rd32(X1E_VPU_SFR_ADDR);
    const uint32_t ctlSt    = gVpu.vpu.rd32(X1E_VPU_CTRL_STATUS);
    const uint32_t pwrSt    = gVpu.vpu.rd32(X1E_VPU_CORE_PWR_STATUS);
    const uint32_t intrMask = gVpu.vpu.rd32(X1E_VPU_INTR_MASK);
    const uint32_t intrSt   = gVpu.vpu.rd32(X1E_VPU_INTR_STATUS);
    const uint32_t mvs0cDiv = (gVpu.vcc.rd32(kVccMvs0cDiv) & 0xFu) + 1u;
    const uint32_t mvs0Div  = (gVpu.vcc.rd32(kVccMvs0Div) & 0xFu) + 1u;
    const uint32_t smmuGfsr = gVpu.smmu.rd32(0x48u);
    const uint32_t smmuFsr  = gVpu.smmu.rd32(cbOff + 0x58u);

    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "PRE_INIT uc=%#x/%#x qt=%#x sfr=%#x ctl=%#x pwr=%#x imask=%#x ist=%#x div=%u/%u gfsr=%#x fsr=%#x",
             ucAddr, ucSize, qtblAddr, sfrAddr, ctlSt, pwrSt,
             intrMask, intrSt, mvs0cDiv, mvs0Div, smmuGfsr, smmuFsr);
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return 0;
}

static int triggerCtrlInitLocked()
{
    if (gVpu.ctrlInited) return 0;
    if (!gVpu.fwAuthed) {
        int rc = loadAndAuthFirmwareLocked();
        if (rc != 0) return rc;
    }
    if (!gVpu.ucMapped) {
        int rc = allocAndInitUcRegionLocked();
        if (rc != 0) return rc;
    }

    /* Preserve remaining wrapper bits */
    (void)maskIntrLocked();
    gVpu.vpu.wr32(X1E_VPU_CORE_CLK_CFG, 0u); /* CORE_CLK_RUN */

    gVpu.vpu.wr32(X1E_VPU_UC_REGION_ADDR, gVpu.qctx.base_iova);
    gVpu.vpu.wr32(X1E_VPU_UC_REGION_SIZE, X1E_HFI_UC_REGION_BYTES);
    gVpu.vpu.wr32(X1E_VPU_QTBL_ADDR,      gVpu.qctx.base_iova);
    gVpu.vpu.wr32(X1E_VPU_QTBL_INFO,      1u);
    gVpu.vpu.wr32(X1E_VPU_SFR_ADDR,       gVpu.qctx.sfr_iova + X1E_VPU_ARCH_LX);

    gVpu.vpu.wr32(X1E_VPU_SCIACMDARG3, 1u);
    gVpu.vpu.wr32(X1E_VPU_CTRL_INIT,   1u);

    uint32_t st = 0;
    for (unsigned i = 0; i < 2000u; ++i) {
        st = gVpu.vpu.rd32(X1E_VPU_CTRL_STATUS);
        if (st != 0u) break;
        IODelay(100);
    }
    gVpu.ctrlStatus = st;
    const uint32_t cbOff   = (gVpu.smmuPages + gVpu.smmuBank) * gVpu.smmuPgSz;
    const uint32_t smmuFsr = gVpu.smmu.rd32(cbOff + 0x58u);
    const uint64_t smmuFar = static_cast<uint64_t>(gVpu.smmu.rd32(cbOff + 0x60u)) |
                             (static_cast<uint64_t>(gVpu.smmu.rd32(cbOff + 0x64u)) << 32);
    const uint32_t intrSt  = gVpu.vpu.rd32(X1E_VPU_INTR_STATUS);
    const uint32_t x2rpmh  = gVpu.vpu.rd32(X1E_VPU_X2RPMH);
    if (st == 0u || (st & X1E_VPU_CTRL_ERR_MASK) != 0u || (st & 1u) == 0u) {
        IOLog("[x1e-vpu33] CTRL_INIT fail: st=%#x fsr=%#x far=%#llx intr=%#x x2r=%#x\n",
              st, smmuFsr, (unsigned long long)smmuFar, intrSt, x2rpmh);
        setFail(22, -110, "VPU CTRL_STATUS boot timeout/error");
        return -110;
    }

    /* Match qcom-iris iris_vpu_boot_firmware: enable H2XSOFTINTEN=1 & clear X2RPMH=0 immediately after CTRL_STATUS! */
    gVpu.vpu.wr32(X1E_VPU_H2XSOFTINTEN, 1u);
    gVpu.vpu.wr32(X1E_VPU_X2RPMH,       0u);

    gVpu.ctrlInited = true;
    gVpu.stage = 10;
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "CTRL_INIT OK st=%#x fsr=%#x far=%#llx intr=%#x h2x=%#x x2r=%#x",
             st, smmuFsr, (unsigned long long)smmuFar, intrSt,
             gVpu.vpu.rd32(X1E_VPU_H2XSOFTINTEN), gVpu.vpu.rd32(X1E_VPU_X2RPMH));
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return 0;
}

static int enableDoorbellAndHwModeLocked()
{
    if (gVpu.fwBooted) return 0;
    if (!gVpu.ctrlInited) {
        int rc = triggerCtrlInitLocked();
        if (rc != 0) return rc;
    }

    gVpu.vpu.wr32(X1E_VPU_H2XSOFTINTEN, 1u);
    gVpu.vpu.wr32(X1E_VPU_X2RPMH,       0u);

    /* Match live X1E80100 qcom-iris iris_vpu_set_hwmode: AHB bridge sync reset 3->2->0 + MVS0 HW_CONTROL */
    gVpu.vpu.wr32(X1E_VPU_AHB_BRIDGE_RST, 3u);
    gVpu.vpu.wr32(X1E_VPU_AHB_BRIDGE_RST, 2u);
    gVpu.vpu.wr32(X1E_VPU_AHB_BRIDGE_RST, 0u);
    gVpu.vcc.upd32(kVccMvs0Gdsc, (1u << 1), (1u << 1)); /* MVS0 GDSC HW_CONTROL */
    IODelay(2);

    gVpu.fwBooted = true;
    gVpu.stage = 11;
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "HWMODE OK ctrl=%#x mvs0Gdsc=%#x h2x=%#x x2r=%#x",
             gVpu.vpu.rd32(X1E_VPU_CTRL_STATUS), gVpu.vcc.rd32(kVccMvs0Gdsc),
             gVpu.vpu.rd32(X1E_VPU_H2XSOFTINTEN), gVpu.vpu.rd32(X1E_VPU_X2RPMH));
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return 0;
}

static inline int bootVpuWrapperLocked()
{
    /* Keep MVS0 GDSC in SW ON during SYS_INIT bring-up; ctrl=17 tests AHB_BRIDGE_RST + HW_CONTROL separately */
    return triggerCtrlInitLocked();
}

static inline void ringDoorbell()
{
    gVpu.vpu.wr32(X1E_VPU_CPU_IC_SOFTINT, X1E_VPU_SOFTINT_H2A_BIT);
}

static int sendHfiMsgLocked(const uint8_t *msg, uint32_t bytes)
{
    if (!bytes) return -22;
    int rc = x1e_hfi_queue_push_cmd(&gVpu.qctx, msg, bytes);
    if (rc != 0) return rc;
    ringDoorbell();
    return 0;
}

static EngineState::HfiMailbox *mboxFindOrAllocLocked(uint32_t sid, bool create)
{
    for (uint32_t i = 0; i < EngineState::kMaxMailboxes; ++i) {
        if (gVpu.mboxes[i].inUse && gVpu.mboxes[i].sid == sid)
            return &gVpu.mboxes[i];
    }
    if (!create) return nullptr;
    for (uint32_t i = 0; i < EngineState::kMaxMailboxes; ++i) {
        auto &mb = gVpu.mboxes[i];
        if (mb.inUse) continue;
        if (!mb.ring) {
            mb.ring = static_cast<uint8_t *>(
                IOMalloc(static_cast<size_t>(EngineState::kMboxCap) * X1E_HFI_MAX_PKT_BYTES));
            if (!mb.ring) return nullptr;
        }
        mb.inUse = true;
        mb.sid   = sid;
        mb.head  = 0u;
        mb.tail  = 0u;
        mb.count = 0u;
        return &mb;
    }
    return nullptr;
}

static void mboxRegisterLocked(uint32_t sid)
{
    (void)mboxFindOrAllocLocked(sid, true);
}

static void mboxUnregisterLocked(uint32_t sid)
{
    if (sid == 0u) return;
    if (auto *mb = mboxFindOrAllocLocked(sid, false)) {
        mb->inUse = false;
        mb->sid   = 0u;
        mb->head  = mb->tail = mb->count = 0u;
    }
}

/* GIC SPI 174. The firmware raises it for each message, as rx_req in the queue header asks. The handler leaves the block
 * alone, which may be without power once the lock is free: it masks the line and wakes whoever waits, and the next wait
 * unmasks it. The line drops when dispatchHfiOnceLocked() clears A2H. */
static constexpr uint32_t kVpuIntid = 32u + 174u;
static uint8_t gVpuEvent;
static volatile uint32_t gVpuIrqs;

static void vpuIrq(void *)
{
    (void)armcpu_spi_set_enabled(kVpuIntid, false);
    __atomic_add_fetch(&gVpuIrqs, 1u, __ATOMIC_RELAXED);
    thread_wakeup(reinterpret_cast<event_t>(&gVpuEvent));
}

static bool messageIrqLocked()
{
    if (!gVpuIrqTried) {
        gVpuIrqTried = true;
        uint32_t readback = 0;
        uint64_t router = 0;
        const IOReturn rc = armcpu_spi_attach(kVpuIntid, false, vpuIrq, nullptr, &readback, &router);
        gVpuIrqOn = rc == kIOReturnSuccess;
        maskIntrLocked();
        IOLog("[x1e-vpu33] message interrupt %s rc=%#x\n", gVpuIrqOn ? "on" : "not available, polling", rc);
    }
    return gVpuIrqOn;
}

/* A system sleep switches the block off with its sessions open. Whoever needs it meanwhile waits for the wake-up. */
static void lockEngine()
{
    IOLockLock(gVpu.lock);
    while (gVpu.systemSuspended && !gVpu.idleOff) IOLockSleep(gVpu.lock, &gVpu.systemSuspended, THREAD_UNINT);
}

/* Gives up the lock until a message may have come, or until the deadline. The wait is armed before the line is, so an
 * interrupt in between is not lost. */
static void waitMessageLocked(uint64_t until)
{
    assert_wait_deadline(reinterpret_cast<event_t>(&gVpuEvent), THREAD_UNINT, until);
    if (gVpuIrqOn) (void)armcpu_spi_set_enabled(kVpuIntid, true);
    IOLockUnlock(gVpu.lock);
    thread_block(THREAD_CONTINUE_NULL);
    lockEngine();
}

static void mboxPushLocked(EngineState::HfiMailbox &mb, const uint8_t *raw, uint32_t len)
{
    if (!mb.ring || len == 0u || len > X1E_HFI_MAX_PKT_BYTES) return;
    if (mb.count >= EngineState::kMboxCap) {
        IOLog("[x1e-vpu33] mbox overflow sid=%#x (dropping oldest)\n", mb.sid);
        mb.head = static_cast<uint16_t>((mb.head + 1u) % EngineState::kMboxCap);
        mb.count--;
    }
    memcpy(mb.ring + static_cast<size_t>(mb.tail) * X1E_HFI_MAX_PKT_BYTES, raw, len);
    mb.lens[mb.tail] = static_cast<uint16_t>(len);
    mb.tail = static_cast<uint16_t>((mb.tail + 1u) % EngineState::kMboxCap);
    mb.count++;
}

static void drainDebugQueueLocked(uint8_t *scratch)
{
    for (int iter = 0; iter < 8; ++iter) {
        const int dr = x1e_hfi_queue_pop(&gVpu.qctx, X1E_HFI_Q_DBG, scratch, X1E_HFI_MAX_PKT_BYTES);
        if (dr <= 0) break;
        static uint32_t dbgLogged = 0u;
        if (dbgLogged < 96u) {
            char dbgTxt[192];
            uint32_t j = 0u;
            const uint32_t startOff = (dr > static_cast<int>(sizeof(X1EHfiMsgHeader) + sizeof(X1EHfiPacket)))
                ? static_cast<uint32_t>(sizeof(X1EHfiMsgHeader) + sizeof(X1EHfiPacket)) : 0u;
            for (uint32_t k = startOff; k < static_cast<uint32_t>(dr) && j + 1u < sizeof(dbgTxt); ++k) {
                const uint8_t ch = scratch[k];
                if (ch >= 32u && ch < 127u) dbgTxt[j++] = static_cast<char>(ch);
                else if (j > 0u && dbgTxt[j - 1u] != ' ') dbgTxt[j++] = ' ';
            }
            dbgTxt[j] = '\0';
            if (j > 0u) {
                ++dbgLogged;
                IOLog("[x1e-vpu33] FW_DBG(%d): %s\n", dr, dbgTxt);
            }
        }
    }
}

/* 从硬件 MSG 队列读取最多 1 条消息，按 header.session_id 路由到各 session 邮箱。
 * 返回：1=读到并路由了1条，0=队列空，-110=看门狗，<0=队列错误。 */
static int dispatchHfiOnceLocked()
{
    uint8_t *raw = gVpu.msgScratch;
    if (!raw) return -12;

    const uint32_t intr = gVpu.vpu.rd32(X1E_VPU_INTR_STATUS);
    if (intr & X1E_VPU_INTR_A2HWD) {
        gVpu.vpu.wr32(X1E_VPU_CPU_A2HSOFTINTCLR, 1u);
        IOLog("[x1e-vpu33] WATCHDOG interrupt! intr=%#x\n", intr);
        gVpu.sysErrCode = 0xDEAD0001u;
        return -110;
    }
    if (intr & (X1E_VPU_INTR_A2H | X1E_VPU_CTRL_IDLE_MSG)) {
        gVpu.vpu.wr32(X1E_VPU_CPU_A2HSOFTINTCLR, 1u);
    }

    const int r = x1e_hfi_queue_pop(&gVpu.qctx, X1E_HFI_Q_MSG, raw, X1E_HFI_MAX_PKT_BYTES);
    if (r < 0) return r;
    if (r == 0) {
        drainDebugQueueLocked(raw);
        return 0;
    }

    const uint32_t len = static_cast<uint32_t>(r);
    if (len >= sizeof(X1EHfiMsgHeader)) {
        X1EHfiMsgHeader hdr;
        memcpy(&hdr, raw, sizeof(hdr));
        /* 检查是否有系统级错误包，记录全局错误状态 */
        uint32_t off = sizeof(hdr);
        for (uint32_t i = 0; i < hdr.num_packets && off + sizeof(X1EHfiPacket) <= hdr.size && hdr.size <= len; ++i) {
            X1EHfiPacket pkt;
            memcpy(&pkt, raw + off, sizeof(pkt));
            if (pkt.size < sizeof(X1EHfiPacket) || pkt.size > hdr.size - off) break;
            if ((pkt.flags & X1E_HFI_FW_FLAG_SYSTEM_ERR) ||
                (pkt.type >= X1E_HFI_SYSTEM_ERR_BEGIN && pkt.type <= X1E_HFI_SYSTEM_ERR_END)) {
                gVpu.sysErrCode = pkt.type;
                IOLog("[x1e-vpu33] SYSTEM_ERR type=%#x sid=%#x\n", pkt.type, hdr.session_id);
            }
            off += pkt.size;
        }

        if (auto *mb = mboxFindOrAllocLocked(hdr.session_id, hdr.session_id == 0u)) {
            mboxPushLocked(*mb, raw, len);
            if (gVpuIrqOn) thread_wakeup(reinterpret_cast<event_t>(&gVpuEvent)); /* it may be another session's */
        } else {
            IOLog("[x1e-vpu33] orphan HFI msg sid=%#x len=%u\n", hdr.session_id, len);
        }
    }
    return 1;
}

/* 尽量把队列里排在前面的硬件消息全部分发到各自邮箱，不阻塞。 */
static int drainHfiMsgToMailboxesLocked()
{
    for (int i = 0; i < 64; ++i) {
        int r = dispatchHfiOnceLocked();
        if (r <= 0) return r;
    }
    return 1;
}

/* 针对 targetSid 取出一条原始消息（先读该 sid 邮箱，空时拉取并路由硬件队列）。
 * 返回：>0 表示消息长度，0 表示超时无消息，<0 表示错误。 */
static int mboxPopRawUntilLocked(uint32_t targetSid, uint8_t *outRaw, uint32_t cap, uint64_t deadline)
{
    if (!outRaw || cap < X1E_HFI_MAX_PKT_BYTES) return -22;
    mboxRegisterLocked(targetSid);
    for (;;) {
        auto *mb = mboxFindOrAllocLocked(targetSid, false);
        if (mb && mb->count > 0u) {
            const uint32_t len = mb->lens[mb->head];
            memcpy(outRaw, mb->ring + static_cast<size_t>(mb->head) * X1E_HFI_MAX_PKT_BYTES, len);
            mb->head = static_cast<uint16_t>((mb->head + 1u) % EngineState::kMboxCap);
            mb->count--;
            return static_cast<int>(len);
        }
        if (gVpu.sysErrCode != 0u) return -5;

        const int dr = dispatchHfiOnceLocked();
        if (dr < 0) return dr;
        if (dr > 0) continue;

        if (!deadline || nowUs() >= deadline) return 0;
        IODelay(25);
    }
}

static int mboxPopRawLocked(uint32_t targetSid, uint8_t *outRaw, uint32_t cap, uint32_t timeoutMs)
{
    const uint64_t deadline = timeoutMs ? nowUs() + uint64_t(timeoutMs) * 1000ULL : 0;
    return mboxPopRawUntilLocked(targetSid, outRaw, cap, deadline);
}

static int pollMsgQueueLocked(X1EHfiParsedMsg &out, uint32_t targetSid, uint32_t timeoutMs)
{
    uint8_t *raw = gVpu.msgScratch;
    if (!raw) return -12;
    const uint64_t deadline = nowUs() + static_cast<uint64_t>(timeoutMs) * 1000ULL;
    for (;;) {
        const uint64_t now = nowUs();
        const uint32_t remMs = (now < deadline) ? static_cast<uint32_t>((deadline - now + 999ULL) / 1000ULL) : 0u;
        const int r = mboxPopRawLocked(targetSid, raw, X1E_HFI_MAX_PKT_BYTES, remMs);
        if (r <= 0) {
            if (gVpu.sysErrCode != 0u) {
                memset(&out, 0, sizeof(out));
                out.has_sys_err = true;
                out.sys_err_type = gVpu.sysErrCode;
                return 1;
            }
            return r;
        }
        if (x1e_hfi_parse_msg(raw, static_cast<uint32_t>(r), &out))
            return 1;
        if (nowUs() >= deadline) return 0;
    }
}

static int sendSysInitLocked()
{
    if (gVpu.sysReady) return 0;
    mboxRegisterLocked(0u);
    uint8_t pkt[512];
    uint32_t n = x1e_hfi_build_sys_init(pkt, sizeof(pkt), &gVpu.hdrId, &gVpu.pktId);
    if (sendHfiMsgLocked(pkt, n) != 0) {
        setFail(23, -5, "send SYS_INIT failed");
        return -5;
    }

    bool initDone = false;
    const uint64_t deadline = nowUs() + 1500000ULL;
    while (nowUs() < deadline) {
        X1EHfiParsedMsg pm{};
        int r = pollMsgQueueLocked(pm, 0u, 200u);
        if (r < 0) { setFail(24, r, "SYS_INIT poll err"); return r; }
        if (r == 0) continue;
        if (pm.has_sys_err) { setFail(25, static_cast<int32_t>(pm.sys_err_type), "SYS_INIT sys err"); return -5; }
        if (pm.has_sys_init) {
            if (!pm.sys_init_ok) { setFail(26, -5, "SYS_INIT fw rejected"); return -5; }
            initDone = true;
            break;
        }
    }
    if (!initDone) {
        setFail(27, -110, "SYS_INIT timeout");
        return -110;
    }

    /* Request firmware image version string */
    n = x1e_hfi_build_image_version(pkt, sizeof(pkt), &gVpu.hdrId, &gVpu.pktId);
    if (sendHfiMsgLocked(pkt, n) == 0) {
        const uint64_t vDeadline = nowUs() + 300000ULL;
        while (nowUs() < vDeadline) {
            X1EHfiParsedMsg pm{};
            if (pollMsgQueueLocked(pm, 0u, 50u) <= 0) break;
            if (pm.fw_version[0]) {
                strlcpy(gVpu.fwVersion, pm.fw_version, sizeof(gVpu.fwVersion));
                break;
            }
        }
    }

    gVpu.sysReady = true;
    gVpu.stage = 20;
    gVpu.lastErr = 0;
    strlcpy(gVpu.detail, "READY", sizeof(gVpu.detail));
    IOLog("[x1e-vpu33] SYS_INIT OK! fw='%s' core=%uMHz cb=%u\n",
          gVpu.fwVersion[0] ? gVpu.fwVersion : "(none)", gVpu.mvs0Mhz, gVpu.smmuBank);
    return 0;
}

static int enableSwOnAndSysInitLocked()
{
    if (!gVpu.ctrlInited) {
        int rc = triggerCtrlInitLocked();
        if (rc != 0) return rc;
    }
    /* Keep MVS0 GDSC in SW ON (HW_CONTROL=0, pwr=0x2) without switching to HW_CONTROL */
    gVpu.vcc.upd32(kVccMvs0Gdsc, (1u << 1), 0u);
    gVpu.vpu.wr32(X1E_VPU_H2XSOFTINTEN, 1u);
    gVpu.vpu.wr32(X1E_VPU_X2RPMH,       0u);
    gVpu.fwBooted = true;
    int rc = sendSysInitLocked();
    if (rc == 0) {
        snprintf(gVpu.detail, sizeof(gVpu.detail),
                 "READY (SW_ON) pwr=%#x gdsc=%#x mvs0=%#x",
                 gVpu.vpu.rd32(X1E_VPU_CORE_PWR_STATUS),
                 gVpu.vcc.rd32(kVccMvs0Gdsc),
                 gVpu.vcc.rd32(kVccMvs0Cbcr));
    }
    return rc;
}

/* X1EVpuPower.h, all under gVpu.lock. powerUpAgainLocked() returns 0 once the block is up again. */
static volatile uint32_t gVideoIdleMs = 3000u; /* 0 keeps the block on after the last session */
static int powerUpAgainLocked();
static void noteIdleLocked();

static bool stillSuspendedLocked()
{
    return gVpu.systemSuspended && !(gVpu.idleOff && powerUpAgainLocked() == 0);
}

static int ensureReadyLocked()
{
    if (stillSuspendedLocked()) return -16;
    if (gVpu.sysReady) return 0;
    if (!bringUpClocksWithFallback()) {
        setFail(5, -5, "clocks/GDSCs bring-up failed");
        return -5;
    }
    if (!setupAppsSmmu()) {
        setFail(8, -12, "APPS SMMU setup failed");
        return -12;
    }
    /* Map HFI UC region before PAS_AUTH_AND_RESET(9) to match Linux qcom_iris_core_init */
    int rc = allocAndInitUcRegionLocked();
    if (rc != 0) return rc;
    rc = loadAndAuthFirmwareLocked();
    if (rc != 0) return rc;
    return enableSwOnAndSysInitLocked();
}

/* =========================================================================
 * 4. Hardware HEVC/AVC Encoder Session Lifecycle & Frame Encode
 * ========================================================================= */
static int sendPropU32(uint32_t sid, uint32_t prop, uint32_t port, uint32_t pinfo, uint32_t val)
{
    uint8_t pkt[256];
    uint32_t n = x1e_hfi_build_session_prop_u32(pkt, sizeof(pkt), sid, prop, port, pinfo,
                                                val, &gVpu.hdrId, &gVpu.pktId);
    return sendHfiMsgLocked(pkt, n);
}

static int sendPropU32x2(uint32_t sid, uint32_t prop, uint32_t port, uint32_t pinfo,
                         uint32_t v0, uint32_t v1)
{
    uint8_t pkt[256];
    uint32_t n = x1e_hfi_build_session_prop_u32x2(pkt, sizeof(pkt), sid, prop, port, pinfo,
                                                  v0, v1, &gVpu.hdrId, &gVpu.pktId);
    return sendHfiMsgLocked(pkt, n);
}

static int queueInternalBufLocked(uint32_t sid, uint32_t bufType, uint32_t port,
                                  const DmaBuf &d, uint32_t index)
{
    if (bufType == X1E_HFI_BUF_COMV) {
        const int result = sendPropU32(sid, X1E_HFI_PROP_COMV_BUFFER_COUNT, X1E_HFI_PORT_BITSTREAM,
                                       X1E_HFI_PAYLOAD_U32, 4u);
        if (result) return result;
    }
    X1EHfiBuffer hb{};
    hb.type         = bufType;
    hb.index        = index;
    hb.base_address = static_cast<uint64_t>(d.iova);
    hb.buffer_size  = d.bytes;
    uint8_t pkt[256];
    uint32_t n = x1e_hfi_build_queue_buf(pkt, sizeof(pkt), sid, port, &hb, false,
                                         &gVpu.hdrId, &gVpu.pktId);
    return sendHfiMsgLocked(pkt, n);
}

static void retireSessionLocked(EncSession &session)
{
    session.active = false;
    session.quarantined = true;
    vpuSyncBwFloor(session.bwVoted, false);
    uint8_t packet[256];
    uint32_t bytes = x1e_hfi_build_session_cmd_none(packet, sizeof(packet), session.sessionId,
        X1E_HFI_CMD_CLOSE, X1E_HFI_PORT_NONE, &gVpu.hdrId, &gVpu.pktId);
    if (!sendHfiMsgLocked(packet, bytes)) {
        const uint64_t deadline = nowUs() + 300000ULL;
        while (nowUs() < deadline) {
            X1EHfiParsedMsg reply{};
            const int result = pollMsgQueueLocked(reply, session.sessionId, 20u);
            if (result < 0 || reply.has_sys_err) break;
            if (!result || reply.session_id != session.sessionId) continue;
            if (reply.has_close_done && !reply.has_session_err) {
                session.quarantined = false;
                session.inFlight = false;
                mboxUnregisterLocked(session.sessionId);
                session.freeBuffers();
                return;
            }
        }
    }
    mboxUnregisterLocked(session.sessionId);
    IOLog("[x1e-vpu33] no CLOSE confirmation sid=%#x, keeping DMA pinned\n", session.sessionId);
}

static void dumpHfiDiagLocked(const char *tag)
{
    const volatile X1EHfiQueueTable *tbl = reinterpret_cast<const volatile X1EHfiQueueTable *>(gVpu.qctx.base_va);
    const uint32_t cbOff = (gVpu.smmuPages + gVpu.smmuBank) * gVpu.smmuPgSz;
    const uint32_t fsr   = gVpu.smmu.rd32(cbOff + 0x58u);
    const uint64_t far   = static_cast<uint64_t>(gVpu.smmu.rd32(cbOff + 0x60u)) |
                           (static_cast<uint64_t>(gVpu.smmu.rd32(cbOff + 0x64u)) << 32);
    if (gVpu.qctx.sfr_va) {
        cacheInvRange(reinterpret_cast<void *>(const_cast<uint32_t *>(gVpu.qctx.sfr_va)), X1E_HFI_SFR_BYTES);
    }
    const volatile uint8_t *sfrBytes = reinterpret_cast<const volatile uint8_t *>(gVpu.qctx.sfr_va ? gVpu.qctx.sfr_va + 1 : nullptr);
    char sfrTxt[128];
    uint32_t si = 0u;
    if (sfrBytes) {
        for (uint32_t k = 0u; k < 256u && si + 1u < sizeof(sfrTxt); ++k) {
            const uint8_t ch = sfrBytes[k];
            if (ch == 0u) break;
            if (ch >= 32u && ch < 127u) sfrTxt[si++] = static_cast<char>(ch);
        }
    }
    sfrTxt[si] = '\0';
    IOLog("[x1e-vpu33] DIAG(%s) cmd=%u/%u msg=%u/%u dbg=%u/%u ctrl=%#x pwr=%#x ist=%#x gdsc=%#x gdscCfg=%#x mvs0Clk=%#x mvs0cClk=%#x axi0=%#x idle=%#x/%#x/%#x/%#x tzCpu=%#x aonLpi=%#x cpuLpi=%#x fsr=%#x far=%#llx sfr='%s'\n",
          tag,
          tbl ? tbl->q_hdr[0].read_idx : 0u, tbl ? tbl->q_hdr[0].write_idx : 0u,
          tbl ? tbl->q_hdr[1].read_idx : 0u, tbl ? tbl->q_hdr[1].write_idx : 0u,
          tbl ? tbl->q_hdr[2].read_idx : 0u, tbl ? tbl->q_hdr[2].write_idx : 0u,
          gVpu.vpu.rd32(X1E_VPU_CTRL_STATUS), gVpu.vpu.rd32(X1E_VPU_CORE_PWR_STATUS),
          gVpu.vpu.rd32(X1E_VPU_INTR_STATUS), gVpu.vcc.rd32(kVccMvs0Gdsc),
          gVpu.vcc.rd32(kVccMvs0Gdsc + 4u), gVpu.vcc.rd32(kVccMvs0Cbcr),
          gVpu.vcc.rd32(kVccMvs0cCbcr), gVpu.gcc.rd32(kGccVideoAxi0Cbcr),
          gVpu.vpu.rd32(X1E_VPU_VCODEC_SS_IDLE0 + 0u), gVpu.vpu.rd32(X1E_VPU_VCODEC_SS_IDLE0 + 4u),
          gVpu.vpu.rd32(X1E_VPU_VCODEC_SS_IDLE0 + 8u), gVpu.vpu.rd32(X1E_VPU_VCODEC_SS_IDLE0 + 12u),
          gVpu.vpu.rd32(X1E_VPU_TZ_CPU_STATUS), gVpu.vpu.rd32(X1E_VPU_AON_NOC_LPI_ST),
          gVpu.vpu.rd32(X1E_VPU_CPU_NOC_LPI_ST),
          fsr, (unsigned long long)far, sfrTxt[0] ? sfrTxt : "-");
}

static int resetVpuHardwareLocked(bool force);

/* Reset the engine after an error before the next session. Once three resets in a row have failed, try again every 30 s
 * only: until then players decode in software. It used to stay that way until the next boot. */
static int clearErrorLocked()
{
    if (gVpu.sysErrCode == 0u) return 0;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint64_t now = ns / 1000000000ULL;
    if (gVpu.consecResetFail >= 3u && now - gVpu.resetTriedSec < 30u) return -5;
    gVpu.resetTriedSec = now;
    return resetVpuHardwareLocked(false) == 0 ? 0 : -5;
}

static int openSessionLocked(uint32_t width, uint32_t height, uint32_t fps,
                             uint32_t bitrate, uint32_t qpInit, uint32_t qpMin,
                             uint32_t qpMax, uint32_t gopFrames, bool isHevc,
                             uint32_t &outSlot)
{
    if (width < 128u || width > 4096u || height < 128u || height > 2176u ||
        ((width | height) & 1u)) return -22;
    int rc = ensureReadyLocked();
    if (rc != 0) return rc;
    if (clearErrorLocked() != 0) return -5;

    uint32_t slot = kMaxSessions;
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        if (!gVpu.sess[i].active && !gVpu.sess[i].quarantined) { slot = i; break; }
    }
    if (slot >= kMaxSessions) return -28;

    EncSession &s = gVpu.sess[slot];
    s.freeBuffers();
    s.width     = width;
    s.height    = height;
    s.fps       = (fps >= 1u && fps <= 120u) ? fps : 60u;
    s.bitrate   = (bitrate >= 256000u) ? bitrate : 8000000u;
    s.qpInit    = (qpInit >= 10u && qpInit <= 51u) ? qpInit : 28u;
    s.qpMin     = (qpMin >= 1u && qpMin <= 51u) ? qpMin : 16u;
    s.qpMax     = (qpMax >= s.qpMin && qpMax <= 51u) ? qpMax : 46u;
    s.gopFrames = (gopFrames >= 1u) ? gopFrames : 120u;
    s.isHevc    = isHevc;
    s.framesOut = 0u;
    s.sessionId = gVpu.nextSid++;
    if (gVpu.nextSid == 0u) gVpu.nextSid = 0x100u;

    x1e_hfi_calc_enc_buf_sizes(width, height, isHevc, X1E_VPU33_NUM_VPP_PIPE, &s.sz);
    if (static_cast<uint64_t>(s.sz.arp_bytes) + s.sz.vpss_bytes + s.sz.bin_bytes + s.sz.comv_bytes +
        s.sz.non_comv_bytes + s.sz.line_bytes +
        static_cast<uint64_t>(EncSession::kNumBitstreams) * s.sz.bitstream_bytes > kNonPixSlotSpan ||
        static_cast<uint64_t>(s.sz.dpb_bytes) + s.sz.raw_bytes > kPixSlotSpan) return -28;

    /* Allocate & map Non-Pixel buffers within this slot's 112 MiB Non-Pixel window */
    uint32_t npCur = kNonPixSlotBase + slot * kNonPixSlotSpan;
    auto mapNp = [&](DmaBuf &b, uint32_t sz) -> bool {
        if (!allocAndMapDma(b, npCur, sz)) return false;
        npCur += (sz + 4095u) & ~4095u;
        return true;
    };
    if (!mapNp(s.arp,       s.sz.arp_bytes) ||
        (s.sz.vpss_bytes > 0u && !mapNp(s.vpss, s.sz.vpss_bytes)) ||
        !mapNp(s.bin,       s.sz.bin_bytes) ||
        !mapNp(s.comv,      s.sz.comv_bytes) ||
        !mapNp(s.nonComv,   s.sz.non_comv_bytes) ||
        !mapNp(s.line,      s.sz.line_bytes)) {
        s.freeBuffers();
        return -12;
    }
    for (uint32_t i = 0; i < EncSession::kNumBitstreams; ++i) {
        if (!mapNp(s.bitstream[i], s.sz.bitstream_bytes)) {
            s.freeBuffers();
            return -12;
        }
    }

    uint32_t pxCur = kPixSlotBase + slot * kPixSlotSpan;
    auto mapPx = [&](DmaBuf &b, uint32_t sz) -> bool {
        if (!allocAndMapDma(b, pxCur, sz)) return false;
        pxCur += (sz + 4095u) & ~4095u;
        return true;
    };
    if (!mapPx(s.dpb[0], s.sz.dpb_bytes) ||
        !mapPx(s.raw,    s.sz.raw_bytes)) {
        s.freeBuffers();
        return -12;
    }

    /* 1. HFI_CMD_OPEN */
    mboxRegisterLocked(s.sessionId);
    uint8_t pkt[512];
    uint32_t n = x1e_hfi_build_session_open(pkt, sizeof(pkt), s.sessionId,
                                            isHevc ? X1E_HFI_CODEC_ENC_HEVC : X1E_HFI_CODEC_ENC_AVC,
                                            &gVpu.hdrId, &gVpu.pktId);
    if (sendHfiMsgLocked(pkt, n) != 0) { mboxUnregisterLocked(s.sessionId); s.freeBuffers(); return -5; }

    bool opened = false;
    const uint64_t openDl = nowUs() + 500000ULL;
    while (nowUs() < openDl) {
        X1EHfiParsedMsg pm{};
        int r = pollMsgQueueLocked(pm, s.sessionId, 100u);
        if (r < 0 || pm.has_sys_err) break;
        if (r == 0) continue;
        if (pm.session_id == s.sessionId && pm.has_session_err) break;
        if (pm.session_id == s.sessionId && pm.has_open_done) {
            opened = pm.open_ok;
            break;
        }
    }
    if (!opened) {
        IOLog("[x1e-vpu33] HFI_CMD_OPEN failed sid=%#x\n", s.sessionId);
        mboxUnregisterLocked(s.sessionId);
        s.freeBuffers();
        return -5;
    }

    /* 2. Set CODEC & helper lambdas matching VPU33 iris_venc streamon order */
    const uint32_t lcu = isHevc ? 32u : 16u;
    const uint32_t codedW = (width + lcu - 1u) & ~(lcu - 1u);
    const uint32_t codedH = (height + lcu - 1u) & ~(lcu - 1u);
    const uint32_t rawRes = (width << 16) | height;
    const uint32_t bsRes  = (codedW << 16) | codedH;
    const uint32_t strideY = s.sz.stride_y;
    const uint32_t scanY   = s.sz.scanline_y;

    auto property = [&](uint32_t key, uint32_t port, uint32_t type, uint32_t value) {
        if (!rc) rc = sendPropU32(s.sessionId, key, port, type, value);
    };
    auto pair = [&](uint32_t key, uint32_t port, uint32_t type, uint32_t first, uint32_t second) {
        if (!rc) rc = sendPropU32x2(s.sessionId, key, port, type, first, second);
    };
    auto queue = [&](uint32_t type, uint32_t port, const DmaBuf &buffer, uint32_t index) {
        if (!rc) rc = queueInternalBufLocked(s.sessionId, type, port, buffer, index);
    };
    auto sendCapabilities = [&]() {
        const bool isUhd = (width > 1920u || height > 1088u);
        property(X1E_HFI_PROP_PROFILE, X1E_HFI_PORT_BITSTREAM,
                 X1E_HFI_PAYLOAD_U32_ENUM, isHevc ? 0u : 4u); /* HEVC Main=0, H264 High=4 */
        property(X1E_HFI_PROP_LEVEL, X1E_HFI_PORT_BITSTREAM,
                 X1E_HFI_PAYLOAD_U32_ENUM, isHevc ? (isUhd ? 10u : 8u) : (isUhd ? 15u : 14u)); /* HEVC L6.0=10 / L5.1=8; H264 L5.1=15 / L5.0=14 */
        property(X1E_HFI_PROP_BUFFER_HOST_MAX_COUNT, X1E_HFI_PORT_RAW,
                 X1E_HFI_PAYLOAD_U32, 64u);
        property(X1E_HFI_PROP_BUFFER_HOST_MAX_COUNT, X1E_HFI_PORT_BITSTREAM,
                 X1E_HFI_PAYLOAD_U32, 64u);
        property(X1E_HFI_PROP_STAGE, X1E_HFI_PORT_NONE,
                 X1E_HFI_PAYLOAD_U32, 1u); /* STAGE_1 (CBR_CFR, zero lookahead) */
        property(X1E_HFI_PROP_SEQ_HEADER_MODE, X1E_HFI_PORT_BITSTREAM,
                 X1E_HFI_PAYLOAD_U32_ENUM, X1E_HFI_SEQ_HDR_JOINED_1ST);
        property(X1E_HFI_PROP_TOTAL_BITRATE, X1E_HFI_PORT_RAW,
                 X1E_HFI_PAYLOAD_U32, s.bitrate);
        property(X1E_HFI_PROP_RATE_CONTROL, X1E_HFI_PORT_BITSTREAM,
                 X1E_HFI_PAYLOAD_U32_ENUM, X1E_HFI_RC_CBR_CFR);
        property(X1E_HFI_PROP_TOTAL_PEAK_BITRATE, X1E_HFI_PORT_RAW,
                 X1E_HFI_PAYLOAD_U32, s.bitrate + (s.bitrate / 2u));
        property(X1E_HFI_PROP_MAX_GOP_FRAMES, X1E_HFI_PORT_RAW,
                 X1E_HFI_PAYLOAD_U32, s.gopFrames);
        if (!isHevc) {
            property(X1E_HFI_PROP_CABAC_SESSION, X1E_HFI_PORT_BITSTREAM,
                     X1E_HFI_PAYLOAD_U32, 1u);
        }
        property(X1E_HFI_PROP_DEBLOCKING_MODE, X1E_HFI_PORT_BITSTREAM,
                 X1E_HFI_PAYLOAD_32_PACKED, 0x00060600u);
        property(X1E_HFI_PROP_FLIP, X1E_HFI_PORT_RAW,
                 X1E_HFI_PAYLOAD_U32_ENUM, 0u);
        property(X1E_HFI_PROP_IR_RANDOM_PERIOD, X1E_HFI_PORT_BITSTREAM,
                 X1E_HFI_PAYLOAD_U32, 0u);
        property(X1E_HFI_PROP_MAX_B_FRAMES, X1E_HFI_PORT_BITSTREAM,
                 X1E_HFI_PAYLOAD_U32, 0u);
        property(X1E_HFI_PROP_REQUEST_SYNC_FRAME, X1E_HFI_PORT_RAW,
                 X1E_HFI_PAYLOAD_U32_ENUM, X1E_HFI_SYNC_REQ_WITHOUT_SEQ_HDR);
        property(X1E_HFI_PROP_TIME_DELTA_BASED_RC, X1E_HFI_PORT_BITSTREAM,
                 X1E_HFI_PAYLOAD_U32, 0u);
    };
    auto waitStartPort = [&](uint32_t port, const char *label) -> bool {
        bool started = false, sessErr = false;
        uint32_t errCode = 0;
        const uint64_t dl = nowUs() + 500000ULL;
        while (nowUs() < dl && !started) {
            X1EHfiParsedMsg pm{};
            int r = pollMsgQueueLocked(pm, s.sessionId, 100u);
            if (r < 0 || pm.has_sys_err) break;
            if (r == 0) continue;
            if (pm.session_id != s.sessionId) continue;
            if (pm.has_session_err) { sessErr = true; errCode = pm.session_err_type; break; }
            if (pm.started_ports & port) started = true;
        }
        if (sessErr || !started) {
            IOLog("[x1e-vpu33] START(%s) failed sid=%#x started=%u err=%#x\n",
                  label, s.sessionId, started ? 1u : 0u, errCode);
            return false;
        }
        return true;
    };

    property(X1E_HFI_PROP_CODEC, X1E_HFI_PORT_NONE,
             X1E_HFI_PAYLOAD_U32_ENUM, isHevc ? X1E_HFI_CODEC_ENC_HEVC : X1E_HFI_CODEC_ENC_AVC);

    /* Phase 1: RAW port config -> capabilities -> ARP (+ optional VPSS) -> START(RAW) */
    property(X1E_HFI_PROP_COLOR_FORMAT, X1E_HFI_PORT_RAW,
             X1E_HFI_PAYLOAD_U32_ENUM, X1E_HFI_COLOR_FMT_NV12);
    property(X1E_HFI_PROP_RAW_RESOLUTION, X1E_HFI_PORT_RAW,
             X1E_HFI_PAYLOAD_32_PACKED, rawRes);
    pair(X1E_HFI_PROP_CROP_OFFSETS, X1E_HFI_PORT_RAW,
         X1E_HFI_PAYLOAD_64_PACKED, 0u, 0u);
    pair(X1E_HFI_PROP_LINEAR_STRIDE_SCANLINE, X1E_HFI_PORT_RAW,
         X1E_HFI_PAYLOAD_64_PACKED,
         (strideY << 16) | scanY, (strideY << 16) | (scanY / 2u));
    property(X1E_HFI_PROP_SIGNAL_COLOR_INFO, X1E_HFI_PORT_RAW,
             X1E_HFI_PAYLOAD_32_PACKED, 0x34000003u); /* limited-range unspecified */
    sendCapabilities();

    queue(X1E_HFI_BUF_ARP, X1E_HFI_PORT_NONE, s.arp, 0u);
    if (s.sz.vpss_bytes > 0u) {
        queue(X1E_HFI_BUF_VPSS, X1E_HFI_PORT_RAW, s.vpss, 0u);
    }
    n = x1e_hfi_build_session_cmd_none(pkt, sizeof(pkt), s.sessionId, X1E_HFI_CMD_START,
                                       X1E_HFI_PORT_RAW, &gVpu.hdrId, &gVpu.pktId);
    if (!rc) rc = sendHfiMsgLocked(pkt, n);
    if (rc || !waitStartPort(X1E_HFI_PORT_RAW, "RAW")) {
        retireSessionLocked(s);
        return rc ? rc : -5;
    }

    /* Phase 2: BITSTREAM port config -> capabilities -> internal buffers -> START(BITSTREAM) */
    property(X1E_HFI_PROP_BITSTREAM_RESOLUTION, X1E_HFI_PORT_BITSTREAM,
             X1E_HFI_PAYLOAD_32_PACKED, bsRes);
    pair(X1E_HFI_PROP_CROP_OFFSETS, X1E_HFI_PORT_BITSTREAM,
         X1E_HFI_PAYLOAD_64_PACKED, 0u,
         ((codedW - width) << 16) | (codedH - height));
    property(X1E_HFI_PROP_FRAME_RATE, X1E_HFI_PORT_BITSTREAM,
             X1E_HFI_PAYLOAD_Q16, s.fps << 16);
    sendCapabilities();

    queue(X1E_HFI_BUF_BIN,      X1E_HFI_PORT_BITSTREAM, s.bin,     0u);
    queue(X1E_HFI_BUF_COMV,     X1E_HFI_PORT_BITSTREAM, s.comv,    0u);
    queue(X1E_HFI_BUF_NON_COMV, X1E_HFI_PORT_BITSTREAM, s.nonComv, 0u);
    queue(X1E_HFI_BUF_LINE,     X1E_HFI_PORT_BITSTREAM, s.line,    0u);
    queue(X1E_HFI_BUF_DPB,      X1E_HFI_PORT_BITSTREAM, s.dpb[0],  0u);

    n = x1e_hfi_build_session_cmd_none(pkt, sizeof(pkt), s.sessionId, X1E_HFI_CMD_START,
                                       X1E_HFI_PORT_BITSTREAM, &gVpu.hdrId, &gVpu.pktId);
    if (!rc) rc = sendHfiMsgLocked(pkt, n);
    if (rc || !waitStartPort(X1E_HFI_PORT_BITSTREAM, "BS")) {
        retireSessionLocked(s);
        return rc ? rc : -5;
    }

    /* Pre-queue 4 BITSTREAM output buffers after START(BITSTREAM) to satisfy FW output credits */
    for (uint32_t i = 0; i < EncSession::kNumBitstreams; ++i) {
        X1EHfiBuffer bsBuf{};
        bsBuf.type         = X1E_HFI_BUF_BITSTREAM;
        bsBuf.index        = i;
        bsBuf.base_address = static_cast<uint64_t>(s.bitstream[i].iova);
        bsBuf.buffer_size  = s.bitstream[i].bytes;
        n = x1e_hfi_build_queue_buf(pkt, sizeof(pkt), s.sessionId, X1E_HFI_PORT_BITSTREAM,
                                    &bsBuf, false, &gVpu.hdrId, &gVpu.pktId);
        if (sendHfiMsgLocked(pkt, n) != 0) {
            retireSessionLocked(s);
            return -5;
        }
    }

    s.active = true;
    vpuSyncBwFloor(s.bwVoted, true);
    outSlot = slot;
    IOLog("[x1e-vpu33] Session opened slot=%u sid=%#x %ux%u %s %ufps br=%u qp=%u[%u..%u]\n",
          slot, s.sessionId, width, height, isHevc ? "HEVC" : "AVC",
          s.fps, s.bitrate, s.qpInit, s.qpMin, s.qpMax);
    return 0;
}

static void closeSessionLocked(uint32_t slot)
{
    if (slot >= kMaxSessions || !gVpu.sess[slot].active) return;
    EncSession &s = gVpu.sess[slot];
    auto waitStopPort = [&](uint32_t port, const char *label) {
        uint8_t pkt[256];
        uint32_t n = x1e_hfi_build_session_cmd_none(pkt, sizeof(pkt), s.sessionId, X1E_HFI_CMD_STOP,
                                                    port, &gVpu.hdrId, &gVpu.pktId);
        if (sendHfiMsgLocked(pkt, n) != 0) return;
        const uint64_t dl = nowUs() + 300000ULL;
        while (nowUs() < dl) {
            X1EHfiParsedMsg pm{};
            int r = pollMsgQueueLocked(pm, s.sessionId, 20u);
            if (r < 0 || pm.has_sys_err) break;
            if (r == 0 || pm.session_id != s.sessionId) continue;
            if (pm.has_stop_done && pm.stop_port == port) return;
        }
        IOLog("[x1e-vpu33] no STOP(%s) ACK sid=%#x\n", label, s.sessionId);
    };
    waitStopPort(X1E_HFI_PORT_BITSTREAM, "BS");
    waitStopPort(X1E_HFI_PORT_RAW, "RAW");
    retireSessionLocked(s);
    if (s.quarantined) return;
    IOLog("[x1e-vpu33] Session closed slot=%u sid=%#x frames=%u\n", slot, s.sessionId, s.framesOut);
}

/* Encode one NV12 frame already copied (or copied here) into slot's RAW buffer.
 * If ySrc != nullptr, copies Y + UV into slot.raw with 128B stride / 32-line alignment.
 */
static int encodeFrameLocked(uint32_t slot, const uint8_t *ySrc, uint32_t yStride,
                             const uint8_t *uvSrc, uint32_t uvStride,
                             uint64_t ptsNs, bool forceIdr,
                             uint8_t *outBuf, uint32_t outCap,
                             uint32_t &outBytes, uint32_t &outPicType, uint32_t &outUs)
{
    outBytes = 0;
    outPicType = 0;
    outUs = 0;
    if (slot >= kMaxSessions || !gVpu.sess[slot].active || !gVpu.sysReady)
        return -22;

    EncSession &s = gVpu.sess[slot];
    const uint64_t t0 = nowUs();
    if (s.inFlight) return -16;
    if (!!ySrc != !!uvSrc || (ySrc && (yStride < s.width || uvStride < s.width))) return -22;

    if (ySrc && uvSrc) {
        const uint32_t dstStride = s.sz.stride_y;
        const uint32_t dstScan   = s.sz.scanline_y;
        uint8_t *dstY  = s.raw.va;
        uint8_t *dstUv = s.raw.va + static_cast<size_t>(dstStride) * dstScan;
        if (yStride == dstStride) {
            memcpy(dstY, ySrc, static_cast<size_t>(dstStride) * s.height);
        } else {
            for (uint32_t row = 0; row < s.height; ++row)
                memcpy(dstY + static_cast<size_t>(row) * dstStride,
                       ySrc + static_cast<size_t>(row) * yStride, s.width);
        }
        const uint32_t uvH = s.height / 2u;
        if (uvStride == dstStride) {
            memcpy(dstUv, uvSrc, static_cast<size_t>(dstStride) * uvH);
        } else {
            for (uint32_t row = 0; row < uvH; ++row)
                memcpy(dstUv + static_cast<size_t>(row) * dstStride,
                       uvSrc + static_cast<size_t>(row) * uvStride, s.width);
        }
    }

    if (forceIdr && s.framesOut > 0u) {
        const int result = sendPropU32(s.sessionId, X1E_HFI_PROP_REQUEST_SYNC_FRAME,
                          X1E_HFI_PORT_RAW, X1E_HFI_PAYLOAD_U32_ENUM,
                          X1E_HFI_SYNC_REQ_WITHOUT_SEQ_HDR);
        if (result) return result;
    }

    /* Queue RAW input buffer (4 BITSTREAM buffers remain pre-queued) */
    uint8_t pkt[256];
    uint32_t n = 0;

    s.inFlight = true;
    cacheCleanRange(s.raw.va, s.raw.bytes);
    X1EHfiBuffer rawBuf{};
    rawBuf.type         = X1E_HFI_BUF_RAW;
    rawBuf.index        = 0u;
    rawBuf.base_address = static_cast<uint64_t>(s.raw.iova);
    rawBuf.buffer_size  = s.raw.bytes;
    rawBuf.data_size    = s.sz.raw_bytes;
    rawBuf.timestamp    = ptsNs;
    n = x1e_hfi_build_queue_buf(pkt, sizeof(pkt), s.sessionId, X1E_HFI_PORT_RAW,
                                &rawBuf, false, &gVpu.hdrId, &gVpu.pktId);
    if (sendHfiMsgLocked(pkt, n) != 0) return -5;

    /* Wait for both RAW done and BITSTREAM done (max 1000 ms safety timeout) */
    bool rawDone = false, bsDone = false;
    uint32_t bsIdx = 0, dataOff = 0, dataSz = 0, picType = 0;
    const uint64_t dl = nowUs() + 1000000ULL;
    while (nowUs() < dl && !(rawDone && bsDone)) {
        X1EHfiParsedMsg pm{};
        int r = pollMsgQueueLocked(pm, s.sessionId, 50u);
        if (r < 0) return r;
        if (r == 0) continue;
        if (pm.has_sys_err) {
            IOLog("[x1e-vpu33] SYS ERR %#x during encode\n", pm.sys_err_type);
            return -5;
        }
        if (pm.session_id != s.sessionId) continue;
        if (pm.has_session_err) {
            IOLog("[x1e-vpu33] SESSION ERR %#x sid=%#x during encode\n", pm.session_err_type, s.sessionId);
            return -5;
        }
        if (pm.picture_type) picType = pm.picture_type;
        if (pm.has_raw_done && pm.raw.index == 0u && pm.raw.base_address == s.raw.iova)
            rawDone = true;
        if (pm.has_buf_done && pm.buf.index < EncSession::kNumBitstreams &&
            pm.buf.base_address == s.bitstream[pm.buf.index].iova) {
            bsDone  = true;
            bsIdx   = pm.buf.index;
            dataOff = pm.buf.data_offset;
            dataSz  = pm.buf.data_size;
        }
    }

    const uint64_t elapsedUs = nowUs() - t0;
    outUs = static_cast<uint32_t>(elapsedUs);
    if (!rawDone || !bsDone || !dataSz ||
        dataOff > s.bitstream[bsIdx].bytes || dataSz > s.bitstream[bsIdx].bytes - dataOff) {
        IOLog("[x1e-vpu33] Encode timeout/invalid sid=%#x rawDone=%u bsDone=%u idx=%u sz=%u off=%u us=%u\n",
              s.sessionId, rawDone ? 1u : 0u, bsDone ? 1u : 0u, bsIdx, dataSz, dataOff, outUs);
        dumpHfiDiagLocked("encode-timeout");
        return -110;
    }

    s.inFlight = false;
    cacheInvRange(s.bitstream[bsIdx].va + dataOff, dataSz);
    if (outBuf && outCap >= dataSz) {
        memcpy(outBuf, s.bitstream[bsIdx].va + dataOff, dataSz);
    } else if (outBuf) {
        return -28; /* output buffer too small */
    }

    outBytes   = dataSz;
    outPicType = picType;
    s.framesOut++;
    __atomic_add_fetch(&gVpu.encFrames, 1ULL, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gVpu.encTotalUs, elapsedUs, __ATOMIC_RELAXED);
    gVpu.lastEncUs  = outUs;
    gVpu.lastEncSz  = dataSz;
    gVpu.lastPicTyp = picType;
    if (s.framesOut == 1u) {
        const uint32_t cpy = dataSz < sizeof(gVpu.sampleHdr) ? dataSz : static_cast<uint32_t>(sizeof(gVpu.sampleHdr));
        memcpy(gVpu.sampleHdr, s.bitstream[bsIdx].va + dataOff, cpy);
    }

    /* Immediately replenish completed BITSTREAM buffer credit back to PORT_BITSTREAM */
    X1EHfiBuffer bsBuf{};
    bsBuf.type         = X1E_HFI_BUF_BITSTREAM;
    bsBuf.index        = bsIdx;
    bsBuf.base_address = static_cast<uint64_t>(s.bitstream[bsIdx].iova);
    bsBuf.buffer_size  = s.bitstream[bsIdx].bytes;
    n = x1e_hfi_build_queue_buf(pkt, sizeof(pkt), s.sessionId, X1E_HFI_PORT_BITSTREAM,
                                &bsBuf, false, &gVpu.hdrId, &gVpu.pktId);
    if (sendHfiMsgLocked(pkt, n) != 0) return -5;
    return 0;
}

/* =========================================================================
 * 5. Read-only Probe (ctrl=1), Boot (ctrl=2), and 3840x544 Self-Test (ctrl=3)
 * ========================================================================= */
__attribute__((noinline)) static int runReadOnlyProbeLocked()
{
    // This is a preflight probe. Once SYS_INIT has completed, ensureReadyLocked()
    // returns immediately and cannot restore a stage overwritten by this probe.
    if (gVpu.sysReady) return 0;
    void *file = nullptr;
    uint64_t fsz = 0;
    int frc = x1e_adsp_fw_open(kDefaultFwPath, &file, &fsz);
    HeapMdtImage headers;
    if (!headers.image) {
        if (file) x1e_adsp_fw_close(file);
        return -12;
    }
    QcomMdtImage &mdt = *headers.image;
    int mrc = (frc == 0 && file) ? qcom_mdt_parse(&mdt, fsz, fwReadAdapter, file) : -2;
    if (file) x1e_adsp_fw_close(file);

    ScmResult sup = scmCall4(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_IS_SUPPORTED,
                             qcom_scm_args(1, QCOM_SCM_VAL, 0, 0),
                             X1E_VPU33_PAS_ID, 0, 0, 0);

    MmioWin gccW{};
    uint32_t ahb = 0, axi0 = 0;
    if (gccW.open(X1E_VPU33_GCC_BASE, X1E_VPU33_GCC_SIZE)) {
        ahb  = gccW.rd32(kGccVideoAhbCbcr);
        axi0 = gccW.rd32(kGccVideoAxi0Cbcr);
        gccW.close();
    }

    /* Read-only cmd-db + APPS SMMU SMR pre-flight check (zero writes) */
    uint32_t mxcAddr = 0, mmcxAddr = 0, mm1Addr = 0;
    MmioWin dbW{};
    if (dbW.open(kCmdDbPhys, kCmdDbSize, kIOMapDefaultCache)) {
        uint8_t *dbCopy = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
        if (dbCopy) {
            for (uint32_t i = 0; i < kCmdDbSize; i += 4u) {
                const uint32_t w = dbW.rd32(i);
                memcpy(dbCopy + i, &w, 4u);
            }
            QcomRpmhResource r{};
            if (qcom_cmd_db_find(dbCopy, kCmdDbSize, "mxc.lvl", &r) == 0)  mxcAddr  = r.address;
            if (qcom_cmd_db_find(dbCopy, kCmdDbSize, "mmcx.lvl", &r) == 0) mmcxAddr = r.address;
            if (qcom_cmd_db_find(dbCopy, kCmdDbSize, "MM1", &r) == 0)      mm1Addr  = r.address;
            IOFree(dbCopy, kCmdDbSize);
        }
        dbW.close();
    }
    int32_t smrHit0 = -1, smrHit1 = -1;
    MmioWin smW{};
    if (smW.open(kAppsSmmuPhys, kAppsSmmuSize)) {
        const uint32_t groups = smW.rd32(0x20u) & 0xFFu;
        for (uint32_t i = 0; i < groups; ++i) {
            const uint32_t smr = smW.rd32(0x800u + 4u * i);
            if (!(smr & 0x80000000u)) continue;
            const uint32_t id = smr & 0x7FFFu, m = (smr >> 16) & 0x7FFFu;
            if (((id ^ X1E_VPU33_SMMU_SID_CORE) & ~m) == 0u) smrHit0 = static_cast<int32_t>(i);
            if (((id ^ X1E_VPU33_SMMU_SID_AUX)  & ~m) == 0u) smrHit1 = static_cast<int32_t>(i);
        }
        smW.close();
    }

    gVpu.stage = 1;
    gVpu.lastErr = 0;
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "probe fw=%lluB mdt=%d(segs=%u,rel=%u) pas9=%lld/%#llx gccAhb=%#x axi0=%#x db=%#x/%#x/%#x smr=%d/%d",
             (unsigned long long)fsz, mrc, mdt.count, mdt.relocatable ? 1u : 0u,
             (long long)sup.x0, (unsigned long long)sup.x1, ahb, axi0,
             mxcAddr, mmcxAddr, mm1Addr, smrHit0, smrHit1);
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return 0;
}

static int runSelfTest3840x544Locked()
{
    uint32_t slot = 0;
    int rc = openSessionLocked(3840u, 544u, 60u, 8000000u, 28u, 18u, 44u, 60u, true, slot);
    if (rc != 0) {
        setFail(30, rc, "selftest openSession failed");
        return rc;
    }

    EncSession &s = gVpu.sess[slot];
    const uint32_t stride = s.sz.stride_y;
    const uint32_t scan   = s.sz.scanline_y;
    uint64_t sumUs = 0, minUs = ~0ULL, maxUs = 0;
    uint32_t okCnt = 0, idrSz = 0, pSzSum = 0, pCnt = 0;

    for (uint32_t f = 0; f < 20u; ++f) {
        /* Synthesize a fast moving pattern directly in s.raw.va */
        uint8_t *yDst  = s.raw.va;
        uint8_t *uvDst = s.raw.va + static_cast<size_t>(stride) * scan;
        const uint32_t band = (f * 24u) % 512u;
        memset(yDst, static_cast<int>(40u + (f * 3u) % 120u), static_cast<size_t>(stride) * 544u);
        memset(yDst + static_cast<size_t>(band) * stride, 220, static_cast<size_t>(stride) * 32u);
        memset(uvDst, static_cast<int>(100u + (f * 5u) % 80u), static_cast<size_t>(stride) * 272u);

        uint32_t outSz = 0, picTyp = 0, encUs = 0;
        rc = encodeFrameLocked(slot, nullptr, 0, nullptr, 0,
                               static_cast<uint64_t>(f) * 16666667ULL,
                               (f == 0u), nullptr, 0, outSz, picTyp, encUs);
        if (rc != 0) {
            IOLog("[x1e-vpu33] selftest frame %u failed rc=%d\n", f, rc);
            break;
        }
        okCnt++;
        sumUs += encUs;
        if (encUs < minUs) minUs = encUs;
        if (encUs > maxUs) maxUs = encUs;
        if (f == 0u) idrSz = outSz;
        else { pSzSum += outSz; pCnt++; }
    }

    closeSessionLocked(slot);

    const uint32_t avgUs = okCnt ? static_cast<uint32_t>(sumUs / okCnt) : 0u;
    const uint32_t pAvg  = pCnt ? (pSzSum / pCnt) : 0u;
    gVpu.selfTestOk = (okCnt == 20u) ? 1u : 0u;
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "selftest %u/20 avg=%uus(%u.%02ums) min=%lluus max=%lluus idr=%uB pAvg=%uB hdr=%02x%02x%02x%02x%02x%02x",
             okCnt, avgUs, avgUs / 1000u, (avgUs % 1000u) / 10u,
             (unsigned long long)(okCnt ? minUs : 0ULL),
             (unsigned long long)maxUs, idrSz, pAvg,
             gVpu.sampleHdr[0], gVpu.sampleHdr[1], gVpu.sampleHdr[2],
             gVpu.sampleHdr[3], gVpu.sampleHdr[4], gVpu.sampleHdr[5]);
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return (okCnt == 20u) ? 0 : -5;
}

static int runSelfTestAvc1080Locked()
{
    uint32_t slot = 0;
    int rc = openSessionLocked(1920u, 1080u, 60u, 8000000u, 28u, 18u, 44u, 60u, false, slot);
    if (rc != 0) {
        setFail(31, rc, "avc selftest openSession failed");
        return rc;
    }

    EncSession &s = gVpu.sess[slot];
    const uint32_t stride = s.sz.stride_y;
    const uint32_t scan   = s.sz.scanline_y;
    uint64_t sumUs = 0;
    uint32_t okCnt = 0, idrSz = 0;
    for (uint32_t f = 0; f < 10u; ++f) {
        uint8_t *yDst  = s.raw.va;
        uint8_t *uvDst = s.raw.va + static_cast<size_t>(stride) * scan;
        memset(yDst, static_cast<int>(48u + f * 8u), static_cast<size_t>(stride) * 1080u);
        memset(uvDst, 128, static_cast<size_t>(stride) * 540u);
        uint32_t outSz = 0, picTyp = 0, encUs = 0;
        rc = encodeFrameLocked(slot, nullptr, 0, nullptr, 0,
                               static_cast<uint64_t>(f) * 16666667ULL,
                               (f == 0u), nullptr, 0, outSz, picTyp, encUs);
        if (rc != 0) break;
        okCnt++;
        sumUs += encUs;
        if (f == 0u) idrSz = outSz;
    }
    closeSessionLocked(slot);
    const uint32_t avgUs = okCnt ? static_cast<uint32_t>(sumUs / okCnt) : 0u;
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "avc1080 %u/10 avg=%uus idr=%uB", okCnt, avgUs, idrSz);
    IOLog("[x1e-vpu33] %s\n", gVpu.detail);
    return (okCnt == 10u) ? 0 : -5;
}

static inline void initLock()
{
    if (!gVpu.lock) gVpu.lock = IOLockAlloc();
}

} /* namespace x1e_vpu33 */

#include "X1EVpu33Decoder.h"

namespace x1e_vpu33 {

/* Forgets every session. Their owners get an error with the next call. */
static void dropSessionsLocked()
{
    for (uint32_t i = 0; i < kMaxSessions; ++i) {
        EncSession &es = gVpu.sess[i];
        vpuSyncBwFloor(es.bwVoted, false);
        es.freeBuffers();
        es.active = false;
        es.quarantined = false;
        es.inFlight = false;
    }
    for (uint32_t i = 0; i < kMaxDecSessions; ++i) {
        if (!gDecSess[i]) continue;
        DecSession &ds = *gDecSess[i];
        vpuSyncBwFloor(ds.bwVoted, false);
        ds.freeBuffers();
        ds.active = false;
        ds.quarantined = false;
        ds.stage = DecStage::Closed;
    }
    for (uint32_t i = 0; i < EngineState::kMaxMailboxes; ++i) {
        gVpu.mboxes[i].inUse = false;
        gVpu.mboxes[i].sid   = 0u;
        gVpu.mboxes[i].head  = 0u;
        gVpu.mboxes[i].tail  = 0u;
        gVpu.mboxes[i].count = 0u;
    }
}

static int resetVpuHardwareLocked(bool force)
{
    if (!force) {
        for (uint32_t i = 0; i < kMaxSessions; ++i) {
            if (gVpu.sess[i].active) return -16; /* EBUSY */
        }
        for (uint32_t i = 0; i < kMaxDecSessions; ++i) {
            if (gDecSess[i] && gDecSess[i]->active && gDecSess[i]->stage != DecStage::Faulted)
                return -16;
        }
    }

    dropSessionsLocked();

    uint32_t mvs0cGdsc = 0u, mvs0Gdsc = 0u;
    const bool collapsedOk = powerOffVpuLocked(&mvs0cGdsc, &mvs0Gdsc);
    IODelay(2000);

    if (gVpu.fwAuthed) {
        if (!collapsedOk) {
            gVpu.consecResetFail++;
            IOLog("[x1e-vpu33] hot-reset ABORT PAS_SHUTDOWN: GDSCs not collapsed mvs0c=%#x mvs0=%#x\n",
                  mvs0cGdsc, mvs0Gdsc);
            return -5;
        }
        ScmResult rShut = scmCall4(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN,
                                   qcom_scm_args(1, QCOM_SCM_VAL, 0, 0),
                                   X1E_VPU33_PAS_ID, 0, 0, 0);
        IOLog("[x1e-vpu33] hot-reset PAS_SHUTDOWN(9) x0=%lld x1=%#llx\n",
              (long long)rShut.x0, (unsigned long long)rShut.x1);
        IODelay(5000);
        if (rShut.x0 != 0) {
            gVpu.consecResetFail++;
            return -5;
        }
    }

    /* 不调用 voteRpmhVideoRails(false)：mxc.lvl / mmcx.lvl / MM1 与 MDSS/DPU 共享且无跨驱动聚合，仅关闭 VPU 独占的 MVS0/MVS0C GDSC 与时钟 */
    IODelay(1000);

    gVpu.clocksUp   = false;
    gVpu.fwAuthed   = false;
    gVpu.ctrlInited = false;
    gVpu.fwBooted   = false;
    gVpu.sysReady   = false;
    gVpu.sysErrCode = 0u;
    gVpu.ctrlStatus = 0u;

    if (gVpu.ucMapped) {
        x1e_hfi_queues_init(&gVpu.qctx);
        cacheCleanRange(gVpu.queueBuf.va, X1E_HFI_UC_REGION_BYTES);
    }

    int rc = ensureReadyLocked();
    if (rc == 0) {
        const uint32_t rcCnt = __atomic_add_fetch(&gVpu.resetCount, 1u, __ATOMIC_RELAXED);
        gVpu.consecResetFail = 0u;
        IOLog("[x1e-vpu33] hot-reset recovered count=%u\n", rcCnt);
    } else {
        gVpu.consecResetFail++;
        IOLog("[x1e-vpu33] hot-reset FAILED rc=%d consecFail=%u\n", rc, gVpu.consecResetFail);
    }
    return rc;
}

/* 系统深睡彻底断电 VPU：折断 MVS0/MVS0C GDSC、停 481MHz PLL0 并执行 PAS_SHUTDOWN(9)，醒后按需拉起 */
static int powerDownForSleepLocked(bool force)
{
    if (!gVpu.clocksUp && !gVpu.fwAuthed && !gVpu.sysReady) {
        return 0;
    }
    if (!force) {
        for (uint32_t i = 0; i < kMaxSessions; ++i) {
            if (gVpu.sess[i].active) {
                __atomic_add_fetch(&gVpu.sleepSkipBusy, 1ULL, __ATOMIC_RELAXED);
                IOLog("[x1e-vpu33] sleep power-off skipped: active enc session %u\n", i);
                return -16;
            }
        }
        for (uint32_t i = 0; i < kMaxDecSessions; ++i) {
            if (gDecSess[i] && gDecSess[i]->active && gDecSess[i]->stage != DecStage::Faulted) {
                __atomic_add_fetch(&gVpu.sleepSkipBusy, 1ULL, __ATOMIC_RELAXED);
                IOLog("[x1e-vpu33] sleep power-off skipped: active dec session %u (stage=%d)\n",
                      i, static_cast<int>(gDecSess[i]->stage));
                return -16;
            }
        }
    }

    const uint64_t t0Us = nowUs();
    for (uint32_t i = 0; i < EngineState::kMaxMailboxes; ++i) {
        gVpu.mboxes[i].inUse = false;
        gVpu.mboxes[i].sid   = 0u;
        gVpu.mboxes[i].head  = 0u;
        gVpu.mboxes[i].tail  = 0u;
        gVpu.mboxes[i].count = 0u;
    }

    uint32_t mvs0cGdsc = 0u, mvs0Gdsc = 0u;
    const bool collapsedOk = powerOffVpuLocked(&mvs0cGdsc, &mvs0Gdsc);
    IODelay(1000);

    if (gVpu.fwAuthed) {
        if (!collapsedOk) {
            __atomic_add_fetch(&gVpu.sleepFail, 1ULL, __ATOMIC_RELAXED);
            IOLog("[x1e-vpu33] sleep power-off ABORT PAS_SHUTDOWN: GDSCs not collapsed mvs0c=%#x mvs0=%#x\n",
                  mvs0cGdsc, mvs0Gdsc);
            return -5;
        }
        ScmResult rShut = scmCall4(QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN,
                                   qcom_scm_args(1, QCOM_SCM_VAL, 0, 0),
                                   X1E_VPU33_PAS_ID, 0, 0, 0);
        IOLog("[x1e-vpu33] sleep PAS_SHUTDOWN(9) x0=%lld x1=%#llx\n",
              (long long)rShut.x0, (unsigned long long)rShut.x1);
        IODelay(2000);
        if (rShut.x0 != 0) {
            __atomic_add_fetch(&gVpu.sleepFail, 1ULL, __ATOMIC_RELAXED);
            return -5;
        }
    }

    gVpu.clocksUp   = false;
    gVpu.fwAuthed   = false;
    gVpu.ctrlInited = false;
    gVpu.fwBooted   = false;
    gVpu.sysReady   = false;
    gVpu.stage      = 0;
    gVpu.mvs0Mhz    = 0u;
    gVpu.ctrlStatus = 0u;
    gVpu.sysErrCode = 0u;
    snprintf(gVpu.detail, sizeof(gVpu.detail), "SLEEP_OFF mvs0c=%#x mvs0=%#x", mvs0cGdsc, mvs0Gdsc);

    if (gVpu.ucMapped) {
        x1e_hfi_queues_init(&gVpu.qctx);
        cacheCleanRange(gVpu.queueBuf.va, X1E_HFI_UC_REGION_BYTES);
    }

    const uint64_t dtMs = (nowUs() - t0Us) / 1000ULL;
    __atomic_store_n(&gVpu.lastSleepMs, dtMs, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gVpu.sleepOffOk, 1ULL, __ATOMIC_RELAXED);
    IOLog("[x1e-vpu33] sleep power-off OK in %llu ms (mvs0c=%#x mvs0=%#x)\n",
          static_cast<unsigned long long>(dtMs), mvs0cGdsc, mvs0Gdsc);
    return 0;
}

} /* namespace x1e_vpu33 */

#include "X1EVpuPower.h"

namespace x1e_vpu33 {

/* =========================================================================
 * Public APIs (called from X1EGopDisplay sysctls & X1EVideoParavirt host UC)
 * ========================================================================= */

static inline int handleSysctlCtrl(int32_t cmd)
{
    initLock();
    IOLockLock(gVpu.lock);
    int rc = 0;
    if (cmd ? stillSuspendedLocked() : gVpu.systemSuspended) {
        rc = -16;
    } else if (cmd == 1) {
        rc = runReadOnlyProbeLocked();
    } else if (cmd == 10) {
        rc = voteRpmhVideoRails(true) ? 0 : -5;
    } else if (cmd == 11) {
        rc = bringUpClocksAndPower(kDefaultBootPllHz) ? 0 : -5;
    } else if (cmd == 12) {
        rc = (bringUpClocksAndPower(kDefaultBootPllHz) && setupAppsSmmu()) ? 0 : -12;
    } else if (cmd == 13) {
        if (!bringUpClocksAndPower(kDefaultBootPllHz)) rc = -5;
        else if (!setupAppsSmmu()) rc = -12;
        else rc = loadAndAuthFirmwareLocked();
    } else if (cmd == 14) {
        if (!bringUpClocksAndPower(kDefaultBootPllHz)) rc = -5;
        else if (!setupAppsSmmu()) rc = -12;
        else rc = allocAndInitUcRegionLocked();
    } else if (cmd == 151) {
        if (!bringUpClocksAndPower(kDefaultBootPllHz)) rc = -5;
        else if (!setupAppsSmmu()) rc = -12;
        else rc = dumpPreCtrlInitLocked();
    } else if (cmd == 15) {
        if (!bringUpClocksAndPower(kDefaultBootPllHz)) rc = -5;
        else if (!setupAppsSmmu()) rc = -12;
        else if ((rc = loadAndAuthFirmwareLocked()) == 0) rc = triggerCtrlInitLocked();
    } else if (cmd == 17) {
        if (!bringUpClocksAndPower(kDefaultBootPllHz)) rc = -5;
        else if (!setupAppsSmmu()) rc = -12;
        else if ((rc = loadAndAuthFirmwareLocked()) == 0) rc = enableDoorbellAndHwModeLocked();
    } else if (cmd == 18) {
        if (!bringUpClocksWithFallback()) rc = -5;
        else if (!setupAppsSmmu()) rc = -12;
        else if ((rc = allocAndInitUcRegionLocked()) == 0 &&
                 (rc = loadAndAuthFirmwareLocked()) == 0) rc = enableSwOnAndSysInitLocked();
    } else if (cmd == 16 || cmd == 2) {
        rc = ensureReadyLocked();
    } else if (cmd == 3) {
        rc = ensureReadyLocked();
        if (rc == 0) rc = runSelfTest3840x544Locked();
    } else if (cmd == 4) {
        rc = ensureReadyLocked();
        if (rc == 0) rc = runSelfTestAvc1080Locked();
    } else if (cmd == 20) {
        rc = ensureReadyLocked();
        if (rc == 0) rc = runDecSelfTestLocked(false);
    } else if (cmd == 21) {
        rc = ensureReadyLocked();
        if (rc == 0) rc = runDecSelfTestLocked(true);
    } else if (cmd == 22) {
        rc = ensureReadyLocked();
        if (rc == 0) rc = runDecSelfTestLocked(false);
        if (rc == 0) rc = runDecSelfTestLocked(true);
    } else if (cmd == 98) {
        rc = powerDownForSleepLocked(false);
    } else if (cmd == 99) {
        rc = resetVpuHardwareLocked(true);
    } else if (cmd == 0) {
        for (uint32_t i = 0; i < kMaxSessions; ++i)
            closeSessionLocked(i);
        for (uint32_t i = 0; i < kMaxDecSessions; ++i)
            decCloseLocked(i);
    } else {
        rc = -22;
    }
    noteIdleLocked();
    IOLockUnlock(gVpu.lock);
    return rc;
}

static inline void formatStatus(char *buf, size_t cap)
{
    EngineState *p = __atomic_load_n(&gVpuPtr, __ATOMIC_ACQUIRE);
    if (!p) {
        snprintf(buf, cap,
                 "st=0 err=0 cb=0 mvs0=0MHz ctrl=0 sysErr=0 rst=0 fw='-' enc=0 avgUs=0 lastUs=0 lastSz=0 stOk=0 dec=0 decOk=0 irq=0 [idle]");
        return;
    }
    const uint64_t f = p->encFrames;
    const uint32_t avgUs = f ? static_cast<uint32_t>(p->encTotalUs / f) : 0u;
    snprintf(buf, cap,
             "st=%d err=%d cb=%u mvs0=%uMHz ctrl=%#x sysErr=%#x rst=%u fw='%s' enc=%llu avgUs=%u lastUs=%u lastSz=%u stOk=%u dec=%llu decOk=%u irq=%u [%s]",
             p->stage, p->lastErr, p->smmuBank, p->mvs0Mhz, p->ctrlStatus, p->sysErrCode,
             __atomic_load_n(&p->resetCount, __ATOMIC_RELAXED),
             p->fwVersion[0] ? p->fwVersion : "-",
             (unsigned long long)f, avgUs, p->lastEncUs, p->lastEncSz,
             p->selfTestOk, (unsigned long long)p->decFrames, p->decSelfTestOk, gVpuIrqs,
             p->detail);
}

static inline bool isReady()
{
    EngineState *p = __atomic_load_n(&gVpuPtr, __ATOMIC_ACQUIRE);
    return p && (p->sysReady || p->idleOff);
}

static inline int apiOpenSession(uint32_t width, uint32_t height, uint32_t fps,
                                 uint32_t bitrate, uint32_t qpInit, uint32_t qpMin,
                                 uint32_t qpMax, uint32_t gopFrames, bool isHevc,
                                 uint32_t &outSlot)
{
    initLock();
    lockEngine();
    int rc = openSessionLocked(width, height, fps, bitrate, qpInit, qpMin, qpMax, gopFrames, isHevc, outSlot);
    noteIdleLocked();
    IOLockUnlock(gVpu.lock);
    return rc;
}

static inline void apiCloseSession(uint32_t slot)
{
    initLock();
    lockEngine();
    closeSessionLocked(slot);
    noteIdleLocked();
    IOLockUnlock(gVpu.lock);
}

static inline int apiEncodeNv12(uint32_t slot, const uint8_t *ySrc, uint32_t yStride,
                                const uint8_t *uvSrc, uint32_t uvStride,
                                uint64_t ptsNs, bool forceIdr,
                                uint8_t *outBuf, uint32_t outCap,
                                uint32_t &outBytes, uint32_t &outPicType, uint32_t &outUs)
{
    initLock();
    lockEngine();
    int rc = encodeFrameLocked(slot, ySrc, yStride, uvSrc, uvStride, ptsNs, forceIdr,
                               outBuf, outCap, outBytes, outPicType, outUs);
    IOLockUnlock(gVpu.lock);
    return rc;
}

static inline int apiEncodeNv12FromBuf(uint32_t slot, uint8_t *sharedBase, uint32_t sharedCap,
                                       uint32_t yOff, uint32_t yStride,
                                       uint32_t uvOff, uint32_t uvStride,
                                       uint32_t outOff, uint32_t outCap,
                                       uint64_t ptsNs, bool forceIdr,
                                       uint32_t &outBytes, uint32_t &outPicType, uint32_t &outUs)
{
    initLock();
    lockEngine();
    int rc = -22;
    if (slot < kMaxSessions && gVpu.sess[slot].active && sharedBase &&
        yOff < sharedCap && uvOff < sharedCap &&
        outOff < sharedCap && outCap > 0u && outCap <= sharedCap - outOff) {
        const EncSession &s = gVpu.sess[slot];
        const uint64_t yNeed  = static_cast<uint64_t>(yStride) * static_cast<uint64_t>(s.height);
        const uint64_t uvNeed = static_cast<uint64_t>(uvStride) * static_cast<uint64_t>(s.height / 2u);
        if (yStride >= s.width && uvStride >= s.width &&
            yNeed <= sharedCap - yOff && uvNeed <= sharedCap - uvOff) {
            rc = encodeFrameLocked(slot,
                                   sharedBase + yOff, yStride,
                                   sharedBase + uvOff, uvStride,
                                   ptsNs, forceIdr,
                                   sharedBase + outOff, outCap,
                                   outBytes, outPicType, outUs);
        }
    }
    IOLockUnlock(gVpu.lock);
    return rc;
}

#undef gVpu

} /* namespace x1e_vpu33 */
