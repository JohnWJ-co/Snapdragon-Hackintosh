/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4State.h: USB4 U1 纯 C++ 状态机、掩码守卫、上电/下电/只读探针序列控制与缓存快照格式化。
 * 零内核头依赖，可直接在宿主机编译跑 ASan + UBSan 单测，亦可嵌入 XNU kext。
 *
 * 严格遵循三条硬件红线：
 *   1. 开 GCC_USB4_N_GDSC 前必须先释放 GCC_PCIE_N_TUNNEL_BCR；
 *   2. 关 GDSC 前必须把 phy_sys_clk_src (+0x0E4) 切回内部源 0 并回读确认；
 *   3. 任何 Router MMIO 读取前必须重新回读确认 GDSC PWR_ON + CFG_GDSCR + 8 路时钟 CLK_OFF==0；
 *      sysctl 读取状态仅返回内存缓存，绝不在读取端碰硬件。
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#if !defined(KERNEL)
#include <stdio.h>
#include <string.h>
#endif

#include "X1EUsb4Regs.h"

namespace x1e_usb4 {

enum class Blk {
    Gcc = 0,
    Tcsr = 1,
    Router0 = 2,
    Router1 = 3,
};

enum class PortState : uint8_t {
    Disabled = 0,
    Off = 1,
    PoweringOn = 2,
    OnRefProbe = 3,
    PoweringOff = 4,
    Faulted = 5,
};

enum class ErrorCode : int32_t {
    Ok = 0,
    InvalidPort = -1,
    PortDisabled = -2,
    PortForbidden = -3,     // Port 2 等被策略硬禁止（远程管理网卡）
    WindowUnmapped = -4,
    TunnelBcrStuck = -5,    // 红线 1：PCIe tunnel BCR 未能清零
    SysMuxStuck = -6,       // 红线 2：phy_sys_clk_src 未能切回 0
    GdscPowerOnTimeout = -7,
    GdscPowerOffTimeout = -8,
    TcsrClkrefFailed = -9,
    RcgUpdateTimeout = -10,
    CoreClockTimeout = -11, // 6 路核心时钟之一 CLK_OFF 未归零
    RxMuxMismatch = -12,
    MiscResetStuck = -13,
    PreMmioGateFailed = -14,// 红线 3：访问 Router 前电源/时钟最终门禁失败
    RouterBadRead = -15,    // Router / HOST_CAPS 返回 0xFFFFFFFF 等异常总线值
    InvalidCycleCount = -16,
    DomainBusy = -17,
    ColdMismatch = -18,
};

inline const char *portStateName(PortState st)
{
    switch (st) {
    case PortState::Disabled:    return "DISABLED";
    case PortState::Off:         return "OFF";
    case PortState::PoweringOn:  return "POWERING_ON";
    case PortState::OnRefProbe:  return "ON_REF_PROBE";
    case PortState::PoweringOff: return "POWERING_OFF";
    case PortState::Faulted:     return "FAULTED";
    }
    return "UNKNOWN";
}

inline const char *errorCodeName(ErrorCode err)
{
    switch (err) {
    case ErrorCode::Ok:                  return "OK";
    case ErrorCode::ColdMismatch:        return "COLD_MISMATCH";
    case ErrorCode::InvalidPort:         return "INVALID_PORT";
    case ErrorCode::PortDisabled:        return "PORT_DISABLED";
    case ErrorCode::PortForbidden:       return "PORT_FORBIDDEN_MGMT";
    case ErrorCode::WindowUnmapped:      return "WINDOW_UNMAPPED";
    case ErrorCode::TunnelBcrStuck:      return "TUNNEL_BCR_STUCK";
    case ErrorCode::SysMuxStuck:         return "SYS_MUX_STUCK";
    case ErrorCode::GdscPowerOnTimeout:  return "GDSC_ON_TIMEOUT";
    case ErrorCode::GdscPowerOffTimeout: return "GDSC_OFF_TIMEOUT";
    case ErrorCode::TcsrClkrefFailed:    return "TCSR_CLKREF_FAILED";
    case ErrorCode::RcgUpdateTimeout:    return "RCG_UPDATE_TIMEOUT";
    case ErrorCode::CoreClockTimeout:    return "CORE_CLK_TIMEOUT";
    case ErrorCode::RxMuxMismatch:       return "RX_MUX_MISMATCH";
    case ErrorCode::MiscResetStuck:      return "MISC_RESET_STUCK";
    case ErrorCode::PreMmioGateFailed:   return "PRE_MMIO_GATE_FAILED";
    case ErrorCode::RouterBadRead:       return "ROUTER_BAD_READ";
    case ErrorCode::InvalidCycleCount:   return "INVALID_CYCLE_COUNT";
    case ErrorCode::DomainBusy:          return "DOMAIN_BUSY";
    }
    return "UNKNOWN_ERR";
}

struct HostCaps {
    uint32_t raw = 0;
    uint16_t paths = 0;
    uint8_t verMajor = 0;
    uint8_t verMinor = 0;
    bool valid = false;
};

inline HostCaps decodeHostCaps(uint32_t raw)
{
    HostCaps c{};
    c.raw = raw;
    if (raw == 0xFFFFFFFFu || raw == 0x00000000u) {
        c.valid = false;
        return c;
    }
    c.paths = static_cast<uint16_t>(raw & 0x7FFu);
    c.verMajor = static_cast<uint8_t>((raw >> 16) & 0x7u);
    c.verMinor = static_cast<uint8_t>((raw >> 19) & 0x1Fu);
    c.valid = (c.paths > 0u);
    return c;
}

// 状态机可模拟 0/1，真机入口另用 experimentMask 限制为 0 号口。
inline uint32_t sanitizePortMask(uint32_t rawMask)
{
    return rawMask & kU1AllowedMask;
}

inline bool isPortRejectedForMgmt(uint32_t rawMask)
{
    return (rawMask & (1u << 2)) != 0u;
}

// 真机 R0：管理网卡在 Port 1，Port 2 同样保留。未知位不能折回 Port 0。
inline uint32_t experimentMask(uint32_t raw) { return raw == 1u ? 1u : 0u; }

struct PortSnapshot {
    PortState state = PortState::Disabled;
    ErrorCode lastErr = ErrorCode::Ok;
    uint32_t powerOnCount = 0;
    uint32_t powerOffCount = 0;
    uint32_t cyclePassCount = 0;
    uint32_t cycleFailCount = 0;

