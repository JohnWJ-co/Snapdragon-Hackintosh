// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EBluetooth: Stage 5 P2.1 (B0 + B1 + B2) — clean-room WCN7850 Bluetooth on GENI UART SE6.
// Boot-args:
//   x1e-bt=0 (default): disabled
//   x1e-bt=1: B0 read-only survey (TLMM, GCC, QUP1/SE6, Apps SMMU stream 0x123)
//   x1e-bt=2: B0 + QUP1/SE6 clocks + GENI FIFO init + internal loopback test
//   x1e-bt=3: B0 + B1 (BT_EN pull-up, 3.2 Mbaud switch, TLV/NVM download, HCI/LE smoke)
//   x1e-bt=4: B0 + B1 + B2 (bluetooth ADT/IOService + /dev/cu.BLTH + GIC RX IRQ + H4 adapter)
//   x1e-bt-baud=<N> (default 3200000), x1e-bt-scan=0|1 (default 1 for mode=3, 0 for mode>=4)
//   x1e-bt-irq=0|1 (default 1), x1e-bt-vsc-shim=0|1 (default 1), x1e-bt-lemask=0|1 (default 1)
//   x1e-bt-madv=0|1 (default 1): LE multi-advertising for bluetoothd on the single legacy advertiser

#ifndef X1E_LAA_PREFIX
#error "X1E_LAA_PREFIX (locally administered MAC prefix, config/machine.env X1E_MAC_PREFIX) must be set"
#endif
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <stdarg.h>
#include <string.h>
#include "../native-display/X1EPlatformShared.h"
#include "../native-display/X1EPowerContract.h"

extern "C" {
#include "X1EGeniUart.h"
#include "X1EQcaBt.h"
#include "X1EBtH4.h"
#include "X1EBtTty.h"
void thread_set_thread_name(thread_t th, const char *name);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router);
IOReturn armcpu_spi_set_enabled(uint32_t intid, bool enabled);
extern volatile uint64_t x1e_bt_h4_pacfix_count;
}

namespace {

static constexpr uint64_t kTlmmPhys     = 0x0F100000ULL;
static constexpr uint64_t kAppsSmmuPhys = 0x15000000ULL;
static constexpr uint32_t kAppsSmmuSize = 0x00100000u;

static constexpr uint32_t kGpioCts      = 56u;
static constexpr uint32_t kGpioRts      = 57u;
static constexpr uint32_t kGpioTx       = 58u;
static constexpr uint32_t kGpioRx       = 59u;
static constexpr uint32_t kGpioBtEn     = 116u;
static constexpr uint32_t kGpioWlanEn   = 117u;
static constexpr uint32_t kGpioWcn3p3   = 214u;

static constexpr size_t kLogRingBytes   = 64 * 1024;
static constexpr size_t kHciRingBytes   = 64 * 1024;
static constexpr size_t kHostPendingMax = 8192;

struct MmioRegion {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;

    bool open(uint64_t phys, uint32_t size, bool writable)
    {
        if (va)
            return true;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
            phys, size, writable ? kIODirectionInOut : kIODirectionIn);
        if (!md)
            return false;
        IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache;
        if (!writable)
            opts |= kIOMapReadOnly;
        map = md->createMappingInTask(kernel_task, 0, opts);
        md->release();
        if (!map)
            return false;
        va = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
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
};

struct AddonEntry {
    char name[48];
    uint64_t off;
    uint64_t size;
};

struct BtState {
    uint32_t mode = 0;
    uint32_t targetBaud = 3200000u;
    uint32_t runScan = 1u;
    uint32_t wantIrq = 1u;
    uint32_t wantVscShim = 1u;
    uint32_t wantLeMask = 1u;
    uint32_t wantCoex = 1u;
    uint32_t wantMadv = 1u;
    int status = 0;          // 0=idle, 1=running, 2=ready, -1=error
    int lastError = 0;
    int loopbackErr = -999;

    MmioRegion gcc, qup1, se6, tlmm;
    IOMemoryMap *addonMap = nullptr;
    const uint8_t *addonPtr = nullptr;
    uint64_t addonLen = 0;
    uint32_t addonCount = 0;

    IOService *radioService = nullptr;
    bool radioPublished = false;

    struct x1e_geni_uart uart{};
    struct x1e_qca_bt_info info{};
    struct x1e_bt_h4 h4{};
    uint8_t localBdaddr[6] = {X1E_LAA_PREFIX, 0x00, 0x03};

    // B2 IRQ & worker wakeup state
    bool irqAttached = false;
    bool irqStormFallback = false;
    uint32_t irqReadback = 0;
    uint64_t irqRouter = ~0ULL;
    uint64_t irqCount = 0;
    uint64_t irqEmpty = 0;
    uint32_t irqConsecEmpty = 0;
    uint64_t irqWindowStartMs = 0;
    uint32_t irqWindowCount = 0;
    uint32_t workerPending = 0;
    uint32_t lastOpenGen = 0;
    // M3/R2: 系统睡眠停放、SE6 独占时钟门控与电源树遥测
    volatile uint32_t sleepMode = 0u;
    volatile uint32_t parkReq = 0u;
    volatile uint32_t workerParked = 0u;
    volatile uint32_t suspended = 0u;
    volatile uint32_t clkGated = 0u;
    volatile uint32_t vote2Sleep = 0u;
    volatile uint32_t cbcrS6Sleep = 0u;
    volatile int32_t  lastClkErr = 0;
    volatile uint64_t sleepOk = 0;
    volatile uint64_t wakeOk = 0;
    volatile uint64_t lastSleepMs = 0;
    volatile uint64_t lastWakeMs = 0;

    // Backpressure staging for host RX frames when /dev/cu.BLTH FIFO is temporarily full
    uint8_t *hostPending = nullptr;   // kHostPendingMax bytes, allocated in start(): static they would not fit the KC
    size_t hostPendingOff = 0;
    size_t hostPendingLen = 0;

