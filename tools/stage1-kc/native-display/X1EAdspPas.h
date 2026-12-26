/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAdspPas.h: Clean-room Qualcomm X1E80100 (Lenovo Yoga Slim 7x / 83ED) ADSP
 * full-image PAS/SCM loader and read-only diagnostic probe for bare-metal macOS 27.
 *
 * Protocol flow follows BSD-2-Clause-Patent UniXNU-sheng/package/AdspProbe.cpp and
 * Linux drivers/remoteproc/qcom_q6v5_pas.c specifications, adapted for X1E80100's
 * UEFI lite-ADSP -> full-ADSP transition:
 *   - Hardware constants verified from live Yoga Slim 7x devicetree & N0 audit:
 *       SMEM 0xFFE00000+0x200000, TCSR mutex 3 at 0x01F43000, IPCC 0x00408000,
 *       AOSS QMP 0x0C300000+0x400, APPS RSC DRV-2 0x17520000 (tcs-offset 0xD00),
 *       cmd-db 0x81C60000+0x20000,
 *       adspslpi 0x87E00000+0x03A00000 (PAS 1, qcadsp8380.mbn),
 *       q6-adsp-dtb 0x8B800000+0x00080000 (PAS 36, adsp_dtbs.elf),
 *       UEFI lite ADSP PAS 31 (main) / 41 (dtb).
 *   - Explicitly probes PAS_IS_SUPPORTED(1/36/31/41) and records full (x0, x1)
 *     without ever failing hard when PAS_IS_SUPPORTED returns false (known upstream
 *     X1E80100 TZ behavior).
 *   - Retains full SCM call trace (stage, cmd, pas, x0, x1, resumes) and clearly
 *     distinguishes PAS_NOT_SUPPORTED vs PAS_AUTH_FAILED vs FW_ERROR vs SMP2P_FATAL.
 *   - Serializes every SMC under X1EScmLockGuard (X1EPlatformShared.h).
 */
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <stdint.h>
#include <string.h>

#include "X1EPlatformShared.h"

extern "C" {
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
int x1e_adsp_fw_open(const char *path, void **handle, uint64_t *size);
int x1e_adsp_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void x1e_adsp_fw_close(void *handle);
}

namespace x1e_adsp_pas {

// Verified live X1E80100 (Lenovo Yoga Slim 7x / 83ED) addresses & constants
static constexpr uint64_t kSmemPhys     = 0xFFE00000ULL;
static constexpr uint32_t kSmemSize     = 0x00200000u;
static constexpr uint64_t kTcsrMutex    = 0x01F43000ULL; // 0x01F40000 + 3 * 0x1000
static constexpr uint64_t kIpccPhys     = 0x00408000ULL;
static constexpr uint32_t kIpccSize     = 0x00010000u;
static constexpr uint64_t kAossPhys     = 0x0C300000ULL;
static constexpr uint32_t kAossSize     = 0x00000400u;
static constexpr uint64_t kRscDrv2Phys  = 0x17520000ULL;
static constexpr uint32_t kRscSize      = 0x00010000u;
static constexpr uint32_t kRscTcsOff    = 0x00000D00u;
static constexpr uint64_t kCmdDbPhys    = 0x81C60000ULL;
static constexpr uint32_t kCmdDbSize    = 0x00020000u;

static constexpr uint64_t kAdspBase     = 0x87E00000ULL;
static constexpr uint64_t kAdspSize     = 0x03A00000ULL; // 58 MiB (adspslpi)
static constexpr uint64_t kDtbBase      = 0x8B800000ULL;
static constexpr uint64_t kDtbSize      = 0x00080000ULL; // 512 KiB (q6-adsp-dtb)

static constexpr uint32_t kPasAdspFull  = 1u;
static constexpr uint32_t kPasDtbFull   = 36u;
static constexpr uint32_t kPasAdspLite  = 31u;
static constexpr uint32_t kPasDtbLite   = 41u;

static constexpr uint16_t kRemotePid    = 2u;
static constexpr uint16_t kItemCrash    = 423u;
static constexpr uint16_t kItemOut      = 429u;
static constexpr uint16_t kItemIn       = 443u;
static constexpr uint16_t kItemGlinkDesc = 478u;
static constexpr uint16_t kItemGlinkTx   = 479u;
static constexpr uint16_t kItemGlinkRx   = 480u;

static constexpr uint32_t kIpccClientAop   = 0u;
static constexpr uint32_t kIpccClientLpass = 3u;
static constexpr uint32_t kIpccSigGlinkQmp = 0u;
static constexpr uint32_t kIpccSigSmp2p    = 2u;
static constexpr uint32_t kIpccSendOff     = 0x000Cu;

static constexpr uint32_t kBitFatal     = 1u << 0;
static constexpr uint32_t kBitReady     = 1u << 1;
static constexpr uint32_t kBitHandover  = 1u << 2;
static constexpr uint32_t kBitStopAck   = 1u << 3;

static constexpr const char *kDefaultFwDir = "/private/var/firmware/qcom/x1e80100/LENOVO/83ED";

enum Stage : int32_t {
    StIdle      = 0,
    StSurveyed  = 1,
    StFirmware  = 2,
    StSmp2p     = 3,
    StQmp       = 4,
    StRails     = 5,
    StDtbLoad   = 6,
    StAdspLoad  = 7,
    StLiteStop  = 8,
    StDtbAuth   = 9,
    StAdspAuth  = 10,
    StReady     = 11,
    StGlinkUp   = 12,
};

struct ScmTraceEntry {
    uint32_t cmd;
    uint32_t pasId;
    int64_t  x0;
    uint64_t x1;
    uint32_t resumes;
};

static constexpr uint32_t kMaxScmTrace = 20u;

using PauseGlinkFn  = void (*)(void *ctx);
using ResumeGlinkFn = int  (*)(void *ctx, bool reinit);

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;

    bool open(uint64_t phys, uint64_t size, IOOptionBits cache = kIOMapInhibitCache)
    {
        if (map) return true;
        IODeviceMemory *m = IODeviceMemory::withRange(phys, size);
        if (!m) return false;
        map = m->map(kIOMapAnywhere | cache);
        m->release();
        va = map ? reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }

    void close()
    {
        if (map) {
            map->release();
            map = nullptr;
            va = nullptr;
        }
    }

    uint32_t rd32(uint64_t off) const
    {
        uint32_t v = *reinterpret_cast<volatile uint32_t *>(va + off);
        __asm__ volatile("dsb sy" ::: "memory");
        return v;
    }