    // 最近一次安全回读到的缓存寄存器值（绝不由 sysctl 直接读硬件填充）
    uint32_t tunnelBcr = 0;
    uint32_t gdscr = 0;
    uint32_t cfgGdscr = 0;
    uint32_t sysMux = 0;
    uint32_t miscBcr = 0;
    uint32_t sb1200c = 0;
    uint32_t mcuStatus = 0;
    uint32_t mcuCtrl = 0;
#if X1E_USB4_COLD_CHECK
    uint32_t mcuShared = 0, mcuCommand = 0;
#endif
    HostCaps hostCaps{};
    bool probeValid = false;
    bool requestedPower = false;
    bool pipeConflict = false;
    uint32_t probeGdscr = 0, probeCfg = 0;
    uint8_t clockReady = 0;
    ErrorCode cleanupErr = ErrorCode::Ok;
    uint8_t clocksRequested = 0;
    bool clkrefRequested = false;
    // P0.1：记录上电前（requestedPower 置位前）的初始值与已发生变更，以及清理是否因失权中止。
    // 不改变 formatStatus() 现有输出格式，确保兼容既有检查工具。
    uint32_t origTunnelBcr = 0;
    uint32_t origSysMux = 0;
    bool tunnelBcrCleared = false;
    bool sysMuxChanged = false;
    bool prePowerDirty = false;
    bool cleanupAbortedNoPerm = false;
};

template <typename Ops>
class Usb4U1Controller {
public:
    static constexpr uint32_t kMaxCycles = 100u;
    static constexpr uint32_t kClockOffsets[8] = {
        kOffCfgAhbCbcr, kOffSysCbcr, kOffMasterCbcr, kOffAggreAxiCbcr,
        kOffTmuCbcr, kOffSbIfCbcr, kOffPhyRx0Cbcr, kOffPhyRx1Cbcr,
    };
    static constexpr uint32_t kGdscPollLoops = 1000u; // 1000 * 50us = 50ms
    static constexpr uint32_t kClkPollLoops = 200u;   // 200 * 5us = 1ms

    explicit Usb4U1Controller(Ops &ops, uint32_t rawBootMask = 0u)
        : ops_(ops), rawMask_(rawBootMask), allowedMask_(sanitizePortMask(rawBootMask))
    {
        for (uint32_t i = 0; i < kPortCount; ++i) {
            if (!kPorts[i].u1Allowed) {
                snaps_[i].state = PortState::Disabled;
                snaps_[i].lastErr = isPortRejectedForMgmt(rawBootMask) ? ErrorCode::PortForbidden : ErrorCode::Ok;
            } else if ((allowedMask_ & (1u << i)) != 0u) {
                snaps_[i].state = PortState::Off;
            } else {
                snaps_[i].state = PortState::Disabled;
            }
        }
    }

    uint32_t rawMask() const { return rawMask_; }
    uint32_t allowedMask() const { return allowedMask_; }

    const PortSnapshot &snapshot(uint32_t port) const
    {
        static const PortSnapshot kInvalid{};
        return (port < kPortCount) ? snaps_[port] : kInvalid;
    }

    // 入口拒绝（未进入硬件循环）也要撤销上一次探针的有效标志。
    void invalidateProbe(uint32_t port, ErrorCode err)
    {
        if (port >= kPortCount || err == ErrorCode::Ok) return;
        snaps_[port].probeValid = false;
        snaps_[port].lastErr = err;
    }

    // 只读预检不产生新的 Router 读数，计数和上一次寄存器值仅保留作历史。
    void beginPreflight()
    {
        snaps_[0].probeValid = false;
        if (!snaps_[0].requestedPower) snaps_[0].lastErr = ErrorCode::Ok;
    }

    ErrorCode powerOnAndProbe(uint32_t port)
    {
        return powerOnAndProbe(port, [] { return true; });
    }

