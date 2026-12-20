// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAdrenoPreempt.h: Clean-room dual-ring GPU preemption state machine,
// priority/queue routing, and A7xx Level-1 record/SMMU-info encoding.
// Hardware register offsets, record layout, and preemption protocol derived from
// MIT-licensed UniXNU/Adreno740 (NativeAdrenoPreempt.cpp / NativeAdrenoSubmit.cpp).

#ifndef X1E_ADRENO_PREEMPT_H
#define X1E_ADRENO_PREEMPT_H

#include <stdint.h>

namespace x1e_gpu {

static constexpr uint32_t kNumRings               = 2u;
static constexpr uint32_t kPreemptRecordBytes     = 0x418000u; // 4192 KiB
static constexpr uint32_t kPreemptRecordMagic     = 0xAE399D6Eu;
static constexpr uint32_t kSmmuInfoMagic          = 0x241350D5u;

static constexpr uint32_t kPreemptAgingDefaultUs  = 20000u;    // 20 ms (avoid excessive Ring 0/1 thrashing)
static constexpr uint32_t kPreemptAgingSliceUs    = 600u;      // 0.6 ms (5.26: cap Ring 1 hold-off against WindowServer)
static constexpr uint32_t kPreemptNudge1Us        = 10000u;    // 10 ms
static constexpr uint32_t kPreemptNudge2Us        = 50000u;    // 50 ms
static constexpr uint32_t kPreemptSwitchTimeoutUs = 1000000u;  // 1 s

// XNU bsd/sys/resource_private.h PRIO_DARWIN_GPU_* values
static constexpr int32_t kGpuRoleDeny       = 2;
static constexpr int32_t kGpuRoleBackground = 3;
static constexpr int32_t kGpuRoleUtility    = 4;

static inline void putLe32(uint8_t *at, uint32_t v)
{
    at[0] = static_cast<uint8_t>(v);
    at[1] = static_cast<uint8_t>(v >> 8);
    at[2] = static_cast<uint8_t>(v >> 16);
    at[3] = static_cast<uint8_t>(v >> 24);
}

static inline void putLe64(uint8_t *at, uint64_t v)
{
    putLe32(at, static_cast<uint32_t>(v));
    putLe32(at + 4, static_cast<uint32_t>(v >> 32));
}

static inline uint32_t getLe32(const uint8_t *at)
{
    return static_cast<uint32_t>(at[0]) |
           (static_cast<uint32_t>(at[1]) << 8) |
           (static_cast<uint32_t>(at[2]) << 16) |
           (static_cast<uint32_t>(at[3]) << 24);
}

inline bool writePreemptRecord(uint8_t *record, uint64_t rbase, uint64_t rptrAddr,
                               uint64_t bvRptrAddr, uint32_t cntl, uint32_t wptr)
{
    if (!record || !rbase || !rptrAddr)
        return false;
    putLe32(record + 0, kPreemptRecordMagic);
    putLe32(record + 4, 0u);          // info (written by CP)
    putLe32(record + 8, 0u);          // errno (written by CP)
    putLe32(record + 12, 0u);         // data (written by CP)
    putLe32(record + 16, cntl);       // CP_RB_CNTL
    putLe32(record + 20, 0u);         // rptr (written by CP)
    putLe32(record + 24, wptr);       // wptr
    putLe32(record + 28, 0u);         // pad
    putLe64(record + 32, rptrAddr);   // rptr_addr
    putLe64(record + 40, rbase);      // rbase
    putLe64(record + 48, 0ULL);       // counter (disabled on A7xx)
    putLe64(record + 56, bvRptrAddr); // bv_rptr_addr
    return true;
}

inline bool setRecordWptr(uint8_t *record, uint32_t wptr)
{
    if (!record)
        return false;
    putLe32(record + 24, wptr);
    return true;
}

inline bool writeSmmuInfo(uint8_t *page, uint64_t ttbr0, uint32_t asid,
                          uint32_t contextIdr = 0u, uint32_t contextBank = 0u)
{
    if (!page || !ttbr0)
        return false;
    putLe32(page + 0, kSmmuInfoMagic);
    putLe32(page + 4, 0u);
    putLe64(page + 8, ttbr0);
    putLe32(page + 16, asid);
    putLe32(page + 20, contextIdr);
    putLe32(page + 24, contextBank);
    return true;
}

inline int32_t resolveEffectivePriority(int32_t fg, int32_t bg, int32_t gpuRole)
{
    const bool isBg = (gpuRole == kGpuRoleDeny ||
                       gpuRole == kGpuRoleBackground ||
                       gpuRole == kGpuRoleUtility);
    if (isBg)
        return (bg >= 0) ? bg : fg;
    return (fg >= 0) ? fg : bg;
}

inline uint32_t priorityToRing(uint32_t mode, int32_t effPriority)
{
    if (mode == 0u)
        return 0u;
    if (mode == 1u)
        return (effPriority == 2 || effPriority == 3) ? 1u : 0u;
    if (mode >= 3u) {
        // 5.26: strict kernel-enforced WindowServer-only Ring 0 (effPriority == 5); all other apps -> Ring 1.
        return (effPriority == 5) ? 0u : 1u;
    }
    // mode == 2: high(0), normal-high(4), real-time(5) -> Ring 0; normal(1), low(2), disabled(3), unset(-1) -> Ring 1
    if (effPriority == 0 || effPriority == 4 || effPriority == 5)
        return 0u;
    return 1u;
}

class QueueRingTracker {
public:
    static constexpr uint32_t kSlots = 64u;

