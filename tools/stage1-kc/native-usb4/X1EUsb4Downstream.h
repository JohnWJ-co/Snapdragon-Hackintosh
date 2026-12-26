/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4Downstream.h: Yoga Slim 7x (X1E80100) USB4 / 雷电 4 下游 Device Router 枚举、
 * Dual-Lane 40G Bonding、DROM 读取及 PCIe 隧道 Path 编程。
 * 纯 C++17，无内核头依赖，可宿主机 ASan/UBSan 单测。
 *
 * 寄存器与协议依据（净室实现）：
 *   - USB4 1.0 Specification § 8.2 (Router / Adapter / Path Configuration Space, Router Op 0x24)
 *   - refs/intel_tbtools/src/data/registers.json (MIT)
 *   - refs/intel_tbtools/src/usb4.rs (MIT)
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "X1EUsb4Ctl.h"
#include "X1EUsb4Drom.h"
#include "X1EUsb4Ip.h"
#include "X1EUsb4Root.h"

namespace x1e_usb4 {

// USB4 适配器类型 (ADP_CS_2[23:0])
static constexpr uint32_t kAdpTypeInactive  = 0x000000u;
static constexpr uint32_t kAdpTypeLane      = 0x000001u;
static constexpr uint32_t kAdpTypeHostIf    = 0x000002u;
static constexpr uint32_t kAdpTypeDpIn      = 0x0E0101u;
static constexpr uint32_t kAdpTypeDpOut     = 0x0E0102u;
static constexpr uint32_t kAdpTypePcieDown  = 0x100101u;
static constexpr uint32_t kAdpTypePcieUp    = 0x100102u;
static constexpr uint32_t kAdpTypeUsb3Down  = 0x200101u;
static constexpr uint32_t kAdpTypeUsb3Up    = 0x200102u;

// USB4 能力 ID
static constexpr uint8_t kAdpCapLane        = 1u;
static constexpr uint8_t kAdpCapPcie        = 4u;
static constexpr uint8_t kAdpCapVsec        = 5u;
static constexpr uint8_t kAdpCapUsb4        = 6u;

// Router Operation (ROUTER_CS_25 / ROUTER_CS_26)
static constexpr uint16_t kRouterCsMetadata = 25u;
static constexpr uint16_t kRouterCsOp       = 26u;
static constexpr uint16_t kRouterCsDataBase = 9u;
static constexpr uint32_t kRouterOpDromRead = 0x24u; // 36
static constexpr uint32_t kRouterOpValid    = (1u << 31);
static constexpr uint32_t kRouterOpOns      = (1u << 30);
static constexpr uint32_t kRouterOpStatMask = (0x3Fu << 24);

// PCIe 隧道固定参数（USB4 / Thunderbolt 规范）
static constexpr uint8_t  kTbPciHopId       = 8u;
static constexpr uint8_t  kTbPciPriority    = 3u;
static constexpr uint8_t  kTbPciWeight      = 1u;
static constexpr uint32_t kAdpPcieCs0Pe     = (1u << 31);

struct DownstreamAdapterInfo {
    uint32_t type = 0u;
    uint8_t  firstCap = 0u;
    uint8_t  maxInHop = 0u;
    uint8_t  maxOutHop = 0u;
    uint16_t totalBuffers = 0u;
    uint16_t nfcBuffers = 0u;
    bool     plugged = false;
    uint32_t laneCs0 = 0u;
    uint32_t laneCs1 = 0u;
    uint8_t  laneCapOff = 0u;
    uint8_t  pcieCapOff = 0u;
};

struct DownstreamRouterInfo {
    uint64_t route = 0ULL;
    uint16_t vendor = 0u;
    uint16_t device = 0u;
    uint8_t  revision = 0u;
    uint8_t  usb4Version = 0u;
    uint8_t  cmUsb4Version = 0u;
    uint8_t  upstreamPort = 0u;
    uint8_t  maxAdapter = 0u;
    uint8_t  depth = 0u;
    uint64_t uid = 0ULL;
    uint32_t rawCs[9] = {};
    DownstreamAdapterInfo adapters[64]{};

    uint8_t  upLane0 = 0u;
    uint8_t  upLane1 = 0u;
    uint8_t  upLane0Cap = 0u;
    uint8_t  upLane1Cap = 0u;
    uint8_t  pcieUpPort = 0u;
    uint8_t  pcieUpCap = 0u;
    uint8_t  usb3UpPort = 0u;
    bool     bonded = false;
    uint32_t linkSpeedGbps = 10u;
    uint32_t linkWidth = 1u;

    bool     dromValid = false;
    bool     configReady = false;
    DromIdentity drom{};
    uint8_t  dromRaw[1024] = {};
    uint16_t dromRawLen = 0u;
    const char *dromFailStep = "none";
    uint32_t dromLastOp = 0u;
    char     vendorName[64] = {};
    char     deviceName[64] = {};