    // 交接版由调用方在每段操作前重新核对本次 PAN 和排他回执。
    template<class Current>
    ErrorCode powerOnAndProbe(uint32_t port, const Current &current)
    {
        ErrorCode err = validatePortAccess(port);
        if (err != ErrorCode::Ok) {
            if (port < kPortCount) snaps_[port].lastErr = err;
            return err;
        }

        const PortHw &hw = kPorts[port];
        PortSnapshot &st = snaps_[port];
        const Blk rblk = routerBlk(port);
        if (st.state == PortState::OnRefProbe) return st.lastErr;
        if (st.requestedPower) return ErrorCode::DomainBusy;
        st.probeValid = false;
        st.pipeConflict = false;
        st.hostCaps = {};
        st.probeGdscr = st.probeCfg = 0;
        st.sb1200c = st.mcuStatus = st.mcuCtrl = 0;
#if X1E_USB4_COLD_CHECK
        st.mcuShared = st.mcuCommand = 0;
#endif
        st.cleanupErr = ErrorCode::Ok;
        st.clocksRequested = 0;
        st.clockReady = 0;
        st.clkrefRequested = false;
        st.origTunnelBcr = 0;
        st.origSysMux = 0;
        st.tunnelBcrCleared = false;
        st.sysMuxChanged = false;
        st.prePowerDirty = false;
        st.cleanupAbortedNoPerm = false;
        if (!ops_.mapped(Blk::Gcc) || !ops_.mapped(rblk) ||
            (hw.tcsrClkrefOff != 0u && !ops_.mapped(Blk::Tcsr))) {
            st.lastErr = ErrorCode::WindowUnmapped;
            return st.lastErr;
        }

        st.state = PortState::PoweringOn;

        // 只读 GCC 预检。已经有电源或时钟请求时，连 Tunnel BCR 也不能改。
        st.gdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffGdscr);
        if ((st.gdscr & (kGdscPwrOn | kGdscSwCollapse)) != kGdscSwCollapse)
            return failPort(st, ErrorCode::DomainBusy);
        auto available = [&] { return current() && pipesUnrequested(hw, st); };
        if (!branchesUnrequested(hw) || !available()) return failPort(st, ErrorCode::DomainBusy);
        // 1. 红线 1：必须先释放 PCIe Tunnel BCR，再请求上电
        uint32_t tbcr = ops_.rd(Blk::Gcc, hw.pcieTunnelBcr);
        if (tbcr == 0xffffffffu) return failPort(st, ErrorCode::TunnelBcrStuck);
        st.origTunnelBcr = tbcr;
        if ((tbcr & kBcrAssert) != 0u) {
            // 紧跟入口 available() 之后；写入一旦发出即标记变更，即便回读异常也必须进入中止核查路径。
            st.tunnelBcrCleared = true;
            st.prePowerDirty = true;
            ops_.wr(Blk::Gcc, hw.pcieTunnelBcr, tbcr & ~kBcrAssert);
            ops_.udelay(10u);
            tbcr = ops_.rd(Blk::Gcc, hw.pcieTunnelBcr);
        }
        st.tunnelBcr = tbcr;
        if (tbcr == 0xffffffffu || (tbcr & kBcrAssert) != 0u)
            return failPort(st, ErrorCode::TunnelBcrStuck);

        // 不复位或关闭已经被固件或其他驱动占用的域。
        st.gdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffGdscr);
        if ((st.gdscr & (kGdscPwrOn | kGdscSwCollapse)) != kGdscSwCollapse)
            return failPort(st, ErrorCode::DomainBusy);
        // 2. 红线 2（上电前预检）：确保 phy_sys_clk_src (+0x0E4) 处于内部源 0
        if (!available()) return failPort(st, ErrorCode::DomainBusy);
        const uint32_t sysRaw = ops_.rd(Blk::Gcc, hw.gccBase + kOffPhySysMux);
        if (sysRaw == 0xffffffffu) return failPort(st, ErrorCode::SysMuxStuck);
        st.origSysMux = sysRaw & kPhyMuxMask;
        if (st.origSysMux != kSysMuxInternal) {
            st.sysMuxChanged = true;
            st.prePowerDirty = true;
            if (!setPhyMux(hw.gccBase + kOffPhySysMux, kSysMuxInternal, &st.sysMux))
                return failPort(st, ErrorCode::SysMuxStuck);
        } else {
            st.sysMux = kSysMuxInternal;
        }

