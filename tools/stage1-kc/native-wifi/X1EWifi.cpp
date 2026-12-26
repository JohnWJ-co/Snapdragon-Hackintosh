// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EWifi: Stage 5 W4 — board side for the WCN7850 Wi-Fi on the Yoga Slim 7x (X1E80100, PCIe4).
//
// This file is ours (BSD). It drives the independent component UniXNU Ath12kWifi (Linux ath12k +
// mac80211 + cfg80211 + MHI + QRTR, GPL-2.0, built separately by tools/stage5-wifi/build-ath12k-objs.py)
// only through its plain-C board boundary `include/nw_abi.h` (struct lx_platform / struct nw_board).
//
// Facts used (see research/2026-12-04-wifi-bt-w0/README.md, all measured on the target with W0/W3):
//   UEFI leaves PCIe4 in L0 (Gen3 x2) with WCN7850 17cb:1107 in D0/PBL; iATU ob2 = CFG0 window
//   0x7c100000 -> bus 1; we add ob0 = MEM identity 0x7c300000-0x7dffffff (DT `ranges`); BAR0 =
//   0x7c400000 (2 MiB); MSI cap @0x50 (32 vectors, 32-bit address only), PCIe cap @0x70.
//   PCIe4 has no iommu-map in the Linux DT and is dma-coherent -> bus address = physical address.
//
// W4 scope: firmware download over MHI (BHI/BHIe), QMI, WMI, then a scan whose results are logged.
// No network interface yet (W5). Interrupts: the runtime polls every handler each millisecond
// (its default polling mode); the endpoint's MSI writes land in the DWC internal-MSI address
// (an otherwise unused page below 4 GiB) so they never hit RAM, and its status is cleared in poll.
//
// Boot-args: x1e-wifi=0 disables; x1e-wifi-dma-mib=<n> (default 128); x1e-wifi-dma-flush=1 makes
// dma_sync clean+invalidate by VA (if the window ever turns out not to be coherent);
// x1e-wifi-debug (default 1 during W4) prints level-7 lines and enables ath12k BOOT/QMI/PCI/HTC/MAC debug;
// x1e-wifi-trace (default 1 during W4) writes + flushes every line synchronously (see xlog).

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/debug.h>
#include <machine/machine_routines.h>
#include <stdarg.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
#include "nw_abi.h"
#include "nw_control_endpoint.h"
}
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/sysctl.h>
#include <libkern/c++/OSString.h>
#include "X1EWifiEthernet.h"
#include "X1EWifiAwdl.h"
#include "X1EWifiSleepMask.h"
#include "../native-display/X1EPlatformShared.h"
#include "../native-display/X1EPowerContract.h"
#include "../native-display/X1EBoardPower.h"

// W6: the Apple80211 side (X1EApple80211.cpp, same kext).
extern "C" {
void x1e_a80211_init(void);
int x1e_a80211_ioctl(unsigned long cmd, void *req);
int x1e_a80211_kernel(unsigned long cmd, void *req, void *buffer, uint32_t capacity);
bool x1e_a80211_board_join_allowed(void);
void x1e_a80211_board_join_started(bool keyed);
void x1e_a80211_scan_done(void);
void x1e_a80211_connect_done(int result);
void x1e_a80211_link_lost(int reason);
void x1e_a80211_link_update(const struct nw_wifi_status *status);
void x1e_a80211_driver_available(void);

// W9: GICv3 SPI attach (ArmCpu kext) + thread scheduling & preemption hooks for real-IRQ worker loop.
extern IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                                  uint32_t *readback, uint64_t *router);
extern IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
extern void thread_yield_to_preemption(void);
extern uint64_t thread_get_runtime_self(void);
extern void thread_set_thread_name(thread_t th, const char *name);
extern void _disable_preemption(void);
extern void _enable_preemption(void);
void nw_wifi_rx_state(char *text, int size);
void nw_wifi_ring_state(char *text, int size);
}

#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSData.h>

// Firmware: the KC has no room for 8.6 MiB of blobs, so DarwinBoot hands them over as the addon payload
// (<kernel>.gpuaddon -> /chosen/memory-map/GpuAddon = {pa, len}); format written by
// tools/stage5-wifi/make-wifi-addon.py: "NGPUADD2" | "X1EW" | u32 count | u64 total | count x {char name[48]; u64 off; u64 size}.
// The blobs come from the build host's linux-firmware and are never committed or distributed.

