// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EUsbXhci: Qualcomm X1E80100 DWC3 xHCI host controller bridge for bare-metal macOS 27.
// Architecture follows PianoXhciHost / PianoUsbHostNub (Copyright (c) 2026 Leo Zhang,
// BSD-2-Clause-Patent):
//   1. X1EUsbManager probes the three Lenovo Yoga Slim 7x DWC3 controllers
//      (0x0A000000, 0x0A600000, 0x0A800000), logs their read-only xHCI + DWC3
//      register state, halts any UEFI-running xHCI cleanly, and publishes an
//      X1EUsbXhciNub for each live Host-mode controller.
//   2. X1EUsbXhciNub provides the 32 KiB xHCI MMIO window (deviceMemory[0]) and a
//      polled-interrupt source (adaptive kernel thread calling the registered primary
//      handler with interrupts disabled) so AppleUSBXHCI runs without needing GIC
//      SPI routing first.
//   3. X1EUsbXhci subclasses AppleUSBXHCI with zero added fields and 3 virtual
//      overrides (desired power = 3, split 32-bit read64, hi-before-lo write64
//      for DWC3's write-64-hi-lo-quirk).

#include <IOKit/usb/IOUSBHostDevice.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/hid/IOHIDInterface.h>
#include <kern/clock.h>
#include <sys/sysctl.h>
#include "X1EUsbTouch.h"
#include "X1EUsbXhciABI.h"
#include "../native-display/X1EPlatformShared.h"
#include "../native-display/X1EPowerContract.h"
#if X1E_USB4_HANDOFF
#include "../native-usb4/X1EUsb4Reservation.h"
#endif
#if X1E_USB4_PORT2
#include "../native-usb4/X1EUsb4ClockSample.h"
#elif X1E_USB4_HANDOFF
#include "../native-usb4/X1EUsb4Lease.h"
#endif
#include "../native-display/X1EBoardPower.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
#include <kern/thread.h>
boolean_t ml_set_interrupts_enabled(boolean_t enable);
}

#include "X1EUsbRx.h"
#include "X1EUsbPoll.h"
#include "X1EUsbClocks.hpp"
#include "X1EUsbPhy.hpp"
#include "X1EUsbSleep.hpp"

namespace {

struct X1EDwc3Desc {
    const char *name;
    IOPhysicalAddress phys;
    uint32_t busNum;
    uint16_t smmuSid;
    uint32_t typecPort;
};

static constexpr X1EDwc3Desc kControllers[] = {
    { "usb-host0", 0x0A000000ULL, 1, 0x14A0u, 2 },
    { "usb-host1", 0x0A600000ULL, 2, 0x1420u, 0 },
    { "usb-host2", 0x0A800000ULL, 3, 0x1460u, 1 },
};
#if X1E_USB4_HANDOFF
// 在创建守护线程和 nub 之前确定，本次启动内不再释放。
static uint32_t gExcludedBus = 0;
static uint32_t gUsb4PortMask = 0;
static bool gBootIdle = false;
#endif
static X1EUsbSleep::MmioDoor gMmioDoor; // shut while the controllers' clocks may be off

static constexpr IOPhysicalAddress kAppsSmmuPhys = 0x15000000ULL;
static constexpr uint32_t kAppsSmmuBytes = 0x100000u; // 1 MiB (qcom,x1e80100-smmu-500)

static constexpr uint32_t kDwc3ProbeBytes = 0x10000u;
static constexpr uint32_t kXhciWindowBytes = 0x8000u;
static constexpr uint32_t kDwc3Gctl = 0xC110u;
static constexpr uint32_t kDwc3Gsnpsid = 0xC120u;
static constexpr uint32_t kDwc3Guctl = 0xC12Cu;
static constexpr uint32_t kDwc3Gusb2PhyCfg = 0xC200u;
static constexpr uint32_t kDwc3Gusb3PipeCtl = 0xC2C0u;

static inline uint32_t mmioRead32(volatile uint32_t *base, uint32_t off)
{
    return base[off / 4u];
}

static inline void mmioWrite32(volatile uint32_t *base, uint32_t off, uint32_t val)
{
    base[off / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void mmioWrite64HiLo(volatile uint32_t *base, uint32_t off, uint64_t val)
{
    base[(off + 4u) / 4u] = static_cast<uint32_t>(val >> 32);
    __asm__ volatile("dsb sy" ::: "memory");
    base[off / 4u] = static_cast<uint32_t>(val & 0xffffffffu);
    __asm__ volatile("dsb sy" ::: "memory");
}

struct XhciTrb {
    uint64_t param;
    uint32_t status;
    uint32_t control;
};
static_assert(sizeof(XhciTrb) == 16, "XhciTrb must be 16 bytes");

// Self-contained raw xHCI probe (HCRST -> No-Op -> Enable Slot -> Address Device -> GET_DESCRIPTOR(18))
// on a connected port to isolate whether 0xe00002ed comes from hardware/PHY/SMMU or AppleUSBXHCI config.
static void runRawXhciProbe(const X1EDwc3Desc &desc)
{
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(desc.phys, kXhciWindowBytes, kIODirectionInOut);
    if (!md) return;
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    md->release();
    if (!map) return;

    volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    uint32_t capLen = mmioRead32(base, 0x00u) & 0xffu;
    uint32_t hcs1 = mmioRead32(base, 0x04u);
    uint32_t hcs2 = mmioRead32(base, 0x08u);
    uint32_t hcc1 = mmioRead32(base, 0x10u);
    uint32_t dbOff = mmioRead32(base, 0x14u) & ~3u;
    uint32_t rtsOff = mmioRead32(base, 0x18u) & ~0x1fu;
    uint32_t maxPorts = (hcs1 >> 24) & 0xffu;
    uint32_t csz = (hcc1 >> 2) & 1u;
    uint32_t ctxSize = csz ? 64u : 32u;
    uint32_t maxScratch = (((hcs2 >> 21) & 0x1fu) << 5) | ((hcs2 >> 27) & 0x1fu);

    IOLog("[x1e-usb-probe] %s: hcs1=%#x hcs2=%#x hcc1=%#x(AC64=%u CSZ=%u) dbOff=%#x rtsOff=%#x scratch=%u\n",
          desc.name, hcs1, hcs2, hcc1, hcc1 & 1u, csz, dbOff, rtsOff, maxScratch);

    // Allocate 64 KiB contiguous DMA pool (non-cacheable? Use normal WB RAM to test SMMU coherency!)
    IOBufferMemoryDescriptor *dma = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
        65536u, 0x0000000FFFFFF000ULL);
    if (!dma) { map->release(); return; }
    uint8_t *v = reinterpret_cast<uint8_t *>(dma->getBytesNoCopy());
    IOPhysicalAddress pa = dma->getPhysicalAddress();
    bzero(v, 65536u);

    // Layout inside 64 KiB DMA pool:
    // +0x0000: DCBAA (4 KiB)
    // +0x1000: Command Ring (4 KiB)
    // +0x2000: Event Ring (4 KiB)
    // +0x3000: ERST (64 B)
    // +0x4000: Output Device Context (4 KiB)
    // +0x5000: Input Context (4 KiB)
    // +0x6000: EP0 Transfer Ring (4 KiB)
    // +0x7000: Data Buffer (4 KiB)
    // +0x8000: Scratchpad Array (4 KiB) + Scratchpad Pages (+0x9000..+0xF000, up to 7 pages)
    uint64_t *dcbaa = reinterpret_cast<uint64_t *>(v + 0x0000);
    XhciTrb *cmdRing = reinterpret_cast<XhciTrb *>(v + 0x1000);
    XhciTrb *evtRing = reinterpret_cast<XhciTrb *>(v + 0x2000);
    uint64_t *erst = reinterpret_cast<uint64_t *>(v + 0x3000);
    uint8_t *inCtx = v + 0x5000;
    XhciTrb *ep0Ring = reinterpret_cast<XhciTrb *>(v + 0x6000);
    uint8_t *dataBuf = v + 0x7000;
    uint64_t *spArr = reinterpret_cast<uint64_t *>(v + 0x8000);

    if (maxScratch > 0 && maxScratch <= 7u) {
        for (uint32_t i = 0; i < maxScratch; i++)
            spArr[i] = pa + 0x9000u + i * 4096u;
        dcbaa[0] = pa + 0x8000u;
    }

    // Halt & HCRST
    mmioWrite32(base, capLen + 0x00u, 0u);
    for (int i = 0; i < 50 && !(mmioRead32(base, capLen + 0x04u) & 1u); i++) IOSleep(1);
    mmioWrite32(base, capLen + 0x00u, 2u); // HCRST
    for (int i = 0; i < 100 && (mmioRead32(base, capLen + 0x00u) & 2u); i++) IOSleep(1);
    for (int i = 0; i < 100 && (mmioRead32(base, capLen + 0x04u) & (1u << 11)); i++) IOSleep(1); // CNR

    // Program CONFIG, DCBAAP, CRCR, ERST
    mmioWrite32(base, capLen + 0x38u, 16u); // MaxSlotsEn = 16
    mmioWrite64HiLo(base, capLen + 0x30u, pa + 0x0000u); // DCBAAP
    mmioWrite64HiLo(base, capLen + 0x18u, (pa + 0x1000u) | 1ULL); // CRCR (RCS=1)

    erst[0] = pa + 0x2000u;
    erst[1] = 64ULL; // 64 TRBs
    uint32_t ir0 = rtsOff + 0x20u;
    mmioWrite32(base, ir0 + 0x08u, 1u); // ERSTSZ = 1
    mmioWrite64HiLo(base, ir0 + 0x18u, pa + 0x2000u); // ERDP
    mmioWrite64HiLo(base, ir0 + 0x10u, pa + 0x3000u); // ERSTBA
    mmioWrite32(base, ir0 + 0x00u, 2u); // IMAN.IE = 1

    // Start controller (RS=1)
    mmioWrite32(base, capLen + 0x00u, 1u);
    for (int i = 0; i < 50 && (mmioRead32(base, capLen + 0x04u) & 1u); i++) IOSleep(1);

    uint32_t cmdIdx = 0, evtIdx = 0, evtCycle = 1;
    auto waitEvent = [&](uint32_t wantType, XhciTrb *out, int timeoutMs) -> bool {
        for (int ms = 0; ms < timeoutMs; ms++) {
            for (int spin = 0; spin < 16; spin++) {
                volatile XhciTrb *e = &evtRing[evtIdx];
                uint32_t ctrl = e->control;
                if ((ctrl & 1u) != evtCycle) break;
                XhciTrb copy = { e->param, e->status, ctrl };
                evtIdx++;
                if (evtIdx >= 64u) { evtIdx = 0; evtCycle ^= 1u; }
                mmioWrite64HiLo(base, ir0 + 0x18u, (pa + 0x2000u + evtIdx * 16u) | (1ULL << 3));
                uint32_t type = (copy.control >> 10) & 0x3fu;
                uint32_t cc = (copy.status >> 24) & 0xffu;
                IOLog("[x1e-usb-probe]   evt type=%u cc=%u slot=%u ep=%u param=%#llx sts=%#x\n",
                      type, cc, (copy.control >> 24) & 0xffu, (copy.control >> 16) & 0x1fu,
                      (unsigned long long)copy.param, copy.status);
                if (type == wantType) { *out = copy; return true; }
            }
            IOSleep(1);
        }
        return false;
    };

    // 1. No-Op Command (type 23)
    cmdRing[cmdIdx++] = { 0, 0, (23u << 10) | 1u };
    __asm__ volatile("dsb sy" ::: "memory");
    mmioWrite32(base, dbOff, 0u);
    XhciTrb ev = {};
    bool ok = waitEvent(33u, &ev, 200);
    IOLog("[x1e-usb-probe] No-Op: %s (cc=%u)\n", ok ? "OK" : "TIMEOUT", (ev.status >> 24) & 0xffu);

    // Wait up to 300 ms for USB3 port to auto-link (PED=1) or USB2 port to appear
    for (int ms = 0; ms < 300; ms += 20) {
        uint32_t p2 = (maxPorts >= 2u) ? mmioRead32(base, capLen + 0x410u) : 0u;
        if ((p2 & 3u) == 3u) break; // CCS=1 && PED=1
        IOSleep(20);
    }

    // Try USB2 port reset on port[1] if CCS=1 && PED=0
    if (maxPorts >= 1u) {
        uint32_t p1 = mmioRead32(base, capLen + 0x400u);
        if ((p1 & 1u) && !(p1 & 2u)) {
            uint32_t rwBits = p1 & 0x0E000200u; // preserve PP, WCE/WDE/WOE
            mmioWrite32(base, capLen + 0x400u, rwBits | (1u << 4)); // PR=1 (Port Reset)
            for (int ms = 0; ms < 200; ms += 5) {
                uint32_t cur = mmioRead32(base, capLen + 0x400u);
                if (cur & 2u) break; // PED=1
                IOSleep(5);
            }
            // Clear PRC (bit 21) W1C
            uint32_t cur = mmioRead32(base, capLen + 0x400u);
            mmioWrite32(base, capLen + 0x400u, (cur & 0x0E000200u) | (1u << 21));
        }
    }

    // Find a connected enabled port (prefer USB3 PED=1, else USB2 PED=1)
    uint32_t targetPort = 0, targetSpeed = 0;
    for (uint32_t p = 1; p <= maxPorts; p++) {
        uint32_t psc = mmioRead32(base, capLen + 0x400u + (p - 1u) * 0x10u);
        IOLog("[x1e-usb-probe] ready port[%u]: PORTSC=%#x (CCS=%u PED=%u SPD=%u PLS=%u)\n",
              p, psc, psc & 1u, (psc >> 1) & 1u, (psc >> 10) & 0xfu, (psc >> 5) & 0xfu);
        if ((psc & 3u) == 3u) {
            targetPort = p;
            targetSpeed = (psc >> 10) & 0xfu;
        }
    }

    if (ok && targetPort > 0) {
        // 2. Enable Slot (type 9)
        cmdRing[cmdIdx++] = { 0, 0, (9u << 10) | 1u };
        __asm__ volatile("dsb sy" ::: "memory");
        mmioWrite32(base, dbOff, 0u);
        if (waitEvent(33u, &ev, 200) && ((ev.status >> 24) & 0xffu) == 1u) {
            uint32_t slotId = (ev.control >> 24) & 0xffu;
            dcbaa[slotId] = pa + 0x4000u;

            // Build Input Context (ICC + Slot + EP0)
            uint32_t *icc = reinterpret_cast<uint32_t *>(inCtx);
            icc[1] = 0x3u; // Add Context Flags: Slot (bit 0) + EP0 (bit 1)
            uint32_t *slotCtx = reinterpret_cast<uint32_t *>(inCtx + ctxSize);
            slotCtx[0] = (1u << 27) | (targetSpeed << 20); // ContextEntries=1, Speed
            slotCtx[1] = (targetPort << 16);               // RootHubPortNumber
            uint32_t *ep0Ctx = reinterpret_cast<uint32_t *>(inCtx + 2u * ctxSize);
            uint32_t mps = (targetSpeed >= 4u) ? 512u : ((targetSpeed == 3u) ? 64u : 8u);
            ep0Ctx[1] = (3u << 1) | (4u << 3) | (mps << 16); // CErr=3, EPType=Control(4), MaxPacketSize
            ep0Ctx[2] = static_cast<uint32_t>((pa + 0x6000u) | 1u); // TR Dequeue Lo + DCS=1
            ep0Ctx[3] = static_cast<uint32_t>((pa + 0x6000u) >> 32);
            ep0Ctx[4] = 8u; // Average TRB Length

            // 3. Address Device (type 11, BSR=0)
            cmdRing[cmdIdx++] = { pa + 0x5000u, 0, (slotId << 24) | (11u << 10) | 1u };
            __asm__ volatile("dsb sy" ::: "memory");
            mmioWrite32(base, dbOff, 0u);
            if (waitEvent(33u, &ev, 1000) && ((ev.status >> 24) & 0xffu) == 1u) {
                // 4. GET_DESCRIPTOR (Device, 18 bytes) on EP0: Setup + Data(IN) + Status(OUT)
                // Setup packet: bmReqType=0x80, bReq=0x06, wValue=0x0100, wIndex=0, wLength=18
                uint64_t setupPkt = 0x0012000001000680ULL;
                ep0Ring[0] = { setupPkt, 8u, (3u << 16) | (2u << 10) | (1u << 6) | 1u }; // Setup Stage (TRT=3 IN, IDT=1)
                ep0Ring[1] = { pa + 0x7000u, 18u, (1u << 16) | (3u << 10) | 1u };        // Data Stage (DIR=IN)
                ep0Ring[2] = { 0, 0, (4u << 10) | (1u << 5) | 1u };                      // Status Stage (DIR=OUT, IOC=1)
                __asm__ volatile("dsb sy" ::: "memory");
                mmioWrite32(base, dbOff + slotId * 4u, 1u); // Ring Doorbell for EP0 (target=1)
                if (waitEvent(32u, &ev, 2000)) {
                    uint32_t cc = (ev.status >> 24) & 0xffu;
                    IOLog("[x1e-usb-probe] GET_DESCRIPTOR: cc=%u bytes=%02x %02x %02x %02x %02x %02x %02x %02x VID:PID=%04x:%04x\n",
                          cc, dataBuf[0], dataBuf[1], dataBuf[2], dataBuf[3], dataBuf[4], dataBuf[5], dataBuf[6], dataBuf[7],
                          (unsigned)(dataBuf[8] | (dataBuf[9] << 8)), (unsigned)(dataBuf[10] | (dataBuf[11] << 8)));
                } else {
                    IOLog("[x1e-usb-probe] GET_DESCRIPTOR: TIMEOUT!\n");
                }
            } else {
                IOLog("[x1e-usb-probe] Address Device failed: cc=%u\n", (ev.status >> 24) & 0xffu);
            }
        }
    }

    // Halt cleanly before handing over to AppleUSBXHCI
    mmioWrite32(base, capLen + 0x00u, 0u);
    for (int i = 0; i < 50 && !(mmioRead32(base, capLen + 0x04u) & 1u); i++) IOSleep(1);
    dma->release();
    map->release();
}

static uint64_t gXhciReads64 = 0;
static uint64_t gXhciWrites64 = 0;
static uint32_t gPortScWrLogCount = 0;
static IOBufferMemoryDescriptor *gSmmuL1Table = nullptr;
static uint32_t gSmmuBank = ~0u;
static uint32_t gSmmuPages = 0;

// Permanent lightweight U3-resume guardian for all 3 X1E80100 DWC3 controllers:
// AppleUSBXHCIPort briefly suspends root ports to U3 (PLS=3) right after Address Device,
// and without Apple Type-C PM resources the port remains stuck in PLS=3.
//   - USB3 (port[2], index 1): write LWS=1, PLS=0 (U0) directly
//   - USB2 (port[1], index 0): write LWS=1, PLS=15 (Resume), wait 20 ms, then LWS=1, PLS=0 (U0)
static void usbU3GuardianThread(void *, wait_result_t)
{
    IOMemoryMap *maps[3] = { nullptr, nullptr, nullptr };
    volatile uint32_t *bases[3] = { nullptr, nullptr, nullptr };
    uint32_t capLens[3] = { 0, 0, 0 };
    uint32_t usb2ResumeCountdown[3] = { 0, 0, 0 };
    X1EUsbSleep::Gate gates[3];
    uint32_t wakeLogs = 0;
    uint32_t passMs = X1EUsbSleep::kResumePassMs;

    for (uint32_t i = 0; i < 3u; i++) {
#if X1E_USB4_HANDOFF
        if (kControllers[i].busNum == gExcludedBus ||
            x1e_usb4::isBusReservedForUsb4(gUsb4PortMask, kControllers[i].busNum)) continue;
#endif
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
            kControllers[i].phys, kXhciWindowBytes, kIODirectionInOut);
        if (!md) continue;
        IOMemoryMap *m = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        md->release();
        if (!m) continue;
        maps[i] = m;
        bases[i] = reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress());
        capLens[i] = mmioRead32(bases[i], 0x00u) & 0xffu;
    }

