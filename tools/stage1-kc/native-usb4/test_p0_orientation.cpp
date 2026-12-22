// SPDX-License-Identifier: BSD-2-Clause-Patent
// Model I/O only. No driver or hardware access.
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
struct IOService {
};
namespace x1e_usb4_r1
{
struct R1Context {
};
} // namespace x1e_usb4_r1
struct Capture {
    Snapshot port{};
    uint32_t mode = 2, cmd, sts, usb2, usb3, clocks[11]{}, com[13]{}, fw, busy, ios, irq, ps;
    int result;
};
static Snapshot p;
static bool permitted;
static int xfers;
static bool failPS;
static unsigned bad, replaceAt, seen, val;
static bool automaticOK();
static unsigned writes = 0, tc = 2, ps = 0x21, hs = 0xe0002a0, ss = 0xe0002a0;
static uint64_t now = 40000000;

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
    assert(addr == 8 && *reg == 0);
    if (tx == 2) {
        if (failPS)
            return 1;
        assert((!p.open && automaticOK()) && hs == 0xe0002a0 && ss == hs && rx == 0 && reg[1] == (ps ^ 2));
        ps = reg[1];
        ++writes;
        return 0;
    }
    assert(tx == 1 && rx == 3);
    ++xfers;
    dst[0] = ps;
    dst[1] = 0x85;
    dst[2] = 0;
    return 0;
}
static bool ready(const x1e_usb4_r1::R1Context &)
{
    return permitted;
}
static bool pan(IOService *, Snapshot &s)
{
    s = p;
    return p.valid;
}
static unsigned idle = 10;
static bool isIdle(IOService *, uint32_t &e)
{
    e = idle;
    return e;
}
#include "X1EP0Orientation.inc"

static bool automaticOK()
{
    return track.phase == 5;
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
    permitted = true;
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
        x1e_usb4_r1::R1Context ctx{};
        return sample(s, nullptr, ctx);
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
    permitted = false;
    assert(go() != 40);
    permitted = true;
    ++idle;
    assert(go() != 40);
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
    resetTrack();
    assert(attach(1));
    failPS = true;
    assert(go() == 32 && disabled);
    failPS = false;
    resetTrack();
    assert(attach(0));
    assert(go() == 41 && writes == 201);
    puts("PASS 100 alternations, 100 same, no replay, 14 invalid transitions, 64 root bit changes, clock and "
         "COM fault injection, failed PS write lockout");
}
