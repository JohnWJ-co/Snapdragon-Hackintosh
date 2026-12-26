/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Port 0 的 PAN 线缆信息。按 USB PD Enter_USB 和本机 7.3.8 模块的字段定义，
// 只计算候选值，不发 Enter_USB，不写 PS8830。见 research/2026-12-19-usb4-handoff。
#pragma once
#include "../native-display/X1EPanPort.h"

namespace x1e_usb4 {

struct Cable {
    uint32_t eudo = 0;
    uint8_t ps8830[3] = {};
    bool valid() const { return eudo != 0; }
};

// A tunnel under the Intel SVID is Thunderbolt 3, any other one is USB4.
inline bool panIsTbt3(uint32_t word)
{
    const auto p = x1e_typec_dp::unpackPort(word);
    return p.valid && p.mux == 4u && p.svid == 0x8087u;
}

inline Cable usb4Cable(uint32_t word, uint32_t ext)
{
    const auto p = x1e_typec_dp::unpackPort(word);
    // 只认标准 USB4。TBT3 的 VDO 不能套用 USB4。bit6 和未识别的尾部保留待采样。
    if (word != x1e_typec_dp::packPort(p.orientation, 4, 0, 0xff00, false) ||
        (ext & ~0x09u)) return {};
    const unsigned gen = 2 + (ext & 1u);  // PAN speed 0/1 -> EUDO Gen 2/3
    const unsigned type = (ext >> 3) & 1u;  // 只接受被动或有重定时器的线缆
    const uint8_t select = uint8_t(1u | (p.orientation << 1) | (type << 2));
    return {(2u << 28) | (gen << 21) | (type << 19), {select, 0, 0x80}};
}

} // namespace x1e_usb4
