// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "X1EGpuDcvsPolicy.h"
#include "X1EGpuTlbBatch.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

struct DummyMd {
    int id = 0;
};

static void testSpeedBinDecode()
{
    uint32_t bin = 0, opp = 0;

    // bin = 0 -> OPP 13 (1500 MHz)
    assert(x1e_gpu::decodeX1eGpuSpeedBin(0u << 15, &bin, &opp));
    assert(bin == 0u && opp == 13u);

    // bin = 1 -> OPP 13 (1500 MHz)
    assert(x1e_gpu::decodeX1eGpuSpeedBin((0xA5u) | (1u << 15) | (0x12u << 24), &bin, &opp));
    assert(bin == 1u && opp == 13u);

    // bin = 2 (X1E-78-100) -> OPP 11 (1250 MHz)
    assert(x1e_gpu::decodeX1eGpuSpeedBin((2u << 15) | 0x43u, &bin, &opp));
    assert(bin == 2u && opp == 11u);

    // bin = 3 -> OPP 9 (1100 MHz)
    assert(x1e_gpu::decodeX1eGpuSpeedBin(3u << 15, &bin, &opp));
    assert(bin == 3u && opp == 9u);

    // Unreadable / invalid -> conservative fallback OPP 11
    assert(!x1e_gpu::decodeX1eGpuSpeedBin(0xFFFFFFFFu, &bin, &opp));
    assert(opp == 11u);
    assert(!x1e_gpu::decodeX1eGpuSpeedBin(0x7u << 15, &bin, &opp));
    assert(opp == 11u);
}

static void testTlbBatchQueue()
{
    x1e_gpu::TlbBatchQueue<DummyMd> q{};
    DummyMd d1{1}, d2{2}, d3{3};

    // Push 2 small entries (<= 512 pages total)
    assert(!q.shouldFlushAfterPush(4096ULL));
    assert(q.push(0x10000000ULL, 16384ULL, &d1, false));
    assert(q.push(0x10010000ULL, 32768ULL, &d2, true));
    assert(q.count == 2u);
    assert(q.totalBytes == 49152ULL);
    assert(q.totalPages == 12ULL);

    // Overlap checks
    assert(q.overlaps(0x10000000ULL, 4096ULL));
    assert(q.overlaps(0x10002000ULL, 8192ULL));
    assert(q.overlaps(0x1000F000ULL, 8192ULL));
    assert(!q.overlaps(0x10004000ULL, 49152ULL));
    assert(!q.overlaps(0x20000000ULL, 4096ULL));
    assert(q.overlaps(UINT64_MAX - 4096ULL, 8192ULL) == false);

    // Drain all
    x1e_gpu::TlbBatchQueue<DummyMd>::Entry out[32];
    uint64_t pages = 0ULL;
    uint32_t n = q.drain(out, 32u, &pages);
    assert(n == 2u && pages == 12ULL);
    assert(out[0].md == &d1 && out[0].readOnly == false);
    assert(out[1].md == &d2 && out[1].readOnly == true);
    assert(q.count == 0u && q.totalBytes == 0ULL && q.totalPages == 0ULL);

    // Watermark by bytes (>= 64 MiB)
    assert(q.push(0x20000000ULL, 32ULL << 20, &d1, false));
    assert(!q.shouldFlushAfterPush(16ULL << 20));
    assert(q.shouldFlushAfterPush(32ULL << 20));
    assert(q.drain(out, 32u, &pages) == 1u);

    // Watermark by entry count (32)
    for (uint32_t i = 0; i < 31u; ++i) {
        assert(!q.shouldFlushAfterPush(4096ULL));
        assert(q.push(0x30000000ULL + i * 4096ULL, 4096ULL, &d3, false));
    }
    assert(q.push(0x30000000ULL + 31u * 4096ULL, 4096ULL, &d3, false));
    assert(q.shouldFlushAfterPush(4096ULL));
    assert(!q.push(0x30000000ULL + 32u * 4096ULL, 4096ULL, &d3, false));
    assert(q.drain(out, 32u, &pages) == 32u && pages == 32ULL);
}

