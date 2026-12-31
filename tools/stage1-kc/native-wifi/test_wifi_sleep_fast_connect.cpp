// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan regression tests for Apple80211 IOCTL 563 (CONNECTION_ID),
// IOUserClient request length resolution, 26C62 SET IOCTL allowlist, and
// x1e-wifi-strict-set EOPNOTSUPP fallback policy.

#include "X1EWifiIoctlPolicy.h"

#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

using namespace x1e_wifi_ioctl;

void testConnectionIdMonotonic1To4()
{
    IpConfigConnectionTracker tr{};
    const uint8_t bssidA[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    const uint8_t bssidB[6] = { 0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE };

    // Disconnected -> 0
    assert(tr.currentConnectionId(false) == 0u);
    assert(tr.currentConnectionId(true) == 0u);

    // Session 1: initial association
    assert(tr.onAssociated(bssidA) == 1u);
    assert(tr.currentConnectionId(true) == 1u);
    assert(tr.currentConnectionId(false) == 0u);
    // Repeated callback on same BSSID stays at 1
    assert(tr.onAssociated(bssidA) == 1u);

    // Session 2: roam to BSSID B without disconnect
    assert(tr.onAssociated(bssidB) == 2u);
    assert(tr.currentConnectionId(true) == 2u);

    // Disconnect + protocol cleanup ack (IOCTL 560)
    tr.onDisconnected();
    assert(tr.currentConnectionId(true) == 0u);
    tr.onProtocolCleanupComplete(2u);
    assert(tr.lastAckedConnId == 2u && tr.cleanupAckCount == 1u);

    // Session 3: reconnect to same BSSID B increments to 3
    assert(tr.onAssociated(bssidB) == 3u);
    assert(tr.currentConnectionId(true) == 3u);

    // Session 4: disconnect + reconnect to BSSID A increments to 4 (ConnectionID 1->4)
    tr.onDisconnected();
    tr.onProtocolCleanupComplete(3u);
    assert(tr.onAssociated(bssidA) == 4u);
    assert(tr.currentConnectionId(true) == 4u);
    assert(tr.lastAckedConnId == 3u && tr.cleanupAckCount == 2u);

    // Wraparound guard: 0xFFFFFFFF -> skips 0, wraps to 1
    tr.monotonicId = 0xFFFFFFFFu;
    tr.onDisconnected();
    assert(tr.onAssociated(bssidA) == 1u);
}

void testIoucRequestLengthResolution()
{
    // (a) IOCTL 563 CONNECTION_ID: GET with reqLen=0, sent=4, room=4 -> 4 (fixes -3900!)
    assert(resolveIoucRequestLength(false, 0u, 4u, 4u, 4096u) == 4u);
    // (b) IOCTL 552 DEVICE_TYPE_IN_DHCP_ALLOW: GET with sent=0, room=4 -> 0 (scalar req_val)
    assert(resolveIoucRequestLength(false, 0u, 0u, 4u, 4096u) == 0u);
    // (c) Small-input / large-output GET (room > 4 checked before sent > 0): preserves full room
    assert(resolveIoucRequestLength(false, 0u, 4u, 37u, 4096u) == 37u);
    assert(resolveIoucRequestLength(false, 0u, 4u, 8192u, 4096u) == 4096u);
    // (d) Short output room clamp on <=4B GET: sent=4, room=2 -> 2; room=0 -> 0
    assert(resolveIoucRequestLength(false, 0u, 4u, 2u, 4096u) == 2u);
    assert(resolveIoucRequestLength(false, 0u, 4u, 0u, 4096u) == 0u);
    // (e) IOCTL 387 COLOCATED_NETWORK_SCOPE_ID: GET with sent=0, room=37 -> 37 (and dataMax clamp)
    assert(resolveIoucRequestLength(false, 0u, 0u, 37u, 4096u) == 37u);
    assert(resolveIoucRequestLength(false, 0u, 0u, 8192u, 4096u) == 4096u);
    // (f) IOCTL 560 PROTOCOL_CLEANUP_COMPLETE: SET with sent=4, room=0 -> 4
    assert(resolveIoucRequestLength(true, 0u, 4u, 0u, 4096u) == 4u);
    // (g) Explicit reqLen != 0 preserved unchanged (caller enforces length <= dataMax)
    assert(resolveIoucRequestLength(false, 16u, 4u, 4u, 4096u) == 16u);
    assert(resolveIoucRequestLength(true, 24u, 4u, 0u, 4096u) == 24u);
    assert(resolveIoucRequestLength(false, 5000u, 4u, 4u, 4096u) == 5000u);
}

void test26c62SetIoctlAllowlistAndStrictFallback()
{
    // All 9 legacy + 11 empirically verified 26C62 active SET IOCTLs are accepted
    static const int32_t kKnown[] = {
        1, 2, 3, 4, 5, 7, 9, 28, 85, 90,
        256, 363, 381, 389, 469, 490, 512, 562, 566, 575
    };
    for (int32_t known : kKnown)
        assert(isKnownBenignSetIoctl(known));

    // Genuinely unknown SET IOCTLs are NOT in the allowlist
    static const int32_t kUnknown[] = { 0, 99, 123, 300, 380, 450, 560, 576, 999 };
    for (int32_t unknown : kUnknown)
        assert(!isKnownBenignSetIoctl(unknown));

    // Strict mode (default x1e-wifi-strict-set=1) -> EOPNOTSUPP (45); escape hatch =0 -> 0
    assert(resolveUnknownSetErrno(true, 45) == 45);
    assert(resolveUnknownSetErrno(false, 45) == 0);

    // Rate-limited unknown SET rejection telemetry
    UnknownSetIoctlStats st{};
    assert(st.recordAndShouldLog(777));
    assert(!st.recordAndShouldLog(777));
    assert(st.recordAndShouldLog(778));
    assert(st.totalRejected == 3u && st.uniqueCount == 2u && st.logCount == 2u);

    // Bounded log cap
    for (int32_t t = 800; t < 830; ++t)
        (void)st.recordAndShouldLog(t);
    assert(st.logCount == UnknownSetIoctlStats::kMaxLogs);
    assert(st.uniqueCount == UnknownSetIoctlStats::kTrackedTypes);
}

} // namespace

int main()
{
    testConnectionIdMonotonic1To4();
    testIoucRequestLengthResolution();
    test26c62SetIoctlAllowlistAndStrictFallback();
    puts("PASS test_wifi_sleep_fast_connect: IOCTL 563 ConnectionID 1->4, req_len, 26C62 SET allowlist, strict EOPNOTSUPP");
    return 0;
}
