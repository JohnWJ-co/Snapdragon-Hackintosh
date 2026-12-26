/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// clang++ -std=c++17 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined test_usb_route.cpp -o /tmp/test-usb-route && /tmp/test-usb-route
#include "X1EUsbRoute.h"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

using namespace x1e_usb_route;
#define CHECK(c) do { if (!(c)) { std::printf("%d: %s\n", __LINE__, #c); std::exit(1); } } while (0)

namespace {
using Log = std::vector<std::string>;
constexpr uint32_t kIdle = 0x0e0002a0u, kOff = 0x0e000280u, kU0 = 0x0e001203u, kPolling = 0x0e0002e1u, kInactive = 0x0e0002c0u;

struct Bus {
    bool on = true, phyStuck = false, retimerStuck = false, clockStuck = false, portStuck = false, neverReady = false, pinStuck = false;
    bool worn = false;   // four DP lanes since the last reset: USB3 devices are not found
    uint32_t root = kIdle, source = kPipePhy;
    std::map<uint32_t, uint8_t> phy;
    uint8_t ps[3] = {0x21, 0x85, 0};
    int failRead = 0, failWrite = 0;   // fail the n-th access
    unsigned us = 0, readyAt = 0, connectedAt = 0;
    Log log;

    Bus()
    {
        uint8_t v = 0;
        eachShared([&](uint32_t off, uint32_t) { phy[off] = v = uint8_t(v * 5u + 3u); });
        for (auto &r : kResting) phy[r.off] = r.value;
        phy[kPhyTypec] = 2;
        phy[kPcsReset] = 0; phy[kPcsPower] = 1; phy[kPcsStart] = 3;
    }
    bool phyRuns() const
    {
        for (auto &r : kResting) if (phy.at(r.off) != r.value) return false;
        return phy.at(kPcsReset) == 0 && phy.at(kPcsPower) == 1 && phy.at(kPcsStart) == 3 && !neverReady && us >= readyAt;
    }
    bool clocked() const { return source == kPipeCrystal || phyRuns(); }
    // What killed the controller: an open root port without a clock.
    void check() const { CHECK(clocked() && (phyRuns() || linkState(root) == kPlsDisabled || portStuck)); }

