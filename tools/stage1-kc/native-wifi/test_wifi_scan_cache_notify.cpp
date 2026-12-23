// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "WifiScanCacheNotify.h"

#include <cassert>
#include <cstdio>

static void testConstants()
{
    static_assert(X1E_A80211_EV_SCAN_CACHE_UPDATED == 15u, "APPLE80211_M_SCAN_CACHE_UPDATED is 0x0f");
    static_assert(X1E_WIFI_SCAN_CACHE_NOTIFY_DELAY_MS == 50u, "50 ms coalesce delay");
}

static void testNormalScanSchedulesAndFires()
{
    x1e_wifi_scan_cache_notify_state st{};
    x1e_wifi_scan_cache_notify_init(&st);

    uint32_t delay = 0;
    assert(x1e_wifi_scan_cache_notify_on_scan_done(&st, true, false, 1000, &delay));
    assert(delay == 50u);
    assert(st.pending);
    assert(st.fire_at_ms == 1050);
    assert(st.scheduled_count == 1);
    assert(st.coalesced_count == 0);

    assert(x1e_wifi_scan_cache_notify_on_fire(&st, true));
    assert(!st.pending);
    assert(st.emitted_count == 1);
}

static void testBackToBackScansCoalesce()
{
    x1e_wifi_scan_cache_notify_state st{};
    x1e_wifi_scan_cache_notify_init(&st);

    uint32_t delay = 0;
    assert(x1e_wifi_scan_cache_notify_on_scan_done(&st, true, false, 2000, &delay));
    assert(st.scheduled_count == 1);
    assert(st.coalesced_count == 0);

    assert(x1e_wifi_scan_cache_notify_on_scan_done(&st, true, false, 2020, &delay));
    assert(delay == 50u);
    assert(st.scheduled_count == 1);
    assert(st.coalesced_count == 1);
    assert(st.fire_at_ms == 2070);

    assert(x1e_wifi_scan_cache_notify_on_fire(&st, true));
    assert(st.emitted_count == 1);
    assert(!st.pending);

    // After firing, a later scan starts a fresh schedule.
    assert(x1e_wifi_scan_cache_notify_on_scan_done(&st, true, false, 2100, &delay));
    assert(st.scheduled_count == 2);
    assert(st.coalesced_count == 1);
}

static void testCachedSyncReadNeverSchedules()
{
    x1e_wifi_scan_cache_notify_state st{};
    x1e_wifi_scan_cache_notify_init(&st);

    uint32_t delay = 999;
    assert(!x1e_wifi_scan_cache_notify_on_scan_done(&st, true, true, 3000, &delay));
    assert(delay == 999);
    assert(!st.pending);
    assert(st.scheduled_count == 0);
}

static void testPowerOffCancelsAndSuppressesRace()
{
    x1e_wifi_scan_cache_notify_state st{};
    x1e_wifi_scan_cache_notify_init(&st);

    uint32_t delay = 0;
    // Power off ignores scan done.
    assert(!x1e_wifi_scan_cache_notify_on_scan_done(&st, false, false, 4000, &delay));
    assert(!x1e_wifi_scan_cache_notify_on_power_off(&st));
    assert(st.cancelled_count == 0);

    // Pending notification cancelled on power off.
    assert(x1e_wifi_scan_cache_notify_on_scan_done(&st, true, false, 4100, &delay));
    assert(x1e_wifi_scan_cache_notify_on_power_off(&st));
    assert(!st.pending);
    assert(st.cancelled_count == 1);
    assert(!x1e_wifi_scan_cache_notify_on_power_off(&st));
    assert(st.cancelled_count == 1);

    // Callback racing with power off suppresses emit.
    assert(x1e_wifi_scan_cache_notify_on_scan_done(&st, true, false, 4200, &delay));
    assert(!x1e_wifi_scan_cache_notify_on_fire(&st, false));
    assert(!st.pending);
    assert(st.emitted_count == 0);
}

int main()
{
    testConstants();
    testNormalScanSchedulesAndFires();
    testBackToBackScansCoalesce();
    testCachedSyncReadNeverSchedules();
    testPowerOffCancelsAndSuppressesRace();
    std::printf("test_wifi_scan_cache_notify: ALL_PASSED\n");
    return 0;
}
