// SPDX-License-Identifier: MIT
// Clean-room Lenovo Yoga Slim 7x (83ED) IT8987 EC helper over Qualcomm GENI I2C5
// (0x00B94000, addr 0x76).
//
// Register protocol verified against Yoga Slim 7x ACPI DSDT and mainline Linux
// qcom-hamoa-ec specification:
//   - 0x22 (2B wr + 3B rd):  Fan RPM { 0x22, fan_id(1|2) } -> { len=2, rpm_lo, rpm_hi }
//   - 0x23 (1B write):       EC_MODERN_STANDBY_CMD -> 0x00=EXIT, 0x01=ENTER,
//                            0x04=DISPLAY_ON (restore keyboard backlight PWM state)
//   - 0x30 (6B block write): EC_FAN_DBG_CONTROL_CMD -> { 0x30, fan_id(1|2), 0x04,
//                            mode, rpm_lo, rpm_hi, pwm }; mode=0x00 restores EC AUTO LUT.
//
// SAFETY RED LINE:
//   TLMM GPIO 65 is the EC hardware reset line; toggling it bricks power-on until
//   the battery is physically disconnected. This header NEVER touches any TLMM GPIO.
//   All GENI I2C transactions use bounded microsecond polling (< 5 ms) and never
//   override the firmware cooling curve.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace x1e_yoga_ec {

static constexpr uint64_t kI2c5PhysBase          = 0x00B94000ULL;
static constexpr uint64_t kI2c5PhysSize          = 0x00004000ULL;
static constexpr uint8_t  kEcI2cAddr             = 0x76u;

static constexpr uint8_t  kRegFanSpeed           = 0x22u;
static constexpr uint8_t  kRegModernStandby      = 0x23u;
static constexpr uint8_t  kRegFanDbgControl      = 0x30u;

static constexpr uint8_t  kStandbyExit           = 0x00u;
static constexpr uint8_t  kStandbyEnter          = 0x01u;
static constexpr uint8_t  kStandbyDisplayOn      = 0x04u;

static constexpr uint8_t  kFanDbgModeOff         = 0x00u; // Return fan control to EC AUTO LUT
static constexpr uint8_t  kFanSpeedDataSize      = 4u;
static constexpr uint8_t  kMaxFanCnt             = 2u;

static constexpr uint32_t kGeniStatus            = 0x040u;
static constexpr uint32_t kSerMClkCfg            = 0x048u;
static constexpr uint32_t kGeniFwRev             = 0x068u;
static constexpr uint32_t kTxTransLen            = 0x26cu;
static constexpr uint32_t kRxTransLen            = 0x270u;
static constexpr uint32_t kMCmd0                 = 0x600u;
static constexpr uint32_t kMCmdCtrl              = 0x604u;
static constexpr uint32_t kMIrqStatus            = 0x610u;
static constexpr uint32_t kMIrqEn                = 0x614u;
static constexpr uint32_t kMIrqClear             = 0x618u;
static constexpr uint32_t kTxFifo                = 0x700u;
static constexpr uint32_t kRxFifo                = 0x780u;
static constexpr uint32_t kRxFifoStatus          = 0x804u;

static constexpr uint32_t kCmdActive             = (1u << 0);
static constexpr uint32_t kOpcodeWrite           = (1u << 27);
static constexpr uint32_t kOpcodeRead            = (2u << 27);
static constexpr uint32_t kStopStretch           = (1u << 2);
// Qualcomm GENI SE master register bits (M_CMD_CTRL bit 0 is reserved):
//   M_CMD_CTRL:   bit 1 = ABORT, bit 2 = CANCEL
//   M_IRQ_STATUS: bit 0=DONE, 1=OVERRUN, 2=ILLEGAL_CMD, 3=FAILURE, 4=CANCEL, 5=ABORT,
//                 9=GP0, 10=NACK(GP1), 12=BUS_PROTO(GP3), 13=ARB_LOST(GP4)
static constexpr uint32_t kIrqCmdDone            = (1u << 0);
static constexpr uint32_t kIrqOverrun            = (1u << 1);
static constexpr uint32_t kIrqIllegalCmd         = (1u << 2);
static constexpr uint32_t kIrqFailure            = (1u << 3);
static constexpr uint32_t kIrqCmdCancel          = (1u << 4);
static constexpr uint32_t kIrqCmdAbort           = (1u << 5);
static constexpr uint32_t kIrqGp0                = (1u << 9);
static constexpr uint32_t kIrqNack               = (1u << 10);
static constexpr uint32_t kIrqBusProto           = (1u << 12);
static constexpr uint32_t kIrqArbLost            = (1u << 13);
static constexpr uint32_t kIrqFifoErrMask        = (1u << 24) | (1u << 25) | (1u << 28) | (1u << 29);
static constexpr uint32_t kIrqErrMask            = kIrqOverrun | kIrqIllegalCmd | kIrqFailure |
                                                   kIrqGp0 | kIrqNack | kIrqBusProto |
                                                   kIrqArbLost | kIrqFifoErrMask;
