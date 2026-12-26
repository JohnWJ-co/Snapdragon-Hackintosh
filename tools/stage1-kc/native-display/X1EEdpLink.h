// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EEdpLink.h — Qualcomm X1E80100 (Yoga Slim 7x 3K OLED ATNA45DC02-0)
// eDP 控制器 (0x0AEA0000) + 独立 eDP QMP PHY (0x0AEC5000) DPCD D3 / D0 与完整 Link Retrain 状态机。
//
// 所有物理地址、寄存器偏移与摆幅/预加重查表 100% 核自：
//   - 本机实时设备树 (/proc/device-tree): displayport-controller@aea0000, phy@aec5000 (qcom,x1e80100-dp-phy)
//   - Linux 主线 drivers/phy/qualcomm/phy-qcom-edp.c (x1e80100_phy_cfg / edp_phy_swing_pre_emph_cfg)
//   - 本仓 X1ETypecDp.h 与 X1EEdpAux.h 已实机验证的 MSM DP v1.4 控制器布局
//
// 纯内联头文件（零 XNU/IOKit 依赖），支持主机端 clang ASan+UBSan 全量白盒单测。

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace x1e_edp_link {

// X1E80100 独立 eDP 控制器与 QMP PHY 物理地址
static constexpr uint64_t kEdpCtrlPhysBase   = 0x0AEA0000ULL;
static constexpr uint32_t kEdpCtrlPhysSize   = 0x2000u;
static constexpr uint64_t kEdpPhyPhysBase    = 0x0AEC5000ULL;
static constexpr uint32_t kEdpPhyPhysSize    = 0x1000u;

// DP 控制器 Link 块偏移 (相对于 0x0AEA0000)
static constexpr uint32_t kDpMainlinkCtrl          = 0x400u;
static constexpr uint32_t kDpMainlinkEnable        = (1u << 0);
static constexpr uint32_t kDpMainlinkReset         = (1u << 1);
static constexpr uint32_t kDpMainlinkFbBoundarySel = (1u << 25);
static constexpr uint32_t kDpStateCtrl             = 0x404u;
static constexpr uint32_t kDpConfigCtrl            = 0x408u;
static constexpr uint32_t kDpLaneMapping           = 0x438u;
static constexpr uint32_t kDpMainlinkReady         = 0x440u;

// DP_STATE_CTRL 位定义 (msm dp_reg.h / X1ETypecDp.h 已实机核实)
static constexpr uint32_t kDpStateTps1       = 0x01u;
static constexpr uint32_t kDpStateTps2       = 0x02u;
static constexpr uint32_t kDpStateTps3       = 0x04u;
static constexpr uint32_t kDpStateTps4       = 0x10u;
static constexpr uint32_t kDpStateSendVideo  = 0x80u;
static constexpr uint32_t kDpReadyVideoBit   = 0x01u;

// 独立 eDP QMP PHY TX0/TX1 偏移 (相对于 0x0AEC5000，源自 phy-qcom-edp.c)
static constexpr uint32_t kEdpPhyTx0Off        = 0x200u; // 0x0AEC5200
static constexpr uint32_t kEdpPhyTx1Off        = 0x600u; // 0x0AEC5600
static constexpr uint32_t kTxEmpPost1Lvl       = 0x004u; // 注意：eDP PHY 为 0x004（非 Combo PHY 的 0x00C）
static constexpr uint32_t kTxDrvLvl            = 0x014u;
static constexpr uint32_t kTxLdoConfig         = 0x084u;

// Linux phy-qcom-edp.c: edp_phy_swing_pre_emph_cfg (x1e80100_phy_cfg)
static constexpr uint8_t kEdpSwingLo[4][4] = {
    { 0x07, 0x0f, 0x16, 0x1f },
    { 0x0d, 0x16, 0x1e, 0xff },
    { 0x11, 0x1b, 0xff, 0xff },
    { 0x16, 0xff, 0xff, 0xff },
};
static constexpr uint8_t kEdpPreLo[4][4] = {
    { 0x05, 0x11, 0x17, 0x1d },
    { 0x05, 0x11, 0x18, 0xff },
    { 0x06, 0x11, 0xff, 0xff },
    { 0x00, 0xff, 0xff, 0xff },
};
static constexpr uint8_t kEdpSwingHi[4][4] = {
    { 0x0b, 0x11, 0x17, 0x1c },
    { 0x10, 0x19, 0x1f, 0xff },
    { 0x19, 0x1f, 0xff, 0xff },
    { 0x1f, 0xff, 0xff, 0xff },
};
static constexpr uint8_t kEdpPreHi[4][4] = {
    { 0x0c, 0x15, 0x19, 0x1e },
    { 0x0b, 0x15, 0x19, 0xff },
    { 0x0e, 0x14, 0xff, 0xff },
    { 0x0d, 0xff, 0xff, 0xff },
};

struct EdpOps {
    void *ctx;
    uint32_t (*dpRd32)(void *ctx, uint32_t off);
    void (*dpWr32)(void *ctx, uint32_t off, uint32_t val);
    uint32_t (*phyRd32)(void *ctx, uint32_t off);
    void (*phyWr32)(void *ctx, uint32_t off, uint32_t val);
    int (*dpcdRead)(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len);
    int (*dpcdWrite)(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len);
    void (*delayUs)(void *ctx, uint32_t us);
};

struct EdpSnapshot {
    bool valid;
    uint8_t caps[16];       // DPCD 0x000..0x00F
    uint8_t bwCode;         // DPCD 0x100 (0x06/0x0A/0x14/0x1E)
    uint8_t laneSet;        // DPCD 0x101 (bit7=enh, bits[4:0]=lanes)
    uint8_t downspread;     // DPCD 0x107
    uint8_t mainLinkEnc;    // DPCD 0x108
    uint8_t edpCfgSet;      // DPCD 0x10A (bit0=ASSR)
    bool hasEdpCfgSet;
    uint8_t lanes;          // 1 / 2 / 4
    uint16_t mbps;          // 1620 / 2700 / 5400 / 8100
    bool enhFrame;
    uint32_t origMainlinkCtrl;
    uint32_t origStateCtrl;
    uint32_t origConfigCtrl;
    uint32_t origLaneMap;
    uint32_t origTx0Drv;
    uint32_t origTx0Emp;
    uint32_t origTx0Ldo;
    uint32_t origTx1Drv;
    uint32_t origTx1Emp;
    uint32_t origTx1Ldo;
};

struct EdpTrainReport {
    int rc;                 // 0=成功, <0=失败错误码
    uint8_t stage;          // 0=init, 1=D0, 2=already_locked, 3=CR, 4=EQ, 5=send_video, 6=done
    uint8_t crLoops;
    uint8_t eqLoops;
    uint8_t tpsUsed;        // 2 / 3 / 4
    uint8_t swing;
    uint8_t preEmp;
    uint8_t status[6];      // 最终 DPCD 0x202..0x207
    uint32_t mainlinkReady; // 最终 kDpMainlinkReady
};

static inline uint16_t bwCodeToMbps(uint8_t bwCode)
{
    switch (bwCode) {
    case 0x06u: return 1620u;
    case 0x0Au: return 2700u;
    case 0x14u: return 5400u;
    case 0x1Eu: return 8100u;
    default:    return 0u;
    }
}

static inline bool laneCrOk(const uint8_t st[6], uint8_t lanes)
{
    for (uint8_t l = 0u; l < lanes; ++l) {
        if (((st[l >> 1] >> ((l & 1u) * 4u)) & 0x1u) == 0u)
            return false;
    }
    return true;
}

static inline bool laneEqOk(const uint8_t st[6], uint8_t lanes)
{
    for (uint8_t l = 0u; l < lanes; ++l) {
        if (((st[l >> 1] >> ((l & 1u) * 4u)) & 0x7u) != 0x7u)
            return false;
    }
    return (st[2] & 0x1u) != 0u; // INTERLANE_ALIGN_DONE
}

static inline void maxAdjustRequest(const uint8_t st[6], uint8_t lanes, uint8_t &vOut, uint8_t &pOut)
{
    uint8_t v = 0u, p = 0u;
    for (uint8_t l = 0u; l < lanes; ++l) {
        const uint8_t req = static_cast<uint8_t>((st[4u + (l >> 1)] >> ((l & 1u) * 4u)) & 0x0Fu);
        if ((req & 3u) > v) v = req & 3u;
        if (((req >> 2) & 3u) > p) p = (req >> 2) & 3u;
    }
    if (v + p > 3u)
        p = static_cast<uint8_t>(3u - v);
    vOut = v;
    pOut = p;
}

static inline bool phySetEdpVoltage(const EdpOps &ops, uint16_t mbps, uint8_t lanes, uint8_t v, uint8_t p)
{
    if (!ops.phyWr32 || v > 3u || p > 3u)
        return false;
    const bool hi = (mbps > 2700u);
    const uint8_t sw = hi ? kEdpSwingHi[v][p] : kEdpSwingLo[v][p];
    const uint8_t pe = hi ? kEdpPreHi[v][p] : kEdpPreLo[v][p];
    if (sw == 0xFFu || pe == 0xFFu)
        return false;

    const uint32_t ldo = (mbps <= 2700u) ? 0x51u : 0x91u;
    ops.phyWr32(ops.ctx, kEdpPhyTx0Off + kTxLdoConfig, ldo);
    ops.phyWr32(ops.ctx, kEdpPhyTx1Off + kTxLdoConfig, (lanes > 2u) ? ldo : 0x00u);
    ops.phyWr32(ops.ctx, kEdpPhyTx0Off + kTxDrvLvl, sw);
    ops.phyWr32(ops.ctx, kEdpPhyTx0Off + kTxEmpPost1Lvl, pe);
    ops.phyWr32(ops.ctx, kEdpPhyTx1Off + kTxDrvLvl, sw);
    ops.phyWr32(ops.ctx, kEdpPhyTx1Off + kTxEmpPost1Lvl, pe);
    return true;
}

static inline bool setPatternAndWait(const EdpOps &ops, uint32_t stateBit, uint32_t *readyOut)
{
    ops.dpWr32(ops.ctx, kDpStateCtrl, 0u);
    ops.dpWr32(ops.ctx, kDpStateCtrl, stateBit);
    // TPS1(0x1)->bit3, TPS2(0x2)->bit4, TPS3(0x4)->bit5, TPS4(0x10)->bit7
    const uint32_t readyBit = (stateBit == kDpStateTps4) ? (1u << 7) : (stateBit << 3);
    uint32_t v = 0u;
    for (uint32_t e = 0u; e <= 10000u; e += 200u) {
        v = ops.dpRd32(ops.ctx, kDpMainlinkReady);
        if ((v & readyBit) != 0u) {
            if (readyOut) *readyOut = v;
            return true;
        }
        if (ops.delayUs) ops.delayUs(ops.ctx, 200u);
    }
    if (readyOut) *readyOut = v;
    return false;
}

static inline bool applyTrainingLanes(const EdpOps &ops, uint16_t mbps, uint8_t lanes,
                                      uint8_t dpcdPat, uint8_t v, uint8_t p, bool writePattern)
{
    if (!phySetEdpVoltage(ops, mbps, lanes, v, p))
        return false;
    uint8_t buf[5] = {};
    uint32_t off = 0u;
    if (writePattern)
        buf[off++] = dpcdPat;
    for (uint8_t l = 0u; l < 4u; ++l) {
        uint8_t lv = static_cast<uint8_t>(v | (p << 3));
        if (v == 3u) lv |= 0x04u;        // MAX_SWING_REACHED
        if (v + p >= 3u) lv |= 0x20u;    // MAX_PRE_EMPHASIS_REACHED
        buf[off++] = (l < lanes) ? lv : 0u;
    }
    return ops.dpcdWrite(ops.ctx, writePattern ? 0x102u : 0x103u, buf, off) == 0;
}

// 捕获当前亮屏活跃态的完整 eDP 链路参数快照（零硬件写入）
static inline bool captureSnapshot(const EdpOps &ops, EdpSnapshot &snap)
{
    memset(&snap, 0, sizeof(snap));
    if (!ops.dpRd32 || !ops.dpcdRead)
        return false;
    if (ops.dpcdRead(ops.ctx, 0x000u, snap.caps, 16u) != 0)
        return false;
    uint8_t linkCfg[2] = {};
    if (ops.dpcdRead(ops.ctx, 0x100u, linkCfg, 2u) != 0)
        return false;
    uint8_t encCfg[2] = {};
    if (ops.dpcdRead(ops.ctx, 0x107u, encCfg, 2u) == 0) {
        snap.downspread = encCfg[0];
        snap.mainLinkEnc = encCfg[1];
    } else {
        snap.mainLinkEnc = 0x01u;
    }
    uint8_t edpCfg = 0u;
    if (ops.dpcdRead(ops.ctx, 0x10Au, &edpCfg, 1u) == 0) {
        snap.edpCfgSet = edpCfg;
        snap.hasEdpCfgSet = true;
    }

    snap.bwCode = linkCfg[0];
    snap.laneSet = linkCfg[1];
    snap.mbps = bwCodeToMbps(snap.bwCode);
    snap.lanes = snap.laneSet & 0x1Fu;
    snap.enhFrame = (snap.laneSet & 0x80u) != 0u;
    if (snap.mbps == 0u || (snap.lanes != 1u && snap.lanes != 2u && snap.lanes != 4u))
        return false;

    snap.origMainlinkCtrl = ops.dpRd32(ops.ctx, kDpMainlinkCtrl);
    snap.origStateCtrl = ops.dpRd32(ops.ctx, kDpStateCtrl);
    snap.origConfigCtrl = ops.dpRd32(ops.ctx, kDpConfigCtrl);
    snap.origLaneMap = ops.dpRd32(ops.ctx, kDpLaneMapping);
    if (ops.phyRd32) {
        snap.origTx0Drv = ops.phyRd32(ops.ctx, kEdpPhyTx0Off + kTxDrvLvl);
        snap.origTx0Emp = ops.phyRd32(ops.ctx, kEdpPhyTx0Off + kTxEmpPost1Lvl);
        snap.origTx0Ldo = ops.phyRd32(ops.ctx, kEdpPhyTx0Off + kTxLdoConfig);
        snap.origTx1Drv = ops.phyRd32(ops.ctx, kEdpPhyTx1Off + kTxDrvLvl);
        snap.origTx1Emp = ops.phyRd32(ops.ctx, kEdpPhyTx1Off + kTxEmpPost1Lvl);
        snap.origTx1Ldo = ops.phyRd32(ops.ctx, kEdpPhyTx1Off + kTxLdoConfig);
    }
    snap.valid = true;
    return true;
}

// 息屏/睡眠前进入 DPCD D3 并静默 Mainlink（必须在停 DPU INTF_5 之后调用）
static inline int enterD3(const EdpOps &ops)
{
    if (!ops.dpWr32 || !ops.dpcdWrite)
        return -22;
    // 1. 停止发送视频符号并停 Mainlink
    ops.dpWr32(ops.ctx, kDpStateCtrl, 0u);
    const uint32_t ml = ops.dpRd32(ops.ctx, kDpMainlinkCtrl);
    ops.dpWr32(ops.ctx, kDpMainlinkCtrl, ml & ~kDpMainlinkEnable);
    // 2. 通过 DPCD 0x0600 通知面板进入 D3 (0x02)
    const uint8_t d3 = 0x02u;
    int rc = -5;
    for (int t = 0; t < 2; ++t) {
        rc = ops.dpcdWrite(ops.ctx, 0x0600u, &d3, 1u);
        if (rc == 0)
            break;
        if (ops.delayUs) ops.delayUs(ops.ctx, 500u);
    }
    return rc;
}

static inline void restoreSnapshotFallback(const EdpOps &ops, const EdpSnapshot &snap)
{
    if (!snap.valid)
        return;
    if (ops.phyWr32) {
        ops.phyWr32(ops.ctx, kEdpPhyTx0Off + kTxLdoConfig, snap.origTx0Ldo);
        ops.phyWr32(ops.ctx, kEdpPhyTx1Off + kTxLdoConfig, snap.origTx1Ldo);
        ops.phyWr32(ops.ctx, kEdpPhyTx0Off + kTxDrvLvl, snap.origTx0Drv);
        ops.phyWr32(ops.ctx, kEdpPhyTx0Off + kTxEmpPost1Lvl, snap.origTx0Emp);
        ops.phyWr32(ops.ctx, kEdpPhyTx1Off + kTxDrvLvl, snap.origTx1Drv);
        ops.phyWr32(ops.ctx, kEdpPhyTx1Off + kTxEmpPost1Lvl, snap.origTx1Emp);
    }
    ops.dpWr32(ops.ctx, kDpConfigCtrl, snap.origConfigCtrl);
    ops.dpWr32(ops.ctx, kDpLaneMapping, snap.origLaneMap);
    ops.dpWr32(ops.ctx, kDpMainlinkCtrl, snap.origMainlinkCtrl | kDpMainlinkEnable);
    ops.dpWr32(ops.ctx, kDpStateCtrl, snap.origStateCtrl ? snap.origStateCtrl : kDpStateSendVideo);
}

// 唤醒：DPCD D0 -> 检查锁存 -> 按需执行 TPS1 CR + TPS3/TPS2 EQ -> 恢复视频流 SEND_VIDEO
static inline EdpTrainReport exitD0AndRetrain(const EdpOps &ops, const EdpSnapshot &snap)
{
    EdpTrainReport rep{};
    rep.rc = -1;
    if (!ops.dpRd32 || !ops.dpWr32 || !ops.dpcdRead || !ops.dpcdWrite || !snap.valid) {
        rep.rc = -22;
        return rep;
    }

    // 1. 唤醒面板至 D0 (0x01)
    rep.stage = 1u;
    const uint8_t d0 = 0x01u;
    int d0Rc = -5;
    for (int t = 0; t < 4; ++t) {
        d0Rc = ops.dpcdWrite(ops.ctx, 0x0600u, &d0, 1u);
        if (d0Rc == 0)
            break;
        if (ops.delayUs) ops.delayUs(ops.ctx, 2000u);
    }
    if (d0Rc != 0) {
        rep.rc = -5;
        restoreSnapshotFallback(ops, snap);
        return rep;
    }
    if (ops.delayUs) ops.delayUs(ops.ctx, 5000u);

    // 2. 先恢复 Mainlink 使能，读 DPCD 0x202..0x207 判定是否已免训练保锁
    ops.dpWr32(ops.ctx, kDpMainlinkCtrl, snap.origMainlinkCtrl | kDpMainlinkEnable);
    if (ops.dpcdRead(ops.ctx, 0x202u, rep.status, 6u) == 0 &&
        laneCrOk(rep.status, snap.lanes) && laneEqOk(rep.status, snap.lanes)) {
        rep.stage = 2u;
        ops.dpWr32(ops.ctx, kDpStateCtrl, kDpStateSendVideo);
        for (uint32_t i = 0u; i < 25u; ++i) {
            rep.mainlinkReady = ops.dpRd32(ops.ctx, kDpMainlinkReady);
            if ((rep.mainlinkReady & kDpReadyVideoBit) != 0u)
                break;
            if (ops.delayUs) ops.delayUs(ops.ctx, 1000u);
        }
        rep.rc = 0;
        return rep;
    }

    // 3. 执行完整 Link Retrain (保留原 MSA/色深配置，重置 Mainlink 并重跑 CR -> EQ)
    const uint32_t mlBase = snap.origMainlinkCtrl & ~(kDpMainlinkEnable | kDpMainlinkReset);
    ops.dpWr32(ops.ctx, kDpMainlinkCtrl, mlBase);
    ops.dpWr32(ops.ctx, kDpMainlinkCtrl, mlBase | kDpMainlinkReset);
    if (ops.delayUs) ops.delayUs(ops.ctx, 100u);
    ops.dpWr32(ops.ctx, kDpMainlinkCtrl, mlBase);
    /* 训练阶段暂不置 FB_BOUNDARY_SEL，防止 DPU 未送帧边界时 TPS1 Ready 超时 (rdy=0x8001) */
    ops.dpWr32(ops.ctx, kDpMainlinkCtrl, (mlBase & ~kDpMainlinkFbBoundarySel) | kDpMainlinkEnable);
    ops.dpWr32(ops.ctx, kDpConfigCtrl, snap.origConfigCtrl);
    ops.dpWr32(ops.ctx, kDpLaneMapping, snap.origLaneMap ? snap.origLaneMap : 0xE4u);
    ops.dpWr32(ops.ctx, kDpStateCtrl, 0u);

    const uint8_t bw[2] = { snap.bwCode, snap.laneSet };
    const uint8_t enc[2] = { snap.downspread, static_cast<uint8_t>(snap.mainLinkEnc ? snap.mainLinkEnc : 0x01u) };
    if (ops.dpcdWrite(ops.ctx, 0x100u, bw, 2u) != 0 ||
        ops.dpcdWrite(ops.ctx, 0x107u, enc, 2u) != 0) {
        rep.rc = -5;
        restoreSnapshotFallback(ops, snap);
        return rep;
    }
    // R3.1: 冷上电后恢复 DPCD 0x10A (eDP ASSR 扰码配置)，避免面板与发射端扰码种子失配
    if (snap.hasEdpCfgSet && snap.edpCfgSet != 0u) {
        (void)ops.dpcdWrite(ops.ctx, 0x10Au, &snap.edpCfgSet, 1u);
    }

    const uint8_t interval = snap.caps[14] & 0x7Fu;
    const uint32_t crDelay = interval ? (interval > 4u ? 16000u : interval * 4000u) : 100u;
    const uint32_t eqDelay = interval ? (interval > 4u ? 16000u : interval * 4000u) : 400u;

    // 3a. Clock Recovery (TPS1, scrambling off = 0x21)
    rep.stage = 3u;
    if (!setPatternAndWait(ops, kDpStateTps1, &rep.mainlinkReady)) {
        rep.rc = -110;
        restoreSnapshotFallback(ops, snap);
        return rep;
    }
    uint8_t v = 0u, p = 0u, sameV = 0u, lastV = 0xFFu;
    if (!applyTrainingLanes(ops, snap.mbps, snap.lanes, 0x21u, v, p, true)) {
        rep.rc = -5;
        restoreSnapshotFallback(ops, snap);
        return rep;
    }
    bool crOk = false;
    for (rep.crLoops = 1u; rep.crLoops <= 10u; ++rep.crLoops) {
        if (ops.delayUs) ops.delayUs(ops.ctx, crDelay);
        if (ops.dpcdRead(ops.ctx, 0x202u, rep.status, 6u) != 0) {
            rep.rc = -5;
            break;
        }
        if (laneCrOk(rep.status, snap.lanes)) {
            crOk = true;
            break;
        }
        uint8_t nv = 0u, np = 0u;
        maxAdjustRequest(rep.status, snap.lanes, nv, np);
        if (v == 3u && nv == 3u)
            break;
        sameV = (nv == lastV) ? static_cast<uint8_t>(sameV + 1u) : 0u;
        lastV = nv;
        if (sameV >= 5u)
            break;
        v = nv;
        p = np;
        if (!applyTrainingLanes(ops, snap.mbps, snap.lanes, 0x21u, v, p, false)) {
            rep.rc = -5;
            break;
        }
    }
    rep.swing = v;
    rep.preEmp = p;
    if (!crOk) {
        if (rep.rc == -1) rep.rc = -71;
        const uint8_t offPat = 0u;
        (void)ops.dpcdWrite(ops.ctx, 0x102u, &offPat, 1u);
        restoreSnapshotFallback(ops, snap);
        return rep;
    }

    // 3b. Channel Equalization (优先按面板能力选 TPS4(HBR3) -> TPS3 -> TPS2)
    rep.stage = 4u;
    const bool hasTps4 = (snap.mbps >= 8100u) && ((snap.caps[3] & 0x80u) != 0u);
    const bool hasTps3 = (snap.caps[2] & 0x40u) != 0u;
    uint32_t eqStateBit = kDpStateTps2;
    uint8_t eqDpcdPat = 0x22u; // TPS2 + scrambling off
    rep.tpsUsed = 2u;
    if (hasTps4) {
        eqStateBit = kDpStateTps4;
        eqDpcdPat = 0x07u;     // TPS4 (DP 1.4 要求保持 scrambling on)
        rep.tpsUsed = 4u;
    } else if (hasTps3) {
        eqStateBit = kDpStateTps3;
        eqDpcdPat = 0x23u;     // TPS3 + scrambling off
        rep.tpsUsed = 3u;
    }

    if (!setPatternAndWait(ops, eqStateBit, &rep.mainlinkReady)) {
        rep.rc = -110;
        const uint8_t offPat = 0u;
        (void)ops.dpcdWrite(ops.ctx, 0x102u, &offPat, 1u);
        restoreSnapshotFallback(ops, snap);
        return rep;
    }
    if (!applyTrainingLanes(ops, snap.mbps, snap.lanes, eqDpcdPat, v, p, true)) {
        rep.rc = -5;
        const uint8_t offPat = 0u;
        (void)ops.dpcdWrite(ops.ctx, 0x102u, &offPat, 1u);
        restoreSnapshotFallback(ops, snap);
        return rep;
    }
    bool eqOk = false;
    for (rep.eqLoops = 1u; rep.eqLoops <= 6u; ++rep.eqLoops) {
        if (ops.delayUs) ops.delayUs(ops.ctx, eqDelay);
        if (ops.dpcdRead(ops.ctx, 0x202u, rep.status, 6u) != 0) {
            rep.rc = -5;
            break;
        }
        if (!laneCrOk(rep.status, snap.lanes)) {
            rep.rc = -72;
            break;
        }
        if (laneEqOk(rep.status, snap.lanes)) {
            eqOk = true;
            break;
        }
        maxAdjustRequest(rep.status, snap.lanes, v, p);
        if (!applyTrainingLanes(ops, snap.mbps, snap.lanes, eqDpcdPat, v, p, false)) {
            rep.rc = -5;
            break;
        }
    }
    rep.swing = v;
    rep.preEmp = p;

    // 4. 退出训练图案并恢复 SEND_VIDEO (0x80)
    const uint8_t disablePat = 0u;
    (void)ops.dpcdWrite(ops.ctx, 0x102u, &disablePat, 1u);
    if (!eqOk) {
        if (rep.rc == -1) rep.rc = -73;
        restoreSnapshotFallback(ops, snap);
        return rep;
    }

    rep.stage = 5u;
    ops.dpWr32(ops.ctx, kDpStateCtrl, 0u);
    ops.dpWr32(ops.ctx, kDpMainlinkCtrl, snap.origMainlinkCtrl | kDpMainlinkEnable);
    ops.dpWr32(ops.ctx, kDpConfigCtrl, snap.origConfigCtrl);
    ops.dpWr32(ops.ctx, kDpStateCtrl, kDpStateSendVideo);
    bool vidReady = false;
    for (uint32_t i = 0u; i < 50u; ++i) {
        rep.mainlinkReady = ops.dpRd32(ops.ctx, kDpMainlinkReady);
        if ((rep.mainlinkReady & kDpReadyVideoBit) != 0u) {
            vidReady = true;
            break;
        }
        if (ops.delayUs) ops.delayUs(ops.ctx, 1000u);
    }
    rep.stage = 6u;
    rep.rc = vidReady ? 0 : -111;
    return rep;
}

} // namespace x1e_edp_link
