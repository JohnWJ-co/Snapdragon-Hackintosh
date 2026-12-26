// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side ASan + UBSan white-box unit tests for X1E80100 deep sleep board power
// gating (GCC 18-GDSC, DWC3 USB sleep gate, PCIe ASPM L1/L1SS, eDP D3 + Link Retrain)
// and optional XNU sleep helpers (PDC v3.0 RTL fix, QTMR slicing, 19.2->24 MHz clock).
//
// Build (standalone driver tests):
//   clang++ -std=c++17 -O2 -Wall -Wextra -fsanitize=address,undefined \
//     tools/stage1-kc/native-display/test_sleep_board_power.cpp -o /tmp/test_sleep_bp && /tmp/test_sleep_bp
// Build (full XNU + driver tests after tools/stage1-kernel/prepare-tree.sh):
//   clang++ -std=c++17 -O2 -Wall -Wextra -fsanitize=address,undefined \
//     -DX1E_TEST_WITH_XNU_HEADERS -Ibuild/xnu-x1e/xnu/osfmk \
//     tools/stage1-kc/native-display/test_sleep_board_power.cpp -o /tmp/test_sleep_all && /tmp/test_sleep_all

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "X1EBoardPower.h"
#include "X1EEdpLink.h"
#include "../native-nvme/x1e_nvme_pm_policy.h"

#ifdef X1E_TEST_WITH_XNU_HEADERS
#include "arm64/x1e_pdc_wake.h"
#include "arm64/x1e_psci_pd.h"
#include "arm64/x1e_s2idle_policy.h"
#endif

// ============================================================================
// Test 1: GCC 18-GDSC Tiered Sleep Gating
// ============================================================================
struct MockGcc {
    uint32_t regs[0xC0000u / 4u] = {};
    uint32_t wrCount = 0u;
    bool lostContents = false;
    std::vector<uint32_t> wrLog;
};

static uint32_t mockGccRd(void *ctx, uint32_t off)
{
    return static_cast<MockGcc *>(ctx)->regs[off / 4u];
}

static void mockGccWr(void *ctx, uint32_t off, uint32_t val)
{
    auto *m = static_cast<MockGcc *>(ctx);
    m->regs[off / 4u] = val;
    m->wrCount++;
    // Dropping the retention request while the power is down or coming back would lose the registers.
    if (!(val & x1e_board_pwr::kGdscrRetainFf) && (m->regs[(off + 4u) / 4u] & x1e_board_pwr::kCfgGdscrPwrDownDone))
        m->lostContents = true;
    m->wrLog.push_back(off);
    if (val & x1e_board_pwr::kGdscrSwCollapse) {
        m->regs[(off + 4u) / 4u] = x1e_board_pwr::kCfgGdscrPwrDownDone;
        m->regs[off / 4u] &= ~x1e_board_pwr::kGdscrPwrOn;
    } else {
        m->regs[(off + 4u) / 4u] = x1e_board_pwr::kCfgGdscrPwrUpDone;
        m->regs[off / 4u] |= x1e_board_pwr::kGdscrPwrOn;
    }
}

static void noopDelay(void *, uint32_t) {}

