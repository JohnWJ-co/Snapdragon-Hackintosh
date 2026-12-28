/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECdspPas.h: Clean-room Qualcomm X1E80100 (Lenovo Yoga Slim 7x / 83ED) CDSP
 * (Hexagon 45 TOPS NPU, 0x32300000) PAS/SCM bring-up, SMP2P, RPMh & GLINK setup.
 *
 * Hardware constants verified against live device tree & N0 audit:
 *   - Carveout: cdsp@8b900000 (32 MiB, PAS 18), q6-cdsp-dtb@8d900000 (512 KiB, PAS 37)
 *   - SMEM Host ID: 5 (APPS=0 <-> CDSP=5)
 *   - SMP2P: in=94 (0x5e), out=432 (0x1b0), IPCC client=6 sig=2
 *   - GLINK: items desc=478, tx=479, rx=480, IPCC client=6 sig=0, channel "fastrpcglink-apps-dsp"
 *   - AOSS QMP: "{class: image, res: load_state, name: cdsp, val: on}"
 *   - RPMh rails: cx.lvl, mxc.lvl, nsp.lvl (protected by X1ERpmhLockGuard)
 *   - Firmware modes:
 *       0 = generic CDSP.HT.2.9.c1-00094 (/private/var/firmware/qcom/x1e80100/generic/{cdsp.mbn,cdsp_dtb.mbn})
 *       1 = LENOVO 83ED 00075          (/private/var/firmware/qcom/x1e80100/LENOVO/83ED/{qccdsp8380.mbn,cdsp_dtbs.elf})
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

#include "../native-display/X1EPlatformShared.h"

extern "C" {
#include "../native-display/QcomGlink.h"
#include "../native-display/QcomMdt.h"
#include "../native-display/QcomQmp.h"
#include "../native-display/QcomRpmh.h"
#include "../native-display/QcomScm.h"
#include "../native-display/QcomSmem.h"
#include "../native-display/QcomSmp2p.h"
int x1e_adsp_fw_open(const char *path, void **handle, uint64_t *size);
int x1e_adsp_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void x1e_adsp_fw_close(void *handle);
}

namespace x1e_cdsp_pas {

static constexpr uint64_t kSmemPhys     = 0xFFE00000ULL;
static constexpr uint32_t kSmemSize     = 0x00200000u;
static constexpr uint64_t kTcsrMutex    = 0x01F43000ULL; // HW mutex 3
static constexpr uint64_t kIpccPhys     = 0x00408000ULL;
static constexpr uint32_t kIpccSize     = 0x00010000u;
static constexpr uint64_t kAossPhys     = 0x0C300000ULL;
static constexpr uint32_t kAossSize     = 0x00000400u;
static constexpr uint64_t kRscDrv2Phys  = 0x17520000ULL;
static constexpr uint32_t kRscSize      = 0x00010000u;
static constexpr uint32_t kRscTcsOff    = 0x00000D00u;
static constexpr uint64_t kCmdDbPhys    = 0x81C60000ULL;
static constexpr uint32_t kCmdDbSize    = 0x00020000u;

static constexpr uint64_t kCdspBase     = 0x8B900000ULL;
static constexpr uint64_t kCdspSize     = 0x02000000ULL; // 32 MiB
static constexpr uint64_t kDtbBase      = 0x8D900000ULL;
static constexpr uint64_t kDtbSize      = 0x00080000ULL; // 512 KiB

static constexpr uint32_t kPasCdspMain  = 18u;
static constexpr uint32_t kPasCdspDtb   = 37u;

static constexpr uint16_t kRemotePid    = 5u; // SMEM host CDSP
static constexpr uint16_t kItemIn       = 94u;
static constexpr uint16_t kItemOut      = 432u;
static constexpr uint16_t kItemCrash    = 601u;
static constexpr uint16_t kItemGlinkDesc = 478u;
static constexpr uint16_t kItemGlinkTx   = 479u;
static constexpr uint16_t kItemGlinkRx   = 480u;
static constexpr uint32_t kGlinkFifoBytes = 16384u;

static constexpr uint32_t kIpccClientAop  = 0u;
static constexpr uint32_t kIpccClientCdsp = 6u;
static constexpr uint32_t kIpccSigGlink   = 0u;
static constexpr uint32_t kIpccSigSmp2p   = 2u;
static constexpr uint32_t kIpccSendOff    = 0x000Cu;
static constexpr uint32_t kIpccRecvIdOff      = 0x0010u;
static constexpr uint32_t kIpccRecvEnableOff  = 0x0014u;
static constexpr uint32_t kIpccRecvDisableOff = 0x0018u;
static constexpr uint32_t kIpccRecvClearOff   = 0x001Cu;
static constexpr uint32_t kIpccRecvNone       = 0xFFFFFFFFu;
static constexpr uint32_t kIpccSpiIntid       = 261u; // GICv3 SPI 0xe5 (229) + 32

static constexpr uint32_t kBitFatal     = 1u << 0;
static constexpr uint32_t kBitReady     = 1u << 1;
static constexpr uint32_t kBitHandover  = 1u << 2;

static constexpr const char *kFwGenericDir = "/private/var/firmware/qcom/x1e80100/generic";
static constexpr const char *kFw83edDir    = "/private/var/firmware/qcom/x1e80100/LENOVO/83ED";

enum Stage : int32_t {
    StIdle     = 0,
    StSurveyed = 1,
    StFirmware = 2,
    StSmp2p    = 3,
    StQmp      = 4,
    StRails    = 5,
    StDtbLoad  = 6,
    StMainLoad = 7,
    StDtbAuth  = 8,
    StMainAuth = 9,
    StReady    = 10,
    StGlinkUp  = 11,
};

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
        if (map) { map->release(); map = nullptr; va = nullptr; }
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

struct ScmRet {
    int64_t  x0;
    uint64_t x1;
    uint32_t resumes;
};

// On the heap: the kernel collection has little room for a native kext's __DATA.
struct GlinkMemory {
    QcomGlink glink;
    uint8_t rxStorage[1024 * 16] __attribute__((aligned(8))); // intent size * intents
};

struct PasState {
    volatile int32_t running = 0;
    volatile int32_t stage = StIdle;
    volatile int32_t lastErr = 0;
    volatile int32_t fwMode = 1; // 0=generic(00094), 1=83ED(00075) default for Lenovo OEM TZ
    char errClass[32] = "NONE";
    char detail[160] = "";
    char crashText[96] = "";

