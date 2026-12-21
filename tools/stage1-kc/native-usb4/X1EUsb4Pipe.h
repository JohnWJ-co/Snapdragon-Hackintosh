/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Port 0 的 PIPE 缓存判读和仅供宿主故障注入的交接模型。没有 MMIO、PHY、MCU 或 DMA 后端。
// 资源依据与后端契约见 research/2026-12-19-usb4-runtime/pipe.md。
#pragma once
#include "X1EUsb4Port.h"
#include "X1EUsb4Supply.h"

namespace x1e_usb4 {
static_assert(kReservedPort == 0 && kReservedBus == 2, "Port 0 only");

enum class PipeResult { Refused, Ready, Restored, Quarantined };
enum class PipeStep : uint8_t {
    ParkUsb3, HoldReset, RouteP2rr2p, RoutePcie, RouteUsb34,
    EnableP2rr2p, VotePcie, EnableUsb4, ReleaseReset, Count
};

// 选择器编码的范围不代表目标源已经证实。禁止把 P2RR2P 的参考源 2 套给 PCIe。
struct PipeSources {
    uint8_t usb34 = 0, p2rr2p = 0, pcie = 0;
    bool valid() const {
        return (usb34 == 0 || usb34 == 1 || usb34 == 3) && (p2rr2p == 0 || p2rr2p == 2) && pcie <= 1;
    }
    bool operator==(const PipeSources &b) const {
        return usb34 == b.usb34 && p2rr2p == b.p2rr2p && pcie == b.pcie;
    }
};

struct PipeState {
    PipeSources sources{};
    uint8_t usb3Input = 0;              // 上一级 USB3 输入，只观察
    uint8_t usb3 = 0, usb4 = 0;         // 独立分支各自的 EN/HW_CTL 两位
    bool p2rr2p = false, pcie = false;  // EN、本端投票
    bool peerPcie = false;              // 共用 PCIe 源的另一投票，只观察
    uint8_t resets = 0;                 // 仅 USB PIPE、PCIe PIPE 两位
    static constexpr uint8_t held = (1u << 3) | (1u << 4);
    static constexpr unsigned P2rr2p = 1, Pcie = 2, Usb = 4, All = P2rr2p | Pcie | Usb;
    unsigned enabled() const {
        return (p2rr2p ? P2rr2p : 0) | (pcie ? Pcie : 0) | (usb4 == 1 ? Usb : 0);
    }
    bool knownSources() const { return sources.valid() && (usb3Input == 0 || usb3Input == 2); }
    // 原 USB3 分支可以仍有请求。另需其持有者明确同意暂停和退回。
    bool idle() const {
        return knownSources() && usb3 <= 3 && !usb4 && !p2rr2p && !pcie && !peerPcie && !(resets & ~held);
    }
    bool operator==(const PipeState &b) const {
        return sources == b.sources && usb3Input == b.usb3Input && usb3 == b.usb3 && usb4 == b.usb4 &&
               p2rr2p == b.p2rr2p && pcie == b.pcie && peerPcie == b.peerPcie && resets == b.resets;
    }
};

// 只解释同一次双读的 GCC 缓存。与 PipeWindow 分型，不能提供运行时授权或时钟回执。
struct PipeObservation {
    enum Reason : uint32_t {
        MissingCapture = 1u << 0, InvalidCapture = 1u << 1, UnknownSource = 1u << 2,
        InheritedUsb3 = 1u << 3, Usb4Requested = 1u << 4, PeerPcieRequested = 1u << 5,
        Usb30DomainUnconfirmed = 1u << 6, PhyDomainUnconfirmed = 1u << 7, Usb4DomainUnconfirmed = 1u << 8,
        Usb4PowerIncomplete = 1u << 9, OtherReset = 1u << 10, PcieUpdating = 1u << 11,
        NoOwnerProof = 1u << 12, NoRailProof = 1u << 13, NoReferenceProof = 1u << 14,
        NoPipeProof = 1u << 15, NoResetProof = 1u << 16, NoSourceProof = 1u << 17
    };
    static constexpr uint32_t unproven = NoOwnerProof | NoRailProof | NoReferenceProof |
                                         NoPipeProof | NoResetProof | NoSourceProof;
    uint32_t reasons = MissingCapture | unproven;
    PipeState state{};
    port0::Assessment gcc{};
    bool decoded() const { return !(reasons & (MissingCapture | InvalidCapture)); }
};

inline PipeObservation inspectPort0Pipes(port0::Result result, const port0::Supply &s) {
    using O = PipeObservation;
    O out{};
    if (result != port0::Result::Stable) return out;
    out.reasons = O::InvalidCapture | O::unproven;
    uint32_t any = 0;
    for (unsigned i = 0; i < port0::count; ++i) {
        const auto v = s.data[i];
        if (v == UINT32_MAX || (v & ~port0::fields[i].mask)) return out;
        any |= v;
    }
    if (!any) return out;

    auto &p = out.state;
    p.usb3Input = s[port0::Usb3Mux] & kPhyMuxMask;
    p.sources.usb34 = s[port0::Usb34Mux] & kPhyMuxMask;
    p.sources.p2rr2p = s[port0::P2rr2pMux] & kPhyMuxMask;
    p.sources.pcie = s[port0::PcieMux] & kPhyMuxMask;
    p.usb3 = s[port0::Usb3Pipe] & (kCbcrEnable | kCbcrHwCtl);
    p.usb4 = s[port0::Usb4UsbPipe] & (kCbcrEnable | kCbcrHwCtl);
    p.p2rr2p = s[port0::P2rr2pPipe] & kCbcrEnable;
    p.pcie = s[port0::PcieVote] & port0::kPhyPcieVote;
    p.peerPcie = s[port0::PcieVote] & port0::kPcie0Vote;
    p.resets = s[port0::MiscBcr] & PipeState::held;
    out.gcc = port0::assess(s);
    out.reasons = O::unproven; // 即使全部域和分支开启、cmd-db 齐全也不能消除此组缺证。
    if (!p.knownSources()) out.reasons |= O::UnknownSource;
    if (p.usb3) out.reasons |= O::InheritedUsb3;
    if (p.usb4 || p.p2rr2p || p.pcie) out.reasons |= O::Usb4Requested;
    if (p.peerPcie) out.reasons |= O::PeerPcieRequested;
    if (!(out.gcc.domains & 1)) out.reasons |= O::Usb30DomainUnconfirmed;
    if (!(out.gcc.domains & 2)) out.reasons |= O::PhyDomainUnconfirmed;
    if (!(out.gcc.domains & 4)) out.reasons |= O::Usb4DomainUnconfirmed;
    if (!(s[port0::Usb4CfgGdscr] & kCfgGdscPwrUpComplete)) out.reasons |= O::Usb4PowerIncomplete;
    if (out.gcc.resets & ~(uint32_t(PipeState::held) << 16)) out.reasons |= O::OtherReset;
    if (s[port0::PcieCmd] & kRcgrUpdate) out.reasons |= O::PcieUpdating;
    return out;
}

// 每次 sample() 都须是有界、已同步的当前回执。epoch 绑定身份与独占期，失而复得必须换代。
// running/quiet 需要独立、逐路证据。HALT_SKIP、分支读回、投票或经过一段时间均不算证据。
struct PipeWindow {
    Port0Handoff::Ticket ticket = 0;
    uint64_t epoch = 0, phyBase = 0;
    PanSnapshot pan{};
    PipeState state{};
    PipeSources target{};
    bool synchronized = false, identified = false, exclusive = false, quiescent = false;
    bool rails = false, reference = false, domains = false, mcuStopped = false, dmaStopped = false;
    bool usb3Released = false, pcieReleased = false, restoreAuthorized = false;
    bool authorized = false, targetVerified = false, usb3RestoreReady = false;
    bool resetAck = false, sourceAck = false, usb3Ack = false;
    unsigned running = 0, quiet = 0;

