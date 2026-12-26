/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4McuRuntime.h: Yoga Slim 7x (X1E80100) Port 0 USB4 Router 完整冷启动与安全下电状态机。
 * 纯 C++17，无内核头依赖，可宿主机 ASan/UBSan 单测。
 *
 * 严格遵循三条硬件红线与 42 步 X1E 冷启动顺序（research/2026-12-19-usb4-r1/spec-r1.md § 3）：
 *   - 绝不启动未加载/未通过 SHA-256 校验固件的 MCU；
 *   - 绝不触碰 Port 1 管理网卡口；
 *   - 下电前必先把 phy_sys_clk_src (+0xE4) 置回 0 并释放 PCIE_N_TUNNEL_BCR；
 *   - 记录失败步骤、错误码与关键寄存器值，供 sysctl 缓存只读查询。
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include "X1EUsb4Regs.h"
#include "X1EUsb4Fw.h"
#include "X1EUsb4Identity.h"
#include "X1EUsb4Tlmm.h"
#include "X1EUsb4Qmp.h"

namespace x1e_usb4 {

// 固定 X1E80100 Port 0 QMP 复位与 USB3 PHY 时钟偏移（保留旧常量兼容单测）
static constexpr uint32_t kUsb3PhyPrimBcr        = 0x00050000u;
static constexpr uint32_t kUsb3PhyPhyPrimBcr     = 0x00050004u;
static constexpr uint32_t kDp0PhyBcrPort0        = 0x00050010u;
static constexpr uint32_t kUsb3PrimPhyAuxCbcr    = 0x00039060u;
static constexpr uint32_t kUsb3PrimPhyComAuxCbcr = 0x00039064u;
static constexpr uint32_t kUsb3PrimPhyPipeCbcr   = 0x00039068u;
static constexpr uint32_t kUsb34PrimPipeMuxOff   = 0x00039070u;
static constexpr uint32_t kUsb3PrimPhyAuxCmdRcgr = 0x00039074u;
static constexpr uint32_t kUsb40P2rr2pMuxOff     = 0x0009F0D4u;

// 多口运行时硬件配置表（允许 Port 0 / Port 1 / Port 2，由 x1e-usb4 掩码隔离）
struct PortRuntimeCfg {
    uint32_t portIdx;
    uint64_t routerPhys;
    uint64_t qmpPhys;
    uint64_t auxPhys;
    uint64_t i2cPhys;
    uint32_t usb30Gdscr;
    uint32_t phyGdscr;
    uint32_t usb3PhyBcr;
    uint32_t usb3PhyPhyBcr;
    uint32_t usb4PhyBcr;
    uint32_t dp0PhyBcr;
    uint32_t extraPhyReset;
    uint32_t usb3AuxCbcr;
    uint32_t usb3ComAuxCbcr;
    uint32_t usb3PipeCbcr;
    uint32_t usb34PipeMux;
    uint32_t usb3AuxCmdRcgr;
    uint32_t p2rr2pMuxOff;
    uint32_t tcsrClkrefOff;
    uint16_t smmuSid;
    uint16_t mcuPreset;
    uint8_t  boardRxEq;
    const char *vddaPhyRail;
};

static constexpr PortRuntimeCfg kPortCfg0 = {
    0u, 0x15600000ULL, kQmpPort0Phys, kUsb4DpAux0Phys, 0x00B8C000ULL,
    0x00039004u, 0x00050024u,
    0x00050000u, 0x00050004u, 0x0005000Cu, 0x00050010u, 0x0005001Cu,
    0x00039060u, 0x00039064u, 0x00039068u, 0x00039070u, 0x00039074u,
    0x0009F0D4u, 0u,
    0x1440u, 0x0C63u, 0x6Fu, "ldoj1",
};

static constexpr PortRuntimeCfg kPortCfg1 = {
    1u, 0x15700000ULL, kQmpPort1Phys, 0ULL, 0x00B9C000ULL,
    0x000A1004u, 0x0002A024u,
    0x0002A000u, 0x0002A004u, 0x0002A00Cu, 0x0002A010u, 0u,
    0x000A1060u, 0x000A1064u, 0x000A1068u, 0x000A1070u, 0x000A1074u,
    0x0002B0D4u, kTcsrUsb4_1ClkrefEn,
    0x1480u, 0x0C63u, 0x6Fu, "ldod2",
};

static constexpr PortRuntimeCfg kPortCfg2 = {
    2u, 0x15500000ULL, kQmpPort2Phys, 0ULL, 0x00B84000ULL,
    0x000A2004u, 0x000A3024u,
    0x000A3000u, 0x000A3004u, 0x000A300Cu, 0x000A3010u, 0u, // 不盲写 0xA301C
    0x000A2060u, 0x000A2064u, 0x000A2068u, 0x000A2070u, 0x000A2074u,
    0x000110D4u, kTcsrUsb4_2ClkrefEn,
    0x14C0u, 0x0C63u, 0x6Cu, "ldod2",
};

inline const PortRuntimeCfg *portRuntimeCfg(uint32_t portIdx)
{
    if (portIdx == 0u) return &kPortCfg0;
    if (portIdx == 1u) return &kPortCfg1;
    if (portIdx == 2u) return &kPortCfg2;
    return nullptr; // 硬拒绝越界口
}
static constexpr uint32_t kGccGpllVoteOff             = 0x00052030u;
static constexpr uint32_t kGccAggreUsbNocAxiCbcr      = 0x0002D034u;
static constexpr uint32_t kGccAggreNocUsbSouthAxiCbcr = 0x0002D174u;
static constexpr uint32_t kGpll7VoteBit               = 1u << 7;
static constexpr uint32_t kGpll8VoteBit               = 1u << 8;
static constexpr uint32_t kRouterHostControl = 0x08018u;
static constexpr uint32_t kRouterUidHigh     = 0x0801Cu;
static constexpr uint32_t kRouterUidLow      = 0x08020u;
static constexpr uint32_t kRouterTimer80c8   = 0x080C8u;
static constexpr uint32_t kRouterTimer8144   = 0x08144u;
static constexpr uint32_t kRouterTimer8148   = 0x08148u;
static constexpr uint32_t kRouterPortGrpD000 = 0x0D000u;
static constexpr uint32_t kRouterPortGrpD064 = 0x0D064u;
static constexpr uint32_t kRouterBridge81000 = 0x81000u;
static constexpr uint32_t kRouterBridge81004 = 0x81004u;
static constexpr uint32_t kRouterBridge81018 = 0x81018u;
static constexpr uint32_t kRouterMcuRamBase  = 0x13000u;
static constexpr uint32_t kRouterDromOff     = 0x20F20u;
static constexpr uint32_t kMcuReadyBit       = 1u << 24;
static constexpr uint32_t kMcuRunBit         = 1u << 0;
static constexpr uint32_t kPort0Preset       = 0x0C63u;
static constexpr uint8_t  kPort0RxEq         = 0x6Fu;

struct R1BootState {
    const char *step = "idle";
    int32_t err = 0;
    uint32_t gdscr = 0;
    uint32_t cfgGdscr = 0;
    uint32_t hostCaps = 0;
    uint32_t sb1200c = 0;
    uint32_t masterCfg = 0;
    uint32_t tmuCfg = 0;
    uint32_t gpllDiag = 0;
    uint32_t usbSouthAxiCbcr = 0;
    uint32_t usb30Gdscr = 0;
    uint32_t phyGdscr = 0;
    uint32_t phyMode = 0;
    uint32_t phyClamp = 0;
    uint32_t phyAuxCbcr = 0;
    uint32_t phyComAuxCbcr = 0;
    uint32_t phyPcsStatus = 0;
    uint32_t phySerdesCmn = 0;
    uint32_t phySerdesCReady = 0;
    uint32_t phyComModeAfter = 0;
    uint32_t rpmhVoteMask = 0;
    uint32_t phyPipeDiag[4] = {};
    uint32_t phyBcrDiag[2] = {};
    int32_t phyErr = 0;
    uint32_t mcuStatus = 0;
    uint32_t mcuCtrl = 0;
    uint32_t sharedOff = 0;
    uint8_t  rxEqUsed = 0u;
    bool     phyReverse = false;
    bool     phyTbt3 = false;   // the PHY runs with the Thunderbolt 3 values
    uint32_t presetCmd = 0;
    uint32_t presetMbox = 0;
    uint32_t connectCmd = 0;
    uint32_t connectMbox = 0;
    uint32_t portIdx = 0;
    bool powered = false;
    bool phyOn = false;
    bool mcuRunning = false;
    bool presetAcked = false;
    bool connected = false;
    int32_t restored = -1; // shared PHY registers written back at power-off
    QmpSnapshot phySaved{};
    SidebandSnapshot pinsSaved{};
};

// Bus 契约:
//   gccRd/gccWr, tcsrRd/tcsrWr, rtrRd/rtrWr, tlmmRd/tlmmWr,
//   phyRd/phyWr, auxRd/auxWr, hasAux(), votePhyRails(), udelay(us), regPicture(port, point, usb4PhyOn)
template <class Bus, class Hash>
inline int32_t r1ColdStartPort(Bus &bus, uint32_t portIdx, const uint8_t *fw, size_t fwSize, Hash sha256,
                               uint32_t serial, bool reverse, R1BootState &st, uint8_t rxEqOverride = 0u,
                               bool tbt3 = false)
{
    const QmpSnapshot phySaved = st.phySaved; // a restart without a power-off must not copy USB4's own state
    const SidebandSnapshot pinsSaved = st.pinsSaved;
    st = {};
    st.phySaved = phySaved;
    st.pinsSaved = pinsSaved;
    st.portIdx = portIdx;
    const PortRuntimeCfg *cfg = portRuntimeCfg(portIdx);
    if (!cfg) {
        st.step = "bad-port";
        st.err = -4;
        return -4;
    }
    const PortHw &hw = kPorts[portIdx];
    auto fail = [&](const char *step, int32_t code) -> int32_t {
        st.step = step;
        st.err = code;
        return code;
    };

    // 0. 前置校验：固件与 SMEM 序号必须有效
    st.step = "validate";
    if (!serial) return fail("validate-serial", -1);
    if (verifyFirmware(fw, fwSize, sha256) != FirmwareStatus::Verified)
        return fail("validate-fw", -2);
    LocalDrom drom{};
    if (!composePort(serial, uint8_t(portIdx), drom)) return fail("validate-drom", -3);

    auto gccUpd = [&](uint32_t off, uint32_t mask, uint32_t val) {
        const uint32_t cur = bus.gccRd(off);
        bus.gccWr(off, (cur & ~mask) | (val & mask));
    };
    auto rtrUpd = [&](uint32_t off, uint32_t mask, uint32_t val) {
        const uint32_t cur = bus.rtrRd(off);
        bus.rtrWr(off, (cur & ~mask) | (val & mask));
    };
    auto setPhyMux = [&](uint32_t off, uint32_t sel) -> bool {
        gccUpd(off, kPhyMuxMask, sel);
        return (bus.gccRd(off) & kPhyMuxMask) == (sel & kPhyMuxMask);
    };
    auto configRcg = [&](uint32_t cmdOff, uint32_t cfgVal) -> bool {
        bus.gccWr(cmdOff + 4u, cfgVal);
        gccUpd(cmdOff, kRcgrUpdate, kRcgrUpdate);
        for (unsigned i = 0; i < 200u; ++i) {
            if ((bus.gccRd(cmdOff) & kRcgrUpdate) == 0u) return true;
            bus.udelay(5u);
        }
        return false;
    };
    auto enableCbcr = [&](uint32_t off, bool skipHalt = false) -> bool {
        gccUpd(off, kCbcrEnable, kCbcrEnable);
        if (skipHalt) { bus.udelay(5u); return true; }
        for (unsigned i = 0; i < 2000u; ++i) {
            if ((bus.gccRd(off) & kCbcrClkOff) == 0u) return true;
            bus.udelay(50u);
        }
        return false;
    };

    // 1. 红线 1：释放 GCC_PCIE_0_TUNNEL_BCR (0xA0000)
    st.step = "tunnel-bcr";
    uint32_t tbcr = bus.gccRd(hw.pcieTunnelBcr);
    if (tbcr == 0xFFFFFFFFu) return fail("tunnel-bcr-read", -10);
    if (tbcr & kBcrAssert) {
        bus.gccWr(hw.pcieTunnelBcr, tbcr & ~kBcrAssert);
        bus.udelay(10u);
        if (bus.gccRd(hw.pcieTunnelBcr) & kBcrAssert) return fail("tunnel-bcr-stuck", -11);
    }

    // 2. 红线 2：确保 phy_sys_clk_src (+0x0E4) 处于内部源 0
    st.step = "sys-mux-0";
    if (!setPhyMux(hw.gccBase + kOffPhySysMux, kSysMuxInternal))
        return fail("sys-mux-0-stuck", -12);

    // 3. 使能 GCC_USB4_0_GDSC
    st.step = "gdsc-on";
    uint32_t gdscr = bus.gccRd(hw.gccBase + kOffGdscr);
    if (gdscr == 0xFFFFFFFFu) return fail("gdsc-read", -13);
    bus.gccWr(hw.gccBase + kOffGdscr, gdscr & ~kGdscSwCollapse);
    st.powered = true;
    bool on = false;
    for (unsigned i = 0; i < 1000u; ++i) {
        st.gdscr = bus.gccRd(hw.gccBase + kOffGdscr);
        st.cfgGdscr = bus.gccRd(hw.gccBase + kOffCfgGdscr);
        if (st.gdscr != 0xFFFFFFFFu && st.cfgGdscr != 0xFFFFFFFFu &&
            (st.gdscr & kGdscPwrOn) && (st.cfgGdscr & kCfgGdscPwrUpComplete)) {
            on = true;
            break;
        }
        bus.udelay(50u);
    }
    if (!on) return fail("gdsc-timeout", -14);

    // 4. 配 RCG 并开 6 路核心时钟（主动投票锁定 GPLL8/GPLL7，未锁则回退 BI_TCXO）
    st.step = "core-clocks";
    uint32_t pllVote = bus.gccRd(kGccGpllVoteOff);
    uint32_t gpll8Mode = bus.gccRd(0x00008000u);
    uint32_t gpll7Mode = bus.gccRd(0x00007000u);
    bool gpll8Locked = (gpll8Mode != 0xFFFFFFFFu && (gpll8Mode & (1u << 31))) ||
                       (pllVote != 0xFFFFFFFFu && (pllVote & kGpll8VoteBit));
    bool gpll7Locked = (gpll7Mode != 0xFFFFFFFFu && (gpll7Mode & (1u << 31))) ||
                       (pllVote != 0xFFFFFFFFu && (pllVote & kGpll7VoteBit));
    const uint32_t gpllBefore = ((gpll8Mode != 0xFFFFFFFFu && (gpll8Mode & (1u << 31))) ? 2u : 0u) |
                                ((gpll7Mode != 0xFFFFFFFFu && (gpll7Mode & (1u << 31))) ? 1u : 0u);
    if ((!gpll8Locked || !gpll7Locked) && pllVote != 0xFFFFFFFFu) {
        bus.gccWr(kGccGpllVoteOff, pllVote | kGpll8VoteBit | kGpll7VoteBit);
        for (unsigned i = 0; i < 100u; ++i) {
            gpll8Mode = bus.gccRd(0x00008000u);
            gpll7Mode = bus.gccRd(0x00007000u);
            const bool l8 = (gpll8Mode != 0xFFFFFFFFu && (gpll8Mode & (1u << 31)));
            const bool l7 = (gpll7Mode != 0xFFFFFFFFu && (gpll7Mode & (1u << 31)));
            if (l8 && l7) break;
            bus.udelay(50u);
        }
        gpll8Locked = (gpll8Mode != 0xFFFFFFFFu && (gpll8Mode & (1u << 31)));
        gpll7Locked = (gpll7Mode != 0xFFFFFFFFu && (gpll7Mode & (1u << 31)));
    }
    const uint32_t gpllAfter = (gpll8Locked ? 2u : 0u) | (gpll7Locked ? 1u : 0u);
    st.gpllDiag  = (gpllAfter << 16) | gpllBefore;
    st.masterCfg = gpll8Locked ? ((2u << 8) | 3u) : kCfgRcgrBiTcxoDiv1; // 350 MHz (GPLL8/2) vs 19.2 MHz；175 MHz 时 NVMe 顺序吞吐减半（2026-12-21 实测）
    st.tmuCfg    = gpll7Locked ? ((2u << 8) | 7u) : kCfgRcgrBiTcxoDiv1; // 250 MHz vs 19.2 MHz
    if (!configRcg(hw.gccBase + kOffMasterCmdRcgr, st.masterCfg) ||
        !configRcg(hw.gccBase + kOffTmuCmdRcgr, st.tmuCfg) ||
        !configRcg(hw.gccBase + kOffSbIfCmdRcgr, kCfgRcgrBiTcxoDiv1))
        return fail("rcg-timeout", -15);

    const uint32_t coreClks[6] = {
        hw.gccBase + kOffCfgAhbCbcr, hw.gccBase + kOffSysCbcr, hw.gccBase + kOffMasterCbcr,
        hw.gccBase + kOffAggreAxiCbcr, hw.gccBase + kOffTmuCbcr, hw.gccBase + kOffSbIfCbcr,
    };
    for (unsigned i = 0; i < 6u; ++i) {
        if (!enableCbcr(coreClks[i], false))
            return fail("core-clk-timeout", -16 - int32_t(i));
    }
    // 尝试使能 Aggre USB NOC / USB South AXI 时钟（仅告警记录，不阻断启动）
    auto ensureNocAxiClk = [&](uint32_t off) -> uint32_t {
        uint32_t v = bus.gccRd(off);
        if (v == 0xFFFFFFFFu) return v;
        if ((v & kCbcrEnable) == 0u) {
            bus.gccWr(off, v | kCbcrEnable);
            for (unsigned i = 0; i < 40u; ++i) {
                v = bus.gccRd(off);
                if (v == 0xFFFFFFFFu || (v & kCbcrClkOff) == 0u) break;
                bus.udelay(50u);
            }
        }
        return bus.gccRd(off);
    };
    (void)ensureNocAxiClk(kGccAggreUsbNocAxiCbcr);
    if (portIdx >= 1u) {
        st.usbSouthAxiCbcr = ensureNocAxiClk(kGccAggreNocUsbSouthAxiCbcr);
    } else {
        st.usbSouthAxiCbcr = bus.gccRd(kGccAggreNocUsbSouthAxiCbcr);
    }

    // 5. 检查冷态所有者（先释放 BCR 如被置位）
    st.step = "core-bcr";
    if (bus.gccRd(hw.gccBase + kOffBcr) & kBcrAssert) {
        gccUpd(hw.gccBase + kOffBcr, kBcrAssert, 0u);
        bus.udelay(10u);
    }

    st.step = "owner-check";
    st.mcuCtrl = bus.rtrRd(kRouterMcuCtrl);
    st.mcuStatus = bus.rtrRd(kRouterMcuStatus);
    st.sharedOff = bus.rtrRd(kRouterMcuShared);
    st.presetMbox = bus.rtrRd(kRouterMcuCommand);
    const uint32_t mcuIrqEn = bus.rtrRd(kRouterMcuIrqEnable);
    st.hostCaps = bus.rtrRd(kRouterNhiHostCaps);
    if (st.mcuCtrl || st.mcuStatus || st.sharedOff || st.presetMbox || mcuIrqEn)
        return fail("owner-busy", -25);
    if (st.hostCaps != 3u)
        return fail("owner-bad-caps", -26);

    // 6. PHY_PREPARE：先确认 USB30 / USB_PHY GDSC 已 PWR_ON，避免无电访问 QMP 挂死
    st.step = "phy-domain-check";
    st.usb30Gdscr = bus.gccRd(cfg->usb30Gdscr);
    st.phyGdscr   = bus.gccRd(cfg->phyGdscr);
    if (st.usb30Gdscr == 0xFFFFFFFFu || !(st.usb30Gdscr & kGdscPwrOn) ||
        st.phyGdscr == 0xFFFFFFFFu || !(st.phyGdscr & kGdscPwrOn))
        return fail("phy-domain-off", -29);
    st.step = "phy-prepare";
    // 先投票开启 QMP 模拟供电（Port 0=ldoj1, Port 2=ldod2; 共享 ldoj2 + xo.lvl）
    st.rpmhVoteMask = bus.votePhyRails();
    if ((st.rpmhVoteMask & 0x3u) != 0x3u)
        return fail("phy-rails", -28);
    if (cfg->tcsrClkrefOff != 0u) {
        const uint32_t cr = bus.tcsrRd(cfg->tcsrClkrefOff);
        if (cr != 0xFFFFFFFFu && !(cr & 1u))
            bus.tcsrWr(cfg->tcsrClkrefOff, cr | 1u);
    }
    bus.udelay(2000u);
    // 确认 USB3PHY_PHY / USB4PHY_PHY 两个 BCR 未被置位
    if (bus.gccRd(cfg->usb3PhyPhyBcr) & kBcrAssert) {
        gccUpd(cfg->usb3PhyPhyBcr, kBcrAssert, 0u);
        bus.udelay(20u);
    }
    if (bus.gccRd(cfg->usb4PhyBcr) & kBcrAssert) {
        gccUpd(cfg->usb4PhyBcr, kBcrAssert, 0u);
        bus.udelay(20u);
    }
    // 确保 QMP Combo PHY 必需的 USB3 AUX / COM_AUX / PIPE 与 P2RR2P 时钟就绪
    configRcg(cfg->usb3AuxCmdRcgr, kCfgRcgrBiTcxoDiv1);
    enableCbcr(cfg->usb3AuxCbcr, false);
    enableCbcr(cfg->usb3ComAuxCbcr, false);
    enableCbcr(cfg->usb3PipeCbcr, true);
    setPhyMux(cfg->p2rr2pMuxOff, 0u);
    enableCbcr(hw.gccBase + kOffPhyP2rr2pCbcr, true);
    enableCbcr(hw.gccBase + kOffPhyUsbPipeCbcr, true);
    st.phyAuxCbcr    = bus.gccRd(cfg->usb3AuxCbcr);
    st.phyComAuxCbcr = bus.gccRd(cfg->usb3ComAuxCbcr);
    bus.regPicture(portIdx, "before", false);
    (void)qmpSaveShared(bus, st.phySaved);
    saveSidebandPins(bus, portIdx, st.pinsSaved);
    st.phyErr = qmpUsb4Prepare(bus, st.phyMode, st.phyClamp);
    if (st.phyErr) return fail("phy-prepare", -30 + st.phyErr);

    // 7. TLMM 侧带引脚 prepare
    st.step = "tlmm-prepare";
    applySidebandPin(bus, portIdx, SbPinStep::RxPrepare);
    applySidebandPin(bus, portIdx, SbPinStep::TxbPrepare);
    applySidebandPin(bus, portIdx, SbPinStep::TxaPrepare);

    // 8. RX0/RX1 切到 REFERENCE(2)
    st.step = "rx-ref";
    gccUpd(hw.gccBase + kOffPhyRx0Cbcr, kCbcrEnable, 0u);
    gccUpd(hw.gccBase + kOffPhyRx1Cbcr, kCbcrEnable, 0u);
    if (!setPhyMux(hw.gccBase + kOffPhyRx0Mux, kRxMuxRef) ||
        !setPhyMux(hw.gccBase + kOffPhyRx1Mux, kRxMuxRef))
        return fail("rx-ref-mux", -35);
    enableCbcr(hw.gccBase + kOffPhyRx0Cbcr, true);
    enableCbcr(hw.gccBase + kOffPhyRx1Cbcr, true);

    // 9. MISC / EXTRA / DP 复位脉冲（Port 2 无 extraPhyReset，绝不盲写）
    st.step = "reset-pulse";
    bus.gccWr(hw.miscBcr, kMiscAllMask);
    bus.udelay(100u);
    if (cfg->extraPhyReset != 0u)
        gccUpd(cfg->extraPhyReset, kBcrAssert, kBcrAssert);
    gccUpd(cfg->dp0PhyBcr, kBcrAssert, kBcrAssert);
    bus.udelay(1u);
    gccUpd(cfg->dp0PhyBcr, kBcrAssert, 0u);
    if (cfg->extraPhyReset != 0u)
        gccUpd(cfg->extraPhyReset, kBcrAssert, 0u);
    bus.udelay(100u);
    bus.gccWr(hw.miscBcr, 0u);

    // 10. SYS_READY 等待 sys_clk CLK_OFF==0
    st.step = "sys-ready";
    if (!enableCbcr(hw.gccBase + kOffSysCbcr, false))
        return fail("sys-ready-timeout", -36);

    // 11. RX0/RX1 切回 PHY(0)
    st.step = "rx-phy";
    gccUpd(hw.gccBase + kOffPhyRx0Cbcr, kCbcrEnable, 0u);
    gccUpd(hw.gccBase + kOffPhyRx1Cbcr, kCbcrEnable, 0u);
    if (!setPhyMux(hw.gccBase + kOffPhyRx0Mux, kRxMuxPhy) ||
        !setPhyMux(hw.gccBase + kOffPhyRx1Mux, kRxMuxPhy))
        return fail("rx-phy-mux", -37);
    enableCbcr(hw.gccBase + kOffPhyRx0Cbcr, true);
    enableCbcr(hw.gccBase + kOffPhyRx1Cbcr, true);

    // 12. 清除侧带状态 0x1200C BIT(31) + 10ms
    st.step = "clear-1200c";
    bool sbOk = false;
    for (unsigned i = 0; i < 12u; ++i) {
        st.sb1200c = bus.rtrRd(kRouterSb1200c);
        if (!(st.sb1200c & (1u << 31))) { sbOk = true; break; }
        rtrUpd(kRouterSb1200c, 1u << 31, 0u);
        bus.udelay(1u);
    }
    if (!sbOk) return fail("clear-1200c-timeout", -38);
    bus.udelay(10000u);

    // 13. TLMM 侧带引脚切到 active
    st.step = "tlmm-active";
    applySidebandPin(bus, portIdx, SbPinStep::RxActive);
    applySidebandPin(bus, portIdx, SbPinStep::TxbActive);
    applySidebandPin(bus, portIdx, SbPinStep::TxaActive);

    // 14. 桥接与 USB PIPE 复位握手（bit 3）
    st.step = "pipe-reset";
    rtrUpd(kRouterBridge81000, 1u, 1u);
    gccUpd(hw.miscBcr, kMiscPipeBit, kMiscPipeBit);
    bus.udelay(1100u);
    rtrUpd(kRouterBridge81018, 1u, 1u);
    gccUpd(hw.miscBcr, kMiscPipeBit, 0u);
    bus.udelay(1100u);
    rtrUpd(kRouterBridge81000, 1u, 0u);

    // 15. 上传两段固件到 uc_ram (0x13000 / 0x1B000) 并逐字回读校验
    st.step = "fw-upload";
    bus.rtrWr(kRouterMcuCtrl, 0u);
    struct Span { uint32_t src, dst, bytes; };
    constexpr Span spans[2] = { { 8u, 0x13000u, 31360u }, { 31376u, 0x1B000u, 9440u } };
    for (const Span &s : spans) {
        for (uint32_t o = 0; o < s.bytes; o += 4u)
            bus.rtrWr(s.dst + o, fwWord(fw + s.src + o));
    }
    (void)bus.rtrRd(kRouterMcuCtrl); // 刷 posted write
    for (const Span &s : spans) {
        for (uint32_t o = 0; o < s.bytes; o += 4u) {
            if (bus.rtrRd(s.dst + o) != fwWord(fw + s.src + o))
                return fail("fw-readback", -40);
        }
    }

    // 16. SYS_MEMORY_FORCE / TCSR_ROUTE BIT(0) / PIPE_HWCG_OFF / 0x81004 / 定时器
    st.step = "route-and-timers";
    gccUpd(hw.gccBase + kOffSysCbcr, kCbcrMemForce, kCbcrMemForce);
    const uint32_t tr = bus.tcsrRd(kTcsrRouteOff);
    bus.tcsrWr(kTcsrRouteOff, tr | (1u << hw.tcsrRouteBit));
    gccUpd(hw.gccBase + kOffPhyUsbPipeCbcr, kCbcrHwCtl, 0u);
    rtrUpd(kRouterBridge81004, 1u, 1u);
    rtrUpd(kRouterTimer80c8, 0xFFFF0000u, 0x00040000u);
    rtrUpd(kRouterTimer80c8, 0x0000FFFFu, 0u);
    bus.rtrWr(kRouterTimer8148, 250000u);
    bus.rtrWr(kRouterTimer8144, 4000u);

    // 17. 写入 UID (0x801C/0x8020) 与 116 B DROM (0x20F20) 并逐字回读校验
    st.step = "drom-write";
    bus.rtrWr(kRouterUidHigh, fwWord(drom.data + 5));
    bus.rtrWr(kRouterUidLow, fwWord(drom.data + 1));
    for (uint32_t o = 0; o < sizeof(drom.data); o += 4u)
        bus.rtrWr(kRouterDromOff + o, fwWord(drom.data + o));
    for (uint32_t o = 0; o < sizeof(drom.data); o += 4u) {
        if (bus.rtrRd(kRouterDromOff + o) != fwWord(drom.data + o))
            return fail("drom-readback", -42);
    }

    // 18. 启动 QMP Combo PHY USB4 子 PHY (PHY_COMPOSITE)
    st.step = "phy-power-on";
    bus.phyWr(kQmpPcsAonOff + kPcsAonUsb4Clamp, kClampEnBit);
    gccUpd(cfg->usb3PhyBcr, kBcrAssert, kBcrAssert);
    gccUpd(cfg->dp0PhyBcr, kBcrAssert, kBcrAssert);
    bus.udelay(20u);
    gccUpd(cfg->dp0PhyBcr, kBcrAssert, 0u);
    gccUpd(cfg->usb3PhyBcr, kBcrAssert, 0u);
    bus.udelay(20u);
    configRcg(cfg->usb3AuxCmdRcgr, kCfgRcgrBiTcxoDiv1);
    enableCbcr(cfg->usb3AuxCbcr, false);
    enableCbcr(cfg->usb3ComAuxCbcr, false);
    enableCbcr(cfg->usb3PipeCbcr, true);
    setPhyMux(cfg->p2rr2pMuxOff, 0u);
    enableCbcr(hw.gccBase + kOffPhyP2rr2pCbcr, true);
    st.phyAuxCbcr     = bus.gccRd(cfg->usb3AuxCbcr);
    st.phyComAuxCbcr  = bus.gccRd(cfg->usb3ComAuxCbcr);
    st.phyPipeDiag[0] = bus.gccRd(cfg->usb3PipeCbcr);
    st.phyPipeDiag[1] = bus.gccRd(cfg->usb34PipeMux);
    st.phyPipeDiag[2] = bus.gccRd(cfg->p2rr2pMuxOff);
    st.phyPipeDiag[3] = bus.gccRd(hw.gccBase + kOffPhyP2rr2pCbcr);
    st.phyBcrDiag[0]  = bus.gccRd(cfg->usb3PhyPhyBcr);
    st.phyBcrDiag[1]  = bus.gccRd(cfg->usb4PhyBcr);
    st.phyClamp = bus.phyRd(kQmpPcsAonOff + kPcsAonUsb4Clamp);
    if (st.phyClamp == 0xFFFFFFFFu || (st.phyClamp & kClampEnBit) == 0u) {
        bus.phyWr(kQmpPcsAonOff + kPcsAonUsb4Clamp, kClampEnBit);
        st.phyClamp = bus.phyRd(kQmpPcsAonOff + kPcsAonUsb4Clamp);
        if (st.phyClamp == 0xFFFFFFFFu || (st.phyClamp & kClampEnBit) == 0u) {
            st.phyErr = -3;
            return fail("phy-reclamp", -50 + st.phyErr);
        }
    }
    QmpPowerDiag phyDiag{};
    const uint8_t rxEq = (rxEqOverride != 0u) ? rxEqOverride : cfg->boardRxEq;
    st.rxEqUsed = rxEq;
    st.phyReverse = reverse;
    st.phyTbt3 = tbt3;
    st.phyErr = qmpUsb4PowerOn(bus, rxEq, reverse, tbt3, phyDiag);
    st.phyPcsStatus    = phyDiag.pcsStatus;
    st.phySerdesCmn    = phyDiag.cmnStatus;
    st.phySerdesCReady = phyDiag.cReadyStatus;
    st.phyComModeAfter = phyDiag.comMode;
    if (st.phyErr) return fail("phy-power-on", -50 + st.phyErr);
    st.phyOn = true;
    bus.regPicture(portIdx, "phy-on", true);

    // 19. 使能适配器组 (clear 0xD000 bits[23:21] & 0xD064 bit6)
    st.step = "adapter-enable";
    rtrUpd(kRouterPortGrpD000, 1u << 23, 0u);
    rtrUpd(kRouterPortGrpD000, 1u << 22, 0u);
    rtrUpd(kRouterPortGrpD000, 1u << 21, 0u);
    rtrUpd(kRouterPortGrpD064, 1u << 6, 0u);

    // 20. 拉起 MCU_CTRL.RUN=1 并轮询 MCU_STATUS BIT(24) (上限 1s，步进 5ms)
    st.step = "mcu-start";
    rtrUpd(kRouterHostControl, kMcuReadyBit, 0u);
    rtrUpd(kRouterMcuCtrl, kMcuRunBit, kMcuRunBit);
    bool ready = false;
    for (unsigned i = 0; i <= 200u; ++i) {
        st.mcuStatus = bus.rtrRd(kRouterMcuStatus);
        if (st.mcuStatus != 0xFFFFFFFFu && (st.mcuStatus & kMcuReadyBit)) {
            ready = true;
            break;
        }
        bus.udelay(5000u);
    }
    st.mcuCtrl = bus.rtrRd(kRouterMcuCtrl);
    if (!ready) {
        rtrUpd(kRouterMcuCtrl, kMcuRunBit, 0u);
        return fail("mcu-ready-timeout", -90);
    }
    st.sharedOff = bus.rtrRd(kRouterMcuShared);
    if ((st.sharedOff & 3u) || st.sharedOff > 0xF000u - 12u) {
        rtrUpd(kRouterMcuCtrl, kMcuRunBit, 0u);
        return fail("mcu-bad-shared", -91);
    }
    st.mcuRunning = true;

    // 21. 下发板级 Type-C Preset 命令（cmd = 2 | (preset << 8)）
    st.step = "mcu-preset";
    st.presetCmd = 2u | (uint32_t(cfg->mcuPreset) << 8);
    if (bus.rtrRd(kRouterMcuCommand) != 0u)
        return fail("mcu-mbox-busy", -92);
    bus.rtrWr(kRouterMcuCommand, st.presetCmd);
    bool acked = false;
    for (unsigned i = 0; i < 10000u; ++i) {
        st.presetMbox = bus.rtrRd(kRouterMcuCommand);
        if (st.presetMbox == 0u) { acked = true; break; }
        bus.udelay(5u);
    }
    if (!acked) return fail("mcu-preset-timeout", -93);
    st.presetAcked = true;

    st.step = "ready";
    st.err = 0;
    return 0;
}

template <class Bus, class Hash>
inline int32_t r1ColdStartPort0(Bus &bus, const uint8_t *fw, size_t fwSize, Hash sha256,
                                uint32_t serial, bool reverse, R1BootState &st)
{
    return r1ColdStartPort(bus, 0u, fw, fwSize, sha256, serial, reverse, st);
}

// 雷电 2 / 3 / 4 多协议多速率协商定义（依据 qcom-usb4-typec.c 规格）
enum class LinkProtoMode : uint8_t {
    Tbt3 = 0u, // 兼容 Thunderbolt 3 及经转接器的 Thunderbolt 2
    Usb4 = 1u, // 兼容 USB4 / Thunderbolt 4
};

struct LinkNegotiationStep {
    LinkProtoMode mode;
    bool gen3;
    uint16_t waitMs;
    const char *label;
};

inline uint32_t encodeMcuConnectCmd(LinkProtoMode mode, uint8_t orientation, bool gen3, bool activeRetimer)
{
    return 1u | (uint32_t(mode) << 8) | ((uint32_t(orientation) & 1u) << 9) |
           (1u << 10) | ((activeRetimer ? 1u : 0u) << 11) | ((gen3 ? 1u : 0u) << 13);
}

// tbt3NoGen3: this Thunderbolt 3 device did not answer at 20 Gb/s per lane.
inline unsigned buildNegotiationPlan(uint16_t panSvid, bool preferGen3, LinkNegotiationStep out[5], bool tbt3NoGen3 = false)
{
    if (!out) return 0u;
    if (panSvid == 0x8087u) {
        // Thunderbolt 3 / 经转接器 Thunderbolt 2
        if (tbt3NoGen3) {
            out[0] = { LinkProtoMode::Tbt3, false, 2200u, "tbt3-gen2" };
            out[1] = { LinkProtoMode::Tbt3, false, 2200u, "tbt3-gen2-r" };
            return 2u;
        }
        out[0] = { LinkProtoMode::Tbt3, true,  1800u, "tbt3-gen3" };
        out[1] = { LinkProtoMode::Tbt3, false, 2200u, "tbt3-gen2" };
        out[2] = { LinkProtoMode::Tbt3, false, 2200u, "tbt3-gen2-r" };
        out[3] = { LinkProtoMode::Usb4, false, 2200u, "usb4-gen2" };
        return 4u;
    }
    if (preferGen3) {
        out[0] = { LinkProtoMode::Usb4, true,  2200u, "usb4-gen3" };
        out[1] = { LinkProtoMode::Usb4, true,  3000u, "usb4-gen3-r" };
        out[2] = { LinkProtoMode::Usb4, false, 2200u, "usb4-gen2" };
        out[3] = { LinkProtoMode::Tbt3, true,  1800u, "tbt3-gen3" };
        out[4] = { LinkProtoMode::Tbt3, false, 2000u, "tbt3-gen2" };
        return 5u;
    }
    out[0] = { LinkProtoMode::Usb4, false, 2200u, "usb4-gen2" };
    out[1] = { LinkProtoMode::Usb4, false, 2200u, "usb4-gen2-r" };
    out[2] = { LinkProtoMode::Tbt3, true,  1800u, "tbt3-gen3" };
    out[3] = { LinkProtoMode::Tbt3, false, 2000u, "tbt3-gen2" };
    return 4u;
}

inline uint32_t calcNegotiatedSpeedGbps(uint32_t laneCs1)
{
    const uint32_t state = (laneCs1 >> 26) & 0xFu;
    if (state != 2u) return 0u; // 非 CL0
    const uint32_t speed = (laneCs1 >> 16) & 0xFu;
    const uint32_t width = (laneCs1 >> 20) & 0x3Fu;
    const uint32_t lanes = (width >= 2u) ? 2u : 1u;
    const uint32_t perLane = (speed == 4u) ? 20u : ((speed == 8u || speed == 2u) ? 10u : 0u);
    return perLane * lanes;
}

template <class Bus>
inline int32_t r1McuConnectMode(Bus &bus, LinkProtoMode mode, uint8_t orientation, bool gen3, bool activeRetimer, R1BootState &st)
{
    if (!st.mcuRunning) return -1;
    st.connectCmd = encodeMcuConnectCmd(mode, orientation, gen3, activeRetimer);
    if (bus.rtrRd(kRouterMcuCommand) != 0u) return -2;
    bus.rtrWr(kRouterMcuCommand, st.connectCmd);
    for (unsigned i = 0; i < 2000u; ++i) {
        st.connectMbox = bus.rtrRd(kRouterMcuCommand);
        if (st.connectMbox == 0u) {
            st.connected = true;
            return 0;
        }
        bus.udelay(1000u);
    }
    return -3;
}

template <class Bus>
inline int32_t r1McuConnect(Bus &bus, uint8_t orientation, bool gen3, bool activeRetimer, R1BootState &st)
{
    return r1McuConnectMode(bus, LinkProtoMode::Usb4, orientation, gen3, activeRetimer, st);
}

template <class Bus>
inline int32_t r1McuDisconnect(Bus &bus, R1BootState &st)
{
    if (!st.mcuRunning) { st.connected = false; return 0; }
    if (bus.rtrRd(kRouterMcuCommand) != 0u) return -1;
    bus.rtrWr(kRouterMcuCommand, 6u);
    for (unsigned i = 0; i < 500u; ++i) {
        if (bus.rtrRd(kRouterMcuCommand) == 0u) {
            st.connected = false;
            return 0;
        }
        bus.udelay(1000u);
    }
    st.connected = false;
    return -2;
}

// Router MMIO without its clocks hangs the bus and the machine resets (measured 2026-12-22: a start that had failed at the
// system clock, then a display plugged into the port). Ask the clock controller first; that is always reachable.
template <class Bus>
inline bool routerReachable(Bus &bus, uint32_t portIdx)
{
    if (portIdx >= kPortCount) return false;
    const uint32_t base = kPorts[portIdx].gccBase;
    const uint32_t gdscr = bus.gccRd(base + kOffGdscr);
    if (gdscr == 0xFFFFFFFFu || !(gdscr & kGdscPwrOn) || (gdscr & kGdscSwCollapse)) return false;
    if (bus.gccRd(base + kOffBcr) & kBcrAssert) return false;
    const uint32_t clocks[] = { kOffCfgAhbCbcr, kOffSysCbcr, kOffMasterCbcr, kOffAggreAxiCbcr };
    for (uint32_t clk : clocks) {
        const uint32_t v = bus.gccRd(base + clk);
        if (!(v & kCbcrEnable) || (v & kCbcrClkOff)) return false;
    }
    return true;
}

// Variations of the stop, to find out which step leaves the system clock without a source. 0 = the v5 order.
static constexpr uint32_t kOffHoldMisc    = 1u << 0; // hold the eleven MISC resets while the PHY goes down
static constexpr uint32_t kOffNoPhyBack   = 1u << 1; // leave the PHY off: no reset pulse, no USB3 / DP set-up
static constexpr uint32_t kOffNoCoreReset = 1u << 2; // no router core reset pulse
static constexpr uint32_t kOffRouteFirst  = 1u << 3; // clear the route while the PHY clock still runs

template <class Bus>
inline void r1PowerOffPort(Bus &bus, uint32_t portIdx, R1BootState &st, uint32_t mode = kOffHoldMisc)
{
    const PortRuntimeCfg *cfg = portRuntimeCfg(portIdx);
    if (!cfg) return;
    const PortHw &hw = kPorts[portIdx];
    auto gccUpd = [&](uint32_t off, uint32_t mask, uint32_t val) {
        const uint32_t cur = bus.gccRd(off);
        bus.gccWr(off, (cur & ~mask) | (val & mask));
    };
    auto rtrUpd = [&](uint32_t off, uint32_t mask, uint32_t val) {
        const uint32_t cur = bus.rtrRd(off);
        bus.rtrWr(off, (cur & ~mask) | (val & mask));
    };

    if (st.powered) {
        // 1. 停止 MCU 并清零共享偏移/邮箱/中断使能，保障下次冷启动 owner-check 通过
        if (routerReachable(bus, portIdx)) {
            rtrUpd(kRouterMcuCtrl, kMcuRunBit, 0u);
            rtrUpd(kRouterHostControl, kMcuReadyBit, 0u);
            bus.rtrWr(kRouterMcuShared, 0u);
            bus.rtrWr(kRouterMcuCommand, 0u);
            bus.rtrWr(kRouterMcuIrqEnable, 0u);
            (void)bus.rtrRd(kRouterHostControl);
        }
        st.mcuRunning = false;
        st.presetAcked = false;
        st.connected = false;

        if (mode & kOffHoldMisc) {
            bus.gccWr(hw.miscBcr, kMiscAllMask);
            bus.udelay(100u);
        }
        if (mode & kOffRouteFirst) {
            bus.tcsrWr(kTcsrRouteOff, bus.tcsrRd(kTcsrRouteOff) & ~(1u << hw.tcsrRouteBit));
            (void)bus.tcsrRd(kTcsrRouteOff);
            bus.udelay(100u);
        }

        // 2. RX 时钟切回 REFERENCE，关闭 PHY
        gccUpd(hw.gccBase + kOffPhyRx0Cbcr, kCbcrEnable, 0u);
        gccUpd(hw.gccBase + kOffPhyRx1Cbcr, kCbcrEnable, 0u);
        gccUpd(hw.gccBase + kOffPhyRx0Mux, kPhyMuxMask, kRxMuxRef);
        gccUpd(hw.gccBase + kOffPhyRx1Mux, kPhyMuxMask, kRxMuxRef);
        if (st.phyOn) {
            qmpUsb4PowerOff(bus);
            st.phyOn = false;
        }
        applySidebandPin(bus, portIdx, SbPinStep::Safe);

        // 3. 清路由与 memory force
        const uint32_t tr = bus.tcsrRd(kTcsrRouteOff);
        bus.tcsrWr(kTcsrRouteOff, tr & ~(1u << hw.tcsrRouteBit));
        gccUpd(hw.gccBase + kOffSysCbcr, kCbcrMemForce, 0u);

        // 4. 红线 2：确保 phy_sys_clk_src 归 0
        gccUpd(hw.gccBase + kOffPhySysMux, kPhyMuxMask, kSysMuxInternal);

        // 4b. Give the PHY and the sideband pins back to USB3 / DP: same reset pulse as at power-on, then the saved set-up
        restoreSidebandPins(bus, portIdx, st.pinsSaved);
        if (st.phySaved.valid && !(mode & kOffNoPhyBack)) {
            gccUpd(cfg->usb3PhyBcr, kBcrAssert, kBcrAssert);
            gccUpd(cfg->dp0PhyBcr, kBcrAssert, kBcrAssert);
            bus.udelay(20u);
            gccUpd(cfg->dp0PhyBcr, kBcrAssert, 0u);
            gccUpd(cfg->usb3PhyBcr, kBcrAssert, 0u);
            bus.udelay(20u);
            st.restored = qmpRestoreShared(bus, st.phySaved);
        }

        // 5. 脉冲并释放 MISC / PCIE_N_TUNNEL_BCR（绝不带着复位进下电）
        bus.gccWr(hw.miscBcr, 0u);
        gccUpd(hw.pcieTunnelBcr, kBcrAssert, 0u);

        // 5b. Router core reset while its clocks still run, so the next cold start finds an idle controller
        if (!(mode & kOffNoCoreReset)) {
            gccUpd(hw.gccBase + kOffBcr, kBcrAssert, kBcrAssert);
            bus.udelay(100u);
            gccUpd(hw.gccBase + kOffBcr, kBcrAssert, 0u);
            bus.udelay(100u);
        }
        bus.regPicture(portIdx, "stopping", false);

        // 6. 关闭分支时钟
        const uint32_t clks[] = {
            hw.gccBase + kOffPhyRx1Cbcr, hw.gccBase + kOffPhyRx0Cbcr,
            hw.gccBase + kOffPhyUsbPipeCbcr, hw.gccBase + kOffPhyP2rr2pCbcr,
            hw.gccBase + kOffSbIfCbcr, hw.gccBase + kOffTmuCbcr,
            hw.gccBase + kOffAggreAxiCbcr, hw.gccBase + kOffMasterCbcr,
            hw.gccBase + kOffSysCbcr, hw.gccBase + kOffCfgAhbCbcr,
        };
        for (uint32_t off : clks) gccUpd(off, kCbcrEnable, 0u);

        // 7. The GDSC stays on. Once collapsed after real use it did not come back before a reboot (gdsc-timeout, measured
        //    2026-12-22), which left the port without USB4.
        bus.regPicture(portIdx, "off", false);
        st.powered = false;
    }
    st.step = "off";
    st.err = 0;
}

template <class Bus>
inline void r1PowerOffPort0(Bus &bus, R1BootState &st)
{
    r1PowerOffPort(bus, 0u, st);
}

} // namespace x1e_usb4