    uint32_t smemBits = 0;
    int32_t  preSlaveBits = -1;
    int32_t  postSlaveBits = -1;
    uint32_t aossInfo = 0;
    uint32_t qmpOk = 0;
    uint32_t cxAddr = 0, mxAddr = 0, nspAddr = 0;
    uint32_t co0Addr = 0, xoAddr = 0;
    uint32_t cxLvl = 0, mxLvl = 0, nspLvl = 0;
    uint32_t voteDone = 0;
    uint32_t dtbSize = 0, mainSize = 0;
    uint32_t readyMs = 0;
    uint32_t ssrAcks = 0;
    uint32_t handedOver = 0;

    int64_t  pasSupX0[2] = {}; // {18, 37}
    uint64_t pasSupX1[2] = {};

    GlinkMemory *link = nullptr; // taken once at bring-up and kept; set before glinkChanUp
    QcomGlinkChannel *frpcChan = nullptr;
    volatile bool glinkChanUp = false;
    volatile uint32_t *slaveState = nullptr;
    uint32_t restartDone = 0;
    volatile uint32_t nspBoostRefs = 0;
};

static PasState gPas{};
static Image gDtbImg{}, gMainImg{};
static Window gSmemW{}, gMutexW{}, gIpccW{}, gAossW{}, gRscW{};
static QcomRpmhResource gCx{}, gMx{}, gNsp{};
static QcomRpmhResource gCo0{}, gSh0{}, gMc0{}, gXo{};
static uint32_t gCxMax = 0, gMxMax = 0, gNspMax = 0;
static bool gRailsLookedUp = false;

static inline uint32_t ipccId(uint32_t client, uint32_t sig)
{
    return ((client & 0xFFFFu) << 16) | (sig & 0xFFFFu);
}

static inline void kickIpcc(uint32_t client, uint32_t sig)
{
    if (gIpccW.va) gIpccW.wr32(kIpccSendOff, ipccId(client, sig));
}

static inline bool channelUp()
{
    return __atomic_load_n(&gPas.glinkChanUp, __ATOMIC_ACQUIRE);
}

static inline bool ipccReady()
{
    return gIpccW.va != nullptr;
}

static inline uint32_t ipccRecvRead()
{
    return gIpccW.va ? gIpccW.rd32(kIpccRecvIdOff) : kIpccRecvNone;
}

static inline void ipccRecvClear(uint32_t id)
{
    if (gIpccW.va) gIpccW.wr32(kIpccRecvClearOff, id);
}

static inline void ipccRecvEnable(uint32_t client, uint32_t sig)
{
    if (gIpccW.va) gIpccW.wr32(kIpccRecvEnableOff, ipccId(client, sig));
}

static inline void ipccRecvDisable(uint32_t client, uint32_t sig)
{
    if (gIpccW.va) gIpccW.wr32(kIpccRecvDisableOff, ipccId(client, sig));
}

static void kickAop(void *)       { kickIpcc(kIpccClientAop, kIpccSigGlink); }
static void kickSmp2p()           { kickIpcc(kIpccClientCdsp, kIpccSigSmp2p); }
static void kickCdspGlink(void *) { kickIpcc(kIpccClientCdsp, kIpccSigGlink); }

static ScmRet scmCall(uint32_t cmd, uint32_t arginfo, uint32_t pasId, uint64_t b, uint64_t c)
{
    ScmRet r = { -1, 0, 0 };
    X1EScmLockGuard scmGuard(5u); // ownerTag 5 = CDSP PAS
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
        if (r.x0 != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    IOLog("[x1e-cdsp-pas] SCM cmd=%u pas=%u b=%#llx c=%#llx -> x0=%lld x1=%#llx\n",
          cmd, pasId, static_cast<unsigned long long>(b), static_cast<unsigned long long>(c),
          static_cast<long long>(r.x0), static_cast<unsigned long long>(r.x1));
    return r;
}

static inline bool scmOk(const ScmRet &r) { return r.x0 == 0 && r.x1 == 0; }

static void setFail(int32_t st, int32_t err, const char *cls, const char *msg)
{
    gPas.lastErr = err;
    gPas.stage = -st;
    strlcpy(gPas.errClass, cls ? cls : "ERR", sizeof(gPas.errClass));
    strlcpy(gPas.detail, msg ? msg : "", sizeof(gPas.detail));
    IOLog("[x1e-cdsp-pas] FAIL stage=%d err=%d class=%s detail=%s\n",
          st, err, gPas.errClass, gPas.detail);
}

static bool lockSmem()
{
    for (unsigned i = 0; i < 1000u; ++i) {
        gMutexW.wr32(0, 1u);
        if (gMutexW.rd32(0) == 1u) return true;
        IODelay(10);
    }
    return false;
}

static void unlockSmem() { gMutexW.wr32(0, 0u); }

static int allocSmemItem(QcomSmem *smem, QcomSmemPartition *part, uint16_t itemId, uint32_t size)
{
    if (!lockSmem()) return -16;
    const int rc = qcom_smem_alloc(smem, part, itemId, size);
    unlockSmem();
    return (rc == QcomSmemExists) ? 0 : rc;
}

static volatile uint8_t *findSmemItem(QcomSmem *smem, const QcomSmemPartition *part, uint16_t id, uint32_t *outSize)
{
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(smem, part, id, &at, &bytes) != 0) return nullptr;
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
    if (img.file) { x1e_adsp_fw_close(img.file); img.file = nullptr; }
    if (img.meta) { img.meta->release(); img.meta = nullptr; }
    img.size = 0;
}

static int openAndParseImage(Image &img, const char *path)
{
    releaseImage(img);
    int rc = x1e_adsp_fw_open(path, &img.file, &img.size);
    if (rc != 0) return rc;
    int prc = qcom_mdt_parse(&img.mdt, img.size, fwReadCb, img.file);
    if (prc != 0) {
        releaseImage(img);
        return 1000 - prc;
    }
    return 0;
}

static void getFwPaths(char *dtbPath, size_t dtbCap, char *mainPath, size_t mainCap)
{
    const int mode = __atomic_load_n(&gPas.fwMode, __ATOMIC_ACQUIRE);
    if (mode == 1) {
        snprintf(dtbPath, dtbCap, "%s/cdsp_dtbs.elf", kFw83edDir);
        snprintf(mainPath, mainCap, "%s/qccdsp8380.mbn", kFw83edDir);
    } else {
        snprintf(dtbPath, dtbCap, "%s/cdsp_dtb.mbn", kFwGenericDir);
        snprintf(mainPath, mainCap, "%s/cdsp.mbn", kFwGenericDir);
    }
}

static bool lookupRails()
{
    if (gRailsLookedUp) return true;
    Window dbW{};
    if (!dbW.open(kCmdDbPhys, kCmdDbSize)) return false;
    uint8_t *copy = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
    if (!copy) { dbW.close(); return false; }
    for (uint64_t i = 0; i < kCmdDbSize; i += 4u) {
        const uint32_t w = dbW.rd32(i);
        memcpy(copy + i, &w, 4u);
    }
    dbW.close();

    const bool ok = (qcom_cmd_db_find(copy, kCmdDbSize, "cx.lvl", &gCx) == 0 &&
                     qcom_cmd_db_find(copy, kCmdDbSize, "mxc.lvl", &gMx) == 0 &&
                     qcom_cmd_db_find(copy, kCmdDbSize, "nsp.lvl", &gNsp) == 0 &&
                     qcom_rpmh_level_index(&gCx, 0xFFFFFFFFu, &gCxMax) == 0 &&
                     qcom_rpmh_level_index(&gMx, 0xFFFFFFFFu, &gMxMax) == 0 &&
                     qcom_rpmh_level_index(&gNsp, 0xFFFFFFFFu, &gNspMax) == 0);
    (void)qcom_cmd_db_find(copy, kCmdDbSize, "CO0", &gCo0);
    (void)qcom_cmd_db_find(copy, kCmdDbSize, "SH0", &gSh0);
    (void)qcom_cmd_db_find(copy, kCmdDbSize, "MC0", &gMc0);
    (void)qcom_cmd_db_find(copy, kCmdDbSize, "xo.lvl", &gXo);
    IOFree(copy, kCmdDbSize);
    if (ok) {
        gPas.cxAddr  = gCx.address;  gPas.cxLvl  = gCxMax;
        gPas.mxAddr  = gMx.address;  gPas.mxLvl  = gMxMax;
        gPas.nspAddr = gNsp.address; gPas.nspLvl = gNspMax;
        gPas.co0Addr = gCo0.address;
        gPas.xoAddr  = gXo.address;
        gRailsLookedUp = true;
    }
    return ok;
}

static int rpmhSendLocked(const uint32_t *addrs, uint32_t *vals, unsigned count, bool *outDone = nullptr)
{
    if (!gRscW.va || count == 0u || count > 4u) return -22;
    X1ERpmhLockGuard rpmhGuard;
    // APPS RSC replaces each address's previous vote. VPU firmware stays
    // resident between sessions, even when vpuActiveCount is zero.
    if (rpmhGuard.locked && gMx.address) {
        const uint32_t floor = rpmhGuard.shared->vpuMxcFloor;
        for (unsigned i = 0; i < count; ++i) {
            if (addrs[i] == gMx.address && vals[i] < floor) {
                IOLog("[x1e-cdsp] preserve video mxc=%u on handover\n", floor);
                vals[i] = floor;
            }
        }
    }
    const QcomRscLayout layout = qcom_rsc_layout(gRscW.rd32(0));
    constexpr unsigned kTcs = 1u;
    const uint32_t irqBit = 1u << kTcs;
    QcomRpmhWrite writes[20]{};
    const unsigned n = qcom_rpmh_active_request(&layout, kTcs, addrs, vals, count, writes, 20u);
    if (!n) return -22;

    const uint32_t irqEn = gRscW.rd32(kRscTcsOff + 0u);
    if ((irqEn & irqBit) == 0u) gRscW.wr32(kRscTcsOff + 0u, irqEn | irqBit);
    gRscW.wr32(kRscTcsOff + layout.irq_clear, irqBit);
    for (unsigned i = 0; i < n; ++i)
        gRscW.wr32(kRscTcsOff + writes[i].offset, writes[i].value);

    bool done = false;
    for (unsigned t = 0; t < 200u; ++t) {
        if (gRscW.rd32(kRscTcsOff + layout.irq_status) & irqBit) { done = true; break; }
        IODelay(200);
    }
    const unsigned m = qcom_rpmh_finish(&layout, kTcs, writes, 20u);
    for (unsigned i = 0; i < m; ++i)
        gRscW.wr32(kRscTcsOff + writes[i].offset, writes[i].value);
    if (outDone) *outDone = done;
    return 0;
}

static int voteRails(uint32_t cxLvl, uint32_t mxLvl, uint32_t nspLvl)
{
    if (!gRscW.va || !lookupRails()) return -2;
    const uint32_t addrs[3] = { gCx.address, gMx.address, gNsp.address };
    uint32_t vals[3] = { cxLvl, mxLvl, nspLvl };
    bool done = false;
    const int rc = rpmhSendLocked(addrs, vals, 3u, &done);
    gPas.voteDone = done ? 1u : 0u;
    return rc;
}

static void releaseCdspProxyRails()
{
    // MXC is an APPS-wide vote, shared with VPU33 and scanout.
    // The original CDSP proxy request and VPU both request the same MXC level.
    const uint32_t addrs[2] = { gCx.address, gNsp.address };
    uint32_t vals[2] = { 0u, 0u };
    bool done = false;
    const int rc = rpmhSendLocked(addrs, vals, 2u, &done);
    gPas.voteDone = done ? 1u : 0u;
    IOLog("[x1e-cdsp] CDSP proxy release retained shared MXC rc=%d done=%u\n", rc, gPas.voteDone);
}

static void voteBusAndXo(bool enable)
{
    if (!gRscW.va || !lookupRails()) return;
    uint32_t addrs[4]{};
    uint32_t vals[4]{};
    unsigned cnt = 0u;
    if (enable) {
        if (gCo0.address) { addrs[cnt] = gCo0.address; vals[cnt++] = 0x6FFFFFFFu; }
        if (gSh0.address) { addrs[cnt] = gSh0.address; vals[cnt++] = 0x6FFFFFFFu; }
        if (gMc0.address) { addrs[cnt] = gMc0.address; vals[cnt++] = 0x6FFFFFFFu; }
        if (gXo.address)  { addrs[cnt] = gXo.address;  vals[cnt++] = 3u; }
    } else {
        if (gCo0.address) { addrs[cnt] = gCo0.address; vals[cnt++] = 0x40000000u; }
        if (gXo.address)  { addrs[cnt] = gXo.address;  vals[cnt++] = 0u; }
    }
    if (cnt > 0u) (void)rpmhSendLocked(addrs, vals, cnt);
}

static inline void voteNspPerf(bool enable, uint32_t level)
{
    if (!gRscW.va || !lookupRails()) return;
    uint32_t addrs[2]{};
    uint32_t vals[2]{};
    unsigned cnt = 0u;
    const uint32_t nspVal = enable ? ((level > 0u && level <= gNspMax) ? level : gNspMax) : 0u;
    if (gNsp.address) { addrs[cnt] = gNsp.address; vals[cnt++] = nspVal; }
    if (gCo0.address) { addrs[cnt] = gCo0.address; vals[cnt++] = enable ? 0x6FFFFFFFu : 0x40000000u; }
    if (cnt > 0u) (void)rpmhSendLocked(addrs, vals, cnt);
}

static inline void mmioWriteSafe(volatile uint8_t *dst, const uint8_t *src, size_t n)
{
    size_t i = 0;
    while (i < n && ((reinterpret_cast<uintptr_t>(dst + i) & 7u) != 0u)) { dst[i] = src[i]; i++; }
    while (i + 8u <= n) {
        uint64_t v = 0; memcpy(&v, src + i, 8u);
        *reinterpret_cast<volatile uint64_t *>(dst + i) = v;
        i += 8u;
    }
    while (i < n) { dst[i] = src[i]; i++; }
}

static inline void mmioZeroSafe(volatile uint8_t *dst, size_t n)
{
    size_t i = 0;
    while (i < n && ((reinterpret_cast<uintptr_t>(dst + i) & 7u) != 0u)) { dst[i] = 0; i++; }
    while (i + 8u <= n) { *reinterpret_cast<volatile uint64_t *>(dst + i) = 0ULL; i += 8u; }
    while (i < n) { dst[i] = 0; i++; }
}

static int authenticateHeader(Image &img, uint32_t pasId, uint64_t base, ScmRet *outRet)
{
    const uint64_t rawBytes = qcom_mdt_metadata_size(&img.mdt);
    if (rawBytes == 0u || rawBytes > 256u * 1024u) return -5;
    const uint64_t bytes = (rawBytes + 0xFFFu) & ~0xFFFULL;
    if (img.meta) { img.meta->release(); img.meta = nullptr; }
    img.meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        bytes, 0x000000FFFFFFF000ULL);
    if (!img.meta || img.meta->prepare(kIODirectionInOut) != kIOReturnSuccess) return -12;
    IOMemoryMap *ncMap = img.meta->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!ncMap) return -12;
    uint8_t *tmp = static_cast<uint8_t *>(IOMalloc(static_cast<size_t>(rawBytes)));
    if (!tmp) { ncMap->release(); return -12; }
    if (qcom_mdt_metadata(&img.mdt, fwReadCb, img.file, tmp, rawBytes) != 0) {
        IOFree(tmp, static_cast<size_t>(rawBytes)); ncMap->release(); return -5;
    }
    volatile uint8_t *ncDst = reinterpret_cast<volatile uint8_t *>(ncMap->getVirtualAddress());
    mmioZeroSafe(ncDst, static_cast<size_t>(bytes));
    mmioWriteSafe(ncDst, tmp, static_cast<size_t>(rawBytes));
    __asm__ volatile("dsb sy" ::: "memory");
    IOFree(tmp, static_cast<size_t>(rawBytes));
    ncMap->release();

    IOByteCount segLen = 0;
    const uint64_t phys = img.meta->getPhysicalSegment(0, &segLen);
    if (!phys || segLen < rawBytes) return -12;

    ScmRet r = scmCall(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), pasId, phys, 0);
    if (outRet) *outRet = r;
    if (!scmOk(r)) return -1;
    if (img.mdt.relocatable) {
        ScmRet mr = scmCall(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0),
                            pasId, base, qcom_mdt_span(&img.mdt));
        if (outRet) *outRet = mr;
        if (!scmOk(mr)) return -2;
    }
    return 0;
}