    for (;;) {
        const auto *shared = x1ePlatformShared();
        const bool sleeping = shared && __atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE);
        if (!gMmioDoor.enter()) {
            passMs = usbPoll::kDoorShutMs;
            IOSleep(passMs);
            continue;
        }
        bool anyConnected = false;
        bool anyResuming = false;
        for (uint32_t i = 0; i < 3u; i++) {
            volatile uint32_t *base = bases[i];
            if (!base || capLens[i] < 0x20u) continue;
            uint32_t cmd = mmioRead32(base, capLens[i] + 0x00u);
            // A USB2 resume already under way is still finished while the gate is closed.
            const bool mayWake = gates[i].allow(sleeping, cmd & 1u, passMs);
            if (!(cmd & 1u)) {
                usb2ResumeCountdown[i] = 0;
                continue; // controller halted / resetting
            }

            // Port 1 (USB2): handle 2-phase Resume (PLS=15 -> 20ms -> PLS=0)
            uint32_t p1Off = capLens[i] + 0x400u;
            uint32_t p1 = mmioRead32(base, p1Off);
            if ((p1 & 1u) != 0u)
                anyConnected = true;
            // Also the pass that ends the countdown: harmless, one more short pause.
            if (usb2ResumeCountdown[i] > 0u)
                anyResuming = true;
            uint32_t p1Pls = (p1 >> 5) & 0xfu;
            if (usb2ResumeCountdown[i] > 0) {
                if (--usb2ResumeCountdown[i] == 0) {
                    if ((p1 & 3u) == 3u && p1Pls == 15u) {
                        uint32_t wr0 = (p1 & 0x0E000200u) | (1u << 16); // LWS=1, PLS=0 (U0)
                        mmioWrite32(base, p1Off, wr0);
                        if (wakeLogs < 24u) {
                            wakeLogs++;
                            IOLog("[x1e-usb] U3-WAKE %s port[1](USB2) -> U0 (after=%#x)\n",
                                  kControllers[i].name, mmioRead32(base, p1Off));
                        }
                    }
                }
            } else if (mayWake && (p1 & 3u) == 3u && p1Pls == 3u) {
                uint32_t wr15 = (p1 & 0x0E000200u) | (1u << 16) | (15u << 5); // LWS=1, PLS=15 (Resume)
                mmioWrite32(base, p1Off, wr15);
                usb2ResumeCountdown[i] = 4u; // 4 * 5ms = 20ms USB2 resume signaling
                anyResuming = true;
                if (wakeLogs < 24u) {
                    wakeLogs++;
                    IOLog("[x1e-usb] U3-WAKE %s port[1](USB2) PLS=3 -> Resume(15)\n", kControllers[i].name);
                }
            }

            // Port 2 (USB3): direct LWS=1, PLS=0 (U0)
            uint32_t p2Off = capLens[i] + 0x410u;
            uint32_t p2 = mmioRead32(base, p2Off);
            if ((p2 & 1u) != 0u)
                anyConnected = true;
            if (mayWake && (p2 & 3u) == 3u && (((p2 >> 5) & 0xfu) == 3u)) {
                uint32_t wr0 = (p2 & 0x0E000200u) | (1u << 16); // LWS=1, PLS=0 (U0)
                mmioWrite32(base, p2Off, wr0);
                if (wakeLogs < 24u) {
                    wakeLogs++;
                    IOLog("[x1e-usb] U3-WAKE %s port[2](USB3) PLS=3 -> U0 (after=%#x)\n",
                          kControllers[i].name, mmioRead32(base, p2Off));
                }
            }
        }
        gMmioDoor.leave();
        passMs = X1EUsbSleep::guardianPassMs(anyConnected, anyResuming);
        IOSleep(passMs);
    }
}