    bool accessible() const {
        return ticket && epoch && phyBase == 0xfd5000 && synchronized && identified && exclusive &&
               quiescent && rails && reference && domains && mcuStopped && dmaStopped &&
               usb3Released && pcieReleased && restoreAuthorized;
    }
    bool settled() const {
        return resetAck && sourceAck && usb3Ack && running == state.enabled() && quiet == (PipeState::All ^ running);
    }
    bool missingRunProofOnly() const {
        return resetAck && sourceAck && usb3Ack && !(running & ~state.enabled()) &&
               quiet == (PipeState::All ^ state.enabled());
    }
};

// 同一个串行协调者保存此对象到 release 完成。apply(step, before, desired, undo) 须在同一
// 独占期原子复核 before 及对应权限，再请求该步。返回失败也可能已生效，必须检查实际结果。
class Port0Pipes {
    using Ticket = Port0Handoff::Ticket;
    struct Change { PipeStep step; PipeState before; };
    Change history_[unsigned(PipeStep::Count)]{};
    unsigned count_ = 0;
    Port0Handoff *port_ = nullptr;
    const void *bus_ = nullptr;
    Ticket id_ = 0;
    uint64_t epoch_ = 0;
    PipeSources target_{};
    PipeState current_{};
    bool isolated_ = false;