    void wr32(uint64_t off, uint32_t val) const
    {
        *reinterpret_cast<volatile uint32_t *>(va + off) = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct Image {
    void *file = nullptr;
    uint64_t size = 0;
    QcomMdtImage mdt{};
    IOBufferMemoryDescriptor *meta = nullptr;
};

struct PasState {
    IOLock *lock = nullptr;
    volatile int32_t running = 0;
    volatile int32_t stage = StIdle;
    volatile int32_t lastErr = 0;
    char errClass[32] = "NONE";
    char detail[128] = "";
    char crashText[96] = "";

    // Survey facts
    uint32_t smemBits = 0;
    int32_t  preSlaveBits = -1;
    int32_t  postSlaveBits = -1;
    uint32_t aossInfo = 0;
    uint32_t rscVer = 0;
    uint32_t lcxAddr = 0, lmxAddr = 0;
    uint32_t lcxLvl = 0, lmxLvl = 0;
    uint32_t voteDone = 0;
    uint32_t dtbSize = 0, adspSize = 0;
    uint32_t dtbSegs = 0, adspSegs = 0;
    uint32_t readyMs = 0;
    uint32_t ssrAcks = 0;
    uint32_t liteStopped = 0;
    uint32_t handedOver = 0;

    // PAS_IS_SUPPORTED results for {1, 36, 31, 41}
    int64_t  pasSupX0[4] = {};
    uint64_t pasSupX1[4] = {};
    uint8_t  pasSupProbed = 0;

    // SCM trace ring
    ScmTraceEntry trace[kMaxScmTrace]{};
    uint32_t traceCount = 0;

    PauseGlinkFn  pauseCb = nullptr;
    ResumeGlinkFn resumeCb = nullptr;
    void         *cbCtx = nullptr;
};

static PasState gPas;
static Image gDtbImg;
static Image gAdspImg;
static Window gSmemW, gMutexW, gIpccW, gAossW, gRscW;

static inline uint32_t ipccId(uint32_t client, uint32_t sig)
{
    return ((client & 0xFFFFu) << 16) | (sig & 0xFFFFu);
}

static inline void kickIpcc(uint32_t client, uint32_t sig)
{
    if (gIpccW.va)
        gIpccW.wr32(kIpccSendOff, ipccId(client, sig));
}

static void kickAop(void *)   { kickIpcc(kIpccClientAop, kIpccSigGlinkQmp); }
static void kickSmp2p()       { kickIpcc(kIpccClientLpass, kIpccSigSmp2p); }

struct ScmRet {
    int64_t  x0;
    uint64_t x1;
    uint32_t resumes;
};

static ScmRet scmCall(uint32_t cmd, uint32_t arginfo, uint32_t pasId, uint64_t b, uint64_t c)
{
    ScmRet r = { -1, 0, 0 };
    X1EScmLockGuard scmGuard(3u); // ownerTag 3 = ADSP PAS
    for (unsigned busy = 0; busy < 20u; ++busy) {
        uint64_t fn = qcom_scm_fn(QCOM_SCM_SVC_PIL, cmd);
        uint64_t session = 0;
        uint32_t resumes = 0;
        for (;;) {
            register uint64_t x0 __asm__("x0") = fn;
            register uint64_t x1 __asm__("x1") = arginfo;
            register uint64_t x2 __asm__("x2") = pasId;
            register uint64_t x3 __asm__("x3") = b;
            register uint64_t x4 __asm__("x4") = c;
            register uint64_t x5 __asm__("x5") = 0;
            register uint64_t x6 __asm__("x6") = session;
            register uint64_t x7 __asm__("x7") = 0;
            __asm__ volatile("smc #0"
                             : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                               "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                             :
                             : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
            r.x0 = static_cast<int64_t>(x0);
            r.x1 = x1;
            r.resumes = resumes;
            if (r.x0 != QCOM_SCM_INTERRUPTED || ++resumes > 100000u)
                break;
            fn = static_cast<uint64_t>(QCOM_SCM_INTERRUPTED);
            session = x6;
        }
        if (r.x0 != QCOM_SCM_V2_EBUSY)
            break;
        IOSleep(30);
    }

    if (gPas.traceCount < kMaxScmTrace) {
        gPas.trace[gPas.traceCount++] = { cmd, pasId, r.x0, r.x1, r.resumes };
    }
    IOLog("[x1e-adsp-pas] SCM cmd=%u pas=%u b=%#llx c=%#llx -> x0=%lld x1=%#llx resumes=%u\n",
          cmd, pasId, static_cast<unsigned long long>(b), static_cast<unsigned long long>(c),
          static_cast<long long>(r.x0), static_cast<unsigned long long>(r.x1), r.resumes);
    return r;
}

static inline bool scmOk(const ScmRet &r) { return r.x0 == 0 && r.x1 == 0; }

static void setFail(int32_t st, int32_t err, const char *cls, const char *msg)
{
    gPas.lastErr = err;
    gPas.stage = -st;
    strlcpy(gPas.errClass, cls ? cls : "ERR", sizeof(gPas.errClass));
    strlcpy(gPas.detail, msg ? msg : "", sizeof(gPas.detail));
    IOLog("[x1e-adsp-pas] FAIL stage=%d err=%d class=%s detail=%s\n",
          st, err, gPas.errClass, gPas.detail);
}

[[maybe_unused]] static bool lockSmem()
{
    for (unsigned i = 0; i < 1000u; ++i) {
        gMutexW.wr32(0, 1u);
        if (gMutexW.rd32(0) == 1u)
            return true;
        IODelay(10);
    }
    return false;
}

[[maybe_unused]] static void unlockSmem() { gMutexW.wr32(0, 0u); }

[[maybe_unused]] static int allocSmemItem(QcomSmem *smem, QcomSmemPartition *part, uint16_t itemId, uint32_t size)
{
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(smem, part, itemId, size);
    unlockSmem();
    return (rc == QcomSmemExists) ? 0 : rc;
}

static volatile uint8_t *findSmemItem(QcomSmem *smem, const QcomSmemPartition *part, uint16_t id, uint32_t *outSize)
{
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(smem, part, id, &at, &bytes) != 0)
        return nullptr;
    if (outSize) *outSize = bytes;
    return gSmemW.va + at;
}

static void readCrashReason(QcomSmem *smem)
{
    QcomSmemPartition global{};
    uint32_t at = 0, sz = 0;
    if (qcom_smem_partition(smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) != 0 ||
        qcom_smem_find(smem, &global, kItemCrash, &at, &sz) != 0 || sz == 0u)
        return;
    size_t n = 0;
    for (; n + 1u < sizeof(gPas.crashText) && n < sz; ++n) {
        const char c = static_cast<char>(gSmemW.va[at + n]);
        if (!c) break;
        gPas.crashText[n] = (c >= 32 && c < 127) ? c : '.';
    }
    gPas.crashText[n] = '\0';
}

static bool mapBaseWindows()
{
    return gSmemW.open(kSmemPhys, kSmemSize) &&
           gMutexW.open(kTcsrMutex, 0x1000u) &&
           gIpccW.open(kIpccPhys, kIpccSize) &&
           gAossW.open(kAossPhys, kAossSize) &&
           gRscW.open(kRscDrv2Phys, kRscSize);
}

static int fwReadCb(void *ctx, uint64_t off, void *to, size_t len)
{
    return x1e_adsp_fw_read(ctx, off, to, len);
}

static void releaseImage(Image &img)
{
    if (img.file) {
        x1e_adsp_fw_close(img.file);
        img.file = nullptr;
    }
    if (img.meta) {
        img.meta->release();
        img.meta = nullptr;
    }
    img.size = 0;
}

static int openAndParseImage(Image &img, const char *path)
{
    releaseImage(img);
    int rc = x1e_adsp_fw_open(path, &img.file, &img.size);
    if (rc != 0)
        return rc;
    int prc = qcom_mdt_parse(&img.mdt, img.size, fwReadCb, img.file);
    if (prc != 0) {
        releaseImage(img);
        return 1000 - prc;
    }
    return 0;
}

static void getFwDir(char *dir, size_t cap)
{
    dir[0] = '\0';
    if (!PE_parse_boot_argn("adsp-fw", dir, static_cast<int>(cap)) || !dir[0])
        strlcpy(dir, kDefaultFwDir, cap);
}

static bool lookupRails(QcomRpmhResource *lcx, QcomRpmhResource *lmx, uint32_t *lcxIdx, uint32_t *lmxIdx)
{
    Window dbW{};
    if (!dbW.open(kCmdDbPhys, kCmdDbSize))
        return false;
    uint8_t *copy = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
    if (!copy) {
        dbW.close();
        return false;
    }
    for (uint64_t i = 0; i < kCmdDbSize; i += 4u) {
        const uint32_t w = dbW.rd32(i);
        memcpy(copy + i, &w, 4u);
    }
    dbW.close();

    const bool ok = (qcom_cmd_db_find(copy, kCmdDbSize, "lcx.lvl", lcx) == 0 &&
                     qcom_cmd_db_find(copy, kCmdDbSize, "lmx.lvl", lmx) == 0 &&
                     qcom_rpmh_level_index(lcx, 0xFFFFFFFFu, lcxIdx) == 0 &&
                     qcom_rpmh_level_index(lmx, 0xFFFFFFFFu, lmxIdx) == 0);
    IOFree(copy, kCmdDbSize);
    return ok;
}

static int voteRails(const QcomRscLayout &layout, const QcomRpmhResource &lcx, const QcomRpmhResource &lmx,
                     uint32_t lcxLvl, uint32_t lmxLvl)
{
    X1ERpmhLockGuard rpmhGuard;
    constexpr unsigned kTcs = 1u; // Active TCS 1 (TCS 0/1/2 are active on X1E80100)
    const uint32_t irqBit = 1u << kTcs;
    const uint32_t addrs[2] = { lcx.address, lmx.address };
    const uint32_t vals[2]  = { lcxLvl, lmxLvl };
    QcomRpmhWrite writes[16]{};
    const unsigned n = qcom_rpmh_active_request(&layout, kTcs, addrs, vals, 2u, writes, 16u);
    if (!n) return -22;

    // Enable TCS completion status bit in RSC DRV IRQ_ENABLE (+0x00) so irq_status latches
    const uint32_t irqEn = gRscW.rd32(kRscTcsOff + 0u);
    if ((irqEn & irqBit) == 0u)
        gRscW.wr32(kRscTcsOff + 0u, irqEn | irqBit);

    const uint32_t tcsStatusPre = gRscW.rd32(kRscTcsOff + layout.tcs_stride * kTcs + layout.status);
    gRscW.wr32(kRscTcsOff + layout.irq_clear, irqBit);
    for (unsigned i = 0; i < n; ++i)
        gRscW.wr32(kRscTcsOff + writes[i].offset, writes[i].value);

    bool done = false;
    for (unsigned t = 0; t < 200u; ++t) {
        if (gRscW.rd32(kRscTcsOff + layout.irq_status) & irqBit) {
            done = true;
            break;
        }
        IODelay(500);
    }
    const uint32_t tcsStatusPost = gRscW.rd32(kRscTcsOff + layout.tcs_stride * kTcs + layout.status);
    const uint32_t irqStat = gRscW.rd32(kRscTcsOff + layout.irq_status);
    const unsigned m = qcom_rpmh_finish(&layout, kTcs, writes, 16u);
    for (unsigned i = 0; i < m; ++i)
        gRscW.wr32(kRscTcsOff + writes[i].offset, writes[i].value);
    gPas.voteDone = done ? 1u : 0u;
    IOLog("[x1e-adsp-pas] RPMh proxy vote lcx=%u(0x%x) lmx=%u(0x%x) done=%u irqSt=0x%x tcsSt=0x%x->0x%x\n",
          lcxLvl, lcx.address, lmxLvl, lmx.address, gPas.voteDone, irqStat, tcsStatusPre, tcsStatusPost);
    return 0;
}

static inline void mmioWriteSafe(volatile uint8_t *dst, const uint8_t *src, size_t n)
{
    size_t i = 0;
    while (i < n && ((reinterpret_cast<uintptr_t>(dst + i) & 7u) != 0u)) {
        dst[i] = src[i];
        i++;
    }
    while (i + 8u <= n) {
        uint64_t v = 0;
        memcpy(&v, src + i, 8u);
        *reinterpret_cast<volatile uint64_t *>(dst + i) = v;
        i += 8u;
    }
    while (i < n) {
        dst[i] = src[i];
        i++;
    }
}

static inline void mmioZeroSafe(volatile uint8_t *dst, size_t n)
{
    size_t i = 0;
    while (i < n && ((reinterpret_cast<uintptr_t>(dst + i) & 7u) != 0u)) {
        dst[i] = 0;
        i++;
    }
    while (i + 8u <= n) {
        *reinterpret_cast<volatile uint64_t *>(dst + i) = 0ULL;
        i += 8u;
    }
    while (i < n) {
        dst[i] = 0;
        i++;
    }
}

static int authenticateHeader(Image &img, uint32_t pasId, uint64_t base, ScmRet *outRet)
{
    const uint64_t rawBytes = qcom_mdt_metadata_size(&img.mdt);
    if (rawBytes == 0u || rawBytes > 256u * 1024u)
        return -5;
    const uint64_t bytes = (rawBytes + 0xFFFu) & ~0xFFFULL;
    if (img.meta) {
        img.meta->release();
        img.meta = nullptr;
    }
    // Match verified GPU ZAP PAS 13 allocation: <4 GiB physically contiguous + non-cacheable map
    img.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        bytes, 0x000000FFFFFFF000ULL);
    if (!img.meta || img.meta->prepare(kIODirectionInOut) != kIOReturnSuccess)
        return -12;
    IOMemoryMap *ncMap = img.meta->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!ncMap)
        return -12;
    uint8_t *tmp = static_cast<uint8_t *>(IOMalloc(static_cast<size_t>(rawBytes)));
    if (!tmp) {
        ncMap->release();
        return -12;
    }
    int mrc = qcom_mdt_metadata(&img.mdt, fwReadCb, img.file, tmp, rawBytes);
    if (mrc != 0) {
        IOFree(tmp, static_cast<size_t>(rawBytes));
        ncMap->release();
        return -5;
    }
    volatile uint8_t *ncDst = reinterpret_cast<volatile uint8_t *>(ncMap->getVirtualAddress());
    mmioZeroSafe(ncDst, static_cast<size_t>(bytes));
    mmioWriteSafe(ncDst, tmp, static_cast<size_t>(rawBytes));
    __asm__ volatile("dsb sy" ::: "memory");
    IOFree(tmp, static_cast<size_t>(rawBytes));
    ncMap->release();

