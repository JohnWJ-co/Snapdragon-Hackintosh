// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAdrenoService.cpp: Clean-room IOKit service (`NativeAdrenoGpuPublished`) and
// user client implementing NativeAdrenoABI v2 (MIT NativeAdrenoABI.h) for
// Mesa Turnip Darwin KMD on Qualcomm X1E80100 Adreno X1-85 (0x43050c01).

#include "X1EAdrenoService.h"
#include "X1EAdrenoCp.h"
#include "X1EAdrenoGmu.h"
#include "X1EAdrenoPreempt.h"
#include "NativeAdrenoABI.h"
#include "X1EHandleIndex.h"
#include "X1EPlatformShared.h"
#include "X1EScanoutUbwc.h"
#include "X1ESurfaceFence.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <sys/sysctl.h>
#include "X1ERingDeps.h"

extern "C" boolean_t PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);

namespace {

static constexpr uint32_t kMaxClientBos = 8192u;
static_assert(X1EHandleIndex::kCapacity >= 2u * kMaxClientBos, "BO index load factor");
static_assert((X1EHandleIndex::kCapacity & X1EHandleIndex::kMask) == 0, "power of two");
static constexpr uint64_t kMaxBoBytes       = 1024ULL * 1024ULL * 1024ULL;
static constexpr uint64_t kMaxBoBytesBigVa  = 2048ULL * 1024ULL * 1024ULL; // When x1e-gpu-va-gib >= 6 (32 GiB UMA)
// Per-client GPU VA slice (2026-12-04): was a fixed 1 GiB. At native 2944x1840 every full-screen surface is ~21.7 MB and
// the lock-screen Aerial frames are 4K x420 (27.7 MB, imported twice: luma + chroma views), so WindowServer ran out of VA
// (`VaSpaceExhausted` in NativeAdrenoMetalV2) and the wallpaper layer went black. Boot-arg `x1e-gpu-va-gib=1..7`,
// default 4; slices are 1..64 * size, so 7 GiB still ends below the 512 GiB TTBR0 window (65 * 7 = 455 GiB).
static constexpr uint64_t kGiB          = 0x40000000ULL;
static uint64_t           gSliceBytes   = 0;
static constexpr uint32_t kMaxSlices    = 64u;
static uint64_t           gSliceBitmap  = 0ULL;
static IOLock            *gSliceLock    = nullptr;
static uint64_t           gNextClientId = 1ULL;
static uint32_t           gPriorityLogs = 0u;

// Lightweight periodic GPU perf telemetry (logged at most once every 5 seconds)
static uint64_t gPerfLastLogAbs = 0;
static uint64_t gRawReserve = 0, gRawAllocErrors = 0, gRawInvalid = 0;
static uint64_t gPerfSubmits    = 0;
static uint64_t gPerfWaits      = 0;
static uint64_t gPerfWaitNs     = 0;
static uint64_t gPerfWaitMaxNs  = 0;
static uint64_t gPerfMaps       = 0;
static uint64_t gPerfMapNs      = 0;
static uint64_t gPerfImports    = 0;
static uint64_t gPerfAllocs     = 0;
static uint64_t gPerfManifestSubmits = 0;
static uint64_t gPerfManifestFlexSubmits = 0;
static uint64_t gPerfManifestTooMany = 0;      // submissions whose access list was cut short
static uint64_t gPerfManifestUnresolved = 0;   // submissions with an import the plugin could not resolve
static uint64_t gPerfStatusPageMaps  = 0;
// Activity Monitor / IOAccelerator PerformanceStatistics counters
static uint64_t gLiveAllocBytes = 0;
static volatile uint64_t gContig2mLiveBytes = 0;
static constexpr uint64_t kContig2mCapBytes = 1024ULL * 1024ULL * 1024ULL;
static volatile int32_t gX1EGpuContig2mAlloc = 0; // Route 2: default off to prevent synchronous 2M scan stalls

// F0-1 (2026-12-04): scanout write watch, counters only. The display reports the first physical page of the buffer it
// flipped to (`newPa`) and, until that flip latches, of the buffer still on screen (`oldPa`). Every manifest write whose
// first page matches is counted:
//   newWrites: the buffer was written after it was handed to the DPU -> it went on screen before its composite was
//              submitted (flip-before-write; the delay histogram tells "late composite" from "drawn into front buffer");
//   oldWrites: the buffer still being scanned was written before the new flip latched (write-while-scanned).
// `knownFlips` counts flips whose buffer had been written by a manifest before; knownFlips << flips means the page
// matching does not see WindowServer's render target and the other counters are meaningless.
struct ScanWatch {
    uint64_t newPa, oldPa, newMarkAbs;
    uint64_t flips, knownFlips, latches;
    uint64_t newWrites, oldWrites;
    uint64_t newHist[4];   // flip -> write delay: < 2 ms, < 8 ms, < 17 ms, >= 17 ms
    uint64_t newMaxNs;
    uint64_t oldHist[4];   // F0-1b: new flip -> write to the old buffer, same buckets
};
static ScanWatch     gScan{};
static uint64_t      gScanLogged[2];
static uint64_t      gScanRecentPa[32];
static uint32_t      gScanRecentIdx = 0;
static IOSimpleLock *gScanLock = nullptr;
static x1e_gpu::SurfaceFenceTable gSurfFence{};
static x1e_gpu::ScanoutUbwcTable gScanoutUbwc{};
static IOLock *gScanoutUbwcLock = nullptr;

static void unbindScanoutUbwcByHandle(uint64_t clientId, uint64_t boHandle)
{
    if (!gScanoutUbwcLock || !clientId || !boHandle)
        return;
    void *removed[x1e_gpu::ScanoutUbwcTable::kSlots] = {};
    IOLockLock(gScanoutUbwcLock);
    const uint32_t n = gScanoutUbwc.unbindByBoHandle(clientId, boHandle, removed, x1e_gpu::ScanoutUbwcTable::kSlots);
    IOLockUnlock(gScanoutUbwcLock);
    for (uint32_t i = 0; i < n && i < x1e_gpu::ScanoutUbwcTable::kSlots; ++i) {
        if (removed[i])
            static_cast<IOMemoryDescriptor *>(removed[i])->release();
    }
}

static void unbindScanoutUbwcByClient(uint64_t clientId)
{
    if (!gScanoutUbwcLock || !clientId)
        return;
    void *removed[x1e_gpu::ScanoutUbwcTable::kSlots] = {};
    IOLockLock(gScanoutUbwcLock);
    const uint32_t n = gScanoutUbwc.unbindByClient(clientId, removed, x1e_gpu::ScanoutUbwcTable::kSlots);
    IOLockUnlock(gScanoutUbwcLock);
    for (uint32_t i = 0; i < n && i < x1e_gpu::ScanoutUbwcTable::kSlots; ++i) {
        if (removed[i])
            static_cast<IOMemoryDescriptor *>(removed[i])->release();
    }
}

static void cleanInvalidateMd(IOMemoryDescriptor *md, uint64_t bytes)
{
    if (!md || !bytes)
        return;
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (!map)
        return;
    const uint8_t *va = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    if (va) {
        const uint64_t len = (map->getLength() < bytes) ? map->getLength() : bytes;
        for (uint64_t off = 0; off < len; off += 64ULL)
            __asm__ volatile("dc civac, %0" :: "r"(va + off) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
    map->release();
}

static bool scanRecentLocked(uint64_t pa)
{
    for (uint32_t i = 0; i < 32u; i++)
        if (gScanRecentPa[i] == pa) return true;
    return false;
}

static void scanWatchMark(uint64_t pa, uint32_t mode)
{
    if (!gScanLock) return;
    IOSimpleLockLock(gScanLock);
    if (mode == 1u && pa && pa != gScan.newPa) {
        gScan.oldPa = gScan.newPa;
        gScan.newPa = pa;
        gScan.newMarkAbs = mach_absolute_time();
        gScan.flips++;
        if (scanRecentLocked(pa)) gScan.knownFlips++;
    } else if (mode == 2u && gScan.oldPa) {
        gScan.oldPa = 0;
        gScan.latches++;
    }
    IOSimpleLockUnlock(gScanLock);
}

static void scanWatchWrites(const uint64_t *pas, uint32_t n)
{
    if (!gScanLock || !n) return;
    const uint64_t now = mach_absolute_time();
    IOSimpleLockLock(gScanLock);
    for (uint32_t i = 0; i < n; i++) {
        const uint64_t pa = pas[i];
        if (!pa) continue;
        if (!scanRecentLocked(pa)) {
            gScanRecentPa[gScanRecentIdx] = pa;
            gScanRecentIdx = (gScanRecentIdx + 1u) & 31u;
        }
        if (pa == gScan.newPa) {
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(now - gScan.newMarkAbs, &ns);
            gScan.newWrites++;
            gScan.newHist[ns < 2000000ULL ? 0 : ns < 8000000ULL ? 1 : ns < 17000000ULL ? 2 : 3]++;
            if (ns > gScan.newMaxNs) gScan.newMaxNs = ns;
        } else if (pa == gScan.oldPa) {
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(now - gScan.newMarkAbs, &ns);
            gScan.oldWrites++;
            gScan.oldHist[ns < 2000000ULL ? 0 : ns < 8000000ULL ? 1 : ns < 17000000ULL ? 2 : 3]++;
        }
    }
    IOSimpleLockUnlock(gScanLock);
}

static void scanWatchFormat(char *buf, size_t len, ScanWatch *snap)
{
    ScanWatch s{};
    if (gScanLock) {
        IOSimpleLockLock(gScanLock);
        s = gScan;
        IOSimpleLockUnlock(gScanLock);
    }
    if (snap) *snap = s;
    snprintf(buf, len, "flips=%llu known=%llu latches=%llu newW=%llu(<2ms %llu <8ms %llu <17ms %llu >=17ms %llu max %lluus) oldW=%llu(<2ms %llu <8ms %llu <17ms %llu >=17ms %llu)",
             s.flips, s.knownFlips, s.latches, s.newWrites, s.newHist[0], s.newHist[1], s.newHist[2], s.newHist[3],
             s.newMaxNs / 1000ULL, s.oldWrites, s.oldHist[0], s.oldHist[1], s.oldHist[2], s.oldHist[3]);
}

static void maybeLogGpuPerf()
{
    uint64_t now = mach_absolute_time();
    uint64_t dtNs = 0;
    if (gPerfLastLogAbs)
        absolutetime_to_nanoseconds(now - gPerfLastLogAbs, &dtNs);
    if (!gPerfLastLogAbs) {
        gPerfLastLogAbs = now;
        return;
    }
    if (dtNs < 5000000000ULL) return;
    gPerfLastLogAbs = now;
    uint64_t subs = __atomic_exchange_n(&gPerfSubmits, 0, __ATOMIC_RELAXED);
    uint64_t wts  = __atomic_exchange_n(&gPerfWaits, 0, __ATOMIC_RELAXED);
    uint64_t wns  = __atomic_exchange_n(&gPerfWaitNs, 0, __ATOMIC_RELAXED);
    uint64_t wmax = __atomic_exchange_n(&gPerfWaitMaxNs, 0, __ATOMIC_RELAXED);
    uint64_t maps = __atomic_exchange_n(&gPerfMaps, 0, __ATOMIC_RELAXED);
    uint64_t mns  = __atomic_exchange_n(&gPerfMapNs, 0, __ATOMIC_RELAXED);
    uint64_t imps = __atomic_exchange_n(&gPerfImports, 0, __ATOMIC_RELAXED);
    uint64_t alcs = __atomic_exchange_n(&gPerfAllocs, 0, __ATOMIC_RELAXED);
    if (subs || wts || maps) {
        X1EGpuIrqStats irq{};
        X1EGpuDcvsStats dcvs{};
        x1eGpuGetIrqStats(&irq);
        x1eGmuGetDcvsStats(&dcvs);
        IOLog("[x1e-gpu] perf(5s): submits=%llu waits=%llu(mean=%llu us max=%llu us) maps=%llu(mean=%llu us) allocs=%llu imports=%llu | irq=%s(tot=%llu fence=%llu slp=%llu wake=%llu tmo=%llu) dcvs=%s(opp=%u %uMHz bw=%u busy=%u%% chg=%llu fail=%llu)\n",
              subs, wts, wts ? (wns / wts / 1000ULL) : 0ULL, wmax / 1000ULL,
              maps, maps ? (mns / maps / 1000ULL) : 0ULL, alcs, imps,
              irq.enabled ? "on" : "off",
              static_cast<unsigned long long>(irq.irqTotal),
              static_cast<unsigned long long>(irq.irqFence),
              static_cast<unsigned long long>(irq.waitSleeps),
              static_cast<unsigned long long>(irq.waitWakes),
              static_cast<unsigned long long>(irq.waitTimeouts),
              dcvs.enabled ? "on" : "off",
              dcvs.curOpp, dcvs.curMHz, dcvs.curBwIdx, dcvs.busyPct,
              static_cast<unsigned long long>(dcvs.changes),
              static_cast<unsigned long long>(dcvs.failedVotes));
        x1eAdrenoServiceRefreshTelemetry();
    }
    X1EGpuTlbStats tlbs{};
    x1eGpuGetTlbStats(&tlbs);
    if (tlbs.pendingCount > 0u)
        x1eGpuFlushPendingTlb();
    char sb[256];
    ScanWatch s{};
    scanWatchFormat(sb, sizeof(sb), &s);
    if (s.newWrites != gScanLogged[0] || s.oldWrites != gScanLogged[1]) {
        gScanLogged[0] = s.newWrites;
        gScanLogged[1] = s.oldWrites;
        IOLog("[x1e-gpu] scanout-sync: %s\n", sb);
    }
}

struct ClientBo {
    bool inUse = false;
    bool imported = false;
    bool readOnly = false;   // imported from memory the caller cannot write (file mappings, PROT_READ): pinned and GPU-mapped read-only
    bool mapped = false;
    bool contig2m = false;
    bool pendingFree = false;
    uint32_t pinCount = 0;
    uint32_t submitPins = 0;
    x1e_raw::Map *rawMap = nullptr;
    uint64_t handle = 0;
    uint64_t bytes = 0;
    uint64_t allocBytes = 0;
    uint64_t iova = 0;
    uint64_t surfaceGen = 0;
    uint64_t cachedWritePa = 0;
    uint64_t cachedWriteOffset = 0;
    uint64_t userAddr = 0;   // imports: caller's address (VA dump: same address imported more than once)
    uint32_t cpuToken = 0;
    uint32_t metaLen = 0;
    char meta[NativeAdrenoAbiMetadataBytes];
    IOMemoryDescriptor *md = nullptr;

    uint64_t writePage(uint64_t offset)
    {
        if (!md || offset >= bytes)
            return 0;
        if (!cachedWritePa || cachedWriteOffset != offset) {
            cachedWritePa = md->getPhysicalSegment(offset, nullptr, kIOMemoryMapperNone);
            cachedWriteOffset = offset;
        }
        return cachedWritePa;
    }
};

struct DetachedBo {
    x1e_raw::Map *rawMap = nullptr;
    IOMemoryDescriptor *md = nullptr;
    uint64_t iova = 0;
    uint64_t bytes = 0;
    uint64_t allocBytes = 0;
    bool mapped = false;
    bool imported = false;
    bool readOnly = false;
    bool contig2m = false;
};

static void finalizeDetachedBo(const DetachedBo &d)
{
    if (d.rawMap && d.rawMap->drop()) d.rawMap->destroy();
    if (!d.imported && d.bytes) {
        uint64_t cur = __atomic_load_n(&gLiveAllocBytes, __ATOMIC_RELAXED);
        while (cur > 0) {
            uint64_t next = (cur > d.bytes) ? (cur - d.bytes) : 0ULL;
            if (__atomic_compare_exchange_n(&gLiveAllocBytes, &cur, next, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                break;
        }
    }
    if (d.contig2m && d.allocBytes) {
        uint64_t curC = __atomic_load_n(&gContig2mLiveBytes, __ATOMIC_RELAXED);
        while (curC > 0) {
            uint64_t nextC = (curC > d.allocBytes) ? (curC - d.allocBytes) : 0ULL;
            if (__atomic_compare_exchange_n(&gContig2mLiveBytes, &curC, nextC, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                break;
        }
    }
    if (d.mapped && d.md) {
        x1eGpuUnmapClientPagesDeferred(d.iova, d.bytes, d.md, d.readOnly);
        return;
    }
    if (d.mapped) {
        x1eGpuUnmapClientPages(d.iova, d.bytes);
    }
    if (d.md) {
        d.md->complete(d.readOnly ? kIODirectionOut : kIODirectionInOut);
        d.md->release();
    }
}

} // namespace

void x1eAdrenoRecordSurfaceWrites(const uint64_t *pages, uint32_t count, bool complete,
                                  uint64_t fence, uint32_t ring)
{
    if (!gScanLock)
        return;
    IOSimpleLockLock(gScanLock);
    gSurfFence.recordSubmit(pages, count, complete, fence, ring);
    IOSimpleLockUnlock(gScanLock);
}

// Wait until the GPU has finished every write to part of `md` that was handed to it before this call.
static IOReturn waitForMemoryWrites(IOMemoryDescriptor *md, uint64_t offset, uint64_t length, uint64_t timeoutNs)
{
    if (!md || !length || offset >= md->getLength() || length > md->getLength() - offset)
        return kIOReturnBadArgument;
    if (!gScanLock)
        return kIOReturnNotReady;
    IOReturn ret = md->prepare();
    if (ret != kIOReturnSuccess)
        return ret;
    uint64_t fences[x1e_gpu::SurfaceFenceTable::kRings] = {};
    const uint64_t end = offset + length;
    for (uint64_t at = offset & ~4095ULL; at < end;) {
        uint64_t pages[64];
        uint32_t count = 0;
        while (count < 64u && at < end) {
            const uint64_t page = md->getPhysicalSegment(at, nullptr, kIOMemoryMapperNone);
            if (!page) {
                md->complete();
                return kIOReturnVMError;
            }
            pages[count++] = page & ~4095ULL;
            at += 4096u;
        }
        IOSimpleLockLock(gScanLock);
        X1EGpuRecoveryStats rec{};
        x1eGpuGetRecoveryStats(&rec);
        if (rec.recoveryEpoch)
            gSurfFence.recordRecovery(rec.recoveryEpoch);
        for (uint32_t i = 0; i < count; ++i)
            gSurfFence.raiseToPendingWrite(pages[i], fences);
        IOSimpleLockUnlock(gScanLock);
    }
    md->complete();

    uint64_t limit = 0;
    nanoseconds_to_absolutetime(timeoutNs, &limit);
    limit += mach_absolute_time();
    for (const uint64_t fence : fences) {
        if (!fence)
            continue;
        const uint64_t now = mach_absolute_time();
        uint64_t left = 0;
        if (now < limit)
            absolutetime_to_nanoseconds(limit - now, &left);
        ret = x1eGpuWaitFence(fence, left);
        if (ret != kIOReturnSuccess)
            return ret;
    }
    return kIOReturnSuccess;
}

class NativeAdrenoGpuPublished : public IOService {
    OSDeclareDefaultStructors(NativeAdrenoGpuPublished)
public:
    bool init(OSDictionary *dict = nullptr) override;
    void stop(IOService *provider) override;
    void free() override;
private:
    x1e_raw::State *fRaw = nullptr;
    void releaseRawState();
public:
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction,
                                  void *param1, void *param2, void *param3, void *param4) override;
};

class NativeAdrenoUserClient : public IOUserClient {
    OSDeclareDefaultStructors(NativeAdrenoUserClient)
public:
    void releaseClientStorage();
    void free() override;
    x1e_raw::State *fRaw = nullptr;
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn clientClose() override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override;
    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override;

private:
    task_t fTask = nullptr;
    IOLock *fLock = nullptr;
    ClientBo *fBos = nullptr;
    X1EHandleIndex *fHandleIndex = nullptr;
    uint32_t fBoLive = 0, fBoPeak = 0;
    uint64_t fBoRejects = 0;
    uint64_t fNextHandle = 1;
    uint32_t fNextToken = 1;
    uint64_t fNextQueue = 1;
    uint32_t fSliceIdx = 0;
    uint64_t fVaStart = 0;
    uint64_t fVaSize = 0;
    // VA accounting (2026-12-04): GPU-mapped bytes of this client now / peak, map failures; published on the user client
    // as `X1EGpuClientVa` (ioreg -c NativeAdrenoUserClient shows the owning process via IOUserClientCreator).
    uint64_t fMappedBytes = 0;
    uint64_t fMappedPeak = 0;
    uint64_t fMappedBos = 0;
    uint64_t fMapFails = 0;
    uint64_t fVaPublishedPeak = 0;
    uint64_t fVaPublishAbs = 0;
    uint64_t fMappedImported = 0;
    uint64_t fPeakImported = 0;
    uint64_t fVaDumpAbs = 0;
    uint32_t fVaDumps = 0;
    uint32_t fFreeSlotHint = 0;
    uint64_t fClientId = 0;
    int32_t  fPriorityFg = -1;
    int32_t  fPriorityBg = -1;
    bool     fIsWindowServer = false;
    void publishVa(bool force);
    void dumpVaLocked(const char *why);
    void accountUnmapLocked(ClientBo *bo);

    ClientBo *allocBoSlotLocked();
    ClientBo *findBoLocked(uint64_t handle);
    ClientBo *findBoByTokenLocked(uint32_t token);
    void detachBoSlotLocked(ClientBo *bo, DetachedBo &out);
    void cleanupAllBos();
    IOReturn dispatchAbiMethod(uint32_t selector, IOExternalMethodArguments *args);
};

OSDefineMetaClassAndStructors(NativeAdrenoGpuPublished, IOService)
OSDefineMetaClassAndStructors(NativeAdrenoUserClient, IOUserClient)

bool NativeAdrenoGpuPublished::init(OSDictionary *dict)
{
    if (!IOService::init(dict))
        return false;
    setName("NativeAdrenoGpuPublished");
    setProperty("IOClass", "NativeAdrenoGpuPublished");
    setProperty("chip-id", 0x43050C01ULL, 32);
    setProperty("model", "Qualcomm Adreno X1-85");
    setProperty("NativeSandboxGrantProcess", "*");
    if (!gScanLock)
        gScanLock = IOSimpleLockAlloc();
    if (!gScanLock)
        return false;
    if (!gScanoutUbwcLock)
        gScanoutUbwcLock = IOLockAlloc();
    fRaw = x1e_raw::State::create();
    return fRaw != nullptr;
}

// The published service and its clients own the entire heap arena. The
// publication lock only serializes reference acquisition against shutdown.
// Reclamation may sleep, so it always happens outside that lock.
void NativeAdrenoGpuPublished::releaseRawState()
{
    if (!gScanLock) return;
    IOSimpleLockLock(gScanLock);
    x1e_raw::State *old = fRaw;
    fRaw = nullptr;
    IOSimpleLockUnlock(gScanLock);
    if (old) old->release();
}

void NativeAdrenoGpuPublished::stop(IOService *provider)
{
    releaseRawState();
    IOService::stop(provider);
}

void NativeAdrenoGpuPublished::free()
{
    releaseRawState();
    IOService::free();
}

void NativeAdrenoUserClient::free()
{
    if (fRaw) {
        fRaw->release();
        fRaw = nullptr;
    }
    IOUserClient::free();
}

IOReturn NativeAdrenoGpuPublished::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                                 OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (!x1eGpuIsReady()) return kIOReturnNotReady;

    auto *uc = new NativeAdrenoUserClient;
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties)) {
        uc->releaseClientStorage();
        uc->release();
        return kIOReturnError;
    }
    IOSimpleLockLock(gScanLock);
    uc->fRaw = fRaw;
    if (uc->fRaw) uc->fRaw->retain();
    IOSimpleLockUnlock(gScanLock);
    if (!uc->fRaw) {
        uc->releaseClientStorage();
        uc->release();
        return kIOReturnNotReady;
    }
    if (!uc->attach(this)) {
        uc->releaseClientStorage();
        uc->release();
        return kIOReturnError;
    }
    if (!uc->start(this)) {
        uc->detach(this);
        uc->releaseClientStorage();
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoGpuPublished::callPlatformFunction(const OSSymbol *functionName,
                                                        bool waitForFunction,
                                                        void *param1, void *param2,
                                                        void *param3, void *param4)
{
    if (functionName) {
        if (functionName->isEqualTo("X1EGpuLastFence")) {
            if (!param1) return kIOReturnBadArgument;
            *static_cast<uint64_t *>(param1) = x1eGpuLastSubmittedFence();
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("X1EGpuWaitFence")) {
            uint64_t fence = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(param1));
            uint64_t timeoutNs = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(param2));
            x1eGmuNotifySwap();
            return x1eGpuWaitFence(fence, timeoutNs);
        }
        if (functionName->isEqualTo("X1EGpuScanMark")) {   // F0-1: param1 = first physical page, param2 = 1 flip / 2 latched
            scanWatchMark(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(param1)),
                          static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param2)));
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("X1EGpuSurfaceFence")) {   // 4.51: param1 = firstPa, param2 = X1ESurfaceFenceReply*
            if (!param2) return kIOReturnBadArgument;
            auto *reply = static_cast<x1e_gpu::X1ESurfaceFenceReply *>(param2);
            if (gScanLock) {
                IOSimpleLockLock(gScanLock);
                X1EGpuRecoveryStats rec{};
                x1eGpuGetRecoveryStats(&rec);
                if (rec.recoveryEpoch)
                    gSurfFence.recordRecovery(rec.recoveryEpoch);
                gSurfFence.query(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(param1)), reply);
                IOSimpleLockUnlock(gScanLock);
            } else {
                return kIOReturnNotReady;
            }
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("X1EGpuWaitMemoryWrites")) {   // IOMemoryDescriptor *, offset, length, timeout in ns
            return waitForMemoryWrites(static_cast<IOMemoryDescriptor *>(param1), reinterpret_cast<uintptr_t>(param2),
                                       reinterpret_cast<uintptr_t>(param3), reinterpret_cast<uintptr_t>(param4));
        }
        if (functionName->isEqualTo("X1EGpuFreqMHz")) {
            if (!param1) return kIOReturnBadArgument;
            *static_cast<uint32_t *>(param1) = x1eGmuGetCurMHz();
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("X1EGpuReadPerfStats")) {
            if (!param1 || !param2 || !param3) return kIOReturnBadArgument;
            *static_cast<bool *>(param3) = x1eGmuReadBusyNs(static_cast<uint64_t *>(param1));
            *static_cast<uint64_t *>(param2) = __atomic_load_n(&gLiveAllocBytes, __ATOMIC_RELAXED);
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("X1EGpuNewUserClient")) {
            auto owningTask = reinterpret_cast<task_t>(param1);
            void *securityID = param2;
            UInt32 type = static_cast<UInt32>(reinterpret_cast<uintptr_t>(param3));
            auto **handler = static_cast<IOUserClient **>(param4);
            return newUserClient(owningTask, securityID, type, nullptr, handler);
        }
        if (functionName->isEqualTo("X1EGpuLookupScanoutUbwc")) {
            if (!param2) return kIOReturnBadArgument;
            auto *out = static_cast<x1e_gpu::X1EScanoutUbwcLookup *>(param2);
            const uint32_t sid = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(param1));
            memset(out, 0, sizeof(*out));
            if (gScanoutUbwcLock) {
                IOLockLock(gScanoutUbwcLock);
                if (gScanoutUbwc.lookupBySurfaceId(sid, out) && out->md)
                    static_cast<IOMemoryDescriptor *>(out->md)->retain();
                IOLockUnlock(gScanoutUbwcLock);
            }
            return kIOReturnSuccess;
        }
        if (functionName->isEqualTo("X1EGpuSetScanoutUbwc")) {
            const bool en = (reinterpret_cast<uintptr_t>(param1) != 0);
            x1eGpuSetScanoutUbwcEnabled(en);
            return kIOReturnSuccess;
        }
    }
    return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