static int loadSegments(Image &img, uint64_t base, uint64_t size)
{
    Window region{};
    if (!region.open(base, size, kIOMapWriteCombineCache)) return -12;
    constexpr size_t kChunk = 256u * 1024u;
    uint8_t *bounce = static_cast<uint8_t *>(IOMalloc(kChunk));
    int rc = bounce ? 0 : -12;
    for (unsigned i = 0; !rc && i < img.mdt.count; ++i) {
        const QcomMdtSegment &s = img.mdt.segment[i];
        if (!s.load) continue;
        uint64_t at = 0;
        if (qcom_mdt_place(&img.mdt, i, base, size, &at) != 0) { rc = -7; break; }
        volatile uint8_t *to = region.va + at;
        for (uint64_t done = 0; !rc && done < s.file_size;) {
            const size_t n = (s.file_size - done < kChunk) ? static_cast<size_t>(s.file_size - done) : kChunk;
            if (x1e_adsp_fw_read(img.file, s.file_offset + done, bounce, n) != 0) { rc = -5; break; }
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

static int runSurveyOnly()
{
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
                if (idx >= 0) gPas.preSlaveBits = static_cast<int32_t>(qcom_smp2p_in_value(&view, idx));
            }
        }
    }
    readCrashReason(&smem);
    gPas.aossInfo = (gAossW.rd32(0) == 0x4D41494Cu) ? 1u : 0u;
    (void)lookupRails();

    const uint32_t pasIds[2] = { kPasCdspMain, kPasCdspDtb };
    for (unsigned i = 0; i < 2u; ++i) {
        ScmRet r = scmCall(QCOM_SCM_PAS_IS_SUPPORTED, qcom_scm_args(1, QCOM_SCM_VAL, 0, 0), pasIds[i], 0, 0);
        gPas.pasSupX0[i] = r.x0;
        gPas.pasSupX1[i] = r.x1;
    }

    char dtbPath[160], mainPath[160];
    getFwPaths(dtbPath, sizeof(dtbPath), mainPath, sizeof(mainPath));
    int rcDtb = openAndParseImage(gDtbImg, dtbPath);
    int rcMain = openAndParseImage(gMainImg, mainPath);
    gPas.dtbSize = rcDtb == 0 ? static_cast<uint32_t>(gDtbImg.size) : 0u;
    gPas.mainSize = rcMain == 0 ? static_cast<uint32_t>(gMainImg.size) : 0u;
    releaseImage(gDtbImg);
    releaseImage(gMainImg);

    if (rcDtb != 0 || rcMain != 0) {
        snprintf(gPas.detail, sizeof(gPas.detail), "fw_missing dtb=%d main=%d", rcDtb, rcMain);
        strlcpy(gPas.errClass, "FW_MISSING", sizeof(gPas.errClass));
        gPas.lastErr = rcDtb ? rcDtb : rcMain;
    } else {
        snprintf(gPas.detail, sizeof(gPas.detail), "survey_ok mode=%d dtb=%uB main=%uB smem=0x%x",
                 gPas.fwMode, gPas.dtbSize, gPas.mainSize, gPas.smemBits);
        strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
        gPas.lastErr = 0;
    }
    gPas.stage = StSurveyed;
    IOLog("[x1e-cdsp-pas] %s\n", gPas.detail);
    return 0;
}

