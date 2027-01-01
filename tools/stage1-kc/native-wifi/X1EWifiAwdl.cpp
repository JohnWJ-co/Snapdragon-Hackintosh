// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. Ported from UniXNU-sheng/package/WifiAwdl.cpp for X1EWifi.
//
// macOS software AWDL (awdl0) kernel glue: attaches to X1EEthernet's awdl0
// controller via callPlatformFunction(kX1EAwdlAttachFunction), bridges Apple80211
// AWDL IOCTLs & BSD mbuf TX/RX to Ath12kWifi's nw_wifi_awdl_* ABI, propagates
// 2.4 GHz ch 6 coexistence to X1EBluetooth via X1EPlatformShared, and guarantees
// synchronous (<50 ms) sleep quiesce on kIOMessageSystemWillSleep and kPower(0).

#include "X1EWifiAwdl.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOService.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <libkern/c++/OSString.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_event.h>
#include <sys/kpi_mbuf.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <net/kpi_interface.h>
#include <net/if_dl.h>
#include <net/if_types.h>
extern "C" {
#include <net/bpf.h>
#include "nw_abi.h"
#include "nw_awdl_bridge.h"
}
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include "X1EWifiEthernet.h"
#include "WifiAwdlCore.h"
#include "../native-display/X1EPlatformShared.h"

extern "C" void x1e_wifi_wake(void);
extern "C" void x1e_wifi_log(const char *line);
extern "C" int x1e_awdl_kev_post(struct kev_msg *) __asm__("_kev_post_msg");
// KERNEL_PRIVATE in <net/kpi_interface.h>; signatures as in bsd/net/kpi_interface.c.
extern "C" errno_t ifnet_notice_node_presence(ifnet_t ifp, struct sockaddr *sa, int32_t rssi, int lqm, int npm,
                                              u_int8_t srvinfo[48]);
extern "C" errno_t ifnet_notice_node_absence(ifnet_t ifp, struct sockaddr *sa);