    // B0 survey snapshots
    uint32_t gpll0Vote = 0;
    uint32_t vote2Before = 0, vote2After = 0;
    uint32_t qupHwVer = 0, seFwRev = 0, geniIos = 0, hwParam0 = 0, hwParam1 = 0;
    uint32_t smmuSmrMatch = 0xFFFFFFFFu, smmuS2cr = 0;
    int smmuSlot = -1;
} gBt;

char *gLogRing = nullptr;
size_t gLogAt = 0;
bool gLogFull = false;
IOSimpleLock *gLogLock = nullptr;

char *gHciRing = nullptr;
size_t gHciAt = 0;
bool gHciFull = false;
IOSimpleLock *gHciLock = nullptr;
IOSimpleLock *gVscLock = nullptr;

void x1ebt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void x1ebt_log(const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    IOLog("[x1e-bt] %s", line);

    if (!gLogRing || !gLogLock)
        return;
    char stamp[24];
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    snprintf(stamp, sizeof(stamp), "%llu.%03llu ", ns / 1000000000ULL, (ns / 1000000ULL) % 1000ULL);

    IOSimpleLockLock(gLogLock);
    const char *parts[2] = {stamp, line};
    for (const char *part : parts) {
        for (const char *c = part; *c; c++) {
            gLogRing[gLogAt++] = *c;
            if (gLogAt == kLogRingBytes) {
                gLogAt = 0;
                gLogFull = true;
            }
        }
    }
    IOSimpleLockUnlock(gLogLock);
}

void btlogC(void *, const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    x1ebt_log("%s", line);
}

void btHciTrace(void *, const char *line, size_t len)
{
    if (!gHciRing || !gHciLock || !line || !len)
        return;
    IOSimpleLockLock(gHciLock);
    for (size_t i = 0; i < len; i++) {
        gHciRing[gHciAt++] = line[i];
        if (gHciAt == kHciRingBytes) {
            gHciAt = 0;
            gHciFull = true;
        }
    }
    IOSimpleLockUnlock(gHciLock);
}

void btH4LockRules(void *)
{
    if (gVscLock)
        IOSimpleLockLock(gVscLock);
}

void btH4UnlockRules(void *)
{
    if (gVscLock)
        IOSimpleLockUnlock(gVscLock);
}

inline uint32_t rd32(volatile uint32_t *base, uint32_t off)
{
    uint32_t v = base[off / 4u];
    __builtin_arm_dsb(0xf);
    return v;
}

inline void wr32(volatile uint32_t *base, uint32_t off, uint32_t v)
{
    base[off / 4u] = v;
    __builtin_arm_dsb(0xf);
}

uint32_t ioRdSe(void *, uint32_t off) { return rd32(gBt.se6.va, off); }
void ioWrSe(void *, uint32_t off, uint32_t val) { wr32(gBt.se6.va, off, val); }
uint32_t ioRdGcc(void *, uint32_t off) { return rd32(gBt.gcc.va, off); }
void ioWrGcc(void *, uint32_t off, uint32_t val) { wr32(gBt.gcc.va, off, val); }
void ioDelayUs(void *, uint32_t us) { IODelay(us); }
uint64_t ioNowUs(void *)
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / 1000ULL;
}

int btUartWrite(void *, const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    return x1e_geni_uart_write(&gBt.uart, data, len, timeout_ms);
}

size_t btUartRead(void *, uint8_t *out, size_t max_len, uint32_t timeout_ms)
{
    return x1e_geni_uart_read(&gBt.uart, out, max_len, timeout_ms);
}

int btUartSetBaud(void *, uint32_t baud)
{
    return x1e_geni_uart_set_baud(&gBt.uart, baud);
}

void btUartSetFlow(void *, bool hw_flow)
{
    x1e_geni_uart_set_flow(&gBt.uart, hw_flow);
}

void btUartFlushRx(void *)
{
    x1e_geni_uart_flush_rx(&gBt.uart);
}

void btDelayMs(void *, uint32_t ms) { IOSleep(ms); }
uint64_t btNowMs(void *) { return ioNowUs(nullptr) / 1000ULL; }
void *btAlloc(void *, size_t sz) { return IOMallocData(sz); }
void btFree(void *, void *ptr, size_t sz) { IOFreeData(ptr, sz); }

void btRxTraceReset(void *, bool en)
{
    x1e_geni_uart_trace_reset(&gBt.uart, en);
}

void btRxTraceDump(void *, const char *tag)
{
    char hex[3 * 64 + 1];
    size_t pos = 0;
    const uint32_t n = gBt.uart.rx_trace_len < 64u ? gBt.uart.rx_trace_len : 64u;
    for (uint32_t i = 0; i < n && pos + 4 <= sizeof(hex); i++) {
        int w = snprintf(hex + pos, sizeof(hex) - pos, "%02x ", gBt.uart.rx_trace[i]);
        if (w > 0) pos += static_cast<size_t>(w);
    }
    hex[pos] = '\0';
    x1ebt_log("rx_trace[%s] (%u B): %s\n", tag ? tag : "?", n, hex);
}

void wakeWorker()
{
    if (!__atomic_exchange_n(&gBt.workerPending, 1u, __ATOMIC_ACQ_REL))
        thread_wakeup(reinterpret_cast<event_t>(&gBt.workerPending));
}

void btTtyWakeCb(void *)
{
    wakeWorker();
}

void btTtyOpenCb(void *, uint32_t)
{
    wakeWorker();
}

void btCoexNotifyCb(uint32_t)
{
    wakeWorker();
}

void btUartIrq(void *)
{
    uint32_t sIrq = 0, mIrq = 0;
    x1e_geni_uart_isr_mask_and_clear(&gBt.uart, &sIrq, &mIrq);

    __atomic_add_fetch(&gBt.irqCount, 1ULL, __ATOMIC_RELAXED);
    if (sIrq == 0u && mIrq == 0u) {
        __atomic_add_fetch(&gBt.irqEmpty, 1ULL, __ATOMIC_RELAXED);
        if (++gBt.irqConsecEmpty >= 1000u)
            __atomic_store_n(&gBt.irqStormFallback, true, __ATOMIC_RELEASE);
    } else {
        gBt.irqConsecEmpty = 0u;
    }

    uint64_t nowMs = btNowMs(nullptr);
    if (!gBt.irqWindowStartMs || nowMs - gBt.irqWindowStartMs >= 100ULL) {
        gBt.irqWindowStartMs = nowMs;
        gBt.irqWindowCount = 1u;
    } else if (++gBt.irqWindowCount >= 50000u) {
        __atomic_store_n(&gBt.irqStormFallback, true, __ATOMIC_RELEASE);
    }

    wakeWorker();
}

int h4EmitToUart(void *, const uint8_t *data, size_t len)
{
    return x1e_geni_uart_write(&gBt.uart, data, len, 1000u);
}

int h4EmitToHost(void *, const uint8_t *data, size_t len)
{
    if (!data || !len)
        return 0;
    if (!x1e_bt_tty_is_open())
        return 0;

    size_t pushed = 0;
    if (gBt.hostPendingLen == 0u)
        pushed = x1e_bt_tty_rx_push(data, len);

    if (pushed < len) {
        size_t rem = len - pushed;
        if (gBt.hostPendingOff > 0u && gBt.hostPendingLen > 0u) {
            memmove(gBt.hostPending, gBt.hostPending + gBt.hostPendingOff, gBt.hostPendingLen);
            gBt.hostPendingOff = 0u;
        } else if (gBt.hostPendingLen == 0u) {
            gBt.hostPendingOff = 0u;
        }
        size_t space = kHostPendingMax - gBt.hostPendingLen;
        size_t take = rem < space ? rem : space;
        if (take) {
            memcpy(gBt.hostPending + gBt.hostPendingLen, data + pushed, take);
            gBt.hostPendingLen += take;
        }
    }
    return 0;
}