static bool sendQmpLoadState(bool on)
{
    if (!gAossW.va) return false;
    QcomQmp qmp{};
    qcom_qmp_init(&qmp, reinterpret_cast<volatile uint32_t *>(gAossW.va), kAossSize, kickAop, nullptr);
    for (unsigned t = 0; t < 200u && qcom_qmp_step(&qmp) > 0 && qmp.state != QcomQmpOpen; ++t) IOSleep(5);
    bool sentOk = false;
    if (qmp.state == QcomQmpOpen) {
        const char *msg = on ? "{class: image, res: load_state, name: cdsp, val: on}"
                             : "{class: image, res: load_state, name: cdsp, val: off}";
        if (qcom_qmp_send(&qmp, msg) == QcomQmpSending) {
            for (unsigned t = 0; t < 200u && qcom_qmp_step(&qmp) != QcomQmpOpen; ++t) IOSleep(5);
            if (qmp.state == QcomQmpOpen) sentOk = true;
            else qcom_qmp_abandon(&qmp);
        }
    }
    return sentOk;
}

static int bringupSync(const QcomGlinkClient *glinkClient, void *clientCtx)
{
    if (gPas.stage == StGlinkUp) return 0;
    (void)runSurveyOnly();

    char dtbPath[160], mainPath[160];
    getFwPaths(dtbPath, sizeof(dtbPath), mainPath, sizeof(mainPath));
    int rc = openAndParseImage(gDtbImg, dtbPath);
    if (rc != 0) { setFail(StFirmware, rc, "FW_MISSING", dtbPath); return rc; }
    rc = openAndParseImage(gMainImg, mainPath);
    if (rc != 0) { releaseImage(gDtbImg); setFail(StFirmware, rc, "FW_MISSING", mainPath); return rc; }
    gPas.stage = StFirmware;

    QcomSmem smem = { gSmemW.va, kSmemSize };
    QcomSmemPartition part{};
    if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kRemotePid, &part) != 0) {
        releaseImage(gDtbImg); releaseImage(gMainImg);
        setFail(StSmp2p, -2, "SMEM_NO_PART", "APPS-CDSP SMEM partition missing");
        return ENODEV;
    }

    // Setup SMP2P out (432) and GLINK SMEM FIFOs (478 desc, 479 tx) if not already allocated
    rc = allocSmemItem(&smem, &part, kItemOut, QCOM_SMP2P_ITEM_BYTES);
    volatile uint8_t *outItem = findSmemItem(&smem, &part, kItemOut, nullptr);
    if (rc != 0 || !outItem) {
        releaseImage(gDtbImg); releaseImage(gMainImg);
        setFail(StSmp2p, rc ? rc : -2, "SMP2P_ALLOC", "item 432");
        return EIO;
    }
    (void)allocSmemItem(&smem, &part, kItemGlinkDesc, 16u);
    (void)allocSmemItem(&smem, &part, kItemGlinkTx, kGlinkFifoBytes);
    if (volatile uint8_t *descItem = findSmemItem(&smem, &part, kItemGlinkDesc, nullptr)) {
        volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(descItem);
        d[0] = 0u; d[1] = 0u; d[2] = 0u; d[3] = 0u;
        __asm__ volatile("dsb sy" ::: "memory");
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
    kickSmp2p();
    gPas.stage = StSmp2p;

    // 1. Vote CO0/SH0/MC0 + xo.lvl, send AOSS QMP cdsp=on, and vote cx/mxc/nsp proxy rails HIGH
    voteBusAndXo(true);
    gPas.qmpOk = sendQmpLoadState(true) ? 1u : 0u;
    gPas.stage = StQmp;

    const bool haveRails = (voteRails(gCxMax, gMxMax, gNspMax) == 0);
    gPas.stage = StRails;

    // 2. DTB (PAS 37): init_image -> load_segments -> auth_and_reset BEFORE Main PAS 18 (upstream qcom_pas_start)
    ScmRet scmR{};
    rc = authenticateHeader(gDtbImg, kPasCdspDtb, kDtbBase, &scmR);
    if (rc != 0) {
        setFail(StDtbLoad, rc, (scmR.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED", "CDSP DTB PAS 37 init failed");
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    if ((rc = loadSegments(gDtbImg, kDtbBase, kDtbSize)) != 0) {
        setFail(StDtbLoad, rc, "SEG_LOAD_FAILED", "CDSP DTB segs");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasCdspDtb, 0, 0);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    gPas.stage = StDtbLoad;

    ScmRet rDtb = scmCall(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasCdspDtb, 0, 0);
    if (!scmOk(rDtb)) {
        setFail(StDtbAuth, -3, "PAS_AUTH_FAILED", "CDSP DTB PAS 37 auth_and_reset failed");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasCdspDtb, 0, 0);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    gPas.stage = StDtbAuth;

    // 3. Main (PAS 18): init_image -> load_segments -> auth_and_reset
    rc = authenticateHeader(gMainImg, kPasCdspMain, kCdspBase, &scmR);
    if (rc != 0) {
        setFail(StMainLoad, rc, (scmR.x0 == -2) ? "PAS_NOT_SUPPORTED" : "PAS_AUTH_FAILED", "CDSP Main PAS 18 init failed");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasCdspDtb, 0, 0);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    if ((rc = loadSegments(gMainImg, kCdspBase, kCdspSize)) != 0) {
        setFail(StMainLoad, rc, "SEG_LOAD_FAILED", "CDSP Main segs");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasCdspMain, 0, 0);
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasCdspDtb, 0, 0);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        releaseImage(gDtbImg); releaseImage(gMainImg);
        return EIO;
    }
    gPas.stage = StMainLoad;

    const uint64_t tBoot = mach_absolute_time();
    ScmRet rMain = scmCall(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0), kPasCdspMain, 0, 0);
    releaseImage(gDtbImg); releaseImage(gMainImg);
    if (!scmOk(rMain)) {
        setFail(StMainAuth, -3, "PAS_AUTH_FAILED", "CDSP Main PAS 18 auth_and_reset failed");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasCdspDtb, 0, 0);
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
        (void)sendQmpLoadState(false);
        return EIO;
    }
    gPas.stage = StMainAuth;

    uint32_t slaveVal = 0;
    bool sawReady = false, sawFatal = false;
    uint32_t lastSsrAck = p2p.ssr_acked;
    for (unsigned t = 0; t < 600u; ++t) {
        if (!p2p.in) {
            if (volatile uint8_t *inItem = findSmemItem(&smem, &part, kItemIn, nullptr))
                p2p.in = reinterpret_cast<volatile uint32_t *>(inItem);
        }
        if (p2p.in) {
            uint32_t val = 0, chg = 0;
            if (qcom_smp2p_service(&p2p, "slave-kernel", &val, &chg)) {
                kickSmp2p();
                if (p2p.ssr_acked != lastSsrAck) { lastSsrAck = p2p.ssr_acked; gPas.ssrAcks++; }
            }
            slaveVal = val;
            gPas.postSlaveBits = static_cast<int32_t>(val);
            if (val & kBitFatal) { sawFatal = true; break; }
            if ((val & kBitHandover) && !gPas.handedOver) {
                gPas.handedOver = 1u;
                if (haveRails) releaseCdspProxyRails();
                voteBusAndXo(false);
            }
            if (val & kBitReady) {
                sawReady = true;
                if (gPas.handedOver || t >= 50u) break;
            }
        }
        IOSleep(10);
    }
    if (!gPas.handedOver) {
        gPas.handedOver = 1u;
        if (haveRails) releaseCdspProxyRails();
        voteBusAndXo(false);
    }

    uint64_t dtNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - tBoot, &dtNs);
    gPas.readyMs = static_cast<uint32_t>(dtNs / 1000000ULL);
    if (sawFatal || !sawReady) {
        readCrashReason(&smem);
        setFail(StReady, sawFatal ? -5 : -60, sawFatal ? "SMP2P_FATAL" : "SMP2P_TIMEOUT",
                gPas.crashText[0] ? gPas.crashText : "CDSP slave-kernel not ready");
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasCdspMain, 0, 0);
        (void)scmCall(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0), kPasCdspDtb, 0, 0);
        (void)sendQmpLoadState(false);
        return EIO;
    }
    // Retain the negotiated SMEM view, never a cached ready bit.
    gPas.slaveState = p2p.in;
    gPas.restartDone = p2p.in[4] & QCOM_SMP2P_FLAG_RESTART_DONE;
    gPas.stage = StReady;

    // Bind GLINK APPS(0) <-> CDSP(5) FIFOs (wait up to 1s for CDSP to allocate rx item 480 if missing)
    uint32_t descSz = 0, txSz = 0, rxSz = 0;
    volatile uint8_t *gDesc = findSmemItem(&smem, &part, kItemGlinkDesc, &descSz);
    volatile uint8_t *gTx   = findSmemItem(&smem, &part, kItemGlinkTx, &txSz);
    volatile uint8_t *gRx   = nullptr;
    for (unsigned t = 0; t < 100u; ++t) {
        gRx = findSmemItem(&smem, &part, kItemGlinkRx, &rxSz);
        if (gRx) break;
        IOSleep(10);
    }
    if (!gDesc || !gTx || descSz < 16u) {
        setFail(StGlinkUp, -2, "GLINK_NO_FIFO", "item 478/479 missing");
        return ENODEV;
    }
    volatile uint32_t *desc = reinterpret_cast<volatile uint32_t *>(gDesc);
    QcomGlinkFifo txFifo = { &desc[1], &desc[0], gTx, txSz };
    QcomGlinkFifo rxFifo = { &desc[3], &desc[2], gRx, gRx ? rxSz : 0u };
    if (!gPas.link) gPas.link = static_cast<GlinkMemory *>(IOMallocZero(sizeof(GlinkMemory)));
    if (!gPas.link) {
        setFail(StGlinkUp, -12, "GLINK_NO_MEM", "link state");
        return ENOMEM;
    }
    qcom_glink_init(&gPas.link->glink, txFifo, rxFifo, kickCdspGlink, nullptr);
    gPas.frpcChan = qcom_glink_channel(&gPas.link->glink, "fastrpcglink-apps-dsp", 1024u, 16u,
                                       gPas.link->rxStorage, glinkClient, clientCtx, 1);
    if (!gPas.frpcChan) {
        setFail(StGlinkUp, -12, "GLINK_CHAN_FAIL", "fastrpcglink-apps-dsp");
        return ENOMEM;
    }

    for (unsigned t = 0; t < 300u; ++t) {
        if (!gRx) {
            gRx = findSmemItem(&smem, &part, kItemGlinkRx, &rxSz);
            if (gRx) qcom_glink_set_rx(&gPas.link->glink, gRx, rxSz);
        }
        while (qcom_glink_poll(&gPas.link->glink) > 0) {}
        if (channelUp()) break;
        IOSleep(10);
    }
    if (!channelUp()) {
        setFail(StGlinkUp, -60, "GLINK_OPEN_TIMEOUT", "fastrpcglink-apps-dsp not UP");
        return ETIMEDOUT;
    }

    gPas.lastErr = 0;
    strlcpy(gPas.errClass, "OK", sizeof(gPas.errClass));
    snprintf(gPas.detail, sizeof(gPas.detail), "cdsp_up mode=%d readyMs=%u slave=0x%x rx=%uB",
             gPas.fwMode, gPas.readyMs, slaveVal, rxSz);
    gPas.stage = StGlinkUp;
    IOLog("[x1e-cdsp-pas] *** CDSP BRINGUP COMPLETE: %s ***\n", gPas.detail);
    return 0;
}

