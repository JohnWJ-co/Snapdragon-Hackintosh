/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Port 0。每个参与驱动单独持有回执，USB4 不跨驱动持有对方的锁。
#pragma once
#include "X1EUsb4Reservation.h"

namespace x1e_usb4 {
static_assert(kReservedPort == 0 && kReservedBus == 2, "Port 0 only");
constexpr const char *kDisplayLease = "X1EUsb4Port0DisplayLeaseV1";
constexpr const char *kUsbLease = "X1EUsb4Port0UsbLeaseV1";
enum class LeaseOp : uint32_t { Claim, Check, Release, Quarantine };
struct LeaseRequest {
    uint64_t ticket;
    PanSnapshot initial;
    LeaseOp op;
    uint32_t bus;
};
static_assert(sizeof(LeaseRequest) == 40, "Port 0 lease ABI");

// 短临界区只处理本地状态。代数变化和丢失回执不能用相同票号重新申请。
class Port0Peer {
    uint32_t busy_ = 0;
    uint64_t last_ = 0;
    bool active_ = false, revoked_ = false, quarantined_ = false;
    PanSnapshot initial_{};
public:
    bool process(const LeaseRequest &r, bool available) {
        if (!r.ticket || r.bus != kReservedBus || !r.initial.probeCandidate() ||
            __atomic_exchange_n(&busy_,1u,__ATOMIC_ACQUIRE)) return false;
        bool ok = false;
        if (!quarantined_ && r.op == LeaseOp::Claim) {
            if (available && !active_ && r.ticket > last_) {
                last_ = r.ticket;
                initial_ = r.initial;
                active_ = true;
                revoked_ = false;
                ok = true;
            }
        } else if (active_ && r.ticket == last_ && initial_.unchanged(r.initial) &&
                   r.initial.samples == initial_.samples) {
            if (r.op == LeaseOp::Check) {
                if (!available) revoked_ = true;
                ok = !revoked_;
            } else if (r.op == LeaseOp::Release || r.op == LeaseOp::Quarantine) {
                active_ = false;
                quarantined_ = r.op == LeaseOp::Quarantine;
                ok = true;
            }
        }
        __atomic_store_n(&busy_,0u,__ATOMIC_RELEASE);
        return ok;
    }
};

// 先显示后 USB，反向释放。任何已确认的占用都必须得到明确的结束回执。
template<class Bus>
class Port0Lease {
    Bus &bus_;
    LeaseRequest request_{};
    bool display_ = false, usb_ = false, revoked_ = false;
    bool send(bool usb, LeaseOp op) {
        request_.op = op;
        return bus_.peer(usb, request_);
    }
public:
    explicit Port0Lease(Bus &bus) : bus_(bus) {}
    Port0Lease(const Port0Lease &) = delete;
    Port0Lease &operator=(const Port0Lease &) = delete;
    bool acquire(uint64_t ticket, const PanSnapshot &initial) {
        if (request_.ticket || !ticket || !initial.probeCandidate()) return false;
        request_ = {ticket,initial,LeaseOp::Claim,kReservedBus};
        display_ = send(false, LeaseOp::Claim);
        usb_ = display_ && send(true, LeaseOp::Claim);
        return current();
    }
    bool current() {
        if (revoked_ || !usb_ || !display_) return false;
        if (!send(false,LeaseOp::Check) || !send(true,LeaseOp::Check)) revoked_ = true;
        return !revoked_;
    }
    bool close(bool restored) {
        if (usb_ && !send(true,restored ? LeaseOp::Release : LeaseOp::Quarantine)) restored = false;
        if (display_ && !send(false,restored ? LeaseOp::Release : LeaseOp::Quarantine)) restored = false;
        usb_ = display_ = false;
        return restored;
    }
};
} // namespace x1e_usb4
