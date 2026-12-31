// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EApple80211: Stage 5 W6 — the Apple80211 side of the WCN7850 radio, so macOS's own Wi-Fi stack (airportd → the menu-bar
// Wi-Fi menu, Control Center and System Settings › Wi-Fi) can switch the radio, scan, list networks, join and leave.
//
// Ported from UniXNU sheng package/WifiNet.cpp (commit 993f6bd, BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors):
// the request numbers, the structure layouts (IO80211 of macOS 27: 0x8e8-byte scan records, 592/656-byte association requests,
// the 540-byte association-done event), the event class/subclass, the scan policy and the capability bits are theirs
// (WifiScan.h, WifiScanResult.h, WifiScanPolicy.h are copied unchanged). What is ours: the wiring to X1EWifi's worker (wake,
// log, en0 link through X1EEthernet) and the join.txt hand-over (x1e-wifi-aj, below).
//
// Path of a request: airportd opens en0's user client (X1EEthernet.cpp, X1EWifiUserClient) or, without one, sends the
// SIOCGA80211 / SIOCSA80211 ioctl on en0 (X1EWifiInterface::performCommand); both land in x1e_a80211_request. Nothing here
// talks to the radio directly: it calls the Ath12kWifi station interface (nw_abi.h, every call only queues work for the
// worker) and turns what it answers into the structures the framework reads. Events go back as kernel events of class
// IEEE 802.11 (6), subclass 1, data starting with the interface name — the way IO80211Family posts them.
//
// x1e-wifi-aj (boot-arg, default 2) — what happens to the board's own join of join.txt (X1EWifi.cpp) once airportd runs:
//   0  no board join: only the menu joins networks.
//   1  the board joins until airportd joins or leaves a network itself (sheng wifi-aj=1).
//   2  as 1, but airportd's requests to leave the board's join are not carried out (sheng wifi-aj=2): airportd does not know
//      that network (its password is not in the keychain) and asks to leave it within seconds; the lab machine is reached
//      over that link. A join from the menu takes over.
// In both, switching Wi-Fi off only pauses the board's join (4.33: airportd power-cycles the radio on its own).
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/sysctl.h>
#include <stdarg.h>
#include <string.h>

extern "C" {
#include "nw_abi.h"
}
#include "WifiScan.h"
#include "WifiScanResult.h"
#include "WifiJoinCoverage.h"
#include "WifiScanPolicy.h"
#include "WifiScanCacheNotify.h"
#include "X1EApple80211Power.h"
#include "X1EWifiEthernet.h"
#include "X1EWifiIoctlPolicy.h"
#include "X1EWifiAwdl.h"
#include "X1EApple80211Phy.h"

static_assert(SHENG_WIFI_SCAN_FREQUENCIES == NW_WIFI_SCAN_FREQUENCIES_MAX, "the frequencies a scan request carries");

// X1EWifi.cpp
extern "C" void x1e_wifi_wake(void);
extern "C" void x1e_wifi_log(const char *line);
extern "C" void x1e_wifi_en0_link(int up);
// IOKit's private event post (com.apple.kpi.unsupported): kev_msg_post refuses Apple's vendor code.
extern "C" int x1e_kev_post(struct kev_msg *) __asm__("_kev_post_msg");

namespace {

struct apple80211req {
    char req_if_name[16];
    int32_t req_type;
    int32_t req_val;
    uint32_t req_len;
    uint32_t req_kernel;   // the layout's padding: nonzero when req_data is a kernel buffer (the user client's); an ioctl clears it
    user_addr_t req_data;
};
static_assert(sizeof(apple80211req) == 40 && __builtin_offsetof(apple80211req, req_data) == 32, "request layout");

enum {
    kSsid = 1, kAuthType = 2, kCipherKey = 3, kChannel = 4, kPowerSave = 5, kTxPower = 7, kRate = 8, kBssid = 9, kScanReq = 10,
    kScanResult = 11, kCardCaps = 12, kState = 13, kPhyMode = 14, kOpMode = 15, kRssi = 16, kNoise = 17, kPower = 19,
    kAssociate = 20, kAssociateResult = 21, kDisassociate = 22, kSupportedChannels = 27, kLocale = 28, kDeauth = 29,
    kDriverVersion = 43, kHardwareVersion = 44, kCountryCode = 51, kRadioInfo = 54, kScanReqMultiple = 86, kScanCacheClear = 90,
    kCurrentNetwork = 103, kChannelsInfo = 207, kHwSupportedChannels = 254, kAbortScan = 382,
    kColocatedNetworkScopeId = 387,   // 0x183 GET: char[37] colocated scope UUID; ENOENT when non-colocated
    kAfterJoin450 = 450,              // gateway addr / post-join (4.33b kernel log)
    kDeviceTypeInDhcpAllow = 552,     // 0x228 GET: req_val (NOT req_data!) 1 = allow device type in DHCP
    kProtocolCleanupComplete = 560,   // 0x230 SET: req_data uint32_t (4B) ackedConnId from IPConfiguration
    kConnectionId = 563,              // 0x233 GET: req_data uint32_t (4B) monotonic connection session ID
};
enum { kScanTypeCached = 3 };   // the scan request's type: the held results, read at once
enum { kEvPowerChanged = 1, kEvSsidChanged = 2, kEvBssidChanged = 3, kEvLinkChanged = 4, kEvAssocDone = 9, kEvScanDone = 10,
       kEvScanCacheUpdated = X1E_A80211_EV_SCAN_CACHE_UPDATED, kEvDriverAvailable = 55 };
enum { kAssocPending = 0, kAssocOk = 1, kAssocFailed = 2, kAssocTimeout = 9, kAssocBadKey = 21 };

// The association-done event: ten 52-byte AP records, then the result at 0x214 and its validity at 0x218.
struct assoc_event27 {
    uint8_t attempts[10][52];
    uint32_t reserved[2], reason, result, has_result;
};
static_assert(sizeof(assoc_event27) == 540 && __builtin_offsetof(assoc_event27, result) == 0x214 &&
                  __builtin_offsetof(assoc_event27, has_result) == 0x218, "association event");

using channel = sheng_wifi_channel;
struct channels_list { uint32_t version, count; channel list[401]; uint32_t unused; };   // 4824 bytes
using scan_result = sheng_wifi_scan_result;                                             // 0x8e8 bytes
struct assoc_parameters {
    uint32_t ssid_length; uint8_t ssid[32]; uint8_t bssid[6], unused[2];
    uint32_t key_version, key_length, key_cipher; uint16_t key_flags, key_index; uint8_t key[64];
};
struct assoc_request {     // legacy: 592 bytes
    uint32_t version; uint16_t mode, auth_lower, auth_upper, unused;
    assoc_parameters network; uint8_t rest[0x250 - 0x88];
};
struct assoc_request27 {   // 32-bit authentication fields: 656 bytes
    uint32_t version; uint16_t mode, unused; uint32_t auth_lower, auth_upper;
    assoc_parameters network; uint8_t rest[0x290 - 0x8c];
};
struct link_event {
    uint8_t down, unused0[3]; int32_t rssi; uint16_t snr, noise; uint8_t unused1[4]; uint8_t involuntary, unused2[3];
    uint32_t reason, subreason; uint8_t unused3[4];
};
struct driver_availability_event {
    uint32_t version, flags, available, unused0, reason, subreason;
    uint8_t unused1[0xf8 - 24];
};
static_assert(sizeof(driver_availability_event) == 0xf8 && __builtin_offsetof(driver_availability_event, available) == 8,
              "driver availability event");
static_assert(sizeof(scan_result) == SHENG_WIFI_SCAN_RESULT_BYTES && __builtin_offsetof(scan_result, ssid_length) == 0x60 &&
                  __builtin_offsetof(scan_result, age_ms) == 0x84 && __builtin_offsetof(scan_result, elements) == SHENG_WIFI_SCAN_ELEMENTS &&
                  __builtin_offsetof(scan_result, timestamp) == SHENG_WIFI_SCAN_TIMESTAMP, "scan result layout");
static_assert(sizeof(assoc_parameters) == 0x7c && __builtin_offsetof(assoc_parameters, key) == 0x3c, "association network");
static_assert(sizeof(assoc_request) == 592 && __builtin_offsetof(assoc_request, network) == 0x0c, "legacy association layout");
static_assert(sizeof(assoc_request27) == 656 && __builtin_offsetof(assoc_request27, network) == 0x10, "association layout");
static_assert(sizeof(channels_list) == 4824, "channel list layout");
static_assert(sizeof(link_event) == 32, "link event layout");

uint32_t gMode = 2;              // x1e-wifi-aj
uint32_t gStrictSetIoctl = 1;    // x1e-wifi-strict-set (default 1 = EOPNOTSUPP on unknown SET; 0 = fallback accept)
unsigned gPowerCycles;
bool gPower = true;              // the radio as the framework set it
bool gLinkSuppressed;            // hide the station while an explicit leave drains
bool gUserActed;                 // the menu joined a network (x1e-wifi-aj=1: or left one): the board join steps aside
bool gBoardJoin;                 // the current (or pending) association is the board's join.txt one
bool gKeyed;                     // the last join used a key
uint32_t gAuthUpper;             // upper auth selector of the active/pending join
bool gUsedPassphrase;            // true when the active/pending join used cipher 10 (passphrase)
int gAssocResult = kAssocPending;

// The current link's SSID/BSSID as seen by airportd. The Ath12kWifi status is the primary source; these
// values are kept from the join request and refreshed on link-up so kSsid, kBssid and kCurrentNetwork
// still answer while the module snapshot or the scan cache has not caught up.
uint8_t gLinkSsid[32];
uint8_t gLinkSsidLen;
uint8_t gLinkBssid[6];
bool bssid_valid(const uint8_t bssid[6])
{
    return (bssid[0] | bssid[1] | bssid[2] | bssid[3] | bssid[4] | bssid[5]) != 0;
}
void forget_link_identity()
{
    gLinkSsidLen = 0;
    memset(gLinkSsid, 0, sizeof gLinkSsid);
    memset(gLinkBssid, 0, sizeof gLinkBssid);
}
void remember_link_identity(const uint8_t *ssid, uint8_t ssid_len, const uint8_t *bssid)
{
    if (ssid && ssid_len && ssid_len <= sizeof gLinkSsid) {
        gLinkSsidLen = ssid_len;
        memset(gLinkSsid, 0, sizeof gLinkSsid);
        memcpy(gLinkSsid, ssid, ssid_len);
    }
    if (bssid && bssid_valid(bssid)) {
        memcpy(gLinkBssid, bssid, 6);
    }
}

constexpr uint32_t kCardCapsBytes = 23;
constexpr uint32_t kAuthUpperWpa2Psk = 0x10;
constexpr uint32_t kAuthUpperWpa3Sae = 0x1000;
constexpr uint32_t kAuthUpperWpa3FtSae = 0x2000;

constexpr uint32_t kChanWidth20  = X1E_CHAN_WIDTH_20;
constexpr uint32_t kChanBand2Ghz = SHENG_WIFI_CHANNEL_2GHZ; // 0x0008u
constexpr uint32_t kChanBand5Ghz = SHENG_WIFI_CHANNEL_5GHZ; // 0x0010u
constexpr uint32_t kChanActive   = 0x0080u;
constexpr uint32_t kChanDfs      = 0x0100u;
constexpr uint32_t kChanBand6Ghz = 0x2000u;
bool gAssocModern;
bool gJoinPending;
bool gDriverAvailablePosted;
unsigned gScanCursor, gScanning, gResultsShown;
// An unrelated background scan can populate the cache without the known
// network. Track the initial multi-network attempt, not the BSS count.
static unsigned gJoinCoverageDone;
sheng_wifi_air gAir;
uint64_t gLinkUpMs;
thread_call_t gCachedScan;
thread_call_t gScanCacheEv;
IOSimpleLock *gScanCacheLock;
x1e_wifi_scan_cache_notify_state gScanCacheNotify;
IOLock *gConnStateLock;
x1e_wifi_ioctl::IpConfigConnectionTracker gConnTracker;
uint32_t gLogged[256 / 32];
unsigned gRequests;

uint64_t continuous_ms()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    return ns / 1000000;
}