        // 3. 开启 GCC_USB4_N_GDSC
        if (!available() || !branchesUnrequested(hw)) return failPort(st, ErrorCode::DomainBusy);
        uint32_t gdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffGdscr);
        if (ops_.rd(Blk::Gcc, hw.pcieTunnelBcr) & kBcrAssert)
            return failPort(st, ErrorCode::TunnelBcrStuck);
        if ((gdscr & (kGdscPwrOn | kGdscSwCollapse)) != kGdscSwCollapse)
            return failPort(st, ErrorCode::DomainBusy);
        st.requestedPower = true;
        ops_.wr(Blk::Gcc, hw.gccBase + kOffGdscr, gdscr & ~kGdscSwCollapse);
        bool gdscOn = false;
        uint32_t cfg = 0;
        for (uint32_t i = 0; i < kGdscPollLoops; ++i) {
            gdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffGdscr);
            cfg = ops_.rd(Blk::Gcc, hw.gccBase + kOffCfgGdscr);
            if (gdscr != 0xffffffffu && cfg != 0xffffffffu &&
                (gdscr & kGdscPwrOn) != 0u && (cfg & kCfgGdscPwrUpComplete) != 0u) {
                gdscOn = true;
                break;
            }
            ops_.udelay(50u);
        }
        st.gdscr = gdscr;
        st.cfgGdscr = cfg;
        if (!gdscOn)
            return failPort(st, ErrorCode::GdscPowerOnTimeout);
        if (!available()) return failPort(st, ErrorCode::DomainBusy);

        // 4. 若 Port 1 需要 TCSR USB4_1_CLKREF_EN，置位并回读确认
        if (hw.tcsrClkrefOff != 0u) {
            uint32_t cr = ops_.rd(Blk::Tcsr, hw.tcsrClkrefOff);
            if (cr == 0xffffffffu) return failPort(st, ErrorCode::TcsrClkrefFailed);
            st.clkrefRequested = !(cr & kCbcrEnable);
            ops_.wr(Blk::Tcsr, hw.tcsrClkrefOff, cr | kCbcrEnable);
            cr = ops_.rd(Blk::Tcsr, hw.tcsrClkrefOff);
            if (cr == 0xffffffffu || (cr & kCbcrEnable) == 0u)
                return failPort(st, ErrorCode::TcsrClkrefFailed);
        }

        // 5. 配安全 BI_TCXO RCG 频率并启用 6 路核心时钟分支
        const uint32_t rcgs[] = { kOffMasterCmdRcgr, kOffTmuCmdRcgr, kOffSbIfCmdRcgr };
        for (uint32_t offset : rcgs) {
            if (!available()) return failPort(st, ErrorCode::DomainBusy);
            if (!configRcgBiTcxo(hw.gccBase + offset)) return failPort(st, ErrorCode::RcgUpdateTimeout);
        }

        for (unsigned i = 0; i < 6; ++i) {
            if (!available()) return failPort(st, ErrorCode::DomainBusy);
            if (!enableCbcr(st, hw.gccBase + kClockOffsets[i]))
                return failPort(st, ErrorCode::CoreClockTimeout);
        }

        // 6. 将 RX0/RX1 切到 REFERENCE(2)（严禁切到 PHY=0，因 U1 不启动 PHY PLL）
        if (!available()) return failPort(st, ErrorCode::DomainBusy);
        if (!switchRxToReference(st, hw.gccBase + kOffPhyRx0Cbcr, hw.gccBase + kOffPhyRx0Mux))
            return failPort(st, ErrorCode::RxMuxMismatch);
        if (!available()) return failPort(st, ErrorCode::DomainBusy);
        if (!switchRxToReference(st, hw.gccBase + kOffPhyRx1Cbcr, hw.gccBase + kOffPhyRx1Mux)) {
            return failPort(st, ErrorCode::RxMuxMismatch);
        }

        // 7. 释放核 BCR，并按顺序执行 MISC + USB4PHY 受控复位脉冲（绝不动 DP0_PHY_BCR）
        if (!available()) return failPort(st, ErrorCode::DomainBusy);
        uint32_t bcr = ops_.rd(Blk::Gcc, hw.gccBase + kOffBcr);
        if (bcr == 0xffffffffu) return failPort(st, ErrorCode::MiscResetStuck);
        if ((bcr & kBcrAssert) != 0u) {
            ops_.wr(Blk::Gcc, hw.gccBase + kOffBcr, bcr & ~kBcrAssert);
            ops_.udelay(10u);
            if (ops_.rd(Blk::Gcc, hw.gccBase + kOffBcr) & kBcrAssert)
                return failPort(st, ErrorCode::MiscResetStuck);
        }

        uint32_t pbcr = ops_.rd(Blk::Gcc, hw.phyBcr);
        uint32_t ex = hw.extraPhyReset ? ops_.rd(Blk::Gcc, hw.extraPhyReset) : 0;
        if (pbcr == 0xffffffffu || ex == 0xffffffffu) return failPort(st, ErrorCode::MiscResetStuck);
        // 脉冲一旦开始必须配对释放。不得在 assert 和 deassert 中间退出或跨驱动等待。
        if (!available()) return failPort(st, ErrorCode::DomainBusy);
        ops_.wr(Blk::Gcc, hw.miscBcr, kMiscAllMask);
        ops_.udelay(100u);
        ops_.wr(Blk::Gcc, hw.phyBcr, pbcr | kBcrAssert);
        if (hw.extraPhyReset != 0u) {
            ops_.wr(Blk::Gcc, hw.extraPhyReset, ex | kBcrAssert);
            ops_.udelay(1u);
            ops_.wr(Blk::Gcc, hw.extraPhyReset, ex & ~kBcrAssert);
        } else {
            ops_.udelay(1u);
        }
        ops_.wr(Blk::Gcc, hw.phyBcr, pbcr & ~kBcrAssert);
        ops_.udelay(100u);
        ops_.wr(Blk::Gcc, hw.miscBcr, 0u);
        st.miscBcr = ops_.rd(Blk::Gcc, hw.miscBcr);
        if ((st.miscBcr & kMiscAllMask) != 0u || (ops_.rd(Blk::Gcc, hw.phyBcr) & kBcrAssert) ||
            (hw.extraPhyReset && (ops_.rd(Blk::Gcc, hw.extraPhyReset) & kBcrAssert)))
            return failPort(st, ErrorCode::MiscResetStuck);

        // 8/9. 每个 DWORD 都要重新核对。上一次成功不能给下一次读取放行。
        auto readRouter = [&](uint32_t offset, uint32_t &out) {
            st.probeValid = false;
            if (!available()) return failPort(st, ErrorCode::DomainBusy);
            if (!verifyPowerAndCoreClocksReady(hw, st)) return failPort(st, ErrorCode::PreMmioGateFailed);
            out = ops_.rd(rblk, offset);
            if (out == UINT32_MAX) return failPort(st, ErrorCode::RouterBadRead);
            return ErrorCode::Ok;
        };
        uint32_t hcaps = 0;
        if (readRouter(kRouterSb1200c, st.sb1200c) != ErrorCode::Ok ||
            readRouter(kRouterMcuStatus, st.mcuStatus) != ErrorCode::Ok ||
            readRouter(kRouterMcuCtrl, st.mcuCtrl) != ErrorCode::Ok ||
            readRouter(kRouterNhiHostCaps, hcaps) != ErrorCode::Ok) return st.lastErr;
        st.hostCaps = decodeHostCaps(hcaps);
        st.probeValid = st.hostCaps.valid;

        st.state = PortState::OnRefProbe;
        st.lastErr = st.probeValid ? ErrorCode::Ok : ErrorCode::RouterBadRead;
