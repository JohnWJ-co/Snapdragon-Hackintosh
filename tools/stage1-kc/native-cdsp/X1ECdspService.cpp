/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECdspService.cpp: IOKit service, GLINK FastRPC mux, Root PD apps_std
 * reverse RPC listener, and zero-copy User PD / SMMU UserClient for X1E80100 CDSP.
 */
#include "X1ECdspService.h"
#include "X1ECdspPas.h"
#include "X1ECdspIdlePolicy.h"
#include "X1ECdspSleep.h"
#include "X1EPowerContract.h"

#include <IOKit/IOSubMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern "C" {
#include "QcomGlink.h"
#include "X1ECdspCore.h"
#include "../native-display/X1EFastRpcCore.h"
void thread_set_thread_name(thread_t th, const char *name);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
}

class IOSurface;
extern "C" {
uint32_t x1eCdspSurfID(const IOSurface *) __asm("__ZNK9IOSurface12getSurfaceIDEv");
IOMemoryDescriptor *x1eCdspSurfMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint64_t x1eCdspSurfAllocSize(const IOSurface *) __asm("__ZNK9IOSurface12getAllocSizeEv");
uint64_t x1eCdspSurfBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint64_t x1eCdspSurfBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t x1eCdspSurfHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint32_t x1eCdspSurfPlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
OSObject *x1eSharedEventRetainFromTask(task_t, uint32_t) __asm("__ZN20IOSurfaceSharedEvent14retainFromTaskEP4taskj");
uint64_t x1eSharedEventCompleted(const OSObject *) __asm("__ZNK20IOSurfaceSharedEvent17getCompletedValueEv");
void x1eSharedEventSignalCompleted(OSObject *, uint64_t) __asm("__ZN20IOSurfaceSharedEvent15signalCompletedEy");
}

namespace {

static constexpr uint32_t kMaxPendingRpcs    = 64u;
static constexpr uint32_t kInlineMaxBytes    = 120u * 1024u;
static constexpr uint32_t kListenerDmaBytes  = 256u * 1024u;
static constexpr uint32_t kListenerInWireCap = 16384u;
static constexpr uint32_t kListenerOutWireCap = 65536u;
static constexpr uint32_t kListenerMaxFds    = 32u;
static constexpr int32_t  kRootPdClientId    = 1;

static constexpr const char *kDspSearchDirs[] = {
    "/usr/local/lib/dsp",
    "/private/var/firmware/qcom/x1e80100/LENOVO/83ED/dsp",
    "/private/var/firmware/qcom/x1e80100/generic",
    "/private/var/firmware/qcom/x1e80100/LENOVO/83ED",
};

struct PendingInvoke {
    volatile uint32_t used;
    volatile uint32_t done;
    bool              abandoned;
    uint8_t          *ctrlVa;
    uint64_t          ctx;
    X1ECdspRsp        rsp;
};

struct MuxState {
    IOLock           *lock = nullptr;
    PendingInvoke     slots[kMaxPendingRpcs]{};
    uint64_t          nextSeq = 1ULL;
    int32_t           nextUserClientId = 100;
    volatile uint32_t activeForeground = 0u;
    volatile uint32_t pollEpoch = 0u;
    volatile bool     pollerStarted = false;
    volatile bool     stopPoller = false;

    uint64_t          invokeOk = 0ULL;
    uint64_t          invokeErr = 0ULL;
    uint64_t          invokeTimeout = 0ULL;
    uint64_t          rxCount = 0ULL;
    uint64_t          txCount = 0ULL;
    uint64_t          iosurfImports = 0ULL;
};

struct AneTraceEntry {
    int32_t  pid;
    uint32_t ucType;
    uint32_t selector;
    uint32_t scalarInCnt;
    uint32_t structInSz;
    uint32_t structOutSz;
    uint8_t  isAsync;
};

struct AneTraceState {
    IOLock       *lock = nullptr;
    uint32_t      opens = 0u;
    uint32_t      closes = 0u;
    uint32_t      calls = 0u;
    uint32_t      wrIdx = 0u;
    AneTraceEntry ring[32]{};
};

static AneTraceState gAneTrace{};
static bool          gAneSysctlRegistered = false;

static volatile int32_t  gCdspCoherent = 0;
static volatile int32_t  gCdspIrqEn = 0;
static volatile bool     gCdspIrqAttached = false;
static volatile bool     gCdspIrqTripped = false;
static volatile uint64_t gCdspIrqOk = 0ULL;
static volatile uint64_t gCdspIrqOther = 0ULL;
static volatile uint64_t gCdspIrqStray = 0ULL;
static volatile uint32_t gCdspIrqConsecStray = 0u;
static uint64_t          gSurfCleanNs = 0ULL;
static uint64_t          gSurfCleanCount = 0ULL;

enum {
    ANE_SLOT_FREE     = 0u,
    ANE_SLOT_PENDING  = 1u,
    ANE_SLOT_INFLIGHT = 2u,
    ANE_SLOT_DONE     = 3u,
    ANE_SLOT_PREPARING = 4u, // owned by the submitting thread, invisible to workers
    ANE_SLOT_ABANDONED = 5u, // waiter left, worker still owns the request
};

#define X1E_ANE_BRIDGE_SLOTS 32u

// 26C60: two counts, then two arrays of 64 entries (48 bytes each).
// Resolve signal ports before submission so late completion cannot signal a reused name.
struct AneEvents {
    static constexpr uint32_t capacity = 64;
    uint32_t waits = 0, signals = 0, completed = 0;
    OSObject *objects[capacity]{};
    uint64_t values[capacity]{};

    ~AneEvents() {
        for (auto *obj : objects) if (obj) obj->release();
    }

    IOReturn prepare(uint64_t addr, task_t task, uint64_t deadline) {
        if (!addr) return kIOReturnSuccess;
        uint32_t counts[2]{};
        if (!task || addr > UINT64_MAX - sizeof(counts) - 2 * capacity * 48u ||
            copyin(addr, counts, sizeof(counts))) return kIOReturnVMError;
        if (counts[0] > capacity || counts[1] > capacity) return kIOReturnBadArgument;
        waits = counts[0];
        signals = counts[1];
        for (uint32_t i = 0; i < waits + signals; ++i) {
            const uint32_t index = i < waits ? i : capacity + i - waits;
            struct { uint32_t port, reserved; uint64_t value; } entry{};
            if (copyin(addr + sizeof(counts) + index * 48u, &entry, sizeof(entry)))
                return kIOReturnVMError;
            OSObject *obj = x1eSharedEventRetainFromTask(task, entry.port);
            if (!obj) return kIOReturnBadArgument;
            if (i >= waits) {
                objects[i - waits] = obj;
                values[i - waits] = entry.value;
                continue;
            }
            while (x1eSharedEventCompleted(obj) < entry.value) {
                if (mach_absolute_time() >= deadline) {
                    obj->release();
                    return kIOReturnTimeout;
                }
                IOSleep(1);
            }
            obj->release();
        }
        return kIOReturnSuccess;
    }

    void signal() {
        for (uint32_t i = 0; i < signals; ++i) {
            x1eSharedEventSignalCompleted(objects[i], values[i]);
            ++completed;
        }
    }
};

static uint64_t gAneGpuWaits = 0, gAneGpuWaitUs = 0, gAneGpuLate = 0;

static OSObject *retainKernelIOSurfaceById(uint32_t surfaceId);

// A client queues its next ANE request while the GPU is still drawing that request's inputs, and says so nowhere in the
// request: with Apple's drivers the surface itself makes the ANE wait. Without this the service reads a half-written or
// empty input. The wait happens on the caller's thread, before the service sees the request.
static IOReturn waitForGpuInputs(const uint8_t *request, uint64_t deadline)
{
    static IOService *gpu = nullptr;
    uint32_t inputs = 0;
    memcpy(&inputs, request + 0x20u, sizeof(inputs));
    if (inputs > 255u)
        return kIOReturnSuccess;   // the service rejects it
    IOService *svc = __atomic_load_n(&gpu, __ATOMIC_ACQUIRE);
    if (!svc) {
        OSDictionary *match = IOService::serviceMatching("NativeAdrenoGpuPublished");
        svc = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (!svc)
            return kIOReturnSuccess;   // nothing can be drawing
        IOService *expected = nullptr;
        if (!__atomic_compare_exchange_n(&gpu, &expected, svc, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            svc->release();
            svc = expected;
        }
    }
    const uint64_t begin = mach_absolute_time();
    IOReturn ret = kIOReturnSuccess;
    for (uint32_t i = 0; i < inputs && ret == kIOReturnSuccess; ++i) {
        uint32_t id = 0;
        memcpy(&id, request + 0x24u + i * 4u, sizeof(id));
        OSObject *object = retainKernelIOSurfaceById(id);
        if (!object)
            continue;   // the service reports it
        const auto *surface = reinterpret_cast<const IOSurface *>(object);
        IOMemoryDescriptor *md = x1eCdspSurfMemory(surface);
        const uint64_t base = x1eCdspSurfBaseOffset(surface);
        const uint64_t bytes = x1eCdspSurfAllocSize(surface);
        const uint64_t now = mach_absolute_time();
        uint64_t left = 0;
        if (now < deadline)
            absolutetime_to_nanoseconds(deadline - now, &left);
        if (md && base < md->getLength()) {
            const uint64_t room = md->getLength() - base;
            ret = svc->callPlatformFunction("X1EGpuWaitMemoryWrites", false, md, reinterpret_cast<void *>(base),
                                            reinterpret_cast<void *>(bytes < room ? bytes : room),
                                            reinterpret_cast<void *>(left));
            if (ret != kIOReturnTimeout)
                ret = kIOReturnSuccess;   // the GPU is not running, so it owes nothing
        }
        object->release();
    }
    uint64_t took = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - begin, &took);
    if (took > 100000ULL) {
        __atomic_fetch_add(&gAneGpuWaits, 1ULL, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gAneGpuWaitUs, took / 1000u, __ATOMIC_RELAXED);
    }
    if (ret != kIOReturnSuccess)
        __atomic_fetch_add(&gAneGpuLate, 1ULL, __ATOMIC_RELAXED);
    return ret;
}

struct AneBridgeSlot {
    uint32_t       state;
    uint8_t        doneEvt;
    X1ECdspUserClient *worker;
    X1ECdspAneReq  req;
    X1ECdspAneResp resp;
};

struct AneBridgeState {
    IOLock       *lock;
    uint32_t      activeWorkers;
    uint64_t      nextReqId;
    uint8_t       pendingEvt;
    AneBridgeSlot slots[X1E_ANE_BRIDGE_SLOTS];
};

static AneBridgeState   *gAneBridge = nullptr;
static volatile uint32_t gAneBridgeInit = 0u;

static AneBridgeState *ensureAneBridge()
{
    if (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) == 2u)
        return gAneBridge;
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&gAneBridgeInit, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        auto *st = static_cast<AneBridgeState *>(IOMalloc(sizeof(AneBridgeState)));
        if (st) {
            bzero(st, sizeof(*st));
            st->lock = IOLockAlloc();
            st->nextReqId = 1ULL;
            if (st->lock) {
                gAneBridge = st;
                __atomic_store_n(&gAneBridgeInit, 2u, __ATOMIC_RELEASE);
                return gAneBridge;
            }
            IOFree(st, sizeof(AneBridgeState));
        }
        __atomic_store_n(&gAneBridgeInit, 0u, __ATOMIC_RELEASE);
        return nullptr;
    }
    while (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) == 1u) {
        IOSleep(1);
    }
    return gAneBridge;
}

struct ListenerOpenFd {
    bool     used;
    uint8_t  kind; // 1=vfs_ro, 2=const_mem
    void    *vfsHandle;
    uint64_t size;
    uint64_t pos;
    const uint8_t *constPtr;
};

struct ListenerState {
    volatile bool     started = false;
    volatile bool     running = false;
    int32_t           stage = 0; // 0=idle, 1=smmu, 2=attached, 3=reg, 4=init2, 5=loop
    int32_t           lastErr = 0;
    uint32_t          calls = 0u;
    uint32_t          opensOk = 0u;
    uint32_t          opensMiss = 0u;
    char              lastPath[96]{};
    char              firstMiss[96]{};

    x1e_cdsp_smmu::CdspSmmuContext *smmu = nullptr; // heap: too large for this kext's __DATA
    IOBufferMemoryDescriptor *ctrlMd = nullptr;
    uint8_t          *ctrlVa = nullptr;
    uint64_t          ctrlIova = 0ULL;
    uint8_t          *inWire = nullptr;
    uint8_t          *outWire = nullptr;
    ListenerOpenFd   *fds = nullptr;
};

static MuxState      gMux{};
static ListenerState gListener{};
static X1ECdspNpu   *gPublishedSvc = nullptr;
static bool          gSysctlsRegistered = false;
static uint32_t      gBootMode = 0u;

using x1e_cdsp::SleepState;
static SleepState gSleep{};

// Sleep callbacks never wait on a lock held by a caller doing DMA or copyin.
// The event is armed before rechecking the gate to cover an intervening kOn.
class DeviceAccess {
    bool held = false;
public:
    DeviceAccess() = default;
    DeviceAccess(const DeviceAccess &) = delete;
    DeviceAccess &operator=(const DeviceAccess &) = delete;
    ~DeviceAccess() { release(); }
    void release() {
        if (held) gSleep.calls.leave();
        held = false;
    }
    bool tryAcquire() {
        if (!held) held = gSleep.calls.enter();
        return held;
    }
    IOReturn acquire() {
        if (tryAcquire()) return kIOReturnSuccess;
        uint64_t deadline = 0;
        clock_interval_to_deadline(10000u, NSEC_PER_MSEC, &deadline);
        while (gSleep.state() != SleepState::Offline) {
            if (mach_absolute_time() >= deadline) return kIOReturnTimeout;
            assert_wait_deadline(reinterpret_cast<event_t>(&gSleep.calls), THREAD_UNINT, deadline);
            if (!gSleep.calls.blocked() || gSleep.state() == SleepState::Offline)
                clear_wait(current_thread(), THREAD_AWAKENED);
            else
                thread_block(THREAD_CONTINUE_NULL);
            if (tryAcquire()) return kIOReturnSuccess;
        }
        return kIOReturnOffline;
    }
};

static void kickPoller()
{
    __atomic_fetch_add(&gMux.pollEpoch, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gMux.pollEpoch)));
}

static void drainIpcc()
{
    const uint32_t cdspGlinkId = x1e_cdsp_pas::ipccId(x1e_cdsp_pas::kIpccClientCdsp, x1e_cdsp_pas::kIpccSigGlink);
    bool gotGlink = false;
    bool gotAny = false;
    for (uint32_t iter = 0; iter < 32u; ++iter) {
        const uint32_t id = x1e_cdsp_pas::ipccRecvRead();
        if (id == x1e_cdsp_pas::kIpccRecvNone) break;
        gotAny = true;
        x1e_cdsp_pas::ipccRecvClear(id);
        if (id == cdspGlinkId) {
            __atomic_fetch_add(&gCdspIrqOk, 1ULL, __ATOMIC_RELAXED);
            gotGlink = true;
        } else {
            __atomic_fetch_add(&gCdspIrqOther, 1ULL, __ATOMIC_RELAXED);
        }
    }
    if (gotAny) {
        __atomic_store_n(&gCdspIrqConsecStray, 0u, __ATOMIC_RELAXED);
    } else {
        __atomic_fetch_add(&gCdspIrqStray, 1ULL, __ATOMIC_RELAXED);
        if (__atomic_fetch_add(&gCdspIrqConsecStray, 1u, __ATOMIC_RELAXED) + 1u > 10000u) {
            x1e_cdsp_pas::ipccRecvDisable(x1e_cdsp_pas::kIpccClientCdsp, x1e_cdsp_pas::kIpccSigGlink);
            __atomic_store_n(&gCdspIrqTripped, true, __ATOMIC_RELEASE);
            __atomic_store_n(&gCdspIrqEn, 0, __ATOMIC_RELEASE);
            kickPoller();
            return;
        }
    }
    if (gotGlink) kickPoller();
}

// SPI 261 is level triggered: returning without clearing the source re-enters
// at once, so the handler never bails out on a closed gate. Sleep masks the SPI
// before it closes the transport and unmasks it only after reopening it.
static void cdspIpccIrqHandler(void *)
{
    drainIpcc();
}

static int setCdspIrqEnabled(bool enable)
{
    if (!x1e_cdsp_pas::ipccReady()) return ENXIO;
    if (!enable) {
        x1e_cdsp_pas::ipccRecvDisable(x1e_cdsp_pas::kIpccClientCdsp, x1e_cdsp_pas::kIpccSigGlink);
        __atomic_store_n(&gCdspIrqEn, 0, __ATOMIC_RELEASE);
        kickPoller();
        return 0;
    }
    if (!__atomic_load_n(&gCdspIrqAttached, __ATOMIC_ACQUIRE)) {
        for (uint32_t i = 0; i < 64u; ++i) {
            const uint32_t id = x1e_cdsp_pas::ipccRecvRead();
            if (id == x1e_cdsp_pas::kIpccRecvNone) break;
            x1e_cdsp_pas::ipccRecvClear(id);
        }
        uint32_t rb = 0u;
        uint64_t router = ~0ULL;
        const IOReturn rc = armcpu_spi_attach(x1e_cdsp_pas::kIpccSpiIntid, false,
                                              cdspIpccIrqHandler, nullptr, &rb, &router);
        if (rc != kIOReturnSuccess) {
            IOLog("[x1e-cdsp] IPCC SPI %u attach failed rc=%#x\n", x1e_cdsp_pas::kIpccSpiIntid, rc);
            return EIO;
        }
        __atomic_store_n(&gCdspIrqAttached, true, __ATOMIC_RELEASE);
        IOLog("[x1e-cdsp] IPCC SPI %u attached (rb=%#x router=%#llx)\n",
              x1e_cdsp_pas::kIpccSpiIntid, rb, static_cast<unsigned long long>(router));
    }
    __atomic_store_n(&gCdspIrqTripped, false, __ATOMIC_RELEASE);
    __atomic_store_n(&gCdspIrqConsecStray, 0u, __ATOMIC_RELAXED);
    x1e_cdsp_pas::ipccRecvEnable(x1e_cdsp_pas::kIpccClientCdsp, x1e_cdsp_pas::kIpccSigGlink);
    __atomic_store_n(&gCdspIrqEn, 1, __ATOMIC_RELEASE);
    kickPoller();
    return 0;
}

