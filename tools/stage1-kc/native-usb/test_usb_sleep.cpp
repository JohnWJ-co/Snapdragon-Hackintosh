// Host test: c++ -std=c++14 -fsanitize=address,undefined test_usb_sleep.cpp -o /tmp/test_usb_sleep
#include "X1EUsbClocks.hpp"
#include "X1EUsbPhy.hpp"
#include "X1EUsbSleep.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

static unsigned checks;
#define CHECK(v) do { ++checks; if (!(v)) { std::fprintf(stderr, "FAIL %d: %s\n", __LINE__, #v); std::exit(1); } } while (0)

using namespace X1EUsbSleep;

static void testDoor()
{
    MmioDoor d;
    unsigned waits = 0;
    CHECK(d.enter() && d.enter());
    d.leave();

    // One thread is still inside: it is waited for, and if it never leaves the door opens again.
    CHECK(!d.shutFor(5, [&] { ++waits; CHECK(!d.enter()); }));
    CHECK(waits == 5);
    CHECK(d.enter());
    d.leave();

    waits = 0;
    CHECK(d.shutFor(5, [&] { if (++waits == 3) d.leave(); }));
    CHECK(waits == 3);
    CHECK(!d.enter() && !d.enter());
    d.open();
    CHECK(d.enter());
    d.leave();
    CHECK(d.inside == 0 && d.shut == 0);

    // Threads hammer the door while it is shut and opened: nobody is ever inside while the power is off.
    std::atomic<bool> powered{true}, stop{false}, caught{false};
    std::atomic<unsigned> passes{0};
    std::vector<std::thread> pollers;
    for (int i = 0; i < 4; ++i)
        pollers.emplace_back([&] {
            while (!stop) {
                if (!d.enter()) { std::this_thread::yield(); continue; }
                if (!powered) caught = true;
                ++passes;
                if (!powered) caught = true;
                d.leave();
            }
        });
    unsigned nights = 0;
    for (unsigned i = 0; i < 3000; ++i) {
        const unsigned seen = passes;
        while (passes == seen) std::this_thread::yield();
        if (!d.shutFor(100000, [] { std::this_thread::yield(); })) continue;
        ++nights;
        powered = false;
        for (volatile int spin = 0; spin < 200; spin = spin + 1) {}
        powered = true;
        d.open();
    }
    stop = true;
    for (auto &t : pollers) t.join();
    CHECK(!caught);
    CHECK(nights > 2900);
    CHECK(d.inside == 0);
}

static void testPortUse()
{
    const uint32_t empty[2] = {0x0e0002a0u, 0x0e0002a0u}, stick[2] = {0x0e0002a0u, 0x0e001263u};
    CHECK(portUse(0x4u, empty, 2) == PortUse::Idle);
    CHECK(portUse(0x4u, stick, 2) == PortUse::Attached);
    CHECK(portUse(0x4u, stick, 1) == PortUse::Idle);
    const uint32_t connectedOnly[1] = {0x0e0002a1u};   // before the port is enabled
    CHECK(portUse(0x4u, connectedOnly, 1) == PortUse::Attached);
    CHECK(portUse(0x5u, empty, 2) == PortUse::Foreign);
    CHECK(portUse(0x5u, stick, 2) == PortUse::Foreign);
}

