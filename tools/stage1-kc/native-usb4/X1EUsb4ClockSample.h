/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// X1E80100 右口。仅采集 GCC，不打开 Router、TCSR、DWC3 或 QMP 窗口。
// 规格核对见 research/2026-12-19-usb4-port2-clocks/resources.md。
#pragma once
#include "X1EUsb4Regs.h"
#include "X1EUsb4Reservation.h"

namespace x1e_usb4 {
namespace port2 {
static_assert(kReservedPort == 2 && kReservedBus == 1, "Port 2 observer only");
constexpr auto &hw = kPorts[2];
constexpr uint32_t block = hw.gccBase;
static_assert(block == 0x11000 && !hw.u1Allowed, "read-only GCC sample");

// IORegistry V1，按顺序发布小端 DWORD。投票寄存器只保留本端口的位。
// 三路 PIPE 的分支和选择器都只是配置观测值，不提供运行时授权。
struct Field { uint32_t offset, mask = UINT32_MAX; };
constexpr Field fields[] = {
    {block + kOffGdscr}, {0xa2004}, {0xa3024},
    {hw.pcieTunnelBcr}, {block + kOffBcr}, {hw.phyBcr}, {hw.miscBcr},
    {block + kOffPhySysMux}, {block + kOffPhyRx0Mux}, {block + kOffPhyRx1Mux},
    {block + kOffPhyRx0Cbcr}, {block + kOffPhyRx1Cbcr},
    {block + kOffPhyP2rr2pMux}, {block + kOffPhyP2rr2pCbcr},
    {0xa2070}, {0xa2068}, {block + kOffPhyUsbPipeCbcr},
    {block + 0xe8}, {block + 0x104}, {0x52028, 2u}, {block + 0x48},
    {block + kOffMasterCbcr}, {block + kOffSysCbcr}, {block + kOffCfgAhbCbcr},
    {block + kOffAggreAxiCbcr}, {block + kOffTmuCbcr}, {block + kOffSbIfCbcr},
};
constexpr unsigned count = sizeof(fields) / sizeof(fields[0]);
constexpr bool validOffsets() {
    for (unsigned i = 0; i < count; ++i) {
        if ((fields[i].offset & 3) || fields[i].offset >= kGccSize || !fields[i].mask) return false;
        for (unsigned j = 0; j < i; ++j) if (fields[i].offset == fields[j].offset) return false;
    }
    return true;
}
static_assert(validOffsets(), "invalid GCC sampling layout");
struct Clocks { uint32_t data[count]; };
static_assert(sizeof(Clocks) == 108, "Port 2 clock ABI v1");

enum class Result { Ineligible, BadRead, Changed, Stable };
inline bool eligible(unsigned bus, BootState state) {
    return bus == kReservedBus && (state == BootState::HaltedPCD || state == BootState::Halted ||
                                   state == BootState::Idle);
}

template<class Read>
Result capture(unsigned bus, BootState state, Read read, Clocks &out)
{
    out = {};
    if (!eligible(bus, state)) return Result::Ineligible;
    Clocks first{};
    for (unsigned pass = 0; pass < 2; ++pass) {
        uint32_t any = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto raw = read(fields[i].offset);
            if (raw == UINT32_MAX) return Result::BadRead;
            const uint32_t value = raw & fields[i].mask;
            if (pass && first.data[i] != value) return Result::Changed;
            first.data[i] = value;
            any |= value;
        }
        if (!any) return Result::BadRead;
    }
    out = first;
    return Result::Stable;
}
} // namespace port2
} // namespace x1e_usb4
