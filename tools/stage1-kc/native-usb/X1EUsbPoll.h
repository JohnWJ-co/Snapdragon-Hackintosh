// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// These DWC3 hosts deliver interrupts by polling. Four short 250 us sleeps
// after a confirmed IR1 completion keep the receive queue replenished.
// Active or recently busy controllers keep the 1 ms cadence; completely idle
// controllers back off cleanly (25 ms when no device is connected, 4 ms when
// a connected device has had zero IRQs for >= 250 ms) and snap back to 1 ms
// on the first connect-status change or xHCI interrupt.
namespace usbPoll
{
constexpr unsigned kActiveUs             = 250u;
constexpr unsigned kEmptyBackoffPolls    = 50u;
constexpr unsigned kEmptySleepMs         = 25u;
constexpr unsigned kConnIdleBackoffPolls = 250u;
constexpr unsigned kConnIdleSleepMs      = 4u;
constexpr unsigned kDoorShutMs           = 20u; // system sleep: the registers are out of reach, only watch for wake

struct Window {
    unsigned remaining = 0;
    unsigned idlePolls = 0;

    void rest(bool eligible, bool deliveredPendingIo,
              bool anyIrqFired = true, bool hasConnectedPort = true)
    {
        if (anyIrqFired || deliveredPendingIo)
            idlePolls = 0;
        else if (idlePolls < kConnIdleBackoffPolls)
            ++idlePolls;

        if (eligible) {
            if (deliveredPendingIo)
                remaining = 4;
            if (remaining) {
                --remaining;
                // Private event, no lock held. Do not busy-wait.
                if (assert_wait_timeout(static_cast<event_t>(this), THREAD_UNINT, kActiveUs, NSEC_PER_USEC) ==
                        THREAD_WAITING &&
                    thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT)
                    return;
            }
        }
        remaining = 0;
        if (!hasConnectedPort && idlePolls >= kEmptyBackoffPolls) {
            IOSleep(kEmptySleepMs);
        } else if (hasConnectedPort && idlePolls >= kConnIdleBackoffPolls) {
            IOSleep(kConnIdleSleepMs);
        } else {
            IOSleep(1);
        }
    }
};
} // namespace usbPoll
