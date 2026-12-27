// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EPlatformShared.h: Clean-room cross-kext shared platform bridge published on
// IOService::getPlatform() ("X1EPlatformSharedPtr") so independent MH_FILESET kexts
// (X1EGopDisplay, X1EI2CHID, X1EAdrenoProbe, future Audio/Iris/CDSP) share:
//   - G-1: Global TrustZone SCM / PAS transaction mutex (X1EScmLockGuard)
//   - S1/M3: Lockless HID/cursor interaction timestamp, CPU gov wake callback,
//            and max CPU cluster utilization for DDR bandwidth floor voting.

#pragma once

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <libkern/c++/OSNumber.h>
#include <stdint.h>

static constexpr uint64_t kX1EPlatformSharedMagic = 0x5831455348524431ULL; // 'X1ESHRD1'

struct X1EPlatformShared {
    uint64_t magic;
    IOLock *scmLock;
    volatile uint32_t scmOwnerTag;
    volatile uint64_t scmCallCount;
    volatile uint64_t scmContendCount;
    volatile uint64_t lastUserInputAbs;
    volatile uint64_t lastGovWakeAbs;
    volatile uint32_t cpuMaxClusterUtil;
    volatile uint32_t inputBoostDisabled;
    void (*volatile wakeCpuGovFn)(void);

    // G-2b: System S2Idle coordination & clamshell telemetry across kexts
    volatile uint32_t systemSleeping;
    volatile uint32_t displayOff;
    volatile uint32_t lidOpen;
    volatile uint32_t vpuActiveCount; // Active VPU33 decode/encode sessions requesting DDR BW floor
    void (*volatile hidPreSleepFn)(void);
    void (*volatile hidPostWakeFn)(void);
    void (*volatile gpuPreSleepFn)(void);
    void (*volatile gpuPostWakeFn)(void);

    // Stage 5 AirDrop A3: 2.4 GHz Wi-Fi/AWDL <-> BLE scan duty-cycle coexistence
    volatile uint32_t wifiBtCoex2gActive;
    // 原 reservedCoex（无人使用），同偏移同大小复用，不改结构布局：多个预编译 kext 会按旧 sizeof 分配本结构。
    // 存储最近一次 I/O 的 uptime 毫秒低 32 位（0 = 从未），gov=3 据此给发起 I/O 的簇保底（debug.x1e_io_boost）。
    volatile uint32_t storageIoLastMs;
    void (*volatile wifiBtCoexNotifyFn)(uint32_t active);
    volatile int displayTouchMode;
    volatile uint32_t displayHubSeen;

    // Stage N (CDSP NPU): DDR bandwidth floor & shared RSC/RPMh serialization
    volatile uint32_t cdspActiveCount;
    IOLock *rpmhLock;

    // Sleep IRQ quiescing for PCIe4 Wi-Fi MSI (INTID 173 / SPI 141)
    void (*volatile wifiPreSleepFn)(void);
    void (*volatile wifiPostWakeFn)(void);

    // M1: 全栈电源树静默位图与 Wi-Fi MHI M3 睡眠遥测（仅在尾部追加，保持既有偏移兼容）
    volatile uint32_t sleepQuiesceMask;
    volatile uint32_t sleepPhase;
    volatile uint32_t wifiM3State;
    volatile uint32_t wifiM3Count;
    volatile uint32_t wifiM3FailCount;

    // Campaign B: USB DWC3 睡眠门控回调（尾部追加，保持既有偏移兼容）
    void (*volatile usbPreSleepFn)(void);
    void (*volatile usbPostWakeFn)(void);
    // Set by the display driver before usbPreSleepFn: a Type-C port drives a display through its combo PHY, so the USB clocks stay on.
    volatile uint32_t usbPhyDrivesDisplay;
    // Level of mxc.lvl the video firmware needs as long as it is loaded, under rpmhLock. A vote replaces the one before from any driver.
    uint32_t vpuMxcFloor;
};

static inline X1EPlatformShared *x1ePlatformShared()
{
    static X1EPlatformShared *sCached = nullptr;
    X1EPlatformShared *p = __atomic_load_n(&sCached, __ATOMIC_ACQUIRE);
    if (p && p->magic == kX1EPlatformSharedMagic)
        return p;

    IOService *plat = reinterpret_cast<IOService *>(IOService::getPlatform());
    if (!plat)
        return nullptr;

    OSObject *obj = plat->copyProperty("X1EPlatformSharedPtr");
    OSNumber *num = OSDynamicCast(OSNumber, obj);
    if (num) {
        const uint64_t addr = num->unsigned64BitValue();
        if (addr) {
            X1EPlatformShared *cand = reinterpret_cast<X1EPlatformShared *>(static_cast<uintptr_t>(addr));
            if (cand->magic == kX1EPlatformSharedMagic) {
                __atomic_store_n(&sCached, cand, __ATOMIC_RELEASE);
                p = cand;
            }
        }
    }
    if (obj)
        obj->release();
    return p;
}

