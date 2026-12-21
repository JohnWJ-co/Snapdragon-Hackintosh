/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Port 0 空载交接的 GCC 只读预检。板级依据和布局见
// research/2026-12-19-usb4-runtime/supply.md。
#pragma once
#include "X1EUsb4Regs.h"
#include "X1EUsb4Reservation.h"

namespace x1e_usb4 {
namespace port0 {
static_assert(kReservedPort == 0 && kReservedBus == 2, "Port 0 only");

// V1 顺序固定。分组内索引也决定下方判读位图的顺序。
enum Index : unsigned {
    Usb30Gdscr, PhyGdscr, Usb4Gdscr, TunnelGdscr,
    Usb30Master, Usb30MockUtmi, Usb30Sleep, Usb3Aggre, Usb3CfgNoc, Usb3Aux, Usb3ComAux, Usb3Pipe,
    Usb4Master, Usb4Sys, Usb4CfgAhb, Usb4Aggre, Usb4Tmu, Usb4SbIf, PhyRx0, PhyRx1,
    Usb30Bcr, Usb3PhyBcr, Usb3PhyPhyBcr, Usb0PhyBcr, Usb4Bcr, Usb4PhyBcr, Dp0PhyBcr,
    ExtraPhyReset, TunnelBcr, MiscBcr,
    Usb3Mux, Usb34Mux, PhySysMux, PhyRx0Mux, PhyRx1Mux, P2rr2pMux, P2rr2pPipe,
    PcieCmd, PcieMux, PcieVote, PcieStatus, Usb4UsbPipe, Pcie0Status, Usb4CfgGdscr,
    count
};
struct Supply {
    uint32_t data[count];
    uint32_t operator[](Index i) const { return data[i]; }
};
static_assert(sizeof(Supply) == 176, "Port 0 GCC supply ABI v1");

constexpr auto &hw = kPorts[0];
constexpr uint32_t block = hw.gccBase;
constexpr uint32_t kPhyPcieVote = 1u << 19;
constexpr uint32_t kPcie0Vote = 1u << 25;
struct Field { uint32_t offset, mask = UINT32_MAX; };
constexpr Field fields[] = {
    {0x39004}, {0x50024}, {block + kOffGdscr}, {0xa0004},
    {0x39018}, {0x39028}, {0x39024}, {0x39090}, {0x3908c}, {0x39060}, {0x39064}, {0x39068},
    {block + kOffMasterCbcr}, {block + kOffSysCbcr}, {block + kOffCfgAhbCbcr},
    {block + kOffAggreAxiCbcr}, {block + kOffTmuCbcr}, {block + kOffSbIfCbcr},
    {block + kOffPhyRx0Cbcr}, {block + kOffPhyRx1Cbcr},
    {0x39000}, {0x50000}, {0x50004}, {0x50020}, {block + kOffBcr}, {hw.phyBcr}, {0x50010},
    {hw.extraPhyReset}, {hw.pcieTunnelBcr}, {hw.miscBcr},
    {0x3906c}, {0x39070}, {block + kOffPhySysMux}, {block + kOffPhyRx0Mux},
    {block + kOffPhyRx1Mux}, {block + kOffPhyP2rr2pMux}, {block + kOffPhyP2rr2pCbcr},
    {block + 0xe8}, {block + 0x104}, {0x52010, kPhyPcieVote | kPcie0Vote},
    {block + 0x48}, {block + kOffPhyUsbPipeCbcr}, {0xa0044}, {block + kOffCfgGdscr},
};
constexpr bool validOffsets() {
    if (sizeof(fields) / sizeof(fields[0]) != count) return false;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t off = fields[i].offset;
        if (!off || (off & 3) || off >= kGccSize || !fields[i].mask) return false;
        for (unsigned j = 0; j < i; ++j) if (off == fields[j].offset) return false;
    }
    return true;
}
static_assert(validOffsets(), "invalid Port 0 GCC sample layout");

enum class Result { Ineligible, Revoked, BadRead, Changed, Stable };

// 调用方验证控制器身份、隔离及启动回执。current() 继续核对本轮所有权和代次。
// 只有两遍保留字段一致且最终回执仍有效才可发布，全程不接收写接口。
template<class Read, class Current>
Result capture(unsigned bus, BootState state, const Read &read, const Current &current, Supply &out)
{
    out = {};
    if (bus != kReservedBus || state != BootState::Idle) return Result::Ineligible;
    Supply first{};
    for (unsigned pass = 0; pass < 2; ++pass) {
        uint32_t any = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (!current()) return Result::Revoked;
            const uint32_t raw = read(fields[i].offset);
            if (raw == UINT32_MAX) return Result::BadRead;
            const uint32_t value = raw & fields[i].mask;
            if (pass && first.data[i] != value) return Result::Changed;
            first.data[i] = value;
            any |= value;
        }
        if (!any) return Result::BadRead;
    }
    if (!current()) return Result::Revoked;
    out = first;
    return Result::Stable;
}

// 仅解释 Stable 缓存。GCC 无法确认外部 LDO、CX、参考时钟或 PIPE 波形。
struct Assessment {
    uint32_t domains, branches, pipes, resets;
    static constexpr bool railsConfirmed = false;
};
inline Assessment assess(const Supply &s)
{
    Assessment a{};
    for (unsigned i = Usb30Gdscr; i <= TunnelGdscr; ++i)
        if ((s.data[i] & (kGdscPwrOn | kGdscSwCollapse)) == kGdscPwrOn)
            a.domains |= 1u << (i - Usb30Gdscr);
    for (unsigned i = Usb30Master; i <= PhyRx1; ++i)
        if (s.data[i] & kCbcrEnable) a.branches |= 1u << (i - Usb30Master);
    // 共享 PCIe 选择器的两票分别记录。USB PIPE 的 HWCG 单列。
    if (s[P2rr2pPipe] & kCbcrEnable) a.pipes |= 1u << 0;
    if (s[Usb4UsbPipe] & kCbcrEnable) a.pipes |= 1u << 1;
    if (s[Usb4UsbPipe] & kCbcrHwCtl) a.pipes |= 1u << 2;
    if (s[PcieVote] & kPhyPcieVote) a.pipes |= 1u << 3;
    if (s[PcieVote] & kPcie0Vote) a.pipes |= 1u << 4;
    for (unsigned i = Usb30Bcr; i <= TunnelBcr; ++i)
        if (s.data[i] & kBcrAssert) a.resets |= 1u << (i - Usb30Bcr);
    a.resets |= (s[MiscBcr] & kMiscAllMask) << 16;
    return a;
}
} // namespace port0
} // namespace x1e_usb4