bool NativeAdrenoUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                          OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
        return false;
    fTask = owningTask;
    {
        char pname[32] = {};
        proc_selfname(pname, sizeof(pname));
        fIsWindowServer = (strncmp(pname, "WindowServer", 12) == 0);
    }
    fClientId = __atomic_fetch_add(&gNextClientId, 1ULL, __ATOMIC_RELAXED);
    fLock = IOLockAlloc();
    fBos = static_cast<ClientBo *>(IOMallocZero(sizeof(ClientBo) * kMaxClientBos));
    fHandleIndex = static_cast<X1EHandleIndex *>(IOMallocZero(sizeof(X1EHandleIndex)));
    if (!fLock || !fBos || !fHandleIndex)
        return false;
    fHandleIndex->clear();
    // Assign a recyclable 1 GiB VA slice within 39-bit TTBR0 (slots 1..64) so
    // concurrent desktop processes never collide and reconnecting clients reuse PT pages.
    if (!gSliceLock) gSliceLock = IOLockAlloc();
    uint32_t slice = 0;
    if (gSliceLock) {
        IOLockLock(gSliceLock);
        for (uint32_t i = 0; i < kMaxSlices; i++) {
            if ((gSliceBitmap & (1ULL << i)) == 0) {
                gSliceBitmap |= (1ULL << i);
                slice = i + 1u;
                break;
            }
        }
        IOLockUnlock(gSliceLock);
    }
    if (!slice) {
        IOLog("[x1e-gpu] NativeAdrenoUserClient: all %u VA slices busy\n", kMaxSlices);
        return false;
    }
    if (!gSliceBytes) {
        uint32_t gib = 4;
        PE_parse_boot_argn("x1e-gpu-va-gib", &gib, sizeof(gib));
        if (gib < 1) gib = 1;
        if (gib > 7) gib = 7;
        gSliceBytes = static_cast<uint64_t>(gib) * kGiB;
        IOLog("[x1e-gpu] client VA slice %u GiB\n", gib);
    }
    fSliceIdx = slice;
    fVaStart = static_cast<uint64_t>(slice) * gSliceBytes;
    fVaSize  = gSliceBytes;
    return true;
}

