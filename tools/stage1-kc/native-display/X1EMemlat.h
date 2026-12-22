// SPDX-License-Identifier: MIT
// Clean-room Qualcomm X1E80100 (Hamoa) CPUCP SCMI Vendor Protocol (0x80) MEMLAT driver.
//
// Communicates with the CPUCP firmware over the existing SCMI mailbox/shmem channel
// (shared with X1ECpuFreq.h under gX1ECpuFreqLock) to configure and start the remote
// memory-latency governor for DDR, LLCC, and DDR_QOS domains.
//
// Protocol specification (verified against X1E80100 hardware & upstream Linux DT/ABI specs):
//   - SCMI Protocol ID: 0x80 (Qualcomm Generic Vendor Extension)
//   - Message IDs: 0x00=VERSION, 0x10=SET_PARAM, 0x11=GET_PARAM,
//                  0x12=START_ACTIVITY, 0x13=STOP_ACTIVITY
//   - Vendor header (16 B): { ext_id=0, algo_lo=0x4d4c4154, algo_hi=0x00004d45 ("MEMLAT"), param_id }
//   - Parameter IDs:
//       16=SET_MEM_GROUP, 17=SET_MONITOR, 18=SET_COMMON_EV_MAP, 19=SET_GRP_EV_MAP,
//       23=SET_IPM_CEIL, 25=SET_BE_STALL_FLOOR, 31=SET_SAMPLE_MS, 32=SET_FREQ_MAP,
//       33=SET_MIN_FREQ, 34=SET_MAX_FREQ, 35=GET_CUR_FREQ, 36=START_TIMER,
//       37=STOP_TIMER, 39=SET_LEGACY_FREQ_METHOD
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "X1ECpuFreq.h"