// 4.33c: the kernel log ring is read from Windows only (macOS needs root for it), and it had wrapped past the failing join.
// The Apple80211 lines also go to a ring of their own, readable by anyone with `sysctl -b debug.x1e_wifi_a80211_log`
// (requests and their answers only: no keys, no passwords).
constexpr size_t kRingBytes = 96 * 1024;
char *gRing;         // kRingBytes, allocated at init (a static array does not fit the collection's __DATA gaps)
size_t gRingAt;      // next write position
bool gRingFull;
IOSimpleLock *gRingLock;
void ring_add(const char *line)
{
    if (!gRingLock || !gRing)
        return;
    char stamp[24];
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    snprintf(stamp, sizeof stamp, "%llu.%03llu ", ns / 1000000000ULL, (ns / 1000000ULL) % 1000ULL);
    IOSimpleLockLock(gRingLock);
    const char *parts[2] = {stamp, line};
    for (const char *part : parts) {
        for (const char *c = part; *c; c++) {
            gRing[gRingAt++] = *c;
            if (gRingAt == kRingBytes) { gRingAt = 0; gRingFull = true; }
        }
    }
    IOSimpleLockUnlock(gRingLock);
}
int ring_sysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    if (!gRing)
        return ENOENT;
    char *copy = static_cast<char *>(IOMallocData(kRingBytes));
    if (!copy)
        return ENOMEM;
    size_t n = 0;
    IOSimpleLockLock(gRingLock);
    if (gRingFull) {
        memcpy(copy, gRing + gRingAt, kRingBytes - gRingAt);
        n = kRingBytes - gRingAt;
    }
    memcpy(copy + n, gRing, gRingAt);
    n += gRingAt;
    IOSimpleLockUnlock(gRingLock);
    const int e = SYSCTL_OUT(req, copy, n);
    IOFreeData(copy, kRingBytes);
    return e;
}

void log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    ring_add(line);
    x1e_wifi_log(line);
}

// ---- events to the framework
int post_event(uint32_t code, const void *payload, size_t length)
{
    char name[16] = "en0";
    struct kev_msg msg;
    memset(&msg, 0, sizeof msg);
    msg.vendor_code = KEV_VENDOR_APPLE;
    msg.kev_class = 6;   // KEV_IEEE80211_CLASS
    msg.kev_subclass = 1;
    msg.event_code = code;
    msg.dv[0].data_length = sizeof name;
    msg.dv[0].data_ptr = name;
    msg.dv[1].data_length = static_cast<uint32_t>(length);
    msg.dv[1].data_ptr = const_cast<void *>(payload);
    const int error = x1e_kev_post(&msg);
    if ((code != kEvScanDone && code != kEvScanCacheUpdated) || error)
        log("a80211: event %u (%u bytes) -> %d\n", code, static_cast<unsigned>(length), error);
    return error;
}
void post_link(bool up)
{
    if (up)
        __atomic_store_n(&gJoinCoverageDone, 0u, __ATOMIC_RELEASE);
    gLinkUpMs = up ? continuous_ms() : 0;
    x1e_wifi_en0_link(up);   // X1EEthernet: the family posts the BSD link events and sets the interface flags
}
void post_link_down(bool involuntary, int reason)
{
    post_link(false);
    forget_link_identity();
    link_event ev{};
    ev.down = 1;
    ev.involuntary = involuntary;
    ev.reason = static_cast<uint32_t>(reason);
    post_event(kEvLinkChanged, &ev, sizeof ev);
    post_event(kEvSsidChanged, nullptr, 0);
    post_event(kEvBssidChanged, nullptr, 0);
}
void post_association_result()
{
    if (gAssocModern) {
        assoc_event27 event{};
        event.result = static_cast<uint32_t>(gAssocResult);
        event.has_result = 1;
        nw_wifi_status current;
        nw_wifi_status_get(&current);
        memcpy(event.attempts[0], current.bssid, 6);
        // W7: stock XNU kev_post_msg rejects >MLEN (~224 B) with EMSGSIZE; fall back to an empty
        // kEvAssocDone notification so airportd immediately queries kAssociateResult instead of polling.
        if (post_event(kEvAssocDone, &event, sizeof event) == EMSGSIZE)
            post_event(kEvAssocDone, nullptr, 0);
    } else {
        post_event(kEvAssocDone, nullptr, 0);
    }
}
void link_signal(int8_t dbm)
{
    link_event ev{};
    ev.rssi = dbm;
    ev.noise = static_cast<uint16_t>(-95);
    ev.snr = dbm > -95 ? static_cast<uint16_t>(dbm + 95) : 0;
    post_event(kEvLinkChanged, &ev, sizeof ev);
}

void leave()
{
    // x1e-wifi-aj=2: the board's join stays until the user picks a network or switches Wi-Fi off.
    if (gMode == 2 && gBoardJoin && !gUserActed) {
        log("a80211: leave request for the board's join.txt network not carried out (x1e-wifi-aj=2)\n");
        return;
    }
    if (gMode == 1)
        gUserActed = true;
    if (gConnStateLock) {
        IOLockLock(gConnStateLock);
        gConnTracker.onDisconnected();
        IOLockUnlock(gConnStateLock);
    } else {
        gConnTracker.onDisconnected();
    }
    const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
    gLinkSuppressed = true;
    gBoardJoin = false;
    gAuthUpper = 0;
    gUsedPassphrase = false;
    gAssocResult = kAssocFailed;
    nw_wifi_disconnect();
    x1e_wifi_wake();
    log("a80211: leave: explicit link down\n");
    post_link_down(false, 0);
    if (pending)
        post_association_result();
}
int drain_leave()
{
    leave();
    for (unsigned waited = 0; waited < 2000; waited += 10) {
        nw_wifi_status current;
        nw_wifi_status_get(&current);
        if (current.state < NW_STA_AUTH)
            return 0;
        IOSleep(10);
    }
    log("a80211: leave did not drain within 2000 ms\n");
    return ETIMEDOUT;
}
bool find_bss_by_bssid(const uint8_t bssid[6], nw_bss_info &out);
bool find_bss_by_ssid(const uint8_t *ssid, uint8_t len, nw_bss_info &out);

