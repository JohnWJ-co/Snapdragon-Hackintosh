/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#include <stdint.h>

namespace x1e_cdsp {

// Admission and the reference count share one CAS. Once draining starts,
// no caller can pass a stale Running check and reach hardware after kOff.
// PM transitions are serialized by IOKit. The poller uses the second gate
// so that replies can still drain while normal admission is closed.
class Gate {
    static constexpr uint32_t closed = 1u << 31;
    uint32_t word = 0;
public:
    bool enter() {
        uint32_t old = __atomic_load_n(&word, __ATOMIC_ACQUIRE);
        while (old < closed - 1u) {
            if (__atomic_compare_exchange_n(&word, &old, old + 1u, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
        }
        return false;
    }
    void leave() { __atomic_fetch_sub(&word, 1u, __ATOMIC_RELEASE); }
    void close() { __atomic_fetch_or(&word, closed, __ATOMIC_ACQ_REL); }
    void open() { __atomic_fetch_and(&word, ~closed, __ATOMIC_RELEASE); }
    bool blocked() const { return (__atomic_load_n(&word, __ATOMIC_ACQUIRE) & closed) != 0u; }
    bool idle() const { return (__atomic_load_n(&word, __ATOMIC_ACQUIRE) & ~closed) == 0u; }
};

class MethodRef {
    Gate &gate;
public:
    const bool active;
    explicit MethodRef(Gate &g) : gate(g), active(g.enter()) {}
    MethodRef(const MethodRef &) = delete;
    MethodRef &operator=(const MethodRef &) = delete;
    ~MethodRef() { if (active) gate.leave(); }
};

// Only the PM callback writes this snapshot. A disabled or tripped source
// must stay disabled even when the SPI had previously been attached.
struct WakePlan {
    bool probe = false;
    bool maskSpi = false;
    bool restoreIrq = false;
    uint32_t txHead = 0;

    void capture(bool pasStarted, bool online, bool attached, bool enabled) {
        probe = pasStarted && online;
        maskSpi = pasStarted && attached;
        restoreIrq = maskSpi && enabled;
    }
};

struct SleepState {
    enum Phase : uint32_t { Running, Draining, Parked, Offline };
    Gate calls, transport;
    uint32_t phase = Running;
    uint32_t unconfirmed = 0;
    bool pollerParked = false;

    void dmaTimedOut() { __atomic_fetch_add(&unconfirmed, 1u, __ATOMIC_RELEASE); }
    void dmaReplied() { __atomic_fetch_sub(&unconfirmed, 1u, __ATOMIC_RELEASE); }
    uint32_t pendingDma() const { return __atomic_load_n(&unconfirmed, __ATOMIC_ACQUIRE); }
    uint32_t state() const { return __atomic_load_n(&phase, __ATOMIC_ACQUIRE); }
    bool begin() {
        if (state() != Running) return false;
        calls.close();
        __atomic_store_n(&phase, Draining, __ATOMIC_RELEASE);
        return true;
    }
    // A call that timed out keeps its buffers mapped until reboot, so a late
    // DMA stays contained. It must not keep the machine awake.
    bool drained() const { return calls.idle(); }
    bool transportIdle(bool started) const {
        return transport.blocked() && transport.idle() &&
               (!started || __atomic_load_n(&pollerParked, __ATOMIC_ACQUIRE));
    }
    bool park(bool started) {
        if (state() != Draining || !drained() || !transportIdle(started)) return false;
        __atomic_store_n(&phase, Parked, __ATOMIC_RELEASE);
        return true;
    }
    // A veto keeps admission closed until PM unwinds back to kOn.
    void veto() { transport.open(); }
    void resume(bool alive) {
        if (state() == Offline || state() == Running) return;
        if (!alive) {
            __atomic_store_n(&phase, Offline, __ATOMIC_RELEASE);
            return;
        }
        transport.open();
        __atomic_store_n(&phase, Running, __ATOMIC_RELEASE);
        calls.open();
    }
};

} // namespace x1e_cdsp
