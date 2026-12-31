// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for X1EApple80211Phy 802.11be & modern VHT/EHT 160 MHz IE parsing.
#include "X1EApple80211Phy.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

static void appendIe(std::vector<uint8_t> &buf, uint8_t id, const std::vector<uint8_t> &payload)
{
    buf.push_back(id);
    buf.push_back(static_cast<uint8_t>(payload.size()));
    buf.insert(buf.end(), payload.begin(), payload.end());
}

static void testSupportedPhyMask()
{
    static_assert(X1E_PHY_MODE_11BE == 0x0200u, "CoreWiFi bit 9 is 802.11be");
    static_assert(X1E_CHAN_WIDTH_160 == 0x0800u, "CoreWiFi bit 11 is 160 MHz");
    static_assert(X1E_PHY_MODE_SUPPORTED_WCN7850 == 0x039fu, "a/b/g/n/ac/ax/be supported bitmask");
}

static void testCapturedWifi7Router160Mhz5Ghz()
{
    // Real IEs captured from a 5 GHz channel-40 (5200 MHz) 160 MHz Wi-Fi 7 (802.11be) AP:
    // VHT Operation: width=1, CCFS0=42 (0x2a), CCFS1=50 (0x32), |50-42| == 8 -> 160 MHz;
    // EHT Capabilities (ext=108, len=18) + EHT Operation (ext=106, len=6, info-present=0).
    std::vector<uint8_t> ie;
    appendIe(ie, 45, std::vector<uint8_t>(26, 0x00));
    appendIe(ie, 61, {0x28, 0x07, 0x06, 0x00});
    appendIe(ie, 191, std::vector<uint8_t>(12, 0x00));
    appendIe(ie, 192, {0x01, 0x2a, 0x32, 0xfc, 0xff});
    appendIe(ie, 255, {0x23, 0x09, 0x01, 0x08, 0x1a, 0x40});
    appendIe(ie, 255, {0x24, 0xf4, 0x3f, 0x00, 0x37, 0xfc, 0xff});
    appendIe(ie, 255, {0x6c, 0x17, 0x00, 0xe0, 0x1f, 0x1b, 0x00, 0x18, 0x76, 0x18, 0x36, 0x00,
                       0x44, 0x44, 0x44, 0x44, 0x44, 0x44});
    appendIe(ie, 255, {0x6a, 0x04, 0x11, 0x00, 0x00, 0x00});

    uint32_t phy = 0, bw = 0;
    x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 5200u, &phy, &bw);
    assert(phy == X1E_PHY_MODE_11BE);
    assert(bw == X1E_CHAN_WIDTH_160);
}

static void testVhtWidthsModernAndLegacy()
{
    uint32_t phy = 0, bw = 0;

    // 80 MHz: VHT Op width=1, CCFS0=42, CCFS1=0
    {
        std::vector<uint8_t> ie;
        appendIe(ie, 191, std::vector<uint8_t>(12, 0));
        appendIe(ie, 192, {0x01, 42, 0, 0xfc, 0xff});
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 5180u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11AC);
        assert(bw == X1E_CHAN_WIDTH_80);
    }

    // Modern 160 MHz DFS (ch 100..128): width=1, CCFS0=122, CCFS1=114, |114-122| == 8
    {
        std::vector<uint8_t> ie;
        appendIe(ie, 191, std::vector<uint8_t>(12, 0));
        appendIe(ie, 192, {0x01, 122, 114, 0xfc, 0xff});
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 5600u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11AC);
        assert(bw == X1E_CHAN_WIDTH_160);
    }

    // Modern 80+80 MHz: width=1, CCFS0=42, CCFS1=155, |155-42| > 16
    {
        std::vector<uint8_t> ie;
        appendIe(ie, 191, std::vector<uint8_t>(12, 0));
        appendIe(ie, 192, {0x01, 42, 155, 0xfc, 0xff});
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 5180u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11AC);
        assert(bw == X1E_CHAN_WIDTH_160);
    }

    // Legacy 160 MHz (width=2) and 80+80 MHz (width=3)
    for (uint8_t legacyW : {uint8_t(2), uint8_t(3)}) {
        std::vector<uint8_t> ie;
        appendIe(ie, 191, std::vector<uint8_t>(12, 0));
        appendIe(ie, 192, {legacyW, 50, 0, 0xfc, 0xff});
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 5180u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11AC);
        assert(bw == X1E_CHAN_WIDTH_160);
    }
}