static void cleanCacheRange(const void *addr, size_t len)
{
    uintptr_t p = reinterpret_cast<uintptr_t>(addr) & ~63UL;
    uintptr_t end = reinterpret_cast<uintptr_t>(addr) + len;
    for (; p < end; p += 64u)
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// Configure ONE shared Stage-1 identity-mapped Write-Back Inner-Shareable Context Bank
// on X1E80100 APPS SMMU (0x15000000) and route USB SIDs (0x14a0, 0x1420, 0x1460) to it.
// Architecture follows SmmuIdentity.h (BSD-2-Clause-Patent): AppleUSBXHCI performs no CPU
// cache maintenance, whereas an SMMU bypass bank leaves Qualcomm DWC3 DMA non-coherent.
static bool setupUsbSmmuCoherency(const uint16_t *sids, uint32_t numSids)
{
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(kAppsSmmuPhys, kAppsSmmuBytes, kIODirectionInOut);
    if (!md) {
        IOLog("[x1e-usb] SMMU: IOMemoryDescriptor failed\n");
        return false;
    }
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    md->release();
    if (!map) {
        IOLog("[x1e-usb] SMMU: map 0x15000000 failed\n");
        return false;
    }
    volatile uint32_t *smmu = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    uint32_t scr0 = mmioRead32(smmu, 0x00u);
    uint32_t idr0 = mmioRead32(smmu, 0x20u);
    uint32_t idr1 = mmioRead32(smmu, 0x24u);
    uint32_t idr2 = mmioRead32(smmu, 0x28u);
    uint32_t groups = idr0 & 0xffu;
    uint32_t banks = idr1 & 0xffu;
    uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
    uint32_t pageSize = (idr1 & (1u << 31)) ? 65536u : 4096u;
    IOLog("[x1e-usb] SMMU @ 0x15000000: SCR0=%#x IDR0=%#x IDR1=%#x IDR2=%#x groups=%u banks=%u pages=%u pgSz=%u\n",
          scr0, idr0, idr1, idr2, groups, banks, pages, pageSize);

    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || groups == 0 || groups > 128 || banks < 2 || banks > 128 ||
        (uint64_t)(pages + banks) * pageSize > kAppsSmmuBytes) {
        IOLog("[x1e-usb] SMMU: unsupported geometry, skipping\n");
        map->release();
        return false;
    }

    // Track already-used Context Banks from active SMR/S2CR entries
    uint64_t usedBanks[2] = { 0, 0 };
    for (uint32_t i = 0; i < groups; i++) {
        uint32_t smr = mmioRead32(smmu, 0x800u + 4u * i);
        uint32_t s2cr = mmioRead32(smmu, 0xC00u + 4u * i);
        if (!(smr & 0x80000000u))
            continue;
        if ((s2cr & 0x30000u) == 0u) {
            uint32_t b = s2cr & 0xffu;
            if (b < banks)
                usedBanks[b / 64u] |= (1ULL << (b % 64u));
        }
    }

    // Pick one unused Context Bank scanning downward from banks - 1
    uint32_t bank = ~0u;
    for (int b = (int)banks - 1; b >= 1; b--) {
        if ((usedBanks[b / 64] >> (b % 64)) & 1ULL)
            continue;
        uint32_t cbOff = (pages + (uint32_t)b) * pageSize;
        if (mmioRead32(smmu, cbOff + 0x00u) & 1u) // SCTLR.M already enabled
            continue;
        bank = (uint32_t)b;
        break;
    }
    if (bank == ~0u) {
        IOLog("[x1e-usb] SMMU: no free Context Bank found\n");
        map->release();
        return false;
    }

    // Allocate 4 KiB-aligned Stage-1 L1 page table: 64 x 1 GiB WB-IS blocks covering 0..64 GiB
    if (!gSmmuL1Table) {
        gSmmuL1Table = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous, 4096u, 0x0000000FFFFFF000ULL);
        if (!gSmmuL1Table) {
            IOLog("[x1e-usb] SMMU: L1 page table allocation failed\n");
            map->release();
            return false;
        }
        uint64_t *l1 = reinterpret_cast<uint64_t *>(gSmmuL1Table->getBytesNoCopy());
        bzero(l1, 4096u);
        for (uint64_t gib = 0; gib < 64ULL; gib++) {
            // 1 GiB L1 Block: AttrIndx=0 (MAIR0=0xFF WB-RWA), AP=RW (01), SH=IS (11), AF=1, Block (01) -> 0x741
            l1[gib] = (gib << 30) | 0x741ULL;
        }
        cleanCacheRange(l1, 4096u);
    }
    IOPhysicalAddress tablePa = gSmmuL1Table->getPhysicalAddress();
    uint32_t cbOff = (pages + bank) * pageSize;
    uint32_t asid = bank & 0xffu;

    // Configure Context Bank `bank` for AArch64 Stage-1 36-bit (64 GiB) WB-IS identity mapping
    mmioWrite32(smmu, 0x1800u + 4u * bank, 1u);                // CBA2R: VA64=1
    mmioWrite32(smmu, 0x1000u + 4u * bank, 0x0001F300u);       // CBAR: Stage-1 + S2 bypass
    mmioWrite32(smmu, cbOff + 0x00u, 0u);                      // SCTLR = 0 while configuring
    mmioWrite32(smmu, cbOff + 0x38u, 0x000000FFu);             // MAIR0[0] = 0xFF (Normal Outer/Inner WB-RWA)
    mmioWrite32(smmu, cbOff + 0x3Cu, 0u);                      // MAIR1 = 0
    mmioWrite32(smmu, cbOff + 0x10u, 0x00038001u);             // TCR2: PASIZE=36-bit, AS=1, SEP=111
    mmioWrite32(smmu, cbOff + 0x30u, 0x0080351Cu);             // TCR: T0SZ=28 (64 GiB), WB-RWA, IS, 4K, EPD1=1
    mmioWrite32(smmu, cbOff + 0x20u, (uint32_t)(tablePa & 0xffffffffu));
    mmioWrite32(smmu, cbOff + 0x24u, (uint32_t)(tablePa >> 32) | (asid << 16));
    mmioWrite32(smmu, cbOff + 0x28u, 0u);
    mmioWrite32(smmu, cbOff + 0x2Cu, asid << 16);
    mmioWrite32(smmu, cbOff + 0x34u, 0u);                      // CONTEXTIDR = 0
    mmioWrite32(smmu, cbOff + 0x58u, 0xFFFFFFFFu);             // Clear FSR
    mmioWrite32(smmu, cbOff + 0x618u, 0xFFFFFFFFu);            // TLBIALL
    mmioWrite32(smmu, cbOff + 0x7F0u, 0xFFFFFFFFu);            // TLBSYNC
    for (int i = 0; i < 1000 && (mmioRead32(smmu, cbOff + 0x7F4u) & 1u); i++)
        IODelay(1);
    mmioWrite32(smmu, cbOff + 0x00u, 0x00001027u);             // SCTLR: M=1, TRE=1, AFE=1, CFRE=1
    IOLog("[x1e-usb] SMMU: CB[%u] enabled (tablePa=%#llx SCTLR=%#x FSR=%#x)\n",
          bank, (unsigned long long)tablePa, mmioRead32(smmu, cbOff + 0x00u), mmioRead32(smmu, cbOff + 0x58u));

    // Route each USB SID into CB[bank]
    uint32_t routed = 0;
    for (uint32_t s = 0; s < numSids; s++) {
        uint16_t sid = sids[s];
        uint32_t slot = ~0u;
        uint32_t freeSlot = ~0u;
        for (uint32_t i = 0; i < groups; i++) {
            uint32_t smr = mmioRead32(smmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (freeSlot == ~0u) freeSlot = i;
                continue;
            }
            uint16_t id = (uint16_t)(smr & 0x7fffu);
            uint16_t mask = (uint16_t)((smr >> 16) & 0x7fffu);
            if (((id ^ sid) & (uint16_t)~mask) == 0u) {
                slot = i;
                break;
            }
        }
        if (slot == ~0u) slot = freeSlot;
        if (slot == ~0u) {
            IOLog("[x1e-usb] SMMU: no SMR slot for SID %#x\n", sid);
            continue;
        }
        uint32_t oldSmr = mmioRead32(smmu, 0x800u + 4u * slot);
        uint32_t oldS2cr = mmioRead32(smmu, 0xC00u + 4u * slot);
        mmioWrite32(smmu, 0xC00u + 4u * slot, bank & 0xffu);               // S2CR: TYPE=0 (Translation), CBNDX=bank
        mmioWrite32(smmu, 0x800u + 4u * slot, 0x80000000u | (uint32_t)sid); // SMR: VALID=1, MASK=0, ID=sid
        IOLog("[x1e-usb] SMMU: SID %#x -> slot[%u] CB[%u] (old SMR=%#x S2CR=%#x -> new SMR=%#x S2CR=%#x)\n",
              sid, slot, bank, oldSmr, oldS2cr,
              mmioRead32(smmu, 0x800u + 4u * slot), mmioRead32(smmu, 0xC00u + 4u * slot));
        routed++;
    }

    // Global TLB invalidate after SMR/S2CR updates (ARM SMMUv2 GR0: 0x68=TLBIALLNSNH, 0x70=TLBGSYNC, 0x74=TLBGSTATUS)
    mmioWrite32(smmu, 0x68u, 0xFFFFFFFFu); // TLBIALLNSNH
    mmioWrite32(smmu, 0x70u, 0xFFFFFFFFu); // TLBGSYNC
    for (int i = 0; i < 1000 && (mmioRead32(smmu, 0x74u) & 1u); i++)
        IODelay(1);

    gSmmuBank = bank;
    gSmmuPages = pages;
    map->release();
    return routed > 0;
}

} // namespace


// Sleep gating of the DWC3 hosts, see X1EUsbSleep::SleepMode. 0 leaves them as AppleUSBXHCI suspended them.
static volatile uint32_t gUsbSleepMode = 0u;
static volatile uint32_t gUsbSleepActive = 0u;
static volatile uint64_t gUsbSleepEntries = 0ULL;
static volatile uint64_t gUsbWakeEntries = 0ULL;
static volatile uint32_t gUsbKeptPorts = 0u;    // Type-C ports left alone at the last sleep
static volatile uint32_t gUsbAttachedPorts = 0u; // Type-C ports that had a device at the last sleep
static volatile uint32_t gUsbDoorBusy = 0u;     // sleeps that left USB alone because a thread did not leave
static volatile uint32_t gUsbContextLost = 0u;  // controllers that came back without their registers
static bool gUsbSleepSysctlsRegistered = false;
static x1e_board_pwr::Dwc3SleepSave gDwc3SleepSave[3] = {};
static X1EUsbSleep::ClockSave gUsbClockSave = {};
static X1EUsbSleep::DomainSave gUsbDomainSave = {};
static x1e_usb4::QmpSnapshot *gUsbPhySave = nullptr;    // three, allocated at the first use
static volatile uint32_t *gUsbPhyRegs[3] = {};          // mapped once, like gUsbGcc
static X1EUsbSleep::PhyResult gUsbPhyResult[3] = {};
static volatile uint32_t *gUsbGcc = nullptr;    // mapped once: waking up must not depend on a new mapping

static uint32_t x1eUsbMmioRd32(void *ctx, uint32_t off)
{
    volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(ctx);
    return mmioRead32(base, off);
}

static void x1eUsbMmioWr32(void *ctx, uint32_t off, uint32_t val)
{
    volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(ctx);
    mmioWrite32(base, off, val);
}

static void x1eUsbDelayUs(void *, uint32_t us)
{
    IODelay(us);
}

static volatile uint32_t *x1eUsbMap(IOPhysicalAddress phys, uint32_t bytes, IOMemoryMap *&map)
{
    map = nullptr;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, bytes, kIODirectionInOut);
    if (!md) return nullptr;
    map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    md->release();
    return map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
}

static x1e_board_pwr::MmioBus x1eUsbBus(volatile uint32_t *base)
{
    return { const_cast<uint32_t *>(base), x1eUsbMmioRd32, x1eUsbMmioWr32, x1eUsbDelayUs };
}

struct X1EUsbPhyBus {
    volatile uint32_t *phy, *gcc;
    uint32_t phyRd(uint32_t off) { return mmioRead32(phy, off); }
    void phyWr(uint32_t off, uint32_t v) { mmioWrite32(phy, off, v); }
    uint32_t gccRd(uint32_t off) { return mmioRead32(gcc, off); }
    void gccWr(uint32_t off, uint32_t v) { mmioWrite32(gcc, off, v); }
    void udelay(uint32_t us) { IODelay(us); }
};

// Copies the PHYs of the empty ports whose domain is in `want`. Returns `want` without the ones that could not be copied.
static uint32_t x1eUsbSavePhys(uint32_t want, const X1EUsbSleep::PortUse (&use)[3])
{
    if (!gUsbPhySave)
        gUsbPhySave = static_cast<x1e_usb4::QmpSnapshot *>(IOMallocData(3u * sizeof(*gUsbPhySave)));
    for (unsigned p = 0; p < 3u; ++p) {
        const X1EUsbSleep::Phy &phy = X1EUsbSleep::kPhys[p];
        gUsbPhyResult[p] = { -1, false };
        if (!(want & (1u << phy.domain)))
            continue;
        IOMemoryMap *map = nullptr; // never released
        if (gUsbPhySave && !gUsbPhyRegs[p])
            gUsbPhyRegs[p] = x1eUsbMap(phy.phys, x1e_usb4::kQmpSize, map);
        X1EUsbPhyBus bus = { gUsbPhyRegs[p], gUsbGcc };
        if (use[p] != X1EUsbSleep::PortUse::Idle || !gUsbPhySave || !gUsbPhyRegs[p] || !X1EUsbSleep::savePhy(bus, gUsbPhySave[p]))
            want &= ~(1u << phy.domain);
    }
    return want;
}

// Both run from the platform sleep actions: AppleUSBXHCI has suspended every controller before the first and resumes them only
// after the second, so nothing but the polling threads can touch the registers in between.
static void x1eUsbPreSleep()
{
    using X1EUsbSleep::PortUse;
    X1EPlatformShared *sh = x1ePlatformShared();
    if (!sh) return;
    const uint32_t mode = __atomic_load_n(&gUsbSleepMode, __ATOMIC_ACQUIRE);
    if (mode == X1EUsbSleep::kModeOff)
        return;
    if (!gMmioDoor.shutFor(100u, [] { IOSleep(1); })) {
        __atomic_add_fetch(&gUsbDoorBusy, 1u, __ATOMIC_RELAXED);
        IOLog("[x1e-usb] PreSleep: a polling thread is still busy, USB stays as it is\n");
        return;
    }
    __atomic_store_n(&gUsbSleepActive, 1u, __ATOMIC_RELEASE);
    gUsbClockSave = {};
    gUsbDomainSave = {};

    PortUse use[3] = { PortUse::Foreign, PortUse::Foreign, PortUse::Foreign }; // by Type-C port
    uint32_t kept = 0u, attached = 0u;
    for (uint32_t i = 0u; i < 3u; ++i) {
        const X1EDwc3Desc &desc = kControllers[i];
        const uint32_t portBit = 1u << desc.typecPort;
        gDwc3SleepSave[i] = {};
        kept |= portBit;
#if X1E_USB4_HANDOFF
        if (desc.busNum == gExcludedBus || x1e_usb4::isBusReservedForUsb4(gUsb4PortMask, desc.busNum))
            continue;
#endif
        IOMemoryMap *map = nullptr;
        if (volatile uint32_t *base = x1eUsbMap(desc.phys, kDwc3ProbeBytes, map)) {
            const uint32_t capLen = mmioRead32(base, 0x00u) & 0xFFu;
            const uint32_t maxPorts = (mmioRead32(base, 0x04u) >> 24) & 0xFFu;
            uint32_t portsc[16] = {};
            PortUse &u = use[desc.typecPort];
            if (capLen >= 0x20u && maxPorts > 0u && maxPorts <= 16u) {
                for (uint32_t p = 0u; p < maxPorts; ++p)
                    portsc[p] = mmioRead32(base, capLen + 0x400u + p * 0x10u);
                u = X1EUsbSleep::portUse(mmioRead32(base, capLen), portsc, maxPorts);
            }
            if (u == PortUse::Attached)
                attached |= portBit;
            if (u == PortUse::Idle || (u == PortUse::Attached && mode >= X1EUsbSleep::kModeAttachedClocks)) {
                x1e_board_pwr::dwc3EnterSleep(x1eUsbBus(base), mode, u == PortUse::Attached, gDwc3SleepSave[i]);
                kept &= ~portBit;
            }
        }
        OSSafeReleaseNULL(map);
    }
    if (mode >= X1EUsbSleep::kModeIdleClocks) {
        IOMemoryMap *map = nullptr; // never released
        if (!gUsbGcc)
            gUsbGcc = x1eUsbMap(x1e_board_pwr::kGccPhysBase, x1e_board_pwr::kGccPhysSize, map);
        IOSleep(6); // the USB2 PHYs take a few milliseconds to suspend and need the clocks for it
        const uint32_t stop = X1EUsbSleep::clocksToStop(mode, use, __atomic_load_n(&sh->usbPhyDrivesDisplay, __ATOMIC_ACQUIRE));
        if (gUsbGcc) {
            const uint32_t want = mode >= X1EUsbSleep::kModeSharedClocks ? x1eUsbSavePhys((1u << X1EUsbSleep::kDomainCount) - 1u, use) : 0u;
            X1EUsbSleep::stopClocks(x1eUsbBus(gUsbGcc), stop, gUsbClockSave);
            const uint32_t cut = X1EUsbSleep::domainsToCut(want, use, gUsbClockSave);
            if (cut)
                X1EUsbSleep::cutDomains(x1eUsbBus(gUsbGcc), cut, gUsbDomainSave);
        }
    }
    __atomic_store_n(&gUsbKeptPorts, kept, __ATOMIC_RELEASE);
    __atomic_store_n(&gUsbAttachedPorts, attached, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gUsbSleepEntries, 1ULL, __ATOMIC_RELAXED);
    __atomic_fetch_or(&sh->sleepQuiesceMask, 1u << 4, __ATOMIC_RELEASE);
    IOLog("[x1e-usb] PreSleep: mode=%u, ports attached=%#x left alone=%#x, clocks running=%#x stopped=%#x late=%#x\n",
          mode, attached, kept, gUsbClockSave.running, gUsbClockSave.stopped, gUsbClockSave.timeouts);
}

