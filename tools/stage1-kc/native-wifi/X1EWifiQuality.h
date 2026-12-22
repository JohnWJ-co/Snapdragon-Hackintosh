// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// XNU bsd/net/if_private.h IFNET_LQM_THRESH_* buckets. RSSI cutoffs are
// estimates. A quiet, associated station with no RSSI sample is not OFF.
// Never infer ABORT from signal alone: it would forcibly close TCP sockets.
inline constexpr int x1eWifiQuality(bool enabled, bool authorized, bool stationUp, int dbm)
{
    if (!enabled || !authorized || !stationUp)
        return -2; // OFF
    if (dbm >= 0 || dbm <= -127)
        return -1; // UNKNOWN
    return dbm >= -72 ? 100 : dbm >= -82 ? 50 : 20;
}