void flushPendingHostRx()
{
    if (gBt.hostPendingLen == 0u)
        return;
    if (!x1e_bt_tty_is_open()) {
        gBt.hostPendingOff = 0u;
        gBt.hostPendingLen = 0u;
        return;
    }
    size_t pushed = x1e_bt_tty_rx_push(gBt.hostPending + gBt.hostPendingOff, gBt.hostPendingLen);
    gBt.hostPendingOff += pushed;
    gBt.hostPendingLen -= pushed;
    if (gBt.hostPendingLen == 0u)
        gBt.hostPendingOff = 0u;
}

bool initAddon()
{
    if (gBt.addonPtr)
        return true;
    IORegistryEntry *mm = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!mm)
        return false;
    OSData *d = OSDynamicCast(OSData, mm->getProperty("GpuAddon"));
    uint64_t r[2] = {0, 0};
    if (d && d->getLength() == 16)
        memcpy(r, d->getBytesNoCopy(), 16);
    mm->release();
    if (!r[0] || r[1] < 24)
        return false;

    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(r[0], r[1], kIODirectionIn);
    if (!md)
        return false;
    gBt.addonMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    md->release();
    if (!gBt.addonMap)
        return false;

    const uint8_t *p = reinterpret_cast<const uint8_t *>(gBt.addonMap->getVirtualAddress());
    uint32_t cnt = 0;
    uint64_t total = 0;
    memcpy(&cnt, p + 12, 4);
    memcpy(&total, p + 16, 8);
    if (memcmp(p, "NGPUADD2X1EW", 12) != 0 || total > r[1] || 24ULL + 64ULL * cnt > total)
        return false;

    gBt.addonPtr = p;
    gBt.addonLen = total;
    gBt.addonCount = cnt;
    return true;
}

int btGetFw(void *, const char *name, const uint8_t **data, size_t *size)
{
    if (!gBt.addonPtr && !initAddon())
        return -ENOENT;
    for (uint32_t i = 0; i < gBt.addonCount; i++) {
        AddonEntry ent{};
        memcpy(&ent, gBt.addonPtr + 24 + i * sizeof(AddonEntry), sizeof(ent));
        ent.name[sizeof(ent.name) - 1] = '\0';
        if (strcmp(ent.name, name) == 0) {
            if (ent.off + ent.size > gBt.addonLen)
                return -EIO;
            *data = gBt.addonPtr + ent.off;
            *size = static_cast<size_t>(ent.size);
            return 0;
        }
    }
    return -ENOENT;
}

void loadChosenBdaddr()
{
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen)
        return;
    OSData *mac = OSDynamicCast(OSData, chosen->getProperty("mac-address-bluetooth0"));
    if (mac && mac->getLength() == 6)
        memcpy(gBt.localBdaddr, mac->getBytesNoCopy(), 6);
    chosen->release();
}

void publishBluetoothService()
{
    loadChosenBdaddr();
    uint32_t encoding = 1u; // H4
    uint32_t speed = gBt.targetBaud;

    IORegistryEntry *dtBt = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
    if (dtBt) {
        dtBt->setProperty("local-mac-address", gBt.localBdaddr, sizeof(gBt.localBdaddr));
        dtBt->setProperty("transport-encoding", &encoding, sizeof(encoding));
        dtBt->setProperty("transport-speed", &speed, sizeof(speed));
        dtBt->release();
    }

    if (gBt.radioService)
        return;

    IOService *radio = new IOService;
    if (!radio || !radio->init()) {
        if (radio)
            radio->release();
        return;
    }
    radio->setName("bluetooth");
    bool ok = radio->setProperty("device_type", "bluetooth") &&
              radio->setProperty("compatible", "qcom,wcn7850-bt") &&
              radio->setProperty("transport-encoding", &encoding, sizeof(encoding)) &&
              radio->setProperty("transport-speed", &speed, sizeof(speed)) &&
              radio->setProperty("local-mac-address", gBt.localBdaddr, sizeof(gBt.localBdaddr)) &&
              radio->setProperty("Built-In", kOSBooleanTrue);
    IOService *platform = IOService::getPlatform();
    if (ok && platform && radio->attach(platform)) {
        gBt.radioService = radio;
        gBt.radioPublished = true;
        radio->registerService();
        x1ebt_log("published bluetooth IOService (H4, %u baud, mac=%02x:%02x:%02x:%02x:%02x:%02x)\n",
                  speed, gBt.localBdaddr[0], gBt.localBdaddr[1], gBt.localBdaddr[2],
                  gBt.localBdaddr[3], gBt.localBdaddr[4], gBt.localBdaddr[5]);
    } else {
        radio->release();
        x1ebt_log("failed to publish bluetooth IOService\n");
    }
}

void tlmmPinWrite(uint32_t gpio, uint32_t cfg, int outVal)
{
    if (gpio == kGpioWlanEn || gpio == kGpioWcn3p3)
        return; // Safety: never touch Wi-Fi / shared 3.3V regulator pins
    if (outVal >= 0)
        wr32(gBt.tlmm.va, gpio * 0x1000u + 4u, outVal ? 2u : 0u);
    wr32(gBt.tlmm.va, gpio * 0x1000u, cfg);
}

void runB0Survey()
{
    static const struct { uint32_t gpio; const char *name; } pins[] = {
        {kGpioCts, "UART14_CTS"}, {kGpioRts, "UART14_RTS"},
        {kGpioTx, "UART14_TX"}, {kGpioRx, "UART14_RX"},
        {kGpioBtEn, "BT_EN"}, {kGpioWlanEn, "WLAN_EN"}, {kGpioWcn3p3, "VREG_WCN_3P3"},
    };
    for (const auto &p : pins) {
        uint32_t cfg = rd32(gBt.tlmm.va, p.gpio * 0x1000u);
        uint32_t io  = rd32(gBt.tlmm.va, p.gpio * 0x1000u + 4u);
        x1ebt_log("B0 TLMM gpio%-3u %-12s cfg=%#06x func=%u oe=%u pull=%u in=%u out=%u\n",
                  p.gpio, p.name, cfg, (cfg >> 2) & 0xFu, (cfg >> 9) & 1u, cfg & 3u, io & 1u, (io >> 1) & 1u);
    }

    gBt.gpll0Vote = rd32(gBt.gcc.va, X1E_GCC_GPLL0_VOTE);
    gBt.vote2Before = rd32(gBt.gcc.va, X1E_GCC_VOTE2);
    x1ebt_log("B0 GCC gpll0_vote=%#x vote2=%#x cbcr(core2x=%#x core=%#x mahb=%#x sahb=%#x s6=%#x) rcgr_s6=%#x\n",
              gBt.gpll0Vote, gBt.vote2Before,
              rd32(gBt.gcc.va, X1E_GCC_CBCR_CORE_2X),
              rd32(gBt.gcc.va, X1E_GCC_CBCR_CORE),
              rd32(gBt.gcc.va, X1E_GCC_CBCR_M_AHB),
              rd32(gBt.gcc.va, X1E_GCC_CBCR_S_AHB),
              rd32(gBt.gcc.va, X1E_GCC_CBCR_S6),
              rd32(gBt.gcc.va, X1E_GCC_RCGR_S6));

    if ((gBt.vote2Before & X1E_GCC_QUP1_SE6_VOTES) == X1E_GCC_QUP1_SE6_VOTES) {
        gBt.qupHwVer = rd32(gBt.qup1.va, 0x4u);
        gBt.seFwRev  = rd32(gBt.se6.va, X1E_GENI_FW_REVISION_RO);
        x1ebt_log("B0 QUP1 hw_ver=%#x SE6 fw_rev=%#x (proto=%u)\n",
                  gBt.qupHwVer, gBt.seFwRev, (gBt.seFwRev >> 8) & 0xFFu);
    } else {
        x1ebt_log("B0 QUP1/SE6 clocks gated at handoff (vote2=%#x)\n", gBt.vote2Before);
    }

    MmioRegion smmu;
    if (smmu.open(kAppsSmmuPhys, kAppsSmmuSize, false)) {
        const uint32_t idr0 = rd32(smmu.va, 0x20u);
        const uint32_t numSmrg = idr0 & 0xFFu;
        for (uint32_t i = 0; i < numSmrg && i < 128u; i++) {
            const uint32_t smr = rd32(smmu.va, 0x800u + i * 4u);
            if (!(smr & (1u << 31)))
                continue;
            const uint32_t id   = smr & 0x7FFFu;
            const uint32_t mask = (smr >> 16) & 0x7FFFu;
            if ((X1E_QUP1_SMMU_STREAM & ~mask) == (id & ~mask)) {
                gBt.smmuSlot = static_cast<int>(i);
                gBt.smmuSmrMatch = smr;
                gBt.smmuS2cr = rd32(smmu.va, 0xC00u + i * 4u);
                break;
            }
        }
        x1ebt_log("B0 AppsSMMU stream %#x: slot=%d smr=%#x s2cr=%#x\n",
                  X1E_QUP1_SMMU_STREAM, gBt.smmuSlot, gBt.smmuSmrMatch, gBt.smmuS2cr);
        smmu.close();
    }
}

