/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4.cpp: Lenovo Yoga Slim 7x (X1E80100) USB4 Host Router U1 驱动。
 *
 * 默认完全惰性关闭（x1e-usb4=0）。通过 boot-arg `x1e-usb4=<掩码>` 启用允许测试的端口：
 *   bit 0 = Port 0（左后, UBF0.PRT0 @ 0x15600000）
 *   只接受 1，保护 Port 1（当前有线管理网卡）和 Port 2。启动不自动碰硬件。
 *   管理员确认端口空闲后用 debug.x1e_usb4_u1_cycle=1..100 触发。
 *   debug.x1e_usb4_status 只读取缓存。
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "X1EUsb4Regs.h"
#include "X1EUsb4State.h"
#if X1E_USB4_HANDOFF
#include "X1EUsb4Probe.h"
#include "X1EUsb4Rails.h"
#include "X1EUsb4Pipe.h"
#include "../native-display/X1EPlatformShared.h"
#endif
#if X1E_USB4_FW_CHECK
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/crypto/sha2.h>
#include "X1EUsb4Fw.h"
#endif
#if X1E_USB4_ID_CHECK
#include "X1EUsb4Identity.h"
#endif
#if X1E_USB4_R1
#include "X1EUsb4R1Kernel.h"
#include "../native-display/X1ETypecPanSnapshot.h"
#endif

extern "C" {
void thread_set_thread_name(thread_t th, const char *name);
}

using namespace x1e_usb4;

namespace {

#if X1E_USB4_ID_CHECK
const char *inspectLocalDrom()
{
    using namespace x1e_adsp_survey;
    auto *md = IOMemoryDescriptor::withPhysicalAddress(kSmemPhys, kSmemSize, kIODirectionIn);
    if (!md) return "no-descriptor";
    auto *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
    md->release();
    if (!map) return "no-map";
    const char *result = "bad-map";
    if (map->getVirtualAddress() && map->getLength() == kSmemSize) {
        auto *words = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress());
        result = inspectIdentity([words](uint32_t offset) {
            if ((offset & 3) || offset >= kSmemSize) return 0xffffffffu;
            return words[offset / 4];
        }, [] { __asm__ volatile("dsb sy" ::: "memory"); });
    }
    map->release();
    return result;
}
#endif

#if X1E_USB4_FW_CHECK
// 只映射 DarwinBoot 提供的内存，只读，不上传到 Router。
FirmwareStatus inspectFirmware()
{
    IORegistryEntry *node = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!node) return FirmwareStatus::Missing;
    OSData *data = OSDynamicCast(OSData, node->getProperty("GpuAddon"));
    uint64_t range[2] = {};
    if (data && data->getLength() == sizeof(range))
        memcpy(range, data->getBytesNoCopy(), sizeof(range));
    node->release();
    if (!range[0] || !range[1]) return FirmwareStatus::Missing;
    if (range[1] < 24 || range[1] > (64u << 20) || range[0] + range[1] < range[0])
        return FirmwareStatus::BadAddon;
    auto *md = IOMemoryDescriptor::withPhysicalAddress(range[0], range[1], kIODirectionIn);
    if (!md) return FirmwareStatus::BadAddon;
    auto *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    md->release();
    if (!map) return FirmwareStatus::BadAddon;
    auto hash = [](const uint8_t *bytes, size_t size, uint8_t *out) {
        SHA256_CTX ctx;
        SHA256_Init(&ctx);
        SHA256_Update(&ctx, bytes, size);
        SHA256_Final(out, &ctx);
    };
    FirmwareStatus status = checkFirmwareAddon(
        reinterpret_cast<const uint8_t *>(map->getVirtualAddress()), range[1], hash);
    map->release();
    return status;
}
#endif

struct Win {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    uint32_t size = 0;