    IOByteCount segLen = 0;
    const uint64_t phys = img.meta->getPhysicalSegment(0, &segLen);
    if (!phys || segLen < rawBytes)
        return -12;

    ScmRet r = scmCall(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), pasId, phys, 0);
    if (outRet) *outRet = r;
    if (!scmOk(r))
        return -1;
    if (img.mdt.relocatable) {
        ScmRet mr = scmCall(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0),
                            pasId, base, qcom_mdt_span(&img.mdt));
        if (outRet) *outRet = mr;
        if (!scmOk(mr))
            return -2;
    }
    return 0;
}

static int loadSegments(Image &img, uint64_t base, uint64_t size)
{
    Window region{};
    if (!region.open(base, size, kIOMapWriteCombineCache))
        return -12;
    constexpr size_t kChunk = 256u * 1024u;
    uint8_t *bounce = static_cast<uint8_t *>(IOMalloc(kChunk));
    int rc = bounce ? 0 : -12;
    for (unsigned i = 0; !rc && i < img.mdt.count; ++i) {
        const QcomMdtSegment &s = img.mdt.segment[i];
        if (!s.load) continue;
        uint64_t at = 0;
        if (qcom_mdt_place(&img.mdt, i, base, size, &at) != 0) {
            rc = -7;
            break;
        }
        volatile uint8_t *to = region.va + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = (s.file_size - done < kChunk) ? static_cast<size_t>(s.file_size - done) : kChunk;
            if (x1e_adsp_fw_read(img.file, s.file_offset + done, bounce, n) != 0) {
                rc = -5;
                break;
            }
            mmioWriteSafe(to + done, bounce, n);
            done += n;
        }
        if (!rc && s.memory_size > s.file_size)
            mmioZeroSafe(to + s.file_size, static_cast<size_t>(s.memory_size - s.file_size));
    }
    __asm__ volatile("dsb sy" ::: "memory");
    if (bounce) IOFree(bounce, kChunk);
    region.close();
    return rc;
}

