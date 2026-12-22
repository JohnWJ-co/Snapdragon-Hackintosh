/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4.cpp: Lenovo Yoga Slim 7x (X1E80100) USB4 Host Router 驱动。
 *
 * x1e-usb4 默认值为 0。R1 构建按位启用左上、左下、右侧（1、2、4），
 * 自动处理插拔并与 DP 交接端口。早期 U1 探测构建仅接受 Port 0。
 * debug.x1e_usb4_status 只读取缓存。硬件调试入口需单独编译 X1E_USB4_LAB=1。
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
uint32_t gPortDpSamples[kPortCount] = {};
constexpr uint32_t kDpHandbackSamples = 4u;     // 连续 1 s，避开协商过程中的瞬时状态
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
static void returnPendingClaim()
{
    if (!releasePending || !IOLockTryLock(gPortLocks[0]))
        return;
    if (retryRelease(*gR1Ports[0])) {
        IOLog("[x1e-usb4-auto] P0 deferred display handback succeeded\n");
        __atomic_store_n(&gPortBusy[0], 0u, __ATOMIC_RELEASE);
    }
    IOLockUnlock(gPortLocks[0]);
}
static void step()
{
    if (!gR1Ports[0] || !gPortLocks[0] || !gHwInitLock)
        return;
    if (releasePending) {
        returnPendingClaim();
        return;
    }
    if (disabled || !awake())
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
                        const bool hadTree = c->treeValid;
                        s.code = sample(s, disp, *c, usb);
                        IOLockUnlock(gHwInitLock);
                        if (hadTree && !c->treeValid) {
                            gPortAutoAttempts[0] = 0;
                            if (const uint32_t id = c->readSocSerial())
                                c->publishIdlePanel(gService, id);
                            updateStatusCacheFromPort(0);
                        }
                    }
                    IOLockUnlock(gPortLocks[0]);
                }
                if (releasePending)
                    IOLog("[x1e-usb4-auto] P0 display handback deferred, port remains reserved\n");
                else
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
            if (!ctx || !gPortLocks[p]) continue;
            uint32_t panWord = 0u, panExt = 0u;
            const bool panOk = ctx->queryPanPort(p, panWord, panExt);
            const auto info = x1e_typec_dp::unpackPort(panWord);
            // USB4 线拔掉后控制器保持待命。若同一个口改插了显示器，就关掉它并把口交还给 DP。
            const bool wantsDp = panOk && ctx->portClaimed && info.mux == 2u && info.svid == 0xff01u;
            gPortDpSamples[p] = wantsDp ? gPortDpSamples[p] + 1u : 0u;
            if (gPortDpSamples[p] >= kDpHandbackSamples) {
                uint32_t idle = 0u;
                if (!__atomic_compare_exchange_n(&gPortBusy[p], &idle, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    continue;
                // A link retry can outlast this PAN sample. Poll the cable again instead of queuing a stale handback.
                if (!IOLockTryLock(gPortLocks[p])) {
                    __atomic_store_n(&gPortBusy[p], 0u, __ATOMIC_RELEASE);
                    continue;
                }
                gPortDpSamples[p] = 0u;
                IOLog("[x1e-usb4-auto] p%u now carries DP Alt Mode (pan=%#x), releasing the port\n", p, panWord);
                ctx->shutdown();
                if (const uint32_t serial = ctx->readSocSerial()) ctx->publishIdlePanel(gService, serial);
                updateStatusCacheFromPort(int(p));
                __atomic_store_n(&gPortBusy[p], 0u, __ATOMIC_RELEASE);
                IOLockUnlock(gPortLocks[p]);
                continue;
            }
            if (ctx->treeValid) {
                if (ctx->linkActive) gPortAutoAttempts[p] = 0u; // Also covers later hotplug recovery.
                continue;
            }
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
            const bool dpBusy = rc == x1e_usb4_r1::R1Context::kPortBusyError;
            if (dpBusy) gPortAutoAttempts[p]--;   // 等 DP 放开，不算失败次数
            const bool connected = rc == 0 && ctx->linkActive;
            if (connected) gPortAutoAttempts[p] = 0u;
            gR1LastCmd = rc;
            updateStatusCacheFromPort(int(p));
            __atomic_store_n(&gLastCycleCode, rc, __ATOMIC_RELEASE);
            __atomic_store_n(&gPortBusy[p], 0u, __ATOMIC_RELEASE);
            IOLockUnlock(gPortLocks[p]);
            if (connected) {
                IOLog("[x1e-usb4-auto] p%u auto bring-up succeeded (hotplug monitor active)\n", p);
            } else {
                IOLog("[x1e-usb4-auto] p%u auto bring-up attempt %u rc=%d\n", p, gPortAutoAttempts[p], rc);
                if (dpBusy) IOSleep(1000u);
            }
        }
        IOSleep(250u);
    }
    p0Orientation::returnPendingClaim();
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
#if X1E_USB4_LAB
            else if (r1cmd == 15u) rc = ctx->setTbIpE2e(false);
            else if (r1cmd == 16u) rc = ctx->setTbIpE2e(true);
            else if (r1cmd == 17u) rc = ctx->setHotplugPreferGen3(false);
            else if (r1cmd == 18u) rc = ctx->setHotplugPreferGen3(true);
            else if (r1cmd == 19u) rc = ctx->setTxFragPayload(x1e_usb4::kTbIpTxFragPayloadLarge);
            else if (r1cmd == 20u) rc = ctx->setTxFragPayload(x1e_usb4::kTbIpTxFragPayload);
            else if (r1cmd == 21u) rc = ctx->probePcieClocks();
            else if (r1cmd == 22u) rc = ctx->attachPcieAndNvme();
            else if (r1cmd >= 31u && r1cmd <= 37u) rc = ctx->runPcieStep(r1cmd - 30u);
            else if (r1cmd >= 40u && r1cmd <= 45u) rc = ctx->setNvmeMrrs(uint8_t(r1cmd - 40u));
            else if (r1cmd == 46u) rc = ctx->setNvmeHmb(true, 128u);
            else if (r1cmd == 47u) rc = ctx->setNvmeHmb(false);
            else if (r1cmd == 48u) rc = ctx->setNvmeHmb(true, 16u);
            else if (r1cmd == 49u) rc = ctx->setNvmeHmb(true, 1024u); // = HMPRE 全量
            else if (r1cmd == 50u) rc = ctx->nvmeFeatureCmd(0u); // 只读查询 Get Features
            else if (r1cmd == 51u) rc = ctx->nvmeFeatureCmd(1u); // 打开易失写缓存
            else if (r1cmd == 52u) rc = ctx->nvmeFeatureCmd(100u + 128u); // 每条命令 128 KiB
            else if (r1cmd == 53u) rc = ctx->nvmeFeatureCmd(100u + 256u); // 256 KiB
            else if (r1cmd == 54u) rc = ctx->nvmeFeatureCmd(100u + 512u); // 512 KiB（MDTS 上限，默认）
            else if (r1cmd == 63u || r1cmd == 64u) rc = ctx->abruptDrop(r1cmd == 64u); // 仅调试：突然断链
            else if (r1cmd >= 55u && r1cmd <= 62u) rc = ctx->nvmeFeatureCmd(r1cmd - 45u); // 上报的写 / 读单请求上限