void visible_status(nw_wifi_status &st)
{
    nw_wifi_status_get(&st);
    if (!gPower || gLinkSuppressed) {
        st.state = NW_STA_IDLE;
        st.ssid_len = 0;
        memset(st.ssid, 0, sizeof st.ssid);
        memset(st.bssid, 0, sizeof st.bssid);
        st.freq_mhz = 0;
        st.signal_dbm = 0;
        return;
    }
    if (st.state >= NW_STA_ASSOC) {
        if (!st.ssid_len && gLinkSsidLen) {
            st.ssid_len = gLinkSsidLen;
            memcpy(st.ssid, gLinkSsid, gLinkSsidLen);
        }
        if (!bssid_valid(st.bssid)) {
            if (bssid_valid(gLinkBssid)) {
                memcpy(st.bssid, gLinkBssid, 6);
            } else if (st.ssid_len) {
                nw_bss_info b;
                if (find_bss_by_ssid(st.ssid, st.ssid_len, b))
                    memcpy(st.bssid, b.bssid, 6);
            }
        }
        nw_bss_info b;
        if (bssid_valid(st.bssid) && find_bss_by_bssid(st.bssid, b)) {
            if (!st.ssid_len && b.ssid_len) {
                st.ssid_len = b.ssid_len;
                memcpy(st.ssid, b.ssid, b.ssid_len);
            }
            if (!st.freq_mhz)
                st.freq_mhz = b.freq_mhz;
            if (!st.signal_dbm)
                st.signal_dbm = b.signal_dbm;
        }
    }
}

void scan_cache_updated_cb(thread_call_param_t, thread_call_param_t)
{
    bool emit = false;
    const bool power_on = __atomic_load_n(&gPower, __ATOMIC_ACQUIRE);
    if (gScanCacheLock) {
        IOSimpleLockLock(gScanCacheLock);
        emit = x1e_wifi_scan_cache_notify_on_fire(&gScanCacheNotify, power_on);
        IOSimpleLockUnlock(gScanCacheLock);
    } else {
        emit = power_on;
    }
    if (emit)
        post_event(kEvScanCacheUpdated, nullptr, 0);
}

void schedule_scan_cache_updated()
{
    if (!gScanCacheEv)
        return;
    uint32_t delay_ms = 0;
    bool arm = false;
    const bool power_on = __atomic_load_n(&gPower, __ATOMIC_ACQUIRE);
    const uint64_t now = continuous_ms();
    if (gScanCacheLock) {
        IOSimpleLockLock(gScanCacheLock);
        arm = x1e_wifi_scan_cache_notify_on_scan_done(&gScanCacheNotify, power_on, false, now, &delay_ms);
        IOSimpleLockUnlock(gScanCacheLock);
    } else if (power_on) {
        arm = true;
        delay_ms = X1E_WIFI_SCAN_CACHE_NOTIFY_DELAY_MS;
    }
    if (arm) {
        uint64_t at;
        clock_interval_to_deadline(delay_ms, kMillisecondScale, &at);
        thread_call_enter_delayed(gScanCacheEv, at);
    }
}

void cancel_scan_cache_updated()
{
    bool cancel = false;
    if (gScanCacheLock) {
        IOSimpleLockLock(gScanCacheLock);
        cancel = x1e_wifi_scan_cache_notify_on_power_off(&gScanCacheNotify);
        IOSimpleLockUnlock(gScanCacheLock);
    } else {
        cancel = true;
    }
    if (cancel && gScanCacheEv)
        thread_call_cancel(gScanCacheEv);
}

void cached_scan_done(thread_call_param_t, thread_call_param_t)
{
    __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
    gScanCursor = 0;
    post_event(kEvScanDone, nullptr, 0);
    schedule_scan_cache_updated();
}

// ---- Apple80211 structures
// W8: Parse 802.11 Information Elements (HT/VHT/HE/EHT Capabilities & Operation) to report real PHY mode and channel width.
// Apple80211 channel width flags: 0x2 = 20 MHz, 0x4 = 40 MHz, 0x400 = 80 MHz, 0x800 = 160 MHz.
// Apple80211 PHY mode flags: 0x2 = 11a, 0x4 = 11b, 0x8 = 11g, 0x10 = 11n, 0x80 = 11ac, 0x100 = 11ax, 0x200 = 11be.
void parse_bss_phy_and_width(const uint8_t *ie, uint16_t ie_len, uint32_t mhz, uint32_t &phy_mode, uint32_t &width_flag)
{
    x1e_a80211_parse_bss_phy_and_width(ie, ie_len, mhz, &phy_mode, &width_flag);
}

void parse_bss_rsn_akms(const uint8_t *ie, uint16_t ie_len, bool &has_psk, bool &has_sae)
{
    has_psk = false;
    has_sae = false;
    if (!ie)
        return;
    for (unsigned o = 0; o + 2 <= ie_len && o + 2 + ie[o + 1] <= ie_len; o += 2 + ie[o + 1]) {
        if (ie[o] != 48)
            continue;
        const uint8_t len = ie[o + 1];
        const uint8_t *d = ie + o + 2;
        if (len < 8)
            continue;
        const uint32_t pw_count = static_cast<uint32_t>(d[6]) | (static_cast<uint32_t>(d[7]) << 8);
        if (pw_count > (len - 8u) / 4u)
            continue;
        uint32_t pos = 8u + pw_count * 4u;
        if (pos + 2u > len)
            continue;
        const uint32_t akm_count = static_cast<uint32_t>(d[pos]) | (static_cast<uint32_t>(d[pos + 1]) << 8);
        pos += 2u;
        if (akm_count > (len - pos) / 4u)
            continue;
        for (uint32_t i = 0; i < akm_count; ++i, pos += 4u) {
            if (d[pos] == 0x00 && d[pos + 1] == 0x0f && d[pos + 2] == 0xac) {
                const uint8_t suite = d[pos + 3];
                if (suite == 2 || suite == 6)
                    has_psk = true;
                else if (suite == 8 || suite == 9)
                    has_sae = true;
            }
        }
    }
}

bool find_bss_by_bssid(const uint8_t bssid[6], nw_bss_info &out)
{
    for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
        if (!nw_wifi_bss_get(i, &out) && !memcmp(out.bssid, bssid, 6))
            return true;
    }
    return false;
}

bool find_bss_by_ssid(const uint8_t *ssid, uint8_t len, nw_bss_info &out)
{
    bool found = false;
    int best = -200;
    if (!ssid || !len || len > 32)
        return false;
    for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
        nw_bss_info b;
        if (nw_wifi_bss_get(i, &b) || b.ssid_len != len || memcmp(b.ssid, ssid, len))
            continue;
        if (!found || b.signal_dbm > best) {
            out = b;
            best = b.signal_dbm;
            found = true;
        }
    }
    return found;
}

void fill_channel(channel &c, uint32_t mhz, uint32_t width_flag = kChanWidth20, uint32_t extra_flags = 0)
{
    c.version = 1;
    if (mhz >= 5925u && mhz <= 7125u) {
        c.channel = (mhz == 5935u) ? 2u : (mhz - 5950u) / 5u;
        c.flags = width_flag | kChanBand6Ghz | extra_flags;
    } else if (mhz >= 4900u) {
        c.channel = (mhz - 5000u) / 5u;
        c.flags = width_flag | kChanBand5Ghz | extra_flags;
    } else {
        c.channel = (mhz == 2484u) ? 14u : (mhz >= 2412u ? (mhz - 2407u) / 5u : 0u);
        c.flags = width_flag | kChanBand2Ghz | extra_flags;
    }
}

uint32_t channel_to_mhz(uint32_t ch, uint32_t flags)
{
    if (flags & kChanBand6Ghz)
        return ch == 2u ? 5935u : (ch >= 1u && ch <= 233u ? 5950u + 5u * ch : 0u);
    return sheng_wifi_channel_mhz(ch, flags);
}

bool is_6ghz_psc(uint32_t mhz)
{
    return mhz >= 5975u && mhz <= 7115u && ((mhz - 5975u) % 80u) == 0u;
}

uint32_t extract_scan_frequencies(const uint8_t *req, size_t size, uint32_t count_at, uint32_t list_at,
                                uint32_t mhz[SHENG_WIFI_SCAN_FREQUENCIES])
{
    if (!req || size < static_cast<size_t>(count_at) + 4u)
        return 0;
    const uint32_t count = sheng_wifi_scan_u32(req + count_at);
    if (!count || count > SHENG_WIFI_SCAN_CHANNELS_READ ||
        size < static_cast<size_t>(list_at) + static_cast<size_t>(count) * SHENG_WIFI_SCAN_CHANNEL_ENTRY)
        return 0;
    // 第二遍在总信道超过 64 时（例如含全套 6 GHz 97 信道）收拢为 2.4/5 GHz + 15 个 6 GHz PSC 优选信道，
    // 防止超过 NW_WIFI_SCAN_FREQUENCIES_MAX 后退化为全频 9-16 s 盲扫。
    for (int pass = 0; pass < 2; ++pass) {
        uint32_t n = 0;
        bool overflow = false;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t *entry = req + list_at + i * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
            const uint32_t f = channel_to_mhz(sheng_wifi_scan_u32(entry + 4), sheng_wifi_scan_u32(entry + 8));
            if (!f || (pass == 1 && f >= 5925u && !is_6ghz_psc(f)))
                continue;
            bool seen = false;
            for (uint32_t k = 0; k < n; ++k) {
                if (mhz[k] == f) {
                    seen = true;
                    break;
                }
            }
            if (seen)
                continue;
            if (n == SHENG_WIFI_SCAN_FREQUENCIES) {
                overflow = true;
                break;
            }
            mhz[n++] = f;
        }
        if (!overflow)
            return n;
    }
    return 0;
}