namespace {

struct apple80211req_awdl {
    char req_if_name[16];
    int32_t req_type;
    int32_t req_val;
    uint32_t req_len;
    uint32_t req_kernel;
    user_addr_t req_data;
};
static_assert(sizeof(apple80211req_awdl) == 40 && __builtin_offsetof(apple80211req_awdl, req_data) == 32,
              "apple80211req layout");

X1EAwdlEthernetOps gAwdlEthOps = {};
volatile bool gAwdlEthAttached = false;

IOLock *gAwdlLock = nullptr;
volatile bool gAwdlStarted = false;
sheng_awdl_ioctl_state *gAwdlState = nullptr;
// IPv6 neighbours on awdl0 (see struct sheng_awdl_nodes). gAwdlNodeLock may be taken while gAwdlLock is held
// (POST_PRESENCE_DONE), never the other way round, and no driver call or KPI runs under it.
IOLock *gAwdlNodeLock = nullptr;
sheng_awdl_nodes *gAwdlNodes = nullptr;
uint32_t gAwdlNodeLogCount = 0;
constexpr uint32_t kAwdlDiagLogLimit = 64u;
uint32_t gAwdlLogged[1024 / 32] = {};
uint32_t gAwdlCtrlLogCount = 0;
uint32_t gAwdlStateLogCount = 0;
uint32_t gAwdlTxCount = 0, gAwdlTxDrop = 0, gAwdlRxCount = 0, gAwdlRxDrop = 0;
uint32_t gAwdlAfRxCount = 0, gAwdlAfRxDrop = 0;
volatile uint32_t gAwdlCoex2g = 0;
// 硬件高速数据面（dp_mode >= 1）直连 3-Ring TCL 支持标准 1500 B MTU；仅回退 offchan (dp_mode=0) 时降为 1452 B。
uint32_t gAwdlTargetMtu = 1500u;
uint32_t gAwdlTxp0 = 0u;
uint32_t gAwdlTxp1 = 0u;
uint32_t gAwdlDpMode = 1u;
uint32_t gLastDataPackets = 0;
uint64_t gLastDataMoveMs = 0;

bool isKeyAwdlCtrlType(int32_t type)
{
    switch (type) {
    case SHENG_A80211_AWDL_SYNC_ENABLED:   // 117
    case SHENG_A80211_AWDL_SERVICE_PARAMS: // 119
    case SHENG_A80211_AWDL_PEER_SVC_REQ:   // 120
    case SHENG_A80211_AWDL_OOB_REQ:        // 149
    case SHENG_A80211_AWDL_SERVICES:       // 162
    case SHENG_A80211_AWDL_PEER_TRAFFIC:   // 164
    case SHENG_A80211_AWDL_OPER_MODE:      // 217
    case SHENG_A80211_AWDL_OOB_AUTO_REQ:   // 225
    case SHENG_A80211_AWDL_TX_ACTION:      // 229 (AWDL_ADVERTISERS)
        return true;
    default:
        return false;
    }
}

void awdlLog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void awdlLog(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    x1e_wifi_log(line);
}

ifnet_t awdlIfnet()
{
    return (gAwdlEthAttached && gAwdlEthOps.ifnet) ? gAwdlEthOps.ifnet() : nullptr;
}

void postAwdlEvent(void *, uint32_t code, const void *payload, size_t length)
{
    if (code != SHENG_A80211_EV_AWDL_AF_RX) {
        char name[16] = "awdl0";
        struct kev_msg msg;
        memset(&msg, 0, sizeof(msg));
        msg.vendor_code = KEV_VENDOR_APPLE;
        msg.kev_class = 6;
        msg.kev_subclass = 1;
        msg.event_code = code;
        msg.dv[0].data_length = sizeof(name);
        msg.dv[0].data_ptr = name;
        if (payload && length > 0) {
            msg.dv[1].data_length = static_cast<uint32_t>(length);
            msg.dv[1].data_ptr = const_cast<void *>(payload);
        }
        const int error = x1e_awdl_kev_post(&msg);
        if (error)
            awdlLog("wifi-awdl: event %u bytes %u -> %d\n", code, static_cast<unsigned>(length), error);
    }
    if (gAwdlEthAttached && gAwdlEthOps.postEvent)
        gAwdlEthOps.postEvent(code, payload, length);
}

int opsConfigure(void *, int enable, uint32_t oper_mode, const uint8_t *mac)
{
    return nw_wifi_awdl_configure(enable, oper_mode, mac);
}

int opsSetChanseq(void *, const uint16_t *freqs, size_t count)
{
    return nw_wifi_awdl_set_chanseq(freqs, count);
}

void opsStatusGet(void *, struct nw_wifi_awdl_status *out)
{
    nw_wifi_awdl_status_get(out);
}

void opsCountryGet(void *, char cc[3])
{
    // Inspect cached AP beacons' 802.11d Country IE (id 7) first so CN social channels
    // (ch 6 + ch 149) take effect immediately, falling back to firmware regulatory alpha2.
    cc[0] = 'X';
    cc[1] = 'X';
    cc[2] = '\0';
    int best = -200;
    nw_bss_info b;
    for (int i = 0, n = nw_wifi_bss_count(); i < n; ++i) {
        if (nw_wifi_bss_get(i, &b) || b.signal_dbm <= best)
            continue;
        for (unsigned o = 0; o + 2u <= b.ie_len && o + 2u + b.ie[o + 1] <= b.ie_len; o += 2u + b.ie[o + 1]) {
            if (b.ie[o] == 7u && b.ie[o + 1] >= 2u &&
                b.ie[o + 2] >= 'A' && b.ie[o + 2] <= 'Z' &&
                b.ie[o + 3] >= 'A' && b.ie[o + 3] <= 'Z') {
                cc[0] = static_cast<char>(b.ie[o + 2]);
                cc[1] = static_cast<char>(b.ie[o + 3]);
                best = b.signal_dbm;
                break;
            }
        }
    }
    if (best == -200) {
        char fw[3] = {'X', 'X', '\0'};
        nw_wifi_channels_get(nullptr, 0, fw);
        if (fw[0] >= 'A' && fw[0] <= 'Z' && fw[1] >= 'A' && fw[1] <= 'Z') {
            cc[0] = fw[0];
            cc[1] = fw[1];
        }
    }
}

void opsSleepQuiesce(void *)
{
    nw_wifi_awdl_sleep_quiesce();
}

// On a Mac awdl0 stays active for as long as the radio is on. Following the AWDL schedule instead makes every AirDrop
// window a link change, which flushes the Bonjour records of all peers just when they are asked for.
void opsSetLink(void *, int up)
{
    if (gAwdlState && gAwdlState->power_on && !gAwdlState->sleeping)
        up = 1;
    static int lastUp = -1; // under gAwdlLock
    if (up == lastUp)
        return;
    lastUp = up;
    if (up != 0) {
        if (ifnet_t ifp = awdlIfnet()) {
            const uint32_t targetMtu = __atomic_load_n(&gAwdlTargetMtu, __ATOMIC_RELAXED);
            if (ifnet_mtu(ifp) != targetMtu)
                (void)ifnet_set_mtu(ifp, targetMtu);
        }
    }
    if (gAwdlEthAttached && gAwdlEthOps.link)
        gAwdlEthOps.link(up != 0 ? 1 : 0);
}

void opsWakeWorker(void *)
{
    x1e_wifi_wake();
}

int opsTxAction(void *, const uint8_t *dst_mac, uint32_t freq_mhz, const uint8_t *action_body, size_t len)
{
    return nw_wifi_awdl_tx_action(dst_mac, freq_mhz, action_body, len);
}

int opsSetServiceTlvs(void *, const uint8_t *tlvs, size_t len)
{
    return nw_wifi_awdl_set_service_tlvs(tlvs, len);
}

void opsPresenceDone(void *, const uint8_t mac[6])
{
    if (!gAwdlNodeLock || !gAwdlNodes || !mac)
        return;
    IOLockLock(gAwdlNodeLock);
    sheng_awdl_nodes_ppp_done(gAwdlNodes, mac);
    IOLockUnlock(gAwdlNodeLock);
}

// Hands queued neighbour events to the IPv6 stack. Call without gAwdlLock or gAwdlNodeLock held.
void drainAwdlNodes()
{
    if (!gAwdlNodeLock || !gAwdlNodes)
        return;
    sheng_awdl_node_event evs[SHENG_AWDL_MAX_NODE_EVENTS];
    IOLockLock(gAwdlNodeLock);
    const uint32_t n = sheng_awdl_nodes_take_events(gAwdlNodes, evs, SHENG_AWDL_MAX_NODE_EVENTS);
    const uint32_t drops = gAwdlNodes->event_drops;
    IOLockUnlock(gAwdlNodeLock);
    if (n == 0u)
        return;
    ifnet_t ifp = awdlIfnet();
    for (uint32_t i = 0; i < n; i++) {
        errno_t rc = ENXIO;
        if (ifp) {
            struct sockaddr_dl sdl;
            memset(&sdl, 0, sizeof(sdl));
            sdl.sdl_len = sizeof(sdl);
            sdl.sdl_family = AF_LINK;
            sdl.sdl_index = static_cast<u_short>(ifnet_index(ifp));
            sdl.sdl_type = IFT_ETHER;
            sdl.sdl_alen = 6;
            memcpy(LLADDR(&sdl), evs[i].mac, 6);
            if (evs[i].kind == SHENG_AWDL_NODE_PRESENT) {
                u_int8_t srvinfo[48];
                memset(srvinfo, 0, sizeof(srvinfo));
                rc = ifnet_notice_node_presence(ifp, reinterpret_cast<struct sockaddr *>(&sdl), evs[i].rssi, 100, 100, srvinfo);
            } else {
                rc = ifnet_notice_node_absence(ifp, reinterpret_cast<struct sockaddr *>(&sdl));
            }
        }
        uint32_t cur = __atomic_load_n(&gAwdlNodeLogCount, __ATOMIC_RELAXED);
        if (cur < kAwdlDiagLogLimit &&
            __atomic_compare_exchange_n(&gAwdlNodeLogCount, &cur, cur + 1u, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            awdlLog("wifi-awdl: node %s %02x:%02x:%02x:%02x:%02x:%02x rssi %d rc %d drops %u\n",
                    evs[i].kind == SHENG_AWDL_NODE_PRESENT ? "presence" : "absence",
                    evs[i].mac[0], evs[i].mac[1], evs[i].mac[2], evs[i].mac[3], evs[i].mac[4], evs[i].mac[5],
                    static_cast<int>(evs[i].rssi), static_cast<int>(rc), static_cast<unsigned>(drops));
        }
    }
}

const sheng_awdl_ops kAwdlOps = {
    nullptr,
    opsConfigure,
    opsSetChanseq,
    opsStatusGet,
    opsCountryGet,
    opsSleepQuiesce,
    postAwdlEvent,
    opsSetLink,
    opsWakeWorker,
    opsTxAction,
    opsSetServiceTlvs,
    opsPresenceDone,
};

const sheng_awdl_errnos kAwdlErrnos = {EINVAL, EOPNOTSUPP};

void onAwdlRx(const uint8_t *eth, size_t len)
{
    if (!eth || len < 14 || len > 1514) {
        gAwdlRxDrop++;
        return;
    }
    ifnet_t ifp = awdlIfnet();
    if (!ifp) {
        gAwdlRxDrop++;
        return;
    }

    constexpr size_t kAlign = 2;
    // Request a single contiguous cluster (maxchunks=1) so medium frames (~292-576 B)
    // do not split into multi-mbuf chains when avoidable.
    unsigned int maxchunks = 1;
    mbuf_t m = nullptr;
    if (mbuf_allocpacket(MBUF_DONTWAIT, len + kAlign, &maxchunks, &m) != 0 || !m) {
        if (mbuf_allocpacket(MBUF_DONTWAIT, len + kAlign, nullptr, &m) != 0 || !m) {
            gAwdlRxDrop++;
            return;
        }
    }
    size_t done = 0;
    bool first = true;
    for (mbuf_t n = m; n; n = mbuf_next(n)) {
        size_t room = mbuf_maxlen(n) - mbuf_leadingspace(n);
        if (first) {
            if (room < kAlign + 14) {
                done = 0;
                break;
            }
            mbuf_setdata(n, static_cast<uint8_t *>(mbuf_datastart(n)) + mbuf_leadingspace(n) + kAlign, 0);
            room -= kAlign;
            first = false;
        }
        const size_t take = (len - done) < room ? (len - done) : room;
        if (take > 0)
            memcpy(mbuf_data(n), eth + done, take);
        mbuf_setlen(n, take);
        done += take;
    }
    if (done != len) {
        mbuf_freem(m);
        gAwdlRxDrop++;
        return;
    }
    mbuf_pkthdr_setlen(m, len);
    mbuf_pkthdr_setrcvif(m, ifp);
    bpf_tap_in(ifp, DLT_EN10MB, m, nullptr, 0);
    mbuf_pkthdr_setheader(m, mbuf_data(m));
    mbuf_adj(m, 14);
    if (ifnet_input(ifp, m, nullptr) != 0) {
        gAwdlRxDrop++;
        return;
    }
    ifnet_stat_increment_in(ifp, 1, static_cast<uint32_t>(len), 0);
    gAwdlRxCount++;
}

void onAwdlStateChanged(const struct nw_wifi_awdl_status *status)
{
    if (!status)
        return;
    uint32_t cur = __atomic_load_n(&gAwdlStateLogCount, __ATOMIC_RELAXED);
    if (cur < kAwdlDiagLogLimit &&
        __atomic_compare_exchange_n(&gAwdlStateLogCount, &cur, cur + 1u, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        awdlLog("wifi-awdl: state enabled=%u is_master=%u peers=%u tx_psf=%u rx_psf=%u tx_mif=%u rx_mif=%u tx_data=%u rx_data=%u\n",
                static_cast<unsigned>(status->enabled),
                static_cast<unsigned>(status->is_master),
                static_cast<unsigned>(status->peer_count),
                static_cast<unsigned>(status->tx_psf),
                static_cast<unsigned>(status->rx_psf),
                static_cast<unsigned>(status->tx_mif),
                static_cast<unsigned>(status->rx_mif),
                static_cast<unsigned>(status->tx_data),
                static_cast<unsigned>(status->rx_data));
    }
    uint32_t ev = status->enabled ? (status->is_master ? 2u : 1u) : 0u;
    postAwdlEvent(nullptr, SHENG_A80211_EV_AWDL_SYNC_STATE, &ev, sizeof(ev));
    if (gAwdlNodeLock && gAwdlNodes) {
        IOLockLock(gAwdlNodeLock);
        sheng_awdl_nodes_update(gAwdlNodes, status);
        IOLockUnlock(gAwdlNodeLock);
        drainAwdlNodes();
    }
}

void onAwdlBtCoexChanged(int ch6_active)
{
    const uint32_t active = ch6_active ? 1u : 0u;
    __atomic_store_n(&gAwdlCoex2g, active, __ATOMIC_RELEASE);
    if (X1EPlatformShared *shared = x1ePlatformShared()) {
        __atomic_store_n(&shared->wifiBtCoex2gActive, active, __ATOMIC_RELEASE);
        void (*notifyFn)(uint32_t) = __atomic_load_n(&shared->wifiBtCoexNotifyFn, __ATOMIC_ACQUIRE);
        if (notifyFn)
            notifyFn(active);
    }
}

void onAwdlActionRx(const struct nw_wifi_awdl_action_meta *meta,
                    const uint8_t *action_body, size_t len)
{
    if (!meta || !action_body || len < 16u || len > SHENG_AWDL_AF_RX_MAX_BODY) {
        gAwdlAfRxDrop++;
        return;
    }
    const size_t total = SHENG_AWDL_ACT_FRM_HDR_BYTES + len;
    uint8_t *ev = static_cast<uint8_t *>(IOMallocData(total));
    if (!ev) {
        gAwdlAfRxDrop++;
        return;
    }
    size_t outLen = 0u;
    if (sheng_awdl_build_af_rx_event(meta, action_body, len, ev, total, &outLen)) {
        postAwdlEvent(nullptr, SHENG_A80211_EV_AWDL_AF_RX, ev, outLen);
        gAwdlAfRxCount++;
    } else {
        gAwdlAfRxDrop++;
    }
    IOFreeData(ev, total);
}

const struct nw_wifi_awdl_events kAwdlDriverEvents = {
    onAwdlRx,
    onAwdlStateChanged,
    onAwdlBtCoexChanged,
    onAwdlActionRx,
};

int awdlOutput(mbuf_t m)
{
    if (!m)
        return 0;
    const size_t len = mbuf_pkthdr_len(m);
    ifnet_t ifp = awdlIfnet();
    bool ok = false;
    uint8_t flat[1514];
    if (len >= 14 && len <= sizeof(flat) && mbuf_copydata(m, 0, len, flat) == 0) {
        if (nw_wifi_awdl_tx(flat, len) == 0) {
            gAwdlTxCount++;
            if (ifp)
                ifnet_stat_increment_out(ifp, 1, static_cast<uint32_t>(len), 0);
            x1e_wifi_wake();
            ok = true;
        }
    }
    mbuf_freem(m);
    if (!ok) {
        gAwdlTxDrop++;
        if (ifp)
            ifnet_stat_increment_out(ifp, 0, 0, 1);
    }
    // mbuf 已释放；队列满时按标准无线网卡尾丢弃返回 0，避免 IOOutputQueue/QUIC 将 ENOBUFS 误判为可无退避自旋重试。
    return 0;
}

int dispatchAwdlRequest(unsigned long cmd, apple80211req_awdl *rq, void *kernelBuf, uint32_t kernelLen)
{
    if (!gAwdlLock || !gAwdlState)
        return ENXIO;
    if (!rq || (cmd != X1E_SIOCSA80211 && cmd != X1E_SIOCGA80211))
        return EINVAL;
    const bool isSet = (cmd == X1E_SIOCSA80211);
    constexpr uint32_t kMaxBuf = 0x3c00;

    uint8_t *scratch = nullptr;
    uint8_t *buf = nullptr;
    uint32_t cap = 0;
    uint32_t reqLen = kernelBuf ? kernelLen : rq->req_len;
    if (reqLen > kMaxBuf)
        reqLen = kMaxBuf;

    if (kernelBuf) {
        buf = static_cast<uint8_t *>(kernelBuf);
        cap = reqLen;
    } else if (rq->req_data && reqLen > 0) {
        scratch = static_cast<uint8_t *>(IOMallocData(reqLen));
        if (!scratch)
            return ENOMEM;
        if (isSet) {
            if (copyin(rq->req_data, scratch, reqLen) != 0) {
                IOFreeData(scratch, reqLen);
                return EFAULT;
            }
        } else {
            memset(scratch, 0, reqLen);
        }
        buf = scratch;
        cap = reqLen;
    }

    const bool isKeyCtrlSet = isSet && isKeyAwdlCtrlType(rq->req_type);
    bool hasWord4 = false;
    uint32_t word4 = 0u;
    if (isKeyCtrlSet &&
        (rq->req_type == SHENG_A80211_AWDL_SYNC_ENABLED ||
         rq->req_type == SHENG_A80211_AWDL_OPER_MODE) &&
        buf && reqLen >= 8u && cap >= 8u) {
        memcpy(&word4, buf + 4, sizeof(word4));
        hasWord4 = true;
    }

    int32_t reqVal = rq->req_val;
    uint32_t outLen = reqLen;
    int rc = 0;
    bool logCtrlSet = false;

    IOLockLock(gAwdlLock);
    // awdl0 may have a new address (X1EEthernet::setHardwareAddress, which cannot take this lock: requests hold it around calls
    // into the interface). wifip2pd changes it right before it turns AWDL off, so the next enable uses it.
    uint8_t ethMac[6];
    const bool newMac = gAwdlEthAttached && gAwdlEthOps.mac(ethMac) && memcmp(gAwdlState->mac, ethMac, 6) != 0;
    if (newMac)
        memcpy(gAwdlState->mac, ethMac, 6);
    rc = sheng_awdl_handle_ioctl(gAwdlState, &kAwdlOps, &kAwdlErrnos,
                                 isSet ? 1 : 0, rq->req_type, &reqVal, &outLen, buf, cap);
    if (isKeyCtrlSet && gAwdlCtrlLogCount < kAwdlDiagLogLimit) {
        gAwdlCtrlLogCount++;
        logCtrlSet = true;
    }
    if (newMac && gAwdlState->sync_enabled)
        (void)opsConfigure(nullptr, 1, 1u, gAwdlState->mac);
    IOLockUnlock(gAwdlLock);
    if (isSet && rq->req_type == SHENG_A80211_AWDL_PEER_PRESENCE)
        drainAwdlNodes();

    if (rc == 0 && !isSet) {
        rq->req_val = reqVal;
        rq->req_len = outLen;
        if (scratch && rq->req_data && outLen > 0) {
            uint32_t n = outLen < cap ? outLen : cap;
            if (copyout(scratch, rq->req_data, n) != 0)
                rc = EFAULT;
        }
    }

    if (scratch)
        IOFreeData(scratch, cap);

    const int type = rq->req_type;
    const bool first = type >= 0 && type < 1024 && !(gAwdlLogged[type / 32] & (1u << (type % 32)));
    if (type >= 0 && type < 1024)
        gAwdlLogged[type / 32] |= 1u << (type % 32);
    if (logCtrlSet) {
        if (hasWord4) {
            awdlLog("wifi-awdl: %s ctrl-set type %d len %u rc %d req_val %d w4 %u\n",
                    kernelBuf ? "uc" : "ioctl", type, static_cast<unsigned>(reqLen), rc,
                    static_cast<int>(rq->req_val), static_cast<unsigned>(word4));
        } else {
            awdlLog("wifi-awdl: %s ctrl-set type %d len %u rc %d req_val %d\n",
                    kernelBuf ? "uc" : "ioctl", type, static_cast<unsigned>(reqLen), rc,
                    static_cast<int>(rq->req_val));
        }
    } else if (first || (rc != 0 && rc != EOPNOTSUPP)) {
        awdlLog("wifi-awdl: %s type %d %s len %u -> %d (out %u val %d)\n",
                kernelBuf ? "uc" : "ioctl", type, isSet ? "set" : "get", reqLen, rc, rq->req_len, rq->req_val);
    }
    return rc;
}

int awdlIoctlRequest(unsigned long cmd, void *data)
{
    return dispatchAwdlRequest(cmd, static_cast<apple80211req_awdl *>(data), nullptr, 0);
}

int awdlKernelRequest(unsigned long cmd, void *rq, void *data, uint32_t length)
{
    return dispatchAwdlRequest(cmd, static_cast<apple80211req_awdl *>(rq), data, length);
}

IOReturn awdlSleepInterest(void *, void *, natural_t message, IOService *, void *, vm_size_t)
{
    if (!gAwdlStarted || !gAwdlLock || !gAwdlState)
        return kIOReturnSuccess;
    if (message == kIOMessageSystemWillSleep) {
        x1e_wifi_awdl_sleep_quiesce();
    } else if (message == kIOMessageSystemHasPoweredOn || message == kIOMessageSystemWillNotSleep) {
        IOLockLock(gAwdlLock);
        sheng_awdl_handle_wake(gAwdlState, &kAwdlOps);
        opsSetLink(nullptr, 0);
        IOLockUnlock(gAwdlLock);
    }
    return kIOReturnSuccess;
}

IOService *findAwdlEthernet()
{
    OSDictionary *match = IOService::serviceMatching("IOEthernetInterface");
    if (!match)
        return nullptr;
    IOService *found = nullptr;
    for (unsigned tries = 0; tries < 15 && !found; tries++) {
        if (OSIterator *it = IOService::getMatchingServices(match)) {
            while (OSObject *o = it->getNextObject()) {
                IOService *intf = OSDynamicCast(IOService, o);
                // The virtual role is published before BSD assigns the awdl0 name.
                OSString *role = intf ? OSDynamicCast(OSString, intf->getProperty("IO80211VirtualInterfaceRole")) : nullptr;
                IOService *ctl = (role && role->isEqualTo("AirLink")) ? intf->getProvider() : nullptr;
                if (ctl && ctl->metaCast("X1EEthernet")) {
                    ctl->retain();
                    found = ctl;
                    break;
                }
            }
            it->release();
        }
        if (!found)
            IOSleep(200);
    }
    match->release();
    return found;
}

// "code:count,..." of the non-zero entries, "0" when there are none.
void awdlFormatErrors(char *out, size_t size, const uint32_t err[NW_AWDL_RX_ERR_N])
{
    int pos = snprintf(out, size, "0");
    bool first = true;
    for (uint32_t i = 0u; i < NW_AWDL_RX_ERR_N; i++) {
        if (err[i] == 0u)
            continue;
        const int at = first ? 0 : pos;
        const int len = snprintf(out + at, size - static_cast<size_t>(at), "%s%u:%u", first ? "" : ",", i, err[i]);
        if (len < 0 || static_cast<size_t>(at + len) >= size)
            break;
        pos = at + len;
        first = false;
    }
}

int awdlStatsSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    char buf[3968];
    int pos = 0;
    if (!gAwdlStarted || !gAwdlLock || !gAwdlState) {
        pos = snprintf(buf, sizeof(buf), "started=0 attached=%u\n", gAwdlEthAttached ? 1u : 0u);
        return SYSCTL_OUT(req, buf, static_cast<size_t>(pos > 0 ? pos : 0));
    }

    nw_wifi_awdl_status drv = {};
    nw_wifi_awdl_status_get(&drv);
    uint8_t syncEn = 0, powerOn = 0, sleeping = 0;
    uint32_t operMode = 0, peerTr = 0, explTr = 0, infraTr = 0, svcCnt = 0, advCnt = 0, masterCh = 0, secCh = 0;
    char cc[3] = "XX";
    uint8_t selfMac[6] = {};
    IOLockLock(gAwdlLock);
    syncEn = gAwdlState->sync_enabled;
    powerOn = gAwdlState->power_on;
    sleeping = gAwdlState->sleeping;
    operMode = gAwdlState->oper_mode;
    peerTr = gAwdlState->peer_traffic_active;
    explTr = gAwdlState->explicit_awdl_active;
    infraTr = gAwdlState->infra_airplay_active;
    svcCnt = gAwdlState->active_service_count;
    advCnt = gAwdlState->active_advertiser_count;
    masterCh = gAwdlState->master_chan;
    secCh = gAwdlState->sec_master_chan;
    memcpy(cc, gAwdlState->country_code, sizeof(cc));
    const bool ccLocked = gAwdlState->country_locked != 0u;
    memcpy(selfMac, gAwdlState->mac, 6);
    IOLockUnlock(gAwdlLock);

    nw_awdl_ua_stats ua = {};
    const int hasUa = nw_awdl_bridge_ua_stats_get(&ua);
    nw_awdl_dp_stats dps = {};
    nw_awdl_get_dp_stats(&dps);
    uint32_t capMs = 0u, capGap = 0u, capN = 0u;
    nw_awdl_get_capture(&capMs, &capGap, &capN);
    uint32_t dpStallResets = 0u, dpStallReleases = 0u;
    const uint32_t dpStall = nw_awdl_get_dp_stall(&dpStallResets, &dpStallReleases);
    uint32_t reoErr[NW_AWDL_RX_ERR_N], rxdmaErr[NW_AWDL_RX_ERR_N];
    uint32_t txDrops[NW_AWDL_RX_ERR_N];
    char reoText[96], rxdmaText[96], dropText[96], phaseText[112];
    uint32_t dpPhase[NW_AWDL_DP_PHASE_N], dpAirCalls = 0u;
    const int dpAir = nw_awdl_get_dp_airtime(dpPhase, &dpAirCalls);
    phaseText[0] = '\0';
    for (unsigned i = 0, n = 0; i < NW_AWDL_DP_PHASE_N && n < sizeof(phaseText); i++)
        n += static_cast<unsigned>(snprintf(phaseText + n, sizeof(phaseText) - n, i ? ",%u" : "%u", dpPhase[i]));
    const uint32_t dpDeclined = nw_awdl_get_dp_tx_drops(txDrops);
    awdlFormatErrors(dropText, sizeof(dropText), txDrops);
    (void)nw_awdl_get_dp_rx_errors(reoErr, rxdmaErr);
    awdlFormatErrors(reoText, sizeof(reoText), reoErr);
    awdlFormatErrors(rxdmaText, sizeof(rxdmaText), rxdmaErr);
    nw_awdl_txq_stats txq = {};
    nw_awdl_get_txq_stats(&txq);
    uint32_t dpEntries = 0u;
    const uint32_t dpBulk = nw_awdl_get_dp_bulk(&dpEntries);
    uint32_t ucDrop = 0u, inflCap = 0u, inflBurst = 0u;
    const uint32_t ucHold = nw_awdl_get_uc_hold(&ucDrop);
    nw_awdl_get_tx_inflight(&inflCap, &inflBurst);
    uint32_t monPpdu = 0u, monMpdu = 0u;
    uint32_t mon[NW_AWDL_MON_DBG_N] = {};
    (void)nw_awdl_mon_stats_get(&monPpdu, &monMpdu, mon);
    const uint32_t avgTxUs = (hasUa == 0 && ua.txl_n > 0u) ? (ua.txl_sum_us / ua.txl_n) : 0u;
    const uint32_t avgRocMs = (hasUa == 0 && ua.roc_lat_n > 0u) ? (ua.roc_lat_sum_ms / ua.roc_lat_n) : 0u;

    pos = snprintf(
        buf, sizeof(buf),
        "started=1 attached=%u power=%u sleep=%u sync=%u drv_en=%u oper_mode=%u is_master=%u ch6_active=%u coex2g=%u freq=%u cc=%s%s master_ch=%u sec_ch=%u\n"
        "mac: self=%02x:%02x:%02x:%02x:%02x:%02x master=%02x:%02x:%02x:%02x:%02x:%02x\n"
        "ctrl: traffic=%u(explicit=%u infra=%u) services=%u advertisers=%u\n"
        "proto: psf_tx=%u psf_rx=%u mif_tx=%u mif_rx=%u drv_tx=%u drv_rx=%u drv_drop=%u\n"
        "ifnet: tx=%u tx_drop=%u rx=%u rx_drop=%u af_rx=%u af_drop=%u\n"
        "perf: txl_n=%u txl_avg_us=%u ud_ok=%u ud_disc=%u ud_noack=%u again=%u lost=%u free=%u/%u rx_retry=%u roc_avg_ms=%u txp=%#x/%#x\n"
        "mon: rxcfg=%d/%d hold=%d cap=%u/%u n=%u uchold=%u ucdrop=%u infl=%u/%u ppdu=%u mpdu=%u start=%u fail=%u(e%u) stop=%u mgmt=%u data=%u other=%u crc=%u back=%u/%u\n"
        "hwdp: mode=%u bulk=%u entries=%u active=%u freq=%u/%uMHz peers=%u tcl_tx=%llu/%llu compl=%llu/%llu rate=%u/mcs%u(sgi=%u) ba=%u/%u/%u/%u q=%u pass=%u/%u stall=%u:%u/%u reo=%s rxdma=%s bacfg=%u/%u/%u/%u decl=%u drop=%s air=%d:%u deaf=%u phase=%s\n"
        "peers: count=%u\n",
        gAwdlEthAttached ? 1u : 0u, powerOn, sleeping, syncEn, drv.enabled, operMode, drv.is_master, drv.ch6_active,
        __atomic_load_n(&gAwdlCoex2g, __ATOMIC_RELAXED), drv.current_freq_mhz, cc, ccLocked ? "(locked)" : "", masterCh, secCh,
        selfMac[0], selfMac[1], selfMac[2], selfMac[3], selfMac[4], selfMac[5],
        drv.master_mac[0], drv.master_mac[1], drv.master_mac[2], drv.master_mac[3], drv.master_mac[4], drv.master_mac[5],
        peerTr, explTr, infraTr, svcCnt, advCnt,
        drv.tx_psf, drv.rx_psf, drv.tx_mif, drv.rx_mif, drv.tx_data, drv.rx_data, drv.rx_dropped,
        gAwdlTxCount, gAwdlTxDrop, gAwdlRxCount, gAwdlRxDrop, gAwdlAfRxCount, gAwdlAfRxDrop,
        ua.txl_n, avgTxUs, ua.txc[NW_AWDL_TXC_UC_DATA][NW_AWDL_TXC_OK], ua.txc[NW_AWDL_TXC_UC_DATA][NW_AWDL_TXC_DISCARD],
        ua.txc[NW_AWDL_TXC_UC_DATA][NW_AWDL_TXC_NOACK], ua.txd_uc_again, ua.dp_lost, ua.txd_uc_free, ua.dp_slots_only, ua.rxd_self_retry, avgRocMs,
        __atomic_load_n(&gAwdlTxp0, __ATOMIC_RELAXED), __atomic_load_n(&gAwdlTxp1, __ATOMIC_RELAXED),
        nw_awdl_diag_rxcfg(0, 0), nw_awdl_get_rxcfg_default(), nw_awdl_get_discovery_hold(), capMs, capGap, capN, ucHold, ucDrop, inflCap, inflBurst, monPpdu, monMpdu,
        mon[17], mon[18], mon[29], mon[19], mon[12], mon[13], mon[14], mon[15], mon[33], mon[32],
        dps.dp_mode, dpBulk, dpEntries, dps.vdev_active, dps.vdev_freq_mhz, dps.vdev_bw_mhz, dps.peers,
        static_cast<unsigned long long>(dps.tcl_tx_ok), static_cast<unsigned long long>(dps.tcl_tx_err),
        static_cast<unsigned long long>(dps.tcl_compl_ok), static_cast<unsigned long long>(dps.tcl_compl_fail),
        dps.last_pkt_type, dps.last_mcs, dps.last_sgi,
        dps.ba_req_rx, dps.ba_resp_tx, dps.ba_req_tx, dps.ba_resp_rx,
        txq.queued, txq.passes_sent, txq.passes_waiting,
        dpStall, dpStallResets, dpStallReleases, reoText, rxdmaText,
        nw_awdl_get_dp_ba(NW_AWDL_DP_BA_REQUEST), nw_awdl_get_dp_ba(NW_AWDL_DP_BA_AMPDU),
        nw_awdl_get_dp_ba(NW_AWDL_DP_BA_RETRIES), nw_awdl_get_dp_ba(NW_AWDL_DP_BA_DECLINE), dpDeclined, dropText, dpAir, dpAirCalls, nw_awdl_get_dp_rebuilds(), phaseText,
        drv.peer_count);
    if (pos < 0)
        pos = 0;
    const unsigned pcnt = drv.peer_count < NW_WIFI_AWDL_MAX_PEERS ? drv.peer_count : NW_WIFI_AWDL_MAX_PEERS;
    for (unsigned i = 0; i < pcnt && static_cast<size_t>(pos) + 176u < sizeof(buf); i++) {
        const auto &p = drv.peers[i];
        int w = snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
                         "  peer[%u]: %02x:%02x:%02x:%02x:%02x:%02x rssi=%d freq=%u age_ms=%u metric=%u seq=",
                         i, p.mac[0], p.mac[1], p.mac[2], p.mac[3], p.mac[4], p.mac[5],
                         static_cast<int>(p.rssi_dbm), p.last_freq_mhz, p.age_ms, p.metric);
        if (w > 0)
            pos += w;
        uint8_t seq[16] = {};
        const unsigned seqN = nw_awdl_get_peer_chanseq(p.mac, seq) == 0 ? 16u : 0u;
        for (unsigned k = 0; k < seqN; k++)
            pos += snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos), "%s%u", k ? "," : "", seq[k]);
        pos += snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos), "\n");
    }
    if (static_cast<size_t>(pos) + 288u < sizeof(buf)) {
        nw_awdl_resident_stats rs = {};
        const uint32_t setting = nw_awdl_get_resident(&rs);
        pos += snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
                        "resident: set=%#x up=%u talk=%u up_ms=%u starts=%u fails=%u rc=%d peers=%u rx_sync=%u tx_sync=%u tx_err=%u "
                        "tx_uc=%u tx_group=%u reply=%u rxd=%u/%u/%u group=%u/%u/%u/%u um=%u/%u/%u/%u\n",
                        setting, rs.up, rs.talk, rs.up_ms, rs.starts, rs.fails, rs.last_rc, rs.peers, rs.rx_sync, rs.tx_sync, rs.tx_err,
                        rs.tx_uc, rs.tx_group, rs.tx_reply, ua.rxd_self, ua.rxd_group, ua.rxd_other,
                        ua.txc[NW_AWDL_TXC_GROUP][0], ua.txc[NW_AWDL_TXC_GROUP][1], ua.txc[NW_AWDL_TXC_GROUP][2], ua.txc[NW_AWDL_TXC_GROUP][3],
                        ua.txc[NW_AWDL_TXC_UC_MGMT][0], ua.txc[NW_AWDL_TXC_UC_MGMT][1], ua.txc[NW_AWDL_TXC_UC_MGMT][2], ua.txc[NW_AWDL_TXC_UC_MGMT][3]);
    }
    if (static_cast<size_t>(pos) >= sizeof(buf))
        pos = static_cast<int>(sizeof(buf) - 1u);
    buf[pos] = '\0';
    return SYSCTL_OUT(req, buf, static_cast<size_t>(pos + 1));
}

