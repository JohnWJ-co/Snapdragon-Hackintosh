/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_usb4_r3.cpp: 下游 Device Router 枚举、40G Bonding、DROM_READ (0x24)、
 * PCIe 隧道 Path 编程、三口 PCIe Tunnel 硬件表与 NVMe PRP/MDTS 边界宿主机单测。
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <tuple>
#include <vector>

#include "X1EUsb4Downstream.h"
#include "X1EUsb4PcieTunnel.h"
#include "X1EUsb4NvmeBlock.h"

using namespace x1e_usb4;

// The mock router and its DROM share a synthetic identifier.
static constexpr uint64_t kTestRouterUid = 0x1122334455667788ULL;

struct MockCtl {
    using Key = std::tuple<uint64_t, uint8_t, uint8_t, uint16_t>; // route, space, port, reg
    std::map<Key, uint32_t> regs;
    std::vector<uint8_t> drom;
    std::vector<std::tuple<uint64_t, uint8_t, uint8_t, uint16_t, uint32_t>> writes;
    bool failBond = false;
    uint32_t bondPolls = 0u;
    bool opSupported = true;
    bool enforceRouteDepth = true;
    uint32_t crPolls = 0u;
    uint8_t ingress = 1u;

    void set(uint64_t route, Space sp, uint8_t port, uint16_t off, uint32_t v)
    {
        regs[{route, uint8_t(sp), port, off}] = v;
    }
    uint32_t get(uint64_t route, Space sp, uint8_t port, uint16_t off) const
    {
        auto it = regs.find({route, uint8_t(sp), port, off});
        return (it == regs.end()) ? 0u : it->second;
    }

    bool readConfig(const ConfigRead &r, uint32_t *out, uint32_t /*timeoutUs*/ = 100000u, uint8_t *from = nullptr)
    {
        if (!out) return false;
        if (from) *from = ingress;
        // 模拟 USB4 路由门控，route=2 在 V=1 时要求 Depth=1。
        if (enforceRouteDepth && r.route == 2ULL) {
            const uint32_t cs1 = get(2ULL, Space::Router, 0u, 1u);
            const uint32_t cs3 = get(2ULL, Space::Router, 0u, 3u);
            if ((cs3 & (1u << 31)) != 0u && ((cs1 >> 20) & 7u) != 1u)
                return false;
        }
        // 模拟写入 CS5.CV 后第 2 次轮询 CS6.CR 置位
        if (r.route == 2ULL && r.space == Space::Router && r.offset == 6u && r.words == 1u) {
            const uint32_t cs5 = get(2ULL, Space::Router, 0u, 5u);
            if ((cs5 & (1u << 31)) != 0u && ++crPolls >= 2u) {
                set(2ULL, Space::Router, 0u, 6u, get(2ULL, Space::Router, 0u, 6u) | (1u << 25));
            }
        }
        // 模拟 Dual-Lane Bonding 成功后第 2 次轮询进 CL0 x2 40G
        if (!failBond && r.route == 0ULL && r.adapter == 2u && r.offset == 0x13u &&
            (get(0ULL, Space::Adapter, 2u, 0x14u) & (1u << 15)) != 0u) {
            if (++bondPolls >= 2u) {
                set(0ULL, Space::Adapter, 2u, 0x14u, 0x4824003Cu); // CL0, width=2, speed=4 (Gen3)
                set(0ULL, Space::Adapter, 3u, 0x14u, 0x4824003Cu);
                set(2ULL, Space::Adapter, 1u, 0x14u, 0x4824003Cu);
                set(2ULL, Space::Adapter, 2u, 0x14u, 0x4824003Cu);
            }
        }
        for (uint8_t i = 0u; i < r.words; ++i) {
            out[i] = get(r.route, r.space, r.adapter, uint16_t(r.offset + i));
        }
        return true;
    }

