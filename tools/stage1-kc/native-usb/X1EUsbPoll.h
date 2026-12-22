// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// These DWC3 hosts deliver interrupts by polling. Four short sleeps
// after a confirmed IR1 completion keep the receive queue replenished.
// Idle, unconfigured, or stopping controllers keep the 1 ms cadence.
namespace usbPoll
{
constexpr unsigned kActiveUs = 250u;
struct Window {
    unsigned remaining = 0;
    void rest(bool eligible, bool deliveredPendingIo)
    {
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
        IOSleep(1);
    }
};
} // namespace usbPoll