static x1e_cdsp::WakePlan gWake{};
static uint32_t gVetoes = 0;

static void vetoSleep(const char *reason)
{
    gSleep.veto();
    thread_wakeup(reinterpret_cast<event_t>(&gSleep.transport));
    kickPoller();
    __atomic_fetch_add(&gVetoes, 1u, __ATOMIC_RELAXED);
    const IOReturn rc = x1epower::cancelSystemSleep("X1ECdspNpu", reason);
    IOLog("[x1e-cdsp] sleep veto %s rc=%#x\n", reason, rc);
}

static void prepareSleep()
{
    if (!gSleep.begin()) return;
    uint64_t deadline = 0;
    clock_interval_to_deadline(1500u, NSEC_PER_MSEC, &deadline);
    while (!gSleep.drained()) {
        if (mach_absolute_time() >= deadline) return vetoSleep("rpc-in-flight");
        IOSleep(2);
    }

    // No PAS or IRQ setup means just a software gate, including on kOn.
    const int stage = x1e_cdsp_pas::gPas.stage;
    x1e_cdsp::WakePlan plan;
    plan.capture(stage != x1e_cdsp_pas::StIdle, stage == x1e_cdsp_pas::StGlinkUp,
                  __atomic_load_n(&gCdspIrqAttached, __ATOMIC_ACQUIRE),
                  __atomic_load_n(&gCdspIrqEn, __ATOMIC_ACQUIRE) != 0);
    if (plan.maskSpi &&
        armcpu_spi_set_enabled(x1e_cdsp_pas::kIpccSpiIntid, false) != kIOReturnSuccess)
        return vetoSleep("ipcc-mask");
    // Every veto below unwinds through kOn, which unmasks from this snapshot.
    gWake = plan;

    gSleep.transport.close();
    const bool started = __atomic_load_n(&gMux.pollerStarted, __ATOMIC_ACQUIRE);
    if (started) kickPoller();
    while (!gSleep.transportIdle(started)) {
        if (mach_absolute_time() >= deadline) return vetoSleep("transport-busy");
        IOSleep(1);
    }

    if (plan.probe) {
        // No more host writers. The passive receive descriptors should reach
        // the peer now. A peer that stopped reading is dead: sleep anyway, as
        // staying awake with the lid closed is worse, and let linkSurvived()
        // find the unread FIFO and take the device offline on wake.
        const auto &link = x1e_cdsp_pas::gPas.link->glink;
        gWake.txHead = *link.tx.head;
        while (*link.tx.tail != gWake.txHead) {
            if (mach_absolute_time() >= deadline) {
                IOLog("[x1e-cdsp] peer stopped reading GLINK before sleep\n");
                break;
            }
            IOSleep(1);
        }
    }
    if (plan.restoreIrq) (void)setCdspIrqEnabled(false);
    if (!gSleep.park(started)) vetoSleep("park-raced");
}

static bool linkSurvived()
{
    using namespace x1e_cdsp_pas;
    if (!channelUp() || !gPas.link || !slaveReady()) return false;
    QcomGlink &link = gPas.link->glink;
    // A cached READY bit can outlive the peer. A fresh READ_NOTIF must be
    // consumed by the remote while we are the sole FIFO writer.
    if (*link.tx.head != gWake.txHead || *link.tx.tail != gWake.txHead ||
        qcom_glink_request_read(&link) != QcomGlinkOk) return false;
    const uint32_t goal = *link.tx.head;
    uint64_t deadline = 0;
    clock_interval_to_deadline(250u, NSEC_PER_MSEC, &deadline);
    while (*link.tx.tail != goal) {
        if (mach_absolute_time() >= deadline) return false;
        IOSleep(1);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    return slaveReady() && qcom_glink_poll(&link) >= 0 && channelUp() &&
           x1e_cdsp_smmu::CdspSmmuContext::mappingsRetained();
}

static void resumeDevice()
{
    const uint32_t phase = gSleep.state();
    if (phase == SleepState::Running || phase == SleepState::Offline) return;
    // A veto returns via normal kOn without freezing or losing link ownership.
    const bool alive = phase == SleepState::Draining || !gWake.probe || linkSurvived();
    const x1e_cdsp::WakePlan plan = gWake;
    gWake = {};
    if (!alive) {
        __atomic_store_n(&gMux.stopPoller, true, __ATOMIC_RELEASE);
        __atomic_store_n(&x1e_cdsp_pas::gPas.glinkChanUp, false, __ATOMIC_RELEASE);
        IOLog("[x1e-cdsp] resume failed, offline until reboot\n");
    }
    gSleep.resume(alive);
    // Interrupts come last. Without them the poller still serves the link.
    if (alive && plan.maskSpi) {
        if (plan.restoreIrq) (void)setCdspIrqEnabled(true);
        if (armcpu_spi_set_enabled(x1e_cdsp_pas::kIpccSpiIntid, true) != kIOReturnSuccess) {
            if (plan.restoreIrq) (void)setCdspIrqEnabled(false);
            IOLog("[x1e-cdsp] IPCC interrupt not restored, polling\n");
        }
    }
    thread_wakeup(reinterpret_cast<event_t>(&gSleep.transport));
    if (!alive) {
        for (auto &slot : gMux.slots)
            thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&slot.done)));
    }
    if (__atomic_load_n(&gMux.pollerStarted, __ATOMIC_ACQUIRE)) kickPoller();
    thread_wakeup(reinterpret_cast<event_t>(&gSleep.calls));
}

static void onGlinkState(void *, QcomGlinkChannel *, int up)
{
    __atomic_store_n(&x1e_cdsp_pas::gPas.glinkChanUp, up != 0, __ATOMIC_RELEASE);
    IOLog("[x1e-cdsp] GLINK channel fastrpcglink-apps-dsp -> %s\n", up ? "UP" : "DOWN");
    kickPoller();
}

static void onGlinkRx(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length)
{
    __atomic_fetch_add(&gMux.rxCount, 1ULL, __ATOMIC_RELAXED);
    X1ECdspRsp rsp{};
    if (x1e_cdsp_parse_rsp(data, length, &rsp) != 0)
        return;

    for (uint32_t i = 0; i < kMaxPendingRpcs; ++i) {
        PendingInvoke &s = gMux.slots[i];
        if (__atomic_load_n(&s.used, __ATOMIC_ACQUIRE) && s.ctx == rsp.ctx) {
            if (s.abandoned) {
                s.abandoned = false;
                __atomic_store_n(&s.used, 0u, __ATOMIC_RELEASE);
                gSleep.dmaReplied();
                return;
            }
            s.rsp = rsp;
            __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
            thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&s.done)));
            return;
        }
    }
}

static const QcomGlinkClient kCdspGlinkClient = {
    onGlinkState,
    onGlinkRx,
};

static void glinkPollerThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "x1e-cdsp-glink");
    IOLog("[x1e-cdsp] GLINK poller thread started\n");
    uint32_t activeLoops = 0u;
    uint32_t idleIters = 0u;

    while (!__atomic_load_n(&gMux.stopPoller, __ATOMIC_ACQUIRE)) {
        // Both waits must cover the gap between the FIFO read and assert_wait.
        const uint32_t seenEpoch = __atomic_load_n(&gMux.pollEpoch, __ATOMIC_ACQUIRE);
        if (!gSleep.transport.enter()) {
            activeLoops = idleIters = 0u;
            __atomic_store_n(&gSleep.pollerParked, true, __ATOMIC_RELEASE);
            assert_wait(reinterpret_cast<event_t>(&gSleep.transport), THREAD_UNINT);
            if (!gSleep.transport.blocked() || __atomic_load_n(&gMux.stopPoller, __ATOMIC_ACQUIRE))
                clear_wait(current_thread(), THREAD_AWAKENED);
            else
                thread_block(THREAD_CONTINUE_NULL);
            __atomic_store_n(&gSleep.pollerParked, false, __ATOMIC_RELEASE);
            continue;
        }
        bool pumped = false;
        if (!__atomic_load_n(&x1e_cdsp_pas::gPas.running, __ATOMIC_ACQUIRE) &&
            x1e_cdsp_pas::channelUp() && gMux.lock) {
            IOLockLock(gMux.lock);
            int did = 0;
            for (int i = 0; i < 16; ++i) {
                int r = qcom_glink_poll(&x1e_cdsp_pas::gPas.link->glink);
                if (r <= 0) break;
                did += r;
            }
            IOLockUnlock(gMux.lock);
            pumped = (did > 0);
        }

        gSleep.transport.leave();
        const uint32_t fg = __atomic_load_n(&gMux.activeForeground, __ATOMIC_ACQUIRE);
        if (fg > 0u) {
            idleIters = 0u;
            if (pumped) {
                activeLoops = 0u;
                continue;
            }
            if (__atomic_load_n(&gCdspIrqEn, __ATOMIC_ACQUIRE) != 0 &&
                __atomic_load_n(&gCdspIrqAttached, __ATOMIC_ACQUIRE) &&
                !__atomic_load_n(&gCdspIrqTripped, __ATOMIC_ACQUIRE)) {
                if (activeLoops < 2u) {
                    IODelay(10);
                    ++activeLoops;
                    continue;
                }
                uint64_t dl = 0;
                clock_interval_to_deadline(2u, NSEC_PER_MSEC, &dl);
                assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gMux.pollEpoch)),
                                     THREAD_UNINT, dl);
                if (__atomic_load_n(&gMux.pollEpoch, __ATOMIC_ACQUIRE) != seenEpoch ||
                    __atomic_load_n(&gMux.stopPoller, __ATOMIC_ACQUIRE) ||
                    __atomic_load_n(&gCdspIrqEn, __ATOMIC_ACQUIRE) == 0) {
                    clear_wait(current_thread(), THREAD_AWAKENED);
                } else {
                    thread_block(THREAD_CONTINUE_NULL);
                }
                continue;
            }
            if (activeLoops < 100u) { // up to ~2 ms tight spin for sub-100us RPC latency
                IODelay(20);
                ++activeLoops;
                continue;
            }
            IOSleep(1);
            continue;
        }

        activeLoops = 0u;
        if (pumped) {
            idleIters = 0u;
            continue;
        }
        const bool irqActive =
            (__atomic_load_n(&gCdspIrqEn, __ATOMIC_ACQUIRE) != 0 &&
             __atomic_load_n(&gCdspIrqAttached, __ATOMIC_ACQUIRE) &&
             !__atomic_load_n(&gCdspIrqTripped, __ATOMIC_ACQUIRE));
        const uint32_t waitMs = x1e_cdsp_idle_wait_ms(irqActive, idleIters);
        if (idleIters < 1000u) ++idleIters;
        uint64_t dl = 0;
        clock_interval_to_deadline(waitMs, NSEC_PER_MSEC, &dl);
        assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gMux.pollEpoch)),
                             THREAD_UNINT, dl);
        if (__atomic_load_n(&gMux.pollEpoch, __ATOMIC_ACQUIRE) != seenEpoch ||
            __atomic_load_n(&gMux.activeForeground, __ATOMIC_ACQUIRE) > 0u ||
            __atomic_load_n(&gMux.stopPoller, __ATOMIC_ACQUIRE)) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            idleIters = 0u;
        } else {
            thread_block(THREAD_CONTINUE_NULL);
            if (__atomic_load_n(&gMux.pollEpoch, __ATOMIC_ACQUIRE) != seenEpoch ||
                __atomic_load_n(&gMux.activeForeground, __ATOMIC_ACQUIRE) > 0u) {
                idleIters = 0u;
            }
        }
    }

    __atomic_store_n(&gMux.pollerStarted, false, __ATOMIC_RELEASE);
}

static void ensurePollerStarted()
{
    if (__atomic_exchange_n(&gMux.pollerStarted, true, __ATOMIC_ACQ_REL))
        return;
    __atomic_store_n(&gMux.stopPoller, false, __ATOMIC_RELEASE);
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(glinkPollerThread, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL)
        thread_deallocate(th);
    else
        __atomic_store_n(&gMux.pollerStarted, false, __ATOMIC_RELEASE);
}

static inline int32_t currentFastRpcTid()
{
    const uintptr_t th = reinterpret_cast<uintptr_t>(current_thread());
    const int32_t tid = static_cast<int32_t>((th >> 4) & 0x7FFFFFFFu);
    return (tid != 0) ? tid : 1;
}

static int awaitReply(int slotIdx, bool stopOnRootExit, uint32_t timeoutMs,
                      uint8_t *ctrlVa, const X1ECdspPackLayout &layout,
                      const X1ECdspPackArg *args, int32_t *outDspRet, int *listenerRpc)
{
    PendingInvoke &slot = gMux.slots[slotIdx];
    uint64_t endAbs = 0ULL;
    if (timeoutMs > 0u) {
        uint64_t waitNs = static_cast<uint64_t>(timeoutMs) * 1000000ULL;
        uint64_t ticks = 0;
        nanoseconds_to_absolutetime(waitNs, &ticks);
        endAbs = mach_absolute_time() + ticks;
    }

    bool timedOut = false;
    for (;;) {
        if (gSleep.state() == SleepState::Offline || __atomic_load_n(&slot.done, __ATOMIC_ACQUIRE) != 0u)
            break;
        if (stopOnRootExit && !__atomic_load_n(&gListener.running, __ATOMIC_ACQUIRE)) {
            timedOut = true;
            break;
        }
        if (timeoutMs > 0u && mach_absolute_time() >= endAbs) {
            timedOut = true;
            break;
        }

        uint64_t dl = 0;
        if (timeoutMs > 0u) {
            dl = endAbs;
        } else {
            clock_interval_to_deadline(200u, NSEC_PER_MSEC, &dl);
        }
        assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&slot.done)),
                             THREAD_UNINT, dl);
        if (gSleep.state() == SleepState::Offline || __atomic_load_n(&slot.done, __ATOMIC_ACQUIRE) != 0u) {
            clear_wait(current_thread(), THREAD_AWAKENED);
            break;
        }
        thread_block(THREAD_CONTINUE_NULL);
    }

    if (gSleep.state() == SleepState::Offline) return -ENXIO;
    if (timedOut) {
        IOLockLock(gMux.lock);
        if (!__atomic_load_n(&slot.done, __ATOMIC_ACQUIRE)) {
            // A timeout is not a DMA fence. Keep the slot and mapping until
            // the actual reply. UserPD NEXT2 resumes this exact ctx on retry.
            if (!listenerRpc) {
                slot.abandoned = true;
                gSleep.dmaTimedOut();
            }
            IOLockUnlock(gMux.lock);
            __atomic_fetch_add(&gMux.invokeTimeout, 1ULL, __ATOMIC_RELAXED);
            return -ETIMEDOUT;
        }
        IOLockUnlock(gMux.lock);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    x1e_cdsp_unpack_outputs(ctrlVa, &layout, args);
    if (outDspRet) *outDspRet = slot.rsp.retval;
    __atomic_fetch_add(&gMux.invokeOk, 1ULL, __ATOMIC_RELAXED);
    __atomic_store_n(&slot.used, 0u, __ATOMIC_RELEASE);
    if (listenerRpc) *listenerRpc = -1;
    return 0;
}

