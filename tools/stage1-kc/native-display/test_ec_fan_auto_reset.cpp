// SPDX-License-Identifier: MIT
// Host ASan+UBSan unit tests for IT8987 EC auto-fan reset (0x30=0x00, 0x23=0x00/0x04)
// and GENI I2C5 protocol handling in X1EYogaEC.h.

#define X1E_YOGA_EC_MOCK_MMIO 1
#include "X1EYogaEC.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

struct RecordedWrite {
    uint32_t mCmd0 = 0u;
    uint32_t txLen = 0u;
    std::vector<uint8_t> bytes;
};

struct MockGeniI2c {
    uint32_t fwRev      = 0x02050000u;
    uint32_t clkCfg     = 1u;
    uint32_t geniStatus = 0u;
    uint32_t irqStatus  = 0u;
    uint32_t txTransLen = 0u;
    uint32_t rxTransLen = 0u;
    uint32_t curCmd0    = 0u;
    uint32_t rxWord     = 0u;
    uint32_t rxWords    = 0u;
    uint32_t rxWordsOnRead = 0u;

    int      failWriteCallsRemaining = 0;
    uint32_t failWriteIrqBits        = 0u;
    bool     stuckActiveOnce         = false;
    bool     stuckActiveForever      = false;
    uint32_t cancelIssued            = 0u;
    uint32_t abortIssued             = 0u;
    uint32_t delayUsTotal            = 0u;

    std::vector<uint8_t> pendingTx;
    std::vector<RecordedWrite> writes;

    void reset() { *this = MockGeniI2c{}; }
};

MockGeniI2c gMock;

void mockDelayUs(uint32_t us)
{
    gMock.delayUsTotal += us;
}

} // namespace

namespace x1e_yoga_ec {

uint32_t mockRd32(volatile uint8_t *, uint32_t off)
{
    switch (off) {
    case kGeniFwRev:    return gMock.fwRev;
    case kSerMClkCfg:   return gMock.clkCfg;
    case kGeniStatus:   return gMock.geniStatus;
    case kMIrqStatus:   return gMock.irqStatus;
    case kRxFifoStatus: return gMock.rxWords;
    case kRxFifo:
        if (gMock.rxWords > 0u) gMock.rxWords--;
        return gMock.rxWord;
    default:
        return 0u;
    }
}

void mockWr32(volatile uint8_t *, uint32_t off, uint32_t v)
{
    switch (off) {
    case kMIrqClear:
        gMock.irqStatus &= ~v;
        break;
    case kTxTransLen:
        gMock.txTransLen = v;
        gMock.pendingTx.clear();
        break;
    case kRxTransLen:
        gMock.rxTransLen = v;
        break;
    case kMCmd0:
        gMock.curCmd0 = v;
        if ((v & (0x1Fu << 27)) == kOpcodeRead) {
            gMock.rxWords = gMock.rxWordsOnRead;
            gMock.irqStatus = kIrqCmdDone;
        }
        break;
    case kTxFifo: {
        const size_t rem = gMock.txTransLen - gMock.pendingTx.size();
        for (size_t i = 0u; i < 4u && i < rem; ++i)
            gMock.pendingTx.push_back(static_cast<uint8_t>((v >> (8u * i)) & 0xFFu));
        if (gMock.pendingTx.size() == gMock.txTransLen) {
            RecordedWrite rw{};
            rw.mCmd0 = gMock.curCmd0;
            rw.txLen = gMock.txTransLen;
            rw.bytes = gMock.pendingTx;
            gMock.writes.push_back(rw);
            if (gMock.failWriteCallsRemaining > 0) {
                gMock.failWriteCallsRemaining--;
                gMock.irqStatus = gMock.failWriteIrqBits;
            } else {
                gMock.irqStatus = kIrqCmdDone;
            }
        }
        break;
    }
    case kMCmdCtrl:
        if (v & kCtrlCancel) {
            gMock.cancelIssued++;
            gMock.irqStatus |= kIrqCmdCancel;
            if (!gMock.stuckActiveForever)
                gMock.geniStatus &= ~kCmdActive;
        }
        if (v & kCtrlAbort) {
            gMock.abortIssued++;
            gMock.irqStatus |= kIrqCmdAbort;
            if (!gMock.stuckActiveForever)
                gMock.geniStatus &= ~kCmdActive;
        }
        break;
    default:
        break;
    }
}

} // namespace x1e_yoga_ec