static void test_gcc_gdsc()
{
    MockGcc m;
    for (uint32_t i = 0u; i < x1e_board_pwr::kX1EGdscCount; ++i) {
        const uint32_t off = x1e_board_pwr::kX1EGdscs[i].gdscrOff;
        m.regs[off / 4u] = x1e_board_pwr::kGdscrPwrOn;
        m.regs[(off + 4u) / 4u] = x1e_board_pwr::kCfgGdscrPwrUpDone;
    }
    m.regs[x1e_board_pwr::kX1EGdscs[1].gdscrOff / 4u] = x1e_board_pwr::kGdscrSwCollapse;
    m.regs[(x1e_board_pwr::kX1EGdscs[1].gdscrOff + 4u) / 4u] = x1e_board_pwr::kCfgGdscrPwrDownDone;
    m.regs[x1e_board_pwr::kX1EGdscs[5].gdscrOff / 4u] |= x1e_board_pwr::kGdscrHwControl;

    x1e_board_pwr::MmioBus bus = { &m, mockGccRd, mockGccWr, noopDelay };
    x1e_board_pwr::GdscSleepState st{};

    x1e_board_pwr::gdscEnterSleep(bus, 0u, 0u, st);
    assert(m.wrCount == 0u);
    assert((st.alreadyOffMask & (1u << 1)) != 0u);
    assert((st.activeMaskBefore & (1u << 0)) != 0u);

    x1e_board_pwr::gdscEnterSleep(bus, 3u, 0u, st);
    assert((st.collapsedMask & (1u << 0)) != 0u);
    assert((st.collapsedMask & (1u << 1)) == 0u);
    assert((st.collapsedMask & (1u << 5)) == 0u);
    assert((st.collapsedMask & (1u << 6)) != 0u);
    assert((st.collapsedMask & (1u << 10)) != 0u);
    assert(st.timeoutMask == 0u);

    // Retention is requested by a write of its own, before the one that cuts the power.
    const uint32_t prim = x1e_board_pwr::kX1EGdscs[10].gdscrOff;
    assert(m.wrLog.size() == 1u + 15u * 2u);
    assert(m.wrLog[0] == x1e_board_pwr::kX1EGdscs[0].gdscrOff && m.wrLog[1] != m.wrLog[0]);
    assert((m.regs[prim / 4u] & x1e_board_pwr::kGdscrRetainFf) != 0u);
    assert((m.regs[x1e_board_pwr::kX1EGdscs[0].gdscrOff / 4u] & x1e_board_pwr::kGdscrRetainFf) == 0u);

    m.wrLog.clear();
    x1e_board_pwr::gdscExitSleep(bus, st);
    assert(st.restoredMask == (st.collapsedMask & ~3u));
    assert((st.restoredMask & (1u << 6)) != 0u); // a USB4 tunnel comes back as well
    assert(m.wrLog.size() == 15u * 2u && !m.lostContents);
    assert(m.wrLog.front() == x1e_board_pwr::kX1EGdscs[17].gdscrOff);
    assert(m.wrLog.back() == x1e_board_pwr::kX1EGdscs[2].gdscrOff);
    for (uint32_t i = 2u; i < x1e_board_pwr::kX1EGdscCount; ++i) {
        const uint32_t before = x1e_board_pwr::kGdscrPwrOn | (i == 5u ? x1e_board_pwr::kGdscrHwControl : 0u);
        assert(m.regs[x1e_board_pwr::kX1EGdscs[i].gdscrOff / 4u] == before);
    }
    printf("[PASS] test_gcc_gdsc\n");
}

// Collapses everything `skip` allows and returns the names of the domains that lost power.
static std::vector<const char *> cutWith(uint32_t skip)
{
    static MockGcc m;
    m = MockGcc{};
    for (const auto &d : x1e_board_pwr::kX1EGdscs) {
        m.regs[d.gdscrOff / 4u] = x1e_board_pwr::kGdscrPwrOn;
        m.regs[(d.gdscrOff + 4u) / 4u] = x1e_board_pwr::kCfgGdscrPwrUpDone;
    }
    x1e_board_pwr::MmioBus bus = { &m, mockGccRd, mockGccWr, noopDelay };
    x1e_board_pwr::GdscSleepState st{};
    x1e_board_pwr::gdscEnterSleep(bus, 3u, skip, st);
    std::vector<const char *> cut;
    for (const auto &d : x1e_board_pwr::kX1EGdscs)
        if (!(m.regs[d.gdscrOff / 4u] & x1e_board_pwr::kGdscrPwrOn)) cut.push_back(d.name);
    return cut;
}

static void test_gdsc_skip()
{
    using x1e_board_pwr::gdscSkipMask;
    using x1e_board_pwr::kUsbGateShut;
    auto has = [](const std::vector<const char *> &v, const char *n) {
        for (const char *e : v) if (!strcmp(e, n)) return true;
        return false;
    };
    // The USB driver did not hand its controllers over: no USB domain may go, whatever the port bits say.
    for (uint32_t gate : {0u, 1u, 7u}) {
        const auto cut = cutWith(gdscSkipMask(gate, false, false));
        assert(cut.size() == 8u);
        for (const char *n : cut) assert(!strstr(n, "usb30") && !strstr(n, "usb20") && !strstr(n, "usb_"));
        assert(has(cut, "usb4_0") && has(cut, "pcie2_tun") && has(cut, "ufs_phy"));
    }
    assert(cutWith(gdscSkipMask(kUsbGateShut, false, false)).size() == x1e_board_pwr::kX1EGdscCount);
    // Each port keeps its own controller and PHY and nothing else.
    const char *owned[3][2] = {{"usb30_prim", "usb_0_phy"}, {"usb30_sec", "usb_1_phy"}, {"usb30_tert", "usb_2_phy"}};
    for (uint32_t p = 0u; p < 3u; ++p) {
        const auto cut = cutWith(gdscSkipMask(kUsbGateShut | (1u << p), false, false));
        assert(cut.size() == x1e_board_pwr::kX1EGdscCount - 2u);
        assert(!has(cut, owned[p][0]) && !has(cut, owned[p][1]));
    }
    // USB4 in use: its routers and tunnels stay.
    const auto usb4 = cutWith(gdscSkipMask(kUsbGateShut, true, false));
    assert(usb4.size() == x1e_board_pwr::kX1EGdscCount - 6u);
    for (const char *n : usb4) assert(!strstr(n, "usb4") && !strstr(n, "tun"));
    // A display on a Type-C port: every USB domain stays, the unused ones may still go.
    const auto dp = cutWith(gdscSkipMask(kUsbGateShut, true, true));
    assert(dp.size() == 2u && has(dp, "ufs_phy") && has(dp, "ufs_mem_phy"));
    printf("[PASS] test_gdsc_skip\n");
}

