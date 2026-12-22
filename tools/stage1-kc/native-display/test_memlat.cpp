// SPDX-License-Identifier: MIT
// Host ASan/UBSan unit test for clean-room X1EMemlat SCMI 0x80 wire protocol.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "X1EMemlat.h"

namespace {

struct CapturedMsg {
    uint8_t proto;
    uint8_t msgId;
    uint32_t length;
    std::vector<uint32_t> payload;
};

struct MockCpucp {
    alignas(64) uint8_t txRegs[0x200];
    alignas(64) uint8_t shmem[0x400];
    std::vector<CapturedMsg> log;
    bool injectFail = false;
    uint32_t failOnParam = 0;

    void reset() {
        memset(txRegs, 0, sizeof(txRegs));
        memset(shmem, 0, sizeof(shmem));
        log.clear();
        injectFail = false;
        failOnParam = 0;
        auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(shmem);
        shm->channel_status = x1e_cpufreq::kChanFree;
    }

    void processPending() {
        auto *shm = reinterpret_cast<x1e_cpufreq::ScmiShmem *>(shmem);
        if (shm->channel_status & x1e_cpufreq::kChanFree)
            return;

        uint32_t hdr = shm->msg_header;
        uint8_t msgId = hdr & 0xffu;
        uint8_t proto = (hdr >> 10) & 0xffu;
        uint32_t len = shm->length;
        assert(len >= 4u && len <= 0x200u);
        uint32_t nWords = (len - 4u) / 4u;

        CapturedMsg cm;
        cm.proto = proto;
        cm.msgId = msgId;
        cm.length = len;
        cm.payload.resize(nWords);
        for (uint32_t i = 0; i < nWords; ++i)
            cm.payload[i] = shm->msg_payload[i];
        log.push_back(cm);

        if (proto == x1e_memlat::kProtoQcomGeneric && msgId == x1e_memlat::kMsgVersion) {
            shm->msg_payload[0] = 0u; // SCMI_SUCCESS
            shm->msg_payload[1] = 0x00010000u;
            shm->length = 12u;
        } else if (proto == x1e_memlat::kProtoQcomGeneric && msgId == x1e_memlat::kMsgGetParam) {
            assert(nWords == 7u);
            assert(cm.payload[0] == 0u);
            assert(cm.payload[1] == x1e_memlat::kAlgoMemlatLow);
            assert(cm.payload[2] == x1e_memlat::kAlgoMemlatHigh);
            assert(cm.payload[3] == x1e_memlat::kParamGetCurFreq);
            uint32_t hw = cm.payload[4];
            uint32_t mon = cm.payload[5];
            shm->msg_payload[0] = 0u;
            if (hw == x1e_memlat::kHwDdr) shm->msg_payload[1] = 4224000u - mon * 1000u;
            else if (hw == x1e_memlat::kHwLlcc) shm->msg_payload[1] = 1066000u;
            else shm->msg_payload[1] = 1u;
            shm->length = 12u;
        } else {
            assert(proto == x1e_memlat::kProtoQcomGeneric);
            assert(nWords >= 4u);
            assert(cm.payload[0] == 0u);
            assert(cm.payload[1] == x1e_memlat::kAlgoMemlatLow);
            assert(cm.payload[2] == x1e_memlat::kAlgoMemlatHigh);
            uint32_t pid = cm.payload[3];
            if (injectFail && pid == failOnParam) {
                shm->msg_payload[0] = static_cast<uint32_t>(-2); // SCMI_INVALID_PARAMETERS
            } else {
                shm->msg_payload[0] = 0u;
            }
            shm->length = 8u;
        }
        shm->channel_status = x1e_cpufreq::kChanFree;
    }
};

static MockCpucp gMock;

static void mockDelayUs(uint32_t)
{
    gMock.processPending();
}

} // namespace

