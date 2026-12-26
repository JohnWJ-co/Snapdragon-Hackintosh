/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4Retimer.h: Yoga Slim 7x (X1E80100) PS8830 Retimer USB4 模式切换（GENI I2C FIFO）。
 * 纯 C++17，无内核头依赖，可宿主机 ASan/UBSan 单测。
 *
 * 寄存器偏移与位域依据本机已实机验证的 tools/stage1-kc/native-display/X1ETypecDp.h
 * （Port 0: GENI I2C4 @ 0x00B8C000, Port 2: GENI I2C2 @ 0x00B84000, addr 0x08）。
 */
#pragma once

#include <stdint.h>

namespace x1e_usb4 {

static constexpr uint8_t  kPs8830Addr        = 0x08u;
static constexpr uint32_t kGeniI2cSize       = 0x4000u;

static constexpr uint32_t kGeniStatusOff     = 0x040u;
static constexpr uint32_t kGeniFwRevRoOff    = 0x068u;
static constexpr uint32_t kGeniDmaModeEnOff  = 0x258u;
static constexpr uint32_t kGeniTxTransLenOff = 0x26Cu;
static constexpr uint32_t kGeniRxTransLenOff = 0x270u;
static constexpr uint32_t kGeniMCmd0Off      = 0x600u;
static constexpr uint32_t kGeniMCmdCtrlOff   = 0x604u;
static constexpr uint32_t kGeniMIrqStatusOff = 0x610u;
static constexpr uint32_t kGeniMIrqEnOff     = 0x614u;
static constexpr uint32_t kGeniMIrqClearOff  = 0x618u;
static constexpr uint32_t kGeniTxFifoOff     = 0x700u;
static constexpr uint32_t kGeniRxFifoOff     = 0x780u;
static constexpr uint32_t kGeniRxFifoStatOff = 0x804u;

template <class I2cBus>
inline int geniI2cWaitIdle(I2cBus &io, uint32_t maxPolls = 2000u)
{
    for (uint32_t t = 0; t < maxPolls; ++t) {
        if ((io.i2cRd(kGeniStatusOff) & 0x1u) == 0u) return 0;
        io.udelay(10u);
    }
    return -16;
}

template <class I2cBus>
inline void geniI2cAbort(I2cBus &io)
{
    io.i2cWr(kGeniMIrqClearOff, 0xFFFFFFFFu);
    io.i2cWr(kGeniMCmdCtrlOff, 1u << 2); // CANCEL
    for (uint32_t t = 0; t < 200u; ++t) {
        if (io.i2cRd(kGeniMIrqStatusOff) & (1u << 4)) break;
        io.udelay(10u);
    }
    if (io.i2cRd(kGeniStatusOff) & 0x1u) {
        io.i2cWr(kGeniMCmdCtrlOff, 1u << 1); // ABORT
        for (uint32_t t = 0; t < 200u; ++t) {
            if (io.i2cRd(kGeniMIrqStatusOff) & (1u << 5)) break;
            io.udelay(10u);
        }
    }
    io.i2cWr(kGeniMIrqClearOff, 0xFFFFFFFFu);
}

template <class I2cBus>
inline int geniI2cXfer(I2cBus &io, uint8_t addr,
                       const uint8_t *tx, uint32_t txLen,
                       uint8_t *rx, uint32_t rxLen)
{
    if (addr > 0x7Fu) return -22;
    if ((txLen > 0u && (!tx || txLen > 16u)) || (rxLen > 0u && (!rx || rxLen > 16u))) return -22;
    if (txLen == 0u && rxLen == 0u) return -22;

    const uint32_t proto = (io.i2cRd(kGeniFwRevRoOff) >> 8) & 0xFFu;
    if (proto != 3u) return -19; // 非 I2C 固件
    if (io.i2cRd(kGeniDmaModeEnOff) & 1u) return -95; // 需 FIFO 模式
    if (geniI2cWaitIdle(io, 2000u) != 0) return -16;

    const uint32_t savedEn = io.i2cRd(kGeniMIrqEnOff);
    io.i2cWr(kGeniMIrqEnOff, 0u);
    io.i2cWr(kGeniMIrqClearOff, 0xFFFFFFFFu);

    constexpr uint32_t kErrMask = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 9) |
                                  (1u << 10) | (1u << 12) | (1u << 13) | (0x33u << 24);
    int rc = 0;

    if (txLen > 0u) {
        io.i2cWr(kGeniTxTransLenOff, txLen);
        const uint32_t cmd = (1u << 27) | (uint32_t(addr) << 9) | ((rxLen > 0u) ? (1u << 2) : 0u);
        io.i2cWr(kGeniMCmd0Off, cmd);
        for (uint32_t i = 0; i < txLen; i += 4u) {
            uint32_t w = 0u;
            for (uint32_t b = 0; b < 4u && (i + b) < txLen; ++b)
                w |= uint32_t(tx[i + b]) << (8u * b);
            io.i2cWr(kGeniTxFifoOff, w);
        }
        bool done = false;
        for (uint32_t t = 0; t < 1000u; ++t) {
            const uint32_t irq = io.i2cRd(kGeniMIrqStatusOff);
            if (irq & kErrMask) { rc = (irq & (1u << 10)) ? -6 : -5; break; }
            if (irq & 1u) { done = true; break; }
            io.udelay(10u);
        }
        if (rc == 0 && !done) rc = -110;
        io.i2cWr(kGeniMIrqClearOff, 0xFFFFFFFFu);
        if (rc != 0) {
            geniI2cAbort(io);
            io.i2cWr(kGeniMIrqEnOff, savedEn);
            return rc;
        }
    }

