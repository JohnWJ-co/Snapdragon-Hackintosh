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

// Keeps the polling threads away from the registers while their power domain is down. A thread holds the door for one pass at a
// time; it must not enter again before it has left.
struct MmioDoor {
    uint32_t shut = 0;
    uint32_t inside = 0;

    bool enter()
    {
        // Sequentially consistent on both sides: either shutFor() sees this thread inside, or this thread sees the door shut.
        __atomic_add_fetch(&inside, 1u, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&shut, __ATOMIC_SEQ_CST)) return true;
        leave();
        return false;
    }
    void leave() { __atomic_sub_fetch(&inside, 1u, __ATOMIC_SEQ_CST); }

    // Calls wait() up to `tries` times for the threads to leave. false: one stayed inside, and the door is open again.
    template <typename Wait>
    bool shutFor(unsigned tries, Wait wait)
    {
        __atomic_store_n(&shut, 1u, __ATOMIC_SEQ_CST);
        for (unsigned i = 0;; ++i) {
            if (!__atomic_load_n(&inside, __ATOMIC_SEQ_CST)) return true;
            if (i == tries) break;
            wait();
        }
        open();
        return false;
    }
    void open() { __atomic_store_n(&shut, 0u, __ATOMIC_SEQ_CST); }
};

// Whether a controller has to stay powered: it still runs, or something is plugged into it.
static constexpr bool keepsPower(uint32_t usbcmd, const uint32_t *portsc, unsigned ports)
{
    if (usbcmd & 1u) return true;
    for (unsigned i = 0; i < ports; ++i)
        if (portsc[i] & 1u) return true;   // PORTSC.CCS
    return false;
}

} // namespace X1EUsbSleep
