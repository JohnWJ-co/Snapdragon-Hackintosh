// SPDX-License-Identifier: BSD-2-Clause-Patent
// How often a scan may take the radio from AWDL while no network is joined. X1EApple80211.cpp answers the others from the held
// networks. Host test: test_wifi_scan_throttle.cpp.
// - A scan of a few channels is the system looking for a network it knows (auto-join, about every 20 s): it takes well under a
//   second and is what brings Wi-Fi back after a loss, so it goes on the air. Only during AWDL data it waits its turn.
// - Held networks are handed out for SHENG_WIFI_HELD_MS after they were last heard. Longer pauses than that between complete
//   scans would show the system an empty list, except while AWDL data is moving, where the known channels are still scanned.
#ifndef X1E_WIFI_SCAN_THROTTLE_H
#define X1E_WIFI_SCAN_THROTTLE_H
#include <stdint.h>

// - While a network is joined the system still scans every channel now and then, for 7 to 9 s, in which AWDL finds nobody and nobody
//   finds it. During a search or a transfer such a scan is answered from the held networks, for X1E_WIFI_SCAN_YIELD_MS at most.
#define X1E_WIFI_PROBE_CHANNELS 4u
#define X1E_WIFI_SCAN_YIELD_MS 120000u
struct X1EWifiScanTimes {
    uint64_t probeMs, fullMs; // last scan on the air of its kind, 0 = none
};
static inline bool x1eWifiScanIsProbe(uint32_t channels)
{
    return channels != 0 && channels <= X1E_WIFI_PROBE_CHANNELS;
}
static inline uint64_t x1eWifiScanPauseMs(bool probe, bool peer, bool data)
{
    if (probe)
        return data ? 15000 : 0;
    return data ? 120000 : peer ? 45000 : 25000;
}
static inline bool x1eWifiScanThrottled(const X1EWifiScanTimes &last, uint32_t channels, bool peer, bool data, uint64_t nowMs)
{
    const bool probe = x1eWifiScanIsProbe(channels);
    const uint64_t at = probe ? last.probeMs : last.fullMs;
    return at != 0 && nowMs >= at && nowMs - at < x1eWifiScanPauseMs(probe, peer, data);
}
// lastMs: when a scan was last on the air while joined; 0 = none yet, the time then runs from the first one that yields.
static inline bool x1eWifiScanYields(uint64_t &lastMs, bool named, bool busy, uint64_t nowMs)
{
    if (named || !busy)
        return false;
    if (lastMs == 0 || lastMs > nowMs)
        lastMs = nowMs;
    return nowMs - lastMs < X1E_WIFI_SCAN_YIELD_MS;
}
static inline void x1eWifiScanMark(X1EWifiScanTimes &last, uint32_t channels, uint64_t nowMs)
{
    (x1eWifiScanIsProbe(channels) ? last.probeMs : last.fullMs) = nowMs;
}
#endif
