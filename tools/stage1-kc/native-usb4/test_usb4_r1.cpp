/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_usb4_r1.cpp: R1 核心模块（TLMM / QMP / MCU 冷启动与下电 / NHI Ring 0 / 根枚举）宿主机单测。
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <vector>

#include "X1EUsb4McuRuntime.h"
#include "X1EUsb4NhiRuntime.h"
#include "X1EUsb4Root.h"
#include "X1EUsb4Registry.h"
#include "X1EUsb4Retimer.h"
#include "X1EUsb4Reservation.h"
#include "X1EUsb4XDomain.h"
#include "X1EUsb4Ip.h"
#include "X1EUsb4NhiDataRing.h"

using namespace x1e_usb4;

// Synthetic router identifier and RFC 5737 documentation addresses for all IP frames.
static constexpr uint64_t kTestRouterUid = 0x1122334455667700ULL;
static constexpr uint8_t kTestIpv4Endpoints[] = { 192, 0, 2, 1, 198, 51, 100, 2 };

// The fake hash callback supplies the digest expected by the loader for the in-memory test image.
static constexpr uint8_t kExpectedDigest[32] = {
    0xcd,0x4f,0x59,0x29,0xb5,0x1f,0x2d,0xbb,0x0b,0x58,0x36,0x93,0xff,0x8d,0x02,0x45,
    0x21,0xc8,0x7f,0x0d,0x2e,0x45,0xc7,0xad,0xc1,0x42,0xfe,0xd9,0x76,0x65,0x0b,0x99
};

struct FakeBus {
    std::map<uint32_t, uint32_t> gcc, tcsr, rtr, tlmm, phy, aux, nhi;
    void regPicture(uint32_t, const char *, bool) {}
    ControlDescriptor txD[kRing0Depth]{};
    ControlDescriptor rxD[kRing0Depth]{};
    uint8_t txB[kRing0Depth][kRing0BufSize]{};
    uint8_t rxB[kRing0Depth][kRing0BufSize]{};
    ControlDescriptor dataTxD[kRing1Depth]{};
    ControlDescriptor dataRxD[kRing1Depth]{};
    std::vector<uint8_t> dataTxB = std::vector<uint8_t>(size_t(kRing1Depth) * kRing1BufStride, 0u);
    std::vector<uint8_t> dataRxB = std::vector<uint8_t>(size_t(kRing1Depth) * kRing1BufStride, 0u);
    uint32_t dataRxCursor = 0;
    uint32_t rxCursor = 0;
    uint32_t delaySum = 0;
    bool auxMapped = true;
    bool phyReplicate = false;
    bool pcsTimeout = false;
    bool mcuReady = true;
    bool presetAck = true;
    bool injectUnsolicited = false;
    bool coldX1e = false;
    bool nhiAccessible = true;
    bool sawSysMuxNonZeroAtCollapse = false;
    bool sawTunnelBcrAssertedAtGdscOn = false;
    bool usb30Off = false;
    bool failRails = false;
    bool sawRailsVote = false;
    bool sawUsb3PhyPrimPulse = false;
    bool sawDp0PhyPrimPulse = false;
    bool sawUsb3PcsReset = false;
    bool gpllLockOnVote = false;
    uint32_t usb3PhyPrimWrites = 0;
    uint32_t dp0PhyPrimWrites = 0;
    uint32_t sharedOff = 0x4000u;

    FakeBus(uint32_t port = 0u)
    {
        const auto &hw = kPorts[port];
        const auto *cfg = portRuntimeCfg(port);
        assert(cfg != nullptr);
        gcc[hw.pcieTunnelBcr] = 1u;
        gcc[hw.gccBase + kOffGdscr] = kGdscSwCollapse;
        gcc[hw.gccBase + kOffCfgGdscr] = 0u;
        gcc[cfg->usb30Gdscr] = kGdscPwrOn;
        gcc[cfg->phyGdscr] = kGdscPwrOn;
        rtr[kRouterNhiHostCaps] = 3u;
        rtr[kRouterSb1200c] = (1u << 31);
        nhi[kNhiCaps] = 3u;
    }

    uint32_t gccRd(uint32_t off) const { auto it = gcc.find(off); return it == gcc.end() ? 0u : it->second; }
    void gccWr(uint32_t off, uint32_t v)
    {
        for (uint32_t p : { 0u, 1u, 2u }) {
            const auto &hw = kPorts[p];
            const auto *cfg = portRuntimeCfg(p);
            if (off == hw.gccBase + kOffGdscr) {
                if (!(v & kGdscSwCollapse)) {
                    if (gccRd(hw.pcieTunnelBcr) & kBcrAssert) sawTunnelBcrAssertedAtGdscOn = true;
                    gcc[off] = kGdscPwrOn;
                    gcc[hw.gccBase + kOffCfgGdscr] = kCfgGdscPwrUpComplete;
                    return;
                } else {
                    if ((gccRd(hw.gccBase + kOffPhySysMux) & kPhyMuxMask) != kSysMuxInternal)
                        sawSysMuxNonZeroAtCollapse = true;
                    gcc[off] = kGdscSwCollapse;
                    gcc[hw.gccBase + kOffCfgGdscr] = 0u;
                    return;
                }
            }
            if (off == cfg->usb30Gdscr && usb30Off) return;
            if (off == hw.gccBase + kOffMasterCmdRcgr || off == hw.gccBase + kOffTmuCmdRcgr ||
                off == hw.gccBase + kOffSbIfCmdRcgr || off == cfg->usb3AuxCmdRcgr) {
                gcc[off] = v & ~kRcgrUpdate;
                return;
            }
            if (off == hw.gccBase + kOffCfgAhbCbcr || off == hw.gccBase + kOffSysCbcr ||
                off == hw.gccBase + kOffMasterCbcr || off == hw.gccBase + kOffAggreAxiCbcr ||
                off == hw.gccBase + kOffTmuCbcr || off == hw.gccBase + kOffSbIfCbcr ||
                off == cfg->usb3AuxCbcr || off == cfg->usb3ComAuxCbcr) {
                gcc[off] = (v & kCbcrEnable) ? (v & ~kCbcrClkOff) : (v | kCbcrClkOff);
                return;
            }
        }
        if (off == kGccGpllVoteOff && gpllLockOnVote) {
            if (v & kGpll8VoteBit) gcc[0x00008000u] = (1u << 31);
            if (v & kGpll7VoteBit) gcc[0x00007000u] = (1u << 31);
        }
        if (off == kGccAggreUsbNocAxiCbcr || off == kGccAggreNocUsbSouthAxiCbcr) {
            gcc[off] = (v & kCbcrEnable) ? (v & ~kCbcrClkOff) : (v | kCbcrClkOff);
            return;
        }
        if (off == kUsb3PhyPrimBcr) {
            if (v & kBcrAssert) sawUsb3PhyPrimPulse = true;
            ++usb3PhyPrimWrites;
        }
        if (off == kDp0PhyBcrPort0) {
            if (v & kBcrAssert) sawDp0PhyPrimPulse = true;
            ++dp0PhyPrimWrites;
        }
        gcc[off] = v;
    }

    uint32_t tcsrRd(uint32_t off) const { auto it = tcsr.find(off); return it == tcsr.end() ? 0u : it->second; }
    void tcsrWr(uint32_t off, uint32_t v) { tcsr[off] = v; }

    uint32_t rtrRd(uint32_t off) const { auto it = rtr.find(off); return it == rtr.end() ? 0u : it->second; }
    void rtrWr(uint32_t off, uint32_t v)
    {
        rtr[off] = v;
        if (off == kRouterMcuCtrl) {
            if ((v & kMcuRunBit) && mcuReady) {
                rtr[kRouterMcuStatus] = kMcuReadyBit;
                rtr[kRouterMcuShared] = sharedOff;
            } else if (!(v & kMcuRunBit)) {
                rtr[kRouterMcuStatus] = 0u;
            }
        }
        if (off == kRouterMcuCommand && v != 0u && presetAck) {
            rtr[off] = 0u;
        }
    }

    uint32_t tlmmRd(uint32_t off) const { auto it = tlmm.find(off); return it == tlmm.end() ? 0u : it->second; }
    void tlmmWr(uint32_t off, uint32_t v) { tlmm[off] = v; }

    uint32_t phyRd(uint32_t off) const
    {
        if (off == kQmpUsb4PcsOff + kPcsStatus1)
            return pcsTimeout ? kPcsPhyStatusBit : 0u;
        auto it = phy.find(off);
        uint32_t v = it == phy.end() ? 0u : it->second;
        if (phyReplicate && (off == kQmpRxaOff + kRxEqOff || off == kQmpRxbOff + kRxEqOff))
            return (v & 0xFFu) * 0x01010101u;
        return v;
    }
    void phyWr(uint32_t off, uint32_t v)
    {
        assert((v & ~0xFFu) == 0u); // 严禁带入字节复制的高 24 位脏数据
        if (off == kQmpUsb3PcsOff + kPcsSwReset && (v & kComSwResetBit))
            sawUsb3PcsReset = true;
        phy[off] = v;
    }

    uint32_t votePhyRails()
    {
        sawRailsVote = true;
        return failRails ? 0x1u : 0x7u;
    }

    uint32_t auxRd(uint32_t off) const
    {
        auto it = aux.find(off);
        uint32_t v = it == aux.end() ? 0u : it->second;
        if (phyReplicate && off == kAuxCfg1Off) return (v & 0xFFu) * 0x01010101u;
        return v;
    }
    void auxWr(uint32_t off, uint32_t v) { aux[off] = v; }
    bool hasAux() const { return auxMapped; }

    // NHI Ring 0 loopback (模拟 Host Router 返回 CS0..8 和 Adapter CS0..5)
    uint32_t nhiRd(uint32_t off) const
    {
        assert(nhiAccessible);
        if (off == kNhiTxRingBase + kRing1Index * 0x10u + 0x8u && txCiAdvanceOnPoll > 0u) {
            txCiPollCount++;
            if (txCiPollCount >= txCiAdvanceOnPoll) {
                txCiAdvanceOnPoll = 0u;
                return txCiTargetVal;
            }
        }
        auto it = nhi.find(off);
        return it == nhi.end() ? 0u : it->second;
    }
    void nhiWr(uint32_t off, uint32_t v)
    {
        assert(nhiAccessible);
        nhi[off] = v;
        if (off == kNhiTxRingBase + 0x8u) {
            const uint32_t pi = (v >> 16) & 0xFFFFu;
            const uint32_t tIdx = (pi + kRing0Depth - 1u) % kRing0Depth;
            const uint8_t pdf = txD[tIdx].pdf();
            if (pdf == 1u) respondRead(txB[tIdx]);
            else if (pdf == 2u) respondWrite(txB[tIdx]);
        } else if (off == kNhiTxRingBase + kRing1Index * 0x10u + 0x8u) {
            txDoorbellCnt++;
        }
    }

    void respondWrite(const uint8_t *req)
    {
        uint8_t resp[16] = {};
        writeBE(resp + 0, 0x80000000u | readBE(req + 0));
        writeBE(resp + 4, readBE(req + 4));
        writeBE(resp + 8, readBE(req + 8));
        writeBE(resp + 12, crc32c(resp, 12));
        pushRx(2u, resp, 16u);
    }

    void pushRx(uint8_t pdf, const uint8_t *bytes, uint16_t len)
    {
        const uint32_t s = rxCursor;
        rxCursor = (rxCursor + 1u) % kRing0Depth;
        memcpy(rxB[s], bytes, len);
        rxD[s].bytes[8] = uint8_t(len & 0xFFu);
        rxD[s].bytes[9] = uint8_t((pdf << 4) | ((len >> 8) & 0x0Fu));
        rxD[s].bytes[10] = 0x20u | pdf; // DONE
    }

    void respondRead(const uint8_t *req)
    {
        if (injectUnsolicited) {
            injectUnsolicited = false;
            uint8_t hpe[16] = {};
            writeBE(hpe + 0, 0x80000000u);
            writeBE(hpe + 12, crc32c(hpe, 12));
            pushRx(5u, hpe, 16u); // Hotplug event
        }
        const uint32_t rHi = readBE(req + 0);
        const uint32_t rLo = readBE(req + 4);
        const uint32_t attr = readBE(req + 8);
        const uint16_t offset = uint16_t(attr & 0x1FFFu);
        const uint8_t words = uint8_t((attr >> 13) & 0x3Fu);
        const uint8_t adapter = uint8_t((attr >> 19) & 0x3Fu);
        const Space sp = Space((attr >> 25) & 3u);

        uint32_t data[16] = {};
        if (sp == Space::Router && offset == 0 && words == 9) {
            if (coldX1e) {
                data[0] = 0x093805c6u;
                data[1] = 0x0101c11cu; // rev=1, maxAdp=7, upstream=1
                data[2] = 0x00000000u;
                data[3] = 0x00000000u; // 冷态 bit31=0
                data[4] = 0x2000000au; // USB4 v1
                data[5] = 0x00000000u;
                data[6] = 0x01000000u; // router ready
            } else {
                data[0] = (0x0938u << 16) | 0x05C6u; // VID=0x05C6, DID=0x0938
                data[1] = (1u << 24) | (3u << 14) | (3u << 8); // rev=1, maxAdp=3, upstream=3
                data[2] = 0u;
                data[3] = 0x80000000u;
                data[4] = 0x20000000u; // USB4 v1
                data[6] = (1u << 24);  // router ready
            }
            data[7] = uint32_t(kTestRouterUid >> 32);
            data[8] = uint32_t(kTestRouterUid);
        } else if (sp == Space::Adapter && offset == 0 && words == 6) {
            if (coldX1e) {
                static constexpr uint32_t kTypes[8] = {0, 2u, 1u, 1u, 0u, 0x100101u, 0x0E0101u, 0x200101u};
                data[1] = (adapter == 2 || adapter == 3) ? 9u : 0u;
                data[2] = (adapter <= 7) ? kTypes[adapter] : 0u;
                data[3] = 0u; // 测试协议适配器不依赖 a[3][25:20]
                data[4] = 0u;
                data[5] = (15u << 11) | 15u;
            } else {
                data[1] = (adapter <= 2) ? 9u : 0u;
                data[2] = (adapter <= 2) ? 1u : 2u; // 1=Lane, 2=HostIF
                data[3] = uint32_t(adapter) << 20;
                data[4] = 0u;
                data[5] = (15u << 11) | 15u;
            }
        } else if (sp == Space::Adapter && offset == 9 && words >= 1 && coldX1e) {
            data[0] = (3u << 8) | 0x13u; // 模拟实机 firstCapability 指向 cap id=3，next=0x13
        } else if (sp == Space::Adapter && offset == 0x13u && words >= 1 && coldX1e) {
            data[0] = (1u << 8) | 0xFFu | (2u << 16) | (2u << 20); // 真正的 Lane cap id=1 @ 0x13
            data[1] = (7u << 26) | (2u << 16) | (2u << 20);
        } else if (sp == Space::Adapter && offset == 9 && words >= 1) {
            data[0] = (1u << 8) | 0xFFu | (2u << 16) | (2u << 20); // cap id=1, Gen3, x2
            data[1] = ((coldX1e ? 0u : 7u) << 26) | (2u << 16) | (2u << 20);
        }

        uint8_t resp[256] = {};
        writeBE(resp + 0, 0x80000000u | rHi);
        writeBE(resp + 4, rLo);
        writeBE(resp + 8, attr);
        for (uint8_t i = 0; i < words; ++i) writeBE(resp + 12 + 4 * i, data[i]);
        const uint16_t len = uint16_t(16u + 4u * words);
        writeBE(resp + len - 4u, crc32c(resp, len - 4u));
        pushRx(1u, resp, len);
    }