static void testEhtOperationWidths6GhzAnd320Mhz()
{
    uint32_t phy = 0, bw = 0;

    // 6 GHz EHT Operation with EHT Operation Info Present (d[1]=0x01) and 320 MHz (d[6]=0x04) -> caps to 160 MHz.
    {
        std::vector<uint8_t> ie;
        appendIe(ie, 255, {35, 0, 0, 0});
        appendIe(ie, 255, {106, 0x01, 0x00, 0x00, 0x00, 0x00, 0x04, 31, 63});
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 6115u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11BE);
        assert(bw == X1E_CHAN_WIDTH_160);
    }

    // EHT Operation 80 MHz (d[6]=0x02) without VHT Op
    {
        std::vector<uint8_t> ie;
        appendIe(ie, 255, {106, 0x01, 0x00, 0x00, 0x00, 0x00, 0x02, 7, 0});
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 5975u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11BE);
        assert(bw == X1E_CHAN_WIDTH_80);
    }

    // EHT Operation 40 MHz on 2.4 GHz (d[6]=0x01)
    {
        std::vector<uint8_t> ie;
        appendIe(ie, 255, {106, 0x01, 0x00, 0x00, 0x00, 0x00, 0x01, 3, 0});
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 2412u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11BE);
        assert(bw == X1E_CHAN_WIDTH_40);
    }
}

static void testHe6GhzAndLegacyFallbacksAndBounds()
{
    uint32_t phy = 0, bw = 0;

    // 6 GHz HE Operation with 160 MHz (op6g_present = d[3]&2, ch_width = 3)
    {
        std::vector<uint8_t> ie;
        appendIe(ie, 255, {36, 0x00, 0x00, 0x02, 0x00, 0xfc, 0xff, 5, 0x03, 7, 15, 0});
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 5975u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11AX);
        assert(bw == X1E_CHAN_WIDTH_160);
    }

    // HT 40 MHz on 2.4 GHz
    {
        std::vector<uint8_t> ie;
        appendIe(ie, 45, std::vector<uint8_t>(26, 0));
        appendIe(ie, 61, {6, 0x05}); // secondary above (1) + 40 MHz bit (4)
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 2437u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11N);
        assert(bw == X1E_CHAN_WIDTH_40);
    }

    // HT Op with reserved secondary=2 must stay 20 MHz
    {
        std::vector<uint8_t> ie;
        appendIe(ie, 45, std::vector<uint8_t>(26, 0));
        appendIe(ie, 61, {6, 0x06});
        x1e_a80211_parse_bss_phy_and_width(ie.data(), static_cast<uint16_t>(ie.size()), 2437u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11N);
        assert(bw == X1E_CHAN_WIDTH_20);
    }

    // Null / empty / truncated IEs must not over-read and must fall back cleanly by band.
    x1e_a80211_parse_bss_phy_and_width(nullptr, 0, 2412u, &phy, &bw);
    assert(phy == X1E_PHY_MODE_11G && bw == X1E_CHAN_WIDTH_20);
    x1e_a80211_parse_bss_phy_and_width(nullptr, 0, 5180u, &phy, &bw);
    assert(phy == X1E_PHY_MODE_11A && bw == X1E_CHAN_WIDTH_20);
    x1e_a80211_parse_bss_phy_and_width(nullptr, 0, 5975u, &phy, &bw);
    assert(phy == X1E_PHY_MODE_11AX && bw == X1E_CHAN_WIDTH_20);

    // Truncated EHT Operation claiming Info Present (len=7 < 9) and truncated EHT Caps (len=4 < 12)
    {
        const uint8_t trunc[] = {
            255, 4, 108, 0, 0, 0,             // too short for EHT Caps
            255, 7, 106, 0x01, 0, 0, 0, 0, 4, // EHT Op says info present, but truncated (<9)
            192, 5, 0x01, 42                  // declared len=5 exceeds remaining buffer
        };
        x1e_a80211_parse_bss_phy_and_width(trunc, static_cast<uint16_t>(sizeof(trunc)), 5200u, &phy, &bw);
        assert(phy == X1E_PHY_MODE_11BE);
        assert(bw == X1E_CHAN_WIDTH_20);
    }
}

int main()
{
    testSupportedPhyMask();
    testCapturedWifi7Router160Mhz5Ghz();
    testVhtWidthsModernAndLegacy();
    testEhtOperationWidths6GhzAnd320Mhz();
    testHe6GhzAndLegacyFallbacksAndBounds();
    std::printf("test_wifi_phy_ie: PASS\n");
    return 0;
}
