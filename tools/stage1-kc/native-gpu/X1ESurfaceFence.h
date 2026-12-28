// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1ESurfaceFence.h: Clean-room per-surface, per-ring GPU write fence tracker.
// Design inspired by UniXNU/Adreno740 surfaceFenceProgress (MIT) to prevent
// unrelated background GPU submissions from stalling display flip readiness
// across dual preemption rings.

#ifndef X1E_SURFACE_FENCE_H
#define X1E_SURFACE_FENCE_H

#include <stdint.h>

namespace x1e_gpu {

struct X1ESurfaceFenceReply {
    uint64_t targetFence;      // max(ringFence[0], ringFence[1])
    uint64_t ringFence[2];     // 4.52: per-ring target fence (0 = ring has no write to wait on)
    uint64_t globalFence;
    uint32_t recoveryEpoch;
    uint8_t  matched;
    uint8_t  unmanifestedFallback;
    uint8_t  pad[2];
};

// Whether a submission's access list names every surface it writes. The plugin says so with HAS_MANIFEST and COMPLETE; when an
// import could not be resolved or did not fit it clears COMPLETE and gives a reason. The surface left out can be the one about to
// be shown, so such a submission has to count as a possible write to any surface.
static constexpr uint32_t kManifestWhole = 3u;               // HAS_MANIFEST | COMPLETE
static constexpr uint32_t kManifestUnresolved = 1u << 8;     // reason: an import the plugin could not resolve
static constexpr uint32_t kManifestTooMany = 1u << 12;       // reason: more imports than the list holds
static constexpr uint32_t kManifestReasons = 0xff00u;

inline bool manifestListsAllWrites(uint32_t flags)
{
    return (flags & kManifestWhole) == kManifestWhole && !(flags & kManifestReasons);
}

template <typename Elapsed, typename Wait>
bool waitForScanout(const X1ESurfaceFenceReply &reply, uint64_t submitted, uint64_t budgetNs,
                    Elapsed elapsed, Wait wait)
{
    const uint64_t extra = submitted > reply.globalFence ? submitted : 0;
    const uint64_t targets[] = { reply.ringFence[0], reply.ringFence[1], extra };
    for (const uint64_t target : targets) {
        if (!target)
            continue;
        const uint64_t used = elapsed();
        if (used >= budgetNs || !wait(target, budgetNs - used))
            return false;
    }
    return elapsed() < budgetNs;
}

// A swap whose frame the GPU is still drawing. Completing it without a flip tells WindowServer that the previous buffer
// left the screen; it then draws the next frame into the buffer being scanned out and the half-drawn tiles are visible.
// So the previous frame stays up for as long as the GPU takes. Each slice re-checks `current` (display off, copy thread
// stopping), and limitNs only bounds a hung GPU.
static constexpr uint64_t kSwapWaitSliceNs = 60000000ULL;    // longer than the fence wait's 50 ms missed-IRQ check
static constexpr uint64_t kSwapWaitLimitNs = 1000000000ULL;

enum class SwapWait : uint8_t { Ready, Cancelled, GaveUp };

template <typename Elapsed, typename Wait, typename Current>
SwapWait waitForSwap(const X1ESurfaceFenceReply &reply, uint64_t submitted, Elapsed elapsed, Wait wait, Current current)
{
    for (;;) {
        if (!current())
            return SwapWait::Cancelled;
        const uint64_t used = elapsed();
        if (used >= kSwapWaitLimitNs)
            return SwapWait::GaveUp;
        const uint64_t left = kSwapWaitLimitNs - used;
        const uint64_t slice = left < kSwapWaitSliceNs ? left : kSwapWaitSliceNs;
        if (waitForScanout(reply, submitted, used + slice, elapsed, wait))
            return current() ? SwapWait::Ready : SwapWait::Cancelled;
        if (elapsed() - used < slice / 2u)   // refused rather than timed out (GPU not ready): do not spin
            return SwapWait::GaveUp;
    }
}

// Whether to complete a held swap although its flip was not seen to latch. `handledTicks` counts VBLs since the copy
// thread staged the flip, 0 while it is still waiting for the GPU.
static constexpr uint32_t kLatchFlushTicks = 8u;
static constexpr uint64_t kLatchLimitNs = kSwapWaitLimitNs + 200000000ULL;

inline bool presentLatchExpired(uint32_t handledTicks, uint64_t heldNs)
{
    return handledTicks ? handledTicks >= kLatchFlushTicks : heldNs >= kLatchLimitNs;
}

class SurfaceFenceTable {
public:
    static constexpr uint32_t kWays = 4u;
    static constexpr uint32_t kSets = 64u;
    static constexpr uint32_t kSlots = kSets * kWays;
    static constexpr uint32_t kRings = 2u;

    struct Slot {
        uint64_t pa;
        uint64_t fence[kRings];
        uint64_t lastSeq;
    };