    ControlDescriptor *txDesc(uint32_t i) { return &txD[i]; }
    ControlDescriptor *rxDesc(uint32_t i) { return &rxD[i]; }
    uint8_t *txBuf(uint32_t i) { return txB[i]; }
    uint8_t *rxBuf(uint32_t i) { return rxB[i]; }
    uint64_t txBufIova(uint32_t i) const { return 0x10002000ULL + i * kRing0BufSize; }
    uint64_t rxBufIova(uint32_t i) const { return 0x10003000ULL + i * kRing0BufSize; }
    uint64_t txRingIova() const { return 0x10000000ULL; }
    uint64_t rxRingIova() const { return 0x10001000ULL; }
    ControlDescriptor *dataTxDesc(uint32_t i) { return &dataTxD[i]; }
    ControlDescriptor *dataRxDesc(uint32_t i) { return &dataRxD[i]; }
    uint8_t *dataTxBuf(uint32_t i) { return dataTxB.data() + size_t(i) * kRing1BufStride; }
    uint8_t *dataRxBuf(uint32_t i) { return dataRxB.data() + size_t(i) * kRing1BufStride; }
    uint64_t dataTxBufIova(uint32_t i) const { return 0x10102000ULL + i * kRing1BufStride; }
    uint64_t dataRxBufIova(uint32_t i) const { return 0x10102000ULL + uint64_t(kRing1Depth) * kRing1BufStride + i * kRing1BufStride; }
    uint64_t dataTxRingIova() const { return 0x10100000ULL; }
    uint64_t dataRxRingIova() const { return 0x10101000ULL; }
    void pushDataRx(uint8_t sof, uint8_t eof, const uint8_t *bytes, uint16_t len)
    {
        const uint32_t s = dataRxCursor;
        dataRxCursor = (dataRxCursor + 1u) % kRing1Depth;
        memcpy(dataRxBuf(s), bytes, len);
        dataRxD[s].bytes[8] = uint8_t(len & 0xFFu);
        dataRxD[s].bytes[9] = uint8_t(((eof & 0x0Fu) << 4) | ((len >> 8) & 0x0Fu));
        dataRxD[s].bytes[10] = uint8_t(0x20u | (sof & 0x0Fu));
    }
    uint32_t cleanNoBarrierCnt = 0;
    uint32_t invNoBarrierCnt = 0;
    uint32_t barrierCnt = 0;
    uint32_t txDoorbellCnt = 0;
    mutable uint32_t txCiPollCount = 0;
    mutable uint32_t txCiAdvanceOnPoll = 0;
    uint32_t txCiTargetVal = 0;
    void cleanCache(const void *, size_t) {}
    void invCache(const void *, size_t) {}
    void cleanCacheNoBarrier(const void *, size_t) { cleanNoBarrierCnt++; }
    void invCacheNoBarrier(const void *, size_t) { invNoBarrierCnt++; }
    void dmaBarrier() { barrierCnt++; }
    void udelay(uint32_t us) { delaySum += us; }
};

static std::vector<uint8_t> makeSyntheticFw()
{
    std::vector<uint8_t> fw(40816u, 0xA5u);
    auto put32 = [&](size_t o, uint32_t v) {
        fw[o] = v; fw[o+1] = v>>8; fw[o+2] = v>>16; fw[o+3] = v>>24;
    };
    put32(0, 0); put32(4, 7840);
    put32(31368, 0x8000); put32(31372, 2360);
    return fw;
}

static void fakeHash(const uint8_t *, size_t, uint8_t *out)
{
    memcpy(out, kExpectedDigest, 32);
}

