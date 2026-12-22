// SPDX-License-Identifier: BSD-2-Clause-Patent
// Model I/O only. No driver or hardware access.
#ifndef X1E_USB4_HANDOFF
#define X1E_USB4_HANDOFF 1
#endif
#include "../native-display/X1ETypecDp.h"
#include <initializer_list>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "../native-display/X1ETypecPanSnapshot.h"
#include "X1EUsb4Regs.h"
#include "X1EUsb4Qmp.h"
#include "X1EUsb4Retimer.h"
using namespace x1e_usb4;
using Snapshot = x1e_typec::PanSnapshot;
static uint32_t gAllowedMask = 7;
static volatile uint32_t gAutoStop;
static x1e_typec_dp::DpConnectors display{};
static bool sleeping;
struct IOService {
    bool busyLock = false, pipeActive = false, routeSaved = false, retimerSaved = false;
    bool failTake = false, failDrop = false;
    unsigned takes = 0, drops = 0;
    // Model the display service lock and hardware, retaining real DP selection and exclusion.
    bool portClaim(unsigned port, bool take)
    {
        assert(port == 0);
        if (take) {
            ++takes;
            return !failTake && !busyLock && !pipeActive && !routeSaved && !retimerSaved && display.claim(port);
        }
        ++drops;
        assert(display.excludes(port));
        if (failDrop)
            return false;
        display.release(port);
        return true;
    }
};
static IOService service;
namespace x1e_usb4_r1
{
struct R1Context {
    uint32_t targetPort = 0;
    bool portClaimed = false, treeValid = false, linkActive = false, hotplugMonitorEnabled = false;
    bool pathsEnabled = false, storage = false, idleRetimer = true;
    volatile bool dockDetached = false;
    uint32_t dockProfileSaved = 0;
    unsigned stops = 0;
    bool failRestore = false, expireAtStop = false;
    bool dockTraffic() const { return linkActive || pathsEnabled || storage; }
    bool retimerIdle() const { return idleRetimer && !sleeping && treeValid && portClaimed && !dockTraffic(); }
    void shutdown();
    struct {
        bool powered = false, mcuRunning = false, phyOn = false, connected = false;
        int restored = -1;
    } boot;
    static bool isSystemSleeping() { return sleeping; }
    bool claimPort(bool take)
    {
        if (portClaimed == take)
            return true;
        if (!service.portClaim(targetPort, take))
            return false;
        portClaimed = take;
        return true;
    }
};
} // namespace x1e_usb4_r1
struct Capture {
    Snapshot port{};
    uint32_t mode = 2, cmd, sts, usb2, usb3, clocks[11]{}, com[13]{}, fw, busy, ios, irq, ps;
    int result;
};
static Snapshot p;
static x1e_usb4_r1::R1Context ctx;
static bool raceLink;
static unsigned idle = 10;
static int xfers;
static bool failPS;
static unsigned bad, replaceAt, seen, val;
static bool automaticOK();
static unsigned writes = 0, tc = 2, ps = 0x21, hs = 0xe0002a0, ss = 0xe0002a0;
static uint64_t now = 40000000;
static uint8_t mode = 0x85;
static bool failMode;

// The USB4 teardown restores the old QMP selector and leaves the retimer in safe mode.
void x1e_usb4_r1::R1Context::shutdown()
{
    assert(treeValid && portClaimed && dockDetached && !boot.connected && retimerIdle());
    assert(display.excludes(0) && hotplugMonitorEnabled);
    ++stops;
    if (expireAtStop)
        ++idle;
    hotplugMonitorEnabled = treeValid = dockDetached = false;
    boot.powered = boot.mcuRunning = boot.phyOn = false;
    boot.restored = failRestore ? -1 : 1;
    tc = dockProfileSaved == 0x218500 ? 2 : 3;
    dockProfileSaved = 0;
    (void)claimPort(false);
}

