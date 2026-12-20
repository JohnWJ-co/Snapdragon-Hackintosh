// SPDX-License-Identifier: MIT
// Host unit test for SnapI2CHIDBus acyclic lock order:
//   WL_i (per-bus work loop) -> L_hid (IOHIDDevice / DriverKit) -> gGeniBusLock (leaf).
// Verifies:
//   1. FIFO report buffering & overflow drop counting under gGeniBusLock.
//   2. Concurrent polling (WL_i) + external setReport() (L_hid -> gGeniBusLock)
//      + re-entrant Caps Lock LED setReport() from inside handleReport() never deadlock
//      and produce zero lock-order inversions under TSan / ASan / UBSan.
//   3. Teardown / suspend barriers (fStopping / fSystemSuspended) safely reject requests
//      and drain in-flight transfers before fDev destruction.
//   4. Reentry and simultaneous wake/IRQ producers share a single FIFO consumer.
#include "SnapI2CHID/ReportQueue.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace {

constexpr uint32_t kPendingCap = SnapHIDReportQueue::kCapacity;

// Mirrors SnapI2CHIDBus locking & pending-report delivery model.
struct MockHidBus {
    std::recursive_mutex &geniLock; // shared leaf gGeniBusLock across I2C1 devices
    std::mutex wlLock;              // per-bus WL_i (IOWorkLoop)
    std::mutex hidLock;             // L_hid (IOHIDDevice / DriverKit interface)

    SnapHIDReportQueue pending{};
    uint64_t generated = 0;          // global enqueue order under geniLock
    std::atomic<bool> stopping{false};
    std::atomic<bool> suspended{false};
    std::atomic<bool> devAlive{true};

    std::atomic<uint64_t> deliveredCount{0};
    std::atomic<uint64_t> requestOkCount{0};
    std::atomic<uint64_t> requestRejectedCount{0};
    uint64_t lastSeq = 0;
    bool checkSeq = false;
    bool reenterLedOnDeliver = false;
    bool reenterStepOnDeliver = false;

    explicit MockHidBus(std::recursive_mutex &sharedLeaf) : geniLock(sharedLeaf) {}

    // The caller won beginFlush() under geniLock.
    void flushPendingReports()
    {
        SnapHIDReportQueue::Report report;
        for (;;) {
            {
                std::lock_guard<std::recursive_mutex> busGuard(geniLock);
                if (!pending.next(report, stopping.load(std::memory_order_acquire)))
                    return;
            }
            if (reenterStepOnDeliver) {
                reenterStepOnDeliver = false;
                transportStep(1);
            }
            std::lock_guard<std::mutex> hidGuard(hidLock); // WL_i -> L_hid
            if (checkSeq) {
                uint64_t pair[2];
                assert(report.len == sizeof(pair));
                std::memcpy(pair, report.data, sizeof(pair));
                assert(pair[0] == lastSeq + 1 && pair[1] == ~pair[0]);
                lastSeq = pair[0];
            }
            deliveredCount.fetch_add(1, std::memory_order_relaxed);
            if (reenterLedOnDeliver) {
                // Simulate IOHIDKeyboardFilter -> setReport() while holding L_hid.
                // Must acquire ONLY leaf geniLock, never wlLock (WL_i -> L_hid -> geniLock).
                requestUnderHidLock();
            }
        }
    }

    void transportStep(uint32_t batch)
    {
        bool flush;
        {
            std::lock_guard<std::recursive_mutex> busGuard(geniLock);
            if (stopping.load(std::memory_order_acquire) || suspended.load(std::memory_order_acquire))
                return;
            for (uint32_t i = 0; i < batch; ++i) {
                ++generated;
                const uint64_t pair[] = {generated, ~generated};
                pending.enqueue(reinterpret_cast<const uint8_t *>(pair), sizeof(pair));
            }
            flush = pending.beginFlush();
        }
        if (flush)
            flushPendingReports();
    }