    struct Slot {
        uint64_t queueId;
        uint32_t lastRing;
        uint32_t lastFence;
        uint64_t seq;
        bool     valid;
    };

    void reset()
    {
        for (uint32_t i = 0; i < kSlots; i++)
            fSlots[i] = Slot{};
        fSeq = 0ULL;
    }

    // If queueId still has an unretired job on lastRing, keep it on lastRing to preserve queue FIFO.
    uint32_t resolveRing(uint64_t queueId, uint32_t desiredRing, const uint32_t hwDone[kNumRings]) const
    {
        if (!queueId)
            return desiredRing;
        for (uint32_t i = 0; i < kSlots; i++) {
            if (fSlots[i].valid && fSlots[i].queueId == queueId) {
                const uint32_t lr = fSlots[i].lastRing & 1u;
                if (lr != (desiredRing & 1u)) {
                    if (static_cast<int32_t>(hwDone[lr] - fSlots[i].lastFence) < 0)
                        return lr;
                }
                return desiredRing & 1u;
            }
        }
        return desiredRing & 1u;
    }

    void record(uint64_t queueId, uint32_t ring, uint32_t fence)
    {
        if (!queueId)
            return;
        int32_t match = -1;
        int32_t empty = -1;
        uint32_t oldest = 0u;
        uint64_t oldestSeq = ~0ULL;
        for (uint32_t i = 0; i < kSlots; i++) {
            if (fSlots[i].valid && fSlots[i].queueId == queueId) {
                match = static_cast<int32_t>(i);
                break;
            }
            if (!fSlots[i].valid) {
                if (empty < 0)
                    empty = static_cast<int32_t>(i);
            } else if (fSlots[i].seq < oldestSeq) {
                oldestSeq = fSlots[i].seq;
                oldest = i;
            }
        }
        const uint32_t idx = (match >= 0) ? static_cast<uint32_t>(match)
                           : (empty >= 0) ? static_cast<uint32_t>(empty) : oldest;
        fSlots[idx].queueId = queueId;
        fSlots[idx].lastRing = ring & 1u;
        fSlots[idx].lastFence = fence;
        fSlots[idx].seq = ++fSeq;
        fSlots[idx].valid = true;
    }

private:
    Slot     fSlots[kSlots]{};
    uint64_t fSeq = 0ULL;
};

class FenceRingMap {
public:
    static constexpr uint32_t kSize = 8192u;
    static constexpr uint32_t kMask = kSize - 1u;

    void reset()
    {
        for (uint32_t i = 0; i < kSize; i++)
            __atomic_store_n(&fEntries[i], 0ULL, __ATOMIC_RELAXED);
    }