    bool writeConfig(uint64_t route, Space sp, uint8_t port, uint16_t off,
                     const uint32_t *words, uint8_t count, uint32_t /*timeoutUs*/ = 100000u)
    {
        if (!words || count == 0u) return false;
        for (uint8_t i = 0u; i < count; ++i) {
            set(route, sp, port, uint16_t(off + i), words[i]);
            writes.emplace_back(route, uint8_t(sp), port, uint16_t(off + i), words[i]);
        }
        // 处理 DROM_READ (0x24) Router Operation
        if (sp == Space::Router && off == kRouterCsOp && (words[0] & kRouterOpValid) != 0u) {
            const uint32_t opcode = words[0] & 0xFFFFu;
            if (opcode == kRouterOpDromRead) {
                if (!opSupported) {
                    set(route, Space::Router, 0u, kRouterCsOp, kRouterOpOns | opcode);
                    return true;
                }
                const uint32_t meta = get(route, Space::Router, 0u, kRouterCsMetadata);
                const uint32_t byteOff = meta & 0x7FFCu;
                const uint32_t dwCount = (meta >> 15) & 0x1Fu;
                assert(dwCount >= 1u && dwCount <= 16u);
                for (uint32_t i = 0u; i < dwCount; ++i) {
                    uint32_t w = 0u;
                    for (uint32_t b = 0u; b < 4u; ++b) {
                        const size_t idx = byteOff + i * 4u + b;
                        const uint8_t byte = (idx < drom.size()) ? drom[idx] : 0u;
                        w |= uint32_t(byte) << (b * 8u);
                    }
                    set(route, Space::Router, 0u, uint16_t(kRouterCsDataBase + i), w);
                }
                set(route, Space::Router, 0u, kRouterCsOp, opcode); // OV=0, Status=0
            }
        }
        return true;
    }
};

static std::vector<uint8_t> buildTestDrom(uint64_t uid, const char *vendor, const char *model,
                                          bool withProductDescription = false)
{
    std::vector<uint8_t> d(22u, 0u);
    for (unsigned i = 0u; i < 8u; ++i) d[1u + i] = uint8_t((uid >> (i * 8u)) & 0xFFu);
    d[0] = dromUidCrc(&d[1]);
    d[13] = 1u; // version 1
    auto addStr = [&](uint8_t type, const char *s) {
        const size_t n = strlen(s) + 1u;
        d.push_back(uint8_t(n + 2u));
        d.push_back(type);
        for (size_t i = 0u; i < n; ++i) d.push_back(uint8_t(s[i]));
    };
    addStr(1u, vendor);
    addStr(2u, model);
    if (withProductDescription) {
        d.insert(d.end(), {3u, 8u, 0u}); // Unrecognized entry before the product description.
        d.push_back(15u);
        d.push_back(9u);
        for (uint8_t i = 0; i < 13u; ++i) d.push_back(uint8_t(0x40u + i));
    }
    const size_t bodyLen = d.size() - 13u;
    d[14] = uint8_t(bodyLen & 0xFFu);
    d[15] = uint8_t((bodyLen >> 8) & 0x0Fu);
    const uint32_t crc = crc32c(&d[13], bodyLen);
    d[9]  = uint8_t(crc & 0xFFu);
    d[10] = uint8_t((crc >> 8) & 0xFFu);
    d[11] = uint8_t((crc >> 16) & 0xFFu);
    d[12] = uint8_t((crc >> 24) & 0xFFu);
    while ((d.size() & 3u) != 0u) d.push_back(0u);
    return d;
}

