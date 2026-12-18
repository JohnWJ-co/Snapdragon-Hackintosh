// SPDX-License-Identifier: MIT
// Clean-room AppleSMC wire protocol & state logic for X1E80100 bare-metal macOS 27.3.
// Supports type-0 (libSMC / PerfPowerServices) and type-1 (powerd) client types,
// 80/168-byte selector-2 struct calls, and cmd 8 (GET_KEY_FROM_INDEX -> 0xb8)
// termination (protocol behavior verified against macOS 27.3 and
// yzddmr6/onepluspad-2pro-macos commit 7c40bbe9).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace x1e_smc {

static constexpr uint32_t kClientTypeLibSmc          = 0u;
static constexpr uint32_t kClientTypePowerd          = 1u;

static constexpr uint8_t  kCmdReadKey                = 5u;
static constexpr uint8_t  kCmdWriteKey               = 6u;
static constexpr uint8_t  kCmdGetKeyFromIndex        = 8u;
static constexpr uint8_t  kCmdGetKeyInfo             = 9u;

static constexpr uint8_t  kSmcSuccess                = 0x00u;
static constexpr uint8_t  kSmcKeyNotFound            = 0x84u;
static constexpr uint8_t  kSmcKeyIndexOutOfBounds    = 0xb8u;

static constexpr size_t   kStructSize80              = 80u;
static constexpr size_t   kStructSize168             = 168u;

static constexpr uint32_t kKeyChls                   = 0x43484c53u; // 'CHLS'
static constexpr uint32_t kKeyBsec                   = 0x42534543u; // 'BSEC'
static constexpr uint32_t kKeyBscl                   = 0x4253434cu; // 'BSCL'
static constexpr uint32_t kKeyBsei                   = 0x42534549u; // 'BSEI'

static constexpr uint32_t kTypeHex                   = 0x6865785fu; // 'hex_'
static constexpr uint32_t kTypeUi8                   = 0x75693820u; // 'ui8 '

static constexpr uint8_t  kAttrRead                  = 0x80u;
static constexpr uint8_t  kAttrReadWrite             = 0xC0u;

struct __attribute__((packed)) SmcParam80 {
    uint32_t key;
    uint8_t  pad0[24];
    uint32_t dataSize;
    uint32_t dataType;
    uint8_t  dataAttributes;
    uint8_t  pad1[3];
    uint8_t  result;
    uint8_t  status;
    uint8_t  data8;
    uint8_t  pad2;
    uint32_t data32;
    uint8_t  bytes[32];
};

static_assert(sizeof(SmcParam80) == 80u, "SmcParam80 must be 80 bytes");
static_assert(offsetof(SmcParam80, key) == 0x00u, "SmcParam80 key offset");
static_assert(offsetof(SmcParam80, dataSize) == 0x1cu, "SmcParam80 dataSize offset");
static_assert(offsetof(SmcParam80, dataType) == 0x20u, "SmcParam80 dataType offset");
static_assert(offsetof(SmcParam80, dataAttributes) == 0x24u, "SmcParam80 dataAttributes offset");
static_assert(offsetof(SmcParam80, result) == 0x28u, "SmcParam80 result offset");
static_assert(offsetof(SmcParam80, data8) == 0x2au, "SmcParam80 data8 offset");
static_assert(offsetof(SmcParam80, data32) == 0x2cu, "SmcParam80 data32 offset");
static_assert(offsetof(SmcParam80, bytes) == 0x30u, "SmcParam80 bytes offset");

struct SmcState {
    uint8_t chlsSoc;
    uint8_t chlsFlags;
    bool    shipEnabled;
    bool    shipHeld;
};

enum class SmcIoStatus : uint8_t {
    Success = 0,
    BadArgument,
    NotPrivileged,
    NotWritable,
    Unsupported,
};

enum class SmcWriteAction : uint8_t {
    None = 0,
    WriteChls,
    WriteBscl,
};

struct SmcCallPlan {
    SmcIoStatus    ioStatus       = SmcIoStatus::Success;
    uint32_t       key            = 0u;
    uint8_t        cmd            = 0u;
    uint8_t        smcResult      = kSmcSuccess;
    bool           knownKey       = false;
    bool           isKeyEnum      = false;
    SmcWriteAction writeAction    = SmcWriteAction::None;
    uint8_t        writeChlsSoc   = 0u;
    uint8_t        writeChlsFlags = 0u;
    uint8_t        writeBsclVal   = 0u;
    SmcParam80     out{};
};

constexpr bool isValidClientType(uint32_t type)
{
    return type == kClientTypeLibSmc || type == kClientTypePowerd;
}

constexpr bool isValidStructSize(size_t inSize, size_t outSize)
{
    return inSize == outSize && (inSize == kStructSize80 || inSize == kStructSize168);
}

inline void formatFourCC(uint32_t fourcc, char out[5])
{
    for (int i = 0; i < 4; ++i) {
        const uint8_t ch = static_cast<uint8_t>((fourcc >> ((3 - i) * 8)) & 0xFFu);
        out[i] = (ch >= 0x20u && ch <= 0x7Eu) ? static_cast<char>(ch) : '?';
    }
    out[4] = '\0';
}