static int muxSubmitInvoke(bool isForeground, bool stopOnRootExit,
                           uint32_t pdMode, int32_t tid,
                           uint8_t *ctrlVa, uint64_t ctrlIova, uint32_t ctrlCap,
                           int32_t clientId, uint32_t handle, uint32_t sc,
                           const X1ECdspPackArg *args,
                           uint32_t timeoutMs,
                           int32_t *outDspRet, DeviceAccess *passive = nullptr,
                           int *listenerRpc = nullptr, X1ECdspPackLayout *listenerLayout = nullptr)
{
    if (listenerRpc && *listenerRpc >= 0) {
        passive->release();
        return awaitReply(*listenerRpc, false, timeoutMs, ctrlVa, *listenerLayout,
                          args, outDspRet, listenerRpc);
    }
    if (!gMux.lock || !x1e_cdsp_pas::channelUp() || !x1e_cdsp_pas::gPas.frpcChan)
        return -ENOTCONN;

    if (isForeground)
        __atomic_fetch_add(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);

    // Claim a pending RPC slot
    int slotIdx = -1;
    uint64_t ctx = 0ULL;
    IOLockLock(gMux.lock);
    if (gSleep.pendingDma()) {
        for (const auto &s : gMux.slots) {
            if (s.abandoned && s.ctrlVa == ctrlVa) {
                IOLockUnlock(gMux.lock);
                if (isForeground) __atomic_fetch_sub(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);
                return -EBUSY;
            }
        }
    }
    for (uint32_t i = 0; i < kMaxPendingRpcs; ++i) {
        if (__atomic_load_n(&gMux.slots[i].used, __ATOMIC_ACQUIRE) == 0u) {
            slotIdx = static_cast<int>(i);
            const uint64_t seq = gMux.nextSeq++;
            ctx = (seq << 16)
                | ((static_cast<uint64_t>(i + 1u) & 0xFFULL) << 8)
                | (static_cast<uint64_t>(pdMode) & 0xFFULL);
            gMux.slots[i].ctx = ctx;
            gMux.slots[i].ctrlVa = ctrlVa;
            __atomic_store_n(&gMux.slots[i].done, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&gMux.slots[i].used, 1u, __ATOMIC_RELEASE);
            break;
        }
    }
    if (slotIdx < 0) {
        IOLockUnlock(gMux.lock);
        if (isForeground)
            __atomic_fetch_sub(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);
        return -EBUSY;
    }

    X1ECdspPackLayout layout{};
    X1ECdspMsg msg{};
    const int prc = x1e_cdsp_pack_invoke(ctrlVa, ctrlIova, ctrlCap,
                                         clientId, (tid != 0) ? tid : 1, ctx,
                                         handle, sc, args, &layout, &msg);
    if (prc != 0) {
        __atomic_store_n(&gMux.slots[slotIdx].used, 0u, __ATOMIC_RELEASE);
        IOLockUnlock(gMux.lock);
        if (isForeground)
            __atomic_fetch_sub(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);
        return prc;
    }

    if (__atomic_load_n(&gCdspCoherent, __ATOMIC_ACQUIRE) != 0) {
        __asm__ volatile("dsb ish" ::: "memory");
    } else {
        x1e_cdsp_smmu::cleanDcache(ctrlVa, layout.aligned_size);
    }

    int sendRc = QcomGlinkAgain;
    for (unsigned attempt = 0; attempt < 200u; ++attempt) {
        sendRc = qcom_glink_send(&x1e_cdsp_pas::gPas.link->glink, x1e_cdsp_pas::gPas.frpcChan,
                                 &msg, sizeof(msg));
        if (sendRc != QcomGlinkAgain)
            break;
        (void)qcom_glink_poll(&x1e_cdsp_pas::gPas.link->glink);
        IOLockUnlock(gMux.lock);
        IOSleep(2);
        if (!x1e_cdsp_pas::channelUp()) {
            IOLockLock(gMux.lock);
            break;
        }
        IOLockLock(gMux.lock);
    }
    if (sendRc == QcomGlinkOk) {
        __atomic_fetch_add(&gMux.txCount, 1ULL, __ATOMIC_RELAXED);
        (void)qcom_glink_poll(&x1e_cdsp_pas::gPas.link->glink);
    }
    IOLockUnlock(gMux.lock);

    if (sendRc != QcomGlinkOk) {
        __atomic_store_n(&gMux.slots[slotIdx].used, 0u, __ATOMIC_RELEASE);
        if (isForeground)
            __atomic_fetch_sub(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);
        __atomic_fetch_add(&gMux.invokeErr, 1ULL, __ATOMIC_RELAXED);
        return -EIO;
    }

    kickPoller();

    if (listenerRpc) {
        *listenerRpc = slotIdx;
        *listenerLayout = layout;
    }
    if (passive) passive->release();
    const int rc = awaitReply(slotIdx, stopOnRootExit, timeoutMs, ctrlVa, layout, args,
                              outDspRet, listenerRpc);
    if (isForeground)
        __atomic_fetch_sub(&gMux.activeForeground, 1u, __ATOMIC_RELEASE);
    return rc;
}

// ==================== Root PD apps_std Reverse RPC Support ====================

static const char *lookupSoc0Virtual(const char *path)
{
    if (!path) return nullptr;
    if (strcmp(path, "/sys/devices/soc0/soc_id") == 0)        return "555\n";
    if (strcmp(path, "/sys/devices/soc0/family") == 0)        return "Snapdragon\n";
    if (strcmp(path, "/sys/devices/soc0/machine") == 0)       return "X1E80100\n";
    if (strcmp(path, "/sys/devices/soc0/serial_number") == 0) return "0x12345678\n";
    if (strcmp(path, "/sys/devices/soc0/revision") == 0)      return "2.0\n";
    return nullptr;
}

static bool resolveCdspDspFile(const char *reqPath, void **outVh, uint64_t *outSz)
{
    if (!reqPath || !*reqPath) return false;

    // 1. Direct path if inside whitelisted CDSP roots
    if (strncmp(reqPath, "/usr/local/lib/dsp/", 19) == 0 ||
        strncmp(reqPath, "/private/var/firmware/qcom/", 27) == 0) {
        if (x1e_adsp_fw_open(reqPath, outVh, outSz) == 0)
            return true;
    }

    // 2. Strip directory components & trailing search decorators (;file=...) if any
    char clean[128];
    strlcpy(clean, reqPath, sizeof(clean));
    if (char *semi = strchr(clean, ';')) *semi = '\0';
    const char *base = strrchr(clean, '/');
    base = base ? (base + 1) : clean;
    if (!*base || strcmp(base, ".") == 0 || strcmp(base, "..") == 0)
        return false;

    char cand[256];
    for (size_t i = 0; i < sizeof(kDspSearchDirs) / sizeof(kDspSearchDirs[0]); ++i) {
        snprintf(cand, sizeof(cand), "%s/%s", kDspSearchDirs[i], base);
        if (x1e_adsp_fw_open(cand, outVh, outSz) == 0)
            return true;
    }
    return false;
}

static int lstAllocFd()
{
    for (uint32_t i = 1; i < kListenerMaxFds; ++i) {
        if (!gListener.fds[i].used) {
            bzero(&gListener.fds[i], sizeof(gListener.fds[i]));
            gListener.fds[i].used = true;
            return static_cast<int>(i);
        }
    }
    return -1;
}

static int lstOpenFile(void *, const char *path, const char *mode)
{
    if (!path || !mode) return -1;
    strlcpy(gListener.lastPath, path, sizeof(gListener.lastPath));
    if (strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) {
        gListener.opensMiss++;
        return -1;
    }

    if (const char *v = lookupSoc0Virtual(path)) {
        int fd = lstAllocFd();
        if (fd < 0) return -1;
        gListener.fds[fd].kind = 2u;
        gListener.fds[fd].constPtr = reinterpret_cast<const uint8_t *>(v);
        gListener.fds[fd].size = strlen(v);
        gListener.opensOk++;
        return fd;
    }

    void *vh = nullptr;
    uint64_t sz = 0;
    if (resolveCdspDspFile(path, &vh, &sz) && vh) {
        int fd = lstAllocFd();
        if (fd < 0) { x1e_adsp_fw_close(vh); return -1; }
        gListener.fds[fd].kind = 1u;
        gListener.fds[fd].vfsHandle = vh;
        gListener.fds[fd].size = sz;
        gListener.opensOk++;
        return fd;
    }

    gListener.opensMiss++;
    if (!gListener.firstMiss[0]) strlcpy(gListener.firstMiss, path, sizeof(gListener.firstMiss));
    return -1;
}

static int lstCloseFile(void *, int fd)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used) return -1;
    if (gListener.fds[fd].kind == 1u && gListener.fds[fd].vfsHandle)
        x1e_adsp_fw_close(gListener.fds[fd].vfsHandle);
    bzero(&gListener.fds[fd], sizeof(gListener.fds[fd]));
    return 0;
}

static int lstReadFile(void *, int fd, uint8_t *dst, uint32_t cap, uint32_t *outRead, int *outEof)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used || !outRead || !outEof)
        return -1;
    ListenerOpenFd &f = gListener.fds[fd];
    if (f.pos >= f.size) {
        *outRead = 0u;
        *outEof = 1;
        return 0;
    }
    const uint64_t avail = f.size - f.pos;
    const uint32_t want = (avail < cap) ? static_cast<uint32_t>(avail) : cap;
    if (want > 0u) {
        if (f.kind == 1u) {
            if (x1e_adsp_fw_read(f.vfsHandle, f.pos, dst, want) != 0) return -1;
        } else if (f.kind == 2u) {
            memcpy(dst, f.constPtr + f.pos, want);
        }
        f.pos += want;
    }
    *outRead = want;
    *outEof = (f.pos >= f.size) ? 1 : 0;
    return 0;
}

static int lstSeekFile(void *, int fd, int32_t off, uint32_t whence)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used) return -1;
    ListenerOpenFd &f = gListener.fds[fd];
    int64_t base = (whence == 0u) ? 0 : (whence == 1u ? static_cast<int64_t>(f.pos) : static_cast<int64_t>(f.size));
    if (whence > 2u) return -1;
    int64_t np = base + off;
    if (np < 0) np = 0;
    f.pos = static_cast<uint64_t>(np);
    return 0;
}

static int lstTellFile(void *, int fd, int32_t *outPos)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used || !outPos) return -1;
    *outPos = static_cast<int32_t>(gListener.fds[fd].pos);
    return 0;
}

static int lstLenFile(void *, int fd, uint64_t *outLen)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used || !outLen) return -1;
    *outLen = gListener.fds[fd].size;
    return 0;
}

static int lstEofFile(void *, int fd, int *outEof)
{
    if (fd <= 0 || fd >= static_cast<int>(kListenerMaxFds) || !gListener.fds[fd].used || !outEof) return -1;
    *outEof = (gListener.fds[fd].pos >= gListener.fds[fd].size) ? 1 : 0;
    return 0;
}

static int lstStatPath(void *, const char *path, X1EFrpcStat *outSt)
{
    if (!path || !outSt) return -1;
    strlcpy(gListener.lastPath, path, sizeof(gListener.lastPath));
    bzero(outSt, sizeof(*outSt));
    if (const char *v = lookupSoc0Virtual(path)) {
        outSt->size = strlen(v);
        outSt->mode = 0100444u;
        outSt->ino = 10u;
        return 0;
    }
    void *vh = nullptr;
    uint64_t sz = 0;
    if (resolveCdspDspFile(path, &vh, &sz) && vh) {
        x1e_adsp_fw_close(vh);
        outSt->size = sz;
        outSt->mode = 0100444u;
        outSt->ino = 50u;
        return 0;
    }
    return -1;
}

static void lstLogCall(void *, uint32_t, uint32_t, uint32_t, const char *, uint32_t) {}

static void rootPdListenerThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "x1e-cdsp-rootpd");
    IOLog("[x1e-cdsp] Root PD reverse listener starting\n");

    DeviceAccess access;
    if (access.acquire() != kIOReturnSuccess) {
        gListener.running = false;
        gListener.started = false;
        return;
    }
    if (!gListener.inWire)  gListener.inWire  = static_cast<uint8_t *>(IOMallocZero(kListenerInWireCap));
    if (!gListener.outWire) gListener.outWire = static_cast<uint8_t *>(IOMallocZero(kListenerOutWireCap));
    if (!gListener.fds)     gListener.fds     = static_cast<ListenerOpenFd *>(IOMallocZero(sizeof(ListenerOpenFd) * kListenerMaxFds));
    if (!gListener.smmu)    gListener.smmu    = x1e_cdsp_smmu::CdspSmmuContext::create();
    if (!gListener.inWire || !gListener.outWire || !gListener.fds || !gListener.smmu) {
        gListener.lastErr = -ENOMEM;
        gListener.running = false;
        gListener.started = false;
        return;
    }

    if (!gListener.smmu->setup(0)) { // compute-cb@1 dedicated to Root PD
        gListener.lastErr = -ENODEV;
        gListener.running = false;
        gListener.started = false;
        IOLog("[x1e-cdsp] Root PD SMMU setup failed\n");
        return;
    }

    if (!gListener.ctrlMd) {
        gListener.ctrlMd = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryKernelUserShared,
            kListenerDmaBytes, 4096ULL);
        if (!gListener.ctrlMd || gListener.ctrlMd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            gListener.lastErr = -ENOMEM;
            gListener.running = false;
            gListener.started = false;
            return;
        }
        gListener.ctrlVa = static_cast<uint8_t *>(gListener.ctrlMd->getBytesNoCopy());
        if (!gListener.ctrlVa) {
            gListener.lastErr = -ENOMEM;
            gListener.running = false;
            gListener.started = false;
            return;
        }
        bzero(gListener.ctrlVa, kListenerDmaBytes);
        x1e_cdsp_smmu::cleanDcache(gListener.ctrlVa, kListenerDmaBytes);
        uint64_t aligned = 0;
        if (gListener.smmu->mapDescriptor(gListener.ctrlMd, kListenerDmaBytes, 4096u, &gListener.ctrlIova, &aligned) != 0) {
            gListener.lastErr = -EIO;
            gListener.running = false;
            gListener.started = false;
            return;
        }
    }
    gListener.stage = 1;

    // 1. INIT_ATTACH(ROOT_PD=0) with client_id = 1
    int32_t cidArg = kRootPdClientId;
    X1ECdspPackArg attachArgs[1]{};
    attachArgs[0].ptr = &cidArg;
    attachArgs[0].len = sizeof(cidArg);

    int rc = -EIO;
    int32_t dspRet = -1;
    const int32_t rootTid = currentFastRpcTid();
    for (unsigned attempt = 0; attempt < 15u && gListener.running; ++attempt) {
        dspRet = -1;
        rc = muxSubmitInvoke(false, true, X1ECdspPdRoot, rootTid,
                             gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                             0, X1E_CDSP_HANDLE_INIT,
                             x1e_cdsp_scalars(0u, X1E_CDSP_RMID_INIT_ATTACH, 1u, 0u, 0u, 0u),
                             attachArgs, 3000u, &dspRet);
        if (rc == 0 && dspRet == 0) {
            IOLog("[x1e-cdsp] INIT_ATTACH(ROOT_PD) OK (attempt %u)\n", attempt + 1u);
            break;
        }
        IOLog("[x1e-cdsp] INIT_ATTACH(ROOT_PD) attempt=%u rc=%d dsp=%d (0x%x)\n",
              attempt + 1u, rc, dspRet, static_cast<uint32_t>(dspRet));
        IOSleep(150);
    }
    if (rc != 0 || dspRet != 0) {
        gListener.lastErr = rc ? rc : dspRet;
        gListener.running = false;
        gListener.started = false;
        return;
    }
    gListener.stage = 2;

    // 2. remotectl_open("adsp_default_listener") -> register() -> close()
    const char kDefMod[] = "adsp_default_listener";
    uint32_t openIn0[2]  = { static_cast<uint32_t>(sizeof(kDefMod)), 128u };
    uint32_t openOut0[2] = { 0u, 0u };
    char dlErr[128]{};
    X1ECdspPackArg openArgs[4]{};
    openArgs[0] = { openIn0, sizeof(openIn0), 0, 0, 0, 0, 0 };
    openArgs[1] = { const_cast<char *>(kDefMod), sizeof(kDefMod), 0, 0, 0, 0, 0 };
    openArgs[2] = { openOut0, sizeof(openOut0), 0, 0, 0, 0, 0 };
    openArgs[3] = { dlErr, sizeof(dlErr), 0, 0, 0, 0, 0 };

    rc = muxSubmitInvoke(false, true, X1ECdspPdRoot, rootTid,
                         gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                         kRootPdClientId, X1E_CDSP_HANDLE_REMOTECTL,
                         x1e_cdsp_scalars(0u, 0u, 2u, 2u, 0u, 0u),
                         openArgs, 3000u, &dspRet);
    IOLog("[x1e-cdsp] remotectl_open(default_listener) rc=%d dsp=%d h=%u dl=%d\n",
          rc, dspRet, openOut0[0], static_cast<int32_t>(openOut0[1]));
    if (rc == 0 && dspRet == 0 && openOut0[1] == 0u) {
        const uint32_t regHandle = openOut0[0];
        rc = muxSubmitInvoke(false, true, X1ECdspPdRoot, rootTid,
                             gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                             kRootPdClientId, regHandle,
                             x1e_cdsp_scalars(0u, 0u, 0u, 0u, 0u, 0u),
                             nullptr, 3000u, &dspRet);
        IOLog("[x1e-cdsp] adsp_default_listener_register rc=%d dsp=%d\n", rc, dspRet);
        uint32_t clsIn0[2]  = { regHandle, 128u };
        uint32_t clsOut0[1] = { 0u };
        X1ECdspPackArg clsArgs[3]{};
        clsArgs[0] = { clsIn0, sizeof(clsIn0), 0, 0, 0, 0, 0 };
        clsArgs[1] = { clsOut0, sizeof(clsOut0), 0, 0, 0, 0, 0 };
        clsArgs[2] = { dlErr, sizeof(dlErr), 0, 0, 0, 0, 0 };
        (void)muxSubmitInvoke(false, true, X1ECdspPdRoot, rootTid,
                              gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                              kRootPdClientId, X1E_CDSP_HANDLE_REMOTECTL,
                              x1e_cdsp_scalars(0u, 1u, 1u, 2u, 0u, 0u),
                              clsArgs, 2000u, &dspRet);
    }
    gListener.stage = 3;

    // 3. adsp_listener_init2
    rc = muxSubmitInvoke(false, true, X1ECdspPdRoot, rootTid,
                         gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                         kRootPdClientId, X1E_CDSP_HANDLE_LISTENER,
                         x1e_cdsp_scalars(0u, X1E_FRPC_LISTENER_INIT2, 0u, 0u, 0u, 0u),
                         nullptr, 3000u, &dspRet);
    IOLog("[x1e-cdsp] adsp_listener_init2 rc=%d dsp=%d\n", rc, dspRet);
    if (rc != 0 || dspRet != 0) {
        gListener.lastErr = rc ? rc : dspRet;
        gListener.running = false;
        gListener.started = false;
        return;
    }
    gListener.stage = 4;

    X1EAppsStdOps ops{};
    ops.open_file  = lstOpenFile;
    ops.close_file = lstCloseFile;
    ops.read_file  = lstReadFile;
    ops.seek_file  = lstSeekFile;
    ops.tell_file  = lstTellFile;
    ops.len_file   = lstLenFile;
    ops.eof_file   = lstEofFile;
    ops.stat_path  = lstStatPath;
    ops.log_call   = lstLogCall;

    uint32_t retRctx = 0u;
    uint32_t retRes = 0xFFFFFFFFu;
    uint32_t retOutLen = 0u;
    gListener.stage = 5;
    IOLog("[x1e-cdsp] *** ROOT PD LISTENER LOOP ACTIVE (apps_std ready) ***\n");

    while (gListener.running && x1e_cdsp_pas::channelUp()) {
        if (access.acquire() != kIOReturnSuccess) break;
        uint32_t nextIn0[4]  = { retRctx, retRes, retOutLen, kListenerInWireCap };
        uint32_t nextOut0[4] = { 0u, 0u, 0u, 0u };
        X1ECdspPackArg nextArgs[4]{};
        nextArgs[0] = { nextIn0, sizeof(nextIn0), 0, 0, 0, 0, 0 };
        nextArgs[1] = { gListener.outWire, retOutLen, 0, 0, 0, 0, 0 };
        nextArgs[2] = { nextOut0, sizeof(nextOut0), 0, 0, 0, 0, 0 };
        nextArgs[3] = { gListener.inWire, kListenerInWireCap, 0, 0, 0, 0, 0 };

        rc = muxSubmitInvoke(false, true, X1ECdspPdRoot, rootTid,
                             gListener.ctrlVa, gListener.ctrlIova, kListenerDmaBytes,
                             kRootPdClientId, X1E_CDSP_HANDLE_LISTENER,
                             x1e_cdsp_scalars(0u, X1E_FRPC_LISTENER_NEXT2, 2u, 2u, 0u, 0u),
                             nextArgs, 0u, &dspRet, &access);
        if (rc != 0 || dspRet != 0) {
            gListener.lastErr = rc ? rc : dspRet;
            break;
        }
        const uint32_t rctx    = nextOut0[0];
        const uint32_t rhandle = nextOut0[1];
        const uint32_t rsc     = nextOut0[2];
        const uint32_t rinLen  = nextOut0[3];
        gListener.calls++;

        uint32_t outLen = 0u;
        if (rinLen <= kListenerInWireCap) {
            retRes = x1e_frpc_dispatch_reverse(&ops, rhandle, rsc,
                                               gListener.inWire, rinLen,
                                               gListener.outWire, kListenerOutWireCap, &outLen);
        } else {
            retRes = X1E_FRPC_AEE_ENOMEMORY;
        }
        retRctx = rctx;
        retOutLen = outLen;
    }

    gListener.running = false;
    gListener.started = false;
    IOLog("[x1e-cdsp] Root PD listener exited (calls=%u ok=%u miss=%u)\n",
          gListener.calls, gListener.opensOk, gListener.opensMiss);
}