// ============================================================================
// Test 2: DWC3 USB3 Sleep Clock/PHY Gate
// ============================================================================
struct MockDwc3 {
    uint32_t regs[0x10000u / 4u] = {};
};

static uint32_t mockDwc3Rd(void *ctx, uint32_t off) { return static_cast<MockDwc3 *>(ctx)->regs[off / 4u]; }
static void mockDwc3Wr(void *ctx, uint32_t off, uint32_t val)
{
    auto *m = static_cast<MockDwc3 *>(ctx);
    m->regs[off / 4u] = val;
    if (off == 0x20u) {
        if ((val & 1u) == 0u) m->regs[0x24u / 4u] |= 1u;
        else                  m->regs[0x24u / 4u] &= ~1u;
    }
}

static void test_dwc3_sleep()
{
    MockDwc3 m;
    m.regs[0x00u / 4u] = 0x01100020u;
    m.regs[0x20u / 4u] = 0x00000005u;
    m.regs[0x24u / 4u] = 0x00000000u;
    m.regs[x1e_board_pwr::kDwc3RegGctl / 4u] = (1u << 12) | 1u;
    m.regs[x1e_board_pwr::kDwc3RegGusb2PhyCfg / 4u] = 0x40102408u;
    m.regs[x1e_board_pwr::kDwc3RegGusb3PipeCtl / 4u] = 0x010C0002u;
    m.regs[x1e_board_pwr::kDwc3RegGuctl / 4u] = 0x0D802010u;
    m.regs[x1e_board_pwr::kDwc3RegGuctl1 / 4u] = 0x1104018Au;

    x1e_board_pwr::MmioBus bus = { &m, mockDwc3Rd, mockDwc3Wr, noopDelay };
    x1e_board_pwr::Dwc3SleepSave sv{};

    x1e_board_pwr::dwc3EnterSleep(bus, 2u, false, sv);
    assert(sv.saved && sv.haltedXhci);
    assert((m.regs[0x20u / 4u] & 1u) == 0u);
    assert((m.regs[x1e_board_pwr::kDwc3RegGctl / 4u] & 1u) == 0u);

    assert(x1e_board_pwr::dwc3ExitSleep(bus, sv));
    assert(!sv.saved);
    assert(m.regs[0x20u / 4u] == 0x00000005u);
    assert(m.regs[x1e_board_pwr::kDwc3RegGctl / 4u] == ((1u << 12) | 1u));

    // The domain came back with reset values: reported, and everything that was saved is there again.
    const MockDwc3 before = m;
    x1e_board_pwr::dwc3EnterSleep(bus, 1u, false, sv);
    for (uint32_t off : {x1e_board_pwr::kDwc3RegGctl, x1e_board_pwr::kDwc3RegGusb2PhyCfg, x1e_board_pwr::kDwc3RegGusb3PipeCtl,
                         x1e_board_pwr::kDwc3RegGuctl, x1e_board_pwr::kDwc3RegGuctl1})
        m.regs[off / 4u] = 0u;
    assert(!x1e_board_pwr::dwc3ExitSleep(bus, sv));
    assert(memcmp(&before, &m, sizeof(m)) == 0);
    assert(x1e_board_pwr::dwc3ExitSleep(bus, sv)); // nothing saved, nothing touched
    assert(memcmp(&before, &m, sizeof(m)) == 0);
    printf("[PASS] test_dwc3_sleep\n");
}