    bool powered() { return on; }
    uint32_t portsc() { CHECK(on); return root; }
    void portscWr(uint32_t v)
    {
        CHECK(on && clocked() && !(v & 0x00fe0010u) && (v & kPortPower) && (v & kPortKeep) == (root & kPortKeep));
        const bool off = v & kPortEnabled;
        CHECK(off != bool(v & kPortWriteLink));
        log.push_back(off ? "off" : "detect");
        if (portStuck) return;
        if (off) root = kOff | (root & 1u);
        else { CHECK(linkState(root) == kPlsDisabled && linkState(v) == kPlsRxDetect && phyRuns()); root = kIdle; }
    }
    uint32_t phyRd(uint32_t off)
    {
        CHECK(on);
        if (off == kPcsStatus) return phyRuns() ? 0u : fourTimes(0x40);
        CHECK(phy.count(off));
        return fourTimes(phy[off]);
    }
    void phyWr(uint32_t off, uint32_t v)
    {
        CHECK(on && v < 0x100 && phy.count(off) && linkState(root) == kPlsDisabled && source == kPipeCrystal);
        for (auto &r : kResting) CHECK(off != r.off);
        if (off == kPhyTypec) log.push_back("phy" + std::to_string(v));
        else if (off == kPcsReset) log.push_back(v ? "stop" : "go");
        else if (off != kPcsStart && off != kPcsPower) log.push_back("value");
        if (off == kPhyTypec && phyStuck) return;
        if (off == kPcsReset && !v && ps[0] & 1) CHECK(us - connectedAt >= 30000);
        const bool ran = phyRuns();
        phy[off] = uint8_t(v);
        if (!ran && phyRuns()) readyAt = us + 300;
    }
    uint32_t pipe() { CHECK(on); return source | 0x100u; }
    void pipeWr(uint32_t v)
    {
        CHECK(on && (v == kPipePhy || v == kPipeCrystal) && (v == kPipeCrystal || phyRuns()));
        if (v != source) log.push_back(v ? "crystal" : "pipe");
        if (!clockStuck) source = v;
    }
    int retimerRd(uint8_t (&v)[3])
    {
        if (failRead && !--failRead) return -6;
        for (int i = 0; i < 3; ++i) v[i] = ps[i];
        return 0;
    }
    int retimerWr(uint8_t reg, uint8_t v)
    {
        CHECK(reg < 3 && !phyRuns());
        if (failWrite && !--failWrite) return -6;
        log.push_back("r" + std::to_string(reg));
        if (!retimerStuck) ps[reg] = v;
        if (!reg && v) connectedAt = us;
        return 0;
    }
    int retimerReset()
    {
        CHECK(!phyRuns() && linkState(root) == kPlsDisabled);
        log.push_back("reset");
        us += 70000;
        if (pinStuck) return -5;
        ps[0] = 2; ps[1] = 0x44; ps[2] = 0x80;   // whatever the chip starts with
        worn = false;
        return 0;
    }
    void delay(uint32_t t) { us += t; }
    bool is(uint8_t a, uint8_t b, uint8_t c) const { return ps[0] == a && ps[1] == b && ps[2] == c; }
    bool works(uint8_t flipped) const
    {
        return phyRuns() && source == kPipePhy && root == kIdle && phy.at(kPhyTypec) == 2 + flipped && is(uint8_t(0x21 | flipped << 1), 0x85, 0) && !worn;
    }
    bool open(uint8_t flipped) const
    {
        return phyRuns() && source == kPipePhy && root == kIdle && phy.at(kPhyTypec) == 2 + flipped && is(0, 0, 0) && !worn;
    }
};

PanPortInfo plug(uint8_t orientation, uint8_t mux, uint16_t svid = 0xff00)
{
    if (mux == 3 && svid == 0xff00) svid = 0xff01;
    return x1e_typec_dp::unpackPort(x1e_typec_dp::packPort(orientation, mux, mux == 3 ? 4 : 0, svid, false));
}
const PanPortInfo kOpen = plug(0, 0);

void testTurn()
{
    Bus b;
    Saved s;
    Trace t;
    // At boot nothing happens to what the firmware has set up, except for an open port.
    CHECK(run(b, plug(0, 1), s, t) == Result::Same && b.log.empty() && !s.valid && !s.clean && t.reset == 0);
    uint8_t last = 0;
    for (int i = 0; i < 50; ++i) {
        const uint8_t o = uint8_t(~i & 1);
        b.log.clear();
        CHECK(run(b, kOpen, s, t) == Result::Started && b.open(last) && s.clean && s.valid && t.reset == 1);
        CHECK(b.log == (Log{"off", "crystal", "stop", "reset", "r2", "r1", "r0", "phy" + std::to_string(2 + last), "go", "pipe", "detect"}));
        b.log.clear();
        CHECK(run(b, kOpen, s, t) == Result::Same && b.log.empty() && s.clean);
        CHECK(run(b, plug(o, i % 3 ? 1 : 3), s, t) == Result::Started && b.works(o) && !s.clean);
        CHECK(t.reset == 0 && t.restored == 0 && t.waitedUs >= 200 && t.waitedUs <= 400);
        CHECK(b.log == (Log{"off", "crystal", "stop", "r1", "r2", "r0", "phy" + std::to_string(2 + o), "go", "pipe", "detect"}));
        CHECK(t.after[0] == b.ps[0] && t.typec == fourTimes(uint8_t(2 + o)) && t.portsc == kIdle);
        b.log.clear();
        CHECK(run(b, plug(o, 1), s, t) == Result::Same && t.after[0] == b.ps[0]);
        CHECK(run(b, plug(o, 3), s, t) == Result::Same && b.log.empty());
        last = o;
    }
    // Turned without an open report in between
    CHECK(run(b, plug(uint8_t(1 - last), 1), s, t) == Result::Started && b.works(uint8_t(1 - last)) && t.reset == 1);
    CHECK(b.log == (Log{"off", "crystal", "stop", "reset", "r2", "r1", "r0", "r1", "r2", "r0", "phy" + std::to_string(3 - last), "go", "pipe", "detect"}));
    // A port that the system or the controller has given up on is started again, the right way round or not.
    for (uint32_t sc : {kOff, kInactive, 0x0e000340u})
        for (uint8_t o : {0, 1}) {
            Bus c;
            Saved n;
            c.root = sc;
            CHECK(run(c, plug(o, 1), n, t) == Result::Started && c.works(o));
            CHECK(run(c, kOpen, n, t) == Result::Started && c.open(o));
            c.root = sc;
            c.log.clear();
            CHECK(run(c, kOpen, n, t) == Result::Started && c.open(o) && n.clean && t.reset == 0);   // no second reset
            CHECK(run(c, kOpen, n, t) == Result::Same);
        }
}

// What a display or USB4 does with the PHY, and then gives back.
void borrow(Bus &b, bool usb4)
{
    CHECK(b.source == kPipeCrystal && linkState(b.root) == kPlsDisabled);
    if (usb4) { b.phy[0x0104] = 0; b.ps[0] = b.ps[1] = b.ps[2] = 0; } else { b.phy[0x0000] = 2; b.worn = true; }
    b.phy[0x0400 + 0x78] ^= 0x5a;
    b.phy[0x1000 + 0x10] ^= 0x81;
}
void giveBack(Bus &b) { b.phy[0x0104] = 1; b.phy[0x0000] = 3; }

void testPark()
{
    for (bool usb4 : {false, true})
        for (uint8_t o : {0, 1}) {
            Bus b;
            const auto firmware = b.phy;
            Saved s;
            Trace t;
            CHECK(park(b, s, t) == Result::Parked && s.valid && b.log == (Log{"off", "crystal", "stop"}) && t.portsc == kIdle);
            borrow(b, usb4);
            b.log.clear();
            // The owner asks once more, and the system may have opened the port again.
            CHECK(park(b, s, t) == Result::Parked && b.log.empty());
            b.root = kIdle;
            CHECK(park(b, s, t) == Result::Parked && b.log == Log{"off"} && b.phy[0x0400 + 0x78] != firmware.at(0x0400 + 0x78));
            b.log.clear();
            CHECK(run(b, plug(o, 1), s, t) == Result::PhyBusy && b.log.empty() && b.source == kPipeCrystal);
            giveBack(b);
            CHECK(run(b, plug(o, 1), s, t) == Result::Started && b.works(o) && t.restored == 2);
            CHECK(t.reset == 1);
            auto expected = firmware;
            expected[kPhyTypec] = uint8_t(2 + o);
            CHECK(b.phy == expected);
        }
    // An open port gets USB3 back as well, the way round it had. A clean retimer is not clean any more once it was lent.
    for (uint8_t sel : {2, 3}) {
        Bus b;
        Saved s;
        Trace t;
        b.phy[kPhyTypec] = sel;
        for (bool usb4 : {true, false}) {
            CHECK(park(b, s, t) == Result::Parked && !s.clean);
            borrow(b, usb4);
            giveBack(b);
            CHECK(run(b, kOpen, s, t) == Result::Started && b.open(uint8_t(sel - 2)) && t.reset == 1 && s.clean);
        }
        b.on = false;
        CHECK(park(b, s, t) == Result::PhyOff && !s.clean);   // the caller takes the port all the same
    }
    // Already taken, without a stop before: the clock comes first, and what is there is not kept as the set-up of the firmware.
    Bus b;
    Saved s;
    Trace t;
    b.phy[0x0000] = 2;
    CHECK(!b.clocked() && park(b, s, t) == Result::Parked && b.log == (Log{"crystal", "off"}) && !s.valid);
    giveBack(b);
    CHECK(run(b, plug(1, 1), s, t) == Result::Started && b.works(1) && t.restored == 0 && !s.valid);
    // A connected device goes away with the port.
    Bus c;
    c.root = kU0;
    CHECK(park(c, s, t) == Result::Parked && linkState(c.root) == kPlsDisabled);
    // A PHY that nobody has stopped is left alone while the port is open.
    Bus d;
    Saved none;
    d.phy[kPcsReset] = 1;
    CHECK(run(d, kOpen, none, t) == Result::Same && d.log.empty());
}

void testRetimer()
{
    Trace t;
    // USB4 leaves the retimer cleared, a display does not. A mode bit alone is a difference.
    const uint8_t before[][3] = {{0, 0, 0}, {1, 0, 0x80}, {1, 0, 1}, {1, 0x87, 0}, {0x21, 0x87, 0}, {0x21, 0x85, 1}, {0x21, 0x85, 0x80}, {0x23, 0x85, 0}, {0x21, 0, 0}};
    for (auto &old : before)
        for (uint8_t mux : {0, 1, 3})
            for (bool stuck : {false, true}) {
                Bus b;
                Saved s;
                for (int i = 0; i < 3; ++i) b.ps[i] = old[i];
                b.worn = true;
                b.pinStuck = stuck;
                CHECK(run(b, plug(0, mux), s, t) == Result::Started && t.before[2] == old[2]);
                CHECK(t.reset == (stuck ? -1 : 1) && b.worn == stuck && b.us >= (stuck ? 120000u : 70000u) + (mux ? 30000u : 0u));
                CHECK(s.clean == (!stuck && !mux));
                Log expected{"off", "crystal", "stop", "reset", "r2", "r1", "r0", "phy2", "go", "pipe", "detect"};
                if (mux) expected.insert(expected.begin() + 7, {"r1", "r2", "r0"});
                CHECK(b.log == expected);
                b.worn = false;
                CHECK(mux ? b.works(0) : b.open(0));
                if (!stuck) continue;
                // The pin is tried again with the next plug.
                b.pinStuck = false;
                CHECK(run(b, plug(1, 1), s, t) == Result::Started && b.works(1) && t.reset == 1);
            }
    // Somebody has set it up again since the reset, for example the firmware on wake.
    Bus b;
    Saved s;
    CHECK(run(b, kOpen, s, t) == Result::Started && s.clean);
    for (int i = 0; i < 3; ++i) {
        b.ps[i] = 1;
        CHECK(run(b, kOpen, s, t) == Result::Started && b.open(0) && t.reset == 1 && s.clean);
    }
}

void testDetails()
{
    Trace t;
    // Stopped by the reset alone
    { Bus b; Saved s; CHECK(park(b, s, t) == Result::Parked); b.phy[kPcsStart] = 3; b.log.clear();
      CHECK(run(b, kOpen, s, t) == Result::Started && b.open(0)); }
    { Bus b; Saved s; CHECK(park(b, s, t) == Result::Parked && run(b, kOpen, s, t) == Result::Started); b.phy[kPcsReset] = 1;
      CHECK(run(b, kOpen, s, t) == Result::Started && b.open(0)); }
    // Change bits are the system's: not cleared by accident
    { Bus b; Saved s; b.root |= 0x00220000u; CHECK(run(b, plug(1, 1), s, t) == Result::Started && b.works(1)); }
    // What is kept is the first set-up, not a later one
    { Bus b; Saved s; const auto firmware = b.phy; CHECK(park(b, s, t) == Result::Parked && run(b, plug(0, 1), s, t) == Result::Started);
      b.phy[0x0600] ^= 0x33; CHECK(park(b, s, t) == Result::Parked && run(b, plug(0, 1), s, t) == Result::Started);
      CHECK(t.restored == 1 && b.phy == firmware); }
    // Only the PHY has the wrong side
    { Bus b; Saved s; b.ps[0] = 0x23; CHECK(run(b, plug(1, 1), s, t) == Result::Started && b.works(1)); }
    // The way back fails: clock, then port
    { Bus b; Saved s; CHECK(park(b, s, t) == Result::Parked); b.clockStuck = true;
      CHECK(run(b, plug(0, 1), s, t) == Result::Clock && linkState(b.root) == kPlsDisabled); b.check(); b.clockStuck = false;
      CHECK(run(b, plug(0, 1), s, t) == Result::Started && b.works(0)); }
    { Bus b; Saved s; CHECK(park(b, s, t) == Result::Parked); b.portStuck = true;
      CHECK(run(b, plug(0, 1), s, t) == Result::Port); b.check(); b.portStuck = false;
      CHECK(run(b, plug(0, 1), s, t) == Result::Started && b.works(0)); }
    // U0 without a device is no link
    { Bus b; Saved s; b.root = 0x0e000200u; CHECK(run(b, plug(0, 1), s, t) == Result::Training && b.log.empty()); }
}

void testNotNow()
{
    Trace t;
    Saved s;
    Bus off;
    off.on = false;
    CHECK(run(off, plug(1, 1), s, t) == Result::PhyOff && park(off, s, t) == Result::PhyOff && off.log.empty());
    for (uint32_t sc : {kU0, 0x0e001263u}) {
        Bus b;
        b.root = sc;
        CHECK(run(b, plug(0, 1), s, t) == Result::Linked && b.log.empty() && t.portsc == sc);
        // On the other lanes this is the device of the plug before.
        CHECK(run(b, plug(1, 1), s, t) == Result::Training && b.log.empty());
        CHECK(run(b, kOpen, s, t) == Result::Training && b.log.empty());   // on its way out
    }
    // Polling, recovery, resetting, no power
    for (uint32_t sc : {kPolling, 0x0e001303u, kIdle | 0x10u, 0xa0u, 0xffffffffu})
        for (uint8_t o : {0, 1}) {
            Bus b;
            b.root = sc;
            CHECK(run(b, plug(o, 1), s, t) == Result::Training && b.log.empty());
            CHECK(run(b, kOpen, s, t) == Result::Training && b.log.empty());
        }
    // Trains without a device yet: finish on the right lanes, start again on the wrong ones.
    for (uint8_t o : {0, 1}) {
        Bus b;
        b.root = 0x0e0002e0u;
        CHECK(run(b, plug(o, 1), s, t) == (o ? Result::Started : Result::Training) && b.log.empty() == !o);
    }
    // USB4 or DP: each single register that differs is enough.
    for (auto &r : kResting) {
        Bus b;
        b.phy[r.off] ^= 1;
        CHECK(run(b, plug(1, 1), s, t) == Result::PhyBusy && b.log.empty() && t.bad >> 16 == r.off);
    }
    for (int v : {0, 1, 4, 6, 0xff}) {
        Bus b;
        b.phy[kPhyTypec] = uint8_t(v);
        CHECK(run(b, plug(1, 1), s, t) == Result::PhyBusy && b.log.empty() && t.bad >> 16 == kPhyTypec);
    }
}

void testErrors()
{
    // Whatever goes wrong, the controller has a clock or a closed port, and the next try repairs it.
    const auto again = [](Bus &b, Saved &s, Result first, int line) {
        Trace t;
        const Result r = run(b, plug(1, 3), s, t);
        if (r != first) { std::printf("%d: %s\n", line, name(r)); std::exit(1); }
        b.check();
        b.phyStuck = b.retimerStuck = b.clockStuck = b.portStuck = b.neverReady = false;
        CHECK(run(b, plug(1, 3), s, t) == Result::Started && b.works(1) && b.is(0x23, 0x85, 0));
    };
    { Bus b; Saved s; b.phyStuck = true; again(b, s, Result::Phy, __LINE__); }
    { Bus b; Saved s; b.retimerStuck = true; again(b, s, Result::Retimer, __LINE__); }
    { Bus b; Saved s; b.clockStuck = true; again(b, s, Result::Clock, __LINE__); }
    { Bus b; Saved s; b.portStuck = true; again(b, s, Result::Port, __LINE__); }
    for (int n : {1, 2}) { Bus b; Saved s; b.failRead = n; again(b, s, Result::Retimer, __LINE__); }
    for (int n = 1; n <= 6; ++n) {
        Bus b;
        Saved s;
        b.ps[0] = 1; b.ps[1] = 0; b.ps[2] = 0x80;
        b.failWrite = n;
        Trace t;
        CHECK(run(b, plug(1, 3), s, t) == Result::Retimer && !(b.ps[0] & 1));
        b.check();
        CHECK(run(b, plug(1, 3), s, t) == Result::Started && b.is(0x23, 0x85, 0) && b.works(1));
    }
    // The PHY does not come up: stopped again, the clock stays on the crystal.
    Bus b;
    Saved s;
    Trace t;
    CHECK(park(b, s, t) == Result::Parked);
    b.neverReady = true;
    CHECK(run(b, plug(0, 1), s, t) == Result::Phy && t.bad >> 16 == kPcsStatus && t.waitedUs == 10000 && b.phy[kPcsReset] == 1);
    CHECK(b.source == kPipeCrystal && linkState(b.root) == kPlsDisabled);
    b.neverReady = false;
    CHECK(run(b, plug(0, 1), s, t) == Result::Started && b.works(0));
}

void testWhen()
{
    const Trace t;
    CHECK(goalFor(plug(0, 1)) == Goal::Run && goalFor(plug(1, 3)) == Goal::Run && goalFor(plug(0, 1, 0x8087)) == Goal::Run);
    CHECK(goalFor(kOpen) == Goal::Run && goalFor(plug(0, 2, 0xff01)) == Goal::Park && goalFor(plug(0, 4)) == Goal::Leave);
    CHECK(goalFor(plug(0, 3, 0x8087)) == Goal::Leave && goalFor({}) == Goal::Leave);

    Port p;
    CHECK(!p.pending && p.goal() == Goal::Leave);
    p.notify(kOpen);
    CHECK(p.pending);                     // open: USB3 may have to come back
    p.done(Result::Same, t);
    p.notify(kOpen);
    CHECK(!p.pending);
    p.notify(plug(1, 1));
    CHECK(p.pending);
    p.done(Result::Started, t);
    CHECK(!p.pending && p.started == 1);
    p.notify(plug(1, 1));                 // repeated every 12 s
    CHECK(!p.pending);
    p.notify(plug(1, 3));                 // now with DP
    CHECK(p.pending);
    p.done(Result::Linked, t);
    CHECK(!p.pending && p.started == 1);
    p.notify(plug(0, 3));                 // turned without an open report in between
    CHECK(p.pending);
    p.done(Result::Same, t);
    p.notify(plug(0, 2, 0xff01));         // a display
    CHECK(p.pending && p.goal() == Goal::Park);
    p.done(Result::Parked, t);
    CHECK(!p.pending);
    p.notify(kOpen);
    p.notify(plug(0, 3));                 // the same way round, but plugged in again
    CHECK(p.pending);
    p.notify(plug(0, 4));                 // it is a USB4 device after all
    CHECK(!p.pending);
    p.recheck();                          // wake with USB4 in
    CHECK(!p.pending);
    p.notify(plug(0, 3, 0x8087));         // same lanes, but not a DP dock
    CHECK(!p.pending);
    p.notify(plug(0, 3));
    CHECK(p.pending);
    p.notify(plug(0, 3, 0x8087));
    CHECK(!p.pending);
    p.notify(plug(0, 1));
    p.done(Result::Same, t);
    p.recheck();                          // wake with USB3 in, or USB4 gave the port back
    CHECK(p.pending);

    // Failures end some time, a repeated report does not start them again and does not extend them.
    unsigned n = 0;
    while (p.pending) {
        p.done(n & 1 ? Result::Training : Result::PhyBusy, t);
        p.notify(plug(0, 1));
        CHECK(++n <= Port::kMaxTries);
    }
    CHECK(n == Port::kMaxTries && p.tries == n);
    p.notify(kOpen);
    p.notify(plug(0, 1));
    CHECK(p.pending && p.tries == 0);
    for (unsigned r = 0; r <= unsigned(Result::Port); ++r) CHECK(name(Result(r))[0]);
}
} // namespace

int main()
{
    testTurn();
    testPark();
    testRetimer();
    testDetails();
    testNotNow();
    testErrors();
    testWhen();
    std::printf("usb route: ok\n");
}
