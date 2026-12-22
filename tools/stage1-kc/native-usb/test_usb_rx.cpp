// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "X1EUsbRx.h"
static void check(unsigned bus = 2, unsigned phys = 0x0a600000u, unsigned sid = 0x1420,
                  unsigned cap = 0x01100020, unsigned hcs = 0x02000040, unsigned bad = 0, unsigned onRead = 0,
                  unsigned val = 0, int expected = 8)
{
    unsigned rx = usbRx::oldRx, writes = 0, reads = 0;
    auto rd = [&](unsigned off) -> unsigned {
        if (off == bad && ++reads == onRead)
            return val;
        switch (off) {
        case 0xc1a0:
            return 0x3139312a;
        case 0xc1a4:
            return 0x736f3033;
        case 0xc11c:
            return 0x81601808;
        case 0xc19c:
            return 0;
        case 0x34:
        case 0x38:
        case 0x3c:
        case 0x50:
        case 0x54:
        case 0x58:
            return 0;
        case 0x00:
            return cap;
        case 0x04:
            return hcs;
        case 0xc120:
            return 0x33313130;
        case 0xc110:
            return 0x101005;
        case 0x20:
            return 0;
        case 0x24:
            return 1;
        case 0x420:
        case 0x430:
            return 0x20002a0;
        case 0xc10c:
            return rx;
        case 0xc100:
            return 0x2222000e;
        case 0xc140:
            return 0x4020400a;
        case 0xc15c:
            return 0x0da00d86;
        default:
            assert(false);
            return 0;
        }
    };
    auto wr = [&](unsigned off, unsigned v) {
        assert(!writes++ && off == 0xc10c && v == 0x00f30000 && (v ^ rx) == 0x04000000);
        rx = v;
    };
    usbRx::Trace tr{};
    auto rc = usbRx::attempt(tr, bus, phys, sid, cap, hcs, rd, wr);
    assert(rc == unsigned(expected));
    assert(writes == unsigned(expected == 8 || expected == 7));
}
int main()
{
    check();
    check(3, 0xa800000, 0x1460);
    check(3, 0xa800000, 0x1420, 0x1100020, 0x2000040, 0, 0, 0, 1);
    check(3, 0xa600000, 0x1460, 0x1100020, 0x2000040, 0, 0, 0, 1);
    check(2, 0xa800000, 0x1420, 0x1100020, 0x2000040, 0, 0, 0, 1);
    assert(usbRx::lookup(2, 0xa600000) != usbRx::lookup(3, 0xa800000));
    assert(!usbRx::lookup(1, 0xa000000));
    check(1, 0xa000000, 0x14a0, 0x1100020, 0x2000040, 0, 0, 0, 1);
    auto inj = [](unsigned off, unsigned at, unsigned data, int expected) {
        check(2, 0xa600000, 0x1420, 0x1100020, 0x2000040, off, at, data, expected);
    };
    inj(0xc1a0, 1, ~0u, 9);
    inj(0xc1a4, 1, ~0u, 9);
    inj(0xc11c, 1, ~0u, 9);
    inj(0xc19c, 1, ~0u, 9);
    inj(0xc120, 1, 0x33321100, 2);
    inj(0xc110, 1, 0x2000, 2);
    inj(0x20, 1, 1, 3);
    inj(0x24, 1, 0, 3);
    for (unsigned off = 0x420; off <= 0x430; off += 16) {
        for (unsigned sc = 0; sc < 1024; sc++)
            if (sc != 0x2a0)
                inj(off, 1, sc, 4);
        for (unsigned i = 17; i <= 23; i++)
            inj(off, 1, (1u << i) | 0x2a0, 4);
        inj(off, 2, 0xe001203, 6);
    }
    inj(0xc10c, 1, 0x00f30000, 5);
    inj(0xc100, 1, ~0u, 5);
    inj(0xc140, 1, ~0u, 5);
    inj(0xc15c, 1, ~0u, 5);
    inj(0xc10c, 2, 0, 6);
    inj(0x20, 2, 1, 6);
    inj(0x24, 2, 0, 6);
    inj(0xc10c, 3, 0x04f30000, 7);
    inj(0xc10c, 4, 0xffffffff, 7);
    puts("PASS exact P0 one write, 2046 non-idle low fields, change bits, wrong bus/identity, halt, drift "
         "and failed readbacks");

    auto cold = [](unsigned bad, unsigned at, unsigned data, bool expected, unsigned hs = 0x20206e1,
                   unsigned ss = 0x24002c0) {
        unsigned rx = usbRx::oldRx, writes = 0, reads = 0;
        auto rd = [&](unsigned off) -> unsigned {
            if (off == bad && ++reads == at)
                return data;
            switch (off) {
            case 0x00:
                return 0x1100020;
            case 0x04:
                return 0x2000040;
            case 0x34:
            case 0x38:
            case 0x3c:
            case 0x50:
            case 0x54:
            case 0x58:
                return 0;
            case 0xc1a0:
                return 0x3139312a;
            case 0xc1a4:
                return 0x736f3033;
            case 0xc11c:
                return 0x81601808;
            case 0xc19c:
                return 0;
            case 0xc120:
                return 0x33313130;
            case 0xc110:
                return 0x101005;
            case 0x20:
                return 0;
            case 0x24:
                return 0x11;
            case 0x420:
                return hs;
            case 0x430:
                return ss;
            case 0xc10c:
                return rx;
            case 0xc100:
                return 0x2222000e;
            case 0xc140:
                return 0x4020400a;
            case 0xc15c:
                return 0x0da00d86;
            default:
                assert(false);
                return ~0u;
            }
        };
        auto wr = [&](unsigned off, unsigned v) {
            assert(!writes++ && off == 0xc10c && v == 0x00f30000);
            rx = v;
        };
        usbRx::Trace t{};
        unsigned rc = usbRx::attempt(t, 2, 0xa600000, 0x1420, 0x1100020, 0x2000040, rd, wr, true);
        assert((rc == 8) == expected && writes == unsigned(expected));
        assert(t.cold == 1);
    };
    cold(~0u, 0, 0, true);
    cold(~0u, 0, 0, false, 0xe000e03, 0xe001203);
    unsigned ids[] = {0xc1a0, 0xc1a4, 0xc11c, 0xc19c};
    for (auto id : ids)
        for (unsigned j = 1; j <= 2; j++)
            cold(id, j, 1, false);
    cold(0x24, 1, 1, false);
    unsigned offsets[] = {0x34, 0x38, 0x3c, 0x50, 0x54, 0x58};
    for (auto off : offsets)
        for (unsigned a = 1; a < 3; a++)
            for (unsigned bit = 0; bit < 32; bit++)
                cold(off, a, 1u << bit, false);
    unsigned stable[] = {0x20, 0x24, 0x420, 0x430, 0xc100, 0xc110, 0xc120, 0xc140, 0xc15c, 0xc10c};
    for (auto off : stable)
        for (unsigned a = 1; a < 3; a++)
            cold(off, a, ~0u, false);
    cold(0, 1, ~0u, false);
    cold(4, 1, ~0u, false);
    for (unsigned bit = 0; bit < 32; bit++) {
        unsigned b = 1u << bit;
        bool legal = false;
        cold(0x420, 1, 0x20206e1 ^ b, false);
        cold(0x430, 2, 0x24002c0 ^ b, false);
        cold(~0u, 0, 0, legal, 0x20206e1 ^ b, 0x24002c0);
        cold(~0u, 0, 0, legal, 0x20206e1, 0x24002c0 ^ b);
    }
    for (auto off : offsets)
        for (unsigned a = 1; a < 3; a++)
            for (unsigned bit = 0; bit < 32; bit++)
                check(3, 0xa800000, 0x1460, 0x1100020, 0x2000040, off, a, 1u << bit, a == 1 ? 10 : 12);
    puts("PASS separate P0/P1, rejected wrong controller and SID, 384 extra P1 queue mutations");
    puts("PASS pre-attach: disabled pair only, 8 IP/config mutations, 384 slot/queue changes, 22 invalid "
         "signatures/status, 128 port and drift checks");
}