static void startRootPdListener()
{
    if (__atomic_exchange_n(&gListener.started, true, __ATOMIC_ACQ_REL))
        return;
    gListener.running = true;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(rootPdListenerThread, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL)
        thread_deallocate(th);
    else {
        gListener.running = false;
        gListener.started = false;
    }
}

static int performBringup()
{
    if (__atomic_exchange_n(&x1e_cdsp_pas::gPas.running, 1, __ATOMIC_ACQ_REL) != 0)
        return EBUSY;
    ensurePollerStarted();
    if (!__atomic_load_n(&gMux.pollerStarted, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&x1e_cdsp_pas::gPas.running, 0, __ATOMIC_RELEASE);
        return EIO;
    }
    int rc = x1e_cdsp_pas::bringupSync(&kCdspGlinkClient, nullptr);
    __atomic_store_n(&x1e_cdsp_pas::gPas.running, 0, __ATOMIC_RELEASE);
    if (rc == 0) {
        kickPoller();
        startRootPdListener();
    }
    return rc;
}

// ==================== Sysctls ====================

static int cdspPasSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(&x1e_cdsp_pas::gPas.stage, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(nullptr, &value, 0, req);
    if (err || !req->newptr) return err;

    DeviceAccess access;
    if (access.acquire() != kIOReturnSuccess) return ENXIO;
    if (value == 1) {
        auto &pas = x1e_cdsp_pas::gPas;
        if (__atomic_exchange_n(&pas.running, 1, __ATOMIC_ACQ_REL)) return EBUSY;
        const int rc = pas.stage == x1e_cdsp_pas::StGlinkUp ? EBUSY : x1e_cdsp_pas::runSurveyOnly();
        __atomic_store_n(&pas.running, 0, __ATOMIC_RELEASE);
        return rc;
    }
    if (value == 2) {
        // The diagnostic boot override disables the only safe timeout path.
        uint32_t cancel = 1;
        if (PE_parse_boot_argn("x1e-sleep-cancel", &cancel, sizeof(cancel)) && !cancel) return ENOTSUP;
        return performBringup();
    }
    return EINVAL;
}

static int cdspPasStatusSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[512]{};
    size_t n = x1e_cdsp_pas::formatStatus(buf, sizeof(buf));
    return SYSCTL_OUT(req, buf, n + 1u);
}

static int cdspFwSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(&x1e_cdsp_pas::gPas.fwMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(nullptr, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value != 0 && value != 1) return EINVAL;
    __atomic_store_n(&x1e_cdsp_pas::gPas.fwMode, value, __ATOMIC_RELEASE);
    return 0;
}

// Method 10 (EXEC_GRAPH) inputs 0/1/2 are plan, weights and scratch.
// Measure the whole cache-maintenance call, including the temporary mapping.
static uint64_t graphInputNs[3]{};
static uint64_t graphInputCount[3]{};

static int cdspCoherentSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(&gCdspCoherent, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(nullptr, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value != 0 && value != 1) return EINVAL;
    __atomic_store_n(&gCdspCoherent, value, __ATOMIC_RELEASE);
    return 0;
}

static int cdspIrqSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(&gCdspIrqEn, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(nullptr, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value != 0 && value != 1) return EINVAL;
    DeviceAccess access;
    if (access.acquire() != kIOReturnSuccess) return ENXIO;
    return setCdspIrqEnabled(value != 0);
}

static int cdspStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[1280]{};
    X1EPlatformShared *shared = x1ePlatformShared();
    uint32_t activeCnt = shared ? __atomic_load_n(&shared->cdspActiveCount, __ATOMIC_RELAXED) : 0u;
    int n = snprintf(
        buf, sizeof(buf),
        "stage=%d glinkUp=%d poller=%d pm=%u veto=%u pendingDma=%u tx=%llu rx=%llu invOk=%llu invErr=%llu invTo=%llu "
        "rootPdStage=%d calls=%u opensOk=%u opensMiss=%u activeNpu=%u cbMask=0x%x last=\"%s\" miss=\"%s\" "
        "iosurfImports=%llu aneOpens=%u aneCalls=%u "
        "planCleanNs=%llu planCount=%llu wtCleanNs=%llu wtCount=%llu scratchCleanNs=%llu scratchCount=%llu "
        "surfCleanNs=%llu surfCount=%llu coherent=%d irqEn=%d irqOk=%llu irqOther=%llu irqStray=%llu "
        "gpuWaits=%llu gpuWaitUs=%llu gpuLate=%llu",
        static_cast<int>(__atomic_load_n(&x1e_cdsp_pas::gPas.stage, __ATOMIC_ACQUIRE)),
        x1e_cdsp_pas::channelUp() ? 1 : 0,
        __atomic_load_n(&gMux.pollerStarted, __ATOMIC_ACQUIRE) ? 1 : 0,
        gSleep.state(), __atomic_load_n(&gVetoes, __ATOMIC_RELAXED),
        gSleep.pendingDma(),
        static_cast<unsigned long long>(__atomic_load_n(&gMux.txCount, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMux.rxCount, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMux.invokeOk, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMux.invokeErr, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gMux.invokeTimeout, __ATOMIC_RELAXED)),
        static_cast<int>(gListener.stage),
        gListener.calls,
        gListener.opensOk,
        gListener.opensMiss,
        activeCnt,
        x1e_cdsp_smmu::gSmmuGlobal.cbUsedMask,
        gListener.lastPath,
        gListener.firstMiss,
        static_cast<unsigned long long>(__atomic_load_n(&gMux.iosurfImports, __ATOMIC_RELAXED)),
        __atomic_load_n(&gAneTrace.opens, __ATOMIC_RELAXED),
        __atomic_load_n(&gAneTrace.calls, __ATOMIC_RELAXED),
        __atomic_load_n(&graphInputNs[0], __ATOMIC_RELAXED), __atomic_load_n(&graphInputCount[0], __ATOMIC_RELAXED),
        __atomic_load_n(&graphInputNs[1], __ATOMIC_RELAXED), __atomic_load_n(&graphInputCount[1], __ATOMIC_RELAXED),
        __atomic_load_n(&graphInputNs[2], __ATOMIC_RELAXED), __atomic_load_n(&graphInputCount[2], __ATOMIC_RELAXED),
        __atomic_load_n(&gSurfCleanNs, __ATOMIC_RELAXED), __atomic_load_n(&gSurfCleanCount, __ATOMIC_RELAXED),
        static_cast<int>(__atomic_load_n(&gCdspCoherent, __ATOMIC_ACQUIRE)),
        static_cast<int>(__atomic_load_n(&gCdspIrqEn, __ATOMIC_ACQUIRE)),
        static_cast<unsigned long long>(__atomic_load_n(&gCdspIrqOk, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gCdspIrqOther, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gCdspIrqStray, __ATOMIC_RELAXED)),
        __atomic_load_n(&gAneGpuWaits, __ATOMIC_RELAXED), __atomic_load_n(&gAneGpuWaitUs, __ATOMIC_RELAXED),
        __atomic_load_n(&gAneGpuLate, __ATOMIC_RELAXED));
    if (n < 0) n = 0;
    if (static_cast<size_t>(n) >= sizeof(buf)) n = static_cast<int>(sizeof(buf)) - 1;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n) + 1u);
}

static int aneTraceSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char buf[1536]{};
    int pos = 0;
    uint32_t opens = __atomic_load_n(&gAneTrace.opens, __ATOMIC_RELAXED);
    uint32_t closes = __atomic_load_n(&gAneTrace.closes, __ATOMIC_RELAXED);
    uint32_t calls = __atomic_load_n(&gAneTrace.calls, __ATOMIC_RELAXED);
    pos += snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
                    "opens=%u closes=%u calls=%u\n", opens, closes, calls);
    if (gAneTrace.lock) {
        IOLockLock(gAneTrace.lock);
        uint32_t total = gAneTrace.wrIdx;
        uint32_t cnt = (total < 16u) ? total : 16u;
        uint32_t start = total - cnt;
        for (uint32_t i = start; i < total && pos < static_cast<int>(sizeof(buf)) - 80; ++i) {
            const AneTraceEntry &e = gAneTrace.ring[i & 31u];
            pos += snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
                            "[%u] pid=%d ucType=%u sel=%u scIn=%u inSz=%u outSz=%u async=%u\n",
                            i, e.pid, e.ucType, e.selector, e.scalarInCnt, e.structInSz, e.structOutSz, e.isAsync);
        }
        IOLockUnlock(gAneTrace.lock);
    }
    if (pos < 0) pos = 0;
    if (static_cast<size_t>(pos) >= sizeof(buf)) pos = static_cast<int>(sizeof(buf)) - 1;
    return SYSCTL_OUT(req, buf, static_cast<size_t>(pos) + 1u);
}

static IOService *gIoSurfaceRoot = nullptr;

extern "C" const char x1eKernelBanner[] __asm("_version");

// Keep the private offsets below tied to the kernel checked by verify_26c60.py.
static bool supportsSurfaceLayout(const char *banner)
{
    constexpr char prefix[] = "Darwin Kernel Version 27.3.0:";
    return strncmp(banner, prefix, sizeof(prefix) - 1u) == 0 &&
           strnstr(banner, ":xnu-12377.121.6-X1E-compat-26C60/", 256u) != nullptr;
}

/* 参照 macOS 27.3 IOSurfaceRoot 偏移查表 retain 指定 ID 的 IOSurface */
static OSObject *retainKernelIOSurfaceById(uint32_t surfaceId)
{
    if (!surfaceId) return nullptr;
    IOService *root = __atomic_load_n(&gIoSurfaceRoot, __ATOMIC_ACQUIRE);
    if (!root) {
        OSDictionary *m = IOService::nameMatching("IOSurfaceRoot");
        IOService *cand = m ? IOService::waitForMatchingService(m, 1000000000ULL) : nullptr;
        OSSafeReleaseNULL(m);
        if (!cand) return nullptr;
        IOService *expected = nullptr;
        if (!__atomic_compare_exchange_n(&gIoSurfaceRoot, &expected, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            cand->release();
            root = expected;
        } else {
            root = cand;
        }
    }
    if (!root || root->isInactive() || !root->metaCast("IOSurfaceRoot")) return nullptr;

    const uint8_t *r = reinterpret_cast<const uint8_t *>(root);
    OSObject *found = nullptr;
    IOLock *lock = *reinterpret_cast<IOLock *const *>(r + 0x140u);
    if (lock) {
        IOLockLock(lock);
        OSObject *const *table = *reinterpret_cast<OSObject *const *const *>(r + 0xd0u);
        const uint32_t count = *reinterpret_cast<const uint32_t *>(r + 0xd8u);
        if (table && surfaceId < count) {
            OSObject *o = table[surfaceId];
            if (o && o->metaCast("IOSurface")) {
                const IOSurface *s = reinterpret_cast<const IOSurface *>(o);
                if (x1eCdspSurfID(s) == surfaceId && x1eCdspSurfMemory(s) != nullptr) {
                    o->retain();
                    found = o;
                }
            }
        }
        IOLockUnlock(lock);
    }
    return found;
}

static uint64_t alignUp4k(uint64_t v) { return (v + 4095ULL) & ~4095ULL; }

static void cleanMdCache(IOMemoryDescriptor *md, uint64_t len)
{
    if (!md || !len) return;
    IOMemoryMap *m = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (!m) return;
    if (const void *va = reinterpret_cast<const void *>(m->getVirtualAddress())) {
        const uint64_t n = (m->getLength() < len) ? m->getLength() : len;
        x1e_cdsp_smmu::cleanDcache(va, static_cast<size_t>(n));
    }
    m->release();
}

static bool cleanMdCacheRange(IOMemoryDescriptor *md, uint64_t offset, uint64_t len)
{
    if (!md || !len) return false;
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    if (!map) return false;
    const auto *base = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    const uint64_t bytes = map->getLength();
    const bool valid = base && offset <= bytes && len <= bytes - offset;
    if (valid) {
        const uint64_t line = offset & ~63ULL;
        x1e_cdsp_smmu::cleanDcache(base + line, static_cast<size_t>(offset - line + len));
    }
    map->release();
    return valid;
}

} // namespace

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cdsp_pas,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cdspPasSysctl, "I",
                  "X1E CDSP PAS bringup trigger (1=survey, 2=bringup)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cdsp_pas_status,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cdspPasStatusSysctl, "A",
                  "X1E CDSP PAS status string");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cdsp_fw,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cdspFwSysctl, "I",
                  "X1E CDSP firmware mode (0=generic 00094, 1=83ED 00075)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cdsp_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cdspStatsSysctl, "A",
                  "X1E CDSP GLINK mux, listener & SMMU stats");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cdsp_coherent,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cdspCoherentSysctl, "I",
                  "X1E CDSP hardware IO coherency fastpath (0=cleanDcache, 1=dsb ish)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_cdsp_irq,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cdspIrqSysctl, "I",
                  "X1E CDSP IPCC GICv3 SPI 261 wakeup (0=poll, 1=irq)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_ane_trace,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, aneTraceSysctl, "A",
                  "X1E H11ANEIn UserClient call trace");

// ==================== X1ECdspNpu IOService ====================

OSDefineMetaClassAndStructors(X1ECdspNpu, IOService)

