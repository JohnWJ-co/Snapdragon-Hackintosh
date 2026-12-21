/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// R1 单物理口空载快照。仅生成属性，调用方仍需校验 CM 代次及域、插座归属。
#pragma once
#include "X1EUsb4Root.h"

namespace x1e_usb4 {

struct LaneInfo {
    uint32_t cs0, cs1;
    uint8_t capOff = 0;
};

struct IdleTree {
    RootInfo root;
    LaneInfo lanes[64];
};

// 当前只识别 8 位短能力指针。如实读取 Lane 能力（requireDisabled=true 时额外要求 state==7）。
template<class Reader>
bool readIdleLane(Reader &read, uint8_t port, uint8_t start, LaneInfo &out, bool requireDisabled = false)
{
    out = {};
    uint32_t visited[8] = {};
    uint8_t next = start;
    for (unsigned step = 0; step < 32 && next >= 9 && next != 255; ++step) {
        const uint32_t mask = 1u << (next % 32);
        if (visited[next / 32] & mask) return false;
        visited[next / 32] |= mask;
        uint32_t header[1] = {};
        if (!read(ConfigRead{0, next, 1, port, 0, Space::Adapter}, header)) return false;
        const uint8_t id = uint8_t(header[0] >> 8);
        if (id == 1) {
            uint32_t cap[2] = {};
            if (!read(ConfigRead{0, next, 2, port, 0, Space::Adapter}, cap) || cap[0] != header[0] ||
                !(cap[0] & (15u << 16)) || !(cap[0] & (3u << 20)) ||
                (requireDisabled && LaneStatus(cap[1]).state != 7))
                return false;
            out = {cap[0], cap[1], next};
            return true;
        }
        if (!id || id == 255) return false;
        next = uint8_t(header[0]);
    }
    return false;
}

// 调用方在工作线程提供存储。读取两次全树，逐字段比较，避免比较结构体填充字节。
template<class Reader>
bool captureIdleTree(Reader &read, IdleTree &out)
{
    out = {};
    IdleTree sample{};
    for (unsigned pass = 0; pass < 2; ++pass) {
        RootInfo root{};
        if (!discoverRoot(read, root)) return false;
        const RootInfo &prev = sample.root;
        if (pass && (prev.uid != root.uid || prev.vendor != root.vendor || prev.device != root.device ||
                     prev.revision != root.revision || prev.usb4Version != root.usb4Version ||
                     prev.maxAdapter != root.maxAdapter || prev.upstream != root.upstream)) return false;
        unsigned lanes = 0;
        for (uint8_t n = 1; n <= root.maxAdapter; ++n) {
            const AdapterInfo &a = root.adapters[n], &b = prev.adapters[n];
            if (pass && (a.type != b.type || a.maxIn != b.maxIn || a.maxOut != b.maxOut ||
                         a.firstCapability != b.firstCapability || a.plugged != b.plugged)) return false;
            if (a.type == 2 && n != root.upstream) return false;
            if (a.type != 1) continue;
            LaneInfo lane{};
            if (a.plugged || ++lanes > 2 || !readIdleLane(read, n, a.firstCapability, lane, false)) return false;
            if (pass && (lane.cs0 != sample.lanes[n].cs0 || lane.cs1 != sample.lanes[n].cs1)) return false;
            sample.lanes[n] = lane;
        }
        sample.root = root;
    }
    out = sample;
    return true;
}

// 只对尚未注册的属性字典调用。失败时丢弃整组字典，禁止发布半棵树。
// port == 0 表示根 Switch，Host Interface 是它的父 Port，其余非零适配器是子 Port。
template<class PutNumber>
bool fillRootProperties(const IdleTree &tree, unsigned port, PutNumber put)
{
    const RootInfo &r = tree.root;
    if (!r.uid || !r.upstream || r.upstream > r.maxAdapter || r.maxAdapter >= 64 ||
        port > r.maxAdapter || r.adapters[r.upstream].type != 2) return false;
    if (!port) {
        return put("UID", r.uid, 64) && put("Route String", 0, 64) && put("Depth", 0, 32) &&
               put("Vendor ID", r.vendor, 32) && put("Device ID", r.device, 32) &&
               put("Revision ID", r.revision, 32) && put("Upstream Port Number", r.upstream, 32) &&
               put("Max Port Number", r.maxAdapter, 32);
    }
    const AdapterInfo &a = r.adapters[port];
    if (!a.type || !put("Adapter Type", a.type, 32) || !put("Port Number", port, 32) ||
        !put("Max In Hop ID", a.maxIn, 32) || !put("Max Out Hop ID", a.maxOut, 32)) return false;
    if (a.type != 1) return true;
    const auto &lane = tree.lanes[port];
    const LaneStatus link(lane.cs1);
    if (!lane.cs0) return true;
    return put("Supported Link Speed", (lane.cs0 >> 16) & 15, 32) &&
           put("Supported Link Width", (lane.cs0 >> 20) & 3, 32) &&
           put("Current Link Speed", link.speed, 32) && put("Current Link Width", link.width, 32) &&
           put("Target Link Speed", lane.cs1 & 15, 32) && put("Target Link Width", (lane.cs1 >> 4) & 3, 32);
}

} // namespace x1e_usb4