    bool open(uint64_t phys, uint32_t sz, bool readOnly = false)
    {
        if (va) return true;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, sz, readOnly ? kIODirectionIn : kIODirectionInOut);
        if (!md) return false;
        map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | (readOnly ? kIOMapReadOnly : 0));
        md->release();
        if (!map) return false;
        if (!map->getVirtualAddress() || map->getLength() != sz) {
            map->release();
            map = nullptr;
            return false;
        }
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        size = sz;
        return va != nullptr;
    }

    uint32_t rd(uint32_t off) const
    {
        if (!va || (off & 3u) || off > size - 4u) return 0xFFFFFFFFu;
        const uint32_t v = *reinterpret_cast<volatile uint32_t *>(va + off);
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }

    void wr(uint32_t off, uint32_t v) const
    {
        if (!va || (off & 3u) || off > size - 4u) return;
        __asm__ volatile("dsb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(va + off) = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct KernelOps {
    Win win[4]; // Blk::Gcc, Tcsr, Router0, Router1；绝不含 Port 2 Router

    bool mapForMask(uint32_t allowedMask)
    {
        return allowedMask == 1u && win[static_cast<int>(Blk::Gcc)].open(kGccPhys, kGccSize) &&
               win[static_cast<int>(Blk::Router0)].open(kPorts[0].routerPhys, kRouterSize, true);
    }

    bool mapped(Blk b) const { return win[static_cast<int>(b)].va != nullptr; }
    uint32_t rd(Blk b, uint32_t off) { return win[static_cast<int>(b)].rd(off); }
    void wr(Blk b, uint32_t off, uint32_t v) { win[static_cast<int>(b)].wr(off, v); }

    void udelay(uint32_t us)
    {
        if (us >= 1000u)
            IOSleep((us + 999u) / 1000u);
        else
            IODelay(us);
    }
};

KernelOps gOps{};
Usb4U1Controller<KernelOps> *gCtrl = nullptr;
IOLock *gLock = nullptr;
IOLock *gCacheLock = nullptr;
IOService *gService = nullptr;

uint32_t gRawMask = 0;
uint32_t gAllowedMask = 0;
volatile uint32_t gWorkerBusy = 0;
int32_t gLastCycleCode = 0;
char gCachedStatus[3072] = "x1e-usb4: uninitialized\n";
bool gSysctlsRegistered = false;
#if X1E_USB4_R1
x1e_usb4_r1::R1Context *gR1Ports[kPortCount] = {};
IOLock *gPortLocks[kPortCount] = {};
IOLock *gHwInitLock = nullptr;
volatile uint32_t gPortBusy[kPortCount] = {};
uint32_t gPortAutoAttempts[kPortCount] = {};
int32_t gR1LastCmd = 0;
volatile uint32_t gAutoStop = 0u;
volatile uint32_t gAutoRunning = 0u;
bool gAutoEnable = true;

int primaryR1Port()
{
    for (int p = int(kPortCount) - 1; p >= 0; --p) {
        if (gR1Ports[p] && gR1Ports[p]->linkActive) return p;
    }
    for (int p = int(kPortCount) - 1; p >= 0; --p) {
        if (gR1Ports[p] && gR1Ports[p]->treeValid) return p;
    }
    for (int p = int(kPortCount) - 1; p >= 0; --p) {
        if (gR1Ports[p]) return p;
    }
    return -1;
}

void updateStatusCacheFromPort(int p)
{
    if (p < 0 || p >= int(kPortCount) || !gR1Ports[p] || !gCacheLock) return;
    char *tmp = static_cast<char *>(IOMalloc(4096u));
    if (!tmp) return;
    gR1Ports[p]->format(tmp, 4096u);
    IOLockLock(gCacheLock);
    strlcpy(gCachedStatus, tmp, sizeof(gCachedStatus));
    IOLockUnlock(gCacheLock);
    IOFree(tmp, 4096u);
}

// P0 USB3 + DP Pin D dock only. The existing auto worker owns the tracker.
// A fresh open interval and both PAN transitions are required on every attach.
namespace p0Orientation
{
using Snapshot = x1e_typec::PanSnapshot;
static unsigned serial;
static bool isIdle(IOService *usb, uint32_t &epoch)
{
    epoch = 0;
    return usb && !usb->isInactive() &&
           usb->callPlatformFunction("X1EIdleEpochV1", false, nullptr, &epoch, nullptr, nullptr) ==
               kIOReturnSuccess &&
           epoch;
}
static char status[768] = "not sampled";
struct IO {
    Win gcc{}, qmp{}, root{}, se{};
    ~IO()
    {
        for (auto *w : wins)
            if (w->map)
                w->map->release();
    }
    Win *wins[4] = {&se, &root, &qmp, &gcc};
    uint32_t i2cRd(uint32_t off) { return se.rd(off); }
    void i2cWr(uint32_t off, uint32_t value) { se.wr(off, value); }
    void udelay(uint32_t us) { IODelay(us); }
};
struct Capture {
    Snapshot port{};
    uint32_t n = 0, mode = 0, code = 0, usb2 = 0, usb3 = 0, cmd = 0, sts = 0;
    uint32_t clocks[11]{}, com[13]{}, fw = 0, busy = 0, ios = 0, irq = 0, ps = 0;
    int result = -999;
    void publish()
    {
        IOLockLock(gCacheLock);
        snprintf(status, sizeof(status),
                 "n=%u action=%u code=%u gen=%llu pan=%u/%u/%u/%u/%u/%x/%x "
                 "root=%x/%x/%x/%x power=%x/%x aux=%x/%x rst=%x/%x/%x/%x qup=%x/%x/%x "
                 "com=%x/%x/%x/%x/%x/%x pcs=%x/%x/%x/%x/%x/%x/%x i2c=%x/%x/%x/%x rc=%d ps=%06x\n",
                 n, mode, code, (unsigned long long)port.generation, unsigned(port.valid),
                 unsigned(port.orientation), unsigned(port.mux), unsigned(port.pin), unsigned(port.hpd),
                 unsigned(port.svid), unsigned(port.ext), cmd, sts, usb2, usb3, clocks[0], clocks[1],
                 clocks[2], clocks[3], clocks[4], clocks[5], clocks[6], clocks[7], clocks[8], clocks[9],
                 clocks[10], com[0], com[1], com[2], com[3], com[4], com[5], com[6], com[7], com[8], com[9],
                 com[10], com[11], com[12], fw, busy, ios, irq, result, ps);
        IOLockUnlock(gCacheLock);
    }
};
static bool pan(IOService *disp, Snapshot &p)
{
    return disp && !disp->isInactive() &&
           disp->callPlatformFunction("X1ETypecPanSnapshotV1", false, nullptr, &p, nullptr, nullptr) ==
               kIOReturnSuccess;
}
static bool ready(const x1e_usb4_r1::R1Context &c)
{
    return gAllowedMask == 7u && !c.targetPort && !c.treeValid && !c.linkActive && !c.hotplugMonitorEnabled &&
           !c.pathsEnabled && !c.boot.powered && !c.boot.mcuRunning && !c.boot.phyOn &&
           !__atomic_load_n(&gAutoStop, __ATOMIC_ACQUIRE) && !x1e_usb4_r1::R1Context::isSystemSleeping();
}
#include "X1EP0Orientation.inc"
static IOService *findService(const char *name)
{
    auto *match = IOService::serviceMatching(name);
    if (!match)
        return nullptr;
    auto *service = IOService::copyMatchingService(match);
    match->release();
    return service;
}
static void step()
{
    if (disabled || gAllowedMask != 7u || !gR1Ports[0] || !gPortLocks[0] || !gHwInitLock)
        return;
    auto *disp = findService("AppleParavirtDisplay");
    Snapshot p{};
    IOService *usb = nullptr;
    uint32_t epoch = 0;
    if (!pan(disp, p))
        resetTrack();
    else {
        // No root query on an already attached or unrelated port.
        if (p.open || track.phase >= 2) {
            usb = findService("X1EUsbManager");
            (void)isIdle(usb, epoch);
        }
        if (track.update(p, nowMs(), epoch)) {
            Capture s{};
            s.n = ++serial;
            s.mode = 31u + track.ori;
            s.code = 19;
            auto *c = gR1Ports[0];
            unsigned free = 0;
            if (__atomic_compare_exchange_n(&gPortBusy[0], &free, 1u, false, __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE)) {
                if (IOLockTryLock(gPortLocks[0])) {
                    if (IOLockTryLock(gHwInitLock)) {
                        s.code = sample(s, disp, *c, usb);
                        IOLockUnlock(gHwInitLock);
                    }
                    IOLockUnlock(gPortLocks[0]);
                }
                __atomic_store_n(&gPortBusy[0], 0u, __ATOMIC_RELEASE);
            }
            resetTrack();
            s.publish();
        }
        __atomic_store_n(&trackState, track.phase, __ATOMIC_RELEASE);
    }
    if (usb)
        usb->release();
    if (disp)
        disp->release();
}
static int readStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char buf[832];
    if (!gCacheLock)
        return ENXIO;
    IOLockLock(gCacheLock);
    snprintf(buf, sizeof(buf), "phase=%u %s", __atomic_load_n(&trackState, __ATOMIC_ACQUIRE), status);
    IOLockUnlock(gCacheLock);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
} // namespace p0Orientation

void autoPlugWorker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "x1e-usb4-auto");
    __atomic_store_n(&gAutoRunning, 1u, __ATOMIC_RELEASE);
    IOLog("[x1e-usb4-auto] 3-port coordinator started (allowed=0x%x)\n", gAllowedMask);
    // 等待系统、SMEM 与 PMIC Glink / Type-C PAN 完成初始化
    IOSleep(1500u);

    // 开机零硬件干扰：先为所有使能口发布待机态雷电树（系统信息即刻呈现完整 3 棵雷电树）
    bool idlePublished = false;
    for (unsigned retry = 0u; retry < 10u && !__atomic_load_n(&gAutoStop, __ATOMIC_ACQUIRE) && !idlePublished; ++retry) {
        if (!gService) { IOSleep(500u); continue; }
        uint32_t serial = 0u;
        for (uint32_t p = 0u; p < kPortCount; ++p) {
            if (gR1Ports[p]) { serial = gR1Ports[p]->readSocSerial(); break; }
        }
        if (serial != 0u) {
            for (uint32_t p = 0u; p < kPortCount; ++p) {
                if (gR1Ports[p] && gPortLocks[p]) {
                    IOLockLock(gPortLocks[p]);
                    gR1Ports[p]->publishIdlePanel(gService, serial);
                    IOLockUnlock(gPortLocks[p]);
                }
            }
            idlePublished = true;
            break;
        }
        IOSleep(500u);
    }
    if (!idlePublished)
        IOLog("[x1e-usb4-auto] WARN: SMEM serial not ready for idle TB trees\n");

    // 常驻轮询三口 PAN：仅对 mux==4（真正插入 USB4/雷电设备）的口按需冷启，绝不干扰空口或充电口
    while (!__atomic_load_n(&gAutoStop, __ATOMIC_ACQUIRE)) {
        if (!gService || x1e_usb4_r1::R1Context::isSystemSleeping()) {
            p0Orientation::resetTrack();
            IOSleep(1000u);
            continue;
        }
        p0Orientation::step();
        for (uint32_t p = 0u; p < kPortCount && !__atomic_load_n(&gAutoStop, __ATOMIC_ACQUIRE); ++p) {
            auto *ctx = gR1Ports[p];
            if (!ctx || !gPortLocks[p] || ctx->treeValid) continue;
            uint32_t panWord = 0u, panExt = 0u;
            const bool panOk = ctx->queryPanPort(p, panWord, panExt);
            const auto info = x1e_typec_dp::unpackPort(panWord);
            if (!panOk || info.mux != 4u) {
                gPortAutoAttempts[p] = 0u;
                continue;
            }
            if (gPortAutoAttempts[p] >= 5u) continue;
            uint32_t expected = 0u;
            if (!__atomic_compare_exchange_n(&gPortBusy[p], &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                continue;
            gPortAutoAttempts[p]++;
            IOLog("[x1e-usb4-auto] p%u PAN USB4 cable detected (pan=%#x ext=%#x ori=%u), auto bring-up %u/5\n",
                  p, panWord, panExt, unsigned(info.orientation), gPortAutoAttempts[p]);
            IOLockLock(gPortLocks[p]);
            int32_t rc = 0;
            if (!ctx->treeValid) rc = ctx->startAndEnumerate(gService);
            if (rc == 0 && !ctx->linkActive) rc = ctx->connectLink(gService, false, true);
            gR1LastCmd = rc;
            updateStatusCacheFromPort(int(p));
            __atomic_store_n(&gLastCycleCode, rc, __ATOMIC_RELEASE);
            __atomic_store_n(&gPortBusy[p], 0u, __ATOMIC_RELEASE);
            IOLockUnlock(gPortLocks[p]);
            if (rc == 0 && ctx->linkActive) {
                IOLog("[x1e-usb4-auto] p%u auto bring-up succeeded (hotplug monitor active)\n", p);
            } else {
                IOLog("[x1e-usb4-auto] p%u auto bring-up attempt %u rc=%d\n", p, gPortAutoAttempts[p], rc);
            }
        }
        IOSleep(250u);
    }
    __atomic_store_n(&gAutoRunning, 0u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
#endif

#if X1E_USB4_HANDOFF
// 两个驱动的启动期保留保持到重启。gLock 只串行化 USB4 请求，不跨驱动传递锁。
Port0Handoff gPort0{};
bool gIdentityReady = false;

IOService *findPeer(const char *name)
{
    auto *match = IOService::serviceMatching(name);
    if (!match) return nullptr;
    auto *peer = IOService::copyMatchingService(match);
    match->release();
    return peer;
}

// 预检只映射 GCC 和已隔离的 Port 0 DWC3，两个映射均只读。
struct RuntimeBus {
    IOService *display, *usb;
    X1EPlatformShared *shared;
    Win supply{}, controller{};
    ~RuntimeBus() {
        if (controller.map) controller.map->release();
        if (supply.map) supply.map->release();
    }
    bool awake() const {
        return shared && !__atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE);
    }
    bool peer(bool xhci, LeaseRequest &r) const {
        auto *p = xhci ? usb : display;
        return p && !p->isInactive() && p->callPlatformFunction(xhci ? kUsbLease : kDisplayLease,
            false, &r, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    }
    uint32_t gcc(uint32_t offset) const { return awake() ? supply.rd(offset) : UINT32_MAX; }
    uint32_t dwc(uint32_t offset) const { return awake() ? controller.rd(offset) : UINT32_MAX; }
};

// AOP 的静态资源目录沿用 ADSP 和摄像头已核对的区域。只发布四个资源的元数据。
uint32_t readRailDirectory(const RuntimeBus &bus, port0::Rails &rails, port0::RailTables &tables)
{
    constexpr uint32_t bytes = 0x20000;
    // 与 GPU 调查相同的只读内存映射。不能用外设寄存器映射去解释 AOP 的 RAM。
    auto *md = IOMemoryDescriptor::withPhysicalAddress(x1e_adsp_survey::kCmdDbPhys, bytes, kIODirectionIn);
    if (!md) return 0x80000000;
    auto *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    md->release();
    if (!map || !map->getVirtualAddress() || map->getLength() != bytes) {
        if (map) map->release();
        return 0x80000001;
    }
    auto *base = reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress());
    auto *copy = static_cast<uint32_t *>(IOMalloc(bytes));
    uint32_t diagnostic = copy ? 0 : 0x81000000;
    for (unsigned pass = 0; pass < 2 && !diagnostic; ++pass) {
        for (unsigned i = 0; i < bytes / 4; ++i) {
            if (!bus.awake()) { diagnostic = 0x82000000; break; }
            copy[i] = base[i];
        }
        __asm__ volatile("dsb ld" ::: "memory");
        port0::Rails found{};
        port0::RailTables slots{};
        if (diagnostic || !port0::parseRails(reinterpret_cast<const uint8_t *>(copy), bytes, found, &diagnostic, &slots)) break;
        if (pass && (memcmp(&rails, &found, sizeof(rails)) || memcmp(&tables, &slots, sizeof(tables))))
            diagnostic = 0x83000000;
        rails = found;
        tables = slots;
    }
    map->release();
    if (copy) IOFree(copy,bytes);
    if (!diagnostic && !bus.awake()) diagnostic = 0x82000000;
    if (diagnostic) { rails = {}; tables = {}; }
    return diagnostic;
}

// 即使映射、申请或分配失败，也不让上一轮的成功回执留在本轮属性中。
void clearRuntimeEvidence()
{
    const char *keys[] = {"X1EUsb4RailDirectoryStatus", "X1EUsb4RailDirectoryV1", "X1EUsb4RailTablesV1",
                          "X1EUsb4Port0SupplyV1", "X1EUsb4Port0DwcV1", "X1EUsb4PipeBlockersV1",
                          "X1EUsb4PanGeneration", "X1EUsb4PanSamples", "X1EUsb4Handoff", "X1EUsb4LeaseTicket",
                          "X1EUsb4Preflight", "X1EUsb4LeaseReleased", "X1EUsb4LastResult"};
    for (const auto *key : keys) gService->removeProperty(key);
}

ErrorCode reservedCycle(bool observeOnly)
{
    auto *display = findPeer("AppleParavirtDisplay");
    auto *usb = findPeer("X1EUsbManager");
    auto sample = [display](PanSnapshot &pan) {
        return display && !display->isInactive() && display->callPlatformFunction(
            kPanFunction, false, &pan, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    };
    auto halted = [usb] {
        return usb && !usb->isInactive() && usb->callPlatformFunction(
            kHaltedFunction, false, nullptr, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    };
    RuntimeBus bus{display,usb,x1ePlatformShared()};
    port0::Evidence evidence{};
    ProbeResult result{ErrorCode::WindowUnmapped,"read-only-map-failed",{}};
    if (bus.awake() && bus.supply.open(kGccPhys,kGccSize,true) && bus.controller.open(0x0a600000,0x10000,true))
        result = runReservedProbe(*gCtrl, gPort0, __atomic_load_n(&gIdentityReady, __ATOMIC_ACQUIRE),
                                  sample, halted, bus, evidence, observeOnly);
    if (usb) usb->release();
    if (display) display->release();
    port0::Rails rails{};
    port0::RailTables tables{};
    const uint32_t railStatus = observeOnly && evidence.sampled && evidence.released && bus.awake() ?
        readRailDirectory(bus,rails,tables) : 0x84000000;
    // 状态最后发布。分配失败时丢弃整组，避免成功状态和残缺数据混用。
    if ((!railStatus && (!gService->setProperty("X1EUsb4RailDirectoryV1", &rails, sizeof(rails)) ||
                         !gService->setProperty("X1EUsb4RailTablesV1", &tables, sizeof(tables)))) ||
        !gService->setProperty("X1EUsb4RailDirectoryStatus", (unsigned long long)railStatus, 32)) {
        gService->removeProperty("X1EUsb4RailDirectoryV1");
        gService->removeProperty("X1EUsb4RailTablesV1");
    }
    gService->setProperty("X1EUsb4PanGeneration", (unsigned long long)result.initial.generation, 64);
    gService->setProperty("X1EUsb4PanSamples", (unsigned long long)result.initial.samples, 32);
    gService->setProperty("X1EUsb4Handoff", result.reason);
    gService->setProperty("X1EUsb4LeaseTicket", (unsigned long long)evidence.ticket, 64);
    gService->setProperty("X1EUsb4Preflight", evidence.stage);
    gService->setProperty("X1EUsb4LeaseReleased", evidence.released);
    // 仅复用采集时刻的缓存计算阻塞原因。没有时钟后端，也不申请任何投票。
    if (evidence.sampled && gService->setProperty("X1EUsb4Port0SupplyV1", &evidence.supply, sizeof(evidence.supply))) {
        const auto pipes = inspectPort0Pipes(port0::Result::Stable, evidence.supply);
        gService->setProperty("X1EUsb4PipeBlockersV1", (unsigned long long)pipes.reasons, 32);
    }
    if (evidence.controller)
        gService->setProperty("X1EUsb4Port0DwcV1", &evidence.dwc, sizeof(evidence.dwc));
    const auto a = port0::assess(evidence.supply);
    IOLog("[x1e-usb4] handoff=%s ticket=%llu stage=%s released=%u sample=%u domains=%x branches=%x pipes=%x resets=%x\n",
          result.reason, (unsigned long long)evidence.ticket, evidence.stage, unsigned(evidence.released),
          unsigned(evidence.sampled), a.domains, a.branches, a.pipes, a.resets);
    return result.code;
}
#endif

void logPortSnapshot(uint32_t port)
{
    if (!gCtrl || port >= kPortCount) return;
    const PortSnapshot &st = gCtrl->snapshot(port);
    IOLog("[x1e-usb4] port%u state=%s err=%s on=%u off=%u cyc=%u/%u "
          "gdscr=0x%08x cfg=0x%08x sysmux=0x%x tbcr=0x%x misc=0x%03x "
          "sb1200c=0x%08x mcu_st=0x%08x mcu_ctl=0x%08x caps=0x%08x(paths=%u v=%u.%u valid=%d)\n",
          port, portStateName(st.state), errorCodeName(st.lastErr),
          st.powerOnCount, st.powerOffCount, st.cyclePassCount, st.cycleFailCount,
          st.gdscr, st.cfgGdscr, st.sysMux, st.tunnelBcr, st.miscBcr & kMiscAllMask,
          st.sb1200c, st.mcuStatus, st.mcuCtrl,
          st.hostCaps.raw, st.hostCaps.paths, st.hostCaps.verMajor, st.hostCaps.verMinor,
          st.probeValid ? 1 : 0);
}

void cycleWorker(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "x1e-usb4-u1");
    const uint32_t cycles = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(arg));
#if X1E_USB4_R1
    if (cycles >= 0x100u && gService && gAllowedMask != 0u && (gAllowedMask & ~0x7u) == 0u) {
        const uint32_t portIdx = (cycles >> 16) & 0x3u;
        const uint32_t r1cmd = cycles & 0xFFu;
        if (portIdx < kPortCount && gR1Ports[portIdx] && gPortLocks[portIdx]) {
            auto *ctx = gR1Ports[portIdx];
            IOLockLock(gPortLocks[portIdx]);
            int32_t rc = -1;
            if (r1cmd == 1u) rc = ctx->startAndEnumerate(gService);
            else if (r1cmd == 2u) rc = ctx->stressTest(10000u);
            else if (r1cmd == 3u) rc = ctx->connectLink(gService, false, true);
            else if (r1cmd == 4u) rc = ctx->pollLink();
            else if (r1cmd == 5u) rc = ctx->connectLink(gService, true);
            else if (r1cmd == 6u) rc = ctx->disconnectLink();
            else if (r1cmd == 7u) rc = ctx->runXDomainPump(6000u);
            else if (r1cmd == 8u) rc = ctx->connectProbeMinimal(gService);
            else if (r1cmd == 9u) { ctx->shutdown(); rc = 0; }
            else if (r1cmd == 10u) rc = ctx->connectLink(gService, false, true);
            else if (r1cmd == 11u) rc = ctx->simulateHotplugBounce();
            else if (r1cmd == 12u || r1cmd == 13u || r1cmd == 14u) {
                IOLog("[x1e-usb4] p%u ctrl=%u disabled: use x1e-usb4-rxcr=<1..16> boot-arg (protects peer DART)\n", portIdx, r1cmd);
                rc = -2;
            }
            gR1LastCmd = rc;
            updateStatusCacheFromPort(int(portIdx));
            __atomic_store_n(&gLastCycleCode, rc, __ATOMIC_RELEASE);
            __atomic_store_n(&gPortBusy[portIdx], 0u, __ATOMIC_RELEASE);
            IOLockUnlock(gPortLocks[portIdx]);
        }
        return;
    }
#endif
    IOLockLock(gLock);
    ErrorCode res = ErrorCode::WindowUnmapped;
#if X1E_USB4_HANDOFF
    if (gService) clearRuntimeEvidence();
    if (gService && gAllowedMask == 1u && (cycles == 0 || gOps.mapForMask(gAllowedMask)))
        res = cycles <= 1 ? reservedCycle(cycles == 0) : ErrorCode::InvalidCycleCount;
#else
    if (gService && gOps.mapForMask(gAllowedMask)) res = gCtrl->runCycle(0u, cycles);
#endif
    if (res != ErrorCode::Ok) gCtrl->invalidateProbe(0, res);
    if (gService) {
#if X1E_USB4_COLD_CHECK
        const PortSnapshot &snap = gCtrl->snapshot(0);
        gService->setProperty("X1EUsb4ColdCheck", cycles == 0 ? "not-run" :
                              res == ErrorCode::Ok && snap.probeValid ? "idle" : "failed");
        if (cycles && snap.probeValid && res == ErrorCode::Ok) {
            gService->setProperty("X1EUsb4McuShared", (unsigned long long)snap.mcuShared, 32);
            gService->setProperty("X1EUsb4McuCommand", (unsigned long long)snap.mcuCommand, 32);
        } else {
            gService->removeProperty("X1EUsb4McuShared");
            gService->removeProperty("X1EUsb4McuCommand");
        }
#endif
        logPortSnapshot(0u);
        gService->setProperty("X1EUsb4LastResult", (unsigned long long)(uint32_t)res, 32);
    }
    IOLockLock(gCacheLock);
    gCtrl->formatStatus(gCachedStatus, sizeof(gCachedStatus));
    __atomic_store_n(&gLastCycleCode, static_cast<int32_t>(res), __ATOMIC_RELEASE);
    __atomic_store_n(&gWorkerBusy, 0u, __ATOMIC_RELEASE);
    IOLockUnlock(gCacheLock);
    IOLockUnlock(gLock);
}

int usb4StatusSysctl SYSCTL_HANDLER_ARGS
{
    if (!gCacheLock) return ENXIO;
    static constexpr size_t kOutCap = 4096u;
    char *out = static_cast<char *>(IOMalloc(kOutCap));
    if (!out) return ENOMEM;
    uint32_t busy = __atomic_load_n(&gWorkerBusy, __ATOMIC_ACQUIRE);
#if X1E_USB4_R1
    for (uint32_t p = 0u; p < kPortCount; ++p)
        busy |= __atomic_load_n(&gPortBusy[p], __ATOMIC_ACQUIRE);
    const int pri = primaryR1Port();
    char *detail = (pri >= 0 && gR1Ports[pri]) ? static_cast<char *>(IOMalloc(3072u)) : nullptr;
    if (detail) gR1Ports[pri]->format(detail, 3072u);
#endif
    IOLockLock(gCacheLock);
    int n = snprintf(out, kOutCap, "worker_busy=%u last_cycle_err=%d boot_mask=0x%x\n%s",
                     busy, __atomic_load_n(&gLastCycleCode, __ATOMIC_ACQUIRE), gRawMask,
#if X1E_USB4_R1
                     detail ? detail : gCachedStatus
#else
                     gCachedStatus
#endif
    );
    IOLockUnlock(gCacheLock);
#if X1E_USB4_R1
    if (detail) IOFree(detail, 3072u);
#endif
    if (n < 0 || static_cast<size_t>(n) >= kOutCap) {
        IOFree(out, kOutCap);
        return EOVERFLOW;
    }
#if X1E_USB4_R1
    for (uint32_t p = 0u; p < kPortCount; ++p) {
        if (!gR1Ports[p]) continue;
        const int m = gR1Ports[p]->formatLiveR6(out + n, kOutCap - static_cast<size_t>(n));
        if (m > 0 && static_cast<size_t>(n + m) < kOutCap) n += m;
    }
#endif
    const int err = SYSCTL_OUT(req, out, static_cast<size_t>(n) + 1u);
    IOFree(out, kOutCap);
    return err;
}

int enqueueWorker(int value)
{
    if (!gLock || !gCtrl) return ENXIO;
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gWorkerBusy, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return EBUSY;
    void *ca = reinterpret_cast<void *>(static_cast<uintptr_t>(value));
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(cycleWorker, ca, &th) != KERN_SUCCESS || th == THREAD_NULL) {
        __atomic_store_n(&gWorkerBusy, 0u, __ATOMIC_RELEASE);
        return ENOMEM;
    }
    thread_deallocate(th);
    return 0;
}

int usb4CycleSysctl SYSCTL_HANDLER_ARGS
{
    int value = __atomic_load_n(&gLastCycleCode, __ATOMIC_ACQUIRE);
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value <= 0 || value > 0xffff || (value & 255) == 0 || (value & 255) > 100) return EINVAL;
    if (value > 100 || gAllowedMask != 1u) return EPERM;
#if X1E_USB4_COLD_CHECK
    if (value != 1) return EPERM;
#endif
    return enqueueWorker(value);
}