// Strictly read-only hardware + PAS_IS_SUPPORTED + VFS firmware verification (mode=1)
static int runSurveyOnly()
{
    gPas.traceCount = 0;
    gPas.crashText[0] = '\0';
    strlcpy(gPas.errClass, "NONE", sizeof(gPas.errClass));
    gPas.detail[0] = '\0';

    if (!mapBaseWindows()) {
        setFail(StSurveyed, -12, "MAP_FAILED", "mapBaseWindows");
        return ENOMEM;
    }

    QcomSmem smem = { gSmemW.va, kSmemSize };
    QcomSmemPartition part{};
    uint32_t bits = 0;
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) == 0) {
        bits |= 1u << 8;
        const uint16_t ids[5] = { kItemIn, kItemOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx };
        for (unsigned i = 0; i < 5u; ++i) {
            if (findSmemItem(&smem, &part, ids[i], nullptr))
                bits |= 1u << i;
        }
    }
    QcomSmemPartition global{};
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) == 0)
        bits |= 1u << 9;
    gPas.smemBits = bits;
    gPas.preSlaveBits = -1;
    if (bits & (1u << 0)) {
        if (volatile uint8_t *in = findSmemItem(&smem, &part, kItemIn, nullptr)) {
            QcomSmp2p view{};
            view.in = reinterpret_cast<volatile uint32_t *>(in);
            view.local_pid = 0;
            view.remote_pid = kRemotePid;
            if (qcom_smp2p_check_in(view.in, 0, kRemotePid) == 0) {
                const int idx = qcom_smp2p_find_in(&view, "slave-kernel");
                if (idx >= 0)
                    gPas.preSlaveBits = static_cast<int32_t>(qcom_smp2p_in_value(&view, idx));
            }
        }
    }
    readCrashReason(&smem);

    const uint32_t up = 0xFFFFu;
    gPas.aossInfo = ((gAossW.rd32(0) == 0x4D41494Cu ? 1u : 0u) << 12) |
                    ((gAossW.rd32(0x0Cu) == up ? 1u : 0u) << 8) |
                    ((gAossW.rd32(0x24u) == up ? 1u : 0u) << 9) |
                    ((gAossW.rd32(0x14u) == up ? 1u : 0u) << 10) |
                    ((gAossW.rd32(0x2Cu) == up ? 1u : 0u) << 11);
    gPas.rscVer = gRscW.rd32(0);

    QcomRpmhResource lcx{}, lmx{};
    uint32_t lcxIdx = 0, lmxIdx = 0;
    if (lookupRails(&lcx, &lmx, &lcxIdx, &lmxIdx)) {
        gPas.lcxAddr = lcx.address;
        gPas.lmxAddr = lmx.address;
        gPas.lcxLvl = lcxIdx;
        gPas.lmxLvl = lmxIdx;
    }

    // Explicitly probe PAS_IS_SUPPORTED for full (1, 36) and lite (31, 41).
    // Never fail hard when PAS_IS_SUPPORTED returns false (known upstream X1E behavior).
    const uint32_t pasIds[4] = { kPasAdspFull, kPasDtbFull, kPasAdspLite, kPasDtbLite };
    for (unsigned i = 0; i < 4u; ++i) {
        ScmRet r = scmCall(QCOM_SCM_PAS_IS_SUPPORTED, qcom_scm_args(1, QCOM_SCM_VAL, 0, 0), pasIds[i], 0, 0);
        gPas.pasSupX0[i] = r.x0;
        gPas.pasSupX1[i] = r.x1;
    }
    gPas.pasSupProbed = 1u;

    // Validate firmware files & MDT segments (strictly read-only; no carveout writes).
    char fwDir[96], dtbPath[160], adspPath[160];
    getFwDir(fwDir, sizeof(fwDir));
    snprintf(dtbPath, sizeof(dtbPath), "%s/adsp_dtbs.elf", fwDir);
    snprintf(adspPath, sizeof(adspPath), "%s/qcadsp8380.mbn", fwDir);

    int rcDtb = openAndParseImage(gDtbImg, dtbPath);
    int rcAdsp = openAndParseImage(gAdspImg, adspPath);
    gPas.dtbSize = rcDtb == 0 ? static_cast<uint32_t>(gDtbImg.size) : 0u;
    gPas.adspSize = rcAdsp == 0 ? static_cast<uint32_t>(gAdspImg.size) : 0u;
    gPas.dtbSegs = rcDtb == 0 ? gDtbImg.mdt.count : 0u;
    gPas.adspSegs = rcAdsp == 0 ? gAdspImg.mdt.count : 0u;
    releaseImage(gDtbImg);
    releaseImage(gAdspImg);

    if (rcDtb != 0 || rcAdsp != 0) {
        snprintf(gPas.detail, sizeof(gPas.detail), "fw_check dtb_rc=%d adsp_rc=%d dir=%s", rcDtb, rcAdsp, fwDir);
        strlcpy(gPas.errClass, "FW_MISSING", sizeof(gPas.errClass));
        gPas.lastErr = rcDtb ? rcDtb : rcAdsp;
    } else {
        snprintf(gPas.detail, sizeof(gPas.detail), "survey_ok dtb=%uB(%u) adsp=%uB(%u)",
                 gPas.dtbSize, gPas.dtbSegs, gPas.adspSize, gPas.adspSegs);
        gPas.lastErr = 0;
    }
    gPas.stage = StSurveyed;
    IOLog("[x1e-adsp-pas] Survey done: smem=%#x slave=%d aoss=%#x rsc=%#x lcx=%#x/%u lmx=%#x/%u %s\n",
          gPas.smemBits, gPas.preSlaveBits, gPas.aossInfo, gPas.rscVer,
          gPas.lcxAddr, gPas.lcxLvl, gPas.lmxAddr, gPas.lmxLvl, gPas.detail);
    return 0;
}