bool NativeAdrenoUserClient::start(IOService *provider)
{
    return IOUserClient::start(provider);
}

void NativeAdrenoUserClient::detachBoSlotLocked(ClientBo *bo, DetachedBo &out)
{
    out = DetachedBo{};
    if (!bo || !bo->inUse) return;
    out.rawMap     = bo->rawMap;
    out.md         = bo->md;
    out.iova       = bo->iova;
    out.bytes      = bo->bytes;
    out.allocBytes = bo->allocBytes;
    out.mapped     = bo->mapped;
    out.imported   = bo->imported;
    out.readOnly   = bo->readOnly;
    out.contig2m   = bo->contig2m;
    if (bo->mapped) {
        bo->mapped = false;
        accountUnmapLocked(bo);
    }
    if (fHandleIndex && bo->handle)
        fHandleIndex->remove(bo->handle);
    if (fBoLive) --fBoLive;
    memset(bo, 0, sizeof(*bo));
    fFreeSlotHint = static_cast<uint32_t>(bo - fBos);
}

ClientBo *NativeAdrenoUserClient::allocBoSlotLocked()
{
    if (fBoLive < kMaxClientBos && fNextHandle && fHandleIndex) {
        for (uint32_t step = 0; step < kMaxClientBos; ++step) {
            uint32_t idx = (fFreeSlotHint + step) % kMaxClientBos;
            ClientBo *slot = &fBos[idx];
            if (slot->inUse) continue;
            // Allocate an ID only after the index accepts it. The caller
            // owns fLock until the rest of the descriptor is initialized.
            if (!fHandleIndex->insert(fNextHandle, idx)) break;
            memset(slot, 0, sizeof(*slot));
            slot->inUse = true;
            slot->handle = fNextHandle++;
            ++fBoLive;
            if (fBoLive > fBoPeak) fBoPeak = fBoLive;
            fFreeSlotHint = (idx + 1u) % kMaxClientBos;
            return slot;
        }
    }
    ++fBoRejects;
    return nullptr;
}

void NativeAdrenoUserClient::publishVa(bool force)
{
    if (!fLock) return;
    uint64_t now = mach_absolute_time();
    if (!force) {
        const uint64_t lastAbs = __atomic_load_n(&fVaPublishAbs, __ATOMIC_RELAXED);
        if (lastAbs != 0ULL && now >= lastAbs) {
            uint64_t sinceNsFast = 0ULL;
            absolutetime_to_nanoseconds(now - lastAbs, &sinceNsFast);
            const uint64_t peak = __atomic_load_n(&fMappedPeak, __ATOMIC_RELAXED);
            const uint64_t pubPeak = __atomic_load_n(&fVaPublishedPeak, __ATOMIC_RELAXED);
            if (sinceNsFast < 10000000000ULL && peak < pubPeak + (32ULL << 20))
                return;
        }
    }
    IOLockLock(fLock);
    now = mach_absolute_time();
    uint64_t sinceNs = 0;
    absolutetime_to_nanoseconds(now - fVaPublishAbs, &sinceNs);
    // Cheap path: only when forced (map-fail), peak grew by >= 32 MiB, or at most once every 10 s.
    bool due = force || fVaPublishAbs == 0 || fMappedPeak >= fVaPublishedPeak + (32ULL << 20) || sinceNs >= 10000000000ULL;
    uint32_t pending = 0, imported = 0;
    if (due) {
        for (uint32_t j = 0; j < kMaxClientBos; ++j) {
            const auto &b = fBos[j];
            if (!b.inUse) continue;
            pending += b.pendingFree;
            imported += b.imported;
        }
    }
    uint64_t v[14] = {fMappedBytes >> 20, fMappedPeak >> 20, fMappedBos, fMapFails, fVaSize >> 20, fVaStart >> 30,
                     fPeakImported >> 20, fVaDumps, kMaxClientBos, fBoLive, fBoPeak, fBoRejects, pending, imported};
    if (due) {
        __atomic_store_n(&fVaPublishAbs, now, __ATOMIC_RELAXED);
        __atomic_store_n(&fVaPublishedPeak, fMappedPeak, __ATOMIC_RELAXED);
    }
    IOLockUnlock(fLock);
    if (!due) return;
    static const char *const kKeys[14] = {"mappedMiB", "peakMiB", "mappedBos", "mapFails", "sliceMiB", "sliceBaseGiB",
                                         "peakImportedMiB", "dumps", "boLimit", "boLive", "boPeak", "boRejects", "boPending", "boImported"};
    OSDictionary *d = OSDictionary::withCapacity(14);
    if (!d) return;
    for (int i = 0; i < 14; i++) {
        if (OSNumber *n = OSNumber::withNumber(v[i], 64)) {
            d->setObject(kKeys[i], n);
            n->release();
        }
    }
    setProperty("X1EGpuClientVa", d);
    d->release();
}

void NativeAdrenoUserClient::accountUnmapLocked(ClientBo *bo)
{
    fMappedBytes -= (fMappedBytes > bo->bytes) ? bo->bytes : fMappedBytes;
    if (fMappedBos) fMappedBos--;
    if (bo->imported) fMappedImported -= (fMappedImported > bo->bytes) ? bo->bytes : fMappedImported;
}

// VA dump (2026-12-04): when a client passes 75% of its slice or a map fails, log what is mapped: imported vs owned bytes,
// a size histogram, and imports whose user address is mapped more than once (the same IOSurface imported repeatedly
// instead of reusing one import). At most once per 10 s per client. Caller holds fLock.
void NativeAdrenoUserClient::dumpVaLocked(const char *why)
{
    uint64_t now = mach_absolute_time(), sinceNs = 0;
    absolutetime_to_nanoseconds(now - fVaDumpAbs, &sinceNs);
    if (fVaDumpAbs && sinceNs < 10000000000ULL) return;
    fVaDumpAbs = now;
    fVaDumps++;
    static const uint64_t kEdges[5] = {1ULL << 20, 8ULL << 20, 20ULL << 20, 26ULL << 20, 32ULL << 20};
    uint64_t impN[6] = {}, impB[6] = {}, ownN[6] = {}, ownB[6] = {};
    uint64_t dupBos = 0, dupBytes = 0;
    struct Top { uint64_t addr, bytes, n; } top[4] = {};
    for (uint32_t i = 0; i < kMaxClientBos; i++) {
        const ClientBo &b = fBos[i];
        if (!b.inUse || !b.mapped) continue;
        int k = 0;
        while (k < 5 && b.bytes >= kEdges[k]) k++;
        if (b.imported) { impN[k]++; impB[k] += b.bytes; } else { ownN[k]++; ownB[k] += b.bytes; }
        if (!b.imported || !b.userAddr) continue;
        // Count this address once, at its first mapped occurrence.
        bool first = true;
        for (uint32_t j = 0; j < i && first; j++)
            if (fBos[j].inUse && fBos[j].mapped && fBos[j].imported && fBos[j].userAddr == b.userAddr) first = false;
        if (!first) continue;
        uint64_t n = 0, bytes = 0;
        for (uint32_t j = i; j < kMaxClientBos; j++)
            if (fBos[j].inUse && fBos[j].mapped && fBos[j].imported && fBos[j].userAddr == b.userAddr) { n++; bytes += fBos[j].bytes; }
        if (n < 2) continue;
        dupBos += n - 1;
        dupBytes += bytes - bytes / n;
        for (int t = 0; t < 4; t++) {
            if (bytes > top[t].bytes) {
                for (int u = 3; u > t; u--) top[u] = top[u - 1];
                top[t] = {b.userAddr, bytes, n};
                break;
            }
        }
    }
    IOLog("[x1e-gpu] va-dump(%s) slice=%lluG@%lluG mapped=%lluM bos=%llu imported=%lluM peak=%lluM fails=%llu\n", why,
          (unsigned long long)(fVaSize >> 30), (unsigned long long)(fVaStart >> 30), (unsigned long long)(fMappedBytes >> 20),
          (unsigned long long)fMappedBos, (unsigned long long)(fMappedImported >> 20), (unsigned long long)(fMappedPeak >> 20),
          (unsigned long long)fMapFails);
    IOLog("[x1e-gpu] va-dump imp n/MiB <1M %llu/%llu <8M %llu/%llu <20M %llu/%llu <26M %llu/%llu <32M %llu/%llu >=32M %llu/%llu\n",
          impN[0], impB[0] >> 20, impN[1], impB[1] >> 20, impN[2], impB[2] >> 20, impN[3], impB[3] >> 20, impN[4], impB[4] >> 20,
          impN[5], impB[5] >> 20);
    IOLog("[x1e-gpu] va-dump own n/MiB <1M %llu/%llu <8M %llu/%llu <20M %llu/%llu <26M %llu/%llu <32M %llu/%llu >=32M %llu/%llu\n",
          ownN[0], ownB[0] >> 20, ownN[1], ownB[1] >> 20, ownN[2], ownB[2] >> 20, ownN[3], ownB[3] >> 20, ownN[4], ownB[4] >> 20,
          ownN[5], ownB[5] >> 20);
    IOLog("[x1e-gpu] va-dump dup-imports extra=%llu bos %lluM; top %llx x%llu %lluM, %llx x%llu %lluM, %llx x%llu %lluM\n",
          dupBos, dupBytes >> 20, top[0].addr, top[0].n, top[0].bytes >> 20, top[1].addr, top[1].n, top[1].bytes >> 20,
          top[2].addr, top[2].n, top[2].bytes >> 20);
}

void NativeAdrenoUserClient::cleanupAllBos()
{
    if (!fLock || !fBos) return;
    const uint64_t cid = fClientId;
    for (;;) {
        DetachedBo batch[64];
        uint32_t n = 0u;
        bool hasPinned = false;
        IOLockLock(fLock);
        for (uint32_t i = 0; i < kMaxClientBos; i++) {
            if (!fBos[i].inUse) continue;
            if (fBos[i].pinCount > 0u) {
                fBos[i].pendingFree = true;
                hasPinned = true;
                continue;
            }
            if (n < 64u) {
                detachBoSlotLocked(&fBos[i], batch[n++]);
            }
            if (n == 64u)
                break;
        }
        IOLockUnlock(fLock);
        for (uint32_t k = 0u; k < n; k++)
            finalizeDetachedBo(batch[k]);
        if (n == 0u) {
            if (!hasPinned)
                break;
            IOSleep(1);
        }
    }
    x1eGpuFlushPendingTlb();
    unbindScanoutUbwcByClient(cid);
}

void NativeAdrenoUserClient::stop(IOService *provider)
{
    cleanupAllBos();
    releaseClientStorage();
    IOUserClient::stop(provider);
}

