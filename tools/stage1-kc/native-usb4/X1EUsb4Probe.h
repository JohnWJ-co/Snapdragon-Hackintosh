/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 仅供 Port 0 启动期保留的单次空载检查。内核和宿主故障注入使用同一条交接路径。
#pragma once
#include "X1EUsb4Port.h"
#include "X1EUsb4Runtime.h"
#include "X1EUsb4State.h"

namespace x1e_usb4 {
static_assert(kReservedPort == 0 && kReservedBus == 2, "only Port 0 can probe");

struct ProbeResult {
    ErrorCode code;
    const char *reason;
    PanSnapshot initial;
};

// 调用者串行化探针。halted 只检查启动时的严格空闲回执，不读运行时 DWC3。
template<class Ops, class Sample, class Halted, class Bus>
ProbeResult runReservedProbe(Usb4U1Controller<Ops> &ctrl, Port0Handoff &port, bool identified,
                             const Sample &sample, const Halted &halted, Bus &bus,
                             port0::Evidence &evidence, bool observeOnly)
{
    evidence = {};
    if (observeOnly) ctrl.beginPreflight();
    PanSnapshot initial{}, before{};
    auto rejected = [&](const char *reason) {
        ctrl.invalidateProbe(0, ErrorCode::DomainBusy);
        return ProbeResult{ErrorCode::DomainBusy, reason, initial};
    };
    if (!identified) return rejected("identity-missing");
    if (!sample(initial)) return rejected("display-unavailable");
    const auto id = port.requestProbe(initial);
    if (!id) return rejected("pan-or-owner-busy");

    evidence.ticket = id;
    Port0Lease<Bus> lease(bus);
    ErrorCode rc = ErrorCode::DomainBusy;
    const char *reason = "xhci-unavailable";
    bool claimed = false, closed = false, restored = true, unsafe = false;
    auto close = [&] {
        if (!closed) {
            const auto &snap = ctrl.snapshot(0);
            const bool clean = !unsafe && !snap.requestedPower && !snap.prePowerDirty &&
                               !snap.cleanupAbortedNoPerm && snap.cleanupErr == ErrorCode::Ok;
            restored = lease.close(clean);
            evidence.released = claimed && restored;
            closed = true;
        }
        return restored;
    };
    if (halted() && port.drained(id, Port0Handoff::Peer::Xhci)) {
        reason = "pan-changed";
        if (sample(before) && port.drained(id, Port0Handoff::Peer::Display) && port.mayProbe(id, before)) {
            auto current = [&] { return bus.awake() && lease.current(); };
            reason = "lease-refused";
            if (lease.acquire(id,initial)) {
                claimed = true;
                reason = "preflight-failed";
                if (port0::preflight(bus,current,evidence)) {
                    auto valid = [&] {
                        PanSnapshot now{};
                        if (!sample(now) || !halted() || !current() || !port0::unchanged(bus,evidence.supply)) {
                            port.retire(id);
                            return false;
                        }
                        port.observe(now);
                        return port.mayProbe(id, now);
                    };
                    // 成功计数之前再次确认控制器及两端释放回执。预检路径从不进入上电序列。
                    if (observeOnly) {
                        if (valid() && close()) rc = ErrorCode::Ok;
                    } else {
                        // 启动保留契约下，PAN 撤销仍允许系统清醒时安全收敛 USB4 专属资源；
                        // 一旦系统入睡 (!bus.awake())，canRecover 立即停写并触发隔离。
                        auto canRecover = [&] { return bus.awake(); };
                        rc = ctrl.runCycle(0, 1, [&] {
                            if (!valid()) return false;
                            if (ctrl.snapshot(0).state != PortState::Off) return true;
                            evidence.controller = false;
                            evidence.stage = "post-dwc-failed";
                            if (!port0::readIdle(bus,current,evidence)) {
                                unsafe = true;
                                return false;
                            }
                            if (!close()) return false;
                            evidence.stage = "restored";
                            return true;
                        }, canRecover);
                    }
                    reason = port.phase() != Port0Handoff::Phase::Owned ? "changed-during-probe" :
                             rc != ErrorCode::Ok ? "probe-failed" : observeOnly ? "preflight-ok" : "verified";
                }
            }
        }
    }
    close();
    if (!port.retire(id) || !port.finish(id, true, true, restored)) {
        reason = "quarantined";
        if (rc == ErrorCode::Ok) rc = ErrorCode::DomainBusy;
    }
    if (rc != ErrorCode::Ok) ctrl.invalidateProbe(0, rc);
    return {rc, reason, initial};
}
} // namespace x1e_usb4