static inline X1EPlatformShared *x1ePlatformSharedInit()
{
    if (X1EPlatformShared *existing = x1ePlatformShared())
        return existing;

    IOService *plat = reinterpret_cast<IOService *>(IOService::getPlatform());
    if (!plat)
        return nullptr;

    auto *p = static_cast<X1EPlatformShared *>(IOMallocZero(sizeof(X1EPlatformShared)));
    if (!p)
        return nullptr;
    p->scmLock = IOLockAlloc();
    if (!p->scmLock) {
        IOFree(p, sizeof(X1EPlatformShared));
        return nullptr;
    }
    p->rpmhLock = IOLockAlloc();
    if (!p->rpmhLock) {
        IOLockFree(p->scmLock);
        IOFree(p, sizeof(X1EPlatformShared));
        return nullptr;
    }
    p->magic = kX1EPlatformSharedMagic;
    __asm__ volatile("dmb ish" ::: "memory");

    OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)), 64u);
    if (!num) {
        IOLockFree(p->scmLock);
        IOFree(p, sizeof(X1EPlatformShared));
        return nullptr;
    }
    plat->setProperty("X1EPlatformSharedPtr", num);
    num->release();
    return x1ePlatformShared();
}

static inline X1EPlatformShared *x1ePlatformSharedWait(uint32_t maxWaitMs)
{
    for (uint32_t waited = 0; waited <= maxWaitMs; waited += 10u) {
        if (X1EPlatformShared *p = x1ePlatformShared())
            return p;
        if (waited < maxWaitMs)
            IOSleep(10);
    }
    return x1ePlatformShared();
}

static inline void x1eNoteUserInteraction()
{
    X1EPlatformShared *s = x1ePlatformShared();
    if (!s || __atomic_load_n(&s->inputBoostDisabled, __ATOMIC_RELAXED) != 0u)
        return;
    const uint64_t now = mach_absolute_time();
    __atomic_store_n(&s->lastUserInputAbs, now, __ATOMIC_RELEASE);
    void (*wakeFn)(void) = __atomic_load_n(&s->wakeCpuGovFn, __ATOMIC_ACQUIRE);
    if (wakeFn) {
        uint64_t prevWake = __atomic_load_n(&s->lastGovWakeAbs, __ATOMIC_RELAXED);
        uint64_t dtNs = 0;
        if (now > prevWake)
            absolutetime_to_nanoseconds(now - prevWake, &dtNs);
        if (prevWake == 0 || dtNs >= 4000000ULL) {
            if (__atomic_compare_exchange_n(&s->lastGovWakeAbs, &prevWake, now, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                wakeFn();
            }
        }
    }
}

static inline uint32_t x1eUptimeMs32()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint32_t ms = static_cast<uint32_t>(ns / 1000000ULL);
    return ms ? ms : 1u;
}

// 存储驱动每个 I/O 请求调用：记下时间；从空闲进入 I/O（>30 ms 无 I/O）时立即叫醒调频器，不等下一个 tick
static inline void x1eNoteStorageIo()
{
    X1EPlatformShared *s = x1ePlatformShared();
    if (!s)
        return;
    const uint32_t nowMs = x1eUptimeMs32();
    const uint32_t prev = __atomic_exchange_n(&s->storageIoLastMs, nowMs, __ATOMIC_ACQ_REL);
    if (prev == 0u || static_cast<uint32_t>(nowMs - prev) > 30u) {
        void (*wakeFn)(void) = __atomic_load_n(&s->wakeCpuGovFn, __ATOMIC_ACQUIRE);
        if (wakeFn)
            wakeFn();
    }
}

struct X1EScmLockGuard {
    X1EPlatformShared *shared = nullptr;
    IOLock *locked = nullptr;

    explicit X1EScmLockGuard(uint32_t ownerTag, uint32_t waitMs = 300u)
    {
        shared = x1ePlatformSharedWait(waitMs);
        if (shared && shared->scmLock) {
            if (!IOLockTryLock(shared->scmLock)) {
                __atomic_add_fetch(&shared->scmContendCount, 1ULL, __ATOMIC_RELAXED);
                IOLockLock(shared->scmLock);
            }
            locked = shared->scmLock;
            __atomic_store_n(&shared->scmOwnerTag, ownerTag, __ATOMIC_RELEASE);
            __atomic_add_fetch(&shared->scmCallCount, 1ULL, __ATOMIC_RELAXED);
        }
    }

    ~X1EScmLockGuard()
    {
        if (locked) {
            if (shared)
                __atomic_store_n(&shared->scmOwnerTag, 0u, __ATOMIC_RELEASE);
            IOLockUnlock(locked);
        }
    }

    X1EScmLockGuard(const X1EScmLockGuard &) = delete;
    X1EScmLockGuard &operator=(const X1EScmLockGuard &) = delete;
};

struct X1ERpmhLockGuard {
    X1EPlatformShared *shared = nullptr;
    IOLock *locked = nullptr;

    explicit X1ERpmhLockGuard(uint32_t waitMs = 300u)
    {
        shared = x1ePlatformSharedWait(waitMs);
        if (shared && shared->rpmhLock) {
            IOLockLock(shared->rpmhLock);
            locked = shared->rpmhLock;
        }
    }

    ~X1ERpmhLockGuard()
    {
        if (locked)
            IOLockUnlock(locked);
    }

    X1ERpmhLockGuard(const X1ERpmhLockGuard &) = delete;
    X1ERpmhLockGuard &operator=(const X1ERpmhLockGuard &) = delete;
};
