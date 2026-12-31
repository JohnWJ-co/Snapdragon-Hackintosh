// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAdrenoCp.h: Stage 4.3b / 4.4A / 4.52 GPU SMMU CB0 (TTBR1 kernel + TTBR0 client),
// A740/X1-85 hw_init, SQE, dual-ring preemption, and SCM PAS 13 ZAP shader load.

#ifndef X1E_ADRENO_CP_H
#define X1E_ADRENO_CP_H

#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOReturn.h>
#include <stddef.h>
#include <stdint.h>

// Runs Stage 4.3b after Stage 4.3a has powered GX and verified RBBM_STATUS.
bool x1eAdrenoCpBringup(volatile uint32_t *smmuVa,
                        volatile uint32_t *gpuVa,
                        volatile uint32_t *gmuCoreVa);

// Client VM & Ring submission APIs used by X1EAdrenoService (Stage 4.4A / 4.52).
bool     x1eGpuIsReady();
IOReturn x1eGpuMapClientPages(uint64_t iova, IOMemoryDescriptor *md, uint64_t bytes,
                              bool writeback, uint32_t shareability, bool readOnly = false);
IOReturn x1eGpuRemapClientPagesNonCoherent(uint64_t iova, IOMemoryDescriptor *md, uint64_t bytes);
void     x1eGpuUnmapClientPages(uint64_t iova, uint64_t bytes);
void     x1eGpuUnmapClientPagesDeferred(uint64_t iova, uint64_t bytes,
                                        IOMemoryDescriptor *md, bool readOnly);
// now: return only when the memory is free (sleep, client teardown); otherwise a thread call may do that.
void     x1eGpuFlushPendingTlb(bool now = true);
namespace x1e_raw { struct Batch; }
bool x1eGpuTracksRingDeps();
void x1eGpuCountIncompleteManifest();
struct X1ER1Pace {
    uint32_t oldest, epoch, limit, ms;
};
struct X1ER1Stats {
    uint64_t depth, peak, samples, depthSum, waits, us, peakUs, pending, changed;
};
uint32_t x1eGpuGetR1PaceMs();
void x1eGpuSetR1PaceMs(uint32_t ms);
uint32_t x1eGpuGetR1DepthLimit();
void x1eGpuSetR1DepthLimit(uint32_t limit);
void x1eGpuGetR1Stats(X1ER1Stats *out);
void x1eGpuPaceR1(const X1ER1Pace &pace);

struct X1ERawDiag {
    uint64_t ledgerFull;
    uint64_t compareLimit;
    uint64_t compareFallback;
    uint64_t compareFallbackTimeout;
    uint64_t waitTimeout;
    uint64_t waitOther;
    uint64_t stateChanged;
    uint64_t chase;
    uint64_t chaseBudget;
    uint64_t spinLimit;
    uint64_t timeoutChased;
    uint64_t timeoutProgress;
    uint64_t timeoutLoaded;
    uint64_t timeoutArmed;
    uint64_t kicks;
    uint64_t slices;
    uint64_t extensions;
    uint64_t extendedSuccess;
    uint64_t waitPeakUs;
    uint64_t proceeded;
};
struct X1ERawStats {
    uint64_t batches, fromR0, fromR1, us, errors, incomplete;
    X1ERawDiag diag;
};
void x1eGpuGetRawStats(X1ERawStats *out);
IOReturn x1eGpuSubmitIbs(const uint64_t *iovas, const uint32_t *dwords,
                         uint32_t count, uint64_t *outFence,
                         uint64_t queueId = 0ULL, int32_t effPriority = -1,
                         uint32_t *outRing = nullptr, const uint64_t *writePages = nullptr,
                         uint32_t writeCount = 0, bool writesComplete = false,
                         const x1e_raw::Batch *batch = nullptr,
                         X1ER1Pace *pace = nullptr);
IOReturn x1eGpuWaitFence(uint64_t fence, uint64_t timeoutNs);
uint64_t x1eGpuLastSubmittedFence();
uint64_t x1eGpuReadTimestamp();
uint64_t x1eGpuFaultCount();
uint64_t x1eGpuSuspendCount();
bool     x1eGpuRingBusy();
IOMemoryDescriptor *x1eGpuGetStatusPageMd();