// The firmware's transmit statistics of the hardware data path, as received (nw_awdl_fw_stats_read).
int awdlFwTxSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    const size_t cap = nw_awdl_fw_stats_read(nullptr, 0);
    if (req->oldptr == USER_ADDR_NULL)
        return SYSCTL_OUT(req, nullptr, cap);
    void *copy = IOMallocData(cap);
    if (!copy)
        return ENOMEM;
    const int err = SYSCTL_OUT(req, copy, nw_awdl_fw_stats_read(copy, cap));
    IOFreeData(copy, cap);
    return err;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_fwtx, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
    nullptr, 0, awdlFwTxSysctl, "S,nw_awdl_fw_stats_hdr", "AWDL firmware transmit statistics");

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
                  nullptr, 0, awdlStatsSysctl, "A", "X1E AirDrop/AWDL state, peer table & frame telemetry");

int awdlMtuSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    ifnet_t ifp = awdlIfnet();
    int val = static_cast<int>(ifp ? ifnet_mtu(ifp) : __atomic_load_n(&gAwdlTargetMtu, __ATOMIC_RELAXED));
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    if (val < 1280 || val > 1500)
        return EINVAL;
    const uint32_t target = static_cast<uint32_t>(val);
    __atomic_store_n(&gAwdlTargetMtu, target, __ATOMIC_RELAXED);
    if (ifp) {
        const errno_t mtuRc = ifnet_set_mtu(ifp, target);
        if (mtuRc != 0) {
            awdlLog("wifi-awdl: sysctl set mtu=%u failed rc=%d\n", target, static_cast<int>(mtuRc));
            return static_cast<int>(mtuRc);
        }
    }
    awdlLog("wifi-awdl: target awdl0 mtu updated to %u\n", target);
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_mtu, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlMtuSysctl, "I", "X1E awdl0 outbound MTU (1280..1500)");