static bool slaveReady()
{
    QcomSmp2p view{};
    view.in = gPas.slaveState;
    if (!view.in || qcom_smp2p_check_in(view.in, 0, kRemotePid) != 0 ||
        (view.in[4] & QCOM_SMP2P_FLAG_RESTART_DONE) != gPas.restartDone) return false;
    const int index = qcom_smp2p_find_in(&view, "slave-kernel");
    if (index < 0) return false;
    const uint32_t value = qcom_smp2p_in_value(&view, index);
    return (value & (kBitFatal | kBitReady)) == kBitReady;
}

static inline size_t formatStatus(char *buf, size_t cap)
{
    if (!buf || cap == 0u) return 0u;
    int n = snprintf(
        buf, cap,
        "st=%d run=%d err=%d fw=%d class=%s smem=0x%x preSlave=%d postSlave=%d aoss=0x%x qmpOk=%u "
        "co0=0x%x xo=0x%x cx=0x%x/%u mx=0x%x/%u nsp=0x%x/%u voteOk=%u readyMs=%u ho=%u glinkUp=%d "
        "pasSup=[18:%lld/%#llx 37:%lld/%#llx] detail=\"%s\" crash=\"%s\"",
        static_cast<int>(__atomic_load_n(&gPas.stage, __ATOMIC_ACQUIRE)),
        static_cast<int>(__atomic_load_n(&gPas.running, __ATOMIC_ACQUIRE)),
        static_cast<int>(gPas.lastErr),
        static_cast<int>(gPas.fwMode),
        gPas.errClass,
        gPas.smemBits,
        gPas.preSlaveBits,
        gPas.postSlaveBits,
        gPas.aossInfo,
        gPas.qmpOk,
        gPas.co0Addr, gPas.xoAddr,
        gPas.cxAddr, gPas.cxLvl,
        gPas.mxAddr, gPas.mxLvl,
        gPas.nspAddr, gPas.nspLvl,
        gPas.voteDone,
        gPas.readyMs,
        gPas.handedOver,
        channelUp() ? 1 : 0,
        static_cast<long long>(gPas.pasSupX0[0]), static_cast<unsigned long long>(gPas.pasSupX1[0]),
        static_cast<long long>(gPas.pasSupX0[1]), static_cast<unsigned long long>(gPas.pasSupX1[1]),
        gPas.detail,
        gPas.crashText);
    if (n < 0) { buf[0] = '\0'; return 0u; }
    return static_cast<size_t>(n) >= cap ? cap - 1u : static_cast<size_t>(n);
}

} // namespace x1e_cdsp_pas
