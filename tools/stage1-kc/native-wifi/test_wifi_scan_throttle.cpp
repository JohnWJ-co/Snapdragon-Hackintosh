// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "WifiScanThrottle.h"
#include "WifiScanPolicy.h"
#include <cassert>
#include <cstdio>

// Auto-join as airportd runs it: every 20 s two known channels, then the other 51. Returns the longest gap between probes on the air.
static uint64_t autoJoin(bool peer, bool data, uint64_t &fullGap)
{
    X1EWifiScanTimes last = {};
    uint64_t probe = 0, full = 0, probeGap = 0;
    fullGap = 0;
    for (uint64_t now = 1000; now < 1000000; now += 20000) {
        if (!x1eWifiScanThrottled(last, 2, peer, data, now)) {
            x1eWifiScanMark(last, 2, now);
            if (probe && now - probe > probeGap)
                probeGap = now - probe;
            probe = now;
        }
        if (!x1eWifiScanThrottled(last, 51, peer, data, now + 500)) {
            x1eWifiScanMark(last, 51, now + 500);
            if (full && now - full > fullGap)
                fullGap = now - full;
            full = now;
        }
    }
    assert(probe && full);
    return probeGap;
}
int main()
{
    uint64_t full = 0;
    for (int state = 0; state < 4; ++state) {
        const bool peer = state & 1, data = state & 2;
        assert(autoJoin(peer, data, full) == 20000); // a lost network is looked for at every attempt
        assert(data ? full == 120000 : full <= SHENG_WIFI_HELD_MS);
    }
    X1EWifiScanTimes last = {};
    assert(!x1eWifiScanThrottled(last, 0, true, true, 5));
    x1eWifiScanMark(last, 0, 1000); // no channel named: every channel
    assert(x1eWifiScanThrottled(last, 0, false, false, 25999) && !x1eWifiScanThrottled(last, 0, false, false, 26000));
    assert(x1eWifiScanThrottled(last, 5, true, false, 45999) && !x1eWifiScanThrottled(last, 4, true, true, 1001));
    x1eWifiScanMark(last, 1, 2000);
    assert(x1eWifiScanThrottled(last, 1, false, true, 16999) && !x1eWifiScanThrottled(last, 1, false, true, 17000));
    assert(!x1eWifiScanThrottled(last, 1, true, false, 2001) && !x1eWifiScanThrottled(last, 1, true, true, 1999));
    uint64_t joined = 0;
    assert(!x1eWifiScanYields(joined, false, false, 1000) && !x1eWifiScanYields(joined, true, true, 1000) && joined == 0);
    assert(x1eWifiScanYields(joined, false, true, 1000) && joined == 1000);
    assert(x1eWifiScanYields(joined, false, true, 120999) && !x1eWifiScanYields(joined, false, true, 121000));
    joined = 121000; // it went on the air
    assert(x1eWifiScanYields(joined, false, true, 121001) && !x1eWifiScanYields(joined, true, true, 121001));
    assert(!x1eWifiScanYields(joined, false, false, 121001));
    puts("PASS scan throttle: probes, complete scans, held-network age, a search while joined");
}
