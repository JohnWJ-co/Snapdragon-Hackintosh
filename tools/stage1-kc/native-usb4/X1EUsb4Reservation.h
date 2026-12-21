/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 启动期保留。Port 0 空载探针与 Port 2 只读采集使用不同的构建和回执。
#pragma once
#include "X1EUsb4Cable.h"

namespace x1e_usb4 {

#if X1E_USB4_PORT2
constexpr unsigned kReservedPort = 2;
constexpr unsigned kReservedBus = 1;
constexpr const char *kPanFunction = "X1EUsb4Port2PanV1";
constexpr const char *kBootFunction = "X1EUsb4Port2BootV2";
#else
constexpr unsigned kReservedPort = 0;
constexpr unsigned kReservedBus = 2;
constexpr const char *kPanFunction = "X1EUsb4Port0PanV2";
constexpr const char *kHaltedFunction = "X1EUsb4Port0HaltedV1";
#endif
inline bool reserveAtBoot(uint32_t mask) { return mask == (1u << kReservedPort); }

// 多口 USB4 隔离掩码检查：支持 Port 0/1/2 (bits 0..2)，拒绝越界掩码。
inline bool isBusReservedForUsb4(uint32_t mask, uint32_t bus)
{
    if ((mask & ~0x7u) != 0u) return false;
    if ((mask & 1u) && bus == 2u) return true; // Port 0 -> usb-host1 (bus 2)
    if ((mask & 2u) && bus == 3u) return true; // Port 1 -> usb-host2 (bus 3)
    if ((mask & 4u) && bus == 1u) return true; // Port 2 -> usb-host0 (bus 1)
    return false;
}

// 身份必须来自同一个物理控制器，NHI 与 DWC3 的 SID 不可混用。
inline bool matchesDwc3(uint32_t mask, uint64_t phys, uint32_t bus, uint32_t sid,
                     uint32_t cap, uint32_t hcs, uint32_t id, uint32_t gctl)
{
    return reserveAtBoot(mask) && bus == kReservedBus &&
           (kReservedPort == 2 ? phys == 0x0a000000 && sid == 0x14a0 : phys == 0x0a600000 && sid == 0x1420) &&
           (cap & 0xffff00ffu) == 0x01100020 && (hcs & 0xff0000ffu) == 0x02000040 &&
           id == 0x33313130 && gctl == 0x101005;
}

// USBSTS bit 0 = HCHalted，bit 4 = Port Change Detect。只观察，不清 W1C 位。
// 看见停机和活动变化可以同时成立。严格空载条件独立保留，不能用停机替代。
struct Dwc3BootSample {
    uint32_t cmd, sts, usb2, usb3;
    bool same(const Dwc3BootSample &b) const {
        return cmd == b.cmd && sts == b.sts && usb2 == b.usb2 && usb3 == b.usb3;
    }
    bool idle() const {
        return cmd == 0 && sts == 1 && usb2 == 0x020002a0 && usb3 == 0x020002a0;
    }
    bool halted() const {
        return !cmd && (sts == 1 || sts == 0x11) && usb2 != UINT32_MAX && usb3 != UINT32_MAX &&
               (usb2 & 0x200) && (usb3 & 0x200);
    }
};

// 只表达启动时的历史记录。未隔离、身份不符、两次采样不同均不给停机回执。
enum class BootState : uint32_t { Unavailable, Excluded, Halted, HaltedPCD, Idle };

inline BootState classifyBoot(const Dwc3BootSample &a, const Dwc3BootSample &b)
{
    if (!a.same(b) || !a.halted()) return BootState::Excluded;
    if (a.idle()) return BootState::Idle;
    return (a.sts & 0x10u) ? BootState::HaltedPCD : BootState::Halted;
}

inline const char *bootStateName(BootState state)
{
    switch (state) {
    case BootState::Excluded: return "excluded";
    case BootState::Halted: return "halted";
    case BootState::HaltedPCD: return "halted-pcd";
    case BootState::Idle: return "idle";
    default: return "unavailable";
    }
}

inline bool panReplyExpired(uint64_t now, uint64_t deadline)
{
    return deadline && now >= deadline;
}

inline bool idleDwc3(uint32_t mask, uint64_t phys, uint32_t bus, uint32_t sid,
                     uint32_t cap, uint32_t hcs, uint32_t id, uint32_t gctl,
                     uint32_t cmd, uint32_t sts, uint32_t usb2, uint32_t usb3)
{
    return matchesDwc3(mask, phys, bus, sid, cap, hcs, id, gctl) &&
           Dwc3BootSample{cmd,sts,usb2,usb3}.idle();
}

// 持有显示驱动 GLINK 锁时更新。每次信道切换或状态改变都使旧快照失效，
// 包括插入又立即拔回原状态的情况。周期性重复通知只增加 samples。
template<unsigned Target>
struct PortPan {
    static_assert(Target == 0 || Target == 2, "management port excluded");
    uint64_t generation = 0;
    uint32_t word = 0, samples = 0, ext = 0, vid = 0;
    void invalidate() {
        word = ext = vid = 0;
        if (generation != UINT64_MAX) ++generation;
    }
    void checkDeadline(uint64_t now, uint64_t deadline) {
        if (panReplyExpired(now, deadline)) invalidate();
    }
    // 自 +0x14 起取扩展字段。截断通知、SVID 冲突和未知尾部不得沿用上次结果。
    void notify(unsigned port, uint32_t packed, uint16_t payloadSvid,
                uint32_t flags, uint32_t tail0, uint32_t tail1, uint16_t vendor = 0) {
        if (port >= 3) { invalidate(); return; }
        if (port != Target) return;
        if (Target == 0) vendor = 0; // V2 ABI 的末字始终保留为零。
        if (samples != UINT32_MAX) ++samples;
        if (!packed || (packed >> 16) != payloadSvid || tail0 || tail1) {
            invalidate();
            return;
        }
        if (word != packed || ext != flags || vid != vendor) {
            invalidate();
            word = packed;
            ext = flags;
            vid = vendor;
        }
    }
    bool fresh() const { return generation && generation != UINT64_MAX && samples && word && (Target == 2 ? vid <= 0xffffu : !vid); }
    bool probeCandidate() const {
        return Target == 0 && fresh() && !ext && word == x1e_typec_dp::packPort(0, 1, 0, 0xff00, false);
    }
    Cable cable() const { return fresh() ? usb4Cable(word, ext) : Cable{}; }
    bool unchanged(const PortPan &next) const {
        return fresh() && next.fresh() && word && next.generation == generation &&
               next.word == word && next.ext == ext && next.vid == vid && next.samples >= samples;
    }
};
using PanSnapshot = PortPan<0>;
using ReservedPan = PortPan<kReservedPort>;
static_assert(sizeof(PortPan<2>) == 24, "Port 2 observer ABI");
static_assert(sizeof(PanSnapshot) == 24, "handoff V2 ABI");
} // namespace x1e_usb4