uint64_t mach_absolute_time()
{
    return now;
}
void absolutetime_to_nanoseconds(uint64_t a, uint64_t *b)
{
    *b = a;
}
void IOSleep(int n)
{
    now += 1000000 * n;
    if (raceLink)
        ctx.linkActive = true;
}
struct Win {
    void wr(unsigned off, unsigned val)
    {
        assert(phys == kQmpPort0Phys && off == 16 && val == (tc ^ 1));
        assert((!p.open && automaticOK()) && hs == 0xe0002a0 && ss == hs);
        tc = val;
        ++writes;
    }
    unsigned phys = 0;
    bool open(unsigned addr, unsigned, bool = false)
    {
        phys = addr;
        return true;
    }
    unsigned rd(unsigned off)
    {
        if (phys + off == bad && ++seen == replaceAt)
            return val;
        switch (phys) {
        case kGccPhys:
            return off == 0x39004 || off == 0x50024 ? 0x80000000u : 0;
        case kQmpPort0Phys: {
            const unsigned offsets[] = {0,      16,     28,    4,      8,      12,    0x1400,
                                        0x1440, 0x1444, 0x104, 0x3400, 0x3440, 0x3444};
            unsigned ref[] = {3, tc, 0x15, 0, 1, 0, 0, 1, 3, 1, 1, 0, 0};
            for (unsigned i = 0; i < 13; i++)
                if (offsets[i] == off)
                    return ref[i] * 0x01010101;
            assert(false);
        }
        case 0xa600000:
            switch (off) {
            case 0x20:
                return 1;
            case 0x24:
                return 0;
            case 0x420:
                return hs;
            case 0x430:
                return ss;
            case 0xc120:
                return 0x33313130;
            default:
                assert(false);
            }
        case 0xb8c000:
            return off == 0x68 ? 768 : off == 0x908 ? 3 : 0;
        default:
            assert(false);
        }
        return ~0u;
    }
};
struct IO {
    Win gcc, qmp, root, se;
    unsigned i2cRd(unsigned r) { return se.rd(r); }
};
static int geniI2cXfer(IO &, uint8_t addr, uint8_t *reg, unsigned tx, uint8_t *dst, unsigned rx)
{
    assert(automaticOK() && addr == 8);
    if (*reg == 1) {
        assert(!p.open && hs == 0xe0002a0 && ss == hs);
        assert(tx == 2 && !rx && !mode && !ps && reg[1] == 0x85);
        if (failMode)
            return 1;
        mode = reg[1];
        ++writes;
        return 0;
    }
    assert(*reg == 0);
    if (tx == 2) {
        if (failPS)
            return 1;
        assert((!p.open && automaticOK()) && hs == 0xe0002a0 && ss == hs && rx == 0);
        assert(mode == 0x85 && reg[1] == (0x21 | (p.orientation << 1)) && (!ps || reg[1] == (ps ^ 2)));
        ps = reg[1];
        ++writes;
        return 0;
    }
    assert(tx == 1 && rx == 3);
    ++xfers;
    dst[0] = ps;
    dst[1] = mode;
    dst[2] = 0;
    return 0;
}
static bool pan(IOService *, Snapshot &s)
{
    s = p;
    return p.valid;
}
static bool isIdle(IOService *, uint32_t &e)
{
    e = idle;
    return e;
}
#include "X1EP0Orientation.inc"

static bool automaticOK()
{
    return track.phase == 5 && ctx.portClaimed && display.excludes(0);
}