bool X1ECdspNpu::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    if (!gMux.lock) gMux.lock = IOLockAlloc();
    x1e_cdsp_smmu::initGlobal();
    if (!gMux.lock) return false;
    if (x1epower::join(this) != kIOReturnSuccess) {
        PMstop();
        return false;
    }

    PE_parse_boot_argn("x1e-cdsp", &gBootMode, sizeof(gBootMode));
    uint32_t fwArg = 0u;
    if (PE_parse_boot_argn("x1e-cdsp-fw", &fwArg, sizeof(fwArg)) && fwArg <= 1u)
        __atomic_store_n(&x1e_cdsp_pas::gPas.fwMode, static_cast<int32_t>(fwArg), __ATOMIC_RELEASE);
    uint32_t cohArg = 0u;
    if (PE_parse_boot_argn("x1e-cdsp-coherent", &cohArg, sizeof(cohArg)))
        __atomic_store_n(&gCdspCoherent, cohArg ? 1 : 0, __ATOMIC_RELEASE);
    uint32_t irqArg = 0u;
    if (PE_parse_boot_argn("x1e-cdsp-irq", &irqArg, sizeof(irqArg)) && irqArg != 0u)
        (void)setCdspIrqEnabled(true);

    if (!gSysctlsRegistered) {
        sysctl_register_oid(&sysctl__debug_x1e_cdsp_pas);
        sysctl_register_oid(&sysctl__debug_x1e_cdsp_pas_status);
        sysctl_register_oid(&sysctl__debug_x1e_cdsp_fw);
        sysctl_register_oid(&sysctl__debug_x1e_cdsp_stats);
        sysctl_register_oid(&sysctl__debug_x1e_cdsp_coherent);
        sysctl_register_oid(&sysctl__debug_x1e_cdsp_irq);
        gSysctlsRegistered = true;
    }

    setName("X1ECdspNpu");
    setProperty("IOClass", "X1ECdspNpu");
    setProperty("X1ECdspAbiVersion", X1E_CDSP_ABI_VERSION, 32);
    setProperty("X1ECdspBootMode", gBootMode, 32);
    gPublishedSvc = this;
    registerService();

    IOLog("[x1e-cdsp] X1ECdspNpu registered on IOResources (ABI v%u, x1e-cdsp=%u, fwMode=%d)\n",
          X1E_CDSP_ABI_VERSION, gBootMode, static_cast<int>(x1e_cdsp_pas::gPas.fwMode));
    return true;
}

IOReturn X1ECdspNpu::setPowerState(unsigned long state, IOService *)
{
    if (state == x1epower::kOff) prepareSleep();
    else if (state == x1epower::kOn) resumeDevice();
    return kIOPMAckImplied;
}

void X1ECdspNpu::stop(IOService *provider)
{
    PMstop();
    if (gPublishedSvc == this) gPublishedSvc = nullptr;
    IOService::stop(provider);
}

IOReturn X1ECdspNpu::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    DeviceAccess access;
    const IOReturn rc = access.acquire();
    if (rc != kIOReturnSuccess) return rc;
    auto *uc = new X1ECdspUserClient;
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties)) {
        uc->release();
        return kIOReturnError;
    }
    if (!uc->attach(this)) {
        uc->release();
        return kIOReturnError;
    }
    if (!uc->start(this)) {
        uc->cleanupClient();
        uc->detach(this);
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

IOReturn X1ECdspNpu::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                   IOUserClient **handler)
{
    return newUserClient(owningTask, securityID, type, nullptr, handler);
}

// ==================== X1ECdspUserClient ====================

OSDefineMetaClassAndStructors(X1ECdspUserClient, IOUserClient)

bool X1ECdspUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                     OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
        return false;
    fTask = owningTask;
    fLock = IOLockAlloc();
    fBufs = static_cast<ClientBuf *>(IOMallocZero(sizeof(ClientBuf) * kMaxClientBufs));
    return (fLock != nullptr && fBufs != nullptr);
}

bool X1ECdspUserClient::start(IOService *provider)
{
    if (!IOUserClient::start(provider))
        return false;

    // Reserve compute-cb@2..8,10..13 (skip idx 0 which belongs to Root PD listener)
    int chosen = -1;
    for (int idx = 1; idx < 12; ++idx) {
        if (fSmmu.setup(idx)) {
            chosen = idx;
            break;
        }
    }
    if (chosen < 0 && !fSmmu.setup(-1)) {
        IOLog("[x1e-cdsp] UserClient SMMU setup failed\n");
        return false;
    }

    fCtrlMd = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryKernelUserShared,
        kCtrlDmaBytes, 4096ULL);
    if (!fCtrlMd) return false;
    if (fCtrlMd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        fCtrlMd->release();
        fCtrlMd = nullptr;
        return false;
    }
    fCtrlVa = static_cast<uint8_t *>(fCtrlMd->getBytesNoCopy());
    if (!fCtrlVa)
        return false;
    bzero(fCtrlVa, kCtrlDmaBytes);
    x1e_cdsp_smmu::cleanDcache(fCtrlVa, kCtrlDmaBytes);

    if (fSmmu.mapDescriptor(fCtrlMd, kCtrlDmaBytes, 4096u, &fCtrlIova, &fCtrlAligned) != 0)
        return false;

    return true;
}

X1ECdspUserClient::ClientBuf *X1ECdspUserClient::allocBufSlotLocked()
{
    for (uint32_t i = 0; i < kMaxClientBufs; ++i) {
        if (!fBufs[i].inUse) return &fBufs[i];
    }
    return nullptr;
}

X1ECdspUserClient::ClientBuf *X1ECdspUserClient::findBufLocked(uint32_t bufId)
{
    if (!bufId) return nullptr;
    for (uint32_t i = 0; i < kMaxClientBufs; ++i) {
        if (fBufs[i].inUse && fBufs[i].bufId == bufId) return &fBufs[i];
    }
    return nullptr;
}

X1ECdspUserClient::ClientBuf *X1ECdspUserClient::findBufByTokenLocked(uint32_t token)
{
    if (!token) return nullptr;
    for (uint32_t i = 0; i < kMaxClientBufs; ++i) {
        if (fBufs[i].inUse && !fBufs[i].imported && fBufs[i].cpuToken == token) return &fBufs[i];
    }
    return nullptr;
}

void X1ECdspUserClient::releaseBufLocked(ClientBuf *buf)
{
    if (!buf || !buf->inUse) return;
    if (buf->dspIova && buf->alignedBytes) {
        fSmmu.unmapIova(buf->dspIova, buf->alignedBytes);
        if (fMappedBytes >= buf->alignedBytes) fMappedBytes -= buf->alignedBytes;
        else fMappedBytes = 0ULL;
    }
    if (buf->md) {
        buf->md->complete(buf->readOnly ? kIODirectionOut : kIODirectionInOut);
        buf->md->release();
        buf->md = nullptr;
    }
    if (buf->retainedSurf) {
        buf->retainedSurf->release();
        buf->retainedSurf = nullptr;
    }
    bzero(buf, sizeof(*buf));
}

int X1ECdspUserClient::acquireCtrlSlot(uint8_t **outVa, uint64_t *outIova)
{
    if (!fLock || !fCtrlVa || !fCtrlIova) return -1;
    for (unsigned attempt = 0; attempt < 2000u; ++attempt) {
        IOLockLock(fLock);
        for (uint32_t i = 0; i < kCtrlSlotCount; ++i) {
            if ((fCtrlSlotMask & (1u << i)) == 0u) {
                fCtrlSlotMask |= (1u << i);
                IOLockUnlock(fLock);
                const uint64_t off = static_cast<uint64_t>(i) * kCtrlSlotBytes;
                if (outVa) *outVa = fCtrlVa + off;
                if (outIova) *outIova = fCtrlIova + off;
                return static_cast<int>(i);
            }
        }
        IOLockUnlock(fLock);
        IOSleep(1);
    }
    return -1;
}

void X1ECdspUserClient::releaseCtrlSlot(int slotIdx)
{
    if (!fLock || slotIdx < 0 || static_cast<uint32_t>(slotIdx) >= kCtrlSlotCount) return;
    IOLockLock(fLock);
    bzero(fPinned[slotIdx], sizeof(fPinned[slotIdx]));
    fCtrlSlotMask &= ~(1u << static_cast<uint32_t>(slotIdx));
    IOLockUnlock(fLock);
}

void X1ECdspUserClient::cleanupClient()
{
    if (__atomic_exchange_n(&fClosing, true, __ATOMIC_ACQ_REL)) return;
    fMethods.close();
    detachWorker();
    // stop() can run on a PM path. Never wait there for the matching wake.
    // Retain the SMMU context, descriptors and IOSurfaces as a unit until
    // hardware is accessible and no method can still own a buffer.
    retain();
    DeviceAccess access;
    if (fMethods.idle() && access.tryAcquire()) {
        if (releaseResources()) release();
        return;
    }
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(deferredCleanup, this, &th) == KERN_SUCCESS && th != THREAD_NULL)
        thread_deallocate(th);
    else
        IOLog("[x1e-cdsp] deferred close unavailable, retaining DMA mappings\n");
}

void X1ECdspUserClient::deferredCleanup(void *context, wait_result_t)
{
    auto *self = static_cast<X1ECdspUserClient *>(context);
    uint64_t deadline = 0;
    clock_interval_to_deadline(16000u, NSEC_PER_MSEC, &deadline);
    while (!self->fMethods.idle() && mach_absolute_time() < deadline) IOSleep(10);
    DeviceAccess access;
    if (self->fMethods.idle() && access.acquire() == kIOReturnSuccess && self->releaseResources())
        self->release();
    else
        IOLog("[x1e-cdsp] close without DMA fence, retaining mappings until reboot\n");
}

void X1ECdspUserClient::detachWorker()
{
    __atomic_store_n(&fWorkerClosed, true, __ATOMIC_RELEASE);
    if (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) == 2u) {
        AneBridgeState *br = gAneBridge;
        IOLockLock(br->lock);
        if (fIsAneWorker) {
            fIsAneWorker = false;
            --br->activeWorkers;
            for (auto &slot : br->slots) {
                if (slot.worker == this) {
                    slot.worker = nullptr;
                    if (slot.state == ANE_SLOT_ABANDONED) {
                        slot.state = ANE_SLOT_FREE;
                        continue;
                    }
                } else if (br->activeWorkers || slot.state != ANE_SLOT_PENDING) {
                    continue;
                }
                bzero(&slot.resp, sizeof(slot.resp));
                slot.resp.reqId = slot.req.reqId;
                slot.resp.kr = kIOReturnAborted;
                slot.state = ANE_SLOT_DONE;
                IOLockWakeup(br->lock, &slot.doneEvt, true);
            }
            IOLockWakeup(br->lock, &br->pendingEvt, false);
        }
        IOLockUnlock(br->lock);
    }
}

bool X1ECdspUserClient::hasUnconfirmedDma() const
{
    if (!gSleep.pendingDma()) return false;
    bool found = false;
    IOLockLock(gMux.lock);
    for (const auto &s : gMux.slots) {
        if (s.abandoned && reinterpret_cast<uintptr_t>(s.ctrlVa) -
                           reinterpret_cast<uintptr_t>(fCtrlVa) < kCtrlDmaBytes) {
            found = true;
            break;
        }
    }
    IOLockUnlock(gMux.lock);
    return found;
}