namespace x1e_memlat {

static constexpr uint8_t  kProtoQcomGeneric         = 0x80u;
static constexpr uint8_t  kMsgVersion               = 0x00u;
static constexpr uint8_t  kMsgSetParam              = 0x10u;
static constexpr uint8_t  kMsgGetParam              = 0x11u;
static constexpr uint8_t  kMsgStartActivity         = 0x12u;
static constexpr uint8_t  kMsgStopActivity          = 0x13u;

// "MEMLAT" encoded as 64-bit ASCII value 0x00004d454d4c4154ULL
static constexpr uint32_t kAlgoMemlatLow            = 0x4d4c4154u;
static constexpr uint32_t kAlgoMemlatHigh           = 0x00004d45u;

static constexpr uint32_t kParamSetMemGroup         = 16u;
static constexpr uint32_t kParamSetMonitor          = 17u;
static constexpr uint32_t kParamSetCommonEvMap      = 18u;
static constexpr uint32_t kParamSetGrpEvMap         = 19u;
static constexpr uint32_t kParamSetIpmCeil          = 23u;
static constexpr uint32_t kParamSetBeStallFloor     = 25u;
static constexpr uint32_t kParamSetSampleMs         = 31u;
static constexpr uint32_t kParamSetFreqMap          = 32u;
static constexpr uint32_t kParamSetMinFreq          = 33u;
static constexpr uint32_t kParamSetMaxFreq          = 34u;
static constexpr uint32_t kParamGetCurFreq          = 35u;
static constexpr uint32_t kParamStartTimer          = 36u;
static constexpr uint32_t kParamStopTimer           = 37u;
static constexpr uint32_t kParamSetLegacyFreqMethod = 39u;

static constexpr uint32_t kHwDdr                    = 0u;
static constexpr uint32_t kHwLlcc                   = 1u;
static constexpr uint32_t kHwDdrQosCompute          = 2u;
static constexpr uint32_t kHwInvalid                = 0xffu;

static constexpr uint32_t kAllCpuMask               = 0xfffu; // 12-core default (3 clusters x 4); X1P-64-100 passes 0x77fu
static constexpr uint32_t kMaxMapRows               = 10u;
static constexpr uint32_t kSampleMsDefault          = 4u;
static constexpr uint32_t kLegacyFreqMethodHamoa    = 1u;

struct FreqMapRow {
    uint16_t cpuMhz;
    uint16_t memMhz;
};

struct MonitorSpec {
    const char *name;
    uint32_t ipmCeil;
    uint32_t beStallFloor;
    uint32_t mapLen;
    FreqMapRow map[kMaxMapRows];
};

struct GroupSpec {
    const char *name;
    uint32_t hwType;
    uint32_t minKhz;
    uint32_t maxKhz;
    uint32_t grpEv[3];
    uint32_t monCount;
    const MonitorSpec *monitors;
};

static constexpr uint32_t kHamoaCommonEv[5] = { 0x2u, 0x0u, 0x1u, 0xffu, 0x3u };

static constexpr MonitorSpec kHamoaDdrMonitors[4] = {
    { "mon_0", 20000000u, 1u, 6u, { {999, 547}, {1440, 768}, {1671, 1555}, {2189, 2092}, {2516, 3187}, {3860, 4224} } },
    { "mon_1", 20000000u, 1u, 6u, { {999, 547}, {1440, 768}, {1671, 1555}, {2189, 2092}, {2516, 3187}, {3860, 4224} } },
    { "mon_2", 20000000u, 1u, 6u, { {999, 547}, {1440, 768}, {1671, 1555}, {2189, 2092}, {2516, 3187}, {3860, 4224} } },
    { "mon_3", 0u,        0u, 4u, { {1440, 547}, {2189, 768}, {2516, 1555}, {3860, 2092} } },
};

static constexpr MonitorSpec kHamoaLlccMonitors[3] = {
    { "mon_0", 20000000u, 1u, 6u, { {999, 300}, {1440, 466}, {1671, 600}, {2189, 806}, {2516, 933}, {3860, 1066} } },
    { "mon_1", 20000000u, 1u, 6u, { {999, 300}, {1440, 466}, {1671, 600}, {2189, 806}, {2516, 933}, {3860, 1066} } },
    { "mon_2", 20000000u, 1u, 6u, { {999, 300}, {1440, 466}, {1671, 600}, {2189, 806}, {2516, 933}, {3860, 1066} } },
};

static constexpr MonitorSpec kHamoaDdrQosMonitors[3] = {
    { "mon_0", 20000000u, 1u, 2u, { {2189, 0}, {3860, 1} } },
    { "mon_1", 20000000u, 1u, 2u, { {2189, 0}, {3860, 1} } },
    { "mon_2", 20000000u, 1u, 2u, { {2189, 0}, {3860, 1} } },
};

static constexpr GroupSpec kHamoaGroups[3] = {
    { "ddr",     kHwDdr,           200000u, 4224000u, { 0x5u, 0xffu, 0xffu }, 4u, kHamoaDdrMonitors    },
    { "llcc",    kHwLlcc,          300000u, 1066000u, { 0x5u, 0xffu, 0xffu }, 3u, kHamoaLlccMonitors   },
    { "ddr-qos", kHwDdrQosCompute, 0u,      1u,       { 0x5u, 0xffu, 0xffu }, 3u, kHamoaDdrQosMonitors },
};

struct State {
    uint32_t protoVer;
    int      verRc;
    int32_t  verScmiStatus;
    bool     configured;
    bool     running;
    uint32_t failedStep;
    uint32_t failedParam;
    int      lastRc;
    int32_t  lastScmiStatus;
    uint32_t txCount;
    uint32_t ddrKhz[4];
    uint32_t llccKhz[3];
    uint32_t qosVal[3];
    int      queryRc;
};

static inline x1e_cpufreq::XferResult vendorXfer(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint8_t msgId,
    uint32_t paramId,
    const uint32_t *payloadWords,
    uint32_t payloadCount,
    uint16_t &token,
    void (*delayUs)(uint32_t))
{
    uint32_t words[24];
    if (payloadCount > 20u) {
        x1e_cpufreq::XferResult bad = {};
        bad.rc = -1;
        return bad;
    }
    words[0] = 0u; // ext_id
    words[1] = kAlgoMemlatLow;
    words[2] = kAlgoMemlatHigh;
    words[3] = paramId;
    for (uint32_t i = 0; i < payloadCount; ++i)
        words[4u + i] = payloadWords[i];
    return x1e_cpufreq::scmiXfer(txBase, shmemBase, kProtoQcomGeneric, msgId,
                                 words, 4u + payloadCount, token++, delayUs);
}

static inline void packNodeMsg(uint32_t outWords[9], uint32_t cpuMask, uint32_t hwType,
                               uint32_t monType, uint32_t monIdx, const char *name)
{
    for (uint32_t i = 0; i < 9u; ++i) outWords[i] = 0u;
    outWords[0] = cpuMask;
    outWords[1] = hwType;
    outWords[2] = monType;
    outWords[3] = monIdx;
    if (name && name[0]) {
        uint8_t dst[20];
        for (uint32_t i = 0; i < 20u; ++i) dst[i] = 0u;
        for (uint32_t i = 0; i < 19u && name[i] != '\0'; ++i)
            dst[i] = static_cast<uint8_t>(name[i]);
        for (uint32_t w = 0; w < 5u; ++w) {
            outWords[4u + w] =
                static_cast<uint32_t>(dst[w * 4u + 0u]) |
                (static_cast<uint32_t>(dst[w * 4u + 1u]) << 8) |
                (static_cast<uint32_t>(dst[w * 4u + 2u]) << 16) |
                (static_cast<uint32_t>(dst[w * 4u + 3u]) << 24);
        }
    }
}

static inline void packFreqMapMsg(uint32_t outWords[13], uint32_t hwType, uint32_t monIdx,
                                  const FreqMapRow *rows, uint32_t nrRows)
{
    for (uint32_t i = 0; i < 13u; ++i) outWords[i] = 0u;
    if (nrRows > kMaxMapRows) nrRows = kMaxMapRows;
    outWords[0] = hwType;
    outWords[1] = monIdx;
    outWords[2] = nrRows;
    for (uint32_t i = 0; i < nrRows; ++i) {
        outWords[3u + i] = static_cast<uint32_t>(rows[i].cpuMhz) |
                           (static_cast<uint32_t>(rows[i].memMhz) << 16);
    }
}

static inline int probeVersion(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st)
{
    auto rv = x1e_cpufreq::scmiXfer(txBase, shmemBase, kProtoQcomGeneric, kMsgVersion,
                                    nullptr, 0u, token++, delayUs);
    st.verRc = rv.rc;
    st.verScmiStatus = rv.scmiStatus;
    st.protoVer = (rv.rc == 0 && rv.rxWords >= 1u) ? rv.rx[0] : 0u;
    return rv.rc;
}

static inline int queryCurFreq(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint32_t hwType,
    uint32_t monIdx,
    uint32_t &outVal,
    uint16_t &token,
    void (*delayUs)(uint32_t))
{
    uint32_t req[3] = { hwType, monIdx, 0u };
    auto r = vendorXfer(txBase, shmemBase, kMsgGetParam, kParamGetCurFreq,
                        req, 3u, token, delayUs);
    if (r.rc == 0 && r.rxWords >= 1u) {
        outVal = r.rx[0];
        return 0;
    }
    outVal = 0u;
    return (r.rc != 0) ? r.rc : -5;
}

static inline int queryAllCurFreqs(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st)
{
    int firstErr = 0;
    for (uint32_t m = 0; m < 4u; ++m) {
        int rc = queryCurFreq(txBase, shmemBase, kHwDdr, m, st.ddrKhz[m], token, delayUs);
        if (rc != 0 && firstErr == 0) firstErr = rc;
    }
    for (uint32_t m = 0; m < 3u; ++m) {
        int rc = queryCurFreq(txBase, shmemBase, kHwLlcc, m, st.llccKhz[m], token, delayUs);
        if (rc != 0 && firstErr == 0) firstErr = rc;
    }
    for (uint32_t m = 0; m < 3u; ++m) {
        int rc = queryCurFreq(txBase, shmemBase, kHwDdrQosCompute, m, st.qosVal[m], token, delayUs);
        if (rc != 0 && firstErr == 0) firstErr = rc;
    }
    st.queryRc = firstErr;
    return firstErr;
}

// CPUCP MEMLAT masks follow the 12-core physical layout: cluster d is bits [4d .. 4d+3],
// and fused-off cores simply stay 0 in the topology mask (X1P-64-100 4+3+3 -> 0x77fu).
// DDR mon_0..2, LLCC mon_0..2 and DDR_QOS mon_0..2 are per-cluster; DDR mon_3 is the passive all-core monitor.
static inline uint32_t monitorCpuMask(uint32_t hwType, uint32_t monIdx, uint32_t cpuMask)
{
    if (hwType == kHwDdr && monIdx == 3u)
        return cpuMask;
    return cpuMask & (0xfu << (4u * monIdx));
}

static inline int startHamoa(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st,
    uint32_t sampleMs = kSampleMsDefault,
    uint32_t cpuMask = kAllCpuMask)
{
    st.failedStep = 0u;
    st.failedParam = 0u;
    st.lastRc = 0;
    st.lastScmiStatus = 0;

    auto check = [&](uint32_t step, uint32_t param, const x1e_cpufreq::XferResult &r) -> bool {
        st.txCount++;
        st.lastRc = r.rc;
        st.lastScmiStatus = r.scmiStatus;
        if (r.rc != 0) {
            st.failedStep = step;
            st.failedParam = param;
            return false;
        }
        return true;
    };

    // Fast path: if CPUCP groups & monitors were already registered in this boot,
    // simply restart the remote timer (re-sending SET_MEM_GROUP returns SCMI -6 / IN_USE).
    if (st.configured) {
        if (!check(82u, kParamStartTimer,
                   vendorXfer(txBase, shmemBase, kMsgStartActivity, kParamStartTimer, nullptr, 0u, token, delayUs)))
            return st.lastRc;
        st.running = true;
        return 0;
    }

    st.txCount = 0u;

    // 0. Probe protocol 0x80 version
    if (probeVersion(txBase, shmemBase, token, delayUs, st) != 0) {
        st.failedStep = 1u;
        st.lastRc = st.verRc;
        st.lastScmiStatus = st.verScmiStatus;
        return st.verRc;
    }

    // 1. Common PMU events (param 18, 28 bytes = 7 words)
    {
        uint32_t ev[7] = {
            5u, kHwInvalid,
            kHamoaCommonEv[0], kHamoaCommonEv[1], kHamoaCommonEv[2],
            kHamoaCommonEv[3], kHamoaCommonEv[4]
        };
        if (!check(2u, kParamSetCommonEvMap,
                   vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetCommonEvMap, ev, 7u, token, delayUs)))
            return st.lastRc;
    }

