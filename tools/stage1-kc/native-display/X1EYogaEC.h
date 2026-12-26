// SPDX-License-Identifier: MIT
// Clean-room Lenovo Yoga Slim 7x (83ED) EC Fan RPM reader over Qualcomm GENI I2C5 (0x00B94000, addr 0x76).
// Protocol verified from Yoga Slim 7x ACPI DSDT & Linux yoga_slim7x_fan:
//   Write { 0x22, 0x01 } with repeated-start (STOP_STRETCH), Read 3 bytes { 0x02, rpm_lo, rpm_hi }.
// Suspend reports follow the values documented for the same EC on the linux-kernel list (2024-09, lenovo-yoga-slim7x):
//   Write { 0x23, event }. The EC then runs the power LED and the keyboard backlight.
// Bounded microsecond polling only; never modifies clocks, GPIOs, or firmware cooling curves.
#pragma once

#include <stdint.h>
#include <stddef.h>

namespace x1e_yoga_ec {

static constexpr uint64_t kI2c5PhysBase     = 0x00B94000ULL;
static constexpr uint64_t kI2c5PhysSize     = 0x00004000ULL;
static constexpr uint8_t  kEcI2cAddr        = 0x76u;

static constexpr uint32_t kGeniStatus       = 0x040u;
static constexpr uint32_t kGeniFwRev        = 0x068u;
static constexpr uint32_t kTxTransLen       = 0x26cu;
static constexpr uint32_t kRxTransLen       = 0x270u;
static constexpr uint32_t kMCmd0            = 0x600u;
static constexpr uint32_t kMCmdCtrl         = 0x604u;
static constexpr uint32_t kMIrqStatus       = 0x610u;
static constexpr uint32_t kMIrqEn           = 0x614u;
static constexpr uint32_t kMIrqClear        = 0x618u;
static constexpr uint32_t kTxFifo           = 0x700u;
static constexpr uint32_t kRxFifo           = 0x780u;
static constexpr uint32_t kRxFifoStatus     = 0x804u;

static constexpr uint32_t kCmdActive        = (1u << 0);
static constexpr uint32_t kOpcodeWrite      = (1u << 27);
static constexpr uint32_t kOpcodeRead       = (2u << 27);
static constexpr uint32_t kStopStretch      = (1u << 2);
static constexpr uint32_t kIrqCmdDone       = (1u << 0);
static constexpr uint32_t kIrqCmdCancel     = (1u << 11);
static constexpr uint32_t kIrqCmdAbort      = (1u << 12);
static constexpr uint32_t kIrqNack          = (1u << 10);
static constexpr uint32_t kIrqBusProto      = (1u << 13);
static constexpr uint32_t kIrqArbLost       = (1u << 14);
static constexpr uint32_t kIrqErrMask       = kIrqNack | kIrqBusProto | kIrqArbLost;
static constexpr uint32_t kCtrlCancel       = (1u << 0);
static constexpr uint32_t kCtrlAbort        = (1u << 1);

#ifndef X1E_YOGA_EC_TEST_IO // the host test supplies a simulated controller
static inline uint32_t rd32(volatile uint8_t *b, uint32_t off) {
    return *reinterpret_cast<volatile uint32_t *>(b + off);
}
static inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v) {
    *reinterpret_cast<volatile uint32_t *>(b + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

static inline void cancelCmd(volatile uint8_t *b, void (*delayUs)(uint32_t)) {
    wr32(b, kMCmdCtrl, kCtrlCancel);
    for (int i = 0; i < 100; ++i) {
        if (rd32(b, kMIrqStatus) & kIrqCmdCancel) break;
        delayUs(20);
    }
    wr32(b, kMIrqClear, 0xFFFFFFFFu);
    if (rd32(b, kGeniStatus) & kCmdActive) {
        wr32(b, kMCmdCtrl, kCtrlAbort);
        for (int i = 0; i < 100; ++i) {
            if (rd32(b, kMIrqStatus) & kIrqCmdAbort) break;
            delayUs(20);
        }
        wr32(b, kMIrqClear, 0xFFFFFFFFu);
    }
}

// 0 = ready for a new command, negative = the error readFanRpm() and notify() report.
static inline int prepare(volatile uint8_t *b, void (*delayUs)(uint32_t), uint32_t &fwRev) {
    fwRev = rd32(b, kGeniFwRev);
    if (fwRev == 0u || fwRev == 0xFFFFFFFFu) return -2; // controller not clocked/accessible
    if (rd32(b, kGeniStatus) & kCmdActive) {
        cancelCmd(b, delayUs);
        if (rd32(b, kGeniStatus) & kCmdActive) return -3; // bus stuck active
    }
    return 0;
}

// Waits up to 5 ms for the running command and returns the final interrupt status.
static inline uint32_t waitCmd(volatile uint8_t *b, void (*delayUs)(uint32_t)) {
    uint32_t st = 0;
    for (int i = 0; i < 200; ++i) {
        st = rd32(b, kMIrqStatus);
        if (st & (kIrqCmdDone | kIrqErrMask)) break;
        delayUs(25);
    }
    return st;
}

static inline bool cmdOk(uint32_t st) {
    return (st & kIrqCmdDone) && !(st & kIrqErrMask);
}

static constexpr uint8_t kRegSuspend = 0x23u;
enum class Event : uint8_t { SuspendExit = 0x00u, SuspendEnter = 0x01u, ScreenOff = 0x03u, ScreenOn = 0x04u };

static inline int notify(volatile uint8_t *b, void (*delayUs)(uint32_t), Event event) {
    if (!b) return -1;
    uint32_t fwRev = 0;
    if (const int rc = prepare(b, delayUs, fwRev)) return rc;
    wr32(b, kMIrqClear, 0xFFFFFFFFu);
    wr32(b, kTxTransLen, 2u);
    wr32(b, kMCmd0, kOpcodeWrite | ((uint32_t)kEcI2cAddr << 9));
    wr32(b, kTxFifo, (uint32_t)kRegSuspend | ((uint32_t)event << 8));
    const uint32_t st = waitCmd(b, delayUs);
    wr32(b, kMIrqClear, st);
    if (cmdOk(st)) return 0;
    cancelCmd(b, delayUs);
    return -4;
}

// The order the Linux driver uses: screen off before suspend, suspend exit before screen on. Returns the first error; the
// second report is sent either way so that a lost first one cannot leave the EC in suspend.
static inline int notifySleep(volatile uint8_t *b, void (*delayUs)(uint32_t), bool sleep) {
    const int first = notify(b, delayUs, sleep ? Event::ScreenOff : Event::SuspendExit);
    const int second = notify(b, delayUs, sleep ? Event::SuspendEnter : Event::ScreenOn);
    return first ? first : second;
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
    if (!b) return r;

    if (const int rc = prepare(b, delayUs, r.fwRev)) {
        r.rc = rc;
        return r;
    }

    // 1. Write { 0x22, 0x01 } with STOP_STRETCH
    wr32(b, kMIrqClear, 0xFFFFFFFFu);
    wr32(b, kTxTransLen, 2u);
    uint32_t cmdW = kOpcodeWrite | ((uint32_t)kEcI2cAddr << 9) | kStopStretch;
    wr32(b, kMCmd0, cmdW);
    wr32(b, kTxFifo, 0x00000122u); // LE bytes: 0x22, 0x01

    uint32_t st = waitCmd(b, delayUs);
    r.irqSt = st;
    wr32(b, kMIrqClear, st);
    if (!cmdOk(st)) {
        cancelCmd(b, delayUs);
        r.rc = -4;
        return r;
    }

    // 2. Read 3 bytes { len=2, rpm_lo, rpm_hi }
    wr32(b, kMIrqClear, 0xFFFFFFFFu);
    wr32(b, kRxTransLen, 3u);
    uint32_t cmdR = kOpcodeRead | ((uint32_t)kEcI2cAddr << 9);
    wr32(b, kMCmd0, cmdR);

    st = waitCmd(b, delayUs);
    r.irqSt = st;
    if (!cmdOk(st)) {
        wr32(b, kMIrqClear, st);
        cancelCmd(b, delayUs);
        r.rc = -5;
        return r;
    }

    uint32_t rxWords = rd32(b, kRxFifoStatus) & 0x1FFFFFFu;
    uint32_t w0 = (rxWords > 0u) ? rd32(b, kRxFifo) : 0u;
    wr32(b, kMIrqClear, st);

    r.reply[0] = (uint8_t)(w0 & 0xFFu);
    r.reply[1] = (uint8_t)((w0 >> 8) & 0xFFu);
    r.reply[2] = (uint8_t)((w0 >> 16) & 0xFFu);
    r.reply[3] = (uint8_t)((w0 >> 24) & 0xFFu);
    if (r.reply[0] != 2u) {
        r.rc = -6;
        return r;
    }
    r.rpm = (uint32_t)r.reply[1] | ((uint32_t)r.reply[2] << 8);
    r.rc = 0;
    return r;
}

} // namespace x1e_yoga_ec