#endif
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

#if X1E_USB4_LAB
char gBcmLastResult[512] = "unset";

// 读：上次 BCM 投票结果；写："SH0=0x6fffffff,MC0=..." 或 "ALL=0x..."（只投 RPMh，不碰 USB4 硬件）
int usb4BcmSysctl SYSCTL_HANDLER_ARGS
{
    char spec[256] = {};
    if (!req->newptr) return SYSCTL_OUT(req, gBcmLastResult, strlen(gBcmLastResult) + 1u);
    const size_t len = req->newlen;
    if (len == 0u || len >= sizeof(spec)) return EINVAL;
    const int err = SYSCTL_IN(req, spec, len);
    if (err) return err;
    spec[len] = '\0';
    const int pri = primaryR1Port();
    if (pri < 0 || !gR1Ports[pri]) return ENXIO;
    char res[512] = {};
    const int rc = gR1Ports[pri]->bus.voteBcmSpec(spec, res, sizeof(res));
    snprintf(gBcmLastResult, sizeof(gBcmLastResult), "rc=%d boot=%#x %s", rc,
             __atomic_load_n(&x1e_usb4_r1::gUsb4BcmBootVote, __ATOMIC_ACQUIRE), res);
    return rc == 0 ? 0 : EIO;
}

// 读：单流计时环（每行 entry_ns 及相对 entry 的 prep/db/done/cb0/cb1/end ns、字节数、命令数）
// 写："early=0" / "early=1" 切换首条命令先发；"reset" 清空计时环。只碰内存变量，不碰硬件。
int usb4NvmeTmSysctl SYSCTL_HANDLER_ARGS
{
    using namespace x1e_usb4_r1;
    if (req->newptr) {
        char cmd[32] = {};
        const size_t len = req->newlen;
        if (len == 0u || len >= sizeof(cmd)) return EINVAL;
        const int err = SYSCTL_IN(req, cmd, len);
        if (err) return err;
        cmd[len] = '\0';
        if (strncmp(cmd, "early=0", 7) == 0) __atomic_store_n(&gTbNvmeEarlySubmit, 0u, __ATOMIC_RELEASE);
        else if (strncmp(cmd, "early=1", 7) == 0) __atomic_store_n(&gTbNvmeEarlySubmit, 1u, __ATOMIC_RELEASE);
        else if (strncmp(cmd, "reset", 5) == 0) {
            TbNvmeTmRec *ring = __atomic_load_n(&gTbNvmeTmRing, __ATOMIC_ACQUIRE);
            if (!ring) {
                ring = static_cast<TbNvmeTmRec *>(IOMallocZero(kTbNvmeTmRing * sizeof(TbNvmeTmRec)));
                if (!ring) return ENOMEM;
                TbNvmeTmRec *expected = nullptr;
                if (!__atomic_compare_exchange_n(&gTbNvmeTmRing, &expected, ring, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    IOFree(ring, kTbNvmeTmRing * sizeof(TbNvmeTmRec));
                    ring = expected;
                }
            } else {
                bzero(ring, kTbNvmeTmRing * sizeof(TbNvmeTmRec));
            }
            __atomic_store_n(&gTbNvmeTmIdx, 0u, __ATOMIC_RELEASE);
        } else return EINVAL;
        return 0;
    }
    const uint32_t idx = __atomic_load_n(&gTbNvmeTmIdx, __ATOMIC_ACQUIRE);
    TbNvmeTmRec *ring = __atomic_load_n(&gTbNvmeTmRing, __ATOMIC_ACQUIRE);
    constexpr size_t kBufLen = 8192u;
    char *gNvmeTmBuf = static_cast<char *>(IOMalloc(kBufLen));
    if (!gNvmeTmBuf) return ENOMEM;
    size_t off = 0u;
    off += size_t(snprintf(gNvmeTmBuf + off, kBufLen - off, "early=%u n=%u\n",
                           __atomic_load_n(&gTbNvmeEarlySubmit, __ATOMIC_RELAXED), idx));
    const uint32_t cnt = !ring ? 0u : ((idx < kTbNvmeTmRing) ? idx : kTbNvmeTmRing);
    for (uint32_t i = 0u; i < cnt && off + 256u < kBufLen; ++i) {
        const TbNvmeTmRec r = ring[(idx - cnt + i) % kTbNvmeTmRing];
        if (r.entry == 0ULL) continue;
        auto d = [&](uint64_t t) -> long long { return (t == 0ULL) ? -1LL : (long long)(t - r.entry); };
        off += size_t(snprintf(gNvmeTmBuf + off, kBufLen - off, "%llu %lld %lld %lld %lld %lld %lld %u %u\n",
                               (unsigned long long)r.entry, d(r.prep), d(r.db), d(r.done), d(r.cb0), d(r.cb1), d(r.end),
                               r.bytes, r.cmds));
    }
    const int rc = SYSCTL_OUT(req, gNvmeTmBuf, off + 1u);
    IOFree(gNvmeTmBuf, kBufLen);
    return rc;
}

// Register pictures as text, one block per line, for diffing on the host. Reads memory only.
int usb4RegLogSysctl SYSCTL_HANDLER_ARGS
{
    using namespace x1e_usb4_r1;
    if (req->newptr) return EPERM;
    RegPicture *ring = __atomic_load_n(&gRegPictures, __ATOMIC_ACQUIRE);
    if (!ring) return ENXIO;
    constexpr size_t kCap = 192u * 1024u;
    char *text = static_cast<char *>(IOMalloc(kCap));
    if (!text) return ENOMEM;
    size_t n = 0;
    text[0] = 0;
    for (uint32_t r = 0; r < kRegPictures; ++r) {
        const RegPicture &pic = ring[r];
        if (!pic.seq) continue;
        uint32_t w = 0;
        for (const RegSpan &s : kRegSpans) {
            if (n + 64u + s.words * 9u > kCap) break;
            n += size_t(snprintf(text + n, kCap - n, "%u p%u %s %s", pic.seq, pic.port, pic.point, s.name));
            for (uint32_t i = 0; i < s.words; ++i) n += size_t(snprintf(text + n, kCap - n, " %x", pic.words[w++]));
            text[n++] = '\n';
            text[n] = 0;
        }
        if (n + 256u > kCap) break;
        n += size_t(snprintf(text + n, kCap - n, "%u p%u %s retimer(%d)", pic.seq, pic.port, pic.point, pic.retimerRc));
        for (uint8_t b : pic.retimer) n += size_t(snprintf(text + n, kCap - n, " %x", b));
        text[n++] = '\n';
        text[n] = 0;
    }
    const int rc = SYSCTL_OUT(req, text, n + 1u);
    IOFree(text, kCap);
    return rc;
}

// "r <port> <win> <off>", "w <port> <win> <off> <mask> <val>", "s <port>" (register picture), "m <bits>" (stop variation)
// "p <port>" reads the PS8830 reset pin. "h <port>" pulses it once, only between failed connection attempts.
char gLabReply[160] = "-";

int usb4LabSysctl SYSCTL_HANDLER_ARGS
{
    using namespace x1e_usb4_r1;
    if (!req->newptr) return SYSCTL_OUT(req, gLabReply, strlen(gLabReply) + 1u);
    char in[80] = {};
    if (req->newlen == 0u || req->newlen >= sizeof(in)) return EINVAL;
    const int err = SYSCTL_IN(req, in, req->newlen);
    if (err) return err;
    char op = 0, win = 0;
    unsigned port = 0, off = 0, mask = 0, val = 0;
    if (in[0] == 'm') {
        if (sscanf(in, "m %x", &val) != 1 || val > 0xFu) return EINVAL;
        __atomic_store_n(&gUsb4OffMode, val, __ATOMIC_RELEASE);
        snprintf(gLabReply, sizeof(gLabReply), "off mode %#x", val);
        return 0;
    }
    const int n = sscanf(in, "%c %u %c %x %x %x", &op, &port, &win, &off, &mask, &val);
    const bool write = op == 'w' && n == 6;
    const bool pinOp = (op == 'p' || op == 'h') && n == 2 && (port == 1u || port == 2u) &&
                       in[1] == ' ' && in[3] == 0 && (req->newlen == 3u || req->newlen == 4u);
    if (!(pinOp || write || (op == 'r' && n == 4) || (op == 's' && n == 2))) return EINVAL;
    if (port >= kPortCount || !gR1Ports[port] || !gPortLocks[port]) return ENXIO;
    auto *ctx = gR1Ports[port];
    if (!IOLockTryLock(gPortLocks[port])) return EBUSY;
    if (write && __atomic_load_n(&gPortBusy[port], __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gPortLocks[port]);
        return EBUSY;
    }
    if (pinOp) {
        const bool pulse = op == 'h';
        if (pulse && (ctx->retimerRetry || __atomic_load_n(&gPortBusy[port], __ATOMIC_ACQUIRE) ||
                      !ctx->canResetStalledRetimer())) {
            IOLockUnlock(gPortLocks[port]);
            return EBUSY;
        }
        RetimerPinSample pin{};
        const auto action = pulse ? RetimerPinOp::DisconnectAndReset : RetimerPinOp::Read;
        const int result = ctx->bus.tlmm.open(kTlmmPhys, kTlmmSize)
            ? retimerPin(ctx->bus, port, ctx->boot, action, pin, [ctx] { return ctx->canResetStalledRetimer(); })
            : kLabBus;
        if (pulse && result == kLabOk) {
            ctx->dpRetimerPending = false;
            ctx->retimerRetry = true;
        }
        snprintf(gLabReply, sizeof(gLabReply), "p%u %c rc=%d cfg=%#x before=%#x low=%#x released=%#x",
                 port, op, result, pin.cfg, pin.before, pin.low, pin.released);
        if (pulse) IOLog("[x1e-usb4-lab] %s\n", gLabReply);
        IOLockUnlock(gPortLocks[port]);
        return result == kLabOk ? 0 : EIO;
    }
    int rc = 0;
    ctx->bus.targetPort = port;
    if (!ctx->bus.mapAll()) rc = ENXIO;
    const bool held = ctx->portClaimed;
    if (!rc && write && !ctx->claimPort(true)) rc = EBUSY; // a display uses the port
    if (!rc && op == 's') {
        ctx->bus.regPicture(port, "asked", ctx->boot.phyOn);
        snprintf(gLabReply, sizeof(gLabReply), "picture p%u", port);
    } else if (!rc) {
        uint32_t before = 0u, after = 0u;
        const int lab = labAccess(ctx->bus, port, win, off, write, mask, val, ctx->boot.phyOn, before, after);
        snprintf(gLabReply, sizeof(gLabReply), "p%u %c+%#x rc=%d %#x -> %#x", port, win, off, lab, before, after);
        if (write) IOLog("[x1e-usb4-lab] %s\n", gLabReply);
    }
    if (!rc && write && !held) (void)ctx->claimPort(false);
    IOLockUnlock(gPortLocks[port]);
    return rc;
}
#endif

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
#if X1E_USB4_LAB
    if (value >= 401 && value <= 427) {
        const int p = (value - 400) / 10;
        const int sub = (value - 400) % 10;
        if (p < 0 || p >= int(kPortCount) || sub < 1 || sub > 7) return EINVAL;
        portIdx = p;
        cmd = 30 + sub; // runPcieStep(1..7)
    } else if (value >= 450 && value <= 455) {
        cmd = 40 + (value - 450); // setNvmeMrrs(0..5)
    } else if (value >= 466 && value <= 468) {
        cmd = 52 + (value - 466); // NVMe 每条命令大小：466=128K 467=256K 468=512K
    } else if (value >= 470 && value <= 479) {
        cmd = 55 + (value - 470); // 470..473=写上限 1/2/4/16 MiB，474..477=读上限 1/2/4/16 MiB，478/479=调试断链 / 断隧道
    } else if (value == 464 || value == 465) {
        cmd = (value == 464) ? 50 : 51; // 464=查询 NVMe 特性 465=开 VWC
    } else if (value >= 460 && value <= 463) {
        cmd = 46 + (value - 460); // NVMe HMB：460=128 MiB 461=关 462=16 MiB 463=HMPRE 全量
    } else if (value >= 310 && value <= 312) {
        portIdx = value - 310;
        cmd = 21; // probePcieClocks()
    } else if (value >= 320 && value <= 322) {
        portIdx = value - 320;
        cmd = 22; // attachPcieAndNvme()
    }
#endif
    if (portIdx < 0 || portIdx >= int(kPortCount)) return ENXIO;
#if X1E_USB4_LAB
    if (!((cmd >= 1 && cmd <= 22) || (cmd >= 31 && cmd <= 37) || (cmd >= 40 && cmd <= 64))) return EINVAL;
#else
    if (cmd < 1 || cmd > 14) return EINVAL;
#endif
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
#if X1E_USB4_LAB
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb4_reglog,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, usb4RegLogSysctl, "A",
                  "PHY, clock, pin and retimer registers at the last USB4 starts");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb4_lab,
                  CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, usb4LabSysctl, "A",
                  "One register of a port's USB4 clocks, resets, PHY or retimer (root)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb4_nvme_tm,
                  CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, usb4NvmeTmSysctl, "A",
                  "X1E USB4 NVMe per-request timing ring (write early=0|1 or reset)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb4_bcm,
                  CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, usb4BcmSysctl, "A",
                  "X1E USB4 runtime NoC BCM vote (NAME=0xVAL[,..] or ALL=0xVAL)");
#endif
#endif

class X1EUsb4 : public IOService {
    OSDeclareDefaultStructors(X1EUsb4)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(X1EUsb4, IOService)
#if X1E_USB4_R1
#include "X1EUsb4UsbHold.h"
#endif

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
            gR1Ports[p]->portLock = gPortLocks[p];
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
#if X1E_USB4_LAB
        sysctl_register_oid(&sysctl__debug_x1e_usb4_bcm);
        sysctl_register_oid(&sysctl__debug_x1e_usb4_nvme_tm);
        __atomic_store_n(&x1e_usb4_r1::gRegPictures,
                         static_cast<x1e_usb4_r1::RegPicture *>(IOMallocZero(x1e_usb4_r1::kRegPictures * sizeof(x1e_usb4_r1::RegPicture))),
                         __ATOMIC_RELEASE);
        sysctl_register_oid(&sysctl__debug_x1e_usb4_reglog);
        sysctl_register_oid(&sysctl__debug_x1e_usb4_lab);
#endif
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