// Also used on init/attach/start failure, before publication to userspace.
void NativeAdrenoUserClient::releaseClientStorage()
{
    if (fSliceIdx && gSliceLock) {
        IOLockLock(gSliceLock);
        gSliceBitmap &= ~(1ULL << (fSliceIdx - 1u));
        IOLockUnlock(gSliceLock);
        fSliceIdx = 0;
    }
    if (fBos) {
        IOFree(fBos, sizeof(ClientBo) * kMaxClientBos);
        fBos = nullptr;
    }
    if (fHandleIndex) {
        IOFree(fHandleIndex, sizeof(X1EHandleIndex));
        fHandleIndex = nullptr;
    }
    if (fLock) {
        IOLockFree(fLock);
        fLock = nullptr;
    }
}

IOReturn NativeAdrenoUserClient::clientClose()
{
    cleanupAllBos();
    terminate();
    return kIOReturnSuccess;
}

ClientBo *NativeAdrenoUserClient::findBoLocked(uint64_t handle)
{
    if (!handle) return nullptr;
    if (fHandleIndex) {
        const uint32_t idx = fHandleIndex->find(handle);
        if (idx < kMaxClientBos && fBos[idx].inUse && !fBos[idx].pendingFree && fBos[idx].handle == handle)
            return &fBos[idx];
        return nullptr;
    }
    for (uint32_t i = 0; i < kMaxClientBos; i++) {
        if (fBos[i].inUse && !fBos[i].pendingFree && fBos[i].handle == handle)
            return &fBos[i];
    }
    return nullptr;
}

ClientBo *NativeAdrenoUserClient::findBoByTokenLocked(uint32_t token)
{
    if (!token) return nullptr;
    for (uint32_t i = 0; i < kMaxClientBos; i++) {
        if (fBos[i].inUse && fBos[i].cpuToken == token)
            return &fBos[i];
    }
    return nullptr;
}

