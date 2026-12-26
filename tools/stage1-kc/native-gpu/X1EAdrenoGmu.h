// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EAdrenoGmu: Stage 4.3a GMU SMMU bring-up, gen70500 GMU cold start,
// HFI startup tables (from aop-cmd-db), and OOB GPU_SET -> GX power-on.

#ifndef X1E_ADRENO_GMU_H
#define X1E_ADRENO_GMU_H

#include <stddef.h>
#include <stdint.h>

// Runs Stage 4.3a after Stage 4.2 has powered GPU_CX_GDSC and started
// GPU SMMU + GMU clocks (PLL1=440MHz, HUB=200MHz, GMU=220MHz).
// Returns true if GMU HFI started and GX powered on cleanly.
bool x1eAdrenoGmuBringup(volatile uint32_t *gpuccVa);

// G2: Start DCVS governor thread (controlled by boot-arg x1e-gpu-dcvs=1, default 0).
void x1eGmuStartDcvs();

// G2: Lock-free activity hints from CP submit / display swap.
void x1eGmuNotifyActivity();
void x1eGmuNotifySwap();
void x1eGmuNotifyCompute();

struct X1EGpuDcvsStats {
    bool     enabled;
    uint32_t curOpp;
    uint32_t curMHz;
    uint32_t curBwIdx;
    uint32_t minOpp;
    uint32_t maxOpp;
    uint32_t busyPct;
    uint64_t changes;
    uint64_t failedVotes;
    uint64_t wakeBoosts;
};
void x1eGmuGetDcvsStats(X1EGpuDcvsStats *out);
bool x1eGmuReadBusyNs(uint64_t *total);
uint32_t x1eGmuGetCurMHz();

// G2-a: GMU Slumber power collapse / fast resume primitives (caller holds gCp.lock)
bool     x1eGmuPowerDownToSlumber();
bool     x1eGmuPowerUpFromSlumber(uint32_t wakeOpp, bool *outColdFallback = nullptr);
bool     x1eGmuIsGxPowered();
void     x1eGmuPreSystemSleep();
void     x1eGmuPostSystemWake();
bool     x1eGmuSystemSleepGateClocks(bool sleep);
void     x1eGmuFormatRsccStats(char *buf, size_t len);

struct X1EGpuFuseInfo {
    bool     fuseReadOk;
    uint32_t rawWord;
    uint32_t speedBin;
    uint32_t fuseMaxOpp;
    uint32_t cmdDbMaxOpp;
    uint32_t ocMaxOpp;
    uint32_t effMaxOpp;
    uint32_t maxGfxLevel;
    uint32_t oppVotes[3]; // OPP 11 (1250), 12 (1375), 13 (1500)
};

uint32_t x1eGmuGetMaxAllowedOpp();
uint32_t x1eGmuGetCmdDbMaxOpp();
void     x1eGmuGetFuseInfo(X1EGpuFuseInfo *out);

// P-2 & G-2: Runtime DCVS & Slumber tuning knobs (bound to debug.x1e_gpu_* sysctls)
extern volatile int32_t gX1EGpuOppLock;
extern volatile int32_t gX1EGpuDcvsTarget;
extern volatile int32_t gX1EGpuDcvsSwapOpp;
extern volatile int32_t gX1EGpuAnimOpp;
extern volatile int32_t gX1EGpuComputeBoost;
extern volatile int32_t gX1EDdrBwFloor;
extern volatile int32_t gX1EGpuSlumberMode;
extern volatile int32_t gX1EGpuSlumberMs;
extern volatile int32_t gX1EGpuSleepClkGate;
extern volatile int32_t gX1EGpuRsccSleep;
extern volatile int32_t gX1EGpuOcMaxOpp;
extern "C" volatile int32_t x1e_gpu_thermal_max_opp;

#endif // X1E_ADRENO_GMU_H