static void setupMockAsm2464(MockCtl &ctl)
{
    // Host Router (route=0): Adp 2 (Lane 0), Adp 3 (Lane 1), Adp 4 (PCIe Down)
    ctl.set(0ULL, Space::Adapter, 2u, 0x13u, 0x003C0117u);
    ctl.set(0ULL, Space::Adapter, 2u, 0x14u, 0x4814001Cu); // CL0, Gen3 x1 (20G)
    ctl.set(0ULL, Space::Adapter, 3u, 0x13u, 0x003C0100u);
    ctl.set(0ULL, Space::Adapter, 3u, 0x14u, 0x4814001Cu);
    ctl.set(0ULL, Space::Adapter, 4u, 0x01u, 0x00000010u);
    ctl.set(0ULL, Space::Adapter, 4u, 0x02u, kAdpTypePcieDown);
    ctl.set(0ULL, Space::Adapter, 4u, 0x04u, (16u << 20) | 0u);
    ctl.set(0ULL, Space::Adapter, 4u, 0x10u, (kAdpCapPcie << 8) | 0u); // PCIe cap @ 0x10

    // Downstream ASM2464PD Router (route=2)
    ctl.set(2ULL, Space::Router, 0u, 0u, (0x2464u << 16) | 0x174Cu);
    // CS1: next=0, upAdp=1, maxAdp=4, depth=0 (上电默认深度 0，需由 CM 写入 Depth=1), rev=2
    ctl.set(2ULL, Space::Router, 0u, 1u, (2u << 24) | (0u << 20) | (4u << 14) | (1u << 8));
    ctl.set(2ULL, Space::Router, 0u, 4u, (0x20u << 24) | (0x00u << 8));
    ctl.set(2ULL, Space::Router, 0u, 5u, (1u << 23)); // 初始带 CNS=1
    ctl.set(2ULL, Space::Router, 0u, 6u, 0u);         // CR=0
    ctl.set(2ULL, Space::Router, 0u, 7u, uint32_t(kTestRouterUid >> 32));
    ctl.set(2ULL, Space::Router, 0u, 8u, uint32_t(kTestRouterUid));

    // Adp 1: Upstream Lane 0
    ctl.set(2ULL, Space::Adapter, 1u, 1u, 0x13u);
    ctl.set(2ULL, Space::Adapter, 1u, 2u, kAdpTypeLane);
    ctl.set(2ULL, Space::Adapter, 1u, 4u, (64u << 20) | 4u);
    ctl.set(2ULL, Space::Adapter, 1u, 5u, (15u << 11) | 15u);
    ctl.set(2ULL, Space::Adapter, 1u, 0x13u, 0x003C0117u);
    ctl.set(2ULL, Space::Adapter, 1u, 0x14u, 0x4814001Cu);

    // Adp 2: Upstream Lane 1
    ctl.set(2ULL, Space::Adapter, 2u, 1u, 0x13u);
    ctl.set(2ULL, Space::Adapter, 2u, 2u, kAdpTypeLane);
    ctl.set(2ULL, Space::Adapter, 2u, 4u, (64u << 20) | 4u);
    ctl.set(2ULL, Space::Adapter, 2u, 5u, (15u << 11) | 15u);
    ctl.set(2ULL, Space::Adapter, 2u, 0x13u, 0x003C0100u);
    ctl.set(2ULL, Space::Adapter, 2u, 0x14u, 0x4814001Cu);

    // Adp 3: PCIe Up
    ctl.set(2ULL, Space::Adapter, 3u, 1u, 0x20u);
    ctl.set(2ULL, Space::Adapter, 3u, 2u, kAdpTypePcieUp);
    ctl.set(2ULL, Space::Adapter, 3u, 4u, (12u << 20) | 1u);
    ctl.set(2ULL, Space::Adapter, 3u, 5u, (8u << 11) | 8u);
    ctl.set(2ULL, Space::Adapter, 3u, 0x20u, (kAdpCapPcie << 8) | 0u);

    // Adp 4: USB3 Up
    ctl.set(2ULL, Space::Adapter, 4u, 1u, 0x00u);
    ctl.set(2ULL, Space::Adapter, 4u, 2u, kAdpTypeUsb3Up);

    ctl.drom = buildTestDrom(kTestRouterUid, "TestLab", "Enclosure");
}

