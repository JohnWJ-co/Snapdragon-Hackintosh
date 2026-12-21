/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 根路由器只读枚举。大小上限由 CS1 的 6 位 Max Adapter 指定，调用方提供存储。
#pragma once
#include "X1EUsb4Ctl.h"

namespace x1e_usb4 {

struct AdapterInfo {
    uint32_t type;
    uint8_t maxIn, maxOut;
    uint8_t firstCapability;
    bool plugged;
};

struct RootInfo {
    uint64_t uid;
    uint16_t vendor, device;
    uint8_t upstream, maxAdapter, revision, usb4Version;
    AdapterInfo adapters[64]; // 以实际适配器编号索引，0 保留
};

// read 必须在收到匹配的完整配置响应后才返回 true；拔线或代次变化立即失败。
template<class Reader>
bool discoverRoot(Reader &read, RootInfo &out)
{
    out = {};
    uint32_t cs[9] = {}, verify[9] = {};
    const ConfigRead root{0, 0, 9, 0, 0, Space::Router};
    if (!read(root, cs)) return false;
    RootInfo info{};
    info.vendor = uint16_t(cs[0]);
    info.device = uint16_t(cs[0] >> 16);
    info.upstream = (cs[1] >> 8) & 63;
    info.maxAdapter = (cs[1] >> 14) & 63;
    info.revision = cs[1] >> 24;
    info.usb4Version = cs[4] >> 24;
    info.uid = (uint64_t(cs[7]) << 32) | cs[8];
    if (!info.vendor || info.vendor == 0xffff || !info.upstream || info.upstream > info.maxAdapter ||
        (cs[1] & (7u << 20)) || cs[2] || (cs[3] & 0x00ffffffu) != 0u ||
        !(cs[6] & (1u << 24)) || !info.uid || info.uid == ~uint64_t(0)) return false;
    unsigned lanes = 0;
    for (uint8_t i = 1; i <= info.maxAdapter; ++i) {
        uint32_t a[6] = {};
        if (!read(ConfigRead{0, 0, 6, i, 0, Space::Adapter}, a)) return false;
        const uint32_t adpType = a[2] & 0xffffffu;
        if (adpType == 0xffffffu) return false;
        if (!adpType) continue; // 未实现的保留适配器槽位
        info.adapters[i] = {adpType, uint8_t(a[5] & 127), uint8_t((a[5] >> 11) & 127),
                            uint8_t(a[1]), bool(a[4] & (1u << 30))};
        if (info.adapters[i].type == 1) ++lanes;
    }
    if (!lanes || info.adapters[info.upstream].type != 2 || !read(root, verify)) return false;
    for (unsigned i = 0; i < 9; ++i) if (cs[i] != verify[i]) return false;
    out = info;
    return true;
}

} // namespace x1e_usb4