static void x1eUsbPostWake()
{
    if (!__atomic_load_n(&gUsbSleepActive, __ATOMIC_ACQUIRE))
        return;
    if (gUsbGcc) {
        X1EUsbSleep::restoreDomains(x1eUsbBus(gUsbGcc), gUsbDomainSave);
        X1EUsbSleep::startClocks(x1eUsbBus(gUsbGcc), gUsbClockSave);
        for (unsigned p = 0; p < 3u; ++p) {
            if (gUsbDomainSave.off & ~gUsbDomainSave.timeouts & (1u << X1EUsbSleep::kPhys[p].domain)) {
                X1EUsbPhyBus bus = { gUsbPhyRegs[p], gUsbGcc };
                gUsbPhyResult[p] = X1EUsbSleep::restorePhy(bus, X1EUsbSleep::kPhys[p], gUsbPhySave[p]);
            }
        }
    }
    uint32_t restored = 0u, lost = 0u;
    for (int i = 2; i >= 0; --i) {
        if (!gDwc3SleepSave[i].saved)
            continue;
        IOMemoryMap *map = nullptr;
        if (volatile uint32_t *base = x1eUsbMap(kControllers[i].phys, kDwc3ProbeBytes, map)) {
            const uint32_t portBit = 1u << kControllers[i].typecPort;
            if (!x1e_board_pwr::dwc3ExitSleep(x1eUsbBus(base), gDwc3SleepSave[i])) {
                lost |= portBit;
                __atomic_add_fetch(&gUsbContextLost, 1u, __ATOMIC_RELAXED);
            }
            restored |= portBit;
        }
        OSSafeReleaseNULL(map);
    }
    if (X1EPlatformShared *sh = x1ePlatformShared())
        __atomic_fetch_and(&sh->sleepQuiesceMask, ~(1u << 4), __ATOMIC_RELEASE);
    __atomic_store_n(&gUsbSleepActive, 0u, __ATOMIC_RELEASE);
    __atomic_add_fetch(&gUsbWakeEntries, 1ULL, __ATOMIC_RELAXED);
    gMmioDoor.open();
    IOLog("[x1e-usb] PostWake: ports restored=%#x, registers lost=%#x, clocks late=%#x\n",
          restored, lost, gUsbClockSave.timeouts);
}

static int x1eUsbSleepModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(__atomic_load_n(&gUsbSleepMode, __ATOMIC_ACQUIRE));
    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr)
        return err;
    if (val < 0 || val > static_cast<int>(X1EUsbSleep::kModeMax))
        return EINVAL;
    __atomic_store_n(&gUsbSleepMode, static_cast<uint32_t>(val), __ATOMIC_RELEASE);
    IOLog("[x1e-usb] debug.x1e_usb_sleep_mode -> %d\n", val);
    return 0;
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb_sleep_mode,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eUsbSleepModeSysctl, "I",
                  "X1E: USB during system sleep (0=off, 1-2=suspend the PHYs of empty ports, 3=+their clocks, "
                  "4=+controller clocks of ports in use, 5=+interconnect clocks and unused power domains, 6=+PHY clocks of ports in use)");

static int x1eUsbSleepStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    char buf[384];
    int n = snprintf(
        buf, sizeof(buf),
        "mode=%u active=%u sleep_ok=%llu wake_ok=%llu kept_ports=%#x attached=%#x door_busy=%u ctx_lost=%u "
        "clk(on=%#x off=%#x late=%#x) dom(off=%#x late=%#x) phy(%d%s %d%s %d%s) c0(gctl=%#x,p2=%#x,p3=%#x)",
        __atomic_load_n(&gUsbSleepMode, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gUsbSleepActive, __ATOMIC_ACQUIRE),
        static_cast<unsigned long long>(__atomic_load_n(&gUsbSleepEntries, __ATOMIC_RELAXED)),
        static_cast<unsigned long long>(__atomic_load_n(&gUsbWakeEntries, __ATOMIC_RELAXED)),
        __atomic_load_n(&gUsbKeptPorts, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gUsbAttachedPorts, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gUsbDoorBusy, __ATOMIC_RELAXED),
        __atomic_load_n(&gUsbContextLost, __ATOMIC_RELAXED),
        gUsbClockSave.running, gUsbClockSave.stopped, gUsbClockSave.timeouts, gUsbDomainSave.off, gUsbDomainSave.timeouts,
        gUsbPhyResult[0].wrote, gUsbPhyResult[0].ready ? "+" : "-", gUsbPhyResult[1].wrote, gUsbPhyResult[1].ready ? "+" : "-",
        gUsbPhyResult[2].wrote, gUsbPhyResult[2].ready ? "+" : "-",
        gDwc3SleepSave[0].origGctl, gDwc3SleepSave[0].origPhy2, gDwc3SleepSave[0].origPipe3);
    if (n < 0)
        return EIO;
    size_t outLen = static_cast<size_t>(n) < sizeof(buf) ? static_cast<size_t>(n) + 1u : sizeof(buf);
    return SYSCTL_OUT(req, buf, outLen);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb_sleep_stats,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, x1eUsbSleepStatsSysctl, "A",
                  "X1E Campaign B1: DWC3 sleep clock/PHY gating telemetry");

// ---------------------------------------------------------------------------
// X1EUsbXhciNub: minimal IOService provider for AppleUSBXHCI
// ---------------------------------------------------------------------------
class X1EUsbXhciNub : public IOService {
    OSDeclareDefaultStructors(X1EUsbXhciNub)

public:
    bool initWithController(const X1EDwc3Desc &desc);
    void free() override;

    IOReturn getInterruptType(int source, int *interruptType) override;
    IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon) override;
    IOReturn unregisterInterrupt(int source) override;
    IOReturn enableInterrupt(int source) override;
    IOReturn disableInterrupt(int source) override;

private:
    static void pollThreadEntry(void *arg, wait_result_t);
    void pollLoop();

    static constexpr int kMaxIrqSources = 4;
    struct IrqSlot {
        OSObject *target = nullptr;
        IOInterruptAction handler = nullptr;
        void *refCon = nullptr;
        volatile uint32_t enabled = 0;
    };
    IrqSlot fIrq[kMaxIrqSources];
    volatile uint32_t fStopping = 0;
    volatile uint32_t fThreadRunning = 0;
    uint32_t fBusNum = 0;
    IOPhysicalAddress fPhys = 0;
};
OSDefineMetaClassAndStructors(X1EUsbXhciNub, IOService)

bool X1EUsbXhciNub::initWithController(const X1EDwc3Desc &desc)
{
    if (!IOService::init())
        return false;
    fBusNum = desc.busNum;
    fPhys = desc.phys;
    IODeviceMemory *mem = IODeviceMemory::withRange(desc.phys, kXhciWindowBytes);
    if (!mem)
        return false;
    const OSObject *obj = mem;
    OSArray *arr = OSArray::withObjects(&obj, 1);
    mem->release();
    if (!arr)
        return false;
    setDeviceMemory(arr);
    arr->release();

    setName(desc.name);
    OSData *busData = OSData::withBytes(&desc.busNum, sizeof(desc.busNum));
    if (busData) {
        setProperty("bus-number", busData);
        busData->release();
    }
    setProperty("x1e-dwc3-phys", desc.phys, 64);
    uint8_t builtIn = 1;
    setProperty("built-in", &builtIn, sizeof(builtIn));
    return true;
}

void X1EUsbXhciNub::free()
{
    __atomic_store_n(&fStopping, 1u, __ATOMIC_RELEASE);
    for (int s = 0; s < kMaxIrqSources; s++)
        __atomic_store_n(&fIrq[s].enabled, 0u, __ATOMIC_RELEASE);
    for (int i = 0; i < 200 && __atomic_load_n(&fThreadRunning, __ATOMIC_ACQUIRE); i++)
        IOSleep(1);
    IOService::free();
}

IOReturn X1EUsbXhciNub::getInterruptType(int source, int *interruptType)
{
    // Expose 3 PCI-Messaged (MSI) edge-triggered interrupt sources (IR[0]=primary, IR[1]=io, IR[2]=isoch)
    // so AppleUSBXHCI binds ioFilterInterrupt/ioInterrupt directly to source 1 instead of stalling IR[1]
    // until the 2.048 s MFINDEX Wrap event fires on IR[0].
    if (source < 0 || source >= 3 || !interruptType)
        return kIOReturnNoInterrupt;
    *interruptType = 0x00010000; // kIOInterruptTypePCIMessaged | kIOInterruptTypeEdge
    return kIOReturnSuccess;
}

IOReturn X1EUsbXhciNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon)
{
    if (source < 0 || source >= 3 || !handler)
        return kIOReturnNoInterrupt;
    if (fIrq[source].handler)
        return kIOReturnNoResources;
    fIrq[source].target = target;
    fIrq[source].refCon = refCon;
    __atomic_store_n(&fIrq[source].enabled, 0u, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    fIrq[source].handler = handler;

    if (!__atomic_load_n(&fThreadRunning, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&fStopping, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&fThreadRunning, 1u, __ATOMIC_RELEASE);
        retain();
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(pollThreadEntry, this, &th) == KERN_SUCCESS) {
            thread_deallocate(th);
        } else {
            __atomic_store_n(&fThreadRunning, 0u, __ATOMIC_RELEASE);
            release();
            fIrq[source].handler = nullptr;
            return kIOReturnNoResources;
        }
    }
    IOLog("[x1e-usb] %s: interrupt %d registered (MSI 1 ms polled)\n", getName(), source);
    return kIOReturnSuccess;
}

IOReturn X1EUsbXhciNub::unregisterInterrupt(int source)
{
    if (source < 0 || source >= kMaxIrqSources)
        return kIOReturnNoInterrupt;
    __atomic_store_n(&fIrq[source].enabled, 0u, __ATOMIC_RELEASE);
    fIrq[source].handler = nullptr;
    fIrq[source].target = nullptr;
    fIrq[source].refCon = nullptr;
    return kIOReturnSuccess;
}