bool X1ECdspUserClient::releaseResources()
{
    if (hasUnconfirmedDma()) return false;
    if (fPerfVoted) {
        if (X1EPlatformShared *shared = x1ePlatformShared()) {
            uint32_t prev = __atomic_load_n(&shared->cdspActiveCount, __ATOMIC_ACQUIRE);
            while (prev > 0u) {
                if (__atomic_compare_exchange_n(&shared->cdspActiveCount, &prev, prev - 1u,
                                                true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    if (prev == 1u)
                        x1e_cdsp_pas::voteNspPerf(false, 0u);
                    break;
                }
            }
        }
        fPerfVoted = false;
    }

    if ((fHasPd || fInitMd) && fClientId != 0) {
        if (!x1e_cdsp_pas::channelUp() || !fCtrlVa || !fCtrlIova) return false;
        const int32_t relCid = fClientId;
        uint8_t *slotVa = nullptr;
        uint64_t slotIova = 0ULL;
        const int cslot = acquireCtrlSlot(&slotVa, &slotIova);
        if (cslot >= 0) {
            int32_t relArgVal = relCid;
            int32_t dspRet = 0;
            X1ECdspPackArg relArg = { &relArgVal, sizeof(relArgVal), 0, 0, 0, 0, 0 };
            const int rc = muxSubmitInvoke(true, false, fPdMode, currentFastRpcTid(),
                                           slotVa, slotIova, kCtrlSlotBytes,
                                           0, X1E_CDSP_HANDLE_INIT,
                                           x1e_cdsp_scalars(0u, X1E_CDSP_RMID_INIT_RELEASE, 1u, 0u, 0u, 0u),
                                           &relArg, 2000u, &dspRet);
            IOLog("[x1e-cdsp] INIT_RELEASE cid=%d pd=%u rc=%d dsp=%d (0x%x)\n",
                  relCid, fPdMode, rc, dspRet, static_cast<uint32_t>(dspRet));
            releaseCtrlSlot(cslot);
            if (rc || dspRet) return false;
        } else {
            return false;
        }
        // INIT_RELEASE acknowledged teardown of this PD, including its
        // passive NEXT2. No active waiter remains once fMethods is idle.
        if (fListenerRpc >= 0) {
            IOLockLock(gMux.lock);
            __atomic_store_n(&gMux.slots[fListenerRpc].used, 0u, __ATOMIC_RELEASE);
            IOLockUnlock(gMux.lock);
        }
        fHasPd = false;
        fClientId = 0;
    }

    if (fLock && fBufs) {
        IOLockLock(fLock);
        for (uint32_t i = 0; i < kMaxClientBufs; ++i) {
            if (fBufs[i].inUse) releaseBufLocked(&fBufs[i]);
        }
        IOLockUnlock(fLock);
    }

    if (fInitIova && fInitAligned) { fSmmu.unmapIova(fInitIova, fInitAligned); fInitIova = 0ULL; }
    if (fInitMd) { fInitMd->complete(kIODirectionInOut); fInitMd->release(); fInitMd = nullptr; }

    if (fShellIova && fShellAligned) { fSmmu.unmapIova(fShellIova, fShellAligned); fShellIova = 0ULL; }
    if (fShellMd) {
        fShellMd->complete(fShellRo ? kIODirectionOut : kIODirectionInOut);
        fShellMd->release();
        fShellMd = nullptr;
    }

    if (fCtrlIova && fCtrlAligned) { fSmmu.unmapIova(fCtrlIova, fCtrlAligned); fCtrlIova = 0ULL; }
    if (fCtrlMd) { fCtrlMd->complete(kIODirectionInOut); fCtrlMd->release(); fCtrlMd = nullptr; }
    fCtrlVa = nullptr;

    fSmmu.teardown();
    if (fBufs) { IOFree(fBufs, sizeof(ClientBuf) * kMaxClientBufs); fBufs = nullptr; }
    if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    return true;
}

void X1ECdspUserClient::stop(IOService *provider)
{
    cleanupClient();
    IOUserClient::stop(provider);
}

IOReturn X1ECdspUserClient::clientClose()
{
    cleanupClient();
    terminate();
    return kIOReturnSuccess;
}

IOReturn X1ECdspUserClient::clientMemoryForType(UInt32 type, IOOptionBits *options,
                                                 IOMemoryDescriptor **memory)
{
    x1e_cdsp::MethodRef method(fMethods);
    if (!method.active) return kIOReturnNotOpen;
    DeviceAccess access;
    const IOReturn rc = access.acquire();
    if (rc != kIOReturnSuccess) return rc;
    if (!options || !memory) return kIOReturnBadArgument;
    *memory = nullptr;
    if (!fLock || !fBufs) return kIOReturnNotReady;

    IOLockLock(fLock);
    ClientBuf *buf = findBufByTokenLocked(type);
    if (!buf || !buf->md) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    buf->md->retain();
    *memory = buf->md;
    *options = kIOMapCopybackCache;
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn X1ECdspUserClient::handleGetInfo(IOExternalMethodArguments *args)
{
    if (!args->structureOutput || args->structureOutputSize < sizeof(X1ECdspInfo))
        return kIOReturnBadArgument;
    auto *out = static_cast<X1ECdspInfo *>(args->structureOutput);
    bzero(out, sizeof(*out));
    out->abiVersion  = X1E_CDSP_ABI_VERSION;
    out->cdspReady   = (x1e_cdsp_pas::gPas.stage == x1e_cdsp_pas::StGlinkUp) ? 1u : 0u;
    out->glinkUp     = x1e_cdsp_pas::channelUp() ? 1u : 0u;
    out->cbReg       = fSmmu.cbReg;
    out->smmuBank    = fSmmu.bank;
    out->sid         = fSmmu.sid;
    out->pdMode      = fPdMode;
    out->clientId    = fClientId;
    out->invokeCount = __atomic_load_n(&gMux.invokeOk, __ATOMIC_RELAXED);
    out->mappedBytes = fMappedBytes;
    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn X1ECdspUserClient::handleInitAttach(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(X1ECdspAttachArgs) ||
        args->structureOutputSize < sizeof(X1ECdspAttachArgs) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;
    if (fHasPd || fInitMd) return kIOReturnBusy;
    if (!x1e_cdsp_pas::channelUp()) return kIOReturnNotReady;

    const auto *in = static_cast<const X1ECdspAttachArgs *>(args->structureInput);
    auto *out = static_cast<X1ECdspAttachArgs *>(args->structureOutput);
    bzero(out, sizeof(*out));
    out->pd = in->pd;

    if (in->pd == X1ECdspPdRoot) {
        int32_t cid = kRootPdClientId;
        out->clientId = cid;
        out->dspRet = 0;
        fClientId = cid;
        fPdMode = X1ECdspPdRoot;
        fHasPd = true;
        args->structureOutputSize = sizeof(*out);
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

IOReturn X1ECdspUserClient::handleInitCreate(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(X1ECdspCreateArgs) ||
        args->structureOutputSize < sizeof(X1ECdspCreateArgs) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;
    if (fHasPd || fInitMd) return kIOReturnBusy;
    if (!x1e_cdsp_pas::channelUp()) return kIOReturnNotReady;

    const auto *in = static_cast<const X1ECdspCreateArgs *>(args->structureInput);
    auto *out = static_cast<X1ECdspCreateArgs *>(args->structureOutput);
    *out = *in;

    if (!in->shellUserVa || !in->shellLen || in->shellLen > 8u * 1024u * 1024u)
        return kIOReturnBadArgument;

    const uint64_t shellAligned = alignUp4k(in->shellLen);
    bool shellRo = true;
    IOMemoryDescriptor *smd = IOMemoryDescriptor::withAddressRange(
        static_cast<mach_vm_address_t>(in->shellUserVa),
        static_cast<mach_vm_size_t>(shellAligned),
        kIODirectionOut, fTask);
    if (!smd || smd->prepare(kIODirectionOut) != kIOReturnSuccess) {
        if (smd) smd->release();
        smd = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(in->shellUserVa),
            static_cast<mach_vm_size_t>(shellAligned),
            kIODirectionInOut, fTask);
        if (!smd || smd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (smd) smd->release();
            return kIOReturnVMError;
        }
        shellRo = false;
    }
    cleanMdCache(smd, shellAligned);

    uint64_t sIova = 0, sAl = 0;
    if (fSmmu.mapDescriptor(smd, shellAligned, 4096u, &sIova, &sAl) != 0) {
        smd->complete(shellRo ? kIODirectionOut : kIODirectionInOut);
        smd->release();
        return kIOReturnNoMemory;
    }

    uint64_t initReq = in->initMemBytes;
    const uint64_t minInit = (static_cast<uint64_t>(in->shellLen) * 4ULL > (4ULL << 20))
                           ? (static_cast<uint64_t>(in->shellLen) * 4ULL) : (4ULL << 20);
    if (initReq < minInit) initReq = minInit;
    if (initReq > (32ULL << 20)) initReq = (32ULL << 20);
    const uint64_t initAligned = (initReq + 0xFFFFFULL) & ~0xFFFFFULL; // 1 MiB align

    IOBufferMemoryDescriptor *imd = IOBufferMemoryDescriptor::inTaskWithOptions(
        TASK_NULL,
        static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryMapperNone | kIOMemoryPageable,
        initAligned, 4096ULL);
    if (!imd || imd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (imd) imd->release();
        fSmmu.unmapIova(sIova, sAl);
        smd->complete(shellRo ? kIODirectionOut : kIODirectionInOut);
        smd->release();
        return kIOReturnNoMemory;
    }
    cleanMdCache(imd, initAligned);

    uint64_t iIova = 0, iAl = 0;
    if (fSmmu.mapDescriptor(imd, initAligned, 0x200000u, &iIova, &iAl) != 0) {
        imd->complete(kIODirectionInOut);
        imd->release();
        fSmmu.unmapIova(sIova, sAl);
        smd->complete(shellRo ? kIODirectionOut : kIODirectionInOut);
        smd->release();
        return kIOReturnNoMemory;
    }

    IOLockLock(gMux.lock);
    const int32_t cid = gMux.nextUserClientId++;
    if (gMux.nextUserClientId > 0x7FFF0000) gMux.nextUserClientId = 100;
    IOLockUnlock(gMux.lock);

    char commBuf[32]{};
    if (in->comm[0]) strlcpy(commBuf, in->comm, sizeof(commBuf));
    else proc_selfname(commBuf, sizeof(commBuf));
    const uint32_t nameLen = static_cast<uint32_t>(strnlen(commBuf, 31)) + 1u;

    struct __attribute__((packed)) {
        int32_t  client_id;
        uint32_t namelen;
        uint32_t filelen;
        uint32_t pageslen;
        uint32_t attrs;
        uint32_t siglen;
    } initHdr = {
        cid,
        nameLen,
        in->shellLen,
        1u,
        in->attrs,
        in->sigLen,
    };

    struct __attribute__((packed)) {
        uint64_t addr;
        uint64_t size;
    } initPage = { iIova, iAl };

    X1ECdspPackArg createArgs[4]{};
    createArgs[0] = { &initHdr, sizeof(initHdr), 0, 0, 0, 0, 0 };
    createArgs[1] = { commBuf, nameLen, 0, 0, 0, 0, 0 };
    createArgs[2] = { nullptr, in->shellLen, sIova, sAl, 0, 0, 1 };
    createArgs[3] = { &initPage, sizeof(initPage), 0, 0, 0, 0, 0 };

    uint8_t *slotVa = nullptr;
    uint64_t slotIova = 0ULL;
    const int cslot = acquireCtrlSlot(&slotVa, &slotIova);
    int rc = -EBUSY;
    int32_t dspRet = -1;
    if (cslot >= 0) {
        rc = muxSubmitInvoke(true, false, X1ECdspPdUser, currentFastRpcTid(),
                             slotVa, slotIova, kCtrlSlotBytes,
                             0, X1E_CDSP_HANDLE_INIT,
                             x1e_cdsp_scalars(0u, X1E_CDSP_RMID_INIT_CREATE_ATTR, 4u, 0u, 0u, 0u),
                             createArgs, 8000u, &dspRet);
        releaseCtrlSlot(cslot);
    }

    if (rc != -ETIMEDOUT && (rc != 0 || dspRet != 0)) {
        IOLog("[x1e-cdsp] INIT_CREATE_ATTR failed cid=%d comm=%s rc=%d dsp=0x%x fsr=0x%x\n",
              cid, commBuf, rc, static_cast<uint32_t>(dspRet), fSmmu.readFsr());
        fSmmu.unmapIova(iIova, iAl);
        imd->complete(kIODirectionInOut);
        imd->release();
        fSmmu.unmapIova(sIova, sAl);
        smd->complete(shellRo ? kIODirectionOut : kIODirectionInOut);
        smd->release();
        out->dspRet = (rc != 0) ? rc : dspRet;
        out->clientId = 0;
        args->structureOutputSize = sizeof(*out);
        return (rc != 0) ? kIOReturnTimeout : kIOReturnSuccess;
    }

    fShellMd      = smd;
    fShellIova    = sIova;
    fShellAligned = sAl;
    fShellRo      = shellRo;
    fInitMd       = imd;
    fInitIova     = iIova;
    fInitAligned  = iAl;
    fPdMode       = X1ECdspPdUser;
    fClientId     = cid;
    // On a lost create response both mappings may still belong to the DSP.
    if (rc == -ETIMEDOUT) return kIOReturnTimeout;
    fHasPd = true;

    out->dspRet   = 0;
    out->clientId = cid;
    args->structureOutputSize = sizeof(*out);
    IOLog("[x1e-cdsp] User PD created cid=%d comm=%s cb=%u sid=0x%x\n",
          cid, commBuf, fSmmu.cbReg, fSmmu.sid);
    return kIOReturnSuccess;
}

IOReturn X1ECdspUserClient::handleBufAlloc(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(X1ECdspBufAllocIn) ||
        args->structureOutputSize < sizeof(X1ECdspBufAllocOut) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;

    const auto *in = static_cast<const X1ECdspBufAllocIn *>(args->structureInput);
    auto *out = static_cast<X1ECdspBufAllocOut *>(args->structureOutput);
    if ((in->flags & X1E_CDSP_MEM_FLAG_STATIC_RO) && (in->flags & X1E_CDSP_MEM_FLAG_DSP_ONLY))
        return kIOReturnBadArgument;
    if (!in->size || in->size > 512ULL * 1024ULL * 1024ULL)
        return kIOReturnBadArgument;

    const uint64_t aligned = alignUp4k(in->size);
    const bool wantContig = (in->flags & X1E_CDSP_MEM_FLAG_CONTIG) != 0u;
    IOBufferMemoryDescriptor *bmd = nullptr;

    if (wantContig) {
        IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                            kIOMemoryMapperNone | kIOMemoryKernelUserShared |
                            kIOMemoryPhysicallyContiguous;
        bmd = IOBufferMemoryDescriptor::withOptions(opts, aligned, (aligned >= 0x200000ULL) ? 0x200000ULL : 4096ULL);
    }
    if (!bmd) {
        IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
                            kIOMemoryMapperNone | kIOMemoryPageable;
        bmd = IOBufferMemoryDescriptor::inTaskWithOptions(TASK_NULL, opts, aligned, 4096ULL);
    }
    if (!bmd || bmd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        if (bmd) bmd->release();
        return kIOReturnNoMemory;
    }

    if (wantContig) {
        if (IOMemoryMap *zm = bmd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackCache)) {
            bzero(reinterpret_cast<void *>(zm->getVirtualAddress()), static_cast<size_t>(aligned));
            x1e_cdsp_smmu::cleanDcache(reinterpret_cast<const void *>(zm->getVirtualAddress()), static_cast<size_t>(aligned));
            zm->release();
        }
    }

    uint64_t dspIova = 0ULL, mappedBytes = 0ULL;
    if (fSmmu.mapDescriptor(bmd, aligned, (aligned >= 0x200000ULL) ? 0x200000u : 4096u, &dspIova, &mappedBytes) != 0) {
        bmd->complete(kIODirectionInOut);
        bmd->release();
        return kIOReturnNoMemory;
    }

    IOLockLock(fLock);
    ClientBuf *slot = allocBufSlotLocked();
    if (!slot) {
        IOLockUnlock(fLock);
        fSmmu.unmapIova(dspIova, mappedBytes);
        bmd->complete(kIODirectionInOut);
        bmd->release();
        return kIOReturnNoResources;
    }
    slot->inUse        = true;
    slot->imported     = false;
    slot->readOnly     = false;
    slot->memFlags     = in->flags;
    // CPU mappings can be initialised after allocation. Synchronise at first use.
    slot->cleanSynced  = false;
    slot->bufId        = fNextBufId++;
    slot->cpuToken     = fNextCpuToken++;
    slot->reqBytes     = in->size;
    slot->alignedBytes = mappedBytes;
    slot->dspIova      = dspIova;
    slot->md           = bmd;
    fMappedBytes += mappedBytes;

    out->bufId       = slot->bufId;
    out->cpuToken    = slot->cpuToken;
    out->dspIova     = dspIova;
    out->alignedSize = mappedBytes;
    IOLockUnlock(fLock);

    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn X1ECdspUserClient::handleBufImport(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(X1ECdspBufImportIn) ||
        args->structureOutputSize < sizeof(X1ECdspBufImportOut) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;

    const auto *in = static_cast<const X1ECdspBufImportIn *>(args->structureInput);
    auto *out = static_cast<X1ECdspBufImportOut *>(args->structureOutput);

    IOMemoryDescriptor *imd = nullptr;
    OSObject *surfObj = nullptr;
    bool readOnly = false;
    bool isSurf = ((in->flags & X1E_CDSP_IMPORT_IOSURFACE) != 0u);
    uint64_t reqBytes = in->size;
    uint64_t aligned = 0ULL;

    if (isSurf) {
        if (!supportsSurfaceLayout(x1eKernelBanner)) return kIOReturnUnsupported;
        const uint32_t sid = static_cast<uint32_t>(in->userVaOrSurfaceId);
        surfObj = retainKernelIOSurfaceById(sid);
        if (!surfObj)
            return kIOReturnNotFound;

        const IOSurface *surf = reinterpret_cast<const IOSurface *>(surfObj);
        IOMemoryDescriptor *smd = x1eCdspSurfMemory(surf);
        if (!smd) {
            surfObj->release();
            return kIOReturnBadArgument;
        }
        const uint64_t smdLen = smd->getLength();
        const uint64_t baseOff = x1eCdspSurfBaseOffset(surf);
        if (baseOff >= smdLen || (baseOff & 4095ULL) != 0ULL) {
            surfObj->release();
            return kIOReturnBadArgument;
        }
        const uint64_t avail = smdLen - baseOff;
        const uint64_t allocSz = x1eCdspSurfAllocSize(surf);
        const uint64_t bpr = x1eCdspSurfBytesPerRow(surf);
        const uint64_t h = x1eCdspSurfHeight(surf);
        const uint32_t planes = x1eCdspSurfPlaneCount(surf);
        const uint64_t geomSz = (planes <= 1u && bpr > 0ULL && h > 0ULL && bpr <= avail / h) ? (bpr * h) : 0ULL;

        if (in->size > 0ULL && in->size <= avail) {
            reqBytes = in->size;
        } else if (geomSz > 0ULL) {
            reqBytes = geomSz;
        } else if (allocSz > 0ULL && allocSz <= avail) {
            reqBytes = allocSz;
        } else {
            reqBytes = avail;
        }
        aligned = alignUp4k(reqBytes);
        if (!reqBytes || reqBytes > 1024ULL * 1024ULL * 1024ULL ||
            reqBytes > avail || aligned > alignUp4k(avail)) {
            surfObj->release();
            return kIOReturnBadArgument;
        }
        if (baseOff > 0ULL || reqBytes < smdLen) {
            const uint64_t subLen = (aligned <= avail) ? aligned : avail;
            IOMemoryDescriptor *subMd = IOSubMemoryDescriptor::withSubRange(
                smd, static_cast<IOByteCount>(baseOff), static_cast<IOByteCount>(subLen), kIODirectionInOut);
            if (!subMd) {
                surfObj->release();
                return kIOReturnNoMemory;
            }
            if (subMd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                subMd->release();
                surfObj->release();
                return kIOReturnVMError;
            }
            imd = subMd;
        } else {
            smd->retain();
            if (smd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
                smd->release();
                surfObj->release();
                return kIOReturnVMError;
            }
            imd = smd;
        }
    } else {
        const uint64_t uaddr = in->userVaOrSurfaceId;
        if (!uaddr || (uaddr & 4095ULL) || !in->size || in->size > 1024ULL * 1024ULL * 1024ULL)
            return kIOReturnBadArgument;

        aligned = alignUp4k(in->size);
        imd = IOMemoryDescriptor::withAddressRange(
            static_cast<mach_vm_address_t>(uaddr), static_cast<mach_vm_size_t>(aligned),
            kIODirectionInOut, fTask);
        if (!imd || imd->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (imd) imd->release();
            imd = IOMemoryDescriptor::withAddressRange(
                static_cast<mach_vm_address_t>(uaddr), static_cast<mach_vm_size_t>(aligned),
                kIODirectionOut, fTask);
            if (!imd || imd->prepare(kIODirectionOut) != kIOReturnSuccess) {
                if (imd) imd->release();
                return kIOReturnVMError;
            }
            readOnly = true;
        }
    }

    uint64_t dspIova = 0ULL, mappedBytes = 0ULL;
    if (fSmmu.mapDescriptor(imd, aligned, (aligned >= 0x200000ULL) ? 0x200000u : 4096u, &dspIova, &mappedBytes) != 0) {
        imd->complete(readOnly ? kIODirectionOut : kIODirectionInOut);
        imd->release();
        if (surfObj) surfObj->release();
        return kIOReturnNoMemory;
    }

    IOLockLock(fLock);
    ClientBuf *slot = allocBufSlotLocked();
    if (!slot) {
        IOLockUnlock(fLock);
        fSmmu.unmapIova(dspIova, mappedBytes);
        imd->complete(readOnly ? kIODirectionOut : kIODirectionInOut);
        imd->release();
        if (surfObj) surfObj->release();
        return kIOReturnNoResources;
    }
    const uint32_t importMemFlags = isSurf ? 0u : (in->flags & (X1E_CDSP_MEM_FLAG_STATIC_RO | X1E_CDSP_MEM_FLAG_DSP_ONLY));
    slot->inUse        = true;
    slot->imported     = true;
    slot->readOnly     = readOnly;
    slot->memFlags     = importMemFlags;
    slot->cleanSynced  = false;
    slot->bufId        = fNextBufId++;
    slot->cpuToken     = 0u;
    slot->reqBytes     = reqBytes;
    slot->alignedBytes = mappedBytes;
    slot->dspIova      = dspIova;
    slot->md           = imd;
    slot->retainedSurf = surfObj;
    fMappedBytes += mappedBytes;
    if (isSurf)
        __atomic_fetch_add(&gMux.iosurfImports, 1ULL, __ATOMIC_RELAXED);

    out->bufId       = slot->bufId;
    out->reserved    = 0u;
    out->dspIova     = dspIova;
    out->alignedSize = mappedBytes;
    IOLockUnlock(fLock);

    args->structureOutputSize = sizeof(*out);
    return kIOReturnSuccess;
}

IOReturn X1ECdspUserClient::handleBufFree(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(X1ECdspBufFreeIn) || !args->structureInput)
        return kIOReturnBadArgument;
    const auto *in = static_cast<const X1ECdspBufFreeIn *>(args->structureInput);
    IOLockLock(fLock);
    ClientBuf *buf = findBufLocked(in->bufId);
    if (!buf) {
        IOLockUnlock(fLock);
        return kIOReturnNotFound;
    }
    for (const auto &slot : fPinned) {
        for (uint32_t id : slot) {
            if (id == buf->bufId) {
                IOLockUnlock(fLock);
                return kIOReturnBusy;
            }
        }
    }
    if (hasUnconfirmedDma()) {
        IOLockUnlock(fLock);
        return kIOReturnBusy;
    }
    releaseBufLocked(buf);
    IOLockUnlock(fLock);
    return kIOReturnSuccess;
}

IOReturn X1ECdspUserClient::handleInvoke(IOExternalMethodArguments *args)
{
    DeviceAccess access;
    const IOReturn admitted = access.acquire();
    if (admitted != kIOReturnSuccess) return admitted;
    if (hasUnconfirmedDma()) return kIOReturnBusy;
    if (args->structureInputSize != sizeof(X1ECdspInvokeIn) ||
        args->structureOutputSize < sizeof(X1ECdspInvokeOut) ||
        !args->structureInput || !args->structureOutput)
        return kIOReturnBadArgument;
    if (!fHasPd || !x1e_cdsp_pas::channelUp())
        return kIOReturnNotReady;

    const auto *in = static_cast<const X1ECdspInvokeIn *>(args->structureInput);
    auto *out = static_cast<X1ECdspInvokeOut *>(args->structureOutput);

    const uint32_t inBufs     = x1e_cdsp_sc_inbufs(in->sc);
    const uint32_t outBufs    = x1e_cdsp_sc_outbufs(in->sc);
    const uint32_t inHandles  = x1e_cdsp_sc_inhandles(in->sc);
    const uint32_t outHandles = x1e_cdsp_sc_outhandles(in->sc);
    const uint32_t nbufs      = inBufs + outBufs;
    const uint32_t total      = nbufs + inHandles + outHandles;
    if (total > X1E_CDSP_MAX_INVOKE_ARGS)
        return kIOReturnBadArgument;

    // Only the two listener ABIs can post a passive receive. They have no
    // compute work outstanding once their associated foreground RPC drains.
    const bool isLst = (in->handle == X1E_CDSP_HANDLE_LISTENER &&
                        in->sc == x1e_cdsp_scalars(0, X1E_FRPC_LISTENER_NEXT2, 2, 2, 0, 0)) ||
                       (in->handle == 7u && in->sc == x1e_cdsp_scalars(0, 6, 2, 2, 0, 0));
    if (isLst && __atomic_exchange_n(&fListenerBusy, true, __ATOMIC_ACQ_REL)) return kIOReturnBusy;
    struct ListenerGuard {
        bool *busy;
        ~ListenerGuard() { if (busy) __atomic_store_n(busy, false, __ATOMIC_RELEASE); }
    } listenerGuard{isLst ? &fListenerBusy : nullptr};
    const bool retry = isLst && fListenerRpc >= 0;
    if (retry) {
        if (in->handle != fListenerRequest.handle || in->sc != fListenerRequest.sc)
            return kIOReturnBusy;
        for (uint32_t i = 0; i < total; ++i) {
            const auto &a = in->args[i];
            const auto &saved = fListenerRequest.args[i];
            if (a.length != saved.length || a.bufId != saved.bufId || (a.bufId && a.ptr != saved.ptr))
                return kIOReturnBusy;
        }
    }

    // Stage inline payloads in temporary bounce storage
    uint32_t inlineNeed = 0u;
    for (uint32_t i = 0; i < total; ++i) {
        if (in->args[i].bufId == 0u && in->args[i].length > 0u) {
            if (in->args[i].length > kInlineMaxBytes ||
                inlineNeed > kInlineMaxBytes - static_cast<uint32_t>(in->args[i].length))
                return kIOReturnBadArgument;
            inlineNeed += static_cast<uint32_t>(in->args[i].length);
        }
    }

    uint8_t *bounce = inlineNeed ? static_cast<uint8_t *>(IOMallocZero(inlineNeed)) : nullptr;
    if (inlineNeed && !bounce)
        return kIOReturnNoMemory;

    X1ECdspPackArg packArgs[X1E_CDSP_MAX_INVOKE_ARGS]{};
    IOMemoryDescriptor *zcMds[X1E_CDSP_MAX_INVOKE_ARGS]{};
    uint64_t zcOffs[X1E_CDSP_MAX_INVOKE_ARGS]{};
    uint64_t zcArgLens[X1E_CDSP_MAX_INVOKE_ARGS]{};
    bool firstSync[X1E_CDSP_MAX_INVOKE_ARGS]{};
    bool zcNeedCleanOut[X1E_CDSP_MAX_INVOKE_ARGS]{};
    uint32_t bOff = 0u;

    for (uint32_t i = 0; i < total; ++i) {
        const X1ECdspInvokeArg &a = in->args[i];
        packArgs[i].len = a.length;
        if (a.bufId == 0u && a.length > 0u) {
            packArgs[i].is_mapped = 0u;
            packArgs[i].ptr = bounce + bOff;
            bOff += static_cast<uint32_t>(a.length);
            if (i < inBufs && copyin(static_cast<user_addr_t>(a.ptr), packArgs[i].ptr, static_cast<size_t>(a.length)) != 0) {
                if (bounce) IOFree(bounce, inlineNeed);
                return kIOReturnVMError;
            }
        }
    }

    auto releaseZcMds = [&]() {
        for (uint32_t j = 0; j < X1E_CDSP_MAX_INVOKE_ARGS; ++j) {
            if (zcMds[j]) {
                zcMds[j]->release();
                zcMds[j] = nullptr;
            }
        }
    };

    IOLockLock(fLock);
    for (uint32_t i = 0; i < total; ++i) {
        const X1ECdspInvokeArg &a = in->args[i];
        if (a.bufId != 0u) {
            ClientBuf *cb = findBufLocked(a.bufId);
            if (!cb || a.ptr > cb->alignedBytes || a.length > cb->alignedBytes - a.ptr) {
                IOLockUnlock(fLock);
                releaseZcMds();
                if (bounce) IOFree(bounce, inlineNeed);
                return kIOReturnNotFound;
            }
            packArgs[i].is_mapped        = 1u;
            packArgs[i].mapped_iova      = cb->dspIova;
            packArgs[i].mapped_page_size = cb->alignedBytes;
            packArgs[i].offset           = a.ptr;
            packArgs[i].dmabuf_fd        = static_cast<int32_t>(cb->bufId);
            if (!cb->md || !a.length || i >= nbufs) continue;
            const bool staticRo = (cb->memFlags & X1E_CDSP_MEM_FLAG_STATIC_RO) != 0u;
            const bool dspOnly = (cb->memFlags & X1E_CDSP_MEM_FLAG_DSP_ONLY) != 0u;
            if (staticRo && i >= inBufs) {
                IOLockUnlock(fLock);
                releaseZcMds();
                if (bounce) IOFree(bounce, inlineNeed);
                return kIOReturnBadArgument;
            }
            if ((staticRo || dspOnly) && cb->cleanSynced) continue;
            cb->md->retain();
            zcMds[i] = cb->md;
            firstSync[i] = staticRo || dspOnly;
            zcOffs[i] = firstSync[i] ? 0 : a.ptr;
            zcArgLens[i] = firstSync[i] ? cb->md->getLength() : a.length;
            zcNeedCleanOut[i] = i >= inBufs && !dspOnly;
        }
    }
    IOLockUnlock(fLock);

    const uint32_t mid = (in->sc >> 24) & 0x1Fu;
    const bool useCoherent = (__atomic_load_n(&gCdspCoherent, __ATOMIC_ACQUIRE) != 0);
    if (useCoherent) {
        __asm__ volatile("dsb ish" ::: "memory");
    } else {
        for (uint32_t i = 0; i < nbufs; ++i) {
            if (retry || !zcMds[i] || zcNeedCleanOut[i]) continue;
            const bool measure = mid == 10u && inBufs >= 3u && i < 3u;
            const uint64_t start = mach_absolute_time();
            if (!cleanMdCacheRange(zcMds[i], zcOffs[i], zcArgLens[i])) {
                releaseZcMds();
                if (bounce) IOFree(bounce, inlineNeed);
                return kIOReturnVMError;
            }
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
            if (measure) {
                __atomic_fetch_add(&graphInputNs[i], ns, __ATOMIC_RELAXED);
                __atomic_fetch_add(&graphInputCount[i], 1ULL, __ATOMIC_RELAXED);
            } else {
                __atomic_fetch_add(&gSurfCleanNs, ns, __ATOMIC_RELAXED);
                __atomic_fetch_add(&gSurfCleanCount, 1ULL, __ATOMIC_RELAXED);
            }
            if (firstSync[i]) {
                // Publish only after a successful full clean, and only for this descriptor.
                IOLockLock(fLock);
                ClientBuf *cb = findBufLocked(in->args[i].bufId);
                const bool valid = cb && cb->md == zcMds[i];
                if (valid) cb->cleanSynced = true;
                IOLockUnlock(fLock);
                if (!valid) {
                    releaseZcMds();
                    if (bounce) IOFree(bounce, inlineNeed);
                    return kIOReturnNotFound;
                }
            }
        }
    }

    uint8_t *slotVa = nullptr;
    uint64_t slotIova = 0ULL;
    int cslot;
    if (retry) {
        cslot = fListenerCtrl;
        const uint64_t off = static_cast<uint64_t>(cslot) * kCtrlSlotBytes;
        slotVa = fCtrlVa + off;
        slotIova = fCtrlIova + off;
    } else {
        cslot = acquireCtrlSlot(&slotVa, &slotIova);
        if (cslot < 0) {
            releaseZcMds();
            if (bounce) IOFree(bounce, inlineNeed);
            return kIOReturnBusy;
        }
        // Revalidate after cache maintenance and pin even coherent/DSP-only
        // buffers that have no temporary descriptor reference.
        IOLockLock(fLock);
        for (uint32_t i = 0; i < total; ++i) {
            const uint32_t id = in->args[i].bufId;
            if (!id) continue;
            const ClientBuf *buf = findBufLocked(id);
            if (!buf || buf->dspIova != packArgs[i].mapped_iova) {
                IOLockUnlock(fLock);
                releaseCtrlSlot(cslot);
                releaseZcMds();
                if (bounce) IOFree(bounce, inlineNeed);
                return kIOReturnNotFound;
            }
            fPinned[cslot][i] = id;
        }
        IOLockUnlock(fLock);
        if (isLst) {
            fListenerCtrl = cslot;
            fListenerRequest = *in;
        }
    }
    int32_t dspRet = -1;
    const uint32_t tout = in->timeoutMs ? in->timeoutMs : 15000u;
    const int rc = muxSubmitInvoke(!isLst, false, fPdMode, currentFastRpcTid(),
                                   slotVa, slotIova, kCtrlSlotBytes,
                                   fClientId, in->handle, in->sc, packArgs, tout, &dspRet,
                                   isLst ? &access : nullptr, isLst ? &fListenerRpc : nullptr,
                                   isLst ? &fListenerLayout : nullptr);
    if (!isLst || fListenerRpc < 0) releaseCtrlSlot(cslot);

    IOReturn ret = kIOReturnSuccess;
    if (rc != 0) {
        ret = (rc == -ETIMEDOUT) ? kIOReturnTimeout : kIOReturnError;
    } else {
        if (useCoherent) {
            __asm__ volatile("dsb ish" ::: "memory");
        }
        for (uint32_t i = inBufs; i < nbufs; ++i) {
            if (!useCoherent && zcNeedCleanOut[i]) {
                const uint64_t start = mach_absolute_time();
                if (!cleanMdCacheRange(zcMds[i], zcOffs[i], zcArgLens[i])) {
                    ret = kIOReturnVMError;
                    break;
                }
                uint64_t ns = 0;
                absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
                __atomic_fetch_add(&gSurfCleanNs, ns, __ATOMIC_RELAXED);
                __atomic_fetch_add(&gSurfCleanCount, 1ULL, __ATOMIC_RELAXED);
            }
            const X1ECdspInvokeArg &a = in->args[i];
            if (a.bufId == 0u && a.length > 0u && packArgs[i].ptr) {
                if (copyout(packArgs[i].ptr, static_cast<user_addr_t>(a.ptr), static_cast<size_t>(a.length)) != 0) {
                    ret = kIOReturnVMError;
                    break;
                }
            }
        }
    }

    releaseZcMds();

    if (bounce) IOFree(bounce, inlineNeed);
    out->dspRet = dspRet;
    out->reserved = 0u;
    args->structureOutputSize = sizeof(*out);
    return ret;
}

IOReturn X1ECdspUserClient::handlePerfVote(IOExternalMethodArguments *args)
{
    if (args->structureInputSize != sizeof(X1ECdspPerfVoteIn) || !args->structureInput)
        return kIOReturnBadArgument;
    const auto *in = static_cast<const X1ECdspPerfVoteIn *>(args->structureInput);
    const bool want = (in->enable != 0u);
    X1EPlatformShared *shared = x1ePlatformShared();

    if (want && !fPerfVoted) {
        fPerfVoted = true;
        if (shared)
            __atomic_fetch_add(&shared->cdspActiveCount, 1u, __ATOMIC_ACQ_REL);
        x1e_cdsp_pas::voteNspPerf(true, in->nspLevel);
    } else if (!want && fPerfVoted) {
        fPerfVoted = false;
        if (shared) {
            uint32_t prev = __atomic_load_n(&shared->cdspActiveCount, __ATOMIC_ACQUIRE);
            while (prev > 0u) {
                if (__atomic_compare_exchange_n(&shared->cdspActiveCount, &prev, prev - 1u,
                                                true, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    if (prev == 1u)
                        x1e_cdsp_pas::voteNspPerf(false, 0u);
                    break;
                }
            }
        } else {
            x1e_cdsp_pas::voteNspPerf(false, 0u);
        }
    } else if (want && fPerfVoted) {
        x1e_cdsp_pas::voteNspPerf(true, in->nspLevel);
    }
    return kIOReturnSuccess;
}

IOReturn X1ECdspUserClient::handleAneDequeue(IOExternalMethodArguments *args)
{
    if (!args || (!args->structureOutput && !args->structureOutputDescriptor) ||
        args->structureOutputSize < sizeof(X1ECdspAneReq)) {
        return kIOReturnBadArgument;
    }

    AneBridgeState *br = ensureAneBridge();
    if (!br || !br->lock) return kIOReturnNoMemory;

    uint32_t timeoutMs = 2000u;
    if (args->structureInput && args->structureInputSize >= sizeof(X1ECdspAneDequeueIn)) {
        const auto *in = static_cast<const X1ECdspAneDequeueIn *>(args->structureInput);
        if (in->timeoutMs > 0u) timeoutMs = in->timeoutMs;
    } else if (args->structureInputDescriptor && args->structureInputSize >= sizeof(X1ECdspAneDequeueIn)) {
        X1ECdspAneDequeueIn in{};
        if (args->structureInputDescriptor->readBytes(0, &in, sizeof(in)) == sizeof(in) && in.timeoutMs > 0u) {
            timeoutMs = in.timeoutMs;
        }
    }
    if (timeoutMs > 5000u) timeoutMs = 5000u;

    uint64_t ticks = 0ULL;
    nanoseconds_to_absolutetime(static_cast<uint64_t>(timeoutMs) * 1000000ULL, &ticks);
    const uint64_t endAbs = mach_absolute_time() + ticks;

    IOReturn ret = kIOReturnTimeout;
    IOLockLock(br->lock);
    if (__atomic_load_n(&fWorkerClosed, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(br->lock);
        return kIOReturnAborted;
    }
    if (!fIsAneWorker) {
        fIsAneWorker = true;
        ++br->activeWorkers;
    }
    for (;;) {
        if (!fIsAneWorker) {
            ret = kIOReturnAborted;
            break;
        }
        int found = -1;
        for (uint32_t i = 0u; i < X1E_ANE_BRIDGE_SLOTS; ++i) {
            if (br->slots[i].state == ANE_SLOT_PENDING) {
                found = static_cast<int>(i);
                break;
            }
        }
        if (found >= 0) {
            AneBridgeSlot &slot = br->slots[found];
            if (args->structureOutput) {
                memcpy(args->structureOutput, &slot.req, sizeof(X1ECdspAneReq));
            } else if (args->structureOutputDescriptor->writeBytes(0, &slot.req, sizeof(slot.req)) != sizeof(slot.req)) {
                ret = kIOReturnVMError;
                break;
            }
            slot.worker = this;
            slot.state = ANE_SLOT_INFLIGHT;
            args->structureOutputSize = sizeof(X1ECdspAneReq);
            ret = kIOReturnSuccess;
            break;
        }
        if (mach_absolute_time() >= endAbs) {
            ret = kIOReturnTimeout;
            break;
        }
        int w = IOLockSleepDeadline(br->lock, &br->pendingEvt, endAbs, THREAD_INTERRUPTIBLE);
        if (w == THREAD_INTERRUPTED) {
            ret = kIOReturnAborted;
            break;
        }
    }
    IOLockUnlock(br->lock);
    return ret;
}

IOReturn X1ECdspUserClient::handleAneComplete(IOExternalMethodArguments *args)
{
    if (!args || (!args->structureInput && !args->structureInputDescriptor) ||
        args->structureInputSize < sizeof(X1ECdspAneResp)) {
        return kIOReturnBadArgument;
    }

    if (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) != 2u) return kIOReturnNotReady;
    AneBridgeState *br = gAneBridge;

    X1ECdspAneResp localResp{};
    if (args->structureInput) {
        memcpy(&localResp, args->structureInput, sizeof(localResp));
    } else {
        if (args->structureInputDescriptor->readBytes(0, &localResp, sizeof(localResp)) != sizeof(localResp)) {
            return kIOReturnBadArgument;
        }
    }

    IOReturn ret = kIOReturnNotFound;
    IOLockLock(br->lock);
    for (uint32_t i = 0u; i < X1E_ANE_BRIDGE_SLOTS; ++i) {
        AneBridgeSlot &slot = br->slots[i];
        if (slot.worker != this || slot.req.reqId != localResp.reqId) continue;
        slot.worker = nullptr;
        if (slot.state == ANE_SLOT_ABANDONED) {
            slot.state = ANE_SLOT_FREE;
        } else {
            memcpy(&slot.resp, &localResp, sizeof(localResp));
            slot.state = ANE_SLOT_DONE;
            IOLockWakeup(br->lock, &slot.doneEvt, true);
        }
        ret = kIOReturnSuccess;
        break;
    }
    IOLockUnlock(br->lock);
    return ret;
}

IOReturn X1ECdspUserClient::handleSurfaceRW(IOExternalMethodArguments *args)
{
    // Only the privileged service may access a surface on behalf of another process.
    if (current_task() != fTask || clientHasPrivilege((void *)fTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
        return kIOReturnNotPrivileged;
    if (!supportsSurfaceLayout(x1eKernelBanner)) return kIOReturnUnsupported;
    if (!args || !args->structureInput || !args->structureOutput ||
        args->structureInputSize != sizeof(X1ECdspSurfaceRWIn) ||
        args->structureOutputSize < sizeof(X1ECdspSurfaceRWOut)) {
        return kIOReturnBadArgument;
    }
    const auto *in = static_cast<const X1ECdspSurfaceRWIn *>(args->structureInput);
    auto *out = static_cast<X1ECdspSurfaceRWOut *>(args->structureOutput);
    if (!in->surfaceId || in->op > 1u || !in->userVa || in->len > 256ULL * 1024ULL * 1024ULL) {
        return kIOReturnBadArgument;
    }

    OSObject *surfObj = retainKernelIOSurfaceById(in->surfaceId);
    if (!surfObj) return kIOReturnNotFound;

    const IOSurface *surf = reinterpret_cast<const IOSurface *>(surfObj);
    IOMemoryDescriptor *smd = x1eCdspSurfMemory(surf);
    if (!smd) {
        surfObj->release();
        return kIOReturnBadArgument;
    }
    const uint64_t smdLen = smd->getLength();
    const uint64_t baseOff = x1eCdspSurfBaseOffset(surf);
    if (baseOff >= smdLen) {
        surfObj->release();
        return kIOReturnBadArgument;
    }
    const uint64_t allocation = x1eCdspSurfAllocSize(surf);
    const uint64_t avail = allocation < smdLen - baseOff ? allocation : smdLen - baseOff;
    if (in->offset > avail || in->len > avail - in->offset) {
        surfObj->release();
        return kIOReturnBadArgument;
    }

    IOReturn ret = kIOReturnSuccess;
    if (in->len > 0ULL) {
        IOMemoryMap *map = smd->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
        if (!map) {
            surfObj->release();
            return kIOReturnNoMemory;
        }
        uint8_t *kva = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
        const uint64_t mapLen = map->getLength();
        if (!kva || baseOff + in->offset + in->len > mapLen) {
            map->release();
            surfObj->release();
            return kIOReturnVMError;
        }
        uint8_t *ptr = kva + baseOff + in->offset;
        if (in->op == 0u) {
            if (copyout(ptr, static_cast<user_addr_t>(in->userVa), static_cast<size_t>(in->len)) != 0)
                ret = kIOReturnVMError;
        } else {
            if (copyin(static_cast<user_addr_t>(in->userVa), ptr, static_cast<size_t>(in->len)) != 0)
                ret = kIOReturnVMError;
            else
                x1e_cdsp_smmu::cleanDcache(ptr, static_cast<size_t>(in->len));
        }
        map->release();
    }
    surfObj->release();
    if (ret == kIOReturnSuccess) {
        out->bytesDone = in->len;
        out->surfaceCap = avail;
        args->structureOutputSize = sizeof(*out);
    }
    return ret;
}

IOReturn X1ECdspUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                           IOExternalMethodDispatch *, OSObject *, void *)
{
    x1e_cdsp::MethodRef method(fMethods);
    if (!method.active) return kIOReturnNotOpen;
    if (!args) return kIOReturnBadArgument;
    // The software ANE tunnel and CPU IOSurface copies never access CDSP
    // hardware. Keep them usable for CPU inference after a failed wake.
    switch (selector) {
    case X1ECdspMethodInvoke:      return handleInvoke(args);
    case X1ECdspMethodAneDequeue:  return handleAneDequeue(args);
    case X1ECdspMethodAneComplete: return handleAneComplete(args);
    case X1ECdspMethodSurfaceRW:   return handleSurfaceRW(args);
    default: break;
    }
    DeviceAccess access;
    const IOReturn rc = access.acquire();
    if (rc != kIOReturnSuccess) return rc;
    switch (selector) {
    case X1ECdspMethodGetInfo:     return handleGetInfo(args);
    case X1ECdspMethodInitAttach:  return handleInitAttach(args);
    case X1ECdspMethodInitCreate:  return handleInitCreate(args);
    case X1ECdspMethodBufAlloc:    return handleBufAlloc(args);
    case X1ECdspMethodBufImport:   return handleBufImport(args);
    case X1ECdspMethodBufFree:     return handleBufFree(args);
    case X1ECdspMethodPerfVote:    return handlePerfVote(args);
    default:                       return kIOReturnUnsupported;
    }
}

extern "C" kern_return_t x1e_cdsp_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t x1e_cdsp_stop(kmod_info_t *, void *)  { return KERN_SUCCESS; }

// ==================== H11ANEIn + ANEDriver IOService & Generic Tunnel UserClient ====================

static IOReturn createAneUserClient(IOService *owner, task_t owningTask, void *securityID,
                                    UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    /* type 1 = ANEServices direct path; give it the class name sandboxed clients are allowed to open. */
    H11ANEInUserClient *uc = (type == 1u) ? new H11ANEInDirectPathClient : new H11ANEInUserClient;
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties)) {
        uc->release();
        return kIOReturnError;
    }
    if (!uc->attach(owner)) {
        uc->release();
        return kIOReturnError;
    }
    if (!uc->start(owner)) {
        uc->detach(owner);
        uc->release();
        return kIOReturnError;
    }
    __atomic_fetch_add(&gAneTrace.opens, 1u, __ATOMIC_RELAXED);
    *handler = uc;
    return kIOReturnSuccess;
}

static void initAneServiceCommon(IOService *svc, const char *name)
{
    if (!gAneTrace.lock)
        gAneTrace.lock = IOLockAlloc();

    ensureAneBridge();

    if (!__atomic_exchange_n(&gAneSysctlRegistered, true, __ATOMIC_ACQ_REL)) {
        sysctl_register_oid(&sysctl__debug_x1e_ane_trace);
    }

    svc->setName(name);
    svc->setProperty("IOClass", name);
    svc->setProperty("IOUserClientClass", "H11ANEInUserClient");
    svc->setProperty("ANEDeviceID", 0ULL, 32);

    OSDictionary *dp = OSDictionary::withCapacity(4);
    if (dp) {
        OSNumber *numAnes = OSNumber::withNumber(1ULL, 32);
        OSNumber *numCores = OSNumber::withNumber(16ULL, 32);
        if (numAnes) { dp->setObject("ANEDeviceCount", numAnes); numAnes->release(); }
        if (numCores) { dp->setObject("ANECoreCount", numCores); numCores->release(); }
        svc->setProperty("DeviceProperties", dp);
        dp->release();
    }

    svc->registerService();
    IOLog("[x1e-ane] %s nub registered on IOResources\n", name);
}

OSDefineMetaClassAndStructors(ANEDriver, IOService)

bool ANEDriver::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    initAneServiceCommon(this, "ANEDriver");
    return true;
}

void ANEDriver::stop(IOService *provider)
{
    IOService::stop(provider);
}

IOReturn ANEDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  OSDictionary *properties, IOUserClient **handler)
{
    return createAneUserClient(this, owningTask, securityID, type, properties, handler);
}

IOReturn ANEDriver::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                  IOUserClient **handler)
{
    return createAneUserClient(this, owningTask, securityID, type, nullptr, handler);
}

