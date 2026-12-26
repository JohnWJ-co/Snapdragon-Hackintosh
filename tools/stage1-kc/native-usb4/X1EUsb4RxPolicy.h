// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EUsb4RxPolicy.h: Clean-room event-driven wait/spin policy for the USB4
// ThunderboltIP RX delivery thread (`x1e-usb4-pN-rx`). Eliminates idle timeout
// busy-spinning while keeping microsecond burst coalescing during active RX.
#pragma once

#include <stdint.h>

namespace x1e_usb4_rx {

static constexpr uint32_t kBurstSpinLimit  = 200u;  // 200 us burst window ONLY after real RX work
static constexpr uint32_t kPausedSleepMs   = 100u;  // safety timeout while paused/detached (event-woken)
static constexpr uint32_t kActiveIdleMs    = 250u;  // safety timeout when link up & queue empty (event-woken)
static constexpr uint32_t kDetachedIdleMs  = 1000u; // safety timeout when link down (event-woken)

struct WaitAction {
    uint32_t spinUs;         // >0: short IODelay burst spin after real packet delivery
    uint32_t sleepMs;        // >0: assert_wait_timeout duration (event-woken on rxQueue)
    uint32_t nextIdleStreak; // carried across iterations; NEVER reset on empty timeout!
};

static inline WaitAction nextWait(bool didWork,
                                  bool queueNonEmpty,
                                  bool linkActive,
                                  bool pausedOrDetached,
                                  uint32_t idleStreak)
{
    if (pausedOrDetached)
        return { 0u, kPausedSleepMs, kBurstSpinLimit };
    if (didWork || queueNonEmpty)
        return { 0u, 0u, 0u };
    if (idleStreak < kBurstSpinLimit)
        return { 1u, 0u, idleStreak + 1u };
    return { 0u, linkActive ? kActiveIdleMs : kDetachedIdleMs, kBurstSpinLimit };
}

} // namespace x1e_usb4_rx