namespace {

using namespace x1e_yoga_ec;

volatile uint8_t *fakeBase()
{
    static uint8_t dummy = 0u;
    return &dummy;
}

void testEncodeFanDbgFrame()
{
    uint8_t f1[7] = {};
    assert(encodeFanDbgFrame(1u, kFanDbgModeOff, 0u, 0u, f1) == 7u);
    const uint8_t expect1[7] = { 0x30u, 0x01u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u };
    assert(memcmp(f1, expect1, 7u) == 0);

    uint8_t f2[7] = {};
    assert(encodeFanDbgFrame(2u, kFanDbgModeOff, 0u, 0u, f2) == 7u);
    const uint8_t expect2[7] = { 0x30u, 0x02u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u };
    assert(memcmp(f2, expect2, 7u) == 0);
}

void testBootResetSequence()
{
    gMock.reset();
    const AutoResetReport r = resetBootAuto(fakeBase(), mockDelayUs);
    assert(r.standbyRc == 0);
    assert(r.displayRc == 0);
    assert(r.fanRc[0] == 0 && r.fanRc[1] == 0);
    assert(r.overallRc() == 0);

    // Exact 4 wire writes: 0x23=0x00, 0x23=0x04, 0x30 fan1 auto, 0x30 fan2 auto
    assert(gMock.writes.size() == 4u);
    const uint32_t expectedCmd = kOpcodeWrite | (static_cast<uint32_t>(kEcI2cAddr) << 9);
    for (const auto &w : gMock.writes)
        assert(w.mCmd0 == expectedCmd);

    assert(gMock.writes[0].bytes == (std::vector<uint8_t>{ 0x23u, 0x00u }));
    assert(gMock.writes[1].bytes == (std::vector<uint8_t>{ 0x23u, 0x04u }));
    assert(gMock.writes[2].bytes == (std::vector<uint8_t>{ 0x30u, 0x01u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u }));
    assert(gMock.writes[3].bytes == (std::vector<uint8_t>{ 0x30u, 0x02u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u }));
}

void testHaltResetSequence()
{
    gMock.reset();
    const AutoResetReport r = resetHaltAuto(fakeBase(), mockDelayUs);
    assert(r.fanRc[0] == 0 && r.fanRc[1] == 0);
    assert(r.standbyRc == 0);
    assert(r.overallRc() == 0);

    // Exact 3 wire writes: 0x30 fan1 auto, 0x30 fan2 auto, 0x23=0x00
    assert(gMock.writes.size() == 3u);
    assert(gMock.writes[0].bytes == (std::vector<uint8_t>{ 0x30u, 0x01u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u }));
    assert(gMock.writes[1].bytes == (std::vector<uint8_t>{ 0x30u, 0x02u, 0x04u, 0x00u, 0x00u, 0x00u, 0x00u }));
    assert(gMock.writes[2].bytes == (std::vector<uint8_t>{ 0x23u, 0x00u }));
}

void testNackSingleRetryAndBestEffortContinuation()
{
    // Single clean NACK on fan1 auto recovers transparently on the 250 us retry.
    gMock.reset();
    gMock.failWriteCallsRemaining = 1;
    gMock.failWriteIrqBits = kIrqNack;
    const AutoResetReport r1 = resetHaltAuto(fakeBase(), mockDelayUs);
    assert(r1.overallRc() == 0);
    assert(gMock.writes.size() == 4u); // fan1 NACK + fan1 retry + fan2 + 0x23=0x00
    assert(gMock.delayUsTotal >= 250u);

    // Persistent BUS_PROTO on fan1 must NOT skip fan2 or 0x23=0x00, and must NOT retry.
    gMock.reset();
    gMock.failWriteCallsRemaining = 1;
    gMock.failWriteIrqBits = kIrqBusProto;
    const AutoResetReport r2 = resetHaltAuto(fakeBase(), mockDelayUs);
    assert(r2.fanRc[0] == -4);
    assert(r2.fanRc[1] == 0);
    assert(r2.standbyRc == 0);
    assert(r2.overallRc() == -4);
    assert(gMock.writes.size() == 3u); // no retry on BUS_PROTO; fan2 & standby still attempted
}

void testControllerGuardsAndFanRpmRead()
{
    // Null base / invalid fan IDs
    assert(resetHaltAuto(nullptr, mockDelayUs).overallRc() == -1);
    assert(setFanDebugAuto(fakeBase(), mockDelayUs, 0u) == -1);
    assert(setFanDebugAuto(fakeBase(), mockDelayUs, 3u) == -1);

    // Clock gated off -> -7
    gMock.reset();
    gMock.clkCfg = 0u;
    assert(setModernStandby(fakeBase(), mockDelayUs, false) == -7);

    // Unclocked / dead MMIO -> -2
    gMock.reset();
    gMock.fwRev = 0xFFFFFFFFu;
    assert(setFanDebugAuto(fakeBase(), mockDelayUs, 1u) == -2);

    // Stuck active cleared via GENI M_CMD_CTRL bit 2 (CANCEL)
    gMock.reset();
    gMock.geniStatus = kCmdActive;
    assert(setFanDebugAuto(fakeBase(), mockDelayUs, 1u) == 0);
    assert(gMock.cancelIssued == 1u);

    // Permanently stuck active -> abort issued, returns -3
    gMock.reset();
    gMock.geniStatus = kCmdActive;
    gMock.stuckActiveForever = true;
    assert(setFanDebugAuto(fakeBase(), mockDelayUs, 1u) == -3);
    assert(gMock.cancelIssued == 1u && gMock.abortIssued == 1u);

    // Existing readFanRpm regression: stale RX FIFO drained, then 0x02, 0x78, 0x0A -> 2680 RPM
    gMock.reset();
    gMock.rxWords = 2u; // stale bytes drained by checkControllerReady()
    gMock.rxWordsOnRead = 1u;
    gMock.rxWord = 0x000A7802u;
    const FanResult fr = readFanRpm(fakeBase(), mockDelayUs);
    assert(fr.rc == 0 && fr.rpm == 2680u);
    assert(gMock.writes.size() == 1u);
    assert(gMock.writes[0].mCmd0 == (kOpcodeWrite | (static_cast<uint32_t>(kEcI2cAddr) << 9) | kStopStretch));
    assert(gMock.writes[0].bytes == (std::vector<uint8_t>{ 0x22u, 0x01u }));
}

} // namespace

int main()
{
    testEncodeFanDbgFrame();
    testBootResetSequence();
    testHaltResetSequence();
    testNackSingleRetryAndBestEffortContinuation();
    testControllerGuardsAndFanRpmRead();
    puts("PASS test_ec_fan_auto_reset: frame encoding, boot/halt reset, NACK retry, guards, RPM read");
    return 0;
}
