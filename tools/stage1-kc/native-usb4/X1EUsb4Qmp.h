/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4Qmp.h: Yoga Slim 7x (X1E80100) QMP V6_N4 Combo PHY USB4 子 PHY 净室初始化（纯 C++17）。
 *
 * 偏移与寄存器表依据 research/2026-12-19-usb4-r1/spec-r1.md § 2 与本机 Linux 7.3.8
 * phy-qcom-qmp-combo.ko.zst 交叉核实。仅包含寄存器数据与时序逻辑，无 GPL 源码复制。
 */
#pragma once

#include <stdint.h>

namespace x1e_usb4 {

static constexpr uint64_t kQmpPort0Phys      = 0x00FD5000ULL;
static constexpr uint64_t kQmpPort1Phys      = 0x00FDA000ULL;
static constexpr uint64_t kQmpPort2Phys      = 0x00FDF000ULL;
static constexpr uint32_t kQmpSize           = 0x00004000u;
static constexpr uint64_t kUsb4DpAux0Phys    = 0x00FE4000ULL;
static constexpr uint32_t kUsb4DpAuxSize     = 0x00001000u;

// QMP V6_N4 子块偏移
static constexpr uint32_t kQmpComOff         = 0x0000u;
static constexpr uint32_t kQmpPcsAonOff      = 0x0100u;
static constexpr uint32_t kQmpTxaOff         = 0x0400u;
static constexpr uint32_t kQmpRxaOff         = 0x0600u;
static constexpr uint32_t kQmpTxbOff         = 0x0A00u;
static constexpr uint32_t kQmpRxbOff         = 0x0C00u;
static constexpr uint32_t kQmpUsb3PcsOff     = 0x1400u;
static constexpr uint32_t kQmpUsb4SerdesOff  = 0x3000u;
static constexpr uint32_t kQmpUsb4PcsOff     = 0x3400u;

// USB4 SerDes 诊断状态寄存器（QSERDES_V6_COM_*）
static constexpr uint32_t kQmpSerdesCmnStatus    = 0x1D0u;
static constexpr uint32_t kQmpSerdesCReadyStatus = 0x1F8u;

struct QmpPowerDiag {
    uint32_t pcsStatus    = 0;
    uint32_t cmnStatus    = 0;
    uint32_t cReadyStatus = 0;
    uint32_t comMode      = 0;
};

// COM 寄存器
static constexpr uint32_t kComPhyModeCtrl    = 0x000u;
static constexpr uint32_t kComSwReset        = 0x004u;
static constexpr uint32_t kComPowerDownCtrl  = 0x008u;
static constexpr uint32_t kComSwiCtrl        = 0x00Cu;
static constexpr uint32_t kComTypecCtrl      = 0x010u;
static constexpr uint32_t kComResetOvrdCtrl  = 0x01Cu;

static constexpr uint32_t kComModeUsb4       = 1u << 2;
static constexpr uint32_t kComModeDpTunClk   = 1u << 3;
static constexpr uint32_t kComSwResetBit     = 1u << 0;
static constexpr uint32_t kComSwPwrdnBit     = 1u << 0;
static constexpr uint32_t kComPortSelVal     = 1u << 0;
static constexpr uint32_t kComPortSelMux     = 1u << 1;

static constexpr uint32_t kComRstDp          = 1u << 0;
static constexpr uint32_t kComRstDpMux       = 1u << 1;
static constexpr uint32_t kComRstUsb3        = 1u << 2;
static constexpr uint32_t kComRstUsb3Mux     = 1u << 3;
static constexpr uint32_t kComRstUsb4        = 1u << 4;
static constexpr uint32_t kComRstUsb4Mux     = 1u << 5;

// PCS AON
static constexpr uint32_t kPcsAonUsb4Clamp   = 0x004u;
static constexpr uint32_t kClampEnBit        = 1u << 0;

// USB4 PCS 公共控制（qmp_v6_n4_usb3phy_regs_layout: SW_RESET=0x000, STATUS1=0x014, POWER_DOWN_CONTROL=0x040, START_CTRL=0x044）
static constexpr uint32_t kPcsSwReset        = 0x000u;
static constexpr uint32_t kPcsPowerDownCtrl  = 0x040u;
static constexpr uint32_t kPcsStatus1        = 0x014u;
static constexpr uint32_t kPcsStartCtrl      = 0x044u;
static constexpr uint32_t kPcsSerdesStart    = 1u << 0;
static constexpr uint32_t kPcsPcsStart       = 1u << 1;
static constexpr uint32_t kPcsPhyStatusBit   = 1u << 6;

// USB4 DP AUX (Port 0 = 0x00FE4000)
static constexpr uint32_t kAuxModeOff        = 0x01Cu;
static constexpr uint32_t kAuxCfg1Off        = 0x024u;
static constexpr uint32_t kAuxCfg1Val        = 0x04Eu;

// 板级 RX 均衡偏移（RX_MODE_RATE3_B4）
static constexpr uint32_t kRxEqOff           = 0x300u;

struct QmpRegVal {
    uint16_t off;
    uint8_t  val;
};

static constexpr QmpRegVal kUsb4SerdesTbl[] = {
    {0x0c0u, 0x01u}, {0x0ccu, 0x62u}, {0x0d0u, 0x02u}, {0x060u, 0xd9u}, {0x064u, 0x03u}, {0x000u, 0xb2u},
    {0x004u, 0x04u}, {0x0e8u, 0x0au}, {0x070u, 0x02u}, {0x010u, 0x02u}, {0x074u, 0x18u}, {0x014u, 0x18u},
    {0x078u, 0x36u}, {0x018u, 0x36u}, {0x110u, 0x1au}, {0x120u, 0x04u}, {0x124u, 0x04u}, {0x080u, 0x1au},
    {0x084u, 0x41u}, {0x020u, 0x24u}, {0x024u, 0x43u}, {0x088u, 0x82u}, {0x08cu, 0x00u}, {0x028u, 0x86u},
    {0x02cu, 0x00u}, {0x090u, 0x55u}, {0x094u, 0x55u}, {0x098u, 0x03u}, {0x030u, 0x00u}, {0x034u, 0xa7u},
    {0x038u, 0x04u}, {0x140u, 0x00u}, {0x0a8u, 0xbau}, {0x0acu, 0x00u}, {0x048u, 0x3cu}, {0x04cu, 0x00u},
    {0x03cu, 0x11u}, {0x09cu, 0x00u}, {0x07cu, 0x04u}, {0x01cu, 0x04u}, {0x174u, 0x76u}, {0x170u, 0xb0u},
    {0x0f4u, 0x7fu}, {0x0f8u, 0x7fu}, {0x0a0u, 0x1fu}, {0x040u, 0x1fu}, {0x100u, 0x17u}, {0x17cu, 0x0au},
    {0x188u, 0x05u}, {0x198u, 0x07u}, {0x1b8u, 0x0fu}, {0x148u, 0x00u}, {0x158u, 0x01u}, {0x0d8u, 0x60u},
    {0x0bcu, 0x0au},
};

static constexpr QmpRegVal kUsb4Tbt3SerdesOvrdTbl[] = {
    {0x0ccu, 0x15u}, {0x140u, 0x54u},
};

static constexpr QmpRegVal kUsb4TxTbl[] = {
    {0x078u, 0x05u}, {0x07cu, 0x50u}, {0x080u, 0x40u}, {0x030u, 0x1fu}, {0x034u, 0x0au}, {0x0e8u, 0x1fu},
    {0x0ecu, 0x1fu}, {0x0f0u, 0x1fu}, {0x0f4u, 0x1fu}, {0x0f8u, 0x1fu}, {0x0fcu, 0x1fu}, {0x120u, 0x03u},
};

static constexpr QmpRegVal kUsb4RxTbl[] = {
    {0x14cu, 0x04u}, {0x154u, 0x0eu}, {0x148u, 0x00u}, {0x2d4u, 0xd3u}, {0x2d8u, 0xeeu}, {0x2dcu, 0x58u},
    {0x2e4u, 0x24u}, {0x2f0u, 0xbfu}, {0x2f4u, 0x7fu}, {0x2f8u, 0xa2u}, {0x2fcu, 0xddu}, {0x300u, 0x6au},
    {0x304u, 0xdbu}, {0x308u, 0xe3u}, {0x22cu, 0x30u}, {0x230u, 0x14u}, {0x234u, 0xffu}, {0x238u, 0x3fu},
    {0x23cu, 0xd0u}, {0x240u, 0x48u}, {0x250u, 0x00u}, {0x27cu, 0x0au}, {0x270u, 0x1fu}, {0x280u, 0x1fu},
    {0x094u, 0x00u}, {0x09cu, 0x80u}, {0x30cu, 0x2fu}, {0x194u, 0x00u}, {0x1a8u, 0x1du}, {0x008u, 0x09u},
    {0x00cu, 0x06u}, {0x018u, 0x05u}, {0x01cu, 0x05u}, {0x020u, 0x15u}, {0x200u, 0x1fu}, {0x210u, 0x08u},
    {0x214u, 0x36u}, {0x0a0u, 0x00u}, {0x0e0u, 0x00u}, {0x0e8u, 0x08u}, {0x298u, 0x88u}, {0x29cu, 0x08u},
    {0x0acu, 0x00u}, {0x0b0u, 0x04u}, {0x0b4u, 0x45u}, {0x0bcu, 0x06u}, {0x0c4u, 0x06u}, {0x0ccu, 0x06u},
    {0x10cu, 0x0du}, {0x13cu, 0x24u}, {0x144u, 0x08u}, {0x044u, 0x10u}, {0x048u, 0x21u}, {0x0c0u, 0x06u},
    {0x0c8u, 0x06u}, {0x0d0u, 0x06u}, {0x108u, 0x78u}, {0x1dcu, 0x27u}, {0x310u, 0x14u},
};

static constexpr QmpRegVal kUsb4PcsTbl[] = {
    {0x098u, 0x4fu}, {0x0d0u, 0x03u}, {0x0d4u, 0xc0u}, {0x17cu, 0x55u}, {0x1a8u, 0x51u}, {0x1b8u, 0x2eu},
    {0x1d8u, 0x4bu}, {0x1e8u, 0x1eu}, {0x1f4u, 0x83u}, {0x1fcu, 0x2eu}, {0x204u, 0x10u}, {0x210u, 0x25u},
    {0x218u, 0x22u}, {0x220u, 0x0fu},
};

inline bool byteRegMatches(uint32_t actual, uint8_t want)
{
    return actual == want || actual == uint32_t(want) * 0x01010101u;
}

// Bus 需提供: phyRd, phyWr, auxRd, auxWr, udelay
template <class Bus>
inline int qmpUsb4Prepare(Bus &bus, uint32_t &outMode, uint32_t &outClamp)
{
    outMode = bus.phyRd(kQmpComOff + kComPhyModeCtrl);
    if (outMode == 0xFFFFFFFFu) return -1;
    if (outMode & kComModeDpTunClk) return -2; // 已有 DP 隧道时钟，拒绝覆盖
    bus.phyWr(kQmpPcsAonOff + kPcsAonUsb4Clamp, kClampEnBit);
    outClamp = bus.phyRd(kQmpPcsAonOff + kPcsAonUsb4Clamp);
    if (outClamp == 0xFFFFFFFFu || (outClamp & kClampEnBit) != kClampEnBit) return -3;
    return 0;
}

template <class Bus>
inline int qmpUsb4PowerOn(Bus &bus, uint8_t boardRxEq, bool reverse, bool tbt3, QmpPowerDiag &diag)
{
    diag = {};
    auto writeTbl = [&](uint32_t base, const QmpRegVal *tbl, unsigned count) {
        for (unsigned i = 0; i < count; ++i)
            bus.phyWr(base + tbl[i].off, tbl[i].val);
    };

    // 1. Common setup (qmp_combo_com_init + qmp_combo_reconfigure_phy(USB4))
    const uint32_t pd = bus.phyRd(kQmpComOff + kComPowerDownCtrl);
    if (pd == 0xFFFFFFFFu) return -1;
    bus.phyWr(kQmpComOff + kComPowerDownCtrl, (pd & 0xFFu) | kComSwPwrdnBit);

    const uint32_t rstOvrd = bus.phyRd(kQmpComOff + kComResetOvrdCtrl);
    bus.phyWr(kQmpComOff + kComResetOvrdCtrl, (rstOvrd & 0xFFu) | 0x3Fu);

    uint32_t tc = kComPortSelMux;
    if (reverse) tc |= kComPortSelVal;
    bus.phyWr(kQmpComOff + kComTypecCtrl, tc);

    bus.phyWr(kQmpComOff + kComPhyModeCtrl, kComModeUsb4);

    const uint32_t rstNow = bus.phyRd(kQmpComOff + kComResetOvrdCtrl);
    bus.phyWr(kQmpComOff + kComResetOvrdCtrl,
              (rstNow & 0xFFu) & ~(kComRstUsb4Mux | kComRstUsb4 | kComRstDpMux | kComRstDp));

    bus.phyWr(kQmpComOff + kComSwiCtrl, (bus.phyRd(kQmpComOff + kComSwiCtrl) & 0xFFu) & ~0x3u);
    bus.phyWr(kQmpComOff + kComSwReset, (bus.phyRd(kQmpComOff + kComSwReset) & 0xFFu) & ~kComSwResetBit);

    const uint32_t pcsPd = bus.phyRd(kQmpUsb4PcsOff + kPcsPowerDownCtrl);
    bus.phyWr(kQmpUsb4PcsOff + kPcsPowerDownCtrl, (pcsPd & 0xFFu) | kComSwPwrdnBit);

    // 2. USB4 DP AUX 块（仅在调用方已映射 aux 时执行）
    if (bus.hasAux()) {
        bus.auxWr(kAuxModeOff, 0u);
        bus.auxWr(kAuxCfg1Off, kAuxCfg1Val);
        const uint32_t a1 = bus.auxRd(kAuxModeOff);
        const uint32_t a2 = bus.auxRd(kAuxCfg1Off);
        if (a1 != 0u) return -10;
        if (!byteRegMatches(a2, kAuxCfg1Val)) return -11;
    }

    // 3. 置入软复位后写初始化表（usb3_pcs 同步置复位，避免与 USB4 PCS 竞争共享 SerDes）
    bus.phyWr(kQmpComOff + kComSwReset, kComSwResetBit);
    bus.phyWr(kQmpUsb3PcsOff + kPcsSwReset, kComSwResetBit);
    bus.phyWr(kQmpUsb4PcsOff + kPcsSwReset, kComSwResetBit);

    writeTbl(kQmpUsb4SerdesOff, kUsb4SerdesTbl, sizeof(kUsb4SerdesTbl) / sizeof(kUsb4SerdesTbl[0]));
    writeTbl(kQmpTxaOff, kUsb4TxTbl, sizeof(kUsb4TxTbl) / sizeof(kUsb4TxTbl[0]));
    writeTbl(kQmpTxbOff, kUsb4TxTbl, sizeof(kUsb4TxTbl) / sizeof(kUsb4TxTbl[0]));
    writeTbl(kQmpRxaOff, kUsb4RxTbl, sizeof(kUsb4RxTbl) / sizeof(kUsb4RxTbl[0]));
    writeTbl(kQmpRxbOff, kUsb4RxTbl, sizeof(kUsb4RxTbl) / sizeof(kUsb4RxTbl[0]));
    writeTbl(kQmpUsb4PcsOff, kUsb4PcsTbl, sizeof(kUsb4PcsTbl) / sizeof(kUsb4PcsTbl[0]));
    if (tbt3)
        writeTbl(kQmpUsb4SerdesOff, kUsb4Tbt3SerdesOvrdTbl,
                 sizeof(kUsb4Tbt3SerdesOvrdTbl) / sizeof(kUsb4Tbt3SerdesOvrdTbl[0]));

    // 4. 板级 PSET RX 均衡并双通道回读核验
    bus.phyWr(kQmpRxaOff + kRxEqOff, boardRxEq);
    bus.phyWr(kQmpRxbOff + kRxEqOff, boardRxEq);
    const uint32_t eq1 = bus.phyRd(kQmpRxaOff + kRxEqOff);
    const uint32_t eq2 = bus.phyRd(kQmpRxbOff + kRxEqOff);
    if (!byteRegMatches(eq1, boardRxEq)) return -20;
    if (!byteRegMatches(eq2, boardRxEq)) return -21;

    // 5. 释放复位并启动 SerDes + PCS（保持 usb3_pcs 处于 SW_RESET）
    bus.udelay(20u);
    bus.phyWr(kQmpComOff + kComSwReset, 0u);
    bus.phyWr(kQmpUsb4PcsOff + kPcsSwReset, (bus.phyRd(kQmpUsb4PcsOff + kPcsSwReset) & 0xFFu) & ~kComSwResetBit);
    bus.phyWr(kQmpUsb4PcsOff + kPcsStartCtrl,
              (bus.phyRd(kQmpUsb4PcsOff + kPcsStartCtrl) & 0xFFu) | kPcsSerdesStart | kPcsPcsStart);

    // 6. 轮询 PCS_STATUS1.PHYSTATUS 归零（50ms 上限，步进 200us），并采集诊断状态
    int rc = -30;
    for (unsigned i = 0; i < 250u; ++i) {
        diag.pcsStatus = bus.phyRd(kQmpUsb4PcsOff + kPcsStatus1);
        if (diag.pcsStatus != 0xFFFFFFFFu && (diag.pcsStatus & kPcsPhyStatusBit) == 0u) {
            rc = 0;
            break;
        }
        bus.udelay(200u);
    }
    diag.cmnStatus    = bus.phyRd(kQmpUsb4SerdesOff + kQmpSerdesCmnStatus);
    diag.cReadyStatus = bus.phyRd(kQmpUsb4SerdesOff + kQmpSerdesCReadyStatus);
    diag.comMode      = bus.phyRd(kQmpComOff + kComPhyModeCtrl);
    return rc;
}

template <class Bus>
inline void qmpUsb4PowerOff(Bus &bus)
{
    const uint32_t start = bus.phyRd(kQmpUsb4PcsOff + kPcsStartCtrl);
    if (start != 0xFFFFFFFFu)
        bus.phyWr(kQmpUsb4PcsOff + kPcsStartCtrl, (start & 0xFFu) & ~(kPcsSerdesStart | kPcsPcsStart));
    bus.phyWr(kQmpUsb4PcsOff + kPcsSwReset, kComSwResetBit);
    bus.phyWr(kQmpComOff + kComSwReset, kComSwResetBit);
    const uint32_t pd = bus.phyRd(kQmpUsb4PcsOff + kPcsPowerDownCtrl);
    if (pd != 0xFFFFFFFFu)
        bus.phyWr(kQmpUsb4PcsOff + kPcsPowerDownCtrl, (pd & 0xFFu) & ~kComSwPwrdnBit);
}

/*
 * USB4 rewrites the lane blocks that USB3 and DP Alt Mode share, and its reset pulse drops the USB3 set-up. The port therefore
 * keeps a copy of what was there before, and gets it back when USB4 lets go of it.
 */
struct QmpRange {
    uint16_t base;
    uint16_t words;
};
static constexpr QmpRange kQmpSharedRanges[] = {
    {0x0400u, 0x128u / 4u}, {0x0600u, 0x318u / 4u}, // TXA, RXA
    {0x0A00u, 0x128u / 4u}, {0x0C00u, 0x318u / 4u}, // TXB, RXB
    {0x1000u, 0x1D0u / 4u},                         // USB3 SerDes, up to its status registers
    {0x1400u, 0x200u / 4u},                         // USB3 PCS
};
static constexpr uint32_t kQmpSharedWords = 2u * (0x128u + 0x318u) / 4u + 0x1D0u / 4u + 0x200u / 4u;

struct QmpSnapshot {
    bool    valid = false;
    uint8_t mode = 0, swReset = 0, powerDown = 0, swi = 0, typec = 0, resetOvrd = 0, clamp = 0;
    uint8_t shared[kQmpSharedWords] = {};
};

inline bool qmpPcsControl(uint32_t off)
{
    return off == kQmpUsb3PcsOff + kPcsSwReset || off == kQmpUsb3PcsOff + kPcsStatus1 ||
           off == kQmpUsb3PcsOff + kPcsPowerDownCtrl || off == kQmpUsb3PcsOff + kPcsStartCtrl;
}

template <class Bus>
inline bool qmpSaveShared(Bus &bus, QmpSnapshot &snap)
{
    if (snap.valid) return true;
    const uint32_t mode = bus.phyRd(kQmpComOff + kComPhyModeCtrl);
    if (mode == 0xFFFFFFFFu || (mode & (kComModeUsb4 | kComModeDpTunClk))) return false; // already a USB4 state
    snap.mode      = uint8_t(mode);
    snap.swReset   = uint8_t(bus.phyRd(kQmpComOff + kComSwReset));
    snap.powerDown = uint8_t(bus.phyRd(kQmpComOff + kComPowerDownCtrl));
    snap.swi       = uint8_t(bus.phyRd(kQmpComOff + kComSwiCtrl));
    snap.typec     = uint8_t(bus.phyRd(kQmpComOff + kComTypecCtrl));
    snap.resetOvrd = uint8_t(bus.phyRd(kQmpComOff + kComResetOvrdCtrl));
    snap.clamp     = uint8_t(bus.phyRd(kQmpPcsAonOff + kPcsAonUsb4Clamp));
    uint32_t n = 0;
    for (const QmpRange &r : kQmpSharedRanges)
        for (uint32_t i = 0; i < r.words; ++i) snap.shared[n++] = uint8_t(bus.phyRd(r.base + i * 4u));
    snap.valid = true;
    return true;
}

// The caller has just pulsed the PHY resets. Returns how many shared registers had to be written back, or -1 without a copy.
template <class Bus>
inline int qmpRestoreShared(Bus &bus, QmpSnapshot &snap)
{
    if (!snap.valid) return -1;
    bus.phyWr(kQmpComOff + kComPowerDownCtrl, snap.powerDown | kComSwPwrdnBit);
    bus.phyWr(kQmpComOff + kComResetOvrdCtrl, 0x3Fu);
    bus.phyWr(kQmpComOff + kComSwReset, kComSwResetBit);
    bus.phyWr(kQmpUsb3PcsOff + kPcsSwReset, kComSwResetBit);
    int wrote = 0;
    uint32_t n = 0;
    uint8_t pcs[4] = {}; // SW_RESET, STATUS1 (unused), POWER_DOWN, START
    for (const QmpRange &r : kQmpSharedRanges) {
        for (uint32_t i = 0; i < r.words; ++i, ++n) {
            const uint32_t off = r.base + i * 4u;
            if (qmpPcsControl(off)) {
                const uint32_t rel = off - kQmpUsb3PcsOff;
                pcs[rel == kPcsSwReset ? 0 : rel == kPcsStatus1 ? 1 : rel == kPcsPowerDownCtrl ? 2 : 3] = snap.shared[n];
                continue;
            }
            if (uint8_t(bus.phyRd(off)) == snap.shared[n]) continue;
            bus.phyWr(off, snap.shared[n]);
            ++wrote;
        }
    }
    bus.phyWr(kQmpPcsAonOff + kPcsAonUsb4Clamp, snap.clamp);
    bus.phyWr(kQmpComOff + kComTypecCtrl, snap.typec);
    bus.phyWr(kQmpComOff + kComPhyModeCtrl, snap.mode);
    bus.phyWr(kQmpComOff + kComSwiCtrl, snap.swi);
    bus.phyWr(kQmpComOff + kComResetOvrdCtrl, snap.resetOvrd);
    bus.phyWr(kQmpUsb3PcsOff + kPcsPowerDownCtrl, pcs[2]);
    bus.udelay(20u);
    bus.phyWr(kQmpComOff + kComSwReset, snap.swReset);
    bus.phyWr(kQmpUsb3PcsOff + kPcsSwReset, pcs[0]);
    bus.phyWr(kQmpUsb3PcsOff + kPcsStartCtrl, pcs[3]);
    bus.phyWr(kQmpComOff + kComPowerDownCtrl, snap.powerDown);
    snap.valid = false;
    return wrote;
}

} // namespace x1e_usb4