OSDefineMetaClassAndStructors(H11ANEIn, IOService)

bool H11ANEIn::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    initAneServiceCommon(this, "H11ANEIn");
    return true;
}

void H11ANEIn::stop(IOService *provider)
{
    IOService::stop(provider);
}

IOReturn H11ANEIn::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 OSDictionary *properties, IOUserClient **handler)
{
    return createAneUserClient(this, owningTask, securityID, type, properties, handler);
}

IOReturn H11ANEIn::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 IOUserClient **handler)
{
    return createAneUserClient(this, owningTask, securityID, type, nullptr, handler);
}

OSDefineMetaClassAndStructors(H11ANEInUserClient, IOUserClient)
OSDefineMetaClassAndStructors(H11ANEInDirectPathClient, H11ANEInUserClient)

bool H11ANEInUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type,
                                      OSDictionary *properties)
{
    if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
        return false;
    fTask = owningTask;
    fType = type;
    return true;
}

bool H11ANEInUserClient::start(IOService *provider)
{
    return IOUserClient::start(provider);
}

void H11ANEInUserClient::stop(IOService *provider)
{
    IOUserClient::stop(provider);
}

IOReturn H11ANEInUserClient::clientClose()
{
    __atomic_fetch_add(&gAneTrace.closes, 1u, __ATOMIC_RELAXED);
    terminate();
    return kIOReturnSuccess;
}