IOReturn X1EUsbXhciNub::enableInterrupt(int source)
{
    if (source < 0 || source >= kMaxIrqSources || !fIrq[source].handler)
        return kIOReturnNoInterrupt;
    __atomic_store_n(&fIrq[source].enabled, 1u, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

IOReturn X1EUsbXhciNub::disableInterrupt(int source)
{
    if (source < 0 || source >= kMaxIrqSources)
        return kIOReturnNoInterrupt;
    __atomic_store_n(&fIrq[source].enabled, 0u, __ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

void X1EUsbXhciNub::pollThreadEntry(void *arg, wait_result_t)
{
    X1EUsbXhciNub *self = static_cast<X1EUsbXhciNub *>(arg);
    self->pollLoop();
    __atomic_store_n(&self->fThreadRunning, 0u, __ATOMIC_RELEASE);
    self->release();
}

void X1EUsbXhciNub::pollLoop()
{
    IOMemoryMap *map = nullptr;
    volatile uint32_t *base = nullptr;
    uint32_t capLen = 0;
    uint32_t maxPorts = 0;
    uint32_t rtsOff = 0;
    auto *rx = usbRx::lookup(fBusNum, fPhys);
    bool observeRx = rx && __atomic_load_n(&rx->state, __ATOMIC_ACQUIRE) == 8u;
    if (fPhys) {
        if (IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(fPhys,
                observeRx ? kDwc3ProbeBytes : kXhciWindowBytes, kIODirectionInOut)) {
            map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
            md->release();
            if (map) {
                base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
                capLen = mmioRead32(base, 0x00u) & 0xffu;
                maxPorts = (mmioRead32(base, 0x04u) >> 24) & 0xffu;
                if (maxPorts > 8u) maxPorts = 8u;
                rtsOff = mmioRead32(base, 0x18u) & ~0x1fu;
            }
        }
    }

    usbPoll::Window pollWindow{};
    const bool pollCapable = rx && base && rtsOff >= 0x20u &&
                             rtsOff <= kXhciWindowBytes - 0x80u;
    while (!__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
        bool deliveredPendingIo = false;
        bool anyIrqFired = false;
        if (!gMmioDoor.enter()) {
            IOSleep(usbPoll::kDoorShutMs);
            continue;
        }
        for (int s = 0; s < 3; s++) {
            if (__atomic_load_n(&fIrq[s].enabled, __ATOMIC_ACQUIRE) && fIrq[s].handler) {
                bool fire = true;
                bool pendingIo = false;
                if (base && rtsOff >= 0x20u && rtsOff <= kXhciWindowBytes - 0x80u) {
                    uint32_t irBase = rtsOff + 0x20u + static_cast<uint32_t>(s) * 0x20u;
                    uint32_t iman = mmioRead32(base, irBase + 0x00u);
                    uint32_t erdpLo = mmioRead32(base, irBase + 0x18u);
                    if ((iman & 1u) || (erdpLo & 8u)) {
                        if (observeRx && s == 1 && (mmioRead32(base, 0x20u) & 1u) &&
                            !(mmioRead32(base, 0x24u) & 1u)) {
                            __atomic_store_n(&rx->live, mmioRead32(base, 0xc10cu), __ATOMIC_RELEASE);
                            observeRx = false;
                        }
                        pendingIo = (s == 1) && (iman & 1u);
                        if (iman & 1u)
                            mmioWrite32(base, irBase + 0x00u, iman | 1u); // W1C IMAN.IP before MSI delivery
                        fire = true;
                    } else {
                        fire = false;
                    }
                }
                if (fire) {
                    anyIrqFired = true;
                    IOInterruptAction fn = fIrq[s].handler;
                    OSObject *tgt = fIrq[s].target;
                    void *ref = fIrq[s].refCon;
                    if (fn) {
                        boolean_t prev = ml_set_interrupts_enabled(FALSE);
                        fn(tgt, ref, this, s);
                        ml_set_interrupts_enabled(prev);
                        if (pendingIo) deliveredPendingIo = true;
                    }
                }
            }
        }
        // Read before leaving the door: the clocks behind these registers may go off right after it.
        bool hasConnectedPort = true;
        if (base && capLen >= 0x20u && capLen <= 0x100u && maxPorts > 0u) {
            hasConnectedPort = false;
            for (uint32_t p = 0u; p < maxPorts; ++p) {
                const uint32_t portsc = mmioRead32(base, capLen + 0x400u + p * 0x10u);
                if ((portsc & (1u | (1u << 17))) != 0u) { // CCS or CSC
                    hasConnectedPort = true;
                    break;
                }
            }
        }
        gMmioDoor.leave();
        const bool eligible = pollCapable &&
            __atomic_load_n(&rx->state, __ATOMIC_ACQUIRE) == 8u &&
            __atomic_load_n(&rx->live, __ATOMIC_ACQUIRE) == usbRx::newRx &&
            __atomic_load_n(&fIrq[1].enabled, __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&fStopping, __ATOMIC_ACQUIRE);
        pollWindow.rest(eligible, deliveredPendingIo, anyIrqFired, hasConnectedPort);
    }

    if (map)
        map->release();
}

// ---------------------------------------------------------------------------
// X1EUsbXhci: minimal AppleUSBXHCI subclass (3 virtual overrides)
// ---------------------------------------------------------------------------
static uint32_t usbProperty(IOService *object, const char *key)
{
    OSObject *value = object->copyProperty(key);
    OSNumber *number = OSDynamicCast(OSNumber, value);
    const uint32_t result = number ? number->unsigned32BitValue() : 0u;
    OSSafeReleaseNULL(value);
    return result;
}

static bool displayHub(IOService *service)
{
    return usbProperty(service, "idVendor") == 0x1a86u && usbProperty(service, "idProduct") == 0x8091u;
}

static constexpr char kExternalTouchUUID[] = "44726F69-6456-4D00-0000-000001010125";

static bool displayTouchPublished(void *, void *, IOService *service, IONotifier *)
{
    auto *shared = x1ePlatformShared();
    if (!shared || !__atomic_load_n(&shared->displayTouchMode, __ATOMIC_ACQUIRE)) return true;
    if (displayHub(service)) {
        const uint32_t location = usbProperty(service, "locationID");
        const uint32_t bus = location >> 24;
        if ((location & 0xffffffu) == 0x100000u && bus >= 1 && bus <= 3)
            __atomic_fetch_or(&shared->displayHubSeen, 1u << (bus - 1u), __ATOMIC_RELEASE);
        return true;
    }
    bool touch = false;
    for (IOService *node = service; node; node = node->getProvider()) {
        if (usbProperty(node, "idVendor") == 0x32d7u && usbProperty(node, "idProduct") == 0x10u)
            touch = true;
        if (!touch || !displayHub(node)) continue;
        const uint32_t page = usbProperty(service, "PrimaryUsagePage");
        const uint32_t usage = usbProperty(service, "PrimaryUsage");
        if (page == 13u && usage == 4u) {
            service->setProperty("displayUUID", kExternalTouchUUID);
            service->setProperty("DisplayIntegrated", kOSBooleanTrue);
            service->setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        }
        IOLog("X1EUsbTouch: %s page=%u usage=%u bound=%u\n", service->getName(), page, usage,
              page == 13u && usage == 4u ? 1u : 0u);
        break;
    }
    return true;
}

#include "X1EHubResume.hpp"

class X1EUsbTouchDevice : public IOUSBHostDevice {
    OSDeclareDefaultStructors(X1EUsbTouchDevice)

public:
    static IOUSBHostDevice *create(AppleUSBXHCI *controller, unsigned int speed, unsigned short address)
    {
        auto *device = OSTypeAlloc(X1EUsbTouchDevice);
        if (device && !device->initWithController(reinterpret_cast<AppleUSBHostController *>(controller), speed, address))
            OSSafeReleaseNULL(device);
        return device;
    }

    IOReturn setConfiguration(uint8_t value, bool matchInterfaces) override
    {
        const IOReturn status = IOUSBHostDevice::setConfiguration(value, matchInterfaces);
        const auto *shared = x1ePlatformShared();
        if (!status && value == 1 && shared && __atomic_load_n(&shared->displayTouchMode, __ATOMIC_ACQUIRE) &&
            usbProperty(this, "idVendor") == 0x32d7u && usbProperty(this, "idProduct") == 0x10u &&
            isMonitorPort()) {
            const bool ready = enableMultitouch();
            setProperty("X1EUsbTouchMultitouch", ready);
            IOLog("X1EUsbTouch: mode 2 confirmed=%u\n", unsigned(ready));
        }
        return status;
    }

    bool enableMultitouch()
    {
        uint8_t contacts[2] = {}, mode[3] = {};
        if (!feature(false, 0x11, contacts, 2) || contacts[1] != 10 ||
            !feature(false, 0x13, mode, 3)) return false;
        if (mode[1] == 2) return true;
        if (mode[1] != 0) return false;
        const uint8_t identifier = mode[2];
        mode[1] = 2;
        if (!feature(true, 0x13, mode, 3)) return false;
        bzero(mode, sizeof(mode));
        return feature(false, 0x13, mode, 3) && mode[1] == 2 && mode[2] == identifier;
    }

    bool feature(bool write, uint8_t report, uint8_t *data, uint16_t length)
    {
        StandardUSB::DeviceRequest request{uint8_t(write ? 0x21 : 0xa1), uint8_t(write ? 9 : 1),
                                           uint16_t(0x300u | report), 0, length};
        uint32_t actual = 0;
        const auto result = IOUSBHostDevice::deviceRequest(this, request, data, actual, 500);
        if (!result && (write || (actual == length && data[0] == report))) return true;
        IOLog("X1EUsbTouch: feature=%x write=%u status=%x bytes=%u\n", report, unsigned(write), result, actual);
        return false;
    }

    IOReturn deviceRequest(IOService *client, StandardUSB::DeviceRequest &request, void *buffer,
                           uint32_t &transferred, uint32_t timeout) override
    {
        auto *shared = x1ePlatformShared();
        const int mode = shared ? __atomic_load_n(&shared->displayTouchMode, __ATOMIC_ACQUIRE) : 0;
        if (client == this && buffer && request.bmRequestType == 0x80 &&
            request.bRequest == 6 && request.wValue == 0x100 && !request.wIndex &&
            (request.wLength == 8 || request.wLength == 18) && !isInactive() &&
            !getProperty("idVendor")) X1EHubResume::wake(getProvider());
        if (mode && client == this && buffer && request.bmRequestType == 0x80 &&
            request.bRequest == 6 && request.wValue == 0x100 && !request.wIndex &&
            request.wLength == 8 && isMonitorPort()) {
            for (IOService *node = getProvider(); node; node = node->getProvider()) {
                if (!displayHub(node)) continue;
                auto *hub = OSDynamicCast(IOUSBHostDevice, node);
                if (hub) resumePort(hub);
                break;
            }
        }
        return IOUSBHostDevice::deviceRequest(client, request, buffer, transferred, timeout);
    }

    static void resumePort(IOUSBHostDevice *hub)
    {
        StandardUSB::DeviceRequest state{0xa3, 0, 0, 3, 4};
        uint8_t data[4] = {};
        uint32_t actual = 0;
        IOReturn result = hub->deviceRequest(hub, state, data, actual, 500);
        if (result || actual != 4 || (data[0] & 0x1fu) != 7u || !(data[1] & 1u)) return;
        StandardUSB::DeviceRequest resume{0x23, 1, 2, 3, 0};
        result = hub->deviceRequest(hub, resume, static_cast<void *>(nullptr), actual, 500);
        if (result) {
            IOLog("X1EUsbTouch: resume failed %x\n", result);
            return;
        }
        IOSleep(25);
        for (unsigned attempt = 0; attempt < 5; ++attempt) {
            result = hub->deviceRequest(hub, state, data, actual, 200);
            if (result || actual != 4 || !(data[0] & 4u)) break;
            IOSleep(10);
        }
        IOLog("X1EUsbTouch: port3 resume 07.01 -> %02x.%02x change=%02x status=%x\n",
              data[0], data[1], data[2], result);
    }

    bool isMonitorPort() const
    {
        IOService *port = getProvider();
        if (!port || (usbProperty(port, "locationID") & 0xffffffu) != 0x130000u) return false;
        for (IOService *node = port->getProvider(); node; node = node->getProvider())
            if (displayHub(node)) return true;
        return false;
    }
};

static_assert(sizeof(IOUSBHostDevice) == 336u, "USB host device layout");
OSDefineMetaClassAndStructors(X1EUsbTouchDevice, IOUSBHostDevice)

class X1EUsbTouchNative : public IOHIDDevice {
    OSDeclareDefaultStructors(X1EUsbTouchNative)

public:
    IOService *probe(IOService *provider, SInt32 *score) override
    {
        const auto *shared = x1ePlatformShared();
        if (!shared || __atomic_load_n(&shared->displayTouchMode, __ATOMIC_ACQUIRE) != 2 ||
            !OSDynamicCast(IOHIDInterface, provider) ||
            usbProperty(provider, "VendorID") != 0x32d7 || usbProperty(provider, "ProductID") != 0x10 ||
            usbProperty(provider, "PrimaryUsagePage") != 13 || usbProperty(provider, "PrimaryUsage") != 4 ||
            usbProperty(provider, "MaxInputReportSize") != x1eusbTouch::kInputBytes)
            return nullptr;

        IOService *source = provider->getProvider();
        if (!source || OSDynamicCast(X1EUsbTouchNative, source)) return nullptr;
        OSObject *value = source->copyProperty(kIOHIDReportDescriptorKey);
        auto *descriptor = OSDynamicCast(OSData, value);
        const bool known = descriptor && x1eusbTouch::knownDescriptor(
            static_cast<const uint8_t *>(descriptor->getBytesNoCopy()), descriptor->getLength());
        OSSafeReleaseNULL(value);
        if (!known) {
            IOLog("X1EUsbTouch: unknown HID descriptor, passing through\n");
            return nullptr;
        }
        for (IOService *node = source->getProvider(); node; node = node->getProvider()) {
            auto *device = OSDynamicCast(X1EUsbTouchDevice, node);
            if (!device) continue;
            if (!device->isMonitorPort()) return nullptr;
            for (unsigned attempt = 0; attempt < 30 && !device->isInactive() &&
                 !device->getProperty("X1EUsbTouchMultitouch"); ++attempt)
                IOSleep(1);
            if (device->isInactive() || device->getProperty("X1EUsbTouchMultitouch") != kOSBooleanTrue) {
                IOLog("X1EUsbTouch: mode not confirmed, passing through\n");
                return nullptr;
            }
            fLocation = usbProperty(device, "locationID");
            return IOHIDDevice::probe(provider, score);
        }
        return nullptr;
    }

    bool start(IOService *provider) override
    {
        auto *source = OSDynamicCast(IOHIDInterface, provider);
        if (!source) return false;
        fInputLock = IOLockAlloc();
        if (!fInputLock) return false;
        fReport = IOBufferMemoryDescriptor::withCapacity(x1etouch::kReportBytes, kIODirectionOutIn);
        if (!fReport || !source->open(this, 0, input, this)) {
            IOLog("X1EUsbTouch: native input open failed, passing through\n");
            return false;
        }
        fSource = source;
        setProperty("displayUUID", kExternalTouchUUID);
        setProperty("DisplayIntegrated", kOSBooleanTrue);
        setProperty("DigitizerCollectionDispatch", kOSBooleanTrue);
        setProperty("HIDDefaultBehavior", "");
        if (!IOHIDDevice::start(provider)) {
            closeSource();
            IOLog("X1EUsbTouch: native HID start failed, passing through\n");
            return false;
        }
        __atomic_store_n(&fReady, true, __ATOMIC_RELEASE);
        IOLog("X1EUsbTouch: native slots ready location=%08x uuid=%s\n", fLocation, kExternalTouchUUID);
        return true;
    }

    bool willTerminate(IOService *provider, IOOptionBits options) override
    {
        closeSource();
        return IOHIDDevice::willTerminate(provider, options);
    }

    void handleStop(IOService *provider) override
    {
        closeSource();
        IOHIDDevice::handleStop(provider);
    }

    void free() override
    {
        OSSafeReleaseNULL(fReport);
        if (fInputLock) IOLockFree(fInputLock);
        IOHIDDevice::free();
    }

    IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override
    {
        const auto &native = x1eusbTouch::kDescriptor;
        *descriptor = IOBufferMemoryDescriptor::withBytes(native.bytes, native.length, kIODirectionOutIn);
        return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    OSString *newTransportString() const override { return OSString::withCString("USB"); }
    OSString *newProductString() const override { return OSString::withCString("ACDC Touch Input Device (native touch)"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x32d7u, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x10u, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(fLocation, 32); }
    OSNumber *newReportIntervalNumber() const override { return OSNumber::withNumber(1000u, 32); }

    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override
    {
        if (!report || type != kIOHIDReportTypeFeature || (options & 0xffu) != 2u) return kIOReturnUnsupported;
        const uint8_t maximum[] = {2, x1etouch::kSlots};
        if (report->getLength() < sizeof(maximum)) return kIOReturnOverrun;
        return report->writeBytes(0, maximum, sizeof(maximum)) == sizeof(maximum) ? kIOReturnSuccess : kIOReturnIOError;
    }

#if X1E_USB_TOUCH_TEST
    int labTap(int position)
    {
        static constexpr uint16_t points[][2] = {{61, 766}, {640, 400}, {1242, 520}};
        if (position < 1 || position > 3) return EINVAL;
        const uint16_t horizontal = points[position - 1][0] * 32767u / 1280u;
        const uint16_t vertical = points[position - 1][1] * 32767u / 800u;
        uint8_t bytes[x1eusbTouch::kInputBytes] = {x1eusbTouch::kInputId, 1, 0, uint8_t(horizontal),
            uint8_t(horizontal >> 8), uint8_t(vertical), uint8_t(vertical >> 8)};
        bytes[1 + x1eusbTouch::kCountOffset] = 1;
        IOLockLock(fInputLock);
        if (!__atomic_load_n(&fReady, __ATOMIC_ACQUIRE) || isInactive() || fLabActive ||
            x1etouch::anyTouching(fRouter)) {
            IOLockUnlock(fInputLock);
            return EBUSY;
        }
        fLabActive = true;
        AbsoluteTime now;
        clock_get_uptime(&now);
        bool success = route(bytes, sizeof(bytes), now);
        IOLockUnlock(fInputLock);
        IOSleep(45);
        IOLockLock(fInputLock);
        if (!fLabActive || !__atomic_load_n(&fReady, __ATOMIC_ACQUIRE)) {
            IOLockUnlock(fInputLock);
            return ECANCELED;
        }
        bytes[1] = 0;
        clock_get_uptime(&now);
        success = route(bytes, sizeof(bytes), now) && success;
        fLabActive = false;
        IOLockUnlock(fInputLock);
        return success ? 0 : EIO;
    }
#endif

private:
    IOHIDInterface *fSource = nullptr;
    IOBufferMemoryDescriptor *fReport = nullptr;
    IOLock *fInputLock = nullptr;
    uint32_t fLocation = 0;
    bool fReady = false;
#if X1E_USB_TOUCH_TEST
    bool fLabActive = false;
#endif
    x1etouch::Router fRouter{};

    void closeSource()
    {
        __atomic_store_n(&fReady, false, __ATOMIC_RELEASE);
        IOHIDInterface *source = __atomic_exchange_n(&fSource, nullptr, __ATOMIC_ACQ_REL);
        if (!source) return;
        source->close(this);
        IOLockLock(fInputLock);
        if (x1etouch::anyTouching(fRouter)) {
            x1etouch::Out output;
            x1etouch::cancelAll(fRouter, output);
            AbsoluteTime now;
            clock_get_uptime(&now);
            deliver(output, now);
        }
        IOLockUnlock(fInputLock);
    }

    static void input(OSObject *, AbsoluteTime timestamp, IOMemoryDescriptor *report, IOHIDReportType type,
                      UInt32 reportId, void *context)
    {
        auto *device = static_cast<X1EUsbTouchNative *>(context);
        if (type != kIOHIDReportTypeInput || reportId != x1eusbTouch::kInputId ||
            !__atomic_load_n(&device->fReady, __ATOMIC_ACQUIRE)) return;
        uint8_t bytes[x1eusbTouch::kInputBytes];
        const auto length = report ? report->getLength() : 0;
        const bool complete = length && length <= sizeof(bytes) && report->readBytes(0, bytes, length) == length;
        IOLockLock(device->fInputLock);
        if (__atomic_load_n(&device->fReady, __ATOMIC_ACQUIRE)) {
#if X1E_USB_TOUCH_TEST
            if (device->fLabActive) {
                device->fLabActive = false;
                x1etouch::Out cancel;
                x1etouch::cancelAll(device->fRouter, cancel);
                device->deliver(cancel, timestamp);
            }
#endif
            device->route(bytes, complete ? unsigned(length) : 0, timestamp);
        }
        IOLockUnlock(device->fInputLock);
    }

    bool route(const uint8_t *bytes, unsigned length, AbsoluteTime timestamp)
    {
        const unsigned previous = fRouter.downs;
        x1etouch::Out output;
        const bool valid = x1eusbTouch::route(fRouter, bytes, length, x1eusbTouch::kInputId, output);
        const bool sent = deliver(output, timestamp);
        if (previous != fRouter.downs && (fRouter.downs <= 8 || !(fRouter.downs & 63)))
            IOLog("X1EUsbTouch: native downs=%u ups=%u peak=%u bad=%u full=%u\n", fRouter.downs, fRouter.ups,
                  fRouter.maxFingers, fRouter.badFrames, fRouter.full);
        return valid && sent;
    }

    bool deliver(const x1etouch::Out &output, AbsoluteTime timestamp)
    {
        bool success = output.count != 0;
        for (unsigned index = 0; index < output.count; ++index) {
            bcopy(output.report[index], fReport->getBytesNoCopy(), x1etouch::kReportBytes);
            fReport->setLength(x1etouch::kReportBytes);
            if (handleReportWithTime(timestamp, fReport, kIOHIDReportTypeInput, 0) != kIOReturnSuccess)
                success = false;
        }
        return success;
    }
};
OSDefineMetaClassAndStructors(X1EUsbTouchNative, IOHIDDevice)

#if X1E_USB_TOUCH_TEST
static bool gUsbTouchTestRegistered = false;

static int x1eUsbTouchTestSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int position = 0;
    const int error = sysctl_handle_int(oidp, &position, 0, req);
    if (error || !req->newptr) return error;
    auto *match = IOService::serviceMatching("X1EUsbTouchNative");
    if (!match) return ENOMEM;
    IOService *service = IOService::copyMatchingService(match);
    match->release();
    auto *device = OSDynamicCast(X1EUsbTouchNative, service);
    const int result = device ? device->labTap(position) : ENODEV;
    OSSafeReleaseNULL(service);
    return result;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb_touch_test, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, x1eUsbTouchTestSysctl, "I", "Lab only: fixed external display tap (1-3)");
#endif

class X1EUsbXhci : public AppleUSBXHCI {
    OSDeclareDefaultStructors(X1EUsbXhci)

public:
    IOUSBHostDevice *opaque299_226219(unsigned int speed, unsigned short address, unsigned int flags) override
    {
        const auto *shared = x1ePlatformShared();
        const int mode = shared ? __atomic_load_n(&shared->displayTouchMode, __ATOMIC_ACQUIRE) : 0;
        if (speed == 1 && mode && hasRootHub()) {
            if (auto *device = X1EUsbTouchDevice::create(this, speed, address)) return device;
        }
        // A nonzero flags argument requires the original controller factory.
        if (!flags && speed >= 1u && speed <= 4u && hasRootHub(true)) {
            if (auto *device = X1EUsbTouchDevice::create(this, speed, address)) return device;
        }
        return AppleUSBXHCI::opaque299_226219(speed, address, flags);
    }

    bool hasRootHub(bool downstream = false)
    {
        OSIterator *children = getChildIterator(gIOServicePlane);
        if (!children) return false;
        bool found = false;
        while (auto *port = OSDynamicCast(IOService, children->getNextObject())) {
            OSIterator *devices = port->getChildIterator(gIOServicePlane);
            if (!devices) continue;
            while (auto *device = OSDynamicCast(IOService, devices->getNextObject())) {
                if (downstream ? (usbProperty(device, "bDeviceClass") == 9u && !displayHub(device))
                               : displayHub(device)) { found = true; break; }
            }
            devices->release();
            if (found) break;
        }
        children->release();
        return found;
    }

    // Slot 292: desired power state = 3 (on)
    uint32_t XHCI_DESIRED_POWER() override { return 3; }

    // Slot 418: pass-through 32-bit read
    uint32_t regRead32(uint64_t base, uint32_t offset) override
    {
        volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(base));
        return r[offset / 4u];
    }

    // Slot 419: split 64-bit read (low half first)
    uint64_t XHCI_READ64(void *base, uint32_t offset) override
    {
        volatile uint32_t *r = static_cast<volatile uint32_t *>(base);
        uint32_t lo = r[offset / 4u];
        uint32_t hi = r[(offset + 4u) / 4u];
        uint64_t val = (uint64_t)lo | ((uint64_t)hi << 32);
        if (++gXhciReads64 <= 6) {
            IOLog("[x1e-usb] xhci read64 #%llu +%#x = %#llx\n",
                  (unsigned long long)gXhciReads64, offset, (unsigned long long)val);
        }
        return val;
    }

    // Slot 420: intercept 32-bit register writes to prevent DWC3 U3 suspend dead-end
    void regWrite32(uint64_t base, uint32_t offset, uint32_t value) override
    {
        uint32_t orig = value;
        uint32_t regOff = static_cast<uint32_t>((base + offset) & 0x7fffu);
        bool isPortSc = (regOff == 0x420u || regOff == 0x430u);
        if (regOff == 0x20u) {
            // USBCMD: clear EU3S (bit 10)
            value &= ~(1u << 10);
            const auto *op = reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(base + offset - 0x20u));
            if (const int edge = X1EUsbSleep::runEdge(op[0x20u / 4u], value))
                IOLog("[x1e-usb] %s %s: PORTSC USB2 %#x USB3 %#x\n", getProvider() ? getProvider()->getName() : "?",
                      edge > 0 ? "run" : "stop", op[0x420u / 4u], op[0x430u / 4u]);
        } else if (isPortSc) {
            // PORTSC: block LWS=1 && PLS=3 (U3 Suspend), keeping port active in U0
            if ((value & (1u << 16)) && (((value >> 5) & 0xfu) == 3u)) {
                value &= ~((1u << 16) | (0xfu << 5));
            }
            uint32_t n = __atomic_fetch_add(&gPortScWrLogCount, 1u, __ATOMIC_RELAXED);
            if (n < 40u) {
                IOLog("[x1e-usb] regWrite32 PORTSC regOff=%#x orig=%#x -> wr=%#x\n", regOff, orig, value);
            }
        }
        volatile uint32_t *r = reinterpret_cast<volatile uint32_t *>(static_cast<uintptr_t>(base));
        r[offset / 4u] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    // Slot 421: split 64-bit write (high half first: DWC3 write-64-hi-lo-quirk)
    void XHCI_WRITE64(void *base, uint32_t offset, uint64_t value) override
    {
        volatile uint32_t *r = static_cast<volatile uint32_t *>(base);
        r[(offset + 4u) / 4u] = static_cast<uint32_t>(value >> 32);
        __asm__ volatile("dsb sy" ::: "memory");
        r[offset / 4u] = static_cast<uint32_t>(value & 0xffffffffu);
        __asm__ volatile("dsb sy" ::: "memory");
        if (++gXhciWrites64 <= 6) {
            IOLog("[x1e-usb] xhci write64 #%llu +%#x = %#llx\n",
                  (unsigned long long)gXhciWrites64, offset, (unsigned long long)value);
        }
    }
};
OSDefineMetaClassAndStructors(X1EUsbXhci, AppleUSBXHCI)

// ---------------------------------------------------------------------------
// X1EUsbManager: probe DWC3 controllers after IOBSD and publish live nubs
// ---------------------------------------------------------------------------
class X1EUsbManager : public IOService {
    OSDeclareDefaultStructors(X1EUsbManager)

public:
    bool start(IOService *provider) override;
#if X1E_USB4_HANDOFF
    IOReturn callPlatformFunction(const OSSymbol *name, bool wait, void *a, void *b, void *c, void *d) override {
#if X1E_USB4_PORT2
        if (name && name->isEqualTo(x1e_usb4::kBootFunction)) {
            if (!a) return kIOReturnBadArgument;
            *static_cast<x1e_usb4::BootState *>(a) = bootState;
            return kIOReturnSuccess;
        }
#else
        if (name && name->isEqualTo(x1e_usb4::kHaltedFunction))
            return gBootIdle ? kIOReturnSuccess : kIOReturnNotReady;
        if (name && name->isEqualTo(x1e_usb4::kUsbLease)) {
            if (!a) return kIOReturnBadArgument;
            auto *shared = x1ePlatformShared();
            const bool available = gBootIdle && gExcludedBus == x1e_usb4::kReservedBus && !isInactive() &&
                shared && !__atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE);
            return usbLease.process(*static_cast<const x1e_usb4::LeaseRequest *>(a), available) ?
                kIOReturnSuccess : kIOReturnNotReady;
        }
#endif
        return IOService::callPlatformFunction(name, wait, a, b, c, d);
    }
#endif

private:
#if X1E_USB4_PORT2
    x1e_usb4::BootState bootState = x1e_usb4::BootState::Unavailable;
    void sampleClockConfig(const char *key);
#elif X1E_USB4_HANDOFF
    x1e_usb4::Port0Peer usbLease{};
#endif
    static void diagThreadEntry(void *arg, wait_result_t);
    void logUsbDiagnostics(const char *tag);
};
OSDefineMetaClassAndStructors(X1EUsbManager, IOService)

#if X1E_USB4_PORT2
// 启动和已有诊断线程各阶段仅双读一次。IORegistry 只发布缓存，不提供触发器。
void X1EUsbManager::sampleClockConfig(const char *key)
{
    using namespace x1e_usb4;
    if (!port2::eligible(gExcludedBus, bootState) || isInactive()) return;
    auto *shared = x1ePlatformShared();
    if (!shared || __atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE)) return;
    auto *md = IOMemoryDescriptor::withPhysicalAddress(kGccPhys, kGccSize, kIODirectionIn);
    if (!md) { setProperty(key, "no-descriptor"); return; }
    auto *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
    md->release();
    if (!map || !map->getVirtualAddress() || map->getLength() != kGccSize) {
        if (map) map->release();
        setProperty(key, "no-map");
        return;
    }
    const auto *base = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress());
    port2::Clocks sample{};
    const auto result = port2::capture(gExcludedBus, bootState, [base,shared](uint32_t offset) {
        if (__atomic_load_n(&shared->systemSleeping, __ATOMIC_ACQUIRE)) return UINT32_MAX;
        const uint32_t value = base[offset / 4];
        __asm__ volatile("dsb ld" ::: "memory");
        return value;
    }, sample);
    map->release();
    if (result == port2::Result::Stable) setProperty(key, &sample, sizeof(sample));
    else setProperty(key, result == port2::Result::Changed ? "changed" : "no-data");
    IOLog("[x1e-usb] %s GCC stable=%u\n", key, unsigned(result == port2::Result::Stable));
}
#endif

void X1EUsbManager::diagThreadEntry(void *arg, wait_result_t)
{
    X1EUsbManager *self = static_cast<X1EUsbManager *>(arg);
    const uint32_t delaysSec[3] = { 8u, 17u, 35u };
    const char *tags[3] = { "t+8s", "t+25s", "t+60s" };
    for (int i = 0; i < 3; i++) {
        IOSleep(delaysSec[i] * 1000u);
#if X1E_USB4_PORT2
        const char *keys[] = { "X1EUsb4GccV1At8", "X1EUsb4GccV1At25", "X1EUsb4GccV1At60" };
        self->sampleClockConfig(keys[i]);
#endif
#if X1E_USB_TOUCH_TEST
        if (!gUsbTouchTestRegistered) {
            sysctl_register_oid(&sysctl__debug_x1e_usb_touch_test);
            gUsbTouchTestRegistered = true;
        }
#endif
        if (!gUsbSleepSysctlsRegistered) {
            sysctl_register_oid(&sysctl__debug_x1e_usb_sleep_mode);
            sysctl_register_oid(&sysctl__debug_x1e_usb_sleep_stats);
            gUsbSleepSysctlsRegistered = true;
        }
        self->logUsbDiagnostics(tags[i]);
    }
    self->release();
}

void X1EUsbManager::logUsbDiagnostics(const char *tag)
{
    IOLog("[x1e-usb] === diag %s (read64=%llu write64=%llu) ===\n",
          tag, (unsigned long long)gXhciReads64, (unsigned long long)gXhciWrites64);

    // 1. Live xHCI controller state (USBCMD, USBSTS, DCBAAP, PORTSC)
    for (const auto &desc : kControllers) {
#if X1E_USB4_HANDOFF
        if (desc.busNum == gExcludedBus ||
            x1e_usb4::isBusReservedForUsb4(gUsb4PortMask, desc.busNum)) continue;
#endif
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(desc.phys, kXhciWindowBytes, kIODirectionInOut);
        if (!md) continue;
        IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        md->release();
        if (!map) continue;
        volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        uint32_t capVer = mmioRead32(base, 0x00u);
        uint32_t hcs1 = mmioRead32(base, 0x04u);
        uint32_t capLen = capVer & 0xffu;
        uint32_t maxPorts = (hcs1 >> 24) & 0xffu;
        if (capLen >= 0x20u && capLen <= 0x100u && (capLen & 3u) == 0u) {
            uint32_t cmd = mmioRead32(base, capLen + 0x00u);
            uint32_t sts = mmioRead32(base, capLen + 0x04u);
            uint64_t dcbaap = (uint64_t)mmioRead32(base, capLen + 0x30u) |
                              ((uint64_t)mmioRead32(base, capLen + 0x34u) << 32);
            IOLog("[x1e-usb]   %s: cmd=%#x sts=%#x dcbaap=%#llx\n",
                  desc.name, cmd, sts, (unsigned long long)dcbaap);
            for (uint32_t p = 0; p < maxPorts && p < 8u; p++) {
                uint32_t psc = mmioRead32(base, capLen + 0x400u + p * 0x10u);
                if (psc & 1u) {
                    IOLog("[x1e-usb]     port[%u] CONNECTED: PORTSC=%#x (PED=%u PP=%u SPD=%u PLS=%u)\n",
                          p + 1, psc, (psc >> 1) & 1u, (psc >> 9) & 1u, (psc >> 10) & 0xfu, (psc >> 5) & 0xfu);
                }
            }
            // At t+60s (after devices & DriverKit drivers are up), inspect Slot1 EP0..EP5 & recent IR[1] events
            if ((desc.busNum == 0u || desc.busNum == 2u) && tag[2] == '6') {
                IOLog("[x1e-usb]     %s PORTPMSC[1]=%#x PORTPMSC[2]=%#x\n",
                      desc.name, mmioRead32(base, capLen + 0x404u), mmioRead32(base, capLen + 0x414u));
                if (dcbaap >= 0x880000000ULL && dcbaap < 0xA80000000ULL) {
                    if (IOMemoryDescriptor *dmd = IOMemoryDescriptor::withPhysicalAddress(dcbaap & ~0xfffULL, 4096u, kIODirectionIn)) {
                        if (IOMemoryMap *dmap = dmd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly)) {
                            const uint64_t *dcbaa = reinterpret_cast<const uint64_t *>(dmap->getVirtualAddress());
                            uint64_t s1 = dcbaa[1];
                            if (s1 >= 0x880000000ULL && s1 < 0xA80000000ULL) {
                                if (IOMemoryDescriptor *smd = IOMemoryDescriptor::withPhysicalAddress(s1 & ~0xfffULL, 4096u, kIODirectionIn)) {
                                    if (IOMemoryMap *smap = smd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly)) {
                                        const uint32_t *ctx = reinterpret_cast<const uint32_t *>(smap->getVirtualAddress() + (s1 & 0xfffu));
                                        IOLog("[x1e-usb]     %s Slot1 Ctx[0..3]=%#x %#x %#x %#x\n",
                                              desc.name, ctx[0], ctx[1], ctx[2], ctx[3]);
                                        for (uint32_t dci = 1u; dci <= 6u; dci++) {
                                            const uint32_t *ep = ctx + dci * 16u;
                                            if (ep[0] == 0 && ep[1] == 0 && ep[2] == 0) continue;
                                            IOLog("[x1e-usb]       %s DCI[%u]: state=%u type=%u mps=%u dq=%#llx avg=%u\n",
                                                  desc.name, dci, ep[0] & 7u, (ep[1] >> 3) & 7u, (ep[1] >> 16) & 0xffffu,
                                                  (unsigned long long)(((uint64_t)ep[3] << 32) | ep[2]), ep[4] & 0xffffu);
                                        }
                                        smap->release();
                                    }
                                    smd->release();
                                }
                            }
                            dmap->release();
                        }
                        dmd->release();
                    }
                }
                uint32_t rtsOff = mmioRead32(base, 0x18u) & ~0x1fu;
                for (uint32_t ir = 0; ir < 2u; ir++) {
                    uint32_t irBase = rtsOff + 0x20u + ir * 0x20u;
                    uint32_t iman = mmioRead32(base, irBase + 0x00u);
                    uint64_t erdp = ((uint64_t)mmioRead32(base, irBase + 0x18u) |
                                    ((uint64_t)mmioRead32(base, irBase + 0x1Cu) << 32)) & ~0xfULL;
                    IOLog("[x1e-usb]     %s IR[%u]: IMAN=%#x ERDP=%#llx\n", desc.name, ir, iman, (unsigned long long)erdp);
                    if (erdp >= 0x880000000ULL && erdp < 0xA80000000ULL) {
                        uint64_t pagePa = erdp & ~0xfffULL;
                        if (IOMemoryDescriptor *emd = IOMemoryDescriptor::withPhysicalAddress(pagePa, 4096u, kIODirectionIn)) {
                            if (IOMemoryMap *emap = emd->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly)) {
                                const XhciTrb *trbs = reinterpret_cast<const XhciTrb *>(emap->getVirtualAddress());
                                uint32_t cur = (uint32_t)((erdp - pagePa) / 16u);
                                uint32_t start = (cur >= 10u) ? (cur - 10u) : 0u;
                                uint32_t end = (cur + 2u < 256u) ? (cur + 2u) : 256u;
                                for (uint32_t k = start; k < end; k++) {
                                    if (trbs[k].param == 0 && trbs[k].status == 0 && trbs[k].control == 0)
                                        continue;
                                    uint32_t t = (trbs[k].control >> 10) & 0x3fu;
                                    uint32_t cc = (trbs[k].status >> 24) & 0xffu;
                                    IOLog("[x1e-usb]       %s IR[%u] evt[%u]: type=%u cc=%u slot=%u ep=%u param=%#llx sts=%#x ctrl=%#x\n",
                                          desc.name, ir, k, t, cc, (trbs[k].control >> 24) & 0xffu, (trbs[k].control >> 16) & 0x1fu,
                                          (unsigned long long)trbs[k].param, trbs[k].status, trbs[k].control);
                                }
                                emap->release();
                            }
                            emd->release();
                        }
                    }
                }
            }
        }
        map->release();
    }

    // 2. Enumerated IOUSBHostDevice instances
    unsigned usbCount = 0;
    if (OSDictionary *m = IOService::serviceMatching("IOUSBHostDevice")) {
        if (OSIterator *it = IOService::getMatchingServices(m)) {
            while (OSObject *o = it->getNextObject()) {
                IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                if (!e) continue;
                OSNumber *vid = OSDynamicCast(OSNumber, e->getProperty("idVendor"));
                OSNumber *pid = OSDynamicCast(OSNumber, e->getProperty("idProduct"));
                OSString *prod = OSDynamicCast(OSString, e->getProperty("USB Product Name"));
                IOLog("[x1e-usb]   USBDevice[%u]: %04x:%04x \"%s\" (%s)\n",
                      usbCount,
                      vid ? vid->unsigned32BitValue() : 0u,
                      pid ? pid->unsigned32BitValue() : 0u,
                      prod ? prod->getCStringNoCopy() : "?",
                      e->getName());
                usbCount++;
            }
            it->release();
        }
        m->release();
    }

    // 3. Published IOEthernetInterface instances (en0, en1, ...)
    unsigned netCount = 0;
    if (OSDictionary *m = IOService::serviceMatching("IOEthernetInterface")) {
        if (OSIterator *it = IOService::getMatchingServices(m)) {
            while (OSObject *o = it->getNextObject()) {
                IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
                if (!e) continue;
                OSString *bsd = OSDynamicCast(OSString, e->getProperty("BSD Name"));
                OSBoolean *bi = OSDynamicCast(OSBoolean, e->getProperty("IOBuiltin"));
                IOLog("[x1e-usb]   NetIf[%u]: bsd=%s builtin=%u (%s)\n",
                      netCount,
                      bsd ? bsd->getCStringNoCopy() : "?",
                      (bi && bi->isTrue()) ? 1u : 0u,
                      e->getName());
                netCount++;
            }
            it->release();
        }
        m->release();
    }
    IOLog("[x1e-usb]   summary %s: %u USB devices, %u Ethernet interfaces\n", tag, usbCount, netCount);
}

