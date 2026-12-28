// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "X1ECdspSleep.h"
extern "C" {
#include "QcomGlink.h"
}
#include <assert.h>
#include <stdio.h>
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

using x1e_cdsp::SleepState;
using x1e_cdsp::MethodRef;

template<typename Predicate>
static void waitFor(Predicate ready) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        assert(std::chrono::steady_clock::now() < end);
        std::this_thread::yield();
    }
}

static void drain(unsigned count) {
    SleepState pm;
    std::atomic<unsigned> active{0};
    std::atomic<bool> finish{false}, waiting{false}, arrived{false};
    std::vector<std::thread> clients;
    for (unsigned i = 0; i < count; ++i) {
        clients.emplace_back([&] {
            MethodRef call(pm.calls);
            assert(call.active);
            ++active;
            waitFor([&] { return finish.load(); });
        });
    }
    waitFor([&] { return active.load() == count; });
    assert(pm.begin() && !pm.begin());
    assert(pm.drained() == (count == 0));
    std::thread newClient([&] {
        assert(!pm.calls.enter());
        waiting = true;
        waitFor([&] { return pm.calls.enter(); });
        assert(pm.state() == SleepState::Running);
        arrived = true;
        pm.calls.leave();
    });
    waitFor([&] { return waiting.load(); });
    finish = true;
    for (auto &client : clients) client.join();
    assert(pm.drained());
    assert(pm.transport.enter()); // An IRQ already past its entry check.
    pm.transport.close();
    assert(!pm.transport.enter() && !pm.park(true));
    pm.transport.leave();
    assert(!pm.park(true));
    pm.pollerParked = true;
    assert(pm.park(true));
    assert(!arrived && !pm.calls.enter() && !pm.transport.enter());
    pm.resume(true);
    newClient.join();
    assert(arrived && pm.calls.idle());
}

static void timeoutAndLateReply() {
    SleepState pm;
    assert(pm.calls.enter() && pm.begin());
    assert(!pm.drained());
    pm.veto();
    assert(!pm.calls.enter() && pm.transport.enter());
    pm.transport.leave();
    pm.resume(true);
    pm.dmaTimedOut();
    pm.dmaTimedOut();
    pm.calls.leave();
    // A dead call keeps its mappings but must not block every later sleep.
    assert(pm.begin() && pm.drained() && pm.pendingDma() == 2);
    pm.transport.close();
    assert(pm.park(false));
    pm.resume(true);
    assert(pm.pendingDma() == 2);
    pm.dmaReplied();
    pm.dmaReplied();
    assert(pm.pendingDma() == 0);
}

static void closeWhileParked(bool survives) {
    SleepState pm;
    x1e_cdsp::Gate methods;
    assert(methods.enter()); // Passive NEXT2 holds a client reference only.
    assert(pm.begin() && pm.drained());
    pm.transport.close();
    assert(pm.park(false));
    methods.close();
    assert(!methods.enter() && !methods.idle());
    methods.leave();
    std::atomic<bool> queued{false}, released{false};
    std::thread close([&] {
        assert(methods.idle() && !pm.calls.enter());
        queued = true;
        waitFor([&] { return pm.state() == SleepState::Offline || pm.calls.enter(); });
        if (pm.state() == SleepState::Offline) return;
        released = true;
        pm.calls.leave();
    });
    waitFor([&] { return queued.load(); });
    assert(!released);
    pm.resume(survives);
    close.join();
    assert(released == survives);
    if (!survives) {
        assert(!pm.begin());
        pm.resume(true);
        assert(pm.state() == SleepState::Offline && !pm.calls.enter() && !pm.transport.enter());
    }
}

static void concurrentCycles() {
    SleepState pm;
    bool sleeping = false;
    std::atomic<bool> stop{false};
    std::atomic<unsigned> calls{0}, interrupts{0};
    auto worker = [&](x1e_cdsp::Gate &gate, std::atomic<unsigned> &visits) {
        while (!stop.load()) {
            MethodRef ref(gate);
            if (ref.active) {
                assert(!sleeping);
                ++visits;
            }
        }
    };
    std::thread caller([&] { worker(pm.calls, calls); });
    std::thread irq([&] { worker(pm.transport, interrupts); });
    waitFor([&] { return calls && interrupts; });
    for (unsigned i = 0; i < 2000; ++i) {
        assert(pm.begin());
        waitFor([&] { return pm.drained(); });
        pm.transport.close();
        waitFor([&] { return pm.transportIdle(false); });
        assert(pm.park(false));
        sleeping = true;
        assert(!pm.calls.enter() && !pm.transport.enter());
        sleeping = false;
        pm.resume(true);
    }
    stop = true;
    caller.join();
    irq.join();
}

static void wakePlans() {
    x1e_cdsp::WakePlan plan;
    plan.capture(false, false, false, false); // PAS=0, no MMIO at either edge.
    assert(!plan.probe && !plan.maskSpi && !plan.restoreIrq);
    plan.capture(true, true, true, true);
    assert(plan.probe && plan.maskSpi && plan.restoreIrq);
    plan.capture(true, true, true, false); // tripped / disabled
    assert(plan.probe && plan.maskSpi && !plan.restoreIrq);
    plan.capture(true, true, false, false); // polling only
    assert(plan.probe && !plan.maskSpi && !plan.restoreIrq);
}

static void readNotification() {
    uint8_t tx[64]{};
    uint32_t head = 56, tail = 56, rings = 0;
    QcomGlink link{};
    link.tx = {&head, &tail, tx, sizeof(tx)};
    link.kick_context = &rings;
    link.kick = [](void *p) { ++*static_cast<uint32_t *>(p); };
    assert(qcom_glink_request_read(&link) == QcomGlinkNotOpen && !rings);
    link.version_agreed = 1;
    assert(qcom_glink_request_read(&link) == QcomGlinkOk);
    assert(rings == 1 && tx[56] == QCOM_GLINK_READ_NOTIF && head == 0 && tail != head);
    tail = head;
    assert(qcom_glink_request_read(&link) == QcomGlinkOk);
    assert(rings == 2 && head == 8 && tail != head);
    head = 48;
    assert(qcom_glink_request_read(&link) == QcomGlinkAgain && rings == 2 && head == 48);
    link.broken = 1;
    assert(qcom_glink_request_read(&link) == QcomGlinkNotOpen && rings == 2);
}

int main() {
    drain(0);
    drain(1);
    drain(8);
    timeoutAndLateReply();
    closeWhileParked(true);
    closeWhileParked(false);
    concurrentCycles();
    wakePlans();
    readNotification();
    puts("[OK] CDSP sleep gates, veto, delayed DMA, close, failed wake, 2000 cycles, PAS=0, IRQ restore, GLINK");
}
