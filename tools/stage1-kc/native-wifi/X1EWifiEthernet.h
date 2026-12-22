// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// W5: the link between X1EWifi (the WCN7850 board kext) and X1EEthernet (en0, native-display/X1EEthernet.cpp).
// Same idea as UniXNU sheng's ShengEthernet / WifiNet (BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors):
// en0 exists from early boot (IOTimeSync needs a built-in IOEthernetInterface before WindowServer can run); once the
// radio is up, the Wi-Fi kext attaches to it and en0 carries the Wi-Fi frames.
//
// No link-time dependency between the two kexts: X1EWifi finds the X1EEthernet service and calls
// callPlatformFunction(kX1EWifiAttachFunction, false, &X1EWifiEthernetOps, nullptr, nullptr, nullptr). Only a data
// pointer crosses that call; the function pointers inside the struct are signed for their own types on both sides.
#ifndef X1E_WIFI_ETHERNET_H
#define X1E_WIFI_ETHERNET_H

#include <stddef.h>
#include <stdint.h>
#include <sys/kpi_mbuf.h>
#include <net/kpi_interface.h>

#define kX1EWifiAttachFunction "x1e-wifi-attach"
#define kX1EAwdlAttachFunction "x1e-awdl-attach"

#define X1E_SIOCSA80211 0x802869c8UL   // _IOW('i', 200, struct apple80211req)
#define X1E_SIOCGA80211 0xc02869c9UL   // _IOWR('i', 201, struct apple80211req)

typedef int (*x1e_wifi_packet_reader)(void *context, size_t offset, void *destination, size_t length);

struct X1EWifiEthernetOps {
    // Filled by X1EWifi before the call.
    // Takes the frame (Ethernet header + payload) and returns 0, or returns nonzero and leaves it with the caller.
    int (*output)(mbuf_t packet);
    // W6 (Apple80211, X1EApple80211.cpp): airportd's requests on en0. `request` is the SIOCGA80211 / SIOCSA80211 ioctl
    // (req points at the 40-byte apple80211req, its data in the caller's address space); `kernelRequest` is the same request
    // from en0's user client, its data in a kernel buffer of `capacity` bytes. Both return an errno. Either may be null.
    int (*request)(unsigned long cmd, void *req);
    int (*kernelRequest)(unsigned long cmd, void *req, void *buffer, uint32_t capacity);
    // Filled by X1EEthernet during the call. All are called from the Wi-Fi worker thread only.
    void (*input)(const uint8_t *eth, size_t length);   // one received frame; copied before return
    void (*inputPacket)(void *context, size_t length, x1e_wifi_packet_reader reader); // zero-linearize RX with 2-byte IP alignment
    void (*inputFlush)(void);                            // end of a receive batch
    void (*link)(int up);                                // 802.1X port authorized (1) / link gone (0)
    void (*address)(const uint8_t mac[6]);               // the radio's address; en0 takes it over
    void (*quality)(bool stationUp, int dbm);             // from the worker, never from a BSD ioctl
};

struct X1EAwdlEthernetOps {
    // Filled by X1EWifi (X1EWifiAwdl.cpp) before the call.
    int (*output)(mbuf_t packet);
    int (*request)(unsigned long cmd, void *req);
    int (*kernelRequest)(unsigned long cmd, void *req, void *buffer, uint32_t capacity);
    // Filled by X1EEthernet (awdl0 controller) during callPlatformFunction(kX1EAwdlAttachFunction).
    void (*link)(int up);
    ifnet_t (*ifnet)(void);
    bool (*mac)(uint8_t out[6]);
    void (*postEvent)(uint32_t code, const void *payload, size_t length);
};

#endif
