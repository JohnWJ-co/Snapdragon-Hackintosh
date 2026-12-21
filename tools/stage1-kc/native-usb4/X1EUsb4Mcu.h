/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 仅用于宿主总线模型。没有与 U1 共用的硬件后端。
#pragma once
#include "X1EUsb4Identity.h"
#include "X1EUsb4Upload.h"

namespace x1e_usb4 {

// 调用者已独占端口，已完成固件全量回读、路由、定时器，MCU 仍停止。
// 输出的 UID 仅源于已核验的本机序号，禁止从外部 DROM 导入。
template<class Bus>
UploadResult stagePort0Identity(Bus &bus, uint32_t serial)
{
    LocalDrom drom{};
    if (!composePort0(serial, drom)) return UploadResult::InvalidImage;
    constexpr uint32_t start = 0x20f20, count = sizeof(drom.data)/4;
    static_assert(start + sizeof(drom.data) <= 0x22000 && count == 29, "X1 DROM range");
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < count+2; ++i) {
            if (!bus.ready()) return UploadResult::NotReady;
            const uint32_t address = i < 2 ? 0x801c + i*4 : start + (i-2)*4;
            const uint32_t source = i < 2 ? 5 - i*4 : (i-2)*4;
            const uint32_t word = fwWord(drom.data+source);
            if (pass == 0) {
                if (!bus.write(address, word)) return UploadResult::WriteFailed;
            } else {
                uint32_t back;
                if (!bus.read(address, back) || back != word) return UploadResult::ReadbackFailed;
            }
        }
        if (!pass && !bus.flush()) return UploadResult::WriteFailed;
    }
    return bus.ready() ? UploadResult::Verified : UploadResult::NotReady;
}

// 只处理 RUN/READY 和共享区，不发送 preset 或启动 DMA。
// 调用者在 PHY 和适配器就绪后才允许 canStart()。后端的每次读写也必须检查所有权，
// stopAndConfirm() 只允许停止本次启动的 MCU。无法确认停止时不允许释放电源/时钟。
enum class McuResult { Running, Refused, Stale, BusError, Timeout, BadShared, StopUnconfirmed };

template<class Bus>
McuResult startPort0Mcu(Bus &bus, uint32_t &shared)
{
    constexpr uint32_t control = 0x22000, state = 0x18, host = 0x8018, pointer = 0x22010;
    constexpr uint32_t run = 1, ready = 1u << 24;
    shared = 0;
    if (!bus.canStart()) return McuResult::Refused;
    auto read = [&](uint32_t reg, uint32_t &value) {
        return bus.read(reg, value) && value != 0xffffffffu;
    };
    uint32_t v, offset;
    if (!read(control, v)) return McuResult::BusError;
    if (v & run) return McuResult::Refused;
    if (!bus.update(host, ready, 0) || !bus.flush() || !read(state, v)) return McuResult::BusError;
    if (v & ready) return McuResult::Stale;
    auto fail = [&](McuResult reason) {
        return bus.stopAndConfirm() ? reason : McuResult::StopUnconfirmed;
    };
    if (!bus.update(control, run, run) || !bus.flush() || !read(control, v) || !(v & run))
        return fail(McuResult::BusError);
    // 同时限制轮数和单调时间，避免时钟不前进或 sleep 超时。
    const uint64_t start = bus.nowUs();
    for (unsigned poll = 0; poll <= 200; ++poll) {
        if (bus.nowUs()-start > 1000000) break;
        if (!read(state, v)) return fail(McuResult::BusError);
        if (v & ready) {
            if (!read(pointer, offset) || !read(control, v) || !(v & run) ||
                !read(state, v) || !(v & ready) || !read(pointer, v)) return fail(McuResult::BusError);
            if (offset != v || (offset & 3) || offset > 0xf000 - 12) return fail(McuResult::BadShared);
            if (bus.nowUs()-start > 1000000) break;
            shared = 0x13000 + offset;
            return McuResult::Running;
        }
        if (poll < 200) bus.waitUs(5000);
    }
    return fail(McuResult::Timeout);
}

} // namespace x1e_usb4