    void record(uint32_t fence, uint32_t ring)
    {
        const uint64_t entry = (static_cast<uint64_t>(fence) << 2) | 2u | (ring & 1u);
        __atomic_store_n(&fEntries[fence & kMask], entry, __ATOMIC_RELEASE);
    }

    bool ringOf(uint32_t fence, uint32_t *outRing) const
    {
        const uint64_t entry = __atomic_load_n(&fEntries[fence & kMask], __ATOMIC_ACQUIRE);
        if (!(entry & 2u) || (entry >> 2) != fence)
            return false;
        if (outRing)
            *outRing = static_cast<uint32_t>(entry & 1u);
        return true;
    }

private:
    uint64_t fEntries[kSize]{};
};

class DualRingFenceState {
public:
    static constexpr uint32_t kCap = 256u;
    static constexpr uint32_t kMask = kCap - 1u;

    void reset(uint32_t baseSeq = 0u)
    {
        for (uint32_t r = 0; r < kNumRings; r++) {
            fHead[r] = 0u;
            fTail[r] = 0u;
            fRingRetired[r] = baseSeq;
        }
        fLastIssued = baseSeq;
    }

    void onSubmit(uint32_t ring, uint32_t fence)
    {
        ring &= 1u;
        fLastIssued = fence;
        if (fTail[ring] - fHead[ring] >= kCap) {
            // Drop oldest tracked entry if queue overflows (should not happen for 32 KiB ring)
            fHead[ring]++;
        }
        fJobs[ring][fTail[ring] & kMask] = fence;
        fTail[ring]++;
    }

    void retireUpTo(uint32_t ring, uint32_t hwDone)
    {
        ring &= 1u;
        while (fHead[ring] != fTail[ring]) {
            const uint32_t f = fJobs[ring][fHead[ring] & kMask];
            if (static_cast<int32_t>(hwDone - f) < 0)
                break;
            if (static_cast<int32_t>(f - fRingRetired[ring]) > 0)
                fRingRetired[ring] = f;
            fHead[ring]++;
        }
    }

    // Caller holds statusLock. Fence zero is valid after wrap.
    uint32_t pendingDepth(uint32_t ring, uint32_t *oldest = nullptr) const
    {
        ring &= 1u;
        const uint32_t n = fTail[ring] - fHead[ring];
        if (n && oldest) *oldest = fJobs[ring][fHead[ring] & kMask];
        return n;
    }

    bool hasPending(uint32_t ring) const
    {
        ring &= 1u;
        return fHead[ring] != fTail[ring];
    }

    uint32_t ringRetired(uint32_t ring) const
    {
        return fRingRetired[ring & 1u];
    }

    uint32_t globalRetired() const
    {
        bool any = false;
        uint32_t minPending = 0u;
        for (uint32_t r = 0; r < kNumRings; r++) {
            if (fHead[r] != fTail[r]) {
                const uint32_t f = fJobs[r][fHead[r] & kMask];
                if (!any || static_cast<int32_t>(f - minPending) < 0) {
                    minPending = f;
                    any = true;
                }
            }
        }
        return any ? (minPending - 1u) : fLastIssued;
    }

    uint32_t lastIssued() const { return fLastIssued; }

private:
    uint32_t fJobs[kNumRings][kCap]{};
    uint32_t fHead[kNumRings]{};
    uint32_t fTail[kNumRings]{};
    uint32_t fRingRetired[kNumRings]{};
    uint32_t fLastIssued = 0u;
};

enum class PreemptAction : uint32_t {
    None = 0u,
    Completed = 1u,
    Nudge = 2u,
    TimeoutDead = 3u,
};

class PreemptScheduler {
public:
    uint32_t loadedRing = 0u;
    uint32_t nextRing = 0u;
    bool     armed = false;
    bool     dead = false;
    uint64_t triggerUs = 0ULL;
    uint32_t nudgeCount = 0u;
    uint64_t ring1WaitSinceUs = 0ULL;
    uint64_t lowSliceUntilUs = 0ULL;
    uint32_t agingUs = kPreemptAgingDefaultUs;

    uint64_t triggers = 0ULL;
    uint64_t completions = 0ULL;
    uint64_t nudges = 0ULL;
    uint64_t timeouts = 0ULL;
    uint32_t lastSwitchUs = 0u;

