// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// WifiScanCacheNotify: host-testable policy for posting APPLE80211_M_SCAN_CACHE_UPDATED (15 / 0x0f)
// after scan completion so CoreWiFi (CWFEventTypeScanCacheUpdated) and legacy CoreWLAN clients such
// as locationd (CWScanCacheDidUpdateNotification) consume newly scanned networks.
//
// Delay rationale: after kEvScanDone (10) fires, airportd fetches each kScanResult record and
// commits it to its daemon scan cache (~1-3 ms). Waiting 50 ms ensures cachedTrimmedScanResults
// observes the committed batch and coalesces back-to-back scan completions into one notification.
#ifndef X1E_WIFI_SCAN_CACHE_NOTIFY_H
#define X1E_WIFI_SCAN_CACHE_NOTIFY_H

#include <stdbool.h>
#include <stdint.h>

#define X1E_A80211_EV_SCAN_CACHE_UPDATED 15u
#define X1E_WIFI_SCAN_CACHE_NOTIFY_DELAY_MS 50u

struct x1e_wifi_scan_cache_notify_state {
    bool pending;
    uint64_t fire_at_ms;
    uint64_t scheduled_count;
    uint64_t coalesced_count;
    uint64_t cancelled_count;
    uint64_t emitted_count;
};

static inline void x1e_wifi_scan_cache_notify_init(struct x1e_wifi_scan_cache_notify_state *st)
{
    st->pending = false;
    st->fire_at_ms = 0;
    st->scheduled_count = 0;
    st->coalesced_count = 0;
    st->cancelled_count = 0;
    st->emitted_count = 0;
}

// Decide whether to arm/re-arm the delayed APPLE80211_M_SCAN_CACHE_UPDATED notification.
// Synchronous cached reads (kScanTypeCached) never schedule a notification to avoid feedback loops.
static inline bool x1e_wifi_scan_cache_notify_on_scan_done(struct x1e_wifi_scan_cache_notify_state *st,
                                                           bool power_on,
                                                           bool is_cached_sync_read,
                                                           uint64_t now_ms,
                                                           uint32_t *out_delay_ms)
{
    if (!power_on || is_cached_sync_read)
        return false;
    if (st->pending && now_ms < st->fire_at_ms)
        st->coalesced_count++;
    else
        st->scheduled_count++;
    st->pending = true;
    st->fire_at_ms = now_ms + X1E_WIFI_SCAN_CACHE_NOTIFY_DELAY_MS;
    if (out_delay_ms)
        *out_delay_ms = X1E_WIFI_SCAN_CACHE_NOTIFY_DELAY_MS;
    return true;
}

// Cancel any pending notification when the radio powers down.
static inline bool x1e_wifi_scan_cache_notify_on_power_off(struct x1e_wifi_scan_cache_notify_state *st)
{
    if (!st->pending)
        return false;
    st->pending = false;
    st->fire_at_ms = 0;
    st->cancelled_count++;
    return true;
}

// Consume a fired timer callback; re-check power_on so a race with power-off emits nothing.
static inline bool x1e_wifi_scan_cache_notify_on_fire(struct x1e_wifi_scan_cache_notify_state *st,
                                                      bool power_on)
{
    st->pending = false;
    st->fire_at_ms = 0;
    if (!power_on)
        return false;
    st->emitted_count++;
    return true;
}

#endif