static constexpr uint32_t kCtrlAbort             = (1u << 1);
static constexpr uint32_t kCtrlCancel            = (1u << 2);

static inline void mmioBarrier() {
#if defined(__aarch64__) && defined(KERNEL)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

#ifdef X1E_YOGA_EC_MOCK_MMIO
uint32_t mockRd32(volatile uint8_t *b, uint32_t off);
void mockWr32(volatile uint8_t *b, uint32_t off, uint32_t v);
static inline uint32_t rd32(volatile uint8_t *b, uint32_t off) {
    return mockRd32(b, off);
}
static inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v) {
    mockWr32(b, off, v);
}
#else
static inline uint32_t rd32(volatile uint8_t *b, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(b + off);
}
static inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(b + off) = v;
    mmioBarrier();
}
#endif

static inline void drainRxFifo(volatile uint8_t *b) {
    if (!b) return;
    for (uint32_t pops = 0u; pops < 32u; ) {
        const uint32_t wc = rd32(b, kRxFifoStatus) & 0x01FFFFFFu;
        if (wc == 0u || wc > 32u)
            break;
        for (uint32_t i = 0u; i < wc && pops < 32u; ++i, ++pops)
            (void)rd32(b, kRxFifo);
    }
}

static inline void cancelCmd(volatile uint8_t *b, void (*delayUs)(uint32_t)) {
    if (rd32(b, kGeniStatus) & kCmdActive) {
        wr32(b, kMCmdCtrl, kCtrlCancel);
        for (int i = 0; i < 100; ++i) {
            if (rd32(b, kMIrqStatus) & (kIrqCmdCancel | kIrqCmdDone)) break;
            delayUs(20u);
        }
        wr32(b, kMIrqClear, 0xFFFFFFFFu);
        if (rd32(b, kGeniStatus) & kCmdActive) {
            wr32(b, kMCmdCtrl, kCtrlAbort);
            for (int i = 0; i < 100; ++i) {
                if (rd32(b, kMIrqStatus) & kIrqCmdAbort) break;
                delayUs(20u);
            }
            wr32(b, kMIrqClear, 0xFFFFFFFFu);
        }
    } else {
        wr32(b, kMIrqClear, 0xFFFFFFFFu);
    }
    drainRxFifo(b);
}

static inline int checkControllerReady(volatile uint8_t *b, void (*delayUs)(uint32_t),
                                       uint32_t *outFwRev = nullptr) {
    if (!b || !delayUs) return -1;
    const uint32_t fwRev = rd32(b, kGeniFwRev);
    if (outFwRev) *outFwRev = fwRev;
    if (fwRev == 0u || fwRev == 0xFFFFFFFFu)
        return -2; // controller not clocked/accessible
    if ((rd32(b, kSerMClkCfg) & 1u) == 0u)
        return -7; // serial clock gated off
    if (rd32(b, kGeniStatus) & kCmdActive) {
        cancelCmd(b, delayUs);
        if (rd32(b, kGeniStatus) & kCmdActive)
            return -3; // bus stuck active
    }
    drainRxFifo(b);
    return 0;
}

