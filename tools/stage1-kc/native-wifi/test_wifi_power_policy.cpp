// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for X1EApple80211Power kPower idempotency classification.
#include "X1EApple80211Power.h"

#include <cassert>
#include <cstdio>

static void testPowerIdempotencyMatrix()
{
    // Clamshell Sleep wake: radio is already on in both framework & driver -> must NOT call nw_wifi_power(1).
    assert(x1e_a80211_classify_power_set(true, true, false) == X1E_POWER_NOOP_ALREADY_ON);

    // Genuine OFF -> ON transition (user toggle or airportd off/on cycle).
    assert(x1e_a80211_classify_power_set(true, false, true) == X1E_POWER_TURN_ON);
    assert(x1e_a80211_classify_power_set(true, false, false) == X1E_POWER_TURN_ON);

    // Retry when framework believes radio is on, but a previous enable failed and left driver in NW_STA_OFF.
    assert(x1e_a80211_classify_power_set(true, true, true) == X1E_POWER_TURN_ON);

    // Redundant OFF when already off in both framework and driver.
    assert(x1e_a80211_classify_power_set(false, false, true) == X1E_POWER_NOOP_ALREADY_OFF);

    // Genuine ON -> OFF transition (or finish shutting down active driver).
    assert(x1e_a80211_classify_power_set(false, true, false) == X1E_POWER_TURN_OFF);
    assert(x1e_a80211_classify_power_set(false, true, true) == X1E_POWER_TURN_OFF);
    assert(x1e_a80211_classify_power_set(false, false, false) == X1E_POWER_TURN_OFF);
}

int main()
{
    testPowerIdempotencyMatrix();
    std::printf("test_wifi_power_policy: PASS\n");
    return 0;
}