[[maybe_unused]] static void runFullBringupThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "x1e-adsp-pas");

    // 1. Survey first (records PAS_IS_SUPPORTED and SMEM/AOSS/RSC baseline)
    (void)runSurveyOnly();

    char fwDir[96], dtbPath[160], adspPath[160];
    getFwDir(fwDir, sizeof(fwDir));
    snprintf(dtbPath, sizeof(dtbPath), "%s/adsp_dtbs.elf", fwDir);
    snprintf(adspPath, sizeof(adspPath), "%s/qcadsp8380.mbn", fwDir);

    int rc = openAndParseImage(gDtbImg, dtbPath);
    if (rc != 0) {
        setFail(StFirmware, rc, "FW_MISSING", dtbPath);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }
    rc = openAndParseImage(gAdspImg, adspPath);
    if (rc != 0) {
        releaseImage(gDtbImg);
        setFail(StFirmware, rc, "FW_MISSING", adspPath);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }
    gPas.stage = StFirmware;

    // 2. Pause existing GLINK polling (UEFI lite ADSP) cleanly before touching SMEM/PAS
    if (gPas.pauseCb)
        gPas.pauseCb(gPas.cbCtx);

    QcomSmem smem = { gSmemW.va, kSmemSize };
    QcomSmemPartition part{};
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) != 0) {
        releaseImage(gDtbImg);
        releaseImage(gAdspImg);
        setFail(StSmp2p, -2, "SMEM_NO_PART", "APPS-ADSP partition missing");
        if (gPas.resumeCb) gPas.resumeCb(gPas.cbCtx, false);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }

    // 3. Setup or attach SMP2P outbound item (429) without clobbering existing UEFI header
    rc = allocSmemItem(&smem, &part, kItemOut, QCOM_SMP2P_ITEM_BYTES);
    volatile uint8_t *outItem = findSmemItem(&smem, &part, kItemOut, nullptr);
    if (rc != 0 || !outItem) {
        releaseImage(gDtbImg);
        releaseImage(gAdspImg);
        setFail(StSmp2p, rc ? rc : -2, "SMP2P_ALLOC", "item 429");
        if (gPas.resumeCb) gPas.resumeCb(gPas.cbCtx, false);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }

    QcomSmp2p p2p{};
    volatile uint32_t *outW = reinterpret_cast<volatile uint32_t *>(outItem);
    if (outW[0] != QCOM_SMP2P_MAGIC) {
        qcom_smp2p_init_out(&p2p, outW, 0, kRemotePid);
        (void)qcom_smp2p_add_entry(&p2p, "master-kernel");
    } else {
        p2p.out = outW;
        p2p.local_pid = 0;
        p2p.remote_pid = kRemotePid;
        p2p.ssr_acked = (outW[4] & QCOM_SMP2P_FLAG_RESTART_ACK) ? 1u : 0u;
    }
    if (volatile uint8_t *inItem = findSmemItem(&smem, &part, kItemIn, nullptr)) {
        p2p.in = reinterpret_cast<volatile uint32_t *>(inItem);
        uint32_t v = 0, chg = 0;
        if (qcom_smp2p_service(&p2p, "slave-kernel", &v, &chg))
            kickSmp2p();
    }
    kickSmp2p();
    gPas.stage = StSmp2p;

    // 4. AOSS QMP load_state "adsp" = off -> on (R4.0: 对齐 qebspil 补丁，防止首次进入 DDR LPM 后 ADSP 失联)
    QcomQmp qmp{};
    qcom_qmp_init(&qmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), kAossSize, kickAop, nullptr);
    for (unsigned t = 0; t < 300u && qcom_qmp_step(&qmp) > 0 && qmp.state != QcomQmpOpen; ++t)
        IOSleep(5);
    if (qmp.state == QcomQmpOpen) {
        if (qcom_qmp_send(&qmp, "{class: image, res: load_state, name: adsp, val: off}") == QcomQmpSending) {
            for (unsigned t = 0; t < 300u && qcom_qmp_step(&qmp) != QcomQmpOpen; ++t)
                IOSleep(5);
            if (qmp.state != QcomQmpOpen)
                qcom_qmp_abandon(&qmp);
        }
        if (qmp.state == QcomQmpOpen &&
            qcom_qmp_send(&qmp, "{class: image, res: load_state, name: adsp, val: on}") == QcomQmpSending) {
            for (unsigned t = 0; t < 300u && qcom_qmp_step(&qmp) != QcomQmpOpen; ++t)
                IOSleep(5);
            if (qmp.state != QcomQmpOpen)
                qcom_qmp_abandon(&qmp);
        }
    } else {
        IOLog("[x1e-adsp-pas] WARNING: AOSS QMP state=%d (continuing carefully)\n", qmp.state);
    }
    gPas.stage = StQmp;

    // 5. RPMh proxy votes for lcx.lvl & lmx.lvl
    const QcomRscLayout rscLayout = qcom_rsc_layout(gRscW.rd32(0));
    QcomRpmhResource lcx{}, lmx{};
    uint32_t lcxIdx = 0, lmxIdx = 0;
    const bool haveRails = lookupRails(&lcx, &lmx, &lcxIdx, &lmxIdx);
    if (haveRails) {
        (void)voteRails(rscLayout, lcx, lmx, lcxIdx, lmxIdx);
    } else {
        IOLog("[x1e-adsp-pas] WARNING: lcx.lvl/lmx.lvl lookup failed in cmd-db\n");
    }
    gPas.stage = StRails;

    // Helper: stop UEFI lite ADSP in reverse order (main PAS 31, then DTB PAS 41).
    auto stopLiteIfNeeded = [&]() {
        if (gPas.liteStopped) return;
        IOLog("[x1e-adsp-pas] Stopping UEFI lite ADSP (PAS %u -> PAS %u)...\n", kPasAdspLite, kPasDtbLite);
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdspLite, 0, 0);
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtbLite, 0, 0);
        gPas.liteStopped = 1u;
        IOSleep(20);
    };

    // 6. Authenticate & load full DTB (PAS 36 -> 0x8B800000) and full ADSP (PAS 1 -> 0x87E00000).
    // If TZ rejects INIT_IMAGE while lite (31/41) is active, stop lite first and retry once.
    ScmRet scmR{};
    rc = authenticateHeader(gDtbImg, kPasDtbFull, kDtbBase, &scmR);
    if (rc != 0 && !gPas.liteStopped) {
        IOLog("[x1e-adsp-pas] DTB INIT/MEM rc=%d (x0=%lld x1=%#llx) while lite active -> stopping lite and retrying\n",
              rc, static_cast<long long>(scmR.x0), static_cast<unsigned long long>(scmR.x1));
        stopLiteIfNeeded();
        rc = authenticateHeader(gDtbImg, kPasDtbFull, kDtbBase, &scmR);
    }
    if (rc != 0) {
        const char *cls = (scmR.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED";
        setFail(StDtbLoad, rc, cls, "DTB PAS 36 init/mem_setup failed");
        if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
        releaseImage(gDtbImg);
        releaseImage(gAdspImg);
        if (gPas.resumeCb) gPas.resumeCb(gPas.cbCtx, false);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }
    rc = loadSegments(gDtbImg, kDtbBase, kDtbSize);
    if (rc != 0) {
        setFail(StDtbLoad, rc, "SEG_LOAD_FAILED", "DTB segments");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtbFull, 0, 0);
        if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
        releaseImage(gDtbImg);
        releaseImage(gAdspImg);
        if (gPas.resumeCb) gPas.resumeCb(gPas.cbCtx, false);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }
    gPas.stage = StDtbLoad;

    rc = authenticateHeader(gAdspImg, kPasAdspFull, kAdspBase, &scmR);
    if (rc != 0 && !gPas.liteStopped) {
        IOLog("[x1e-adsp-pas] ADSP INIT/MEM rc=%d (x0=%lld x1=%#llx) while lite active -> stopping lite and retrying\n",
              rc, static_cast<long long>(scmR.x0), static_cast<unsigned long long>(scmR.x1));
        stopLiteIfNeeded();
        rc = authenticateHeader(gAdspImg, kPasAdspFull, kAdspBase, &scmR);
    }
    if (rc != 0) {
        const char *cls = (scmR.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED";
        setFail(StAdspLoad, rc, cls, "ADSP PAS 1 init/mem_setup failed");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtbFull, 0, 0);
        if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
        releaseImage(gDtbImg);
        releaseImage(gAdspImg);
        if (gPas.resumeCb) gPas.resumeCb(gPas.cbCtx, false);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }
    rc = loadSegments(gAdspImg, kAdspBase, kAdspSize);
    if (rc != 0) {
        setFail(StAdspLoad, rc, "SEG_LOAD_FAILED", "ADSP segments");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdspFull, 0, 0);
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtbFull, 0, 0);
        if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
        releaseImage(gDtbImg);
        releaseImage(gAdspImg);
        if (gPas.resumeCb) gPas.resumeCb(gPas.cbCtx, false);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }
    gPas.stage = StAdspLoad;

    // 7. Stop UEFI lite ADSP right before AUTH_AND_RESET of full ADSP (qebspil order)
    stopLiteIfNeeded();
    gPas.stage = StLiteStop;

    // 8. Authenticate & reset DTB (PAS 36), then main ADSP (PAS 1)
    ScmRet rDtb = scmCall(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasDtbFull, 0, 0);
    if (!scmOk(rDtb)) {
        const char *cls = (rDtb.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED";
        setFail(StDtbAuth, -3, cls, "DTB PAS 36 auth_and_reset failed");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdspFull, 0, 0);
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtbFull, 0, 0);
        if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
        releaseImage(gDtbImg);
        releaseImage(gAdspImg);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }
    gPas.stage = StDtbAuth;

    const uint64_t tBoot = mach_absolute_time();
    ScmRet rAdsp = scmCall(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasAdspFull, 0, 0);
    if (!scmOk(rAdsp)) {
        const char *cls = (rAdsp.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED";
        setFail(StAdspAuth, -3, cls, "ADSP PAS 1 auth_and_reset failed");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtbFull, 0, 0);
        if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
        releaseImage(gDtbImg);
        releaseImage(gAdspImg);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }
    gPas.stage = StAdspAuth;

    // Metadata buffers may be freed once TZ has authenticated both images
    releaseImage(gDtbImg);
    releaseImage(gAdspImg);

    // 9. Poll SMP2P slave-kernel for SSR ACK + ready + handover (up to 6000 ms).
    // Because UEFI lite may have previously left slave-kernel=0x6, require either:
    //   - a fresh SSR/bit transition settling on ready, OR
    //   - at least 600 ms elapsed with ready set and no fatal bit.
    uint32_t slaveVal = 0;
    bool sawTransition = false;
    bool sawReady = false;
    bool sawFatal = false;
    uint32_t lastSsrAck = p2p.ssr_acked;
    for (unsigned t = 0; t < 600u; ++t) { // 600 * 10ms = 6000ms
        if (!p2p.in) {
            if (volatile uint8_t *inItem = findSmemItem(&smem, &part, kItemIn, nullptr))
                p2p.in = reinterpret_cast<volatile uint32_t *>(inItem);
        }
        uint32_t val = 0, chg = 0;
        if (p2p.in) {
            if (qcom_smp2p_service(&p2p, "slave-kernel", &val, &chg)) {
                kickSmp2p();
                if (p2p.ssr_acked != lastSsrAck) {
                    lastSsrAck = p2p.ssr_acked;
                    gPas.ssrAcks++;
                    sawTransition = true;
                }
            }
            if (chg)
                sawTransition = true;
            slaveVal = val;
            gPas.postSlaveBits = static_cast<int32_t>(val);
            if (val & kBitFatal) {
                sawFatal = true;
                break;
            }
            if ((val & kBitHandover) && !gPas.handedOver && (sawTransition || t >= 50u)) {
                gPas.handedOver = 1u;
                if (haveRails)
                    (void)voteRails(rscLayout, lcx, lmx, 0, 0);
            }
            if ((val & kBitReady) && (sawTransition || t >= 60u)) {
                sawReady = true;
                if (gPas.handedOver || t >= 120u)
                    break;
            }
        }
        IOSleep(10);
    }

    uint64_t dtNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - tBoot, &dtNs);
    gPas.readyMs = static_cast<uint32_t>(dtNs / 1000000ULL);

    if (sawFatal || !sawReady) {
        readCrashReason(&smem);
        setFail(StReady, sawFatal ? -5 : -60,
                sawFatal ? "SMP2P_FATAL" : "SMP2P_TIMEOUT",
                gPas.crashText[0] ? gPas.crashText : "slave-kernel not ready");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdspFull, 0, 0);
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtbFull, 0, 0);
        if (haveRails && !gPas.handedOver)
            (void)voteRails(rscLayout, lcx, lmx, 0, 0);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return;
    }

    if (haveRails && !gPas.handedOver) {
        gPas.handedOver = 1u;
        (void)voteRails(rscLayout, lcx, lmx, 0, 0);
    }
    gPas.stage = StReady;

    // 10. Rebuild GLINK + deferred-intent IPCRTR + SERVLOC(0x40) + PMIC battery + AudioReach
    if (gPas.resumeCb) {
        int grc = gPas.resumeCb(gPas.cbCtx, true);
        if (grc != 0) {
            setFail(StGlinkUp, grc, "GLINK_REINIT_FAILED", "resumeCb(reinit=true)");
            __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
            return;
        }
    }

    gPas.lastErr = 0;
    strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
    snprintf(gPas.detail, sizeof(gPas.detail), "full_adsp_up readyMs=%u slave=0x%x ssrAcks=%u",
             gPas.readyMs, slaveVal, gPas.ssrAcks);
    gPas.stage = StGlinkUp;
    IOLog("[x1e-adsp-pas] *** FULL ADSP BRINGUP COMPLETE: %s ***\n", gPas.detail);
    __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
}