#if X1E_USB4_HANDOFF
int usb4PreflightSysctl SYSCTL_HANDLER_ARGS
{
    int value = __atomic_load_n(&gLastCycleCode, __ATOMIC_ACQUIRE);
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value != 1 || gAllowedMask != 1u) return EPERM;
    return enqueueWorker(0);
}
#endif
#if X1E_USB4_R1
int enqueueR1Worker(uint32_t portIdx, uint32_t r1cmd)
{
    if (portIdx >= kPortCount || !gR1Ports[portIdx] || !gPortLocks[portIdx]) return ENXIO;
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gPortBusy[portIdx], &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return EBUSY;
    const uintptr_t packed = (uintptr_t(portIdx) << 16) | 0x100u | uintptr_t(r1cmd & 0xFFu);
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(cycleWorker, reinterpret_cast<void *>(packed), &th) != KERN_SUCCESS || th == THREAD_NULL) {
        __atomic_store_n(&gPortBusy[portIdx], 0u, __ATOMIC_RELEASE);
        return ENOMEM;
    }
    thread_deallocate(th);
    return 0;
}

int usb4CtrlSysctl SYSCTL_HANDLER_ARGS
{
    int value = __atomic_load_n(&gR1LastCmd, __ATOMIC_ACQUIRE);
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (gAllowedMask == 0u || (gAllowedMask & ~0x7u) != 0u) return EPERM;
    int portIdx = -1;
    int cmd = value;
    if (value >= 100 && value < 400) {
        portIdx = (value / 100) - 1; // 1xx=Port 0, 2xx=Port 1, 3xx=Port 2
        cmd = value % 100;
    } else {
        portIdx = primaryR1Port();
    }
    if (portIdx < 0 || portIdx >= int(kPortCount)) return ENXIO;
    if (cmd < 1 || cmd > 14) return EINVAL;
    return enqueueR1Worker(uint32_t(portIdx), uint32_t(cmd));
}
#endif

} // namespace

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb4_status,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, usb4StatusSysctl, "A",
                  "X1E USB4 U1 cached controller status (never touches hardware MMIO)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb4_u1_cycle,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, usb4CycleSysctl, "I",
                  "X1E USB4 U1 power/probe/off cycle runner (1..100, Port 0 only)");

