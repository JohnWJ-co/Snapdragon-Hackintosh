/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4Lab.h: one register at a time, for finding out on the live machine why a stopped port does not start again.
 * Only this port's own USB4 clocks, resets, route bit, PHY and retimer can be reached. No raw router access.
 */
#pragma once

#include "X1EUsb4McuRuntime.h"
#include "X1EUsb4Retimer.h"
#include "../native-display/X1EPanPort.h"

#include <stdint.h>

namespace x1e_usb4 {

enum : int { kLabOk = 0, kLabBadPlace = -1, kLabReadOnly = -2, kLabPhyOff = -3, kLabBus = -4 };

struct RetimerPinSample {
    uint32_t cfg = 0, before = 0, low = 0, released = 0;
};

// Only the left lower port has reproduced a DP → USB4 stall cured by this pulse.
// The USB4 owner consumes the handoff once, even if the pulse fails.
inline bool takeDpRetimerReset(bool &pending, uint32_t port, uint32_t panWord, bool gen3Stalled)
{
    const auto cable = x1e_typec_dp::unpackPort(panWord);
    if (!pending || port != 1u || !gen3Stalled || !cable.valid || cable.mux != 4u ||
        cable.svid != 0xff00u || cable.hpd || cable.pinAssign != 0u) return false;
    pending = false;
    return true;
}

enum class RetimerPinOp { Read, DisconnectAndReset, ResetDisconnected };

// Yoga Slim 7x DT: active-low PS8830 resets. Port 0 is on the PMIC and has no TLMM entry here.
// The caller owns the port lock and checks for a stalled USB4 link before requesting a pulse.
template <class Bus, class StillStalled>
inline int retimerPin(Bus &bus, uint32_t port, R1BootState &boot, RetimerPinOp op, RetimerPinSample &pin,
                      StillStalled stillStalled)
{
    if (port != 1u && port != 2u) return kLabBadPlace;
    const uint32_t cfg = (port == 1u ? 176u : 185u) * 0x1000u;
    const uint32_t io = cfg + 4u;
    pin.cfg = bus.tlmmRd(cfg);
    pin.before = bus.tlmmRd(io);
    if (pin.cfg == 0xFFFFFFFFu || pin.before == 0xFFFFFFFFu) return kLabBus;
    if (op == RetimerPinOp::Read) return kLabOk;

    // Only use a GPIO already driving reset high. Never take over the pin mux or change drive strength.
    if ((pin.cfg & (kTlmmFuncMask | kTlmmOeBit)) != kTlmmOeBit || !(pin.before & kTlmmOutBit))
        return kLabReadOnly;
    if (!boot.powered || !boot.phyOn || !boot.mcuRunning || !routerReachable(bus, port)) return kLabPhyOff;
    if (op == RetimerPinOp::DisconnectAndReset && r1McuDisconnect(bus, boot) != 0) return kLabBus;
    if (boot.connected) return kLabReadOnly;
    // Disconnect can wait up to 500 ms. Recheck the cable and pin before driving the line.
    if (!stillStalled() || !routerReachable(bus, port) || bus.tlmmRd(cfg) != pin.cfg || bus.tlmmRd(io) != pin.before)
        return kLabReadOnly;

    bus.tlmmWr(io, pin.before & ~kTlmmOutBit);
    bus.udelay(10000u); // Port 1 recovered with a 10 ms pulse and 60 ms to restart.
    pin.low = bus.tlmmRd(io);
    bus.tlmmWr(io, pin.before); // Release even if the low readback failed.
    bus.udelay(60000u);
    pin.released = bus.tlmmRd(io);
    if ((pin.low & kTlmmOutBit) || pin.released == 0xFFFFFFFFu || !(pin.released & kTlmmOutBit))
        return kLabBus;
    return kLabOk;
}

// win: g USB4 clocks, m MISC resets, t tunnel reset, u USB3 clocks (read), b PHY resets, c route, q PHY, i retimer
template <class Bus>
inline int labAccess(Bus &bus, uint32_t port, char win, uint32_t off, bool write, uint32_t mask, uint32_t val,
                     bool usb4PhyOn, uint32_t &before, uint32_t &after)
{
    before = after = 0u;
    const PortRuntimeCfg *cfg = portRuntimeCfg(port);
    if (!cfg) return kLabBadPlace;
    const PortHw &hw = kPorts[port];
    if (win == 'i') {
        if (off >= 0x40u) return kLabBadPlace;
        const uint8_t reg = uint8_t(off);
        uint8_t v = 0u;
        if (geniI2cXfer(bus, kPs8830Addr, &reg, 1u, &v, 1u) != 0) return kLabBus;
        before = after = v;
        if (!write) return kLabOk;
        const uint8_t pkt[2] = { reg, uint8_t((v & ~mask) | (val & mask)) };
        if (geniI2cXfer(bus, kPs8830Addr, pkt, 2u, static_cast<uint8_t *>(nullptr), 0u) != 0) return kLabBus;
        if (geniI2cXfer(bus, kPs8830Addr, &reg, 1u, &v, 1u) != 0) return kLabBus;
        after = v;
        return kLabOk;
    }
    if (off & 3u) return kLabBadPlace;
    uint32_t at = 0u;
    uint32_t allowed = 0xFFFFFFFFu;
    enum { Gcc, Tcsr, Phy } space = Gcc;
    switch (win) {
    case 'g': if (off > 0x128u) return kLabBadPlace; at = hw.gccBase + off; break;
    case 'm': if (off) return kLabBadPlace; at = hw.miscBcr; allowed = kMiscAllMask; break;
    case 't': if (off) return kLabBadPlace; at = hw.pcieTunnelBcr; allowed = kBcrAssert; break;
    case 'u': if (off >= 0x80u) return kLabBadPlace; at = cfg->usb30Gdscr - 4u + off; allowed = 0u; break;
    case 'b': if (off > 0x24u) return kLabBadPlace; at = cfg->usb3PhyBcr + off; allowed = off <= 0x10u ? kBcrAssert : 0u; break;
    case 'c': if (off) return kLabBadPlace; space = Tcsr; at = kTcsrRouteOff; allowed = 1u << hw.tcsrRouteBit; break;
    case 'q':
        if (off >= 0x3600u) return kLabBadPlace;
        if (off >= 0x3000u && !usb4PhyOn) return kLabPhyOff;
        space = Phy; at = off; allowed = 0xFFu; break;
    default: return kLabBadPlace;
    }
    auto rd = [&] { return space == Gcc ? bus.gccRd(at) : space == Tcsr ? bus.tcsrRd(at) : bus.phyRd(at); };
    before = after = rd();
    if (!write) return kLabOk;
    if (mask & ~allowed) return kLabReadOnly;
    const uint32_t v = (before & ~mask) | (val & mask);
    if (space == Gcc) bus.gccWr(at, v);
    else if (space == Tcsr) bus.tcsrWr(at, v);
    else bus.phyWr(at, v & 0xFFu);
    bus.udelay(50u);
    after = rd();
    return kLabOk;
}

} // namespace x1e_usb4