struct X1EGpuIrqStats {
    bool     enabled;
    bool     attached;
    bool     stormMasked;
    uint32_t seenMask;
    uint64_t irqTotal;
    uint64_t irqFence;
    uint64_t waitSleeps;
    uint64_t waitWakes;
    uint64_t waitTimeouts;
};
void     x1eGpuGetIrqStats(X1EGpuIrqStats *out);

struct X1EGpuRecoveryStats {
    bool     enabled;
    bool     statusPageReady;
    bool     poisoned;
    uint32_t recoveryEpoch;
    uint64_t resets;
    uint64_t failures;
};
void     x1eGpuGetRecoveryStats(X1EGpuRecoveryStats *out);

struct X1EGpuPreemptStats {
    uint32_t bootMode;
    uint32_t mode;
    bool     allocated;
    bool     active;
    bool     dead;
    uint32_t loadedRing;
    bool     armed;
    uint32_t agingUs;
    uint32_t lastSwitchUs;
    uint32_t apertureAvail;
    uint32_t apertureRet;
    uint64_t ringSubmits[2];
    uint64_t triggers;
    uint64_t completions;
    uint64_t nudges;
    uint64_t timeouts;
    uint64_t irqCpSw;
};
void     x1eGpuGetPreemptStats(X1EGpuPreemptStats *out);
void     x1eGpuSetPreemptMode(uint32_t mode);
uint32_t x1eGpuGetPreemptMode();
void     x1eGpuSetPreemptAgingUs(uint32_t us);
uint32_t x1eGpuGetPreemptAgingUs();
void     x1eGpuSetScanoutUbwcEnabled(bool enabled);
bool     x1eGpuGetScanoutUbwcEnabled();
void     x1eGpuGetPtStats(uint32_t *outUsed, uint32_t *outMax, uint64_t *outL2Blocks);
bool     x1eGpuGet2mPages();
void     x1eGpuSet2mPages(bool enable);
struct X1EGpuTlbStats {
    bool     tlbVaEnabled;
    bool     tlbBatchEnabled;
    uint64_t tlbAllCount;
    uint64_t tlbVaCalls;
    uint64_t tlbVaPages;
    uint64_t tlbSyncPolls;
    uint64_t tlbSyncMaxPolls;
    uint64_t batchFlushes;
    uint64_t batchDrained;
    uint64_t batchOverlapFlushes;
    uint32_t pendingCount;
    uint64_t pendingBytes;
};
void     x1eGpuGetTlbStats(X1EGpuTlbStats *out);
bool     x1eGpuGetTlbVa();
void     x1eGpuSetTlbVa(bool enable);
bool     x1eGpuGetTlbBatch();
void     x1eGpuSetTlbBatch(bool enable);
bool     x1eGpuGetLlcc();
void     x1eGpuSetLlcc(bool enable);
void     x1eGpuReadScacheRegs(uint32_t *outCntl0, uint32_t *outCntl1);
int      x1eGpuProbeLlcc(char *buf, size_t len);

// G-2a / G-2b: GMU Slumber runtime power collapse & system sleep hooks
struct X1EGpuSlumberStats {
    bool     enabled;
    bool     slumbering;
    bool     gxPowered;
    uint64_t entries;
    uint64_t wakes;
    uint64_t warmWakes;
    uint64_t coldFallbackWakes;
    uint64_t failures;
    uint64_t lastSleepMs;
    uint64_t totalSleepMs;
    uint64_t lastWakeUs;
    uint64_t maxWakeUs;
};
void     x1eGpuGetSlumberStats(X1EGpuSlumberStats *out);
bool     x1eGpuIsSlumbering();
bool     x1eGpuTryEnterSlumber(bool forceWaitIdle);
bool     x1eGpuWakeFromSlumber();
void     x1eGpuPrepareForSystemSleep();
void     x1eGpuResumeFromSystemSleep();

#endif // X1E_ADRENO_CP_H
