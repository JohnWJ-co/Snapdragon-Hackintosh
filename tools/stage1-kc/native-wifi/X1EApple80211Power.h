// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EApple80211Power: host-testable Apple80211 kPower (type 19) idempotency
// classifier for X1EApple80211.cpp.
//
// On Clamshell Sleep user wake, airportd issues SIOCSA80211 kPower=1 while the
// WCN7850 radio is already powered on (gPower == true && raw.state != NW_STA_OFF).
// Forwarding a redundant kPower=1 into nw_wifi_power(1) unconditionally calls
// clear_connection(NW_STA_IDLE) and sends NW_CONTROL_POWER_REQUEST(1) to
// wpa_supplicant (DISCONNECT + REMOVE_NETWORK all), tearing down healthy links
// and colliding with MHI recovery after sleep.
#ifndef X1E_APPLE80211_POWER_H
#define X1E_APPLE80211_POWER_H

#include <stdbool.h>

enum x1e_a80211_power_action {
    X1E_POWER_NOOP_ALREADY_ON  = 0, // already enabled in framework & driver: skip nw_wifi_power(1)
    X1E_POWER_NOOP_ALREADY_OFF = 1, // already disabled in framework & driver: skip nw_wifi_power(0)
    X1E_POWER_TURN_ON          = 2, // off -> on transition, or retry after failed enable (NW_STA_OFF)
    X1E_POWER_TURN_OFF         = 3, // on -> off transition, or finish turning off active driver
};

static inline enum x1e_a80211_power_action
x1e_a80211_classify_power_set(bool want_on, bool current_power, bool driver_is_off)
{
    if (want_on)
        return (current_power && !driver_is_off) ? X1E_POWER_NOOP_ALREADY_ON : X1E_POWER_TURN_ON;
    return (!current_power && driver_is_off) ? X1E_POWER_NOOP_ALREADY_OFF : X1E_POWER_TURN_OFF;
}

#endif