int main()
{
    x1e_typec::PanPublisher feed{};
    Snapshot snap{};
    assert(!feed.copy(0, snap));
    feed.notify(0, 2, 0, 0xff01, 0, true);
    assert(feed.copy(0, snap) && snap.open && snap.generation == 1);
    feed.notify(0, 2, 0, 0xff01, 0, true);
    assert(feed.copy(0, snap) && snap.generation == 1);
    feed.notify(0, 1, 1, 0xff00, 0, true);
    assert(feed.copy(0, snap) && !snap.open && snap.generation == 2);
    feed.notify(0, 1, 3, 0xff01, 4, true);
    assert(feed.copy(0, snap) && snap.generation == 3 && active(snap));
    feed.notify(0, 1, 3, 0xff01, 0x44, true);
    assert(feed.copy(0, snap) && snap.hpd && !active(snap));
    feed.notify(0, 1, 3, 0xff01, 4, false);
    assert(!feed.copy(0, snap));
    feed.notify(0, 1, 3, 0xff01, 4, true);
    feed.invalidateAll();
    assert(!feed.copy(0, snap) && !feed.copy(3, snap));
    auto state = [](unsigned e, unsigned o, unsigned m) {
        Snapshot v{};
        v.generation = e;
        v.valid = 1;
        v.orientation = o;
        v.mux = m;
        v.open = m == 0;
        if (m == 3) {
            v.ext = v.pin = 4;
            v.svid = 0xff01;
        }
        return v;
    };
    auto go = []() {
        Capture s{};
        return sample(s, &service, ctx);
    };
    unsigned gen = 1;
    auto attach = [&](unsigned o, unsigned k = 0) {
        uint64_t t0 = nowMs();
        assert(!track.update(state(gen++, 2, 0), t0, idle));
        assert(!track.update(state(gen - 1, 2, 0), t0 + (k == 11 ? 1000 : 1500), idle));
        assert(!track.update(state(gen++, o, 1), t0 + 1750, idle));
        p = state(gen++, o, 3);
        switch (k) {
        case 1:
            p.valid = 0;
            break;
        case 2:
            p.hpd = 1;
            break;
        case 3:
            p.pin = 5;
            break;
        case 4:
            p.orientation ^= 1;
            break;
        case 5:
            p.generation++;
            break;
        case 6:
            p.mux = 4;
            break;
        case 7:
            p.svid = 0;
            break;
        case 8:
            p.port = 1;
            break;
        case 9:
            p.open = true;
            break;
        case 10:
            p.ext = 1;
            break;
        }
        now += (k == 12 ? 2700ULL : k == 13 ? 1950ULL : 2450ULL) * 1000000ULL;
        return track.update(p, nowMs(), k == 14 ? idle + 1 : idle);
    };
    for (unsigned k = 1; k <= 14; ++k) {
        assert(!attach(1, k));
        assert(go() != 40);
    }
    assert(attach(1));
    for (unsigned bit = 0; bit < 32; ++bit) {
        hs ^= 1u << bit;
        assert(go() != 40);
        hs ^= 1u << bit;
        ss ^= 1u << bit;
        assert(go() != 40);
        ss ^= 1u << bit;
    }
    for (unsigned off : {0x39004u, 0x50024u, 0x39060u, 0x39064u, 0x50000u, 0x50004u, 0x5000cu, 0x50010u,
                         0x23000u, 0x23004u, 0x423b4u}) {
        bad = kGccPhys + off;
        replaceAt = 1;
        seen = 0;
        val = ~0u;
        assert(go() != 40);
        bad = 0;
    }
    sleeping = true;
    assert(go() != 40);
    sleeping = false;
    ++idle;
    assert(go() == 42);
    --idle;
    for (auto off : controls) {
        resetTrack();
        assert(attach(1));
        bad = kQmpPort0Phys + off;
        replaceAt = 2;
        seen = 0;
        val = ~0u;
        assert(go() != 40);
        bad = 0;
    }
    now += 1000000000;
    assert(go() != 40);
    resetTrack();
    assert(attach(1));
    ps = 0x23;
    assert(go() == 43);
    ps = 0x21;
    assert(writes == 0);
    for (unsigned i = 0; i < 100; ++i) {
        unsigned o = 1 - (i & 1);
        resetTrack();
        assert(attach(o));
        assert(go() == 40);
        assert(writes == 2 * (i + 1) && tc == 2 + o && ps == 0x21 + o * 2);
        resetTrack();
        assert(!track.update(p, nowMs(), idle));
        assert(go() != 40);
        int n = xfers;
        assert(attach(o));
        assert(go() == 44 && n == xfers && writes == 2 * (i + 1));
    }

    auto dock = [&](unsigned o) {
        resetTrack();
        assert(attach(o));
    };
    auto released = []() {
        assert(!ctx.portClaimed && !display.excludes(0));
    };
    released();
    assert(service.takes == service.drops);
    const unsigned initialTakes = service.takes;
    for (bool *blocked : {&sleeping, &ctx.treeValid, &ctx.linkActive, &ctx.hotplugMonitorEnabled,
                          &ctx.pathsEnabled, &ctx.boot.powered, &ctx.boot.mcuRunning, &ctx.boot.phyOn}) {
        *blocked = true;
        dock(1);
        assert(go() != 40);
        *blocked = false;
    }
    ctx.targetPort = 1;
    dock(1);
    assert(go() != 40);
    ctx.targetPort = 0;
    gAllowedMask = 1;
    dock(1);
    assert(go() != 40);
    gAllowedMask = 7;
    gAutoStop = 1;
    dock(1);
    assert(go() != 40);
    gAutoStop = 0;
    assert(initialTakes == service.takes && writes == 200);
    // Bypassing the caller cannot make the claimed-only helper write.
    dock(1);
    Capture direct{};
    assert(sampleClaimed(direct, &service, ctx, nullptr, 0) == 2 && writes == 200);

    // The display can still own the DP pipeline after PAN has already reported a dock.
    const auto monitor = x1e_typec_dp::packPort(0, 2, 3, 0xff01, true);
    display.update(0, monitor);
    assert(display.candidate() == 0);
    auto denied = [&]() {
        const unsigned takes = service.takes, drops = service.drops;
        const int reads = xfers;
        dock(1);
        assert(go() == 45 && writes == 200 && reads == xfers);
        assert(service.takes == takes + 1 && service.drops == drops);
        released();
    };
    denied();
    display.update(0, 0);
    display.update(0, x1e_typec_dp::packPort(1, 3, 4, 0xff01, false));
    display.update(1, monitor);
    for (bool *held : {&service.busyLock, &service.pipeActive, &service.routeSaved, &service.retimerSaved,
                       &service.failTake}) {
        *held = true;
        denied();
        *held = false;
    }
    raceLink = true;
    dock(1);
    assert(go() != 40 && writes == 200);
    raceLink = ctx.linkActive = false;
    released();
    dock(1);
    assert(go() == 40 && writes == 202 && display.candidate() == 1);
    released();
    display.update(1, 0);

    // A prior owner is not a successful claim by this attempt.
    assert(ctx.claimPort(true));
    const unsigned priorDrops = service.drops;
    dock(0);
    assert(go() != 40 && writes == 202 && service.drops == priorDrops);
    assert(ctx.portClaimed && display.excludes(0));
    assert(ctx.claimPort(false));

    // A failed return must stop the next attempt until the display accepts the release.
    service.failDrop = true;
    dock(0);
    assert(go() == 46 && !disabled && writes == 204 && releasePending && ctx.portClaimed && display.excludes(0));
    const unsigned priorTakes = service.takes;
    dock(1);
    assert(go() != 40 && writes == 204 && service.takes == priorTakes);
    assert(!retryRelease(ctx) && releasePending && ctx.portClaimed && display.excludes(0));
    service.failDrop = false;
    assert(retryRelease(ctx) && !releasePending);
    released();

    auto freshBoot = [&]() {
        released();
        assert(!releasePending);
        ctx = {};
        disabled = false;
        tc = 2;
        ps = 0x21;
        mode = 0x85;
    };
    auto usb4 = [&]() {
        assert(ctx.claimPort(true));
        ctx.dockProfileSaved = (ps << 16) | (mode << 8);
        ctx.treeValid = ctx.hotplugMonitorEnabled = true;
        ctx.boot.powered = ctx.boot.mcuRunning = ctx.boot.phyOn = true;
        ctx.dockDetached = true;
        ps = mode = 0;
    };
    usb4();
    // USB4 standby cannot yield while there is still activity or detach is unconfirmed.
    auto retained = [&](unsigned expected = 2) {
        const unsigned n = writes, stops = ctx.stops;
        dock(1);
        assert(go() == expected && !disabled && ctx.stops == stops && writes == n);
        assert(ctx.portClaimed && display.excludes(0));
    };
    ctx.dockDetached = false;
    retained();
    ctx.dockDetached = true;
    for (bool *busy : {&ctx.linkActive, &ctx.storage, &ctx.pathsEnabled, &ctx.boot.connected, &sleeping}) {
        *busy = true;
        retained();
        *busy = false;
    }
    ctx.idleRetimer = false;
    retained();
    ctx.idleRetimer = true;
    for (unsigned profile : {0u, 0x218400u, 0x238501u}) {
        ctx.dockProfileSaved = profile;
        retained(47);
    }
    ctx.dockProfileSaved = 0x218500;
    bad = kGccPhys + 0x39004;
    replaceAt = 1;
    seen = 0;
    val = ~0u;
    retained(47);
    bad = 0;
    for (unsigned *port : {&hs, &ss}) {
        *port ^= 1u;
        retained(47);
        *port ^= 1u;
    }
    unsigned stops = ctx.stops;
    // A real handback must drop the USB4 owner's claim and obtain a new, temporary claim.
    for (unsigned o : {1u, 1u, 0u, 0u}) {
        const unsigned takes = service.takes, drops = service.drops;
        dock(o);
        assert(go() == 40 && ctx.stops == stops + 1);
        ++stops;
        assert(tc == 2 + o && ps == 0x21 + o * 2 && mode == 0x85);
        assert(service.takes == takes + 1 && service.drops == drops + 2);
        released();
        usb4();
    }
    // Never touch the selectors after a failed PHY restore.
    const unsigned beforeRestore = writes;
    ctx.failRestore = true;
    dock(1);
    assert(go() == 47 && disabled && ctx.stops == stops + 1 && writes == beforeRestore);
    released();
    // New activity, a denied claim or unexpected retimer state after teardown never authorizes writes.
    for (unsigned fault = 0; fault < 4; ++fault) {
        freshBoot();
        usb4();
        ctx.expireAtStop = fault == 0;
        service.failTake = fault == 1;
        service.failDrop = fault == 2;
        if (fault == 3)
            mode = 0x85;
        dock(1);
        const unsigned failures[] = {47, 45, 46, 22};
        assert(go() == failures[fault] && disabled && writes == beforeRestore);
        service.failTake = service.failDrop = false;
        if (fault == 2)
            assert(releasePending && retryRelease(ctx));
        dock(0);
        assert(go() == 41 && writes == beforeRestore);
        released();
    }
    freshBoot();
    usb4();
    failMode = true;
    dock(1);
    assert(go() == 48 && disabled);
    released();
    failMode = false;
    freshBoot();
    const unsigned baseline = writes;
    resetTrack();
    assert(attach(1));
    failPS = true;
    assert(go() == 32 && disabled);
    failPS = false;
    resetTrack();
    assert(attach(0));
    assert(go() == 41 && writes == baseline + 1);
    released();
    puts("PASS 100 alternations, 100 same, no replay, 14 invalid transitions, 64 root bit changes, clock and "
         "COM fault injection, DP and USB4 to dock, ownership and failure recovery, failed PS write lockout");
}
