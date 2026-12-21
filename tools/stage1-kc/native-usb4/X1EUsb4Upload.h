/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// X1E80100 Port 0 的 MCU RAM 两段传输。未接到 U1，也不操作 RUN、DROM 和 UID。
// 格式依据 research/2026-12-19-usb4-u1-live/mcu-notes.md。
#pragma once
#include "X1EUsb4Fw.h"

namespace x1e_usb4 {

enum class UploadResult { Verified, InvalidImage, NotReady, WriteFailed, ReadbackFailed };

// image 必须由调用方私有持有至函数返回，不能直接传共享映射。总线提供相对 Router
// 的 32 位访问。ready() 负责时钟、复位、独占、MCU 停止以及冷启动阶段检查。
// 出错后禁止启动，调用方必须复位并重新完成前置步骤，绝不从中间续传。
template<class Bus, class Hash>
UploadResult uploadPort0(Bus &bus, const uint8_t *image, size_t length, Hash hash)
{
    if (verifyFirmware(image, length, hash) != FirmwareStatus::Verified)
        return UploadResult::InvalidImage;
    struct Span { uint32_t source, dest, bytes; };
    // 固定目标地址，硬件写地址不由附件中的偏移动态决定。跳过两个记录头。
    constexpr Span spans[] = {{8, 0x13000, 31360}, {31376, 0x1b000, 9440}};
    static_assert(spans[0].source + spans[0].bytes + 8 == spans[1].source &&
                  spans[1].source + spans[1].bytes == 40816 &&
                  spans[0].dest + spans[0].bytes <= spans[1].dest &&
                  spans[1].dest + spans[1].bytes <= 0x20f20, "invalid X1 MCU RAM map");
    // 全部写完再检查两段，避免第二段覆盖第一段的地址别名故障漏检。
    for (unsigned pass = 0; pass != 2; ++pass) {
        for (const Span &s : spans) {
            for (uint32_t i = 0; i < s.bytes; i += 4) {
                if (!bus.ready()) return UploadResult::NotReady;
                const uint32_t word = fwWord(image + s.source + i);
                if (!pass) {
                    if (!bus.write(s.dest + i, word)) return UploadResult::WriteFailed;
                } else {
                    uint32_t back = 0;
                    if (!bus.read(s.dest + i, back) || back != word) return UploadResult::ReadbackFailed;
                }
            }
        }
        if (!pass && !bus.flush()) return UploadResult::WriteFailed;
    }
    return bus.ready() ? UploadResult::Verified : UploadResult::NotReady;
}

} // namespace x1e_usb4