static int x1eUsbRxStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char text[768];
    size_t off = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const auto &r = usbRx::traces[i];
        const unsigned state = __atomic_load_n(&r.state, __ATOMIC_ACQUIRE);
        if (!state || state == 99u)
            continue;
        int n = snprintf(text + off, sizeof(text) - off,
                         "b%u state=%u snps=%x cmd=%x sts=%x p1=%x p2=%x pre=%x post=%x live=%x ver=%x/%x "
                         "ctl=%x/%x cold=%u guard=%u active_us=250\n",
                         i + 2u, state, r.snps, r.cmd, r.sts, r.p1, r.p2, r.pre, r.post,
                         __atomic_load_n(&r.live, __ATOMIC_ACQUIRE), r.version, r.kind, r.guctl1, r.guctl2,
                         r.cold, r.guard);
        if (n < 0 || size_t(n) >= sizeof(text) - off)
            return ENOMEM;
        off += size_t(n);
    }
    text[off] = 0;
    return SYSCTL_OUT(req, text, off + 1u);
}
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_usb_rx, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0,
                  x1eUsbRxStatus, "A", "X1E DWC3 host receive policy at initialization");

bool X1EUsbManager::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    static uint32_t rxRegistered = 0;
    if (!__atomic_exchange_n(&rxRegistered, 1u, __ATOMIC_ACQ_REL))
        sysctl_register_oid(&sysctl__debug_x1e_usb_rx);

    uint32_t enableHost = 1;
    uint32_t touchMode = 0;
    PE_parse_boot_argn("x1e-ets", &touchMode, sizeof(touchMode));
    uint32_t usbSleep = x1epower::sleepDefault(X1EUsbSleep::kModeSharedClocks);
    PE_parse_boot_argn("x1e-usb-sleep", &usbSleep, sizeof(usbSleep));
    if (usbSleep <= X1EUsbSleep::kModeMax)
        __atomic_store_n(&gUsbSleepMode, usbSleep, __ATOMIC_RELEASE);
    if (auto *shared = x1ePlatformSharedInit()) {
        __atomic_store_n(&shared->usbPreSleepFn, x1eUsbPreSleep, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->usbPostWakeFn, x1eUsbPostWake, __ATOMIC_RELEASE);
        __atomic_store_n(&shared->displayTouchMode, touchMode <= 2u ? int(touchMode) : 0, __ATOMIC_RELEASE);
        const char *classes[] = {"IOUSBHostDevice", "IOHIDDevice", "IOHIDEventService"};
        for (const char *name : classes) {
            if (auto *match = IOService::serviceMatching(name)) {
                IOService::addMatchingNotification(gIOFirstPublishNotification, match, displayTouchPublished, this, nullptr);
                match->release();
            }
        }
    }
    uint32_t enableSmmu = 1;
    PE_parse_boot_argn("x1e-usb-host", &enableHost, sizeof(enableHost));
    PE_parse_boot_argn("x1e-usb-smmu", &enableSmmu, sizeof(enableSmmu));
    IOLog("[x1e-usb] X1EUsbManager starting (x1e-usb-host=%u x1e-usb-smmu=%u)\n", enableHost, enableSmmu);

    bool validMask[3] = { false, false, false };
    bool connectedMask[3] = { false, false, false };
    uint16_t validSids[3] = { 0, 0, 0 };
    uint32_t validCount = 0;