static inline int i2cWriteRaw(volatile uint8_t *b, void (*delayUs)(uint32_t),
                              const uint8_t *tx, size_t txLen, bool stretch,
                              uint32_t *outIrqSt = nullptr) {
    if (outIrqSt) *outIrqSt = 0u;
    if (!b || !delayUs || !tx || txLen == 0u || txLen > 8u) return -1;
    for (int attempt = 0; attempt < 2; ++attempt) {
        wr32(b, kMIrqClear, 0xFFFFFFFFu);
        wr32(b, kTxTransLen, static_cast<uint32_t>(txLen));
        const uint32_t cmdW = kOpcodeWrite | (static_cast<uint32_t>(kEcI2cAddr) << 9) |
                              (stretch ? kStopStretch : 0u);
        wr32(b, kMCmd0, cmdW);

        for (size_t off = 0u; off < txLen; off += 4u) {
            uint32_t w = 0u;
            for (size_t j = 0u; j < 4u && (off + j) < txLen; ++j)
                w |= static_cast<uint32_t>(tx[off + j]) << (8u * j);
            wr32(b, kTxFifo, w);
        }

        uint32_t st = 0u;
        for (int i = 0; i < 200; ++i) { // <= 5 ms bounded wait
            st = rd32(b, kMIrqStatus);
            if (st & (kIrqCmdDone | kIrqErrMask)) break;
            delayUs(25u);
        }
        if (outIrqSt) *outIrqSt = st;
        wr32(b, kMIrqClear, st);
        if ((st & kIrqCmdDone) && !(st & kIrqErrMask))
            return 0;
        cancelCmd(b, delayUs);
        // On battery mode, IT8987 EC may momentarily NACK one SMBus wake cycle;
        // retry once after 250 us ONLY on a clean NACK (never on timeout/BUS_PROTO/ARB_LOST).
        const bool cleanNack = ((st & kIrqNack) != 0u) &&
                               ((st & (kIrqErrMask & ~kIrqNack)) == 0u);
        if (attempt == 0 && cleanNack) {
            delayUs(250u);
            continue;
        }
        return -4;
    }
    return -4;
}

static inline int smbusWriteByte(volatile uint8_t *b, void (*delayUs)(uint32_t),
                                 uint8_t reg, uint8_t val,
                                 uint32_t *outIrqSt = nullptr) {
    if (outIrqSt) *outIrqSt = 0u;
    int rc = checkControllerReady(b, delayUs);
    if (rc != 0) return rc;
    const uint8_t tx[2] = { reg, val };
    return i2cWriteRaw(b, delayUs, tx, sizeof(tx), false, outIrqSt);
}

// Encode the 7-byte GENI I2C payload for EC_FAN_DBG_CONTROL_CMD (0x30):
//   [0x30, fan_id(1|2), 0x04, mode, rpm_lo, rpm_hi, pwm]
static inline size_t encodeFanDbgFrame(uint8_t fanId, uint8_t mode, uint16_t rpm, uint8_t pwm,
                                       uint8_t out[7]) {
    out[0] = kRegFanDbgControl;
    out[1] = fanId;
    out[2] = kFanSpeedDataSize;
    out[3] = mode;
    out[4] = static_cast<uint8_t>(rpm & 0xFFu);
    out[5] = static_cast<uint8_t>((rpm >> 8) & 0xFFu);
    out[6] = pwm;
    return 7u;
}

static inline int setFanDebugAuto(volatile uint8_t *b, void (*delayUs)(uint32_t),
                                  uint8_t fanId, uint32_t *outIrqSt = nullptr) {
    if (outIrqSt) *outIrqSt = 0u;
    if (fanId < 1u || fanId > kMaxFanCnt) return -1;
    int rc = checkControllerReady(b, delayUs);
    if (rc != 0) return rc;
    uint8_t tx[7];
    encodeFanDbgFrame(fanId, kFanDbgModeOff, 0u, 0u, tx);
    return i2cWriteRaw(b, delayUs, tx, sizeof(tx), false, outIrqSt);
}

static inline int setModernStandby(volatile uint8_t *b, void (*delayUs)(uint32_t), bool enter) {
    return smbusWriteByte(b, delayUs, kRegModernStandby, enter ? kStandbyEnter : kStandbyExit);
}

static inline int setDisplayState(volatile uint8_t *b, void (*delayUs)(uint32_t), bool displayOn) {
    return smbusWriteByte(b, delayUs, kRegModernStandby, displayOn ? kStandbyDisplayOn : 0x03u);
}

struct AutoResetReport {
    int standbyRc = -1;
    int displayRc = 0;
    int fanRc[kMaxFanCnt] = { -1, -1 };

    int firstFanErr() const {
        for (uint8_t i = 0u; i < kMaxFanCnt; ++i) {
            if (fanRc[i] != 0) return fanRc[i];
        }
        return 0;
    }

