// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "WifiJoinCoverage.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <random>

struct nw_wifi_channel {
    uint32_t freq_mhz, flags;
};
constexpr unsigned excluded = 1u | 4u | 128u; // disabled, DFS, no 20 MHz in this fixture

int main()
{

    // All moves between the two common 5 GHz blocks. Include passive-only
    // channels, preserve their flags, and leave the caller's list at the tail.
    nw_wifi_channel common[11] = { { 5180, 2 }, { 5200, 2 }, { 5220, 2 }, { 5240, 2 }, { 5745, 2 }, { 5765, 2 },
        { 5785, 2 }, { 5805, 2 }, { 5825, 2 }, { 5260, 4 }, { 5975, 2 } };
    unsigned transitions = 0;
    for (unsigned i = 0; i < 9; i++)
        for (unsigned j = 0; j < 9; j++)
            if (i != j) {
                unsigned f[64] = { common[i].freq_mhz, 2437 };
                unsigned n = joinCoverage(f, 2, common, 11, excluded);
                assert(n == 10 && f[8] == common[i].freq_mhz && f[9] == 2437);
                assert(std::count(f, f + n, common[j].freq_mhz) == 1);
                assert(common[j].flags == 2);
                for (auto bad : { 5260u, 5975u })
                    assert(std::count(f, f + n, bad) == 0);
                transitions++;
            }
    assert(!joinCoverageEligible(true, 3, true, 0, false, 2, false));
    assert(!joinCoverageEligible(true, 1, true, 1, false, 2, false));
    assert(!joinCoverageEligible(true, 1, true, 0, false, 2, true));
    assert(!joinCoverageEligible(true, 1, false, 0, false, 2, false));
    printf(
        "PASS %u 5GHz channel moves, regulatory flags unchanged, cached/linked/busy excluded\n", transitions);

    for (int i = 0; i < 16; i++)
        for (unsigned c = 0; c <= 65; c++)
            assert(
                joinCoverageEligible(i & 1, 1, i & 2, i & 4, i & 8, c, false) == (i == 3 && c > 0 && c <= 8));
    unsigned m[64] = { 5180, 2437 };
    nw_wifi_channel hw[] = { { 5180, 0 }, { 5200, 0 }, { 5220, 1 }, { 5240, 128 }, { 5260, 4 }, { 5700, 2 },
        { 5745, 0 }, { 5955, 0 }, { 5200, 0 } };
    assert(joinCoverage(m, 2, hw, 9, excluded) == 4 && m[0] == 5200 && m[1] == 5745 && m[2] == 5180
        && m[3] == 2437);
    unsigned small[3] = { 2412, 5180 };
    assert(joinCoverage(small, 2, common, 11, excluded) == 3);
    assert(small[0] == 5200 && small[1] == 2412 && small[2] == 5180);
    assert(joinCoverage(m, 2, static_cast<const nw_wifi_channel*>(nullptr), 9, excluded) == 2);
    std::mt19937 rng(163);
    for (int i = 0; i < 5000; i++) {
        nw_wifi_channel c[100];
        unsigned f[64] = { 2437, 5180 };
        for (auto& a : c)
            a = { 5000u + unsigned(rng() % 210) * 5u, unsigned(rng() % 3 == 0 ? rng() % 256 : 0) };
        auto n = joinCoverage(f, 2, c, 100, excluded);
        assert(n >= 2 && n <= 11 && f[n - 2] == 2437 && f[n - 1] == 5180);
        for (unsigned j = 0; j + 2 < n; j++) {
            assert(f[j] >= 5180 && f[j] <= 5825 && std::find(f, f + j, f[j]) == f + j);
            assert(
                std::any_of(c, c + 100, [&](auto a) { return a.freq_mhz == f[j] && !(a.flags & excluded); }));
        }
    }
    printf("PASS join coverage, 36+6 -> 40,149, 5000 randomized regulatory sets\n");
}
