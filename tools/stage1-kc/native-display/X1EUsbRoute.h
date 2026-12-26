/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// USB3 on a Type-C port: which way round, and off while somebody else has the lanes.
//
// The four high-speed lane pairs of a port belong to one combo PHY that USB3, DisplayPort and USB4 share, with a PS8830 retimer in
// front of it. The firmware sets both up once, for what is plugged in at boot. Three things have to be done after that:
//
// - A plug carries USB3 on one of two halves. When it goes in the other way round, PHY and retimer have to be switched. The PHY is
//   restarted for it. Only changing the selection worked on most plugs, but left one without USB3 (measured on a Yoga Slim 7x).
// - The retimer does not come back from four DisplayPort lanes by new register values. The port then finds no USB3 device any more,
//   whichever way round, and restarting or resetting the PHY does not help (measured on both left ports). So the retimer is reset
//   when the plug is out, and disconnected until the next one. Linux does the same.
// - A display with four lanes, or USB4, resets the USB3 half of the PHY, and the pipe clock of the USB controller stops with it.
//   Software that writes to the USB3 root port just then gets no answer (GSTS.CSRTimeout), and after that the whole controller stays
//   silent, USB2 included, until the next boot (measured on the left rear port, twice). So the root port is disabled first and the
//   controller gets its pipe clock from the crystal until USB3 has the lanes back.
//
// Register facts: phy-qcom-qmp-combo.c, ps883x.c, gcc-x1e80100.c, xHCI 1.2 section 5.4.8. The resting values were read on the machine.
#pragma once
#include "X1EPanPort.h"
#include "../native-usb4/X1EUsb4Qmp.h"