    const char *step = "idle";

    // The upper three bits are the USB4 version. Thunderbolt 3 routers have values such as 0x02 and 0x10 here, and none of the
    // registers from ROUTER_CS_5 on.
    bool usb4() const { return (usb4Version >> 5) != 0u; }
};

inline void dsStrCopy(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0u) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0u;
    while (i + 1u < cap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

inline void fillFallbackRouterNames(DownstreamRouterInfo &dev)
{
    if (dev.dromValid && dev.drom.vendor[0]) {
        dsStrCopy(dev.vendorName, sizeof(dev.vendorName), dev.drom.vendor);
    } else {
        switch (dev.vendor) {
        case 0x174Cu: dsStrCopy(dev.vendorName, sizeof(dev.vendorName), "ASMedia"); break;
        case 0x8086u: dsStrCopy(dev.vendorName, sizeof(dev.vendorName), "Intel"); break;
        case 0x05C6u: dsStrCopy(dev.vendorName, sizeof(dev.vendorName), "Qualcomm"); break;
        case 0x1D6Bu: dsStrCopy(dev.vendorName, sizeof(dev.vendorName), "Linux Foundation"); break;
        case 0x0A27u: dsStrCopy(dev.vendorName, sizeof(dev.vendorName), "Apple Inc."); break;
        case 0x0B05u: dsStrCopy(dev.vendorName, sizeof(dev.vendorName), "ASUS"); break;
        case 0x12D5u: dsStrCopy(dev.vendorName, sizeof(dev.vendorName), "Equatorial"); break;
        case 0x00A1u: dsStrCopy(dev.vendorName, sizeof(dev.vendorName), "Acasis"); break;
        default:      dsStrCopy(dev.vendorName, sizeof(dev.vendorName), "USB4 Device"); break;
        }
    }

    if (dev.dromValid && dev.drom.model[0]) {
        dsStrCopy(dev.deviceName, sizeof(dev.deviceName), dev.drom.model);
    } else if (dev.vendor == 0x174Cu && dev.device == 0x2464u) {
        dsStrCopy(dev.deviceName, sizeof(dev.deviceName), "ASM2464PD USB4/TB4 SSD Enclosure");
    } else if (dev.vendor == 0x174Cu && dev.device == 0x2461u) {
        dsStrCopy(dev.deviceName, sizeof(dev.deviceName), "ASM2464PDX USB4/TB4 SSD Enclosure");
    } else if (dev.vendor == 0x8086u && (dev.device == 0x15EFu || dev.device == 0x15EBu)) {
        dsStrCopy(dev.deviceName, sizeof(dev.deviceName), "JHL7440 Thunderbolt 3 Controller");
    } else if (dev.vendor == 0x8086u && dev.device == 0x0B26u) {
        dsStrCopy(dev.deviceName, sizeof(dev.deviceName), "JHL8440 Thunderbolt 4 Controller");
    } else {
        dsStrCopy(dev.deviceName, sizeof(dev.deviceName), "USB4/Thunderbolt Device");
    }
}

// 查找指定适配器上的某个标准 Capability 偏移（短 8 位指针链，含防环）
template <class Ctl>
inline uint8_t findAdapterCapability(Ctl &ctl, uint64_t route, uint8_t port,
                                     uint8_t firstCap, uint8_t targetCapId,
                                     uint32_t timeoutUs = 100000u)
{
    uint32_t visited[8] = {};
    uint8_t cur = firstCap;
    for (unsigned step = 0u; step < 32u && cur >= 9u && cur != 0xFFu; ++step) {
        const uint32_t bit = 1u << (cur & 31u);
        if (visited[cur >> 5] & bit) break;
        visited[cur >> 5] |= bit;
        uint32_t hdr = 0u;
        if (!ctl.readConfig(ConfigRead{route, cur, 1u, port, 0u, Space::Adapter}, &hdr, timeoutUs))
            break;
        const uint8_t capId = uint8_t((hdr >> 8) & 0xFFu);
        if (capId == targetCapId) return cur;
        if (capId == 0u || capId == 0xFFu) break;
        const uint8_t next = uint8_t(hdr & 0xFFu);
        if (next == 0u || next == cur) break;
        cur = next;
    }
    return 0u;
}

// 枚举下游 Device Router（例如 route = 2ULL）
template <class Ctl>
inline bool enumerateDownstreamRouter(Ctl &ctl, uint64_t route, DownstreamRouterInfo &out,
                                      uint32_t timeoutUs = 200000u)
{
    out = {};
    out.route = route;
    out.step = "read-cs";
    if (route == 0ULL) return false;

    uint32_t cs[9] = {};
    uint8_t ingress = 0u;
    if (!ctl.readConfig(ConfigRead{route, 0u, 9u, 0u, 0u, Space::Router}, cs, timeoutUs, &ingress))
        return false;
    memcpy(out.rawCs, cs, sizeof(cs));

    const uint16_t vid = uint16_t(cs[0] & 0xFFFFu);
    const uint16_t did = uint16_t((cs[0] >> 16) & 0xFFFFu);
    if (vid == 0u || vid == 0xFFFFu) {
        out.step = "bad-vid";
        return false;
    }
    out.vendor = vid;
    out.device = did;
    out.usb4Version = uint8_t((cs[4] >> 24) & 0xFFu);
    // A Thunderbolt 3 router does not know its upstream adapter until somebody writes it there (tb_cfg_get_upstream_port).
    const uint8_t ownUp = uint8_t((cs[1] >> 8) & 0x3Fu);
    const uint8_t upAdp = (out.usb4() && ownUp != 0u) || ingress == 0u ? ownUp : ingress;
    const uint8_t maxAdp = uint8_t((cs[1] >> 14) & 0x3Fu);
    if (maxAdp == 0u || maxAdp >= 64u || upAdp == 0u || upAdp > maxAdp) {
        out.step = "bad-cs1";
        return false;
    }

    out.revision = uint8_t((cs[1] >> 24) & 0xFFu);
    out.upstreamPort = upAdp;
    out.maxAdapter = maxAdp;
    out.depth = uint8_t((cs[1] >> 20) & 0x7u);
    out.cmUsb4Version = uint8_t((cs[4] >> 8) & 0xFFu);
    // 与 discoverRoot() 及真 MacBook IOThunderboltSwitchUSB4 保持一致（cs[7] 为高 32 位，cs[8] 为低 32 位）
    out.uid = (uint64_t(cs[7]) << 32) | uint64_t(cs[8]);

    // 按 USB4 § 6.4.2.2 路由规则，必须同时写入 ROUTER_CS_1.Depth 与 ROUTER_CS_2/3 TopologyID Valid；
    // 否则下游在 V=1 && Depth=0 时会把后续针对 route=2 的读回包误判为非本地包并转发丢弃！
    uint8_t targetDepth = 0u;
    for (uint64_t r = route; r != 0ULL && targetDepth < 7u; r >>= 8) ++targetDepth;

    out.step = "write-topo";
    uint32_t cfg[4] = {
        (cs[1] & ~((0x7u << 20) | (0x3Fu << 8))) | (uint32_t(targetDepth & 7u) << 20) | (uint32_t(upAdp) << 8),
        uint32_t(route & 0xFFFFFFFFULL),
        uint32_t((route >> 32) & 0x00FFFFFFULL) | (1u << 31),
        out.usb4()
            ? ((cs[4] & 0xFF000000u) | (0x10u << 8) | 0xFFu)
            : ((cs[4] & ~0xFFu) | 0xFFu)
    };
    if (!ctl.writeConfig(route, Space::Router, 0u, 1u, cfg, 4u, timeoutUs))
        return false;

    out.step = "read-topo";
    uint32_t rb[6] = {};
    if (!ctl.readConfig(ConfigRead{route, 1u, 6u, 0u, 0u, Space::Router}, rb, timeoutUs))
        return false;
    for (unsigned i = 0u; i < 6u; ++i) out.rawCs[1u + i] = rb[i];
    if (((rb[0] >> 20) & 7u) != targetDepth || (rb[2] & (1u << 31)) == 0u) {
        out.step = "topo-invalid";
        return false;
    }
    out.depth = targetDepth;
    out.cmUsb4Version = uint8_t((rb[3] >> 8) & 0xFFu);

    // 扫描下游全部 Adapter 1..maxAdapter
    out.step = "scan-adps";
    out.upLane0 = upAdp;
    for (uint8_t p = 1u; p <= maxAdp; ++p) {
        uint32_t acs[6] = {};
        if (!ctl.readConfig(ConfigRead{route, 0u, 6u, p, 0u, Space::Adapter}, acs, timeoutUs))
            continue;
        DownstreamAdapterInfo &info = out.adapters[p];
        info.type = acs[2] & 0xFFFFFFu;
        info.firstCap = uint8_t(acs[1] & 0xFFu);
        info.nfcBuffers = uint16_t(acs[4] & 0x3FFu);
        info.totalBuffers = uint16_t((acs[4] >> 20) & 0x3FFu);
        info.plugged = ((acs[4] >> 30) & 1u) != 0u;
        info.maxInHop = uint8_t(acs[5] & 0x7Fu);
        info.maxOutHop = uint8_t((acs[5] >> 11) & 0x7Fu);

        if (info.type == kAdpTypeLane) {
            const uint8_t lcap = findAdapterCapability(ctl, route, p, info.firstCap, kAdpCapLane, timeoutUs);
            info.laneCapOff = lcap;
            if (lcap >= 9u) {
                uint32_t lc[2] = {};
                if (ctl.readConfig(ConfigRead{route, lcap, 2u, p, 0u, Space::Adapter}, lc, timeoutUs)) {
                    info.laneCs0 = lc[0];
                    info.laneCs1 = lc[1];
                }
            }
            if (p == out.upLane0) {
                out.upLane0Cap = lcap;
            }
        } else if (info.type == kAdpTypePcieUp && out.pcieUpPort == 0u) {
            out.pcieUpPort = p;
            info.pcieCapOff = findAdapterCapability(ctl, route, p, info.firstCap, kAdpCapPcie, timeoutUs);
            out.pcieUpCap = info.pcieCapOff;
        } else if (info.type == kAdpTypeUsb3Up && out.usb3UpPort == 0u) {
            out.usb3UpPort = p;
        }
    }

    // Lane 1 follows lane 0, a router with a second port has another pair before or after them.
    const unsigned pair[] = {upAdp + 1u, upAdp - 1u};
    for (unsigned p : pair) {
        if (p == 0u || p > maxAdp || out.adapters[p].type != kAdpTypeLane) continue;
        out.upLane1 = uint8_t(p);
        out.upLane1Cap = out.adapters[p].laneCapOff;
        break;
    }

    // 初始化当前速率/宽度（基于上游 Lane 0）
    if (out.upLane0 > 0u && out.adapters[out.upLane0].laneCs0 != 0u) {
        const LaneStatus ls(out.adapters[out.upLane0].laneCs1);
        out.linkWidth = (ls.width == 2u) ? 2u : 1u;
        out.bonded = (out.linkWidth == 2u);
        const uint32_t laneGbps = (ls.speed == 4u) ? 20u : ((ls.speed == 8u) ? 10u : 10u);
        out.linkSpeedGbps = laneGbps * out.linkWidth;
    }

    fillFallbackRouterNames(out);
    out.step = "ok";
    return true;
}

// 写入下游 USB4 Router ROUTER_CS_5: 清 CNS (bit 23)，置位 PTO (bit 24) 与 CV (bit 31)
// 与 pollDownstreamUsb4ConfigReady() 拆分，确保内核调用方不在持有 ringLock 时休眠。
template <class Ctl>
inline bool writeDownstreamUsb4PtoCv(Ctl &ctl, DownstreamRouterInfo &dev, uint32_t timeoutUs = 200000u)
{
    if (!dev.usb4()) { dev.configReady = true; return true; } // TBT3 无需 CS5 CV
    uint32_t cs5 = dev.rawCs[5];
    (void)ctl.readConfig(ConfigRead{dev.route, 5u, 1u, 0u, 0u, Space::Router}, &cs5, timeoutUs);
    const uint32_t nextCs5 = (cs5 & ~(1u << 23)) | (1u << 24) | (1u << 31);
    if (!ctl.writeConfig(dev.route, Space::Router, 0u, 5u, &nextCs5, 1u, timeoutUs))
        return false;
    dev.rawCs[5] = nextCs5;
    return true;
}

// 轮询下游 USB4 Router ROUTER_CS_6.CR (bit 25) 就绪状态
template <class Ctl>
inline bool pollDownstreamUsb4ConfigReady(Ctl &ctl, DownstreamRouterInfo &dev, uint32_t timeoutUs = 100000u)
{
    if (!dev.usb4()) { dev.configReady = true; return true; }
    uint32_t cs6 = 0u;
    if (!ctl.readConfig(ConfigRead{dev.route, 6u, 1u, 0u, 0u, Space::Router}, &cs6, timeoutUs))
        return false;
    dev.rawCs[6] = cs6;
    if ((cs6 & (1u << 25)) != 0u) {
        dev.configReady = true;
        return true;
    }
    return false;
}

// 对下游 Device Router 执行标准 USB4 Dual-Lane Bonding（20G -> 40G）
// 绝不因 Bonding 失败阻断后续枚举与隧道建立；若对端不支持或未成功，安全保持原宽度。
template <class Ctl, class DelayFn>
inline bool bondDownstreamDualLane(Ctl &ctl, uint8_t hostLane0Port, uint8_t hostLane0Cap,
                                   uint8_t hostLane1Port, uint8_t hostLane1Cap,
                                   DownstreamRouterInfo &dev, DelayFn delayMs,
                                   uint32_t &outHostLane0Cs1, uint32_t &outHostLane1Cs1,
                                   uint32_t timeoutUs = 100000u)
{
    outHostLane0Cs1 = 0u;
    outHostLane1Cs1 = 0u;
    if (hostLane0Cap < 9u || hostLane1Cap < 9u ||
        dev.upLane0 == 0u || dev.upLane1 == 0u ||
        dev.upLane0Cap < 9u || dev.upLane1Cap < 9u) {
        return false;
    }

    uint32_t h0[2] = {}, h1[2] = {}, d0[2] = {}, d1[2] = {};
    if (!ctl.readConfig(ConfigRead{0ULL, hostLane0Cap, 2u, hostLane0Port, 0u, Space::Adapter}, h0, timeoutUs) ||
        !ctl.readConfig(ConfigRead{0ULL, hostLane1Cap, 2u, hostLane1Port, 0u, Space::Adapter}, h1, timeoutUs) ||
        !ctl.readConfig(ConfigRead{dev.route, dev.upLane0Cap, 2u, dev.upLane0, 0u, Space::Adapter}, d0, timeoutUs) ||
        !ctl.readConfig(ConfigRead{dev.route, dev.upLane1Cap, 2u, dev.upLane1, 0u, Space::Adapter}, d1, timeoutUs)) {
        return false;
    }
    outHostLane0Cs1 = h0[1];
    outHostLane1Cs1 = h1[1];

    const uint32_t hSupW = (h0[0] >> 20) & 3u;
    const uint32_t dSupW = (d0[0] >> 20) & 3u;
    const LaneStatus hs0(h0[1]), hs1(h1[1]), ds0(d0[1]), ds1(d1[1]);
    if (hs0.width == 2u && hs0.state == 2u) {
        dev.bonded = true;
        dev.linkWidth = 2u;
        const uint32_t laneGbps = (hs0.speed == 4u) ? 20u : 10u;
        dev.linkSpeedGbps = laneGbps * 2u;
        return true;
    }
    if (hSupW < 2u || dSupW < 2u) return false;
    if (hs0.state != 2u || hs1.state != 2u || ds0.state != 2u || ds1.state != 2u) return false;

    // 1. 先写下游双 Lane TLW = 3 (0x30)，再写 Host 双 Lane TLW = 3
    const uint32_t dw0 = (d0[1] & ~0x30u) | 0x30u;
    const uint32_t dw1 = (d1[1] & ~0x30u) | 0x30u;
    const uint32_t hw0 = (h0[1] & ~0x30u) | 0x30u;
    const uint32_t hw1 = (h1[1] & ~0x30u) | 0x30u;
    if (!ctl.writeConfig(dev.route, Space::Adapter, dev.upLane0, uint16_t(dev.upLane0Cap + 1u), &dw0, 1u, timeoutUs) ||
        !ctl.writeConfig(dev.route, Space::Adapter, dev.upLane1, uint16_t(dev.upLane1Cap + 1u), &dw1, 1u, timeoutUs) ||
        !ctl.writeConfig(0ULL, Space::Adapter, hostLane0Port, uint16_t(hostLane0Cap + 1u), &hw0, 1u, timeoutUs) ||
        !ctl.writeConfig(0ULL, Space::Adapter, hostLane1Port, uint16_t(hostLane1Cap + 1u), &hw1, 1u, timeoutUs)) {
        return false;
    }

    // 2. 置位 LB (BIT15)：先下游 Lane 0，再 Host Lane 0
    const uint32_t dLb = dw0 | (1u << 15);
    const uint32_t hLb = hw0 | (1u << 15);
    if (!ctl.writeConfig(dev.route, Space::Adapter, dev.upLane0, uint16_t(dev.upLane0Cap + 1u), &dLb, 1u, timeoutUs))
        return false;
    if (!ctl.writeConfig(0ULL, Space::Adapter, hostLane0Port, uint16_t(hostLane0Cap + 1u), &hLb, 1u, timeoutUs))
        return false;

    // 3. 轮询最多 1000ms 等待 CLW==2 && state==2 (CL0)
    for (unsigned attempt = 0u; attempt < 20u; ++attempt) {
        delayMs(50u);
        uint32_t cur0[2] = {}, cur1[2] = {};
        if (!ctl.readConfig(ConfigRead{0ULL, hostLane0Cap, 2u, hostLane0Port, 0u, Space::Adapter}, cur0, timeoutUs))
            continue;
        (void)ctl.readConfig(ConfigRead{0ULL, hostLane1Cap, 2u, hostLane1Port, 0u, Space::Adapter}, cur1, timeoutUs);
        outHostLane0Cs1 = cur0[1];
        outHostLane1Cs1 = cur1[1];
        const LaneStatus ls(cur0[1]);
        if (ls.state == 2u && ls.width == 2u) {
            dev.bonded = true;
            dev.linkWidth = 2u;
            const uint32_t laneGbps = (ls.speed == 4u) ? 20u : 10u;
            dev.linkSpeedGbps = laneGbps * 2u;
            dev.adapters[dev.upLane0].laneCs0 = cur0[0];
            dev.adapters[dev.upLane0].laneCs1 = cur0[1];
            dev.adapters[dev.upLane1].laneCs0 = cur1[0];
            dev.adapters[dev.upLane1].laneCs1 = cur1[1];
            return true;
        }
    }
    return false;
}

// 执行一次 USB4 Router Operation: DROM Read (opcode 0x24)
// 元数据 (ROUTER_CS_25): [14:2]=byteOffset(4B对齐), [19:15]=dwordCount(1..16)
template <class Ctl, class DelayFn>
inline bool usb4RouterOpDromReadChunk(Ctl &ctl, uint64_t route, uint16_t byteOffset,
                                      uint8_t dwordCount, uint8_t *dstBytes,
                                      DelayFn delayMs, uint32_t timeoutUs = 150000u,
                                      uint32_t *outOp = nullptr)
{
    if (outOp) *outOp = 0u;
    if (!dstBytes || (byteOffset & 3u) != 0u || dwordCount == 0u || dwordCount > 16u)
        return false;
    const uint32_t meta = (uint32_t(byteOffset) & 0x7FFCu) | (uint32_t(dwordCount) << 15);
    const uint32_t cmd = kRouterOpValid | kRouterOpDromRead;
    if (!ctl.writeConfig(route, Space::Router, 0u, kRouterCsMetadata, &meta, 1u, timeoutUs))
        return false;
    if (!ctl.writeConfig(route, Space::Router, 0u, kRouterCsOp, &cmd, 1u, timeoutUs))
        return false;

    uint32_t op = 0u;
    bool done = false;
    for (unsigned poll = 0u; poll < 50u; ++poll) {
        if (!ctl.readConfig(ConfigRead{route, kRouterCsOp, 1u, 0u, 0u, Space::Router}, &op, timeoutUs))
            return false;
        if ((op & kRouterOpValid) == 0u) {
            done = true;
            break;
        }
        delayMs(2u);
    }
    if (outOp) *outOp = op;
    if (!done) return false;
    if ((op & kRouterOpOns) != 0u || (op & kRouterOpStatMask) != 0u) return false;

    uint32_t data[16] = {};
    if (!ctl.readConfig(ConfigRead{route, kRouterCsDataBase, dwordCount, 0u, 0u, Space::Router}, data, timeoutUs))
        return false;
    for (uint8_t i = 0u; i < dwordCount; ++i) {
        dstBytes[i * 4u + 0u] = uint8_t(data[i] & 0xFFu);
        dstBytes[i * 4u + 1u] = uint8_t((data[i] >> 8) & 0xFFu);
        dstBytes[i * 4u + 2u] = uint8_t((data[i] >> 16) & 0xFFu);
        dstBytes[i * 4u + 3u] = uint8_t((data[i] >> 24) & 0xFFu);
    }
    return true;
}

// 读取并解析下游 Device Router 的 DROM（最多 1024 B），失败时安全保留 VID:DID 回退名称
template <class Ctl, class DelayFn>
inline bool readDownstreamDrom(Ctl &ctl, DownstreamRouterInfo &dev, DelayFn delayMs,
                               uint32_t timeoutUs = 150000u)
{
    uint8_t buf[1024] = {};
    dev.dromFailStep = "none";
    dev.dromLastOp = 0u;
    dev.dromRawLen = 0u;
    if (!dev.usb4()) { // no router operations, and other capabilities at their offsets
        dev.dromFailStep = "tbt3";
        fillFallbackRouterNames(dev);
        return false;
    }
    // 先读前 16 B（4 DW）获取声明长度
    if (!usb4RouterOpDromReadChunk(ctl, dev.route, 0u, 4u, buf, delayMs, timeoutUs, &dev.dromLastOp)) {
        dev.dromFailStep = "hdr-op";
        fillFallbackRouterNames(dev);
        return false;
    }
    const size_t bodyEnd = 13u + size_t(buf[14]) + (size_t(buf[15] & 0x0Fu) << 8);
    if (bodyEnd < 16u || bodyEnd > sizeof(buf)) {
        dev.dromFailStep = "bad-len";
        fillFallbackRouterNames(dev);
        return false;
    }
    const size_t totalBytes = (bodyEnd + 3u) & ~size_t(3u);
    size_t pos = 16u;
    while (pos < totalBytes) {
        const size_t remDw = (totalBytes - pos) / 4u;
        const uint8_t chunkDw = uint8_t(remDw > 16u ? 16u : remDw);
        if (!usb4RouterOpDromReadChunk(ctl, dev.route, uint16_t(pos), chunkDw, buf + pos, delayMs, timeoutUs, &dev.dromLastOp)) {
            dev.dromFailStep = "body-op";
            fillFallbackRouterNames(dev);
            return false;
        }
        pos += size_t(chunkDw) * 4u;
    }
    DromIdentity parsed{};
    if (parseDrom(buf, totalBytes, parsed)) {
        dev.drom = parsed;
        dev.dromValid = true;
        memcpy(dev.dromRaw, buf, bodyEnd);
        dev.dromRawLen = uint16_t(bodyEnd);
        dev.dromFailStep = "ok";
        if (parsed.hasUid && dev.uid == 0ULL) dev.uid = parsed.uid;
        fillFallbackRouterNames(dev);
        return true;
    }
    dev.dromFailStep = "parse";
    fillFallbackRouterNames(dev);
    return false;
}

// 依据 ADP_CS_4 安全计算 PCIe 隧道 Path Credits
inline uint8_t computeSafePciePathCredits(uint32_t totalBuffers, uint32_t nfcBuffers, uint8_t desiredMax)
{
    if (totalBuffers == 0u) return desiredMax;
    if (totalBuffers <= nfcBuffers + 2u) return 7u;
    uint32_t avail = totalBuffers - nfcBuffers - 2u;
    if (avail > desiredMax) avail = desiredMax;
    if (avail < 7u) avail = 7u;
    return uint8_t(avail);
}

// 编程 4 跳 USB4 PCIe 隧道并使能双端 ADP_PCIE_CS_0.PE（先下游后上游）
template <class Ctl>
inline bool enablePcieTunnelPaths(Ctl &ctl,
                                  uint8_t hostPcieDownPort, uint8_t hostPcieDownCap,
                                  uint8_t hostLane0Port,
                                  uint16_t hostPcieTotalBuf, uint16_t hostPcieNfcBuf,
                                  uint16_t hostLaneTotalBuf, uint16_t hostLaneNfcBuf,
                                  const DownstreamRouterInfo &dev,
                                  const char **failStep = nullptr,
                                  uint32_t timeoutUs = 200000u)
{
    if (failStep) *failStep = "ok";
    if (!hostPcieDownPort || !hostLane0Port || hostPcieDownCap < 9u ||
        dev.pcieUpPort == 0u || dev.pcieUpCap < 9u || dev.upLane0 == 0u) {
        if (failStep) *failStep = "bad-arg";
        return false;
    }

    // 在 MacBook Pro 上实测 ASM2464PD 的 Buffer Allocation Request 为 Max PCIe = 64。
    const uint8_t laneDesired = dev.bonded ? 64u : 32u;
    const uint8_t hostPcieCr = computeSafePciePathCredits(hostPcieTotalBuf, hostPcieNfcBuf, 7u);
    const uint8_t hostLaneCr = computeSafePciePathCredits(hostLaneTotalBuf, hostLaneNfcBuf, laneDesired);
    const auto &devUpLane = dev.adapters[dev.upLane0];
    const auto &devPcie = dev.adapters[dev.pcieUpPort];
    // Thunderbolt 3 routers have fixed credits (tb_pci_init_credits).
    const uint8_t devLaneCr = dev.usb4() ? computeSafePciePathCredits(devUpLane.totalBuffers, devUpLane.nfcBuffers, laneDesired)
                                         : uint8_t(laneDesired / 2u);
    const uint8_t devPcieCr = dev.usb4() ? computeSafePciePathCredits(devPcie.totalBuffers, devPcie.nfcBuffers, 7u) : 7u;

    const uint16_t off = uint16_t(kTbPciHopId * 2u);
    uint32_t cs[2] = {};

    // Hop 1 (Downstream): Host PCIe Down (Hop 8) -> Host Lane 0 (Hop 8), IFC=1, EFC=1
    encodePathCs(kTbPciHopId, hostLane0Port, hostPcieCr, cs[0], cs[1], true, kTbPciPriority);
    if (!ctl.writeConfig(0ULL, Space::Path, hostPcieDownPort, off, cs, 2u, timeoutUs)) {
        if (failStep) *failStep = "w-host-pcie";
        return false;
    }

    // Hop 2 (Downstream): Device UpLane0 (Hop 8) -> Device PCIe Up (Hop 8), IFC=1, EFC=0
    encodePathCs(kTbPciHopId, dev.pcieUpPort, devLaneCr, cs[0], cs[1], false, kTbPciPriority);
    if (!ctl.writeConfig(dev.route, Space::Path, dev.upLane0, off, cs, 2u, timeoutUs)) {
        if (failStep) *failStep = "w-dev-lane";
        return false;
    }

    // Hop 3 (Upstream): Device PCIe Up (Hop 8) -> Device UpLane0 (Hop 8), IFC=1, EFC=1
    encodePathCs(kTbPciHopId, dev.upLane0, devPcieCr, cs[0], cs[1], true, kTbPciPriority);
    if (!ctl.writeConfig(dev.route, Space::Path, dev.pcieUpPort, off, cs, 2u, timeoutUs)) {
        if (failStep) *failStep = "w-dev-pcie";
        return false;
    }

    // Hop 4 (Upstream): Host Lane 0 (Hop 8) -> Host PCIe Down (Hop 8), IFC=1, EFC=0
    encodePathCs(kTbPciHopId, hostPcieDownPort, hostLaneCr, cs[0], cs[1], false, kTbPciPriority);
    if (!ctl.writeConfig(0ULL, Space::Path, hostLane0Port, off, cs, 2u, timeoutUs)) {
        if (failStep) *failStep = "w-host-lane";
        return false;
    }

    // 使能双端 ADP_PCIE_CS_0.PE (BIT31)：先下游，再上游
    uint32_t devPe = 0u, hostPe = 0u;
    if (!ctl.readConfig(ConfigRead{dev.route, dev.pcieUpCap, 1u, dev.pcieUpPort, 0u, Space::Adapter}, &devPe, timeoutUs)) {
        if (failStep) *failStep = "r-dev-pe";
        return false;
    }
    devPe |= kAdpPcieCs0Pe;
    if (!ctl.writeConfig(dev.route, Space::Adapter, dev.pcieUpPort, dev.pcieUpCap, &devPe, 1u, timeoutUs)) {
        if (failStep) *failStep = "w-dev-pe";
        return false;
    }

    if (!ctl.readConfig(ConfigRead{0ULL, hostPcieDownCap, 1u, hostPcieDownPort, 0u, Space::Adapter}, &hostPe, timeoutUs)) {
        if (failStep) *failStep = "r-host-pe";
        return false;
    }
    hostPe |= kAdpPcieCs0Pe;
    if (!ctl.writeConfig(0ULL, Space::Adapter, hostPcieDownPort, hostPcieDownCap, &hostPe, 1u, timeoutUs)) {
        if (failStep) *failStep = "w-host-pe";
        return false;
    }

    uint32_t hostPeRb = 0u, devPeRb = 0u;
    (void)ctl.readConfig(ConfigRead{0ULL, hostPcieDownCap, 1u, hostPcieDownPort, 0u, Space::Adapter}, &hostPeRb, timeoutUs);
    (void)ctl.readConfig(ConfigRead{dev.route, dev.pcieUpCap, 1u, dev.pcieUpPort, 0u, Space::Adapter}, &devPeRb, timeoutUs);
    if ((hostPeRb & kAdpPcieCs0Pe) == 0u || (devPeRb & kAdpPcieCs0Pe) == 0u) {
        if (failStep) *failStep = "pe-verify";
        return false;
    }
    return true;
}

// 安全拆除 PCIe 隧道（先关上游 PE，设备仍在时再关下游 PE 与清 Path CS）
template <class Ctl>
inline void disablePcieTunnelPaths(Ctl &ctl,
                                   uint8_t hostPcieDownPort, uint8_t hostPcieDownCap,
                                   uint8_t hostLane0Port,
                                   const DownstreamRouterInfo &dev,
                                   bool devicePresent,
                                   uint32_t timeoutUs = 100000u)
{
    const uint16_t off = uint16_t(kTbPciHopId * 2u);
    uint32_t zero[2] = {0u, 0u};
    if (hostPcieDownPort && hostPcieDownCap >= 9u) {
        uint32_t pe = 0u;
        if (ctl.readConfig(ConfigRead{0ULL, hostPcieDownCap, 1u, hostPcieDownPort, 0u, Space::Adapter}, &pe, timeoutUs)) {
            pe &= ~kAdpPcieCs0Pe;
            (void)ctl.writeConfig(0ULL, Space::Adapter, hostPcieDownPort, hostPcieDownCap, &pe, 1u, timeoutUs);
        }
        (void)ctl.writeConfig(0ULL, Space::Path, hostPcieDownPort, off, zero, 2u, timeoutUs);
    }
    if (hostLane0Port) {
        (void)ctl.writeConfig(0ULL, Space::Path, hostLane0Port, off, zero, 2u, timeoutUs);
    }
    if (devicePresent && dev.route != 0ULL) {
        if (dev.pcieUpPort && dev.pcieUpCap >= 9u) {
            uint32_t pe = 0u;
            if (ctl.readConfig(ConfigRead{dev.route, dev.pcieUpCap, 1u, dev.pcieUpPort, 0u, Space::Adapter}, &pe, timeoutUs)) {
                pe &= ~kAdpPcieCs0Pe;
                (void)ctl.writeConfig(dev.route, Space::Adapter, dev.pcieUpPort, dev.pcieUpCap, &pe, 1u, timeoutUs);
            }
            (void)ctl.writeConfig(dev.route, Space::Path, dev.pcieUpPort, off, zero, 2u, timeoutUs);
        }
        if (dev.upLane0) {
            (void)ctl.writeConfig(dev.route, Space::Path, dev.upLane0, off, zero, 2u, timeoutUs);
        }
    }
}

} // namespace x1e_usb4