    void pollStep(uint32_t batch)
    {
        std::lock_guard<std::mutex> wlGuard(wlLock);
        transportStep(batch);
    }

    // Direct leaf-lock request path (no fGate->runAction()).
    bool requestUnderHidLock()
    {
        if (stopping.load(std::memory_order_acquire) ||
            suspended.load(std::memory_order_acquire)) {
            requestRejectedCount.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::lock_guard<std::recursive_mutex> busGuard(geniLock); // L_hid -> geniLock
        if (stopping.load(std::memory_order_acquire) ||
            suspended.load(std::memory_order_acquire) ||
            !devAlive.load(std::memory_order_relaxed)) {
            requestRejectedCount.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        requestOkCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // External caller (e.g. WindowServer -> AppleUserHIDDrivers -> setReport()).
    bool externalSetReport()
    {
        std::lock_guard<std::mutex> hidGuard(hidLock); // L_hid
        return requestUnderHidLock();                  // L_hid -> geniLock
    }

    void preSleep()
    {
        std::lock_guard<std::mutex> wlGuard(wlLock);
        suspended.store(true, std::memory_order_release);
        std::lock_guard<std::recursive_mutex> busGuard(geniLock);
        pending.count = 0;
    }

    void postWake(uint32_t batch = 0)
    {
        std::lock_guard<std::mutex> wlGuard(wlLock);
        suspended.store(false, std::memory_order_release);
        transportStep(batch);
    }

    void stopBus()
    {
        stopping.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> wlGuard(wlLock);
        std::lock_guard<std::recursive_mutex> busGuard(geniLock);
        pending.count = 0;
        devAlive.store(false, std::memory_order_relaxed);
    }
};

void testFifoAndOverflow()
{
    std::recursive_mutex sharedLeaf;
    MockHidBus bus(sharedLeaf);
    bus.checkSeq = true;

    // Queue 40 reports in one burst -> first 32 kept in strict FIFO, 8 dropped.
    bus.pollStep(40);
    assert(bus.deliveredCount.load() == kPendingCap);
    assert(bus.pending.drops == 8);
    assert(bus.lastSeq == kPendingCap);

    // Invalid lengths ignored cleanly.
    {
        std::lock_guard<std::recursive_mutex> g(sharedLeaf);
        uint8_t dummy[I2C_HID_MAX_INPUT + 1] = {};
        bus.pending.enqueue(nullptr, 8);
        bus.pending.enqueue(dummy, 0);
        bus.pending.enqueue(dummy, sizeof(dummy));
    }
    assert(bus.pending.count == 0);
}

void testReentrantFlush()
{
    std::recursive_mutex sharedLeaf;
    MockHidBus bus(sharedLeaf);
    bus.checkSeq = true;
    // Reuse slot 0 while its first report is still being dispatched. The
    // original owner must deliver the new report last, with no later poll.
    bus.reenterStepOnDeliver = true;
    bus.pollStep(kPendingCap);
    assert(bus.lastSeq == kPendingCap + 1);
    assert(bus.pending.drops == 0 && !bus.pending.count && !bus.pending.flushing);
}

void testSleepDuringFlush()
{
    std::recursive_mutex sharedLeaf;
    MockHidBus bus(sharedLeaf);
    bus.checkSeq = true;
    // Pause the owner after beginFlush. Sleep discards the old payload,
    // but the wake callback must leave delivery to the existing owner.
    {
        std::lock_guard<std::recursive_mutex> g(sharedLeaf);
        const uint8_t stale = 0;
        bus.pending.enqueue(&stale, sizeof(stale));
        const bool claimed = bus.pending.beginFlush();
        assert(claimed);
    }
    bus.preSleep();
    bus.postWake(1);
    assert(bus.deliveredCount.load() == 0);
    bus.flushPendingReports();
    assert(bus.lastSeq == 1 && !bus.pending.count && !bus.pending.flushing);
}

void testConcurrentWakeAndIrq()
{
    std::recursive_mutex sharedLeaf;
    MockHidBus bus(sharedLeaf);
    bus.checkSeq = true;
    bus.reenterLedOnDeliver = true;
    constexpr uint32_t rounds = 20000;
    constexpr uint32_t batch = kPendingCap / 2;
    std::atomic<uint32_t> start{0}, done{0};

    // Deliberately bypass WL_i on the IRQ side to stress the queue even if
    // the work loop normally serializes these callbacks. Bound each pair of
    // bursts to capacity so no gap can be explained by overflow or sleep.
    std::thread irq([&] {
        for (uint32_t i = 1; i <= rounds; ++i) {
            while (start.load() != i || bus.suspended.load())
                std::this_thread::yield();
            bus.transportStep(batch);
            done.store(i);
        }
    });
    for (uint32_t i = 1; i <= rounds; ++i) {
        bus.preSleep();
        start.store(i);
        bus.postWake(batch);
        while (done.load() != i)
            std::this_thread::yield();
        assert(!bus.pending.count && !bus.pending.flushing);
    }
    irq.join();
    assert(bus.pending.drops == 0);
    assert(bus.lastSeq == rounds * 2 * batch);
    assert(bus.deliveredCount.load() == bus.lastSeq);
    assert(bus.requestOkCount.load() == bus.lastSeq);
}

void testSharedBusConcurrencyAndAbbaFree()
{
    std::recursive_mutex sharedI2c1Leaf;
    MockHidBus keyboard(sharedI2c1Leaf);
    MockHidBus touchpad(sharedI2c1Leaf);
    keyboard.checkSeq = true;
    keyboard.reenterLedOnDeliver = true;
    touchpad.checkSeq = true;

    constexpr uint64_t kIters = 2000;

    std::thread tKbdPoll([&] {
        for (uint64_t i = 1; i <= kIters; ++i)
            keyboard.pollStep(1);
    });
    std::thread tTpPoll([&] {
        for (uint64_t i = 1; i <= kIters; ++i)
            touchpad.pollStep(1);
    });
    std::thread tCapsLed([&] {
        for (uint64_t i = 0; i < kIters * 2; ++i)
            (void)keyboard.externalSetReport();
    });
    std::thread tTpFeature([&] {
        for (uint64_t i = 0; i < kIters; ++i)
            (void)touchpad.externalSetReport();
    });

    tKbdPoll.join();
    tTpPoll.join();
    tCapsLed.join();
    tTpFeature.join();

    assert(keyboard.deliveredCount.load() == kIters);
    assert(touchpad.deliveredCount.load() == kIters);
    assert(keyboard.requestOkCount.load() == kIters * 3);
    assert(touchpad.requestOkCount.load() == kIters);
}

void testSleepAndStopBarriers()
{
    std::recursive_mutex sharedLeaf;
    MockHidBus bus(sharedLeaf);
    std::atomic<bool> done{false};

    std::thread tReq([&] {
        while (!done.load(std::memory_order_acquire))
            (void)bus.externalSetReport();
    });
    std::thread tPoll([&] {
        while (!done.load(std::memory_order_acquire))
            bus.pollStep(1);
    });

    for (int i = 0; i < 50; ++i) {
        bus.preSleep();
        assert(!bus.externalSetReport());
        bus.postWake();
    }
    bus.stopBus();
    assert(!bus.externalSetReport());
    done.store(true, std::memory_order_release);
    tReq.join();
    tPoll.join();
    assert(bus.requestRejectedCount.load() > 0);
}

} // namespace

int main()
{
    testFifoAndOverflow();
    testReentrantFlush();
    testSleepDuringFlush();
    testConcurrentWakeAndIrq();
    testSharedBusConcurrencyAndAbbaFree();
    testSleepAndStopBarriers();
    std::printf("test_hid_lock_order: PASS\n");
    return 0;
}