    int overallRc() const {
        const int f = firstFanErr();
        if (f != 0) return f;
        if (standbyRc != 0) return standbyRc;
        return displayRc;
    }
};

// Unconditional boot reset: IT8987 EC runs on an always-on rail and latches 0x30 manual
// PWM and 0x23 standby/display-off across warm reboots and panics. Always exit standby
// (0x23=0x00), restore display-on (0x23=0x04), and return both fans (0x30 mode=0x00) to
// EC AUTO regardless of boot-args. Best-effort: executes every step even if an earlier one fails.
static inline AutoResetReport resetBootAuto(volatile uint8_t *b, void (*delayUs)(uint32_t)) {
    AutoResetReport r{};
    r.standbyRc = setModernStandby(b, delayUs, false);
    r.displayRc = setDisplayState(b, delayUs, true);
    for (uint8_t fid = 1u; fid <= kMaxFanCnt; ++fid)
        r.fanRc[fid - 1u] = setFanDebugAuto(b, delayUs, fid);
    return r;
}

// Shutdown / restart / panic lock-free EC auto-fan reset: hands both fans back to EC AUTO
// (0x30 mode=0x00) and exits modern standby (0x23=0x00). Best-effort across all steps.
static inline AutoResetReport resetHaltAuto(volatile uint8_t *b, void (*delayUs)(uint32_t)) {
    AutoResetReport r{};
    r.displayRc = 0;
    for (uint8_t fid = 1u; fid <= kMaxFanCnt; ++fid)
        r.fanRc[fid - 1u] = setFanDebugAuto(b, delayUs, fid);
    r.standbyRc = setModernStandby(b, delayUs, false);
    return r;
}

struct FanResult {
    int rc;           // 0 = OK, negative = error
    uint32_t rpm;
    uint32_t fwRev;
    uint32_t irqSt;
    uint8_t  reply[4];
};

static inline FanResult readFanRpm(volatile uint8_t *b, void (*delayUs)(uint32_t)) {
    FanResult r = { -1, 0, 0, 0, {} };
    const int readyRc = checkControllerReady(b, delayUs, &r.fwRev);
    if (readyRc != 0) {
        r.rc = readyRc;
        return r;
    }

    // 1. Write { 0x22, 0x01 } with STOP_STRETCH
    const uint8_t tx[2] = { kRegFanSpeed, 0x01u };
    const int wrc = i2cWriteRaw(b, delayUs, tx, sizeof(tx), true, &r.irqSt);
    if (wrc != 0) {
        r.rc = wrc;
        return r;
    }

    // 2. Read 3 bytes { len=2, rpm_lo, rpm_hi }
    wr32(b, kMIrqClear, 0xFFFFFFFFu);
    wr32(b, kRxTransLen, 3u);
    const uint32_t cmdR = kOpcodeRead | (static_cast<uint32_t>(kEcI2cAddr) << 9);
    wr32(b, kMCmd0, cmdR);

    uint32_t st = 0u;
    for (int i = 0; i < 200; ++i) {
        st = rd32(b, kMIrqStatus);
        if (st & (kIrqCmdDone | kIrqErrMask)) break;
        delayUs(25u);
    }
    r.irqSt = st;
    if (!(st & kIrqCmdDone) || (st & kIrqErrMask)) {
        wr32(b, kMIrqClear, st);
        cancelCmd(b, delayUs);
        r.rc = -5;
        return r;
    }

    const uint32_t rxWords = rd32(b, kRxFifoStatus) & 0x1FFFFFFu;
    const uint32_t w0 = (rxWords > 0u) ? rd32(b, kRxFifo) : 0u;
    wr32(b, kMIrqClear, st);

    r.reply[0] = static_cast<uint8_t>(w0 & 0xFFu);
    r.reply[1] = static_cast<uint8_t>((w0 >> 8) & 0xFFu);
    r.reply[2] = static_cast<uint8_t>((w0 >> 16) & 0xFFu);
    r.reply[3] = static_cast<uint8_t>((w0 >> 24) & 0xFFu);
    if (r.reply[0] != 2u) {
        r.rc = -6;
        return r;
    }
    r.rpm = static_cast<uint32_t>(r.reply[1]) | (static_cast<uint32_t>(r.reply[2]) << 8);
    r.rc = 0;
    return r;
}

} // namespace x1e_yoga_ec