int awdlTxpSysctl(struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req)
{
    const bool isDw1 = (arg1 != nullptr);
    uint32_t cur = __atomic_load_n(isDw1 ? &gAwdlTxp1 : &gAwdlTxp0, __ATOMIC_RELAXED);
    int val = static_cast<int>(cur);
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    const uint32_t uval = static_cast<uint32_t>(val);
    __atomic_store_n(isDw1 ? &gAwdlTxp1 : &gAwdlTxp0, uval, __ATOMIC_RELAXED);
    const uint32_t d0 = __atomic_load_n(&gAwdlTxp0, __ATOMIC_RELAXED);
    const uint32_t d1 = __atomic_load_n(&gAwdlTxp1, __ATOMIC_RELAXED);
    nw_awdl_set_offchan_tx_params(d0, d1);
    awdlLog("wifi-awdl: offchan tx_params updated txp0=%#x txp1=%#x\n", d0, d1);
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_txp0, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlTxpSysctl, "I", "X1E AWDL offchan WMI tx_param_dword0 (0=default)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_txp1, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  reinterpret_cast<void *>(1), 0, awdlTxpSysctl, "I", "X1E AWDL offchan WMI tx_param_dword1 (0=default)");

// With a bulk threshold a transfer starts on the offchannel path, so its segments have to fit that one too.
uint32_t awdlMtuForDp(uint32_t mode)
{
    return (mode == 0u || (mode == 4u && nw_awdl_get_dp_bulk(nullptr) != 0u)) ? 1452u : 1500u;
}

int awdlDpModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(nw_awdl_get_dp_mode());
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    if (val < 0 || val > 4)
        return EINVAL;
    const uint32_t uval = static_cast<uint32_t>(val);
    __atomic_store_n(&gAwdlDpMode, uval, __ATOMIC_RELAXED);
    nw_awdl_set_dp_mode(uval);
    const uint32_t targetMtu = awdlMtuForDp(uval);
    __atomic_store_n(&gAwdlTargetMtu, targetMtu, __ATOMIC_RELAXED);
    if (ifnet_t ifp = awdlIfnet())
        (void)ifnet_set_mtu(ifp, targetMtu);
    awdlLog("wifi-awdl: dp_mode=%u awdl0_mtu=%u\n", uval, targetMtu);
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_dp_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlDpModeSysctl, "I",
                  "X1E AWDL HW DP mode (0=offchan, 1=TCL-nwifi, 2=TCL-raw, 3=REO-only, 4=STA-coex-REO)");

int awdlDpBulkSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(nw_awdl_get_dp_bulk(nullptr));
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    if (val < 0 || nw_awdl_set_dp_bulk(static_cast<uint32_t>(val)) != 0)
        return EINVAL;
    const uint32_t targetMtu = awdlMtuForDp(nw_awdl_get_dp_mode());
    __atomic_store_n(&gAwdlTargetMtu, targetMtu, __ATOMIC_RELAXED);
    if (ifnet_t ifp = awdlIfnet())
        (void)ifnet_set_mtu(ifp, targetMtu);
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_dpbulk, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlDpBulkSysctl, "I",
                  "X1E AWDL: dp_mode 4 brings the HW data path up only with this many frames queued (0 = on any 8770 frame)");

int awdlResidentSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(nw_awdl_get_resident(nullptr));
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    return (val < 0 || nw_awdl_set_resident(static_cast<uint32_t>(val)) != 0) ? EINVAL : 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_resident, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlResidentSysctl, "I",
                  "X1E AWDL: with en0 on 5 GHz the 2.4 GHz radio stays on channel 6 (0 = off, 1 = 5 GHz slots too, 2 = only, 3 = 5 GHz slots during traffic; NW_AWDL_RESIDENT_*)");

int awdlDpStallSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(nw_awdl_get_dp_stall(nullptr, nullptr));
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    return (val < 0 || nw_awdl_set_dp_stall(static_cast<uint32_t>(val)) != 0) ? EINVAL : 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_dpstall, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlDpStallSysctl, "I",
                  "X1E AWDL: with dpbulk, ms without any answer before the peer is rebuilt, then the data path released (0 = off)");