// The clocks by name, written down independently of kClocks from gcc-x1e80100.c.
static const std::map<uint32_t, const char *> kNames = {
    {0x39018, "0 master"}, {0x39028, "0 utmi"}, {0x39060, "0 phy aux"}, {0x39064, "0 phy com"}, {0x3908c, "0 cfg"}, {0x39090, "0 aggre"},
    {0xa1018, "1 master"}, {0xa1028, "1 utmi"}, {0xa1060, "1 phy aux"}, {0xa1064, "1 phy com"}, {0xa108c, "1 cfg"}, {0xa1090, "1 aggre"},
    {0xa2018, "2 master"}, {0xa2028, "2 utmi"}, {0xa2060, "2 phy aux"}, {0xa2064, "2 phy com"}, {0xa208c, "2 cfg"}, {0xa2090, "2 aggre"},
    {0x17018, "m master"}, {0x17028, "m utmi"}, {0x17288, "m phy aux"}, {0x1728c, "m phy com"}, {0x173cc, "m cfg"}, {0x173d0, "m aggre"},
    {0x29018, "u master"}, {0x29028, "u utmi"}, {0x29288, "u cfg"}, {0x2928c, "u aggre"},
    {0x2d17c, "s north"}, {0x2d174, "s south"}, {0x2d034, "s aggre"}, {0x2d014, "s sys"},
};

// Which clocks stop, as "<owner>c" for controller clocks and "<owner>p" for PHY clocks. All of a kind stop or none does.
static std::set<std::string> stopping(uint32_t mode, PortUse p0, PortUse p1, PortUse p2, bool display = false)
{
    const PortUse use[3] = {p0, p1, p2};
    const uint32_t mask = clocksToStop(mode, use, display);
    std::map<std::string, unsigned> total, stopped;
    for (unsigned i = 0; i < kClockCount; ++i) {
        const std::string n = kNames.at(kClocks[i].off);
        const std::string kind = n.substr(0, 1) + (n.find("phy") != std::string::npos ? "p" : "c");
        ++total[kind];
        if (mask & (1u << i)) ++stopped[kind];
    }
    std::set<std::string> out;
    for (const auto &e : stopped) {
        CHECK(e.second == total[e.first]);
        out.insert(e.first);
    }
    return out;
}

static void testWhichClocks()
{
    CHECK(kClockCount == kNames.size());
    std::set<uint32_t> offs;
    for (const Clock &c : kClocks) {
        CHECK(kNames.count(c.off) && offs.insert(c.off).second);
        CHECK(c.off + 4u <= x1e_board_pwr::kGccPhysSize);
        const std::string n = kNames.at(c.off);
        // Only the bus clocks have other voters (BRANCH_HALT_VOTED).
        CHECK(c.voted == (n[0] == 's' || n.find("cfg") != std::string::npos || n.find("aggre") != std::string::npos));
    }

    const auto F = PortUse::Foreign, A = PortUse::Attached, I = PortUse::Idle;
    using Set = std::set<std::string>;
    for (uint32_t mode = 0; mode < 3; ++mode) CHECK(stopping(mode, I, I, I).empty());
    const Set none = {"mc", "mp", "uc"};
    CHECK(stopping(3, I, I, I) == (Set{"0c", "0p", "1c", "1p", "2c", "2p", "mc", "mp", "uc"}));
    CHECK(stopping(3, A, I, A) == (Set{"1c", "1p", "mc", "mp", "uc"}));
    CHECK(stopping(4, A, I, A) == (Set{"0c", "1c", "1p", "2c", "mc", "mp", "uc"}));
    CHECK(stopping(5, A, I, A) == (Set{"0c", "1c", "1p", "2c", "mc", "mp", "uc", "sc"}));
    CHECK(stopping(6, A, I, A) == (Set{"0c", "0p", "1c", "1p", "2c", "2p", "mc", "mp", "uc", "sc"}));
    CHECK(stopping(3, A, A, A) == none);
    for (uint32_t mode = 0; mode <= kModeMax; ++mode) {
        CHECK(stopping(mode, I, A, I, true).empty());   // the PHY of one of them carries a display
        // A port that is not ours keeps its clocks and the interconnect.
        const Set one = stopping(mode, F, I, A), two = stopping(mode, I, F, I), three = stopping(mode, I, I, F);
        CHECK(!one.count("0c") && !one.count("0p") && !one.count("sc"));
        CHECK(!two.count("1c") && !two.count("1p") && !two.count("sc"));
        CHECK(!three.count("2c") && !three.count("2p") && !three.count("sc"));
        CHECK(stopping(mode, F, F, F) == (mode >= 3 ? none : Set{}));
    }
}

