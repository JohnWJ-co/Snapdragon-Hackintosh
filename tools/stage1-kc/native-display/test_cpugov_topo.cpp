// SPDX-License-Identifier: MIT
// Host ASan/UBSan unit test for X1ECpuTopology (12-core default, detected 10-core X1P-64-100 4+3+3).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "X1ECpuTopology.h"

namespace {

struct MockCpus {
    uint32_t onlineCount = 12u;
    uint64_t busy[x1e_cputopo::kMaxCpus] = {};
    uint64_t idle[x1e_cputopo::kMaxCpus] = {};
};

static MockCpus gMock;

static int mockRead(unsigned int cpuId, uint64_t *busyMach, uint64_t *idleMach)
{
    if (cpuId >= gMock.onlineCount || cpuId >= x1e_cputopo::kMaxCpus)
        return -1;
    *busyMach = gMock.busy[cpuId];
    *idleMach = gMock.idle[cpuId];
    return 0;
}

// Mirrors an XNU ml_get_cpu_number() lookup over the ADT MPIDR layout:
// phys = (cluster << 16) | (core << 8), clusters 0..2, core slots 0..3.
// 12-core: all 12 slots; 10-core X1P-64-100: 0x10300 (cpu7) and 0x20300 (cpu11) fused off.
static int lookup12(uint32_t physId)
{
    static const uint32_t ids[12] = {
        0x00000, 0x00100, 0x00200, 0x00300,
        0x10000, 0x10100, 0x10200, 0x10300,
        0x20000, 0x20100, 0x20200, 0x20300,
    };
    for (int i = 0; i < 12; ++i) {
        if (ids[i] == physId)
            return i;
    }
    return -1;
}

static int lookup10(uint32_t physId)
{
    static const uint32_t ids[10] = {
        0x00000, 0x00100, 0x00200, 0x00300,
        0x10000, 0x10100, 0x10200,
        0x20000, 0x20100, 0x20200,
    };
    for (int i = 0; i < 10; ++i) {
        if (ids[i] == physId)
            return i;
    }
    return -1;
}

static int lookupDuplicate(uint32_t physId)
{
    return (physId == 0x00000 || physId == 0x00100) ? 0 : -1;
}

static int lookupHole(uint32_t physId)
{
    return (physId == 0x00000) ? 0 : (physId == 0x00200 ? 2 : -1);
}

static int lookupTooMany(uint32_t physId)
{
    int v = lookup12(physId);
    return (v == 11) ? 13 : v;
}

static void testDefault12CoreMap()
{
    assert(x1e_cputopo::kDefaultMap.cpuCount == 12u);
    assert(x1e_cputopo::kDefaultPhysMask == 0xfffu);
    x1e_cputopo::Topology t = x1e_cputopo::defaultTopology();
    assert(t.map.cpuCount == 12u && t.physMask == 0xfffu);

    gMock = MockCpus{};
    uint64_t prevB[x1e_cputopo::kMaxCpus] = {};
    uint64_t prevI[x1e_cputopo::kMaxCpus] = {};
    auto r0 = x1e_cputopo::sampleClusters(t.map, mockRead, prevB, prevI, false);
    assert(r0.ok && r0.sampledCpus == 12u);

    for (uint32_t c = 0; c < 12u; ++c) {
        gMock.busy[c] += (c < 4u) ? 100ULL : ((c < 8u) ? 500ULL : 900ULL);
        gMock.idle[c] += (c < 4u) ? 900ULL : ((c < 8u) ? 500ULL : 100ULL);
    }
    auto r1 = x1e_cputopo::sampleClusters(t.map, mockRead, prevB, prevI, true);
    assert(r1.ok && r1.sampledCpus == 12u);
    assert(r1.activeInCluster[0] == 4u && r1.avgU[0] == 10u && r1.maxU[0] == 10u);
    assert(r1.activeInCluster[1] == 4u && r1.avgU[1] == 50u && r1.maxU[1] == 50u);
    assert(r1.activeInCluster[2] == 4u && r1.avgU[2] == 90u && r1.maxU[2] == 90u);
}

static void testDetectTopologies()
{
    x1e_cputopo::Topology t = {};

    assert(x1e_cputopo::detect(lookup12, t));
    assert(t.map.cpuCount == 12u && t.physMask == 0xfffu);
    for (uint32_t c = 0; c < 12u; ++c)
        assert(t.map.clusterOf[c] == (c < 4u ? 0u : (c < 8u ? 1u : 2u)));

    // 10-core X1P-64-100 4+3+3: cpu7/cpu11 fused off -> logical 0-3 cluster 0, 4-6 cluster 1, 7-9 cluster 2.
    x1e_cputopo::Topology t10 = {};
    assert(x1e_cputopo::detect(lookup10, t10));
    assert(t10.map.cpuCount == 10u && t10.physMask == 0x77fu);
    for (uint32_t c = 0; c < 4u; ++c)  assert(t10.map.clusterOf[c] == 0u);
    for (uint32_t c = 4u; c < 7u; ++c) assert(t10.map.clusterOf[c] == 1u);
    for (uint32_t c = 7u; c < 10u; ++c) assert(t10.map.clusterOf[c] == 2u);

    // Bad lookups fall back (return false) instead of producing a bogus map.
    x1e_cputopo::Topology bad = {};
    assert(!x1e_cputopo::detect(nullptr, bad));
    assert(!x1e_cputopo::detect(lookupDuplicate, bad));
    assert(!x1e_cputopo::detect(lookupHole, bad));
    assert(!x1e_cputopo::detect(lookupTooMany, bad));
}

static void test10CoreSampling()
{
    x1e_cputopo::Topology t10 = {};
    assert(x1e_cputopo::detect(lookup10, t10));

    gMock = MockCpus{};
    gMock.onlineCount = 10u;
    uint64_t prevB[x1e_cputopo::kMaxCpus] = {};
    uint64_t prevI[x1e_cputopo::kMaxCpus] = {};

    auto r0 = x1e_cputopo::sampleClusters(t10.map, mockRead, prevB, prevI, false);
    assert(r0.ok && r0.sampledCpus == 10u);

    // cluster 0: 4x 10%, cluster 1: 3x 60%, cluster 2: 3x 90%
    for (uint32_t c = 0; c < 4u; ++c)  { gMock.busy[c] += 100ULL; gMock.idle[c] += 900ULL; }
    for (uint32_t c = 4u; c < 7u; ++c) { gMock.busy[c] += 600ULL; gMock.idle[c] += 400ULL; }
    for (uint32_t c = 7u; c < 10u; ++c){ gMock.busy[c] += 900ULL; gMock.idle[c] += 100ULL; }

    auto r1 = x1e_cputopo::sampleClusters(t10.map, mockRead, prevB, prevI, true);
    assert(r1.ok && r1.sampledCpus == 10u);
    assert(r1.activeInCluster[0] == 4u && r1.avgU[0] == 10u && r1.maxU[0] == 10u);
    assert(r1.activeInCluster[1] == 3u && r1.avgU[1] == 60u && r1.maxU[1] == 60u);
    assert(r1.activeInCluster[2] == 3u && r1.avgU[2] == 90u && r1.maxU[2] == 90u);
}

static void testOfflineSkipAndWrap()
{
    // A 12-core map on a 10-core machine: cpu10..11 return -1, sampling stays OK and averages per active core.
    gMock = MockCpus{};
    gMock.onlineCount = 10u;
    uint64_t prevB[x1e_cputopo::kMaxCpus] = {};
    uint64_t prevI[x1e_cputopo::kMaxCpus] = {};
    for (uint32_t c = 0; c < 10u; ++c) { gMock.busy[c] = 1000ULL; gMock.idle[c] = 1000ULL; }

    auto initRes = x1e_cputopo::sampleClusters(x1e_cputopo::kDefaultMap, mockRead, prevB, prevI, false);
    assert(initRes.ok && initRes.sampledCpus == 10u);

    for (uint32_t c = 0; c < 4u; ++c) { gMock.busy[c] += 500ULL; gMock.idle[c] += 500ULL; }
    for (uint32_t c = 4u; c < 8u; ++c) { gMock.busy[c] += 250ULL; gMock.idle[c] += 750ULL; }
    gMock.busy[8] += 800ULL; gMock.idle[8] += 200ULL;
    gMock.busy[9] += 600ULL; gMock.idle[9] += 400ULL;

    auto res = x1e_cputopo::sampleClusters(x1e_cputopo::kDefaultMap, mockRead, prevB, prevI, true);
    assert(res.ok && res.sampledCpus == 10u);
    assert(res.activeInCluster[2] == 2u && res.avgU[2] == 70u && res.maxU[2] == 80u);

    // All CPUs offline -> not ok; counter decrease clamps to 0.
    gMock = MockCpus{};
    gMock.onlineCount = 0u;
    auto empty = x1e_cputopo::sampleClusters(x1e_cputopo::kDefaultMap, mockRead, prevB, prevI, true);
    assert(!empty.ok && empty.sampledCpus == 0u);

    gMock.onlineCount = 4u;
    for (uint32_t c = 0; c < 4u; ++c) { prevB[c] = 5000ULL; prevI[c] = 5000ULL; gMock.busy[c] = 100ULL; gMock.idle[c] = 100ULL; }
    auto wrapped = x1e_cputopo::sampleClusters(x1e_cputopo::kDefaultMap, mockRead, prevB, prevI, true);
    assert(wrapped.ok && wrapped.sampledCpus == 4u);
    assert(wrapped.avgU[0] == 0u && wrapped.activeInCluster[1] == 0u && wrapped.avgU[1] == 0u);
}

} // namespace

int main()
{
    testDefault12CoreMap();
    testDetectTopologies();
    test10CoreSampling();
    testOfflineSkipAndWrap();
    printf("test_cpugov_topo: PASS (12-core default, detected 10-core 4+3+3 map/0x77f, fallbacks & wrap OK)\n");
    return 0;
}