// arg2 = NW_AWDL_DP_BA_*
int awdlDpBaSysctl(struct sysctl_oid *oidp, void *, int what, struct sysctl_req *req)
{
    int val = static_cast<int>(nw_awdl_get_dp_ba(static_cast<uint32_t>(what)));
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    return (val < 0 || nw_awdl_set_dp_ba(static_cast<uint32_t>(what), static_cast<uint32_t>(val)) != 0) ? EINVAL : 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_dpba, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, NW_AWDL_DP_BA_REQUEST, awdlDpBaSysctl, "I",
                  "X1E AWDL: ADDBA requests (0 = none, 1 = once per hardware peer, 2 = repeat until answered)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_dpampdu, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, NW_AWDL_DP_BA_AMPDU, awdlDpBaSysctl, "I",
                  "X1E AWDL: 0 asks the firmware not to aggregate, from the next transfer");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_dpretry, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, NW_AWDL_DP_BA_RETRIES, awdlDpBaSysctl, "I",
                  "X1E AWDL: firmware retry threshold from the next transfer (0 = its own)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_dpbadecl, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, NW_AWDL_DP_BA_DECLINE, awdlDpBaSysctl, "I",
                  "X1E AWDL: decline ADDBA requests that arrive while the data path is down (0 = ignore them)");

