/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "X1ETypecDp.h"
#include "X1EUcsi.h"

namespace {

void fillEdidChecksum(uint8_t edid[128])
{
    uint32_t sum = 0u;
    for (uint32_t i = 0; i < 127u; ++i) sum += edid[i];
    edid[127] = static_cast<uint8_t>((256u - (sum & 0xFFu)) & 0xFFu);
}

void writeDtd(uint8_t *d, uint32_t pclk10k, uint16_t ha, uint16_t hb, uint16_t va, uint16_t vb)
{
    d[0] = static_cast<uint8_t>(pclk10k & 0xFFu);
    d[1] = static_cast<uint8_t>((pclk10k >> 8) & 0xFFu);
    d[2] = static_cast<uint8_t>(ha & 0xFFu);
    d[3] = static_cast<uint8_t>(hb & 0xFFu);
    d[4] = static_cast<uint8_t>((((ha >> 8) & 0x0Fu) << 4) | ((hb >> 8) & 0x0Fu));
    d[5] = static_cast<uint8_t>(va & 0xFFu);
    d[6] = static_cast<uint8_t>(vb & 0xFFu);
    d[7] = static_cast<uint8_t>((((va >> 8) & 0x0Fu) << 4) | ((vb >> 8) & 0x0Fu));
}

void writeNameDesc(uint8_t *d, const char *name)
{
    memset(d, 0, 18u);
    d[3] = 0xFCu;
    const size_t n = strlen(name);
    for (size_t i = 0; i < 13u; ++i) {
        if (i < n) d[5u + i] = static_cast<uint8_t>(name[i]);
        else if (i == n) d[5u + i] = '\n';
        else d[5u + i] = ' ';
    }
}

void testPs8830Encode()
{
    uint8_t regs[3] = {};

    /* Live Yoga Slim 7x Port 0 CYSBC5A observation: p0(v=1,o=0,m=2,pin=3,hpd=1,svid=0xff01) */
    x1e_typec_dp::ps8830Encode(0u, 2u, 3u, 0xFF01u, true, regs);
    assert(regs[0] == 0x01u && regs[1] == 0x87u && regs[2] == 0x00u);

    /* Flipped Pin E (4-lane DP) */
    x1e_typec_dp::ps8830Encode(1u, 2u, 5u, 0xFF01u, true, regs);
    assert(regs[0] == 0x03u && regs[1] == 0x87u && regs[2] == 0x00u);

    /* Pin D (2-lane DP + USB3), normal & flipped */
    x1e_typec_dp::ps8830Encode(0u, 2u, 4u, 0xFF01u, true, regs);
    assert(regs[0] == 0x21u && regs[1] == 0x87u && regs[2] == 0x00u);
    x1e_typec_dp::ps8830Encode(1u, 2u, 6u, 0xFF01u, true, regs);
    assert(regs[0] == 0x23u && regs[1] == 0x87u && regs[2] == 0x00u);

    /* Pure USB3 */
    x1e_typec_dp::ps8830Encode(0u, 1u, 0u, 0xFF00u, false, regs);
    assert(regs[0] == 0x21u && regs[1] == 0x00u && regs[2] == 0x00u);
    x1e_typec_dp::ps8830Encode(1u, 1u, 0u, 0xFF00u, false, regs);
    assert(regs[0] == 0x23u && regs[1] == 0x00u && regs[2] == 0x00u);

    /* USB4 */
    assert(!x1e_typec_dp::ps8830Encode(0u, 4u, 0u, 0xff00u, false, regs));
    assert(regs[0] == 0x23u && regs[1] == 0x00u && regs[2] == 0x00u);

    /* Disconnected */
    x1e_typec_dp::ps8830Encode(0u, 0u, 0u, 0x0000u, false, regs);
    assert(regs[0] == 0x00u && regs[1] == 0x00u && regs[2] == 0x00u);
}

void testEdidParser()
{
    uint8_t edid[128] = {};
    const uint8_t hdr[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    memcpy(edid, hdr, 8u);
    /* Mfg = "LEN" -> L=12(01100), E=5(00101), N=14(01110) => 0x30AE */
    edid[8] = 0x30u;
    edid[9] = 0xAEu;
    edid[10] = 0x34u;
    edid[11] = 0x12u;

    /* 3840x2160@60: pclk=533250kHz (53325), hActive=3840, hBlank=160, vActive=2160, vBlank=62 */
    writeDtd(edid + 54u, 53325u, 3840u, 160u, 2160u, 62u);
    writeNameDesc(edid + 72u, "CYSBC5A");
    fillEdidChecksum(edid);

    x1e_typec_dp::EdidSummary es{};
    assert(x1e_typec_dp::parseEdidBlock0(edid, es));
    assert(es.valid);
    assert(strcmp(es.mfg, "LEN") == 0);
    assert(es.product == 0x1234u);
    assert(es.pixelClkKhz == 533250u);
    assert(es.hActive == 3840u && es.vActive == 2160u);
    assert(es.refreshMilliHz >= 59900u && es.refreshMilliHz <= 60100u);
    assert(strcmp(es.monitorName, "CYSBC5A") == 0);

    /* Corrupt checksum must fail */
    edid[127] ^= 1u;
    assert(!x1e_typec_dp::parseEdidBlock0(edid, es));
    edid[127] ^= 1u;

    /* Corrupt header must fail */
    edid[0] = 0x01u;
    assert(!x1e_typec_dp::parseEdidBlock0(edid, es));
}

void testAuxHeaders()
{
    uint8_t h[4] = {};
    assert(x1e_typec_dp::buildAuxHeader(x1e_typec_dp::kAuxI2cWrMot, 0x50u, 1u, h));
    /* Qualcomm AUX header: byte0 = bit4 R/W | addr[19:16]; MOT/native come from TRANS_CTRL */
    assert(h[0] == 0x00u && h[1] == 0x00u && h[2] == 0x50u && h[3] == 0x00u);
    assert(x1e_typec_dp::buildAuxHeader(x1e_typec_dp::kAuxI2cRd, 0x50u, 16u, h));
    assert(h[0] == 0x10u && h[1] == 0x00u && h[2] == 0x50u && h[3] == 0x0Fu);
    assert(x1e_typec_dp::buildAuxHeader(x1e_typec_dp::kAuxNativeRd, 0x00720u, 8u, h));
    assert(h[0] == 0x10u && h[1] == 0x07u && h[2] == 0x20u && h[3] == 0x07u);
    assert(x1e_typec_dp::buildAuxHeader(x1e_typec_dp::kAuxNativeWr, 0x30102u, 2u, h));
    assert(h[0] == 0x03u && h[1] == 0x01u && h[2] == 0x02u && h[3] == 0x01u);
    assert(!x1e_typec_dp::buildAuxHeader(x1e_typec_dp::kAuxI2cWrMot, 0x50u, 0u, h));

    using namespace x1e_typec_dp;
    assert(auxTransCtrlFor(kAuxNativeRd) == 0x200u);
    assert(auxTransCtrlFor(kAuxNativeWr) == 0x200u);
    assert(auxTransCtrlFor(kAuxI2cWrMot) == 0xF00u); /* I2C|GO|NO_SEND_ADDR|NO_SEND_STOP */
    assert(auxTransCtrlFor(kAuxI2cRd) == 0x700u);    /* I2C|GO|NO_SEND_ADDR, STOP at end */
    assert(!x1e_typec_dp::buildAuxHeader(x1e_typec_dp::kAuxI2cRd, 0x80u, 1u, h));
    assert(!x1e_typec_dp::buildAuxHeader(x1e_typec_dp::kAuxNativeRd, 0u, 0u, h));
    assert(!x1e_typec_dp::buildAuxHeader(x1e_typec_dp::kAuxNativeRd, 0u, 17u, h));
}


/* Minimal model of the DP controller AUX block: records header/payload words
 * and TRANS_CTRL values, answers with AUX_DONE and serves EDID bytes from an
 * internal pointer that the WRITE+MOT offset sets. */
struct MockAux {
    uint32_t auxCtrl = 0u, timeout = 0u, limits = 0u, intr = 0u, trans = 0u;
    uint8_t  fifo[32] = {};
    uint32_t fifoLen = 0u, rdIdx = 0u;
    uint8_t  edid[256] = {};
    uint32_t edidPtr = 0u;
    uint32_t goLog[64] = {};
    uint32_t goCount = 0u;
    uint32_t phyClearWrites = 0u;
    bool     nackI2c = false;
    bool     failDsc = false;
    uint8_t  reply[17] = {};
};

uint32_t auxRd(void *c, uint32_t off)
{
    auto *m = static_cast<MockAux *>(c);
    using namespace x1e_typec_dp;
    if (off == kDpAuxCtrl) return m->auxCtrl;
    if (off == kDpAhbIntrStatus) return m->intr;
    if (off == kDpAuxTransCtrl) return m->trans;
    if (off == kDpAuxData) return uint32_t(m->reply[m->rdIdx < 17u ? m->rdIdx++ : 16u]) << 8;
    return 0u;
}

void auxWr(void *c, uint32_t off, uint32_t v)
{
    auto *m = static_cast<MockAux *>(c);
    using namespace x1e_typec_dp;
    if (off == kDpAuxCtrl) { m->auxCtrl = v; return; }
    if (off == kDpAuxTimeoutCount) { m->timeout = v; return; }
    if (off == kDpAuxLimits) { m->limits = v; return; }
    if (off == kDpPhyAuxIntrClear) { ++m->phyClearWrites; return; }
    if (off == kDpAhbIntrStatus) { m->intr &= ~((v >> 1) & kDpIntrAny); return; }
    if (off == kDpAuxData) {
        if (v & kDpAuxDataRead) { m->rdIdx = 0u; return; }
        if (v & kDpAuxDataIdxWr) m->fifoLen = 0u;
        if (m->fifoLen < sizeof(m->fifo)) m->fifo[m->fifoLen++] = uint8_t((v >> 8) & 0xFFu);
        return;
    }
    if (off == kDpAuxTransCtrl) {
        m->trans = v;
        if (!(v & kDpAuxTransGo)) return;
        assert(m->goCount < 64u);
        m->goLog[m->goCount++] = v;
        /* Contract checks: AUX was initialised, I2C goes with NO_SEND_ADDR */
        assert(m->timeout == 0xFFFFu && m->limits == 0xFFFFu && (m->auxCtrl & 1u));
        const bool rd = (m->fifo[0] & 0x10u) != 0u;
        const uint32_t len = uint32_t(m->fifo[3]) + 1u;
        if (v & kDpAuxTransI2c) {
            assert(v & kDpAuxTransNoSendAddr);
            assert(((v & kDpAuxTransNoSendStop) != 0u) == !rd);
            assert(m->fifo[2] == 0x50u && (m->fifo[0] & 0xEFu) == 0u);
            if (m->nackI2c) { m->intr |= kDpIntrAuxDone | kDpIntrI2cNack; return; }
            if (!rd) {
                assert(m->fifoLen == 5u && len == 1u);
                m->edidPtr = m->fifo[4];
            } else {
                m->reply[0] = 0x00u; /* reply cmd byte (discarded) */
                for (uint32_t i = 0; i < len; ++i) m->reply[1u + i] = m->edid[(m->edidPtr + i) & 0xFFu];
                m->edidPtr += len;
            }
        } else {
            assert(rd && m->fifo[0] == 0x10u);
            const uint32_t address = (uint32_t(m->fifo[1]) << 8) | m->fifo[2];
            assert((address == 0x90u && len == 1u) ||
                   ((address == 0u || address == 0x2200u || address == 0x60u) && len == 16u));
            if (address == 0x60u && m->failDsc) {
                m->intr |= kDpIntrWrongAddr;
                return;
            }
            m->reply[0] = 0x00u;
            const uint8_t dpcd[4] = {0x12u, 0x14u, 0xC4u, 0x01u};
            for (uint32_t i = 0; i < len; ++i) m->reply[1u + i] = (i < 4u) ? dpcd[i] : 0u;
            if (address == 0x2200u) m->reply[1] = 0x14u;
            if (address == 0x60u || address == 0x90u) m->reply[1] = 1u;
        }
        m->intr |= kDpIntrAuxDone;
    }
}

void auxDelay(void *, uint32_t) {}

void testAuxEdidMock()
{
    using namespace x1e_typec_dp;
    MockAux m{};
    /* Build a valid EDID block 0 */
    const uint8_t hdr[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    memcpy(m.edid, hdr, 8u);
    m.edid[8] = 0x30u; m.edid[9] = 0xAEu;
    writeDtd(m.edid + 54u, 14850u, 1920u, 280u, 1080u, 45u);
    writeNameDesc(m.edid + 72u, "CYSBC5A");
    fillEdidChecksum(m.edid);

    MmioOps io{&m, auxRd, auxWr, auxDelay};
    dpAuxInit(io);
    assert(m.timeout == 0xFFFFu && m.limits == 0xFFFFu && (m.auxCtrl & 3u) == 1u);
    assert(m.phyClearWrites == 3u);

    uint8_t dpcd[16] = {};
    assert(dpAuxTransfer(io, kAuxNativeRd, 0u, dpcd, 16u, false) == 0);
    assert(dpcd[0] == 0x12u && dpcd[1] == 0x14u && dpcd[2] == 0xC4u && dpcd[3] == 0x01u);
    assert(m.goLog[0] == 0x200u);
    assert(readReceiverFeatures(io, dpcd).dscRc == -1 && m.goCount == 1u);
    dpcd[14] = 0x80u;
    auto features = readReceiverFeatures(io, dpcd);
    assert(features.extendedRc == 0 && features.extended[0] == 0x14u);
    assert(features.dscRc == 0 && features.dsc[0] == 1u && features.fecRc == 0 && features.fec == 1u);
    assert(m.goCount == 4u);
    m.failDsc = true;
    dpcd[14] = 0u;
    dpcd[0] = 0x14u;
    features = readReceiverFeatures(io, dpcd);
    assert(features.extendedRc == -1 && features.dscRc != 0 && features.fecRc == 0);

    uint8_t out[128] = {};
    m.goCount = 0u;
    assert(dpAuxReadEdidBlock(io, 0u, out, nullptr, nullptr) == 0);
    assert(memcmp(out, m.edid, 128u) == 0);
    assert(m.goCount == 16u);
    for (uint32_t i = 0; i < 16u; i += 2u) {
        assert(m.goLog[i] == 0xF00u);
        assert(m.goLog[i + 1u] == 0x700u);
    }
    EdidSummary es{};
    assert(parseEdidBlock0(out, es) && es.hActive == 1920u && strcmp(es.monitorName, "CYSBC5A") == 0);

    /* I2C NACK must fail fast (no 7x retry loop) */
    m.nackI2c = true;
    m.goCount = 0u;
    uint32_t pos = 99u;
    assert(dpAuxReadEdidBlock(io, 0u, out, nullptr, &pos) == -6);
    assert(m.goCount == 1u && pos == 0u);

    /* Mismatched isI2c flag is rejected */
    assert(dpAuxTransfer(io, kAuxI2cRd, 0x50u, out, 16u, false) == -22);
}

/* ---- 5.41: PHY bring-up + link training against a simulated PHY and sink ---- */
struct MockPhy {
    uint32_t regs[0x4000 / 4] = {};
    uint32_t writes = 0u;
    bool     lockFail = false;
};
uint32_t phyRd(void *c, uint32_t off)
{
    auto *m = static_cast<MockPhy *>(c);
    using namespace x1e_typec_dp;
    if (!m->lockFail) {
        if (off == kQmpDpSerdesOff + kQmpComCReadyStatus) return 1u;
        if (off == kQmpDpSerdesOff + kQmpComCmnStatus) return 3u;
        if (off == kQmpDpPhyOff + kQmpDpPhyStatus) return 3u;
    }
    return m->regs[off >> 2];
}
void phyWr(void *c, uint32_t off, uint32_t v) { auto *m = static_cast<MockPhy *>(c); m->regs[off >> 2] = v; ++m->writes; }

struct MockSink {
    uint8_t  dpcd[0x800] = {};
    uint32_t regs[0x800 / 4] = {};
    uint8_t  fifo[32] = {};
    uint32_t fifoLen = 0u, rdIdx = 0u;
    uint8_t  reply[17] = {};
    uint32_t intr = 0u;
    int      eqAdjustsNeeded = 1;
    bool     neverReady = false;
    uint8_t  rep[0x100] = {};      /* DPCD 0xF0000.. */
    uint8_t  repeaters = 0u;
    int      defer = 0;            /* AUX replies to hold back */
    char     order[8] = {};        /* segments in the order they finished equalisation */
    uint8_t *at(uint32_t addr, uint32_t len)
    {
        if (addr >= 0xF0000u) { assert(addr - 0xF0000u + len <= sizeof(rep)); return rep + (addr - 0xF0000u); }
        assert(addr + len <= sizeof(dpcd));
        return dpcd + addr;
    }
};
void repeaterEval(MockSink &m)
{
    for (uint8_t n = m.repeaters; n > 0u; --n) {
        uint8_t *b = m.rep + 0x10u + (n - 1u) * 0x50u;
        const uint8_t pat = b[0] & 0xFu;
        const uint8_t lane = pat == 1u ? 0x11u : pat >= 2u ? 0x77u : 0u;
        b[0x20] = b[0x21] = lane;
        b[0x22] = pat >= 2u ? 1u : 0u;
        if (pat >= 2u) {
            const size_t len = strlen(m.order);
            if (!len || m.order[len - 1u] != char('0' + n)) m.order[len] = char('0' + n);
        }
    }
}
void sinkEval(MockSink &m)
{
    const uint8_t pat = m.dpcd[0x102] & 0x0Fu;
    const uint8_t v = m.dpcd[0x103] & 3u;
    uint8_t laneSt = 0u, adj = 0u;
    if (pat == 1u) {
        laneSt = (v >= 1u) ? 0x1u : 0x0u;
        adj = 0x1u; /* request swing level 1 */
    } else if (pat == 2u || pat == 3u || pat == 7u) {
        if (pat == 7u) assert(!(m.dpcd[0x102] & 0x20u));  /* TPS4 goes out scrambled */
        if (m.eqAdjustsNeeded > 0) { laneSt = 0x1u; adj = 0x1u | (1u << 2); }
        else laneSt = 0x7u;
    }
    const uint8_t pair = static_cast<uint8_t>(laneSt | (laneSt << 4));
    m.dpcd[0x202] = pair; m.dpcd[0x203] = pair;
    m.dpcd[0x204] = (laneSt == 0x7u) ? 0x01u : 0x00u;
    m.dpcd[0x206] = static_cast<uint8_t>(adj | (adj << 4)); m.dpcd[0x207] = m.dpcd[0x206];
}
uint32_t sinkRd(void *c, uint32_t off)
{
    auto *m = static_cast<MockSink *>(c);
    using namespace x1e_typec_dp;
    if (off == kDpAhbIntrStatus) return m->intr;
    if (off == kDpAuxData) return uint32_t(m->reply[m->rdIdx < 17u ? m->rdIdx++ : 16u]) << 8;
    if (off == kDpMainlinkReady) return m->neverReady ? 0u : (m->regs[kDpStateCtrl >> 2] << 3);
    return (off < 0x800u) ? m->regs[off >> 2] : 0u;
}
void sinkWr(void *c, uint32_t off, uint32_t v)
{
    auto *m = static_cast<MockSink *>(c);
    using namespace x1e_typec_dp;
    if (off == kDpAhbIntrStatus) { m->intr &= ~((v >> 1) & kDpIntrAny); return; }
    if (off == kDpAuxData) {
        if (v & kDpAuxDataRead) { m->rdIdx = 0u; return; }
        if (v & kDpAuxDataIdxWr) m->fifoLen = 0u;
        if (m->fifoLen < sizeof(m->fifo)) m->fifo[m->fifoLen++] = uint8_t((v >> 8) & 0xFFu);
        return;
    }
    if (off < 0x800u) m->regs[off >> 2] = v;
    if (off == kDpAuxTransCtrl && (v & kDpAuxTransGo)) {
        assert(!(v & kDpAuxTransI2c));
        const uint32_t addr = (uint32_t(m->fifo[0] & 0xFu) << 16) | (uint32_t(m->fifo[1]) << 8) | m->fifo[2];
        const uint32_t len = uint32_t(m->fifo[3]) + 1u;
        if (m->defer > 0) { --m->defer; m->intr |= kDpIntrNackDefer; return; }
        uint8_t *mem = m->at(addr, len);
        if (m->fifo[0] & 0x10u) {
            m->reply[0] = 0u;
            for (uint32_t i = 0; i < len; ++i) m->reply[1u + i] = mem[i];
        } else {
            assert(m->fifoLen == 4u + len);
            for (uint32_t i = 0; i < len; ++i) mem[i] = m->fifo[4u + i];
            if (addr <= 0x103u && addr + len > 0x103u && (m->dpcd[0x102] & 0xFu) >= 2u && m->eqAdjustsNeeded > 0 &&
                (m->dpcd[0x103] & 0x18u))
                --m->eqAdjustsNeeded; /* host applied the requested pre-emphasis */
            sinkEval(*m);
            repeaterEval(*m);
        }
        m->intr |= kDpIntrAuxDone;
    }
}

void testPortRouting()
{
    using namespace x1e_typec_dp;
    MockPhy phy{};
    MmioOps io{&phy, phyRd, phyWr, auxDelay};
    PortRouting route{};
    assert(restorePortRouting(io, route) && phy.writes == 0);
    for (uint32_t index = 0; index < sizeof(phy.regs) / sizeof(uint32_t); ++index)
        phy.regs[index] = (index + 3u) & 0xffu;
    const MockPhy original = phy;
    savePortRouting(io, route);
    assert(qmpComInitDp(io, 1, false));
    DpRate rate{};
    assert(dpRateFor(5400u, rate));
    assert(qmpDpPhyPowerOn(io, rate, 4u, true).err == kPhyErrNone);
    assert(qmpDpSetSwing(io, 5400u, 1u, 1u));
    savePortRouting(io, route);
    phy.regs[kQmpComPhyModeCtrl / 4] = 1;
    const uint32_t before = phy.writes;
    assert(!restorePortRouting(io, route) && phy.writes == before && route.saved);
    phy.regs[kQmpComPhyModeCtrl / 4] = 2;
    assert(restorePortRouting(io, route) && !route.saved);
    assert(memcmp(phy.regs, original.regs, kQmpDpSerdesOff) == 0);
    const uint32_t power = (kQmpDpPhyOff + kQmpDpPhyPdCtl) / 4;
    assert(phy.regs[power] == original.regs[power]);
    const uint32_t after = phy.writes;
    assert(restorePortRouting(io, route) && phy.writes == after);
}

static uint32_t gLongestDelay = 0u, gLongDelays = 0u;
static void countingDelay(void *, uint32_t us)
{
    if (us > gLongestDelay) gLongestDelay = us;
    if (us >= 16000u) ++gLongDelays;
}

void testPhyAndLinkTrain()
{
    using namespace x1e_typec_dp;
    DpRate r{};
    assert(dpRateFor(5400u, r) && r.bwCode == 0x14u && r.vcoDiv == 2u && r.vcoDivKhz == 1350000u);
    assert(dpRateFor(8100u, r) && r.bwCode == 0x1Eu && r.vcoDiv == 0u && r.linkKhz == 810000u && r.vcoDivKhz == 1350000u);
    assert(!dpRateFor(10000u, r));

    /* PHY power-on writes the x1e tables and the 4-lane/normal mode values */
    MockPhy ph{};
    MmioOps pio{&ph, phyRd, phyWr, auxDelay};
    assert(dpRateFor(5400u, r));
    PhyBringUp pb = qmpDpPhyPowerOn(pio, r, 4u, false);
    assert(pb.err == kPhyErrNone);
    assert(ph.regs[(kQmpDpSerdesOff + 0x03Cu) >> 2] == 0x01u);   /* HBR2 table applied */
    assert(ph.regs[(kQmpDpSerdesOff + 0x17Cu) >> 2] == 0x15u);   /* common table */
    assert(ph.regs[(kQmpTxaOff + 0x0B0u) >> 2] == 0x40u && ph.regs[(kQmpTxbOff + 0x0B0u) >> 2] == 0x40u);
    assert(ph.regs[(kQmpDpPhyOff + kQmpDpPhyPdCtl) >> 2] == 0x7Du);
    assert(ph.regs[(kQmpDpPhyOff + kQmpDpPhyMode) >> 2] == 0x5Cu);
    assert(ph.regs[(kQmpDpPhyOff + kQmpDpPhyVcoDiv) >> 2] == 0x02u);
    assert(ph.regs[(kQmpDpPhyOff + kQmpDpPhyCfg) >> 2] == 0x19u);
    assert(ph.regs[(kQmpTxaOff + kQmpTxTransceiverBiasEn) >> 2] == 0x3Fu);
    assert(ph.regs[(kQmpTxbOff + kQmpTxHighzDrvrEn) >> 2] == 0x10u);
    assert(ph.regs[(kQmpTxaOff + kQmpTxPolInv) >> 2] == 0x0Au);
    MockPhy bad{}; bad.lockFail = true;
    MmioOps bio{&bad, phyRd, phyWr, auxDelay};
    assert(qmpDpPhyPowerOn(bio, r, 4u, false).err == kPhyErrCReady);

    /* Swing tables: HBR2 uses the v5 table, HBR the v6 table, MUX_EN (0x20) always set */
    assert(qmpDpSetSwing(pio, 5400u, 1u, 1u));
    assert(ph.regs[(kQmpTxaOff + kQmpTxDrvLvl) >> 2] == (0x39u | 0x20u));
    assert(ph.regs[(kQmpTxbOff + kQmpTxEmpPost1Lvl) >> 2] == (0x2Eu | 0x20u));
    assert(qmpDpSetSwing(pio, 2700u, 0u, 0u) && ph.regs[(kQmpTxaOff + kQmpTxDrvLvl) >> 2] == 0x27u);
    assert(!qmpDpSetSwing(pio, 5400u, 2u, 2u));

    /* Pixel M/N: 267.8 MHz from 1350 MHz -> exact 1339/6750 */
    uint32_t m = 0, n = 0;
    assert(rcgComputeMn(1350000u, 267800u, m, n) && m == 1339u && n == 6750u);
    assert(rcgComputeMn(1350000u, 148500u, m, n) && m == 11u && n == 100u);
    assert(rcgComputeMn(810000u, 154000u, m, n) && uint64_t(810000u) * m / n == 154000u);
    assert(!rcgComputeMn(1350000u, 0u, m, n));

    /* Full training: CR needs swing 1, EQ needs one pre-emphasis adjustment */
    const uint8_t caps[16] = {0x12u, 0x14u, 0xC4u, 0x01u};
    MockSink sk{};
    MmioOps dio{&sk, sinkRd, sinkWr, auxDelay};
    dpAuxInit(dio);
    LinkTrainResult lt = dpLinkTrain(dio, pio, r, 4u, caps);
    assert(lt.rc == 0 && lt.stage == 3);
    assert(lt.crLoops == 2u && lt.eqLoops == 2u && lt.tps == 3u);
    assert(sk.dpcd[0x100] == 0x14u && sk.dpcd[0x101] == 0x84u && sk.dpcd[0x107] == 0x10u && sk.dpcd[0x108] == 0x01u);
    assert(sk.dpcd[0x102] == 0x00u);
    assert(sk.regs[kDpConfigurationCtrl >> 2] == 0x4077u);
    assert(sk.regs[kDpLaneMapping >> 2] == 0xE4u);
    assert((sk.regs[kDpMainlinkCtrl >> 2] & 3u) == 1u);
    assert(sk.regs[kDpMainlinkCtrl >> 2] & (1u << 25));
    assert(sk.regs[kDpStateCtrl >> 2] == 0u);
    assert(lt.status[0] == 0x77u && lt.status[1] == 0x77u && (lt.status[2] & 1u));

    /* HBR3: its own PLL table, TPS4 on the sink and on the repeater, never on a slower link */
    {
        DpRate fast{};
        assert(dpRateFor(8100u, fast));
        MockPhy phy3{};
        MmioOps phyIo{&phy3, phyRd, phyWr, auxDelay};
        assert(qmpDpPhyPowerOn(phyIo, fast, 4u, false).err == kPhyErrNone);
        assert(phy3.regs[(kQmpDpSerdesOff + 0x060u) >> 2] == 0x92u && phy3.regs[(kQmpDpSerdesOff + 0x088u) >> 2] == 0x34u);
        assert(phy3.regs[(kQmpDpPhyOff + kQmpDpPhyVcoDiv) >> 2] == 0u);
        const uint8_t caps3[16] = {0x14u, 0x1Eu, 0xC4u, 0x81u};
        MockSink direct{};
        MmioOps directIo{&direct, sinkRd, sinkWr, auxDelay};
        dpAuxInit(directIo);
        LinkTrainResult t = dpLinkTrain(directIo, phyIo, fast, 4u, caps3);
        assert(t.rc == 0 && t.tps == 4u && direct.dpcd[0x100] == 0x1Eu && direct.dpcd[0x102] == 0u);
        MockSink behind{};
        MmioOps behindIo{&behind, sinkRd, sinkWr, auxDelay};
        dpAuxInit(behindIo);
        behind.repeaters = 1u;
        t = dpLinkTrain(behindIo, phyIo, fast, 4u, caps3, 1u);
        assert(t.rc == 0 && t.tps == 4u && t.repeaters == 1u && !strcmp(behind.order, "1"));
        MockSink slower{};
        MmioOps slowerIo{&slower, sinkRd, sinkWr, auxDelay};
        dpAuxInit(slowerIo);
        assert(dpLinkTrain(slowerIo, phyIo, r, 4u, caps3).tps == 3u);
        assert(dpLinkTrain(slowerIo, phyIo, fast, 4u, caps).rc == -22);     /* HBR2 sink */
    }

    /* Controller never reports pattern ready -> -110 at CR stage */
    MockSink nr{}; nr.neverReady = true;
    MmioOps nio{&nr, sinkRd, sinkWr, auxDelay};
    dpAuxInit(nio);
    lt = dpLinkTrain(nio, pio, r, 4u, caps);
    assert(lt.rc == -110 && lt.stage == 1);
    assert(nr.regs[kDpStateCtrl >> 2] == 0u && nr.dpcd[0x102] == 0u);
    uint8_t invalidCaps[16] = {0, 0, 0, 1};
    assert(!validSinkCaps(invalidCaps));
    assert(dpLinkTrain(nio, pio, r, 4u, invalidCaps).rc == -22);
    assert(dpLinkTrain(nio, pio, r, 3u, caps).rc == -22);

    /* DPCD 1.4 sink asking for 16 ms: only equalisation may wait that long. DPCD 1.2 keeps it for both. */
    gLongestDelay = gLongDelays = 0u;
    uint8_t slow[16] = {0x14u, 0x1Eu, 0xC4u, 0x81u};
    slow[14] = 0x84u;
    MockSink s14{};
    MmioOps io14{&s14, sinkRd, sinkWr, countingDelay};
    dpAuxInit(io14);
    lt = dpLinkTrain(io14, pio, r, 4u, slow);
    assert(lt.rc == 0 && lt.auxRc == 0 && gLongestDelay == 16000u && gLongDelays == lt.eqLoops);
    slow[0] = 0x12u;
    gLongDelays = 0u;
    MockSink s12{};
    MmioOps io12{&s12, sinkRd, sinkWr, countingDelay};
    dpAuxInit(io12);
    lt = dpLinkTrain(io12, pio, r, 4u, slow);
    assert(lt.rc == 0 && gLongDelays == uint32_t(lt.eqLoops + lt.crLoops));

    /* Two repeaters: found, switched to per-segment training, nearest one first, the sink last, patterns cleared */
    MockSink rs{};
    MmioOps rio{&rs, sinkRd, sinkWr, auxDelay};
    dpAuxInit(rio);
    assert(dpLttprInit(rio).count == 0u && rs.rep[3] == 0u); /* nothing there: nothing written */
    const uint8_t repCaps[8] = {0x14u, 0x1Eu, 0x40u, 0x55u, 0x04u};
    memcpy(rs.rep, repCaps, sizeof(repCaps));
    rs.repeaters = 2u;
    const LttprInfo info = dpLttprInit(rio);
    assert(info.count == 2u && info.raw[1] == 0x1Eu && rs.rep[3] == 0xAAu);
    ph.regs[(kQmpTxaOff + kQmpTxDrvLvl) >> 2] = 0u;
    rs.defer = 20; /* more than the 7 tries that used to be the limit */
    lt = dpLinkTrain(rio, pio, r, 4u, caps, info.count);
    assert(lt.rc == 0 && lt.repeaters == 2u && lt.segment == 0u && !strcmp(rs.order, "21"));
    assert(rs.rep[0x10] == 0u && rs.rep[0x60] == 0u && rs.dpcd[0x102] == 0u);
    /* the sink asked its repeater for more swing; our own output stays at the level the near repeater accepted */
    assert(lt.v == 1u && (rs.dpcd[0x103] & 3u) == 1u);
    assert((ph.regs[(kQmpTxaOff + kQmpTxDrvLvl) >> 2] & 0xffu) == 0x22u);
    dpControllerOff(rio);
    assert(rs.regs[kDpStateCtrl >> 2] == 0u && !(rs.regs[kDpMainlinkCtrl >> 2] & 1u) && !(rs.regs[0x10u >> 2] & 1u));
    assert(!(rs.regs[kDpAuxCtrl >> 2] & (kDpAuxCtrlEnable | kDpAuxCtrlReset)));
    /* and it comes back on its own at the next transfer */
    assert(dpLttprInit(rio).count == 2u && (rs.regs[kDpAuxCtrl >> 2] & kDpAuxCtrlEnable));
    /* a repeater that never locks is named */
    MockSink deaf{};
    MmioOps deafIo{&deaf, sinkRd, sinkWr, auxDelay};
    dpAuxInit(deafIo);
    lt = dpLinkTrain(deafIo, pio, r, 4u, caps, 1u);
    assert(lt.rc == -71 && lt.segment == 1u && lt.stage == 1);
    assert(lttprCount(0x80u) == 1u && lttprCount(0x01u) == 8u && lttprCount(0x03u) == 0u && lttprCount(0u) == 0u);
}

struct MockGeniState {
    uint32_t fwRev = (3u << 8);
    uint32_t dmaEn = 0u;
    uint32_t status = 0u;
    uint32_t irqEn = 0x55u;
    uint32_t irqStatus = 1u; /* DONE */
    uint32_t rxFifoStatus = 1u;
    uint32_t rxWord = 0x008701u;
    uint32_t lastTxLen = 0u;
    uint32_t lastRxLen = 0u;
    uint32_t lastCmd = 0u;
};

uint32_t mockGeniRd(void *c, uint32_t off)
{
    auto *m = static_cast<MockGeniState *>(c);
    switch (off) {
    case x1e_typec_dp::kGeniFwRevisionRo: return m->fwRev;
    case x1e_typec_dp::kGeniDmaModeEn:    return m->dmaEn;
    case x1e_typec_dp::kGeniStatus:       return m->status;
    case x1e_typec_dp::kGeniMIrqEn:       return m->irqEn;
    case x1e_typec_dp::kGeniMIrqStatus:   return m->irqStatus;
    case x1e_typec_dp::kGeniRxFifoStatus: return m->rxFifoStatus;
    case x1e_typec_dp::kGeniRxFifo:       m->rxFifoStatus = 0u; return m->rxWord;
    default: return 0u;
    }
}

void mockGeniWr(void *c, uint32_t off, uint32_t val)
{
    auto *m = static_cast<MockGeniState *>(c);
    if (off == x1e_typec_dp::kGeniMIrqEn) m->irqEn = val;
    else if (off == x1e_typec_dp::kGeniTxTransLen) m->lastTxLen = val;
    else if (off == x1e_typec_dp::kGeniRxTransLen) m->lastRxLen = val;
    else if (off == x1e_typec_dp::kGeniMCmd0) m->lastCmd = val;
}

void mockDelayUs(void *, uint32_t) {}

void testGeniI2cMock()
{
    MockGeniState st{};
    x1e_typec_dp::MmioOps io{&st, mockGeniRd, mockGeniWr, mockDelayUs};
    uint8_t tx = 0x00u;
    uint8_t rx[3] = {};
    assert(x1e_typec_dp::geniI2cXfer(io, 0x08u, &tx, 1u, rx, 3u) == 0);
    assert(st.lastTxLen == 1u && st.lastRxLen == 3u);
    assert(rx[0] == 0x01u && rx[1] == 0x87u && rx[2] == 0x00u);
    assert(st.irqEn == 0x55u);
}

void testClockAndGdscOffsets()
{
    static_assert(x1e_typec_dp::kGccPhysSize == 0x200000ULL, "GCC size mismatch");
    static_assert(x1e_typec_dp::kDispCcPhysSize == 0x20000ULL, "DISP_CC size mismatch");
    using namespace x1e_typec_dp;
    static_assert(kGccQupMAhbCbcr == 0x23000u && kGccQupSAhbCbcr == 0x23004u);
    static_assert(kGccQupVote == 0x52020u && (kGccQupMAhbEnBit | kGccQupSAhbEnBit) == 0xc0u);
    static_assert(x1e_typec_dp::kGccDispAhbCbcr == 0x27004u, "GCC DISP AHB offset mismatch");
    static_assert(kDpPorts[0].usbBase == 0x39000 && kDpPorts[0].phyReset == 0x50000);
    static_assert(kDpPorts[1].usbBase == 0xa1000 && kDpPorts[1].phyReset == 0x2a000);
    static_assert(kDpPorts[2].usbBase == 0xa2000 && kDpPorts[2].phyReset == 0xa3000);
    static_assert(kDpPorts[0].pixelConfig(true) == 0x2200 && kDpPorts[0].linkSource == 1);
    static_assert(kDpPorts[1].pixelConfig(true) == 0x2400 && kDpPorts[1].linkSource == 2);
    static_assert(kDpPorts[2].pixelConfig(true) == 0x2600 && kDpPorts[2].linkSource == 3);
    static_assert(kDpPorts[0].linkRcg + 0x18 == 0x818c && kDpPorts[0].pixelRcg == 0x8190);
    static_assert(kDpPorts[1].linkRcg + 0x18 == 0x8220 && kDpPorts[1].pixelRcg == 0x81d8);
    static_assert(kDpPorts[2].linkRcg + 0x18 == 0x8254 && kDpPorts[2].pixelRcg == 0x8258);
    static_assert(x1e_typec_dp::kDispCcMdssGdscr == 0x9000u, "MDSS GDSCR offset mismatch");
    static_assert(x1e_typec_dp::kDispCcNonGdscAhbCbcr == 0xC004u, "DISP_CC NON_GDSC AHB offset mismatch");

    assert(x1e_typec_dp::kGccDispAhbCbcr == 0x27004u);
    assert(x1e_typec_dp::kDispCcMdssGdscr == 0x9000u);
    assert(x1e_typec_dp::kDispCcPhysSize == 0x20000ULL);
    static_assert(x1e_typec_dp::kQmpComPhyModeCtrl == 0x0000u, "COM PHY_MODE_CTRL mismatch");
    static_assert(x1e_typec_dp::kQmpComSwReset == 0x0004u, "COM SW_RESET mismatch");
    static_assert(x1e_typec_dp::kQmpComPowerDownCtrl == 0x0008u, "COM POWER_DOWN_CTRL mismatch");
    static_assert(x1e_typec_dp::kQmpComSwiCtrl == 0x000Cu, "COM SWI_CTRL mismatch");
    static_assert(x1e_typec_dp::kQmpComTypecCtrl == 0x0010u, "COM TYPEC_CTRL mismatch");
    static_assert(x1e_typec_dp::kQmpComResetOvrdCtrl == 0x001Cu, "COM RESET_OVRD_CTRL mismatch");
}

struct MockQmpComState {
    uint32_t regs[8] = {0x01u, 0x01u, 0x00u, 0x03u, 0x00u, 0x00u, 0x00u, 0x00u};
    uint32_t wrOff[16] = {};
    uint32_t wrVal[16] = {};
    uint32_t wrCnt = 0u;
};

uint32_t mockQmpRd(void *c, uint32_t off)
{
    auto *m = static_cast<MockQmpComState *>(c);
    assert(off < 0x20u && (off & 3u) == 0u);
    return m->regs[off >> 2];
}

void mockQmpWr(void *c, uint32_t off, uint32_t val)
{
    auto *m = static_cast<MockQmpComState *>(c);
    assert(off < 0x20u && (off & 3u) == 0u);
    assert(m->wrCnt < 16u);
    m->regs[off >> 2] = val;
    m->wrOff[m->wrCnt] = off;
    m->wrVal[m->wrCnt] = val;
    ++m->wrCnt;
}

void testQmpComInitDp()
{
    /* Case 1: Normal orientation, 4-lane DP only */
    {
        MockQmpComState s{};
        x1e_typec_dp::MmioOps io{&s, mockQmpRd, mockQmpWr, mockDelayUs};
        assert(x1e_typec_dp::qmpComInitDp(io, 0u, false));
        assert(s.wrCnt == 7u);
        assert(s.wrOff[0] == x1e_typec_dp::kQmpComPowerDownCtrl && s.wrVal[0] == 0x01u);
        assert(s.wrOff[1] == x1e_typec_dp::kQmpComResetOvrdCtrl && s.wrVal[1] == 0x3Fu);
        assert(s.wrOff[2] == x1e_typec_dp::kQmpComTypecCtrl && s.wrVal[2] == 0x02u);
        assert(s.wrOff[3] == x1e_typec_dp::kQmpComPhyModeCtrl && s.wrVal[3] == 0x02u);
        assert(s.wrOff[4] == x1e_typec_dp::kQmpComResetOvrdCtrl && s.wrVal[4] == 0x3Cu);
        assert(s.wrOff[5] == x1e_typec_dp::kQmpComSwiCtrl && s.wrVal[5] == 0x00u);
        assert(s.wrOff[6] == x1e_typec_dp::kQmpComSwReset && s.wrVal[6] == 0x00u);
    }

    /* Case 2: Flipped orientation, 2-lane DP + USB3 Combo */
    {
        MockQmpComState s{};
        x1e_typec_dp::MmioOps io{&s, mockQmpRd, mockQmpWr, mockDelayUs};
        assert(x1e_typec_dp::qmpComInitDp(io, 1u, true));
        assert(s.regs[x1e_typec_dp::kQmpComTypecCtrl >> 2] == 0x03u);
        assert(s.regs[x1e_typec_dp::kQmpComPhyModeCtrl >> 2] == 0x03u);
        assert(s.regs[x1e_typec_dp::kQmpComResetOvrdCtrl >> 2] == 0x30u);
        assert(s.regs[x1e_typec_dp::kQmpComSwiCtrl >> 2] == 0x00u);
        assert(s.regs[x1e_typec_dp::kQmpComSwReset >> 2] == 0x00u);
    }
}

void testVideoStreamMath()
{
    using namespace x1e_typec_dp;
    // Recreate the panel timing without embedding a monitor identifier.
    uint8_t kEdid[128] = {0, 255, 255, 255, 255, 255, 255, 0};
    writeDtd(kEdid + 54, 26780, 2560, 160, 1600, 41);
    kEdid[62] = 48;
    kEdid[63] = 32;
    kEdid[64] = 0x35;
    kEdid[71] = 0x1a;
    fillEdidChecksum(kEdid);
    EdidSummary e{};
    assert(parseEdidBlock0(kEdid, e) && e.valid);
    assert(e.pixelClkKhz == 267800u && e.hActive == 2560u && e.vActive == 1600u);
    assert(e.hFrontPorch == 48u && e.hSyncWidth == 32u && e.vFrontPorch == 3u && e.vSyncWidth == 5u);
    assert(!e.hSyncNeg && e.vSyncNeg);
    VideoMode m{};
    assert(videoModeFromEdid(e, m));
    assert(m.htotal == 2720u && m.vtotal == 1641u && m.hsyncStart == 2608u && m.vsyncStart == 1603u);
    const MsaRegs msa = dpMsaRegs(m);
    assert(msa.total == 0x06690AA0u);
    assert(msa.start == 0x00260070u);
    assert(msa.syncPol == 0x80050020u);
    assert(msa.active == 0x06400A00u);
    assert(msa.misc == 0x21u);
    uint32_t mvid = 0, nvid = 0;
    dpMvidNvid(5400u, 1339u, 6750u, mvid, nvid);
    assert(mvid == 26780u && nvid == 54000u);
    dpMvidNvid(2700u, 1339u, 6750u, mvid, nvid);
    assert(mvid == 26780u && nvid == 27000u);
    TuParams tu{};
    assert(dpComputeTu(267800u, 24u, 4u, 5400u, tu));
    assert(tu.validUpper == 24u && tu.validLower == 23u && tu.upperCnt == 13u && tu.lowerCnt == 3u);
    assert(tu.moderation && tu.delayStart == 51u);
    assert(tu.regTu == 63u && tu.regValid == 0x00330018u && tu.regValid2 == 0x003D002Fu);
    /* Same model reproduces the boundary pair seen live on the eDP (TU 39: 36/35, 5:8) */
    TuParams te{};
    assert(dpComputeTu(522540u, 30u, 4u, 5400u, te));
    assert(te.ratioPpm > 907000u && te.ratioPpm < 907400u);
    /* Over bandwidth -> reject (2560x1600@60 does not fit RBR x2) */
    assert(!dpComputeTu(267800u, 24u, 2u, 1620u, te));
    const TpgRegs tp = dpTpgRegs(m);
    assert(tp.hsyncCtl == 0x0AA00020u);
    assert(tp.vPeriod == 2720u * 1641u && tp.vPw == 2720u * 5u);
    assert(tp.dispVStart == 38u * 2720u + 112u);
    assert(tp.dispVEnd == 1638u * 2720u - 49u);
    assert(tp.displayHctl == 0x0A6F0070u);
}

void testUcsi()
{
    using Session = x1e_batt::UcsiSession;
    Session session{};
    Session::Stage target;
    uint8_t packet[52] = {0x20, 1};
    auto receive = [&](uint32_t cci) {
        session.writing = false;
        session.reading = true;
        memcpy(packet + 4, &cci, sizeof(cci));
        assert(!session.next(true, target));
        session.received(packet, sizeof(packet));
        session.received(nullptr, 0);
        assert(session.step != Session::Failed);
    };
    auto send = [&](uint64_t expected) {
        assert(!session.next(false, target));
        assert(session.next(true, target) == expected);
        session.sent(target);
        assert(!session.next(true, target));
    };
    session.step = Session::Version;
    receive(0);
    send(1);
    receive(1u << 27);
    send(0xdbe70005u);
    receive(Session::kBusy | Session::kDone);
    assert(!session.next(true, target));
    receive(Session::kDone);
    send(Session::kCommandAck);
    receive(Session::kDone);
    assert(!session.next(true, target));
    receive(Session::kAck);
    send(6);
    packet[20] = 3;
    receive(Session::kDone | 0x1000u);
    send(Session::kCommandAck);
    for (unsigned port = 1; port <= 3; ++port) {
        receive(Session::kAck);
        send(0x12u | (port << 16));
        packet[18] = port == 2 ? 8 : 0;
        receive(Session::kDone | 0x900u | 4u);
        send(port == 2 ? Session::kChangeAck : Session::kCommandAck);
    }
    for (unsigned mode = 0; mode < 2; ++mode) {
        receive(Session::kAck);
        send(0x201000cu | (uint64_t(mode) << 32));
        packet[16] = 1;
        packet[17] = 255;
        receive(Session::kDone | 0x600u);
        send(Session::kCommandAck);
    }
    assert(session.conn[1].altSvid[1] == 0xff01);
    receive(Session::kAck | 4u);
    assert(session.step == Session::Idle);
    const unsigned changes[] = {2u, 1u, 3u, 2u, 3u, 1u};
    for (unsigned port : changes) {
        receive(Session::kAck | (port << 1));
        send(0x12u | (port << 16));
        receive(Session::kDone | 0x900u | (port << 1));
        send(Session::kChangeAck);
        receive(Session::kAck);
        assert(session.step == Session::Idle);
    }
    assert(session.changes == 6 && !session.conn[1].altSvid[1]);
    receive(Session::kBusy);
    assert(session.notified && !session.next(true, target));
    receive(Session::kAck | 8u);
    assert(!session.next(true, target));
    session.deadline = 100;
    assert(!session.timedOut(true, 100));
    session.reading = true;
    assert(!session.timedOut(true, 99) && session.timedOut(true, 100));
    session.received(packet, 51);
    assert(session.step == Session::Failed && !session.next(true, target));
}

void testFastMirror()
{
    using namespace x1e_typec_dp;
    uint8_t edid[128] = {0, 255, 255, 255, 255, 255, 255, 0};
    writeDtd(edid + 54, 26780, 2560, 160, 1600, 41);
    edid[62] = 48;
    edid[63] = 32;
    edid[64] = 0x35;
    edid[71] = 0x1a;
    memcpy(edid + 72, edid + 54, 18);
    writeDtd(edid + 72, 53562, 2560, 160, 1600, 41);
    fillEdidChecksum(edid);
    EdidSummary preferred{};
    VideoMode normal{}, fast{};
    assert(parseEdidBlock0(edid, preferred) && videoModeFromEdid(preferred, normal));
    assert(fastMirrorMode(edid, normal, fast) && fast.pclkKhz == 535620u);
    TuParams tu{};
    assert(dpComputeTu(fast.pclkKhz, 24u, 4u, 5400u, tu));
    assert(!dpComputeTu(fast.pclkKhz, 24u, 4u, 2700u, tu));
    assert(!dpComputeTu(fast.pclkKhz, 24u, 2u, 5400u, tu));
    uint32_t numerator, denominator, mvid, nvid;
    assert(rcgComputeMn(1350000u, fast.pclkKhz, numerator, denominator));
    dpMvidNvid(5400u, numerator, denominator, mvid, nvid);
    assert(uint64_t(mvid) * 540000u == uint64_t(nvid) * 535620u);
    uint8_t full[256] = {};
    memcpy(full, edid, 128);
    full[126] = 1;
    fillEdidChecksum(full);
    uint8_t *cta = full + 128;
    cta[0] = 2;
    cta[1] = 3;
    cta[2] = 46;
    uint8_t *native = cta + 82;
    writeDtd(native, 64429, 2560, 160, 1600, 45);
    native[8] = 48;
    native[9] = 32;
    native[10] = 0x45;
    native[17] = 0x1e;
    fillEdidChecksum(cta);
    assert(cta144Mode(full, 256, normal, fast) && fast.pclkKhz == 644290u && !fast.vNeg);
    ExternalTimings menu{};
    menu.build(fast, full, 256, 5400, 4);
    assert(menu.count == 1);
    full[8] = 0x0f;
    full[9] = 0x33;
    full[10] = 0x5a;
    full[11] = 0xbc;
    fillEdidChecksum(full);
    menu.build(fast, full, 256, 5400, 4);
    assert(menu.count == 3 && menu.hz(0) == 144 && menu.hz(1) == 120 && menu.hz(2) == 60);
    assert(menu.modes[0].vtotal == 1645 && menu.modes[1].vtotal == 1641 && menu.modes[2].vNeg);
    assert(modeMilliHz(menu.modes[0]) == 143995 && modeMilliHz(menu.modes[1]) == 119999);
    const VideoMode medium = menu.modes[1];
    menu.build(medium, full, 128, 5400, 4);
    assert(menu.count == 2 && menu.hz(0) == 120 && menu.hz(1) == 60);
    menu.build(normal, full, 256, 5400, 4);
    assert(menu.count == 1 && menu.hz(0) == 60);
    menu.build(fast, full, 256, 2700, 4);
    assert(menu.count == 1);
    menu.build(fast, full, 256, 5400, 2);
    assert(menu.count == 1);
    menu.build(fast, full, 255, 5400, 4);
    assert(menu.count == 1);
    full[255] ^= 1;
    menu.build(fast, full, 256, 5400, 4);
    assert(menu.count == 1);
    full[255] ^= 1;
    assert(validFrameSample(18, 125000000, 144) && validFrameSample(15, 125000000, 120));
    assert(validFrameSample(7, 125000000, 60) && validFrameSample(8, 125000000, 60));
    assert(!validFrameSample(15, 125000000, 144) && !validFrameSample(18, 125000000, 120));
    assert(!validFrameSample(0, 125000000, 144) && !validFrameSample(144, 1000000000, 144));
    assert(dpComputeTu(fast.pclkKhz, 24, 4, 5400, tu));
    assert(!dpComputeTu(fast.pclkKhz, 30, 4, 5400, tu));
    assert(rcgComputeMn(1350000, fast.pclkKhz / 2, numerator, denominator));
    assert(uint64_t(numerator) * 2700000u / denominator >= 644289u);
    assert(!cta144Mode(full, 255, normal, fast));
    native[17] |= 128;
    assert(!cta144Mode(full, 256, normal, fast));
    fillEdidChecksum(cta);
    assert(!cta144Mode(full, 256, normal, fast));
    cta[2] = 110;
    fillEdidChecksum(cta);
    assert(!cta144Mode(full, 256, normal, fast));
    edid[89] |= 0x80u;
    fillEdidChecksum(edid);
    assert(!fastMirrorMode(edid, normal, fast));
    edid[89] = 0x1au;
    assert(!fastMirrorMode(edid, normal, fast));
    edid[80]++;
    fillEdidChecksum(edid);
    assert(!fastMirrorMode(edid, normal, fast));
}

/* EDID read on the target from the monitor that stayed dark: BOE 0x0A52, 3840x2400, 60 Hz DTD + 120 Hz DisplayID */
void boeEdid(uint8_t out[256])
{
    static const char hex[] =
        "00ffffffffffff0009e5520a000000001b1f0104a5221578030f95ae5243b0260f505400000001010101010101010101010101010101"
        "b0e500a0f06032903020350058d71000001a000000fd0c3c78262676010a20202020202000000000000000000000000000000000"
        "000000000002000c3dff1978fa2d2955fa00000001bc701379000003011460cb0185ff0e9f002f001f005f0931000200040000";
    memset(out, 0, 256);
    auto digit = [](char c) { return uint8_t(c <= '9' ? c - '0' : c - 'a' + 10); };
    for (uint32_t i = 0; hex[2 * i]; ++i) out[i] = uint8_t(digit(hex[2 * i]) << 4 | digit(hex[2 * i + 1]));
    uint32_t sum = 0;
    for (uint32_t i = 128; i < 255; ++i) sum += out[i];
    out[255] = uint8_t(0u - sum);
}

void testGenericModes()
{
    using namespace x1e_typec_dp;
    uint8_t edid[256];
    boeEdid(edid);
    EdidSummary summary{};
    assert(parseEdidBlock0(edid, summary) && !strcmp(summary.mfg, "BOE") && summary.product == 0x0a52);
    assert(!isCysPanel(summary));
    /* Both timings are seen. 1176 MHz x 24 bpp exceeds even HBR3 x4; at 18 bpp it fits there, and nowhere else. */
    uint32_t seen = 0;
    bool fast = false;
    forEachEdidMode(edid, 256, [&](const VideoMode &m) {
        ++seen;
        if (modeMilliHz(m) > 119000u) {
            fast = true;
            assert(m.pclkKhz == 1176010u && m.hdisplay == 3840 && m.vdisplay == 2400 && m.htotal == 4000 && m.vtotal == 2450);
            assert(!externalModeFits(m, 5400, 4) && !externalModeFits(m, 8100, 2) && externalModeFits(m, 8100, 4));
            assert(externalBpp(m.pclkKhz, 8100, 4) == 18u && externalModeFits(m, 8100, 4));
        }
    });
    assert(seen == 2 && fast);
    const uint32_t caps[] = {240u, 120u, 60u};
    for (uint32_t cap : caps) {
        VideoMode mode{};
        assert(bestExternalMode(edid, 256, 5400, 4, cap, mode));
        assert(mode.pclkKhz == 588000 && mode.hdisplay == 3840 && mode.vdisplay == 2400);
        assert(mode.htotal == 4000 && mode.vtotal == 2450 && modeMilliHz(mode) == 60000);
        const DpuIntfRegs timing = dpuIntfRegsFor(mode, true);
        assert((timing.hsync >> 16) == 2000u && timing.vPeriod == 2000u * 2450u);
        uint32_t m, n;
        assert(rcgComputeMn(1350000, mode.pclkKhz / 2, m, n) && uint64_t(m) * 1350000u == uint64_t(n) * 294000u);
        TuParams tu{};
        assert(dpComputeTu(mode.pclkKhz, 24, 4, 5400, tu) && tu.ratioPpm == 816666u);
    }
    VideoMode none{};
    assert(!bestExternalMode(edid, 256, 2700, 4, 240, none) && !bestExternalMode(edid, 256, 5400, 2, 240, none));
    assert(!bestExternalMode(edid, 127, 5400, 4, 240, none) && !bestExternalMode(nullptr, 256, 5400, 4, 240, none));
    edid[200] ^= 1;                                     /* damaged extension: the base block still works */
    assert(bestExternalMode(edid, 256, 5400, 4, 240, none) && none.pclkKhz == 588000);
    boeEdid(edid);

    ExternalIdentity id{};
    assert(externalIdentity(edid, 256, id));
    assert(!strcmp(id.mfg, "BOE") && !strcmp(id.name, "BOE 0A52") && id.product == 0x0a52 && id.serial == 0x09e50a52u);
    assert(id.week == 27 && id.year == 2021 && id.widthMm == 344 && id.heightMm == 215);
    assert(id.red[0] > 39000 && id.red[0] < 46000 && id.green[1] > 40000 && id.white[0] > 20000 && id.white[0] < 21000);

    /* 4K 16:9 desktop monitor: 4K60 only as CTA code 97, DTD is 4K at a rate the link cannot carry */
    uint8_t tv[256] = {};
    memcpy(tv, edid, 128);
    writeDtd(tv + 54, 65535, 3840, 560, 2160, 90);
    tv[62] = 48; tv[63] = 32; tv[64] = 0x35;
    fillEdidChecksum(tv);
    uint8_t *cta = tv + 128;
    cta[0] = 2; cta[1] = 3; cta[2] = 8;
    cta[4] = (2u << 5) | 3u; cta[5] = 0x90; cta[6] = 97; cta[7] = 63;
    fillEdidChecksum(cta);
    VideoMode mode{};
    assert(bestExternalMode(tv, 256, 5400, 4, 240, mode) && mode.pclkKhz == 594000 && mode.vdisplay == 2160);
    assert(bestExternalMode(tv, 256, 2700, 4, 240, mode) && mode.hdisplay == 1920 && modeMilliHz(mode) == 120000);
    assert(bestExternalMode(tv, 256, 2700, 4, 60, mode) && mode.pclkKhz == 148500);
    cta[4] = (2u << 5) | 31u;                           /* block runs past the DTD offset */
    fillEdidChecksum(cta);
    assert(!bestExternalMode(tv, 256, 5400, 4, 240, mode));

    /* Malformed timings never reach the hardware */
    VideoMode bad = none;
    assert(externalModeFits(bad, 5400, 4));
    bad.hdisplay = 3838; assert(!externalModeFits(bad, 5400, 4)); bad = none;
    bad.hsyncEnd = bad.hsyncStart; assert(!externalModeFits(bad, 5400, 4)); bad = none;
    bad.htotal = 4001; assert(!externalModeFits(bad, 5400, 4)); bad = none;
    bad.vdisplay = 2600; assert(!externalModeFits(bad, 5400, 4)); bad = none;
    bad.pclkKhz = 0; assert(!externalModeFits(bad, 5400, 4));
}

struct MockCc {
    uint32_t regs[0x9000 / 4] = {};
    bool ack = true;
    uint32_t rcgStuck = 0;
    uint32_t peak = 0;
    char order[16] = {};
};
uint32_t ccRd(void *c, uint32_t off) { return static_cast<MockCc *>(c)->regs[off >> 2]; }
void ccWr(void *c, uint32_t off, uint32_t v)
{
    using namespace x1e_typec_dp;
    auto *m = static_cast<MockCc *>(c);
    static uint32_t liveL, liveAlpha;       /* what the PLL runs at: L/alpha only count once latched */
    static uint32_t liveCfg;
    m->regs[off >> 2] = v;
    if (off == 0u) {
        const bool latch = (v & (1u << 14)) != 0u;
        if (latch && m->ack) {
            m->regs[0] |= 1u << 13;
            liveL = m->regs[0x10 >> 2]; liveAlpha = m->regs[0x14 >> 2];
            strcat(m->order, "P");
        } else if (!latch) m->regs[0] &= ~(1u << 13);
    }
    if (off == kMdpRcg && (v & 1u) && !m->rcgStuck) {
        m->regs[off >> 2] = v & ~1u;
        liveCfg = m->regs[(kMdpRcg + 4u) >> 2];
        strcat(m->order, "D");
    }
    if (liveL && liveCfg) {
        MdpClock now{liveCfg, liveL, liveAlpha, 0x80000001u, 1u};
        if (now.khz() > m->peak) m->peak = now.khz();
    }
}

void testMdpClock()
{
    using namespace x1e_typec_dp;
    const struct { uint32_t div, l, alpha, khz; const char *raise, *restore; } starts[] = {
        {5u, 80u, 0x5000u, 514000u, "P", "P"},              /* 1542 / 3, one of the driver's table rates */
        {7u, 78u, 0x2000u, 374400u + 600u, "PD", "DP"},    /* 1500 / 4 */
        {3u, 52u, 0x1555u, 500799u, "DP", "PD"},            /* 1001.6 / 2: divider has to move first */
    };
    for (const auto &start : starts) {
        MockCc cc{};
        MmioOps io{&cc, ccRd, ccWr, auxDelay};
        cc.regs[0] = 0x80000005u; cc.regs[1] = 1u;
        ccWr(&cc, 0x10u, 0x44440000u | start.l);
        ccWr(&cc, 0x14u, start.alpha);
        ccWr(&cc, 0u, 0x80004005u);
        ccWr(&cc, 0u, 0x80000005u);
        ccWr(&cc, kMdpRcg + 4u, 0x100u | start.div);
        ccWr(&cc, kMdpRcg, 1u);
        const MdpClock before = readMdpClock(io);
        assert(before.known() && before.khz() + 1000u > start.khz && before.khz() < start.khz + 1000u);
        cc.order[0] = 0; cc.peak = 0;
        MdpClock saved{};
        bool changed = false;
        assert(raiseMdpClock(io, saved, changed) && changed);
        MdpClock now = readMdpClock(io);
        assert(now.khz() == 575000u && now.cfg == 0x105u && (now.l >> 16) == 0x4444u && !(now.mode & (3u << 13)));
        assert(cc.peak <= 575000u && !strcmp(cc.order, start.raise));
        assert(raiseMdpClock(io, saved, changed) && !changed);              /* already there: nothing written */
        cc.order[0] = 0;
        assert(switchMdpClock(io, readMdpClock(io), saved));
        now = readMdpClock(io);
        assert(now.khz() == before.khz() && now.cfg == before.cfg && now.l == before.l && now.alpha == before.alpha);
        assert(cc.peak <= 575000u && !strcmp(cc.order, start.restore));
        cc.ack = false;                                                     /* PLL refuses: old values are back */
        assert(!raiseMdpClock(io, saved, changed) && !changed);
        now = readMdpClock(io);
        assert(now.cfg == before.cfg && now.l == before.l && now.alpha == before.alpha);
    }
    MockCc cc{};
    MmioOps io{&cc, ccRd, ccWr, auxDelay};
    MdpClock saved{};
    bool changed = false;
    cc.regs[(kMdpRcg + 4u) >> 2] = 0x405u;                                  /* another source, PLL off: hands off */
    const MockCc untouched = cc;
    assert(!raiseMdpClock(io, saved, changed) && !changed && !memcmp(cc.regs, untouched.regs, sizeof(cc.regs)));
}

void testFastModes()
{
    using namespace x1e_typec_dp;
    uint8_t edid[256];
    boeEdid(edid);
    VideoMode fast{}, slow{};
    assert(externalWantsHbr3(edid, 256, 4) && !externalWantsHbr3(edid, 256, 2) && !externalWantsHbr3(edid, 128, 4));
    assert(bestExternalMode(edid, 256, 8100, 4, 240, fast) && fast.pclkKhz == 1138377u && externalIsFast(fast));
    assert(externalSlowTiming(fast, edid, 256, slow) && slow.pclkKhz == 588000u && !externalSlowTiming(slow, edid, 256, fast));
    ExternalTimings menu{};
    menu.build(fast, edid, 256, 8100, 4);
    assert(menu.count == 2 && menu.hz(0) == 120 && menu.hz(1) == 60);
    menu.build(fast, edid, 256, 0, 4);                                      /* rate switching off */
    assert(menu.count == 1);
    menu.build(slow, edid, 256, 5400, 4);
    assert(menu.count == 1);

    uint32_t m = 0, n = 0, mvid = 0, nvid = 0;
    assert(rcgComputeMn(1350000u, fast.pclkKhz, m, n));
    dpMvidNvid(8100u, m, n, mvid, nvid);
    const uint64_t back = uint64_t(810000u) * mvid / nvid;                  /* link symbol clock x M/N */
    assert(mvid < (1u << 24) && nvid < (1u << 24) && back + 20u > fast.pclkKhz && back < fast.pclkKhz + 20u);
    assert(rcgComputeMn(1350000u, fast.pclkKhz / 2u, m, n));
    /* The programmed clock is 0.2235 % up, the spread takes 0.223 % off again: 120.000 Hz on average, below the mixer clock. */
    const uint32_t clocks[] = {fast.pclkKhz, fast.pclkKhz / 2u, 588000u, 267800u, 148500u};
    for (uint32_t pclk : clocks) {
        assert(dpPixelMn(1350000u, pclk, m, n) && n <= 0xFFFFu);
        const double real = 1350000.0 * m / n * (1.0 - 0.00223);
        assert(real > pclk * 0.99999 && real < pclk * 1.00001);
    }
    assert(dpSpreadKhz(kExternalFastPclkKhz) / 2u < kMdpMaxKhz && !dpPixelMn(1350000u, 0u, m, n));
    const MsaRegs msa = dpMsaRegs(fast, 18u);
    assert(msa.misc == 0x01u && dpMsaRegs(fast).misc == 0x21u);
    TuParams a{}, b{};
    assert(dpComputeTu(fast.pclkKhz, 18u, 4, 8100, a) && dpComputeTu(588000u, 24u, 4, 5400, b));
    assert(a.ratioPpm < b.ratioPpm && a.tuSize == b.tuSize);
    assert(externalBpp(slow.pclkKhz, 8100, 4) == 24u && externalBpp(slow.pclkKhz, 5400, 4) == 24u);

    /* The advertised 1176 MHz is more than the mixers can feed, so the same picture and rate get a smaller blank. */
    assert(fast.htotal == 3920u && fast.vtotal == 2420u && fast.hsyncStart == 3848u && fast.hsyncEnd == 3880u);
    assert((modeMilliHz(fast) + 500u) / 1000u == 120u && fast.pclkKhz / 2u <= 570000u && fast.pclkKhz / 2u < kMdpMaxKhz);
    assert(slow.htotal == 4000u && slow.vtotal == 2450u && externalModeFits(slow, 8100, 4));
    VideoMode same = fast;
    assert(fitFastMode(same) && same.htotal == fast.htotal && same.pclkKhz == fast.pclkKhz);
    same = slow;
    assert(fitFastMode(same) && same.htotal == slow.htotal && same.vtotal == slow.vtotal);
    VideoMode uhd{};                                                        /* CTA 3840x2160@120, 4400 x 2250 */
    uhd.pclkKhz = 1188000u;
    uhd.hdisplay = 3840; uhd.hsyncStart = 4016; uhd.hsyncEnd = 4104; uhd.htotal = 4400;
    uhd.vdisplay = 2160; uhd.vsyncStart = 2168; uhd.vsyncEnd = 2178; uhd.vtotal = 2250;
    assert(externalModeFits(uhd, 8100, 4) && !externalModeFits(uhd, 5400, 4) && !externalModeFits(uhd, 8100, 2));
    assert(fitFastMode(uhd) && uhd.htotal == 3920u && uhd.vtotal == 2180u && uhd.vsyncEnd < uhd.vtotal);
    assert(externalBpp(uhd.pclkKhz, 8100, 4) == 24u);

    VideoMode heavy = fast;                                                 /* the mixers cannot feed this at any blank */
    heavy.pclkKhz = 1200000u;
    assert(!externalModeFits(heavy, 8100, 4) && !fitFastMode(heavy) && heavy.pclkKhz == 1200000u);
    assert(dpuExternalSourceFits(5120, 3200, 3840, 2400) && !dpuFastSourceFits(5120, 3200, 3840, 2400));
    assert(dpuFastSourceFits(3840, 2400, 3840, 2400));

    static uint32_t mdp[0x70000 / 4];
    memset(mdp, 0, sizeof(mdp));
    dpuExternalDither(mdp, true);
    assert(mdp[0x6B0E0 / 4] == 1u && mdp[0x6C0E0 / 4] == 1u && mdp[0x6B0E8 / 4] == 0x5D7Fu && mdp[0x6C0F4 / 4] == 0xA280u);
    uint32_t seen = 0;
    for (uint32_t row = 0; row < 4; ++row)
        for (uint32_t column = 0; column < 4; ++column) seen |= 1u << ((mdp[0x6B0E8 / 4 + row] >> (column * 4)) & 15u);
    assert(seen == 0xFFFFu);                                                /* every threshold once */
    dpuExternalDither(mdp, false);
    assert(mdp[0x6B0E0 / 4] == 0u && mdp[0x6C0E0 / 4] == 0u);
}

void testPortArbitration()
{
    using namespace x1e_typec_dp;
    const uint32_t dp = packPort(0, 2, 3, 0xff01, true), usb4 = packPort(0, 4, 0, 0, false);
    for (uint32_t index = 0; index < kPortCount; ++index) {
        DpConnectors c{};
        c.update(index, dp);                            /* a monitor alone must be selected: the reported failure */
        assert(c.candidate() == index && !c.claim(index) && !c.excludes(index));
        c.update(index, usb4);
        assert(c.candidate() == kPortCount && c.claim(index) && c.claim(index) && c.excludes(index));
        const uint32_t generation = c.changes();
        c.update(index, dp);                            /* swapped to a monitor while USB4 still owns the port */
        assert(c.candidate() == kPortCount && c.changes() == generation && c.info(index).mux == 2);
        const uint32_t other = (index + 1) % kPortCount;
        c.update(other, dp);
        assert(c.candidate() == other);
        c.release(index);                               /* does not steal the active display */
        assert(c.candidate() == other && !c.excludes(index));
        c.update(other, 0);
        assert(c.candidate() == index);
        c.release(index);
        assert(c.candidate() == index);
    }
    DpConnectors c{};
    assert(c.claim(1));
    c.update(1, dp);
    assert(!c.request());
    c.release(1);
    assert(c.candidate() == 1 && c.changes() == 1);
    assert(!c.claim(kPortCount));
#if X1E_USB4_HANDOFF
    DpConnectors held{};
    held.reservedMask = 1;
    held.update(0, dp);
    assert(!held.request() && !held.info(0).valid && held.claim(0));
    held.release(0);
    assert(held.excludes(0));
#endif
}

void testConnectorSelection()
{
    using namespace x1e_typec_dp;
    DpConnectors connectors{};
    const uint32_t usb = packPort(1, 1, 0, 0xff00, false);
    const uint32_t dp = packPort(0, 2, 3, 0xff01, true);
    const uint32_t flipped = packPort(1, 2, 5, 0xff01, true);
    connectors.update(3, dp);
    connectors.update(0, usb);
    connectors.update(1, packPort(0, 2, 4, 0xff01, true));
    connectors.update(2, packPort(0, 4, 0, 0, false));
    assert(connectors.info(2).mux == 4);
    assert(!connectors.request() && !connectors.changes());
    for (uint32_t index = 0; index < kPortCount; ++index) {
        connectors.update(index, dp);
        assert(connectors.candidate() == index && connectors.request() == 1 + 2 * index);
        const uint32_t generation = connectors.changes();
        connectors.update(index, dp);
        connectors.update((index + 1) % kPortCount, usb);
        assert(generation == connectors.changes());
        connectors.update(index, flipped);
        assert(connectors.request() == 2 + 2 * index && connectors.changes() == generation + 1);
        connectors.update(index, usb);
        assert(connectors.candidate() == kPortCount && !connectors.request());
    }
    connectors.update(2, dp);
    const uint32_t previous = connectors.changes();
    connectors.update(0, flipped);
    assert(connectors.request() == 2 && connectors.changes() == previous + 1);
    connectors.update(2, dp);
    assert(connectors.request() == 2);
    connectors.update(0, 0);
    assert(connectors.request() == 5);
    connectors.update(0, flipped);
    connectors.update(2, usb);
    assert(connectors.request() == 2 && connectors.changes() == previous + 3);
    connectors.update(0, 0);
    connectors.update(0, flipped);
    assert(connectors.request() == 2 && connectors.changes() == previous + 5);
    connectors.update(0, usb, true);
    assert(connectors.request() == 2 && connectors.changes() == previous + 5);
    connectors.update(0, usb);
    assert(!connectors.request());
    connectors.update(1, dp);
    connectors.update(1, packPort(0, 4, 0, 0, false), true);
    assert(!connectors.request() && connectors.info(1).mux == 4);
    connectors.update(1, dp);
    connectors.update(1, packPort(0, 2, 3, 0xff01, false), true);
    assert(!connectors.request());
}

void testDpuMirror()
{
    using namespace x1e_typec_dp;
    assert(desktopPort(unpackPort(packPort(0, 2, 3, 0xff01, true))));
    assert(desktopPort(unpackPort(packPort(1, 2, 5, 0xff01, true))));
    assert(!desktopPort(unpackPort(packPort(1, 2, 3, 0xff01, false))));
    assert(!desktopPort(unpackPort(packPort(0, 3, 3, 0xff01, true))));
    assert(!desktopPort(unpackPort(packPort(0, 2, 4, 0xff01, true))));
    assert(!desktopPort(unpackPort(0)));
    /* Formula reproduces the live Linux eDP INTF_5 state (2944x1840@90, wide bus) */
    VideoMode e{};
    e.pclkKhz = 522540; e.hdisplay = 2944; e.hsyncStart = 2952; e.hsyncEnd = 2984; e.htotal = 3024;
    e.vdisplay = 1840; e.vsyncStart = 1848; e.vsyncEnd = 1856; e.vtotal = 1920; e.vNeg = true;
    DpuIntfRegs le = dpuIntfRegsFor(e, true);
    assert(le.hsync == 0x05e80010u && le.vPeriod == 0x002c4c00u && le.vPw == 0x00002f40u);
    assert(le.dispVStart == 0x0001d8a8u && le.dispVEnd == 0x002c4bffu);
    assert(le.actVStart == 0x0001d8a8u && le.actVEnd == 0x002c4c27u);
    assert(le.dispHctl == 0x05e70028u && le.actHctl == 0x05e70028u && le.dataHctl == 0x05e70028u);
    assert(le.polarity == 2u && le.config2 == 0x11u);

    /* External 2560x1600@60, one pixel per clock */
    VideoMode m{};
    m.pclkKhz = 267800; m.hdisplay = 2560; m.hsyncStart = 2608; m.hsyncEnd = 2640; m.htotal = 2720;
    m.vdisplay = 1600; m.vsyncStart = 1603; m.vsyncEnd = 1608; m.vtotal = 1641; m.vNeg = true;
    DpuIntfRegs t = dpuIntfRegsFor(m, false);
    assert(t.hsync == 0x0AA00020u && t.vPeriod == 2720u * 1641u && t.vPw == 2720u * 5u);
    assert(t.dispVStart == 41u * 2720u + 160u && t.dispVEnd == 1641u * 2720u - 1u);
    assert(t.actVEnd == t.actVStart + 1600u * 2720u - 1u);
    assert(t.dispHctl == 0x0A9F00A0u && t.polarity == 2u && t.config2 == 0x10u);

    assert(ctlLayerVig3FromLm0(0x01000005u) == 0x15000000u);
    assert(ctlLayerVig3FromLm0(0x00000002u) == 0x08000000u);
    uint32_t sx, sy, w, h;
    assert(dpuMirrorCrop(2944u, 1840u, 2560u, 1600u, true, sx, sy, w, h) && sx == 192u && sy == 120u && w == 2560u);
    assert(dpuMirrorCrop(1920u, 1200u, 2560u, 1600u, true, sx, sy, w, h) && sx == 0u && w == 1920u && h == 1200u);

    /* Enable on a register mock */
    static uint32_t mdp[0x8F000 / 4];
    static uint32_t vbif[0x2008 / 4];
    memset(mdp, 0, sizeof(mdp));
    memset(vbif, 0, sizeof(vbif));
    mdp[(kMdpVig0 + kSsppImgSize) / 4] = (1840u << 16) | 2944u;
    mdp[(kMdpVig0 + 0x14) / 4] = 0x12340000u;
    mdp[(kMdpVig0 + 0x30) / 4] = 0x800237FFu;
    mdp[(kMdpVig0 + kSsppClkCtrl) / 4] = 0x5u;
    mdp[(kMdpLm0 + kLmOpMode) / 4] = 0x80000002u;
    mdp[(kMdpLm0 + 0x20) / 4] = 0x100u;
    mdp[(kMdpLm0 + 0x24) / 4] = 0x00ff0000u;
    mdp[(kMdpCtl0 + kCtlLayerLm0) / 4] = 0x01000005u;
    vbif[kVbifRdLimConf0 / 4] = 0x00000808u;
    vbif[kVbifHaltCtrl0 / 4] = 0x00001022u;
    MirrorReport rep{};
    dpuMirrorEnable(mdp, vbif, m, 0u, rep);
    assert(vbif[kVbifRdLimConf3 / 4] == 0x08u && vbif[kVbifHaltCtrl0 / 4] == 0x22u);
    assert(mdp[(kMdpVig3 + 0x14) / 4] == 0x12340000u && mdp[(kMdpVig3 + 0x30) / 4] == 0x800237FFu);
    assert(mdp[(kMdpVig3 + kSsppClkCtrl) / 4] == 0x5u);
    assert(mdp[(kMdpVig3 + kSsppSrcSize) / 4] == ((1600u << 16) | 2560u));
    assert(mdp[(kMdpVig3 + kSsppSrcXy) / 4] == ((120u << 16) | 192u));
    assert(mdp[(kMdpVig3 + 0x108) / 4] == ((1600u << 16) | 2560u));
    assert(mdp[(kMdpLm2 + kLmOpMode) / 4] == 0x2u && mdp[(kMdpLm2 + kLmOutSize) / 4] == ((1600u << 16) | 2560u));
    assert(mdp[(kMdpLm2 + 0x20) / 4] == 0x100u && mdp[(kMdpLm2 + 0x24) / 4] == 0x00ff0000u);
    assert(mdp[(kMdpIntf0 + kIntfHsync) / 4] == 0x0AA00020u && mdp[(kMdpIntf0 + kIntfMux) / 4] == 0x000F0002u);
    assert(mdp[(kMdpIntf0 + kIntfConfig) / 4] == 0x00800000u && mdp[(kMdpIntf0 + kIntfTimingEn) / 4] == 1u);
    assert(mdp[(kMdpCtl2 + kCtlTop) / 4] == 0xF0000000u && mdp[(kMdpCtl2 + kCtlLayerLm2) / 4] == 0x15000000u);
    assert(mdp[(kMdpCtl2 + kCtlFetchActive) / 4] == (1u << 19) && mdp[(kMdpCtl2 + kCtlIntfActive) / 4] == 1u);
    assert(mdp[(kMdpCtl2 + kCtlFlush) / 4] == ((1u << 17) | (1u << 18) | (1u << 8) | (1u << 31)));
    /* CTL_0 / VIG_0 / LM_0 untouched */
    assert(mdp[(kMdpCtl0 + kCtlFlush) / 4] == 0u && mdp[(kMdpLm0 + kLmOpMode) / 4] == 0x80000002u);

    /* A flip: VIG_0 moves, sync copies and flushes VIG_3 on CTL_2 only */
    mdp[(kMdpVig0 + 0x14) / 4] = 0x56780000u;
    mdp[(kMdpCtl2 + kCtlFlush) / 4] = 0u;
    dpuMirrorSyncFetch(mdp);
    assert(mdp[(kMdpVig3 + 0x14) / 4] == 0x56780000u && mdp[(kMdpCtl2 + kCtlFlush) / 4] == (1u << 18));
    assert(mdp[(kMdpVig3 + kSsppSrcXy) / 4] == ((120u << 16) | 192u));

    /* UEFI state: VIG_0 IMG_SIZE 0, SRC_SIZE 1472x1840 (left half of a source split) */
    mdp[(kMdpVig0 + kSsppImgSize) / 4] = 0u;
    mdp[(kMdpVig0 + kSsppSrcSize) / 4] = 0x073005C0u;
    dpuMirrorEnable(mdp, vbif, m, 0u, rep);
    assert(rep.imgSize == ((1840u << 16) | 2944u) && rep.sx == 192u && rep.sy == 120u && rep.w == 2560u);
    assert(mdp[(kMdpVig3 + kSsppImgSize) / 4] == ((1840u << 16) | 2944u));

    /* Border-only: no VIG_3, no VBIF */
    memset(vbif, 0, sizeof(vbif));
    dpuMirrorEnable(mdp, vbif, m, kMirOptBorderOnly, rep);
    assert(mdp[(kMdpCtl2 + kCtlLayerLm2) / 4] == (1u << 24) && mdp[(kMdpCtl2 + kCtlFetchActive) / 4] == 0u);
    assert(mdp[(kMdpCtl2 + kCtlFlush) / 4] == ((1u << 17) | (1u << 8) | (1u << 31)));

    /* Wide bus + periph flush + INTF_CONFIG 0 */
    dpuMirrorEnable(mdp, vbif, m, kMirOptWideBus | kMirOptPeriphFlush | kMirOptIntfCfg0, rep);
    assert(mdp[(kMdpIntf0 + kIntfHsync) / 4] == ((1360u << 16) | 16u));
    assert(mdp[(kMdpIntf0 + kIntfConfig2) / 4] == 0x11u && mdp[(kMdpIntf0 + kIntfConfig) / 4] == 0u);
    assert(mdp[(kMdpCtl2 + kCtlPeriphFlush) / 4] == 1u && (mdp[(kMdpCtl2 + kCtlFlush) / 4] & (1u << 30)));

    dpuMirrorDisable(mdp);
    dpuMirrorDetach(mdp);
    assert(mdp[(kMdpIntf0 + kIntfTimingEn) / 4] == 0u && mdp[(kMdpCtl2 + kCtlIntfActive) / 4] == 0u);
    assert((mdp[(kMdpCtl2 + kCtlFlush) / 4] & (1u << 17)) != 0u);
    assert(dpuMirrorFit(2944, 1840, 2560, 1600));
    assert(!dpuMirrorFit(2944, 1840, 2560, 1440));
    assert(!dpuMirrorFit(2944, 1840, 0, 0));
    const uint32_t flags = kMirOptSplit | kMirOptOpaque | kMirOptMisr | kMirOptScale;
    dpuMirrorEnable(mdp, vbif, m, flags, rep);
    assert(rep.sx == 0 && rep.sy == 0 && rep.w == 2944 && rep.h == 1840);
    assert(mdp[(kMdpVig3 + 0xa40) / 4] == 0x07300b80);
    assert(mdp[(kMdpVig3 + 0xa48) / 4] == 0x06400a00);
    assert(mdp[(kMdpVig3 + 0xa10) / 4] == 2411724);
    assert(mdp[(kMdpLm3 + 4) / 4] == 0x06400500);
    assert(mdp[(kMdpCtl2 + 0x0c) / 4] == 0x09000000);
    assert(mdp[(kMdpCtl2 + 0xe4) / 4] == 2);
    assert(mdp[(kMdpMerge1 + 4) / 4] == 3);
    dpuMirrorDisable(mdp);
    dpuMirrorDetach(mdp, flags);
    assert(!mdp[(kMdpCtl2 + 0xe4) / 4] && !mdp[(kMdpMerge1 + 4) / 4]);
    assert(!mdp[(kMdpIntf0 + 0x180) / 4] && !mdp[(kMdpLm2 + 0x310) / 4]);
    const uint32_t alt = kMirOptDma1 | kMirOptCtl1 | kMirOptSplit | kMirOptOpaque | kMirOptActive;
    dpuMirrorEnable(mdp, vbif, m, alt, rep);
    assert(mdp[(kMdpCtl1 + kCtlLayerLm2) / 4] == 0x01400000u);
    assert(mdp[(kMdpCtl1 + kCtlFetchActive) / 4] == 2u);
    assert(mdp[(kMdpCtl1 + kCtlIntfActive) / 4] == 1u);
    assert(mdp[(kMdpIntf0 + kIntfConfig) / 4] == 0x60800000u);
    mdp[(kMdpVig0 + 0x14) / 4] = 0x10000000u;
    dpuMirrorSyncFetch(mdp, alt);
    assert(mdp[(kMdpDma1 + 0x14) / 4] == 0x10000000u);
    assert(mdp[(kMdpCtl1 + kCtlFlush) / 4] == (1u << 12));
    dpuMirrorDisable(mdp);
    dpuMirrorDetach(mdp, alt);
    assert(!mdp[(kMdpCtl1 + kCtlFetchActive) / 4]);
    dpuMirrorEnable(mdp, vbif, m, kDesktopOptions, rep);
    mdp[(kMdpCtl0 + kCtlFetchActive) / 4] = 0x30001u;
    mdp[(0x24000 + kSsppOutSize) / 4] = (44u << 16) | 32u;
    mdp[(0x24000 + kSsppOutXy) / 4] = (920u << 16) | 1472u;
    mdp[(0x24000 + 0x14) / 4] = 0x18000000u;
    dpuMirrorCursor(mdp, kDesktopOptions);
    assert(mdp[(kMdpDma1 + kSsppOutXy) / 4] == ((800u << 16) | 1280u));
    assert(mdp[(kMdpDma1 + 0x14) / 4] == 0x18000000u);
    assert(mdp[(kMdpCtl1 + kCtlFetchActive) / 4] == 0x80002u);
    assert(mdp[(kMdpCtl1 + kCtlLayerLm2) / 4] == 0x09c00000u);
    assert(mdp[(kMdpCtl1 + 0xc) / 4] == 0x09c00000u);
    mdp[(0x24000 + kSsppOutXy) / 4] = (1839u << 16) | 2943u;
    dpuMirrorCursor(mdp, kDesktopOptions);
    assert(mdp[(kMdpDma1 + kSsppOutSize) / 4] == 0x10001u);
    assert(mdp[(kMdpCtl1 + kCtlFlush) / 4] == (1u << 12));
    mdp[(kMdpCtl0 + kCtlFetchActive) / 4] = 0x30000u;
    dpuMirrorCursor(mdp, kDesktopOptions);
    assert(mdp[(kMdpCtl1 + kCtlFetchActive) / 4] == 0x80000u);
    assert(mdp[(kMdpCtl1 + kCtlLayerLm2) / 4] == 0x09000000u);
    dpuMirrorDisable(mdp);
    dpuMirrorDetach(mdp, kDesktopOptions);
    const auto dual = kDesktopOptions | kMirOptDualFetch;
    dpuMirrorEnable(mdp, vbif, m, dual, rep);
    assert(mdp[(kMdpVig2 + kSsppSrcSize) / 4] == 0x073005c0u);
    assert(mdp[(kMdpVig3 + kSsppSrcXy) / 4] == 1472u);
    assert(mdp[(kMdpVig3 + kSsppOutXy) / 4] == 1280u);
    assert(mdp[(kMdpVig2 + 0xa10) / 4] == mdp[(kMdpVig3 + 0xa10) / 4]);
    assert(mdp[(kMdpCtl1 + kCtlLayerLm2) / 4] == 0x09000080u);
    assert(mdp[(kMdpCtl1 + kCtlFetchActive) / 4] == 0xc0000u);
    mdp[(kMdpVig0 + 0x14) / 4] = 0x12000000u;
    dpuMirrorSyncFetch(mdp, dual);
    assert(mdp[(kMdpVig2 + 0x14) / 4] == 0x12000000u && mdp[(kMdpVig3 + 0x14) / 4] == 0x12000000u);
    assert(mdp[(kMdpCtl1 + kCtlFlush) / 4] == 0x40004u);
    mdp[(kMdpCtl0 + kCtlFetchActive) / 4] |= 1u;
    mdp[(0x24000 + kSsppOutXy) / 4] = (920u << 16) | 2208u;
    dpuMirrorCursor(mdp, dual);
    assert(mdp[(kMdpDma1 + kSsppOutXy) / 4] == ((800u << 16) | 1920u));
    const uint32_t independent = dual | kIndependentFetch;
    assert(!dpuExternalGeometry(mdp, kDesktopOptions, 2560, 1600, 2560, 1600));
    assert(!dpuExternalGeometry(mdp, independent, 5122, 3200, 3840, 2400));
    assert(!dpuExternalGeometry(mdp, independent, 5120, 3202, 3840, 2400));
    assert(!dpuExternalGeometry(mdp, independent, 3841, 2400, 3840, 2400));
    assert(!dpuExternalGeometry(mdp, independent, 3840, 2400, 0, 0));
    assert(!dpuExternalGeometry(mdp, independent, 3840, 2160, 1280, 720));    /* 3:1 is beyond the scaler setup */
    /* 3840x2400 panel: native, then the 5120x3200 canvas of the "more space" mode */
    assert(dpuExternalGeometry(mdp, independent, 3840, 2400, 3840, 2400));
    assert(mdp[(kMdpVig2 + kSsppOutSize) / 4] == ((2400u << 16) | 1920u));
    assert(mdp[(kMdpVig3 + kSsppSrcXy) / 4] == 1920u && mdp[(kMdpVig3 + kSsppOutXy) / 4] == 1920u);
    assert(mdp[(kMdpVig3 + 0xa04) / 4] == 1u << 14);
    assert(dpuExternalGeometry(mdp, independent, 5120, 3200, 3840, 2400));
    assert(mdp[(kMdpVig3 + kSsppSrcSize) / 4] == ((3200u << 16) | 2560u));
    assert(mdp[(kMdpVig3 + kSsppSrcXy) / 4] == 2560u && mdp[(kMdpVig3 + kSsppOutXy) / 4] == 1920u);
    assert(dpuExternalGeometry(mdp, independent, 3840, 2400, 2560, 1600));
    assert(mdp[(kMdpVig3 + kSsppSrcXy) / 4] == 1920u);
    assert(mdp[(kMdpVig3 + kSsppOutXy) / 4] == 1280u);
    assert(dpuExternalGeometry(mdp, independent, 2560, 1600, 2560, 1600));
    assert(mdp[(kMdpVig2 + kSsppSrcSize) / 4] == 0x06400500u);
    assert(mdp[(kMdpVig3 + kSsppSrcXy) / 4] == 1280u);
    assert(mdp[(kMdpVig3 + kSsppOutXy) / 4] == 1280u);
    mdp[(kMdpVig2 + 0x14) / 4] = 0x22000000u;
    mdp[(kMdpVig3 + 0x14) / 4] = 0x22000000u;
    mdp[(kMdpDma1 + kSsppOutXy) / 4] = 0x10002u;
    dpuMirrorSyncFetch(mdp, independent);
    dpuMirrorCursor(mdp, independent);
    assert(mdp[(kMdpVig2 + 0x14) / 4] == 0x22000000u && mdp[(kMdpVig3 + 0x14) / 4] == 0x22000000u);
    assert(mdp[(kMdpDma1 + kSsppOutXy) / 4] == 0x10002u);
    assert(mdp[(kMdpVig0 + 0x14) / 4] == 0x12000000u);
    for (const auto &hardware : kDpPorts) {
        const uint32_t originalFlush = mdp[(kMdpCtl0 + kCtlFlush) / 4];
        const uint32_t originalFetch = mdp[(kMdpCtl1 + kCtlFetchActive) / 4];
        const uint16_t totals[] = {1645u, 1641u, 1645u};
        for (const uint16_t total : totals) {
            VideoMode updated = m;
            updated.vtotal = total;
            updated.vNeg = total == 1641;
            if (total == 1641u) updated.htotal = static_cast<uint16_t>(updated.htotal - 16u);
            dpuMirrorDisable(mdp, hardware);
            dpuRetiming(mdp, updated, hardware);
            assert(mdp[(hardware.intfBase() + kIntfVPeriodF0) / 4] == updated.htotal / 2u * total);
            assert(mdp[(hardware.intfBase() + kIntfHsync) / 4] >> 16 == updated.htotal / 2u);
            assert(mdp[(hardware.intfBase() + kIntfDispHctl) / 4] == dpuIntfRegsFor(updated, true).dispHctl);
            assert(mdp[(hardware.intfBase() + kIntfTimingEn) / 4] == 1u);
            assert(mdp[(kMdpCtl1 + kCtlIntfFlush) / 4] == hardware.intfMask());
            assert(mdp[(kMdpCtl1 + kCtlPeriphFlush) / 4] == hardware.intfMask());
            assert(mdp[(kMdpCtl1 + kCtlFetchActive) / 4] == originalFetch);
            assert(mdp[(kMdpCtl0 + kCtlFlush) / 4] == originalFlush);
            assert(mdp[(kMdpVig2 + 0x14) / 4] == 0x22000000u && mdp[(kMdpVig3 + 0x14) / 4] == 0x22000000u);
        }
    }
    dpuExternalCursorLayer(mdp, independent, false);
    assert(!(mdp[(kMdpCtl1 + kCtlFetchActive) / 4] & 2u));
    assert(mdp[(kMdpCtl0 + kCtlFetchActive) / 4] & 1u);
    dpuMirrorDisable(mdp);
    dpuMirrorDetach(mdp, dual);

    char buf[6144];
    const size_t n = dpuPipelineDump(mdp, vbif, true, buf, sizeof(buf));
    assert(n > 200 && n < sizeof(buf) && strstr(buf, "intf0:") && strstr(buf, "vbif:"));
    const uint32_t bases[] = {0x34000u, 0x38000u, 0x3a000u, 0x39000u};
    const uint32_t masks[] = {1, 16, 64};
    const char *labels[] = {"intf0:", "intf4:", "intf6:"};
    for (uint32_t index = 0; index < kPortCount; ++index) {
        const auto &hw = kDpPorts[index];
        assert(hw.intfBase() == bases[index] && hw.underrun == (1u << (24u - index * 4u)));
        for (uint32_t base : bases) memset(mdp + base / 4, 0x5a, 0x280);
        const uint32_t options = dual | kMirOptPeriphFlush;
        dpuMirrorEnable(mdp, vbif, m, options, rep, hw);
        assert(mdp[(kMdpCtl1 + kCtlIntfActive) / 4] == masks[index]);
        assert(mdp[(kMdpCtl1 + kCtlIntfFlush) / 4] == masks[index]);
        assert(mdp[(kMdpCtl1 + kCtlPeriphFlush) / 4] == masks[index]);
        assert(mdp[(bases[index] + kIntfTimingEn) / 4] == 1);
        assert(mdp[(bases[index] + kIntfMux) / 4] == 0xf0002);
        dpuPipelineDump(mdp, vbif, true, buf, sizeof(buf), hw);
        assert(strstr(buf, labels[index]));
        dpuMirrorDisable(mdp, hw);
        dpuMirrorDetach(mdp, options, hw);
        assert(!mdp[(bases[index] + kIntfTimingEn) / 4] && !mdp[(kMdpCtl1 + kCtlIntfActive) / 4]);
        assert(mdp[(bases[index] + kIntfMux) / 4] == 0xf000f);
        assert(mdp[(kMdpCtl1 + kCtlIntfFlush) / 4] == masks[index]);
        for (uint32_t base : bases)
            if (base != bases[index])
                for (uint32_t offset = 0; offset < 0x280; offset += 4)
                    assert(mdp[(base + offset) / 4] == 0x5a5a5a5au);
    }
    for (const auto &port : kDpPorts) mdp[(port.intfBase() + kIntfMux) / 4] = 0xf000f;
    const uint32_t sequence[] = {2, 1, 2, 0, 1, 0};
    for (uint32_t index : sequence) {
        const auto &port = kDpPorts[index];
        dpuMirrorEnable(mdp, vbif, m, dual, rep, port);
        for (const auto &peer : kDpPorts)
            assert(mdp[(peer.intfBase() + kIntfMux) / 4] == (port.intf == peer.intf ? 0xf0002 : 0xf000f));
        dpuMirrorDisable(mdp, port);
        dpuMirrorDetach(mdp, dual, port);
    }
}

} // namespace

int main()
{
    using namespace x1e_typec_dp;
    assert(displayUsbBus(0) == 2 && displayUsbBus(1) == 3 && displayUsbBus(2) == 1 && !displayUsbBus(3));
    assert(displayUsbNeedsReset(0xe0206e1));
    assert(!displayUsbNeedsReset(0xe000e03));
    assert(!displayUsbNeedsReset(0xe0206e3));
    assert(!displayUsbNeedsReset(0xe0206e9));
    assert(!displayUsbNeedsReset(0xe0206f1));
    assert(!displayUsbNeedsReset(0xe0206e0));
    assert(!displayUsbNeedsReset(0xe1206e1));
    assert(displayUsbPolling(0xe0006e1) && !displayUsbNeedsReset(0xe0006e1));
    assert(!displayUsbEnabled(0xe0006e1) && !displayUsbEnabled(0xe0206e1));
    assert(!displayUsbEnabled(0xe000e0b) && !displayUsbEnabled(0xe100e03));
    assert(!displayUsbEnabled(0xe000e13) && !displayUsbEnabled(0xe000c03));
    assert(displayUsbEnabled(0xe000e03));
    testUcsi();
    testPs8830Encode();
    testEdidParser();
    testAuxHeaders();
    testAuxEdidMock();
    testPortRouting();
    testPhyAndLinkTrain();
    testVideoStreamMath();
    testDpuMirror();
    testFastMirror();
    testConnectorSelection();
    testGenericModes();
    testFastModes();
    testMdpClock();
    testPortArbitration();
    testGeniI2cMock();
    testClockAndGdscOffsets();
    testQmpComInitDp();
    printf("test_typec_dp: ALL_PASSED\n");
    return 0;
}