IOReturn NativeAdrenoUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                     IOMemoryDescriptor **memory)
{
    if (!options || !memory) return kIOReturnBadArgument;
    *memory = nullptr;

    // M4.9 R2-1: RO 'STAT' shared status page (0x53544154)
    if (type == NativeAdrenoStatusPageMemoryType) {
        IOMemoryDescriptor *statMd = x1eGpuGetStatusPageMd();
        if (!statMd) return kIOReturnNotReady;
        statMd->retain();
        *memory = statMd;
        *options = kIOMapReadOnly | kIOMapCopybackCache;
        __atomic_fetch_add(&gPerfStatusPageMaps, 1ULL, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    IOLockLock(fLock);
    ClientBo *bo = findBoByTokenLocked(type);
    if (!bo || bo->imported || !bo->md) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    bo->md->retain();
    *memory = bo->md;
    *options = kIOMapCopybackCache;
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                                IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!args) return kIOReturnBadArgument;

    // Support UniXNU NativeMetal 0x4147 ('AG') tunnel: [u32 magic='NTNL', u32 abi_method, payload...]
    static constexpr uint32_t kTunnelMagic = 0x4E544E4Cu;
    static constexpr uint32_t kProbeMethod = 0xFFFFFFFFu;
    if (args->structureInput && args->structureInputSize >= 8) {
        const auto *hdr = static_cast<const uint32_t *>(args->structureInput);
        if (hdr[0] == kTunnelMagic) {
            const uint32_t abiMethod = hdr[1];
            if (abiMethod == kProbeMethod) {
                args->structureOutputSize = 0;
                return kIOReturnSuccess;
            }
            IOExternalMethodArguments unwrapped = *args;
            unwrapped.structureInput = static_cast<const uint8_t *>(args->structureInput) + 8;
            unwrapped.structureInputSize = args->structureInputSize - 8;
            IOReturn ret = dispatchAbiMethod(abiMethod, &unwrapped);
            args->structureOutputSize = unwrapped.structureOutputSize;
            return ret;
        }
    }
    return dispatchAbiMethod(selector, args);
}

IOReturn NativeAdrenoUserClient::dispatchAbiMethod(uint32_t selector, IOExternalMethodArguments *args)
{
    switch (selector) {
    case NativeAdrenoMethodQuery: {
        if (args->structureOutputSize < sizeof(NativeAdrenoAbiParams) || !args->structureOutput)
            return kIOReturnBadArgument;
        auto *out = static_cast<NativeAdrenoAbiParams *>(args->structureOutput);
        memset(out, 0, sizeof(*out));
        out->abi_version  = NativeAdrenoAbiVersion;
        out->input_bits   = 39u;
        out->output_bits  = 40u;
        out->flags        = NativeAdrenoParamsHostImport | NativeAdrenoParamsOwnedCoherent |
                            NativeAdrenoParamsSubmitManifest | NativeAdrenoParamsSubmitManifestSeed |
                            NativeAdrenoParamsSubmitManifestFlex | NativeAdrenoParamsScanoutUbwc |
                            (x1eGpuGetStatusPageMd() ? NativeAdrenoParamsStatusPage : 0u);
        const uint64_t effMaxBo = (fVaSize >= 6ULL * 1024ULL * 1024ULL * 1024ULL) ? kMaxBoBytesBigVa : kMaxBoBytes;
        out->max_bo_bytes = effMaxBo;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetDeviceInfo: {
        if (args->structureOutputSize < sizeof(NativeAdrenoAbiDeviceInfo) || !args->structureOutput)
            return kIOReturnBadArgument;
        auto *out = static_cast<NativeAdrenoAbiDeviceInfo *>(args->structureOutput);
        memset(out, 0, sizeof(*out));
        out->chip_id          = 0x43050C01u; // Adreno X1-85 (C512v2)
        out->gmem_bytes       = 3u * 1024u * 1024u;
        out->gmem_base        = 0x01000000ULL;
        out->uche_trap_base   = 0x1FFFFFFFFF000ULL;
        out->va_start         = fVaStart;
        out->va_size          = fVaSize;
        out->highest_bank_bit = 16u;
        out->ubwc_swizzle     = 6u; // level 2 + 3
        out->macrotile_mode   = 1u;
        out->ubwc_version     = 4u;
        out->flags            = NativeAdrenoDeviceClientIova;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoAlloc: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiBoAlloc) ||
            args->structureOutputSize < sizeof(NativeAdrenoAbiBoAllocReply))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiBoAlloc *>(args->structureInput);
        auto *out = static_cast<NativeAdrenoAbiBoAllocReply *>(args->structureOutput);
        const uint64_t effMaxBo = (fVaSize >= 6ULL * 1024ULL * 1024ULL * 1024ULL) ? kMaxBoBytesBigVa : kMaxBoBytes;
        if (!in->bytes || (in->bytes & 4095ULL) || in->bytes > effMaxBo)
            return kIOReturnBadArgument;

        // Round BO capacity up to 16 KiB so adjacent user BOs never share a 16 KiB
        // region on IOConnectUnmapMemory64, while passing alignment=4096 (<= hw.pagesize)
        // with TASK_NULL + kIOMemoryPageable + kIOMemoryMapperNone + kIOMapWriteCombineCache
        // (matching UniXNU_Adreno740) so 64 MiB+ Vulkan memory slabs bypass kernel_map
        // soft-limits without triggering IOBMD's `alignment > page_size => contiguous` path.
        uint64_t allocBytes = (in->bytes + 16383ULL) & ~16383ULL;
        IOBufferMemoryDescriptor *bmd = nullptr;
        bool gotContig2m = false;
        auto releaseContig2mReservation = [&](uint64_t amt) {
            uint64_t curC = __atomic_load_n(&gContig2mLiveBytes, __ATOMIC_RELAXED);
            while (curC > 0) {
                uint64_t nextC = (curC > amt) ? (curC - amt) : 0ULL;
                if (__atomic_compare_exchange_n(&gContig2mLiveBytes, &curC, nextC, true, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                    break;
            }
        };

        if (in->contiguous) {
            uint64_t align = (in->align_log2 >= 12u && in->align_log2 <= 24u) ? (1ULL << in->align_log2) : 4096ULL;
            IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                static_cast<IOOptionBits>(kIOMemoryMapperNone) |
                                static_cast<IOOptionBits>(kIOMemoryKernelUserShared) |
                                static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
            bmd = IOBufferMemoryDescriptor::withOptions(opts, allocBytes, align);
            if (!bmd) {
                IOLog("[x1e-gpu] BoAlloc failed: bytes=%#llx alloc=%#llx contig=%u\n",
                      static_cast<unsigned long long>(in->bytes), static_cast<unsigned long long>(allocBytes),
                      static_cast<unsigned>(in->contiguous));
                return kIOReturnNoMemory;
            }
            if (bmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                IOLog("[x1e-gpu] BoAlloc prepare failed: bytes=%#llx alloc=%#llx\n",
                      static_cast<unsigned long long>(in->bytes), static_cast<unsigned long long>(allocBytes));
                bmd->release();
                return kIOReturnNoMemory;
            }
        } else {
            // Route 2: Only try synchronous 2 MiB contiguous allocation when explicitly enabled via
            // x1e-gpu-contig2m-alloc=1; default 0 avoids 132ms+ contiguous page-scan stalls under fragmentation.
            if (__atomic_load_n(&gX1EGpuContig2mAlloc, __ATOMIC_RELAXED) != 0 &&
                x1eGpuGet2mPages() && allocBytes >= 0x200000ULL && allocBytes <= 0x4000000ULL) {
                bool reserved = false;
                uint64_t curC = __atomic_load_n(&gContig2mLiveBytes, __ATOMIC_RELAXED);
                while (curC + allocBytes <= kContig2mCapBytes) {
                    if (__atomic_compare_exchange_n(&gContig2mLiveBytes, &curC, curC + allocBytes,
                                                    true, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
                        reserved = true;
                        break;
                    }
                }
                if (reserved) {
                    IOOptionBits cOpts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                         static_cast<IOOptionBits>(kIOMemoryMapperNone) |
                                         static_cast<IOOptionBits>(kIOMemoryKernelUserShared) |
                                         static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous);
                    IOBufferMemoryDescriptor *cand =
                        IOBufferMemoryDescriptor::withOptions(cOpts, allocBytes, 0x200000ULL);
                    if (cand && cand->prepare(kIODirectionInOut) == kIOReturnSuccess) {
                        bmd = cand;
                        gotContig2m = true;
                    } else {
                        if (cand)
                            cand->release();
                        releaseContig2mReservation(allocBytes);
                    }
                }
            }
            if (!bmd) {
                // IO-coherent owned BOs: default Write-Back cacheable memory (matching
                // NativeAdrenoParamsOwnedCoherent) so CPU readbacks (syncToIOSurface / copy_in)
                // run at full cached DRAM speed (~20 GB/s) instead of ~100 MB/s uncached reads.
                IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                                    static_cast<IOOptionBits>(kIOMemoryMapperNone) |
                                    static_cast<IOOptionBits>(kIOMemoryPageable);
                bmd = IOBufferMemoryDescriptor::inTaskWithOptions(TASK_NULL, opts, allocBytes, 4096ULL);
                if (!bmd) {
                    IOLog("[x1e-gpu] BoAlloc failed: bytes=%#llx alloc=%#llx contig=0\n",
                          static_cast<unsigned long long>(in->bytes), static_cast<unsigned long long>(allocBytes));
                    return kIOReturnNoMemory;
                }
                if (bmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                    IOLog("[x1e-gpu] BoAlloc prepare failed: bytes=%#llx alloc=%#llx\n",
                          static_cast<unsigned long long>(in->bytes), static_cast<unsigned long long>(allocBytes));
                    bmd->release();
                    return kIOReturnNoMemory;
                }
            }
        }
        // Contiguous buffers may contain stale DRAM; pageable VM objects are already zero-filled by XNU VM.
        if (gotContig2m) {
            IOMemoryMap *zm = bmd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackCache);
            if (!zm)
                zm = bmd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            if (zm) {
                memset(reinterpret_cast<void *>(zm->getVirtualAddress()), 0, allocBytes);
                __asm__ volatile("dsb sy" ::: "memory");
                zm->release();
            }
        } else if (in->contiguous && allocBytes <= 16ULL * 1024ULL * 1024ULL) {
            if (IOMemoryMap *zm = bmd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache)) {
                memset(reinterpret_cast<void *>(zm->getVirtualAddress()), 0, allocBytes);
                __asm__ volatile("dsb sy" ::: "memory");
                zm->release();
            }
        }

        IOLockLock(fLock);
        ClientBo *slot = allocBoSlotLocked();
        if (!slot) {
            const bool report = (fBoRejects & (fBoRejects - 1ULL)) == 0;
            IOLockUnlock(fLock);
            if (report) publishVa(true);
            if (gotContig2m)
                releaseContig2mReservation(allocBytes);
            bmd->complete(kIODirectionInOut);
            bmd->release();
            return kIOReturnNoResources;
        }
        slot->contig2m   = gotContig2m;
        slot->bytes      = in->bytes;
        slot->allocBytes = allocBytes;
        slot->md         = bmd;
        out->handle  = slot->handle;
        IOLockUnlock(fLock);
        __atomic_fetch_add(&gLiveAllocBytes, in->bytes, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gPerfAllocs, 1, __ATOMIC_RELAXED);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoImport: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiBoImport) ||
            args->structureOutputSize < sizeof(NativeAdrenoAbiBoAllocReply))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiBoImport *>(args->structureInput);
        auto *out = static_cast<NativeAdrenoAbiBoAllocReply *>(args->structureOutput);
        const uint64_t effMaxBo = (fVaSize >= 6ULL * 1024ULL * 1024ULL * 1024ULL) ? kMaxBoBytesBigVa : kMaxBoBytes;
        if (!in->address || (in->address & 4095ULL) || !in->bytes || (in->bytes & 4095ULL) || in->bytes > effMaxBo)
            return kIOReturnBadArgument;

        // Pin for read and write; memory the caller may only read (CoreAnimation hands newBufferWithBytesNoCopy images mapped
        // from files, PROT_READ) cannot be wired for write, so pin that for reading only and map it read-only on the GPU: a GPU
        // write then faults instead of reaching a page shared with a file. Apple's driver accepts both (nocopy_probe, 2026-12-03).
        bool readOnly = false;
        IOMemoryDescriptor *imd = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(in->address), static_cast<mach_vm_size_t>(in->bytes),
            kIODirectionInOut, fTask);
        if (imd && imd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            imd->release();
            imd = IOMemoryDescriptor::withAddressRange(
                static_cast<mach_vm_address_t>(in->address), static_cast<mach_vm_size_t>(in->bytes),
                kIODirectionOut, fTask);
            if (imd && imd->prepare(kIODirectionOut) != kIOReturnSuccess) {
                imd->release();
                return kIOReturnVMError;
            }
            readOnly = imd != nullptr;
        }
        if (!imd) return kIOReturnVMError;
        x1e_raw::Map *rawMap = nullptr;
        if (x1eGpuTracksRingDeps()) {
            rawMap = x1e_raw::Map::build(in->bytes, [imd](uint64_t off, uint64_t &pa, uint64_t &len) {
                IOByteCount n = 0;
                pa = imd->getPhysicalSegment(off, &n, kIOMemoryMapperNone);
                len = n;
                return pa && len;
            }, fRaw->reserve);
            if (rawMap && rawMap->fallback()) __atomic_add_fetch(&gRawReserve,1ULL,__ATOMIC_RELAXED);
            if (!rawMap) {
                __atomic_add_fetch(&gRawAllocErrors,1ULL,__ATOMIC_RELAXED);
                imd->complete(readOnly ? kIODirectionOut : kIODirectionInOut);
                imd->release();
                return kIOReturnNoResources;
            }
        }

        IOLockLock(fLock);
        ClientBo *slot = allocBoSlotLocked();
        if (!slot) {
            const bool report = (fBoRejects & (fBoRejects - 1ULL)) == 0;
            IOLockUnlock(fLock);
            if (report) publishVa(true);
            if (rawMap) rawMap->destroy();
            imd->complete(readOnly ? kIODirectionOut : kIODirectionInOut);
            imd->release();
            return kIOReturnNoResources;
        }
        slot->rawMap   = rawMap;
        slot->imported = true;
        slot->readOnly = readOnly;
        slot->bytes    = in->bytes;
        slot->userAddr = in->address;
        slot->md       = imd;
        out->handle    = slot->handle;
        IOLockUnlock(fLock);
        __atomic_fetch_add(&gPerfImports, 1, __ATOMIC_RELAXED);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoMap: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiBoMap) ||
            args->structureOutputSize < sizeof(NativeAdrenoAbiBoMapReply))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiBoMap *>(args->structureInput);
        auto *out = static_cast<NativeAdrenoAbiBoMapReply *>(args->structureOutput);
        if (in->iova < fVaStart || in->iova >= fVaStart + fVaSize || (in->iova & 4095ULL))
            return kIOReturnBadArgument;

        IOLockLock(fLock);
        ClientBo *bo = findBoLocked(in->handle);
        if (!bo || !bo->md) {
            IOLockUnlock(fLock);
            return kIOReturnNotFound;
        }
        if (bo->submitPins) {
            IOLockUnlock(fLock);
            return kIOReturnBusy;
        }
        const uint32_t slotIdx = static_cast<uint32_t>(bo - fBos);
        bo->pinCount++;
        IOMemoryDescriptor *md = bo->md;
        const uint64_t bytes = bo->bytes;
        const bool readOnly = bo->readOnly;
        uint64_t oldIova = 0ULL;
        uint64_t oldBytes = 0ULL;
        if (bo->mapped) {
            oldIova = bo->iova;
            oldBytes = bo->bytes;
            bo->mapped = false;
            accountUnmapLocked(bo);
        }
        IOLockUnlock(fLock);

        if (oldBytes)
            x1eGpuUnmapClientPages(oldIova, oldBytes);

        uint64_t t0 = mach_absolute_time();
        // X1E80100 Adreno X1-85 passed bidirectional hardware IO-coherency test:
        // map ALL owned and imported BOs (including writable WindowServer IOSurfaces)
        // WB+InnerShareable so GPU writes snoop CPU caches directly, eliminating
        // stale cache-line ghosting when X1EGopDisplay reads IOSurface via kIOMapCopybackCache.
        bool mapWb = true;
        uint32_t mapSh = 3u;
        IOReturn ret = x1eGpuMapClientPages(in->iova, md, bytes, mapWb, mapSh, readOnly);
        uint64_t dtNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dtNs);
        __atomic_fetch_add(&gPerfMaps, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gPerfMapNs, dtNs, __ATOMIC_RELAXED);

        bool undoNewMap = false;
        bool didDetach = false;
        bool freedMidMap = false;
        DetachedBo detached{};

        IOLockLock(fLock);
        ClientBo *pinnedBo = &fBos[slotIdx];
        if (pinnedBo->pinCount > 0u)
            pinnedBo->pinCount--;
        if (pinnedBo->pendingFree) {
            freedMidMap = true;
            if (ret == kIOReturnSuccess)
                undoNewMap = true;
            if (pinnedBo->pinCount == 0u) {
                detachBoSlotLocked(pinnedBo, detached);
                didDetach = true;
            }
        } else if (ret == kIOReturnSuccess) {
            if (pinnedBo->mapped) {
                // Defensive cleanup if another thread raced BoMap on the same handle
                oldIova = pinnedBo->iova;
                oldBytes = pinnedBo->bytes;
                pinnedBo->mapped = false;
                accountUnmapLocked(pinnedBo);
            } else {
                oldBytes = 0ULL;
            }
            pinnedBo->mapped = true;
            pinnedBo->iova   = in->iova;
            out->iova        = in->iova;
            args->structureOutputSize = sizeof(*out);
            fMappedBytes += pinnedBo->bytes;
            fMappedBos++;
            if (pinnedBo->imported) fMappedImported += pinnedBo->bytes;
            if (fMappedBytes > fMappedPeak) {
                __atomic_store_n(&fMappedPeak, fMappedBytes, __ATOMIC_RELAXED);
                fPeakImported = fMappedImported;
            }
            if (fMappedBytes >= fVaSize - fVaSize / 4)
                dumpVaLocked("75%");
        } else {
            oldBytes = 0ULL;
            fMapFails++;
            dumpVaLocked("map-fail");
        }
        IOLockUnlock(fLock);

        if (undoNewMap)
            x1eGpuUnmapClientPages(in->iova, bytes);
        if (!freedMidMap && oldBytes)
            x1eGpuUnmapClientPages(oldIova, oldBytes);
        if (didDetach)
            finalizeDetachedBo(detached);
        if (freedMidMap) {
            publishVa(false);
            return kIOReturnNotFound;
        }
        publishVa(ret != kIOReturnSuccess);
        return ret;
    }

    case NativeAdrenoMethodBoFree: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiBoFree))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiBoFree *>(args->structureInput);
        unbindScanoutUbwcByHandle(fClientId, in->handle);
        bool found = false;
        bool didDetach = false;
        DetachedBo detached{};
        IOLockLock(fLock);
        ClientBo *bo = findBoLocked(in->handle);
        if (bo) {
            found = true;
            if (fHandleIndex && bo->handle)
                fHandleIndex->remove(bo->handle);
            bo->handle = 0;
            bo->pendingFree = true;
            if (bo->pinCount == 0u) {
                detachBoSlotLocked(bo, detached);
                didDetach = true;
            }
        }
        IOLockUnlock(fLock);
        if (didDetach)
            finalizeDetachedBo(detached);
        publishVa(false);
        return found ? kIOReturnSuccess : kIOReturnNotFound;
    }

    case NativeAdrenoMethodBoCpuMap: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiBoCpuMap) ||
            args->structureOutputSize < sizeof(NativeAdrenoAbiBoCpuMapReply))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiBoCpuMap *>(args->structureInput);
        auto *out = static_cast<NativeAdrenoAbiBoCpuMapReply *>(args->structureOutput);
        IOLockLock(fLock);
        ClientBo *bo = findBoLocked(in->handle);
        if (!bo || bo->imported) {
            IOLockUnlock(fLock);
            return kIOReturnNotFound;
        }
        if (!bo->cpuToken)
            bo->cpuToken = fNextToken++;
        out->token    = bo->cpuToken;
        out->reserved = 0;
        out->bytes    = bo->bytes;
        IOLockUnlock(fLock);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodBoCpuUnmap: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiBoCpuUnmap))
            return kIOReturnBadArgument;
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodSubmit:
    case NativeAdrenoMethodSubmitManifest:
    case NativeAdrenoMethodSubmitManifestFlex: {
        const NativeAdrenoAbiSubmitBuffer *submitBufs = nullptr;
        uint32_t bufferCount = 0;
        uint64_t queue = 0;
        uint64_t waitFence = 0;
        uint64_t waitTimeoutNs = 0;
        uint32_t writeCount = 0;
        const NativeAdrenoAbiSubmitAccess *accesses = nullptr;
        uint32_t accessCount = 0;
        bool writesComplete = false;
        uint32_t manifestFlags = 0;
        if (selector == NativeAdrenoMethodSubmitManifestFlex) {
            if (args->structureInputSize < sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) ||
                args->structureOutputSize < sizeof(NativeAdrenoAbiSubmitReply) ||
                !args->structureInput)
                return kIOReturnBadArgument;
            const auto *hdr = static_cast<const NativeAdrenoAbiSubmitManifestFlexHdr *>(args->structureInput);
            if (!hdr->buffer_count || hdr->buffer_count > NativeAdrenoAbiMaxManifestFlexBuffers ||
                hdr->access_count > NativeAdrenoAbiMaxManifestFlexAccesses ||
                hdr->buffer_count + hdr->access_count > NativeAdrenoAbiMaxManifestFlexEntries)
                return kIOReturnBadArgument;
            const size_t expectedBytes = sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) +
                static_cast<size_t>(hdr->buffer_count) * sizeof(NativeAdrenoAbiSubmitBuffer) +
                static_cast<size_t>(hdr->access_count) * sizeof(NativeAdrenoAbiSubmitAccess);
            if (args->structureInputSize != expectedBytes)
                return kIOReturnBadArgument;
            const auto *raw = static_cast<const uint8_t *>(args->structureInput);
            submitBufs = reinterpret_cast<const NativeAdrenoAbiSubmitBuffer *>(
                raw + sizeof(NativeAdrenoAbiSubmitManifestFlexHdr));
            accesses = reinterpret_cast<const NativeAdrenoAbiSubmitAccess *>(
                raw + sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) +
                static_cast<size_t>(hdr->buffer_count) * sizeof(NativeAdrenoAbiSubmitBuffer));
            accessCount = hdr->access_count;
            manifestFlags = hdr->manifest_flags;
            writesComplete = x1e_gpu::manifestListsAllWrites(manifestFlags);
            bufferCount   = hdr->buffer_count;
            queue         = hdr->queue;
            waitFence     = hdr->wait_fence;
            waitTimeoutNs = hdr->wait_timeout_ns;
            __atomic_fetch_add(&gPerfManifestSubmits, 1ULL, __ATOMIC_RELAXED);
            __atomic_fetch_add(&gPerfManifestFlexSubmits, 1ULL, __ATOMIC_RELAXED);
        } else if (selector == NativeAdrenoMethodSubmitManifest) {
            if (args->structureInputSize != sizeof(NativeAdrenoAbiSubmitManifest) ||
                args->structureOutputSize < sizeof(NativeAdrenoAbiSubmitReply))
                return kIOReturnBadArgument;
            const auto *m = static_cast<const NativeAdrenoAbiSubmitManifest *>(args->structureInput);
            if (m->access_count > NativeAdrenoAbiMaxManifestAccesses)
                return kIOReturnBadArgument;
            accesses = m->accesses;
            accessCount = m->access_count;
            manifestFlags = m->manifest_flags;
            writesComplete = x1e_gpu::manifestListsAllWrites(manifestFlags);
            submitBufs    = m->base.buffers;
            bufferCount   = m->base.buffer_count;
            queue         = m->base.queue;
            waitFence     = m->base.wait_fence;
            waitTimeoutNs = m->base.wait_timeout_ns;
            __atomic_fetch_add(&gPerfManifestSubmits, 1ULL, __ATOMIC_RELAXED);
        } else {
            if (args->structureInputSize != sizeof(NativeAdrenoAbiSubmit) ||
                args->structureOutputSize < sizeof(NativeAdrenoAbiSubmitReply))
                return kIOReturnBadArgument;
            const auto *in = static_cast<const NativeAdrenoAbiSubmit *>(args->structureInput);
            submitBufs    = in->buffers;
            bufferCount   = in->buffer_count;
            queue         = in->queue;
            waitFence     = in->wait_fence;
            waitTimeoutNs = in->wait_timeout_ns;
        }
        if (manifestFlags & x1e_gpu::kManifestTooMany)
            __atomic_fetch_add(&gPerfManifestTooMany, 1ULL, __ATOMIC_RELAXED);
        if (manifestFlags & x1e_gpu::kManifestUnresolved)
            __atomic_fetch_add(&gPerfManifestUnresolved, 1ULL, __ATOMIC_RELAXED);
        auto *out = static_cast<NativeAdrenoAbiSubmitReply *>(args->structureOutput);
        if (!bufferCount || bufferCount > NativeAdrenoAbiMaxBuffers)
            return kIOReturnBadArgument;
        if (waitFence) {
            IOReturn wr = x1eGpuWaitFence(waitFence, waitTimeoutNs);
            if (wr != kIOReturnSuccess) return wr;
        }
        x1e_raw::ScratchLease scratch(fRaw);
        if (!scratch.data) {
            __atomic_add_fetch(&gRawAllocErrors,1ULL,__ATOMIC_RELAXED);
            return kIOReturnNoMemory;
        }
        auto *iovas = scratch.data->iovas;
        auto *dwords = scratch.data->dwords;
        auto *writePas = scratch.data->writePas;
        for (uint32_t i = 0; i < bufferCount; i++) {
            if (!submitBufs[i].bytes || (submitBufs[i].bytes & 3ULL))
                return kIOReturnBadArgument;
            iovas[i]  = submitBufs[i].iova;
            dwords[i] = static_cast<uint32_t>(submitBufs[i].bytes >> 2);
        }
        // Keep the original display write-PA list independent of cross-ring hazards.
        // Partial manifests protect their declared imports only. Do not global-wait.
        const bool track = x1eGpuTracksRingDeps();
        if (track && (!accesses || (manifestFlags & 3u) != 3u || (manifestFlags & 0xff00u)))
            x1eGpuCountIncompleteManifest();
        x1e_raw::Batch batch{scratch.data->items,0,&fRaw->ledger};
        auto releasePins = [&]() {
            if (batch.count) {
                IOLockLock(fLock);
                for (uint32_t i = 0; i < batch.count; ++i) {
                    ClientBo *bo = &fBos[batch.items[i].slot];
                    --bo->submitPins;
                    if (--bo->pinCount == 0u && bo->pendingFree) {
                        DetachedBo db{};
                        detachBoSlotLocked(bo,db);
                        IOLockUnlock(fLock);
                        finalizeDetachedBo(db);
                        if (i + 1u == batch.count) return;
                        IOLockLock(fLock);
                    }
                }
                IOLockUnlock(fLock);
            }
        };
        IOReturn valid = kIOReturnSuccess;
        if (accessCount > 0u) {
            IOLockLock(fLock);
            for (uint32_t index = 0; index < accessCount; ++index) {
                const auto &access = accesses[index];
                const bool write = (access.pages_and_flags & NativeAdrenoAccessWrite) != 0;
                if (!track && !write) continue;
                ClientBo *bo = findBoLocked(access.handle);
                if (!bo) {
                    if (track) { valid = kIOReturnNotFound; break; }
                    writesComplete = false;
                    continue;
                }
                if (track && bo->imported) {
                    const uint32_t n = access.pages_and_flags & 0x3fffffffu;
                    const uint32_t first = access.offset_pages;
                    if (!n || (!write && !(access.pages_and_flags & NativeAdrenoAccessRead)) ||
                        uint64_t(first) + n > (bo->bytes >> 12)) {
                        valid = kIOReturnBadArgument;
                        break;
                    }
                    if (!bo->rawMap || !bo->mapped || bo->pinCount == UINT32_MAX) {
                        valid = kIOReturnNotReady;
                        break;
                    }
                    ++bo->pinCount;
                    ++bo->submitPins;
                    batch.items[batch.count++] = x1e_raw::Access{
                        {bo->rawMap, first, first+n}, uint32_t(bo-fBos), write};
                }
                if (!write) continue;
                ++bo->surfaceGen;
                const uint64_t page = bo->writePage(static_cast<uint64_t>(access.offset_pages) << 12);
                if (page && writeCount < NativeAdrenoAbiMaxManifestFlexAccesses)
                    writePas[writeCount++] = page;
                else
                    writesComplete = false;
            }
            IOLockUnlock(fLock);
            if (valid != kIOReturnSuccess) {
                releasePins();
                __atomic_add_fetch(&gRawInvalid,1ULL,__ATOMIC_RELAXED);
                return valid;
            }
        }
        const int32_t fg = __atomic_load_n(&fPriorityFg, __ATOMIC_RELAXED);
        const int32_t bg = __atomic_load_n(&fPriorityBg, __ATOMIC_RELAXED);
        const int32_t role = fTask ? static_cast<int32_t>(task_get_gpu_role(fTask)) : 0;
        int32_t effPriority = x1e_gpu::resolveEffectivePriority(fg, bg, role);
        if (x1eGpuGetPreemptMode() >= 3u) {
            // 5.26: kernel-enforced WindowServer-exclusive Ring 0 isolation.
            effPriority = fIsWindowServer ? 5 : ((effPriority == 5) ? 1 : effPriority);
        }
        const uint64_t queueId = (fClientId << 32) | (queue & 0xFFFFFFFFULL);
        uint64_t fence = 0;
        uint32_t ringIdx = 0u;
        if (gScanoutUbwcLock && gScanoutUbwc.hasBindings()) {
            uint64_t sidecarPas[x1e_gpu::ScanoutUbwcTable::kSlots] = {};
            IOLockLock(gScanoutUbwcLock);
            const uint32_t sn = gScanoutUbwc.collectClientFirstPas(fClientId, sidecarPas, x1e_gpu::ScanoutUbwcTable::kSlots);
            IOLockUnlock(gScanoutUbwcLock);
            for (uint32_t si = 0; si < sn; ++si) {
                uint32_t index = 0;
                while (index < writeCount && writePas[index] != sidecarPas[si])
                    ++index;
                if (index < writeCount)
                    continue;
                if (writeCount == NativeAdrenoAbiMaxManifestFlexAccesses) {
                    writesComplete = false;
                    break;
                }
                writePas[writeCount++] = sidecarPas[si];
            }
        }
        X1ER1Pace pace{};
        IOReturn ret = x1eGpuSubmitIbs(iovas, dwords, bufferCount, &fence, queueId, effPriority,
                                     &ringIdx, writePas, writeCount, writesComplete,
                                     batch.count ? &batch : nullptr,
                                     fIsWindowServer ? nullptr : &pace);
        releasePins();
        if (ret == kIOReturnSuccess) {
            scanWatchWrites(writePas, writeCount);
            if (ringIdx != 0u || writeCount == 0u)
                x1eGmuNotifyCompute();
            out->fence = fence;
            args->structureOutputSize = sizeof(*out);
            __atomic_fetch_add(&gPerfSubmits, 1, __ATOMIC_RELAXED);
            // Accepted and published. Pacing cannot alter success or the fence.
            if (pace.limit) x1eGpuPaceR1(pace);
        }
        return ret;
    }

    case NativeAdrenoMethodGetSurfaceGen: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiSurfaceGenQuery) ||
            args->structureOutputSize < sizeof(NativeAdrenoAbiSurfaceGenReply))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiSurfaceGenQuery *>(args->structureInput);
        auto *out = static_cast<NativeAdrenoAbiSurfaceGenReply *>(args->structureOutput);
        IOLockLock(fLock);
        ClientBo *bo = findBoLocked(in->handle);
        if (!bo) {
            IOLockUnlock(fLock);
            return kIOReturnNotFound;
        }
        out->surface_gen = bo->surfaceGen;
        IOLockUnlock(fLock);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodWaitFence: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiWaitFence))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiWaitFence *>(args->structureInput);
        uint64_t t0 = mach_absolute_time();
        IOReturn ret = x1eGpuWaitFence(in->fence, in->timeout_ns);
        uint64_t dtNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dtNs);
        __atomic_fetch_add(&gPerfWaits, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gPerfWaitNs, dtNs, __ATOMIC_RELAXED);
        uint64_t curMax = __atomic_load_n(&gPerfWaitMaxNs, __ATOMIC_RELAXED);
        if (dtNs > curMax) __atomic_store_n(&gPerfWaitMaxNs, dtNs, __ATOMIC_RELAXED);
        return ret;
    }

    case NativeAdrenoMethodGetTimestamp: {
        if (args->structureOutputSize < sizeof(NativeAdrenoAbiTimestamp))
            return kIOReturnBadArgument;
        auto *out = static_cast<NativeAdrenoAbiTimestamp *>(args->structureOutput);
        out->ticks = x1eGpuReadTimestamp();
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodGetStatus: {
        if (args->structureOutputSize < sizeof(NativeAdrenoAbiStatus))
            return kIOReturnBadArgument;
        auto *out = static_cast<NativeAdrenoAbiStatus *>(args->structureOutput);
        out->faults   = x1eGpuFaultCount();
        out->suspends = x1eGpuSuspendCount();
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodSetMetadata: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiMetadata))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiMetadata *>(args->structureInput);
        if (in->bytes > NativeAdrenoAbiMetadataBytes) return kIOReturnBadArgument;
        IOLockLock(fLock);
        ClientBo *bo = findBoLocked(in->handle);
        if (bo) {
            bo->metaLen = in->bytes;
            if (in->bytes) memcpy(bo->meta, in->text, in->bytes);
        }
        IOLockUnlock(fLock);
        return bo ? kIOReturnSuccess : kIOReturnNotFound;
    }

    case NativeAdrenoMethodGetMetadata: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiMetadata) ||
            args->structureOutputSize < sizeof(NativeAdrenoAbiMetadata))
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiMetadata *>(args->structureInput);
        auto *out = static_cast<NativeAdrenoAbiMetadata *>(args->structureOutput);
        IOLockLock(fLock);
        ClientBo *bo = findBoLocked(in->handle);
        if (!bo) {
            IOLockUnlock(fLock);
            return kIOReturnNotFound;
        }
        memset(out, 0, sizeof(*out));
        out->handle = bo->handle;
        out->bytes  = bo->metaLen;
        if (bo->metaLen) memcpy(out->text, bo->meta, bo->metaLen);
        IOLockUnlock(fLock);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodCreateQueue: {
        if (args->structureOutputSize < sizeof(NativeAdrenoAbiQueueReply))
            return kIOReturnBadArgument;
        auto *out = static_cast<NativeAdrenoAbiQueueReply *>(args->structureOutput);
        IOLockLock(fLock);
        out->queue = fNextQueue++;
        IOLockUnlock(fLock);
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodSetPriority: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiPriority) || !args->structureInput)
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiPriority *>(args->structureInput);
        if (in->foreground > 5u || in->background > 5u || in->foreground == 3u)
            return kIOReturnBadArgument;
        __atomic_store_n(&fPriorityFg, static_cast<int32_t>(in->foreground), __ATOMIC_RELAXED);
        __atomic_store_n(&fPriorityBg, static_cast<int32_t>(in->background), __ATOMIC_RELAXED);
        if (__atomic_fetch_add(&gPriorityLogs, 1u, __ATOMIC_RELAXED) < 16u) {
            const int32_t role = fTask ? static_cast<int32_t>(task_get_gpu_role(fTask)) : 0;
            IOLog("[x1e-gpu] SetPriority client=%llu fg=%u bg=%u role=%d\n",
                  static_cast<unsigned long long>(fClientId), in->foreground, in->background, role);
        }
        return kIOReturnSuccess;
    }

    case NativeAdrenoMethodCloseQueue:
    case NativeAdrenoMethodNote:
        return kIOReturnSuccess;

    case NativeAdrenoMethodBindScanoutUbwc: {
        if (args->structureInputSize != sizeof(NativeAdrenoAbiBindScanoutUbwc) || !args->structureInput)
            return kIOReturnBadArgument;
        const auto *in = static_cast<const NativeAdrenoAbiBindScanoutUbwc *>(args->structureInput);
        if (!in->iosurface_id || in->flags != 0u)
            return kIOReturnBadArgument;
        if (!gScanoutUbwcLock)
            return kIOReturnNotReady;
        if (in->bo_handle == 0ULL) {
            void *removedMd = nullptr;
            IOLockLock(gScanoutUbwcLock);
            (void)gScanoutUbwc.unbindBySurfaceId(fClientId, in->iosurface_id, &removedMd);
            IOLockUnlock(gScanoutUbwcLock);
            if (removedMd)
                static_cast<IOMemoryDescriptor *>(removedMd)->release();
            return kIOReturnSuccess;
        }
        if (in->format != 0u)
            return kIOReturnBadArgument;
        IOMemoryDescriptor *md = nullptr;
        uint64_t boBytes = 0ULL;
        uint64_t firstPa = 0ULL;
        bool boMapped = false;
        uint64_t boIova = 0ULL;
        uint32_t slotIdx = 0u;
        bool pinned = false;
        IOLockLock(fLock);
        ClientBo *bo = findBoLocked(in->bo_handle);
        if (bo && !bo->imported && !bo->readOnly && bo->md) {
            boBytes = bo->bytes;
            boMapped = bo->mapped;
            boIova = bo->iova;
            if (x1e_gpu::validateScanoutUbwcGeom(in->width, in->height, in->pixel_offset,
                                                 in->pixel_stride, in->meta_stride, boBytes)) {
                firstPa = bo->md->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
                if (firstPa && (firstPa & 0xFFFULL) == 0ULL) {
                    md = bo->md;
                    md->retain();
                    slotIdx = static_cast<uint32_t>(bo - fBos);
                    bo->pinCount++;
                    pinned = true;
                }
            }
        }
        IOLockUnlock(fLock);
        if (!md)
            return kIOReturnBadArgument;
        cleanInvalidateMd(md, boBytes);
        IOReturn remapRc = kIOReturnSuccess;
        if (boMapped && boIova) {
            remapRc = x1eGpuRemapClientPagesNonCoherent(boIova, md, boBytes);
        }
        bool freedMid = false;
        bool didDetach = false;
        DetachedBo detached{};
        if (pinned) {
            IOLockLock(fLock);
            ClientBo *pinnedBo = &fBos[slotIdx];
            if (pinnedBo->pinCount > 0u)
                pinnedBo->pinCount--;
            if (pinnedBo->pendingFree) {
                freedMid = true;
                if (pinnedBo->pinCount == 0u) {
                    detachBoSlotLocked(pinnedBo, detached);
                    didDetach = true;
                }
            }
            IOLockUnlock(fLock);
        }
        if (didDetach)
            finalizeDetachedBo(detached);
        if (freedMid) {
            md->release();
            return kIOReturnNotFound;
        }
        if (remapRc != kIOReturnSuccess) {
            md->release();
            return remapRc;
        }
        IOLog("[x1e-gpu] G4e bind sid=%u handle=%llu iova=%#llx pa0=%#llx bytes=%llu mapped=%u (NC remapped)\n",
              in->iosurface_id, static_cast<unsigned long long>(in->bo_handle),
              static_cast<unsigned long long>(boIova), static_cast<unsigned long long>(firstPa),
              static_cast<unsigned long long>(boBytes), boMapped ? 1u : 0u);
        void *replacedMd = nullptr;
        IOLockLock(gScanoutUbwcLock);
        const bool ok = gScanoutUbwc.bind(fClientId, in->bo_handle, in->iosurface_id,
                                          md, firstPa, boBytes,
                                          in->width, in->height,
                                          in->pixel_offset, in->pixel_stride, in->meta_stride,
                                          in->format, &replacedMd);
        IOLockUnlock(gScanoutUbwcLock);
        if (!ok) {
            md->release();
            return kIOReturnBadArgument;
        }
        if (replacedMd)
            static_cast<IOMemoryDescriptor *>(replacedMd)->release();
        return kIOReturnSuccess;
    }

    default:
        return kIOReturnUnsupported;
    }
}

