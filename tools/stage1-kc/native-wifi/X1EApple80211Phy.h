// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EApple80211Phy: host-testable 802.11 Information Element PHY mode and
// channel width parser for X1EApple80211.cpp.
//
// Clean-room from IEEE 802.11-2020 (Tables 9-168, 9-274), IEEE 802.11ax
// (HE Capabilities ext 35 / HE Operation ext 36), IEEE 802.11be (EHT Operation
// ext 106 / EHT Capabilities ext 108), and macOS 27 CoreWiFi CWFChannel /
// CWFDescriptionForPHYMode bit definitions.
#ifndef X1E_APPLE80211_PHY_H
#define X1E_APPLE80211_PHY_H

#include <stdbool.h>
#include <stdint.h>

// Apple80211 channel width flags (CoreWiFi CWFChannel width bits):
// bit 1 = 20 MHz, bit 2 = 40 MHz, bit 10 = 80 MHz, bit 11 = 160 MHz.
#define X1E_CHAN_WIDTH_20  0x0002u
#define X1E_CHAN_WIDTH_40  0x0004u
#define X1E_CHAN_WIDTH_80  0x0400u
#define X1E_CHAN_WIDTH_160 0x0800u

// Apple80211 PHY mode flags (CoreWiFi CWFDescriptionForPHYMode):
// bit 0 = auto, 1 = 11a, 2 = 11b, 3 = 11g, 4 = 11n, 7 = 11ac, 8 = 11ax, 9 = 11be.
#define X1E_PHY_MODE_AUTO 0x0001u
#define X1E_PHY_MODE_11A  0x0002u
#define X1E_PHY_MODE_11B  0x0004u
#define X1E_PHY_MODE_11G  0x0008u
#define X1E_PHY_MODE_11N  0x0010u
#define X1E_PHY_MODE_11AC 0x0080u
#define X1E_PHY_MODE_11AX 0x0100u
#define X1E_PHY_MODE_11BE 0x0200u
#define X1E_PHY_MODE_SUPPORTED_WCN7850 \
    (X1E_PHY_MODE_AUTO | X1E_PHY_MODE_11A | X1E_PHY_MODE_11B | X1E_PHY_MODE_11G | \
     X1E_PHY_MODE_11N | X1E_PHY_MODE_11AC | X1E_PHY_MODE_11AX | X1E_PHY_MODE_11BE)

static inline unsigned x1e_a80211_bw_rank(uint32_t width_flag)
{
    switch (width_flag) {
    case X1E_CHAN_WIDTH_160: return 4u;
    case X1E_CHAN_WIDTH_80:  return 3u;
    case X1E_CHAN_WIDTH_40:  return 2u;
    default:                 return 1u;
    }
}

static inline uint32_t x1e_a80211_wider_bw(uint32_t cur, uint32_t cand)
{
    return x1e_a80211_bw_rank(cand) > x1e_a80211_bw_rank(cur) ? cand : cur;
}