namespace {

static constexpr uint64_t kCfgPhys     = 0x7C100000ULL;
static constexpr uint64_t kDbiPhys     = 0x7C000000ULL;
static constexpr uint64_t kAtuPhys     = 0x7C001000ULL;
static constexpr uint64_t kMemWinBase  = 0x7C300000ULL;
static constexpr uint64_t kMemWinLimit = 0x7DFFFFFFULL;
static constexpr uint32_t kBarLen      = 0x200000u;
static constexpr uint32_t kMsiCap      = 0x50u;
static constexpr uint32_t kPcieCap     = 0x70u;
static constexpr int      kIrqBase     = 32;
static constexpr uint32_t kWifiMsiSpi  = 141u;   // PCIe4 DWC iMSI msi0: SPI 141 -> GIC INTID 173, level-triggered

struct Map {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    bool open(uint64_t pa, uint32_t len)
    {
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(pa, len, kIODirectionInOut);
        if (!md)
            return false;
        map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        md->release();
        if (!map)
            return false;
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        return va != nullptr;
    }
    uint32_t r32(uint32_t o) const { uint32_t v = *reinterpret_cast<volatile uint32_t *>(va + o); __builtin_arm_dsb(0xf); return v; }
    void w32(uint32_t o, uint32_t v) const { *reinterpret_cast<volatile uint32_t *>(va + o) = v; __builtin_arm_dsb(0xf); }
};

Map gCfg, gDbi, gAtu, gBar;
// W7: quiet defaults (x1e-wifi-debug=1 / x1e-wifi-trace=1 / x1e-wifi-linkwatch=1 re-enable W4 diagnostics).
// W9: x1e-wifi-irq=1 (default) enables real GIC SPI 141 interrupt delivery after nw_wifi_start(); 0 forces 1 ms polling.
uint32_t gDebug = 0, gDmaFlush = 0, gTrace = 0, gLinkWatch = 0, gWantIrq = 1, gBufPoolMib = 16;
// M1: Wi-Fi 睡眠分级开关：0=只屏蔽 MSI（X1EWifiSleepMask.h），1=同步关AWDL+关射频+屏SPI141+停放，2=完整排队式 MHI M3（免重载固件）
volatile uint32_t gWifiSleepMode = 0u;
volatile uint32_t gWifiDriverReady = 0u;
volatile uint32_t gWifiParkRequested = 0u;
volatile uint32_t gWifiWorkerParked = 0u;
volatile uint32_t gWifiSuspended = 0u;
volatile uint32_t gWifiEnteredM3 = 0u;
volatile uint32_t gWifiSleepOk = 0u;
volatile uint32_t gWifiWakeOk = 0u;
volatile uint32_t gWifiSleepCancelCount = 0u;
volatile uint64_t gWifiLastSleepMs = 0ULL;
volatile uint64_t gWifiLastWakeMs = 0ULL;
// Campaign B2: Wi-Fi PCIe4 ASPM L1/L1SS 睡眠节能（默认 0 仅只读探测，可热切 1=L1, 2=L1+L1SS）
void xlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
volatile uint32_t gWifiAspmSleep = 0u;
volatile uint64_t gWifiAspmOk = 0ULL;
x1e_board_pwr::PcieAspmState gWifiAspmState = {};

static uint32_t wifiMapRd32(void *ctx, uint32_t off)
{
    return static_cast<Map *>(ctx)->r32(off);
}
static void wifiMapWr32(void *ctx, uint32_t off, uint32_t val)
{
    static_cast<Map *>(ctx)->w32(off, val);
}
static void wifiDelayUs(void *, uint32_t us) { IODelay(us); }

static void wifiAspmEnterSleep()
{
    const uint32_t mode = __atomic_load_n(&gWifiAspmSleep, __ATOMIC_ACQUIRE);
    if (!gDbi.va || !gCfg.va)
        return;
    x1e_board_pwr::MmioBus rpBus = { &gDbi, wifiMapRd32, wifiMapWr32, wifiDelayUs };
    x1e_board_pwr::MmioBus epBus = { &gCfg, wifiMapRd32, wifiMapWr32, wifiDelayUs };
    const uint32_t applied = x1e_board_pwr::pcieAspmEnterSleep(rpBus, epBus, mode, gWifiAspmState);
    if (applied > 0u) {
        __atomic_add_fetch(&gWifiAspmOk, 1ULL, __ATOMIC_RELAXED);
        xlog("ASPM enter (mode=%u applied=%u rp_cap=%#x ep_cap=%#x rp_l1ss=%#x ep_l1ss=%#x)\n",
             mode, applied, gWifiAspmState.rp.lnkCap, gWifiAspmState.ep.lnkCap,
             gWifiAspmState.rp.l1ssCap, gWifiAspmState.ep.l1ssCap);
    }
}

static void wifiAspmExitSleep()
{
    if (!gWifiAspmState.active || !gDbi.va || !gCfg.va)
        return;
    x1e_board_pwr::MmioBus rpBus = { &gDbi, wifiMapRd32, wifiMapWr32, wifiDelayUs };
    x1e_board_pwr::MmioBus epBus = { &gCfg, wifiMapRd32, wifiMapWr32, wifiDelayUs };
    x1e_board_pwr::pcieAspmExitSleep(rpBus, epBus, gWifiAspmState);
    xlog("ASPM exit restored (rp_ctl=%#x ep_ctl=%#x)\n",
         gWifiAspmState.rpSavedLnkCtl, gWifiAspmState.epSavedLnkCtl);
}
uint32_t gTxQueueMax = 1024, gTxQueueKb = 2048;
IOSimpleLock *gCfgLock = nullptr;

// ---------------------------------------------------------------- clocks / log
// Trace mode (x1e-wifi-trace, default 0 since W7): when enabled, every line goes straight into the kernel log ring
// (x1e_klog_putc) and the ring is flushed to NVMe synchronously, so a hard reset (no XNU panic, no
// periodic flush) still leaves the last step on disk. Lines are tagged "[x1e-wifi!]".
extern "C" void x1e_klog_putc(char c);
extern "C" void x1e_klog_flush_now(void);
IOLock *gTraceLock = nullptr;
void xlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void xlog(const char *fmt, ...)
{
    char b[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (!gTrace || !gTraceLock || ml_at_interrupt_context() || !preemption_enabled()) {
        IOLog("[x1e-wifi] %s", b);
        return;
    }
    char ts[32];
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    snprintf(ts, sizeof(ts), "[x1e-wifi!] %llu.%03llu ", ns / 1000000000ULL, (ns / 1000000ULL) % 1000ULL);
    IOLockLock(gTraceLock);
    for (const char *p = ts; *p; p++)
        x1e_klog_putc(*p);
    for (const char *p = b; *p; p++)
        x1e_klog_putc(*p);
    x1e_klog_flush_now();
    IOLockUnlock(gTraceLock);
}
uint64_t nowNs()
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
uint64_t pNowMs() { return nowNs() / 1000000ULL; }
uint64_t pNowNs() { return nowNs(); }
// Link watch: every poll / sleep / delay reads the root port's LNKSTA (DBI) and PARF LTSSM, which are always
// safe to read. A change is logged; a link that is no longer DL_Active parks the worker before the module can
// touch BAR0 again (an access across a dead link is what we suspect resets the machine, W4c).
void linkWatch(const char *where);
void pSleepMs(unsigned ms) { linkWatch("sleep"); IOSleep(ms ? ms : 1); }
void pBusyUs(unsigned us) { linkWatch("delay"); IODelay(us); }
uint64_t gLogDropped = 0;
void pLog(int level, const char *line)
{
    // W4h: per-millisecond polling lines (7 a tick, each flushed synchronously) wrapped the 512 KiB ring in 4.31g
    if (level >= 7 && (!strncmp(line, "ext irq:", 8) || !strncmp(line, "htc rx completion", 17) ||
                       !strncmp(line, "htc tx completion", 17) || !strncmp(line, "ce ", 3))) {
        gLogDropped++;
        return;
    }
    if (level <= 6 || gDebug)
        xlog("L%d %s\n", level, line);
}
void pHalt()
{
    xlog("module halted (lx_bug); worker parked\n");
    for (;;)
        IOSleep(3600 * 1000);
}

// ---------------------------------------------------------------- heap
struct HeapHdr { size_t size; size_t pad; };
void *pAlloc(size_t n)
{
    size_t total = n + sizeof(HeapHdr);
    auto *h = static_cast<HeapHdr *>(IOMallocZero(total));
    if (!h)
        return nullptr;
    h->size = total;
    return h + 1;
}
void pFree(void *p)
{
    if (!p)
        return;
    HeapHdr *h = static_cast<HeapHdr *>(p) - 1;
    IOFree(h, h->size);
}

// ---------------------------------------------------------------- DMA pool (buddy, naturally aligned blocks)
static constexpr unsigned kMinOrder = 6; // 64 B
static constexpr unsigned kMaxOrders = 32;
// 空闲链表放在普通内存里（按 64 B 单元编号 + 1，0 = 空），绝不写进 DMA 块：Wi-Fi 固件崩溃后可能还在往刚释放的
// RDDM 段（512 KiB）写转储，块内指针会被冲掉，下次分配即内核 panic（2026-12-21 实测 far=0x20800000001）
uint32_t *gNextOf = nullptr;
IOBufferMemoryDescriptor *gPoolMd = nullptr;
uint8_t *gPoolVa = nullptr;
uint64_t gPoolPa = 0, gPoolLen = 0;
unsigned gPoolOrder = 0;
uint32_t gFree[kMaxOrders];
uint8_t *gOrderOf = nullptr; // per 64 B unit: order+1 of an allocated block starting there, 0 otherwise
size_t gOrderOfLen = 0;
IOSimpleLock *gPoolLock = nullptr;
uint64_t gPoolUsed = 0, gPoolPeak = 0, gPoolFails = 0;

// W4g: the pool must lie below 4 GiB. Linux ath12k sets a 36-bit streaming mask but a 32-bit *coherent* mask
// (pci.c dma_set_coherent_mask(DMA_BIT_MASK(32))), so on Linux every MHI context / ring / BHIe image the firmware
// sees is below 4 GiB; the WCN7860 reference port keeps all of them below 4 GiB too. With a pool at 0xe28000000 the
// mission-mode firmware reset the whole machine ~80 ms after it started (4.31e).
// XNU owns no RAM below 4 GiB (window 0xe00000000+, adoption only above dram-base 0x880000000), but DarwinBoot lists
// the UEFI map's free runs outside the window in /chosen/darwinboot-memory-outside; the low-DDR runs there are free
// after ExitBootServices and nobody else uses them. x1e-wifi-dma32: 1 (default) = pool from those runs, refuse to
// start if none fits; 0 = XNU allocation with a 36-bit mask (what reset the machine in 4.31b-e).
uint32_t gPool32 = 1;
IOMemoryMap *gPoolMap = nullptr;
bool poolTail(const char *what)
{
    gPoolOrder = 63u - static_cast<unsigned>(__builtin_clzll(gPoolLen));
    bzero(gPoolVa, gPoolLen);
    IOFlushProcessorCache(kernel_task, reinterpret_cast<IOVirtualAddress>(gPoolVa), gPoolLen);
    gOrderOfLen = gPoolLen >> kMinOrder;
    gOrderOf = static_cast<uint8_t *>(IOMallocZero(gOrderOfLen));
    gPoolLock = IOSimpleLockAlloc();
    gNextOf = static_cast<uint32_t *>(IOMallocZero(gOrderOfLen * sizeof(uint32_t)));
    if (!gNextOf)
        return false;
    gFree[gPoolOrder] = 1u; // 单元 0
    xlog("DMA pool %llu MiB @ pa %#llx (coherent, cacheable, %s)\n", gPoolLen >> 20, gPoolPa, what);
    return gOrderOf != nullptr && gPoolLock != nullptr;
}
bool poolInitLow(uint32_t mib)
{
    IORegistryEntry *ch = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *d = ch ? OSDynamicCast(OSData, ch->getProperty("darwinboot-memory-outside")) : nullptr;
    unsigned n = d ? unsigned(d->getLength() / 16) : 0;
    uint64_t bestBase = 0, bestLen = 0;
    for (unsigned i = 0; i < n; i++) {
        uint64_t r[2];
        memcpy(r, static_cast<const uint8_t *>(d->getBytesNoCopy()) + 16 * i, 16);
        if (!r[1])
            continue;
        uint64_t end = r[0] + r[1];
        xlog("free outside the window: %#llx-%#llx (%llu MiB)%s\n", r[0], end, r[1] >> 20, r[0] < 0x100000000ULL ? " <4G" : "");
        if (r[0] >= 0x100000000ULL)
            continue;
        if (end > 0x100000000ULL)
            end = 0x100000000ULL;
        for (uint32_t m = mib; m >= 8; m /= 2) { // largest naturally aligned block, at the top of the run
            uint64_t len = uint64_t(m) << 20;
            if (end < len)
                continue;
            uint64_t base = (end - len) & ~(len - 1);
            if (base >= r[0]) {
                if (len > bestLen || (len == bestLen && base > bestBase)) {
                    bestBase = base;
                    bestLen = len;
                }
                break;
            }
        }
    }
    if (ch)
        ch->release();
    if (!bestLen) {
        xlog("no free DDR below 4 GiB in darwinboot-memory-outside (%u ranges); not starting Wi-Fi\n", n);
        return false;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(bestBase, bestLen, kIODirectionInOut);
    if (!md)
        return false;
    gPoolMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapCopybackCache);
    md->release();
    if (!gPoolMap || !gPoolMap->getVirtualAddress()) {
        xlog("mapping the low pool %#llx+%#llx failed\n", bestBase, bestLen);
        return false;
    }
    gPoolVa = reinterpret_cast<uint8_t *>(gPoolMap->getVirtualAddress());
    gPoolPa = bestBase;
    gPoolLen = bestLen;
    return poolTail("low DDR from the UEFI map, below 4 GiB");
}
bool poolInit(uint32_t mib)
{
    if (gPool32)
        return poolInitLow(mib);
    uint64_t limit = 0x0000000FFFFFFFFFULL;
    for (uint32_t m = mib; m >= 8; m /= 2) {
        uint64_t len = uint64_t(m) << 20;
        // pool aligned to its own size so buddies stay naturally aligned in bus space
        gPoolMd = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, len, limit & ~(len - 1));
        if (!gPoolMd)
            continue;
        IOByteCount seg = 0;
        gPoolVa = static_cast<uint8_t *>(gPoolMd->getBytesNoCopy());
        gPoolPa = gPoolMd->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
        if (!gPoolVa || !gPoolPa || seg < len) {
            gPoolMd->release();
            gPoolMd = nullptr;
            continue;
        }
        gPoolLen = len;
        return poolTail("XNU memory, 36-bit");
    }
    return false;
}

void *pDmaAlloc(size_t n, uint64_t *bus)
{
    if (!n)
        n = 1;
    unsigned order = kMinOrder;
    while ((size_t(1) << order) < n)
        order++;
    if (order > gPoolOrder) {
        gPoolFails++;
        return nullptr;
    }
    IOSimpleLockLock(gPoolLock);
    unsigned o = order;
    while (o <= gPoolOrder && !gFree[o])
        o++;
    if (o > gPoolOrder) {
        gPoolFails++;
        IOSimpleLockUnlock(gPoolLock);
        return nullptr;
    }
    size_t unit = gFree[o] - 1u;
    gFree[o] = gNextOf[unit];
    while (o > order) { // split, keep the low half
        o--;
        const size_t buddy = unit + (size_t(1) << (o - kMinOrder));
        gNextOf[buddy] = gFree[o];
        gFree[o] = uint32_t(buddy) + 1u;
    }
    gOrderOf[unit] = static_cast<uint8_t>(order + 1);
    gPoolUsed += size_t(1) << order;
    if (gPoolUsed > gPoolPeak)
        gPoolPeak = gPoolUsed;
    IOSimpleLockUnlock(gPoolLock);
    uint8_t *b = gPoolVa + (unit << kMinOrder);
    bzero(b, size_t(1) << order);
    if (bus)
        *bus = gPoolPa + (uint64_t(unit) << kMinOrder);
    return b;
}

void pDmaFree(size_t, void *p, uint64_t)
{
    auto *u8 = static_cast<uint8_t *>(p);
    if (!p || u8 < gPoolVa || u8 >= gPoolVa + gPoolLen)
        return;
    IOSimpleLockLock(gPoolLock);
    size_t off = size_t(u8 - gPoolVa);
    size_t unit = off >> kMinOrder;
    unsigned order = gOrderOf[unit];
    if (!order || (off & ((size_t(1) << kMinOrder) - 1))) {
        IOSimpleLockUnlock(gPoolLock);
        xlog("dma_free of an unknown block %p\n", p);
        return;
    }
    order--;
    gOrderOf[unit] = 0;
    gPoolUsed -= size_t(1) << order;
    while (order < gPoolOrder) { // merge with free buddy
        size_t buddyOff = off ^ (size_t(1) << order);
        const uint32_t want = uint32_t(buddyOff >> kMinOrder) + 1u;
        uint32_t *pp = &gFree[order];
        while (*pp && *pp != want)
            pp = &gNextOf[*pp - 1u];
        if (!*pp)
            break;
        *pp = gNextOf[want - 1u];
        off &= ~(size_t(1) << order);
        order++;
    }
    unit = off >> kMinOrder;
    gNextOf[unit] = gFree[order];
    gFree[order] = uint32_t(unit) + 1u;
    IOSimpleLockUnlock(gPoolLock);
}

uint64_t pDmaMap(void *p, size_t n, int)
{
    auto *u8 = static_cast<uint8_t *>(p);
    if (u8 < gPoolVa || u8 + n > gPoolVa + gPoolLen)
        return 0;
    return gPoolPa + uint64_t(u8 - gPoolVa);
}

void pDmaSync(uint64_t bus, size_t n, int)
{
    if (gDmaFlush && bus >= gPoolPa && bus + n <= gPoolPa + gPoolLen) {
        uintptr_t va = reinterpret_cast<uintptr_t>(gPoolVa) + uintptr_t(bus - gPoolPa);
        for (uintptr_t a = va & ~uintptr_t(63); a < va + n; a += 64)
            __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
    }
    __builtin_arm_dsb(0xf);
}

// ---------------------------------------------------------------- firmware
struct AddonEntry { char name[48]; uint64_t off, size; };
IOMemoryMap *gAddonMap = nullptr;
const uint8_t *gAddon = nullptr;
uint64_t gAddonLen = 0;
uint32_t gAddonCount = 0;

bool addonInit()
{
    IORegistryEntry *mm = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!mm) {
        xlog("no /chosen/memory-map\n");
        return false;
    }
    OSData *d = OSDynamicCast(OSData, mm->getProperty("GpuAddon"));
    uint64_t r[2] = { 0, 0 };
    if (d && d->getLength() == 16)
        memcpy(r, d->getBytesNoCopy(), 16);
    mm->release();
    if (!r[0] || r[1] < 24) {
        xlog("firmware addon missing (GpuAddon pa=%#llx len=%#llx)\n", r[0], r[1]);
        return false;
    }
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(r[0], r[1], kIODirectionIn);
    if (!md)
        return false;
    gAddonMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    md->release();
    if (!gAddonMap)
        return false;
    gAddon = reinterpret_cast<const uint8_t *>(gAddonMap->getVirtualAddress());
    uint64_t total;
    memcpy(&total, gAddon + 16, 8);
    memcpy(&gAddonCount, gAddon + 12, 4);
    if (memcmp(gAddon, "NGPUADD2X1EW", 12) != 0 || total != r[1] || gAddonCount > 16 ||
        24 + gAddonCount * sizeof(AddonEntry) > total) {
        xlog("firmware addon @ %#llx: bad header\n", r[0]);
        gAddon = nullptr;
        return false;
    }
    gAddonLen = total;
    xlog("firmware addon @ %#llx, %llu bytes, %u files\n", r[0], total, gAddonCount);
    return true;
}

int pFwGet(const char *name, const uint8_t **data, size_t *size)
{
    const char *base = name;
    for (const char *s = name; *s; s++)
        if (*s == '/')
            base = s + 1;
    for (uint32_t i = 0; gAddon && i < gAddonCount; i++) {
        AddonEntry e;
        memcpy(&e, gAddon + 24 + i * sizeof(AddonEntry), sizeof(e));
        e.name[sizeof(e.name) - 1] = 0;
        if (strcmp(base, e.name) == 0 && e.off + e.size <= gAddonLen) {
            *data = gAddon + e.off;
            *size = size_t(e.size);
            xlog("firmware %s: %zu bytes\n", base, *size);
            return 0;
        }
    }
    xlog("firmware %s: not provided\n", base);
    return -2;
}

// ---------------------------------------------------------------- board
int bCfgRead(int off, int size, uint32_t *v)
{
    uint32_t o = (off & 0x80000000) ? kPcieCap + (uint32_t(off) & 0xfffu) : uint32_t(off);
    if (o + uint32_t(size) > 0x1000 || (o & uint32_t(size - 1)))
        return -22;
    IOSimpleLockLock(gCfgLock);
    switch (size) {
    case 1: *v = *reinterpret_cast<volatile uint8_t *>(gCfg.va + o); break;
    case 2: *v = *reinterpret_cast<volatile uint16_t *>(gCfg.va + o); break;
    default: *v = *reinterpret_cast<volatile uint32_t *>(gCfg.va + o); break;
    }
    __builtin_arm_dsb(0xf);
    IOSimpleLockUnlock(gCfgLock);
    if (gTrace)
        xlog("cfg rd %#x/%d = %#x\n", o, size, *v);
    return 0;
}
int bCfgWrite(int off, int size, uint32_t v)
{
    uint32_t o = (off & 0x80000000) ? kPcieCap + (uint32_t(off) & 0xfffu) : uint32_t(off);
    if (o + uint32_t(size) > 0x1000 || (o & uint32_t(size - 1)))
        return -22;
    if (gTrace)
        xlog("cfg wr %#x/%d = %#x\n", o, size, v);
    IOSimpleLockLock(gCfgLock);
    switch (size) {
    case 1: *reinterpret_cast<volatile uint8_t *>(gCfg.va + o) = uint8_t(v); break;
    case 2: *reinterpret_cast<volatile uint16_t *>(gCfg.va + o) = uint16_t(v); break;
    default: *reinterpret_cast<volatile uint32_t *>(gCfg.va + o) = v; break;
    }
    __builtin_arm_dsb(0xf);
    IOSimpleLockUnlock(gCfgLock);
    return 0;
}