// ============================================================================
// Test 3: PCIe ASPM L1 / L1SS Capability Walker & Strict Ordering
// ============================================================================
struct MockPcieLog {
    std::vector<uint32_t> ops;
};
struct MockPcieDev {
    uint32_t cfg[0x1000u / 4u] = {};
    uint32_t tag = 0u;
    MockPcieLog *log = nullptr;
};

static uint32_t mockPciRd(void *ctx, uint32_t off) { return static_cast<MockPcieDev *>(ctx)->cfg[off / 4u]; }
static void mockPciWr(void *ctx, uint32_t off, uint32_t val)
{
    auto *d = static_cast<MockPcieDev *>(ctx);
    d->cfg[off / 4u] = val;
    if (d->log) d->log->ops.push_back((d->tag << 24) | off);
}

static void initMockPcie(MockPcieDev &d, uint32_t lnkCap, uint16_t lnkCtl, uint32_t l1ssCap, uint32_t l1ssCtl1)
{
    d.cfg[0x00u / 4u] = 0x110717CBu;
    d.cfg[0x04u / 4u] = (0x0010u << 16);
    d.cfg[0x34u / 4u] = 0x50u;
    d.cfg[0x50u / 4u] = 0x00007005u;
    d.cfg[0x70u / 4u] = 0x00000010u;
    d.cfg[0x7Cu / 4u] = lnkCap;
    d.cfg[0x80u / 4u] = 0x20110000u | lnkCtl;
    d.cfg[0x100u / 4u] = (0x200u << 20) | 0x0001u;
    d.cfg[0x200u / 4u] = 0x0001001Eu;
    d.cfg[0x204u / 4u] = l1ssCap;
    d.cfg[0x208u / 4u] = l1ssCtl1;
}

static void test_pcie_aspm()
{
    MockPcieLog log;
    MockPcieDev rp, ep;
    rp.tag = 0u; rp.log = &log;
    ep.tag = 1u; ep.log = &log;
    initMockPcie(rp, x1e_board_pwr::kPciExpLnkCapAspmL1, 0x0040u, 0x0028001Fu, 0x400A0000u);
    initMockPcie(ep, x1e_board_pwr::kPciExpLnkCapAspmL1 | x1e_board_pwr::kPciExpLnkCapClkPm,
                 0x0040u, 0x0028001Du, 0x400A0000u);

    x1e_board_pwr::MmioBus rb = { &rp, mockPciRd, mockPciWr, noopDelay };
    x1e_board_pwr::MmioBus eb = { &ep, mockPciRd, mockPciWr, noopDelay };
    x1e_board_pwr::PcieAspmState st{};

    uint32_t app = x1e_board_pwr::pcieAspmEnterSleep(rb, eb, 2u, st);
    assert(app == 2u && st.active);
    assert(log.ops.size() == 4u);
    assert(log.ops[0] == ((0u << 24) | 0x208u));
    assert(log.ops[1] == ((1u << 24) | 0x208u));
    assert(log.ops[2] == ((0u << 24) | 0x80u));
    assert(log.ops[3] == ((1u << 24) | 0x80u));
    assert(rp.cfg[0x208u / 4u] == 0x400A000Du);
    assert(ep.cfg[0x208u / 4u] == 0x400A000Du);
    assert((rp.cfg[0x80u / 4u] & 0xFFFFu) == 0x0042u);
    assert((ep.cfg[0x80u / 4u] & 0xFFFFu) == 0x0142u);

    log.ops.clear();
    x1e_board_pwr::pcieAspmExitSleep(rb, eb, st);
    assert(!st.active);
    assert(log.ops.size() == 4u);
    printf("[PASS] test_pcie_aspm\n");
}

// ============================================================================
// Test 4: 3K OLED eDP D3 + HBR3 4-lane TPS4 Link Retrain + Fallback
// ============================================================================
struct MockEdp {
    uint32_t dp[0x2000u / 4u] = {};
    uint32_t phy[0x1000u / 4u] = {};
    uint8_t dpcd[0x800u] = {};
    bool d3Unlocked = true;
    int crStep = 0;
    int eqStep = 0;
    bool failAux = false;
};