int main()
{
    // 1. Verify full Hamoa start sequence wire encoding
    gMock.reset();
    x1e_memlat::State st = {};
    uint16_t tok = 1u;
    int rc = x1e_memlat::startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st);
    assert(rc == 0);
    assert(st.protoVer == 0x10000u);
    assert(st.configured);
    assert(st.running);
    assert(st.failedStep == 0u);

    // Expected total SCMI transactions:
    // 1 (version) + 1 (common_ev)
    // + group 0 (DDR): 1 (mem_grp) + 1 (grp_ev) + 4 monitors * 6 msgs = 26
    // + group 1 (LLCC): 1 + 1 + 3 * 6 = 20
    // + group 2 (DDR_QOS): 1 + 1 + 3 * 6 = 20
    // + 1 (sample_ms) + 1 (legacy_method) + 1 (start_timer) = 3
    // Total = 2 + 26 + 20 + 20 + 3 = 71 (txCount excludes version -> 70)
    assert(gMock.log.size() == 71u);
    assert(st.txCount == 70u);

    // Verify msg[0]: VERSION
    assert(gMock.log[0].proto == 0x80u && gMock.log[0].msgId == 0x00u && gMock.log[0].length == 4u);

    // Verify msg[1]: COMMON_EV_MAP (param 18, 16B hdr + 28B payload = 44B -> length 48)
    assert(gMock.log[1].msgId == 0x10u);
    assert(gMock.log[1].length == 4u + 16u + 28u);
    assert(gMock.log[1].payload[3] == 18u);
    assert(gMock.log[1].payload[4] == 5u);
    assert(gMock.log[1].payload[5] == 0xffu);
    assert(gMock.log[1].payload[6] == 0x2u && gMock.log[1].payload[10] == 0x3u);

    // Verify msg[2]: DDR SET_MEM_GROUP (param 16, 16B hdr + 36B payload = 52B -> length 56)
    assert(gMock.log[2].length == 4u + 16u + 36u);
    assert(gMock.log[2].payload[3] == 16u);
    assert(gMock.log[2].payload[4] == 0xfffu); // cpumask
    assert(gMock.log[2].payload[5] == 0u);     // DDR hwType

    // Verify msg[4]: DDR mon_0 SET_MONITOR (param 17, 36B payload)
    assert(gMock.log[4].length == 4u + 16u + 36u);
    assert(gMock.log[4].payload[3] == 17u);
    assert(gMock.log[4].payload[4] == 0x00fu); // cluster 0 cpumask
    assert(gMock.log[4].payload[5] == 0u);     // hwType DDR
    assert(gMock.log[4].payload[6] == 0u);     // monType 0 (ipmCeil != 0)
    assert(gMock.log[4].payload[7] == 0u);     // monIdx 0
    char monName[21] = {};
    memcpy(monName, &gMock.log[4].payload[8], 20);
    assert(strcmp(monName, "mon_0") == 0);

    // Verify msg[7]: DDR mon_0 SET_FREQ_MAP (param 32, 16B hdr + 52B payload = 68B -> length 72)
    assert(gMock.log[7].length == 4u + 16u + 52u);
    assert(gMock.log[7].payload[3] == 32u);
    assert(gMock.log[7].payload[4] == 0u); // hwType DDR
    assert(gMock.log[7].payload[5] == 0u); // monIdx 0
    assert(gMock.log[7].payload[6] == 6u); // 6 rows
    assert(gMock.log[7].payload[7] == ((547u << 16) | 999u));
    assert(gMock.log[7].payload[12] == ((4224u << 16) | 3860u));
    assert(gMock.log[7].payload[13] == 0u);

    // Verify DDR mon_1 (cluster 1) and mon_2 (cluster 2) default 12-core cpumasks
    assert(gMock.log[10].payload[3] == 17u && gMock.log[10].payload[4] == 0x0f0u);
    assert(gMock.log[16].payload[3] == 17u && gMock.log[16].payload[4] == 0xf00u);

    // Verify DDR mon_3 (passive, ipmCeil=0 -> monType=1) at msg[4 + 3*6 = 22]
    assert(gMock.log[22].payload[3] == 17u);
    assert(gMock.log[22].payload[4] == 0xfffu);
    assert(gMock.log[22].payload[6] == 1u); // monType == 1!
    assert(gMock.log[22].payload[7] == 3u); // monIdx == 3

    // Verify last 3 messages: sample_ms (31), legacy (39), start_timer (0x12 / param 36)
    assert(gMock.log[68].msgId == 0x10u && gMock.log[68].payload[3] == 31u && gMock.log[68].payload[4] == 4u);
    assert(gMock.log[69].msgId == 0x10u && gMock.log[69].payload[3] == 39u && gMock.log[69].payload[4] == 1u);
    assert(gMock.log[70].msgId == 0x12u && gMock.log[70].payload[3] == 36u && gMock.log[70].length == 20u);

    // 2. Verify GET_PARAM cur freq queries
    int qrc = x1e_memlat::queryAllCurFreqs(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st);
    assert(qrc == 0);
    assert(st.ddrKhz[0] == 4224000u && st.ddrKhz[3] == 4221000u);
    assert(st.llccKhz[0] == 1066000u && st.qosVal[0] == 1u);

    // 3. Verify STOP_ACTIVITY and idempotent re-START (only START_TIMER, no duplicate SET_MEM_GROUP)
    int src = x1e_memlat::stopHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st);
    assert(src == 0);
    assert(!st.running);
    assert(st.configured);
    assert(gMock.log.back().msgId == 0x13u && gMock.log.back().payload[3] == 37u && gMock.log.back().length == 20u);

    size_t beforeRestart = gMock.log.size();
    int rrc = x1e_memlat::startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st);
    assert(rrc == 0);
    assert(st.running);
    assert(gMock.log.size() == beforeRestart + 1u);
    assert(gMock.log.back().msgId == 0x12u && gMock.log.back().payload[3] == 36u && gMock.log.back().length == 20u);

    // 4. Verify error handling stops cleanly and records failedParam
    gMock.reset();
    gMock.injectFail = true;
    gMock.failOnParam = x1e_memlat::kParamSetFreqMap;
    x1e_memlat::State stErr = {};
    int erc = x1e_memlat::startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, stErr);
    assert(erc == -6);
    assert(stErr.lastScmiStatus == -2);
    assert(stErr.failedParam == x1e_memlat::kParamSetFreqMap);
    assert(!stErr.running);

    // 5. Verify 10-core X1P-64-100 (4+3+3) topology mask: cpu7/cpu11 bits (0x080/0x800) stay clear
    gMock.reset();
    x1e_memlat::State st10 = {};
    int rc10 = x1e_memlat::startHamoa(gMock.txRegs, gMock.shmem, tok, mockDelayUs, st10,
                                      x1e_memlat::kSampleMsDefault, 0x77fu);
    assert(rc10 == 0);
    assert(gMock.log[2].payload[4] == 0x77fu);  // DDR group mask
    assert(gMock.log[4].payload[4] == 0x00fu);  // cluster 0: cpu0-3
    assert(gMock.log[10].payload[4] == 0x070u); // cluster 1: cpu4-6
    assert(gMock.log[16].payload[4] == 0x700u); // cluster 2: cpu8-10
    assert(gMock.log[22].payload[4] == 0x77fu); // DDR passive all-core monitor
    uint32_t groups = 0u, mons = 0u;
    for (const auto &cm : gMock.log) {
        if (cm.msgId != x1e_memlat::kMsgSetParam || cm.payload.size() < 5u)
            continue;
        const uint32_t pid = cm.payload[3];
        if (pid == x1e_memlat::kParamSetMemGroup) {
            assert(cm.payload[4] == 0x77fu);
            groups++;
        } else if (pid == x1e_memlat::kParamSetMonitor) {
            assert((cm.payload[4] & 0x880u) == 0u);
            assert(cm.payload[4] == 0x00fu || cm.payload[4] == 0x070u ||
                   cm.payload[4] == 0x700u || cm.payload[4] == 0x77fu);
            mons++;
        }
    }
    assert(groups == 3u && mons == 10u);

    printf("test_memlat: PASS (71 wire msgs, 12-core defaults + 0x77f 10-core masks, query/stop/error paths OK)\n");
    return 0;
}