static inline void registerCallbacks(PauseGlinkFn pauseFn, ResumeGlinkFn resumeFn, void *ctx)
{
    gPas.pauseCb = pauseFn;
    gPas.resumeCb = resumeFn;
    gPas.cbCtx = ctx;
}

// Isolated single-step probes (10..15) so every EL2-sensitive MMIO/SCM step can be
// verified individually under hardware GWDT protection before full switchover.
static int runIsolatedStep(int step)
{
    if (!mapBaseWindows()) {
        setFail(StSurveyed, -12, "MAP_FAILED", "mapBaseWindows");
        return ENOMEM;
    }
    QcomSmem smem = { gSmemW.va, kSmemSize };
    QcomSmemPartition part{};
    char fwDir[96], path[160];
    getFwDir(fwDir, sizeof(fwDir));

    if (step == 10) {
        // Step 10: Check SMP2P item 429 without touching TCSR mutex if already present
        if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) != 0) {
            setFail(StSmp2p, -2, "SMEM_NO_PART", "step10");
            return ENODEV;
        }
        volatile uint8_t *outItem = findSmemItem(&smem, &part, kItemOut, nullptr);
        uint32_t magic = outItem ? reinterpret_cast<volatile uint32_t *>(outItem)[0] : 0u;
        uint32_t ver   = outItem ? reinterpret_cast<volatile uint32_t *>(outItem)[1] : 0u;
        uint32_t flags = outItem ? reinterpret_cast<volatile uint32_t *>(outItem)[4] : 0u;
        snprintf(gPas.detail, sizeof(gPas.detail), "step10_smp2p out=%d magic=0x%x ver=0x%x flags=0x%x",
                 outItem != nullptr ? 1 : 0, magic, ver, flags);
        strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
        gPas.stage = StSmp2p;
        gPas.lastErr = 0;
        return 0;
    }
    if (step == 11) {
        // Step 11: Test AOSS QMP load_state "adsp" on (0x0C300000)
        QcomQmp qmp{};
        qcom_qmp_init(&qmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), kAossSize, kickAop, nullptr);
        for (unsigned t = 0; t < 200u && qcom_qmp_step(&qmp) > 0 && qmp.state != QcomQmpOpen; ++t)
            IOSleep(5);
        int sendRc = -99;
        if (qmp.state == QcomQmpOpen) {
            sendRc = qcom_qmp_send(&qmp, "{class: image, res: load_state, name: adsp, val: on}");
            if (sendRc == QcomQmpSending) {
                for (unsigned t = 0; t < 200u && qcom_qmp_step(&qmp) != QcomQmpOpen; ++t)
                    IOSleep(5);
                if (qmp.state != QcomQmpOpen)
                    qcom_qmp_abandon(&qmp);
            }
        }
        snprintf(gPas.detail, sizeof(gPas.detail), "step11_qmp state=%d sendRc=%d", qmp.state, sendRc);
        strlcpy(gPas.errClass, qmp.state == QcomQmpOpen ? "OK" : "QMP_WARN", sizeof(gPas.errClass));
        gPas.stage = StQmp;
        gPas.lastErr = 0;
        return 0;
    }
    if (step == 12) {
        // Step 12: Test APPS RSC DRV-2 (0x17520000) lcx/lmx proxy vote
        const QcomRscLayout layout = qcom_rsc_layout(gRscW.rd32(0));
        QcomRpmhResource lcx{}, lmx{};
        uint32_t lcxIdx = 0, lmxIdx = 0;
        if (!lookupRails(&lcx, &lmx, &lcxIdx, &lmxIdx)) {
            setFail(StRails, -2, "CMDDB_FAIL", "step12 lookupRails");
            return ENOENT;
        }
        int vrc = voteRails(layout, lcx, lmx, lcxIdx, lmxIdx);
        IOSleep(20);
        (void)voteRails(layout, lcx, lmx, 0, 0);
        snprintf(gPas.detail, sizeof(gPas.detail), "step12_rsc rc=%d voteDone=%u lcx=%u lmx=%u",
                 vrc, gPas.voteDone, lcxIdx, lmxIdx);
        strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
        gPas.stage = StRails;
        gPas.lastErr = 0;
        return 0;
    }
    if (step == 13) {
        // Step 13: Test DTB (PAS 36 -> 0x8B800000) INIT_IMAGE + MEM_SETUP + loadSegments ONLY
        snprintf(path, sizeof(path), "%s/adsp_dtbs.elf", fwDir);
        int rc = openAndParseImage(gDtbImg, path);
        if (rc != 0) { setFail(StDtbLoad, rc, "FW_MISSING", path); return rc; }
        ScmRet sr{};
        rc = authenticateHeader(gDtbImg, kPasDtbFull, kDtbBase, &sr);
        if (rc != 0) {
            setFail(StDtbLoad, rc, (sr.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED", "step13 dtb auth");
            return EIO;
        }
        rc = loadSegments(gDtbImg, kDtbBase, kDtbSize);
        if (rc != 0) { setFail(StDtbLoad, rc, "SEG_LOAD_FAILED", "step13 dtb segs"); return EIO; }
        snprintf(gPas.detail, sizeof(gPas.detail), "step13_dtb_loaded ok (PAS 36 @ 0x%llx)",
                 static_cast<unsigned long long>(kDtbBase));
        strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
        gPas.stage = StDtbLoad;
        gPas.lastErr = 0;
        return 0;
    }
    if (step == 14) {
        // Step 14: Test Main ADSP (PAS 1 -> 0x87E00000) INIT_IMAGE + MEM_SETUP + loadSegments ONLY
        snprintf(path, sizeof(path), "%s/qcadsp8380.mbn", fwDir);
        int rc = openAndParseImage(gAdspImg, path);
        if (rc != 0) { setFail(StAdspLoad, rc, "FW_MISSING", path); return rc; }
        ScmRet sr{};
        rc = authenticateHeader(gAdspImg, kPasAdspFull, kAdspBase, &sr);
        if (rc != 0) {
            setFail(StAdspLoad, rc, (sr.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED", "step14 adsp auth");
            return EIO;
        }
        rc = loadSegments(gAdspImg, kAdspBase, kAdspSize);
        if (rc != 0) { setFail(StAdspLoad, rc, "SEG_LOAD_FAILED", "step14 adsp segs"); return EIO; }
        snprintf(gPas.detail, sizeof(gPas.detail), "step14_adsp_loaded ok (PAS 1 @ 0x%llx)",
                 static_cast<unsigned long long>(kAdspBase));
        strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
        gPas.stage = StAdspLoad;
        gPas.lastErr = 0;
        return 0;
    }
    if (step == 15) {
        // Step 15: Full switchover after steps 13 & 14:
        //   1) Vote RPMh lcx.lvl & lmx.lvl HIGH so LPASS rails stay up during lite->full switch
        //   2) Pause legacy GLINK polling
        //   3) Stop UEFI lite PAS 31 -> 41
        //   4) Reset stale SMEM GLINK descriptor head/tail words (desc[0..3]=0) so old lite
        //      FIFO traffic is NOT replayed when the new full ADSP comes up
        //   5) PAS_AUTH_AND_RESET(36) -> PAS_AUTH_AND_RESET(1)
        //   6) Poll SMP2P slave-kernel & SSR_ACK; release lcx/lmx proxy vote on handover
        //   7) Rebuild GLINK + deferred-intent IPCRTR + SERVLOC + Battery + AudioReach
        const QcomRscLayout rscLayout = qcom_rsc_layout(gRscW.rd32(0));
        QcomRpmhResource lcx{}, lmx{};
        uint32_t lcxIdx = 0, lmxIdx = 0;
        const bool haveRails = lookupRails(&lcx, &lmx, &lcxIdx, &lmxIdx);
        if (haveRails)
            (void)voteRails(rscLayout, lcx, lmx, lcxIdx, lmxIdx);

        if (gPas.pauseCb) gPas.pauseCb(gPas.cbCtx);
        if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) != 0) {
            setFail(StSmp2p, -2, "SMEM_NO_PART", "step15");
            if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
            if (gPas.resumeCb) gPas.resumeCb(gPas.cbCtx, false);
            return ENODEV;
        }
        QcomSmp2p p2p{};
        if (volatile uint8_t *outItem = findSmemItem(&smem, &part, kItemOut, nullptr)) {
            volatile uint32_t *outW = reinterpret_cast<volatile uint32_t *>(outItem);
            p2p.out = outW;
            p2p.local_pid = 0;
            p2p.remote_pid = kRemotePid;
            p2p.ssr_acked = (outW[4] & QCOM_SMP2P_FLAG_RESTART_ACK) ? 1u : 0u;
        }
        if (volatile uint8_t *inItem = findSmemItem(&smem, &part, kItemIn, nullptr)) {
            p2p.in = reinterpret_cast<volatile uint32_t *>(inItem);
            uint32_t v = 0, chg = 0;
            if (p2p.out && qcom_smp2p_service(&p2p, "slave-kernel", &v, &chg))
                kickSmp2p();
        }

        IOLog("[x1e-adsp-pas] step15: stopping lite PAS 31 -> 41 (rails=%d lcx=%u lmx=%u voteDone=%u)\n",
              haveRails ? 1 : 0, lcxIdx, lmxIdx, gPas.voteDone);
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasAdspLite, 0, 0);
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasDtbLite, 0, 0);
        gPas.liteStopped = 1u;
        IOSleep(20);
        gPas.stage = StLiteStop;

        // Clear stale UEFI lite GLINK FIFO pointers (desc[0..3]) & clear stale slave-kernel bits
        if (volatile uint8_t *descItem = findSmemItem(&smem, &part, kItemGlinkDesc, nullptr)) {
            volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(descItem);
            IOLog("[x1e-adsp-pas] step15: clearing stale GLINK desc [%u,%u,%u,%u] -> [0,0,0,0]\n",
                  d[0], d[1], d[2], d[3]);
            d[0] = 0u; d[1] = 0u; d[2] = 0u; d[3] = 0u;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if (p2p.in) {
            IOLog("[x1e-adsp-pas] step15: pre-reset smpIn hdr=[%#x %#x %#x %#x flags=%#x]\n",
                  p2p.in[0], p2p.in[1], p2p.in[2], p2p.in[3], p2p.in[4]);
        }

        ScmRet rDtb = scmCall(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasDtbFull, 0, 0);
        if (!scmOk(rDtb)) {
            setFail(StDtbAuth, -3, (rDtb.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED", "step15 dtb auth_reset");
            if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
            releaseImage(gDtbImg); releaseImage(gAdspImg);
            return EIO;
        }
        gPas.stage = StDtbAuth;

        const uint64_t tBoot = mach_absolute_time();
        ScmRet rAdsp = scmCall(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasAdspFull, 0, 0);
        releaseImage(gDtbImg);
        releaseImage(gAdspImg);
        if (!scmOk(rAdsp)) {
            setFail(StAdspAuth, -3, (rAdsp.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED", "step15 adsp auth_reset");
            if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
            return EIO;
        }
        gPas.stage = StAdspAuth;

        uint32_t slaveVal = 0, lastSsrAck = p2p.ssr_acked;
        uint32_t preFlags = p2p.in ? p2p.in[4] : 0u;
        bool sawTrans = false, sawReady = false, sawFatal = false;
        gPas.handedOver = 0u;
        for (unsigned t = 0; t < 600u; ++t) {
            if (!p2p.in) {
                if (volatile uint8_t *inItem = findSmemItem(&smem, &part, kItemIn, nullptr))
                    p2p.in = reinterpret_cast<volatile uint32_t *>(inItem);
            }
            if (p2p.in && p2p.out) {
                uint32_t val = 0, chg = 0;
                if (qcom_smp2p_service(&p2p, "slave-kernel", &val, &chg)) {
                    kickSmp2p();
                    if (p2p.ssr_acked != lastSsrAck) {
                        lastSsrAck = p2p.ssr_acked;
                        gPas.ssrAcks++;
                        sawTrans = true;
                    }
                }
                if (chg || (p2p.in[4] != preFlags)) {
                    sawTrans = true;
                    preFlags = p2p.in[4];
                }
                slaveVal = val;
                gPas.postSlaveBits = static_cast<int32_t>(val);
                if (val & kBitFatal) { sawFatal = true; break; }
                if ((val & kBitHandover) && !gPas.handedOver && (sawTrans || t >= 80u)) {
                    gPas.handedOver = 1u;
                    if (haveRails) (void)voteRails(rscLayout, lcx, lmx, 0, 0);
                }
                if ((val & kBitReady) && (sawTrans || t >= 100u)) {
                    sawReady = true;
                    if (gPas.handedOver || t >= 180u) break;
                }
            }
            IOSleep(10);
        }
        if (haveRails && !gPas.handedOver) {
            gPas.handedOver = 1u;
            (void)voteRails(rscLayout, lcx, lmx, 0, 0);
        }
        if (p2p.in) {
            IOLog("[x1e-adsp-pas] step15: post-reset smpIn hdr=[%#x %#x %#x %#x flags=%#x] slave=%#x sawTrans=%d\n",
                  p2p.in[0], p2p.in[1], p2p.in[2], p2p.in[3], p2p.in[4], slaveVal, sawTrans ? 1 : 0);
        }
        uint64_t dtNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - tBoot, &dtNs);
        gPas.readyMs = static_cast<uint32_t>(dtNs / 1000000ULL);
        if (sawFatal || !sawReady) {
            readCrashReason(&smem);
            setFail(StReady, sawFatal ? -5 : -60, sawFatal ? "SMP2P_FATAL" : "SMP2P_TIMEOUT",
                    gPas.crashText[0] ? gPas.crashText : "step15 not ready");
            return EIO;
        }
        gPas.stage = StReady;
        if (gPas.resumeCb) {
            int grc = gPas.resumeCb(gPas.cbCtx, true);
            if (grc != 0) {
                setFail(StGlinkUp, grc, "GLINK_REINIT_FAILED", "step15 resumeCb");
                return grc;
            }
        }
        gPas.lastErr = 0;
        strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
        snprintf(gPas.detail, sizeof(gPas.detail), "step15_full_up readyMs=%u slave=0x%x ssrAcks=%u trans=%u",
                 gPas.readyMs, slaveVal, gPas.ssrAcks, sawTrans ? 1u : 0u);
        gPas.stage = StGlinkUp;
        return 0;
    }
    return EINVAL;
}

static inline int triggerMode(int mode)
{
    if (mode != 1 && mode != 2 && !(mode >= 10 && mode <= 15))
        return EINVAL;
    int32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gPas.running, &expected, 1, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return EBUSY;
    }
    if (mode == 1) {
        int rc = runSurveyOnly();
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return rc;
    }
    if (mode >= 10 && mode <= 15) {
        int rc = runIsolatedStep(mode);
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return rc;
    }
    // mode == 2: run verified golden sequence (1 -> 10 -> 11 -> 13 -> 14 -> 15) asynchronously
    thread_t thr = THREAD_NULL;
    kern_return_t kr = kernel_thread_start([](void *, wait_result_t) {
        thread_set_thread_name(current_thread(), "x1e-adsp-pas");
        (void)runSurveyOnly();
        const int seq[5] = { 10, 11, 13, 14, 15 };
        for (unsigned i = 0; i < 5u; ++i) {
            if (runIsolatedStep(seq[i]) != 0)
                break;
        }
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
    }, nullptr, &thr);
    if (kr != KERN_SUCCESS) {
        __atomic_store_n(&gPas.running, 0, __ATOMIC_RELEASE);
        return ENOMEM;
    }
    thread_deallocate(thr);
    return 0;
}

static inline size_t formatStatus(char *buf, size_t cap)
{
    if (!buf || cap == 0u) return 0u;
    int n = snprintf(
        buf, cap,
        "st=%d run=%d err=%d class=%s smem=0x%x preSlave=%d postSlave=%d aoss=0x%x rsc=0x%x "
        "lcx=0x%x/%u lmx=0x%x/%u voteOk=%u readyMs=%u ssrAcks=%u liteStop=%u ho=%u "
        "pasSup=[1:%lld/%#llx 36:%lld/%#llx 31:%lld/%#llx 41:%lld/%#llx] "
        "detail=\"%s\" crash=\"%s\" scm(%u):",
        static_cast<int>(__atomic_load_n(&gPas.stage, __ATOMIC_ACQUIRE)),
        static_cast<int>(__atomic_load_n(&gPas.running, __ATOMIC_ACQUIRE)),
        static_cast<int>(gPas.lastErr),
        gPas.errClass,
        gPas.smemBits,
        gPas.preSlaveBits,
        gPas.postSlaveBits,
        gPas.aossInfo,
        gPas.rscVer,
        gPas.lcxAddr, gPas.lcxLvl,
        gPas.lmxAddr, gPas.lmxLvl,
        gPas.voteDone,
        gPas.readyMs,
        gPas.ssrAcks,
        gPas.liteStopped,
        gPas.handedOver,
        static_cast<long long>(gPas.pasSupX0[0]), static_cast<unsigned long long>(gPas.pasSupX1[0]),
        static_cast<long long>(gPas.pasSupX0[1]), static_cast<unsigned long long>(gPas.pasSupX1[1]),
        static_cast<long long>(gPas.pasSupX0[2]), static_cast<unsigned long long>(gPas.pasSupX1[2]),
        static_cast<long long>(gPas.pasSupX0[3]), static_cast<unsigned long long>(gPas.pasSupX1[3]),
        gPas.detail,
        gPas.crashText,
        gPas.traceCount);
    size_t pos = (n > 0) ? (static_cast<size_t>(n) >= cap ? cap - 1u : static_cast<size_t>(n)) : 0u;
    for (uint32_t i = 0; i < gPas.traceCount && pos + 32u < cap; ++i) {
        const ScmTraceEntry &e = gPas.trace[i];
        int w = snprintf(buf + pos, cap - pos, " [c%u:p%u=%lld/%#llx]",
                         e.cmd, e.pasId, static_cast<long long>(e.x0),
                         static_cast<unsigned long long>(e.x1));
        if (w > 0) pos += static_cast<size_t>(w);
        if (pos >= cap) pos = cap - 1u;
    }
    buf[pos] = '\0';
    return pos;
}

// ---- R3-2: ADSP SMP2P outbound "sleepstate" (bit 12: 0x1000=醒, 0x0000=睡) ----
static inline int findOutEntryLocked(const volatile uint32_t *outW, const char *name)
{
    if (!outW || !name || outW[0] != QCOM_SMP2P_MAGIC)
        return -1;
    const uint32_t valid = outW[3] >> 16;
    for (uint32_t i = 0; i < valid && i < QCOM_SMP2P_MAX_ENTRIES; ++i) {
        const volatile uint32_t *ent = &outW[5u + 5u * i];
        bool match = true;
        for (unsigned j = 0; j < 16u; ++j) {
            const char c = static_cast<char>(ent[j / 4u] >> (8u * (j % 4u)));
            if (c != name[j]) { match = false; break; }
            if (!c) break;
        }
        if (match)
            return static_cast<int>(i);
    }
    return -1;
}

/* 纯只读探针：查看当前 APPS->ADSP SMP2P item 429 的全部出向条目与值 */
static inline size_t probeSmp2pOutbound(char *buf, size_t cap)
{
    if (!buf || cap == 0u) return 0u;
    if (!mapBaseWindows()) {
        int n = snprintf(buf, cap, "win=err");
        return n > 0 ? static_cast<size_t>(n) : 0u;
    }
    QcomSmem smem = { gSmemW.va, kSmemSize };
    QcomSmemPartition part{};
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) != 0) {
        int n = snprintf(buf, cap, "part=missing");
        return n > 0 ? static_cast<size_t>(n) : 0u;
    }
    volatile uint8_t *outItem = findSmemItem(&smem, &part, kItemOut, nullptr);
    if (!outItem) {
        int n = snprintf(buf, cap, "item429=missing");
        return n > 0 ? static_cast<size_t>(n) : 0u;
    }
    const volatile uint32_t *outW = reinterpret_cast<const volatile uint32_t *>(outItem);
    const uint32_t magic = outW[0];
    const uint32_t counts = outW[3];
    const uint32_t valid = (magic == QCOM_SMP2P_MAGIC) ? (counts >> 16) : 0u;
    int n = snprintf(buf, cap, "magic=%#x valid=%u", magic, valid);
    size_t pos = (n > 0) ? (static_cast<size_t>(n) >= cap ? cap - 1u : static_cast<size_t>(n)) : 0u;
    for (uint32_t i = 0; i < valid && i < QCOM_SMP2P_MAX_ENTRIES && pos + 36u < cap; ++i) {
        const volatile uint32_t *ent = &outW[5u + 5u * i];
        char ename[17] = {};
        for (unsigned j = 0; j < 16u; ++j)
            ename[j] = static_cast<char>(ent[j / 4u] >> (8u * (j % 4u)));
        ename[16] = '\0';
        int w = snprintf(buf + pos, cap - pos, " [%u:%s=%#x]", i, ename, ent[4]);
        if (w > 0) pos += static_cast<size_t>(w);
        if (pos >= cap) pos = cap - 1u;
    }
    buf[pos] = '\0';
    return pos;
}