IOBufferMemoryDescriptor *gMsiPage = nullptr;
uint32_t gMsiAddr = 0;
uint64_t gMsiSeen = 0;
int bMsiTarget(uint32_t *lo, uint32_t *hi, uint32_t *data)
{
    if (!gMsiAddr)
        return -1;
    *lo = gMsiAddr;
    *hi = 0;
    *data = 0;
    return 0;
}

void *bMapPhys(uint64_t pa, size_t n)
{
    Map m;
    uint64_t base = pa & ~0xfffULL;
    if (!m.open(base, uint32_t(((pa + n + 0xfff) & ~0xfffULL) - base)))
        return nullptr;
    return const_cast<uint8_t *>(m.va) + (pa - base); // intentionally kept mapped
}

Map gParf;
uint32_t gLastLnk = 0, gLastLtssm = 0;
uint64_t gLinkChecks = 0;
void linkWatch(const char *where)
{
    if (!gLinkWatch || !gDbi.va || !gParf.va)
        return;
    gLinkChecks++;
    uint32_t lnk = gDbi.r32(0x80) >> 16;
    uint32_t ltssm = gParf.r32(0x1b0);
    if (lnk != gLastLnk || ltssm != gLastLtssm) {
        xlog("link %s: LNKSTA %#x -> %#x LTSSM %#x -> %#x (checks=%llu) INT_ALL=%#x\n", where, gLastLnk, lnk, gLastLtssm, ltssm,
             gLinkChecks, gParf.r32(0x224));
        gLastLnk = lnk;
        gLastLtssm = ltssm;
    }
    if (!(lnk & 0x2000u)) {
        xlog("LINK DOWN (%s): parking the Wi-Fi worker so nothing touches BAR0; LNKSTA=%#x LTSSM=%#x\n", where, lnk, ltssm);
        for (int i = 0; i < 20; i++) {
            IOSleep(50);
            uint32_t l2 = gDbi.r32(0x80) >> 16, t2 = gParf.r32(0x1b0);
            if (l2 != lnk || t2 != ltssm) {
                xlog("  +%dms LNKSTA=%#x LTSSM=%#x\n", (i + 1) * 50, l2, t2);
                lnk = l2;
                ltssm = t2;
            }
        }
        for (;;)
            IOSleep(3600 * 1000);
    }
}

// W9: Real GIC SPI 141 (INTID 173) MSI delivery, ported from UniXNU sheng WifiProbe.cpp (BSD-2-Clause-Patent).
// Must declare wifiWake() forward so msiIrq() can wake the worker from hard IRQ context.
void wifiWake();

volatile bool gMsiAttached = false;
volatile bool gMsiStormFallback = false;
volatile uint32_t gMsiPending = 0;
volatile uint64_t gMsiIrqCount = 0;
volatile uint32_t gMsiIrqBits = 0;
volatile uint32_t gMsiIrqEmpty = 0;
uint32_t gMsiReadback = 0;
uint64_t gMsiRouter = 0;
x1e_wifi_sleep::State gWifiSleepState;

uint32_t wifiDbiR32(void *, uint32_t off) { return gDbi.r32(off); }
void wifiDbiW32(void *, uint32_t off, uint32_t val) { gDbi.w32(off, val); }
void wifiDbiBarrier() { __asm__ volatile("dsb sy" ::: "memory"); }
const x1e_wifi_sleep::RegOps kWifiSleepOps = { nullptr, wifiDbiR32, wifiDbiW32, wifiDbiBarrier };

void wifiMaskMsi()
{
    if (!gDbi.va)
        return;
    const bool attached = __atomic_load_n(&gMsiAttached, __ATOMIC_ACQUIRE);
    const bool fallback = __atomic_load_n(&gMsiStormFallback, __ATOMIC_ACQUIRE);
    const uint32_t drained = x1e_wifi_sleep::enterSleep(&gWifiSleepState, &kWifiSleepOps,
                                                        attached, fallback, &gMsiPending);
    const uint32_t cyc = __atomic_load_n(&gWifiSleepState.sleepCycles, __ATOMIC_RELAXED);
    if (cyc <= 8u || (cyc & 63u) == 0u) {
        xlog("sleep mask enter #%u: attached=%u fallback=%u mask=%#x->%#x drained=%#x\n",
             cyc, attached ? 1u : 0u, fallback ? 1u : 0u, gWifiSleepState.savedMask,
             gDbi.r32(x1e_wifi_sleep::kDwcMsiMaskOff), drained);
    }
}

void wifiPreSleep()
{
    // With a sleep mode the driver still talks to the firmware from here on: setPowerState() masks the line once the worker is parked.
    if (__atomic_load_n(&gWifiSleepMode, __ATOMIC_ACQUIRE) == 0u || !__atomic_load_n(&gWifiDriverReady, __ATOMIC_ACQUIRE))
        wifiMaskMsi();
}

void wifiPostWake()
{
    if (!gDbi.va)
        return;
    const bool attached = __atomic_load_n(&gMsiAttached, __ATOMIC_ACQUIRE);
    const bool fallback = __atomic_load_n(&gMsiStormFallback, __ATOMIC_ACQUIRE);
    const uint32_t latched = x1e_wifi_sleep::exitSleep(&gWifiSleepState, &kWifiSleepOps,
                                                       attached, fallback, &gMsiPending);
    const uint32_t cyc = __atomic_load_n(&gWifiSleepState.wakeCycles, __ATOMIC_RELAXED);
    if (cyc <= 8u || (cyc & 63u) == 0u) {
        xlog("sleep mask exit #%u: attached=%u fallback=%u mask=%#x latched=%#x pending=%#x\n",
             cyc, attached ? 1u : 0u, fallback ? 1u : 0u,
             gDbi.r32(x1e_wifi_sleep::kDwcMsiMaskOff), latched,
             __atomic_load_n(&gMsiPending, __ATOMIC_RELAXED));
    }
    wifiWake();
}

void msiIrq(void *)
{
    const uint32_t status = gDbi.r32(0x830);
    if (status) {
        gDbi.w32(0x830, status); // W1C: drop level line before EOI
        gMsiIrqEmpty = 0;
        __atomic_fetch_or(&gMsiPending, status, __ATOMIC_RELEASE);
        __atomic_fetch_or(&gMsiIrqBits, status, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gMsiIrqCount, 1ULL, __ATOMIC_RELAXED);
    } else if (!__atomic_load_n(&gWifiSleepState.sleeping, __ATOMIC_ACQUIRE)) {
        const uint32_t empty = gMsiIrqEmpty + 1u;
        gMsiIrqEmpty = empty;
        if (empty > 100000u) {
            gDbi.w32(0x828, 0u);
            __atomic_store_n(&gMsiAttached, false, __ATOMIC_RELEASE);
            gMsiStormFallback = true;
        }
    }
    wifiWake();
}

void msiAttach()
{
    if (!gWantIrq) {
        __atomic_store_n(&gMsiAttached, false, __ATOMIC_RELEASE);
        nw_wifi_irq_mode(0);
        xlog("MSI IRQ disabled by x1e-wifi-irq=0, staying in 1 ms polling\n");
        return;
    }
    const uint32_t stale = gDbi.r32(0x830);
    if (stale) {
        gDbi.w32(0x830, stale);
        __atomic_fetch_or(&gMsiPending, stale, __ATOMIC_RELEASE);
    }
    const IOReturn rc = armcpu_spi_attach(32u + kWifiMsiSpi, false, msiIrq, nullptr, &gMsiReadback, &gMsiRouter);
    if (rc == kIOReturnSuccess) {
        __atomic_store_n(&gMsiAttached, true, __ATOMIC_RELEASE);
        if (X1EPlatformShared *shared = x1ePlatformSharedInit()) {
            __atomic_store_n(&shared->wifiPreSleepFn, wifiPreSleep, __ATOMIC_RELEASE);
            __atomic_store_n(&shared->wifiPostWakeFn, wifiPostWake, __ATOMIC_RELEASE);
        }
        nw_wifi_irq_mode(1);
        xlog("MSI IRQ attached: SPI %u (INTID %u) rb=%#x router=%#llx\n",
             kWifiMsiSpi, 32u + kWifiMsiSpi, gMsiReadback, static_cast<unsigned long long>(gMsiRouter));
    } else {
        __atomic_store_n(&gMsiAttached, false, __ATOMIC_RELEASE);
        nw_wifi_irq_mode(0);
        xlog("MSI IRQ attach failed rc=%#x, falling back to 1 ms polling\n", rc);
    }
}

void pPoll()
{
    linkWatch("poll");
    const bool attached = __atomic_load_n(&gMsiAttached, __ATOMIC_ACQUIRE);
    nw_wifi_irq_mode(attached ? 1 : 0);
    if (attached) {
        const uint32_t pending = __atomic_exchange_n(&gMsiPending, 0u, __ATOMIC_ACQ_REL);
        if (pending) {
            gMsiSeen++;
            nw_wifi_irq_pending(pending & 0xffffu);
        }
    } else {
        const uint32_t sts = gDbi.r32(0x830);
        if (sts) {
            gDbi.w32(0x830, sts); // W1C
            gMsiSeen++;
            nw_wifi_irq_pending(sts & 0xffffu);
        }
    }
    nw_wifi_poll();
}

lx_platform gPlat;
nw_board gBoard;

bool hwSetup()
{
    if (!gCfg.open(kCfgPhys, 0x1000) || !gDbi.open(kDbiPhys, 0x1000) || !gAtu.open(kAtuPhys, 0x1000) ||
        !gParf.open(0x01C08000ULL, 0x2000)) {
        xlog("map cfg/dbi/atu failed\n");
        return false;
    }
    uint32_t lnk = gDbi.r32(0x80) >> 16; // RP PCIe cap @0x70, LNKSTA at +0x12
    uint32_t id = gCfg.r32(0x0);
    xlog("RP LNKSTA=%#x EP id=%#x\n", lnk, id);
    if (!(lnk & 0x2000u) || id != 0x110717cbu) {
        xlog("link down or not WCN7850; giving up\n");
        return false;
    }
    // iATU ob0 = MEM identity window (W3 verified)
    if (!(gAtu.r32(0x4) & 0x80000000u)) {
        gAtu.w32(0x8, uint32_t(kMemWinBase));
        gAtu.w32(0xC, 0);
        gAtu.w32(0x10, uint32_t(kMemWinLimit));
        gAtu.w32(0x14, uint32_t(kMemWinBase));
        gAtu.w32(0x18, 0);
        gAtu.w32(0x0, 0);
        gAtu.w32(0x4, 0x80000000u);
    }
    uint64_t bar = (uint64_t(gCfg.r32(0x14)) << 32 | gCfg.r32(0x10)) & ~0xfULL;
    if (bar < kMemWinBase || bar + kBarLen - 1 > kMemWinLimit) {
        xlog("BAR0 %#llx outside MEM window\n", bar);
        return false;
    }
    // DWC internal MSI: a page below 4 GiB the endpoint writes to; the controller absorbs those writes.
    uint64_t msiPa = 0;
    if (gPoolPa && gPoolPa + gPoolLen <= 0x100000000ULL) {
        // W4g: a real, owned page below 4 GiB (pool block); the controller still absorbs the writes.
        if (!pDmaAlloc(4096, &msiPa))
            return false;
    } else {
        gMsiPage = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous,
                                                                     4096, 0x00000000FFFFF000ULL);
        if (!gMsiPage)
            return false;
        IOByteCount seg = 0;
        msiPa = gMsiPage->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
    }
    // The endpoint's MSI is 32-bit only and XNU owns no RAM below 4 GiB. The address only has to match the DWC
    // internal-MSI register, which consumes those writes before they leave the root complex; keep the low 32 bits
    // (what W4 always did, now explicit).
    gMsiAddr = uint32_t(msiPa);
    xlog("MSI page pa %#llx -> iMSI match address %#x\n", msiPa, gMsiAddr);
    gDbi.w32(0x820, gMsiAddr);
    gDbi.w32(0x824, 0);
    gDbi.w32(0x82C, 0);           // unmask group 0
    gDbi.w32(0x828, 0xffffffffu); // enable group 0
    gDbi.w32(0x830, 0xffffffffu); // clear stale status
    xlog("iMSI @ %#x EN0=%#x\n", gMsiAddr, gDbi.r32(0x828));
    // Memory space + bus master
    uint32_t cmd = gCfg.r32(0x4) & 0xffffu;
    gCfg.w32(0x4, cmd | 0x6u);
    xlog("EP COMMAND %#x -> %#x, BAR0 %#llx\n", cmd, gCfg.r32(0x4) & 0xffffu, bar);
    if (!gBar.open(bar, kBarLen))
        return false;
    gCfgLock = IOSimpleLockAlloc();
    return true;
}