void runB2Loop()
{
    x1e_geni_uart_set_rx_irq(&gBt.uart, false);
    x1e_geni_uart_flush_rx(&gBt.uart);

    if (gBt.wantIrq) {
        const IOReturn rc = armcpu_spi_attach(X1E_UART14_INTID, false, btUartIrq, nullptr,
                                              &gBt.irqReadback, &gBt.irqRouter);
        if (rc == kIOReturnSuccess) {
            gBt.irqAttached = true;
            x1ebt_log("B2 GIC INTID %u attached (rb=%#x router=%#llx)\n",
                      X1E_UART14_INTID, gBt.irqReadback, static_cast<unsigned long long>(gBt.irqRouter));
        } else {
            x1ebt_log("B2 GIC INTID %u attach failed rc=%#x -> polling fallback\n",
                      X1E_UART14_INTID, rc);
        }
    }

    struct x1e_bt_h4_ops h4ops = {
        nullptr, h4EmitToUart, h4EmitToHost, btNowMs, btHciTrace, btH4LockRules, btH4UnlockRules
    };
    x1e_bt_h4_init(&gBt.h4, &h4ops, gBt.wantLeMask != 0, gBt.wantVscShim != 0, true);
    x1e_bt_h4_set_coex_enabled(&gBt.h4, gBt.wantCoex != 0);
    x1e_bt_h4_set_madv_enabled(&gBt.h4, gBt.wantMadv != 0);
    gBt.lastOpenGen = x1e_bt_tty_open_gen();

    x1e_bt_tty_set_ready(0, gBt.uart.baud);
    x1ebt_log("B2 /dev/cu.BLTH ready (irq=%u vsc_shim=%u lemask=%u coex=%u)\n",
              gBt.irqAttached ? 1u : 0u, gBt.wantVscShim, gBt.wantLeMask, gBt.wantCoex);

    uint8_t rxChunk[512];
    uint8_t txChunk[512];

    for (;;) {
        if (__atomic_load_n(&gBt.parkReq, __ATOMIC_ACQUIRE) != 0u) {
            /* M3: 系统睡眠期停放蓝牙工作线程，彻底停止触碰 GENI UART MMIO 与 200 ms 定时轮询 */
            x1e_geni_uart_set_rx_irq(&gBt.uart, false);
            __atomic_store_n(&gBt.workerParked, 1u, __ATOMIC_RELEASE);
            while (__atomic_load_n(&gBt.parkReq, __ATOMIC_ACQUIRE) != 0u) {
                assert_wait(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gBt.parkReq)), THREAD_UNINT);
                if (__atomic_load_n(&gBt.parkReq, __ATOMIC_ACQUIRE) == 0u) {
                    clear_wait(current_thread(), THREAD_AWAKENED);
                    break;
                }
                thread_block(THREAD_CONTINUE_NULL);
            }
            __atomic_store_n(&gBt.workerParked, 0u, __ATOMIC_RELEASE);
            continue;
        }

        bool didWork = false;

        if (X1EPlatformShared *shared = x1ePlatformShared()) {
            if (__atomic_load_n(&shared->wifiBtCoexNotifyFn, __ATOMIC_ACQUIRE) != btCoexNotifyCb)
                __atomic_store_n(&shared->wifiBtCoexNotifyFn, btCoexNotifyCb, __ATOMIC_RELEASE);
            const bool coex2g = (gBt.wantCoex != 0u) &&
                                (__atomic_load_n(&shared->wifiBtCoex2gActive, __ATOMIC_ACQUIRE) != 0u);
            if (coex2g != gBt.h4.coex_2g_active)
                x1e_bt_h4_set_coex_2g(&gBt.h4, coex2g);
        }

        uint32_t openGen = x1e_bt_tty_open_gen();
        if (openGen != gBt.lastOpenGen) {
            gBt.lastOpenGen = openGen;
            gBt.hostPendingOff = 0;
            gBt.hostPendingLen = 0;
            x1e_bt_h4_reset(&gBt.h4);
            x1ebt_log("B2 /dev/cu.BLTH reopen gen=%u peer_asleep=%u\n",
                      openGen, gBt.h4.peer_asleep ? 1u : 0u);
        }

        flushPendingHostRx();

        // Always drain hardware RX FIFO and feed H4/IBS state machine even when /dev/cu.BLTH is closed,
        // so WCN7850 WAKE_IND (0xFD) receives WAKE_ACK (0xFC) and never stalls.
        for (;;) {
            bool open = x1e_bt_tty_is_open();
            if (open && (gBt.hostPendingLen > 0u || x1e_bt_tty_rx_space() < 1024u))
                break;
            size_t got = x1e_geni_uart_read_nonblock(&gBt.uart, rxChunk, sizeof(rxChunk));
            if (!got)
                break;
            didWork = true;
            x1e_bt_h4_feed_rx(&gBt.h4, rxChunk, got);
        }

        // Drain host TX FIFO -> H4 adapter -> GENI UART
        for (;;) {
            size_t n = x1e_bt_tty_tx_pop(txChunk, sizeof(txChunk));
            if (!n)
                break;
            didWork = true;
            x1e_bt_h4_feed_tx(&gBt.h4, txChunk, n);
        }

        const uint32_t pollMs = x1e_bt_tty_is_open() ? x1e_bt_h4_poll(&gBt.h4) : 0u;
        flushPendingHostRx();

        if (didWork)
            continue;

        if (gBt.irqAttached && !__atomic_load_n(&gBt.irqStormFallback, __ATOMIC_ACQUIRE)) {
            x1e_geni_uart_set_rx_irq(&gBt.uart, true);
            if (x1e_geni_uart_hw_rx_pending(&gBt.uart) > 0u ||
                x1e_bt_tty_tx_pending() > 0u ||
                __atomic_exchange_n(&gBt.workerPending, 0u, __ATOMIC_ACQ_REL)) {
                x1e_geni_uart_set_rx_irq(&gBt.uart, false);
                continue;
            }
            assert_wait_timeout(reinterpret_cast<event_t>(&gBt.workerPending), THREAD_UNINT,
                                pollMs ? pollMs : 200u, NSEC_PER_MSEC);
            // 严禁在 assert_wait_timeout 与 thread_block 之间调用任何可能拿互斥锁的函数；x1e_bt_tty_tx_pending() 必须无锁。
            if (x1e_geni_uart_hw_rx_pending(&gBt.uart) > 0u ||
                x1e_bt_tty_tx_pending() > 0u ||
                __atomic_exchange_n(&gBt.workerPending, 0u, __ATOMIC_ACQ_REL)) {
                clear_wait(current_thread(), THREAD_AWAKENED);
                x1e_geni_uart_set_rx_irq(&gBt.uart, false);
                continue;
            }
            thread_block(THREAD_CONTINUE_NULL);
            x1e_geni_uart_set_rx_irq(&gBt.uart, false);
            __atomic_store_n(&gBt.workerPending, 0u, __ATOMIC_RELEASE);
        } else {
            IOSleep(x1e_bt_tty_is_open() ? 2u : 50u);
        }
    }
}

void workerThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "x1e-bt");
    gBt.status = 1;

    if (!gBt.gcc.open(X1E_GCC_PHYS, X1E_GCC_SIZE, gBt.mode >= 2) ||
        !gBt.qup1.open(X1E_QUP1_WRAP_PHYS, X1E_QUP1_WRAP_SIZE, false) ||
        !gBt.se6.open(X1E_UART14_PHYS, X1E_UART14_SIZE, gBt.mode >= 2) ||
        !gBt.tlmm.open(kTlmmPhys, 0x100000u, gBt.mode >= 3)) {
        x1ebt_log("failed to map MMIO regions\n");
        gBt.status = -1;
        gBt.lastError = -ENOMEM;
        if (gBt.mode >= 4)
            x1e_bt_tty_set_ready(ENOMEM, gBt.targetBaud);
        return;
    }

    loadChosenBdaddr();
    runB0Survey();

    if (gBt.mode < 2) {
        gBt.status = 2;
        return;
    }

    struct x1e_geni_uart_io uio = {nullptr, ioRdSe, ioWrSe, ioRdGcc, ioWrGcc, ioDelayUs, ioNowUs};
    gBt.uart.io = uio;
    int e = x1e_geni_uart_enable_clocks(&gBt.uart);
    gBt.vote2After = rd32(gBt.gcc.va, X1E_GCC_VOTE2);
    if (e) {
        x1ebt_log("B0/B1 clock enable failed: %d (vote2=%#x)\n", e, gBt.vote2After);
        gBt.status = -1;
        gBt.lastError = e;
        if (gBt.mode >= 4)
            x1e_bt_tty_set_ready(EIO, gBt.targetBaud);
        return;
    }

    gBt.qupHwVer = rd32(gBt.qup1.va, 0x4u);
    gBt.seFwRev  = rd32(gBt.se6.va, X1E_GENI_FW_REVISION_RO);
    gBt.hwParam0 = rd32(gBt.se6.va, X1E_GENI_HW_PARAM_0);
    gBt.hwParam1 = rd32(gBt.se6.va, X1E_GENI_HW_PARAM_1);
    gBt.geniIos  = rd32(gBt.se6.va, X1E_GENI_IOS);
    x1ebt_log("QUP1 hw_ver=%#x SE6 fw_rev=%#x (proto=%u) hw0=%#x hw1=%#x ios=%#x\n",
              gBt.qupHwVer, gBt.seFwRev, (gBt.seFwRev >> 8) & 0xFFu,
              gBt.hwParam0, gBt.hwParam1, gBt.geniIos);

    e = x1e_geni_uart_init(&gBt.uart, &uio, gBt.qupHwVer, 115200u);
    if (e) {
        x1ebt_log("GENI UART init failed: %d\n", e);
        gBt.status = -1;
        gBt.lastError = e;
        if (gBt.mode >= 4)
            x1e_bt_tty_set_ready(EIO, gBt.targetBaud);
        return;
    }

    gBt.loopbackErr = x1e_geni_uart_loopback_test(&gBt.uart);
    x1ebt_log("GENI UART internal loopback 16/16 -> %d\n", gBt.loopbackErr);
    if (gBt.loopbackErr) {
        gBt.status = -1;
        gBt.lastError = gBt.loopbackErr;
        if (gBt.mode >= 4)
            x1e_bt_tty_set_ready(EIO, gBt.targetBaud);
        return;
    }

    if (gBt.mode < 3) {
        gBt.status = 2;
        return;
    }

    (void)initAddon();
    tlmmPinWrite(kGpioBtEn, (7u << 6) | (1u << 9), 0);
    IOSleep(100);

    tlmmPinWrite(kGpioCts, (1u << 2) | 2u, -1); // bus-hold
    tlmmPinWrite(kGpioRts, (1u << 2) | 0u, -1); // no-pull
    tlmmPinWrite(kGpioTx,  (1u << 2) | 0u, -1); // no-pull
    tlmmPinWrite(kGpioRx,  (1u << 2) | 3u, -1); // pull-up

    tlmmPinWrite(kGpioBtEn, (7u << 6) | (1u << 9), 1);
    IOSleep(60);

    x1e_geni_uart_flush_rx(&gBt.uart);
    x1ebt_log("BT_EN raised, GENI_IOS=%#x, starting QCA boot (baud=%u, scan=%u)\n",
              rd32(gBt.se6.va, X1E_GENI_IOS), gBt.targetBaud, gBt.runScan);

    struct x1e_qca_bt_ops btops = {
        nullptr, btUartWrite, btUartRead, btUartSetBaud, btUartSetFlow,
        btUartFlushRx, btDelayMs, btNowMs, btGetFw, btAlloc, btFree, btlogC,
        btRxTraceReset, btRxTraceDump
    };
    e = x1e_qca_bt_boot(&btops, gBt.targetBaud, gBt.localBdaddr, gBt.runScan != 0, &gBt.info);
    gBt.lastError = e;
    gBt.status = e ? -1 : 2;

    x1ebt_log("B1 result=%d hci_ver=%u lmp_ver=%u mfg=%#x bdaddr=%02x:%02x:%02x:%02x:%02x:%02x le_reports=%u unique=%u\n",
              e, gBt.info.hci_version, gBt.info.lmp_version, gBt.info.manufacturer,
              gBt.info.bdaddr[5], gBt.info.bdaddr[4], gBt.info.bdaddr[3],
              gBt.info.bdaddr[2], gBt.info.bdaddr[1], gBt.info.bdaddr[0],
              gBt.info.le_reports, gBt.info.le_unique_count);
    for (uint32_t i = 0; i < gBt.info.le_unique_count; i++) {
        const auto &en = gBt.info.le_entries[i];
        x1ebt_log("  BLE[%u] %02x:%02x:%02x:%02x:%02x:%02x type=%u rssi=%d ext=%u\n",
                  i, en.addr[5], en.addr[4], en.addr[3], en.addr[2], en.addr[1], en.addr[0],
                  en.addr_type, en.rssi, en.extended ? 1u : 0u);
    }

    if (gBt.mode >= 4) {
        if (e) {
            x1e_bt_tty_set_ready(EIO, gBt.targetBaud);
            return;
        }
        runB2Loop();
    }
}

