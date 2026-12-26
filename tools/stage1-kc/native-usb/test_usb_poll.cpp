// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
using event_t = void *;
enum {
    THREAD_WAITING = 2,
    THREAD_TIMED_OUT = 3,
    THREAD_UNINT = 1,
    THREAD_CONTINUE_NULL = 0,
    NSEC_PER_USEC = 1000
};
int rc = 2, ret = 3, slow = 0, fast = 0, block = 0, lastSleepMs = 0;
unsigned delay;
void IOSleep(int n)
{
    assert(n >= 1);
    lastSleepMs = n;
    slow++;
}
int assert_wait_timeout(event_t t, int mode, unsigned us, int unit)
{
    assert(t && mode == 1 && unit == 1000);
    delay = us;
    ++fast;
    return rc;
}
int thread_block(int arg)
{
    assert(arg == 0);
    block++;
    return ret;
}
#include "X1EUsbPoll.h"

int main()
{
    for (unsigned scenario = 0; scenario < (1u << 16); scenario++) {
        usbPoll::Window w{};
        unsigned reference = 0;
        for (unsigned k = 0; k < 8; k++) {
            bool eligible = scenario & (1u << (2 * k)), event = scenario & (2u << (2 * k));
            if (!eligible)
                reference = 0;
            else if (event)
                reference = 4;
            auto prior = fast;
            auto legacy = slow;
            w.rest(eligible, event);
            if (reference) {
                --reference;
                assert(fast == prior + 1 && slow == legacy && delay == 250u);
            } else
                assert(slow == legacy + 1 && fast == prior);
            assert(w.remaining == reference);
        }
        for (unsigned i = 0; i < 5; i++)
            w.rest(true, false);
        assert(w.remaining == 0);
    }
    usbPoll::Window w{};
    int old = slow;
    rc = 0;
    w.rest(true, true);
    assert(w.remaining == 0 && slow == old + 1);
    rc = 2;
    ret = 0;
    w.rest(true, true);
    assert(w.remaining == 0 && slow == old + 2 && lastSleepMs == 1);

    // Adaptive empty-port backoff: 50 idle polls with no connected port -> 25 ms sleep;
    // any connect or IRQ snaps immediately back to 1 ms!
    {
        usbPoll::Window idleW{};
        for (unsigned i = 0; i < usbPoll::kEmptyBackoffPolls - 1u; ++i) {
            idleW.rest(false, false, false, false);
            assert(lastSleepMs == 1);
        }
        idleW.rest(false, false, false, false);
        assert(lastSleepMs == static_cast<int>(usbPoll::kEmptySleepMs));
        // Plug-in event (hasConnectedPort=true, still idlePolls=50 < 250) snaps immediately to 1 ms!
        idleW.rest(false, false, false, true);
        assert(lastSleepMs == 1);
        // Connected device idle for 250 polls steps gently to 4 ms, snapping back to 1 ms on IRQ!
        for (unsigned i = idleW.idlePolls; i < usbPoll::kConnIdleBackoffPolls; ++i)
            idleW.rest(false, false, false, true);
        assert(lastSleepMs == static_cast<int>(usbPoll::kConnIdleSleepMs));
        idleW.rest(false, false, true, true);
        assert(lastSleepMs == 1 && idleW.idlePolls == 0);
    }
}
