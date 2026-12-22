// SPDX-License-Identifier: MIT
// Clean-room per-CPU to SCMI cluster mapping and utilization aggregation for X1E / X1P Oryon SoCs.
//
// Replaces the hardcoded 12-core (c < 12, c >> 2, sumU / 4) assumptions in X1EGopDisplay gov=3 so
// 10-core X1P-64-100 (4+3+3) and partial-core topologies sample cleanly without aborting when
// higher logical CPU slots are absent. The 12-core X1E80100 (3 clusters x 4 cores) layout stays
// the default whenever detection does not resolve a complete topology.
#pragma once

#include <stdint.h>

namespace x1e_cputopo {

static constexpr uint32_t kMaxCpus           = 12u;
static constexpr uint32_t kNumClusters       = 3u;
static constexpr uint32_t kMaxCoresPerCluster = 4u;

struct ClusterMap {
    uint32_t cpuCount;
    uint8_t  clusterOf[kMaxCpus];
};

// Default 12-core X1E80100 layout (Yoga Slim 7x 83ED, 32 GiB): clusters 0-3, 4-7, 8-11.
static constexpr ClusterMap kDefaultMap = {
    12u,
    { 0u, 0u, 0u, 0u, 1u, 1u, 1u, 1u, 2u, 2u, 2u, 2u }
};
static constexpr uint32_t kDefaultPhysMask = 0xfffu; // bits [4*cluster + core]

struct Topology {
    ClusterMap map;
    uint32_t   physMask; // 12-bit cluster/core mask matching CPUCP MEMLAT masks
};

typedef int (*PhysCpuNumberFn)(uint32_t physId);

static inline Topology defaultTopology()
{
    Topology t;
    t.map = kDefaultMap;
    t.physMask = kDefaultPhysMask;
    return t;
}

// Resolve a topology from an MPIDR -> logical CPU lookup (XNU's ml_get_cpu_number()).
// Candidate physical ids use the ADT layout: (cluster << 16) | (core << 8), clusters 0..2,
// core slots 0..3. Fused-off cores return < 0 and are skipped, so both 12-core 4+4+4 and
// 10-core X1P-64-100 4+3+3 (0x10300 and 0x20300 fused off) resolve without hardcoding.
// Returns false (callers keep defaultTopology()) when the lookup is missing, returns
// duplicate/out-of-range logical ids, or leaves holes in the logical CPU numbering.
static inline bool detect(PhysCpuNumberFn lookup, Topology &out)
{
    if (!lookup)
        return false;

    ClusterMap map = {};
    uint32_t seen = 0u;
    uint32_t physMask = 0u;
    uint32_t maxLogical = 0u;

    for (uint32_t cl = 0; cl < kNumClusters; ++cl) {
        for (uint32_t core = 0; core < kMaxCoresPerCluster; ++core) {
            const uint32_t phys = (cl << 16) | (core << 8);
            const int logical = lookup(phys);
            if (logical < 0)
                continue;
            if (logical >= static_cast<int>(kMaxCpus) || (seen & (1u << logical)) != 0u)
                return false;
            seen |= 1u << logical;
            map.clusterOf[logical] = static_cast<uint8_t>(cl);
            if (static_cast<uint32_t>(logical) + 1u > maxLogical)
                maxLogical = static_cast<uint32_t>(logical) + 1u;
            physMask |= 1u << (cl * 4u + core);
        }
    }

    if (maxLogical == 0u || seen != ((1u << maxLogical) - 1u))
        return false;

    map.cpuCount = maxLogical;
    out.map = map;
    out.physMask = physMask;
    return true;
}

struct SampleResult {
    bool     ok;
    uint32_t sampledCpus;
    uint32_t maxU[kNumClusters];
    uint32_t sumU[kNumClusters];
    uint32_t avgU[kNumClusters];
    uint32_t activeInCluster[kNumClusters];
};

typedef int (*ReadBusyIdleFn)(unsigned int cpuId, uint64_t *busyMach, uint64_t *idleMach);

static inline SampleResult sampleClusters(
    const ClusterMap &map,
    ReadBusyIdleFn readFn,
    uint64_t prevBusy[kMaxCpus],
    uint64_t prevIdle[kMaxCpus],
    bool hasPrev)
{
    SampleResult res = {};
    if (!readFn)
        return res;

    uint32_t limit = map.cpuCount;
    if (limit > kMaxCpus)
        limit = kMaxCpus;

    for (uint32_t c = 0; c < limit; ++c) {
        uint64_t b = 0, idl = 0;
        if (readFn(c, &b, &idl) != 0)
            continue; // offline or unpopulated CPU slot (e.g. cpu10..11 on 10-core X1P-64-100)

        res.sampledCpus++;
        uint32_t d = map.clusterOf[c];
        if (d >= kNumClusters)
            d = kNumClusters - 1u;

        if (hasPrev) {
            uint64_t db = (b >= prevBusy[c]) ? (b - prevBusy[c]) : 0ULL;
            uint64_t di = (idl >= prevIdle[c]) ? (idl - prevIdle[c]) : 0ULL;
            uint64_t tot = db + di;
            uint32_t u = (tot > 0ULL) ? static_cast<uint32_t>((db * 100ULL) / tot) : 0u;
            if (u > 100u)
                u = 100u;
            if (u > res.maxU[d])
                res.maxU[d] = u;
            res.sumU[d] += u;
            res.activeInCluster[d]++;
        }
        prevBusy[c] = b;
        prevIdle[c] = idl;
    }

    if (res.sampledCpus > 0u) {
        res.ok = true;
        if (hasPrev) {
            for (uint32_t d = 0; d < kNumClusters; ++d) {
                uint32_t n = res.activeInCluster[d];
                res.avgU[d] = (n > 0u) ? (res.sumU[d] / n) : 0u;
            }
        }
    }
    return res;
}

} // namespace x1e_cputopo