uint32_t channel_extra_flags(uint32_t mhz, const nw_wifi_channel *list, int count)
{
    if (!list || count <= 0)
        return 0;
    for (int i = 0; i < count; ++i) {
        if (list[i].freq_mhz == mhz)
            return (list[i].flags & NW_CHAN_RADAR) ? kChanDfs : 0u;
    }
    return 0;
}

void build_channel_list(channels_list &out, const nw_wifi_channel *src, int count, bool hw_all,
                        unsigned &n2g, unsigned &n5g, unsigned &ndfs, unsigned &n6g)
{
    out.version = 1;
    unsigned n = 0;
    n2g = n5g = ndfs = n6g = 0;
    const unsigned max_out = static_cast<unsigned>(sizeof(out.list) / sizeof(out.list[0]));
    if (src && count > 0) {
        for (int i = 0; i < count && n < max_out; ++i) {
            const nw_wifi_channel &ch = src[i];
            const uint32_t f = hw_all ? ch.orig_flags : ch.flags;
            if (!ch.freq_mhz || (f & (NW_CHAN_DISABLED | NW_CHAN_NO_20MHZ)))
                continue;
            uint32_t extra = 0;
            const bool is_dfs = ((f & NW_CHAN_RADAR) != 0) || (!hw_all && ((ch.flags & NW_CHAN_RADAR) != 0));
            if (is_dfs)
                extra |= kChanDfs;
            else if (!(f & NW_CHAN_NO_IR))
                extra |= kChanActive;
            fill_channel(out.list[n], ch.freq_mhz, kChanWidth20, extra);
            if (ch.freq_mhz >= 5925u)
                ++n6g;
            else if (ch.freq_mhz >= 4900u) {
                ++n5g;
                if (is_dfs)
                    ++ndfs;
            } else {
                ++n2g;
            }
            ++n;
        }
    }
    if (n == 0) {
        static const uint16_t kFallback[] = {
            2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
            5180, 5200, 5220, 5240, 5745, 5765, 5785, 5805, 5825,
        };
        for (uint16_t f : kFallback) {
            fill_channel(out.list[n], f, kChanWidth20, kChanActive);
            if (f >= 4900u)
                ++n5g;
            else
                ++n2g;
            ++n;
        }
    }
    out.count = n;
}

void fill_result(scan_result &r, const nw_bss_info &b, uint32_t requestBytes,
                 const nw_wifi_channel *chans = nullptr, int chan_count = 0)
{
    memset(&r, 0, sizeof r);
    r.version = 1;
    uint32_t phy = 0, bw = kChanWidth20;
    parse_bss_phy_and_width(b.ie, b.ie_len, b.freq_mhz, phy, bw);
    fill_channel(r.ch, b.freq_mhz, bw, channel_extra_flags(b.freq_mhz, chans, chan_count));
    r.noise_known = 1;
    r.noise = -95;
    r.rssi = b.signal_dbm;
    r.snr = static_cast<int16_t>(b.signal_dbm + 95);
    r.beacon_interval = b.beacon_int;
    r.capability = b.caps;
    memcpy(r.bssid, b.bssid, 6);
    r.ssid_length = b.ssid_len;
    memcpy(r.ssid, b.ssid, 32);
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &now);
    sheng_wifi_scan_result_stamp(&r, b.ie, b.ie_len, b.age_ms, now, requestBytes);
}
int copy_out(const apple80211req &rq, const void *src, size_t size)
{
    if (rq.req_len == 0 || !rq.req_data)
        return EINVAL;
    const size_t n = rq.req_len < size ? rq.req_len : size;
    if (rq.req_kernel) {
        memcpy(reinterpret_cast<void *>(rq.req_data), src, n);
        return 0;
    }
    return copyout(src, rq.req_data, n);
}
int answer_value(apple80211req &rq, uint32_t value)
{
    if (rq.req_len == 0 || !rq.req_data) {
        rq.req_val = static_cast<int32_t>(value);
        return 0;
    }
    const uint32_t w[2] = {1, value};
    return copy_out(rq, w, sizeof w);
}
int answer_bytes(apple80211req &rq, const void *src, uint32_t size)
{
    if (!rq.req_data)
        return EINVAL;
    const uint32_t n = rq.req_len < size ? rq.req_len : size;
    rq.req_len = size;
    if (rq.req_kernel) {
        memcpy(reinterpret_cast<void *>(rq.req_data), src, n);
        return 0;
    }
    return copyout(src, rq.req_data, n);
}
int copy_in(const apple80211req &rq, void *dst, size_t size)
{
    if (!rq.req_data)
        return EINVAL;
    memset(dst, 0, size);
    const size_t n = rq.req_len < size ? rq.req_len : size;
    if (rq.req_kernel) {
        memcpy(dst, reinterpret_cast<const void *>(rq.req_data), n);
        return 0;
    }
    return copyin(rq.req_data, dst, n);
}
int copy_association(const apple80211req &rq, assoc_parameters &out, uint32_t &auth_lower, uint32_t &auth_upper)
{
    if (rq.req_len != sizeof(assoc_request) && rq.req_len != sizeof(assoc_request27)) {
        log("a80211: unsupported association layout: %u bytes\n", rq.req_len);
        return EINVAL;
    }
    union { assoc_request legacy; assoc_request27 current; } wire;
    int error = copy_in(rq, &wire, sizeof wire);
    if (!error) {
        if (rq.req_len == sizeof(assoc_request27)) {
            if (wire.current.version != 1) error = EINVAL;
            else {
                out = wire.current.network;
                auth_lower = wire.current.auth_lower;
                auth_upper = wire.current.auth_upper;
            }
        } else {
            if (wire.legacy.version != 1) error = EINVAL;
            else {
                out = wire.legacy.network;
                auth_lower = wire.legacy.auth_lower;
                auth_upper = wire.legacy.auth_upper;
            }
        }
    }
    memset(&wire, 0, sizeof wire);
    return error;
}
// The regulatory country from ath12k when known, else the strongest AP's 802.11d Country element, else "XX".
void country(char cc[3])
{
    char reg_cc[3] = {};
    nw_wifi_channels_get(nullptr, 0, reg_cc);
    if (reg_cc[0] >= 'A' && reg_cc[0] <= 'Z' && reg_cc[1] >= 'A' && reg_cc[1] <= 'Z') {
        cc[0] = reg_cc[0];
        cc[1] = reg_cc[1];
        cc[2] = 0;
        return;
    }
    cc[0] = 'X';
    cc[1] = 'X';
    cc[2] = 0;
    int best = -200;
    nw_bss_info b;
    for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
        if (nw_wifi_bss_get(i, &b) || b.signal_dbm <= best)
            continue;
        for (unsigned o = 0; o + 2 <= b.ie_len && o + 2 + b.ie[o + 1] <= b.ie_len; o += 2 + b.ie[o + 1])
            if (b.ie[o] == 7 && b.ie[o + 1] >= 2 && b.ie[o + 2] >= 'A' && b.ie[o + 2] <= 'Z' && b.ie[o + 3] >= 'A' && b.ie[o + 3] <= 'Z') {
                cc[0] = static_cast<char>(b.ie[o + 2]);
                cc[1] = static_cast<char>(b.ie[o + 3]);
                best = b.signal_dbm;
                break;
            }
    }
}
int map_state(unsigned s)
{
    switch (s) {
    case NW_STA_SCANNING: return 1;
    case NW_STA_AUTH: return 2;
    case NW_STA_ASSOC: case NW_STA_KEYS: return 3;
    case NW_STA_UP: return 4;
    default: return 0;
    }
}

uint64_t gLastUnassocAirScanMs = 0;