    bool bound(const void *bus, Port0Handoff &port, Ticket id) const {
        return !isolated_ && port_ == &port && bus_ == bus && id_ == id;
    }
    bool owns(const PipeWindow &w) const {
        return w.accessible() && w.ticket == id_ && w.epoch == epoch_;
    }
    bool authorized(const PipeWindow &w) const {
        return w.authorized && w.targetVerified && w.target == target_ && port_->mayProgram(id_, w.pan);
    }
    PipeResult isolate() {
        isolated_ = true;
        if (port_->retire(id_)) port_->finish(id_, false, false, false);
        return PipeResult::Quarantined;
    }

    template<class Bus>
    PipeResult unwind(Bus &bus, PipeWindow w) {
        if (!port_->retire(id_) || !owns(w) || !(w.state == current_)) return isolate();
        while (count_) {
            const auto &change = history_[count_ - 1];
            // 独立运行证据丢失时，最多允许先重新钳住消费者，或在复位确认后撤销本次请求。
            const bool gate = change.step == PipeStep::EnableUsb4 || change.step == PipeStep::VotePcie ||
                              change.step == PipeStep::EnableP2rr2p;
            if (!w.settled() && !(w.missingRunProofOnly() && (change.step == PipeStep::ReleaseReset ||
                                  (gate && current_.resets == PipeState::held)))) return isolate();
            if (change.step == PipeStep::ParkUsb3 && !w.usb3RestoreReady) return isolate();
            if (!bus.apply(change.step, w, change.before, true)) return isolate();
            w = bus.sample();
            if (!port_->retire(id_) || !owns(w) || !(w.state == change.before) || !w.settled()) return isolate();
            current_ = change.before;
            --count_;
        }
        if (!w.settled()) return isolate();
        port_ = nullptr;
        bus_ = nullptr;
        return PipeResult::Restored; // 外层完成其余还原后才可 finish
    }

public:
    Port0Pipes() = default;
    Port0Pipes(const Port0Pipes &) = delete;
    Port0Pipes &operator=(const Port0Pipes &) = delete;

    template<class Bus>
    PipeResult acquire(Bus &bus, Port0Handoff &port, Ticket id) {
        if (port_ || !id) return PipeResult::Refused;
        auto w = bus.sample();
        if (!w.accessible() || w.ticket != id || !w.state.idle() || !w.settled() ||
            !w.authorized || !w.targetVerified || !w.target.valid() || !port.mayProgram(id, w.pan) ||
            (w.state.usb3 && !w.usb3RestoreReady)) return PipeResult::Refused;
        port_ = &port;
        bus_ = &bus;
        id_ = id;
        epoch_ = w.epoch;
        target_ = w.target;
        current_ = w.state;
        for (unsigned i = 0; i < unsigned(PipeStep::Count); ++i) {
            const auto step = PipeStep(i);
            PipeState next = current_;
            switch (step) {
            case PipeStep::ParkUsb3:      next.usb3 = 0; break;
            case PipeStep::HoldReset:     next.resets = PipeState::held; break;
            case PipeStep::RouteP2rr2p:   next.sources.p2rr2p = target_.p2rr2p; break;
            case PipeStep::RoutePcie:     next.sources.pcie = target_.pcie; break;
            case PipeStep::RouteUsb34:    next.sources.usb34 = target_.usb34; break;
            case PipeStep::EnableP2rr2p:  next.p2rr2p = true; break;
            case PipeStep::VotePcie:      next.pcie = true; break;
            case PipeStep::EnableUsb4:    next.usb4 = 1; break;
            case PipeStep::ReleaseReset:  next.resets = 0; break;
            case PipeStep::Count:         return isolate();
            }
            if (next == current_) continue;
            const bool ok = bus.apply(step, w, next, false);
            w = bus.sample();
            if (!owns(w)) return isolate();
            if (w.state == next) {
                history_[count_++] = {step, current_};
                current_ = next;
            } else if (!(w.state == current_)) return isolate();
            if (!ok || !(current_ == next) || !authorized(w) || !w.settled()) return unwind(bus, w);
        }
        return PipeResult::Ready;
    }

    template<class Bus>
    PipeResult revalidate(Bus &bus, Port0Handoff &port, Ticket id) {
        if (!bound(&bus, port, id)) return PipeResult::Refused;
        const auto w = bus.sample();
        if (!owns(w) || !(w.state == current_)) return isolate();
        return authorized(w) && w.settled() ? PipeResult::Ready : unwind(bus, w);
    }

    template<class Bus>
    PipeResult release(Bus &bus, Port0Handoff &port, Ticket id) {
        if (!bound(&bus, port, id)) return PipeResult::Refused;
        return unwind(bus, bus.sample());
    }
};
} // namespace x1e_usb4
