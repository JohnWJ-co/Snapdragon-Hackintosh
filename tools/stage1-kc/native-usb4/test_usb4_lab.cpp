/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test: the lab access stays inside one port's own registers. */
#include "X1EUsb4Lab.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <vector>
using namespace x1e_usb4;
struct Bus {
    std::map<uint32_t, uint32_t> gcc, tcsr, phy;
    uint32_t writes = 0;
    uint32_t gccRd(uint32_t o) { return gcc[o]; }
    void gccWr(uint32_t o, uint32_t v) { gcc[o] = v; ++writes; }
    uint32_t tcsrRd(uint32_t o) { return tcsr[o]; }
    void tcsrWr(uint32_t o, uint32_t v) { tcsr[o] = v; ++writes; }
    uint32_t phyRd(uint32_t o) { return phy[o]; }
    void phyWr(uint32_t o, uint32_t v) { phy[o] = v; ++writes; }
    uint32_t i2cRd(uint32_t) { return 0u; }
    void i2cWr(uint32_t, uint32_t) {}
    void udelay(uint32_t) {}
};

struct PinBus {
    std::map<uint32_t, uint32_t> gcc, pins;
    std::vector<uint32_t> outputs, delays;
    bool denyLow = false;
    unsigned disconnects = 0;
    uint32_t gccRd(uint32_t off) { return gcc[off]; }
    uint32_t rtrRd(uint32_t off) { assert(off == kRouterMcuCommand); return 0u; }
    void rtrWr(uint32_t off, uint32_t value) {
        assert(off == kRouterMcuCommand && value == 6u);
        ++disconnects;
    }
    uint32_t tlmmRd(uint32_t off) { return pins.at(off); }
    void tlmmWr(uint32_t off, uint32_t value) {
        assert((off & 0xFFFu) == 4u && disconnects == 1u);
        outputs.push_back(value);
        if (!denyLow || (value & kTlmmOutBit)) pins.at(off) = value;
    }
    void udelay(uint32_t us) { delays.push_back(us); }
};

static void checkRetimerPin(uint32_t port, uint32_t gpio, bool denyLow)
{
    PinBus b;
    R1BootState boot{};
    boot.powered = boot.phyOn = boot.mcuRunning = true;
    RetimerPinSample sample{};
    bool attached = true;
    auto probe = [&](uint32_t target, bool pulse) {
        const auto op = pulse ? RetimerPinOp::DisconnectAndReset : RetimerPinOp::Read;
        return retimerPin(b, target, boot, op, sample, [&] { return attached; });
    };
    assert(probe(0u, true) == kLabBadPlace);
    assert(probe(3u, false) == kLabBadPlace);
    const uint32_t cfg = gpio * 0x1000u;
    b.pins[cfg] = kTlmmOeBit;
    b.pins[cfg + 4u] = 0x83u;
    assert(probe(port, false) == kLabOk && sample.before == 0x83u);
    assert(probe(port, true) == kLabPhyOff);
    const uint32_t base = kPorts[port].gccBase;
    b.gcc[base + kOffGdscr] = 0xF822F800u;
    for (uint32_t clk : {kOffCfgAhbCbcr, kOffSysCbcr, kOffMasterCbcr, kOffAggreAxiCbcr})
        b.gcc[base + clk] = kCbcrEnable;
    b.gcc[base + kOffSysCbcr] |= kCbcrClkOff;
    assert(probe(port, true) == kLabPhyOff);
    b.gcc[base + kOffSysCbcr] = kCbcrEnable;
    for (uint32_t bad : {0u, 0x204u, 0xFFFFFFFFu}) {
        b.pins[cfg] = bad;
        assert(probe(port, true) != kLabOk);
    }
    b.pins[cfg] = kTlmmOeBit;
    b.pins[cfg + 4u] = 0x81u;
    assert(probe(port, true) == kLabReadOnly);
    assert(b.outputs.empty() && b.disconnects == 0u);
    b.pins[cfg + 4u] = 0x83u;
    attached = false;
    assert(probe(port, true) == kLabReadOnly && b.outputs.empty() && b.disconnects == 1u);
    attached = true;
    b.disconnects = 0u;
    b.denyLow = denyLow;
    assert(probe(port, true) == (denyLow ? kLabBus : kLabOk));
    assert((b.outputs == std::vector<uint32_t>{0x81u, 0x83u}));
    assert((b.delays == std::vector<uint32_t>{10000u, 60000u}));
    assert(sample.released == 0x83u);
}