// Clock branches that report their state two reads after a change, like the hardware does after a few cycles.
struct FakeGcc {
    std::map<uint32_t, uint32_t> regs;
    std::map<uint32_t, unsigned> settle;
    std::vector<std::pair<uint32_t, bool>> log;   // offset, enabled
    uint32_t stuck = 0;
    unsigned waited = 0;

    static uint32_t rd(void *ctx, uint32_t off)
    {
        auto &g = *static_cast<FakeGcc *>(ctx);
        uint32_t &v = g.regs.at(off);
        auto s = g.settle.find(off);
        if (s != g.settle.end() && s->second && --s->second == 0 && off != g.stuck)
            v = (v & ~kCbcrOff) | ((v & kCbcrEnable) ? 0u : kCbcrOff);
        return v;
    }
    static void wr(void *ctx, uint32_t off, uint32_t val)
    {
        auto &g = *static_cast<FakeGcc *>(ctx);
        uint32_t &v = g.regs.at(off);
        v = (val & ~kCbcrOff) | (v & kCbcrOff);
        g.settle[off] = 3;
        g.log.push_back({off, (val & kCbcrEnable) != 0u});
    }
    static void us(void *ctx, uint32_t n) { static_cast<FakeGcc *>(ctx)->waited += n; }
    x1e_board_pwr::MmioBus bus() { return {this, rd, wr, us}; }
};

static void testStopAndStart()
{
    FakeGcc g;
    for (const Clock &c : kClocks) g.regs[c.off] = 0x4ff1u;                 // on, with configuration bits that must survive
    g.regs[0x3908c] = g.regs[0x2d014] = 0x4ff3u;                            // gated by the hardware
    g.regs[0x17018] = kCbcrOff | 0x4ff0u;                                   // was off before
    const auto before = g.regs;
    const PortUse use[3] = {PortUse::Attached, PortUse::Idle, PortUse::Attached};
    auto settled = [&] {
        for (int i = 0; i < 4; ++i)
            for (const Clock &c : kClocks) FakeGcc::rd(&g, c.off);
        return g.regs;
    };

    ClockSave sv;
    stopClocks(g.bus(), clocksToStop(kModeOff, use, false), sv);
    CHECK(g.log.empty() && sv.stopped == 0 && __builtin_popcount(sv.running) == int(kClockCount) - 1);
    startClocks(g.bus(), sv);
    CHECK(g.log.empty());

    const uint32_t all = clocksToStop(kModeMax, use, false);
    CHECK(__builtin_popcount(all) == int(kClockCount));
    stopClocks(g.bus(), all, sv);
    CHECK(sv.timeouts == 0 && sv.stopped == sv.running && __builtin_popcount(sv.stopped) == int(kClockCount) - 1);
    const auto down = g.log;
    CHECK(down.size() == kClockCount - 1u);
    std::map<uint32_t, size_t> at;
    for (size_t i = 0; i < down.size(); ++i) {
        CHECK(!down[i].second && down[i].first != 0x17018);
        at[down[i].first] = i;
    }
    // The register interface of a controller outlives its other clocks, and the interconnect outlives every controller.
    for (uint32_t base : {0x39000u, 0xa1000u, 0xa2000u}) {
        for (uint32_t o : {0x18u, 0x28u, 0x60u, 0x64u, 0x90u}) CHECK(at.at(base + o) < at.at(base + 0x8cu));
        CHECK(at.at(base + 0x60u) < at.at(base + 0x18u) && at.at(base + 0x64u) < at.at(base + 0x18u));
        for (uint32_t s : {0x2d17cu, 0x2d174u, 0x2d034u, 0x2d014u}) CHECK(at.at(base + 0x8cu) < at.at(s));
    }
    for (const auto &e : settled()) CHECK((e.second & ~kCbcrOff) == (before.at(e.first) & ~kCbcrOff & ~1u) && (e.second & kCbcrOff));

    g.log.clear();
    startClocks(g.bus(), sv);
    CHECK(sv.timeouts == 0 && g.log.size() == down.size());
    for (size_t i = 0; i < down.size(); ++i)
        CHECK(g.log[i].second && g.log[i].first == down[down.size() - 1u - i].first);
    CHECK(settled() == before);

    // Each clock had stopped, or was running again, before the next one was touched; only the ones with other voters are not waited for.
    auto bitOf = [](uint32_t off) { unsigned i = 0; while (kClocks[i].off != off) ++i; return 1u << i; };
    g.stuck = 0xa2018;
    g.waited = 0;
    stopClocks(g.bus(), all, sv);
    CHECK(sv.timeouts == bitOf(0xa2018) && g.waited >= 200 && g.waited < 300);
    g.stuck = 0;
    startClocks(g.bus(), sv);
    CHECK(settled() == before);
    g.stuck = 0xa108c;                                                      // voted: nothing to wait for on the way down
    stopClocks(g.bus(), all, sv);
    CHECK(sv.timeouts == 0);
    g.regs[0xa108c] |= kCbcrOff;                                            // and it does not come back
    startClocks(g.bus(), sv);
    CHECK(sv.timeouts == bitOf(0xa108c));
    g.stuck = 0;
    g.regs[0xa108c] = before.at(0xa108c);
    g.stuck = 0x3908c;                                                      // hardware gated: its status is never waited for
    g.regs[0x3908c] |= kCbcrOff;
    stopClocks(g.bus(), all, sv);
    startClocks(g.bus(), sv);
    CHECK(sv.timeouts == 0);
    g.stuck = 0xa2060;                                                      // the same for one without other voters
    g.regs[0xa2060] = 0x4ff3u;
    stopClocks(g.bus(), all, sv);
    CHECK(sv.timeouts == 0);
}

