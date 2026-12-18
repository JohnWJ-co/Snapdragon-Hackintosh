// SPDX-License-Identifier: MIT
#include "X1EAppleSmcProto.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

namespace {

void testClientTypeAndSize()
{
    using namespace x1e_smc;
    assert(isValidClientType(0u));
    assert(isValidClientType(1u));
    assert(!isValidClientType(2u));
    assert(!isValidClientType(3u));
    assert(!isValidClientType(UINT32_MAX));

    assert(isValidStructSize(80u, 80u));
    assert(isValidStructSize(168u, 168u));
    assert(!isValidStructSize(80u, 168u));
    assert(!isValidStructSize(168u, 80u));
    assert(!isValidStructSize(0u, 0u));
    assert(!isValidStructSize(79u, 79u));
    assert(!isValidStructSize(81u, 81u));
    assert(!isValidStructSize(167u, 167u));
    assert(!isValidStructSize(169u, 169u));

    uint8_t in[168] = {};
    uint8_t out[168] = {};
    const SmcState state{80u, 0x01u, false, false};

    assert(evaluateStructCall(nullptr, 80u, out, 80u, state, false).ioStatus == SmcIoStatus::BadArgument);
    assert(evaluateStructCall(in, 80u, nullptr, 80u, state, false).ioStatus == SmcIoStatus::BadArgument);
    assert(evaluateStructCall(in, 80u, out, 168u, state, false).ioStatus == SmcIoStatus::BadArgument);
    assert(evaluateStructCall(in, 81u, out, 81u, state, false).ioStatus == SmcIoStatus::BadArgument);
}

void testKeyEnumAndTailZeroing()
{
    using namespace x1e_smc;
    const SmcState state{80u, 0x01u, false, false};

    // 80 B 与 168 B 下的 cmd 8 (GET_KEY_FROM_INDEX)
    const size_t sizes[] = {kStructSize80, kStructSize168};
    for (size_t sz : sizes) {
        uint8_t inBuf[168] = {};
        uint8_t outBuf[168] = {};
        memset(outBuf, 0xAA, sizeof(outBuf));

        SmcParam80 req{};
        req.key    = 0u;
        req.data8  = kCmdGetKeyFromIndex;
        req.data32 = 0u;
        memcpy(inBuf, &req, sizeof(req));

        const SmcCallPlan plan = evaluateStructCall(inBuf, sz, outBuf, sz, state, false);
        assert(plan.ioStatus == SmcIoStatus::Success);
        assert(plan.isKeyEnum);
        assert(!plan.knownKey);
        assert(plan.smcResult == kSmcKeyIndexOutOfBounds);

        SmcParam80 rep{};
        memcpy(&rep, outBuf, sizeof(rep));
        assert(rep.key == 0u);
        assert(rep.data8 == kCmdGetKeyFromIndex);
        assert(rep.result == kSmcKeyIndexOutOfBounds);

        if (sz == kStructSize168) {
            for (size_t i = kStructSize80; i < kStructSize168; ++i)
                assert(outBuf[i] == 0u);
        }
    }

    // 即使 in.key 恰好是 kKeyChls，cmd 8 仍优先返回 0xb8
    {
        uint8_t inBuf[168] = {};
        uint8_t outBuf[168] = {};
        SmcParam80 req{};
        req.key   = kKeyChls;
        req.data8 = kCmdGetKeyFromIndex;
        memcpy(inBuf, &req, sizeof(req));

        const SmcCallPlan plan = evaluateStructCall(inBuf, 168u, outBuf, 168u, state, false);
        assert(plan.ioStatus == SmcIoStatus::Success);
        assert(plan.isKeyEnum);
        assert(plan.smcResult == kSmcKeyIndexOutOfBounds);
    }

    // 模拟 PLSMCMetricsAgent::getAllKeys() 循环：第一次即得 0xb8 并退出
    uint32_t iterations = 0u;
    for (uint32_t idx = 0u; idx < 16u; ++idx) {
        uint8_t inBuf[168] = {};
        uint8_t outBuf[168] = {};
        SmcParam80 req{};
        req.data8  = kCmdGetKeyFromIndex;
        req.data32 = idx;
        memcpy(inBuf, &req, sizeof(req));

        const SmcCallPlan plan = evaluateStructCall(inBuf, 168u, outBuf, 168u, state, false);
        assert(plan.ioStatus == SmcIoStatus::Success);
        ++iterations;
        SmcParam80 rep{};
        memcpy(&rep, outBuf, sizeof(rep));
        if (rep.result == kSmcKeyIndexOutOfBounds)
            break;
    }
    assert(iterations == 1u);
}

void testChlsAndBatteryKeys()
{
    using namespace x1e_smc;
    const SmcState state{80u, 0x05u, true, false};

    // CHLS GetKeyInfo (168 B + 尾部清零)
    {
        uint8_t inBuf[168] = {};
        uint8_t outBuf[168] = {};
        memset(outBuf, 0xAA, sizeof(outBuf));
        SmcParam80 req{};
        req.key   = kKeyChls;
        req.data8 = kCmdGetKeyInfo;
        memcpy(inBuf, &req, sizeof(req));

        const SmcCallPlan plan = evaluateStructCall(inBuf, 168u, outBuf, 168u, state, false);
        assert(plan.ioStatus == SmcIoStatus::Success);
        assert(plan.knownKey);
        assert(!plan.isKeyEnum);
        assert(plan.writeAction == SmcWriteAction::None);

        SmcParam80 rep{};
        memcpy(&rep, outBuf, sizeof(rep));
        assert(rep.result == kSmcSuccess);
        assert(rep.dataSize == 2u);
        assert(rep.dataType == kTypeHex);
        assert(rep.dataAttributes == kAttrReadWrite);
        for (size_t i = kStructSize80; i < kStructSize168; ++i)
            assert(outBuf[i] == 0u);
    }

    // CHLS ReadKey
    {
        SmcParam80 req{};
        SmcParam80 rep{};
        req.key   = kKeyChls;
        req.data8 = kCmdReadKey;
        const SmcCallPlan plan = evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, false);
        assert(plan.ioStatus == SmcIoStatus::Success);
        assert(rep.bytes[0] == 80u);
        assert(rep.bytes[1] == 0x05u);
    }

