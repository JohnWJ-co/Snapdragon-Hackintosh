/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Port 0 交接协议。调用者须在同一把锁下串行提交 PAN、ADSP、DP、xHCI 和 USB4
// 事件。这里不获取硬件、不持有锁、不启动线程。F 版仅接入空载探针。
#pragma once
#include <stdint.h>
#include "X1EUsb4Reservation.h"

namespace x1e_usb4 {

class Port0Handoff {
public:
    enum class Phase { Available, Draining, Owned, Retiring, Quarantined };
    // 同一端口一次交接的标识。控制器生命周期内不可复用。
    using Ticket = uint64_t;

    Phase phase() const { return phase_; }
    bool blocksOtherUsers() const { return phase_ != Phase::Available; }
    bool mayProgram(Ticket id, const PanSnapshot &now) const {
        return !probe_ && id && id == ticket_ && phase_ == Phase::Owned && initial_.unchanged(now);
    }
    bool mayProbe(Ticket id, const PanSnapshot &now) const {
        return probe_ && id && id == ticket_ && phase_ == Phase::Owned && initial_.unchanged(now);
    }
    Ticket requestProbe(const PanSnapshot &sample) {
        if (blocksOtherUsers() || ticket_ == UINT64_MAX || !sample.probeCandidate()) return 0;
        initial_ = sample;
        probe_ = true;
        phase_ = Phase::Draining;
        dp_ = usb_ = false;
        return ++ticket_;
    }

    void observe(const PanSnapshot &now) {
        if (!initial_.unchanged(now)) revoke();
    }
    void adspRestart() { revoke(); }

    // 隧道交接需要完整的本次线缆快照。纯 mux=4 不能证明 USB4 模式。
    Ticket request(const PanSnapshot &sample)
    {
        if (blocksOtherUsers() || ticket_ == UINT64_MAX || !sample.cable().valid()) return 0;
        initial_ = sample;
        probe_ = false;
        phase_ = Phase::Draining;
        dp_ = usb_ = false;
        return ++ticket_;
    }
    enum class Peer { Display, Xhci };
    // 回执必须来自实际持有者，USB 树为空或 DP 计数不变不能代替回执。
    bool drained(Ticket id, Peer peer)
    {
        if (!id || id != ticket_ || phase_ != Phase::Draining) return false;
        if (peer == Peer::Display) dp_ = true;
        else if (peer == Peer::Xhci) usb_ = true;
        else return false;
        if (dp_ && usb_) phase_ = Phase::Owned;
        return true;
    }
    bool retire(Ticket id)
    {
        if (!id || id != ticket_) return false;
        revoke();
        return phase_ == Phase::Retiring;
    }
    // 不能确认停止或还原时保留资源，禁止原端口的任意后续申请。
    bool finish(Ticket id, bool dmaStopped, bool mcuStopped, bool routingRestored)
    {
        if (!id || id != ticket_ || phase_ != Phase::Retiring) return false;
        phase_ = dmaStopped && mcuStopped && routingRestored ? Phase::Available : Phase::Quarantined;
        return phase_ == Phase::Available;
    }
private:
    void revoke()
    {
        if (phase_ == Phase::Draining || phase_ == Phase::Owned) phase_ = Phase::Retiring;
    }
    Ticket ticket_ = 0;
    PanSnapshot initial_{};
    bool probe_ = false;
    Phase phase_ = Phase::Available;
    bool dp_ = false, usb_ = false;
};

} // namespace x1e_usb4