static NativeAdrenoGpuPublished *gPublishedService = nullptr;
static bool gGpuSysctlsRegistered = false;

static int x1eGpuDcvsSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(static_cast<volatile int32_t *>(arg1), __ATOMIC_RELAXED));
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    const int minVal = (arg2 >> 16) & 0xFFFF;
    const int maxVal = arg2 & 0xFFFF;
    if (value < minVal || value > maxVal)
        return EINVAL;
    __atomic_store_n(static_cast<volatile int32_t *>(arg1), static_cast<int32_t>(value), __ATOMIC_RELEASE);
    return 0;
}

static int x1eGpuOppSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg2;
    int value = static_cast<int>(__atomic_load_n(static_cast<volatile int32_t *>(arg1), __ATOMIC_RELAXED));
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    const int maxOpp = static_cast<int>(x1eGmuGetMaxAllowedOpp());
    if (value < 0 || value > maxOpp)
        return EINVAL;
    __atomic_store_n(static_cast<volatile int32_t *>(arg1), static_cast<int32_t>(value), __ATOMIC_RELEASE);
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_opp_lock,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  const_cast<int32_t *>(&gX1EGpuOppLock), 0,
                  x1eGpuOppSysctl, "I",
                  "X1E P-2: lock GPU OPP (0=auto DCVS, 1..effMaxOpp=fixed OPP)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_dcvs_target,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  const_cast<int32_t *>(&gX1EGpuDcvsTarget), (10 << 16) | 90,
                  x1eGpuDcvsSysctl, "I",
                  "X1E P-2: GPU DCVS target utilization percent (10..90)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_dcvs_swap_opp,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  const_cast<int32_t *>(&gX1EGpuDcvsSwapOpp), 0,
                  x1eGpuOppSysctl, "I",
                  "X1E P-2: minimum GPU OPP during active swaps (0=off, 1..effMaxOpp)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_anim_opp,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  const_cast<int32_t *>(&gX1EGpuAnimOpp), 0,
                  x1eGpuOppSysctl, "I",
                  "X1E 5.36: minimum GPU OPP during sustained >=25fps animations (0=off, 1..effMaxOpp)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_compute_boost,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  const_cast<int32_t *>(&gX1EGpuComputeBoost), 0,
                  x1eGpuOppSysctl, "I",
                  "X1E B4: compute DCVS floor OPP on compute submits (0=off, 1..effMaxOpp)");