// NW_AWDL_RXCFG_* bits, kept across awdl0 sleep: 8192 starts a monitor vdev while the radio is on an AWDL channel other
// than en0's (without one WCN7850 does not hand frames of other BSSIDs to the host), 262144 puts it on that channel,
// 4 keeps it up on en0's channel.
int awdlRxcfgSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = nw_awdl_get_rxcfg_default();
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    if (nw_awdl_set_rxcfg_default(val) != 0)
        return EINVAL;
    awdlLog("wifi-awdl: rxcfg=%d\n", val);
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_rxcfg, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlRxcfgSysctl, "I", "X1E AWDL RX path while en0 is associated (NW_AWDL_RXCFG_* bits)");

int awdlHoldSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = nw_awdl_get_discovery_hold();
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    if (val < 0 || val > 1)
        return EINVAL;
    nw_awdl_set_discovery_hold(val);
    awdlLog("wifi-awdl: discovery hold=%d\n", val);
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_hold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlHoldSysctl, "I", "X1E AWDL: light en0 traffic does not stretch the listening gap");

int awdlUcHoldSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int val = static_cast<int>(nw_awdl_get_uc_hold(nullptr));
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    return (val < 0 || nw_awdl_set_uc_hold(static_cast<uint32_t>(val)) != 0) ? EINVAL : 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_uchold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlUcHoldSysctl, "I", "X1E AWDL: ms a unicast frame waits for its peer to be on channel");

// arg1 null: raw TX frames in flight inside a normal ROC, otherwise inside a long one.
int awdlInflightSysctl(struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req)
{
    uint32_t cap = 0u, burst = 0u;
    nw_awdl_get_tx_inflight(&cap, &burst);
    int val = static_cast<int>(arg1 ? burst : cap);
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    if (val < 0)
        return EINVAL;
    (arg1 ? burst : cap) = static_cast<uint32_t>(val);
    return nw_awdl_set_tx_inflight(cap, burst) != 0 ? EINVAL : 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_inflight, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlInflightSysctl, "I", "X1E AWDL: raw TX frames in flight");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_inflburst, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  reinterpret_cast<void *>(1), 0, awdlInflightSysctl, "I", "X1E AWDL: raw TX frames in flight, long ROC");

// arg1 null: length of the acquisition listen in ms (0 = off); otherwise the pause between two.
int awdlCaptureSysctl(struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req)
{
    uint32_t ms = 0u, gap = 0u;
    nw_awdl_get_capture(&ms, &gap, nullptr);
    int val = static_cast<int>(arg1 ? gap : ms);
    const int error = sysctl_handle_int(oidp, &val, 0, req);
    if (error || !req->newptr)
        return error;
    if (val < 0)
        return EINVAL;
    (arg1 ? gap : ms) = static_cast<uint32_t>(val);
    if (nw_awdl_set_capture(ms, gap) != 0)
        return EINVAL;
    awdlLog("wifi-awdl: capture=%u ms gap=%u ms\n", ms, gap);
    return 0;
}

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_capture, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  nullptr, 0, awdlCaptureSysctl, "I", "X1E AWDL: long listen while no peer is known, ms (0 = off)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_wifi_awdl_capgap, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
                  reinterpret_cast<void *>(1), 0, awdlCaptureSysctl, "I", "X1E AWDL: pause between two long listens, ms");

} // namespace

extern "C" void x1e_wifi_awdl_register_sysctl(void)
{
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_stats);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_fwtx);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_mtu);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_txp0);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_txp1);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_dp_mode);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_dpbulk);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_resident);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_dpstall);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_dpba);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_dpampdu);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_dpretry);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_dpbadecl);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_rxcfg);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_hold);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_capture);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_capgap);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_uchold);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_inflight);
    sysctl_register_oid(&sysctl__debug_x1e_wifi_awdl_inflburst);
}

extern "C" void x1e_wifi_awdl_sleep_quiesce(void)
{
    if (!gAwdlStarted || !gAwdlLock || !gAwdlState)
        return;
    IOLockLock(gAwdlLock);
    sheng_awdl_handle_sleep(gAwdlState, &kAwdlOps);
    IOLockUnlock(gAwdlLock);
    if (gAwdlNodeLock && gAwdlNodes) {
        IOLockLock(gAwdlNodeLock);
        sheng_awdl_nodes_clear(gAwdlNodes);
        IOLockUnlock(gAwdlNodeLock);
        drainAwdlNodes();
    }
    awdlLog("wifi-awdl: synchronous sleep quiesce complete\n");
}

extern "C" void x1e_wifi_awdl_radio_power(int on)
{
    if (!gAwdlStarted || !gAwdlLock || !gAwdlState)
        return;
    IOLockLock(gAwdlLock);
    sheng_awdl_handle_radio_power(gAwdlState, &kAwdlOps, on);
    opsSetLink(nullptr, 0);
    IOLockUnlock(gAwdlLock);
    if (!on && gAwdlNodeLock && gAwdlNodes) {
        IOLockLock(gAwdlNodeLock);
        sheng_awdl_nodes_clear(gAwdlNodes);
        IOLockUnlock(gAwdlNodeLock);
        drainAwdlNodes();
    }
}