// A domain that may only move while the clocks behind it stand still, like the hardware wants it.
static void testDomains()
{
    static const std::map<uint32_t, char> owner = {
        {0x29004, 'n'}, {0x17004, 'n'}, {0x1900c, 'n'}, {0x5400c, 'n'}, {0x50024, '0'}, {0x2a024, '1'}, {0xa3024, '2'}};
    for (const Domain &d : kDomains) CHECK(d.off != 0x39004u && d.off != 0xa1004u && d.off != 0xa2004u);   // the controllers in use
    CHECK(kDomainCount == owner.size());
    std::set<uint32_t> offs;
    for (const Domain &d : kDomains) CHECK(owner.count(d.off) && offs.insert(d.off).second && d.off + 8u <= x1e_board_pwr::kGccPhysSize);
    const uint32_t every = (1u << kDomainCount) - 1u;
    auto cut = [&](const PortUse (&use)[3], const ClockSave &sv, uint32_t want) {
        std::string out;
        const uint32_t m = domainsToCut(want, use, sv);
        CHECK(!(m & ~want));
        for (char o : {'n', '0', '1', '2'}) {
            unsigned have = 0, all = 0;
            for (unsigned i = 0; i < kDomainCount; ++i)
                if (owner.at(kDomains[i].off) == o) { all += (want >> i) & 1u; have += (m >> i) & 1u; }
            CHECK(have == 0 || have == all);
            if (have) out += o;
        }
        return out;
    };
    auto after = [](uint32_t mode, const PortUse (&use)[3], bool display = false) {
        ClockSave sv = {};
        sv.running = ~0u;
        sv.stopped = clocksToStop(mode, use, display);
        return sv;
    };
    const auto F = PortUse::Foreign, A = PortUse::Attached, I = PortUse::Idle;
    const PortUse empty[3] = {I, I, I}, usual[3] = {A, I, A}, usb4[3] = {I, F, I};
    CHECK(cut(empty, after(5, empty), every) == "n012" && cut(usual, after(5, usual), every) == "n1");
    CHECK(cut(usual, after(6, usual), every) == "n1");                      // clocks off, but a device is waiting there
    CHECK(cut(usb4, after(5, usb4), every) == "n02" && cut(empty, after(5, empty), 0).empty());
    CHECK(cut(empty, after(2, empty), every).empty() && cut(empty, after(6, empty, true), every).empty());
    for (unsigned c = 0; c < kClockCount; ++c) {                            // one clock that did not stop keeps the domains of its owner
        const char o = kNames.at(kClocks[c].off)[0];
        std::string want = "n012";
        if (o != 's') want.erase(want.find(o == 'm' || o == 'u' ? 'n' : o), 1);
        ClockSave late = after(5, empty), left = late;
        late.timeouts = 1u << c;
        left.stopped &= ~(1u << c);
        CHECK(cut(empty, late, every) == want && cut(empty, left, every) == want);
        left.running &= ~(1u << c);                                         // it was off all along
        CHECK(cut(empty, left, every) == "n012");
    }

    struct Gdsc {
        std::map<uint32_t, uint32_t> regs;
        std::vector<std::pair<uint32_t, uint32_t>> log;
        uint32_t stuck = 0;
        static uint32_t rd(void *c, uint32_t off) { return static_cast<Gdsc *>(c)->regs.at(off); }
        static void wr(void *c, uint32_t off, uint32_t v)
        {
            auto &g = *static_cast<Gdsc *>(c);
            const bool was = g.regs.at(off) & 1u;
            g.regs[off] = v;
            g.log.push_back({off, v});
            if (off != g.stuck && was != bool(v & 1u)) g.regs[off + 4u] = (v & 1u) ? 1u << 15 : 1u << 16;
        }
        static void us(void *, uint32_t) {}
        x1e_board_pwr::MmioBus bus() { return {this, rd, wr, us}; }
    } g;
    const uint32_t on = 0x8022f004u, retain = 1u << 11;
    for (const Domain &d : kDomains) { g.regs[d.off] = on; g.regs[d.off + 4u] = 1u << 16; }
    g.regs[0x17004] = on | 1u;            // off already, not ours to turn on
    g.regs[0x17008] = 1u << 15;
    g.regs[0x5400c] = on | 2u;            // under hardware control
    const auto before = g.regs;
    DomainSave sv;
    cutDomains(g.bus(), every, sv);
    CHECK(__builtin_popcount(sv.off) == 5 && sv.timeouts == 0 && g.log.size() == 10);
    std::map<uint32_t, size_t> at;
    for (size_t i = 0; i < g.log.size(); i += 2) {
        CHECK(g.log[i].second == (on | retain) && g.log[i + 1] == std::make_pair(g.log[i].first, on | retain | 1u));
        at[g.log[i].first] = i;
    }
    CHECK(!at.count(0x17004) && !at.count(0x5400c));
    const auto down = g.log;
    g.log.clear();
    restoreDomains(g.bus(), sv);
    CHECK(sv.timeouts == 0 && g.log.size() == 10 && g.regs == before);
    for (size_t i = 0; i < 10; i += 2) {
        CHECK(g.log[i] == std::make_pair(down[8 - i].first, on | retain) && g.log[i + 1] == std::make_pair(down[8 - i].first, on));
    }
    cutDomains(g.bus(), 1u << 5, sv);
    CHECK(sv.off == 1u << 5 && (g.regs[0x2a024] & 1u) && g.regs[0x50024] == on);
    g.stuck = 0x2a024;
    restoreDomains(g.bus(), sv);
    CHECK(sv.timeouts == 1u << 5 && g.regs[0x2a024] == (on | retain));      // retention stays until the power is back
    g.stuck = 0x50024;
    cutDomains(g.bus(), 1u << 4, sv);
    CHECK(sv.off == 1u << 4 && sv.timeouts == 1u << 4);
}