    // 2. Configure each memory group and its monitors
    for (uint32_t g = 0; g < 3u; ++g) {
        const GroupSpec &grp = kHamoaGroups[g];
        uint32_t stepBase = 10u + g * 20u;

        // 2a. Register memory group (param 16, 36 bytes = 9 words)
        uint32_t grpNode[9];
        packNodeMsg(grpNode, cpuMask, grp.hwType, 0u, 0u, nullptr);
        if (!check(stepBase + 1u, kParamSetMemGroup,
                   vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMemGroup, grpNode, 9u, token, delayUs)))
            return st.lastRc;

        // 2b. Group event map (param 19, 28 bytes = 7 words)
        uint32_t gev[7] = { 3u, grp.hwType, grp.grpEv[0], grp.grpEv[1], grp.grpEv[2], 0u, 0u };
        if (!check(stepBase + 2u, kParamSetGrpEvMap,
                   vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetGrpEvMap, gev, 7u, token, delayUs)))
            return st.lastRc;

        // 2c. Configure monitors for this group
        for (uint32_t m = 0; m < grp.monCount; ++m) {
            const MonitorSpec &mon = grp.monitors[m];
            uint32_t monType = (mon.ipmCeil == 0u) ? 1u : 0u;

            uint32_t monNode[9];
            packNodeMsg(monNode, monitorCpuMask(grp.hwType, m, cpuMask), grp.hwType, monType, m, mon.name);
            if (!check(stepBase + 3u + m, kParamSetMonitor,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMonitor, monNode, 9u, token, delayUs)))
                return st.lastRc;

            uint32_t ipmMsg[3] = { grp.hwType, m, mon.ipmCeil };
            if (!check(stepBase + 8u + m, kParamSetIpmCeil,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetIpmCeil, ipmMsg, 3u, token, delayUs)))
                return st.lastRc;

            uint32_t stallMsg[3] = { grp.hwType, m, mon.beStallFloor };
            if (!check(stepBase + 12u + m, kParamSetBeStallFloor,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetBeStallFloor, stallMsg, 3u, token, delayUs)))
                return st.lastRc;

            uint32_t fmap[13];
            packFreqMapMsg(fmap, grp.hwType, m, mon.map, mon.mapLen);
            if (!check(stepBase + 16u, kParamSetFreqMap,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetFreqMap, fmap, 13u, token, delayUs)))
                return st.lastRc;

            uint32_t minMsg[3] = { grp.hwType, m, grp.minKhz };
            if (!check(stepBase + 17u, kParamSetMinFreq,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMinFreq, minMsg, 3u, token, delayUs)))
                return st.lastRc;

            uint32_t maxMsg[3] = { grp.hwType, m, grp.maxKhz };
            if (!check(stepBase + 18u, kParamSetMaxFreq,
                       vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMaxFreq, maxMsg, 3u, token, delayUs)))
                return st.lastRc;
        }
    }

    // 3. Global sample period (param 31, 4 bytes = 1 word)
    uint32_t sms = (sampleMs >= 1u && sampleMs <= 100u) ? sampleMs : kSampleMsDefault;
    if (!check(80u, kParamSetSampleMs,
               vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetSampleMs, &sms, 1u, token, delayUs)))
        return st.lastRc;

    // 4. Legacy effective frequency calculation method (param 39, 4 bytes = 1 word)
    uint32_t legacy = kLegacyFreqMethodHamoa;
    if (!check(81u, kParamSetLegacyFreqMethod,
               vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetLegacyFreqMethod, &legacy, 1u, token, delayUs)))
        return st.lastRc;

    st.configured = true;

    // 5. Start remote CPUCP memlat timer (START_ACTIVITY, param 36, 0 bytes payload)
    if (!check(82u, kParamStartTimer,
               vendorXfer(txBase, shmemBase, kMsgStartActivity, kParamStartTimer, nullptr, 0u, token, delayUs)))
        return st.lastRc;

    st.running = true;
    return 0;
}

static inline int stopHamoa(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st)
{
    auto r = vendorXfer(txBase, shmemBase, kMsgStopActivity, kParamStopTimer,
                        nullptr, 0u, token, delayUs);
    st.lastRc = r.rc;
    st.lastScmiStatus = r.scmiStatus;
    if (r.rc == 0) {
        st.running = false;
    }
    return r.rc;
}

static inline int setGroupMinFreqKhz(
    volatile uint8_t *txBase,
    volatile uint8_t *shmemBase,
    uint32_t hwType,
    uint32_t monCount,
    uint32_t minKhz,
    uint16_t &token,
    void (*delayUs)(uint32_t),
    State &st)
{
    int firstErr = 0;
    for (uint32_t m = 0; m < monCount; ++m) {
        uint32_t req[3] = { hwType, m, minKhz };
        auto r = vendorXfer(txBase, shmemBase, kMsgSetParam, kParamSetMinFreq,
                            req, 3u, token, delayUs);
        st.lastRc = r.rc;
        st.lastScmiStatus = r.scmiStatus;
        if (r.rc != 0 && firstErr == 0)
            firstErr = r.rc;
    }
    return firstErr;
}

} // namespace x1e_memlat
