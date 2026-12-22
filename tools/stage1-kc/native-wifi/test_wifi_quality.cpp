// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "X1EWifiQuality.h"
#include <cassert>
#include <cstdio>

int main()
{
    unsigned count = 0;
    for (unsigned flags = 0; flags < 8; ++flags) {
        for (int dbm = -128; dbm < 128; ++dbm) {
            int metric = x1eWifiQuality(flags & 1, flags & 2, flags & 4, dbm);
            if (flags != 7)
                assert(metric == -2);
            else if (dbm <= -127 || dbm >= 0)
                assert(metric == -1);
            else {
                assert(metric == 20 || metric == 50 || metric == 100);
                assert(metric >= x1eWifiQuality(true, true, true, dbm - 1));
            }
            ++count;
        }
    }
    assert(x1eWifiQuality(true, true, true, -72) == 100);
    assert(x1eWifiQuality(true, true, true, -73) == 50);
    assert(x1eWifiQuality(true, true, true, -82) == 50);
    assert(x1eWifiQuality(true, true, true, -83) == 20);
    printf("PASS %u link state and signal combinations, plus RSSI boundaries\n", count);
}