// A PHY that loses everything with its power, and only runs once it was reset, set up as before and started.
struct FakePhy {
    std::map<uint32_t, uint32_t> phy, gcc;
    std::vector<std::pair<uint32_t, uint32_t>> resets;
    unsigned polls = 0, needed = 3;
    bool wasReset = false;
    uint32_t phyRd(uint32_t off)
    {
        using namespace x1e_usb4;
        if (off == kQmpUsb3PcsOff + kPcsStatus1) {
            ++polls;
            const bool run = wasReset && !(phy[kQmpComOff + kComSwReset] & 1u) && !(phy[kQmpUsb3PcsOff + kPcsSwReset] & 1u) &&
                             (phy[kQmpUsb3PcsOff + kPcsStartCtrl] & 3u) == 3u && (phy[kQmpUsb3PcsOff + kPcsPowerDownCtrl] & 1u);
            return run && polls >= needed ? 0u : 0x40404040u;
        }
        return phy[off] * 0x01010101u;
    }
    void phyWr(uint32_t off, uint32_t v) { phy[off] = v & 0xffu; }
    uint32_t gccRd(uint32_t off) { return gcc[off]; }
    void gccWr(uint32_t off, uint32_t v)
    {
        resets.push_back({off, v});
        if (off == 0x2a000u && (gcc[off] & 1u) && !(v & 1u)) wasReset = true;
        gcc[off] = v;
    }
    void udelay(uint32_t) {}
};