// ---------------------------------------------------------------- events
void evScanDone()
{
    int n = nw_wifi_bss_count();
    xlog("scan done: %d networks\n", n);
    for (int i = 0; i < n && i < 40; i++) {
        nw_bss_info b;
        if (nw_wifi_bss_get(i, &b))
            continue;
        char ssid[33];
        unsigned l = b.ssid_len > 32 ? 32 : b.ssid_len;
        for (unsigned k = 0; k < l; k++)
            ssid[k] = (b.ssid[k] >= 0x20 && b.ssid[k] < 0x7f) ? char(b.ssid[k]) : '?';
        ssid[l] = 0;
        xlog("  %02x:%02x:%02x:%02x:%02x:%02x %4u MHz %4d dBm caps=%#06x \"%s\"\n",
              b.bssid[0], b.bssid[1], b.bssid[2], b.bssid[3], b.bssid[4], b.bssid[5],
              b.freq_mhz, b.signal_dbm, b.caps, ssid);
    }
    x1e_a80211_scan_done();
}
// W5: en0 attachment (filled by ethAttach further down).
extern X1EWifiEthernetOps gEth;
extern volatile bool gEthAttached;
void evConnectDone(int r)
{
    xlog("connect done: %d (%s)\n", r, r == NW_RES_OK ? "port authorized, en0 link up" : "failed");
    x1e_a80211_connect_done(r); // en0's link and airportd's events (X1EApple80211.cpp)
}
void evLinkLost(int r)
{
    xlog("link lost: reason %d\n", r);
    x1e_a80211_link_lost(r);
}
uint32_t gRxCount = 0;
void evRx(const uint8_t *eth, size_t len)
{
    gRxCount++;
    if (gEthAttached && gEth.input)
        gEth.input(eth, len);
}
void evRxPacket(void *context, size_t len, nw_packet_reader reader)
{
    gRxCount++;
    if (gEthAttached && gEth.inputPacket)
        gEth.inputPacket(context, len, reader);
}
void evRxFlush()
{
    if (gEthAttached)
        gEth.inputFlush();
}
nw_wifi_events gEvents;

volatile bool gScanDoneFlag = false;
void evScanDoneFlag() { gScanDoneFlag = true; evScanDone(); }

// nw_wifi.c is compiled with -Dath12k_debug_mask=nw_board_debug_mask_sink (build-ath12k-objs.py).
extern "C" unsigned int ath12k_debug_mask;
extern "C" { unsigned int nw_board_debug_mask_sink; }