extern "C" void x1e_wifi_awdl_start(const uint8_t primary_mac[6])
{
    uint32_t enabled = 0;
    if (!PE_parse_boot_argn("x1e-awdl", &enabled, sizeof(enabled)))
        PE_parse_boot_argn("awdl", &enabled, sizeof(enabled));
    if (enabled != 1u)
        return;
    if (gAwdlStarted || !primary_mac)
        return;

    IOService *svc = findAwdlEthernet();
    if (!svc) {
        awdlLog("wifi-awdl: awdl0 X1EEthernet controller not ready\n");
        return;
    }

    gAwdlLock = IOLockAlloc();
    if (!gAwdlLock) {
        svc->release();
        awdlLog("wifi-awdl: lock allocation failed\n");
        return;
    }
    gAwdlState = static_cast<sheng_awdl_ioctl_state *>(IOMallocData(sizeof(*gAwdlState)));
    if (!gAwdlState) {
        IOLockFree(gAwdlLock);
        gAwdlLock = nullptr;
        svc->release();
        awdlLog("wifi-awdl: state allocation failed\n");
        return;
    }
    sheng_awdl_state_init(gAwdlState, primary_mac);

    gAwdlNodeLock = IOLockAlloc();
    gAwdlNodes = static_cast<sheng_awdl_nodes *>(IOMallocData(sizeof(*gAwdlNodes)));
    if (gAwdlNodes)
        sheng_awdl_nodes_init(gAwdlNodes);
    if (!gAwdlNodeLock || !gAwdlNodes) {
        if (gAwdlNodes)
            IOFreeData(gAwdlNodes, sizeof(*gAwdlNodes));
        if (gAwdlNodeLock)
            IOLockFree(gAwdlNodeLock);
        gAwdlNodes = nullptr;
        gAwdlNodeLock = nullptr;
        awdlLog("wifi-awdl: neighbour table allocation failed\n");
    }

    gAwdlEthOps.output = awdlOutput;
    gAwdlEthOps.request = awdlIoctlRequest;
    gAwdlEthOps.kernelRequest = awdlKernelRequest;
    const OSSymbol *fn = OSSymbol::withCString(kX1EAwdlAttachFunction);
    IOReturn r = fn ? svc->callPlatformFunction(fn, false, &gAwdlEthOps, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
    OSSafeReleaseNULL(fn);
    svc->release();

    gAwdlEthAttached = (r == kIOReturnSuccess && gAwdlEthOps.link && gAwdlEthOps.ifnet && gAwdlEthOps.mac && gAwdlEthOps.postEvent);
    if (!gAwdlEthAttached) {
        if (gAwdlNodes)
            IOFreeData(gAwdlNodes, sizeof(*gAwdlNodes));
        if (gAwdlNodeLock)
            IOLockFree(gAwdlNodeLock);
        gAwdlNodes = nullptr;
        gAwdlNodeLock = nullptr;
        IOFreeData(gAwdlState, sizeof(*gAwdlState));
        gAwdlState = nullptr;
        IOLockFree(gAwdlLock);
        gAwdlLock = nullptr;
        awdlLog("wifi-awdl: attach to awdl0 failed rc=%#x\n", r);
        return;
    }

    uint8_t ethMac[6];
    if (gAwdlEthOps.mac(ethMac))
        memcpy(gAwdlState->mac, ethMac, 6);

    uint32_t dpMode = 1u;
    if (PE_parse_boot_argn("x1e-awdl-dp", &dpMode, sizeof(dpMode))) {
        if (dpMode > 4u)
            dpMode = 4u;
    }
    __atomic_store_n(&gAwdlDpMode, dpMode, __ATOMIC_RELAXED);
    nw_awdl_set_dp_mode(dpMode);
    uint32_t dpBulkArg = 0u;
    if (PE_parse_boot_argn("x1e-awdl-dpbulk", &dpBulkArg, sizeof(dpBulkArg)) && nw_awdl_set_dp_bulk(dpBulkArg) != 0)
        awdlLog("wifi-awdl: x1e-awdl-dpbulk=%u out of range\n", dpBulkArg);
    uint32_t residentArg = 3u; // NW_AWDL_RESIDENT_TALK; without en0 on 5 GHz it does nothing
    if (PE_parse_boot_argn("x1e-awdl-resident", &residentArg, sizeof(residentArg)) && nw_awdl_set_resident(residentArg) != 0)
        awdlLog("wifi-awdl: x1e-awdl-resident=%#x out of range\n", residentArg);
    __atomic_store_n(&gAwdlTargetMtu, awdlMtuForDp(dpMode), __ATOMIC_RELAXED);

    if (ifnet_t ifp = awdlIfnet()) {
        const uint32_t targetMtu = __atomic_load_n(&gAwdlTargetMtu, __ATOMIC_RELAXED);
        const errno_t mtuRc = ifnet_set_mtu(ifp, targetMtu);
        awdlLog("wifi-awdl: set awdl0 mtu=%u dp_mode=%u rc=%d\n", targetMtu, dpMode, static_cast<int>(mtuRc));
    }

    nw_wifi_awdl_set_events(&kAwdlDriverEvents);
    char lockCc[8] = {};
    if (PE_parse_boot_argn("x1e-awdl-cc", lockCc, sizeof(lockCc)) || PE_parse_boot_argn("awdl-cc", lockCc, sizeof(lockCc))) {
        lockCc[sizeof(lockCc) - 1u] = '\0';
        const int lockRc = sheng_awdl_lock_country(gAwdlState, &kAwdlOps, lockCc);
        awdlLog("wifi-awdl: country lock rc=%d cc=%s master_ch=%u\n", lockRc, gAwdlState->country_code,
                gAwdlState->master_chan);
    }
    uint32_t rxcfg = 0u, hold = 0u;
    if (PE_parse_boot_argn("x1e-awdl-rxcfg", &rxcfg, sizeof(rxcfg)) &&
        nw_awdl_set_rxcfg_default(static_cast<int>(rxcfg)) != 0)
        awdlLog("wifi-awdl: x1e-awdl-rxcfg=%u ignored\n", rxcfg);
    if (PE_parse_boot_argn("x1e-awdl-hold", &hold, sizeof(hold)))
        nw_awdl_set_discovery_hold(hold == 1u);
    uint32_t capMs = 0u, capGap = 2000u;
    PE_parse_boot_argn("x1e-awdl-capture", &capMs, sizeof(capMs));
    PE_parse_boot_argn("x1e-awdl-capgap", &capGap, sizeof(capGap));
    if (nw_awdl_set_capture(capMs, capGap) != 0)
        awdlLog("wifi-awdl: x1e-awdl-capture=%u capgap=%u ignored\n", capMs, capGap);
    uint32_t txp0 = 0u, txp1 = 0u;
    if (PE_parse_boot_argn("x1e-awdl-txp0", &txp0, sizeof(txp0)))
        __atomic_store_n(&gAwdlTxp0, txp0, __ATOMIC_RELAXED);
    if (PE_parse_boot_argn("x1e-awdl-txp1", &txp1, sizeof(txp1)))
        __atomic_store_n(&gAwdlTxp1, txp1, __ATOMIC_RELAXED);
    nw_awdl_set_offchan_tx_params(__atomic_load_n(&gAwdlTxp0, __ATOMIC_RELAXED),
                                  __atomic_load_n(&gAwdlTxp1, __ATOMIC_RELAXED));
    gAwdlStarted = true;
    IOLockLock(gAwdlLock);
    opsSetLink(nullptr, 0);
    IOLockUnlock(gAwdlLock);
    if (IOService::getPMRootDomain())
        (void)registerSleepWakeInterest(awdlSleepInterest, nullptr, nullptr);
    uint32_t avail = 1u;
    postAwdlEvent(nullptr, SHENG_A80211_EV_DRIVER_AVAILABLE, &avail, sizeof(avail));
    awdlLog("wifi-awdl: started awdl0 mac=%02x:%02x:%02x:%02x:%02x:%02x\n",
            gAwdlState->mac[0], gAwdlState->mac[1], gAwdlState->mac[2],
            gAwdlState->mac[3], gAwdlState->mac[4], gAwdlState->mac[5]);
}

extern "C" uint32_t x1e_wifi_awdl_coex_flags(void)
{
    if (!gAwdlStarted || !gAwdlLock || !gAwdlState)
        return 0u;
    nw_wifi_awdl_status drv = {};
    nw_wifi_awdl_status_get(&drv);
    if (!drv.enabled)
        return 0u;

    uint32_t flags = kX1EAwdlCoexEnabled | (drv.busy ? kX1EAwdlCoexBusy : 0u);
    uint32_t peerTr = 0, explTr = 0;
    IOLockLock(gAwdlLock);
    peerTr = gAwdlState->peer_traffic_active;
    explTr = gAwdlState->explicit_awdl_active;
    IOLockUnlock(gAwdlLock);
    if (drv.peer_count > 0u || peerTr != 0u || explTr != 0u)
        flags |= kX1EAwdlCoexActivePeer;

    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
    const uint64_t nowMs = ns / 1000000ULL;
    const uint32_t totalData = drv.tx_data + drv.rx_data +
                               __atomic_load_n(&gAwdlTxCount, __ATOMIC_RELAXED) +
                               __atomic_load_n(&gAwdlRxCount, __ATOMIC_RELAXED);
    const uint32_t prevData = __atomic_load_n(&gLastDataPackets, __ATOMIC_RELAXED);
    if (totalData != prevData) {
        __atomic_store_n(&gLastDataPackets, totalData, __ATOMIC_RELAXED);
        __atomic_store_n(&gLastDataMoveMs, nowMs, __ATOMIC_RELAXED);
    }
    const uint64_t lastMoveMs = __atomic_load_n(&gLastDataMoveMs, __ATOMIC_RELAXED);
    if (lastMoveMs != 0ULL && nowMs >= lastMoveMs && (nowMs - lastMoveMs) < 15000ULL)
        flags |= (kX1EAwdlCoexActivePeer | kX1EAwdlCoexDataActive);

    return flags;
}
