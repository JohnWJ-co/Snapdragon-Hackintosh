// SPDX-License-Identifier: MIT
// The USB3 half of the Type-C combo PHYs across a power cut.
//
// Nothing in macOS sets these PHYs up: they run with what the firmware left in them. After their power domain was off, ports still saw
// USB2 devices but no USB3 link came up any more (measured on a Yoga Slim 7x), although the domain keeps its flip-flops. So the
// registers are copied before the cut and the PHY is reset, written back and started again afterwards, the way the USB4 driver already
// returns a port to USB3 (X1EUsb4Qmp.h). Addresses and resets come from x1e80100.dtsi and gcc-x1e80100.c.
#pragma once

#include "X1EUsbClocks.hpp"
#include "../native-usb4/X1EUsb4Qmp.h"

namespace X1EUsbSleep {

struct Phy {
    uint64_t phys;
    uint32_t resetUsb3, resetDp;   // GCC
    unsigned domain;               // index into kDomains
};

static constexpr Phy kPhys[3] = {   // by Type-C port
    { x1e_usb4::kQmpPort0Phys, 0x50000u, 0x50010u, 4u },
    { x1e_usb4::kQmpPort1Phys, 0x2A000u, 0x2A010u, 5u },
    { x1e_usb4::kQmpPort2Phys, 0xA3000u, 0xA3010u, 6u },
};

// Before stopClocks(). False if there is nothing to copy, as with a PHY in USB4 mode: its domain has to stay on.
template <class Bus>
static inline bool savePhy(Bus &bus, x1e_usb4::QmpSnapshot &snap)
{
    snap.valid = false;   // a copy that was not used the last time is stale
    return x1e_usb4::qmpSaveShared(bus, snap);
}

struct PhyResult {
    int wrote;    // registers that had lost their value, -1 without a copy
    bool ready;   // the PHY reported that it runs
};

// After startClocks() and before the controller of the port is touched.
template <class Bus>
static inline PhyResult restorePhy(Bus &bus, const Phy &phy, x1e_usb4::QmpSnapshot &snap)
{
    using namespace x1e_usb4;
    if (!snap.valid) return { -1, false };
    const uint32_t usb3 = bus.gccRd(phy.resetUsb3) & ~1u, dp = bus.gccRd(phy.resetDp) & ~1u;
    bus.gccWr(phy.resetUsb3, usb3 | 1u);
    bus.gccWr(phy.resetDp, dp | 1u);
    bus.udelay(20u);
    bus.gccWr(phy.resetDp, dp);
    bus.gccWr(phy.resetUsb3, usb3);
    bus.udelay(20u);
    PhyResult r = { qmpRestoreShared(bus, snap), false };
    for (unsigned t = 0; t < 1000u && !r.ready; ++t) {
        r.ready = !(bus.phyRd(kQmpUsb3PcsOff + kPcsStatus1) & kPcsPhyStatusBit);
        if (!r.ready) bus.udelay(10u);
    }
    return r;
}

} // namespace X1EUsbSleep