int main()
{
    // 1. TLMM 三口侧带引脚测试与越界保护
    {
        FakeBus b;
        applySidebandPin(b, 3u, SbPinStep::RxActive);
        assert(b.tlmm.empty());
        applySidebandPin(b, 1u, SbPinStep::RxActive);
        assert((b.tlmmRd(172u * 0x1000u) & (kTlmmFuncMask | kTlmmPullMask | kTlmmOeBit)) == (1u << kTlmmFuncShift));
        applySidebandPin(b, 0u, SbPinStep::RxPrepare);
        assert((b.tlmmRd(163u * 0x1000u) & (kTlmmFuncMask | kTlmmPullMask | kTlmmOeBit)) == kTlmmPullDown);
        applySidebandPin(b, 0u, SbPinStep::RxActive);
        assert((b.tlmmRd(163u * 0x1000u) & (kTlmmFuncMask | kTlmmPullMask | kTlmmOeBit)) == (1u << kTlmmFuncShift));
        applySidebandPin(b, 2u, SbPinStep::TxaActive);
        assert((b.tlmmRd(182u * 0x1000u) & (kTlmmFuncMask | kTlmmPullMask | kTlmmDrvMask)) ==
               ((1u << kTlmmFuncShift) | kTlmmPullUp | (kTlmmDrv10mA << kTlmmDrvShift)));
        puts("[PASS] TLMM sideband pin mux (Port 0/1/2) & bounds guard");
    }

    // 2. QMP prepare / powerOn（含字节复制回读、8-bit 洁净写回、usb3_pcs 保持复位与超时）
    {
        FakeBus b;
        b.phyReplicate = true;
        b.phy[kQmpComOff + kComPowerDownCtrl] = 0x01010101u;
        b.phy[kQmpComOff + kComResetOvrdCtrl] = 0x3F3F3F3Fu;
        b.phy[kQmpUsb4PcsOff + kPcsStartCtrl] = 0x01010101u;
        uint32_t mode = 0, clamp = 0;
        QmpPowerDiag diag{};
        assert(qmpUsb4Prepare(b, mode, clamp) == 0);
        assert(clamp & kClampEnBit);
        assert(kPcsPowerDownCtrl == 0x040u);
        assert(qmpUsb4PowerOn(b, 0x6Fu, false, false, diag) == 0);
        assert((b.phyRd(kQmpUsb4PcsOff + 0x040u) & kComSwPwrdnBit) == kComSwPwrdnBit);
        assert(b.sawUsb3PcsReset);
        assert((b.phyRd(kQmpUsb3PcsOff + kPcsSwReset) & kComSwResetBit) == kComSwResetBit);
        assert((b.phyRd(kQmpUsb4PcsOff + kPcsSwReset) & kComSwResetBit) == 0u);
        assert((b.phyRd(kQmpRxaOff + kRxEqOff) & 0xFFu) == 0x6Fu);
        assert((b.phyRd(kQmpRxbOff + kRxEqOff) & 0xFFu) == 0x6Fu);
        assert((b.phyRd(kQmpUsb4SerdesOff + 0x0ccu) & 0xFFu) == 0x62u);
        assert(qmpUsb4PowerOn(b, 0x6Fu, true, true, diag) == 0);
        assert((b.phyRd(kQmpUsb4SerdesOff + 0x0ccu) & 0xFFu) == 0x15u);
        qmpUsb4PowerOff(b);
        assert((b.phyRd(kQmpUsb4PcsOff + 0x040u) & kComSwPwrdnBit) == 0u);
        b.pcsTimeout = true;
        assert(qmpUsb4PowerOn(b, 0x6Fu, false, false, diag) == -30);
        puts("[PASS] QMP V6_N4 USB4/TBT3 tables, RX EQ replication, usb3_pcs reset & timeout");
    }

    // 3. MCU 冷启动 + 安全下电 + 红线断言 + 失败路径
    {
        auto fw = makeSyntheticFw();
        FakeBus b;
        R1BootState st{};
        assert(r1ColdStartPort0(b, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st) == 0);
        assert(b.sawRailsVote && st.rpmhVoteMask == 0x7u);
        assert(st.mcuRunning && st.presetAcked && st.sharedOff == 0x4000u);
        assert((b.gccRd(kUsb3PrimPhyAuxCbcr) & kCbcrEnable) == kCbcrEnable);
        assert((b.gccRd(kUsb3PrimPhyComAuxCbcr) & kCbcrEnable) == kCbcrEnable);
        assert((b.gccRd(kUsb3PrimPhyPipeCbcr) & kCbcrEnable) == kCbcrEnable);
        assert(b.sawUsb3PhyPrimPulse && b.sawDp0PhyPrimPulse);
        assert(b.usb3PhyPrimWrites >= 2u && b.dp0PhyPrimWrites >= 4u);
        assert((b.gccRd(kUsb3PhyPrimBcr) & kBcrAssert) == 0u);
        assert((b.gccRd(kDp0PhyBcrPort0) & kBcrAssert) == 0u);
        assert(b.sawUsb3PcsReset);
        assert((b.phyRd(kQmpUsb3PcsOff + kPcsSwReset) & kComSwResetBit) == kComSwResetBit);
        assert((b.phyRd(kQmpUsb4PcsOff + kPcsSwReset) & kComSwResetBit) == 0u);
        assert(!b.sawTunnelBcrAssertedAtGdscOn);
        assert((b.tcsrRd(kTcsrRouteOff) & 1u) == 1u);
        r1PowerOffPort0(b, st);
        assert(!st.powered && !st.mcuRunning && !b.sawSysMuxNonZeroAtCollapse);
        assert((b.gccRd(kUsb3PrimPhyAuxCbcr) & kCbcrEnable) == kCbcrEnable);
        assert((b.gccRd(kUsb3PhyPrimBcr) & kBcrAssert) == 0u);
        assert((b.gccRd(kDp0PhyBcrPort0) & kBcrAssert) == 0u);
        assert((b.tcsrRd(kTcsrRouteOff) & 1u) == 0u);

        // USB30 掉电拒绝碰 QMP
        FakeBus b2;
        b2.gcc[0x39004u] = 0u;
        R1BootState st2{};
        assert(r1ColdStartPort0(b2, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st2) == -29);

        // RPMh 投票失败拒绝碰 QMP
        FakeBus b2r;
        b2r.failRails = true;
        R1BootState st2r{};
        assert(r1ColdStartPort0(b2r, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st2r) == -28);

        // MCU READY 超时
        FakeBus b3;
        b3.mcuReady = false;
        R1BootState st3{};
        assert(r1ColdStartPort0(b3, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st3) == -90);
        assert(!(b3.rtrRd(kRouterMcuCtrl) & kMcuRunBit));
        puts("[PASS] R1 cold-start 42-step sequence, power-off redlines & failure paths");
    }

    // 4. NHI Ring 0 环回、跳过 unsolicited 包、根枚举与属性字典
    {
        FakeBus b;
        NhiControlChannel<FakeBus> ch(b);
        assert(ch.start() == 0);
        b.injectUnsolicited = true;
        IdleTree tree{};
        auto rd = [&](const ConfigRead &r, uint32_t *out) { return ch.readConfig(r, out, 10000u); };
        assert(captureIdleTree(rd, tree));
        assert(tree.root.vendor == 0x05C6u && tree.root.device == 0x0938u && tree.root.maxAdapter == 3u);
        assert(ch.stats().rxUnhandled == 1u);
        int props = 0;
        assert(fillRootProperties(tree, 0u, [&](const char *, uint64_t, unsigned) { props++; return true; }));
        assert(props == 8);
        ch.stop();
        assert(!ch.isStarted());

        // 模拟冷态路由器 CS0..8，CS3=0、maxAdp=7、up=1、槽位 4 保留。
        FakeBus bc;
        bc.coldX1e = true;
        NhiControlChannel<FakeBus> chc(bc);
        assert(chc.start() == 0);
        IdleTree tc{};
        auto rdc = [&](const ConfigRead &r, uint32_t *out) { return chc.readConfig(r, out, 10000u); };
        assert(captureIdleTree(rdc, tc));
        assert(tc.root.vendor == 0x05C6u && tc.root.device == 0x0938u);
        assert(tc.root.maxAdapter == 7u && tc.root.upstream == 1u);
        assert(tc.root.adapters[4].type == 0u && tc.root.adapters[1].type == 2u);
        assert(tc.lanes[2].capOff == 0x13u && tc.lanes[3].capOff == 0x13u);
        assert(((tc.lanes[2].cs0 >> 8) & 0xFFu) == 1u);
        int lprops = 0;
        assert(fillRootProperties(tc, 2u, [&](const char *, uint64_t, unsigned) { lprops++; return true; }));
        assert(lprops == 10);
        bc.nhiAccessible = false;
        chc.stop(false);
        assert(!chc.isStarted());
        puts("[PASS] NHI Ring 0 loopback, unsolicited skip, coldX1e CS3=0, captureIdleTree & panel props");
    }

    // 5. R2: 全三口 (Port 0/1/2) 放行与越界拒绝、二次冷启动回归、MCU Connect/Disconnect、PDF=2 写、drainEvents、PS8830
    {
        // 全三口隔离掩码与越界拒绝
        assert(isBusReservedForUsb4(1u, 2u) && !isBusReservedForUsb4(1u, 1u) && !isBusReservedForUsb4(1u, 3u));
        assert(isBusReservedForUsb4(2u, 3u) && !isBusReservedForUsb4(2u, 1u) && !isBusReservedForUsb4(2u, 2u));
        assert(isBusReservedForUsb4(4u, 1u) && !isBusReservedForUsb4(4u, 2u) && !isBusReservedForUsb4(4u, 3u));
        assert(isBusReservedForUsb4(5u, 1u) && isBusReservedForUsb4(5u, 2u) && !isBusReservedForUsb4(5u, 3u));
        assert(isBusReservedForUsb4(7u, 1u) && isBusReservedForUsb4(7u, 2u) && isBusReservedForUsb4(7u, 3u));
        assert(!isBusReservedForUsb4(8u, 1u) && !isBusReservedForUsb4(0x9u, 2u));
        assert(portRuntimeCfg(0u) != nullptr && portRuntimeCfg(1u) != nullptr && portRuntimeCfg(2u) != nullptr);
        assert(portRuntimeCfg(3u) == nullptr);

        // 校验 MCU 邮箱与 IRQ 寄存器偏移（0x2200C vs 0x2201C）
        static_assert(kRouterMcuCommand == 0x2200Cu, "MCU mailbox must be control_offset + 0x0C");
        static_assert(kRouterMcuIrqAck == 0x22018u, "MCU IRQ ack must be 0x22018");
        static_assert(kRouterMcuIrqEnable == 0x2201Cu, "MCU IRQ enable must be 0x2201C");

        // R1 二次冷启动回归（下电后清零 0x2200C/0x22010/0x2201C，可无限次冷启动）
        auto fw = makeSyntheticFw();
        FakeBus b0(0u);
        R1BootState st0{};
        assert(r1ColdStartPort(b0, 0u, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st0) == 0);
        b0.rtrWr(kRouterMcuIrqEnable, 1u);
        r1PowerOffPort(b0, 0u, st0);
        assert(b0.rtrRd(kRouterMcuShared) == 0u && b0.rtrRd(kRouterMcuCommand) == 0u &&
               b0.rtrRd(kRouterMcuIrqEnable) == 0u);
        // owner-check 必须拦截脏 0x2201C
        b0.rtrWr(kRouterMcuIrqEnable, 1u);
        assert(r1ColdStartPort(b0, 0u, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st0) == -25);
        b0.rtrWr(kRouterMcuIrqEnable, 0u);
        assert(r1ColdStartPort(b0, 0u, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st0) == 0);

        // Port 2 冷启动 + 不碰 Port 0 AUX + TCSR_USB4_2_CLKREF_EN + TCSR_ROUTE BIT(2) + GPIO 181/182/183 + RX EQ 0x6c + Connect/Disconnect
        assert(kPortCfg2.auxPhys == 0ULL);
        FakeBus b2(2u);
        b2.auxMapped = false;
        R1BootState st2{};
        assert(r1ColdStartPort(b2, 2u, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st2) == 0);
        assert(!st2.phyTbt3 && (b2.phyRd(kQmpUsb4SerdesOff + 0x0ccu) & 0xFFu) == 0x62u);
        assert((b2.tcsrRd(kTcsrUsb4_2ClkrefEn) & 1u) == 1u);
        assert((b2.tcsrRd(kTcsrRouteOff) & (1u << 2)) != 0u);
        assert((b2.tlmmRd(181u * 0x1000u) & kTlmmFuncMask) == (1u << kTlmmFuncShift));
        assert((b2.phyRd(kQmpRxaOff + kRxEqOff) & 0xFFu) == 0x6Cu);
        assert(r1McuConnect(b2, 0u, true, false, st2) == 0 && st2.connected);
        assert(st2.connectCmd == (1u | (1u << 8) | (1u << 10) | (1u << 13)));
        assert(r1McuDisconnect(b2, st2) == 0 && !st2.connected);
        r1PowerOffPort(b2, 2u, st2);
        assert(b2.rtrRd(kRouterMcuShared) == 0u);

        // The same port again for a Thunderbolt 3 device: only the PHY values differ.
        assert(r1ColdStartPort(b2, 2u, fw.data(), fw.size(), fakeHash, 0x12345678u, true, st2, 0u, true) == 0);
        assert(st2.phyTbt3 && (b2.phyRd(kQmpUsb4SerdesOff + 0x0ccu) & 0xFFu) == 0x15u &&
               (b2.phyRd(kQmpUsb4SerdesOff + 0x140u) & 0xFFu) == 0x54u);
        r1PowerOffPort(b2, 2u, st2);

        // Port 1 冷启动（QMP=0xFDA000, I2C=0xB9C000, TCSR_USB4_1_CLKREF_EN, ROUTE BIT(1), GPIO 172/173/174, RX EQ 0x6F, SID 0x1480, ldod2）
        assert(kPortCfg1.qmpPhys == 0x00FDA000ULL && kPortCfg1.i2cPhys == 0x00B9C000ULL &&
               kPortCfg1.smmuSid == 0x1480u && kPortCfg1.auxPhys == 0ULL);
        assert(kPortCfg1.vddaPhyRail[0] == 'l' && kPortCfg1.vddaPhyRail[3] == 'd' && kPortCfg1.vddaPhyRail[4] == '2');
        FakeBus b1(1u);
        b1.auxMapped = false;
        R1BootState st1{};
        assert(r1ColdStartPort(b1, 1u, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st1) == 0);
        assert((b1.tcsrRd(kTcsrUsb4_1ClkrefEn) & 1u) == 1u);
        assert((b1.tcsrRd(kTcsrRouteOff) & (1u << 1)) != 0u);
        assert((b1.tlmmRd(172u * 0x1000u) & kTlmmFuncMask) == (1u << kTlmmFuncShift));
        assert((b1.tlmmRd(173u * 0x1000u) & kTlmmFuncMask) == (1u << kTlmmFuncShift));
        assert((b1.tlmmRd(174u * 0x1000u) & kTlmmFuncMask) == (1u << kTlmmFuncShift));
        assert((b1.phyRd(kQmpRxaOff + kRxEqOff) & 0xFFu) == 0x6Fu);
        assert(r1McuConnect(b1, 1u, false, false, st1) == 0 && st1.connected);
        r1PowerOffPort(b1, 1u, st1);
        assert(b1.rtrRd(kRouterMcuShared) == 0u);

        // NHI writeConfig (PDF=2) 与 drainEvents (PDF=6 XDomain Req) + IMC1/ISC1 屏蔽确认验证
        FakeBus bn(2u);
        NhiControlChannel<FakeBus> ch(bn);
        assert(ch.start() == 0);
        assert(bn.nhiRd(kNhiIrqMask) == 0xFFFFFFFFu && bn.nhiRd(kNhiIrqMask1) == 0xFFFFFFFFu);
        assert(bn.nhiRd(kNhiIrqAck) == 0xFFFFFFFFu && bn.nhiRd(kNhiIrqAck1) == 0xFFFFFFFFu);
        bn.nhiWr(kNhiIrqMask1, 0u);
        bn.nhiWr(kNhiIrqAck1, 0u);
        const uint32_t cs3 = 0x80000000u;
        assert(ch.writeConfig(0ULL, Space::Router, 0u, 3u, &cs3, 1u, 10000u));
        uint8_t xdr[16] = {};
        writeBE(xdr + 0, 0x11223344u);
        writeBE(xdr + 4, 0x55667788u);
        bn.pushRx(6u, xdr, 16u);
        RxPacket ev[4]{};
        assert(ch.drainEvents(ev, 4u, 0u) == 1u && ev[0].pdf == 6u);
        assert(ch.stats().rxXdomainReq == 1u && ch.stats().lastEventWords[0] == 0x11223344u);
        ch.stop();
        assert(bn.nhiRd(kNhiIrqMask1) == 0xFFFFFFFFu && bn.nhiRd(kNhiIrqAck1) == 0xFFFFFFFFu);

        // GPLL7/GPLL8 主动投票锁定 (master=0x203 350MHz, tmu=0x207 250MHz) vs 未锁安全回退 (0)
        FakeBus bgLock(2u);
        bgLock.gpllLockOnVote = true;
        R1BootState stLock{};
        assert(r1ColdStartPort(bgLock, 2u, fw.data(), fw.size(), fakeHash, 0x12345678u, false, stLock) == 0);
        assert(stLock.masterCfg == ((2u << 8) | 3u) && stLock.tmuCfg == ((2u << 8) | 7u));
        assert(stLock.gpllDiag == 0x00030000u);
        assert((bgLock.gccRd(kGccAggreNocUsbSouthAxiCbcr) & (kCbcrEnable | kCbcrClkOff)) == kCbcrEnable);
        assert((bgLock.gccRd(kGccAggreUsbNocAxiCbcr) & (kCbcrEnable | kCbcrClkOff)) == kCbcrEnable);

        FakeBus bgFallback(2u);
        bgFallback.gpllLockOnVote = false;
        R1BootState stFb{};
        assert(r1ColdStartPort(bgFallback, 2u, fw.data(), fw.size(), fakeHash, 0x12345678u, false, stFb) == 0);
        assert(stFb.masterCfg == kCfgRcgrBiTcxoDiv1 && stFb.tmuCfg == kCfgRcgrBiTcxoDiv1);
        assert(stFb.gpllDiag == 0u);

        // PS8830 GENI I2C mock
        struct MockI2c {
            uint8_t regs[3] = { 0x21u, 0x85u, 0x00u };
            uint8_t curIdx = 0u;
            uint32_t rxWord = 0u;
            uint32_t rxReady = 0u;
            std::vector<uint16_t> writes;
            std::vector<uint32_t> delays;
            uint32_t i2cRd(uint32_t off)
            {
                if (off == kGeniFwRevRoOff) return 3u << 8;
                if (off == kGeniMIrqStatusOff) return 1u;
                if (off == kGeniRxFifoStatOff) return rxReady;
                if (off == kGeniRxFifoOff) { rxReady = 0u; return rxWord; }
                return 0u;
            }
            void i2cWr(uint32_t off, uint32_t v)
            {
                if (off == kGeniTxFifoOff) {
                    if (pendingTxLen == 1u) {
                        curIdx = uint8_t(v & 0xFFu);
                    } else if (pendingTxLen == 2u) {
                        const uint8_t idx = uint8_t(v & 0xFFu);
                        const uint8_t val = uint8_t((v >> 8) & 0xFFu);
                        if (idx < 3u) regs[idx] = val;
                        writes.push_back(uint16_t((uint16_t(idx) << 8) | val));
                    }
                } else if (off == kGeniTxTransLenOff) {
                    pendingTxLen = v;
                } else if (off == kGeniMCmd0Off && ((v >> 27) == 2u)) {
                    rxWord = uint32_t(regs[0]) | (uint32_t(regs[1]) << 8) | (uint32_t(regs[2]) << 16);
                    rxReady = 1u;
                }
            }
            void udelay(uint32_t us) { lastDelayUs = us; delays.push_back(us); }
            uint32_t pendingTxLen = 0u;
            uint32_t lastDelayUs = 0u;
        } i2c;
        uint8_t bef[3]{}, tgt[3]{}, aft[3]{};
        assert(ps8830SwitchToUsb4(i2c, 1u, false, false, bef, tgt, aft) == 0);
        assert(bef[0] == 0x21u && tgt[0] == 0x03u && tgt[1] == 0x00u && tgt[2] == 0x80u);
        assert(aft[0] == tgt[0] && aft[1] == tgt[1] && aft[2] == tgt[2]);
        assert(i2c.lastDelayUs == 200000u);
        // 再次切换到相同模式应仅等待 30 ms，且不触发清零脉冲
        i2c.writes.clear();
        i2c.delays.clear();
        assert(ps8830SwitchToUsb4(i2c, 1u, false, false, bef, tgt, aft) == 0);
        assert(i2c.lastDelayUs == 30000u);
        assert(i2c.writes.size() == 3u);
        assert(i2c.writes[0] == 0x0100u && i2c.writes[1] == 0x0280u && i2c.writes[2] == 0x0003u);

        // 1. 跨模式翻极性 23.85.00 -> 01.00.80 必须先安全清零 (2->1->0, 50ms) 再按 1->2->0 写入并等 200ms
        i2c.regs[0] = 0x23u; i2c.regs[1] = 0x85u; i2c.regs[2] = 0x00u;
        i2c.writes.clear();
        i2c.delays.clear();
        assert(ps8830SwitchToUsb4(i2c, 0u, false, false, bef, tgt, aft) == 0);
        assert(bef[0] == 0x23u && bef[1] == 0x85u && bef[2] == 0x00u);
        assert(aft[0] == 0x01u && aft[1] == 0x00u && aft[2] == 0x80u);
        assert(i2c.writes.size() == 6u);
        assert(i2c.writes[0] == 0x0200u && i2c.writes[1] == 0x0100u && i2c.writes[2] == 0x0000u);
        assert(i2c.writes[3] == 0x0100u && i2c.writes[4] == 0x0280u && i2c.writes[5] == 0x0001u);
        assert(i2c.delays.size() == 2u && i2c.delays[0] == 50000u && i2c.delays[1] == 200000u);

        // 2. 同态但 forceReset=true 必须触发安全清零脉冲并等 200ms
        i2c.writes.clear();
        i2c.delays.clear();
        assert(ps8830SwitchToUsb4(i2c, 0u, false, false, bef, tgt, aft, true) == 0);
        assert(i2c.writes.size() == 6u);
        assert(i2c.writes[0] == 0x0200u && i2c.writes[1] == 0x0100u && i2c.writes[2] == 0x0000u);
        assert(i2c.writes[3] == 0x0100u && i2c.writes[4] == 0x0280u && i2c.writes[5] == 0x0001u);
        assert(i2c.delays.size() == 2u && i2c.delays[0] == 50000u && i2c.delays[1] == 200000u);

        // Thunderbolt 3 has its own bit in register 2. Changing between the two modes clears the retimer first, staying in one does not.
        for (const bool tbt3 : {true, true, false, true}) {
            const bool changes = i2c.regs[2] != (tbt3 ? 0x01u : 0x80u);
            i2c.writes.clear();
            i2c.delays.clear();
            assert(ps8830SwitchToUsb4(i2c, 1u, true, tbt3, bef, tgt, aft) == 0);
            assert(aft[0] == 0x07u && aft[1] == 0x00u && aft[2] == (tbt3 ? 0x01u : 0x80u));
            assert(i2c.writes.size() == (changes ? 6u : 3u) && i2c.lastDelayUs == (changes ? 200000u : 30000u));
        }
        assert(x1e_usb4::panIsTbt3(x1e_typec_dp::packPort(1, 4, 0, 0x8087, false)));
        assert(!x1e_usb4::panIsTbt3(x1e_typec_dp::packPort(1, 4, 0, 0xff00, false)));
        assert(!x1e_usb4::panIsTbt3(x1e_typec_dp::packPort(1, 1, 0, 0x8087, false)) && !x1e_usb4::panIsTbt3(0u));

        // 3. 独立调用 ps8830SetSafe 必须按 2->1->0 清零并等待指定 settleUs
        i2c.writes.clear();
        i2c.delays.clear();
        assert(ps8830SetSafe(i2c, 30000u) == 0);
        assert(i2c.regs[0] == 0u && i2c.regs[1] == 0u && i2c.regs[2] == 0u);
        assert(i2c.writes.size() == 3u);
        assert(i2c.writes[0] == 0x0200u && i2c.writes[1] == 0x0100u && i2c.writes[2] == 0x0000u);
        assert(i2c.delays.size() == 1u && i2c.delays[0] == 30000u);
        // 核验 usb4-gen3-r 等待窗口为 3000ms
        {
            LinkNegotiationStep plan[5]{};
            assert(buildNegotiationPlan(0xFF00u, true, plan) == 5u);
            assert(plan[1].gen3 && plan[1].waitMs == 3000u);
        }
        puts("[PASS] R2 Port 0/1/2 cold-start, re-start, MCU connect, PDF=2/drainEvents, PS8830 & bounds guard");
    }

    // 6. R2.5: Hotplug ACK (PDF=3), XDomain Properties Block 自检, 全协议状态机 & sendRawPacket
    {
        // Verify the standard XDomain and ThunderboltIP protocol constants in wire order.
        static_assert(kXdpProtoUuid[0] == 0x0ed738b6u && kXdpProtoUuid[1] == 0xbb40ff42u &&
                      kXdpProtoUuid[2] == 0xe290c297u && kXdpProtoUuid[3] == 0x07ffb2c0u,
                      "kXdpProtoUuid must match USB4 wire le-dword order");
        static_assert(kNetProtoUuid[0] == 0x9e588f79u && kNetProtoUuid[1] == 0x478a1636u &&
                      kNetProtoUuid[2] == 0x6456c697u && kNetProtoUuid[3] == 0xddc820a9u,
                      "kNetProtoUuid must match USB4 wire le-dword order");

        // Hotplug Event -> Hotplug ACK
        uint8_t hpe[16] = {};
        writeBE(hpe + 0, 0x80000000u);
        writeBE(hpe + 4, 0u);
        writeBE(hpe + 8, 2u); // port 2 plug
        writeBE(hpe + 12, crc32c(hpe, 12));
        XDomainResponder xd{};
        xd.init(kTestRouterUid);
        assert(xd.props.verifySelf(0x05C6u, 0x0938u));
        assert(xd.props.count > 40u); // 确保覆盖分片读取边界

        uint8_t outPdf = 0, outBuf[256] = {}, reqWidth = 0;
        uint16_t outLen = 0;
        assert(xd.handlePacket(5u, hpe, 16u, outPdf, outBuf, outLen, reqWidth));
        assert(outPdf == 3u && outLen == 16u);
        assert(crc32c(outBuf, 12u) == readBE(outBuf + 12u));
        assert(readBE(outBuf + 8u) == (0x07u | (2u << 8) | 0x80000000u));

        // UUID Request (type=12) -> UUID Response (type=2)
        uint8_t req[256] = {};
        uint16_t reqLen = 0;
        assert(xd.buildUuidRequest(2ULL, 1u, req, reqLen));
        assert(reqLen == 36u && crc32c(req, 32u) == readBE(req + 32u));
        assert(xd.handlePacket(6u, req, reqLen, outPdf, outBuf, outLen, reqWidth));
        assert(outPdf == 7u && outLen == 60u && readBE(outBuf + 28u) == kXdpUuidResp);
        assert(((readBE(outBuf + 8u) >> 27) & 3u) == 1u);
        assert(readBE(outBuf + 48u) == 0u && readBE(outBuf + 52u) == 2u); // Source Route 回填请求 route
        assert(crc32c(outBuf, outLen - 4u) == readBE(outBuf + outLen - 4u));
        assert(xd.rxUuidReq == 1u && xd.firstReqLen == 36u);

        // Properties Read Request (offset=0 与 offset=40 分片)
        auto makePropReq = [&](uint16_t offDw, uint8_t *buf) -> uint16_t {
            writeBE(buf + 0, 0x80000000u);
            writeBE(buf + 4, 2u);
            writeBE(buf + 8, 14u | (2u << 27));
            for (unsigned i = 0; i < 4; ++i) writeBE(buf + 12 + i * 4, kXdpProtoUuid[i]);
            writeBE(buf + 28, kXdpPropReadReq);
            for (unsigned i = 0; i < 4; ++i) writeBE(buf + 32 + i * 4, 0xAABB0000u + i); // peer UUID
            for (unsigned i = 0; i < 4; ++i) writeBE(buf + 48 + i * 4, xd.localUuid[i]);
            writeBE(buf + 64, offDw);
            writeBE(buf + 68, crc32c(buf, 68));
            return 72u;
        };
        uint16_t prLen = makePropReq(0u, req);
        assert(xd.handlePacket(6u, req, prLen, outPdf, outBuf, outLen, reqWidth));
        assert(outPdf == 7u && readBE(outBuf + 28u) == kXdpPropReadResp);
        assert(crc32c(outBuf, outLen - 4u) == readBE(outBuf + outLen - 4u));
        assert((readBE(outBuf + 64u) >> 16) == xd.props.count);
        assert((readBE(outBuf + 64u) & 0xFFFFu) == 0u);
        assert(outLen == uint16_t((18u + 40u + 1u) * 4u)); // 40 dw 切片 = 236 B
        assert(xd.peerUuidValid && xd.peerUuid[0] == 0xAABB0000u);

        // buildPropReadRequest 编码与 CRC32C 校验
        uint8_t builtPr[256] = {};
        uint16_t builtPrLen = 0u;
        assert(xd.buildPropReadRequest(2ULL, 1u, 0u, builtPr, builtPrLen));
        assert(builtPrLen == 72u && readBE(builtPr + 4u) == 2u);
        assert(readBE(builtPr + 8u) == (14u | (1u << 27)));
        assert(readBE(builtPr + 28u) == kXdpPropReadReq);
        assert(readBE(builtPr + 48u) == 0xAABB0000u);
        assert(crc32c(builtPr, 68u) == readBE(builtPr + 68u));

        // buildPropChangedNotification 编码与 CRC32C 校验
        uint8_t pcBuf[256] = {};
        uint16_t pcLen = 0u;
        assert(xd.buildPropChangedNotification(2ULL, 2u, pcBuf, pcLen));
        assert(pcLen == 52u && readBE(pcBuf + 4u) == 2u);
        assert(readBE(pcBuf + 8u) == (9u | (2u << 27)));
        assert(readBE(pcBuf + 28u) == kXdpPropChangedReq);
        assert(readBE(pcBuf + 32u) == xd.localUuid[0] && readBE(pcBuf + 44u) == xd.localUuid[3]);
        assert(crc32c(pcBuf, 48u) == readBE(pcBuf + 48u));

        prLen = makePropReq(40u, req);
        assert(xd.handlePacket(6u, req, prLen, outPdf, outBuf, outLen, reqWidth));
        assert(xd.lastPropReqOff == 40u);
        assert(outPdf == 7u && (readBE(outBuf + 64u) & 0xFFFFu) == 40u);
        assert(crc32c(outBuf, outLen - 4u) == readBE(outBuf + outLen - 4u));
        assert(outLen == uint16_t((18u + (xd.props.count - 40u) + 1u) * 4u));

        // Link State Status / Change & Properties Changed
        writeBE(req + 8, 5u);
        writeBE(req + 28, kXdpLinkStatReq);
        writeBE(req + 32, crc32c(req, 32));
        assert(xd.handlePacket(6u, req, 36u, outPdf, outBuf, outLen, reqWidth));
        assert(outPdf == 7u && readBE(outBuf + 28u) == kXdpLinkStatResp);
        assert(readBE(outBuf + 36u) == (2u | (1u << 8)));

        writeBE(req + 8, 6u);
        writeBE(req + 28, kXdpLinkChgReq);
        writeBE(req + 32, 2u); // request x2
        writeBE(req + 36, crc32c(req, 36));
        assert(xd.handlePacket(6u, req, 40u, outPdf, outBuf, outLen, reqWidth));
        assert(outPdf == 7u && readBE(outBuf + 28u) == kXdpLinkChgResp && reqWidth == 2u && xd.currentTlw == 2u);

        // 复查 Link State Status 应回传更新后的 TLW=2
        writeBE(req + 8, 5u);
        writeBE(req + 28, kXdpLinkStatReq);
        writeBE(req + 32, crc32c(req, 32));
        assert(xd.handlePacket(6u, req, 36u, outPdf, outBuf, outLen, reqWidth));
        assert(outPdf == 7u && readBE(outBuf + 28u) == kXdpLinkStatResp);
        assert(readBE(outBuf + 36u) == (2u | (2u << 8)));

        // 兼容 TLW=3 与降宽回退 TLW=1
        writeBE(req + 8, 6u);
        writeBE(req + 28, kXdpLinkChgReq);
        writeBE(req + 32, 3u);
        writeBE(req + 36, crc32c(req, 36));
        assert(xd.handlePacket(6u, req, 40u, outPdf, outBuf, outLen, reqWidth));
        assert(reqWidth == 3u && xd.currentTlw == 3u);
        writeBE(req + 8, 5u);
        writeBE(req + 28, kXdpLinkStatReq);
        writeBE(req + 32, crc32c(req, 32));
        assert(xd.handlePacket(6u, req, 36u, outPdf, outBuf, outLen, reqWidth));
        assert(readBE(outBuf + 36u) == (2u | (3u << 8)));

        writeBE(req + 8, 6u);
        writeBE(req + 28, kXdpLinkChgReq);
        writeBE(req + 32, 1u);
        writeBE(req + 36, crc32c(req, 36));
        assert(xd.handlePacket(6u, req, 40u, outPdf, outBuf, outLen, reqWidth));
        assert(reqWidth == 1u && xd.currentTlw == 1u);
        // 复查 Link State Status 应回传更新后的 TLW=1
        writeBE(req + 8, 5u);
        writeBE(req + 28, kXdpLinkStatReq);
        writeBE(req + 32, crc32c(req, 32));
        assert(xd.handlePacket(6u, req, 36u, outPdf, outBuf, outLen, reqWidth));
        assert(readBE(outBuf + 36u) == (2u | (1u << 8)));

        // 主动 Bonding 握手 (buildLinkStatRequest -> type=16 -> buildLinkChgRequest -> type=18)
        {
            uint8_t lsReq[256] = {}, lsResp[256] = {}, lcReq[256] = {}, lcResp[256] = {};
            uint16_t lsReqLen = 0u, lcReqLen = 0u;
            assert(xd.buildLinkStatRequest(2ULL, 1u, lsReq, lsReqLen));
            assert(lsReqLen == 36u && readBE(lsReq + 4u) == 2u);
            assert(readBE(lsReq + 8u) == (5u | (1u << 27)));
            assert(readBE(lsReq + 28u) == kXdpLinkStatReq);
            assert(crc32c(lsReq, 32u) == readBE(lsReq + 32u));

            // 模拟对端回 type=16 (status=0, SLW=2, TLW=1)
            writeBE(lsResp + 0u, 0u);
            writeBE(lsResp + 4u, 2u);
            writeBE(lsResp + 8u, 7u | (1u << 27));
            for (unsigned i = 0; i < 4u; ++i) writeBE(lsResp + 12u + i * 4u, kXdpProtoUuid[i]);
            writeBE(lsResp + 28u, kXdpLinkStatResp);
            writeBE(lsResp + 32u, 0u);
            writeBE(lsResp + 36u, 2u | (1u << 8));
            writeBE(lsResp + 40u, crc32c(lsResp, 40u));
            assert(!xd.handlePacket(7u, lsResp, 44u, outPdf, outBuf, outLen, reqWidth));
            assert(xd.rxLinkStatResp == 1u && xd.peerLinkStatStatus == 0u && xd.peerSlw == 2u && xd.peerTlw == 1u);

            // 主动发 type=17 (TLW=3)
            assert(xd.buildLinkChgRequest(2ULL, 2u, 3u, lcReq, lcReqLen));
            assert(lcReqLen == 40u && readBE(lcReq + 4u) == 2u);
            assert(readBE(lcReq + 8u) == (6u | (2u << 27)));
            assert(readBE(lcReq + 28u) == kXdpLinkChgReq);
            assert(readBE(lcReq + 32u) == 3u);
            assert(crc32c(lcReq, 36u) == readBE(lcReq + 36u));

            // 模拟对端回 type=18 (status=0)
            writeBE(lcResp + 0u, 0u);
            writeBE(lcResp + 4u, 2u);
            writeBE(lcResp + 8u, 6u | (2u << 27));
            for (unsigned i = 0; i < 4u; ++i) writeBE(lcResp + 12u + i * 4u, kXdpProtoUuid[i]);
            writeBE(lcResp + 28u, kXdpLinkChgResp);
            writeBE(lcResp + 32u, 0u);
            writeBE(lcResp + 36u, crc32c(lcResp, 36u));
            assert(!xd.handlePacket(7u, lcResp, 40u, outPdf, outBuf, outLen, reqWidth));
            assert(xd.rxLinkChgResp == 1u && xd.peerLinkChgStatus == 0u);
        }

        // 未知类型回复 Error Response (Unknown=1)
        writeBE(req + 8, 5u);
        writeBE(req + 28, 99u);
        writeBE(req + 32, crc32c(req, 32));
        assert(xd.handlePacket(6u, req, 36u, outPdf, outBuf, outLen, reqWidth));
        assert(outPdf == 7u && readBE(outBuf + 28u) == kXdpErrorResp && readBE(outBuf + 32u) == 1u);

        // NHI sendRawPacket TX 描述符与门铃递增验证
        FakeBus bx(2u);
        NhiControlChannel<FakeBus> chx(bx);
        assert(chx.start() == 0);
        assert(chx.sendRawPacket(3u, hpe, 16u));
        assert(chx.sendRawPacket(7u, outBuf, outLen));
        assert(chx.stats().txCount == 2u && chx.stats().txRawCount == 2u);
        assert(chx.stats().txHpAck == 1u && chx.stats().txXdomain == 1u);
        assert(bx.txD[0].bytes[10] == 0xC3u && bx.txD[0].length() == 16u);
        assert(bx.txD[1].bytes[10] == 0xC7u && bx.txD[1].length() == outLen);
        assert(((bx.nhiRd(kNhiTxRingBase + 0x8u) >> 16) & 0xFFFFu) == 2u);
        chx.stop();
        puts("[PASS] R2.5 Hotplug ACK, XDomain props self-verify, discovery FSM & sendRawPacket");
    }

    // 7. R6a: XDomain vendorid/deviceid text 属性、ThunderboltIP 状态机、Path CS 编码、帧封装与 NHI Ring 1
    {
        XDomainResponder xd{};
        xd.init(kTestRouterUid + 1u);
        // 验证 root entry 1/3 为 "vendorid"/"deviceid" 且 type='t'
        auto checkTextKey = [&](uint32_t idx, const char *expected) {
            uint8_t k[9] = {};
            writeBE(k, xd.props.dwords[2u + idx * 4u + 0u]);
            writeBE(k + 4u, xd.props.dwords[2u + idx * 4u + 1u]);
            assert(!strcmp(reinterpret_cast<const char *>(k), expected));
            assert((xd.props.dwords[2u + idx * 4u + 2u] >> 24) == kPropTypeText);
        };
        checkTextKey(1u, "vendorid");
        checkTextKey(3u, "deviceid");
        assert(xd.props.verifySelf(0x05C6u, 0x0938u));

        // 验证 XDomainResponder 遇到 kNetProtoUuid PDF=7 不计入 rxUnknown
        uint8_t localMac[6] = {};
        deriveLocalMacFromUid(kTestRouterUid + 1u, localMac);
        assert(localMac[0] == 0x02u && localMac[1] == 0x5Cu && localMac[5] == 0x01u);
        const uint32_t peerUuid[4] = { 0x01020304u, 0x11121314u, 0x21222324u, 0x31323334u };
        uint8_t ipReq[256] = {}, outBuf[256] = {};
        uint16_t ipReqLen = 0u, outLen = 0u;
        uint8_t outPdf = 0u, reqWidth = 0u;
        assert(buildTbIpLoginRequest(2ULL, 1u, peerUuid, xd.localUuid, 0x42u, 9u, ipReq, ipReqLen));
        assert(ipReqLen == 96u && crc32c(ipReq, 92u) == readBE(ipReq + 92u));
        assert(!xd.handlePacket(7u, ipReq, ipReqLen, outPdf, outBuf, outLen, reqWidth));
        assert(xd.rxUnknown == 0u);

        // ThunderboltIP 状态机：Login -> LoginResp -> 反向 LoginResp -> Status -> Logout -> LogoutResp
        ThunderboltIpState ip{};
        bool needPaths = false;
        assert(ip.handlePacket(7u, ipReq, ipReqLen, xd.localUuid, localMac, outPdf, outBuf, outLen, needPaths));
        assert(needPaths && ip.peerLoggedIn && ip.peerTxHopId == 9u && ip.rxLogin == 1u);
        assert(outPdf == 7u && outLen == 104u && readBE(outBuf + 60u) == kTbIpLoginResp);
        assert(readBE(outBuf + 64u) == 0x42u && readBE(outBuf + 68u) == 0u && readBE(outBuf + 80u) == 6u);
        assert(readBE(outBuf + 72u) == 0x025C6066u && readBE(outBuf + 76u) == 0x77010000u);
        assert(crc32c(outBuf, 100u) == readBE(outBuf + 100u));

        // The peer advertises a synthetic locally administered address in network byte order.
        uint8_t peerMac[6] = { 0x02u, 0x00u, 0x00u, 0x01u, 0x02u, 0x03u };
        uint8_t lresp[256] = {};
        uint16_t lrespLen = 0u;
        assert(buildTbIpLoginResponse(2ULL, 2u, peerUuid, xd.localUuid, 1u, 0u, peerMac, lresp, lrespLen));
        assert(readBE(lresp + 72u) == 0x02000001u && readBE(lresp + 76u) == 0x02030000u);
        assert(!ip.handlePacket(7u, lresp, lrespLen, xd.localUuid, localMac, outPdf, outBuf, outLen, needPaths));
        assert(ip.localLoggedIn && !memcmp(ip.peerMac, peerMac, 6));

        // Logout -> Logout Response
        uint8_t lout[256] = {};
        uint16_t loutLen = 0u;
        writeBE(lout + 0u, 0u);
        writeBE(lout + 4u, 2u);
        writeBE(lout + 8u, 14u | (3u << 27));
        for (unsigned i = 0; i < 4u; ++i) writeBE(lout + 12u + i * 4u, kNetProtoUuid[i]);
        for (unsigned i = 0; i < 4u; ++i) writeBE(lout + 28u + i * 4u, peerUuid[i]);
        for (unsigned i = 0; i < 4u; ++i) writeBE(lout + 44u + i * 4u, xd.localUuid[i]);
        writeBE(lout + 60u, kTbIpLogout);
        writeBE(lout + 64u, 0x55u);
        loutLen = 72u;
        writeBE(lout + 68u, crc32c(lout, 68u));
        assert(ip.handlePacket(7u, lout, loutLen, xd.localUuid, localMac, outPdf, outBuf, outLen, needPaths));
        assert(!ip.peerLoggedIn && outPdf == 7u && outLen == 76u && readBE(outBuf + 60u) == kTbIpLogoutResp);
        assert(crc32c(outBuf, 72u) == readBE(outBuf + 72u));

        // Path CS 编码位域校验（默认 IFC=1, EFC=1, prio=3；可选 EFC=0）
        uint32_t pcs0 = 0u, pcs1 = 0u;
        encodePathCs(9u, 2u, 7u, pcs0, pcs1);
        assert((pcs0 & 0x7Fu) == 9u && ((pcs0 >> 11) & 0x3Fu) == 2u && ((pcs0 >> 17) & 0x7Fu) == 7u && (pcs0 & (1u << 31)));
        assert(pcs1 == 0x03000301u); // weight=1 | prio=3 | IFC | EFC
        encodePathCs(1u, 1u, 7u, pcs0, pcs1, false, 5u);
        assert(pcs1 == 0x01000501u); // weight=1 | prio=5 | IFC (EFC=0)

        // buildTbIpLogoutRequest 协议帧校验（72 B, pktType=2, CRC32C）
        {
            const uint32_t lUuid[4] = { 0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u };
            const uint32_t pUuid[4] = { 0x55555555u, 0x66666666u, 0x77777777u, 0x88888888u };
            uint8_t loBuf[256] = {};
            uint16_t loLen = 0u;
            assert(buildTbIpLogoutRequest(2ULL, 1u, lUuid, pUuid, 0x1234u, loBuf, loLen));
            assert(loLen == 72u);
            assert(readBE(loBuf + 60u) == kTbIpLogout && readBE(loBuf + 64u) == 0x1234u);
            assert(crc32c(loBuf, 68u) == readBE(loBuf + 68u));
        }

        // ThunderboltIP 数据帧打包/解包与对齐
        uint8_t ethIn[60] = {};
        for (unsigned i = 0; i < 60u; ++i) ethIn[i] = uint8_t(i + 1u);
        ethIn[12] = 0x08u; ethIn[13] = 0x06u; // ARP
        uint8_t dmaFrame[256] = {}, ethOut[256] = {};
        uint16_t dmaLen = 0u, ethOutLen = 0u, outFid = 0u, outIdx = 0u;
        uint32_t outCnt = 0u;
        assert(packSingleTbIpFrame(ethIn, 60u, 7u, dmaFrame, sizeof(dmaFrame), dmaLen));
        assert(dmaLen == 72u);
        assert(unpackSingleTbIpFrame(dmaFrame, dmaLen, ethOut, sizeof(ethOut), ethOutLen, outFid, outIdx, outCnt));
        assert(ethOutLen == 60u && outFid == 7u && outIdx == 0u && outCnt == 1u && !memcmp(ethIn, ethOut, 60u));

        // 零拷贝视图解析、writeTbIpFrameHdr 与 formatLocalDomainUuid 校验
        const uint8_t *viewPtr = nullptr;
        uint16_t viewLen = 0u, viewFid = 0u, viewIdx = 0u;
        uint32_t viewCnt = 0u;
        assert(parseTbIpFrameView(dmaFrame, dmaLen, viewPtr, viewLen, viewFid, viewIdx, viewCnt));
        assert(viewPtr == dmaFrame + kTbIpFrameHdrSize && viewLen == 60u && viewFid == 7u && viewIdx == 0u && viewCnt == 1u);
        uint8_t hdrOnly[12] = {};
        writeTbIpFrameHdr(hdrOnly, 60u, 7u, 0u, 1u);
        assert(!memcmp(hdrOnly, dmaFrame, 12u));
        const uint32_t testUuid[4] = { 0x33221100u, 0x77665544u, 0xBBAA9988u, 0xFFEEDDCCu };
        char uuidStr[40] = {};
        formatLocalDomainUuid(testUuid, uuidStr);
        assert(strlen(uuidStr) == 36u);
        assert(strncmp(uuidStr, "00112233-4455-6677-", 19u) == 0);
        assert(strcmp(uuidStr + 19u, "8899-AABBCCDDEEFF") == 0);

        // NHI Ring 1 Frame Mode 启动、Table 位、TX 投递与 RX 环回
        FakeBus br(1u);
        NhiDataRing<FakeBus> r1(br);
        assert(r1.start() == 0);
        assert(br.nhiRd(kNhiTxTableBase + 0x20u) == kNhiTableValid);
        assert(br.nhiRd(kNhiRxTableBase + 0x20u) == kNhiTableValid);
        assert(br.nhiRd(kNhiRxTableBase + 0x24u) == 0x00020004u);
        assert(r1.sendFrame(dmaFrame, dmaLen, kTbIpPdfFrameStart, kTbIpPdfFrameEnd));
        assert(br.dataTxD[0].bytes[10] == 0xC1u && ((br.dataTxD[0].bytes[9] >> 4) == 2u));
        assert(((br.nhiRd(kNhiTxRingBase + 0x18u) >> 16) & 0xFFFFu) == 1u);
        // sendFrameWithWriter 零中间拷贝发送
        assert(r1.sendFrameWithWriter(dmaLen, [&](uint8_t *dst) {
            memcpy(dst, dmaFrame, dmaLen);
            return true;
        }, kTbIpPdfFrameStart, kTbIpPdfFrameEnd));
        assert(((br.nhiRd(kNhiTxRingBase + 0x18u) >> 16) & 0xFFFFu) == 2u);
        br.pushDataRx(kTbIpPdfFrameStart, kTbIpPdfFrameEnd, dmaFrame, dmaLen);
        unsigned got = 0u;
        assert(r1.pollRx([&](const uint8_t *buf, uint16_t len, uint8_t sof, uint8_t eof) {
            assert(len == dmaLen && sof == 1u && eof == 2u && !memcmp(buf, dmaFrame, dmaLen));
            got++;
        }) == 1u && got == 1u);
        assert((br.nhiRd(kNhiRxRingBase + 0x18u) & 0xFFFFu) == 0u);
        // 验证 CRCERR 诊断回调
        br.pushDataRx(kTbIpPdfFrameStart, kTbIpPdfFrameEnd, dmaFrame, dmaLen);
        br.dataRxD[1].bytes[10] |= 0x10u; // RX_BUFFER_DESC_CRC_ERROR
        unsigned diagHits = 0u;
        uint8_t diagFlags = 0u;
        assert(r1.pollRxDiag([](const uint8_t *, uint16_t, uint8_t, uint8_t) {
            assert(false && "CRCERR frame must not deliver to onFrame");
        }, [&](uint8_t flags, uint16_t, uint8_t, uint8_t, const uint8_t *, uint16_t) {
            diagHits++;
            diagFlags = flags;
        }) == 1u && diagHits == 1u && (diagFlags & 0x10u) && r1.stats().rxCrcErr == 1u);
        assert((br.nhiRd(kNhiRxRingBase + 0x18u) & 0xFFFFu) == 1u);

        // 25 号手册 dart-acio panic 修复：ThunderboltIP E2E 端到端流控
        {
            // 默认 start() 不开 E2E，Table 仅 Valid
            assert(r1.e2eEnabled() == false);
            // E2E 启动：TX Table = Valid|E2E，RX Table = Valid|E2E|(TX HopID 1 << 12)
            FakeBus be(1u);
            NhiDataRing<FakeBus> re(be);
            assert(re.start(true, 1u) == 0 && re.e2eEnabled());
            assert(be.nhiRd(kNhiTxTableBase + 0x20u) == (kNhiTableValid | kNhiTableE2E));
            assert(be.nhiRd(kNhiRxTableBase + 0x20u) == (kNhiTableValid | kNhiTableE2E | (1u << 12)));
            assert(be.nhiRd(kNhiRxTableBase + 0x24u) == 0x00020004u);
            // E2E 只改 Table 选项位，不影响 Frame Mode 发包与 TX 门铃
            assert(re.sendFrame(dmaFrame, dmaLen, kTbIpPdfFrameStart, kTbIpPdfFrameEnd));
            assert(((be.nhiRd(kNhiTxRingBase + 0x18u) >> 16) & 0xFFFFu) == 1u);
            assert(re.txInFlight() == 1u); // FakeBus 不推进 HW CI：模拟 credit 饥饿时在途描述符可观测
            re.stop();
            assert(!re.e2eEnabled() && be.nhiRd(kNhiTxTableBase + 0x20u) == 0u);
            // E2E HopID 字段夹紧在 bits 22:12
            FakeBus bh(1u);
            NhiDataRing<FakeBus> rh(bh);
            assert(rh.start(true, 0xFFu) == 0);
            assert((bh.nhiRd(kNhiRxTableBase + 0x20u) & kNhiRxE2eHopMask) == (0xFFu << 12));

            bh.nhiAccessible = false;
            rh.stop(false);
            assert(!rh.isStarted() && !rh.e2eEnabled() && rh.txInFlight() == 0u);

            // 默认宣告 prtcstns = E2E | MATCH_FRAGS_ID（E2E 默认打开），自解析可回读
            XDomainResponder xe{};
            xe.init(kTestRouterUid + 2u, 0x05C6u, 0x0938u);
            assert(xe.props.verifySelf(0x05C6u, 0x0938u));
            XDomainPeerInfo selfInfo{};
            assert(parsePeerProperties(xe.props.dwords, xe.props.count, selfInfo));
            assert(selfInfo.hasNetService && selfInfo.netProtoId == 1u);
            static_assert(kTbNetLocalPrtcstnsDefault == kTbNetLocalPrtcstnsE2E, "E2E advertised by default");
            assert(selfInfo.netProtoSettings == (kTbNetPrtcE2E | kTbNetPrtcMatchFragsId));
            // ctrl=16 打开 E2E 后重新 init 宣告 E2E | MATCH_FRAGS_ID
            xe.localPrtcstns = kTbNetLocalPrtcstnsE2E;
            xe.init(kTestRouterUid + 2u, 0x05C6u, 0x0938u);
            assert(parsePeerProperties(xe.props.dwords, xe.props.count, selfInfo));
            assert(selfInfo.netProtoSettings == (kTbNetPrtcE2E | kTbNetPrtcMatchFragsId));
            // ctrl=15 关闭 E2E 后重新 init 只宣告 MATCH_FRAGS_ID
            xe.localPrtcstns = kTbNetPrtcMatchFragsId;
            xe.init(kTestRouterUid + 2u, 0x05C6u, 0x0938u);
            assert(parsePeerProperties(xe.props.dwords, xe.props.count, selfInfo));
            assert(selfInfo.netProtoSettings == kTbNetPrtcMatchFragsId);
            printf("  [OK] ThunderboltIP E2E ring tables + prtcstns advertise/parse\n");
        }

        // IPv4 TSO4/UDP 校验和补全验证（14546 B TCP 巨帧 + UDP 奇数长度）
        uint8_t bigEth[14546] = {};
        bigEth[12] = 0x08u; bigEth[13] = 0x00u; // IPv4
        bigEth[14] = 0x45u; // v4, IHL=5 (20B)
        bigEth[16] = 0u; bigEth[17] = 0u; // 模拟 TSO4 ip_len=0
        bigEth[22] = 64u; bigEth[23] = 6u; // TTL=64, TCP
        memcpy(bigEth + 26u, kTestIpv4Endpoints, sizeof(kTestIpv4Endpoints));
        bigEth[34 + 12u] = 0x50u; // TCP data offset 20B
        for (size_t i = 54u; i < sizeof(bigEth); ++i) bigEth[i] = uint8_t(i & 0xFFu);
        assert(finalizeIpv4OffloadChecksums(bigEth, sizeof(bigEth), true, true, false));
        assert(uint16_t((bigEth[16] << 8) | bigEth[17]) == 14532u);
        assert(inetChecksumFinish(inetChecksumAdd(0u, bigEth + 14u, 20u)) == 0u);
        uint32_t tcpVerify = inetChecksumAdd(0u, bigEth + 26u, 8u) + 6u + (sizeof(bigEth) - 34u);
        tcpVerify = inetChecksumAdd(tcpVerify, bigEth + 34u, sizeof(bigEth) - 34u);
        assert(inetChecksumFinish(tcpVerify) == 0u);

        uint8_t udpEth[55] = {}; // 奇数负载长度 13 B
        udpEth[12] = 0x08u; udpEth[13] = 0x00u;
        udpEth[14] = 0x45u; udpEth[22] = 64u; udpEth[23] = 17u;
        memcpy(udpEth + 26u, kTestIpv4Endpoints, sizeof(kTestIpv4Endpoints));
        udpEth[38] = 0u; udpEth[39] = 21u; // UDP len = 8+13
        for (size_t i = 42u; i < sizeof(udpEth); ++i) udpEth[i] = uint8_t(0x30u + i);
        assert(finalizeIpv4OffloadChecksums(udpEth, sizeof(udpEth), true, false, true));
        assert(inetChecksumFinish(inetChecksumAdd(0u, udpEth + 14u, 20u)) == 0u);
        uint32_t udpVerify = inetChecksumAdd(0u, udpEth + 26u, 8u) + 17u + (sizeof(udpEth) - 34u);
        udpVerify = inetChecksumAdd(udpVerify, udpEth + 34u, sizeof(udpEth) - 34u);
        assert(inetChecksumFinish(udpVerify) == 0u);

        // sendMultiTbIpFrame: 14546 B -> 10 片（1514 B/片，帧长 <= 1526 B），仅 1 次 TX 门铃 + 槽位不足原子拒绝
        static_assert(kTbIpTxFragPayload == 1514u, "TX frag cap must stay at MTU-sized frames (dart-acio fix)");
        const uint32_t bigFrags = uint32_t((sizeof(bigEth) + kTbIpTxFragPayload - 1u) / kTbIpTxFragPayload);
        assert(bigFrags == 10u);
        const uint32_t txPiBefore = (br.nhiRd(kNhiTxRingBase + 0x18u) >> 16) & 0xFFFFu;
        assert(r1.sendMultiTbIpFrame(bigEth, sizeof(bigEth), 0x42u));
        const uint32_t txPiAfter = (br.nhiRd(kNhiTxRingBase + 0x18u) >> 16) & 0xFFFFu;
        assert(txPiAfter == txPiBefore + bigFrags);
        uint8_t reassembled[14546] = {};
        size_t rpos = 0u;
        for (uint32_t i = 0u; i < bigFrags; ++i) {
            const uint8_t *seg = br.dataTxBuf(txPiBefore + i);
            const uint32_t sz = readLE32(seg + 0u);
            assert(sz <= kTbIpTxFragPayload);
            assert(((br.dataTxD[txPiBefore + i].bytes[9] & 0x0Fu) << 8 | br.dataTxD[txPiBefore + i].bytes[8]) <= 1528u);
            assert(readLE16(seg + 4u) == i && readLE16(seg + 6u) == 0x42u && readLE32(seg + 8u) == bigFrags);
            memcpy(reassembled + rpos, seg + kTbIpFrameHdrSize, sz);
            rpos += sz;
        }
        assert(rpos == sizeof(bigEth) && !memcmp(reassembled, bigEth, sizeof(bigEth)));

        // ctrl=19 大分片：14546 B -> 8 片（2032 B/片），描述符长度 <= 2044 B，两帧拼接仍 <= 4 KiB
        static_assert(kTbIpTxFragPayloadLarge == 2032u, "large TX frag is 2032 B");
        const uint32_t largeFrags = uint32_t((sizeof(bigEth) + kTbIpTxFragPayloadLarge - 1u) / kTbIpTxFragPayloadLarge);
        assert(largeFrags == 8u);
        const uint32_t txPiLarge = (br.nhiRd(kNhiTxRingBase + 0x18u) >> 16) & 0xFFFFu;
        assert(r1.sendMultiTbIpFrame(bigEth, sizeof(bigEth), 0x44u, kTbIpTxFragPayloadLarge));
        assert(((br.nhiRd(kNhiTxRingBase + 0x18u) >> 16) & 0xFFFFu) == txPiLarge + largeFrags);
        rpos = 0u;
        memset(reassembled, 0, sizeof(reassembled));
        for (uint32_t i = 0u; i < largeFrags; ++i) {
            const uint8_t *seg = br.dataTxBuf(txPiLarge + i);
            const uint32_t sz = readLE32(seg + 0u);
            const uint32_t descLen = uint32_t((br.dataTxD[txPiLarge + i].bytes[9] & 0x0Fu) << 8 | br.dataTxD[txPiLarge + i].bytes[8]);
            assert(sz <= kTbIpTxFragPayloadLarge && descLen <= 2044u && 2u * descLen <= 4096u);
            assert(readLE16(seg + 4u) == i && readLE16(seg + 6u) == 0x44u && readLE32(seg + 8u) == largeFrags);
            memcpy(reassembled + rpos, seg + kTbIpFrameHdrSize, sz);
            rpos += sz;
        }
        assert(rpos == sizeof(bigEth) && !memcmp(reassembled, bigEth, sizeof(bigEth)));

        // 故障注入：强行塞满环至仅剩 2 个空槽，sendMultiTbIpFrame(10 片) 必须原子拒绝且不推进 txPi
        for (uint32_t k = 0u; k < (kRing1Depth - 1u - (2u + bigFrags + largeFrags) - 2u); ++k)
            assert(r1.sendFrame(dmaFrame, dmaLen, kTbIpPdfFrameStart, kTbIpPdfFrameEnd));
        const uint32_t txPiFullTest = (br.nhiRd(kNhiTxRingBase + 0x18u) >> 16) & 0xFFFFu;
        const uint32_t fullBefore = r1.stats().txFull;
        assert(!r1.sendMultiTbIpFrame(bigEth, sizeof(bigEth), 0x43u, kTbIpTxFragPayload));
        assert(((br.nhiRd(kNhiTxRingBase + 0x18u) >> 16) & 0xFFFFu) == txPiFullTest);
        assert(r1.stats().txFull == fullBefore + 1u);

        r1.stop();
        assert(!r1.isStarted() && br.nhiRd(kNhiTxTableBase + 0x20u) == 0u);

        // 64-bit inetChecksumAdd 等价性穷举单测（全对齐、长度 0..131、大帧、全 0xFF 边界、伪随机）
        {
            auto refAdd16 = [](uint32_t sum, const uint8_t *data, size_t len) {
                size_t i = 0u;
                while (i + 1u < len) {
                    sum += (uint32_t(data[i]) << 8) | uint32_t(data[i + 1u]);
                    i += 2u;
                }
                if (i < len) sum += uint32_t(data[i]) << 8;
                return sum;
            };
            std::vector<uint8_t> cbuf(65535u + 16u, 0u);
            uint32_t rng = 0x12345678u;
            for (size_t i = 0; i < cbuf.size(); ++i) {
                rng = rng * 1664525u + 1013904223u;
                cbuf[i] = uint8_t(rng >> 24);
            }
            for (size_t align = 0; align < 8u; ++align) {
                for (size_t len = 0; len <= 131u; ++len) {
                    const uint16_t gotC = inetChecksumFinish(inetChecksumAdd(0u, cbuf.data() + align, len));
                    const uint16_t refC = inetChecksumFinish(refAdd16(0u, cbuf.data() + align, len));
                    assert(gotC == refC);
                }
            }
            const size_t bigLens[] = { 1500u, 4096u, 14528u, 58066u, 65535u };
            for (size_t len : bigLens) {
                for (size_t align = 0; align < 8u; ++align) {
                    const uint16_t gotC = inetChecksumFinish(inetChecksumAdd(0x5A3Cu, cbuf.data() + align, len));
                    const uint16_t refC = inetChecksumFinish(refAdd16(0x5A3Cu, cbuf.data() + align, len));
                    assert(gotC == refC);
                }
            }
            // 全 0xFF 边界（测试 64-bit 累加防溢出）
            std::vector<uint8_t> ffBuf(65535u, 0xFFu);
            assert(inetChecksumFinish(inetChecksumAdd(0u, ffBuf.data(), ffBuf.size())) ==
                   inetChecksumFinish(refAdd16(0u, ffBuf.data(), ffBuf.size())));
            assert(inetChecksumFinish(inetChecksumAdd(0xFFFFu, ffBuf.data(), 65534u)) ==
                   inetChecksumFinish(refAdd16(0xFFFFu, ffBuf.data(), 65534u)));
        }

        // computeSafeDmaPathCredits 边界单测（ADP_CS_4 TOTAL_BUFFERS 在 [29:20]）
        {
            assert(computeSafeDmaPathCredits(0u, 2u, 7u) == 7u);
            assert(computeSafeDmaPathCredits(0x45600000u, 4u, 7u) == 7u);
            assert(computeSafeDmaPathCredits(0u, 2u, 16u) == 14u);
            // 实测 X1E adp2Cs4=0x45600000 -> TOTAL_BUFFERS=0x56=86
            assert(computeSafeDmaPathCredits(0x45600000u, 4u, 16u) == 16u);
            assert(computeSafeDmaPathCredits(0x45600000u, 4u, 64u) == 64u);
            assert(computeSafeDmaPathCredits((32u << 20) | 0u, 2u, 64u) == 30u);
            assert(computeSafeDmaPathCredits((10u << 20) | 4u, 4u, 64u) == 7u);
            assert(computeSafeDmaPathCredits((6u << 20) | 4u, 4u, 64u) == 7u);
            assert(computeSafeDmaPathCredits((40u << 20) | 4u, 2u, 127u) == 34u);
        }

        // XDomainResponder::init() 统计与首包清零回归单测
        {
            XDomainResponder xr{};
            xr.init(kTestRouterUid);
            uint8_t req[256] = {}, resp[256] = {};
            uint16_t reqLen = 0u, respLen = 0u;
            uint8_t outPdf = 0u, reqW = 0u;
            assert(xr.buildUuidRequest(2ULL, 0u, req, reqLen));
            assert(xr.handlePacket(6u, req, reqLen, outPdf, resp, respLen, reqW));
            assert(xr.rxUuidReq == 1u && xr.firstReqLen == reqLen && xr.txResp == 1u);
            xr.peerPropTotal = 61u;
            xr.rxPropReq = 6u;
            xr.rxUnplugCount = 2u;
            xr.peerPropsComplete = true;
            xr.init(kTestRouterUid);
            assert(xr.rxUuidReq == 0u && xr.rxPropReq == 0u && xr.txResp == 0u &&
                   xr.firstReqLen == 0u && xr.peerPropTotal == 0u && xr.firstReqWords[0] == 0u &&
                   xr.rxUnplugCount == 0u && !xr.peerPropsComplete && !xr.peerInfo.valid);
        }

        // 分片 XDomain Properties 接收 + parsePeerProperties 完整单测 + 边界用例
        {
            uint32_t pdw[64] = {};
            auto putKey = [&](uint32_t idx, const char *k8, uint8_t type, uint16_t lenDw, uint32_t val) {
                uint8_t kb[8] = {};
                for (unsigned i = 0; i < 8u && k8[i]; ++i) kb[i] = uint8_t(k8[i]);
                pdw[idx + 0u] = readBE(kb);
                pdw[idx + 1u] = readBE(kb + 4u);
                pdw[idx + 2u] = (uint32_t(type) << 24) | uint32_t(lenDw);
                pdw[idx + 3u] = val;
            };
            auto putText = [&](uint32_t off, const char *s, uint16_t lenDw) {
                uint8_t tb[64] = {};
                const size_t sl = strlen(s);
                for (size_t i = 0; i < sl && i < sizeof(tb); ++i) tb[i] = uint8_t(s[i]);
                for (uint16_t i = 0; i < lenDw; ++i) pdw[off + i] = readBE(tb + i * 4u);
            };
            pdw[0] = kPropRootMagic;
            pdw[1] = 24u; // 6 root entries * 4 dw
            // 根目录共 6 项: 2..25，数据从 26 开始
            putKey(2u,  "vendorid", kPropTypeValue, 1u, 0x1234u);
            putKey(6u,  "vendorid", kPropTypeText,  3u, 26u);
            putKey(10u, "deviceid", kPropTypeValue, 1u, 0x0Au);
            putKey(14u, "deviceid", kPropTypeText,  4u, 29u);
            putKey(18u, "devicerv", kPropTypeValue, 1u, 1u);
            putKey(22u, "network",  kPropTypeDir,  20u, 33u);
            putText(26u, "TestVendor", 3u);
            putText(29u, "LoopbackPeer", 4u);
            // network 目录: 33..48 (uuid 4 dw + 3 entries * 4 dw)
            const uint32_t svcUuid[4] = { 0x10101010u, 0x20202020u, 0x30303030u, 0x40404040u };
            for (unsigned i = 0; i < 4u; ++i) pdw[33u + i] = svcUuid[i];
            putKey(37u, "prtcid",   kPropTypeValue, 1u, 1u);
            putKey(41u, "prtcvers", kPropTypeValue, 1u, 1u);
            putKey(45u, "prtcrevs", kPropTypeValue, 1u, 1u);
            putKey(49u, "prtcstns", kPropTypeValue, 1u, 0x80000003u); // E2E | MATCH_FRAGS_ID | bit 31
            const uint16_t totalDw = 53u;

            // 边界用例：非法 magic 或截断返回 false
            XDomainPeerInfo badInfo{};
            assert(!parsePeerProperties(pdw, 1u, badInfo));
            uint32_t badMagic[4] = { 0x12345678u, 0u, 0u, 0u };
            assert(!parsePeerProperties(badMagic, 4u, badInfo));

            // 分 2 片 PDF=7 PropReadResp 喂给 XDomainResponder
            XDomainResponder xr{};
            xr.init(kTestRouterUid);
            auto sendFrag = [&](uint16_t off, uint16_t cnt) {
                uint8_t pkt[256] = {};
                const uint32_t hdrDw = 18u + cnt;
                writeBE(pkt + 0u, 0u);
                writeBE(pkt + 4u, 2u);
                writeBE(pkt + 8u, (hdrDw - 3u));
                for (unsigned i = 0; i < 4u; ++i) writeBE(pkt + 12u + i * 4u, kXdpProtoUuid[i]);
                writeBE(pkt + 28u, kXdpPropReadResp);
                for (unsigned i = 0; i < 4u; ++i) writeBE(pkt + 32u + i * 4u, 0x11111111u + i);
                for (unsigned i = 0; i < 4u; ++i) writeBE(pkt + 48u + i * 4u, xr.localUuid[i]);
                writeBE(pkt + 64u, (uint32_t(totalDw) << 16) | uint32_t(off));
                writeBE(pkt + 68u, 1u);
                for (uint16_t i = 0; i < cnt; ++i) writeBE(pkt + 72u + i * 4u, pdw[off + i]);
                writeBE(pkt + (72u + cnt * 4u), crc32c(pkt, 72u + cnt * 4u));
                uint8_t outPdf = 0u, outBuf[256] = {}, reqW = 0u;
                uint16_t outLen = 0u;
                (void)xr.handlePacket(7u, pkt, uint16_t(76u + cnt * 4u), outPdf, outBuf, outLen, reqW);
            };
            sendFrag(0u, 32u);
            assert(!xr.peerPropsComplete && xr.peerPropsHave == 32u);
            sendFrag(32u, uint16_t(totalDw - 32u));
            assert(xr.peerPropsComplete && xr.peerPropsHave == totalDw && xr.peerInfo.valid);
            assert(xr.peerInfo.vendorId == 0x1234u && !strcmp(xr.peerInfo.vendorName, "TestVendor"));
            assert(xr.peerInfo.deviceId == 0x0Au && !strcmp(xr.peerInfo.deviceName, "LoopbackPeer"));
            assert(xr.peerInfo.deviceRev == 1u);
            assert(xr.peerInfo.hasNetService && xr.peerInfo.netProtoId == 1u &&
                   xr.peerInfo.netProtoVer == 1u && xr.peerInfo.netProtoRev == 1u);
            assert(xr.peerInfo.netProtoSettings == 0x80000003u && (xr.peerInfo.netProtoSettings & kTbNetPrtcE2E));
            assert(memcmp(xr.peerInfo.netSvcUuid, svcUuid, sizeof(svcUuid)) == 0);
        }

        // 多协议多速率协商编码 & calcNegotiatedSpeedGbps & Hotplug unplug/plug 计数
        {
            assert(encodeMcuConnectCmd(LinkProtoMode::Usb4, 0u, false, false) == 0x0501u);
            assert(encodeMcuConnectCmd(LinkProtoMode::Usb4, 0u, true,  false) == 0x2501u);
            assert(encodeMcuConnectCmd(LinkProtoMode::Usb4, 1u, false, false) == 0x0701u);
            assert(encodeMcuConnectCmd(LinkProtoMode::Tbt3, 0u, true,  false) == 0x2401u);
            assert(encodeMcuConnectCmd(LinkProtoMode::Tbt3, 0u, false, false) == 0x0401u);

            LinkNegotiationStep plan[5] = {};
            assert(buildNegotiationPlan(0xFF00u, true, plan) == 5u &&
                   plan[0].mode == LinkProtoMode::Usb4 && plan[0].gen3 &&
                   plan[1].mode == LinkProtoMode::Usb4 && plan[1].gen3 &&
                   plan[2].mode == LinkProtoMode::Usb4 && !plan[2].gen3 &&
                   plan[3].mode == LinkProtoMode::Tbt3 && plan[3].gen3);
            assert(buildNegotiationPlan(0x8087u, true, plan) == 4u &&
                   plan[0].mode == LinkProtoMode::Tbt3 && plan[0].gen3);
            // After a link at 20 Gb/s per lane that did not answer
            assert(buildNegotiationPlan(0x8087u, true, plan, true) == 2u);
            for (unsigned i = 0u; i < 2u; ++i) assert(plan[i].mode == LinkProtoMode::Tbt3 && !plan[i].gen3);
            assert(buildNegotiationPlan(0xFF00u, true, plan, true) == 5u && plan[0].gen3);

            assert(calcNegotiatedSpeedGbps(0x4414001cu) == 0u);  // CLd
            assert(calcNegotiatedSpeedGbps(0x4818001cu) == 10u); // CL0 Gen2 x1
            assert(calcNegotiatedSpeedGbps(0x4828003cu) == 20u); // CL0 Gen2 x2
            assert(calcNegotiatedSpeedGbps(0x4824003cu) == 40u); // CL0 Gen3 x2

            XDomainResponder xr{};
            xr.init(kTestRouterUid);
            auto makeHp = [](uint8_t port, bool unplug, uint8_t pkt[16]) {
                writeBE(pkt + 0u, 0u);
                writeBE(pkt + 4u, 0u);
                writeBE(pkt + 8u, (uint32_t(port) & 0x3Fu) | (unplug ? 0x80000000u : 0u));
                writeBE(pkt + 12u, crc32c(pkt, 12u));
            };
            uint8_t hp[16] = {}, outBuf[256] = {}, outPdf = 0u, reqW = 0u;
            uint16_t outLen = 0u;
            makeHp(2u, false, hp);
            assert(xr.handlePacket(5u, hp, 16u, outPdf, outBuf, outLen, reqW) && outPdf == 3u);
            assert(xr.rxPlugCount == 1u && xr.rxUnplugCount == 0u && !xr.lastHotplugUnplug);
            makeHp(2u, true, hp);
            assert(xr.handlePacket(5u, hp, 16u, outPdf, outBuf, outLen, reqW) && outPdf == 3u);
            assert(xr.rxPlugCount == 1u && xr.rxUnplugCount == 1u && xr.lastHotplugUnplug && xr.lastHotplugPort == 2u);
        }

        // setupXDomainDataPaths 自定义 Credits 与非法 Credits 拒绝单测
        {
            struct FakePathCtl {
                uint32_t lastTx[2] = {}, lastRx[2] = {};
                uint8_t txAdp = 0, rxAdp = 0;
                bool writeConfig(uint64_t, Space, uint8_t adp, uint16_t, const uint32_t *d, uint32_t n, uint32_t) {
                    if (n != 2u) return false;
                    if (adp == 1u) { lastTx[0] = d[0]; lastTx[1] = d[1]; txAdp = adp; }
                    else if (adp == 2u) { lastRx[0] = d[0]; lastRx[1] = d[1]; rxAdp = adp; }
                    return true;
                }
                bool readConfig(const ConfigRead &r, uint32_t *out, uint32_t) {
                    *out = (r.adapter == 1u) ? lastTx[0] : lastRx[0];
                    return true;
                }
            } fpc;
            uint32_t txRb = 0u, rxRb = 0u;
            const char *fstep = nullptr;
            assert(setupXDomainDataPaths(fpc, 1u, 2u, 1u, 8u, 9u, txRb, rxRb, &fstep, 32u, 48u));
            assert(((txRb >> 17) & 0x7Fu) == 32u && ((rxRb >> 17) & 0x7Fu) == 48u);
            assert(fpc.lastTx[1] == 0x03000301u); // TX: IFC | EFC | prio=3
            assert(fpc.lastRx[1] == 0x03000301u); // RX: IFC | EFC | prio=3
            assert(!setupXDomainDataPaths(fpc, 1u, 2u, 1u, 8u, 9u, txRb, rxRb, &fstep, 0u, 14u));
            assert(!strcmp(fstep, "bad-credits"));
            assert(!setupXDomainDataPaths(fpc, 1u, 2u, 1u, 8u, 9u, txRb, rxRb, &fstep, 14u, 128u));
            assert(!strcmp(fstep, "bad-credits"));
        }

        // sendMultiTbIpScatter + StreamInetChecksum 比特级等价穷举 + 单屏障单门铃 + 1024 槽回绕 + 故障注入
        {
            const size_t testLens[] = { 60u, 1514u, 4076u, 4077u, 4080u, 4081u, 14546u, 29026u, 57986u, 65520u };
            const size_t chunkSplits[] = { 13u, 33u, 53u, 127u, 511u, 1448u, 2048u, 4096u };
            for (uint8_t proto : { uint8_t(6u), uint8_t(17u) }) {
                for (uint8_t ihlDw : { uint8_t(5u), uint8_t(6u) }) {
                    const size_t ihl = size_t(ihlDw) * 4u;
                    for (size_t tlen : testLens) {
                        for (size_t segSz : chunkSplits) {
                            std::vector<uint8_t> raw(tlen, 0u);
                            raw[12] = 0x08u; raw[13] = 0x00u;
                            raw[14] = uint8_t(0x40u | ihlDw);
                            raw[22] = 64u; raw[23] = proto;
                            memcpy(raw.data() + 26u, kTestIpv4Endpoints, sizeof(kTestIpv4Endpoints));
                            if (proto == 6u) raw[14u + ihl + 12u] = 0x50u;
                            uint32_t rng = uint32_t(tlen * 31u + segSz * 7u + proto);
                            for (size_t k = 14u + ihl + (proto == 6u ? 20u : 8u); k < tlen; ++k) {
                                rng = rng * 1664525u + 1013904223u;
                                raw[k] = uint8_t(rng >> 24);
                            }
                            std::vector<uint8_t> ref = raw;
                            assert(finalizeIpv4OffloadChecksums(ref.data(), ref.size(), true, proto == 6u, proto == 17u));

                            FakeBus bs(2u);
                            NhiDataRing<FakeBus> r1s(bs);
                            assert(r1s.start() == 0);
                            bs.barrierCnt = 0u;
                            bs.txDoorbellCnt = 0u;

                            size_t curPos = 0u;
                            size_t l4Off = 14u + ihl;
                            size_t l4Len = tlen - l4Off;
                            StreamInetChecksum l4{};
                            const bool sent = r1s.sendMultiTbIpScatter(
                                uint32_t(tlen), 0x55u,
                                [&](uint32_t fidx, uint32_t /*ethOff*/, uint8_t *dst, uint16_t chunk) -> bool {
                                    // 模拟不规则 mbuf 链按 segSz 切分拷贝
                                    size_t rem = chunk, doff = 0u;
                                    while (rem > 0u) {
                                        const size_t take = (rem < segSz) ? rem : segSz;
                                        memcpy(dst + doff, raw.data() + curPos, take);
                                        curPos += take;
                                        doff += take;
                                        rem -= take;
                                    }
                                    if (fidx == 0u) {
                                        if (proto == 6u) {
                                            dst[l4Off + 16u] = 0u; dst[l4Off + 17u] = 0u;
                                            l4.add(dst + 26u, 8u);
                                            l4.addU32(6u + uint32_t(l4Len));
                                            l4.add(dst + l4Off, size_t(chunk) - l4Off);
                                        } else {
                                            dst[l4Off + 6u] = 0u; dst[l4Off + 7u] = 0u;
                                            l4.add(dst + 26u, 8u);
                                            l4.addU32(17u + uint32_t(l4Len));
                                            l4.add(dst + l4Off, size_t(chunk) - l4Off);
                                        }
                                    } else {
                                        l4.add(dst, chunk);
                                    }
                                    return true;
                                },
                                [&](uint8_t *s0, uint16_t) {
                                    const size_t ipTotal = tlen - 14u;
                                    s0[16] = uint8_t(ipTotal >> 8);
                                    s0[17] = uint8_t(ipTotal & 0xFFu);
                                    s0[24] = 0u; s0[25] = 0u;
                                    const uint16_t ipC = inetChecksumFinish(inetChecksumAdd(0u, s0 + 14u, ihl));
                                    s0[24] = uint8_t(ipC >> 8);
                                    s0[25] = uint8_t(ipC & 0xFFu);
                                    if (proto == 6u) {
                                        const uint16_t tc = l4.finish();
                                        s0[l4Off + 16u] = uint8_t(tc >> 8);
                                        s0[l4Off + 17u] = uint8_t(tc & 0xFFu);
                                    } else {
                                        uint16_t uc = l4.finish();
                                        if (uc == 0u) uc = 0xFFFFu;
                                        s0[l4Off + 6u] = uint8_t(uc >> 8);
                                        s0[l4Off + 7u] = uint8_t(uc & 0xFFu);
                                    }
                                });
                            assert(sent);
                            assert(bs.barrierCnt == 1u && bs.txDoorbellCnt == 1u);
                            const uint32_t fcnt = uint32_t((tlen + kTbIpTxFragPayload - 1u) / kTbIpTxFragPayload);
                            std::vector<uint8_t> gotVec;
                            gotVec.reserve(tlen);
                            for (uint32_t f = 0u; f < fcnt; ++f) {
                                const uint8_t *seg = bs.dataTxBuf(f);
                                const uint32_t sz = readLE32(seg);
                                assert(readLE16(seg + 4u) == f && readLE16(seg + 6u) == 0x55u && readLE32(seg + 8u) == fcnt);
                                gotVec.insert(gotVec.end(), seg + kTbIpFrameHdrSize, seg + kTbIpFrameHdrSize + sz);
                            }
                            assert(gotVec.size() == ref.size() && !memcmp(gotVec.data(), ref.data(), ref.size()));
                            r1s.stop();
                        }
                    }
                }
            }
            // 故障注入：copyChunk 在第 2 片失败时必须原子拒绝、不推进 txPi、不敲门铃
            FakeBus bf(2u);
            NhiDataRing<FakeBus> r1f(bf);
            assert(r1f.start() == 0);
            bf.barrierCnt = 0u;
            bf.txDoorbellCnt = 0u;
            assert(!r1f.sendMultiTbIpScatter(14546u, 0x99u,
                [](uint32_t fidx, uint32_t, uint8_t *, uint16_t) { return fidx < 2u; },
                [](uint8_t *, uint16_t) { assert(false && "finalize must not run on fail"); }));
            assert(bf.barrierCnt == 0u && bf.txDoorbellCnt == 0u && r1f.stats().txPkts == 0u);
            // 槽位短满时自旋等待（模拟第 3 次 nhiRd 时硬件推进 txCi_ 释放槽位），应成功发送且 txFull==0
            uint8_t dummyFrame[72] = {};
            writeTbIpFrameHdr(dummyFrame, 60u, 1u);
            for (uint32_t k = 0u; k < (kRing1Depth - 1u); ++k)
                assert(r1f.sendFrame(dummyFrame, 72u));
            bf.txCiPollCount = 0u;
            bf.txCiAdvanceOnPoll = 3u;
            bf.txCiTargetVal = 16u;
            bf.txDoorbellCnt = 0u;
            const uint32_t fullPre = r1f.stats().txFull;
            assert(r1f.sendMultiTbIpFrame(dummyFrame + 12u, 60u, 0xABu));
            assert(bf.txCiPollCount == 3u && r1f.stats().txFull == fullPre && bf.txDoorbellCnt == 1u);
            r1f.stop();
        }

        // 无锁 SPSC RxDeliveryRing 满/空/回绕/重置单测
        {
            auto *rq = new RxDeliveryRing();
            rq->reset();
            assert(rq->small.isEmpty() && rq->big.isEmpty());
            for (uint32_t i = 0u; i < RxDeliveryRing::kSmallCap; ++i) {
                RxSmallSlot *s = rq->small.acquireWrite();
                assert(s != nullptr);
                s->len = uint16_t(64u + i);
                s->data[0] = uint8_t(i);
                rq->small.commitWrite();
            }
            assert(rq->small.isFull() && rq->small.acquireWrite() == nullptr);
            for (uint32_t i = 0u; i < RxDeliveryRing::kSmallCap; ++i) {
                RxSmallSlot *s = rq->small.acquireRead();
                assert(s != nullptr && s->len == uint16_t(64u + i) && s->data[0] == uint8_t(i));
                rq->small.commitRead();
            }
            assert(rq->small.isEmpty() && rq->small.acquireRead() == nullptr);
            // 回绕验证
            for (uint32_t i = 0u; i < RxDeliveryRing::kBigCap * 3u; ++i) {
                RxBigSlot *b = rq->big.acquireWrite();
                assert(b != nullptr);
                b->len = 14546u + i;
                b->data[0] = uint8_t(i);
                rq->big.commitWrite();
                RxBigSlot *rb = rq->big.acquireRead();
                assert(rb != nullptr && rb->len == 14546u + i && rb->data[0] == uint8_t(i));
                rq->big.commitRead();
            }
            rq->reset();
            assert(rq->small.isEmpty() && rq->big.isEmpty());
            delete rq;
        }

        // 两阶段 32 槽微批单屏障 RX 收割单测（40 帧跨微批 + CRC/OVF 混合 + 中途 shouldStop 续收零丢包）
        {
            FakeBus br(2u);
            NhiDataRing<FakeBus> r1rx(br);
            assert(r1rx.start() == 0);
            for (uint32_t i = 0u; i < 40u; ++i) {
                ControlDescriptor *d = br.dataRxDesc(i);
                uint8_t *b = br.dataRxBuf(i);
                memset(b, int(0x10u + i), 128u);
                uint8_t fl = 0x20u | 1u; // DONE | SOF=1
                if (i == 5u) fl |= 0x10u; // CRCERR
                if (i == 12u) fl |= 0x40u; // OVERRUN
                d->bytes[8] = 128u;
                d->bytes[9] = 0x20u; // EOF=2
                d->bytes[10] = fl;
            }
            br.barrierCnt = 0u;
            std::vector<uint8_t> gotTags;
            unsigned ovfCnt = 0u;
            // 第一轮在第 10 个有效帧后触发 shouldStop()
            const unsigned c1 = r1rx.pollRxDiagStop(
                [&](const uint8_t *buf, uint16_t len, uint8_t, uint8_t) {
                    assert(len == 128u);
                    gotTags.push_back(buf[0]);
                },
                [&](uint8_t, uint16_t, uint8_t, uint8_t, const uint8_t *, uint16_t) { ovfCnt++; },
                [&]() { return gotTags.size() >= 10u; });
            // 10 个正常帧 + 1 个 CRCERR(i=5) = 11 个槽位被消费；整批仅 2 次屏障（1 次载荷失效 + 1 次门铃）
            assert(c1 == 11u && ovfCnt == 1u && br.barrierCnt == 2u);
            // 第二轮续收剩余 29 个槽位（跨微批：21 + 8）
            const unsigned c2 = r1rx.pollRxDiagStop(
                [&](const uint8_t *buf, uint16_t len, uint8_t, uint8_t) {
                    assert(len == 128u);
                    gotTags.push_back(buf[0]);
                },
                [&](uint8_t, uint16_t, uint8_t, uint8_t, const uint8_t *, uint16_t) { ovfCnt++; },
                []() { return false; });
            assert(c2 == 29u && gotTags.size() == 38u && ovfCnt == 2u);
            assert(r1rx.stats().rxPkts == 38u && r1rx.stats().rxCrcErr == 1u && r1rx.stats().rxOverrun == 1u);
            // 验证所有 38 个正常帧严格保序无重复无遗漏
            size_t idx = 0u;
            for (uint32_t i = 0u; i < 40u; ++i) {
                if (i == 5u || i == 12u) continue;
                assert(gotTags[idx++] == uint8_t(0x10u + i));
            }
            // 40 帧整批仅需 <= 6 次 dmaBarrier（旧代码需 >= 40 次）
            assert(br.barrierCnt <= 6u);
            r1rx.stop();
        }

        // 验证 r1ColdStartPort 支持 rxEqOverride 写入并记录到 R1BootState
        {
            FakeBus cb(2u);
            cb.auxMapped = false;
            R1BootState st{};
            auto fw = makeSyntheticFw();
            const int32_t rc = r1ColdStartPort(cb, 2u, fw.data(), fw.size(), fakeHash, 0x12345678u, true, st, 0x6Fu);
            assert(rc == 0 && st.rxEqUsed == 0x6Fu && st.phyReverse == true);
            assert((cb.phyRd(kQmpRxaOff + kRxEqOff) & 0xFFu) == 0x6Fu);
            assert((cb.phyRd(kQmpRxbOff + kRxEqOff) & 0xFFu) == 0x6Fu);
        }

        // 验证 PAN mux == 4 智能门控判据（绝不抢普通 USB/充电/DP）
        {
            for (uint8_t m = 0u; m <= 3u; ++m) {
                const uint32_t w = x1e_typec_dp::packPort(1u, m, 0u, 0xFF00u, false);
                assert(x1e_typec_dp::unpackPort(w).mux != 4u);
            }
            const uint32_t w4 = x1e_typec_dp::packPort(1u, 4u, 0u, 0xFF00u, false);
            assert(x1e_typec_dp::unpackPort(w4).mux == 4u && x1e_typec_dp::unpackPort(w4).orientation == 1u);
        }

        // 验证三口 UID / Domain UUID / MAC 严格互异且 Port 1 同样使能 usb_south_anoc
        {
            LocalDrom d[3]{};
            XDomainResponder xr[3]{};
            uint8_t mac[3][6]{};
            uint64_t uid[3]{};
            for (uint32_t p = 0u; p < 3u; ++p) {
                assert(composePort(0x12345678u, uint8_t(p), d[p]));
                DromIdentity id{};
                assert(parseDrom(d[p].data, sizeof(d[p].data), id) && id.hasUid);
                uid[p] = id.uid;
                xr[p].init(uid[p], 0x05C6u, 0x0938u);
                deriveLocalMacFromUid(uid[p], mac[p]);
                assert(xr[p].localUuid[1] == ((p << 16) | 0x00004000u));
                assert(mac[p][5] == uint8_t(0x80u | p));
            }
            assert(uid[0] != uid[1] && uid[1] != uid[2] && uid[0] != uid[2]);
            assert(xr[0].localUuid[1] != xr[1].localUuid[1] && xr[1].localUuid[1] != xr[2].localUuid[1]);
            assert(memcmp(mac[0], mac[1], 6) != 0 && memcmp(mac[1], mac[2], 6) != 0 && memcmp(mac[0], mac[2], 6) != 0);

            FakeBus b1s(1u);
            b1s.auxMapped = false;
            b1s.gpllLockOnVote = true;
            R1BootState st1s{};
            auto fw = makeSyntheticFw();
            assert(r1ColdStartPort(b1s, 1u, fw.data(), fw.size(), fakeHash, 0x12345678u, false, st1s) == 0);
            assert((b1s.gccRd(kGccAggreNocUsbSouthAxiCbcr) & (kCbcrEnable | kCbcrClkOff)) == kCbcrEnable);
        }

        puts("[PASS] R6a vendorid/deviceid, TBIP, Path FC, Scatter+StreamCsum, SPSC, micro-batch RX, rxEqOverride, PAN mux==4 gate & 3-port uniqueness");
    }

    puts("ALL R1 UNIT TESTS PASSED");
    return 0;
}