    void reset(uint32_t loaded = 0u, bool keepDead = false)
    {
        loadedRing = loaded & 1u;
        nextRing = loadedRing;
        armed = false;
        if (!keepDead)
            dead = false;
        triggerUs = 0ULL;
        nudgeCount = 0u;
        ring1WaitSinceUs = 0ULL;
        lowSliceUntilUs = 0ULL;
    }

    bool chooseTargetRing(bool r0Pending, bool r1Pending, uint64_t nowUs, uint32_t *outTarget)
    {
        if (armed || dead)
            return false;

        if (!r1Pending) {
            ring1WaitSinceUs = 0ULL;
        } else if (loadedRing == 0u && ring1WaitSinceUs == 0ULL) {
            ring1WaitSinceUs = nowUs ? nowUs : 1ULL;
        }

        if (loadedRing == 1u) {
            if (!r0Pending)
                return false;
            if (lowSliceUntilUs && nowUs < lowSliceUntilUs)
                return false;
            if (outTarget)
                *outTarget = 0u;
            return true;
        }

        // loadedRing == 0
        if (!r1Pending)
            return false;
        if (!r0Pending) {
            // Give Ring 1 a short bounded slice (600 us) so back-to-back micro-submits don't ping-pong 100+/s,
            // while still guaranteeing WindowServer Ring 0 reclaims the GPU within <=0.6 ms.
            lowSliceUntilUs = nowUs + kPreemptAgingSliceUs;
            if (outTarget)
                *outTarget = 1u;
            return true;
        }
        const uint64_t waited = (nowUs > ring1WaitSinceUs) ? (nowUs - ring1WaitSinceUs) : 0ULL;
        if (waited >= agingUs) {
            lowSliceUntilUs = nowUs + kPreemptAgingSliceUs;
            if (outTarget)
                *outTarget = 1u;
            return true;
        }
        return false;
    }

    uint64_t nextSwitchDelayUs(bool r0Pending, bool r1Pending, uint64_t nowUs) const
    {
        if (armed || dead)
            return 0ULL;
        if (loadedRing == 1u) {
            if (r0Pending && lowSliceUntilUs > nowUs)
                return lowSliceUntilUs - nowUs;
            return 0ULL;
        }
        if (r0Pending && r1Pending && ring1WaitSinceUs != 0ULL) {
            const uint64_t waited = (nowUs > ring1WaitSinceUs) ? (nowUs - ring1WaitSinceUs) : 0ULL;
            if (waited < agingUs)
                return agingUs - waited;
        }
        return 0ULL;
    }

    void beginSwitch(uint32_t targetRing, uint64_t nowUs)
    {
        nextRing = targetRing & 1u;
        armed = true;
        triggerUs = nowUs;
        nudgeCount = 0u;
        triggers++;
        if (nextRing == 1u)
            ring1WaitSinceUs = 0ULL;
    }

    PreemptAction checkInFlight(uint64_t nowUs, bool stopCleared, bool hwIdleAtWptr)
    {
        if (!armed)
            return PreemptAction::None;
        if (stopCleared) {
            loadedRing = nextRing;
            armed = false;
            nudgeCount = 0u;
            const uint64_t dt = (nowUs > triggerUs) ? (nowUs - triggerUs) : 0ULL;
            lastSwitchUs = static_cast<uint32_t>(dt > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : dt);
            completions++;
            return PreemptAction::Completed;
        }
        const uint64_t elapsed = (nowUs > triggerUs) ? (nowUs - triggerUs) : 0ULL;
        if (elapsed >= kPreemptSwitchTimeoutUs) {
            armed = false;
            dead = true;
            timeouts++;
            return PreemptAction::TimeoutDead;
        }
        if (hwIdleAtWptr) {
            if ((nudgeCount == 0u && elapsed >= kPreemptNudge1Us) ||
                (nudgeCount == 1u && elapsed >= kPreemptNudge2Us)) {
                nudgeCount++;
                nudges++;
                return PreemptAction::Nudge;
            }
        }
        return PreemptAction::None;
    }
};

} // namespace x1e_gpu

#endif // X1E_ADRENO_PREEMPT_H