int scan(apple80211req &rq, uint8_t *raw, nw_wifi_channel *hw_chans, const nw_wifi_status &st)
{
    const int type = rq.req_type;
    if (!gPower)
        return ENETDOWN;
    if (gLinkSuppressed) {
        nw_wifi_status current;
        nw_wifi_status_get(&current);
        if (current.state >= NW_STA_AUTH)
            return EBUSY;   // a leave is draining
    }
    uint32_t ssidLength = 0, scanType = 0, frequencies = 0, mhz[SHENG_WIFI_SCAN_FREQUENCIES];
    const uint8_t *ssid = nullptr;
    if (type == kScanReq) {
        const uint32_t copied = SHENG_WIFI_SCAN_ONE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
        if (copy_in(rq, raw, copied))
            return EFAULT;
        memcpy(&ssidLength, raw + 16, 4);
        ssid = raw + 20;
        memcpy(&scanType, raw + 0x34, 4);
        frequencies = extract_scan_frequencies(raw, rq.req_len < copied ? rq.req_len : copied, SHENG_WIFI_SCAN_ONE_CHANNEL_COUNT,
                                               SHENG_WIFI_SCAN_ONE_CHANNELS, mhz);
    } else {
        const uint32_t copied = SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY;
        static_assert(0x900 >= SHENG_WIFI_SCAN_MULTIPLE_CHANNELS + SHENG_WIFI_SCAN_CHANNELS_READ * SHENG_WIFI_SCAN_CHANNEL_ENTRY,
                      "parsed names fit behind the request");
        if (copy_in(rq, raw, copied))
            return EFAULT;
        sheng_wifi_scan_multiple *names = reinterpret_cast<sheng_wifi_scan_multiple *>(raw + 0x900);
        const uint32_t held = rq.req_len < copied ? rq.req_len : copied;
        if (sheng_wifi_scan_multiple_parse(raw, held, names))
            return EINVAL;
        frequencies = extract_scan_frequencies(raw, held, SHENG_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT, SHENG_WIFI_SCAN_MULTIPLE_CHANNELS, mhz);
        scanType = names->scan_type;
        sheng_wifi_scan_multiple_target(names, &ssid, &ssidLength);
    }
    {
        static unsigned said;
        if (said++ < 16 || ssidLength)
            log("a80211: scan request %d: type %u, ssid \"%.*s\", %u channels, %d networks held\n", type, scanType,
                ssid && ssidLength <= 32 ? static_cast<int>(ssidLength) : 0, ssid ? reinterpret_cast<const char *>(ssid) : "",
                frequencies, nw_wifi_bss_count());
    }
    // A cached scan must return the held results immediately even when the cache is
    // empty; falling through to an all-channel on-air scan stalls early-boot auto-join.
    if (scanType == kScanTypeCached) {
        gScanCursor = 0;
        gResultsShown = 24;
        return 0;
    }
    // A join under way or a new link keeps the channel (the handshake and the DHCP answers would be missed off it); on a settled
    // link a scan goes on the air unless its channels were just there. Otherwise the held networks answer (WifiScanPolicy.h).
    const uint64_t now = continuous_ms();
    if (st.state != NW_STA_UP) gLinkUpMs = 0;
    else if (!gLinkUpMs) gLinkUpMs = now;
    const sheng_wifi_link link = st.state == NW_STA_UP ? ShengWifiLinkUp : st.state >= NW_STA_AUTH ? ShengWifiLinkJoining : ShengWifiLinkNone;
    const uint32_t awdlCoex = (link == ShengWifiLinkNone) ? x1e_wifi_awdl_coex_flags() : 0u;
    const bool unassocBgScan = (link == ShengWifiLinkNone && nw_wifi_bss_count() > 0 && ssidLength == 0 && awdlCoex != 0u);
    uint64_t unassocThrottleMs = 0;
    if (unassocBgScan) {
        if (awdlCoex & kX1EAwdlCoexDataActive)
            unassocThrottleMs = 120000ULL;
        else if (awdlCoex & kX1EAwdlCoexActivePeer)
            unassocThrottleMs = 60000ULL;
        else
            unassocThrottleMs = 25000ULL;
    }
    const uint64_t lastUnassocMs = __atomic_load_n(&gLastUnassocAirScanMs, __ATOMIC_RELAXED);
    const bool throttledByAwdl =
        unassocBgScan && lastUnassocMs != 0 && now >= lastUnassocMs && (now - lastUnassocMs) < unassocThrottleMs;
    if (throttledByAwdl || !sheng_wifi_scan_on_air(&gAir, link, now - gLinkUpMs, nw_wifi_bss_count() > 0, mhz, frequencies, now)) {
        if (!gCachedScan)
            gCachedScan = thread_call_allocate(cached_scan_done, nullptr);
        static unsigned answered;
        if (++answered <= 8 || answered % 64 == 0)
            log("a80211: scan %u answered from the held networks (awdl=%#x)\n", answered, awdlCoex);
        gScanning = 1;
        gScanCursor = 0;
        gResultsShown = 24;
        uint64_t at;
        clock_interval_to_deadline(throttledByAwdl ? 500u : 2000u, kMillisecondScale, &at);
        if (gCachedScan)
            thread_call_enter_delayed(gCachedScan, at);
        return 0;
    }
    if (unassocBgScan && (awdlCoex & kX1EAwdlCoexActivePeer) != 0u) {
        // 已有 AWDL 在线邻居且到期需要刷新后台 Wi-Fi 列表时，只扫 2.4/5 GHz 信道（~2 s < 5 s AWDL 邻居超时）。
        uint32_t kept = 0;
        for (uint32_t i = 0; i < frequencies; ++i) {
            if (mhz[i] > 0 && mhz[i] < 5925u)
                mhz[kept++] = mhz[i];
        }
        frequencies = kept;
        if (frequencies == 0 && hw_chans) {
            const int nCh = nw_wifi_channels_get(hw_chans, NW_WIFI_CHANNELS_MAX, nullptr);
            for (int i = 0; i < nCh && frequencies < SHENG_WIFI_SCAN_FREQUENCIES; ++i) {
                const nw_wifi_channel &ch = hw_chans[i];
                if (ch.freq_mhz > 0 && ch.freq_mhz < 5925u && !(ch.flags & (NW_CHAN_DISABLED | NW_CHAN_NO_20MHZ)))
                    mhz[frequencies++] = ch.freq_mhz;
            }
        }
    }
    const bool cover = hw_chans && joinCoverageEligible(type == kScanReqMultiple, scanType,
            link == ShengWifiLinkNone, awdlCoex,
            __atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) != 0, frequencies,
            __atomic_load_n(&gJoinCoverageDone, __ATOMIC_ACQUIRE) != 0);
    bool checkedChannels = false;
    if (cover) {
        const int n = nw_wifi_channels_get(hw_chans, NW_WIFI_CHANNELS_MAX, nullptr);
        checkedChannels = n > 0;
        frequencies = joinCoverage(mhz, frequencies, hw_chans, n,
                                   NW_CHAN_DISABLED | NW_CHAN_NO_20MHZ | NW_CHAN_RADAR);
    }
    const bool merged = __atomic_load_n(&gScanning, __ATOMIC_ACQUIRE) != 0;
    gScanning = 1;
    gScanCursor = 0;
    static unsigned airScans;
    gResultsShown = link == ShengWifiLinkNone && airScans++ < 3 ? 0 : 24;   // the ring buffer is small
    const int result = nw_wifi_scan_frequencies(ssid && ssidLength && ssidLength <= 32 ? ssid : nullptr,
                                                ssid && ssidLength <= 32 ? ssidLength : 0, frequencies ? mhz : nullptr, frequencies);
    if (result) {
        __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
        return ENETDOWN;
    }
    if (!merged) {
        if (checkedChannels)
            __atomic_store_n(&gJoinCoverageDone, 1u, __ATOMIC_RELEASE);
        sheng_wifi_air_mark(&gAir, mhz, frequencies, now);
        if (link == ShengWifiLinkNone)
            __atomic_store_n(&gLastUnassocAirScanMs, now, __ATOMIC_RELAXED);
    }
    x1e_wifi_wake();
    return 0;
}

int associate(apple80211req &rq)
{
    assoc_parameters a{};
    struct Clear { assoc_parameters &p; ~Clear() { memset(&p, 0, sizeof p); } } clear{a};
    uint32_t auth_lower = 0, auth_upper = 0;
    int error = copy_association(rq, a, auth_lower, auth_upper);
    if (error)
        return error;
    log("a80211: join request: layout %u, ssid \"%.*s\", auth %#x/%#x, key length %u, cipher %u, flags %#x\n", rq.req_len,
        static_cast<int>(a.ssid_length <= 32 ? a.ssid_length : 32), reinterpret_cast<const char *>(a.ssid),
        auth_lower, auth_upper, a.key_length, a.key_cipher, a.key_flags);
    if (!a.ssid_length || a.ssid_length > 32 || a.key_length > 64)
        return EINVAL;
    // Open networks, WPA/WPA3 passphrases (cipher 10, 8..64 bytes) and a 32-byte PMK (cipher 6).
    if (a.key_length && !((a.key_cipher == 6 && a.key_length == 32) || (a.key_cipher == 10 && a.key_length >= 8 && a.key_length <= 64)))
        return EINVAL;
    const bool hasBssid = (a.bssid[0] | a.bssid[1] | a.bssid[2] | a.bssid[3] | a.bssid[4] | a.bssid[5]) != 0;
    const bool hasKey = a.key_length != 0;
    if (!gPower)
        return ENETDOWN;
    gUserActed = true;   // from here the menu owns the radio
    nw_wifi_status current;
    nw_wifi_status_get(&current);
    if (current.state >= NW_STA_AUTH) {
        log("a80211: switching network: leaving state %u first\n", current.state);
        gBoardJoin = false;
        error = drain_leave();
        if (error)
            return error;
        if (!gPower)
            return ENETDOWN;
    }
    char pass[65];
    memset(pass, 0, sizeof pass);
    unsigned keyLength = a.key_length;
    if (hasKey && a.key_cipher == 6) {   // the daemon derived the PMK: the supplicant takes it as 64 hex digits
        static const char hex[] = "0123456789abcdef";
        for (int i = 0; i < 32; i++) {
            pass[2 * i] = hex[a.key[i] >> 4];
            pass[2 * i + 1] = hex[a.key[i] & 15];
        }
        keyLength = 64;
    } else if (hasKey) {
        memcpy(pass, a.key, a.key_length);
    }
    gAssocResult = kAssocPending;
    gAssocModern = rq.req_len == sizeof(assoc_request27);
    gLinkSuppressed = false;
    gBoardJoin = false;
    remember_link_identity(a.ssid, static_cast<uint8_t>(a.ssid_length), hasBssid ? a.bssid : nullptr);
    if (!hasBssid) {
        nw_bss_info b;
        if (find_bss_by_ssid(a.ssid, static_cast<uint8_t>(a.ssid_length), b))
            remember_link_identity(nullptr, 0, b.bssid);
    }
    __atomic_store_n(&gJoinPending, true, __ATOMIC_RELEASE);
    log("a80211: join from the menu: layout %u, ssid length %u, bssid given %d, key length %u cipher %u\n", rq.req_len,
        a.ssid_length, hasBssid, a.key_length, a.key_cipher);
    gKeyed = hasKey;
    gAuthUpper = hasKey ? auth_upper : 0;
    gUsedPassphrase = hasKey && a.key_cipher == 10;
    const int r = nw_wifi_connect(a.ssid, a.ssid_length, hasBssid ? a.bssid : nullptr, hasKey ? pass : nullptr, hasKey ? keyLength : 0);
    if (!r) {
        x1e_wifi_wake();
    } else {
        gAuthUpper = 0;
        gUsedPassphrase = false;
        gAssocResult = kAssocFailed;
        __atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE);
    }
    memset(pass, 0, sizeof pass);
    return r ? EINVAL : 0;
}

