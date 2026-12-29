// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EWifiIoctlPolicy.h: Pure host-testable Apple80211 IOCTL policy shared by
// X1EEthernet.cpp (IOUserClient request length resolution) and X1EApple80211.cpp
// (macOS 26C62 IPConfiguration ConnectionID / protocol cleanup tracking, explicit
// SET IOCTL allowlist, and rate-limited EOPNOTSUPP rejection for unknown SETs).
#pragma once

#include <stdint.h>
#include <string.h>

namespace x1e_wifi_ioctl {

// Monotonic session ID tracker for Apple80211 IOCTL 563 (CONNECTION_ID) and
// IOCTL 560 (PROTOCOL_CLEANUP_COMPLETE) used by macOS 26C62 IPConfiguration.
struct IpConfigConnectionTracker {
    uint32_t monotonicId     = 0u;
    uint32_t lastAckedConnId = 0u;
    uint32_t cleanupAckCount = 0u;
    bool     associated      = false;
    uint8_t  activeBssid[6]  = {};

    uint32_t onAssociated(const uint8_t bssid[6]) noexcept
    {
        const bool bssidChanged = bssid && memcmp(activeBssid, bssid, 6u) != 0;
        if (!associated || bssidChanged) {
            if (++monotonicId == 0u)
                monotonicId = 1u;
            associated = true;
            if (bssid)
                memcpy(activeBssid, bssid, 6u);
            else
                memset(activeBssid, 0, sizeof(activeBssid));
        }
        return monotonicId;
    }

    void onDisconnected() noexcept
    {
        associated = false;
        memset(activeBssid, 0, sizeof(activeBssid));
    }

    uint32_t currentConnectionId(bool visibleAssociated) const noexcept
    {
        return (associated && visibleAssociated) ? monotonicId : 0u;
    }

    void onProtocolCleanupComplete(uint32_t ackedConnId) noexcept
    {
        lastAckedConnId = ackedConnId;
        cleanupAckCount++;
    }
};

// Resolve effective req_len for an Apple80211 IOUserClient struct method request
// when IO80211.framework's Apple80211IOCTLGetWrapper leaves embedded req.req_len == 0:
// - If reqLen != 0, preserve it unchanged (caller validates length <= dataMax).
// - On SET: length = sent.
// - On GET with room > 4 (large >4B req_data GETs, including small-in/large-out
//   GETs where 0 < sent < room): length = min(room, dataMax).
// - On GET with sent > 0 and room <= 4 (<=4B req_data GETs, e.g. IOCTL 563
//   CONNECTION_ID where sent == 4 and room == 4): length = min(sent, min(room, dataMax)).
// - On GET with sent == 0 and room <= 4 (scalar req_val GETs, e.g. IOCTL 552
//   DEVICE_TYPE_IN_DHCP_ALLOW where sent == 0 and room == 4): length = 0.
static inline uint32_t resolveIoucRequestLength(bool set, uint32_t reqLen, uint32_t sent,
                                                uint32_t room, uint32_t dataMax) noexcept
{
    if (reqLen != 0u)
        return reqLen;
    if (set)
        return sent;
    const uint32_t cap = room < dataMax ? room : dataMax;
    if (room > 4u)
        return cap;
    if (sent > 0u)
        return sent < cap ? sent : cap;
    return 0u;
}

// Benign configuration/telemetry SET IOCTLs accepted as no-ops by X1EApple80211
// when macOS 26C62 airportd/CoreWLAN issues them during boot, join, wake, or
// AWDL bringup. Includes the 9 legacy benign SETs plus 11 empirically verified
// 26C62 active SET IOCTLs (85, 256, 363, 381, 389, 469, 490, 512, 562, 566, 575).
// Genuinely unknown SET IOCTLs return EOPNOTSUPP in strict mode (default) so
// upper daemons observe real driver boundaries without -3903 join-failure spam.
static inline bool isKnownBenignSetIoctl(int32_t reqType) noexcept
{
    switch (reqType) {
    case 1:   // kSsid
    case 2:   // kAuthType
    case 3:   // kCipherKey
    case 4:   // kChannel
    case 5:   // kPowerSave
    case 7:   // kTxPower
    case 9:   // kBssid
    case 28:  // kLocale
    case 85:  // APPLE80211_IOC_IE (Apple device IE on boot/wake)
    case 90:  // kScanCacheClear
    case 256: // UCMProfileIndices (setUCMProfileIndices:error:)
    case 363: // USB Host Notification
    case 381: // APPLE80211_IOC_SET_RANGING_FOLLOW_MODE (required by startAWDL:error:)
    case 389: // APPLE80211_IOC_USERSPACE_P2P_OPTIONS
    case 469: // applyDeviceFeatureFlag
    case 490: // APPLE80211_REGKEY_PRODUCT_INFO
    case 512: // Locale manager notification
    case 562: // 26C62 init-phase config
    case 566: // APPLE80211_IOC_HAS_BATTERY
    case 575: // 26C62 post-kPower(1) setup
        return true;
    default:
        return false;
    }
}

// Escape hatch for x1e-wifi-strict-set=0 (default 1 = strict EOPNOTSUPP).
static inline int resolveUnknownSetErrno(bool strictMode, int eopnotsuppErrno) noexcept
{
    return strictMode ? eopnotsuppErrno : 0;
}

struct UnknownSetIoctlStats {
    static constexpr uint32_t kTrackedTypes = 8u;
    static constexpr uint32_t kMaxLogs      = 16u;

    uint64_t totalRejected            = 0ULL;
    uint32_t logCount                 = 0u;
    uint32_t uniqueCount              = 0u;
    int32_t  seenTypes[kTrackedTypes] = {};

    void reset() noexcept { *this = UnknownSetIoctlStats{}; }

    // Records an unknown SET IOCTL rejection and returns true if this rejection
    // should emit a rate-limited diagnostic log line (first time seeing reqType,
    // capped at kMaxLogs total).
    bool recordAndShouldLog(int32_t reqType) noexcept
    {
        totalRejected++;
        bool alreadySeen = false;
        for (uint32_t i = 0u; i < uniqueCount; ++i) {
            if (seenTypes[i] == reqType) {
                alreadySeen = true;
                break;
            }
        }
        if (!alreadySeen && uniqueCount < kTrackedTypes)
            seenTypes[uniqueCount++] = reqType;
        if (!alreadySeen && logCount < kMaxLogs) {
            logCount++;
            return true;
        }
        return false;
    }
};

} // namespace x1e_wifi_ioctl