#if X1E_USB4_HANDOFF
    uint32_t portMask = 0;
    PE_parse_boot_argn("x1e-usb4", &portMask, sizeof(portMask));
    gUsb4PortMask = ((portMask & ~0x5u) == 0u) ? portMask : 0u;
    gExcludedBus = x1e_usb4::reserveAtBoot(portMask) ? x1e_usb4::kReservedBus : 0;
    gBootIdle = false;
#if X1E_USB4_PORT2
    bootState = gExcludedBus ? x1e_usb4::BootState::Excluded : x1e_usb4::BootState::Unavailable;
#endif
#endif

    // Pass 1: inspect, apply X1E80100 DWC3 host quirks, and cleanly halt all live controllers
    // BEFORE reprogramming APPS SMMU stream routes.
    for (uint32_t idx = 0; idx < (uint32_t)(sizeof(kControllers) / sizeof(kControllers[0])); idx++) {
        const auto &desc = kControllers[idx];
        bool excluded = false;
#if X1E_USB4_HANDOFF
        excluded = (desc.busNum == gExcludedBus) ||
                   x1e_usb4::isBusReservedForUsb4(gUsb4PortMask, desc.busNum);
#endif
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(desc.phys, kDwc3ProbeBytes,
            excluded ? kIODirectionIn : kIODirectionInOut);
        if (!md) {
            IOLog("[x1e-usb] %s @ %#llx: IOMemoryDescriptor failed\n", desc.name, (unsigned long long)desc.phys);
            continue;
        }
        IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache | (excluded ? kIOMapReadOnly : 0));
        md->release();
        if (!map) {
            IOLog("[x1e-usb] %s @ %#llx: map failed\n", desc.name, (unsigned long long)desc.phys);
            continue;
        }
        volatile uint32_t *base = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        uint32_t capVer = mmioRead32(base, 0x00u);
        uint32_t hcs1 = mmioRead32(base, 0x04u);
        uint32_t gctl = mmioRead32(base, kDwc3Gctl);
        uint32_t snpsid = mmioRead32(base, kDwc3Gsnpsid);
        uint32_t capLen = capVer & 0xffu;
        uint32_t hciVer = (capVer >> 16) & 0xffffu;
        uint32_t maxSlots = hcs1 & 0xffu;
        uint32_t maxPorts = (hcs1 >> 24) & 0xffu;
        uint32_t prtCapDir = (gctl >> 12) & 0x3u; // 1 = Host, 2 = Device, 3 = OTG

        uint32_t usbcmd = 0, usbsts = 0;
        if (capLen >= 0x20u && capLen <= 0x100u && (capLen & 3u) == 0u) {
            usbcmd = mmioRead32(base, capLen + 0x00u);
            usbsts = mmioRead32(base, capLen + 0x04u);
        }

        IOLog("[x1e-usb] %s @ %#llx: hciVer=%#x capLen=%#x slots=%u ports=%u cmd=%#x sts=%#x gctl=%#x(dir=%u) snpsid=%#x\n",
              desc.name, (unsigned long long)desc.phys, hciVer, capLen, maxSlots, maxPorts,
              usbcmd, usbsts, gctl, prtCapDir, snpsid);