static int x1eGpuPreemptModeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = static_cast<int>(x1eGpuGetPreemptMode());
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value < 0 || value > 3)
        return EINVAL;
    x1eGpuSetPreemptMode(static_cast<uint32_t>(value));
    return 0;
}

static int x1eGpuR1PaceSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = static_cast<int>(x1eGpuGetR1PaceMs());
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value != 4 && value != 16 && value != 40) return EINVAL;
    x1eGpuSetR1PaceMs(static_cast<uint32_t>(value));
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_r1_pace_ms,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, x1eGpuR1PaceSysctl, "I",
                  "X1E mode 3 Ring 1 producer pacing maximum ms (4, 16, 40)");

static int x1eGpuR1DepthSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = static_cast<int>(x1eGpuGetR1DepthLimit());
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || value > 64) return EINVAL;
    x1eGpuSetR1DepthLimit(static_cast<uint32_t>(value));
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_r1_depth,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, x1eGpuR1DepthSysctl, "I",
                  "X1E mode 3 Ring 1 producer pacing threshold (0=off, 1..64)");

static int x1eGpuPreemptAgingSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = static_cast<int>(x1eGpuGetPreemptAgingUs());
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value < 1000 || value > 500000)
        return EINVAL;
    x1eGpuSetPreemptAgingUs(static_cast<uint32_t>(value));
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_preempt,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuPreemptModeSysctl, "I",
                  "X1E 4.52: dual-ring GPU preemption mode (0=off, 1=low-bg, 2=ws-ring0)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_preempt_aging_us,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuPreemptAgingSysctl, "I",
                  "X1E 4.52: Ring 1 anti-starvation aging threshold in us (1000..500000)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ddr_bw_floor,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  const_cast<int32_t *>(&gX1EDdrBwFloor), (0 << 16) | 1,
                  x1eGpuDcvsSysctl, "I",
                  "X1E M3/S1: independent MC0/SH0 DDR bandwidth floor voting (0=off, 1=on)");

static int x1eGpu2mPagesSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = x1eGpuGet2mPages() ? 1 : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value != 0 && value != 1)
        return EINVAL;
    x1eGpuSet2mPages(value != 0);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_2m_pages,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpu2mPagesSysctl, "I",
                  "X1E M1: GPU SMMU CB0 2 MiB L2 block pages (0=off, 1=on)");

static int x1eGpuTlbVaSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = x1eGpuGetTlbVa() ? 1 : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value != 0 && value != 1)
        return EINVAL;
    x1eGpuSetTlbVa(value != 0);
    x1eAdrenoServiceRefreshTelemetry();
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_tlb_va,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuTlbVaSysctl, "I",
                  "X1E 5.12: GPU SMMU CB0 per-VA TLBIVAL for <=1 MiB unmaps (0=TLBIALL, 1=TLBIVAL)");

static int x1eGpuLlccSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = x1eGpuGetLlcc() ? 1 : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value != 0 && value != 1)
        return EINVAL;
    x1eGpuSetLlcc(value != 0);
    x1eAdrenoServiceRefreshTelemetry();
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_llcc,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuLlccSysctl, "I",
                  "X1E Wave2: GPU GBIF_SCACHE_CNTL0/1 LLCC SCID=9 tagging (0=off, 1=on)");

static int x1eGpuLlccProbeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    if (req->newptr)
        return EPERM;
    char buf[256] = {};
    x1eGpuProbeLlcc(buf, sizeof(buf));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_llcc_probe,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuLlccProbeSysctl, "A",
                  "X1E M2a: on-demand read-only LLCC status probe (0x25000000)");

static int x1eGpuSlumberSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = __atomic_load_n(&gX1EGpuSlumberMode, __ATOMIC_ACQUIRE);
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value < 0 || value > 2)
        return EINVAL;
    if (value == 2) {
        x1eGpuTryEnterSlumber(true);
        x1eAdrenoServiceRefreshTelemetry();
        return 0;
    }
    __atomic_store_n(&gX1EGpuSlumberMode, value, __ATOMIC_RELEASE);
    if (value == 0 && x1eGpuIsSlumbering())
        x1eGpuWakeFromSlumber();
    x1eAdrenoServiceRefreshTelemetry();
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_slumber,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuSlumberSysctl, "I",
                  "X1E G-2a: GMU Slumber power collapse (0=off/wake, 1=auto, 2=force-enter now)");

static int x1eGpuSlumberStatsSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    if (req->newptr)
        return EPERM;
    X1EGpuSlumberStats ss{};
    x1eGpuGetSlumberStats(&ss);
    char buf[256] = {};
    snprintf(buf, sizeof(buf),
             "mode=%d slumber=%d gx=%d entries=%llu wakes=%llu warm=%llu cold=%llu fail=%llu last_sleep_ms=%llu total_sleep_ms=%llu last_wake_us=%llu max_wake_us=%llu cur_mhz=%u",
             __atomic_load_n(&gX1EGpuSlumberMode, __ATOMIC_ACQUIRE),
             ss.slumbering ? 1 : 0,
             ss.gxPowered ? 1 : 0,
             static_cast<unsigned long long>(ss.entries),
             static_cast<unsigned long long>(ss.wakes),
             static_cast<unsigned long long>(ss.warmWakes),
             static_cast<unsigned long long>(ss.coldFallbackWakes),
             static_cast<unsigned long long>(ss.failures),
             static_cast<unsigned long long>(ss.lastSleepMs),
             static_cast<unsigned long long>(ss.totalSleepMs),
             static_cast<unsigned long long>(ss.lastWakeUs),
             static_cast<unsigned long long>(ss.maxWakeUs),
             x1eGmuGetCurMHz());
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_slumber_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuSlumberStatsSysctl, "A",
                  "X1E G-2a: GMU Slumber statistics and live GX power state");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_sleep_clk,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  const_cast<int32_t *>(&gX1EGpuSleepClkGate), (0 << 16) | 1,
                  x1eGpuDcvsSysctl, "I",
                  "X1E M3: gate GPU non-retained & DDR/MEMNOC clocks in system sleep (0=off, 1=on)");

static int x1eGpuRsccStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    char buf[192] = {};
    x1eGmuFormatRsccStats(buf, sizeof(buf));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_rscc_sleep,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  const_cast<int32_t *>(&gX1EGpuRsccSleep), (0 << 16) | 2,
                  x1eGpuDcvsSysctl, "I",
                  "X1E R2/R4.0: GPU RSCC/PDC sleep (0=off, 1=RSCC PDC_SLEEP, 2=+CX_GDSC HW_CTRL)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_rscc_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuRsccStatsSysctl, "A",
                  "X1E R2: GPU RSCC/PDC sleep stop/start telemetry");

static int x1eGpuTlbBatchSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = x1eGpuGetTlbBatch() ? 1 : 0;
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    if (value != 0 && value != 1)
        return EINVAL;
    x1eGpuSetTlbBatch(value != 0);
    x1eAdrenoServiceRefreshTelemetry();
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_tlb_batch,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuTlbBatchSysctl, "I",
                  "X1E Route 2: bounded deferred CB0 TLB invalidation batching (0=off, 1=on)");

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_contig2m_alloc,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  const_cast<int32_t *>(&gX1EGpuContig2mAlloc), (0 << 16) | 1,
                  x1eGpuDcvsSysctl, "I",
                  "X1E Route 2: synchronous 2 MiB contiguous BO alloc attempt (0=off, 1=on)");

static int x1eGpuOcMaxOppSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int value = static_cast<int>(__atomic_load_n(&gX1EGpuOcMaxOpp, __ATOMIC_ACQUIRE));
    int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr)
        return error;
    const int cmdMax = static_cast<int>(x1eGmuGetCmdDbMaxOpp());
    if (value != 0 && (value < 11 || value > cmdMax))
        return EINVAL;
    __atomic_store_n(&gX1EGpuOcMaxOpp, static_cast<int32_t>(value), __ATOMIC_RELEASE);
    x1eAdrenoServiceRefreshTelemetry();
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_oc_max_opp,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuOcMaxOppSysctl, "I",
                  "X1E Route 2: optional GPU OC ceiling OPP (0=fuse-safe, 11..cmdDbMaxOpp)");

static int x1eGpuFuseInfoSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    if (req->newptr)
        return EPERM;
    X1EGpuFuseInfo fi{};
    x1eGmuGetFuseInfo(&fi);
    char buf[256] = {};
    snprintf(buf, sizeof(buf),
             "ok=%u raw=%#x bin=%u fuseMax=%u cmdDbMax=%u maxGfxLvl=%u ocMax=%u effMax=%u tmCap=%d votes=[11:%#x 12:%#x 13:%#x]",
             fi.fuseReadOk ? 1u : 0u,
             fi.rawWord,
             fi.speedBin,
             fi.fuseMaxOpp,
             fi.cmdDbMaxOpp,
             fi.maxGfxLevel,
             fi.ocMaxOpp,
             fi.effMaxOpp,
             static_cast<int>(__atomic_load_n(&x1e_gpu_thermal_max_opp, __ATOMIC_RELAXED)),
             fi.oppVotes[0], fi.oppVotes[1], fi.oppVotes[2]);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_gpu_fuse_info,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0,
                  x1eGpuFuseInfoSysctl, "A",
                  "X1E Route 2: QFPROM speed-bin fuse, cmd-db max OPP, and thermal/OC ceilings");