static void testDownstreamEnumBondDrom()
{
    MockCtl ctl;
    setupMockAsm2464(ctl);

    DownstreamRouterInfo dev{};
    assert(enumerateDownstreamRouter(ctl, 2ULL, dev));
    assert(dev.vendor == 0x174Cu && dev.device == 0x2464u);
    assert(dev.uid == kTestRouterUid);
    assert(dev.upstreamPort == 1u && dev.maxAdapter == 4u);
    assert(dev.upLane0 == 1u && dev.upLane1 == 2u);
    assert(dev.upLane0Cap == 0x13u && dev.upLane1Cap == 0x13u);
    assert(dev.pcieUpPort == 3u && dev.pcieUpCap == 0x20u);
    assert(dev.usb3UpPort == 4u);
    assert((ctl.get(2ULL, Space::Router, 0u, 3u) & (1u << 31)) != 0u); // TopologyID Valid
    assert(((ctl.get(2ULL, Space::Router, 0u, 1u) >> 20) & 7u) == 1u); // Depth=1
    assert(ctl.get(2ULL, Space::Router, 0u, 2u) == 2u);
    assert(dev.depth == 1u && dev.cmUsb4Version == 0x10u);

    // 验证 writeDownstreamUsb4PtoCv (清 CNS, 置 PTO|CV) 与 pollDownstreamUsb4ConfigReady (等待 CS6.CR)
    assert(writeDownstreamUsb4PtoCv(ctl, dev));
    const uint32_t cs5 = ctl.get(2ULL, Space::Router, 0u, 5u);
    assert((cs5 & (1u << 23)) == 0u); // CNS cleared
    assert((cs5 & (1u << 24)) != 0u); // PTO set
    assert((cs5 & (1u << 31)) != 0u); // CV set
    assert(!pollDownstreamUsb4ConfigReady(ctl, dev));
    assert(!dev.configReady);
    assert(pollDownstreamUsb4ConfigReady(ctl, dev));
    assert(dev.configReady);

    uint32_t h0 = 0u, h1 = 0u;
    assert(bondDownstreamDualLane(ctl, 2u, 0x13u, 3u, 0x13u, dev, [](uint32_t) {}, h0, h1));
    assert(dev.bonded && dev.linkWidth == 2u && dev.linkSpeedGbps == 40u);
    assert(((h0 >> 20) & 3u) == 2u);
    assert(LaneStatus(dev.adapters[dev.upLane0].laneCs1).width == 2u);
    assert(LaneStatus(dev.adapters[dev.upLane1].laneCs1).width == 2u);

    assert(readDownstreamDrom(ctl, dev, [](uint32_t) {}));
    assert(dev.dromValid);
    assert(strcmp(dev.vendorName, "TestLab") == 0);
    assert(strcmp(dev.deviceName, "Enclosure") == 0);

    // 验证 ONS 不支持时安全回退 VID:DID 名称
    MockCtl ctlNoOp;
    setupMockAsm2464(ctlNoOp);
    ctlNoOp.opSupported = false;
    DownstreamRouterInfo dev2{};
    assert(enumerateDownstreamRouter(ctlNoOp, 2ULL, dev2));
    assert(!readDownstreamDrom(ctlNoOp, dev2, [](uint32_t) {}));
    assert(strcmp(dev2.vendorName, "ASMedia") == 0);
    assert(strstr(dev2.deviceName, "ASM2464") != nullptr);
    printf("[PASS] testDownstreamEnumBondDrom\n");
}