// Parse 802.11 Information Elements (HT/VHT/HE/EHT Capabilities & Operation)
// to derive the Apple80211 PHY mode bit and channel width flag.
static inline void x1e_a80211_parse_bss_phy_and_width(const uint8_t *ie, uint16_t ie_len, uint32_t mhz,
                                                      uint32_t *phy_mode_out, uint32_t *width_flag_out)
{
    bool has_ht = false, has_vht = false, has_he = false, has_eht = false;
    uint32_t bw = X1E_CHAN_WIDTH_20;

    if (ie) {
        for (unsigned o = 0; o + 2u <= ie_len && o + 2u + ie[o + 1] <= ie_len; o += 2u + ie[o + 1]) {
            const uint8_t id = ie[o];
            const uint8_t len = ie[o + 1];
            const uint8_t *d = ie + o + 2u;
            if (id == 45u && len >= 26u) {
                has_ht = true;
            } else if (id == 61u && len >= 2u) {
                // HT Operation (IEEE 802.11 Table 9-168):
                // d[1] bits 0..1 = secondary channel offset (1 above, 3 below), bit 2 = STA channel width (40 MHz).
                const uint8_t sec = d[1] & 0x03u;
                if ((d[1] & 0x04u) && (sec == 1u || sec == 3u))
                    bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_40);
            } else if (id == 191u && len >= 12u) {
                has_vht = true;
            } else if (id == 192u && len >= 3u) {
                // VHT Operation (IEEE 802.11-2020 Table 9-274):
                // d[0]=2 or 3: legacy 160 / 80+80 MHz.
                // d[0]=1: 80 MHz when CCFS1==0; 160 MHz when |CCFS1-CCFS0|==8; 80+80 MHz when |CCFS1-CCFS0|>16.
                if (d[0] == 2u || d[0] == 3u) {
                    bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_160);
                } else if (d[0] == 1u) {
                    const uint8_t ccfs0 = d[1];
                    const uint8_t ccfs1 = d[2];
                    const uint8_t diff = ccfs1 > ccfs0 ? (uint8_t)(ccfs1 - ccfs0) : (uint8_t)(ccfs0 - ccfs1);
                    if (ccfs1 != 0u && (diff == 8u || diff > 16u))
                        bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_160);
                    else
                        bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_80);
                }
            } else if (id == 255u && len >= 1u) {
                const uint8_t ext = d[0];
                if (ext == 35u) {
                    has_he = true; // HE Capabilities (802.11ax)
                } else if (ext == 36u && len >= 7u) {
                    // HE Operation (802.11ax): parse 6 GHz Operation Information bandwidth when present.
                    has_he = true;
                    const bool vht_present = (d[2] & 0x40u) != 0;
                    const bool cohosted = (d[2] & 0x80u) != 0;
                    const bool op6g_present = (d[3] & 0x02u) != 0;
                    const unsigned pos = 7u + (vht_present ? 3u : 0u) + (cohosted ? 1u : 0u);
                    if (op6g_present && pos + 5u <= len) {
                        const uint32_t ch_width = d[pos + 1] & 0x03u;
                        if (ch_width == 3u)
                            bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_160);
                        else if (ch_width == 2u)
                            bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_80);
                        else if (ch_width == 1u)
                            bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_40);
                    }
                } else if (ext == 108u && len >= 12u) {
                    has_eht = true; // EHT Capabilities (802.11be)
                } else if (ext == 106u && len >= 6u) {
                    // EHT Operation (IEEE 802.11be 9.4.2.311):
                    // d[0]=106, d[1] bit 0 = EHT Operation Info Present, d[2..5] = Basic EHT-MCS & Nss Set.
                    // When present and len >= 9, d[6] bits 0..2 = Channel Width (0=20, 1=40, 2=80, 3=160, 4=320).
                    // macOS 27 CWFChannel width flags top out at 160 MHz (0x0800), so 320 MHz maps to 160 MHz.
                    has_eht = true;
                    if ((d[1] & 0x01u) && len >= 9u) {
                        const uint32_t eht_bw = d[6] & 0x07u;
                        if (eht_bw == 3u || eht_bw == 4u)
                            bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_160);
                        else if (eht_bw == 2u)
                            bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_80);
                        else if (eht_bw == 1u)
                            bw = x1e_a80211_wider_bw(bw, X1E_CHAN_WIDTH_40);
                    }
                }
            }
        }
    }

    uint32_t phy = 0;
    if (has_eht)
        phy = X1E_PHY_MODE_11BE;
    else if (has_he)
        phy = X1E_PHY_MODE_11AX;
    else if (has_vht)
        phy = X1E_PHY_MODE_11AC;
    else if (has_ht)
        phy = X1E_PHY_MODE_11N;
    else
        phy = mhz >= 5925u ? X1E_PHY_MODE_11AX : mhz >= 4900u ? X1E_PHY_MODE_11A : X1E_PHY_MODE_11G;

    if (phy_mode_out)
        *phy_mode_out = phy;
    if (width_flag_out)
        *width_flag_out = bw;
}

#endif