// ---------------------------------------------------------------- BHIe experiment hooks (W4e)
// Called from the build copy of MHI boot.c (build-ath12k-objs.py patch_bhie_hooks): before the BHIe doorbell
// log the vector table and check every segment lies in the DMA pool; after it hold off all BAR access for
// x1e-wifi-bhie-quiet ms (default 2000) while only the root port / PARF are watched.
uint32_t gBhieQuietMs = 0;
} // namespace
extern "C" void nw_board_bhie(const void *vec, unsigned long long vecDma, unsigned long len)
{
    struct Ent { uint64_t addr, size; };
    const Ent *e = static_cast<const Ent *>(vec);
    unsigned n = unsigned(len / sizeof(Ent));
    unsigned outside = 0;
    uint64_t total = 0;
    for (unsigned i = 0; i < n; i++) {
        bool in = e[i].addr >= gPoolPa && e[i].addr + e[i].size <= gPoolPa + gPoolLen;
        if (!in)
            outside++;
        total += e[i].size;
        if (!in || (gDebug && (i < 3 || i + 2 >= n)))
            xlog("  seg %2u: %#llx + %#llx%s\n", i, e[i].addr, e[i].size, in ? "" : "  <-- OUTSIDE POOL");
    }
    if (outside || gDebug || gTrace)
        xlog("BHIe: %llu bytes in %u segments @ bus %#llx, %u outside pool\n", total, n, vecDma, outside);
}
uint32_t gBhieBme = 1; // W4f discriminator: 0 = clear Bus Master as soon as the BHIe-done MSI arrives, then park
extern "C" void nw_board_bhie_quiet(void)
{
    if (!gBhieQuietMs && gBhieBme)
        return;
    xlog("BHIe doorbell rung; quiet %u ms (no BAR access), bme-off-on-msi=%u\n", gBhieQuietMs, gBhieBme ? 0u : 1u);
    bool bmeOff = false;
    uint32_t offAt = 0;
    for (uint32_t t = 0; t < gBhieQuietMs || bmeOff; t += 2) {
        IODelay(2000);
        uint32_t lnk = gDbi.r32(0x80) >> 16, ltssm = gParf.r32(0x1b0), sts = gDbi.r32(0x830);
        if (!bmeOff && !gBhieBme && sts) {
            uint32_t cmd = gCfg.r32(0x4) & 0xffffu;
            gCfg.w32(0x4, cmd & ~0x4u);
            bmeOff = true;
            offAt = t + 2;
            xlog("  +%ums iMSI=%#x -> Bus Master OFF (COMMAND %#x -> %#x); firmware can no longer DMA\n", t + 2, sts,
                 cmd, gCfg.r32(0x4) & 0xffffu);
        }
        if (lnk != gLastLnk || ltssm != gLastLtssm) {
            xlog("  +%ums LNKSTA=%#x LTSSM=%#x\n", t + 2, lnk, ltssm);
            gLastLnk = lnk;
            gLastLtssm = ltssm;
        }
        if (t % 100 == 98)
            xlog("  +%ums alive (iMSI=%#x)\n", t + 2, sts);
        if (bmeOff && t >= offAt + 5000) {
            xlog("BME-off test: alive 5 s after cutting DMA -> the reset needs the firmware's DMA. Parking the Wi-Fi worker.\n");
            for (;;)
                IOSleep(3600 * 1000);
        }
    }
    xlog("BHIe quiet period over, resuming BAR access\n");
}
namespace {

// ---------------------------------------------------------------- worker wake-up
// W5: the worker sleeps until an MSI-driven poll, a control-socket request, a frame to send or the module's next timer.
// Pattern from UniXNU sheng WifiProbe.cpp msiWait / sheng_wifi_wake (BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU
// contributors).
volatile uint32_t gWake = 0;
volatile uint64_t gWakeCalls = 0, gWakeSkipped = 0, gEthTxRefused = 0;
void wifiWake()
{
    if (!__atomic_exchange_n(&gWake, 1u, __ATOMIC_ACQ_REL)) {
        __atomic_add_fetch(&gWakeCalls, 1ULL, __ATOMIC_RELAXED);
        thread_wakeup(event_t(&gWake));
    } else {
        __atomic_add_fetch(&gWakeSkipped, 1ULL, __ATOMIC_RELAXED);
    }
}
void waitWake(unsigned ms)
{
    if (__atomic_exchange_n(&gWake, 0u, __ATOMIC_ACQ_REL))
        return;
    assert_wait_timeout(event_t(&gWake), THREAD_UNINT, ms, NSEC_PER_MSEC);
    if (__atomic_exchange_n(&gWake, 0u, __ATOMIC_ACQ_REL)) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
    __atomic_store_n(&gWake, 0u, __ATOMIC_RELEASE);
}

// ---------------------------------------------------------------- control endpoint
// nl80211_init binds the native control endpoint and fails with -EBUSY when the board installed no transport, so the
// transport is installed before nw_wifi_start.
//
// W5: the transport is a kernel-control socket, `org.unixnu.wifi.control` (NW_CONTROL_NAME), privileged (root only),
// one datagram per message. Its client is the original wpa_supplicant 2.12 with UniXNU's driver_sheng backend
// (/usr/local/libexec/x1e-wpa_supplicant, launchd job org.x1e.wifi.supplicant, -Dsheng -ien0): WPA2 authentication
// happens there, EAPOL frames travel through this socket (CONTROL_PORT), keys come back as SET_KEY. Ported from UniXNU
// sheng WifiProbe.cpp controlStart & co (BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors).
//
// The endpoint takes one client at a time. The W4j board client (attach + INFO + SCAN every 25 s, used to prove scanning
// without userspace) would hold it, so it now runs only with x1e-wifi-selfscan=1.
//
// Only kinds, operations, statuses, sessions and lengths are logged, never payloads (keys, EAPOL, passwords).
uint64_t gSession = 0, gGen = 0;
volatile uint32_t gInfoOk = 0, gScanEv = 0;
uint32_t gSeq = 1, gCtlLogged = 0, gSelfScan = 0;
// W4l: 4.31k scanned only 2.4 GHz (12-13 BSS, 1.35 s per scan; a full WCN7850 scan takes ~16 s) while the host,
// same chip under Linux ath12k (self-managed, country CN), sits on a 5765 MHz BSS of the same router. The control
// SCAN takes every channel that is not DISABLED / NO_20MHZ, so dump the channel table once: per band totals, DISABLED,
// NO_IR, RADAR, then every non-2.4 GHz channel as freq:flags. Record = le32 freq, flags, max_power, band.
volatile uint32_t gChanDumped = 0;
void logChannels(const nw_control_view &v)
{
    size_t len = 0;
    const uint8_t *r = (const uint8_t *)nw_control_get(&v, NW_CONTROL_ATTR_CHANNELS, &len);
    gChanDumped = 1;
    if (!r || len % 16) {
        xlog("channels: no table (status %d len %zu)\n", int(v.header.status), len);
        return;
    }
    auto rd = [](const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; };
    unsigned tot[4] = {}, dis[4] = {}, noir[4] = {}, radar[4] = {};
    for (size_t i = 0; i < len / 16; i++) {
        uint32_t f = rd(r + i * 16 + 4), b = rd(r + i * 16 + 12);
        if (b > 3)
            continue;
        tot[b]++;
        dis[b] += (f & 1) != 0;
        noir[b] += (f & 2) != 0;
        radar[b] += (f & 8) != 0;
    }
    static const char *names[4] = {"2G", "5G", "60G", "6G"};
    for (unsigned b = 0; b < 4; b++)
        if (tot[b])
            xlog("channels %s: total %u disabled %u no_ir %u radar %u\n", names[b], tot[b], dis[b], noir[b], radar[b]);
}

const char *opName(unsigned op)
{
    static const char *cmd[] = {"?", "INFO", "SCAN", "GET_BSS", "AUTHENTICATE", "ASSOCIATE", "DEAUTHENTICATE", "SET_KEY",
                                "SET_PORT", "TX_EAPOL", "SET_OPERSTATE", "GET_CHANNELS", "REPORT_RESULT", "SEND_MGMT"};
    static const char *ev[] = {"READY", "SCAN_STARTED", "SCAN_DONE", "AUTH_FRAME", "ASSOC_RESULT", "DISCONNECTED",
                               "RX_EAPOL", "EAPOL_STATUS", "JOIN_REQUEST", "DISCONNECT_REQUEST", "POWER_REQUEST",
                               "SCAN_REQUEST", "AUTH_TIMEOUT", "ASSOC_TIMEOUT", "WIRELESS_EVENT"};
    if (op < sizeof(cmd) / sizeof(cmd[0]))
        return cmd[op];
    if (op >= 0x100 && op - 0x100 < sizeof(ev) / sizeof(ev[0]))
        return ev[op - 0x100];
    return "?";
}

// --- kernel-control socket (W5)
struct ControlClient {
    uint64_t session;
    uint32_t unit;
};
kern_ctl_ref gControlRef = nullptr;
IOLock *gControlLock = nullptr;
ControlClient *gControlClient = nullptr;
uint32_t gCtlRxLogged = 0; // log budget, approximate across threads
errno_t controlError(int status)
{
    switch (status) {
    case NW_CONTROL_OK: return 0;
    case NW_CONTROL_INVALID: return EINVAL;
    case NW_CONTROL_BUSY: return EWOULDBLOCK;
    case NW_CONTROL_NOT_READY: return ENXIO;
    case NW_CONTROL_AUTH_FAILED: return EACCES;
    case NW_CONTROL_TIMED_OUT: return ETIMEDOUT;
    case NW_CONTROL_UNSUPPORTED: return EOPNOTSUPP;
    case NW_CONTROL_NO_MEMORY: return ENOBUFS;
    case NW_CONTROL_NOT_FOUND: return ENOENT;
    case NW_CONTROL_STALE: return ESTALE;
    default: return EIO;
    }
}
errno_t controlConnect(kern_ctl_ref, sockaddr_ctl *address, void **information)
{
    auto *owner = static_cast<ControlClient *>(IOMalloc(sizeof(ControlClient)));
    if (!owner)
        return ENOMEM;
    const int status = nw_wifi_control_attach(&owner->session);
    xlog("ctl socket: connect unit %u -> attach %d session %llu\n", address->sc_unit, status, status ? 0ULL : owner->session);
    if (status) {
        IOFree(owner, sizeof(*owner));
        return controlError(status);
    }
    owner->unit = address->sc_unit;
    IOLockLock(gControlLock);
    gControlClient = owner;
    IOLockUnlock(gControlLock);
    *information = owner;
    wifiWake();
    return 0;
}
errno_t controlDisconnect(kern_ctl_ref, uint32_t, void *information)
{
    // XNU invokes disconnect after a failed connect, with no client context.
    if (!information)
        return 0;
    auto *owner = static_cast<ControlClient *>(information);
    xlog("ctl socket: disconnect session %llu\n", owner->session);
    nw_wifi_control_detach(owner->session);
    IOLockLock(gControlLock);
    if (gControlClient == owner)
        gControlClient = nullptr;
    IOLockUnlock(gControlLock);
    IOFree(owner, sizeof(*owner));
    wifiWake();
    return 0;
}
int controlReadMbuf(void *source, void *destination, size_t length)
{
    return mbuf_copydata(static_cast<mbuf_t>(source), 0, length, destination);
}
errno_t controlReceive(kern_ctl_ref, uint32_t, void *information, mbuf_t packet, int)
{
    auto *owner = static_cast<ControlClient *>(information);
    const size_t length = mbuf_pkthdr_len(packet);
    nw_control_header h = {};
    if (length >= sizeof(h))
        mbuf_copydata(packet, 0, sizeof(h), &h);
    const int status = nw_wifi_control_receive(owner->session, length, controlReadMbuf, packet);
    mbuf_freem(packet);
    if (gCtlRxLogged < 400) {
        gCtlRxLogged++;
        xlog("ctl <- request %s (%#x) seq %u len %zu -> %d\n", opName(h.operation), unsigned(h.operation), h.sequence,
             length, status);
    }
    wifiWake();
    return controlError(status);
}
void controlReceived(kern_ctl_ref, uint32_t, void *information, int)
{
    nw_wifi_control_writable(static_cast<ControlClient *>(information)->session);
    wifiWake();
}
errno_t controlGetOption(kern_ctl_ref, uint32_t, void *information, int option, void *bytes, size_t *length)
{
    if (option != NW_CONTROL_GET_SESSION)
        return ENOPROTOOPT;
    if (!length)
        return EINVAL;
    if (!bytes || *length < sizeof(uint64_t)) {
        *length = sizeof(uint64_t);
        return EMSGSIZE;
    }
    const uint64_t session = static_cast<ControlClient *>(information)->session;
    memcpy(bytes, &session, sizeof(session));
    *length = sizeof(session);
    return 0;
}
int controlSocketSend(uint64_t session, const void *bytes, size_t length)
{
    if (!gControlLock)
        return NW_CONTROL_SEND_CLOSED;
    IOLockLock(gControlLock);
    const bool active = gControlClient && gControlClient->session == session;
    const uint32_t unit = active ? gControlClient->unit : 0;
    IOLockUnlock(gControlLock);
    if (!active)
        return NW_CONTROL_SEND_CLOSED;
    // No adapter lock is held while the socket layer takes its own locks.
    const errno_t result = ctl_enqueuedata(gControlRef, unit, const_cast<void *>(bytes), length, CTL_DATA_EOR);
    if (!result)
        return NW_CONTROL_SEND_OK;
    // ENOMEM: no packet buffer right now (ctl_enqueuedata allocates without waiting), the reader is still there.
    if (result == ENOBUFS || result == EWOULDBLOCK || result == ENOMEM)
        return NW_CONTROL_SEND_AGAIN;
    return NW_CONTROL_SEND_CLOSED;
}
// The driver can drop a session on its own (queue overflow), which the reader of the socket does not notice: it would wait for
// events forever while every scan and join request times out. A message too short to be one makes it exit; launchd starts it anew.
void controlSocketEndDropped()
{
    if (!gControlLock)
        return;
    IOLockLock(gControlLock);
    const uint64_t session = gControlClient ? gControlClient->session : 0;
    const uint32_t unit = gControlClient ? gControlClient->unit : 0;
    IOLockUnlock(gControlLock);
    nw_control_stats stats = {};
    nw_wifi_control_stats_get(&stats);
    if (!session || stats.active_session == session)
        return;
    uint8_t runt[8] = {};
    static_assert(sizeof(runt) < NW_CONTROL_HEADER_SIZE, "not a message");
    const errno_t result = ctl_enqueuedata(gControlRef, unit, runt, sizeof(runt), CTL_DATA_EOR);
    xlog("ctl socket: session %llu was dropped (tx full %llu), told the reader -> %d\n", session, stats.tx_full, result);
}
int controlSocketStart()
{
    if (gControlRef)
        return 0;
    kern_ctl_reg registration{};
    snprintf(registration.ctl_name, sizeof(registration.ctl_name), "%s", NW_CONTROL_NAME);
    registration.ctl_flags = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
    registration.ctl_sendsize = 256 * 1024;
    registration.ctl_recvsize = 512 * 1024;
    registration.ctl_connect = controlConnect;
    registration.ctl_disconnect = controlDisconnect;
    registration.ctl_send = controlReceive;
    registration.ctl_getopt = controlGetOption;
    registration.ctl_rcvd = controlReceived;
    return ctl_register(&registration, &gControlRef);
}

// --- transport (board self-client and socket share it)
int ctlSend(void *, uint64_t session, const void *bytes, size_t length)
{
    nw_control_view v;
    const bool board = session && session == gSession;
    if (nw_control_decode(bytes, length, &v) == 0) {
        if (board && v.header.kind == NW_CONTROL_REPLY && v.header.operation == NW_CONTROL_INFO && !v.header.status) {
            gGen = v.header.generation;
            gInfoOk = 1;
        }
        if (v.header.kind == NW_CONTROL_EVENT && v.header.operation == NW_CONTROL_SCAN_DONE)
            gScanEv = 1;
        if (board && v.header.kind == NW_CONTROL_REPLY && v.header.operation == NW_CONTROL_GET_CHANNELS)
            logChannels(v);
        if (gCtlLogged < 600) {
            gCtlLogged++;
            xlog("ctl -> %s %s (%#x) seq %u status %d session %llu gen %llu len %zu%s\n",
                 v.header.kind == NW_CONTROL_REPLY ? "reply" : v.header.kind == NW_CONTROL_EVENT ? "event" : "other",
                 opName(v.header.operation), unsigned(v.header.operation), v.header.sequence, int(v.header.status),
                 session, v.header.generation, length, board ? " (board)" : "");
        }
    }
    if (board)
        return NW_CONTROL_SEND_OK;
    return controlSocketSend(session, bytes, length);
}
int ctlReader(void *ctx, void *dst, size_t n)
{
    memcpy(dst, ctx, n);
    return 0;
}
int ctlRequest(unsigned op)
{
    uint8_t buf[128];
    nw_control_builder b;
    if (nw_control_begin(&b, buf, sizeof(buf), NW_CONTROL_REQUEST, op, gSeq++, gSession, gGen, 0) != 0)
        return -1;
    if (op == NW_CONTROL_SCAN) {
        // W4k: one wildcard SSID record (length 0 + 32 pad bytes), as wpa_supplicant always sends for an active scan.
        uint8_t wildcard[33] = {};
        if (nw_control_put(&b, NW_CONTROL_ATTR_SCAN_SSIDS, wildcard, sizeof(wildcard)) != 0)
            return -1;
    }
    return nw_wifi_control_receive(gSession, b.length, ctlReader, buf);
}
void ctlWake(void *) { wifiWake(); }
nw_control_transport gCtl;

// ---------------------------------------------------------------- W5: en0 (X1EEthernet)
// Received frames go to en0 from the worker thread (nw_wifi_step -> evRx); en0's output queues frames for the worker
// with nw_wifi_tx_packet (the mbuf is read once, straight into the skb, then freed on the worker).
X1EWifiEthernetOps gEth = {};
volatile bool gEthAttached = false;
bool gEthAddressSet = false;
int ethMbufRead(void *context, size_t offset, void *destination, size_t length)
{
    mbuf_t m = static_cast<mbuf_t>(context);
    const size_t firstLen = mbuf_len(m);
    if (offset <= firstLen && length <= firstLen - offset) {
        memcpy(destination, static_cast<const uint8_t *>(mbuf_data(m)) + offset, length);
        return 0;
    }
    return mbuf_copydata(m, offset, length, destination) ? -5 : 0;
}
void ethMbufRelease(void *context) { mbuf_freem(static_cast<mbuf_t>(context)); }
int ethOutput(mbuf_t packet)
{
    const size_t length = mbuf_pkthdr_len(packet);
    const int r = nw_wifi_tx_packet(packet, length, ethMbufRead, ethMbufRelease);
    if (!r)
        wifiWake();
    else
        __atomic_add_fetch(&gEthTxRefused, 1ULL, __ATOMIC_RELAXED);
    return r;
}
// 4.32b: X1EEthernet never registers itself (only its IOEthernetInterface is registered), so 4.32a's
// waitForMatchingService(serviceMatching("X1EEthernet")) found nothing: en0 kept its placeholder MAC and its always-up
// link, and took a 169.254 address (user's photo, 2026-12-05). Find the registered interface whose provider is
// X1EEthernet instead, retrying for up to 60 s.
IOService *findX1EEthernet()
{
    OSDictionary *match = IOService::serviceMatching("IOEthernetInterface");
    if (!match)
        return nullptr;
    IOService *found = nullptr;
    for (unsigned tries = 0; tries < 60 && !found; tries++) {
        if (OSIterator *it = IOService::getMatchingServices(match)) {
            while (OSObject *o = it->getNextObject()) {
                IOService *intf = OSDynamicCast(IOService, o);
                // X1EEthernet publishes the infrastructure role before BSD assigns en0.
                // The AWDL interface carries a distinct virtual role. Keep the provider check.
                OSString *role = intf ? OSDynamicCast(OSString, intf->getProperty("IO80211InterfaceRole")) : nullptr;
                IOService *ctl = (role && role->isEqualTo("Infrastructure")) ? intf->getProvider() : nullptr;
                if (ctl && ctl->metaCast("X1EEthernet")) {
                    ctl->retain();
                    found = ctl;
                    break;
                }
            }
            it->release();
        }
        if (!found)
            IOSleep(1000);
    }
    match->release();
    return found;
}
void ethAttach()
{
    IOService *svc = findX1EEthernet();
    if (!svc) {
        xlog("en0: no X1EEthernet role\n");
        return;
    }
    gEth.output = ethOutput;
    gEth.request = x1e_a80211_ioctl;
    gEth.kernelRequest = x1e_a80211_kernel;
    const OSSymbol *fn = OSSymbol::withCString(kX1EWifiAttachFunction);
    IOReturn r = svc->callPlatformFunction(fn, false, &gEth, nullptr, nullptr, nullptr);
    OSSafeReleaseNULL(fn);
    svc->release();
    gEthAttached = r == kIOReturnSuccess && (gEth.input || gEth.inputPacket) && gEth.inputFlush && gEth.link && gEth.address;
    xlog("en0: attach -> %#x (%s)\n", r, gEthAttached ? "Wi-Fi frames on en0" : "not attached");
}

// ---------------------------------------------------------------- W5: unattended join
// The addon may carry join.txt (SSID on the first line, WPA2 passphrase on the second; written by the user on the build
// host, never in git, never logged). The worker then asks to join that network with the same call a wireless daemon
// would make (nw_wifi_connect -> JOIN_REQUEST event -> the supplicant's ADD/SET/SELECT_NETWORK). Idea from UniXNU sheng
// WifiNet.cpp autoJoin. Without the file, or without a supplicant on the socket, nothing is joined.
char gJoinSsid[33] = {}, gJoinPsk[65] = {};
size_t gJoinSsidLen = 0, gJoinPskLen = 0;
void joinLoad()
{
    const uint8_t *f = nullptr;
    size_t n = 0;
    if (pFwGet("join.txt", &f, &n) || !f || !n)
        return;
    size_t i = 0, o = 0;
    while (i < n && f[i] != '\n' && f[i] != '\r' && o < 32)
        gJoinSsid[o++] = char(f[i++]);
    gJoinSsidLen = o;
    while (i < n && f[i] != '\n')
        i++;
    i++;
    o = 0;
    while (i < n && f[i] != '\n' && f[i] != '\r' && o < 64)
        gJoinPsk[o++] = char(f[i++]);
    gJoinPskLen = o;
    if (gJoinPskLen && gJoinPskLen < 8) {
        xlog("join.txt: the key is shorter than 8 characters; ignoring the file\n");
        gJoinSsidLen = 0;
    }
    xlog("join.txt: a %zu byte network name and a %zu byte key\n", gJoinSsidLen, gJoinPskLen);
}
bool supplicantOnSocket()
{
    if (!gControlLock)
        return false;
    IOLockLock(gControlLock);
    bool on = gControlClient != nullptr;
    IOLockUnlock(gControlLock);
    return on;
}

// ---------------------------------------------------------------- W5: supplicant bootstrap over sysctl
// The macOS side has no network until this driver works, so the supplicant, its launchd job and an install script ride
// in the addon (make-wifi-addon.py --bundle) and are readable (not secret; join.txt is never exposed) as
//   sysctl -b debug.x1e_wifi_install > /tmp/x1e-wifi-install.sh && sudo sh /tmp/x1e-wifi-install.sh
// The script pulls debug.x1e_wifi_supplicant and debug.x1e_wifi_plist itself and checks their SHA-256.
int addonFileSysctl(struct sysctl_oid *, void *arg1, int, struct sysctl_req *req)
{
    const uint8_t *data = nullptr;
    size_t size = 0;
    if (req->newptr)
        return EPERM;
    if (pFwGet(static_cast<const char *>(arg1), &data, &size))
        return ENOENT;
    return SYSCTL_OUT(req, data, size);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_install, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
                  (void *)"x1e-wifi-install.sh", 0, addonFileSysctl, "", "X1E W5: install script for the Wi-Fi supplicant");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_supplicant, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
                  (void *)"x1e-wpa_supplicant", 0, addonFileSysctl, "", "X1E W5: wpa_supplicant 2.12 + driver_sheng (arm64)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_plist, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
                  (void *)"org.x1e.wifi.supplicant.plist", 0, addonFileSysctl, "", "X1E W5: launchd job for the supplicant");