// An enclosure with a two-port Thunderbolt 3 controller, plugged in at its second port (adapters 3 and 4).
static void testThunderbolt3Router()
{
    for (const uint32_t version : {0u, 2u, 0x10u}) {
        MockCtl ctl;
        setupMockAsm2464(ctl);
        ctl.ingress = 3u;
        ctl.set(2ULL, Space::Router, 0u, 0u, (0x15D3u << 16) | 0x8086u);
        // CS1 as after power up: no upstream adapter, or the one of an earlier cable
        ctl.set(2ULL, Space::Router, 0u, 1u, (2u << 24) | (6u << 14) | ((version ? 1u : 0u) << 8) | 5u);
        ctl.set(2ULL, Space::Router, 0u, 4u, (version << 24) | 0x5A00u);
        ctl.set(2ULL, Space::Router, 0u, 5u, 0x12345678u);
        for (uint8_t p = 1u; p <= 4u; ++p) {
            ctl.set(2ULL, Space::Adapter, p, 1u, 0x13u);
            ctl.set(2ULL, Space::Adapter, p, 2u, kAdpTypeLane);
            ctl.set(2ULL, Space::Adapter, p, 4u, (120u << 20) | 4u);
            ctl.set(2ULL, Space::Adapter, p, 0x13u, 0x003C0117u);
            ctl.set(2ULL, Space::Adapter, p, 0x14u, p >= 3u ? 0x4818001Cu : 0x1C000000u);
        }
        ctl.set(2ULL, Space::Adapter, 6u, 1u, 0x20u);
        ctl.set(2ULL, Space::Adapter, 6u, 2u, kAdpTypePcieUp);
        ctl.set(2ULL, Space::Adapter, 6u, 4u, 12u << 20);
        ctl.set(2ULL, Space::Adapter, 6u, 0x20u, kAdpCapPcie << 8);

        DownstreamRouterInfo dev{};
        assert(enumerateDownstreamRouter(ctl, 2ULL, dev));
        assert(!dev.usb4() && dev.upstreamPort == 3u && dev.upLane0 == 3u && dev.upLane1 == 4u && dev.upLane1Cap == 0x13u);
        assert(dev.pcieUpPort == 6u && dev.pcieUpCap == 0x20u && dev.linkSpeedGbps == 10u);
        assert(ctl.get(2ULL, Space::Router, 0u, 1u) == ((2u << 24) | (1u << 20) | (6u << 14) | (3u << 8) | 5u));
        assert(ctl.get(2ULL, Space::Router, 0u, 3u) == (1u << 31));
        assert(ctl.get(2ULL, Space::Router, 0u, 4u) == ((version << 24) | 0x5AFFu));

        // Nothing past CS4 is a USB4 register here.
        const size_t before = ctl.writes.size();
        assert(writeDownstreamUsb4PtoCv(ctl, dev) && pollDownstreamUsb4ConfigReady(ctl, dev) && dev.configReady);
        assert(!readDownstreamDrom(ctl, dev, [](uint32_t) {}) && strcmp(dev.dromFailStep, "tbt3") == 0);
        assert(ctl.writes.size() == before && ctl.get(2ULL, Space::Router, 0u, 5u) == 0x12345678u);
        assert(strcmp(dev.vendorName, "Intel") == 0);

        const uint16_t off = kTbPciHopId * 2u;
        const auto credits = [&](uint8_t port) { return (ctl.get(2ULL, Space::Path, port, off) >> 17) & 0x7Fu; };
        assert(enablePcieTunnelPaths(ctl, 4u, 0x10u, 2u, 16u, 0u, 86u, 4u, dev));
        assert(credits(3u) == 16u && credits(6u) == 7u);
        dev.bonded = true;
        assert(enablePcieTunnelPaths(ctl, 4u, 0x10u, 2u, 16u, 0u, 86u, 4u, dev));
        assert(credits(3u) == 32u && credits(6u) == 7u);
    }
    // Not even the answer names an adapter: still refused, but the words are kept for the log.
    MockCtl ctl;
    setupMockAsm2464(ctl);
    ctl.ingress = 0u;
    ctl.set(2ULL, Space::Router, 0u, 1u, 4u << 14);
    DownstreamRouterInfo dev{};
    assert(!enumerateDownstreamRouter(ctl, 2ULL, dev) && strcmp(dev.step, "bad-cs1") == 0);
    assert(dev.rawCs[0] == ((0x2464u << 16) | 0x174Cu) && dev.rawCs[1] == (4u << 14) && dev.vendor == 0x174Cu);
    // A USB4 router keeps the adapter it names.
    MockCtl own;
    setupMockAsm2464(own);
    own.ingress = 2u;
    assert(enumerateDownstreamRouter(own, 2ULL, dev) && dev.usb4() && dev.upLane0 == 1u && dev.upLane1 == 2u);
    printf("[PASS] testThunderbolt3Router\n");
}