static void testPhy()
{
    using namespace x1e_usb4;
    static const uint64_t regs[3] = {0xfd5000, 0xfda000, 0xfdf000};
    for (unsigned p = 0; p < 3; ++p) {
        const Domain &d = kDomains[kPhys[p].domain];
        CHECK(kPhys[p].phys == regs[p] && unsigned(d.owner) == p && (d.off & 0xfffu) == 0x024u);
        CHECK(kPhys[p].resetUsb3 == d.off - 0x24u && kPhys[p].resetDp == d.off - 0x14u);
    }
    FakePhy f;
    for (const QmpRange &r : kQmpSharedRanges)
        for (uint32_t i = 0; i < r.words; ++i) f.phy[r.base + i * 4u] = ((r.base + i * 4u) * 7u / 4u) & 0xffu;
    f.phyWr(kComPhyModeCtrl, 3u);
    f.phyWr(kComTypecCtrl, 3u);
    f.phyWr(kComPowerDownCtrl, 1u);
    f.phyWr(kComSwiCtrl, 0u);
    f.phyWr(kComSwReset, 0u);
    f.phyWr(kComResetOvrdCtrl, 0u);
    f.phyWr(kQmpPcsAonOff + kPcsAonUsb4Clamp, 1u);
    f.phyWr(kQmpUsb3PcsOff + kPcsSwReset, 0u);
    f.phyWr(kQmpUsb3PcsOff + kPcsPowerDownCtrl, 1u);
    f.phyWr(kQmpUsb3PcsOff + kPcsStartCtrl, 3u);
    f.phy[kQmpUsb3PcsOff + kPcsStatus1] = 0u;
    f.gcc[0x2a010] = 0x4u;   // an unrelated bit
    const auto before = f.phy;

    QmpSnapshot snap;
    CHECK(savePhy(f, snap) && f.phy == before && f.resets.empty());
    for (auto &r : f.phy) r.second = 0u;
    PhyResult r = restorePhy(f, kPhys[1], snap);
    CHECK(r.wrote > 500 && r.ready && f.polls == 3 && f.phy == before);
    const std::vector<std::pair<uint32_t, uint32_t>> pulse = {{0x2a000, 1u}, {0x2a010, 5u}, {0x2a010, 4u}, {0x2a000, 0u}};
    CHECK(f.resets == pulse);
    r = restorePhy(f, kPhys[1], snap);                                      // the copy is used once
    CHECK(r.wrote == -1 && !r.ready && f.resets == pulse);

    CHECK(savePhy(f, snap));                                                // kept its registers: still reset and started
    f.wasReset = false;
    f.polls = 0;
    r = restorePhy(f, kPhys[1], snap);
    CHECK(r.wrote == 0 && r.ready && f.phy == before);
    f.needed = 100000;
    CHECK(savePhy(f, snap));
    f.polls = 0;
    r = restorePhy(f, kPhys[1], snap);
    CHECK(!r.ready && f.polls == 1000);

    CHECK(savePhy(f, snap));                                                // not used that night
    f.phyWr(0x1010, 0x5au);
    CHECK(savePhy(f, snap));
    f.phyWr(0x1010, 0u);
    restorePhy(f, kPhys[1], snap);
    CHECK(f.phy.at(0x1010) == 0x5au);
    f.phyWr(kComPhyModeCtrl, 4u);
    CHECK(!savePhy(f, snap) && restorePhy(f, kPhys[1], snap).wrote == -1);  // USB4 owns it
}