static void testDcvsPolicyBounds()
{
    static constexpr uint32_t kMhz[x1e_dcvs::kNumOpps] = {
        0u, 300u, 390u, 550u, 687u, 744u, 800u, 925u, 1000u, 1100u, 1175u, 1250u, 1375u, 1500u
    };

    // Stock 1250 MHz cap must clamp to OPP 11
    x1e_dcvs::X1EDcvsParams p11{2u, 11u, 6u, 20u, 9u, 0u, 120000000ULL, 80000000ULL, 50000000ULL};
    x1e_dcvs::X1EDcvsState st{};
    st.curOpp = 11u;
    x1e_dcvs::X1EDcvsSample s{1000000000ULL, 10000000ULL, 10000000ULL, 0ULL, true};
    auto d11 = x1e_dcvs::x1eDcvsStep(kMhz, x1e_dcvs::kNumOpps, p11, st, s);
    assert(d11.wantOpp == 11u);

    // Unlocked 1500 MHz cap must allow OPP 13 under full load
    x1e_dcvs::X1EDcvsParams p13{2u, 13u, 6u, 20u, 9u, 0u, 120000000ULL, 80000000ULL, 50000000ULL};
    st.curOpp = 11u;
    auto d13 = x1e_dcvs::x1eDcvsStep(kMhz, x1e_dcvs::kNumOpps, p13, st, s);
    assert(d13.wantOpp == 13u);

    // Locked OPP 12 must honor 12 when maxOpp >= 12
    x1e_dcvs::X1EDcvsParams p12Lock = p13;
    p12Lock.oppLock = 12u;
    auto d12 = x1e_dcvs::x1eDcvsStep(kMhz, x1e_dcvs::kNumOpps, p12Lock, st, s);
    assert(d12.wantOpp == 12u && d12.locked);
}

static void testDcvsSwapFloorAllowsDownscaleFromHighOpp()
{
    static constexpr uint32_t kMhz[x1e_dcvs::kNumOpps] = {
        0u, 300u, 390u, 550u, 687u, 744u, 800u, 925u, 1000u, 1100u, 1175u, 1250u, 1375u, 1500u
    };

    const uint64_t dtNs = 10000000ULL; // 10 ms
    const x1e_dcvs::X1EDcvsParams params{
        2u, 11u, 6u, 20u, 6u, 0u,
        120000000ULL, // 120 ms swap hold
        80000000ULL,  // 80 ms idle floor
        50000000ULL   // 50 ms wake boost
    };
    x1e_dcvs::X1EDcvsState st{};
    st.curOpp = 11u; // 1250 MHz

    uint64_t nowNs = 1000000000ULL;
    // Continuous low-load swaps (5% busy, swap every 10 ms) must scale down to swapFloorOpp (6 = 800 MHz)
    for (int i = 0; i < 60; ++i) {
        nowNs += dtNs;
        const x1e_dcvs::X1EDcvsSample s{nowNs, dtNs, dtNs / 20ULL, 1ULL, true};
        auto dec = x1e_dcvs::x1eDcvsStep(kMhz, x1e_dcvs::kNumOpps, params, st, s);
        assert(dec.swapFloorActive);
        assert(dec.wantOpp >= params.swapFloorOpp);
        if (dec.wantOpp != st.curOpp) {
            st.curOpp = dec.wantOpp;
            st.downCount = 0u;
        }
    }
    assert(st.curOpp == 6u);

    // Continued low-load swaps must hold at swapFloorOpp (6) without dropping below
    for (int i = 0; i < 20; ++i) {
        nowNs += dtNs;
        const x1e_dcvs::X1EDcvsSample s{nowNs, dtNs, dtNs / 20ULL, 1ULL, true};
        auto dec = x1e_dcvs::x1eDcvsStep(kMhz, x1e_dcvs::kNumOpps, params, st, s);
        assert(dec.swapFloorActive && dec.wantOpp == 6u);
        st.curOpp = dec.wantOpp;
    }

    // After swaps stop and GPU stays idle past swapHoldNs + idleFloorNs (250 ms), must drop to minOpp (2)
    for (int i = 0; i < 25; ++i) {
        nowNs += dtNs;
        const x1e_dcvs::X1EDcvsSample s{nowNs, dtNs, 0ULL, 0ULL, false};
        auto dec = x1e_dcvs::x1eDcvsStep(kMhz, x1e_dcvs::kNumOpps, params, st, s);
        if (dec.wantOpp != st.curOpp) {
            st.curOpp = dec.wantOpp;
            st.downCount = 0u;
        }
    }
    assert(st.curOpp == params.minOpp);
}

int main()
{
    testSpeedBinDecode();
    testTlbBatchQueue();
    testDcvsPolicyBounds();
    testDcvsSwapFloorAllowsDownscaleFromHighOpp();
    std::printf("test_gpu_route2: ALL_PASSED\n");
    return 0;
}
