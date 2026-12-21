/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 显示和 USB4 共用 PAN 编码。避免在 USB4 内实例化 DP 驱动状态。
#pragma once
#include <stdint.h>
namespace x1e_typec_dp {
struct PanPortInfo {
    bool     valid = false;
    uint8_t  orientation = 0; // 0=normal, 1=flipped
    uint8_t  mux = 0;         // 0=none, 1=USB3, 2=DP, 3=USB3+DP, 4=tunneling
    uint8_t  pinAssign = 0;   // 3=Pin C (4-lane DP), 4=Pin D (2-lane DP + USB3), 5=Pin E, 6=Pin F
    uint16_t svid = 0;
    bool     hpd = false;
};

static inline uint32_t packPort(uint8_t orientation, uint8_t mux, uint8_t pin, uint16_t svid, bool hpd)
{
    if (orientation > 1 || mux > 4 || pin > 63) return 0;
    return (uint32_t(svid) << 16) | 0x8000u | (uint32_t(hpd) << 10) |
           (uint32_t(pin) << 4) | (uint32_t(mux) << 1) | orientation;
}

static inline PanPortInfo unpackPort(uint32_t word)
{
    PanPortInfo port{};
    port.valid = (word & 0x8000u) != 0;
    port.orientation = word & 1u;
    port.mux = (word >> 1) & 7u;
    port.pinAssign = (word >> 4) & 63u;
    port.svid = static_cast<uint16_t>(word >> 16);
    port.hpd = (word & 0x400u) != 0;
    return port;
}

} // namespace x1e_typec_dp