    // CHLS WriteKey: 非管理员 / 长度不对 / 正常
    {
        SmcParam80 req{};
        SmcParam80 rep{};
        req.key      = kKeyChls;
        req.data8    = kCmdWriteKey;
        req.dataSize = 2u;
        req.bytes[0] = 80u;
        req.bytes[1] = 0x01u;
        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, false).ioStatus ==
               SmcIoStatus::NotPrivileged);

        req.dataSize = 1u;
        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, true).ioStatus ==
               SmcIoStatus::BadArgument);

        req.dataSize = 2u;
        const SmcCallPlan plan = evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, true);
        assert(plan.ioStatus == SmcIoStatus::Success);
        assert(plan.writeAction == SmcWriteAction::WriteChls);
        assert(plan.writeChlsSoc == 80u);
        assert(plan.writeChlsFlags == 0x01u);

        req.data8 = 7u;
        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, true).ioStatus ==
               SmcIoStatus::Unsupported);
    }

    // BSEC (只读 1)
    {
        SmcParam80 req{};
        SmcParam80 rep{};
        req.key   = kKeyBsec;
        req.data8 = kCmdReadKey;
        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, false).ioStatus ==
               SmcIoStatus::Success);
        assert(rep.bytes[0] == 1u);

        req.data8 = kCmdWriteKey;
        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, true).ioStatus ==
               SmcIoStatus::NotWritable);
    }

    // BSCL (读写)
    {
        SmcParam80 req{};
        SmcParam80 rep{};
        req.key   = kKeyBscl;
        req.data8 = kCmdReadKey;
        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, false).ioStatus ==
               SmcIoStatus::Success);
        assert(rep.bytes[0] == 1u);

        req.data8    = kCmdWriteKey;
        req.dataSize = 1u;
        req.bytes[0] = 0u;
        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, false).ioStatus ==
               SmcIoStatus::NotPrivileged);

        const SmcCallPlan plan = evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, true);
        assert(plan.ioStatus == SmcIoStatus::Success);
        assert(plan.writeAction == SmcWriteAction::WriteBscl);
        assert(plan.writeBsclVal == 0u);
    }

    // BSEI (三种组合: 0 / 1 / 2)
    {
        SmcParam80 req{};
        SmcParam80 rep{};
        req.key   = kKeyBsei;
        req.data8 = kCmdReadKey;

        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), SmcState{0, 0, false, false}, false).ioStatus ==
               SmcIoStatus::Success);
        assert(rep.bytes[0] == 0u);

        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), SmcState{0, 0, true, false}, false).ioStatus ==
               SmcIoStatus::Success);
        assert(rep.bytes[0] == 1u);

        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), SmcState{0, 0, true, true}, false).ioStatus ==
               SmcIoStatus::Success);
        assert(rep.bytes[0] == 2u);

        req.data8 = kCmdWriteKey;
        assert(evaluateStructCall(&req, sizeof(req), &rep, sizeof(rep), state, true).ioStatus ==
               SmcIoStatus::NotWritable);
    }
}

void testUnknownKeyAndFourCC()
{
    using namespace x1e_smc;
    const SmcState state{80u, 0x00u, false, false};

    uint8_t inBuf[168] = {};
    uint8_t outBuf[168] = {};
    memset(outBuf, 0xAA, sizeof(outBuf));

    SmcParam80 req{};
    req.key   = 0x54433050u; // 'TC0P'
    req.data8 = kCmdReadKey;
    memcpy(inBuf, &req, sizeof(req));

    const SmcCallPlan plan = evaluateStructCall(inBuf, 168u, outBuf, 168u, state, false);
    assert(plan.ioStatus == SmcIoStatus::Success);
    assert(!plan.knownKey);
    assert(!plan.isKeyEnum);
    assert(plan.smcResult == kSmcKeyNotFound);

    SmcParam80 rep{};
    memcpy(&rep, outBuf, sizeof(rep));
    assert(rep.key == 0x54433050u);
    assert(rep.result == kSmcKeyNotFound);
    for (size_t i = kStructSize80; i < kStructSize168; ++i)
        assert(outBuf[i] == 0u);

    char fourcc[5] = {};
    formatFourCC(0x43484c53u, fourcc);
    assert(strcmp(fourcc, "CHLS") == 0);
    formatFourCC(0x41007f42u, fourcc);
    assert(strcmp(fourcc, "A??B") == 0);
}

} // namespace

int main()
{
    testClientTypeAndSize();
    testKeyEnumAndTailZeroing();
    testChlsAndBatteryKeys();
    testUnknownKeyAndFourCC();
    puts("PASS: AppleSMC type-0/1, 80/168B struct, cmd 8->0xb8 enum, and CHLS/BSEC/BSCL/BSEI verified");
    return 0;
}
