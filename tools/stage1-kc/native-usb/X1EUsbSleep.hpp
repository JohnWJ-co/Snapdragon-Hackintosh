// SPDX-License-Identifier: MIT
// When the U3 guardian may start waking a root port.
//
// Awake, the guardian returns a root port that reads U3 to U0 within one pass. Across system sleep that is wrong twice: xHCI
// wants every enabled port in U3 before Run/Stop is cleared, and at wake AppleUSBHostPort resumes the ports itself. So it keeps
// away from the start of system sleep until a controller has run again for kWakeHoldPasses, then takes over as a fallback.
#pragma once

#include <stdint.h>

namespace X1EUsbSleep {

static constexpr uint32_t kGuardianPassMs = 5u;
static constexpr uint32_t kWakeHoldPasses = 1000u / kGuardianPassMs;

struct Gate {
    uint32_t hold = 0;

    // Call once per guardian pass and controller. running is USBCMD.Run/Stop.
    bool allow(bool systemSleeping, bool running)
    {
        if (systemSleeping) {
            hold = kWakeHoldPasses;
            return false;
        }
        if (!running) return false;   // the hold counts running time only
        if (hold) {
            --hold;
            return false;
        }
        return true;
    }
};

// A USBCMD write that starts (+1) or stops (-1) the controller, 0 for one that does neither.
static constexpr int runEdge(uint32_t before, uint32_t after)
{
    return int(after & 1u) - int(before & 1u);
}

} // namespace X1EUsbSleep