int apple80211(bool set, apple80211req &rq)
{
    nw_wifi_status st;
    visible_status(st);
    const int type = rq.req_type;
    struct OutBuf {
        union { uint8_t raw[5120]; channels_list chans; scan_result res; };   // the largest answer is 4824 bytes
        nw_wifi_channel hw_chans[NW_WIFI_CHANNELS_MAX];
    };
    OutBuf *outp = static_cast<OutBuf *>(IOMallocData(sizeof(OutBuf)));
    if (!outp)
        return ENOMEM;
    memset(outp, 0, sizeof(OutBuf));
    struct Free { OutBuf *p; ~Free() { IOFreeData(p, sizeof(OutBuf)); } } freeOut{outp};
    OutBuf &out = *outp;
    uint32_t *w = reinterpret_cast<uint32_t *>(out.raw);
    if (set) {
        switch (type) {
        case kPower: {
            uint32_t in[6];
            if (copy_in(rq, in, sizeof in))
                return EFAULT;
            const bool on = in[2] != 0;
            nw_wifi_status raw;
            nw_wifi_status_get(&raw);
            const x1e_a80211_power_action action =
                x1e_a80211_classify_power_set(on, gPower, raw.state == NW_STA_OFF);
            if (action == X1E_POWER_NOOP_ALREADY_ON) {
                log("a80211: power set 1 (already on, state=%u; skipped nw_wifi_power)\n", raw.state);
                if (raw.state < NW_STA_AUTH)
                    gLinkSuppressed = false;
                x1e_wifi_awdl_radio_power(1);
                x1e_wifi_wake();
                post_event(kEvPowerChanged, nullptr, 0);
                return 0;
            }
            if (action == X1E_POWER_NOOP_ALREADY_OFF) {
                log("a80211: power set 0 (already off; skipped nw_wifi_power)\n");
                gLinkSuppressed = true;
                cancel_scan_cache_updated();
                x1e_wifi_awdl_radio_power(0);
                post_event(kEvPowerChanged, nullptr, 0);
                return 0;
            }
            log("a80211: power set %u\n", on);
            if (action == X1E_POWER_TURN_OFF) {
                // 4.33 log: airportd itself switches the radio off and on 2 ms after its ignored leave (128.310 s); that
                // used to end the board's join for good (and the SSH link). Off only pauses it: power on resumes it,
                // until the menu joins a network (gUserActed).
                gPowerCycles++;
                const bool board = gBoardJoin;
                gBoardJoin = false;
                gLinkSuppressed = true;
                gAuthUpper = 0;
                gUsedPassphrase = false;
                gAssocResult = kAssocFailed;
                __atomic_store_n(&gJoinPending, false, __ATOMIC_RELEASE);
                if (gConnStateLock) {
                    IOLockLock(gConnStateLock);
                    gConnTracker.onDisconnected();
                    IOLockUnlock(gConnStateLock);
                } else {
                    gConnTracker.onDisconnected();
                }
                nw_wifi_disconnect();
                post_link_down(false, 0);
                cancel_scan_cache_updated();
                log("a80211: radio off (%s)\n", board ? "the board's join pauses until power on" : "no board join");
            } else {
                gLinkSuppressed = false;
            }
            if (!on)
                __atomic_store_n(&gJoinCoverageDone, 0u, __ATOMIC_RELEASE);
            gPower = on;
            nw_wifi_power(on);
            x1e_wifi_awdl_radio_power(on ? 1 : 0);
            x1e_wifi_wake();
            post_event(kEvPowerChanged, nullptr, 0);
            return 0;
        }
        case kScanReq: case kScanReqMultiple: return scan(rq, out.raw, out.hw_chans, st);
        case kAssociate: return associate(rq);
        case kDisassociate: case kDeauth:
            log("a80211: leave request %d\n", type);
            leave();
            return 0;
        case kScanCacheClear: case kLocale: case kCountryCode: case kPowerSave: case kAuthType: case kCipherKey: case kAbortScan:
            return 0;
        case kAfterJoin450: {
            // 4.33b: airportd sends 450 (56 bytes, ioctl) ~4 s after every association and gives up the join when it is
            // refused ("Failed to associate ... -3903" on the WPA/WPA2 networks). Accepted and logged so join completes.
            uint8_t b[64];
            const uint32_t n = rq.req_len < sizeof b ? rq.req_len : static_cast<uint32_t>(sizeof b);
            if (n && !copy_in(rq, b, n)) {
                char hex[3 * 64 + 1];
                for (uint32_t i = 0; i < n; i++)
                    snprintf(hex + 3 * i, 4, "%02x ", b[i]);
                static unsigned shown;
                if (shown++ < 12)
                    log("a80211: set %d accepted (%u bytes): %s\n", type, rq.req_len, hex);
            }
            return 0;
        }
        case kProtocolCleanupComplete: {
            // 26C62 IPConfiguration _WiFiAcknowledgeConnectionID -> Apple80211Set(560, &conn_id, 4).
            uint32_t ackedConnId = 0u;
            if (rq.req_len < sizeof(ackedConnId) || !rq.req_data)
                return EINVAL;
            if (copy_in(rq, &ackedConnId, sizeof(ackedConnId)))
                return EFAULT;
            uint32_t count = 0u;
            if (gConnStateLock) {
                IOLockLock(gConnStateLock);
                gConnTracker.onProtocolCleanupComplete(ackedConnId);
                count = gConnTracker.cleanupAckCount;
                IOLockUnlock(gConnStateLock);
            } else {
                gConnTracker.onProtocolCleanupComplete(ackedConnId);
                count = gConnTracker.cleanupAckCount;
            }
            if (count <= 16u)
                log("a80211: protocol cleanup complete ack conn_id=%u (count=%u)\n", ackedConnId, count);
            return 0;
        }
        default: {
            if (x1e_wifi_ioctl::isKnownBenignSetIoctl(type))
                return 0;
            // Never silently swallow genuinely unknown SET IOCTLs in strict mode;
            // return EOPNOTSUPP (overridable via x1e-wifi-strict-set=0) with rate-limited debug stats.
            static x1e_wifi_ioctl::UnknownSetIoctlStats sUnknownSetStats{};
            bool shouldLog = false;
            uint64_t totalRej = 0ULL;
            if (gConnStateLock) {
                IOLockLock(gConnStateLock);
                shouldLog = sUnknownSetStats.recordAndShouldLog(type);
                totalRej = sUnknownSetStats.totalRejected;
                IOLockUnlock(gConnStateLock);
            } else {
                shouldLog = sUnknownSetStats.recordAndShouldLog(type);
                totalRej = sUnknownSetStats.totalRejected;
            }
            const bool strict = (__atomic_load_n(&gStrictSetIoctl, __ATOMIC_RELAXED) != 0u);
            const int rc = x1e_wifi_ioctl::resolveUnknownSetErrno(strict, EOPNOTSUPP);
            if (shouldLog)
                log("a80211: unknown set type %d len %u val %d -> %s (strict=%u rejected=%llu)\n",
                    type, rq.req_len, rq.req_val, rc ? "EOPNOTSUPP" : "0",
                    strict ? 1u : 0u, static_cast<unsigned long long>(totalRej));
            return rc;
        }
        }
    }
    switch (type) {
    case kPower: w[0] = 1; w[1] = 1; w[2] = gPower && st.state != NW_STA_OFF ? 1 : 0; return copy_out(rq, w, 24);
    case kState: return answer_value(rq, static_cast<uint32_t>(gPower ? map_state(st.state) : 0));
    case kOpMode: return answer_value(rq, 1);   // station
    case kAuthType: {
        uint32_t authUpper = 0;
        if (gKeyed && st.state >= NW_STA_ASSOC) {
            if (gAuthUpper == kAuthUpperWpa3Sae || gAuthUpper == kAuthUpperWpa3FtSae) {
                authUpper = gAuthUpper;
            } else {
                nw_bss_info b;
                bool has_psk = false, has_sae = false;
                if (find_bss_by_bssid(st.bssid, b))
                    parse_bss_rsn_akms(b.ie, b.ie_len, has_psk, has_sae);
                authUpper = (has_sae && (!has_psk || gUsedPassphrase)) ? kAuthUpperWpa3Sae : kAuthUpperWpa2Psk;
            }
        }
        w[0] = 1; w[1] = 1; w[2] = authUpper; w[3] = 0;
        return copy_out(rq, w, 16);
    }
    case kPowerSave: return answer_value(rq, 0);
    case kCardCaps:
        sheng_wifi_caps_fill(out.raw);
        // 4.33f: TKIP/WPA1 (1, 12, 13, 15).
        // 4.39 W12: MFP/802.11w (48 = byte 6 bit 0) and WPA3-SAE (75 = byte 9 bit 3),
        // confirmed against macOS 27.2.1 Apple80211Associate2 (_getMFPCaps / Apple80211IsAuthSelAllowed)
        // and airportd ([caps containsObject:@(75)]).
        {
            static const unsigned kExtraCaps[] = {1, 12, 13, 15, 48, 75};
            for (const unsigned bit : kExtraCaps)
                out.raw[bit / 8] |= static_cast<uint8_t>(1u << (bit % 8));
        }
        if (!__atomic_exchange_n(&gDriverAvailablePosted, true, __ATOMIC_ACQ_REL)) {
            driver_availability_event ev{};
            ev.available = 1;
            post_event(kEvDriverAvailable, &ev, sizeof ev);
        }
        return answer_bytes(rq, out.raw, kCardCapsBytes);
    case kPhyMode: { // {version, supported, active}: 0x2 a, 0x4 b, 0x8 g, 0x10 n, 0x80 ac, 0x100 ax, 0x200 be
        w[0] = 1;
        w[1] = X1E_PHY_MODE_SUPPORTED_WCN7850;
        uint32_t active = 0;
        if (st.state == NW_STA_UP) {
            nw_bss_info b;
            uint32_t bw = 0x2;
            if (find_bss_by_bssid(st.bssid, b))
                parse_bss_phy_and_width(b.ie, b.ie_len, st.freq_mhz, active, bw);
            else
                active = st.freq_mhz >= 5925u ? 0x100u : st.freq_mhz >= 4900u ? 0x80u : 0x10u;
        }
        w[2] = active;
        return copy_out(rq, w, 12);
    }
    case kSsid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.ssid, st.ssid_len);
    case kBssid: if (st.state < NW_STA_ASSOC) return ENOENT; return answer_bytes(rq, st.bssid, 6);
    case kChannel: {
        if (st.state < NW_STA_AUTH) return ENOENT;
        w[0] = 1;
        uint32_t phy = 0, bw = kChanWidth20;
        nw_bss_info b;
        if (find_bss_by_bssid(st.bssid, b))
            parse_bss_phy_and_width(b.ie, b.ie_len, st.freq_mhz, phy, bw);
        const int cnt = nw_wifi_channels_get(out.hw_chans, NW_WIFI_CHANNELS_MAX, nullptr);
        fill_channel(*reinterpret_cast<channel *>(out.raw + 4), st.freq_mhz, bw,
                     channel_extra_flags(st.freq_mhz, out.hw_chans, cnt));
        return copy_out(rq, w, 16);
    }
    case kRssi: case kNoise: {   // {version, radios, unit (dBm), per chain[4], aggregate, extension per chain[4], aggregate}
        if (type == kRssi && st.state != NW_STA_UP) return ENOENT;
        const uint32_t v = static_cast<uint32_t>(type == kRssi ? static_cast<int32_t>(st.signal_dbm) : -95);
        w[0] = 1; w[1] = 1; w[2] = 0;
        for (int i = 3; i < 13; i++) w[i] = v;
        return copy_out(rq, w, 13 * 4);
    }
    case kRate: return answer_value(rq, st.state == NW_STA_UP ? st.tx_rate_100kbps / 10 : 0);
    case kTxPower: return answer_value(rq, 15);
    case kDriverVersion: case kHardwareVersion:
        strlcpy(reinterpret_cast<char *>(out.raw), type == kDriverVersion ? "X1EWifi (Ath12kWifi)" : "Qualcomm WCN7850", 256);
        return copy_out(rq, out.raw, 256);
    case kCountryCode: { char cc[3]; country(cc); return answer_bytes(rq, cc, 3); }
    case kAssociateResult: return answer_value(rq, static_cast<uint32_t>(gAssocResult));
    case kSupportedChannels: case kHwSupportedChannels: {
        char cc[3] = {};
        const int cnt = nw_wifi_channels_get(out.hw_chans, NW_WIFI_CHANNELS_MAX, cc);
        const bool hw_all = (type == kHwSupportedChannels);
        unsigned n2g = 0, n5g = 0, ndfs = 0, n6g = 0;
        build_channel_list(out.chans, out.hw_chans, cnt, hw_all, n2g, n5g, ndfs, n6g);
        static uint32_t last_sig[2] = {};
        const uint32_t sig = (static_cast<uint32_t>(static_cast<uint8_t>(cc[0])) << 24) |
                             (static_cast<uint32_t>(static_cast<uint8_t>(cc[1])) << 16) |
                             ((out.chans.count & 0xffu) << 8) | ((ndfs & 0xfu) ^ ((n6g & 0xfu) << 4));
        if (last_sig[hw_all ? 1 : 0] != sig) {
            last_sig[hw_all ? 1 : 0] = sig;
            log("a80211: %s channels (cc=%s): %u entries (2g=%u 5g=%u dfs=%u 6g=%u)\n",
                hw_all ? "hw" : "reg", cc[0] ? cc : "00", out.chans.count, n2g, n5g, ndfs, n6g);
        }
        return copy_out(rq, &out.chans, sizeof out.chans);
    }
    case kScanResult: {
        nw_bss_info b;
        const int count = nw_wifi_bss_count();
        do {
            if (gScanCursor >= static_cast<unsigned>(count) || nw_wifi_bss_get(static_cast<int>(gScanCursor), &b)) {
                gScanCursor = 0;
                return EIO;   // past the last record
            }
            gScanCursor++;
        } while (sheng_wifi_held_stale(b.age_ms));
        const int chan_cnt = nw_wifi_channels_get(out.hw_chans, NW_WIFI_CHANNELS_MAX, nullptr);
        fill_result(out.res, b, rq.req_len, out.hw_chans, chan_cnt);
        if (gResultsShown < 24) {
            ++gResultsShown;
            log("a80211: scan result %u: %u MHz %d dBm \"%.*s\"\n", gScanCursor, b.freq_mhz, b.signal_dbm, b.ssid_len,
                reinterpret_cast<const char *>(b.ssid));
        }
        return copy_out(rq, &out.res, sizeof out.res);
    }
    case kCurrentNetwork: {
        if (st.state < NW_STA_ASSOC) return ENOENT;
        nw_bss_info b{};
        bool found = false;
        for (int i = 0, n = nw_wifi_bss_count(); i < n; i++) {
            if (!nw_wifi_bss_get(i, &b) && !memcmp(b.bssid, st.bssid, 6)) {
                found = true;
                break;
            }
        }
        if (!found && st.ssid_len)
            found = find_bss_by_ssid(st.ssid, st.ssid_len, b);
        if (!found) {
            memset(&b, 0, sizeof b);
            if (bssid_valid(st.bssid))
                memcpy(b.bssid, st.bssid, 6);
            b.ssid_len = st.ssid_len <= 32 ? st.ssid_len : 32;
            memcpy(b.ssid, st.ssid, b.ssid_len);
            b.freq_mhz = st.freq_mhz;
            b.signal_dbm = st.signal_dbm;
            log("a80211: current network not in scan cache; built from link state (ssid len %u, freq %u)\n",
                b.ssid_len, b.freq_mhz);
        } else if (st.ssid_len) {
            b.ssid_len = st.ssid_len <= 32 ? st.ssid_len : 32;
            memcpy(b.ssid, st.ssid, b.ssid_len);
        }
        const int chan_cnt = nw_wifi_channels_get(out.hw_chans, NW_WIFI_CHANNELS_MAX, nullptr);
        fill_result(out.res, b, rq.req_len, out.hw_chans, chan_cnt);
        out.res.rssi = st.signal_dbm;
        out.res.snr = st.signal_dbm > -95 && st.signal_dbm < 0 ? static_cast<int16_t>(st.signal_dbm + 95) : 0;
        return copy_out(rq, &out.res, sizeof out.res);
    }
    case kColocatedNetworkScopeId:
        // 26C62 IPConfiguration WiFiInfoCreate: normal non-colocated APs MUST return ENOENT.
        return ENOENT;
    case kDeviceTypeInDhcpAllow:
        // 26C62 IO80211.framework reads rq.req_val (NOT req_data!); allow DHCP device type reporting.
        rq.req_val = 1;
        rq.req_len = 0;
        return 0;
    case kConnectionId: {
        // 26C62 IO80211.framework expects req_data + req_len == 4 (uint32_t monotonic session ID).
        if (!rq.req_data || rq.req_len < sizeof(uint32_t))
            return EINVAL;
        uint32_t connId = 0u;
        const bool visibleAssoc = (st.state >= NW_STA_ASSOC);
        if (gConnStateLock) {
            IOLockLock(gConnStateLock);
            if (st.state == NW_STA_UP && !gConnTracker.associated)
                (void)gConnTracker.onAssociated(st.bssid);
            connId = gConnTracker.currentConnectionId(visibleAssoc);
            IOLockUnlock(gConnStateLock);
        } else {
            if (st.state == NW_STA_UP && !gConnTracker.associated)
                (void)gConnTracker.onAssociated(st.bssid);
            connId = gConnTracker.currentConnectionId(visibleAssoc);
        }
        return answer_bytes(rq, &connId, sizeof(connId));
    }
    default: return EOPNOTSUPP;
    }
}