#if X1E_USB4_HANDOFF
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb4_preflight,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, usb4PreflightSysctl, "I",
                  "Port 0 exclusive read-only GCC/DWC3 verification (1)");
#endif
#if X1E_USB4_R1
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_flip_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, p0Orientation::readStatus, "A", "P0 automatic dock orientation result");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb4_ctrl,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, usb4CtrlSysctl, "I",
                  "X1E USB4 R1 control (1=cold-start+enum, 2=stress10k, 9=poweroff)");
#endif

class X1EUsb4 : public IOService {
    OSDeclareDefaultStructors(X1EUsb4)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(X1EUsb4, IOService)

bool X1EUsb4::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;

    gRawMask = 0u;
    PE_parse_boot_argn("x1e-usb4", &gRawMask, sizeof(gRawMask));
#if X1E_USB4_R1
    // R1/R2 允许全三口掩码 bits[2:0] (1=Port 0, 2=Port 1, 4=Port 2)，拒绝越界位
    gAllowedMask = ((gRawMask & ~0x7u) == 0u) ? gRawMask : 0u;
#else
    gAllowedMask = experimentMask(gRawMask);
#endif

    if (!gLock) gLock = IOLockAlloc();
    if (!gCacheLock) gCacheLock = IOLockAlloc();
    if (!gCtrl) gCtrl = new Usb4U1Controller<KernelOps>(gOps, gAllowedMask);
#if X1E_USB4_R1
    if (!gHwInitLock) gHwInitLock = IOLockAlloc();
    uint32_t bootRxEq = 0u, bootRxCr = 0u, bootIrq = 1u, bootAuto = 1u;
    PE_parse_boot_argn("x1e-usb4-rxeq", &bootRxEq, sizeof(bootRxEq));
    PE_parse_boot_argn("x1e-usb4-rxcr", &bootRxCr, sizeof(bootRxCr));
    PE_parse_boot_argn("x1e-usb4-irq", &bootIrq, sizeof(bootIrq));
    PE_parse_boot_argn("x1e-usb4-auto", &bootAuto, sizeof(bootAuto));
    gAutoEnable = (bootAuto != 0u);
    for (uint32_t p = 0u; p < kPortCount; ++p) {
        if ((gAllowedMask & (1u << p)) == 0u) continue;
        if (!gPortLocks[p]) gPortLocks[p] = IOLockAlloc();
        if (!gR1Ports[p]) gR1Ports[p] = new x1e_usb4_r1::R1Context;
        if (gR1Ports[p]) {
            gR1Ports[p]->targetPort = p;
            gR1Ports[p]->hwInitLock = gHwInitLock;
            if (bootRxEq >= 1u && bootRxEq <= 0xFFu) gR1Ports[p]->desiredRxEq = uint8_t(bootRxEq);
            if (bootRxCr >= 1u && bootRxCr <= 16u) gR1Ports[p]->desiredRxCredits = uint8_t(bootRxCr);
            gR1Ports[p]->wantIrq = (bootIrq != 0u);
        }
    }
    IOLog("[x1e-usb4] boot cfg allowed=0x%x rxEq=%#x rxCr=%u irq=%d auto=%d\n",
          gAllowedMask, bootRxEq, bootRxCr, bootIrq ? 1 : 0, gAutoEnable ? 1 : 0);
#endif
    if (!gLock || !gCacheLock || !gCtrl) return false;

