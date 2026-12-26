// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for X1EUsb4RxPolicy.h
#include "X1EUsb4RxPolicy.h"

#include <cassert>
#include <cstdio>

using namespace x1e_usb4_rx;

int main()
{
    // 1. Cold/idle start (idleStreak = kBurstSpinLimit) sleeps immediately with ZERO busy-spin.
    {
        auto a = nextWait(false, false, false, false, kBurstSpinLimit);
        assert(a.spinUs == 0u && a.sleepMs == kDetachedIdleMs && a.nextIdleStreak == kBurstSpinLimit);

        // After a timeout wakeup with empty queue, nextIdleStreak stays at kBurstSpinLimit -> ZERO spin!
        auto b = nextWait(false, false, true, false, a.nextIdleStreak);
        assert(b.spinUs == 0u && b.sleepMs == kActiveIdleMs && b.nextIdleStreak == kBurstSpinLimit);
    }

    // 2. Paused or missing usb4Net sleeps 100 ms (not 1 ms!) and preserves zero-spin state.
    {
        auto a = nextWait(false, false, true, true, 0u);
        assert(a.spinUs == 0u && a.sleepMs == kPausedSleepMs && a.nextIdleStreak == kBurstSpinLimit);
    }

    // 3. Delivering real frames resets burst window and spins kBurstSpinLimit us for back-to-back packets.
    {
        auto a = nextWait(true, false, true, false, kBurstSpinLimit);
        assert(a.spinUs == 0u && a.sleepMs == 0u && a.nextIdleStreak == 0u);

        uint32_t streak = a.nextIdleStreak;
        for (uint32_t i = 0; i < kBurstSpinLimit; ++i) {
            auto s = nextWait(false, false, true, false, streak);
            assert(s.spinUs == 1u && s.sleepMs == 0u && s.nextIdleStreak == i + 1u);
            streak = s.nextIdleStreak;
        }
        // Once burst window expires, enters long event-driven sleep.
        auto done = nextWait(false, false, true, false, streak);
        assert(done.spinUs == 0u && done.sleepMs == kActiveIdleMs && done.nextIdleStreak == kBurstSpinLimit);
    }

    // 4. Non-empty queue wakes immediately without spinning or sleeping.
    {
        auto a = nextWait(false, true, true, false, kBurstSpinLimit);
        assert(a.spinUs == 0u && a.sleepMs == 0u && a.nextIdleStreak == 0u);
    }

    std::printf("test_usb4_rx_policy: ALL PASSED\n");
    return 0;
}
