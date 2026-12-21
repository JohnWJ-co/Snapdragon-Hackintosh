/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EUsb4RailArbiter.h: P0.3 APPS DRV-2 同地址多用户供电聚合模型（纯 C++17，无内核依赖）。
 *
 * 目标：替代“各驱动直接覆盖写 APPS RSC 同地址”的不安全做法，模拟 VRM (ldoj1/ldoj2) 与
 * ARC (xo.lvl/cx.lvl) 的跨驱动需求聚合、基线票下限保护、板级上限保护与睡眠保持语义。
 *
 * 诚实声明：仅离线聚合模型，不包含 RSC/SPMI/PMIC 硬件后端；在取得零写入独立遥测之前，
 * railsConfirmed 必须恒为 false。
 */
#pragma once

#include <stdint.h>

namespace x1e_usb4::rails {

static constexpr bool kRailsConfirmed = false;

enum class RailId : uint8_t {
    LdoJ1 = 0, // VRM, 板级声明 912 mV, 上游 S1F, vdda-phy (Port 0)
    LdoJ2 = 1, // VRM, 板级声明 1256 mV, 上游 S5J, vdda-pll (多口 QMP/USB2/DP3/PCIe6a 共享)
    XoLvl = 2, // ARC, xo.lvl (0x300e0)
    CxLvl = 3, // ARC, cx.lvl (0x30000)
    Count = 4,
};

enum class ClientId : uint8_t {
    Baseline = 0, // 固件继承 / 不可撤销的基线票下限
    Usb4Port0 = 1,
    Usb4Port1 = 2,
    Usb4Port2 = 3,
    Cdsp = 4,
    Gpu = 5,
    OtherShared = 6, // USB2 / DP3 / PCIe6a 等共享消费者
    Count = 7,
};

struct RailSpec {
    RailId id;
    bool isVrm;
    uint32_t addr;     // cmd-db 实测地址（仅元数据，绝非 CPU MMIO）
    uint32_t maxValue; // VRM 为 mV 上限，ARC 为最高档位上限
    bool shared;       // 共享轨永不撤为 0
};

static constexpr RailSpec kSpecs[static_cast<unsigned>(RailId::Count)] = {
    {RailId::LdoJ1, true,  0x42d00u,  912u, false},
    {RailId::LdoJ2, true,  0x43700u, 1256u, true},
    {RailId::XoLvl, false, 0x300e0u,    3u, true},
    {RailId::CxLvl, false, 0x30000u,   15u, true},
};

struct Vote {
    bool active = false;
    uint32_t value = 0; // VRM: mV; ARC: level
    uint8_t mode = 0;   // VRM: HPM=7; ARC: unused
};

enum class ArbiterStatus : uint8_t {
    Ok = 0,
    InvalidArg = 1,
    ExceedsBoardLimit = 2,
    BaselineProtected = 3,
    SharedRailZeroRefused = 4,
};

struct EffectiveRail {
    bool enabled = false;
    uint32_t value = 0;
    uint8_t mode = 0;
    uint32_t activeClients = 0;
};

class DrvRailArbiter {
public:
    static constexpr unsigned kRailCount = static_cast<unsigned>(RailId::Count);
    static constexpr unsigned kClientCount = static_cast<unsigned>(ClientId::Count);

    void setBaseline(RailId rail, uint32_t value, uint8_t mode = 7u, bool enabled = true)
    {
        const unsigned r = static_cast<unsigned>(rail);
        if (r >= kRailCount) return;
        const uint32_t clamped = value > kSpecs[r].maxValue ? kSpecs[r].maxValue : value;
        votes_[r][static_cast<unsigned>(ClientId::Baseline)] = {enabled, clamped, kSpecs[r].isVrm ? mode : uint8_t(0)};
    }

    ArbiterStatus request(RailId rail, ClientId client, uint32_t value, uint8_t mode = 7u)
    {
        const unsigned r = static_cast<unsigned>(rail);
        const unsigned c = static_cast<unsigned>(client);
        if (r >= kRailCount || c >= kClientCount) return ArbiterStatus::InvalidArg;
        if (client == ClientId::Baseline) return ArbiterStatus::BaselineProtected;
        if (value > kSpecs[r].maxValue) return ArbiterStatus::ExceedsBoardLimit;
        if (value == 0u && kSpecs[r].shared) return ArbiterStatus::SharedRailZeroRefused;
        if (value == 0u) {
            votes_[r][c] = {};
            return ArbiterStatus::Ok;
        }
        votes_[r][c] = {true, value, kSpecs[r].isVrm ? mode : uint8_t(0)};
        return ArbiterStatus::Ok;
    }

    // 释放仅移除本客户端票；绝不触碰 Baseline 或其他客户端需求。
    ArbiterStatus release(RailId rail, ClientId client)
    {
        const unsigned r = static_cast<unsigned>(rail);
        const unsigned c = static_cast<unsigned>(client);
        if (r >= kRailCount || c >= kClientCount) return ArbiterStatus::InvalidArg;
        if (client == ClientId::Baseline) return ArbiterStatus::BaselineProtected;
        votes_[r][c] = {};
        return ArbiterStatus::Ok;
    }

    // 系统入睡：仅释放非共享且允许退回的客户端请求时调用，其他消费者需求与基线票一律保留。
    void onClientAbort(ClientId client)
    {
        if (client == ClientId::Baseline) return;
        const unsigned c = static_cast<unsigned>(client);
        for (unsigned r = 0; r < kRailCount; ++r) {
            votes_[r][c] = {};
        }
    }

    EffectiveRail effective(RailId rail) const
    {
        EffectiveRail out{};
        const unsigned r = static_cast<unsigned>(rail);
        if (r >= kRailCount) return out;
        for (unsigned c = 0; c < kClientCount; ++c) {
            const Vote &v = votes_[r][c];
            if (!v.active) continue;
            out.enabled = true;
            out.activeClients++;
            if (v.value > out.value) out.value = v.value;
            if (kSpecs[r].isVrm && v.mode > out.mode) out.mode = v.mode;
        }
        return out;
    }

    // 判断本次撤票操作是否安全（共享轨撤后若仍需供电但基线未知，则返回 false 警告）。
    bool canSafelyUnvoteShared(RailId rail, bool baselineKnown) const
    {
        const unsigned r = static_cast<unsigned>(rail);
        if (r >= kRailCount) return false;
        if (!kSpecs[r].shared) return true;
        return baselineKnown && effective(rail).enabled;
    }

    static constexpr bool railsConfirmed() { return kRailsConfirmed; }

private:
    Vote votes_[kRailCount][kClientCount]{};
};

} // namespace x1e_usb4::rails
