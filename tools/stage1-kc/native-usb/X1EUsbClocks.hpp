// SPDX-License-Identifier: MIT
// The USB clocks that stop during system sleep.
//
// Only the clocks: the power domains stay on. Linux marks all nine USB domains PWRSTS_RET_ON (gcc-x1e80100.c), so software never
// collapses them there, and collapsing just the idle ones on a Yoga Slim 7x left all three controllers unable to reach memory until
// the next boot (measured). Offsets are relative to GCC and come from gcc-x1e80100.c; the clock list of a controller and the order
// "suspend the PHYs, wait, stop the clocks" from the usb nodes of x1e80100.dtsi and dwc3-qcom.c.
#pragma once

#include <stdint.h>

#include "../native-display/X1EBoardPower.h"

namespace X1EUsbSleep {

// What a Type-C controller is doing when the machine goes to sleep.
enum class PortUse : uint8_t {
    Foreign,    // still runs, belongs to USB4 or could not be read: hands off
    Attached,   // suspended, with a device plugged in
    Idle,       // suspended and empty
};

static constexpr PortUse portUse(uint32_t usbcmd, const uint32_t *portsc, unsigned ports)
{
    if (usbcmd & 1u) return PortUse::Foreign;
    for (unsigned i = 0; i < ports; ++i)
        if (portsc[i] & 1u) return PortUse::Attached;   // PORTSC.CCS
    return PortUse::Idle;
}

// debug.x1e_usb_sleep_mode. Each step includes the ones before it.
enum SleepMode : uint32_t {
    kModeOff = 0,
    kModePark = 1,            // empty controllers: PHYs suspended, internal clock gating on
    kModeHalt = 2,
    kModeIdleClocks = 3,      // + every clock of the empty controllers and of those without a driver
    kModeAttachedClocks = 4,  // + controllers with a device: PHYs suspended, controller clocks off
    kModeSharedClocks = 5,    // + the clocks of the USB interconnect
    kModeAttachedPhy = 6,     // + the PHY clocks of controllers with a device: USB3 devices drop off and enumerate again on wake
    kModeMax = kModeAttachedPhy,
};

enum ClockOwner : uint8_t { kClkPort0, kClkPort1, kClkPort2, kClkNoDriver, kClkShared };

struct Clock {
    uint32_t off;
    ClockOwner owner;
    bool phy;
    bool voted;   // other users may hold it on: do not wait for it to stop
};

// In the order they stop: within a controller the register interface goes last, the interconnect after all controllers. The 32 kHz
// sleep clocks and the PHYs' own pipe clocks are left alone.
static constexpr Clock kClocks[] = {
    // Type-C port 0 (0x0A600000)
    { 0x39060u, kClkPort0, true, false },      // phy aux
    { 0x39064u, kClkPort0, true, false },      // phy com aux
    { 0x39028u, kClkPort0, false, false },     // mock utmi
    { 0x39090u, kClkPort0, false, true },      // aggre axi
    { 0x39018u, kClkPort0, false, false },     // master
    { 0x3908Cu, kClkPort0, false, true },      // cfg noc axi
    // Type-C port 1 (0x0A800000)
    { 0xA1060u, kClkPort1, true, false },
    { 0xA1064u, kClkPort1, true, false },
    { 0xA1028u, kClkPort1, false, false },
    { 0xA1090u, kClkPort1, false, true },
    { 0xA1018u, kClkPort1, false, false },
    { 0xA108Cu, kClkPort1, false, true },
    // Type-C port 2 (0x0A000000)
    { 0xA2060u, kClkPort2, true, false },
    { 0xA2064u, kClkPort2, true, false },
    { 0xA2028u, kClkPort2, false, false },
    { 0xA2090u, kClkPort2, false, true },
    { 0xA2018u, kClkPort2, false, false },
    { 0xA208Cu, kClkPort2, false, true },
    // multiport controller (0x0A400000)
    { 0x17288u, kClkNoDriver, true, false },
    { 0x1728Cu, kClkNoDriver, true, false },
    { 0x17028u, kClkNoDriver, false, false },
    { 0x173D0u, kClkNoDriver, false, true },
    { 0x17018u, kClkNoDriver, false, false },
    { 0x173CCu, kClkNoDriver, false, true },
    // USB 2.0 controller (0x0A200000)
    { 0x29028u, kClkNoDriver, false, false },
    { 0x2928Cu, kClkNoDriver, false, true },
    { 0x29018u, kClkNoDriver, false, false },
    { 0x29288u, kClkNoDriver, false, true },
    // interconnect
    { 0x2D17Cu, kClkShared, false, true },     // aggre noc usb north axi
    { 0x2D174u, kClkShared, false, true },     // aggre noc usb south axi
    { 0x2D034u, kClkShared, false, true },     // aggre usb noc axi
    { 0x2D014u, kClkShared, false, true },     // sys noc usb axi
};
static constexpr unsigned kClockCount = sizeof(kClocks) / sizeof(kClocks[0]);
static_assert(kClockCount <= 32u, "the masks below hold one bit per clock");

// The clocks that may stop, one bit per entry of kClocks. use[] is indexed by Type-C port.
static inline uint32_t clocksToStop(uint32_t mode, const PortUse (&use)[3], bool phyDrivesDisplay)
{
    if (phyDrivesDisplay) return 0;
    const bool foreign = use[0] == PortUse::Foreign || use[1] == PortUse::Foreign || use[2] == PortUse::Foreign;
    uint32_t mask = 0;
    for (unsigned i = 0; i < kClockCount; ++i) {
        const Clock &c = kClocks[i];
        bool stop;
        if (c.owner == kClkShared)
            stop = mode >= kModeSharedClocks && !foreign;
        else if (c.owner == kClkNoDriver || use[c.owner] == PortUse::Idle)
            stop = mode >= kModeIdleClocks;
        else
            stop = use[c.owner] == PortUse::Attached && mode >= (c.phy ? kModeAttachedPhy : kModeAttachedClocks);
        if (stop) mask |= 1u << i;
    }
    return mask;
}

static constexpr uint32_t kCbcrEnable = 1u << 0;
static constexpr uint32_t kCbcrHwControl = 1u << 1;   // the hardware gates it: the status bit says nothing
static constexpr uint32_t kCbcrOff = 1u << 31;

struct ClockSave {
    uint32_t running;    // enabled before
    uint32_t stopped;    // stopped by us
    uint32_t timeouts;   // did not report the new state in time
    uint32_t orig[kClockCount];
};

static inline bool waitClock(const x1e_board_pwr::MmioBus &gcc, uint32_t off, bool wantOff)
{
    for (unsigned t = 0; t < 200u; ++t) {
        if (((gcc.rd32(gcc.ctx, off) & kCbcrOff) != 0u) == wantOff) return true;
        gcc.delayUs(gcc.ctx, 1u);
    }
    return false;
}

static inline void stopClocks(const x1e_board_pwr::MmioBus &gcc, uint32_t mask, ClockSave &sv)
{
    sv = {};
    for (unsigned i = 0; i < kClockCount; ++i) {
        const Clock &c = kClocks[i];
        const uint32_t v = sv.orig[i] = gcc.rd32(gcc.ctx, c.off);
        if (!(v & kCbcrEnable)) continue;
        sv.running |= 1u << i;
        if (!(mask & (1u << i))) continue;
        gcc.wr32(gcc.ctx, c.off, v & ~kCbcrEnable);
        sv.stopped |= 1u << i;
        if (c.voted || (v & kCbcrHwControl))
            (void)gcc.rd32(gcc.ctx, c.off);   // the write has arrived before the next clock goes
        else if (!waitClock(gcc, c.off, true))
            sv.timeouts |= 1u << i;
    }
}

// Has to come before any access to a controller: without its clocks a register read never completes.
static inline void startClocks(const x1e_board_pwr::MmioBus &gcc, ClockSave &sv)
{
    for (unsigned i = kClockCount; i-- > 0;) {
        if (!(sv.stopped & (1u << i))) continue;
        gcc.wr32(gcc.ctx, kClocks[i].off, sv.orig[i]);
        if (sv.orig[i] & kCbcrHwControl)
            (void)gcc.rd32(gcc.ctx, kClocks[i].off);
        else if (!waitClock(gcc, kClocks[i].off, false))
            sv.timeouts |= 1u << i;
    }
}

} // namespace X1EUsbSleep
