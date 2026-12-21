/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// X1E80100 Port 0 USB4 RX 均衡。当前仅宿主模拟，未接 MMIO。
// 来源和边界见 research/2026-12-19-usb4-handoff/README.md。
#pragma once
#include "X1EUsb4Port.h"

namespace x1e_usb4 {

// 这些条件必须由后端当场确认，不能从 U1 上一次成功的探针推断。
struct PhyWindow {
    uint64_t base;
    bool exclusive, rails, clocks, resetReleased, usb4Mode, quiescent;
    bool safe() const {
        return base == 0xfd5000 && exclusive && rails && clocks && resetReleased && usb4Mode && quiescent;
    }
};

enum class EqResult { Applied, Refused, Restored, Quarantined };

// 仅在 USB4 基础表已编程、双 RX 尚静止时调用。调用者须串行化端口和供电，
// window() 只查询上游资源，不能通过试读 PHY 检测断电。每条写操作都可能已生效。
// 恢复需要继续持有供电和互斥，不能在掉电或归还资源后尝试 MMIO。
template<class Bus>
EqResult tunePort0(Bus &bus, Port0Handoff &port, Port0Handoff::Ticket ticket)
{
    constexpr uint32_t rx[] = {0x600 + 0x300, 0xc00 + 0x300};
    constexpr uint8_t generic = 0x6a, board = 0x6f;
    auto accessible = [&] { return bus.window().safe(); };
    auto current = [&] { return port.mayProgram(ticket, bus.pan()) && accessible(); };
    auto read = [&](unsigned i, uint8_t &value) {
        uint32_t raw = 0;
        if (!bus.read(rx[i],raw)) return false;
        value = uint8_t(raw);
        return raw == value || raw == value * 0x01010101u;
    };
    uint8_t saved[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        if (!current() || !read(i,saved[i]) || (saved[i] != generic && saved[i] != board))
            return EqResult::Refused;
    }
    unsigned touched = 0;
    auto undo = [&] {
        if (!touched) return EqResult::Refused;
        if (!port.retire(ticket)) return EqResult::Quarantined;
        // 仅回退本次写过的通道。PAN 可能已经撤销，由独占的清理路径执行。
        bool ok = true;
        for (unsigned i = 2; i-- > 0;) {
            if (!(touched & (1u << i))) continue;
            if (!accessible()) { ok = false; break; }
            if (!bus.write(rx[i],saved[i])) ok = false;
        }
        if (!accessible() || !bus.flush()) ok = false;
        for (unsigned i = 0; ok && i < 2; ++i) {
            uint8_t value = 0;
            ok = accessible() && read(i,value) && value == saved[i];
        }
        if (ok && accessible()) return EqResult::Restored; // 仍为 Retiring，需外层完成其余清理
        port.finish(ticket,false,false,false);
        return EqResult::Quarantined;
    };
    for (unsigned i = 0; i < 2; ++i) {
        if (saved[i] == board) continue;
        if (!current()) return undo();
        touched |= 1u << i;
        if (!bus.write(rx[i],board)) return undo();
    }
    if (touched && (!current() || !bus.flush())) return undo();
    for (unsigned i = 0; i < 2; ++i) {
        uint8_t value = 0;
        if (!current() || !read(i,value) || value != board) return undo();
    }
    return current() ? EqResult::Applied : undo();
}

} // namespace x1e_usb4