// W9/W10: non-root readable telemetry snapshot (worker updates under lock; sysctl only copies).
char gStatsText[2048] = "initializing\n";
size_t gStatsLen = 13;
IOSimpleLock *gStatsLock = nullptr;

int statsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    if (!gStatsLock)
        return ENOENT;
    char copy[sizeof(gStatsText)];
    IOSimpleLockLock(gStatsLock);
    const size_t n = gStatsLen < sizeof(copy) ? gStatsLen : sizeof(copy);
    memcpy(copy, gStatsText, n);
    IOSimpleLockUnlock(gStatsLock);
    return SYSCTL_OUT(req, copy, n);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_stats, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, statsSysctl, "", "X1E W10: Wi-Fi IRQ, worker, DMA, buffer & ring telemetry");

// M1: 运行时切换 Wi-Fi 睡眠模式（0=legacy, 1=quiesce+radio_off+park, 2=quiesce+radio_off+MHI_M3+park）
int wifiSleepModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gWifiSleepMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr)
        return err;
    if (val < 0 || val > 2)
        return EINVAL;
    __atomic_store_n(&gWifiSleepMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    xlog("sleep mode updated via sysctl -> %d\n", val);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_sleep_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, wifiSleepModeSysctl, "I",
                  "X1E M1: Wi-Fi sleep mode (0=legacy, 1=radio_off+park, 2=MHI_M3+park)");

int wifiAspmSleepSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gWifiAspmSleep, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;
    if (val < 0 || val > 2) return EINVAL;
    __atomic_store_n(&gWifiAspmSleep, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    xlog("ASPM sleep mode -> %d\n", val);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_aspm_sleep,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, wifiAspmSleepSysctl, "I",
                  "X1E Campaign B2: Wi-Fi PCIe4 ASPM in sleep (0=probe, 1=L1, 2=L1+L1SS)");

int wifiAspmStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    x1e_board_pwr::PciePortCaps rp = {}, ep = {};
    if (gDbi.va && gCfg.va) {
        x1e_board_pwr::MmioBus rb = { &gDbi, wifiMapRd32, wifiMapWr32, wifiDelayUs };
        x1e_board_pwr::MmioBus eb = { &gCfg, wifiMapRd32, wifiMapWr32, wifiDelayUs };
        x1e_board_pwr::pcieProbePort(rb, rp);
        x1e_board_pwr::pcieProbePort(eb, ep);
    }
    char buf[320] = {};
    snprintf(buf, sizeof(buf),
             "mode=%u ok=%llu active=%u applied=%u rp(exp=%#x lcap=%#x lctl=%#x l1ss=%#x cap=%#x ctl=%#x) ep(exp=%#x lcap=%#x lctl=%#x l1ss=%#x cap=%#x ctl=%#x)",
             __atomic_load_n(&gWifiAspmSleep, __ATOMIC_ACQUIRE),
             static_cast<unsigned long long>(__atomic_load_n(&gWifiAspmOk, __ATOMIC_RELAXED)),
             gWifiAspmState.active ? 1u : 0u, gWifiAspmState.appliedMode,
             rp.expOff, rp.lnkCap, rp.lnkCtlBoot, rp.l1ssOff, rp.l1ssCap, rp.l1ssCtl1Boot,
             ep.expOff, ep.lnkCap, ep.lnkCtlBoot, ep.l1ssOff, ep.l1ssCap, ep.l1ssCtl1Boot);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_aspm_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, wifiAspmStatsSysctl, "A",
                  "X1E Campaign B2: Wi-Fi PCIe4 ASPM L1/L1SS telemetry");

int wifiSleepStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    nw_wifi_m3_info m3 = {};
    (void)nw_wifi_m3_state(&m3);
    char buf[320];
    int n = snprintf(
        buf, sizeof(buf),
        "mode=%u ready=%u suspended=%u parked=%u in_m3=%u sleep_ok=%u wake_ok=%u cancel=%u "
        "m3_state=%u m3_ent=%u m3_exit=%u m3_fail=%u m3_err=%d mhi_dev=%u mhi_pm=%#x "
        "last_sleep_ms=%llu last_wake_ms=%llu",
        __atomic_load_n(&gWifiSleepMode, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gWifiDriverReady, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gWifiSuspended, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gWifiWorkerParked, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gWifiEnteredM3, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gWifiSleepOk, __ATOMIC_RELAXED),
        __atomic_load_n(&gWifiWakeOk, __ATOMIC_RELAXED),
        __atomic_load_n(&gWifiSleepCancelCount, __ATOMIC_RELAXED),
        m3.state, m3.entries, m3.exits, m3.fails, m3.last_err, m3.dev_state, m3.pm_state,
        static_cast<unsigned long long>(__atomic_load_n(&gWifiLastSleepMs, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gWifiLastWakeMs, __ATOMIC_RELAXED)));
    if (n < 0)
        return EIO;
    size_t outLen = static_cast<size_t>(n) < sizeof(buf) ? static_cast<size_t>(n) + 1u : sizeof(buf);
    return SYSCTL_OUT(req, buf, outLen);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_sleep_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, wifiSleepStatsSysctl, "A",
                  "X1E M1: Wi-Fi IOPower & MHI M3 sleep/wake telemetry");

void updateStatsSnapshot(const nw_wifi_status &st, uint64_t activePermille, uint64_t cpuMs, uint64_t stepMs,
                         uint64_t maxStepUs, uint64_t rounds, uint64_t yields, uint32_t framesDelta, uint64_t irqsDelta)
{
    if (!gStatsLock)
        return;
    char link[128] = {}, txr[160] = {}, rxs[240] = {}, rings[240] = {};
    nw_wifi_link_state(link, sizeof(link));
    nw_wifi_tx_reasons(txr, sizeof(txr));
    nw_wifi_rx_state(rxs, sizeof(rxs));
    nw_wifi_ring_state(rings, sizeof(rings));
    nw_buffer_stats bs = {};
    nw_wifi_buffer_stats_get(&bs);
    nw_tx_queue_stats txq = {};
    nw_wifi_tx_queue_stats_get(&txq);
    char regCc[3] = "00";
    unsigned regHw = 0, regActive = 0, reg2g = 0, reg5g = 0, regDfs = 0, reg6g = 0;
    if (auto *chans = static_cast<nw_wifi_channel *>(IOMallocData(sizeof(nw_wifi_channel) * NW_WIFI_CHANNELS_MAX))) {
        const int cnt = nw_wifi_channels_get(chans, NW_WIFI_CHANNELS_MAX, regCc);
        regHw = cnt > 0 ? static_cast<unsigned>(cnt) : 0u;
        for (int i = 0; i < cnt; ++i) {
            if (chans[i].flags & (NW_CHAN_DISABLED | NW_CHAN_NO_20MHZ))
                continue;
            ++regActive;
            if (chans[i].band == NW_BAND_2GHZ)
                ++reg2g;
            else if (chans[i].band == NW_BAND_5GHZ) {
                ++reg5g;
                if (chans[i].flags & NW_CHAN_RADAR)
                    ++regDfs;
            } else if (chans[i].band == NW_BAND_6GHZ)
                ++reg6g;
        }
        IOFreeData(chans, sizeof(nw_wifi_channel) * NW_WIFI_CHANNELS_MAX);
    }
    const bool attached = __atomic_load_n(&gMsiAttached, __ATOMIC_ACQUIRE);
    const uint64_t irqTotal = __atomic_load_n(&gMsiIrqCount, __ATOMIC_RELAXED);
    const uint32_t irqBits = __atomic_load_n(&gMsiIrqBits, __ATOMIC_RELAXED);
    const uint32_t irqEmpty = __atomic_load_n(&gMsiIrqEmpty, __ATOMIC_RELAXED);
    const uint64_t txRefused = __atomic_load_n(&gEthTxRefused, __ATOMIC_RELAXED);
    const uint64_t wakeCalls = __atomic_load_n(&gWakeCalls, __ATOMIC_RELAXED);
    const uint64_t wakeSkipped = __atomic_load_n(&gWakeSkipped, __ATOMIC_RELAXED);
    const uint64_t avgBatchTenths = txq.batches ? (txq.batch_packets * 10ULL) / txq.batches : 0ULL;
    char buf[sizeof(gStatsText)];
    const int n = snprintf(
        buf, sizeof(buf),
        "irq: want=%u attached=%u storm_fallback=%u intid=%u rb=%#x router=%#llx count=%llu bits=%#x empty=%u msi_delivered=%llu\n"
        "worker: active_permille=%llu cpu_ms=%llu step_ms=%llu max_step_us=%llu rounds=%llu yields=%llu frames_delta=%u irqs_delta=%llu\n"
        "station: stage=%u state=%u freq=%u sig=%d rate_100kbps=%u scans=%u frames=%u bss=%u err=%d\n"
        "reg: cc=%s hw=%u active=%u (2g=%u 5g=%u dfs=%u 6g=%u)\n"
        "link: %s\n"
        "dma: used_kb=%llu peak_kb=%llu total_kb=%llu fails=%llu\n"
        "buffers: skb=%llu/%llu dma=%llu/%llu live_dma=%llu peak_dma=%llu clones=%llu cow=%llu copied=%llu pool_hit=%llu pool_miss=%llu alloc_fails=%llu cached=%lluK/%llu\n"
        "tx: refused=%llu wakes=%llu skipped=%llu %s\n"
        "txq: q=%u/%u peak=%u/%uK enq=%llu deq=%llu full=%llu down=%llu avg_batch=%llu.%llu nd_busy=%llu nd_full=%llu nd_peak=%llu\n"
        "rx: %s\n"
        "rings: %s\n",
        gWantIrq, attached ? 1u : 0u, gMsiStormFallback ? 1u : 0u, 32u + kWifiMsiSpi, gMsiReadback,
        static_cast<unsigned long long>(gMsiRouter), static_cast<unsigned long long>(irqTotal), irqBits, irqEmpty,
        static_cast<unsigned long long>(gMsiSeen),
        static_cast<unsigned long long>(activePermille), static_cast<unsigned long long>(cpuMs),
        static_cast<unsigned long long>(stepMs), static_cast<unsigned long long>(maxStepUs),
        static_cast<unsigned long long>(rounds), static_cast<unsigned long long>(yields),
        framesDelta, static_cast<unsigned long long>(irqsDelta),
        nw_wifi_stats.stage, st.state, st.freq_mhz, st.signal_dbm, st.tx_rate_100kbps,
        nw_wifi_stats.scans, nw_wifi_stats.frames, nw_wifi_stats.bss_seen, nw_wifi_stats.last_err,
        regCc[0] ? regCc : "00", regHw, regActive, reg2g, reg5g, regDfs, reg6g,
        link[0] ? link : "(none)",
        static_cast<unsigned long long>(gPoolUsed >> 10), static_cast<unsigned long long>(gPoolPeak >> 10),
        static_cast<unsigned long long>(gPoolLen >> 10), static_cast<unsigned long long>(gPoolFails),
        static_cast<unsigned long long>(bs.skb_allocations), static_cast<unsigned long long>(bs.skb_frees),
        static_cast<unsigned long long>(bs.dma_allocations), static_cast<unsigned long long>(bs.dma_frees),
        static_cast<unsigned long long>(bs.live_dma), static_cast<unsigned long long>(bs.peak_dma),
        static_cast<unsigned long long>(bs.clones), static_cast<unsigned long long>(bs.cow),
        static_cast<unsigned long long>(bs.copied_bytes), static_cast<unsigned long long>(bs.pool_hits),
        static_cast<unsigned long long>(bs.pool_misses), static_cast<unsigned long long>(bs.allocation_failures),
        static_cast<unsigned long long>(bs.pool_cached_bytes >> 10),
        static_cast<unsigned long long>(bs.pool_cached_blocks),
        static_cast<unsigned long long>(txRefused), static_cast<unsigned long long>(wakeCalls),
        static_cast<unsigned long long>(wakeSkipped), txr[0] ? txr : "(none)",
        txq.queued_packets, txq.max_packets, txq.peak_packets, txq.peak_bytes >> 10,
        static_cast<unsigned long long>(txq.enqueued), static_cast<unsigned long long>(txq.dequeued),
        static_cast<unsigned long long>(txq.refused_full), static_cast<unsigned long long>(txq.refused_down),
        static_cast<unsigned long long>(avgBatchTenths / 10ULL),
        static_cast<unsigned long long>(avgBatchTenths % 10ULL),
        static_cast<unsigned long long>(txq.netdev_busy), static_cast<unsigned long long>(txq.netdev_qfull),
        static_cast<unsigned long long>(txq.netdev_peak_packets),
        rxs[0] ? rxs : "(none)", rings[0] ? rings : "(none)");
    if (n <= 0)
        return;
    const size_t len = static_cast<size_t>(n) < sizeof(gStatsText) ? static_cast<size_t>(n) : sizeof(gStatsText) - 1;
    IOSimpleLockLock(gStatsLock);
    memcpy(gStatsText, buf, len);
    gStatsText[len] = '\0';
    gStatsLen = len;
    IOSimpleLockUnlock(gStatsLock);
}