static void checkDpRetry()
{
    using x1e_typec_dp::packPort;
    for (uint8_t orientation : {0, 1}) {
        bool pending = true;
        const uint32_t usb4 = packPort(orientation, 4, 0, 0xff00, false);
        assert(!takeDpRetimerReset(pending, 0, usb4, true));
        assert(!takeDpRetimerReset(pending, 2, usb4, true));
        assert(!takeDpRetimerReset(pending, 1, usb4, false));
        assert(!takeDpRetimerReset(pending, 1, 0u, true));
        assert(!takeDpRetimerReset(pending, 1, packPort(orientation, 2, 3, 0xff01, true), true));
        assert(!takeDpRetimerReset(pending, 1, packPort(orientation, 4, 0, 0x8087, false), true));
        assert(!takeDpRetimerReset(pending, 1, packPort(orientation, 4, 0, 0xff00, true), true));
        assert(takeDpRetimerReset(pending, 1, usb4, true));
        assert(!takeDpRetimerReset(pending, 1, usb4, true));
    }

    PinBus bus;
    const uint32_t base = kPorts[1].gccBase;
    bus.gcc[base + kOffGdscr] = 0xF822F800u;
    for (uint32_t clk : {kOffCfgAhbCbcr, kOffSysCbcr, kOffMasterCbcr, kOffAggreAxiCbcr})
        bus.gcc[base + clk] = kCbcrEnable;
    bus.pins[176u * 0x1000u] = kTlmmOeBit;
    bus.pins[176u * 0x1000u + 4u] = 3u;
    R1BootState boot{};
    boot.powered = boot.phyOn = boot.mcuRunning = boot.connected = true;
    RetimerPinSample pin{};
    auto pulse = [&](bool sameCable) {
        return retimerPin(bus, 1, boot, RetimerPinOp::ResetDisconnected, pin, [=] { return sameCable; });
    };
    assert(pulse(true) == kLabReadOnly && bus.outputs.empty());
    assert(r1McuDisconnect(bus, boot) == 0);
    assert(pulse(false) == kLabReadOnly && bus.outputs.empty());
    assert(pulse(true) == kLabOk && bus.disconnects == 1u);
    assert((bus.outputs == std::vector<uint32_t>{1u, 3u}));
    assert((bus.delays == std::vector<uint32_t>{10000u, 60000u}));
}

int main()
{
    checkDpRetry();
    checkRetimerPin(1u, 176u, false);
    checkRetimerPin(2u, 185u, false);
    checkRetimerPin(1u, 176u, true);
    Bus b;
    uint32_t x = 0, y = 0;
    b.gcc[0x2B0E4] = 2u;
    assert(labAccess(b, 1, 'g', 0xE4, false, 0, 0, false, x, y) == kLabOk && x == 2u && b.writes == 0);
    assert(labAccess(b, 1, 'g', 0xE4, true, 3, 0, false, x, y) == kLabOk && x == 2u && y == 0u && b.gcc[0x2B0E4] == 0u);
    b.tcsr[kTcsrRouteOff] = 7u;
    assert(labAccess(b, 1, 'c', 0, true, 2, 0, false, x, y) == kLabOk && b.tcsr[kTcsrRouteOff] == 5u);
    const uint32_t w = b.writes;
    assert(labAccess(b, 1, 'c', 0, true, 1, 0, false, x, y) == kLabReadOnly);  // another port's route
    assert(labAccess(b, 1, 'u', 0x4, true, 1, 1, false, x, y) == kLabReadOnly); // USB3 power domain
    assert(labAccess(b, 1, 'b', 0x24, true, 1, 1, false, x, y) == kLabReadOnly); // PHY power domain
    assert(labAccess(b, 1, 'g', 0x12C, true, 1, 1, false, x, y) == kLabBadPlace);
    assert(labAccess(b, 1, 'g', 0x2, false, 0, 0, false, x, y) == kLabBadPlace);
    assert(labAccess(b, 1, 'q', 0x3000, false, 0, 0, false, x, y) == kLabPhyOff);
    assert(labAccess(b, 1, 'q', 0x3600, true, 1, 1, true, x, y) == kLabBadPlace);
    assert(labAccess(b, 3, 'g', 0, false, 0, 0, false, x, y) == kLabBadPlace);
    assert(labAccess(b, 1, 'z', 0, false, 0, 0, false, x, y) == kLabBadPlace);
    assert(b.writes == w);
    std::puts("usb4 lab: ok");
}
