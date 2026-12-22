/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test: stopping a port never touches the router without its clocks, whatever step the start failed at. */
#include "X1EUsb4McuRuntime.h"
#include <cassert>
#include <cstdio>
#include <map>
using namespace x1e_usb4;
struct Bus {
    std::map<uint32_t, uint32_t> gcc, tcsr, phy, tlmm, rtr;
    uint32_t routerHits = 0;
    uint32_t port = 1u;
    uint32_t miscAtPhyStop = ~0u;
    uint32_t gccRd(uint32_t o) { return gcc[o]; }
    void gccWr(uint32_t o, uint32_t v) { gcc[o] = v; }
    uint32_t tcsrRd(uint32_t o) { return tcsr[o]; }
    void tcsrWr(uint32_t o, uint32_t v) { tcsr[o] = v; }
    void touch() { assert(routerReachable(*this, port)); ++routerHits; }
    uint32_t rtrRd(uint32_t o) { touch(); return rtr[o]; }
    void rtrWr(uint32_t o, uint32_t v) { touch(); rtr[o] = v; }
    uint32_t phyRd(uint32_t o) { return phy[o]; }
    void phyWr(uint32_t o, uint32_t v) {
        if (o == kQmpUsb4PcsOff + kPcsStartCtrl) miscAtPhyStop = gcc[kPorts[port].miscBcr];
        phy[o] = v;
    }
    uint32_t tlmmRd(uint32_t o) { return tlmm[o]; }
    void tlmmWr(uint32_t o, uint32_t v) { tlmm[o] = v; }
    uint32_t auxRd(uint32_t) { return 0u; }
    void auxWr(uint32_t, uint32_t) {}
    bool hasAux() const { return false; }
    void regPicture(uint32_t, const char *, bool) {}
    void udelay(uint32_t) {}
};
int main()
{
    const uint32_t g = kPorts[1].gccBase;
    const uint32_t clks[] = { kOffCfgAhbCbcr, kOffSysCbcr, kOffMasterCbcr, kOffAggreAxiCbcr };
    for (uint32_t port = 0; port < kPortCount; ++port) {
        Bus b;
        b.port = port;
        const PortHw &hw = kPorts[port];
        b.gcc[hw.gccBase + kOffGdscr] = 0xF822F800u;
        for (uint32_t clk : clks) b.gcc[hw.gccBase + clk] = kCbcrEnable;
        R1BootState st{};
        st.powered = st.phyOn = true;
        r1PowerOffPort(b, port, st);
        assert(b.routerHits && !st.phyOn && b.miscAtPhyStop == kMiscAllMask);
        assert(b.gcc[hw.miscBcr] == 0u && b.gcc[hw.gccBase + kOffGdscr] == 0xF822F800u);
    }
    for (uint32_t mode = 0; mode < 16u; ++mode) {
        for (int broken = -1; broken < 6; ++broken) { // -1 all fine, 0..3 a dead clock, 4 domain off, 5 core held in reset
            Bus b;
            b.gcc[g + kOffGdscr] = broken == 4 ? 0x6822F800u : 0xF822F800u;
            b.gcc[g + kOffBcr] = broken == 5 ? 1u : 0u;
            for (int i = 0; i < 4; ++i) b.gcc[g + clks[i]] = i == broken ? (kCbcrEnable | kCbcrClkOff) : kCbcrEnable;
            R1BootState st{};
            st.powered = true;
            st.phyOn = broken < 0;
            r1PowerOffPort(b, 1u, st, mode);
            if (broken < 0) assert(b.miscAtPhyStop == ((mode & kOffHoldMisc) ? kMiscAllMask : 0u));
            assert(!st.powered && (b.routerHits > 0) == (broken < 0));
            const uint32_t once = b.routerHits;
            r1PowerOffPort(b, 1u, st, mode); // a second stop does nothing
            assert(b.routerHits == once && !routerReachable(b, 1u));
            assert(b.gcc[kPorts[1].miscBcr] == 0u && b.gcc[kPorts[1].pcieTunnelBcr] == 0u); // no reset left held
        }
    }
    std::puts("usb4 off: ok");
}