// Kernel control and sysctl need the BSD layer; wait for it (the worker starts at IOKit time).
void bsdServicesStart()
{
    OSDictionary *match = IOService::resourceMatching("IOBSD");
    IOService *bsd = match ? IOService::waitForMatchingService(match, 60ULL * NSEC_PER_SEC) : nullptr;
    OSSafeReleaseNULL(match);
    OSSafeReleaseNULL(bsd);
    int c = controlSocketStart();
    xlog("ctl socket %s registered -> %d (bsd %s)\n", NW_CONTROL_NAME, c, bsd ? "up" : "timeout");
    sysctl_register_oid(&sysctl__debug_x1e_wifi_install);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_supplicant);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_plist);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_stats);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_sleep_mode);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_sleep_stats);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_aspm_sleep);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_aspm_stats);
    x1e_wifi_awdl_register_sysctl();
    const uint8_t *d;
    size_t n;
    bool bundle = !pFwGet("x1e-wifi-install.sh", &d, &n) && !pFwGet("x1e-wpa_supplicant", &d, &n);
    xlog("supplicant bundle %s; sysctl debug.x1e_wifi_{install,supplicant,plist} registered\n",
         bundle ? "in the addon" : "NOT in the addon");
}

// ---------------------------------------------------------------- worker
void worker(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "x1e-wifi");
    xlog("worker: nw_wifi_start\n");
    gControlLock = IOLockAlloc();
    gStatsLock = IOSimpleLockAlloc();
    nw_wifi_set_platform(&gPlat);
    nw_wifi_set_events(&gEvents);
    gCtl.context = nullptr;
    gCtl.send = ctlSend;
    gCtl.wake = ctlWake;
    int t = nw_wifi_control_transport_set(&gCtl);
    xlog("control transport (kern-control socket, board self-client %s) -> %d\n", gSelfScan ? "on" : "off", t);
    if (gDebug)
        ath12k_debug_mask = 0x20u | 0x40u | 0x1000u | 0x4u | 0x10u | 0x200u; // BOOT QMI PCI HTC MAC REG
    uint64_t t0 = pNowMs();
    int r = nw_wifi_start(&gPlat, &gBoard);
    xlog("nw_wifi_start -> %d after %llu ms (stage=%u err=%d)\n", r, pNowMs() - t0,
          nw_wifi_stats.stage, nw_wifi_stats.last_err);
    if (r)
        return;
    if (gBufPoolMib) {
        const uint64_t cap = gPoolLen > (80ULL << 20) ? (uint64_t(gBufPoolMib) << 20) : (1ULL << 20);
        nw_wifi_buffer_pool_configure(static_cast<size_t>(cap));
        xlog("skb DMA buffer pool: %llu MiB (DMA pool %llu MiB)\n", cap >> 20, gPoolLen >> 20);
    }
    nw_wifi_tx_queue_configure(gTxQueueMax, static_cast<size_t>(gTxQueueKb) << 10);
    xlog("tx queue configured: max=%u packets / %u KiB\n", gTxQueueMax, gTxQueueKb);
    msiAttach();
    __atomic_store_n(&gWifiDriverReady, 1u, __ATOMIC_RELEASE);
    nw_wifi_power(1);
    bsdServicesStart();
    x1e_a80211_init();
    ethAttach();
    {
        // 与 ethAttach() 同步提前挂载 awdl0（此时约开机 4 s，远早于 wifip2pd 启动），
        // 避免 wifip2pd ~29.5 s 绑定时 gAwdlKernelRequest 仍为空；X1EWifiAwdl 会立即以 awdl0 LAA MAC 覆盖占位种子。
        static const uint8_t kInitAwdlSeed[6] = {0x02u, 0x58u, 0x31u, 0x45u, 0x00u, 0x01u};
        x1e_wifi_awdl_start(kInitAwdlSeed);
    }
    joinLoad();
    uint64_t nextScan = pNowMs() + 3000, nextReport = pNowMs() + 5000, nextStats = pNowMs() + 2000, nextJoin = 0, nextControlCheck = 0;
    unsigned scans = 0, joinRounds = 0;
    bool radioOn = false, sawSupplicant = false, awdlRadioSynced = false;
    uint32_t lastState = 0xffffffffu;
    uint64_t sliceStarted = nowNs(), windowStarted = sliceStarted;
    uint64_t activeNs = 0, longestStepNs = 0, rounds = 0, yields = 0;
    uint64_t reportedCpu = thread_get_runtime_self(), reportedIrqs = 0;
    uint32_t reportedFrames = 0;
    uint64_t lastPermille = 0, lastCpuMs = 0, lastStepMs = 0, lastMaxStepUs = 0, lastRounds = 0, lastYields = 0, lastIrqsDelta = 0;
    uint32_t lastFramesDelta = 0;
    for (;;) {
        if (__atomic_load_n(&gWifiParkRequested, __ATOMIC_ACQUIRE) != 0u) {
            __atomic_store_n(&gWifiWorkerParked, 1u, __ATOMIC_RELEASE);
            waitWake(1000u);
            sliceStarted = nowNs();
            continue;
        }
        __atomic_store_n(&gWifiWorkerParked, 0u, __ATOMIC_RELEASE);
        const uint64_t stepBegan = nowNs();
        const int busy = nw_wifi_step();
        const uint64_t stepNs = nowNs() - stepBegan;
        activeNs += stepNs;
        rounds++;
        if (stepNs > longestStepNs)
            longestStepNs = stepNs;
        if (busy) {
            if (nowNs() - sliceStarted >= 2000000ULL) {
                thread_yield_to_preemption();
                yields++;
                sliceStarted = nowNs();
            }
            continue;
        }
        uint64_t now = pNowMs();
        if (gScanEv) {
            gScanEv = 0;
            xlog("control SCAN_DONE event (driver scans=%u)\n", nw_wifi_stats.scans);
        }
        nw_wifi_status st;
        nw_wifi_status_get(&st);
        // Recheck on the existing stats tick so enabling en0 again or a
        // delayed ifnet attachment cannot leave the last OFF value stuck.
        if ((st.state != lastState || now >= nextStats) && gEthAttached && gEth.quality)
            gEth.quality(st.state == NW_STA_UP, st.signal_dbm);
        if (st.state != lastState) {
            xlog("station state %u -> %u (result %d)\n", lastState, st.state, st.result);
            lastState = st.state;
        }
        if (gEthAttached && !gEthAddressSet && (st.mac[0] | st.mac[1] | st.mac[2] | st.mac[3] | st.mac[4] | st.mac[5])) {
            gEth.address(st.mac);
            gEthAddressSet = true;
        }
        if (radioOn && !awdlRadioSynced) {
            awdlRadioSynced = true;
            x1e_wifi_awdl_radio_power(1);
        }
        if (now >= nextControlCheck) {
            controlSocketEndDropped();
            nextControlCheck = now + 1000;
        }
        const bool supplicant = supplicantOnSocket();
        if (supplicant != sawSupplicant) {
            xlog("supplicant %s the control socket\n", supplicant ? "is on" : "left");
            sawSupplicant = supplicant;
            nextJoin = now + 3000; // give it time to send INFO and settle
        }
        if (!radioOn && now >= nextScan && scans < 30) {
            // Radio-on handshake from W4i: the first nw_wifi_power(1) can run before ath12k registered the device.
            int s = nw_wifi_scan(nullptr, 0);
            if (s == 0) {
                radioOn = true;
                x1e_a80211_driver_available();
            }
            xlog("radio check (scan request) -> %d\n", s);
            scans++;
            nextScan = now + (s == 0 ? 1000 : 3000);
            if (s == -100) {
                xlog("radio is off (last err %d); requesting radio on again\n", nw_wifi_stats.last_err);
                nw_wifi_power(1);
                nextScan = now + 2000;
            }
        } else if (gSelfScan && radioOn && now >= nextScan && scans < 30 && !supplicant) {
            // W4j board client, only with x1e-wifi-selfscan=1.
            if (!gSession) {
                int a = nw_wifi_control_attach(&gSession);
                int i = a ? -1 : ctlRequest(NW_CONTROL_INFO);
                xlog("board client: attach -> %d session %llu, INFO -> %d\n", a, gSession, i);
                if (a)
                    gSession = 0;
                nextScan = now + 1000;
            } else if (!gInfoOk) {
                nextScan = now + 1000;
            } else if (!gChanDumped) {
                xlog("board client GET_CHANNELS -> %d\n", ctlRequest(NW_CONTROL_GET_CHANNELS));
                gChanDumped = 1;
                nextScan = now + 1000;
            } else {
                xlog("board client SCAN (gen %llu) -> %d\n", gGen, ctlRequest(NW_CONTROL_SCAN));
                scans++;
                nextScan = now + 25000;
            }
        }
        if (gJoinSsidLen && radioOn && supplicant && now >= nextJoin && joinRounds < 6u && x1e_a80211_board_join_allowed()) {
            nextJoin = now + (joinRounds < 40 ? 5000 : 30000);
            if (st.state == NW_STA_UP || st.state >= NW_STA_AUTH) {
                // joined or joining: the supplicant owns it (a join times out after 30 s in the module)
            } else {
                bool found = false;
                for (int i = 0, n = nw_wifi_bss_count(); i < n && !found; i++) {
                    nw_bss_info b;
                    found = !nw_wifi_bss_get(i, &b) && b.ssid_len == gJoinSsidLen && !memcmp(b.ssid, gJoinSsid, gJoinSsidLen);
                }
                joinRounds++;
                if (found) {
                    x1e_a80211_board_join_started(gJoinPskLen != 0);
                    int j = nw_wifi_connect(reinterpret_cast<const uint8_t *>(gJoinSsid), gJoinSsidLen, nullptr,
                                            gJoinPskLen ? gJoinPsk : nullptr, gJoinPskLen);
                    xlog("join round %u: network seen, join requested -> %d\n", joinRounds, j);
                } else {
                    int s = nw_wifi_scan(nullptr, 0);
                    xlog("join round %u: network not among %d held, scan requested -> %d\n", joinRounds,
                         nw_wifi_bss_count(), s);
                }
            }
        }
        if (now >= nextStats) {
            const uint64_t endNs = nowNs();
            const uint64_t elapsedNs = endNs - windowStarted;
            const uint64_t cpuNow = thread_get_runtime_self();
            uint64_t cpuNs = 0;
            absolutetime_to_nanoseconds(cpuNow - reportedCpu, &cpuNs);
            const uint32_t curFrames = nw_wifi_stats.frames;
            const uint64_t curIrqs = __atomic_load_n(&gMsiIrqCount, __ATOMIC_RELAXED);
            lastPermille = elapsedNs ? (activeNs * 1000ULL) / elapsedNs : 0;
            lastCpuMs = cpuNs / 1000000ULL;
            lastStepMs = activeNs / 1000000ULL;
            lastMaxStepUs = longestStepNs / 1000ULL;
            lastRounds = rounds;
            lastYields = yields;
            lastFramesDelta = curFrames - reportedFrames;
            lastIrqsDelta = curIrqs - reportedIrqs;
            updateStatsSnapshot(st, lastPermille, lastCpuMs, lastStepMs, lastMaxStepUs, lastRounds, lastYields,
                                lastFramesDelta, lastIrqsDelta);
            reportedCpu = cpuNow;
            reportedFrames = curFrames;
            reportedIrqs = curIrqs;
            activeNs = 0;
            longestStepNs = 0;
            rounds = 0;
            yields = 0;
            windowStarted = endNs;
            nextStats = now + 2000;
        }
        if (now >= nextReport) {
            xlog("status: stage=%u sta=%u scans=%u frames=%u bss=%u err=%d chans=%u mac=%02x:%02x:%02x:%02x:%02x:%02x "
                  "freq=%u sig=%d rate=%u irq=%u/%llu msi=%llu dma=%lluK/peak %lluK fails=%llu dropped=%llu\n",
                  nw_wifi_stats.stage, st.state, nw_wifi_stats.scans, nw_wifi_stats.frames, nw_wifi_stats.bss_seen,
                  nw_wifi_stats.last_err, st.channels, st.mac[0], st.mac[1], st.mac[2], st.mac[3], st.mac[4], st.mac[5],
                  st.freq_mhz, st.signal_dbm, st.tx_rate_100kbps,
                  __atomic_load_n(&gMsiAttached, __ATOMIC_ACQUIRE) ? 1u : 0u,
                  static_cast<unsigned long long>(__atomic_load_n(&gMsiIrqCount, __ATOMIC_RELAXED)),
                  gMsiSeen, gPoolUsed >> 10, gPoolPeak >> 10, gPoolFails, gLogDropped);
            nextReport = now + 10000;
        }
        const unsigned maxWait = __atomic_load_n(&gMsiAttached, __ATOMIC_ACQUIRE) ? 1000u : 20u;
        const unsigned w = nw_wifi_wait_ms(maxWait);
        if (w)
            waitWake(w);
        sliceStarted = nowNs();
    }
}

} // namespace

// W6: services X1EApple80211.cpp uses.
extern "C" void x1e_wifi_wake(void) { wifiWake(); }
extern "C" void x1e_wifi_log(const char *line) { xlog("%s", line); }
extern "C" void x1e_wifi_en0_link(int up)
{
    if (gEthAttached)
        gEth.link(up);
}

class X1EWifi : public IOService {
    OSDeclareDefaultStructors(X1EWifi)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;
};
OSDefineMetaClassAndStructors(X1EWifi, IOService)