int handle(unsigned long cmd, apple80211req &rq, bool viaClient)
{
    if (cmd != X1E_SIOCGA80211 && cmd != X1E_SIOCSA80211)
        return EOPNOTSUPP;
    const uint32_t len = rq.req_len;
    const int32_t val = rq.req_val;
    const bool set = cmd == X1E_SIOCSA80211;
    const int e = apple80211(set, rq);
    // Every request with its answer for the first 120, after that the first of each type, the first error of each type, every
    // set except scans (unknown sets included: they are accepted, see apple80211) and every association result.
    const int type = rq.req_type;
    const bool first = type >= 0 && type < 256 && !(gLogged[type / 32] & (1u << (type % 32)));
    if (type >= 0 && type < 256)
        gLogged[type / 32] |= 1u << (type % 32);
    // 4.33: the first 300 lines went by before airportd's join, and the error answers were not shown.
    const bool scanReq = type == kScanReq || type == kScanReqMultiple;
    static uint32_t errLogged[256 / 32];
    bool firstError = false;
    if (e && type >= 0 && type < 256 && !(errLogged[type / 32] & (1u << (type % 32)))) {
        errLogged[type / 32] |= 1u << (type % 32);
        firstError = true;
    }
    if (gRequests < 120 || first || firstError || (set && !scanReq) || (type == kAssociateResult)) {
        ++gRequests;
        log("a80211: req %u %s %s type %d len %u val %d -> %d (len %u val %d)\n", gRequests, viaClient ? "uc" : "ioctl",
            set ? "set" : "get", type, len, val, e, rq.req_len, rq.req_val);
    }
    return e;
}

}  // namespace