int readRingSysctl(char *ring, size_t ringBytes, size_t *atPtr, bool *fullPtr, IOSimpleLock *lock, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    if (!ring || !lock)
        return ENOENT;
    char *copy = static_cast<char *>(IOMallocData(ringBytes));
    if (!copy)
        return ENOMEM;
    size_t n = 0;
    IOSimpleLockLock(lock);
    size_t at = *atPtr;
    if (*fullPtr) {
        memcpy(copy, ring + at, ringBytes - at);
        n = ringBytes - at;
    }
    memcpy(copy + n, ring, at);
    n += at;
    IOSimpleLockUnlock(lock);
    int e = SYSCTL_OUT(req, copy, n);
    IOFreeData(copy, ringBytes);
    return e;
}

int logSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    return readRingSysctl(gLogRing, kLogRingBytes, &gLogAt, &gLogFull, gLogLock, req);
}

int hciLogSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    return readRingSysctl(gHciRing, kHciRingBytes, &gHciAt, &gHciFull, gHciLock, req);
}

int vscRuleSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char outBuf[1024];
    x1e_bt_h4_format_vsc_rules(&gBt.h4, outBuf, sizeof(outBuf));
    int err = SYSCTL_OUT(req, outBuf, strlen(outBuf) + 1u);
    if (err || !req->newptr)
        return err;

    if (req->newlen == 0 || req->newlen > 127u)
        return EINVAL;
    char cmd[128];
    err = SYSCTL_IN(req, cmd, req->newlen);
    if (err)
        return err;
    cmd[req->newlen] = '\0';
    if (x1e_bt_h4_apply_vsc_cmd(&gBt.h4, cmd) != 0)
        return EINVAL;
    x1ebt_log("B2 vsc_rule updated: %s\n", cmd);
    return 0;
}

int traceDataSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    int val = gBt.h4.trace_data ? 1 : 0;
    int err = SYSCTL_OUT(req, &val, sizeof(val));
    if (err || !req->newptr)
        return err;
    if (req->newlen != sizeof(val))
        return EINVAL;
    err = SYSCTL_IN(req, &val, sizeof(val));
    if (err)
        return err;
    x1e_bt_h4_set_trace_data(&gBt.h4, val != 0);
    x1ebt_log("B3 trace_data=%d\n", val != 0 ? 1 : 0);
    return 0;
}

int statsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    struct x1e_bt_tty_stats ts{};
    x1e_bt_tty_get_stats(&ts);

    char buf[1792];
    int n = snprintf(
        buf, sizeof(buf),
        "mode=%u status=%d err=%d loopback=%d baud=%u radio=%u\n"
        "gcc: gpll0=%#x vote2=%#x->%#x\n"
        "qup1: hw_ver=%#x se6_fw=%#x proto=%u ios=%#x tx_fifo=%u rx_fifo=%u\n"
        "smmu: stream=%#x slot=%d smr=%#x s2cr=%#x\n"
        "uart: tx=%llu rx=%llu ovf=%llu\n"
        "qca: prod=%#x soc=%#x rom=%#x patch=%#x bid=%#x nvm=%s segs=%u/%u\n"
        "hci: ver=%u rev=%#x lmp=%u mfg=%#x sub=%#x bdaddr=%02x:%02x:%02x:%02x:%02x:%02x build=%s\n"
        "le_scan: reports=%u unique=%u hw_err=%u ibs_skip=%u\n"
        "irq: want=%u attached=%u storm_fallback=%u intid=%u rb=%#x count=%llu empty=%llu\n"
        "tty: node=%u open=%u boot=%d gen=%u opens=%llu closes=%llu rx_push=%llu rx_drop=%llu tx_pop=%llu ioctls=%llu unk=%#x\n"
        "h4: tx_cmd=%llu tx_acl=%llu tx_sco=%llu tx_iso=%llu rx_evt=%llu rx_acl=%llu rx_sco=%llu rx_iso=%llu ibs=%llu ibs_tx=%llu/%llu edl_blk=%llu vsc_shim=%llu(last=%#x) lemask=%llu dlc_inj=%llu rand_inj=%llu asleep=%u pacfix=%llu trace_data=%u resync=%llu/%llu coex_en=%u coex_2g=%u clamp=%llu reconf=%llu scan_eff=%u/%u(raw=%u/%u)\n"
        "madv: en=%u on_air=%u inst=%u host=%u cmds=%llu starts=%llu errors=%llu(last=%#x) slow=%u\n",
        gBt.mode, gBt.status, gBt.lastError, gBt.loopbackErr, gBt.uart.baud, gBt.radioPublished ? 1u : 0u,
        gBt.gpll0Vote, gBt.vote2Before, gBt.vote2After,
        gBt.qupHwVer, gBt.seFwRev, (gBt.seFwRev >> 8) & 0xFFu, gBt.geniIos,
        gBt.uart.tx_fifo_words, gBt.uart.rx_fifo_words,
        X1E_QUP1_SMMU_STREAM, gBt.smmuSlot, gBt.smmuSmrMatch, gBt.smmuS2cr,
        gBt.uart.tx_bytes, gBt.uart.rx_bytes, gBt.uart.rx_overflows,
        gBt.info.product_id, gBt.info.soc_id, gBt.info.rom_ver, gBt.info.patch_ver,
        gBt.info.board_id, gBt.info.nvm_name[0] ? gBt.info.nvm_name : "-",
        gBt.info.rampatch_segs, gBt.info.nvm_segs,
        gBt.info.hci_version, gBt.info.hci_revision, gBt.info.lmp_version,
        gBt.info.manufacturer, gBt.info.lmp_subversion,
        gBt.info.bdaddr[5], gBt.info.bdaddr[4], gBt.info.bdaddr[3],
        gBt.info.bdaddr[2], gBt.info.bdaddr[1], gBt.info.bdaddr[0],
        gBt.info.build_info[0] ? gBt.info.build_info : "-",
        gBt.info.le_reports, gBt.info.le_unique_count, gBt.info.hw_errors, gBt.info.ibs_bytes_skipped,
        gBt.wantIrq, gBt.irqAttached ? 1u : 0u, gBt.irqStormFallback ? 1u : 0u,
        X1E_UART14_INTID, gBt.irqReadback,
        __atomic_load_n(&gBt.irqCount, __ATOMIC_RELAXED),
        __atomic_load_n(&gBt.irqEmpty, __ATOMIC_RELAXED),
        ts.node_created ? 1u : 0u, ts.is_open ? 1u : 0u, ts.boot_state, ts.open_gen,
        ts.opens, ts.closes, ts.rx_pushed, ts.rx_dropped, ts.tx_popped, ts.ioctls, ts.last_unknown_ioctl,
        gBt.h4.stats.tx_cmds, gBt.h4.stats.tx_acls, gBt.h4.stats.tx_scos, gBt.h4.stats.tx_isos,
        gBt.h4.stats.rx_evts, gBt.h4.stats.rx_acls, gBt.h4.stats.rx_scos, gBt.h4.stats.rx_isos,
        gBt.h4.stats.ibs_stripped, gBt.h4.stats.ibs_wake_ack_tx, gBt.h4.stats.ibs_wake_ind_tx,
        gBt.h4.stats.edl_blocked, gBt.h4.stats.vsc_shimmed,
        gBt.h4.stats.last_vsc_opcode, gBt.h4.stats.lemask_patched, gBt.h4.stats.le_dlc_injected,
        gBt.h4.stats.rand_addr_injected, gBt.h4.peer_asleep ? 1u : 0u,
        __atomic_load_n(&x1e_bt_h4_pacfix_count, __ATOMIC_RELAXED),
        gBt.h4.trace_data ? 1u : 0u,
        gBt.h4.stats.tx_resyncs, gBt.h4.stats.rx_resyncs,
        gBt.h4.coex_enabled ? 1u : 0u, gBt.h4.coex_2g_active ? 1u : 0u,
        gBt.h4.stats.coex_scan_clamped, gBt.h4.stats.coex_reconfigs,
        gBt.h4.stats.last_scan_int_eff, gBt.h4.stats.last_scan_win_eff,
        gBt.h4.stats.last_scan_int_raw, gBt.h4.stats.last_scan_win_raw,
        gBt.h4.madv_enabled ? 1u : 0u, gBt.h4.madv_on_air ? 1u : 0u, gBt.h4.madv_cur + 1u,
        gBt.h4.madv_host_adv ? 1u : 0u, gBt.h4.stats.madv_cmds, gBt.h4.stats.madv_starts,
        gBt.h4.stats.madv_errors, gBt.h4.stats.madv_last_error, gBt.h4.madv_slow_nonconn ? 1u : 0u);
    if (n < 0)
        n = 0;
    if (static_cast<size_t>(n) > sizeof(buf))
        n = static_cast<int>(sizeof(buf));
    return SYSCTL_OUT(req, buf, static_cast<size_t>(n));
}

