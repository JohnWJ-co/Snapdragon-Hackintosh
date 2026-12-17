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
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t kMaxInput = 64;
constexpr uint32_t kPendingCap = 32;

struct PendingReport {
    uint16_t len;
    uint8_t data[kMaxInput];
};

// Mirrors SnapI2CHIDBus locking & pending-report delivery model.
struct MockHidBus {
    std::recursive_mutex &geniLock; // shared leaf gGeniBusLock across I2C1 devices
    std::mutex wlLock;              // per-bus WL_i (IOWorkLoop)
    std::mutex hidLock;             // L_hid (IOHIDDevice / DriverKit interface)

    PendingReport pending[kPendingCap] = {};
    uint32_t pendingCount = 0;
    uint32_t pendingDrops = 0;
    std::atomic<bool> stopping{false};
    std::atomic<bool> suspended{false};
    std::atomic<bool> devAlive{true};

    std::atomic<uint64_t> deliveredCount{0};
    std::atomic<uint64_t> requestOkCount{0};
    std::atomic<uint64_t> requestRejectedCount{0};
    uint64_t lastSeq = 0;
    bool checkSeq = false;
    bool reenterLedOnDeliver = false;

    explicit MockHidBus(std::recursive_mutex &sharedLeaf) : geniLock(sharedLeaf) {}

    // Called from i2c_hid_step() while holding WL_i and leaf geniLock.
    void deliverLocked(const uint8_t *report, uint32_t len)
    {
        if (!report || !len || len > kMaxInput)
            return;
        if (pendingCount < kPendingCap) {
            PendingReport &slot = pending[pendingCount++];
            slot.len = static_cast<uint16_t>(len);
            std::memcpy(slot.data, report, len);
        } else {
            pendingDrops++;
        }
    }

    // Called on WL_i AFTER releasing leaf geniLock.
    void flushPendingReports()
    {
        const uint32_t count = pendingCount;
        pendingCount = 0;
        if (!count || stopping.load(std::memory_order_acquire))
            return;
        for (uint32_t i = 0; i < count; ++i) {
            if (stopping.load(std::memory_order_acquire))
                break;
            std::lock_guard<std::mutex> hidGuard(hidLock); // WL_i -> L_hid
            if (checkSeq) {
                uint64_t seq = 0;
                assert(pending[i].len == sizeof(seq));
                std::memcpy(&seq, pending[i].data, sizeof(seq));
                assert(seq == lastSeq + 1);
                lastSeq = seq;
            }
            deliveredCount.fetch_add(1, std::memory_order_relaxed);
            if (reenterLedOnDeliver) {
                // Simulate IOHIDKeyboardFilter -> setReport() while holding L_hid.
                // Must acquire ONLY leaf geniLock, never wlLock (WL_i -> L_hid -> geniLock).
                requestUnderHidLock();
            }
        }
    }

    // Simulated poll step on WL_i.
    void pollStep(uint64_t seqStart, uint32_t batch)
    {
        std::lock_guard<std::mutex> wlGuard(wlLock);
        if (stopping.load(std::memory_order_acquire) ||
            suspended.load(std::memory_order_acquire))
            return;
        {
            std::lock_guard<std::recursive_mutex> busGuard(geniLock); // WL_i -> geniLock
            for (uint32_t i = 0; i < batch; ++i) {
                uint64_t s = seqStart + i;
                deliverLocked(reinterpret_cast<const uint8_t *>(&s), sizeof(s));
            }
        }
        flushPendingReports();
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
        pendingCount = 0;
    }

    void postWake()
    {
        std::lock_guard<std::mutex> wlGuard(wlLock);
        std::lock_guard<std::recursive_mutex> busGuard(geniLock);
        suspended.store(false, std::memory_order_release);
    }

    void stopBus()
    {
        stopping.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> wlGuard(wlLock);
        std::lock_guard<std::recursive_mutex> busGuard(geniLock);
        pendingCount = 0;
        devAlive.store(false, std::memory_order_relaxed);
    }
};

void testFifoAndOverflow()
{
    std::recursive_mutex sharedLeaf;
    MockHidBus bus(sharedLeaf);
    bus.checkSeq = true;

    // Queue 40 reports in one burst -> first 32 kept in strict FIFO, 8 dropped.
    bus.pollStep(1, 40);
    assert(bus.deliveredCount.load() == kPendingCap);
    assert(bus.pendingDrops == 8);
    assert(bus.lastSeq == kPendingCap);

    // Invalid lengths ignored cleanly.
    {
        std::lock_guard<std::recursive_mutex> g(sharedLeaf);
        uint8_t dummy[kMaxInput + 4] = {};
        bus.deliverLocked(nullptr, 8);
        bus.deliverLocked(dummy, 0);
        bus.deliverLocked(dummy, kMaxInput + 1);
    }
    assert(bus.pendingCount == 0);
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
            keyboard.pollStep(i, 1);
    });
    std::thread tTpPoll([&] {
        for (uint64_t i = 1; i <= kIters; ++i)
            touchpad.pollStep(i, 1);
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
        uint64_t seq = 1;
        while (!done.load(std::memory_order_acquire))
            bus.pollStep(seq++, 1);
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
    testSharedBusConcurrencyAndAbbaFree();
    testSleepAndStopBarriers();
    std::printf("test_hid_lock_order: PASS\n");
    return 0;
}