// ---- entry points for X1EWifi.cpp (filled into X1EWifiEthernetOps) and its worker events

// SYSCTL_OID_MANUAL, as X1EWifi.cpp's: SYSCTL_PROC marks the node permanent, and registering a permanent node after boot
// panics ("Use sysctl_register_oid_early to register permanent nodes", 4.33d).
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_a80211_log, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED, nullptr, 0, ring_sysctl,
                  "", "X1E W6: Apple80211 request log (airportd <-> driver)");

extern "C" void x1e_a80211_driver_available(void)
{
    driver_availability_event ev{};
    ev.available = 1;
    __atomic_store_n(&gDriverAvailablePosted, true, __ATOMIC_RELEASE);
    post_event(kEvDriverAvailable, &ev, sizeof ev);
}

extern "C" void x1e_a80211_init(void)
{
    gRing = static_cast<char *>(IOMallocData(kRingBytes));
    gRingLock = IOSimpleLockAlloc();
    x1e_wifi_scan_cache_notify_init(&gScanCacheNotify);
    gScanCacheLock = IOSimpleLockAlloc();
    gScanCacheEv = thread_call_allocate(scan_cache_updated_cb, nullptr);
    gConnStateLock = IOLockAlloc();
    sysctl_register_oid(&sysctl__debug_x1e_wifi_a80211_log);
    PE_parse_boot_argn("x1e-wifi-aj", &gMode, sizeof gMode);
    PE_parse_boot_argn("x1e-wifi-strict-set", &gStrictSetIoctl, sizeof gStrictSetIoctl);
    log("a80211: Apple80211 requests served on en0; board join mode x1e-wifi-aj=%u strict-set=%u\n",
        gMode, gStrictSetIoctl);
}

// The ioctl on en0: the 40-byte request is a kernel copy, its data is in the caller's address space.
extern "C" int x1e_a80211_ioctl(unsigned long cmd, void *req)
{
    if (!req)
        return EINVAL;
    apple80211req *rq = static_cast<apple80211req *>(req);
    rq->req_kernel = 0;
    return handle(cmd, *rq, false);
}

// The same request from en0's user client: its data in a kernel buffer of `capacity` bytes.
extern "C" int x1e_a80211_kernel(unsigned long cmd, void *req, void *buffer, uint32_t capacity)
{
    if (!req)
        return EINVAL;
    apple80211req rq;
    memcpy(&rq, req, sizeof rq);
    rq.req_kernel = 1;
    rq.req_data = reinterpret_cast<user_addr_t>(buffer);
    if (rq.req_len > capacity)
        rq.req_len = capacity;
    if (!rq.req_len)
        rq.req_data = 0;
    const int e = handle(cmd, rq, true);
    static_cast<apple80211req *>(req)->req_val = rq.req_val;
    static_cast<apple80211req *>(req)->req_len = rq.req_len;
    return e;
}

// Whether the worker may (still) join join.txt's network on its own.
extern "C" bool x1e_a80211_board_join_allowed(void)
{
    return gMode != 0 && gPower && !gUserActed;
}
// The worker asked to join join.txt's network.
extern "C" void x1e_a80211_board_join_started(bool keyed)
{
    gBoardJoin = true;
    gKeyed = keyed;   // 4.33 photo: without it the menu showed the WPA2 join as "Security: None / Weak Security"
    gLinkSuppressed = false;
}

extern "C" void x1e_a80211_scan_done(void)
{
    __atomic_store_n(&gScanning, 0u, __ATOMIC_RELEASE);
    gScanCursor = 0;
    post_event(kEvScanDone, nullptr, 0);
    schedule_scan_cache_updated();
}

extern "C" void x1e_a80211_connect_done(int result)
{
    if (!gPower || gLinkSuppressed) {
        log("a80211: join completion %d ignored after an explicit leave\n", result);
        return;
    }
    nw_wifi_status snapshot;
    nw_wifi_status_get(&snapshot);
    if (result == NW_RES_OK && snapshot.state != NW_STA_UP) {
        log("a80211: authorization without an active link ignored\n");
        return;
    }
    gAssocResult = result == NW_RES_OK ? kAssocOk : result == NW_RES_BAD_KEY ? kAssocBadKey : result == NW_RES_TIMEOUT ? kAssocTimeout : kAssocFailed;
    if (result == NW_RES_OK) {
        if (gConnStateLock) {
            IOLockLock(gConnStateLock);
            (void)gConnTracker.onAssociated(snapshot.bssid);
            IOLockUnlock(gConnStateLock);
        } else {
            (void)gConnTracker.onAssociated(snapshot.bssid);
        }
    }
    const bool pending = __atomic_exchange_n(&gJoinPending, false, __ATOMIC_ACQ_REL);
    if (result == NW_RES_OK) {
        if (snapshot.ssid_len && snapshot.ssid_len <= sizeof gLinkSsid)
            remember_link_identity(snapshot.ssid, snapshot.ssid_len, nullptr);
        if (bssid_valid(snapshot.bssid))
            memcpy(gLinkBssid, snapshot.bssid, 6);
        nw_bss_info b;
        if (bssid_valid(gLinkBssid) && find_bss_by_bssid(gLinkBssid, b)) {
            if (!gLinkSsidLen && b.ssid_len)
                remember_link_identity(b.ssid, b.ssid_len, nullptr);
        } else if (!bssid_valid(gLinkBssid) && gLinkSsidLen && find_bss_by_ssid(gLinkSsid, gLinkSsidLen, b)) {
            memcpy(gLinkBssid, b.bssid, 6);
        }
        log("a80211: link up ssid \"%.*s\" length %u, bssid %02x:%02x:%02x:%02x:%02x:%02x, freq %u\n",
            static_cast<int>(gLinkSsidLen), reinterpret_cast<const char *>(gLinkSsid), gLinkSsidLen,
            gLinkBssid[0], gLinkBssid[1], gLinkBssid[2], gLinkBssid[3], gLinkBssid[4], gLinkBssid[5], snapshot.freq_mhz);
    } else {
        forget_link_identity();
    }
    post_link(result == NW_RES_OK);
    if (pending)
        post_association_result();
    if (result == NW_RES_OK) {
        post_event(kEvSsidChanged, nullptr, 0);
        post_event(kEvBssidChanged, nullptr, 0);
        link_signal(snapshot.signal_dbm);
    }
}

extern "C" void x1e_a80211_link_lost(int reason)
{
    if (gConnStateLock) {
        IOLockLock(gConnStateLock);
        gConnTracker.onDisconnected();
        IOLockUnlock(gConnStateLock);
    } else {
        gConnTracker.onDisconnected();
    }
    gAssocResult = kAssocFailed;
    gBoardJoin = false;
    gAuthUpper = 0;
    gUsedPassphrase = false;
    post_link_down(true, reason);
}

extern "C" void x1e_a80211_link_update(const nw_wifi_status *status)
{
    if (!gPower || gLinkSuppressed || !status || status->state != NW_STA_UP || status->signal_dbm >= 0)
        return;
    link_signal(status->signal_dbm);
}