static void testPcieTunnelPaths()
{
    MockCtl ctl;
    setupMockAsm2464(ctl);
    DownstreamRouterInfo dev{};
    assert(enumerateDownstreamRouter(ctl, 2ULL, dev));
    uint32_t h0 = 0u, h1 = 0u;
    assert(bondDownstreamDualLane(ctl, 2u, 0x13u, 3u, 0x13u, dev, [](uint32_t) {}, h0, h1));

    const char *step = nullptr;
    assert(enablePcieTunnelPaths(ctl, 4u, 0x10u, 2u, 16u, 0u, 86u, 4u, dev, &step));
    assert(strcmp(step, "ok") == 0);

    // 验证 4 跳 Path CS Valid 与 Credits
    const uint16_t off = kTbPciHopId * 2u;
    assert((ctl.get(0ULL, Space::Path, 4u, off) & (1u << 31)) != 0u);
    assert(((ctl.get(0ULL, Space::Path, 4u, off) >> 11) & 0x3Fu) == 2u);
    assert(((ctl.get(0ULL, Space::Path, 4u, off) >> 17) & 0x7Fu) == 7u);
    assert((ctl.get(2ULL, Space::Path, 1u, off) & (1u << 31)) != 0u);
    assert(((ctl.get(2ULL, Space::Path, 1u, off) >> 11) & 0x3Fu) == 3u);
    assert(((ctl.get(2ULL, Space::Path, 1u, off) >> 17) & 0x7Fu) == 58u); // 64 - 4 - 2
    assert((ctl.get(2ULL, Space::Path, 3u, off) & (1u << 31)) != 0u);
    assert(((ctl.get(2ULL, Space::Path, 3u, off) >> 11) & 0x3Fu) == 1u);
    assert((ctl.get(0ULL, Space::Path, 2u, off) & (1u << 31)) != 0u);
    assert(((ctl.get(0ULL, Space::Path, 2u, off) >> 11) & 0x3Fu) == 4u);
    assert(((ctl.get(0ULL, Space::Path, 2u, off) >> 17) & 0x7Fu) == 64u); // clamp(86-4-2, 64)

    // 验证 PE 先下游后上游使能
    size_t devPeIdx = 0u, hostPeIdx = 0u;
    for (size_t i = 0u; i < ctl.writes.size(); ++i) {
        const auto &w = ctl.writes[i];
        if (std::get<0>(w) == 2ULL && std::get<2>(w) == 3u && std::get<3>(w) == 0x20u && (std::get<4>(w) & kAdpPcieCs0Pe))
            devPeIdx = i;
        if (std::get<0>(w) == 0ULL && std::get<2>(w) == 4u && std::get<3>(w) == 0x10u && (std::get<4>(w) & kAdpPcieCs0Pe))
            hostPeIdx = i;
    }
    assert(devPeIdx > 0u && hostPeIdx > devPeIdx);

    // 拆除时清除双端 PE 与 Path Valid
    disablePcieTunnelPaths(ctl, 4u, 0x10u, 2u, dev, true);
    assert((ctl.get(0ULL, Space::Adapter, 4u, 0x10u) & kAdpPcieCs0Pe) == 0u);
    assert((ctl.get(2ULL, Space::Adapter, 3u, 0x20u) & kAdpPcieCs0Pe) == 0u);
    assert(ctl.get(0ULL, Space::Path, 4u, off) == 0u);
    assert(ctl.get(0ULL, Space::Path, 2u, off) == 0u);
    assert(ctl.get(2ULL, Space::Path, 1u, off) == 0u);
    assert(ctl.get(2ULL, Space::Path, 3u, off) == 0u);
    printf("[PASS] testPcieTunnelPaths\n");
}