int btSleepModeSysctl(struct sysctl_oid *oidp, void *arg1, int arg2, struct sysctl_req *req)
{
    (void)arg1;
    (void)arg2;
    int val = static_cast<int>(__atomic_load_n(&gBt.sleepMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr)
        return err;
    if (val < 0 || val > 2)
        return EINVAL;
    __atomic_store_n(&gBt.sleepMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    return 0;
}

int btSleepStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    char buf[256] = {};
    snprintf(buf, sizeof(buf),
             "mode=%u susp=%u parked=%u irq_att=%u clk_gated=%u vote2_sleep=%#x cbcr_s6_sleep=%#x clk_err=%d sleep_ok=%llu wake_ok=%llu last_sleep_ms=%llu last_wake_ms=%llu",
             __atomic_load_n(&gBt.sleepMode, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gBt.suspended, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gBt.workerParked, __ATOMIC_ACQUIRE),
             gBt.irqAttached ? 1u : 0u,
             __atomic_load_n(&gBt.clkGated, __ATOMIC_ACQUIRE),
             __atomic_load_n(&gBt.vote2Sleep, __ATOMIC_RELAXED),
             __atomic_load_n(&gBt.cbcrS6Sleep, __ATOMIC_RELAXED),
             __atomic_load_n(&gBt.lastClkErr, __ATOMIC_RELAXED),
             static_cast<unsigned long long>(__atomic_load_n(&gBt.sleepOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gBt.wakeOk, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gBt.lastSleepMs, __ATOMIC_RELAXED)),
             static_cast<unsigned long long>(__atomic_load_n(&gBt.lastWakeMs, __ATOMIC_RELAXED)));
    return SYSCTL_OUT(req, buf, strlen(buf) + 1u);
}

} // namespace

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_bt_log, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, logSysctl, "", "X1E Bluetooth driver log");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_bt_hci_log, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, hciLogSysctl, "", "X1E Bluetooth H4/HCI trace log");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_bt_stats, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, statsSysctl, "", "X1E Bluetooth B0/B1/B2 stats");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_bt_vsc_rule, CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, vscRuleSysctl, "A", "X1E Bluetooth H4 VSC rule table");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_bt_trace_data, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, traceDataSysctl, "I", "X1E Bluetooth H4 trace ACL/SCO/ISO frames");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_bt_sleep_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, btSleepModeSysctl, "I", "X1E M3/R2: Bluetooth sleep quiesce mode (0=off, 1=park+mask-irq, 2=+gate-se6-clk)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_bt_sleep_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, btSleepStatsSysctl, "A", "X1E M3: Bluetooth sleep quiesce telemetry");