namespace x1e_usb_route {

using x1e_typec_dp::PanPortInfo;

// Offsets in the combo PHY. Each register holds one byte and reads it back four times.
static constexpr uint32_t kPhyTypec = 0x0010u, kPcsReset = 0x1400u, kPcsStatus = 0x1414u, kPcsPower = 0x1440u, kPcsStart = 0x1444u;
static constexpr uint32_t kPhyNotReady = 0x40u;
// The part that is common to all users, while neither DisplayPort nor USB4 has the PHY. The USB4 half is not read, it may be without a
// clock: the clamp says that it is off.
struct Resting { uint16_t off; uint8_t value; };
static constexpr Resting kResting[] = {
    {0x0000, 3}, {0x0004, 0}, {0x0008, 1},   // USB3+DP mode, no reset, power
    {0x0104, 1},                             // USB4 clamped
};
// Where the controller gets its pipe clock from (GCC_USB3_x_PHY_PIPE_CLK_SRC).
static constexpr uint32_t kPipePhy = 0u, kPipeCrystal = 2u;

static inline uint32_t fourTimes(uint8_t value) { return value * 0x01010101u; }

// PORTSC of the USB3 root port.
enum : uint32_t { kPlsDisabled = 4, kPlsRxDetect = 5, kPlsInactive = 6, kPlsPolling = 7, kPlsCompliance = 10 };
static constexpr uint32_t kPortConnected = 1u, kPortEnabled = 1u << 1, kPortReset = 1u << 4, kPortPower = 1u << 9, kPortWriteLink = 1u << 16;
static constexpr uint32_t kPortKeep = 0x0e00c200u;   // power, indicator, wake bits: read, change and write back
static inline uint32_t linkState(uint32_t portsc) { return (portsc >> 5) & 15u; }
static inline bool lanesUp(uint32_t portsc) { return (portsc & kPortConnected) && linkState(portsc) <= 3u; }

enum class Goal : uint8_t { Leave, Run, Park };
static inline Goal goalFor(const PanPortInfo &port)
{
    if (!port.valid) return Goal::Leave;
    if (port.mux <= 1u || (port.mux == 3u && port.svid == 0xff01u)) return Goal::Run;   // nothing, USB3, USB3 + two DP lanes
    return port.mux == 2u ? Goal::Park : Goal::Leave;                                   // four DP lanes; the USB4 driver asks by itself
}

// Connected, USB3 and two DP lanes: what the firmware uses for every plug. All zero is disconnected.
static inline void retimerFor(const PanPortInfo &port, uint8_t target[3])
{
    const bool open = port.mux == 0u;
    target[0] = open ? 0u : uint8_t(0x21u | ((port.orientation & 1u) << 1));
    target[1] = open ? 0u : 0x85u;
    target[2] = 0u;
}

enum class Result : uint8_t {
    None,       // never tried
    Same,       // runs, and both chips already had this orientation
    Started,    // set up for this plug and started
    Linked,     // a USB3 device is connected, so the orientation is right
    Parked,     // off, others may use the lanes
    Training,   // a link is coming up or going down
    PhyOff,     // no power or clock
    PhyBusy,    // the PHY is set up for something else
    Retimer,    // the retimer did not answer or did not keep the value
    Phy,        // the PHY did not keep the orientation or did not start
    Clock,      // the pipe clock did not switch
    Port,       // the root port did not follow
};

static inline const char *name(Result r)
{
    static const char *const names[] = {"-", "same", "started", "linked", "parked", "training", "phy-off", "phy-busy", "retimer-error",
                                        "phy-error", "clock-error", "port-error"};
    return names[unsigned(r)];
}

struct Trace {
    uint32_t portsc = 0, typec = 0, bad = 0;
    uint16_t restored = 0, waitedUs = 0;
    uint8_t before[3] = {}, after[3] = {};
    int8_t reset = 0;   // of the retimer: 1 done, -1 the pin did not follow
};

// What is known about the two chips of a port.
struct Saved {
    bool clean = false;   // the retimer has been reset and has carried nothing since
    bool valid = false;   // the USB3 set-up of the firmware, taken before anybody else had the PHY
    uint8_t value[x1e_usb4::kQmpSharedWords] = {};
};

template <class F>
static inline void eachShared(F &&f)
{
    uint32_t n = 0;
    for (const auto &r : x1e_usb4::kQmpSharedRanges)
        for (uint32_t i = 0; i < r.words; ++i, ++n)
            if (!x1e_usb4::qmpPcsControl(r.base + i * 4u)) f(r.base + i * 4u, n);
}

// Bus: powered(), portsc(), portscWr(value), phyRd(off), phyWr(off, value), pipe(), pipeWr(value), retimerRd(uint8_t[3]),
// retimerWr(reg, value), retimerReset(), delay(us). The three for the retimer return 0 if ok.
template <class Bus>
static inline bool common(Bus &bus, uint32_t &bad)
{
    for (const auto &r : kResting) {
        const uint32_t now = bus.phyRd(r.off);
        if (now == fourTimes(r.value)) continue;
        bad = (uint32_t(r.off) << 16) | (now & 0xffffu);
        return false;
    }
    return true;
}

template <class Bus>
static inline bool running(Bus &bus)
{
    return bus.phyRd(kPcsReset) == 0u && bus.phyRd(kPcsPower) == fourTimes(1u) && bus.phyRd(kPcsStart) == fourTimes(3u) &&
           (bus.pipe() & 3u) == kPipePhy;
}

template <class Bus>
static inline bool waitLink(Bus &bus, bool disabled)
{
    for (unsigned i = 0; i < 100u; ++i) {
        if ((linkState(bus.portsc()) == kPlsDisabled) == disabled) return true;
        bus.delay(20u);
    }
    return false;
}

template <class Bus>
static inline bool portOff(Bus &bus)
{
    const uint32_t now = bus.portsc();
    if (linkState(now) == kPlsDisabled) return true;
    bus.portscWr((now & kPortKeep) | kPortEnabled);   // writing 1 disables
    return waitLink(bus, true);
}

// Off, for others to use the lanes. May be called again, and also when they already have them.
template <class Bus>
static inline Result park(Bus &bus, Saved &saved, Trace &t)
{
    t = Trace{};
    saved.clean = false;
    if (!bus.powered()) return Result::PhyOff;
    t.portsc = bus.portsc();
    const bool ours = common(bus, t.bad);
    const bool on = ours && running(bus);
    if (on && !saved.valid) {
        eachShared([&](uint32_t off, uint32_t n) { saved.value[n] = uint8_t(bus.phyRd(off)); });
        saved.valid = true;
    }
    // While the PHY runs, the port comes first. Otherwise there is no clock for the port before the crystal is selected.
    const bool off = on && portOff(bus);
    bus.pipeWr(kPipeCrystal);
    if ((bus.pipe() & 3u) != kPipeCrystal) return Result::Clock;
    if (!off && !portOff(bus)) return Result::Port;
    if (ours) {
        bus.phyWr(kPcsReset, 1u);
        bus.phyWr(kPcsStart, 0u);
    }
    return Result::Parked;
}

// On, for the plug that is in now. An open port keeps the orientation of the PHY, but its retimer is reset and disconnected.
template <class Bus>
static inline Result run(Bus &bus, const PanPortInfo &port, Saved &saved, Trace &t)
{
    t = Trace{};
    if (!bus.powered()) return Result::PhyOff;
    t.portsc = bus.portsc();
    if (!common(bus, t.bad)) return Result::PhyBusy;
    t.typec = bus.phyRd(kPhyTypec);
    if ((t.typec & ~0x01010101u) != 0x02020202u) {
        t.bad = (kPhyTypec << 16) | (t.typec & 0xffffu);
        return Result::PhyBusy;
    }
    const bool open = port.mux == 0u, on = running(bus);
    const uint8_t flipped = open ? uint8_t(t.typec & 1u) : port.orientation;
    const uint8_t select = uint8_t(2u | flipped);
    const bool rightWay = t.typec == fourTimes(select);
    const uint32_t link = linkState(t.portsc);
    if (open && !on && !saved.valid) return Result::Same;   // nobody has started it, and nobody has stopped it
    if (!open && rightWay && lanesUp(t.portsc)) return Result::Linked;
    if (on) {
        // The device of the previous plug may still be on its way out. A link that trains on the right lanes is left to finish.
        if ((t.portsc & (kPortConnected | kPortReset)) || !(t.portsc & kPortPower)) return Result::Training;
        if (rightWay && link != kPlsRxDetect && link != kPlsDisabled && link != kPlsInactive && link != kPlsCompliance)
            return Result::Training;
    }

    if (bus.retimerRd(t.before)) return Result::Retimer;
    uint8_t target[3];
    retimerFor(port, target);
    const auto matches = [&](const uint8_t (&value)[3]) {
        return value[0] == target[0] && value[1] == target[1] && value[2] == target[2];
    };
    const bool clean = saved.clean && !(t.before[0] | t.before[1] | t.before[2]);
    // A port that the system has given up on is started again as well.
    if (on && rightWay && link == kPlsRxDetect && matches(t.before) && (clean || !open)) {
        for (unsigned i = 0; i < 3u; ++i) t.after[i] = t.before[i];
        return Result::Same;
    }

    Trace stop;
    const Result stopped = park(bus, saved, stop);
    if (stopped != Result::Parked) return stopped;
    if (!clean) {
        // Without the pin at least disconnect. That is enough after USB4, but not after a display.
        t.reset = bus.retimerReset() ? -1 : 1;
        for (uint8_t reg = 3u; reg--;)
            if (bus.retimerWr(reg, 0u)) return Result::Retimer;
        if (t.reset < 0) bus.delay(50000u);
    }
    if (!open) {
        // Register 0 comes last, it announces the connection.
        static constexpr uint8_t order[3] = {1u, 2u, 0u};
        for (uint8_t reg : order)
            if (bus.retimerWr(reg, target[reg])) return Result::Retimer;
        bus.delay(30000u);
    }
    if (bus.retimerRd(t.after) || !matches(t.after)) return Result::Retimer;

    bus.phyWr(kPhyTypec, select);
    t.typec = bus.phyRd(kPhyTypec);
    if (t.typec != fourTimes(select)) return Result::Phy;
    if (saved.valid)
        eachShared([&](uint32_t off, uint32_t n) {
            if (uint8_t(bus.phyRd(off)) == saved.value[n]) return;
            bus.phyWr(off, saved.value[n]);
            ++t.restored;
        });
    bus.phyWr(kPcsPower, 1u);
    bus.delay(20u);
    bus.phyWr(kPcsReset, 0u);
    bus.phyWr(kPcsStart, 3u);
    while ((bus.phyRd(kPcsStatus) & kPhyNotReady) && t.waitedUs < 10000u) {
        bus.delay(100u);
        t.waitedUs = uint16_t(t.waitedUs + 100u);
    }
    if (bus.phyRd(kPcsStatus) & kPhyNotReady) {
        t.bad = (kPcsStatus << 16) | (bus.phyRd(kPcsStatus) & 0xffffu);
        bus.phyWr(kPcsReset, 1u);
        bus.phyWr(kPcsStart, 0u);
        return Result::Phy;
    }
    bus.pipeWr(kPipePhy);
    if ((bus.pipe() & 3u) != kPipePhy) return Result::Clock;
    bus.portscWr((bus.portsc() & kPortKeep) | kPortWriteLink | (kPlsRxDetect << 5));
    if (!waitLink(bus, false)) return Result::Port;
    saved.clean = open && (clean || t.reset > 0);
    return Result::Started;
}

// When to try. Failures are tried again for a while and then left until the next plug. The caller waits while a display or USB4 still
// holds the port, that costs no tries.
struct Port {
    static constexpr uint8_t kMaxTries = 25;   // 5 s at the 200 ms of the poll thread

    PanPortInfo plug{};
    bool pending = false;
    uint8_t tries = 0;
    uint32_t started = 0;
    Result last = Result::None;
    Trace trace{};

    Goal goal() const { return goalFor(plug); }

    void notify(const PanPortInfo &now)
    {
        // The controller repeats what it already reported.
        const bool repeated = now.valid && plug.valid && now.mux == plug.mux && now.svid == plug.svid && now.orientation == plug.orientation;
        plug = now;
        if (!repeated) recheck();
    }

    void recheck()
    {
        pending = goal() != Goal::Leave;
        tries = 0;
    }

    void done(Result r, const Trace &t)
    {
        last = r;
        trace = t;
        if (r == Result::Started) ++started;
        const bool settled = r == Result::Same || r == Result::Started || r == Result::Linked || r == Result::Parked;
        pending = !settled && ++tries < kMaxTries;
    }
};

} // namespace x1e_usb_route
