// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. Ported from UniXNU-sheng/package/WifiAwdl.h for X1EWifi.
// Kernel entry points for macOS software AWDL (awdl0) on X1E80100 / WCN7850.
#ifndef X1E_WIFI_AWDL_H
#define X1E_WIFI_AWDL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    kX1EAwdlCoexEnabled    = 1u << 0, // awdl0 sync enabled by wifip2pd
    kX1EAwdlCoexActivePeer = 1u << 1, // live AWDL peer(s) or explicit traffic session
    kX1EAwdlCoexDataActive = 1u << 2, // AWDL data TX/RX moved within last 15 s
    kX1EAwdlCoexBusy       = 1u << 3, // a search began, or a device appeared or talks to us
};

void x1e_wifi_awdl_register_sysctl(void);
void x1e_wifi_awdl_start(const uint8_t primary_mac[6]);
void x1e_wifi_awdl_sleep_quiesce(void);
void x1e_wifi_awdl_radio_power(int on);
uint32_t x1e_wifi_awdl_coex_flags(void);

#ifdef __cplusplus
}
#endif

#endif // X1E_WIFI_AWDL_H
