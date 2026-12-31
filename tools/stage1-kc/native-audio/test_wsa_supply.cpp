// SPDX-License-Identifier: MIT
#include "X1EWsaSupply.h"
#include <cassert>
#include <cstdio>
#include <map>
using namespace x1e_audio;

int main()
{
    // The engine's own table already holds the single-cell thresholds.
    const uint8_t oneCell[15] = { 0x5B, 0x62, 0x6A, 0x72, 0x79, 0x7E, 0x84, 0x8B, 0x90, 0x9D, 0xAA, 0xB7, 0xC1, 0xD0, 0xEC };
    for (unsigned i = 0; i < 15; ++i) {
        assert(wsaClshVth(kWsaSupply1S, i) == oneCell[i]);
        assert(wsaClshVth(kWsaSupplyUnknown, i) == oneCell[i]);
        assert(wsaClshVth(kWsaSupply2S, i) >= oneCell[i] && wsaClshVth(kWsaSupply3S, i) >= wsaClshVth(kWsaSupply2S, i));
        for (uint8_t s = 1; s <= 3 && i; ++s) assert(wsaClshVth(s, i) >= wsaClshVth(s, i - 1));
    }
    assert(wsaClshVth(kWsaSupply2S, 0) == 0x79 && wsaClshVth(kWsaSupply3S, 0) == 0xA0);

    for (unsigned s = 0; s < 256; ++s) {
        const uint8_t got = wsaSupply((uint8_t)s, 0);
        assert(got == (s >= 1 && s <= 3 ? s : 0));
        for (uint8_t known = 1; known <= 3; ++known) assert(wsaSupply((uint8_t)s, known) == known);
    }
    assert(wsaCurrentLimit(0) == 0x15 && wsaCurrentLimit(1) == 0x15 && wsaCurrentLimit(2) == 0x11 && wsaCurrentLimit(3) == 0x0D);
    assert(wsaAnaWo0(0, 0x1D) == 0x1D && wsaAnaWo0(2, 0x1D) == 0xDD && wsaAnaWo0(3, 0x2D) == 0xED);

    for (uint8_t supply = 0; supply <= 3; ++supply) {
        std::map<uint16_t, uint8_t> reg = { { 0x3040, 0xD3 }, { 0x34D1, 0x81 }, { 0x34D2, 0x0C }, { 0x306A, 0x00 } };
        unsigned writes = 0;
        auto put = [&](uint16_t r, uint8_t mask, uint8_t val) {
            assert(!(val & ~mask));
            assert(r != 0x304C && r != 0x34B1 && r != 0x3504 && r != 0x34B9); // overcurrent limit and gains
            reg[r] = (uint8_t)((reg[r] & ~mask) | val);
            ++writes;
            return true;
        };
        assert(wsaApplySupply(supply, put));
        if (!supply) { assert(!writes); continue; }
        assert(reg[0x3005] == (supply == 3 ? 0x33 : 0x77) && reg[0x3006] == 0x40 && reg[0x3433] == 0xC0 && reg[0x3460] == 0x1D);
        assert(reg[0x3040] == (supply == 1 ? 0xD3 : 0xD2));
        assert(reg[0x34D1] == (supply == 2 ? 0x21 : 0x81) && reg[0x34D2] == (supply == 2 ? 0x13 : 0x0C));
        assert(reg[0x306A] == (supply == 2 ? 0x02 : 0x00) && reg.count(0x3045) == (supply == 2 ? 1u : 0u));
        if (supply == 2)
            assert(reg[0x3045] == 0x06 && reg[0x3046] == 0x14 && reg[0x3047] == 0x19 && reg[0x3048] == 0x1B && reg[0x3049] == 0x1C);
        for (unsigned i = 0; i < 15; ++i)
            assert(supply == 1 ? !reg.count((uint16_t)(0x34E1 + i)) : reg[(uint16_t)(0x34E1 + i)] == wsaClshVth(supply, i));
        for (unsigned stop = 1; stop <= writes; ++stop) { // stops at the first bus error
            unsigned n = 0;
            assert(!wsaApplySupply(supply, [&](uint16_t, uint8_t, uint8_t) { return ++n != stop; }));
            assert(n == stop);
        }
    }
    puts("wsa supply settings: PASS");
}