    void recordSubmit(const uint64_t *writePas, uint32_t writeCount, bool complete,
                      uint64_t fence, uint32_t ringIdx = 0u)
    {
        const uint32_t r = ringIdx & 1u;
        if (fence > fLastSubmittedFence[r])
            fLastSubmittedFence[r] = fence;
        if ((!complete || (!writePas && writeCount)) && fence > fLastUnmanifestedFence[r])
            fLastUnmanifestedFence[r] = fence;
        if (!writePas || !writeCount)
            return;
        for (uint32_t k = 0; k < writeCount; k++) {
            const uint64_t pa = writePas[k];
            if (!pa) {
                if (fence > fLastUnmanifestedFence[r])
                    fLastUnmanifestedFence[r] = fence;
                continue;
            }
            const uint32_t set = setFor(pa);
            Slot *ways = &fSlots[set * kWays];
            Slot *slot = ways;
            for (uint32_t way = 0; way < kWays; ++way) {
                if (ways[way].pa == pa || !ways[way].pa) {
                    slot = &ways[way];
                    break;
                }
                if (ways[way].lastSeq < slot->lastSeq)
                    slot = &ways[way];
            }
            if (slot->pa != pa) {
                for (uint32_t rr = 0; rr < kRings; rr++) {
                    uint64_t &evicted = fEvicted[set][rr];
                    if (slot->fence[rr] > evicted)
                        evicted = slot->fence[rr];
                    slot->fence[rr] = evicted;
                }
                slot->pa = pa;
            }
            if (fence > slot->fence[r])
                slot->fence[r] = fence;
            slot->lastSeq = ++fSeq;
        }
    }

    void recordRecovery(uint32_t epoch)
    {
        if (epoch == fRecoveryEpoch)
            return;
        fRecoveryEpoch = epoch;
        for (uint32_t r = 0; r < kRings; r++) {
            if (fLastSubmittedFence[r] > fLastUnmanifestedFence[r])
                fLastUnmanifestedFence[r] = fLastSubmittedFence[r];
        }
    }

    void query(uint64_t firstPa, X1ESurfaceFenceReply *out) const
    {
        if (!out)
            return;
        const uint64_t gmax = (fLastSubmittedFence[0] > fLastSubmittedFence[1])
                                  ? fLastSubmittedFence[0]
                                  : fLastSubmittedFence[1];
        out->ringFence[0] = fLastSubmittedFence[0];
        out->ringFence[1] = fLastSubmittedFence[1];
        out->targetFence = gmax;
        out->globalFence = gmax;
        out->recoveryEpoch = fRecoveryEpoch;
        out->matched = 0u;
        out->unmanifestedFallback = 0u;
        out->pad[0] = 0u;
        out->pad[1] = 0u;

        if (!firstPa)
            return;

        const uint32_t start = setFor(firstPa) * kWays;
        for (uint32_t i = start; i < start + kWays; i++) {
            if (fSlots[i].pa == firstPa) {
                out->matched = 1u;
                uint64_t tmax = 0ULL;
                for (uint32_t r = 0; r < kRings; r++) {
                    uint64_t target = fSlots[i].fence[r];
                    if (fLastUnmanifestedFence[r] > target) {
                        target = fLastUnmanifestedFence[r];
                        out->unmanifestedFallback = 1u;
                    }
                    out->ringFence[r] = target;
                    if (target > tmax)
                        tmax = target;
                }
                out->targetFence = tmax;
                return;
            }
        }
    }

    // Raise `fence` to the newest write each ring may still owe to this page. Unlike query(), which has to be right for a page
    // the table forgot and so waits for everything, a page no submission named costs nothing: writes that were forgotten are
    // bounded by the evicted fence of their set, and lists that were cut short by the unmanifested one.
    void raiseToPendingWrite(uint64_t page, uint64_t (&fence)[kRings]) const
    {
        const uint32_t set = setFor(page);
        const Slot *slot = nullptr;
        for (uint32_t way = 0; way < kWays; ++way)
            if (page && fSlots[set * kWays + way].pa == page)
                slot = &fSlots[set * kWays + way];
        for (uint32_t r = 0; r < kRings; ++r) {
            const uint64_t named = slot ? slot->fence[r] : fEvicted[set][r];
            const uint64_t target = named > fLastUnmanifestedFence[r] ? named : fLastUnmanifestedFence[r];
            if (target > fence[r])
                fence[r] = target;
        }
    }

    uint64_t overflowFence(uint32_t ringIdx = 0u) const
    {
        uint64_t latest = 0;
        for (const auto &entry : fEvicted)
            if (entry[ringIdx & 1u] > latest)
                latest = entry[ringIdx & 1u];
        return latest;
    }

private:
    static uint32_t setFor(uint64_t physical)
    {
        return static_cast<uint32_t>(((physical >> 12) * 0x9e3779b97f4a7c15ULL) >> 58);
    }

    Slot     fSlots[kSlots]{};
    uint64_t fLastSubmittedFence[kRings]{};
    uint64_t fLastUnmanifestedFence[kRings]{};
    uint64_t fEvicted[kSets][kRings]{};
    uint64_t fSeq = 0ULL;
    uint32_t fRecoveryEpoch = 0u;
};

} // namespace x1e_gpu

#endif // X1E_SURFACE_FENCE_H
