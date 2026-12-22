/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4Tlmm.h: Yoga Slim 7x (X1E80100) USB4 侧带引脚（SBRX/SBTX）TLMM 控制（纯 C++17，无内核依赖）。
 *
 * 引脚与 mux 编号依据本机 Linux 7.3.8 pinctrl-x1e80100.ko.zst 实测解析
 * （research/2026-12-19-usb4-r1/spec-r1.md § 1）。
 * TLMM 基址: 0x0F100000，每引脚步长 0x1000，CTL=+0x0，IN_OUT=+0x4。
 */
#pragma once

#include <stdint.h>

namespace x1e_usb4 {

static constexpr uint64_t kTlmmPhys = 0x0F100000ULL;
static constexpr uint32_t kTlmmSize = 0x00100000u;

// Qualcomm MSM TLMM CFG 位域
static constexpr uint32_t kTlmmPullNone = 0u;
static constexpr uint32_t kTlmmPullDown = 1u;
static constexpr uint32_t kTlmmPullKeep = 2u;
static constexpr uint32_t kTlmmPullUp   = 3u;
static constexpr uint32_t kTlmmPullMask = 0x3u;

static constexpr uint32_t kTlmmFuncShift = 2u;
static constexpr uint32_t kTlmmFuncMask  = 0xFu << kTlmmFuncShift;

static constexpr uint32_t kTlmmDrvShift = 6u;
static constexpr uint32_t kTlmmDrvMask  = 0x7u << kTlmmDrvShift;
static constexpr uint32_t kTlmmDrv10mA  = 4u; // (10 / 2) - 1 = 4

static constexpr uint32_t kTlmmOeBit    = 1u << 9;
static constexpr uint32_t kTlmmOutBit   = 1u << 1;

struct SidebandPins {
    uint16_t rx;
    uint16_t txa;
    uint16_t txb;
    uint8_t  rxFunc;
    uint8_t  txFunc;
};

static constexpr SidebandPins kSidebandPins[3] = {
    { 163u, 164u, 165u, 1u, 1u }, // Port 0: usb0_sbrx/usb0_sbtx
    { 172u, 173u, 174u, 1u, 1u }, // Port 1: usb1_sbrx/usb1_sbtx
    { 181u, 182u, 183u, 1u, 1u }, // Port 2: usb2_sbrx/usb2_sbtx
};

enum class SbPinStep : uint8_t {
    RxPrepare,
    TxbPrepare,
    TxaPrepare,
    RxActive,
    TxbActive,
    TxaActive,
    Safe,
};

// Bus 需提供 uint32_t tlmmRd(uint32_t off) 与 void tlmmWr(uint32_t off, uint32_t val)
template <class Bus>
inline void applySidebandPin(Bus &bus, uint32_t port, SbPinStep step)
{
    if (port >= 3u) return; // 仅允许 Port 0/1/2（由调用方按 x1e-usb4 掩码隔离）
    const SidebandPins &p = kSidebandPins[port];
    auto setCfg = [&](uint16_t pin, uint32_t mask, uint32_t val) {
        const uint32_t off = uint32_t(pin) * 0x1000u;
        const uint32_t cur = bus.tlmmRd(off);
        bus.tlmmWr(off, (cur & ~mask) | (val & mask));
    };
    auto setOut = [&](uint16_t pin, bool high) {
        const uint32_t off = uint32_t(pin) * 0x1000u + 0x4u;
        const uint32_t cur = bus.tlmmRd(off);
        bus.tlmmWr(off, high ? (cur | kTlmmOutBit) : (cur & ~kTlmmOutBit));
    };

    switch (step) {
    case SbPinStep::RxPrepare:
        // gpio163/181: func=gpio(0), pull-down, output-disable
        setCfg(p.rx, kTlmmFuncMask | kTlmmPullMask | kTlmmOeBit,
               (0u << kTlmmFuncShift) | kTlmmPullDown);
        break;
    case SbPinStep::TxbPrepare:
        // gpio165/183: drive-strength=10mA, output-high (func=gpio 保证输出生效)
        setOut(p.txb, true);
        setCfg(p.txb, kTlmmFuncMask | kTlmmDrvMask | kTlmmOeBit,
               (0u << kTlmmFuncShift) | (kTlmmDrv10mA << kTlmmDrvShift) | kTlmmOeBit);
        break;
    case SbPinStep::TxaPrepare:
        // gpio164/182: func=gpio(0), drive-strength=10mA, pull-down, output-low
        setOut(p.txa, false);
        setCfg(p.txa, kTlmmFuncMask | kTlmmPullMask | kTlmmDrvMask | kTlmmOeBit,
               (0u << kTlmmFuncShift) | kTlmmPullDown | (kTlmmDrv10mA << kTlmmDrvShift) | kTlmmOeBit);
        break;
    case SbPinStep::RxActive:
        // gpio163/181: func=usbN_sbrx(1), bias-disable, output-disable
        setCfg(p.rx, kTlmmFuncMask | kTlmmPullMask | kTlmmOeBit,
               (uint32_t(p.rxFunc) << kTlmmFuncShift) | kTlmmPullNone);
        break;
    case SbPinStep::TxbActive:
        // gpio165/183: func=usbN_sbtx(1), drive-strength=10mA
        setCfg(p.txb, kTlmmFuncMask | kTlmmDrvMask,
               (uint32_t(p.txFunc) << kTlmmFuncShift) | (kTlmmDrv10mA << kTlmmDrvShift));
        break;
    case SbPinStep::TxaActive:
        // gpio164/182: func=usbN_sbtx(1), drive-strength=10mA, pull-up, output-disable
        setCfg(p.txa, kTlmmFuncMask | kTlmmPullMask | kTlmmDrvMask | kTlmmOeBit,
               (uint32_t(p.txFunc) << kTlmmFuncShift) | kTlmmPullUp | (kTlmmDrv10mA << kTlmmDrvShift));
        break;
    case SbPinStep::Safe:
        setCfg(p.rx, kTlmmFuncMask | kTlmmPullMask | kTlmmOeBit,
               (0u << kTlmmFuncShift) | kTlmmPullDown);
        setCfg(p.txa, kTlmmFuncMask | kTlmmPullMask | kTlmmOeBit,
               (0u << kTlmmFuncShift) | kTlmmPullDown);
        setCfg(p.txb, kTlmmFuncMask | kTlmmPullMask | kTlmmOeBit,
               (0u << kTlmmFuncShift) | kTlmmPullDown);
        break;
    }
}

struct SidebandSnapshot {
    bool     valid = false;
    uint32_t cfg[3] = {};
    uint32_t out[3] = {};
};

// The same pins carry nothing for USB4 once it is gone, so they go back to the pulls and drivers the firmware chose.
template <class Bus>
inline void saveSidebandPins(Bus &bus, uint32_t port, SidebandSnapshot &snap)
{
    if (port >= 3u || snap.valid) return;
    const SidebandPins &p = kSidebandPins[port];
    const uint16_t pins[3] = {p.rx, p.txa, p.txb};
    for (uint32_t i = 0; i < 3u; ++i) {
        snap.cfg[i] = bus.tlmmRd(uint32_t(pins[i]) * 0x1000u);
        snap.out[i] = bus.tlmmRd(uint32_t(pins[i]) * 0x1000u + 0x4u);
        if (snap.cfg[i] == 0xFFFFFFFFu) return;
    }
    snap.valid = true;
}

template <class Bus>
inline void restoreSidebandPins(Bus &bus, uint32_t port, SidebandSnapshot &snap)
{
    if (port >= 3u || !snap.valid) return;
    const SidebandPins &p = kSidebandPins[port];
    const uint16_t pins[3] = {p.rx, p.txa, p.txb};
    for (uint32_t i = 0; i < 3u; ++i) {
        const uint32_t off = uint32_t(pins[i]) * 0x1000u;
        bus.tlmmWr(off + 0x4u, (bus.tlmmRd(off + 0x4u) & ~kTlmmOutBit) | (snap.out[i] & kTlmmOutBit));
        bus.tlmmWr(off, snap.cfg[i]);
    }
    snap.valid = false;
}

} // namespace x1e_usb4