    IOLockLock(gLock);
    IOLockLock(gCacheLock);
    gCtrl->formatStatus(gCachedStatus, sizeof(gCachedStatus));
    IOLockUnlock(gCacheLock);
    gService = this;
    IOLockUnlock(gLock);

    if (!gSysctlsRegistered) {
        sysctl_register_oid(&sysctl__debug_x1e_usb4_status);
        sysctl_register_oid(&sysctl__debug_x1e_usb4_u1_cycle);
#if X1E_USB4_HANDOFF
        sysctl_register_oid(&sysctl__debug_x1e_usb4_preflight);
#endif
#if X1E_USB4_R1
        sysctl_register_oid(&sysctl__debug_x1e_usb4_ctrl);
        sysctl_register_oid(&sysctl__debug_x1e_flip_status);
#endif
        gSysctlsRegistered = true;
    }

    setName("X1EUsb4");
    setProperty("X1EUsb4RawMask", (unsigned long long)gRawMask, 32);
    setProperty("X1EUsb4AllowedMask", (unsigned long long)gAllowedMask, 32);
#if X1E_USB4_COLD_CHECK
    setProperty("X1EUsb4ColdCheck", "not-run");
#endif
#if X1E_USB4_FW_CHECK
    if (gAllowedMask != 0u && (gAllowedMask & ~0x7u) == 0u) {
        FirmwareStatus fw = inspectFirmware();
        setProperty("X1EUsb4FirmwareCheck", firmwareStatusName(fw));
#if X1E_USB4_ID_CHECK
        if (fw == FirmwareStatus::Verified) {
            const char *identity = inspectLocalDrom();
            setProperty("X1EUsb4IdentityCheck", identity);
#if X1E_USB4_HANDOFF
            __atomic_store_n(&gIdentityReady, !strcmp(identity, "local-roundtrip"), __ATOMIC_RELEASE);
#endif
        }
#endif
    }
#endif
#if X1E_USB4_HANDOFF
    setProperty("X1EUsb4ProbeGuardV1", kOSBooleanTrue);
    setProperty("X1EUsb4Handoff", "not-run");
#endif
#if X1E_USB4_R1
    setProperty("X1EUsb4R1", kOSBooleanTrue);
#endif
    registerService();
#if X1E_USB4_R1
    if (gAllowedMask != 0u && (gAllowedMask & ~0x7u) == 0u && gAutoEnable) {
        __atomic_store_n(&gAutoStop, 0u, __ATOMIC_RELEASE);
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(autoPlugWorker, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL) {
            thread_deallocate(th);
        }
        IOLog("[x1e-usb4] 3-port auto plug-and-play armed (raw=0x%x allowed=0x%x)\n", gRawMask, gAllowedMask);
    } else {
        IOLog("[x1e-usb4] manual probe only (raw=0x%x allowed=0x%x)\n", gRawMask, gAllowedMask);
    }
#else
    IOLog("[x1e-usb4] manual probe only (raw=0x%x allowed=0x%x)\n", gRawMask, gAllowedMask);
#endif
    return true;
}

void X1EUsb4::stop(IOService *provider)
{
#if X1E_USB4_R1
    __atomic_store_n(&gAutoStop, 1u, __ATOMIC_RELEASE);
    for (unsigned i = 0u; i < 40u && __atomic_load_n(&gAutoRunning, __ATOMIC_ACQUIRE); ++i)
        IOSleep(50u);
#endif
    if (gLock) {
        IOLockLock(gLock);
        if (gService == this) gService = nullptr;
        IOLockUnlock(gLock);
    }
    IOService::stop(provider);
}

extern "C" kern_return_t x1e_usb4_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t x1e_usb4_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