#if X1E_USB4_HANDOFF
        // 两次检查都通过才回执。条件变化或映射失败时仍隔离，禁止落回普通写路径。
        if (excluded) {
            using namespace x1e_usb4;
            if (enableHost && matchesDwc3(portMask, desc.phys, desc.busNum, desc.smmuSid,
                                          capVer, hcs1, snpsid, gctl)) {
                const Dwc3BootSample a{usbcmd, usbsts, mmioRead32(base, 0x420), mmioRead32(base, 0x430)};
                const Dwc3BootSample b{mmioRead32(base, 0x20), mmioRead32(base, 0x24),
                                       mmioRead32(base, 0x420), mmioRead32(base, 0x430)};
                const auto result = classifyBoot(a, b);
                gBootIdle = result == BootState::Idle;
#if X1E_USB4_PORT2
                bootState = result;
                sampleClockConfig("X1EUsb4GccV1Boot");
                setProperty("X1EUsb4BootHalted", gBootIdle || result == BootState::Halted || result == BootState::HaltedPCD);
                setProperty("X1EUsb4BootPCD", result == BootState::HaltedPCD);
                IOLog("[x1e-usb] %s cmd/sts/usb2/usb3 A=%x/%x/%08x/%08x B=%x/%x/%08x/%08x\n",
                      desc.name, a.cmd, a.sts, a.usb2, a.usb3, b.cmd, b.sts, b.usb2, b.usb3);
#endif
            }
            IOLog("[x1e-usb] %s excluded for Port %u before xHCI attach, boot_idle=%u\n",
                  desc.name, x1e_usb4::kReservedPort, unsigned(gBootIdle));
            map->release();
            continue;
        }
#endif
        bool hasConnectedPort = false;
        if (capLen >= 0x20u && capLen <= 0x100u && maxPorts > 0 && maxPorts <= 16) {
            for (uint32_t p = 0; p < maxPorts; p++) {
                uint32_t portsc = mmioRead32(base, capLen + 0x400u + p * 0x10u);
                if (portsc & 1u)
                    hasConnectedPort = true;
                IOLog("[x1e-usb]   %s port[%u]: PORTSC=%#x (CCS=%u PED=%u PP=%u SPD=%u PLS=%u)\n",
                      desc.name, p + 1, portsc, portsc & 1u, (portsc >> 1) & 1u,
                      (portsc >> 9) & 1u, (portsc >> 10) & 0xfu, (portsc >> 5) & 0xfu);
            }
        }

        bool validHost = (hciVer >= 0x0096u && hciVer <= 0x0120u) &&
                         (capLen >= 0x20u && capLen <= 0x100u) &&
                         (maxPorts >= 1u && maxPorts <= 16u) &&
                         (snpsid != 0u && snpsid != 0xffffffffu) &&
                         (prtCapDir == 1u || prtCapDir == 3u);

        if (validHost && enableHost) {
            // Never stop a running host for this quirk. Run once before the
            // SMMU handoff, device publication or any AppleUSBXHCI traffic.
            static_assert(0xc1a4u + 4u <= kDwc3ProbeBytes);
            auto *rx = usbRx::lookup(desc.busNum, desc.phys);
            if (rx && !excluded && usbcmd == 0u && (usbsts == 1u || usbsts == 0x11u) && prtCapDir == 1u) {
                unsigned empty = 0;
                if (__atomic_compare_exchange_n(&rx->state, &empty, 99u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                    const unsigned result = usbRx::attempt(
                        *rx, desc.busNum, desc.phys, desc.smmuSid, capVer, hcs1,
                        [&](uint32_t off) { return mmioRead32(base, off); },
                        [&](uint32_t off, uint32_t v) { mmioWrite32(base, off, v); }, hasConnectedPort);
                    __atomic_store_n(&rx->state, result, __ATOMIC_RELEASE);
                }
            }
            // Apply X1E80100 DT quirks: force Host mode if OTG, disable clock gating (DSBLCLKGTNG),
            // disable U2/U3 SUSPHY & ENBLSLPM, and enable GUCTL.HSTINAUTORETRY (bit 14).
            uint32_t newGctl = (gctl & ~(3u << 12)) | (1u << 12) | 1u;
            if (newGctl != gctl) {
                mmioWrite32(base, kDwc3Gctl, newGctl);
                IOLog("[x1e-usb]   %s GCTL %#x -> %#x (Host + DSBLCLKGTNG)\n", desc.name, gctl, newGctl);
            }
            uint32_t phy2 = mmioRead32(base, kDwc3Gusb2PhyCfg);
            uint32_t newPhy2 = phy2 & ~((1u << 6) | (1u << 8)); // clear SUSPHY & ENBLSLPM
            if (newPhy2 != phy2)
                mmioWrite32(base, kDwc3Gusb2PhyCfg, newPhy2);
            uint32_t pipe3 = mmioRead32(base, kDwc3Gusb3PipeCtl);
            uint32_t newPipe3 = pipe3 & ~(1u << 17); // clear U3 SUSPHY
            if (newPipe3 != pipe3)
                mmioWrite32(base, kDwc3Gusb3PipeCtl, newPipe3);
            uint32_t guctl = mmioRead32(base, kDwc3Guctl);
            if (!(guctl & (1u << 14)))
                mmioWrite32(base, kDwc3Guctl, guctl | (1u << 14));

            // Ensure xHCI is cleanly halted before SMMU route switch and AppleUSBXHCI::start().
            if ((usbcmd & 1u) || !(usbsts & 1u)) {
                mmioWrite32(base, capLen + 0x00u, usbcmd & ~1u);
                for (int i = 0; i < 50; i++) {
                    if (mmioRead32(base, capLen + 0x04u) & 1u)
                        break;
                    IOSleep(1);
                }
                IOLog("[x1e-usb]   %s halted for handoff: sts=%#x\n", desc.name, mmioRead32(base, capLen + 0x04u));
            }
            validMask[idx] = true;
            connectedMask[idx] = hasConnectedPort;
            validSids[validCount++] = desc.smmuSid;
        }

        map->release();
    }

    // Pass 2: enable Stage-1 Write-Back Inner-Shareable identity SMMU context for all halted USB controllers
    if (enableHost && enableSmmu && validCount > 0) {
        (void)setupUsbSmmuCoherency(validSids, validCount);
    }

    // Pass 2.5: optional raw xHCI probe (default off now that hardware+SMMU are verified)
    uint32_t runProbe = 0;
    PE_parse_boot_argn("x1e-usb-probe", &runProbe, sizeof(runProbe));
    if (enableHost && runProbe) {
        for (uint32_t idx = 0; idx < (uint32_t)(sizeof(kControllers) / sizeof(kControllers[0])); idx++) {
            if (validMask[idx] && connectedMask[idx]) {
                runRawXhciProbe(kControllers[idx]);
                break;
            }
        }
    }

    // Start permanent U3-resume guardian for all 3 DWC3 controllers before AppleUSBXHCI attaches
    if (enableHost && validCount > 0) {
        thread_t wth = THREAD_NULL;
        if (kernel_thread_start(usbU3GuardianThread, nullptr, &wth) == KERN_SUCCESS)
            thread_deallocate(wth);
    }

    // Pass 3: publish X1EUsbXhciNub for each valid controller
    uint32_t published = 0;
    for (uint32_t idx = 0; idx < (uint32_t)(sizeof(kControllers) / sizeof(kControllers[0])); idx++) {
        if (!validMask[idx])
            continue;
        const auto &desc = kControllers[idx];
        X1EUsbXhciNub *nub = OSTypeAlloc(X1EUsbXhciNub);
        if (nub && nub->initWithController(desc)) {
            if (nub->attach(IOService::getPlatform())) {
                nub->registerService();
                published++;
                IOLog("[x1e-usb] published %s (connected=%u)\n", desc.name, connectedMask[idx] ? 1u : 0u);
            }
        }
        OSSafeReleaseNULL(nub);
    }

    IOLog("[x1e-usb] X1EUsbManager done: %u/%u controllers published\n",
          published, (unsigned)(sizeof(kControllers) / sizeof(kControllers[0])));
#if X1E_USB4_HANDOFF
    setProperty("X1EUsb4XhciReserved", gBootIdle);
    setProperty("X1EUsb4ExcludedBus", (unsigned long long)gExcludedBus, 32);
#if X1E_USB4_PORT2
    setProperty("X1EUsb4BootState", x1e_usb4::bootStateName(bootState));
#endif
#endif
    if (published > 0) {
        retain();
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(diagThreadEntry, this, &th) == KERN_SUCCESS)
            thread_deallocate(th);
        else
            release();
    }
    registerService();
    return true;
}

extern "C" {
kern_return_t x1e_usb_xhci_start(kmod_info_t *, void *)
{
    IOLog("[x1e-usb] X1EUsbXhci loaded (AppleUSBXHCI sizeof=%u)\n", (unsigned)sizeof(X1EUsbXhci));
    return KERN_SUCCESS;
}

kern_return_t x1e_usb_xhci_stop(kmod_info_t *, void *)
{
#if X1E_USB_TOUCH_TEST
    if (gUsbTouchTestRegistered)
        sysctl_unregister_oid(&sysctl__debug_x1e_usb_touch_test);
#endif
    return KERN_SUCCESS;
}
}