    if (rxLen > 0u) {
        io.i2cWr(kGeniRxTransLenOff, rxLen);
        io.i2cWr(kGeniMCmd0Off, (2u << 27) | (uint32_t(addr) << 9));
        uint32_t got = 0u;
        bool done = false;
        for (uint32_t t = 0; t < 1000u; ++t) {
            uint32_t wc = io.i2cRd(kGeniRxFifoStatOff) & 0x01FFFFFFu;
            while (wc > 0u && got < rxLen) {
                const uint32_t word = io.i2cRd(kGeniRxFifoOff);
                for (uint32_t b = 0; b < 4u && got < rxLen; ++b)
                    rx[got++] = uint8_t((word >> (8u * b)) & 0xFFu);
                --wc;
            }
            const uint32_t irq = io.i2cRd(kGeniMIrqStatusOff);
            if (irq & kErrMask) { rc = (irq & (1u << 10)) ? -6 : -5; break; }
            if ((irq & 1u) && got >= rxLen) { done = true; break; }
            io.udelay(10u);
        }
        if (rc == 0 && (!done || got < rxLen)) rc = -110;
        io.i2cWr(kGeniMIrqClearOff, 0xFFFFFFFFu);
        if (rc != 0) geniI2cAbort(io);
    }

    io.i2cWr(kGeniMIrqEnOff, savedEn);
    return rc;
}

template <class I2cBus>
inline int ps8830SetSafe(I2cBus &io, uint32_t settleUs = 50000u)
{
    // 安全逆序：先清 USB4/TBT 与 DP 状态位，最后撤下 CONNECTION_PRESENT
    constexpr uint8_t seq[3] = { 2u, 1u, 0u };
    for (uint8_t r : seq) {
        uint8_t pkt[2] = { r, 0x00u };
        const int rc = geniI2cXfer(io, kPs8830Addr, pkt, 2u, nullptr, 0u);
        if (rc != 0) return rc;
    }
    if (settleUs > 0u) io.udelay(settleUs);
    return 0;
}

// Thunderbolt 3 and USB4 have their own mode bit in register 2 (Linux ps883x.c). With the USB4 bit a Thunderbolt 3 device is seen
// over PD, but its lanes never leave CLd (measured with a Thunderbolt 3 NVMe enclosure).
template <class I2cBus>
inline int ps8830SwitchToUsb4(I2cBus &io, uint8_t orientation, bool activeRetimer, bool tbt3,
                              uint8_t outBefore[3], uint8_t outTarget[3], uint8_t outAfter[3],
                              bool forceReset = false)
{
    for (int i = 0; i < 3; ++i) { outBefore[i] = outTarget[i] = outAfter[i] = 0u; }
    outTarget[0] = uint8_t(1u | ((orientation & 1u) << 1) | ((activeRetimer ? 1u : 0u) << 2));
    outTarget[1] = 0x00u;
    outTarget[2] = tbt3 ? 0x01u : 0x80u;

    const uint8_t reg0 = 0x00u;
    int rc = geniI2cXfer(io, kPs8830Addr, &reg0, 1u, outBefore, 3u);
    if (rc != 0) return rc;

    const bool changed = (outBefore[0] != outTarget[0] ||
                          outBefore[1] != outTarget[1] ||
                          outBefore[2] != outTarget[2]);
    const bool wasConnected = (outBefore[0] & 0x01u) != 0u;
    const bool flipChanged  = wasConnected && ((outBefore[0] & 0x02u) != (outTarget[0] & 0x02u));
    const bool legacyActive = ((outBefore[0] & 0x20u) != 0u) || (outBefore[1] != 0u) ||
                              (wasConnected && outBefore[2] != outTarget[2]);
    const bool needCleanReset = forceReset || flipChanged || legacyActive;
    if (needCleanReset) {
        rc = ps8830SetSafe(io, 50000u);
        if (rc != 0) return rc;
    }

    // 无毛刺顺序：先就位 reg1/reg2 模式位，最后拉起 reg0 (CONNECTION_PRESENT + FLIP)
    constexpr uint8_t wrOrder[3] = { 1u, 2u, 0u };
    for (uint8_t r : wrOrder) {
        uint8_t pkt[2] = { r, outTarget[r] };
        rc = geniI2cXfer(io, kPs8830Addr, pkt, 2u, nullptr, 0u);
        if (rc != 0) return rc;
    }
    io.udelay((changed || needCleanReset) ? 200000u : 30000u);

    rc = geniI2cXfer(io, kPs8830Addr, &reg0, 1u, outAfter, 3u);
    if (rc != 0) return rc;
    if (outAfter[0] != outTarget[0] || outAfter[1] != outTarget[1] || outAfter[2] != outTarget[2])
        return -5;
    return 0;
}

} // namespace x1e_usb4