#if X1E_USB4_COLD_CHECK
        // 仅在 Port 0 的原始四项探针正常并且 MCU 未运行时读取，不清除任何位。
        if (port == 0 && st.probeValid) {
            if (st.mcuCtrl || st.mcuStatus || hcaps != 3u) {
                st.lastErr = ErrorCode::ColdMismatch;
            } else {
                if (readRouter(kRouterMcuShared, st.mcuShared) != ErrorCode::Ok ||
                    readRouter(kRouterMcuCommand, st.mcuCommand) != ErrorCode::Ok) return st.lastErr;
                if (st.mcuShared || st.mcuCommand)
                    st.lastErr = ErrorCode::ColdMismatch;
            }
            st.probeValid = st.lastErr == ErrorCode::Ok;
        }
#endif
        st.powerOnCount++;
        return st.lastErr;
    }

    // P0.1：当 requestedPower 仍为 false 但上电前已改过 Tunnel BCR / SYS 源时调用。
    // 按硬件规则绝不机械重新拉高 Tunnel BCR（红线 1），也不切回未知/外部 SYS 源（红线 2）；
    // 只读核验硬件处于合规安全态且仍持有恢复权，否则保留 prePowerDirty 由外层隔离。
    template<class CanRecover>
    ErrorCode verifyPrePowerAbort(uint32_t port, const CanRecover &canRecover)
    {
        ErrorCode err = validatePortAccess(port);
        if (err != ErrorCode::Ok) return err;
        const PortHw &hw = kPorts[port];
        PortSnapshot &st = snaps_[port];
        if (!st.prePowerDirty) return ErrorCode::Ok;
        if (!canRecover()) {
            st.cleanupAbortedNoPerm = true;
            return failPort(st, ErrorCode::DomainBusy);
        }
        if (!ops_.mapped(Blk::Gcc)) return failPort(st, ErrorCode::WindowUnmapped);
        if (!pipesUnrequested(hw, st) || !branchesUnrequested(hw))
            return failPort(st, ErrorCode::DomainBusy);
        const uint32_t gdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffGdscr);
        if (gdscr == 0xffffffffu) return failPort(st, ErrorCode::GdscPowerOffTimeout);
        if ((gdscr & (kGdscPwrOn | kGdscSwCollapse)) != kGdscSwCollapse)
            return failPort(st, ErrorCode::DomainBusy);
        const uint32_t tbcr = ops_.rd(Blk::Gcc, hw.pcieTunnelBcr);
        if (tbcr == 0xffffffffu || (tbcr & kBcrAssert) != 0u)
            return failPort(st, ErrorCode::TunnelBcrStuck);
        const uint32_t sysRaw = ops_.rd(Blk::Gcc, hw.gccBase + kOffPhySysMux);
        if (sysRaw == 0xffffffffu)
            return failPort(st, ErrorCode::SysMuxStuck);
        if (st.sysMuxChanged && (sysRaw & kPhyMuxMask) != kSysMuxInternal)
            return failPort(st, ErrorCode::SysMuxStuck);
        if (!canRecover()) {
            st.cleanupAbortedNoPerm = true;
            return failPort(st, ErrorCode::DomainBusy);
        }
        st.gdscr = gdscr;
        st.tunnelBcr = tbcr;
        st.sysMux = sysRaw & kPhyMuxMask;
        st.prePowerDirty = false;
        return ErrorCode::Ok;
    }

    ErrorCode powerOff(uint32_t port)
    {
        return powerOff(port, [] { return true; });
    }

    template<class CanRecover>
    ErrorCode powerOff(uint32_t port, const CanRecover &canRecover)
    {
        ErrorCode err = validatePortAccess(port);
        if (err != ErrorCode::Ok)
            return err;

        const PortHw &hw = kPorts[port];
        PortSnapshot &st = snaps_[port];
        if (!ops_.mapped(Blk::Gcc) || (hw.tcsrClkrefOff != 0u && !ops_.mapped(Blk::Tcsr)))
            return failPort(st, ErrorCode::WindowUnmapped);
        if (!st.requestedPower)
            return st.prePowerDirty ? verifyPrePowerAbort(port, canRecover) : ErrorCode::Ok;

        auto permitWrite = [&] {
            if (canRecover()) return true;
            st.cleanupAbortedNoPerm = true;
            return false;
        };

        // 外部 PIPE 请求出现后不能再替对方撤钟或塌陷电源。保留 requestedPower 以隔离。
        if (!permitWrite() || !pipesUnrequested(hw, st)) return failPort(st, ErrorCode::DomainBusy);
        st.state = PortState::PoweringOff;

        if (ops_.rd(Blk::Gcc, hw.pcieTunnelBcr) & kBcrAssert)
            return failPort(st, ErrorCode::TunnelBcrStuck);
        // 1. 红线 2（致命保护）：塌陷 GDSC 前，phy_sys_clk_src (+0x0E4) 必须归 0 并回读确认！
        if (!permitWrite()) return failPort(st, ErrorCode::DomainBusy);
        if (!setPhyMux(hw.gccBase + kOffPhySysMux, kSysMuxInternal, &st.sysMux))
            return failPort(st, ErrorCode::SysMuxStuck);
        // 2. 只撤回本次发过请求的时钟。U1 不切 DP mux。
        while (st.clocksRequested) {
            if (!permitWrite() || !pipesUnrequested(hw, st)) return failPort(st, ErrorCode::DomainBusy);
            if (!disableCbcr(hw.gccBase + kClockOffsets[st.clocksRequested - 1]))
                return failPort(st, ErrorCode::CoreClockTimeout);
            --st.clocksRequested;
        }

        // 3. 塌陷 GDSC（保留 tunnelBcr == 0，不重新拉高）
        if (!branchesUnrequested(hw) || !pipesUnrequested(hw, st)) return failPort(st, ErrorCode::DomainBusy);
        if (ops_.rd(Blk::Gcc, hw.pcieTunnelBcr) & kBcrAssert)
            return failPort(st, ErrorCode::TunnelBcrStuck);
        st.sysMux = ops_.rd(Blk::Gcc, hw.gccBase + kOffPhySysMux) & kPhyMuxMask;
        if (st.sysMux != kSysMuxInternal) return failPort(st, ErrorCode::SysMuxStuck);
        uint32_t gdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffGdscr);
        if (gdscr == 0xffffffffu) return failPort(st, ErrorCode::GdscPowerOffTimeout);
        if (!permitWrite()) return failPort(st, ErrorCode::DomainBusy);
        ops_.wr(Blk::Gcc, hw.gccBase + kOffGdscr, gdscr | kGdscSwCollapse);
        bool gdscOff = false;
        for (uint32_t i = 0; i < kGdscPollLoops; ++i) {
            gdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffGdscr);
            if ((gdscr & (kGdscPwrOn | kGdscSwCollapse)) == kGdscSwCollapse) {
                gdscOff = true;
                break;
            }
            ops_.udelay(50u);
        }
        st.gdscr = gdscr;
        st.cfgGdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffCfgGdscr);
        if (!gdscOff || st.cfgGdscr == 0xffffffffu)
            return failPort(st, ErrorCode::GdscPowerOffTimeout);

        // 4. 若启用过 TCSR clkref，关闭之
        if (st.clkrefRequested) {
            if (!permitWrite()) return failPort(st, ErrorCode::DomainBusy);
            uint32_t cr = ops_.rd(Blk::Tcsr, hw.tcsrClkrefOff);
            if (cr == 0xffffffffu) return failPort(st, ErrorCode::TcsrClkrefFailed);
            ops_.wr(Blk::Tcsr, hw.tcsrClkrefOff, cr & ~kCbcrEnable);
            st.clkrefRequested = false;
        }

        st.requestedPower = false;
        st.prePowerDirty = false;
        st.state = PortState::Off;
        st.lastErr = ErrorCode::Ok;
        st.powerOffCount++;
        return ErrorCode::Ok;
    }

    ErrorCode runCycle(uint32_t port, uint32_t count)
    {
        return runCycle(port, count, [] { return true; }, [] { return true; });
    }

    template<class Current>
    ErrorCode runCycle(uint32_t port, uint32_t count, const Current &current)
    {
        return runCycle(port, count, current, [] { return true; });
    }

    template<class Current, class CanRecover>
    ErrorCode runCycle(uint32_t port, uint32_t count, const Current &current, const CanRecover &canRecover)
    {
        if (count == 0u || count > kMaxCycles)
            return ErrorCode::InvalidCycleCount;
        ErrorCode access = validatePortAccess(port);
        if (access != ErrorCode::Ok) {
            if (port < kPortCount) snaps_[port].lastErr = access;
            return access;
        }

        if (snaps_[port].requestedPower) return ErrorCode::DomainBusy;
        for (uint32_t i = 0; i < count; ++i) {
            ErrorCode onErr = powerOnAndProbe(port, current);
            if (onErr != ErrorCode::Ok) {
                snaps_[port].cycleFailCount++;
                PortSnapshot &st = snaps_[port];
                if (st.requestedPower)
                    st.cleanupErr = powerOff(port, canRecover);
                else if (st.prePowerDirty)
                    st.cleanupErr = verifyPrePowerAbort(port, canRecover);
                else
                    st.cleanupErr = ErrorCode::Ok;
                st.lastErr = onErr;
                return onErr;
            }
            ErrorCode offErr = powerOff(port, canRecover);
            if (offErr != ErrorCode::Ok) {
                snaps_[port].cycleFailCount++;
                snaps_[port].cleanupErr = offErr;
                return offErr;
            }
            // 覆盖最后一次读和清理期间的撤销。电源已释放，硬件状态仍为 Off。
            if (!current()) {
                invalidateProbe(port, ErrorCode::DomainBusy);
                snaps_[port].cycleFailCount++;
                return ErrorCode::DomainBusy;
            }
            snaps_[port].cyclePassCount++;
        }
        return ErrorCode::Ok;
    }

    // 纯内存缓存格式化（绝不触摸硬件 MMIO，专供 sysctl 只读查询）
    size_t formatStatus(char *buf, size_t cap) const
    {
        if (!buf || cap == 0u) return 0u;
        size_t pos = 0;
        auto append = [&](int n) {
            if (n > 0) {
                size_t adv = static_cast<size_t>(n);
                pos = (pos + adv < cap) ? (pos + adv) : (cap - 1u);
            }
        };
        append(snprintf(buf + pos, cap - pos,
                        "x1e-usb4 raw=0x%x allowed=0x%x mgmt_port2_rejected=%d\n",
                        rawMask_, allowedMask_, isPortRejectedForMgmt(rawMask_) ? 1 : 0));
        for (uint32_t i = 0; i < kPortCount; ++i) {
            const PortSnapshot &st = snaps_[i];
            append(snprintf(buf + pos, cap - pos,
                            "port%u [%s] state=%s err=%s on=%u off=%u cyc=%u/%u "
                            "cleanup=%s probe_gdscr=0x%08x probe_cfg=0x%08x clocks=0x%02x "
                            "gdscr=0x%08x cfg=0x%08x sysmux=0x%x tbcr=0x%x misc=0x%03x "
                            "sb1200c=0x%08x mcu_st=0x%08x mcu_ctl=0x%08x caps=0x%08x(paths=%u v=%u.%u valid=%d)\n",
                            i, kPorts[i].label, portStateName(st.state), errorCodeName(st.lastErr),
                            st.powerOnCount, st.powerOffCount, st.cyclePassCount, st.cycleFailCount,
                            errorCodeName(st.cleanupErr), st.probeGdscr, st.probeCfg, st.clockReady,
                            st.gdscr, st.cfgGdscr, st.sysMux, st.tunnelBcr, st.miscBcr & kMiscAllMask,
                            st.sb1200c, st.mcuStatus, st.mcuCtrl,
                            st.hostCaps.raw, st.hostCaps.paths, st.hostCaps.verMajor, st.hostCaps.verMinor,
                            st.probeValid ? 1 : 0));
        }
        return pos;
    }