static void testPcieTunnelHwTableAndNvmeMath()
{
    const auto *p0 = pcieTunnelCfg(0u);
    const auto *p1 = pcieTunnelCfg(1u);
    const auto *p2 = pcieTunnelCfg(2u);
    assert(p0 && p1 && p2 && !pcieTunnelCfg(3u));
    assert(p0->dbiPhys == 0x400000000ULL && p0->parfPhys == 0x01C28000ULL && p0->mem32Base == 0x40000000u);
    assert(p1->dbiPhys == 0x500000000ULL && p1->parfPhys == 0x01C20000ULL && p1->mem32Base == 0x50000000u);
    assert(p2->dbiPhys == 0x6000000000ULL && p2->parfPhys == 0x01C18000ULL && p2->mem32Base == 0x60000000u);
    assert(p0->bcrReg == 0xA0000u && p1->bcrReg == 0x2C000u && p2->bcrReg == 0x13000u);
    assert(computeRootMemWindowReg(0x50000000u, 0x10000000u) == 0x5FFF5000u);
    assert(alignUp32(0x50000100u, 0x4000u) == 0x50004000u);

    // MDTS 边界与 PRP 页计数
    assert(calcNvmeMaxCmdBlks(0u, 4096u, 512u, 256u) == 2048u); // 1 MiB
    assert(calcNvmeMaxCmdBlks(5u, 4096u, 512u, 256u) == 256u);  // 128 KiB
    assert(calcNvmeMaxCmdBlks(7u, 4096u, 4096u, 256u) == 128u); // 512 KiB
    assert(calcNvmePrpPageCount(0x10000ULL, 4096u, 0u) == 1u);
    assert(calcNvmePrpPageCount(0x10000ULL, 4096u, 512u) == 2u);
    assert(calcNvmePrpPageCount(0x10000ULL, 1024u * 1024u, 0u) == 256u);

    // T1: PCIe MPS / MRRS / ExtTag / RelaxedOrdering 调优纯函数
    const uint8_t capsA[] = { 1u, 2u, 1u }; // min = 1 (256B)
    const uint8_t capsB[] = { 3u, 4u };     // cap at 2 (512B)
    assert(calcSafePcieMpsCode(capsA, 3u) == 1u);
    assert(calcSafePcieMpsCode(capsB, 2u) == 2u);
    assert(calcSafePcieMpsCode(nullptr, 0u) == 0u);
    const uint32_t allExt[] = { (1u << 5), (1u << 5) | 1u };
    const uint32_t oneNoExt[] = { (1u << 5), 0u };
    assert(allPcieNodesSupportExtTag(allExt, 2u));
    assert(!allPcieNodesSupportExtTag(oneNoExt, 2u));
    assert(!allPcieNodesSupportExtTag(nullptr, 0u));
    const uint16_t ctlExt = buildTunedPcieDevCtl(0x2810u, (2u) | (1u << 5), 1u, 5u, true, true);
    assert(((ctlExt >> 5) & 7u) == 1u);   // MPS = 256B
    assert(((ctlExt >> 12) & 7u) == 5u);  // MRRS = 4096B
    assert((ctlExt & (1u << 4)) != 0u);   // RO
    assert((ctlExt & (1u << 8)) != 0u);   // ExtTag enabled
    const uint16_t ctlNoExt = buildTunedPcieDevCtl(0x0110u, 0u, 2u, 2u, false, false);
    assert(((ctlNoExt >> 5) & 7u) == 0u); // clamped to devCap MPS=128B
    assert(((ctlNoExt >> 12) & 7u) == 2u);// MRRS = 512B
    assert((ctlNoExt & (1u << 4)) == 0u); // RO cleared
    assert((ctlNoExt & (1u << 8)) == 0u); // ExtTag cleared

    // T2: NvmeSlotPool O(1) 槽位/请求分配、满槽、回收、防重复释放
    NvmeSlotPool pool{};
    pool.init(4u, 3u);
    assert(pool.availableSlots() == 4u && pool.availableReqs() == 3u && pool.inFlightSlots() == 0u);
    int s0 = pool.allocSlot(), s1 = pool.allocSlot(), s2 = pool.allocSlot(), s3 = pool.allocSlot();
    assert(s0 >= 0 && s1 >= 0 && s2 >= 0 && s3 >= 0);
    assert(pool.allocSlot() == -1 && pool.inFlightSlots() == 4u);
    assert(!pool.freeSlot(99));
    assert(pool.freeSlot(s1));
    assert(!pool.freeSlot(s1)); // 防重复释放
    assert(pool.availableSlots() == 1u);
    int s4 = pool.allocSlot();
    assert(s4 == s1);
    assert(pool.freeSlot(s0) && pool.freeSlot(s2) && pool.freeSlot(s3) && pool.freeSlot(s4));
    assert(pool.inFlightSlots() == 0u);
    int r0 = pool.allocReq(), r1 = pool.allocReq(), r2 = pool.allocReq();
    assert(r0 >= 0 && r1 >= 0 && r2 >= 0 && pool.allocReq() == -1);
    assert(pool.freeReq(r1) && !pool.freeReq(r1) && pool.freeReq(r0) && pool.freeReq(r2));
    assert(pool.availableReqs() == 3u);

    // T3: 86-byte synthetic DROM, two nonzero alignment bytes and a short product description.
    auto drom = buildTestDrom(kTestRouterUid, "TestVendor", "Synthetic USB4 device for NVMe", true);
    assert(drom.size() == 88u && drom[14] + 13u == 86u);
    drom[86] = 0xAAu;
    drom[87] = 0x55u;
    DromIdentity id{};
    assert(parseDrom(drom.data(), drom.size(), id));
    assert(id.hasUid && id.uid == kTestRouterUid);
    assert(strcmp(id.vendor, "TestVendor") == 0);
    assert(strcmp(id.model, "Synthetic USB4 device for NVMe") == 0);
    assert(id.hasProductDesc);
    assert(id.eepromRev == 0x46u && id.romVer == 0x47u && id.modelRev == 0x4Cu);
    for (unsigned i = 0; i < 13u; ++i) assert(id.productDesc[i] == 0x40u + i);
    for (unsigned i = 13u; i < sizeof(id.productDesc); ++i) assert(id.productDesc[i] == 0xAAu);
    drom[85] ^= 1u; // The last payload byte is covered by CRC32C.
    assert(!parseDrom(drom.data(), drom.size(), id));
    printf("[PASS] testPcieTunnelHwTableAndNvmeMath\n");
}

int main()
{
    testDownstreamEnumBondDrom();
    testThunderbolt3Router();
    testPcieTunnelPaths();
    testPcieTunnelHwTableAndNvmeMath();
    printf("ALL R3 HOST TESTS PASS\n");
    return 0;
}