static uint32_t mockEdpDpRd(void *ctx, uint32_t off) { return static_cast<MockEdp *>(ctx)->dp[off / 4u]; }
static void mockEdpDpWr(void *ctx, uint32_t off, uint32_t val)
{
    auto *m = static_cast<MockEdp *>(ctx);
    m->dp[off / 4u] = val;
    if (off == x1e_edp_link::kDpStateCtrl) {
        if (val == x1e_edp_link::kDpStateTps1)           m->dp[x1e_edp_link::kDpMainlinkReady / 4u] = (1u << 3);
        else if (val == x1e_edp_link::kDpStateTps2)      m->dp[x1e_edp_link::kDpMainlinkReady / 4u] = (1u << 4);
        else if (val == x1e_edp_link::kDpStateTps3)      m->dp[x1e_edp_link::kDpMainlinkReady / 4u] = (1u << 5);
        else if (val == x1e_edp_link::kDpStateTps4)      m->dp[x1e_edp_link::kDpMainlinkReady / 4u] = (1u << 7);
        else if (val == x1e_edp_link::kDpStateSendVideo) m->dp[x1e_edp_link::kDpMainlinkReady / 4u] = 0x1u;
        else                                             m->dp[x1e_edp_link::kDpMainlinkReady / 4u] = 0u;
    }
}
static uint32_t mockEdpPhyRd(void *ctx, uint32_t off) { return static_cast<MockEdp *>(ctx)->phy[off / 4u]; }
static void mockEdpPhyWr(void *ctx, uint32_t off, uint32_t val) { static_cast<MockEdp *>(ctx)->phy[off / 4u] = val; }
static int mockEdpDpcdRd(void *ctx, uint32_t addr, uint8_t *buf, uint32_t len)
{
    auto *m = static_cast<MockEdp *>(ctx);
    if (m->failAux || addr + len > sizeof(m->dpcd)) return -5;
    memcpy(buf, &m->dpcd[addr], len);
    return 0;
}
static int mockEdpDpcdWr(void *ctx, uint32_t addr, const uint8_t *buf, uint32_t len)
{
    auto *m = static_cast<MockEdp *>(ctx);
    if (m->failAux || addr + len > sizeof(m->dpcd)) return -5;
    memcpy(&m->dpcd[addr], buf, len);
    if (addr == 0x600u && buf[0] == 0x02u && m->d3Unlocked) {
        memset(&m->dpcd[0x202u], 0, 6);
    }
    if (addr == 0x102u && buf[0] == 0x21u) {
        m->dpcd[0x202u] = 0x00u; m->dpcd[0x203u] = 0x00u;
        m->dpcd[0x206u] = 0x11u; m->dpcd[0x207u] = 0x11u;
        m->crStep = 1;
    } else if (addr == 0x103u && m->crStep == 1 && (buf[0] & 3u) == 1u) {
        m->dpcd[0x202u] = 0x11u; m->dpcd[0x203u] = 0x11u;
        m->crStep = 2;
    } else if (addr == 0x102u && buf[0] == 0x07u) {
        m->dpcd[0x202u] = 0x11u; m->dpcd[0x203u] = 0x11u; m->dpcd[0x204u] = 0x00u;
        m->dpcd[0x206u] = 0x55u; m->dpcd[0x207u] = 0x55u;
        m->eqStep = 1;
    } else if (addr == 0x103u && m->eqStep == 1 && ((buf[0] >> 3) & 3u) == 1u) {
        m->dpcd[0x202u] = 0x77u; m->dpcd[0x203u] = 0x77u; m->dpcd[0x204u] = 0x01u;
        m->eqStep = 2;
    }
    return 0;
}

