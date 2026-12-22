/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test: a port that carried USB4 must look to USB3 / DP exactly as it did before. */
#include "X1EUsb4Qmp.h"
#include "X1EUsb4Tlmm.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace x1e_usb4;

struct Bus {
    std::vector<uint32_t> phy = std::vector<uint32_t>(0x4000u / 4u), tlmm = std::vector<uint32_t>(0x100000u / 4u);
    uint32_t phyRd(uint32_t off) { return off == kQmpUsb4PcsOff + kPcsStatus1 ? 0u : phy[off / 4u] * 0x01010101u; }
    void phyWr(uint32_t off, uint32_t v) { phy[off / 4u] = v & 0xFFu; }
    uint32_t tlmmRd(uint32_t off) { return tlmm[off / 4u]; }
    void tlmmWr(uint32_t off, uint32_t v) { tlmm[off / 4u] = v; }
    uint32_t auxRd(uint32_t) { return 0u; }
    void auxWr(uint32_t, uint32_t) {}
    bool hasAux() const { return false; }
    void udelay(uint32_t) {}
};

int main()
{
    Bus bus;
    for (uint32_t off = 0x400u; off < 0x1600u; off += 4u) bus.phy[off / 4u] = (off * 7u / 4u) & 0xFFu;
    bus.phyWr(kComPhyModeCtrl, 3u);
    bus.phyWr(kComTypecCtrl, 2u);
    bus.phyWr(kComPowerDownCtrl, 1u);
    bus.phyWr(kComSwReset, 0u);
    bus.phyWr(kQmpUsb3PcsOff + kPcsStatus1, 0u);
    for (uint32_t pin : {172u, 173u, 174u}) bus.tlmmWr(pin * 0x1000u, 0x40u + pin);
    const std::vector<uint32_t> phy0 = bus.phy, tlmm0 = bus.tlmm;

    for (int cycle = 0; cycle < 2; ++cycle) {
        QmpSnapshot snap{};
        SidebandSnapshot pins{};
        assert(qmpSaveShared(bus, snap) && snap.valid);
        saveSidebandPins(bus, 1u, pins);
        uint32_t mode = 0, clamp = 0;
        assert(qmpUsb4Prepare(bus, mode, clamp) == 0);
        applySidebandPin(bus, 1u, SbPinStep::RxActive);
        applySidebandPin(bus, 1u, SbPinStep::TxaActive);
        applySidebandPin(bus, 1u, SbPinStep::TxbActive);
        for (uint32_t off = 0x400u; off < 0x1600u; off += 4u) bus.phy[off / 4u] = 0u; // reset pulse at power-on
        QmpPowerDiag diag{};
        assert(qmpUsb4PowerOn(bus, 0x6Fu, true, false, diag) == 0);

        QmpSnapshot second{}; // never copy USB4's own state
        assert(!qmpSaveShared(bus, second) && !second.valid && qmpRestoreShared(bus, second) == -1);

        qmpUsb4PowerOff(bus);
        applySidebandPin(bus, 1u, SbPinStep::Safe);
        for (uint32_t off = 0x400u; off < 0x1600u; off += 4u) bus.phy[off / 4u] = 0u; // reset pulse at power-off
        restoreSidebandPins(bus, 1u, pins);
        assert(qmpRestoreShared(bus, snap) > 0 && !snap.valid && !pins.valid);

        assert(bus.tlmm == tlmm0);
        for (uint32_t off = 0; off < 0x120u; off += 4u) assert(bus.phy[off / 4u] == phy0[off / 4u]);
        for (const QmpRange &r : kQmpSharedRanges)
            for (uint32_t i = 0; i < r.words; ++i)
                if (r.base + i * 4u != kQmpUsb3PcsOff + kPcsStatus1)
                    assert(bus.phy[r.base / 4u + i] == phy0[r.base / 4u + i]);
    }
    std::puts("usb4 handback: ok");
}
