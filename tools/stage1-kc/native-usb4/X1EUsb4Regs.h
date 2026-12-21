/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4Regs.h: Lenovo Yoga Slim 7x (X1E80100) USB4 Host Router 寄存器定义（纯 C++17，无内核依赖）
 *
 * 所有偏移均基于 U0 净室规格笔记（research/2026-12-15-usb4-u0/spec-notes.md）：
 *   - ACPI DSDT (UBF0.PRT0/1/2)
 *   - Linux 7.3.8 gcc-x1e80100 / tcsrcc-x1e80100 模块实测偏移
 *   - USB4 v2.0 / FreeBSD nhi_reg.h (BSD-2-Clause) NHI 寄存器偏移
 */
#pragma once

#include <stdint.h>

namespace x1e_usb4 {

static constexpr uint32_t kPortCount = 3u;
static constexpr uint32_t kU1AllowedMask = 0x3u; // 仅状态机模拟范围。真机 experimentMask 只允许 Port 0。

// 物理 MMIO 窗口基址与长度
static constexpr uint64_t kGccPhys = 0x00100000ULL;
static constexpr uint32_t kGccSize = 0x000C0000u;

static constexpr uint64_t kTcsrPhys = 0x01FC0000ULL;
static constexpr uint32_t kTcsrSize = 0x00030000u;

static constexpr uint32_t kRouterSize = 0x00100000u;

// TCSR 偏移（相对 kTcsrPhys = 0x01FC0000）
static constexpr uint32_t kTcsrUsb4_1ClkrefEn = 0x15120u; // Port 1 ref clk enable (bit0)
static constexpr uint32_t kTcsrUsb4_2ClkrefEn = 0x15124u; // Port 2 ref clk enable (bit0)
static constexpr uint32_t kTcsrRouteOff       = 0x1B000u; // TCSR_ROUTE: bit[0/1/2] = Router 0/1/2

// 三口硬件资源描述
struct PortHw {
    uint32_t portIndex;
    uint64_t routerPhys;
    uint32_t gccBase;       // USB4 GCC 子块相对偏移（Port 0=0x9F000, Port 1=0x2B000, Port 2=0x11000）
    uint32_t pcieTunnelBcr; // GCC_PCIE_N_TUNNEL_BCR（开启 GDSC 前必须释放）
    uint32_t miscBcr;       // GCC_USB4_N_MISC_*_BCR（bits[10:0] 共 11 路复位）
    uint32_t phyBcr;        // GCC_USB4PHY_PHY_*_BCR
    uint32_t extraPhyReset; // Port 0 = 0x5001C；Port 1/2 = 0（待验证，绝不盲写）
    uint32_t tcsrClkrefOff; // Port 0 = 0（用硬件 RPMH_CXO）；Port 1 = 0x15120；Port 2 = 0x15124
    uint8_t  tcsrRouteBit;  // kTcsrRouteOff 对应位号（0/1/2）
    bool     u1Allowed;     // U1 硬保护开关：Port 2 必须为 false
    const char *label;
};

static constexpr PortHw kPorts[kPortCount] = {
    {
        0u,
        0x15600000ULL,
        0x0009F000u,
        0x000A0000u,
        0x000AD0F8u,
        0x0005000Cu,
        0x0005001Cu,
        0u,
        0u,
        true,
        "Port0(LeftRear/UBF0.PRT0)"
    },
    {
        1u,
        0x15700000ULL,
        0x0002B000u,
        0x0002C000u,
        0x000AE0F8u,
        0x0002A00Cu,
        0u, // Port 1 extra reset 未经证实（待验证），U1 绝不盲写
        kTcsrUsb4_1ClkrefEn,
        1u,
        true,
        "Port1(LeftFront/UBF0.PRT1)"
    },
    {
        2u,
        0x15500000ULL,
        0x00011000u,
        0x00013000u,
        0x000AF0F8u,
        0x000A300Cu,
        0u,
        kTcsrUsb4_2ClkrefEn,
        2u,
        false, // 保留。当前管理网卡在 Port 1。
        "Port2(Right/Reserved)"
    },
};

// GCC USB4 块内子偏移（相对 port.gccBase）
static constexpr uint32_t kOffBcr             = 0x000u;
static constexpr uint32_t kOffGdscr           = 0x004u;
static constexpr uint32_t kOffCfgGdscr        = 0x008u;
static constexpr uint32_t kOffMasterCbcr      = 0x018u;
static constexpr uint32_t kOffMasterCmdRcgr   = 0x024u;
static constexpr uint32_t kOffMasterCfgRcgr   = 0x028u;
static constexpr uint32_t kOffSbIfCbcr        = 0x044u;
static constexpr uint32_t kOffSysCbcr         = 0x054u;
static constexpr uint32_t kOffDp0Cbcr         = 0x060u;
static constexpr uint32_t kOffPhyDp0Mux       = 0x06Cu;
static constexpr uint32_t kOffTmuCmdRcgr      = 0x070u;
static constexpr uint32_t kOffTmuCfgRcgr      = 0x074u;
static constexpr uint32_t kOffTmuCbcr         = 0x088u;
static constexpr uint32_t kOffSbIfCmdRcgr     = 0x08Cu;
static constexpr uint32_t kOffSbIfCfgRcgr     = 0x090u;
static constexpr uint32_t kOffPhyUsbPipeCbcr  = 0x0A4u;
static constexpr uint32_t kOffCfgAhbCbcr      = 0x0A8u;
static constexpr uint32_t kOffPhyRx0Mux       = 0x0ACu;
static constexpr uint32_t kOffPhyRx0Cbcr      = 0x0B0u;
static constexpr uint32_t kOffPhyRx1Mux       = 0x0BCu;
static constexpr uint32_t kOffPhyRx1Cbcr      = 0x0C0u;
static constexpr uint32_t kOffPhyP2rr2pMux    = 0x0D4u;
static constexpr uint32_t kOffPhyP2rr2pCbcr   = 0x0D8u;
static constexpr uint32_t kOffPhySysMux       = 0x0E4u;
static constexpr uint32_t kOffDp1Cbcr         = 0x108u;
static constexpr uint32_t kOffPhyDp1Mux       = 0x114u;
static constexpr uint32_t kOffAggreAxiCbcr    = 0x118u;

// GCC / GDSC / RCG / MUX 位域常量
static constexpr uint32_t kGdscSwCollapse        = 1u << 0;
static constexpr uint32_t kGdscPwrOn             = 1u << 31;
static constexpr uint32_t kCfgGdscPwrUpComplete  = 1u << 16;

static constexpr uint32_t kCbcrEnable            = 1u << 0;
static constexpr uint32_t kCbcrHwCtl             = 1u << 1;
static constexpr uint32_t kCbcrMemForce          = 1u << 14;
static constexpr uint32_t kCbcrClkOff            = 1u << 31;

static constexpr uint32_t kRcgrUpdate            = 1u << 0;
static constexpr uint32_t kCfgRcgrBiTcxoDiv1     = 0x00000000u; // SRC_SEL=0 (BI_TCXO), SRC_DIV=0 (div=1)

static constexpr uint32_t kPhyMuxMask            = 0x3u;
static constexpr uint32_t kSysMuxInternal        = 0u; // phy_sys_clk_src 安全内部源
static constexpr uint32_t kRxMuxPhy              = 0u;
static constexpr uint32_t kRxMuxRef              = 2u; // phy_rx{0,1}_clk_src 参考时钟输入

static constexpr uint32_t kBcrAssert             = 1u << 0;
static constexpr uint32_t kMiscAllMask           = 0x7FFu; // 11 路 MISC 复位掩码 (bits[10:0])
static constexpr uint32_t kMiscPipeBit           = 1u << 3;

// Router / NHI 只读探针寄存器偏移（相对 kPorts[n].routerPhys）
static constexpr uint32_t kRouterMcuStatus       = 0x00018u;
static constexpr uint32_t kRouterSb1200c         = 0x1200Cu;
static constexpr uint32_t kRouterMcuCtrl         = 0x22000u;
static constexpr uint32_t kRouterMcuCommand      = 0x2200cu; // control_offset + 0x0C
static constexpr uint32_t kRouterMcuShared       = 0x22010u;
static constexpr uint32_t kRouterMcuIrqAck       = 0x22018u;
static constexpr uint32_t kRouterMcuIrqEnable    = 0x2201cu;
static constexpr uint32_t kRouterNhiBase         = 0x3F000u;
static constexpr uint32_t kNhiHostCapsOff        = 0x39640u; // USB4 spec HOST_CAPS
static constexpr uint32_t kRouterNhiHostCaps     = kRouterNhiBase + kNhiHostCapsOff; // 0x78640

} // namespace x1e_usb4