void x1eAdrenoServicePublish()
{
    if (gPublishedService) return;
    uint32_t contig2mArg = 0u;
    PE_parse_boot_argn("x1e-gpu-contig2m-alloc", &contig2mArg, sizeof(contig2mArg));
    __atomic_store_n(&gX1EGpuContig2mAlloc, contig2mArg ? 1 : 0, __ATOMIC_RELEASE);
    auto *svc = new NativeAdrenoGpuPublished;
    if (!svc || !svc->init()) {
        if (svc) svc->release();
        IOLog("[x1e-gpu] NativeAdrenoGpuPublished init failed\n");
        return;
    }
    if (!svc->attach(IOService::getResourceService())) {
        svc->release();
        IOLog("[x1e-gpu] NativeAdrenoGpuPublished attach failed\n");
        return;
    }
    svc->registerService();
    gPublishedService = svc;
    if (!gGpuSysctlsRegistered) {
        sysctl_register_oid(&sysctl__debug_x1e_gpu_opp_lock);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_dcvs_target);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_dcvs_swap_opp);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_anim_opp);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_compute_boost);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_preempt);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_preempt_aging_us);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_r1_depth);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_r1_pace_ms);
        sysctl_register_oid(&sysctl__debug_x1e_ddr_bw_floor);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_2m_pages);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_tlb_va);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_llcc);
        sysctl_register_oid(&sysctl__debug_x1e_llcc_probe);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_slumber);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_slumber_stats);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_sleep_clk);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_rscc_sleep);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_rscc_stats);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_tlb_batch);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_contig2m_alloc);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_oc_max_opp);
        sysctl_register_oid(&sysctl__debug_x1e_gpu_fuse_info);
        gGpuSysctlsRegistered = true;
    }
    x1eAdrenoServiceRefreshTelemetry();
    IOLog("[x1e-gpu] *** NativeAdrenoGpuPublished registered on IOResources (ABI v%u, chip 0x43050c01) ***\n",
          NativeAdrenoAbiVersion);
}

void x1eAdrenoServiceRefreshTelemetry()
{
    NativeAdrenoGpuPublished *svc = gPublishedService;
    if (!svc) return;
    X1EGpuIrqStats irq{};
    X1EGpuDcvsStats dcvs{};
    X1EGpuRecoveryStats rec{};
    x1eGpuGetIrqStats(&irq);
    x1eGmuGetDcvsStats(&dcvs);
    x1eGpuGetRecoveryStats(&rec);
    svc->setProperty("X1EGpuIrqEnabled", irq.enabled);
    svc->setProperty("X1EGpuIrqTotal", irq.irqTotal, 64);
    svc->setProperty("X1EGpuIrqFence", irq.irqFence, 64);
    svc->setProperty("X1EGpuIrqWakes", irq.waitWakes, 64);
    svc->setProperty("X1EGpuIrqTimeouts", irq.waitTimeouts, 64);
    svc->setProperty("X1EGpuDcvsEnabled", dcvs.enabled);
    svc->setProperty("X1EGpuOppIdx", dcvs.curOpp, 32);
    svc->setProperty("X1EGpuFreqMHz", dcvs.curMHz, 32);
    svc->setProperty("X1EGpuBwIdx", dcvs.curBwIdx, 32);
    svc->setProperty("X1EGpuDcvsBusyPct", dcvs.busyPct, 32);
    svc->setProperty("X1EGpuDcvsChanges", dcvs.changes, 64);
    svc->setProperty("X1EGpuDcvsFailedVotes", dcvs.failedVotes, 64);
    svc->setProperty("X1EGpuDcvsWakeBoosts", dcvs.wakeBoosts, 64);
    svc->setProperty("X1EGpuRecoverEnabled", rec.enabled);
    svc->setProperty("X1EGpuResets", rec.resets, 64);
    svc->setProperty("X1EGpuRecoveryFailures", rec.failures, 64);
    svc->setProperty("X1EGpuRecoveryEpoch", rec.recoveryEpoch, 32);
    svc->setProperty("X1EGpuPoisoned", rec.poisoned);
    svc->setProperty("X1EGpuStatusPageReady", rec.statusPageReady);
    X1ER1Stats r1stats{};
    x1eGpuGetR1Stats(&r1stats);
    svc->setProperty("X1EGpuR1PaceMs", x1eGpuGetR1PaceMs(), 32);
    svc->setProperty("X1EGpuR1Limit", x1eGpuGetR1DepthLimit(), 32);
    svc->setProperty("X1EGpuR1Depth", r1stats.depth, 64);
    svc->setProperty("X1EGpuR1Peak", r1stats.peak, 64);
    svc->setProperty("X1EGpuR1Samples", r1stats.samples, 64);
    svc->setProperty("X1EGpuR1DepthSum", r1stats.depthSum, 64);
    svc->setProperty("X1EGpuR1PaceWaits", r1stats.waits, 64);
    svc->setProperty("X1EGpuR1PaceUs", r1stats.us, 64);
    svc->setProperty("X1EGpuR1PacePeakUs", r1stats.peakUs, 64);
    svc->setProperty("X1EGpuR1PacePending", r1stats.pending, 64);
    svc->setProperty("X1EGpuR1PaceChanged", r1stats.changed, 64);
    X1ERawStats raw{};
    x1eGpuGetRawStats(&raw);
    svc->setProperty("X1EGpuRawEnabled", x1eGpuTracksRingDeps());
    svc->setProperty("X1EGpuRawBatches", raw.batches, 64);
    svc->setProperty("X1EGpuRawWaitFromR0", raw.fromR0, 64);
    svc->setProperty("X1EGpuRawWaitFromR1", raw.fromR1, 64);
    svc->setProperty("X1EGpuRawWaitUs", raw.us, 64);
    svc->setProperty("X1EGpuRawErrors", raw.errors, 64);
    svc->setProperty("X1EGpuRawLedgerFull", raw.diag.ledgerFull, 64);
    svc->setProperty("X1EGpuRawCompareLimit", raw.diag.compareLimit, 64);
    svc->setProperty("X1EGpuRawCompareFallback", raw.diag.compareFallback, 64);
    svc->setProperty("X1EGpuRawCompareFallbackTimeout", raw.diag.compareFallbackTimeout, 64);
    svc->setProperty("X1EGpuRawWaitTimeout", raw.diag.waitTimeout, 64);
    svc->setProperty("X1EGpuRawWaitOther", raw.diag.waitOther, 64);
    svc->setProperty("X1EGpuRawStateChanged", raw.diag.stateChanged, 64);
    svc->setProperty("X1EGpuRawChase", raw.diag.chase, 64);
    svc->setProperty("X1EGpuRawChaseBudget", raw.diag.chaseBudget, 64);
    svc->setProperty("X1EGpuRawSpinLimit", raw.diag.spinLimit, 64);
    svc->setProperty("X1EGpuRawTimeoutChased", raw.diag.timeoutChased, 64);
    svc->setProperty("X1EGpuRawTimeoutProgress", raw.diag.timeoutProgress, 64);
    svc->setProperty("X1EGpuRawTimeoutLoaded", raw.diag.timeoutLoaded, 64);
    svc->setProperty("X1EGpuRawTimeoutArmed", raw.diag.timeoutArmed, 64);
    svc->setProperty("X1EGpuRawKicks", raw.diag.kicks, 64);
    svc->setProperty("X1EGpuRawSlices", raw.diag.slices, 64);
    svc->setProperty("X1EGpuRawExtensions", raw.diag.extensions, 64);
    svc->setProperty("X1EGpuRawExtendedSuccess", raw.diag.extendedSuccess, 64);
    svc->setProperty("X1EGpuRawWaitPeakUs", raw.diag.waitPeakUs, 64);
    svc->setProperty("X1EGpuRawProceeded", raw.diag.proceeded, 64);
    svc->setProperty("X1EGpuRawPartialOrLegacy", raw.incomplete, 64);
    svc->setProperty("X1EGpuRawReserve", __atomic_load_n(&gRawReserve,__ATOMIC_RELAXED), 64);
    svc->setProperty("X1EGpuRawAllocErrors", __atomic_load_n(&gRawAllocErrors,__ATOMIC_RELAXED), 64);
    svc->setProperty("X1EGpuRawInvalid", __atomic_load_n(&gRawInvalid,__ATOMIC_RELAXED), 64);
    svc->setProperty("X1EGpuStatusPageMaps", __atomic_load_n(&gPerfStatusPageMaps, __ATOMIC_RELAXED), 64);
    svc->setProperty("X1EGpuManifestSubmits", __atomic_load_n(&gPerfManifestSubmits, __ATOMIC_RELAXED), 64);
    svc->setProperty("X1EGpuManifestFlexSubmits", __atomic_load_n(&gPerfManifestFlexSubmits, __ATOMIC_RELAXED), 64);
    svc->setProperty("X1EGpuManifestTooMany", __atomic_load_n(&gPerfManifestTooMany, __ATOMIC_RELAXED), 64);
    svc->setProperty("X1EGpuManifestUnresolved", __atomic_load_n(&gPerfManifestUnresolved, __ATOMIC_RELAXED), 64);
    uint32_t ptUsed = 0, ptMax = 0;
    uint64_t ptL2Blocks = 0;
    x1eGpuGetPtStats(&ptUsed, &ptMax, &ptL2Blocks);
    svc->setProperty("X1EGpuPtPagesUsed", ptUsed, 32);
    svc->setProperty("X1EGpuPtL2Blocks", ptL2Blocks, 64);
    X1EGpuTlbStats tlbs{};
    x1eGpuGetTlbStats(&tlbs);
    char tb[256];
    snprintf(tb, sizeof(tb),
             "va=%u vaCalls=%llu vaPages=%llu all=%llu syncPolls=%llu maxPoll=%llu batch=%u bFlush=%llu bDrain=%llu bOvl=%llu pend=%u(%lluM)",
             tlbs.tlbVaEnabled ? 1u : 0u,
             static_cast<unsigned long long>(tlbs.tlbVaCalls),
             static_cast<unsigned long long>(tlbs.tlbVaPages),
             static_cast<unsigned long long>(tlbs.tlbAllCount),
             static_cast<unsigned long long>(tlbs.tlbSyncPolls),
             static_cast<unsigned long long>(tlbs.tlbSyncMaxPolls),
             tlbs.tlbBatchEnabled ? 1u : 0u,
             static_cast<unsigned long long>(tlbs.batchFlushes),
             static_cast<unsigned long long>(tlbs.batchDrained),
             static_cast<unsigned long long>(tlbs.batchOverlapFlushes),
             tlbs.pendingCount,
             static_cast<unsigned long long>(tlbs.pendingBytes >> 20));
    svc->setProperty("X1EGpuTlb", tb);

    X1EGpuFuseInfo fi{};
    x1eGmuGetFuseInfo(&fi);
    char fb[224];
    snprintf(fb, sizeof(fb),
             "ok=%u raw=%#x bin=%u fuseMax=%u cmdDbMax=%u ocMax=%u effMax=%u tmCap=%d contig2m=%d",
             fi.fuseReadOk ? 1u : 0u, fi.rawWord, fi.speedBin,
             fi.fuseMaxOpp, fi.cmdDbMaxOpp, fi.ocMaxOpp, fi.effMaxOpp,
             static_cast<int>(__atomic_load_n(&x1e_gpu_thermal_max_opp, __ATOMIC_RELAXED)),
             __atomic_load_n(&gX1EGpuContig2mAlloc, __ATOMIC_RELAXED));
    svc->setProperty("X1EGpuFuse", fb);
    svc->setProperty("X1EGpuContig2mMiB",
                     __atomic_load_n(&gContig2mLiveBytes, __ATOMIC_RELAXED) >> 20, 64);
    if (X1EPlatformShared *shared = x1ePlatformShared())
        svc->setProperty("X1EScmCalls", __atomic_load_n(&shared->scmCallCount, __ATOMIC_RELAXED), 64);
    char sb[256];
    scanWatchFormat(sb, sizeof(sb), nullptr);
    svc->setProperty("X1EScanoutSync", sb);

    X1EGpuPreemptStats ps{};
    x1eGpuGetPreemptStats(&ps);
    char pb[256];
    snprintf(pb, sizeof(pb),
             "mode=%u active=%u dead=%u aperture=%#x/%#x r0=%llu r1=%llu trig=%llu comp=%llu nudge=%llu tmo=%llu cpSw=%llu lastUs=%u",
             ps.mode, ps.active ? 1u : 0u, ps.dead ? 1u : 0u, ps.apertureAvail, ps.apertureRet,
             static_cast<unsigned long long>(ps.ringSubmits[0]),
             static_cast<unsigned long long>(ps.ringSubmits[1]),
             static_cast<unsigned long long>(ps.triggers),
             static_cast<unsigned long long>(ps.completions),
             static_cast<unsigned long long>(ps.nudges),
             static_cast<unsigned long long>(ps.timeouts),
             static_cast<unsigned long long>(ps.irqCpSw),
             ps.lastSwitchUs);
    svc->setProperty("X1EGpuPreempt", pb);

    x1e_gpu::X1EScanoutUbwcStats us{};
    if (gScanoutUbwcLock) {
        IOLockLock(gScanoutUbwcLock);
        us = gScanoutUbwc.stats();
        IOLockUnlock(gScanoutUbwcLock);
    }
    char ub[192];
    snprintf(ub, sizeof(ub), "en=%u active=%u binds=%llu unbinds=%llu lookups=%llu hits=%llu",
             x1eGpuGetScanoutUbwcEnabled() ? 1u : 0u, us.activeCount,
             static_cast<unsigned long long>(us.binds),
             static_cast<unsigned long long>(us.unbinds),
             static_cast<unsigned long long>(us.lookups),
             static_cast<unsigned long long>(us.hits));
    svc->setProperty("X1EGpuScanoutUbwc", ub);

    X1EGpuSlumberStats ss{};
    x1eGpuGetSlumberStats(&ss);
    svc->setProperty("X1EGpuSlumberEntries", ss.entries, 64);
    svc->setProperty("X1EGpuSlumberWakes", ss.wakes, 64);
    svc->setProperty("X1EGpuGxPowered", ss.gxPowered);
    uint32_t sc0 = 0u, sc1 = 0u;
    x1eGpuReadScacheRegs(&sc0, &sc1);
    char lb[96];
    snprintf(lb, sizeof(lb), "en=%u cntl0=%#x cntl1=%#x",
             x1eGpuGetLlcc() ? 1u : 0u, sc0, sc1);
    svc->setProperty("X1EGpuLlcc", lb);
}

void x1eAdrenoServicePeriodicTelemetry()
{
    maybeLogGpuPerf();
}
