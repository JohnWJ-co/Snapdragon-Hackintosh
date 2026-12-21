/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Port 0 运行时预检。只读 GCC 和被启动隔离的 DWC3。无 PHY、PIPE、复位写接口。
#pragma once
#include "X1EUsb4Lease.h"
#include "X1EUsb4Supply.h"

namespace x1e_usb4 {
namespace port0 {
struct Evidence {
    uint64_t ticket = 0;
    Supply supply{};
    Dwc3BootSample dwc{};
    bool sampled = false, controller = false, released = false;
    const char *stage = "not-claimed";
};

// 仅判断是否可读已知的 DWC3 窗口。PIPE 属于 HALT_SKIP，不能在这里判定锁相。
template<class Read>
bool dwcPowered(const Read &rd)
{
    for (unsigned i = Usb30Gdscr; i <= PhyGdscr; ++i)
        if ((rd(fields[i].offset) & (kGdscPwrOn | kGdscSwCollapse)) != kGdscPwrOn) return false;
    for (unsigned i = Usb30Master; i <= Usb3CfgNoc; ++i)
        if ((rd(fields[i].offset) & (kCbcrEnable | kCbcrClkOff)) != kCbcrEnable) return false;
    for (unsigned i = Usb30Bcr; i <= Usb0PhyBcr; ++i)
        if (rd(fields[i].offset) & kBcrAssert) return false;
    return true;
}

// 固定读序列，先匹配控制器，再确认两遍严格空载。不触碰 PORTSC W1C。
template<class Bus, class Current>
bool readIdle(Bus &bus, const Current &current, Evidence &out)
{
    const uint32_t offsets[] = {0,4,0xc120,0xc110,0x20,0x24,0x420,0x430};
    auto gcc = [&](uint32_t off){ return bus.gcc(off); };
    Dwc3BootSample first{};
    for (unsigned pass=0; pass<2; ++pass) {
        uint32_t words[8]{};
        for (unsigned j=0; j<8; ++j) {
            if (!current() || !dwcPowered(gcc) || !bus.awake()) return false;
            words[j] = bus.dwc(offsets[j]);
            if (words[j] == UINT32_MAX) return false;
            if (j == 3 && !matchesDwc3(1,0x0a600000,2,0x1420,words[0],words[1],words[2],words[3]))
                return false;
        }
        const Dwc3BootSample s{words[4],words[5],words[6],words[7]};
        if (pass && !first.same(s)) return false;
        first = s;
    }
    if (!current() || !dwcPowered(gcc)) return false;
    out.dwc = first;
    out.controller = true;
    return first.idle();
}

// 现有 U1 只允许在继承的 USB3 状态不变时检查 Router，禁止代替 xHCI 撤票。
template<class Bus>
bool unchanged(Bus &bus, const Supply &s)
{
    auto gcc = [&](uint32_t off){ return bus.gcc(off); };
    if (!bus.awake() || !dwcPowered(gcc)) return false;
    const Index shared[] = {Usb3Aux,Usb3ComAux,Usb3Pipe,Usb3Mux,Usb34Mux,P2rr2pMux,PcieMux,Dp0PhyBcr};
    for (Index i : shared) {
        const uint32_t v = gcc(fields[i].offset);
        if (v == UINT32_MAX || v != s[i]) return false;
    }
    return bus.awake();
}

template<class Bus, class Current>
bool preflight(Bus &bus, const Current &current, Evidence &out)
{
    out.stage = "supply-unavailable";
    auto gcc = [&](uint32_t off){ return bus.gcc(off); };
    if (capture(2,BootState::Idle,gcc,current,out.supply) != Result::Stable) return false;
    out.sampled = true;
    const auto a = assess(out.supply);
    out.stage = "domain-busy";
    if (a.domains != 3 || (out.supply[Usb4Gdscr] & (kGdscPwrOn | kGdscSwCollapse)) != kGdscSwCollapse ||
        (out.supply[TunnelGdscr] & (kGdscPwrOn | kGdscSwCollapse)) != kGdscSwCollapse) return false;
    out.stage = "pipe-busy";
    if (a.pipes || (a.branches & 0xff00u)) return false;
    out.stage = "dwc-clock-or-reset";
    if (!unchanged(bus,out.supply)) return false;
    out.stage = "dwc-unavailable";
    if (!readIdle(bus,current,out)) {
        if (out.controller) out.stage = "dwc-not-idle";
        return false;
    }
    out.stage = "idle";
    return true;
}
} // namespace port0
} // namespace x1e_usb4