inline SmcCallPlan evaluateStructCall(const void *inBuf, size_t inSize,
                                      void *outBuf, size_t outSize,
                                      const SmcState &state, bool isAdmin)
{
    SmcCallPlan plan{};
    if (!inBuf || !outBuf || !isValidStructSize(inSize, outSize)) {
        plan.ioStatus = SmcIoStatus::BadArgument;
        return plan;
    }

    SmcParam80 in{};
    memcpy(&in, inBuf, sizeof(in));
    memset(outBuf, 0, outSize);

    plan.key = in.key;
    plan.cmd = in.data8;

    // 优先处理 GET_KEY_FROM_INDEX (cmd 8)，避免被 switch (in.key) 拦截；
    // 返回 0xb8 让 libSMC / PLSMCMetricsAgent::getAllKeys() 立即结束枚举。
    if (in.data8 == kCmdGetKeyFromIndex) {
        plan.out.key      = 0u;
        plan.out.data8    = in.data8;
        plan.out.result   = kSmcKeyIndexOutOfBounds;
        plan.smcResult    = kSmcKeyIndexOutOfBounds;
        plan.isKeyEnum    = true;
        plan.knownKey     = false;
        plan.ioStatus     = SmcIoStatus::Success;
        memcpy(outBuf, &plan.out, sizeof(plan.out));
        return plan;
    }

    plan.out.key    = in.key;
    plan.out.data8  = in.data8;
    plan.out.result = kSmcSuccess;
    plan.knownKey   = true;

    switch (in.key) {
        case kKeyChls:
            plan.out.dataSize       = 2u;
            plan.out.dataType       = kTypeHex;
            plan.out.dataAttributes = kAttrReadWrite;
            if (in.data8 == kCmdGetKeyInfo) {
                // Metadata already populated above.
            } else if (in.data8 == kCmdReadKey) {
                plan.out.bytes[0] = state.chlsSoc;
                plan.out.bytes[1] = state.chlsFlags;
            } else if (in.data8 == kCmdWriteKey) {
                if (!isAdmin) {
                    plan.ioStatus = SmcIoStatus::NotPrivileged;
                } else if (in.dataSize != 2u) {
                    plan.ioStatus = SmcIoStatus::BadArgument;
                } else {
                    plan.writeAction    = SmcWriteAction::WriteChls;
                    plan.writeChlsSoc   = in.bytes[0];
                    plan.writeChlsFlags = in.bytes[1];
                }
            } else {
                plan.ioStatus = SmcIoStatus::Unsupported;
            }
            break;

        case kKeyBsec:
            plan.out.dataSize       = 1u;
            plan.out.dataType       = kTypeUi8;
            plan.out.dataAttributes = kAttrRead;
            if (in.data8 == kCmdGetKeyInfo) {
                // Metadata only.
            } else if (in.data8 == kCmdReadKey) {
                plan.out.bytes[0] = 1u;
            } else if (in.data8 == kCmdWriteKey) {
                plan.ioStatus = SmcIoStatus::NotWritable;
            } else {
                plan.ioStatus = SmcIoStatus::Unsupported;
            }
            break;

        case kKeyBscl:
            plan.out.dataSize       = 1u;
            plan.out.dataType       = kTypeUi8;
            plan.out.dataAttributes = kAttrReadWrite;
            if (in.data8 == kCmdGetKeyInfo) {
                // Metadata only.
            } else if (in.data8 == kCmdReadKey) {
                plan.out.bytes[0] = state.shipEnabled ? 1u : 0u;
            } else if (in.data8 == kCmdWriteKey) {
                if (!isAdmin) {
                    plan.ioStatus = SmcIoStatus::NotPrivileged;
                } else if (in.dataSize != 1u) {
                    plan.ioStatus = SmcIoStatus::BadArgument;
                } else {
                    plan.writeAction  = SmcWriteAction::WriteBscl;
                    plan.writeBsclVal = in.bytes[0];
                }
            } else {
                plan.ioStatus = SmcIoStatus::Unsupported;
            }
            break;

        case kKeyBsei:
            plan.out.dataSize       = 1u;
            plan.out.dataType       = kTypeUi8;
            plan.out.dataAttributes = kAttrRead;
            if (in.data8 == kCmdGetKeyInfo) {
                // Metadata only.
            } else if (in.data8 == kCmdReadKey) {
                plan.out.bytes[0] = state.shipEnabled ? (state.shipHeld ? 2u : 1u) : 0u;
            } else if (in.data8 == kCmdWriteKey) {
                plan.ioStatus = SmcIoStatus::NotWritable;
            } else {
                plan.ioStatus = SmcIoStatus::Unsupported;
            }
            break;

        default:
            plan.knownKey   = false;
            plan.out.result = kSmcKeyNotFound;
            break;
    }

    plan.smcResult = plan.out.result;
    if (plan.ioStatus == SmcIoStatus::Success && plan.writeAction == SmcWriteAction::None)
        memcpy(outBuf, &plan.out, sizeof(plan.out));

    return plan;
}

} // namespace x1e_smc