static void test_edp_retrain()
{
    MockEdp m;
    m.dpcd[0x000u] = 0x14u;
    m.dpcd[0x001u] = 0x1Eu;
    m.dpcd[0x002u] = 0xC4u;
    m.dpcd[0x003u] = 0x81u;
    m.dpcd[0x100u] = 0x1Eu;
    m.dpcd[0x101u] = 0x84u;
    m.dpcd[0x202u] = 0x77u; m.dpcd[0x203u] = 0x77u; m.dpcd[0x204u] = 0x01u;
    m.dp[x1e_edp_link::kDpMainlinkCtrl / 4u] = 0x02000001u;
    m.dp[x1e_edp_link::kDpStateCtrl / 4u] = x1e_edp_link::kDpStateSendVideo;
    m.dp[x1e_edp_link::kDpConfigCtrl / 4u] = 0x00004177u;
    m.dp[x1e_edp_link::kDpLaneMapping / 4u] = 0xE4u;
    m.phy[(x1e_edp_link::kEdpPhyTx0Off + x1e_edp_link::kTxDrvLvl) / 4u] = 0x19u;
    m.phy[(x1e_edp_link::kEdpPhyTx0Off + x1e_edp_link::kTxEmpPost1Lvl) / 4u] = 0x15u;
    m.phy[(x1e_edp_link::kEdpPhyTx0Off + x1e_edp_link::kTxLdoConfig) / 4u] = 0x91u;

    x1e_edp_link::EdpOps ops = {
        &m, mockEdpDpRd, mockEdpDpWr, mockEdpPhyRd, mockEdpPhyWr,
        mockEdpDpcdRd, mockEdpDpcdWr, noopDelay
    };
    x1e_edp_link::EdpSnapshot snap{};
    assert(x1e_edp_link::captureSnapshot(ops, snap));
    assert(snap.mbps == 8100u && snap.lanes == 4u && snap.enhFrame);

    assert(x1e_edp_link::enterD3(ops) == 0);
    assert(m.dpcd[0x600u] == 0x02u);
    assert((m.dp[x1e_edp_link::kDpMainlinkCtrl / 4u] & 1u) == 0u);

    auto rep = x1e_edp_link::exitD0AndRetrain(ops, snap);
    assert(rep.rc == 0 && rep.stage == 6u && rep.tpsUsed == 4u);
    assert(rep.swing == 1u && rep.preEmp == 1u);
    assert(m.dp[x1e_edp_link::kDpStateCtrl / 4u] == x1e_edp_link::kDpStateSendVideo);
    assert(m.dp[x1e_edp_link::kDpConfigCtrl / 4u] == 0x00004177u);
    assert(m.phy[(x1e_edp_link::kEdpPhyTx0Off + x1e_edp_link::kTxDrvLvl) / 4u] == x1e_edp_link::kEdpSwingHi[1][1]);
    assert(m.phy[(x1e_edp_link::kEdpPhyTx0Off + x1e_edp_link::kTxEmpPost1Lvl) / 4u] == x1e_edp_link::kEdpPreHi[1][1]);
    assert(m.phy[(x1e_edp_link::kEdpPhyTx1Off + x1e_edp_link::kTxLdoConfig) / 4u] == 0x91u);

    m.d3Unlocked = false;
    assert(x1e_edp_link::enterD3(ops) == 0);
    auto repFast = x1e_edp_link::exitD0AndRetrain(ops, snap);
    assert(repFast.rc == 0 && repFast.stage == 2u);

    m.failAux = true;
    auto repFail = x1e_edp_link::exitD0AndRetrain(ops, snap);
    assert(repFail.rc == -5);
    assert(m.dp[x1e_edp_link::kDpStateCtrl / 4u] == x1e_edp_link::kDpStateSendVideo);
    assert(m.phy[(x1e_edp_link::kEdpPhyTx0Off + x1e_edp_link::kTxDrvLvl) / 4u] == 0x19u);
    printf("[PASS] test_edp_retrain\n");
}

#ifdef X1E_TEST_WITH_XNU_HEADERS
static void test_xnu_sleep_helpers()
{
    uint32_t w_off = 0u;
    assert(x1e_pdc_x1e_bank_write_off(X1E_PDC_PIN_LID, &w_off) && w_off == 0x18u);
    assert(!x1e_pdc_x1e_bank_write_off(X1E_PDC_PIN_SPMI, &w_off));
    assert(x1e_qtmr_pick_slice_sec(0u, false) == 30u);

    // 19.2 MHz -> ns -> 24 MHz timebase round-trip & 30-day overflow check
    const uint64_t overnight_ticks = 32766ULL * 19200000ULL + (538ULL * 19200000ULL) / 1000ULL;
    assert(x1e_cntvct_delta_to_ns(overnight_ticks, 19200000ULL) == 32766538000000ULL);
    const uint64_t thirty_days_sec = 30ULL * 86400ULL;
    assert(x1e_cntvct_delta_to_ns(thirty_days_sec * 19200000ULL + 9600000ULL, 19200000ULL) ==
           thirty_days_sec * 1000000000ULL + 500000000ULL);
    printf("[PASS] test_xnu_sleep_helpers\n");
}
#endif

int main()
{
    test_gcc_gdsc();
    test_gdsc_skip();
    test_dwc3_sleep();
    test_pcie_aspm();
    test_edp_retrain();
#ifdef X1E_TEST_WITH_XNU_HEADERS
    test_xnu_sleep_helpers();
#endif
    printf("ALL X1E SLEEP HOST TESTS PASSED (ASan+UBSan).\n");
    return 0;
}