class X1EBluetooth : public IOService {
    OSDeclareDefaultStructors(X1EBluetooth)
public:
    bool start(IOService *provider) override
    {
        if (!IOService::start(provider))
            return false;

        gLogRing = static_cast<char *>(IOMallocData(kLogRingBytes));
        gLogLock = IOSimpleLockAlloc();
        gHciRing = static_cast<char *>(IOMallocData(kHciRingBytes));
        gHciLock = IOSimpleLockAlloc();
        gVscLock = IOSimpleLockAlloc();
        sysctl_register_oid(&sysctl__debug_x1e_bt_log);
        sysctl_register_oid(&sysctl__debug_x1e_bt_hci_log);
        sysctl_register_oid(&sysctl__debug_x1e_bt_stats);
        sysctl_register_oid(&sysctl__debug_x1e_bt_vsc_rule);
        sysctl_register_oid(&sysctl__debug_x1e_bt_trace_data);
        sysctl_register_oid(&sysctl__debug_x1e_bt_sleep_mode);
        sysctl_register_oid(&sysctl__debug_x1e_bt_sleep_stats);

        uint32_t btSleepMode = x1epower::sleepDefault(2u);
        PE_parse_boot_argn("x1e-bt-sleep-mode", &btSleepMode, sizeof(btSleepMode));
        if (btSleepMode <= 2u) {
            __atomic_store_n(&gBt.sleepMode, btSleepMode, __ATOMIC_RELEASE);
        }

        PE_parse_boot_argn("x1e-bt", &gBt.mode, sizeof(gBt.mode));
        PE_parse_boot_argn("x1e-bt-baud", &gBt.targetBaud, sizeof(gBt.targetBaud));
        PE_parse_boot_argn("x1e-bt-irq", &gBt.wantIrq, sizeof(gBt.wantIrq));
        PE_parse_boot_argn("x1e-bt-vsc-shim", &gBt.wantVscShim, sizeof(gBt.wantVscShim));
        PE_parse_boot_argn("x1e-bt-lemask", &gBt.wantLeMask, sizeof(gBt.wantLeMask));
        PE_parse_boot_argn("x1e-bt-coex", &gBt.wantCoex, sizeof(gBt.wantCoex));
        PE_parse_boot_argn("x1e-bt-madv", &gBt.wantMadv, sizeof(gBt.wantMadv));

        gBt.runScan = (gBt.mode >= 4) ? 0u : 1u;
        PE_parse_boot_argn("x1e-bt-scan", &gBt.runScan, sizeof(gBt.runScan));

        if (gBt.mode == 0) {
            x1ebt_log("disabled (x1e-bt=0)\n");
            return true;
        }
        gBt.hostPending = static_cast<uint8_t *>(IOMallocData(kHostPendingMax));
        if (!gBt.hostPending) {
            x1ebt_log("disabled (no memory)\n");
            return true;
        }

        if (gBt.mode >= 4) {
            publishBluetoothService();
            x1e_bt_tty_init(btTtyWakeCb, btTtyOpenCb, btlogC, nullptr);
        }

        thread_t th = THREAD_NULL;
        if (kernel_thread_start(workerThread, nullptr, &th) == KERN_SUCCESS && th != THREAD_NULL)
            thread_deallocate(th);
        else
            x1ebt_log("failed to start worker thread\n");

        const IOReturn pmRc = x1epower::join(this);
        x1ebt_log("IOPower tree join -> %#x (sleep-mode=%u)\n",
                  pmRc, __atomic_load_n(&gBt.sleepMode, __ATOMIC_ACQUIRE));
        return true;
    }

    void stop(IOService *provider) override
    {
        PMstop();
        IOService::stop(provider);
    }

    IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override
    {
        (void)whatDevice;
        if (__atomic_load_n(&gBt.sleepMode, __ATOMIC_ACQUIRE) == 0u || gBt.mode < 4u)
            return kIOPMAckImplied;

        if (powerStateOrdinal == x1epower::kOff) {
            if (__atomic_load_n(&gBt.suspended, __ATOMIC_ACQUIRE) != 0u)
                return kIOPMAckImplied;
            const uint64_t t0 = btNowMs(nullptr);
            __atomic_store_n(&gBt.parkReq, 1u, __ATOMIC_RELEASE);
            if (!__atomic_exchange_n(&gBt.workerPending, 1u, __ATOMIC_ACQ_REL))
                thread_wakeup(reinterpret_cast<event_t>(&gBt.workerPending));
            for (uint32_t w = 0u; w < 300u; w += 5u) {
                if (__atomic_load_n(&gBt.workerParked, __ATOMIC_ACQUIRE) != 0u)
                    break;
                IOSleep(5);
            }
            if (gBt.irqAttached) {
                (void)armcpu_spi_set_enabled(X1E_UART14_INTID, false);
            }
            const uint32_t smode = __atomic_load_n(&gBt.sleepMode, __ATOMIC_ACQUIRE);
            if (smode >= 2u && gBt.uart.initialized &&
                __atomic_load_n(&gBt.workerParked, __ATOMIC_ACQUIRE) != 0u) {
                uint32_t v2 = 0u, cbcr = 0u;
                const int clkRc = x1e_geni_uart_suspend_clocks(&gBt.uart, &v2, &cbcr);
                __atomic_store_n(&gBt.vote2Sleep, v2, __ATOMIC_RELAXED);
                __atomic_store_n(&gBt.cbcrS6Sleep, cbcr, __ATOMIC_RELAXED);
                __atomic_store_n(&gBt.lastClkErr, clkRc, __ATOMIC_RELAXED);
                if (clkRc == 0)
                    __atomic_store_n(&gBt.clkGated, 1u, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&gBt.suspended, 1u, __ATOMIC_RELEASE);
            __atomic_add_fetch(&gBt.sleepOk, 1ULL, __ATOMIC_RELAXED);
            __atomic_store_n(&gBt.lastSleepMs, btNowMs(nullptr) - t0, __ATOMIC_RELEASE);
            x1epower::markQuiesced(x1epower::kQuiesceBt, true);
            x1ebt_log("setPowerState(kOff): done in %llu ms (parked=%u clk_gated=%u cbcr_s6=%#x)\n",
                      static_cast<unsigned long long>(__atomic_load_n(&gBt.lastSleepMs, __ATOMIC_RELAXED)),
                      __atomic_load_n(&gBt.workerParked, __ATOMIC_ACQUIRE),
                      __atomic_load_n(&gBt.clkGated, __ATOMIC_ACQUIRE),
                      __atomic_load_n(&gBt.cbcrS6Sleep, __ATOMIC_RELAXED));
            return kIOPMAckImplied;
        }

        if (__atomic_load_n(&gBt.suspended, __ATOMIC_ACQUIRE) == 0u)
            return kIOPMAckImplied;
        const uint64_t t0 = btNowMs(nullptr);
        x1epower::markQuiesced(x1epower::kQuiesceBt, false);
        if (__atomic_load_n(&gBt.clkGated, __ATOMIC_ACQUIRE) != 0u) {
            const int clkRc = x1e_geni_uart_resume_clocks(&gBt.uart);
            __atomic_store_n(&gBt.lastClkErr, clkRc, __ATOMIC_RELAXED);
            __atomic_store_n(&gBt.clkGated, 0u, __ATOMIC_RELEASE);
        }
        if (gBt.irqAttached) {
            (void)armcpu_spi_set_enabled(X1E_UART14_INTID, true);
        }
        __atomic_store_n(&gBt.parkReq, 0u, __ATOMIC_RELEASE);
        thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gBt.parkReq)));
        __atomic_store_n(&gBt.suspended, 0u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&gBt.wakeOk, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&gBt.lastWakeMs, btNowMs(nullptr) - t0, __ATOMIC_RELEASE);
        x1ebt_log("setPowerState(kOn): done in %llu ms\n",
                  static_cast<unsigned long long>(__atomic_load_n(&gBt.lastWakeMs, __ATOMIC_RELAXED)));
        return kIOPMAckImplied;
    }
};

OSDefineMetaClassAndStructors(X1EBluetooth, IOService)

extern "C" kern_return_t x1e_bt_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t x1e_bt_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