private:
    Ops &ops_;
    uint32_t rawMask_ = 0;
    uint32_t allowedMask_ = 0;
    PortSnapshot snaps_[kPortCount]{};

    static Blk routerBlk(uint32_t port)
    {
        return (port == 0u) ? Blk::Router0 : Blk::Router1;
    }

    ErrorCode validatePortAccess(uint32_t port) const
    {
        if (port >= kPortCount) return ErrorCode::InvalidPort;
        if (!kPorts[port].u1Allowed) return ErrorCode::PortForbidden;
        if ((allowedMask_ & (1u << port)) == 0u) return ErrorCode::PortDisabled;
        return ErrorCode::Ok;
    }

    ErrorCode failPort(PortSnapshot &st, ErrorCode err)
    {
        st.probeValid = false;
        st.state = PortState::Faulted;
        st.lastErr = err;
        return err;
    }

    bool branchesUnrequested(const PortHw &hw)
    {
        for (uint32_t offset : kClockOffsets)
            if (ops_.rd(Blk::Gcc, hw.gccBase + offset) & kCbcrEnable) return false;
        return true;
    }

    // USB4 路由器的三路 PIPE。USB3 自身的 PIPE 与 USB4 分支共源但各自有门控。
    // Port 0 的 PCIe0 和 USB4 PCIe PIPE 还共用选择器，分别检查 25 和 19 位。端口 1 仅用于宿主模拟。
    bool pipesUnrequested(const PortHw &hw, PortSnapshot &st)
    {
        if (hw.portIndex > 1 || st.pipeConflict) return false;
        const uint32_t vote = hw.portIndex ? 0x52028u : 0x52010u;
        const uint32_t bit = hw.portIndex ? 1u : ((1u << 19) | (1u << 25));
        if (!(ops_.rd(Blk::Gcc, hw.gccBase + kOffPhyUsbPipeCbcr) & (kCbcrEnable | kCbcrHwCtl)) &&
            !(ops_.rd(Blk::Gcc, hw.gccBase + kOffPhyP2rr2pCbcr) & kCbcrEnable) &&
            !(ops_.rd(Blk::Gcc, vote) & bit)) return true;
        // 自己请求上电后见过冲突，即使下一拍投票消失也不能自行恢复写权限。
        st.pipeConflict = st.requestedPower;
        return false;
    }

    bool setPhyMux(uint32_t muxOff, uint32_t sel, uint32_t *outReadback)
    {
        uint32_t v = ops_.rd(Blk::Gcc, muxOff);
        if (v == 0xffffffffu) return false;
        uint32_t want = (v & ~kPhyMuxMask) | (sel & kPhyMuxMask);
        ops_.wr(Blk::Gcc, muxOff, want);
        uint32_t rb = ops_.rd(Blk::Gcc, muxOff);
        if (outReadback) *outReadback = rb & kPhyMuxMask;
        return (rb & kPhyMuxMask) == (sel & kPhyMuxMask);
    }

    bool configRcgBiTcxo(uint32_t cmdOff)
    {
        const uint32_t cfgOff = cmdOff + 4u;
        ops_.wr(Blk::Gcc, cfgOff, kCfgRcgrBiTcxoDiv1);
        uint32_t cmd = ops_.rd(Blk::Gcc, cmdOff);
        if (cmd == 0xffffffffu) return false;
        ops_.wr(Blk::Gcc, cmdOff, cmd | kRcgrUpdate);
        for (uint32_t i = 0; i < kClkPollLoops; ++i) {
            if ((ops_.rd(Blk::Gcc, cmdOff) & kRcgrUpdate) == 0u)
                return true;
            ops_.udelay(5u);
        }
        return false;
    }

    bool enableCbcr(PortSnapshot &st, uint32_t cbcrOff)
    {
        uint32_t v = ops_.rd(Blk::Gcc, cbcrOff);
        if (v & kCbcrEnable) return false;
        ++st.clocksRequested;
        ops_.wr(Blk::Gcc, cbcrOff, v | kCbcrEnable);
        for (uint32_t i = 0; i < kClkPollLoops; ++i) {
            if ((ops_.rd(Blk::Gcc, cbcrOff) & kCbcrClkOff) == 0u)
                return true;
            ops_.udelay(5u);
        }
        return false;
    }

    bool disableCbcr(uint32_t cbcrOff)
    {
        uint32_t v = ops_.rd(Blk::Gcc, cbcrOff);
        if (v == 0xffffffffu) return false;
        ops_.wr(Blk::Gcc, cbcrOff, v & ~kCbcrEnable);
        return (ops_.rd(Blk::Gcc, cbcrOff) & kCbcrEnable) == 0u;
    }

    bool switchRxToReference(PortSnapshot &st, uint32_t cbcrOff, uint32_t muxOff)
    {
        if (ops_.rd(Blk::Gcc, cbcrOff) & kCbcrEnable) return false;
        if (!setPhyMux(muxOff, kRxMuxRef, nullptr))
            return false;
        uint32_t v = ops_.rd(Blk::Gcc, cbcrOff);
        if (v & kCbcrEnable) return false;
        ++st.clocksRequested;
        ops_.wr(Blk::Gcc, cbcrOff, v | kCbcrEnable);
        ops_.udelay(5u);
        return true;
    }

    bool verifyPowerAndCoreClocksReady(const PortHw &hw, PortSnapshot &st)
    {
        st.clockReady = 0;
        st.gdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffGdscr);
        st.cfgGdscr = ops_.rd(Blk::Gcc, hw.gccBase + kOffCfgGdscr);
        st.probeGdscr = st.gdscr;
        st.probeCfg = st.cfgGdscr;
        if ((ops_.rd(Blk::Gcc, hw.pcieTunnelBcr) & kBcrAssert) ||
            (ops_.rd(Blk::Gcc, hw.gccBase + kOffBcr) & kBcrAssert) ||
            (ops_.rd(Blk::Gcc, hw.miscBcr) & kMiscAllMask) ||
            (ops_.rd(Blk::Gcc, hw.phyBcr) & kBcrAssert) ||
            (hw.extraPhyReset && (ops_.rd(Blk::Gcc, hw.extraPhyReset) & kBcrAssert)) ||
            (ops_.rd(Blk::Gcc, hw.gccBase + kOffPhySysMux) & kPhyMuxMask) != kSysMuxInternal ||
            (ops_.rd(Blk::Gcc, hw.gccBase + kOffPhyRx0Mux) & kPhyMuxMask) != kRxMuxRef ||
            (ops_.rd(Blk::Gcc, hw.gccBase + kOffPhyRx1Mux) & kPhyMuxMask) != kRxMuxRef ||
            st.gdscr == 0xffffffffu || st.cfgGdscr == 0xffffffffu ||
            (st.gdscr & (kGdscPwrOn | kGdscSwCollapse)) != kGdscPwrOn ||
            (st.cfgGdscr & kCfgGdscPwrUpComplete) == 0u)
            return false;
        // 位 0..7 对应下列顺序，失败也保留回读结果。只有全部就绪才访问 Router。
        for (unsigned i = 0; i < 8; ++i) {
            const uint32_t val = ops_.rd(Blk::Gcc, hw.gccBase + kClockOffsets[i]);
            if ((val & (kCbcrEnable | kCbcrClkOff)) == kCbcrEnable)
                st.clockReady |= 1u << i;
        }
        return st.clockReady == 0xffu;
    }
};

} // namespace x1e_usb4