bool X1EWifi::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    uint32_t enable = 1, mib = 128;
    PE_parse_boot_argn("x1e-wifi", &enable, sizeof(enable));
    PE_parse_boot_argn("x1e-wifi-dma-mib", &mib, sizeof(mib));
    PE_parse_boot_argn("x1e-wifi-bufpool-mib", &gBufPoolMib, sizeof(gBufPoolMib));
    PE_parse_boot_argn("x1e-wifi-txq", &gTxQueueMax, sizeof(gTxQueueMax));
    PE_parse_boot_argn("x1e-wifi-txq-kb", &gTxQueueKb, sizeof(gTxQueueKb));
    PE_parse_boot_argn("x1e-wifi-dma-flush", &gDmaFlush, sizeof(gDmaFlush));
    PE_parse_boot_argn("x1e-wifi-debug", &gDebug, sizeof(gDebug));
    PE_parse_boot_argn("x1e-wifi-trace", &gTrace, sizeof(gTrace));
    PE_parse_boot_argn("x1e-wifi-bhie-quiet", &gBhieQuietMs, sizeof(gBhieQuietMs));
    PE_parse_boot_argn("x1e-wifi-dma32", &gPool32, sizeof(gPool32));
    PE_parse_boot_argn("x1e-wifi-bhie-bme", &gBhieBme, sizeof(gBhieBme));
    PE_parse_boot_argn("x1e-wifi-selfscan", &gSelfScan, sizeof(gSelfScan));
    PE_parse_boot_argn("x1e-wifi-linkwatch", &gLinkWatch, sizeof(gLinkWatch));
    PE_parse_boot_argn("x1e-wifi-irq", &gWantIrq, sizeof(gWantIrq));
    uint32_t sleepMode = x1epower::sleepDefault(2u);
    PE_parse_boot_argn("x1e-wifi-sleep-mode", &sleepMode, sizeof(sleepMode));
    if (sleepMode <= 2u)
        __atomic_store_n(&gWifiSleepMode, sleepMode, __ATOMIC_RELEASE);
    uint32_t wifiAspm = x1epower::sleepDefault(2u);
    PE_parse_boot_argn("x1e-wifi-aspm-sleep", &wifiAspm, sizeof(wifiAspm));
    if (wifiAspm <= 2u)
        __atomic_store_n(&gWifiAspmSleep, wifiAspm, __ATOMIC_RELEASE);
    gTraceLock = IOLockAlloc();
    xlog("X1EWifi W14 start: enable=%u dma=%u MiB bufpool=%u MiB txq=%u/%uK flush=%u debug=%u trace=%u linkwatch=%u bhie-quiet=%u irq=%u\n",
         enable, mib, gBufPoolMib, gTxQueueMax, gTxQueueKb, gDmaFlush, gDebug, gTrace, gLinkWatch, gBhieQuietMs, gWantIrq);
    registerService();
    if (!enable)
        return true;
    if (!addonInit() || !poolInit(mib) || !hwSetup()) {
        xlog("setup failed\n");
        return true;
    }
    gPlat.now_ms = pNowMs;
    gPlat.sleep_ms = pSleepMs;
    gPlat.poll = pPoll;
    gPlat.log = pLog;
    gPlat.halt = pHalt;
    gPlat.alloc = pAlloc;
    gPlat.free = pFree;
    gPlat.dma_alloc = pDmaAlloc;
    gPlat.dma_free = pDmaFree;
    gPlat.dma_map = pDmaMap;
    gPlat.dma_sync = pDmaSync;
    gPlat.fw_get = pFwGet;
    gPlat.now_ns = pNowNs;
    gPlat.boottime_ns = pNowNs;
    gPlat.busy_delay_us = pBusyUs;
    gPlat.preempt_disable = _disable_preemption;
    gPlat.preempt_enable = _enable_preemption;
    gBoard.bar = const_cast<uint8_t *>(gBar.va);
    gBoard.bar_len = kBarLen;
    gBoard.device_id = 0x1107;
    gBoard.msi_cap = kMsiCap;
    gBoard.irq_base = kIrqBase;
    gBoard.cfg_read = bCfgRead;
    gBoard.cfg_write = bCfgWrite;
    gBoard.msi_target = bMsiTarget;
    gBoard.map_phys = bMapPhys;
    gEvents.scan_done = evScanDoneFlag;
    gEvents.connect_done = evConnectDone;
    gEvents.link_lost = evLinkLost;
    gEvents.rx = evRx;
    gEvents.rx_flush = evRxFlush;
    gEvents.rx_packet = evRxPacket;
    gEvents.link_update = x1e_a80211_link_update;
    thread_t th = nullptr;
    if (kernel_thread_start(worker, nullptr, &th) == KERN_SUCCESS) {
        thread_deallocate(th);
    } else {
        xlog("worker thread start failed\n");
    }
    const IOReturn pmRc = x1epower::join(this);
    xlog("IOPower tree join -> %#x (sleep-mode=%u)\n", pmRc, __atomic_load_n(&gWifiSleepMode, __ATOMIC_ACQUIRE));
    return true;
}

void X1EWifi::stop(IOService *provider)
{
    PMstop();
    IOService::stop(provider);
}

IOReturn X1EWifi::setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice)
{
    (void)whatDevice;
    const uint32_t mode = __atomic_load_n(&gWifiSleepMode, __ATOMIC_ACQUIRE);
    if (mode == 0u || __atomic_load_n(&gWifiDriverReady, __ATOMIC_ACQUIRE) == 0u)
        return kIOPMAckImplied;

    X1EPlatformShared *shared = x1ePlatformShared();
    if (powerStateOrdinal == x1epower::kOff) {
        if (__atomic_load_n(&gWifiSuspended, __ATOMIC_ACQUIRE) != 0u)
            return kIOPMAckImplied;
        const uint64_t t0 = pNowMs();
        xlog("setPowerState(kOff): begin (mode=%u)\n", mode);
        // 1. 同步静默 AWDL，切断 P2P/AirDrop 周期帧与动作帧
        x1e_wifi_awdl_sleep_quiesce();
        x1e_wifi_awdl_radio_power(0);
        // 2. 通知 worker 关闭无线电（dev_close 清理所有 VDEV/RX 聚合，根治醒后 WMI -108）
        nw_wifi_power(0);
        wifiWake();
        bool radioStopped = false;
        for (uint32_t waited = 0; waited < 1500u; waited += 10u) {
            nw_wifi_status st = {};
            nw_wifi_status_get(&st);
            if (st.state == NW_STA_OFF) {
                radioStopped = true;
                break;
            }
            IOSleep(10);
        }
        // 3. 模式 2：通过 worker 排队进入 MHI M3（免重载固件，绝不拉低 PERST#）
        bool m3Ok = false;
        if (mode >= 2u) {
            if (radioStopped) {
                /* 连续快速睡眠时留出 30 ms 让固件完成 VDEV/管理帧收尾，再关闭 IRQ 进入 M3 */
                IOSleep(30);
            }
            nw_wifi_m3_request(1);
            wifiWake();
            nw_wifi_m3_info m3 = {};
            for (uint32_t waited = 0; waited < 2500u; waited += 10u) {
                int st = nw_wifi_m3_state(&m3);
                if (st == NW_WIFI_M3_SUSPENDED) {
                    m3Ok = true;
                    break;
                }
                if (st == NW_WIFI_M3_ERROR)
                    break;
                IOSleep(10);
            }
            if (shared) {
                __atomic_store_n(&shared->wifiM3State, m3.state, __ATOMIC_RELEASE);
                __atomic_store_n(&shared->wifiM3Count, m3.entries, __ATOMIC_RELEASE);
                __atomic_store_n(&shared->wifiM3FailCount, m3.fails, __ATOMIC_RELEASE);
            }
            if (!m3Ok) {
                xlog("setPowerState(kOff): MHI M3 enter failed (state=%u err=%d dev=%u pm=%#x), requesting sleep-cancel\n",
                     m3.state, m3.last_err, m3.dev_state, m3.pm_state);
                const IOReturn cr = x1epower::cancelSystemSleep("X1EWifi", "mhi-m3-enter-failed");
                if (cr == kIOReturnSuccess) {
                    __atomic_add_fetch(&gWifiSleepCancelCount, 1u, __ATOMIC_RELAXED);
                    // 立即恢复无线电并放弃停放，交由 IOPMrootDomain 完成取消唤醒
                    nw_wifi_m3_request(0);
                    nw_wifi_power(1);
                    wifiWake();
                    x1e_wifi_awdl_radio_power(1);
                    return kIOPMAckImplied;
                }
                // 若取消窗口关闭，则降级为 mode=1（关射频 + 停放 worker），绝不带异常态挂起
                nw_wifi_m3_request(0);
                wifiWake();
            }
        }
        __atomic_store_n(&gWifiEnteredM3, m3Ok ? 1u : 0u, __ATOMIC_RELEASE);
        // 4. 停放 worker 线程并屏蔽 GIC SPI 141，彻底消除休眠期间的 BAR0 访问与中断干扰
        __atomic_store_n(&gWifiParkRequested, 1u, __ATOMIC_RELEASE);
        wifiWake();
        for (uint32_t waited = 0; waited < 500u; waited += 10u) {
            if (__atomic_load_n(&gWifiWorkerParked, __ATOMIC_ACQUIRE) != 0u)
                break;
            IOSleep(10);
        }
        wifiMaskMsi();
        if (__atomic_load_n(&gMsiAttached, __ATOMIC_ACQUIRE)) {
            (void)armcpu_spi_set_enabled(32u + kWifiMsiSpi, false);
        }
        // Campaign B2: 仅在 MHI M3 成功且 worker 停放、SPI141 屏蔽后才启用 PCIe4 ASPM L1/L1SS（绝不碰 PERST#）
        if (m3Ok) {
            wifiAspmEnterSleep();
        }
        __atomic_store_n(&gWifiSuspended, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gWifiSleepOk, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gWifiLastSleepMs, pNowMs() - t0, __ATOMIC_RELEASE);
        x1epower::markQuiesced(x1epower::kQuiesceWifi, true);
        xlog("setPowerState(kOff): done in %llu ms (radio_off=%d m3=%d parked=%u)\n",
             static_cast<unsigned long long>(__atomic_load_n(&gWifiLastSleepMs, __ATOMIC_RELAXED)),
             radioStopped ? 1 : 0, m3Ok ? 1 : 0,
             __atomic_load_n(&gWifiWorkerParked, __ATOMIC_ACQUIRE));
        return kIOPMAckImplied;
    }

    // kOn: 严格逆序唤醒（解屏 SPI141 -> 解除停放 -> 退 M3 回 M0 -> 开射频 -> 开 AWDL）
    if (__atomic_load_n(&gWifiSuspended, __ATOMIC_ACQUIRE) == 0u)
        return kIOPMAckImplied;
    const uint64_t t0 = pNowMs();
    // Campaign B2: 唤醒第一顺序先恢复 PCIe4 ASPM 寄存器，再解屏 SPI141 并退出 MHI M3
    wifiAspmExitSleep();
    x1epower::markQuiesced(x1epower::kQuiesceWifi, false);
    wifiPostWake(); // normally done already, when the system announced that it wakes
    if (__atomic_load_n(&gMsiAttached, __ATOMIC_ACQUIRE)) {
        if (gDbi.va) {
            const uint32_t stale = gDbi.r32(0x830);
            if (stale) {
                gDbi.w32(0x830, stale);
                __atomic_fetch_or(&gMsiPending, stale, __ATOMIC_RELEASE);
            }
        }
        (void)armcpu_spi_set_enabled(32u + kWifiMsiSpi, true);
    }
    const bool wasM3 = __atomic_exchange_n(&gWifiEnteredM3, 0u, __ATOMIC_ACQ_REL) != 0u;
    __atomic_store_n(&gWifiParkRequested, 0u, __ATOMIC_RELEASE);
    if (wasM3) {
        nw_wifi_m3_request(0);
    }
    wifiWake();
    if (wasM3) {
        nw_wifi_m3_info m3 = {};
        for (uint32_t waited = 0; waited < 2500u; waited += 10u) {
            int st = nw_wifi_m3_state(&m3);
            if (st == NW_WIFI_M3_AWAKE)
                break;
            IOSleep(10);
        }
        if (shared) {
            __atomic_store_n(&shared->wifiM3State, m3.state, __ATOMIC_RELEASE);
            __atomic_store_n(&shared->wifiM3Count, m3.entries, __ATOMIC_RELEASE);
            __atomic_store_n(&shared->wifiM3FailCount, m3.fails, __ATOMIC_RELEASE);
        }
    }
    nw_wifi_power(1);
    wifiWake();
    for (uint32_t waited = 0; waited < 1500u; waited += 10u) {
        nw_wifi_status st = {};
        nw_wifi_status_get(&st);
        if (st.state != NW_STA_OFF)
            break;
        IOSleep(10);
    }
    x1e_wifi_awdl_radio_power(1);
    __atomic_store_n(&gWifiSuspended, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gWifiWakeOk, 1u, __ATOMIC_RELAXED);
    __atomic_store_n(&gWifiLastWakeMs, pNowMs() - t0, __ATOMIC_RELEASE);
    xlog("setPowerState(kOn): done in %llu ms (was_m3=%d)\n",
         static_cast<unsigned long long>(__atomic_load_n(&gWifiLastWakeMs, __ATOMIC_RELAXED)),
         wasM3 ? 1 : 0);
    return kIOPMAckImplied;
}

extern "C" {
kern_return_t x1e_wifi_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
kern_return_t x1e_wifi_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
}