/* 写入 ADSP SMP2P "sleepstate" (bit 12): awake=true -> 0x1000, awake=false -> 0x0000 */
static inline int setSmp2pSleepState(bool awake, int32_t *outIdx, uint32_t *outVal)
{
    if (outIdx) *outIdx = -1;
    if (outVal) *outVal = 0u;
    if (!mapBaseWindows())
        return -ENODEV;
    QcomSmem smem = { gSmemW.va, kSmemSize };
    QcomSmemPartition part{};
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) != 0)
        return -ENOENT;
    volatile uint8_t *outItem = findSmemItem(&smem, &part, kItemOut, nullptr);
    if (!outItem)
        return -ENOENT;
    volatile uint32_t *outW = reinterpret_cast<volatile uint32_t *>(outItem);
    if (outW[0] != QCOM_SMP2P_MAGIC)
        return -EIO;

    QcomSmp2p p2p{};
    p2p.out = outW;
    p2p.local_pid = 0;
    p2p.remote_pid = kRemotePid;

    int idx = findOutEntryLocked(outW, "sleepstate");
    bool added = false;
    if (idx < 0) {
        idx = qcom_smp2p_add_entry(&p2p, "sleepstate");
        if (idx < 0)
            return -ENOSPC;
        added = true;
    }
    const uint32_t want = awake ? 0x1000u : 0x0000u;
    const int chg = qcom_smp2p_update(&p2p, idx, 0xFFFFFFFFu, want);
    if (added || chg)
        kickSmp2p();
    if (outIdx) *outIdx = idx;
    if (outVal) *outVal = qcom_smp2p_out_value(&p2p, idx);
    return 0;
}

} // namespace x1e_adsp_pas
