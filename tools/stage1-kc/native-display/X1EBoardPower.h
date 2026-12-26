// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EBoardPower.h — Lenovo Yoga Slim 7x (Qualcomm X1E80100 / Hamoa) 战役 B 板级降耗核心模型：
//   1. GCC (0x00100000) 18 个精确 GDSC 偏移（100% 源自 Linux 主线 drivers/clk/qcom/gcc-x1e80100.c）
//      分级安全门控：
//        Tier 1 (mode>=1): 未用外设 (UFS PHY/MEM；x1e-usb4 关闭时含 USB4 0/1/2) — PWRSTS_OFF_ON
//        Tier 2 (mode>=2): x1e-usb4 关闭时的 USB4 PCIe Tunnel 0/1/2 (VOTABLE)
//        Tier 3 (mode>=3): 睡眠期 USB 控制器/PHY 保持态 (PWRSTS_RET_ON, 醒后逆序恢复)
//      gdscSkipMask() 给出仍在使用、不得断电的域。
//   2. DWC3 USB3 (0x0A000000/0x0A600000/0x0A800000) 睡眠期时钟门控与 U2/U3 SUSPHY 恢复状态机
//   3. PCIe Base Spec 标准 Capability / Extended Capability 遍历器与 ASPM L1 / L1SS 严格有序切换模型
//      （供 X1ENVMeBlock pcie6a 与 X1EWifi pcie4 复用）
//
// 纯内联头文件（零 XNU/IOKit 依赖），可在主机端以 clang ASan+UBSan 全量白盒单测。

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace x1e_board_pwr {

// ============================================================================
// 通用 MMIO / PCIe 配置空间回调接口（便于内核实机与主机 Mock 单元测试共用）
// ============================================================================

struct MmioBus {
    void *ctx;
    uint32_t (*rd32)(void *ctx, uint32_t off);
    void (*wr32)(void *ctx, uint32_t off, uint32_t val);
    void (*delayUs)(void *ctx, uint32_t us);
};

// ============================================================================
// 战役 B1-A: Qualcomm X1E80100 GCC (0x00100000) 空闲 GDSC 分级门控
// ============================================================================

static constexpr uint64_t kGccPhysBase = 0x00100000ULL;
static constexpr uint32_t kGccPhysSize = 0x000C0000u; // 覆盖最大 GDSC 偏移 0xA3028

// GDSCR / CFG_GDSCR 位域 (Qualcomm gdsc.c)
static constexpr uint32_t kGdscrSwCollapse      = (1u << 0);
static constexpr uint32_t kGdscrHwControl       = (1u << 1);
static constexpr uint32_t kGdscrRetainFf        = (1u << 11); // registers keep their contents while collapsed
static constexpr uint32_t kGdscrPwrOn           = (1u << 31);
static constexpr uint32_t kCfgGdscrPwrDownDone  = (1u << 15);
static constexpr uint32_t kCfgGdscrPwrUpDone    = (1u << 16);

enum GdscTier : uint8_t {
    kTierUnusedOff   = 1u, // UFS + USB4 0/1/2 (本机完全无驱动使用，PWRSTS_OFF_ON)
    kTierTunnelOff   = 2u, // USB4 PCIe Tunnel 0/1/2 (VOTABLE，未使用)
    kTierUsbSleepRet = 3u, // USB 控制器与 PHY（PWRSTS_RET_ON，仅睡眠期挂起并醒后逆序恢复）
};

// Who may still need a domain. kPort0..kPort2 = the controller or PHY behind Type-C port 0..2.
enum GdscUser : uint8_t { kPort0 = 0u, kPort1 = 1u, kPort2 = 2u, kUserNone, kUserUsb4 };

struct GdscDesc {
    const char *name;
    uint32_t gdscrOff;
    uint8_t tier;
    bool pollCfg;    // 对应 Linux POLL_CFG_GDSCR (+4 偏移为 CFG_GDSCR)
    bool restoreOnWake;
    GdscUser user;
};

// 100% 核自 Linux 主线 drivers/clk/qcom/gcc-x1e80100.c (L6547-L6869)
static constexpr GdscDesc kX1EGdscs[] = {
    // Tier 1: 完全未用外设 (UFS + USB4)
    { "ufs_phy",      0x77004u, kTierUnusedOff,   true, false, kUserNone },
    { "ufs_mem_phy",  0x9E000u, kTierUnusedOff,   true, false, kUserNone },
    { "usb4_0",       0x9F004u, kTierUnusedOff,   true, true, kUserUsb4 },
    { "usb4_1",       0x2B004u, kTierUnusedOff,   true, true, kUserUsb4 },
    { "usb4_2",       0x11004u, kTierUnusedOff,   true, true, kUserUsb4 },
    // Tier 2: 未用 USB4 PCIe Tunnel
    { "pcie0_tun",    0xA0004u, kTierTunnelOff,   true, true, kUserUsb4 },
    { "pcie1_tun",    0x2C004u, kTierTunnelOff,   true, true, kUserUsb4 },
    { "pcie2_tun",    0x13004u, kTierTunnelOff,   true, true, kUserUsb4 },
    // Tier 3: 睡眠期 USB 保持态 (必须醒后逆序拉起，保留 QMP PHY 上下文)
    { "usb20_prim",   0x29004u, kTierUsbSleepRet, true, true, kUserNone },
    { "usb30_mp",     0x17004u, kTierUsbSleepRet, true, true, kUserNone },
    { "usb30_prim",   0x39004u, kTierUsbSleepRet, true, true, kPort0 },
    { "usb30_sec",    0xA1004u, kTierUsbSleepRet, true, true, kPort1 },
    { "usb30_tert",   0xA2004u, kTierUsbSleepRet, true, true, kPort2 },
    { "usb_mp_ss0",   0x1900Cu, kTierUsbSleepRet, true, true, kUserNone },
    { "usb_mp_ss1",   0x5400Cu, kTierUsbSleepRet, true, true, kUserNone },
    { "usb_0_phy",    0x50024u, kTierUsbSleepRet, true, true, kPort0 },
    { "usb_1_phy",    0x2A024u, kTierUsbSleepRet, true, true, kPort1 },
    { "usb_2_phy",    0xA3024u, kTierUsbSleepRet, true, true, kPort2 },
};

static constexpr uint32_t kX1EGdscCount =
    static_cast<uint32_t>(sizeof(kX1EGdscs) / sizeof(kX1EGdscs[0]));

static constexpr uint32_t kUsbGateShut = 1u << 31; // X1EPlatformShared::usbPowerGate

// The domains that must stay as they are during this sleep, as a mask over kX1EGdscs.
//   usbGate    X1EPlatformShared::usbPowerGate: without kUsbGateShut no USB domain may be cut at all
//   usb4InUse  the USB4 driver owns the USB4 routers and tunnels
//   dpInUse    a Type-C port drives a display through its combo PHY
static inline uint32_t gdscSkipMask(uint32_t usbGate, bool usb4InUse, bool dpInUse)
{
    uint32_t skip = 0u;
    for (uint32_t i = 0u; i < kX1EGdscCount; ++i) {
        const GdscDesc &d = kX1EGdscs[i];
        bool keep = d.user == kUserUsb4 && usb4InUse;
        if (d.tier == kTierUsbSleepRet)
            keep = !(usbGate & kUsbGateShut) || dpInUse || (d.user <= kPort2 && ((usbGate >> d.user) & 1u));
        if (keep)
            skip |= 1u << i;
    }
    return skip;
}

struct GdscSleepState {
    uint32_t activeMaskBefore;   // 进入睡眠前 PWR_ON==1 的位图
    uint32_t collapsedMask;      // 本次由软件主动置 SW_COLLAPSE=1 的位图
    uint32_t alreadyOffMask;     // 进入前即已关闭的位图
    uint32_t timeoutMask;        // 关闭或恢复轮询超时的位图
    uint32_t restoredMask;       // 醒后成功拉起的位图
    uint32_t origGdscr[kX1EGdscCount];
};

static inline bool gdscIsOn(const MmioBus &gcc, const GdscDesc &d)
{
    if (d.pollCfg) {
        const uint32_t cfg = gcc.rd32(gcc.ctx, d.gdscrOff + 4u);
        return (cfg & kCfgGdscrPwrUpDone) != 0u;
    }
    return (gcc.rd32(gcc.ctx, d.gdscrOff) & kGdscrPwrOn) != 0u;
}

static inline bool gdscIsOff(const MmioBus &gcc, const GdscDesc &d)
{
    if (d.pollCfg) {
        const uint32_t cfg = gcc.rd32(gcc.ctx, d.gdscrOff + 4u);
        return (cfg & kCfgGdscrPwrDownDone) != 0u;
    }
    return (gcc.rd32(gcc.ctx, d.gdscrOff) & kGdscrPwrOn) == 0u;
}

static inline uint32_t gdscProbeActiveMask(const MmioBus &gcc)
{
    uint32_t mask = 0u;
    for (uint32_t i = 0u; i < kX1EGdscCount; ++i) {
        if (gdscIsOn(gcc, kX1EGdscs[i]))
            mask |= (1u << i);
    }
    return mask;
}

// 按灰度级别 maxTier (0=仅探测, 1=Tier1, 2=Tier1+2, 3=Tier1+2+3) 门控 GDSC，skipMask 中的域保持原样
static inline void gdscEnterSleep(const MmioBus &gcc, uint32_t maxTier, uint32_t skipMask, GdscSleepState &st)
{
    memset(&st, 0, sizeof(st));
    for (uint32_t i = 0u; i < kX1EGdscCount; ++i) {
        const GdscDesc &d = kX1EGdscs[i];
        const uint32_t val = gcc.rd32(gcc.ctx, d.gdscrOff);
        st.origGdscr[i] = val;
        const bool isOn = gdscIsOn(gcc, d);
        if (isOn)
            st.activeMaskBefore |= (1u << i);
        else
            st.alreadyOffMask |= (1u << i);

        if (maxTier == 0u || d.tier > maxTier || (skipMask & (1u << i)) != 0u)
            continue;
        // 睡前就已请求断电 (SW_COLLAPSE=1) 的域不写入，醒后也不会被误开
        if ((val & kGdscrSwCollapse) != 0u)
            continue;

        // 跳过 HW_CONTROL 托管中的域，避免干扰硬件自主控制状态机
        if ((val & kGdscrHwControl) != 0u)
            continue;

        // The registers of a restored domain have to survive the collapse: ask for retention before cutting the power.
        const uint32_t kept = d.restoreOnWake ? (val | kGdscrRetainFf) : val;
        if (kept != val)
            gcc.wr32(gcc.ctx, d.gdscrOff, kept);
        gcc.wr32(gcc.ctx, d.gdscrOff, kept | kGdscrSwCollapse);
        st.collapsedMask |= (1u << i);

        bool done = false;
        for (uint32_t t = 0u; t < 40u; ++t) {
            if (gdscIsOff(gcc, d)) {
                done = true;
                break;
            }
            if (gcc.delayUs)
                gcc.delayUs(gcc.ctx, 50u);
        }
        if (!done)
            st.timeoutMask |= (1u << i);
    }
}

// 醒后按逆序恢复需要还原的 GDSC（仅还原本次主动关闭且 restoreOnWake==true 的条目）
static inline void gdscExitSleep(const MmioBus &gcc, GdscSleepState &st)
{
    for (int i = static_cast<int>(kX1EGdscCount) - 1; i >= 0; --i) {
        const uint32_t bit = 1u << static_cast<uint32_t>(i);
        const GdscDesc &d = kX1EGdscs[i];
        if (!d.restoreOnWake || (st.collapsedMask & bit) == 0u)
            continue;
        const uint32_t val = gcc.rd32(gcc.ctx, d.gdscrOff);
        gcc.wr32(gcc.ctx, d.gdscrOff, val & ~kGdscrSwCollapse);
        bool done = false;
        for (uint32_t t = 0u; t < 200u; ++t) { // up to 10 ms: the driver touches its registers next
            if (gdscIsOn(gcc, d)) {
                done = true;
                break;
            }
            if (gcc.delayUs)
                gcc.delayUs(gcc.ctx, 50u);
        }
        if (!done) {
            st.timeoutMask |= bit;
            continue;
        }
        st.restoredMask |= bit;
        if (!(st.origGdscr[i] & kGdscrRetainFf)) // only once the power is back: retention covers the way up as well
            gcc.wr32(gcc.ctx, d.gdscrOff, gcc.rd32(gcc.ctx, d.gdscrOff) & ~kGdscrRetainFf);
    }
}

// ============================================================================
// 战役 B1-B: DWC3 (X1EUsbXhci) 睡眠期时钟门控与 SUSPHY 恢复状态机
// ============================================================================

static constexpr uint32_t kDwc3RegGctl         = 0xC110u;
static constexpr uint32_t kDwc3RegGuctl1       = 0xC11Cu;
static constexpr uint32_t kDwc3RegGuctl        = 0xC12Cu;
static constexpr uint32_t kDwc3RegGusb2PhyCfg  = 0xC200u;
static constexpr uint32_t kDwc3RegGusb3PipeCtl = 0xC2C0u;
static constexpr uint32_t kDwc3GctlDsblClkGtng = (1u << 0);
static constexpr uint32_t kDwc3Gusb2Susphy     = (1u << 6);
static constexpr uint32_t kDwc3Gusb2Enblslpm   = (1u << 8);
static constexpr uint32_t kDwc3Gusb3Susphy     = (1u << 17);

struct Dwc3SleepSave {
    bool saved;
    bool haltedXhci;
    uint32_t capLen;
    uint32_t origGctl;
    uint32_t origPhy2;
    uint32_t origPipe3;
    uint32_t origUsbCmd;
    uint32_t origGuctl;
    uint32_t origGuctl1;
};

static inline void dwc3EnterSleep(const MmioBus &bus, uint32_t sleepMode, bool hasConnectedPort, Dwc3SleepSave &sv)
{
    memset(&sv, 0, sizeof(sv));
    if (sleepMode == 0u)
        return;

    const uint32_t capVer = bus.rd32(bus.ctx, 0x00u);
    const uint32_t capLen = capVer & 0xFFu;
    if (capLen < 0x20u || capLen > 0x100u || (capLen & 3u) != 0u)
        return;

    sv.capLen = capLen;
    sv.origGctl = bus.rd32(bus.ctx, kDwc3RegGctl);
    sv.origPhy2 = bus.rd32(bus.ctx, kDwc3RegGusb2PhyCfg);
    sv.origPipe3 = bus.rd32(bus.ctx, kDwc3RegGusb3PipeCtl);
    sv.origUsbCmd = bus.rd32(bus.ctx, capLen + 0x00u);
    sv.origGuctl = bus.rd32(bus.ctx, kDwc3RegGuctl);
    sv.origGuctl1 = bus.rd32(bus.ctx, kDwc3RegGuctl1);
    sv.saved = true;

    // mode >= 2 且该控制器无已连接端口时，先干净暂停 xHCI Run/Stop (RS=0) 等待 HCH=1
    if (sleepMode >= 2u && !hasConnectedPort && (sv.origUsbCmd & 1u) != 0u) {
        bus.wr32(bus.ctx, capLen + 0x00u, sv.origUsbCmd & ~1u);
        for (uint32_t t = 0u; t < 40u; ++t) {
            if ((bus.rd32(bus.ctx, capLen + 0x04u) & 1u) != 0u) {
                sv.haltedXhci = true;
                break;
            }
            if (bus.delayUs)
                bus.delayUs(bus.ctx, 500u);
        }
    }

    // 恢复 DWC3 硬件时钟门控 (清 DSBLCLKGTNG) 并启用 U2 SUSPHY+ENBLSLPM 与 U3 SUSPHY
    bus.wr32(bus.ctx, kDwc3RegGusb2PhyCfg, sv.origPhy2 | kDwc3Gusb2Susphy | kDwc3Gusb2Enblslpm);
    bus.wr32(bus.ctx, kDwc3RegGusb3PipeCtl, sv.origPipe3 | kDwc3Gusb3Susphy);
    bus.wr32(bus.ctx, kDwc3RegGctl, sv.origGctl & ~kDwc3GctlDsblClkGtng);
}

// Returns false if the core lost its registers while it slept. Those saved here are written back in either case.
static inline bool dwc3ExitSleep(const MmioBus &bus, Dwc3SleepSave &sv)
{
    if (!sv.saved)
        return true;
    // Nothing writes these two during sleep, so they tell whether the power domain kept its contents.
    const bool retained = bus.rd32(bus.ctx, kDwc3RegGuctl) == sv.origGuctl &&
                          bus.rd32(bus.ctx, kDwc3RegGuctl1) == sv.origGuctl1;
    if (!retained) {
        bus.wr32(bus.ctx, kDwc3RegGuctl, sv.origGuctl);
        bus.wr32(bus.ctx, kDwc3RegGuctl1, sv.origGuctl1);
    }
    // 严格逆序：先关时钟门控并清 SUSPHY，再按需恢复 xHCI Run/Stop
    bus.wr32(bus.ctx, kDwc3RegGctl, sv.origGctl);
    bus.wr32(bus.ctx, kDwc3RegGusb3PipeCtl, sv.origPipe3);
    bus.wr32(bus.ctx, kDwc3RegGusb2PhyCfg, sv.origPhy2);
    if (sv.haltedXhci) {
        bus.wr32(bus.ctx, sv.capLen + 0x00u, sv.origUsbCmd);
        for (uint32_t t = 0u; t < 40u; ++t) {
            if ((bus.rd32(bus.ctx, sv.capLen + 0x04u) & 1u) == 0u)
                break;
            if (bus.delayUs)
                bus.delayUs(bus.ctx, 500u);
        }
    }
    sv.saved = false;
    sv.haltedXhci = false;
    return retained;
}

// ============================================================================
// 战役 B2: PCIe ASPM L1 / L1SS 标准 Capability Walker 与有序节能切换
// ============================================================================

static constexpr uint8_t  kPciCapIdExp          = 0x10u;
static constexpr uint16_t kPciExtCapIdL1ss      = 0x001Eu;
static constexpr uint32_t kPciExpLnkCapOff      = 0x0Cu;
static constexpr uint32_t kPciExpLnkCtlOff      = 0x10u;
static constexpr uint32_t kPciL1ssCapOff        = 0x04u;
static constexpr uint32_t kPciL1ssCtl1Off       = 0x08u;

static constexpr uint32_t kPciExpLnkCapAspmL1   = (1u << 11);
static constexpr uint32_t kPciExpLnkCapClkPm    = (1u << 18);
static constexpr uint16_t kPciExpLnkCtlAspmMask = 0x0003u;
static constexpr uint16_t kPciExpLnkCtlAspmL1   = 0x0002u;
static constexpr uint16_t kPciExpLnkCtlClkPm    = (1u << 8);

// L1 PM Substates Capability / Control 1 位域 (PCIe 4.0 Spec 7.8.3)
static constexpr uint32_t kPciL1ssCapPcpm12     = (1u << 0);
static constexpr uint32_t kPciL1ssCapPcpm11     = (1u << 1);
static constexpr uint32_t kPciL1ssCapAspm12     = (1u << 2);
static constexpr uint32_t kPciL1ssCapAspm11     = (1u << 3);
static constexpr uint32_t kPciL1ssCapL1pmSupp   = (1u << 4);
static constexpr uint32_t kPciL1ssCtlEnableMask = 0x0000000Fu;

struct PciePortCaps {
    bool valid;
    uint16_t expOff;
    uint16_t l1ssOff;
    uint32_t lnkCap;
    uint16_t lnkCtlBoot;
    uint32_t l1ssCap;
    uint32_t l1ssCtl1Boot;
};

struct PcieAspmState {
    bool active;
    uint32_t appliedMode; // 0=未改, 1=仅L1, 2=L1+L1SS
    PciePortCaps rp;
    PciePortCaps ep;
    uint16_t rpSavedLnkCtl;
    uint16_t epSavedLnkCtl;
    uint32_t rpSavedL1ssCtl1;
    uint32_t epSavedL1ssCtl1;
};

static inline uint16_t pcieFindCap(const MmioBus &cfg, uint8_t capId)
{
    const uint32_t id = cfg.rd32(cfg.ctx, 0x00u);
    if (id == 0u || id == 0xFFFFFFFFu)
        return 0u;
    const uint32_t sts = (cfg.rd32(cfg.ctx, 0x04u) >> 16) & 0xFFFFu;
    if ((sts & 0x0010u) == 0u) // Capabilities List bit
        return 0u;
    uint16_t off = static_cast<uint16_t>(cfg.rd32(cfg.ctx, 0x34u) & 0xFCu);
    for (uint32_t guard = 0u; guard < 48u && off >= 0x40u && off < 0x100u; ++guard) {
        const uint32_t hdr = cfg.rd32(cfg.ctx, off);
        if (hdr == 0xFFFFFFFFu)
            return 0u;
        if ((hdr & 0xFFu) == capId)
            return off;
        off = static_cast<uint16_t>((hdr >> 8) & 0xFCu);
    }
    return 0u;
}

static inline uint16_t pcieFindExtCap(const MmioBus &cfg, uint16_t extCapId)
{
    uint16_t off = 0x100u;
    for (uint32_t guard = 0u; guard < 96u && off >= 0x100u && off <= 0xFFCu; ++guard) {
        const uint32_t hdr = cfg.rd32(cfg.ctx, off);
        if (hdr == 0u || hdr == 0xFFFFFFFFu)
            return 0u;
        if ((hdr & 0xFFFFu) == extCapId)
            return off;
        const uint16_t next = static_cast<uint16_t>((hdr >> 20) & 0xFFCu);
        if (next == 0u || next == off)
            break;
        off = next;
    }
    return 0u;
}

static inline void pcieProbePort(const MmioBus &cfg, PciePortCaps &out)
{
    memset(&out, 0, sizeof(out));
    out.expOff = pcieFindCap(cfg, kPciCapIdExp);
    if (out.expOff == 0u)
        return;
    out.valid = true;
    out.lnkCap = cfg.rd32(cfg.ctx, out.expOff + kPciExpLnkCapOff);
    out.lnkCtlBoot = static_cast<uint16_t>(cfg.rd32(cfg.ctx, out.expOff + kPciExpLnkCtlOff) & 0xFFFFu);
    out.l1ssOff = pcieFindExtCap(cfg, kPciExtCapIdL1ss);
    if (out.l1ssOff != 0u) {
        out.l1ssCap = cfg.rd32(cfg.ctx, out.l1ssOff + kPciL1ssCapOff);
        out.l1ssCtl1Boot = cfg.rd32(cfg.ctx, out.l1ssOff + kPciL1ssCtl1Off);
    }
}

static inline uint32_t pcieWriteLnkCtl16(const MmioBus &cfg, uint16_t expOff, uint16_t newLnkCtl)
{
    const uint32_t regOff = expOff + kPciExpLnkCtlOff;
    const uint32_t cur = cfg.rd32(cfg.ctx, regOff);
    const uint32_t next = (cur & 0xFFFF0000u) | static_cast<uint32_t>(newLnkCtl);
    cfg.wr32(cfg.ctx, regOff, next);
    return next;
}

// 进入系统睡眠：按 PCIe Base Spec 严格顺序启用 ASPM L1（mode>=1）与 L1SS（mode>=2）
// 返回 0=跳过(不支持或 mode==0), 1=已启用 L1, 2=已启用 L1+L1SS
static inline uint32_t pcieAspmEnterSleep(const MmioBus &rpCfg, const MmioBus &epCfg,
                                          uint32_t mode, PcieAspmState &st)
{
    memset(&st, 0, sizeof(st));
    pcieProbePort(rpCfg, st.rp);
    pcieProbePort(epCfg, st.ep);
    if (mode == 0u || !st.rp.valid || !st.ep.valid)
        return 0u;
    if ((st.rp.lnkCap & kPciExpLnkCapAspmL1) == 0u || (st.ep.lnkCap & kPciExpLnkCapAspmL1) == 0u)
        return 0u;

    st.rpSavedLnkCtl = static_cast<uint16_t>(rpCfg.rd32(rpCfg.ctx, st.rp.expOff + kPciExpLnkCtlOff) & 0xFFFFu);
    st.epSavedLnkCtl = static_cast<uint16_t>(epCfg.rd32(epCfg.ctx, st.ep.expOff + kPciExpLnkCtlOff) & 0xFFFFu);

    uint32_t applied = 1u;
    // PCIe 4.0 Spec: 先配 L1SS (双方共同支持的 ASPM L1.1/L1.2 + PCI-PM L1.1/L1.2)，再开 L1
    if (mode >= 2u && st.rp.l1ssOff != 0u && st.ep.l1ssOff != 0u &&
        (st.rp.l1ssCap & kPciL1ssCapL1pmSupp) != 0u &&
        (st.ep.l1ssCap & kPciL1ssCapL1pmSupp) != 0u) {
        const uint32_t common = (st.rp.l1ssCap & st.ep.l1ssCap) & kPciL1ssCtlEnableMask;
        if (common != 0u) {
            st.rpSavedL1ssCtl1 = rpCfg.rd32(rpCfg.ctx, st.rp.l1ssOff + kPciL1ssCtl1Off);
            st.epSavedL1ssCtl1 = epCfg.rd32(epCfg.ctx, st.ep.l1ssOff + kPciL1ssCtl1Off);
            // 先写 Root Port 再写 Endpoint，保留高位 T_POWER_ON / Common_Mode_Restore_Time
            rpCfg.wr32(rpCfg.ctx, st.rp.l1ssOff + kPciL1ssCtl1Off,
                       (st.rpSavedL1ssCtl1 & ~kPciL1ssCtlEnableMask) | common);
            epCfg.wr32(epCfg.ctx, st.ep.l1ssOff + kPciL1ssCtl1Off,
                       (st.epSavedL1ssCtl1 & ~kPciL1ssCtlEnableMask) | common);
            applied = 2u;
        }
    }

    // PCIe Spec: 先在 Upstream (Root Port) 启用 L1，再在 Downstream (Endpoint) 启用 L1 (+ ClockPM)
    const uint16_t rpNew = static_cast<uint16_t>((st.rpSavedLnkCtl & ~kPciExpLnkCtlAspmMask) | kPciExpLnkCtlAspmL1);
    uint16_t epNew = static_cast<uint16_t>((st.epSavedLnkCtl & ~kPciExpLnkCtlAspmMask) | kPciExpLnkCtlAspmL1);
    if ((st.ep.lnkCap & kPciExpLnkCapClkPm) != 0u)
        epNew |= kPciExpLnkCtlClkPm;

    pcieWriteLnkCtl16(rpCfg, st.rp.expOff, rpNew);
    pcieWriteLnkCtl16(epCfg, st.ep.expOff, epNew);

    st.active = true;
    st.appliedMode = applied;
    return applied;
}

// 醒后严格逆序恢复：先恢复 Endpoint LnkCtl -> Root Port LnkCtl -> Endpoint L1SS -> Root Port L1SS
static inline void pcieAspmExitSleep(const MmioBus &rpCfg, const MmioBus &epCfg, PcieAspmState &st)
{
    if (!st.active)
        return;
    pcieWriteLnkCtl16(epCfg, st.ep.expOff, st.epSavedLnkCtl);
    pcieWriteLnkCtl16(rpCfg, st.rp.expOff, st.rpSavedLnkCtl);
    if (st.appliedMode >= 2u && st.rp.l1ssOff != 0u && st.ep.l1ssOff != 0u) {
        epCfg.wr32(epCfg.ctx, st.ep.l1ssOff + kPciL1ssCtl1Off, st.epSavedL1ssCtl1);
        rpCfg.wr32(rpCfg.ctx, st.rp.l1ssOff + kPciL1ssCtl1Off, st.rpSavedL1ssCtl1);
    }
    st.active = false;
    st.appliedMode = 0u;
}

} // namespace x1e_board_pwr