int main()
{
    testDomains();
    testPhy();
    testDoor();
    testPortUse();
    testWhichClocks();
    testStopAndStart();

    // The guardian's pace: short only while a USB2 resume counts its 20 ms.
    CHECK(guardianPassMs(false, true) == 5u && guardianPassMs(true, true) == 5u);
    CHECK(guardianPassMs(true, false) == 50u);
    CHECK(guardianPassMs(false, false) == 100u);

    // Boot: no sleep yet, the guardian acts as soon as the controller runs.
    Gate g;
    CHECK(!g.allow(false, false, 5u));
    CHECK(g.allow(false, true, 5u));
    CHECK(g.allow(false, true, 100u));

    for (const uint32_t pass : { kResumePassMs, 20u, kConnectedPassMs, kEmptyPassMs }) {
        // Going to sleep: quiet at once, while the controller still runs and after it has stopped.
        CHECK(!g.allow(true, true, pass));
        for (unsigned i = 0; i < 5000; ++i) CHECK(!g.allow(true, false, pass));

        // Wake: the flag clears before the controller runs. The time it is still stopped does not use up the hold.
        for (unsigned i = 0; i < 5000; ++i) CHECK(!g.allow(false, false, pass));
        unsigned held = 0;
        while (!g.allow(false, true, pass)) {
            held += pass;
            CHECK(held <= kWakeHoldMs);
        }
        CHECK(held == kWakeHoldMs);
        CHECK(g.allow(false, true, pass));

        // Sleep again during the hold: it starts over.
        CHECK(!g.allow(true, true, pass));
        for (unsigned i = 0; i < kWakeHoldMs / pass / 2; ++i) CHECK(!g.allow(false, true, pass));
        CHECK(!g.allow(true, false, pass));
        for (unsigned i = 0; i < kWakeHoldMs / pass; ++i) CHECK(!g.allow(false, true, pass));
        CHECK(g.allow(false, true, pass));
    }

    // Passes of mixed length, one longer than what is left.
    CHECK(!g.allow(true, true, 5u));
    CHECK(!g.allow(false, true, 950u));
    CHECK(!g.allow(false, true, 100u));
    CHECK(g.allow(false, true, 100u));

    // A controller reset while awake adds no hold.
    CHECK(!g.allow(false, false, 5u));
    CHECK(g.allow(false, true, 5u));

    CHECK(runEdge(0x05u, 0x04u) == -1);
    CHECK(runEdge(0x04u, 0x05u) == 1);
    CHECK(runEdge(0x05u, 0x01u) == 0);
    CHECK(runEdge(0x00u, 0x02u) == 0);

    std::printf("PASS usb sleep: %u checks\n", checks);
}
