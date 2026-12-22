/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4RegLog.h: read-only pictures of a port's PHY, clocks, pins and retimer, taken at fixed points of a USB4 start.
 * Two of them (a port fresh from boot, and one that carried a display) can be compared line by line: debug.x1e_usb4_reglog.
 */
#pragma once

#include "X1EUsb4McuRuntime.h"
#include "X1EUsb4Retimer.h"

#include <stdint.h>

namespace x1e_usb4 {

enum class RegWindow : uint8_t { Phy, Usb4Phy, Gcc, Usb30, PhyReset, Tcsr, Tlmm, PortReset };

struct RegSpan {
    const char *name;
    RegWindow   window;
    uint32_t    base;  // offset inside the window
    uint16_t    words;
};

// Only blocks the drivers already read or write; no guessing at holes in the map.
static constexpr RegSpan kRegSpans[] = {
    {"com",     RegWindow::Phy,      0x0000u, 8u},
    {"aon",     RegWindow::Phy,      0x0104u, 1u},
    {"txa",     RegWindow::Phy,      0x0400u, 0x128u / 4u},
    {"rxa",     RegWindow::Phy,      0x0600u, 0x318u / 4u},
    {"txb",     RegWindow::Phy,      0x0A00u, 0x128u / 4u},
    {"rxb",     RegWindow::Phy,      0x0C00u, 0x318u / 4u},
    {"u3pll",   RegWindow::Phy,      0x1000u, 0x200u / 4u},
    {"u3pcs",   RegWindow::Phy,      0x1400u, 0x200u / 4u},
    {"dppll",   RegWindow::Phy,      0x2000u, 0x200u / 4u},
    {"dpphy",   RegWindow::Phy,      0x2200u, 0x0E0u / 4u},
    {"u4pll",   RegWindow::Usb4Phy,  0x3000u, 0x200u / 4u},
    {"u4pcs",   RegWindow::Usb4Phy,  0x3400u, 0x200u / 4u},
    {"gccu4",   RegWindow::Gcc,      0x0000u, 0x0F0u / 4u},
    {"gccu3",   RegWindow::Usb30,    0x0000u, 0x080u / 4u},
    {"gccrst",  RegWindow::PhyReset, 0x0000u, 0x028u / 4u},
    {"route",   RegWindow::Tcsr,     kTcsrRouteOff, 1u},
    {"pins",    RegWindow::Tlmm,     0x0000u, 6u},
    {"portrst", RegWindow::PortReset, 0x0000u, 3u}, // MISC resets, tunnel reset, reference clock
};

constexpr uint32_t regLogWords()
{
    uint32_t n = 0;
    for (const RegSpan &s : kRegSpans) n += s.words;
    return n;
}

struct RegPicture {
    uint32_t seq = 0; // 0 = empty
    uint32_t port = 0;
    const char *point = "";
    int      retimerRc = -1;
    uint8_t  retimer[64] = {};
    uint32_t words[regLogWords()] = {};
};

template <class Bus>
inline void takeRegPicture(Bus &bus, uint32_t port, const char *point, bool usb4PhyOn, uint32_t seq, RegPicture &pic)
{
    const PortRuntimeCfg *cfg = portRuntimeCfg(port);
    if (!cfg) return;
    const PortHw &hw = kPorts[port];
    pic.seq = 0;
    pic.port = port;
    pic.point = point;
    uint32_t n = 0;
    for (const RegSpan &s : kRegSpans) {
        for (uint32_t i = 0; i < s.words; ++i) {
            const uint32_t off = s.base + i * 4u;
            uint32_t v = 0u;
            switch (s.window) {
            case RegWindow::Phy:      v = bus.phyRd(off); break;
            case RegWindow::Usb4Phy:  v = usb4PhyOn ? bus.phyRd(off) : 0u; break;
            case RegWindow::Gcc:      v = bus.gccRd(hw.gccBase + off); break;
            case RegWindow::Usb30:    v = bus.gccRd(cfg->usb30Gdscr - 4u + off); break;
            case RegWindow::PhyReset: v = bus.gccRd(cfg->usb3PhyBcr + off); break;
            case RegWindow::Tcsr:     v = bus.tcsrRd(off); break;
            case RegWindow::Tlmm: {
                const SidebandPins &p = kSidebandPins[port];
                const uint16_t pins[3] = {p.rx, p.txa, p.txb};
                v = bus.tlmmRd(uint32_t(pins[i / 2u]) * 0x1000u + (i & 1u) * 4u);
                break;
            }
            case RegWindow::PortReset:
                v = i == 0u ? bus.gccRd(hw.miscBcr) : i == 1u ? bus.gccRd(hw.pcieTunnelBcr) :
                    cfg->tcsrClkrefOff ? bus.tcsrRd(cfg->tcsrClkrefOff) : 0u;
                break;
            }
            pic.words[n++] = v;
        }
    }
    pic.retimerRc = 0;
    for (uint8_t at = 0; at < sizeof(pic.retimer) && pic.retimerRc == 0; at = uint8_t(at + 16u))
        pic.retimerRc = geniI2cXfer(bus, kPs8830Addr, &at, 1u, pic.retimer + at, 16u);
    pic.seq = seq;
}

} // namespace x1e_usb4