IOReturn H11ANEInUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                                            IOExternalMethodDispatch *, OSObject *, void *)
{
    const int32_t callerPid = proc_selfpid();
    const uint32_t scInCnt  = args ? args->scalarInputCount : 0u;
    const uint32_t stInSz   = args ? args->structureInputSize : 0u;
    const uint32_t stOutCap = args ? args->structureOutputSize : 0u;
    const uint8_t  isAsync  = (args && args->asyncWakePort != MACH_PORT_NULL) ? 1u : 0u;

    if (gAneTrace.lock) {
        IOLockLock(gAneTrace.lock);
        uint32_t idx = gAneTrace.wrIdx++;
        AneTraceEntry &e = gAneTrace.ring[idx & 31u];
        e.pid         = callerPid;
        e.ucType      = fType;
        e.selector    = selector;
        e.scalarInCnt = scInCnt;
        e.structInSz  = stInSz;
        e.structOutSz = stOutCap;
        e.isAsync     = isAsync;
        IOLockUnlock(gAneTrace.lock);
    }
    const uint32_t callSeq = __atomic_fetch_add(&gAneTrace.calls, 1u, __ATOMIC_RELAXED);
    if (callSeq < 32u) {
        IOLog("[x1e-ane] uc pid=%d type=%u sel=%u async=%u scIn=%u stIn=%u stOut=%u\n",
              callerPid, fType, selector, isAsync, scInCnt, stInSz, stOutCap);
    }

    if (__atomic_load_n(&gAneBridgeInit, __ATOMIC_ACQUIRE) != 2u) return kIOReturnUnsupported;
    AneBridgeState *br = gAneBridge;
    if (!args || stInSz > X1E_ANE_MAX_STRUCT || scInCnt > 16u || (scInCnt && !args->scalarInput))
        return kIOReturnBadArgument;

    uint64_t ticks = 0ULL;
    nanoseconds_to_absolutetime(15000ULL * 1000000ULL, &ticks);
    const uint64_t endAbs = mach_absolute_time() + ticks;

    IOLockLock(br->lock);
    if (!br->activeWorkers) {
        IOLockUnlock(br->lock);
        return kIOReturnUnsupported;
    }
    int slotIdx = -1;
    for (uint32_t i = 0u; i < X1E_ANE_BRIDGE_SLOTS; ++i) {
        if (br->slots[i].state == ANE_SLOT_FREE) {
            slotIdx = static_cast<int>(i);
            break;
        }
    }
    if (slotIdx < 0) {
        IOLockUnlock(br->lock);
        return kIOReturnNoResources;
    }

    AneBridgeSlot &slot = br->slots[slotIdx];
    slot.state = ANE_SLOT_PREPARING;
    const uint64_t requestId = br->nextReqId++;
    IOLockUnlock(br->lock);
    auto discard = [&](IOReturn error) {
        IOLockLock(br->lock);
        slot.state = ANE_SLOT_FREE;
        IOLockUnlock(br->lock);
        return error;
    };
    bzero(&slot.req, sizeof(slot.req));
    bzero(&slot.resp, sizeof(slot.resp));
    slot.req.reqId        = requestId;
    slot.req.pid          = static_cast<uint32_t>(callerPid);
    slot.req.ucType       = fType;
    slot.req.selector     = selector;
    slot.req.isAsync      = isAsync;
    slot.req.scalarInCnt  = (scInCnt <= 16u) ? scInCnt : 16u;
    slot.req.structInSz   = stInSz;
    slot.req.structOutCap = stOutCap;
    for (uint32_t i = 0u; i < slot.req.scalarInCnt; ++i) {
        slot.req.scalarIn[i] = args->scalarInput[i];
    }
    const uint32_t copyIn = (stInSz <= X1E_ANE_MAX_STRUCT) ? stInSz : X1E_ANE_MAX_STRUCT;
    if (copyIn > 0u) {
        if (args->structureInput) {
            memcpy(slot.req.structIn, args->structureInput, copyIn);
        } else if (!args->structureInputDescriptor ||
                   args->structureInputDescriptor->readBytes(0, slot.req.structIn, copyIn) != copyIn) {
            return discard(kIOReturnVMError);
        }
    }

    AneEvents events;
    if (selector == 2u && copyIn >= 0xc38u) {
        uint64_t addr = 0;
        memcpy(&addr, slot.req.structIn + 0xc30u, sizeof(addr));
        if (addr && current_task() != fTask) return discard(kIOReturnNotPrivileged);
        IOReturn status = events.prepare(addr, fTask, endAbs);
        if (status == kIOReturnSuccess) status = waitForGpuInputs(slot.req.structIn, endAbs);
        if (status != kIOReturnSuccess) return discard(status);
    }

    IOLockLock(br->lock);
    if (!br->activeWorkers || mach_absolute_time() >= endAbs) {
        slot.state = ANE_SLOT_FREE;
        const IOReturn error = br->activeWorkers ? kIOReturnTimeout : kIOReturnAborted;
        IOLockUnlock(br->lock);
        return error;
    }
    if (selector == 0u && copyIn >= 24u) {
        memcpy(&fFrameDoneFunc, slot.req.structIn + 8u, sizeof(fFrameDoneFunc));
        memcpy(&fFrameDoneRefcon, slot.req.structIn + 16u, sizeof(fFrameDoneRefcon));
    }
    const auto callback = fFrameDoneFunc;
    const auto refcon = fFrameDoneRefcon;
    slot.state = ANE_SLOT_PENDING;
    IOLockWakeup(br->lock, &br->pendingEvt, false);

    IOReturn waitErr = kIOReturnSuccess;
    while (slot.state == ANE_SLOT_PENDING || slot.state == ANE_SLOT_INFLIGHT) {
        if (mach_absolute_time() >= endAbs) {
            waitErr = kIOReturnTimeout;
            break;
        }
        int w = IOLockSleepDeadline(br->lock, &slot.doneEvt, endAbs, THREAD_INTERRUPTIBLE);
        if (w == THREAD_INTERRUPTED) {
            waitErr = kIOReturnAborted;
            break;
        }
    }

    X1ECdspAneResp localResp{};
    if (slot.state == ANE_SLOT_DONE) {
        // Completion won the race with timeout or interruption.
        waitErr = kIOReturnSuccess;
        memcpy(&localResp, &slot.resp, sizeof(localResp));
    }
    slot.state = slot.state == ANE_SLOT_INFLIGHT ? ANE_SLOT_ABANDONED : ANE_SLOT_FREE;
    IOLockUnlock(br->lock);

    if (waitErr != kIOReturnSuccess) {
        return waitErr;
    }

    if (args) {
        const uint32_t scOut = (localResp.scalarOutCnt <= args->scalarOutputCount && localResp.scalarOutCnt <= 16u)
                             ? localResp.scalarOutCnt
                             : ((args->scalarOutputCount <= 16u) ? args->scalarOutputCount : 16u);
        for (uint32_t i = 0u; i < scOut; ++i) {
            args->scalarOutput[i] = localResp.scalarOut[i];
        }
        args->scalarOutputCount = scOut;

        const uint32_t stOut = (localResp.structOutSz <= args->structureOutputSize &&
                                localResp.structOutSz <= X1E_ANE_MAX_STRUCT)
                             ? localResp.structOutSz : 0u;
        if (stOut > 0u) {
            if (args->structureOutput) {
                memcpy(args->structureOutput, localResp.structOut, stOut);
            } else if (!args->structureOutputDescriptor ||
                       args->structureOutputDescriptor->writeBytes(0, localResp.structOut, stOut) != stOut) {
                return kIOReturnVMError;
            }
            args->structureOutputSize = stOut;
        }

        if (localResp.kr == KERN_SUCCESS) events.signal();

        IOReturn asyncKr = kIOReturnSuccess;
        if (isAsync && localResp.sendAsync != 0u) {
            OSAsyncReference64 ref{};
            bzero(ref, sizeof(ref));
            if (args->asyncReference) {
                memcpy(ref, args->asyncReference, sizeof(ref));
            }
            if (callback != 0ULL) {
                ref[kIOAsyncCalloutFuncIndex]   = callback;
                ref[kIOAsyncCalloutRefconIndex] = refcon;
            }
            const uint32_t refCnt = (localResp.asyncRefCnt <= 16u) ? localResp.asyncRefCnt : 16u;
            asyncKr = sendAsyncResult64(ref,
                                        static_cast<IOReturn>(localResp.asyncStatus),
                                        reinterpret_cast<io_user_reference_t *>(localResp.asyncRefs),
                                        refCnt);
        }
        if (callSeq < 32u) {
            IOLog("[x1e-ane] done pid=%d sel=%u shEv(w=%u s=%u ok=%u) asyncKr=0x%x\n",
                  callerPid, selector, events.waits, events.signals, events.completed, asyncKr);
        }
    }
    return static_cast<IOReturn>(localResp.kr);
}
