/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1ETypecDp.h — Clean-room Type-C DP Alt Mode driver
 * for Lenovo Yoga Slim 7x (Snapdragon X Elite X1E80100).
 *
 * Verified live Port 0 hardware path (from /proc/device-tree & PMIC GLINK PAN):
 *   connector@0 -> PS8830 (GENI I2C4 @ 0x00B8C000, addr 0x08, PMIC GPIO 10)
 *               -> QMP Combo PHY 0 (0x00FD5000)
 *               -> DP0 controller (0x0AE90000) -> DPU port@0 (INTF_0)
 *
 * Register offsets and bit definitions follow public Linux hardware
 * specifications (geni-se, ps883x, phy-qcom-qmp-combo, drm/msm/dp,
 * dispcc/gcc-x1e80100) without copying GPL code.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "X1EPanPort.h"
#if X1E_USB4_HANDOFF
#include "../native-usb4/X1EUsb4Reservation.h"
#endif
#ifndef KERNEL
#include <stdio.h>
#include <string.h>
#endif

#ifdef KERNEL
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/errno.h>
#endif

namespace x1e_typec_dp {

// ============================================================================
// Verified X1E80100 Port 0 physical addresses & clock offsets
// ============================================================================
static constexpr uint64_t kGccPhysBase        = 0x00100000ULL;
static constexpr uint64_t kGccPhysSize        = 0x00200000ULL;
static constexpr uint64_t kDispCcPhysBase     = 0x0AF00000ULL;
static constexpr uint64_t kDispCcPhysSize     = 0x00020000ULL;
static constexpr uint64_t kTlmmGpio10Phys     = 0x0F10A000ULL;
static constexpr uint64_t kTlmmGpioSize       = 0x00001000ULL;
static constexpr uint64_t kGeniPhysSize       = 0x4000u;
static constexpr uint64_t kQmpPhysSize        = 0x4000u;
static constexpr uint64_t kDpPhysSize         = 0x2000u;

// GCC offsets (verified against Linux 7.3.6 gcc-x1e80100)
static constexpr uint32_t kGccQupMAhbCbcr         = 0x23000u;
static constexpr uint32_t kGccQupSAhbCbcr         = 0x23004u;
static constexpr uint32_t kGccDispAhbCbcr         = 0x27004u;
static constexpr uint32_t kGccQmipDispAhbCbcr     = 0x27008u;
static constexpr uint32_t kGccDispHfAxiCbcr       = 0x2700Cu;
static constexpr uint32_t kGccQupVote             = 0x52020u;
static constexpr uint32_t kGccQupMAhbEnBit        = (1u << 6);
static constexpr uint32_t kGccQupSAhbEnBit        = (1u << 7);

// DISP_CC offsets (relative to 0x0AF00000, verified against dispcc-x1e80100)
static constexpr uint32_t kDispCcMdssGdscr        = 0x9000u;
static constexpr uint32_t kDispCcNonGdscAhbCbcr   = 0xC004u;
static constexpr uint32_t kDispCcAhbCbcr          = 0x80A8u;

struct DpHardware {
    uint32_t i2cBase, phyBase, dpBase;
    uint32_t serialCbcr, serialRcg, serialVote;
    uint32_t usbBase, phyReset;
    uint32_t linkCbcr, intfCbcr, pixelCbcr, auxCbcr;
    uint32_t linkRcg, pixelRcg, auxRcg;
    uint32_t linkSource, pixelSource;
    uint32_t intf, underrun;

    constexpr uint32_t intfBase() const { return 0x34000u + intf * 0x1000u; }
    constexpr uint32_t intfMask() const { return 1u << intf; }
    constexpr uint32_t pixelConfig(bool fractional) const {
        return (pixelSource << 8) | (fractional ? 2u << 12 : 0u);
    }
};

static constexpr DpHardware kDpPorts[] = {
    {0xb8c000, 0xfd5000, 0xae90000, 0x423b4, 0x423c8, 1u << 13, 0x39000, 0x50000,
     0x8040, 0x8048, 0x8050, 0x8058, 0x8174, 0x8190, 0x81c0, 1, 2, 0, 1u << 24},
    {0xb9c000, 0xfda000, 0xae98000, 0x4289c, 0x428a8, 1u << 17, 0xa1000, 0x2a000,
     0x8064, 0x806c, 0x805c, 0x8074, 0x8208, 0x81d8, 0x8224, 2, 4, 4, 1u << 20},
    {0xb84000, 0xfdf000, 0xae9a000, 0x4213c, 0x42148, 1u << 11, 0xa2000, 0xa3000,
     0x8080, 0x8084, 0x8078, 0x8090, 0x823c, 0x8258, 0x8288, 3, 6, 6, 1u << 16},
};
static constexpr uint32_t kPortCount = sizeof(kDpPorts) / sizeof(kDpPorts[0]);

static inline uint32_t displayUsbBus(uint32_t connector)
{
    constexpr uint32_t buses[] = {2, 3, 1};
    return connector < kPortCount ? buses[connector] : 0;
}

static inline bool displayUsbPolling(uint32_t state)
{
    return (state & 0x1003fbu) == 0x2e1u;
}

static inline bool displayUsbNeedsReset(uint32_t state)
{
    return displayUsbPolling(state) && (state & (1u << 17));
}

static inline bool displayUsbEnabled(uint32_t state)
{
    return (state & 0x10021bu) == 0x203u;
}

static constexpr uint32_t kClkEnableBit           = (1u << 0);
static constexpr uint32_t kClkOffBit              = (1u << 31);
static constexpr uint32_t kRcgUpdateBit           = (1u << 0);
static constexpr uint32_t kGdscSwCollapseBit      = (1u << 0);
static constexpr uint32_t kGdscPwrOnBit           = (1u << 31);

// PS8830 I2C address & QMP PHY sub-block / USB3_DP_COM offsets
static constexpr uint8_t  kPs8830I2cAddr          = 0x08u;
static constexpr uint32_t kQmpComPhyModeCtrl      = 0x0000u; // 0x01=USB3, 0x02=DP only, 0x03=USB3+DP Combo
static constexpr uint32_t kQmpComSwReset          = 0x0004u;
static constexpr uint32_t kQmpComPowerDownCtrl    = 0x0008u;
static constexpr uint32_t kQmpComSwiCtrl          = 0x000Cu;
static constexpr uint32_t kQmpComTypecCtrl        = 0x0010u; // 0x02=Normal, 0x03=Flipped
static constexpr uint32_t kQmpComResetOvrdCtrl    = 0x001Cu;
static constexpr uint32_t kQmpDpSerdesOff         = 0x2000u;
static constexpr uint32_t kQmpDpPhyOff            = 0x2200u;

// GENI I2C minimal register offsets (matches native-input/geni-i2c.h)
static constexpr uint32_t kGeniStatus             = 0x040u;
static constexpr uint32_t kGeniSerMClkCfg         = 0x048u;
static constexpr uint32_t kGeniFwRevisionRo       = 0x068u;
static constexpr uint32_t kGeniDmaModeEn          = 0x258u;
static constexpr uint32_t kGeniTxPackingCfg0      = 0x260u;
static constexpr uint32_t kGeniTxTransLen         = 0x26Cu;
static constexpr uint32_t kGeniRxTransLen         = 0x270u;
static constexpr uint32_t kGeniRxPackingCfg0      = 0x284u;
static constexpr uint32_t kGeniMCmd0              = 0x600u;
static constexpr uint32_t kGeniMCmdCtrl           = 0x604u;
static constexpr uint32_t kGeniMIrqStatus         = 0x610u;
static constexpr uint32_t kGeniMIrqEn             = 0x614u;
static constexpr uint32_t kGeniMIrqClear          = 0x618u;
static constexpr uint32_t kGeniTxFifo             = 0x700u;
static constexpr uint32_t kGeniRxFifo             = 0x780u;
static constexpr uint32_t kGeniTxFifoStatus       = 0x800u;
static constexpr uint32_t kGeniRxFifoStatus       = 0x804u;
static constexpr uint32_t kGeniIos                = 0x908u;

// DP controller AHB + AUX offsets (same IP layout as eDP 0x0AEA0000)
static constexpr uint32_t kDpAhbHwVer             = 0x000u;
static constexpr uint32_t kDpAhbIntrStatus        = 0x020u;
static constexpr uint32_t kDpAuxCtrl              = 0x230u;
static constexpr uint32_t kDpAuxData              = 0x234u;
static constexpr uint32_t kDpAuxTransCtrl         = 0x238u;
static constexpr uint32_t kDpAuxTimeoutCount      = 0x23Cu;
static constexpr uint32_t kDpAuxLimits            = 0x240u;
static constexpr uint32_t kDpPhyAuxIntrClear      = 0x24Cu; /* write-only: 0x1f, 0x9f, 0 */
static constexpr uint32_t kDpPhyAuxIntrStatus     = 0x2BCu;

static constexpr uint32_t kDpAuxCtrlEnable        = (1u << 0);
static constexpr uint32_t kDpAuxCtrlReset         = (1u << 1);
static constexpr uint32_t kDpAuxDataRead          = (1u << 0);
static constexpr uint32_t kDpAuxDataIdxWr         = (1u << 31);
static constexpr uint32_t kDpAuxTransI2c          = (1u << 8);
static constexpr uint32_t kDpAuxTransGo           = (1u << 9);
/* 5.40g: verified against this host's msm.ko (msm_dp_aux_write: 0x100|0x400 when
 * no_send_addr, ubfiz #11 for no_send_stop). 5.40f notes had the two swapped. */
static constexpr uint32_t kDpAuxTransNoSendAddr   = (1u << 10);
static constexpr uint32_t kDpAuxTransNoSendStop   = (1u << 11);

static constexpr uint32_t kDpIntrMaskAll          = 0x24924924u;
static constexpr uint32_t kDpIntrAuxDone          = (1u << 3);
static constexpr uint32_t kDpIntrWrongAddr        = (1u << 6);
static constexpr uint32_t kDpIntrTimeout          = (1u << 9);
static constexpr uint32_t kDpIntrNackDefer        = (1u << 12);
static constexpr uint32_t kDpIntrWrongCnt         = (1u << 15);
static constexpr uint32_t kDpIntrI2cNack          = (1u << 18);
static constexpr uint32_t kDpIntrI2cDefer         = (1u << 21);
static constexpr uint32_t kDpIntrAuxErr           = (1u << 27);
static constexpr uint32_t kDpIntrAny              =
    kDpIntrAuxDone | kDpIntrWrongAddr | kDpIntrTimeout | kDpIntrNackDefer |
    kDpIntrWrongCnt | kDpIntrI2cNack | kDpIntrI2cDefer | kDpIntrAuxErr;

// DP AUX request command nibbles
static constexpr uint8_t  kAuxI2cWrMot            = 0x4u;
static constexpr uint8_t  kAuxI2cWr               = 0x0u;
static constexpr uint8_t  kAuxI2cRdMot            = 0x5u;
static constexpr uint8_t  kAuxI2cRd               = 0x1u;
static constexpr uint8_t  kAuxNativeWr            = 0x8u;
static constexpr uint8_t  kAuxNativeRd            = 0x9u;
static constexpr uint8_t  kEdidI2cAddr            = 0x50u;

static inline bool desktopPort(const PanPortInfo &port)
{
    return port.valid && port.mux == 2u && port.svid == 0xff01u && port.hpd &&
           (port.pinAssign == 3u || port.pinAssign == 5u);
}

struct DpConnectors {
#if X1E_USB4_HANDOFF
    bool reserved = false;
    uint32_t reservedMask = 0u;     /* legacy single-port experiment: held until reboot */
    bool permanent(uint32_t index) const {
        return (reserved && index == x1e_usb4::kReservedPort) ||
               (index < kPortCount && ((reservedMask >> index) & 1u) != 0u);
    }
#else
    bool permanent(uint32_t) const { return false; }
#endif
    uint32_t claimed = 0u;          /* ports the USB4 driver is driving right now */
    uint32_t words[kPortCount] = {};
    uint32_t selection = 0;

    bool excludes(uint32_t index) const {
        return permanent(index) ||
               (index < kPortCount && ((__atomic_load_n(&claimed, __ATOMIC_ACQUIRE) >> index) & 1u) != 0u);
    }
    bool eligible(uint32_t index, const PanPortInfo &port) const { return desktopPort(port) && !excludes(index); }

    PanPortInfo info(uint32_t index) const {
        return unpackPort(__atomic_load_n(&words[index], __ATOMIC_ACQUIRE));
    }
    uint32_t request() const { return __atomic_load_n(&selection, __ATOMIC_ACQUIRE) & 255u; }
    uint32_t changes() const { return __atomic_load_n(&selection, __ATOMIC_ACQUIRE) >> 8; }
    uint32_t candidate() const {
        const uint32_t code = request();
        return code ? (code - 1u) / 2u : kPortCount;
    }
    void update(uint32_t index, uint32_t word, bool restarting = false) {
        if (index >= kPortCount) return;
        if (permanent(index)) return;
        const auto incoming = unpackPort(word);
        const auto active = info(index);
        if (restarting && index == candidate() && desktopPort(active) && incoming.valid &&
            incoming.mux == 1 && incoming.svid == 0xff00 && incoming.orientation == active.orientation)
            return;
        const uint32_t previous = __atomic_exchange_n(&words[index], word, __ATOMIC_ACQ_REL);
        if (previous == word) return;
        const uint32_t current = candidate();
        if (current < kPortCount && index != current &&
            (!eligible(index, incoming) || eligible(index, unpackPort(previous)))) return;
        select(index);
    }
    /* USB4 may take a port only while it is not presenting DP Alt Mode. The caller checks that the DP
     * hardware on it is released. Same writer lock as update(). */
    bool claim(uint32_t index) {
        if (index >= kPortCount) return false;
        if (excludes(index)) return true;
        if (desktopPort(info(index)) || candidate() == index) return false;
        __atomic_fetch_or(&claimed, 1u << index, __ATOMIC_ACQ_REL);
        return true;
    }
    void release(uint32_t index) {
        if (index >= kPortCount) return;
        const uint32_t before = __atomic_fetch_and(&claimed, ~(1u << index), __ATOMIC_ACQ_REL);
        if (((before >> index) & 1u) && candidate() == kPortCount && eligible(index, info(index))) select(index);
    }

private:
    void select(uint32_t index) {
        const uint32_t current = candidate();
        uint32_t chosen = index;
        if (!eligible(chosen, info(chosen))) {
            for (chosen = 0; chosen < kPortCount && !eligible(chosen, info(chosen)); ++chosen) {}
        }
        if (chosen == kPortCount && current == kPortCount) return;
        const uint32_t code = chosen < kPortCount ? 1u + 2u * chosen + info(chosen).orientation : 0u;
        __atomic_store_n(&selection, ((changes() + 1u) << 8) | code, __ATOMIC_RELEASE);
    }
};

struct EdidSummary {
    bool     valid = false;
    char     mfg[4] = {};
    uint16_t product = 0;
    uint32_t pixelClkKhz = 0;
    uint16_t hActive = 0;
    uint16_t hBlank = 0;
    uint16_t vActive = 0;
    uint16_t vBlank = 0;
    uint32_t refreshMilliHz = 0;
    char     monitorName[14] = {};
    /* 5.42: sync details of the preferred DTD */
    uint16_t hFrontPorch = 0, hSyncWidth = 0, vFrontPorch = 0, vSyncWidth = 0;
    bool     hSyncNeg = false, vSyncNeg = false;
};

struct MmioOps {
    void *ctx = nullptr;
    uint32_t (*rd32)(void *ctx, uint32_t off) = nullptr;
    void (*wr32)(void *ctx, uint32_t off, uint32_t val) = nullptr;
    void (*delayUs)(void *ctx, uint32_t us) = nullptr;
};

// ============================================================================
// Pure protocol helpers (host-testable without kernel headers)
// ============================================================================
static inline bool ps8830Encode(uint8_t orientation, uint8_t mux, uint8_t pinAssign,
                                uint16_t svid, bool hpd, uint8_t outRegs[3])
{
    (void)hpd;
    // DP 快照没有 PAN 线缆字段，不能据此生成 USB4 / TBT3 设置。
    if (!outRegs || mux >= 4u) return false;
    if (mux == 0u) {
        outRegs[0] = 0x00u;
        outRegs[1] = 0x00u;
        outRegs[2] = 0x00u;
        return true;
    }

    const uint8_t base = (orientation == 1u) ? 0x03u : 0x01u;
    if (svid == 0xFF01u && (mux == 2u || mux == 3u)) {
        if (pinAssign == 4u || pinAssign == 6u) {
            /* Pin D / F: 2-lane DP + USB3 */
            outRegs[0] = static_cast<uint8_t>(base | 0x20u);
            outRegs[1] = 0x87u;
            outRegs[2] = 0x00u;
        } else if (pinAssign == 3u || pinAssign == 5u) {
            /* Pin C / E: 4-lane DP */
            outRegs[0] = base;
            outRegs[1] = 0x87u;
            outRegs[2] = 0x00u;
        } else {
            outRegs[0] = base;
            outRegs[1] = 0x81u;
            outRegs[2] = 0x00u;
        }
        return true;
    }

    /* Pure USB3 mode */
    outRegs[0] = static_cast<uint8_t>(base | 0x20u);
    outRegs[1] = 0x00u;
    outRegs[2] = 0x00u;
    return true;
}

static inline bool auxCmdIsI2c(uint8_t cmd) { return (cmd & 0x8u) == 0u; }
static inline bool auxCmdIsRead(uint8_t cmd) { return (cmd & 0x1u) != 0u; }

/* AUX TRANS_CTRL value for one transaction (Qualcomm DP AUX controller).
 * The controller builds the wire request nibble itself: native vs I2C comes
 * from TRANS_CTRL.I2C, MOT comes from NO_SEND_STOP. Like msm_dp_aux_transfer,
 * every I2C transaction sets NO_SEND_ADDR (the controller never emits its own
 * address-only start), writes keep the bus open (NO_SEND_STOP = MOT) and reads
 * finish with a STOP. */
static inline uint32_t auxTransCtrlFor(uint8_t cmd)
{
    if (!auxCmdIsI2c(cmd)) return kDpAuxTransGo;
    uint32_t v = kDpAuxTransI2c | kDpAuxTransNoSendAddr | kDpAuxTransGo;
    if (!auxCmdIsRead(cmd)) v |= kDpAuxTransNoSendStop;
    return v;
}

/* Header bytes written into AUX_DATA. Byte 0 is NOT the DP request nibble:
 * the Qualcomm controller expects bit4 = read and bits[3:0] = addr[19:16]
 * (same layout msm_dp_aux_write produces). 5.40f wrote 0x40/0x50 for the I2C
 * MOT commands, which the controller never completed (edidRc=-110). */
static inline bool buildAuxHeader(uint8_t cmd, uint32_t addr, uint32_t len, uint8_t outHdr[4])
{
    if (!outHdr) return false;
    const uint8_t rw = auxCmdIsRead(cmd) ? 0x10u : 0x00u;
    if (auxCmdIsI2c(cmd)) {
        if (addr > 0x7Fu || len == 0u || len > 16u) return false;
        outHdr[0] = rw;
        outHdr[1] = 0x00u;
        outHdr[2] = static_cast<uint8_t>(addr & 0x7Fu);
        outHdr[3] = static_cast<uint8_t>(len - 1u);
        return true;
    }
    if (len == 0u || len > 16u) return false;
    outHdr[0] = static_cast<uint8_t>(rw | ((addr >> 16) & 0x0Fu));
    outHdr[1] = static_cast<uint8_t>((addr >> 8) & 0xFFu);
    outHdr[2] = static_cast<uint8_t>(addr & 0xFFu);
    outHdr[3] = static_cast<uint8_t>(len - 1u);
    return true;
}

static inline bool parseEdidBlock0(const uint8_t edid[128], EdidSummary &out, uint32_t timingIndex = 0u,
                                   const uint8_t *extensionTiming = nullptr)
{
    out = EdidSummary{};
    if (!edid) return false;
    static const uint8_t kHeader[8] = {0x00u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x00u};
    if (memcmp(edid, kHeader, sizeof(kHeader)) != 0) return false;

    uint32_t sum = 0u;
    for (uint32_t i = 0; i < 128u; ++i) sum += edid[i];
    if ((sum & 0xFFu) != 0u) return false;

    const uint16_t mfgRaw = static_cast<uint16_t>((uint16_t(edid[8]) << 8) | edid[9]);
    out.mfg[0] = static_cast<char>('A' - 1 + ((mfgRaw >> 10) & 0x1Fu));
    out.mfg[1] = static_cast<char>('A' - 1 + ((mfgRaw >> 5) & 0x1Fu));
    out.mfg[2] = static_cast<char>('A' - 1 + (mfgRaw & 0x1Fu));
    out.mfg[3] = '\0';
    out.product = static_cast<uint16_t>(uint16_t(edid[10]) | (uint16_t(edid[11]) << 8));

    /* Parse preferred DTD at offset 54..71 and monitor name descriptor (0xFC) in 54..125 */
    for (uint32_t idx = 0; idx < 4u; ++idx) {
        const uint8_t *d = extensionTiming && idx == timingIndex ? extensionTiming : edid + 54u + idx * 18u;
        const uint16_t pclk10k = static_cast<uint16_t>(uint16_t(d[0]) | (uint16_t(d[1]) << 8));
        if (pclk10k != 0u && idx == timingIndex && !(d[17] & 0x80u)) {
            out.pixelClkKhz = static_cast<uint32_t>(pclk10k) * 10u;
            out.hActive = static_cast<uint16_t>(d[2] | ((uint16_t(d[4] & 0xF0u)) << 4));
            out.hBlank  = static_cast<uint16_t>(d[3] | ((uint16_t(d[4] & 0x0Fu)) << 8));
            out.vActive = static_cast<uint16_t>(d[5] | ((uint16_t(d[7] & 0xF0u)) << 4));
            out.vBlank  = static_cast<uint16_t>(d[6] | ((uint16_t(d[7] & 0x0Fu)) << 8));
            out.hFrontPorch = static_cast<uint16_t>(d[8] | (uint16_t((d[11] >> 6) & 3u) << 8));
            out.hSyncWidth  = static_cast<uint16_t>(d[9] | (uint16_t((d[11] >> 4) & 3u) << 8));
            out.vFrontPorch = static_cast<uint16_t>((d[10] >> 4) | (uint16_t((d[11] >> 2) & 3u) << 4));
            out.vSyncWidth  = static_cast<uint16_t>((d[10] & 0x0Fu) | (uint16_t(d[11] & 3u) << 4));
            /* Digital separate sync (bits 4:3 = 11): bit2 = V+, bit1 = H+ */
            if ((d[17] & 0x18u) == 0x18u) {
                out.vSyncNeg = (d[17] & 0x04u) == 0u;
                out.hSyncNeg = (d[17] & 0x02u) == 0u;
            }
            const uint64_t hTotal = static_cast<uint64_t>(out.hActive) + out.hBlank;
            const uint64_t vTotal = static_cast<uint64_t>(out.vActive) + out.vBlank;
            if (hTotal > 0ULL && vTotal > 0ULL) {
                out.refreshMilliHz = static_cast<uint32_t>(
                    (static_cast<uint64_t>(out.pixelClkKhz) * 1000000ULL + (hTotal * vTotal) / 2ULL) /
                    (hTotal * vTotal));
            }
        } else if (pclk10k == 0u && d[2] == 0u && d[3] == 0xFCu) {
            uint32_t w = 0u;
            for (uint32_t k = 0; k < 13u; ++k) {
                const uint8_t ch = d[5u + k];
                if (ch == '\n' || ch == '\r' || ch == 0u) break;
                out.monitorName[w++] = (ch >= 0x20u && ch < 0x7Fu) ? static_cast<char>(ch) : ' ';
            }
            while (w > 0u && out.monitorName[w - 1u] == ' ') --w;
            out.monitorName[w] = '\0';
        }
    }
    out.valid = (out.hActive > 0u && out.vActive > 0u);
    return out.valid;
}

// ============================================================================
// Polled GENI I2C & DP AUX helpers (via MmioOps so host tests can mock MMIO)
// ============================================================================
static inline int geniI2cWaitIdle(const MmioOps &io, uint32_t timeoutUs)
{
    for (uint32_t e = 0; e <= timeoutUs; e += 10u) {
        const uint32_t st = io.rd32(io.ctx, kGeniStatus);
        if ((st & 0x1001u) == 0u) return 0; /* M_ACTIVE | S_ACTIVE == 0 */
        io.delayUs(io.ctx, 10u);
    }
    return -110;
}

static inline void geniI2cAbort(const MmioOps &io)
{
    io.wr32(io.ctx, kGeniMIrqClear, 0xFFFFFFFFu);
    io.wr32(io.ctx, kGeniMCmdCtrl, (1u << 2)); /* CANCEL */
    for (uint32_t i = 0; i < 100u; ++i) {
        if (io.rd32(io.ctx, kGeniMIrqStatus) & (1u << 4)) break;
        io.delayUs(io.ctx, 10u);
    }
    if (io.rd32(io.ctx, kGeniStatus) & 0x1u) {
        io.wr32(io.ctx, kGeniMCmdCtrl, (1u << 1)); /* ABORT */
        for (uint32_t i = 0; i < 100u; ++i) {
            if (io.rd32(io.ctx, kGeniMIrqStatus) & (1u << 5)) break;
            io.delayUs(io.ctx, 10u);
        }
    }
    io.wr32(io.ctx, kGeniMIrqClear, 0xFFFFFFFFu);
}

static inline int geniI2cXfer(const MmioOps &io, uint8_t addr,
                              const uint8_t *tx, uint32_t txLen,
                              uint8_t *rx, uint32_t rxLen)
{
    if (!io.rd32 || !io.wr32 || !io.delayUs || addr > 0x7Fu) return -22;
    if ((txLen > 0u && (!tx || txLen > 16u)) || (rxLen > 0u && (!rx || rxLen > 16u))) return -22;
    if (txLen == 0u && rxLen == 0u) return -22;

    const uint32_t proto = (io.rd32(io.ctx, kGeniFwRevisionRo) >> 8) & 0xFFu;
    if (proto != 3u) return -19; /* Not I2C firmware */
    if (io.rd32(io.ctx, kGeniDmaModeEn) & 1u) return -95; /* Require FIFO mode */
    if (geniI2cWaitIdle(io, 2000u) != 0) return -16;

    const uint32_t savedEn = io.rd32(io.ctx, kGeniMIrqEn);
    io.wr32(io.ctx, kGeniMIrqEn, 0u);
    io.wr32(io.ctx, kGeniMIrqClear, 0xFFFFFFFFu);

    constexpr uint32_t kErrMask = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 9) |
                                  (1u << 10) | (1u << 12) | (1u << 13) | (0x33u << 24);
    int rc = 0;

    if (txLen > 0u) {
        io.wr32(io.ctx, kGeniTxTransLen, txLen);
        const uint32_t cmd = (1u << 27) | (uint32_t(addr) << 9) | ((rxLen > 0u) ? (1u << 2) : 0u);
        io.wr32(io.ctx, kGeniMCmd0, cmd);
        uint32_t w = 0u;
        for (uint32_t i = 0; i < txLen; i += 4u) {
            w = 0u;
            for (uint32_t b = 0; b < 4u && (i + b) < txLen; ++b)
                w |= uint32_t(tx[i + b]) << (8u * b);
            io.wr32(io.ctx, kGeniTxFifo, w);
        }
        bool done = false;
        for (uint32_t t = 0; t < 1000u; ++t) {
            const uint32_t irq = io.rd32(io.ctx, kGeniMIrqStatus);
            if (irq & kErrMask) { rc = (irq & (1u << 10)) ? -6 : -5; break; }
            if (irq & 1u) { done = true; break; }
            io.delayUs(io.ctx, 10u);
        }
        if (rc == 0 && !done) rc = -110;
        io.wr32(io.ctx, kGeniMIrqClear, 0xFFFFFFFFu);
        if (rc != 0) {
            geniI2cAbort(io);
            io.wr32(io.ctx, kGeniMIrqEn, savedEn);
            return rc;
        }
    }

    if (rxLen > 0u) {
        io.wr32(io.ctx, kGeniRxTransLen, rxLen);
        io.wr32(io.ctx, kGeniMCmd0, (2u << 27) | (uint32_t(addr) << 9));
        uint32_t got = 0u;
        bool done = false;
        for (uint32_t t = 0; t < 1000u; ++t) {
            const uint32_t rfs = io.rd32(io.ctx, kGeniRxFifoStatus);
            uint32_t wc = rfs & 0x01FFFFFFu;
            while (wc > 0u && got < rxLen) {
                const uint32_t word = io.rd32(io.ctx, kGeniRxFifo);
                for (uint32_t b = 0; b < 4u && got < rxLen; ++b)
                    rx[got++] = static_cast<uint8_t>((word >> (8u * b)) & 0xFFu);
                --wc;
            }
            const uint32_t irq = io.rd32(io.ctx, kGeniMIrqStatus);
            if (irq & kErrMask) { rc = (irq & (1u << 10)) ? -6 : -5; break; }
            if ((irq & 1u) && got >= rxLen) { done = true; break; }
            io.delayUs(io.ctx, 10u);
        }
        if (rc == 0 && (!done || got < rxLen)) rc = -110;
        io.wr32(io.ctx, kGeniMIrqClear, 0xFFFFFFFFu);
        if (rc != 0) geniI2cAbort(io);
    }

    io.wr32(io.ctx, kGeniMIrqEn, savedEn);
    return rc;
}

static inline void dpAuxClearPhyIntr(const MmioOps &io)
{
    /* Same sequence msm_dp_aux_clear_hw_interrupts uses on PHY_AUX_INTERRUPT_CLEAR. */
    (void)io.rd32(io.ctx, kDpPhyAuxIntrStatus);
    io.wr32(io.ctx, kDpPhyAuxIntrClear, 0x1Fu);
    io.wr32(io.ctx, kDpPhyAuxIntrClear, 0x9Fu);
    io.wr32(io.ctx, kDpPhyAuxIntrClear, 0x00u);
}

static inline void dpAuxReset(const MmioOps &io)
{
    const uint32_t c = io.rd32(io.ctx, kDpAuxCtrl);
    io.wr32(io.ctx, kDpAuxCtrl, c | kDpAuxCtrlReset);
    io.delayUs(io.ctx, 1000u);
    io.wr32(io.ctx, kDpAuxCtrl, c & ~kDpAuxCtrlReset);
}

/* Equivalent of msm_dp_aux_init: reset, max out TIMEOUT_COUNT/AUX_LIMITS, enable. */
static inline void dpAuxInit(const MmioOps &io)
{
    if (!io.rd32 || !io.wr32 || !io.delayUs) return;
    dpAuxReset(io);
    io.wr32(io.ctx, kDpAuxTimeoutCount, 0xFFFFu);
    io.wr32(io.ctx, kDpAuxLimits, 0xFFFFu);
    const uint32_t c = io.rd32(io.ctx, kDpAuxCtrl);
    io.wr32(io.ctx, kDpAuxCtrl, (c & ~kDpAuxCtrlReset) | kDpAuxCtrlEnable);
    io.delayUs(io.ctx, 50u);
    dpAuxClearPhyIntr(io);
}

static inline int dpAuxTransfer(const MmioOps &io, uint8_t cmd, uint32_t addr,
                                uint8_t *buf, uint32_t len, bool isI2c,
                                uint32_t *outIntr = nullptr)
{
    if (!io.rd32 || !io.wr32 || !io.delayUs) return -22;
    if (isI2c != auxCmdIsI2c(cmd)) return -22;
    uint8_t hdr[4] = {};
    if (!buildAuxHeader(cmd, addr, len, hdr)) return -22;
    if (!buf) return -22;

    const uint32_t ctrl = io.rd32(io.ctx, kDpAuxCtrl);
    if ((ctrl & kDpAuxCtrlEnable) == 0u) dpAuxInit(io);

    const bool isRead = auxCmdIsRead(cmd);
    const uint32_t goVal = auxTransCtrlFor(cmd);
    int rc = -1;
    int defers = 0;
    for (int attempt = 0; attempt < 7; ++attempt) {
        const uint32_t st = io.rd32(io.ctx, kDpAhbIntrStatus);
        const uint32_t pend = st & kDpIntrAny;
        if (pend) io.wr32(io.ctx, kDpAhbIntrStatus, (st & kDpIntrMaskAll) | (pend << 1));

        /* Header (+ payload for writes); INDEX_WRITE only on the first word. */
        for (uint32_t i = 0; i < 4u; ++i)
            io.wr32(io.ctx, kDpAuxData, (uint32_t(hdr[i]) << 8) | (i == 0u ? kDpAuxDataIdxWr : 0u));
        if (!isRead) {
            for (uint32_t i = 0; i < len; ++i)
                io.wr32(io.ctx, kDpAuxData, uint32_t(buf[i]) << 8);
        }

        io.wr32(io.ctx, kDpAuxTransCtrl, 0u);
        dpAuxClearPhyIntr(io);
        io.wr32(io.ctx, kDpAuxTransCtrl, goVal);

        uint32_t got = 0u;
        for (int poll = 0; poll < 500; ++poll) {
            got = io.rd32(io.ctx, kDpAhbIntrStatus);
            if (got & kDpIntrAny) break;
            io.delayUs(io.ctx, 20u);
        }
        if (outIntr) *outIntr = got;
        const uint32_t ack = got & kDpIntrAny;
        if (ack) io.wr32(io.ctx, kDpAhbIntrStatus, (got & kDpIntrMaskAll) | (ack << 1));

        /* msm_dp_aux_clear_trans: reads drop only GO, writes zero the register. */
        if (isRead) {
            io.wr32(io.ctx, kDpAuxTransCtrl, io.rd32(io.ctx, kDpAuxTransCtrl) & ~kDpAuxTransGo);
        } else {
            io.wr32(io.ctx, kDpAuxTransCtrl, 0u);
        }

        const uint32_t errBits = got & (kDpIntrWrongAddr | kDpIntrTimeout | kDpIntrNackDefer |
                                        kDpIntrWrongCnt | kDpIntrI2cNack | kDpIntrI2cDefer | kDpIntrAuxErr);
        if ((got & kDpIntrAuxDone) && errBits == 0u) {
            if (isRead) {
                io.wr32(io.ctx, kDpAuxData, kDpAuxDataIdxWr | kDpAuxDataRead);
                (void)io.rd32(io.ctx, kDpAuxData); /* first word is the reply command byte */
                for (uint32_t i = 0; i < len; ++i)
                    buf[i] = static_cast<uint8_t>((io.rd32(io.ctx, kDpAuxData) >> 8) & 0xFFu);
            }
            return 0;
        }

        if (got & (kDpIntrNackDefer | kDpIntrI2cDefer)) {
            io.delayUs(io.ctx, 500u);
            rc = -11;
            if (++defers < 32) --attempt; /* a busy sink or repeater is not a failed transfer */
            continue;
        }
        if (got & kDpIntrI2cNack) {
            rc = -6; /* I2C NACK: no device at that address; retrying won't help */
            dpAuxClearPhyIntr(io);
            break;
        }
        rc = (got & kDpIntrAny) ? -5 : -110;
        dpAuxInit(io);
    }
    return rc;
}

/* EDID block read over I2C-over-AUX, matching msm's per-chunk pattern:
 * WRITE+MOT offset (NO_SEND_ADDR|NO_SEND_STOP) then READ 16 (NO_SEND_ADDR, STOP). */
static inline int dpAuxReadEdidBlock(const MmioOps &io, uint8_t block, uint8_t out[128],
                                     uint32_t *outIntr = nullptr, uint32_t *outFailPos = nullptr)
{
    if (!out) return -22;
    for (uint32_t pos = 0; pos < 128u; pos += 16u) {
        uint8_t off = static_cast<uint8_t>((uint32_t(block & 1u) * 128u) + pos);
        int rc = dpAuxTransfer(io, kAuxI2cWrMot, kEdidI2cAddr, &off, 1u, true, outIntr);
        if (rc == 0) rc = dpAuxTransfer(io, kAuxI2cRd, kEdidI2cAddr, out + pos, 16u, true, outIntr);
        if (rc != 0) {
            if (outFailPos) *outFailPos = pos;
            return rc;
        }
    }
    return 0;
}

// ============================================================================
// 5.41: QMP Combo PHY0 DP main link + DP0 link training (pure, host-testable)
//
// Register values below are hardware data read from this host's
// phy-qcom-qmp-combo.ko (x1e80100_usb3dpphy_cfg -> qmp_v6_n4_dp_* tables,
// qmp_dp_v5/v6 swing tables, qmp_v6_n4_usb3phy_regs_layout) and msm.ko
// (msm_dp_ctrl_*). Only the register semantics are reused; the sequencing code
// here is written from scratch.
// ============================================================================
struct RegVal { uint16_t off; uint8_t val; };
static constexpr uint32_t kQmpDpTxBlocks[2] = {0x0400u, 0x0A00u}; /* TXA, TXB */

/* Sub-block offsets inside phy@fd5000 (qmp_combo_offsets_v5; dp_txa/dp_txb are 0
 * so DP drives the USB TXA/TXB lane blocks). */
static constexpr uint32_t kQmpTxaOff              = 0x0400u;
static constexpr uint32_t kQmpTxbOff              = 0x0A00u;
/* qmp_v6_n4_usb3phy_regs_layout entries used by the DP path */
static constexpr uint32_t kQmpComResetsmCntrl     = 0x118u; /* serdes */
static constexpr uint32_t kQmpComCReadyStatus     = 0x1F8u;
static constexpr uint32_t kQmpComCmnStatus        = 0x1D0u;
static constexpr uint32_t kQmpDpPhyStatus         = 0x0E4u; /* dp_phy */
static constexpr uint32_t kQmpDpPhyVcoDiv         = 0x070u;
static constexpr uint32_t kQmpTxPolInv            = 0x050u; /* tx lane */
static constexpr uint32_t kQmpTxDrvLvl            = 0x014u;
static constexpr uint32_t kQmpTxEmpPost1Lvl       = 0x00Cu;
static constexpr uint32_t kQmpTxHighzDrvrEn       = 0x04Cu;
static constexpr uint32_t kQmpTxTransceiverBiasEn = 0x048u;
/* DP_PHY common registers */
static constexpr uint32_t kQmpDpPhyCfg            = 0x010u;
static constexpr uint32_t kQmpDpPhyCfg1           = 0x014u;
static constexpr uint32_t kQmpDpPhyPdCtl          = 0x018u;
static constexpr uint32_t kQmpDpPhyMode           = 0x01Cu;
static constexpr uint32_t kQmpDpPhyAuxCfg1        = 0x024u;
static constexpr uint32_t kQmpDpPhyAuxCfg2        = 0x028u;
static constexpr uint32_t kQmpDpPhyTx01LaneCtl    = 0x078u;
static constexpr uint32_t kQmpDpPhyTx23LaneCtl    = 0x09Cu;

static const RegVal kQmpV6N4DpSerdes[] = {
    {0x17C,0x15},{0x110,0x3B},{0x0E4,0x02},{0x0E0,0x0C},{0x0E8,0x06},{0x164,0x30},
    {0x0F4,0x07},{0x078,0x36},{0x074,0x16},{0x070,0x06},{0x088,0x34},{0x090,0x00},
    {0x094,0xC0},{0x174,0x12},{0x0A0,0x3F},{0x0A4,0x00},{0x140,0x00},{0x0BC,0x0A},
    {0x07C,0x14},{0x13C,0x00},{0x0DC,0x17},{0x170,0x0F},
};
static const RegVal kQmpV6N4DpSerdesRbr[] = {
    {0x03C,0x05},{0x088,0x34},{0x120,0x04},{0x098,0x0B},{0x080,0x37},{0x084,0x04},{0x058,0x71},
    {0x05C,0x0C},{0x0C0,0x01},{0x0C4,0x00},{0x0CC,0x6B},{0x0D0,0x02},{0x060,0x92},{0x064,0x01},
};
static const RegVal kQmpV6N4DpSerdesHbr[] = {
    {0x03C,0x03},{0x088,0x34},{0x120,0x08},{0x098,0x0B},{0x080,0x07},{0x084,0x07},{0x058,0x71},
    {0x05C,0x0C},{0x0C0,0x01},{0x0C4,0x00},{0x0CC,0x6B},{0x0D0,0x02},{0x060,0x92},{0x064,0x01},
};
static const RegVal kQmpV6N4DpSerdesHbr2[] = {
    {0x03C,0x01},{0x088,0x46},{0x120,0x08},{0x098,0x05},{0x080,0x0F},{0x084,0x0E},{0x058,0x97},
    {0x05C,0x10},{0x0C0,0x01},{0x0C4,0x00},{0x0CC,0x6B},{0x0D0,0x02},{0x060,0x18},{0x064,0x02},
};
static const RegVal kQmpV6N4DpSerdesHbr3[] = {
    {0x03C,0x00},{0x088,0x34},{0x120,0x08},{0x098,0x0B},{0x080,0x17},{0x084,0x15},{0x058,0x71},
    {0x05C,0x0C},{0x0C0,0x01},{0x0C4,0x00},{0x0CC,0x6B},{0x0D0,0x02},{0x060,0x92},{0x064,0x01},
};
static const RegVal kQmpV6N4DpTx[] = {
    {0x0B0,0x40},{0x020,0x00},{0x0E4,0xFF},{0x008,0x0F},{0x01C,0x03},
    {0x0AC,0x0F},{0x054,0x00},{0x030,0x11},{0x034,0x11},{0x0D8,0x01},
};
/* [voltage][pre-emphasis]; 0xFF = not allowed. hbr/rbr = qmp_dp_v6_*, hbr2/hbr3 = qmp_dp_v5_* */
static const uint8_t kDpSwingLo[4][4] = {{0x27,0x2F,0x36,0x3F},{0x31,0x3E,0x3F,0xFF},{0x36,0x3F,0xFF,0xFF},{0x3F,0xFF,0xFF,0xFF}};
static const uint8_t kDpPreLo[4][4]   = {{0x20,0x2D,0x34,0x3A},{0x20,0x2E,0x35,0xFF},{0x20,0x2E,0xFF,0xFF},{0x22,0xFF,0xFF,0xFF}};
static const uint8_t kDpSwingHi[4][4] = {{0x22,0x32,0x36,0x3A},{0x29,0x39,0x3F,0xFF},{0x30,0x3F,0xFF,0xFF},{0x3F,0xFF,0xFF,0xFF}};
static const uint8_t kDpPreHi[4][4]   = {{0x20,0x2C,0x35,0x3B},{0x22,0x2E,0x36,0xFF},{0x22,0x31,0xFF,0xFF},{0x24,0xFF,0xFF,0xFF}};

/* DP controller link block (0x400) and AHB registers (msm dp_reg.h layout, verified in msm.ko) */
static constexpr uint32_t kDpMainlinkCtrl         = 0x400u;
static constexpr uint32_t kDpMainlinkFbBoundarySel = 1u << 25;
static constexpr uint32_t kDpStateCtrl            = 0x404u;
static constexpr uint32_t kDpConfigurationCtrl    = 0x408u;
static constexpr uint32_t kDpLaneMapping          = 0x438u;
static constexpr uint32_t kDpMainlinkReady        = 0x440u;

static constexpr uint32_t kPhyErrNone = 0, kPhyErrCReady = 1, kPhyErrCmn = 2, kPhyErrStatus0 = 3,
                          kPhyErrStatus1 = 4, kPhyErrFinal = 5, kPhyErrRate = 6;

struct DpRate {
    uint16_t mbps;      /* per lane: 1620 / 2700 / 5400 / 8100 */
    uint8_t  bwCode;    /* DPCD 0x100 */
    uint8_t  vcoDiv;    /* DP_PHY VCO_DIV */
    uint32_t linkKhz;   /* PHY link clock = mbps * 100 kHz */
    uint32_t vcoDivKhz; /* PHY vco_div clock fed to DISP_CC pixel RCG */
};

static inline bool dpRateFor(uint16_t mbps, DpRate &out)
{
    switch (mbps) {
    case 1620: out = {1620, 0x06, 1, 162000, 810000}; return true;
    case 2700: out = {2700, 0x0A, 1, 270000, 1350000}; return true;
    case 5400: out = {5400, 0x14, 2, 540000, 1350000}; return true;
    case 8100: out = {8100, 0x1E, 0, 810000, 1350000}; return true;
    default: return false;
    }
}

static inline void phyWriteTbl(const MmioOps &io, uint32_t base, const RegVal *t, size_t n)
{
    for (size_t i = 0; i < n; ++i) io.wr32(io.ctx, base + t[i].off, t[i].val);
}

static inline bool phyPoll(const MmioOps &io, uint32_t off, uint32_t bit, uint32_t timeoutUs, uint32_t *last)
{
    uint32_t v = 0u;
    for (uint32_t e = 0; e <= timeoutUs; e += 100u) {
        v = io.rd32(io.ctx, off);
        if (v & bit) { if (last) *last = v; return true; }
        io.delayUs(io.ctx, 100u);
    }
    if (last) *last = v;
    return false;
}

/* Swing/pre-emphasis for the active lanes (qmp_combo_configure_dp_swing). */
static inline bool qmpDpSetSwing(const MmioOps &io, uint16_t mbps, uint8_t v, uint8_t p)
{
    if (v > 3u || p > 3u) return false;
    const bool hi = mbps > 2700u;
    const uint8_t sw = hi ? kDpSwingHi[v][p] : kDpSwingLo[v][p];
    const uint8_t pe = hi ? kDpPreHi[v][p] : kDpPreLo[v][p];
    if (sw == 0xFFu || pe == 0xFFu) return false;
    for (uint32_t tx : kQmpDpTxBlocks) {
        io.wr32(io.ctx, tx + kQmpTxDrvLvl, uint32_t(sw) | 0x20u);
        io.wr32(io.ctx, tx + kQmpTxEmpPost1Lvl, uint32_t(pe) | 0x20u);
    }
    return true;
}

struct PhyBringUp {
    uint32_t err = kPhyErrNone;
    uint32_t cReady = 0u, cmn = 0u, status = 0u;
};

/* DP main-link power-on for 4 lanes, normal or flipped orientation
 * (qmp_combo_dp_power_on -> serdes_init, tx tables, v4 configure_dp_tx,
 * v4 configure_dp_phy incl. v3 configure_dp_clocks). COM must already be in
 * DP mode and AUX initialised (ctrl=3). */
static inline PhyBringUp qmpDpPhyPowerOn(const MmioOps &io, const DpRate &r, uint8_t lanes, bool flipped)
{
    PhyBringUp res{};
    const uint32_t S = kQmpDpSerdesOff, P = kQmpDpPhyOff;
    phyWriteTbl(io, S, kQmpV6N4DpSerdes, sizeof(kQmpV6N4DpSerdes) / sizeof(RegVal));
    if (r.mbps == 1620) phyWriteTbl(io, S, kQmpV6N4DpSerdesRbr, 14);
    else if (r.mbps == 2700) phyWriteTbl(io, S, kQmpV6N4DpSerdesHbr, 14);
    else if (r.mbps == 5400) phyWriteTbl(io, S, kQmpV6N4DpSerdesHbr2, 14);
    else if (r.mbps == 8100) phyWriteTbl(io, S, kQmpV6N4DpSerdesHbr3, 14);
    else { res.err = kPhyErrRate; return res; }
    phyWriteTbl(io, kQmpTxaOff, kQmpV6N4DpTx, sizeof(kQmpV6N4DpTx) / sizeof(RegVal));
    phyWriteTbl(io, kQmpTxbOff, kQmpV6N4DpTx, sizeof(kQmpV6N4DpTx) / sizeof(RegVal));

    /* configure_dp_tx: defaults, then swing level 0/0 */
    for (uint32_t tx : kQmpDpTxBlocks) {
        io.wr32(io.ctx, tx + kQmpTxDrvLvl, 0x27u);
        io.wr32(io.ctx, tx + kQmpTxEmpPost1Lvl, 0x20u);
    }
    (void)qmpDpSetSwing(io, r.mbps, 0u, 0u);

    /* configure_dp_phy_common */
    io.wr32(io.ctx, P + kQmpDpPhyCfg1, 0x0Fu);
    uint32_t pd = (lanes == 4u) ? 0x7Du : 0x75u;
    if (flipped && lanes != 4u) pd = 0x6Du;
    io.wr32(io.ctx, P + kQmpDpPhyPdCtl, pd);
    io.wr32(io.ctx, P + kQmpDpPhyMode, flipped ? 0x4Cu : 0x5Cu);
    io.wr32(io.ctx, P + kQmpDpPhyAuxCfg1, 0x13u);
    io.wr32(io.ctx, P + kQmpDpPhyAuxCfg2, 0xA4u);
    io.wr32(io.ctx, P + kQmpDpPhyTx01LaneCtl, 0x05u);
    io.wr32(io.ctx, P + kQmpDpPhyTx23LaneCtl, 0x05u);
    io.wr32(io.ctx, P + kQmpDpPhyVcoDiv, r.vcoDiv);
    static const uint32_t kCfgSeq[4] = {0x01u, 0x05u, 0x01u, 0x09u};
    for (uint32_t v : kCfgSeq) io.wr32(io.ctx, P + kQmpDpPhyCfg, v);
    io.wr32(io.ctx, S + kQmpComResetsmCntrl, 0x20u);
    if (!phyPoll(io, S + kQmpComCReadyStatus, 1u, 10000u, &res.cReady)) { res.err = kPhyErrCReady; return res; }
    if (!phyPoll(io, S + kQmpComCmnStatus, 1u, 10000u, &res.cmn)) { res.err = kPhyErrCmn; return res; }
    (void)phyPoll(io, S + kQmpComCmnStatus, 2u, 10000u, &res.cmn);

    io.wr32(io.ctx, P + kQmpDpPhyCfg, 0x19u);
    if (!phyPoll(io, P + kQmpDpPhyStatus, 1u, 10000u, &res.status)) { res.err = kPhyErrStatus0; return res; }
    if (!phyPoll(io, P + kQmpDpPhyStatus, 2u, 10000u, &res.status)) { res.err = kPhyErrStatus1; return res; }

    /* v4 lane bias / driver enables (4 lanes: both blocks fully on) */
    uint8_t drvr0 = 0x10u, drvr1 = 0x10u, bias0 = 0x3Fu, bias1 = 0x3Fu;
    if (lanes == 2u) { bias0 = flipped ? 0x3Fu : 0x15u; bias1 = flipped ? 0x15u : 0x3Fu; }
    else if (lanes == 1u) {
        bias0 = flipped ? 0x3Eu : 0x15u; bias1 = flipped ? 0x15u : 0x3Eu;
        drvr0 = flipped ? 0x13u : 0x10u; drvr1 = flipped ? 0x10u : 0x13u;
    }
    io.wr32(io.ctx, kQmpTxaOff + kQmpTxHighzDrvrEn, drvr0);
    io.wr32(io.ctx, kQmpTxaOff + kQmpTxTransceiverBiasEn, bias0);
    io.wr32(io.ctx, kQmpTxbOff + kQmpTxHighzDrvrEn, drvr1);
    io.wr32(io.ctx, kQmpTxbOff + kQmpTxTransceiverBiasEn, bias1);
    io.wr32(io.ctx, P + kQmpDpPhyCfg, 0x18u);
    io.delayUs(io.ctx, 2000u);
    io.wr32(io.ctx, P + kQmpDpPhyCfg, 0x19u);
    if (!phyPoll(io, P + kQmpDpPhyStatus, 2u, 10000u, &res.status)) { res.err = kPhyErrFinal; return res; }
    for (uint32_t tx : kQmpDpTxBlocks) {
        io.wr32(io.ctx, tx + kQmpTxPolInv, 0x0Au);
        io.wr32(io.ctx, tx + kQmpTxDrvLvl, 0x27u);
        io.wr32(io.ctx, tx + kQmpTxEmpPost1Lvl, 0x20u);
    }
    return res;
}

/* M/N for an RCG with 16-bit MND: rate = parent * m / n. Exact when the reduced
 * fraction fits, else best approximation with n <= 0xFFFF. */
static inline bool rcgComputeMn(uint32_t parentKhz, uint32_t targetKhz, uint32_t &m, uint32_t &n)
{
    if (parentKhz == 0u || targetKhz == 0u || targetKhz > parentKhz) return false;
    uint32_t a = targetKhz, b = parentKhz;
    while (b) { const uint32_t t = a % b; a = b; b = t; }
    m = targetKhz / a; n = parentKhz / a;
    if (n <= 0xFFFFu) return true;
    /* Best rational approximation (continued fractions) bounded by n <= 0xFFFF */
    uint64_t p0 = 0, q0 = 1, p1 = 1, q1 = 0, num = targetKhz, den = parentKhz;
    while (den) {
        const uint64_t aq = num / den;
        const uint64_t p2 = aq * p1 + p0, q2 = aq * q1 + q0;
        if (q2 > 0xFFFFu) break;
        p0 = p1; q0 = q1; p1 = p2; q1 = q2;
        const uint64_t t = num - aq * den; num = den; den = t;
    }
    if (q1 == 0u || p1 == 0u) return false;
    m = static_cast<uint32_t>(p1); n = static_cast<uint32_t>(q1);
    return true;
}

/* The PHY always spreads the link clock down (kQmpV6N4DpSerdes* SSC), by 0.223 % on average: a 120.000 Hz mode was
 * measured at 119.732 Hz on HBR3. macOS paces frames by the advertised rate, so the pixel M/N makes up for it. */
static constexpr uint32_t kDpSpreadPpm = 2235u;
static constexpr uint32_t dpSpreadKhz(uint32_t khz)
{
    return khz + static_cast<uint32_t>((uint64_t(khz) * kDpSpreadPpm + 500000u) / 1000000u);
}

static inline bool dpPixelMn(uint32_t parentKhz, uint32_t pclkKhz, uint32_t &m, uint32_t &n)
{
    return rcgComputeMn(parentKhz, dpSpreadKhz(pclkKhz), m, n);
}

/* ---- MDP clock: DISP_CC PLL0 (Lucid OLE) through the mdss_mdp RCG ---- */
static constexpr uint32_t kMdpRcg = 0x80DCu;            /* CMD, CFG at +4 */
static constexpr uint32_t kMdpDivThree = 5u;            /* half-integer divider: rate = PLL * 2 / (field + 1) */
static constexpr uint32_t kMdpTopL = 89u, kMdpTopAlpha = 0xD800u;   /* 1725 MHz, / 3 = 575 MHz */

struct MdpClock {
    uint32_t cfg = 0, l = 0, alpha = 0, mode = 0, opmode = 0;

    uint32_t div() const { return cfg & 0x1Fu; }
    uint32_t pllKhz() const { return 19200u * (l & 0xFFFFu) + static_cast<uint32_t>((uint64_t(19200u) * (alpha & 0xFFFFu)) >> 16); }
    /* Running from a locked PLL0 without M/N: the only state this driver changes. */
    bool known() const {
        return ((cfg >> 8) & 7u) == 1u && !((cfg >> 12) & 3u) && (mode & (1u << 31)) && (mode & 1u) && (opmode & 1u) &&
               (l & 0xFFFFu) >= 8u && (l & 0xFFFFu) <= 120u;
    }
    uint32_t khz() const { return known() ? (div() ? pllKhz() * 2u / (div() + 1u) : pllKhz()) : 0u; }
};

static inline MdpClock readMdpClock(const MmioOps &cc)
{
    MdpClock c{};
    c.cfg = cc.rd32(cc.ctx, kMdpRcg + 4u);
    c.mode = cc.rd32(cc.ctx, 0x00u);
    c.opmode = cc.rd32(cc.ctx, 0x04u);
    c.l = cc.rd32(cc.ctx, 0x10u);
    c.alpha = cc.rd32(cc.ctx, 0x14u);
    return c;
}

static inline bool writeMdpDivider(const MmioOps &cc, uint32_t cfg)
{
    cc.wr32(cc.ctx, kMdpRcg + 4u, cfg);
    cc.wr32(cc.ctx, kMdpRcg, cc.rd32(cc.ctx, kMdpRcg) | 1u);
    for (uint32_t i = 0; i < 200u; ++i) {
        if (!(cc.rd32(cc.ctx, kMdpRcg) & 1u)) return true;
        cc.delayUs(cc.ctx, 10u);
    }
    return false;
}

/* New L/alpha on the running PLL: latch them in, wait for the acknowledge, then for the lock. */
static inline bool writeMdpPll(const MmioOps &cc, uint32_t l, uint32_t alpha)
{
    constexpr uint32_t kLatch = 1u << 14, kLatchAck = 1u << 13, kLock = 1u << 31;
    cc.wr32(cc.ctx, 0x10u, (cc.rd32(cc.ctx, 0x10u) & 0xFFFF0000u) | (l & 0xFFFFu));
    cc.wr32(cc.ctx, 0x14u, alpha & 0xFFFFu);
    cc.wr32(cc.ctx, 0x00u, cc.rd32(cc.ctx, 0x00u) | kLatch);
    bool acked = false;
    for (uint32_t i = 0; i < 20u && !acked; ++i) {
        cc.delayUs(cc.ctx, 1u);
        acked = (cc.rd32(cc.ctx, 0x00u) & kLatchAck) != 0u;
    }
    cc.wr32(cc.ctx, 0x00u, cc.rd32(cc.ctx, 0x00u) & ~kLatch);
    for (uint32_t i = 0; i < 100u; ++i) {
        cc.delayUs(cc.ctx, 10u);
        if (cc.rd32(cc.ctx, 0x00u) & kLock) return acked;
    }
    return false;
}

/* The internal panel scans out of the same clock, so the divider moves first when it grows and last when it
 * shrinks: the MDP never runs above the higher of the two rates. */
static inline bool switchMdpClock(const MmioOps &cc, const MdpClock &from, const MdpClock &to)
{
    const bool dividerFirst = to.div() > from.div();
    if (dividerFirst && !writeMdpDivider(cc, to.cfg)) return false;
    if (!writeMdpPll(cc, to.l, to.alpha)) return false;
    return dividerFirst || to.div() == from.div() || writeMdpDivider(cc, to.cfg);
}

/* Raises the MDP clock to its 575 MHz maximum. The rail has to be up already. saved is filled only when something changed. */
static inline bool raiseMdpClock(const MmioOps &cc, MdpClock &saved, bool &changed)
{
    changed = false;
    const MdpClock now = readMdpClock(cc);
    if (!now.known()) return false;
    if (now.khz() >= 574000u) return true;
    MdpClock top = now;
    top.cfg = (now.cfg & ~0x1Fu) | kMdpDivThree;
    top.l = kMdpTopL;
    top.alpha = kMdpTopAlpha;
    if (now.div() < kMdpDivThree && now.pllKhz() / 3u < 200000u) return false;  /* would starve the internal panel */
    saved = now;
    changed = true;
    if (switchMdpClock(cc, now, top)) return true;
    (void)writeMdpPll(cc, now.l, now.alpha);
    (void)writeMdpDivider(cc, now.cfg);
    changed = false;
    return false;
}

struct LinkTrainResult {
    int      rc = -1;          /* 0 = trained */
    int      stage = 0;        /* 1 = CR, 2 = EQ, 3 = done */
    uint8_t  crLoops = 0, eqLoops = 0;
    uint8_t  v = 0, p = 0;
    uint8_t  status[6] = {};   /* DPCD 0x202..0x207 at the end */
    uint32_t readyFail = 0;    /* MAINLINK_READY value when a pattern never became ready */
    uint8_t  tps = 0;
    int      auxRc = 0;        /* first status read that failed, and the AUX interrupt bits it ended with */
    uint32_t auxIntr = 0;
    uint8_t  repeaters = 0;    /* LTTPRs trained one by one; 0 = none, or passed through transparently */
    uint8_t  segment = 0;      /* where it ended: repeater number (1 = next to the sink), 0 = the sink */
};

/* Retimers that take part in link training (LTTPR, DP 1.4a). Register addresses from the DP standard / drm_dp.h. */
static constexpr uint32_t kLttprCaps   = 0xF0000u; /* revision, max rate, count code, mode, max lanes */
static constexpr uint32_t kLttprMode   = 0xF0003u;
static constexpr uint8_t  kLttprTransparent = 0x55u, kLttprPerSegment = 0xAAu;
static constexpr uint32_t lttprBase(uint8_t n) { return 0xF0010u + (n - 1u) * 0x50u; }

struct LttprInfo {
    uint8_t raw[8] = {};
    int     rc = -1;
    uint8_t count = 0;
};

static inline uint8_t lttprCount(uint8_t code)
{
    for (uint8_t n = 1u; n <= 8u; ++n) if (code == (0x100u >> n)) return n;
    return 0u;
}

static inline bool dpcdW(const MmioOps &dp, uint32_t addr, uint8_t *b, uint32_t len)
{
    return dpAuxTransfer(dp, kAuxNativeWr, addr, b, len, false) == 0;
}

static inline bool dpcdR(const MmioOps &dp, uint32_t addr, uint8_t *b, uint32_t len)
{
    return dpAuxTransfer(dp, kAuxNativeRd, addr, b, len, false) == 0;
}

static inline bool validSinkCaps(const uint8_t caps[16])
{
    const uint8_t lanes = caps[2] & 0x1fu;
    return caps[0] >= 0x10u && caps[0] <= 0x21u &&
           (caps[1] == 0x06u || caps[1] == 0x0au || caps[1] == 0x14u || caps[1] == 0x1eu) &&
           (lanes == 1u || lanes == 2u || lanes == 4u);
}

/* Optional DP 1.4 receiver capabilities. Preserve the AUX return codes so a
 * failed read cannot be mistaken for a sink advertising no DSC or FEC. */
struct ReceiverFeatures {
    uint8_t extended[16] = {};
    uint8_t dsc[16] = {};
    uint8_t fec = 0;
    int extendedRc = -1, dscRc = -1, fecRc = -1;
};

static inline ReceiverFeatures readReceiverFeatures(const MmioOps &dp, const uint8_t caps[16])
{
    ReceiverFeatures info{};
    if (caps[14] & 0x80u)
        info.extendedRc = dpAuxTransfer(dp, kAuxNativeRd, 0x2200u, info.extended, 16u, false);
    if (caps[0] >= 0x14u || (info.extendedRc == 0 && info.extended[0] >= 0x14u)) {
        info.dscRc = dpAuxTransfer(dp, kAuxNativeRd, 0x60u, info.dsc, 16u, false);
        info.fecRc = dpAuxTransfer(dp, kAuxNativeRd, 0x90u, &info.fec, 1u, false);
    }
    return info;
}

static inline bool dpLaneCrOk(const uint8_t st[6], uint8_t lanes)
{
    for (uint8_t l = 0; l < lanes; ++l)
        if (((st[l >> 1] >> ((l & 1u) * 4u)) & 0x1u) == 0u) return false;
    return true;
}

static inline bool dpLaneEqOk(const uint8_t st[6], uint8_t lanes)
{
    for (uint8_t l = 0; l < lanes; ++l)
        if (((st[l >> 1] >> ((l & 1u) * 4u)) & 0x7u) != 0x7u) return false;
    return (st[2] & 0x1u) != 0u; /* INTERLANE_ALIGN_DONE */
}

static inline void dpMaxAdjust(const uint8_t st[6], uint8_t lanes, uint8_t &v, uint8_t &p)
{
    v = 0; p = 0;
    for (uint8_t l = 0; l < lanes; ++l) {
        const uint8_t a = static_cast<uint8_t>((st[4 + (l >> 1)] >> ((l & 1u) * 4u)) & 0x0Fu);
        if ((a & 3u) > v) v = a & 3u;
        if (((a >> 2) & 3u) > p) p = (a >> 2) & 3u;
    }
    if (v + p > 3u) p = static_cast<uint8_t>(3u - v);
}

static inline bool dpApplyVxPx(const MmioOps &dp, const MmioOps &phy, uint16_t mbps, uint8_t lanes,
                               uint8_t pattern, uint8_t v, uint8_t p, bool withPattern,
                               uint32_t patternReg, bool fromSource)
{
    if (fromSource) (void)qmpDpSetSwing(phy, mbps, v, p); /* else a repeater drives this segment */
    uint8_t b[5] = {};
    uint32_t off = 0;
    if (withPattern) b[off++] = pattern;
    for (uint8_t l = 0; l < 4u; ++l) {
        uint8_t lv = static_cast<uint8_t>(v | (p << 3));
        if (v == 3u) lv |= 0x04u;        /* MAX_SWING_REACHED */
        if (v + p >= 3u) lv |= 0x20u;    /* MAX_PRE_EMPHASIS_REACHED */
        b[off++] = (l < lanes) ? lv : 0u;
    }
    return dpcdW(dp, withPattern ? patternReg : patternReg + 1u, b, off);
}

static inline bool dpSetPatternState(const MmioOps &dp, uint32_t stateBit, uint32_t *readyOut)
{
    dp.wr32(dp.ctx, kDpStateCtrl, 0u);
    dp.wr32(dp.ctx, kDpStateCtrl, stateBit);
    uint32_t v = 0u;
    for (uint32_t e = 0; e <= 10000u; e += 200u) {
        v = dp.rd32(dp.ctx, kDpMainlinkReady);
        if (v & (stateBit << 3)) return true;
        dp.delayUs(dp.ctx, 200u);
    }
    if (readyOut) *readyOut = v;
    return false;
}

/* Finds the repeaters and asks them to train segment by segment. The sink capabilities must be read again afterwards. */
static inline LttprInfo dpLttprInit(const MmioOps &dp)
{
    LttprInfo info{};
    info.rc = dpAuxTransfer(dp, kAuxNativeRd, kLttprCaps, info.raw, 8u, false);
    if (info.rc != 0 || info.raw[0] < 0x14u || info.raw[0] >= 0xF0u || info.raw[2] == 0u) return info;
    uint8_t mode = kLttprTransparent;
    (void)dpcdW(dp, kLttprMode, &mode, 1u); /* the standard wants this written first */
    const uint8_t count = lttprCount(info.raw[2]);
    if (count == 0u) return info;
    mode = kLttprPerSegment;
    if (dpcdW(dp, kLttprMode, &mode, 1u)) {
        info.count = count;
    } else {
        mode = kLttprTransparent;
        (void)dpcdW(dp, kLttprMode, &mode, 1u);
    }
    return info;
}

struct TrainSegment {
    uint8_t  repeater;     /* 0 = the sink itself */
    bool     fromSource;   /* its input is driven by our PHY, not by a repeater */
    uint32_t crDelay, eqDelay;
    uint32_t pattern() const { return repeater ? lttprBase(repeater) : 0x102u; }
};

static inline int dpReadLaneStatus(const MmioOps &dp, const TrainSegment &seg, uint8_t st[6], uint32_t *intr)
{
    if (!seg.repeater) return dpAuxTransfer(dp, kAuxNativeRd, 0x202u, st, 6u, false, intr);
    uint8_t b[5] = {};
    const int rc = dpAuxTransfer(dp, kAuxNativeRd, lttprBase(seg.repeater) + 0x20u, b, 5u, false, intr);
    if (rc != 0) return rc;
    st[0] = b[0]; st[1] = b[1]; st[2] = b[2]; st[3] = 0u; st[4] = b[3]; st[5] = b[4];
    return 0;
}

/* Clock recovery (TPS1), then equalisation (TPS4, TPS3 or TPS2) on one segment. */
static inline void dpTrainOneSegment(const MmioOps &dp, const MmioOps &phy, const DpRate &r, uint8_t lanes, uint8_t tps,
                                     const TrainSegment &seg, LinkTrainResult &res)
{
    res.rc = -1;
    res.segment = seg.repeater;
    auto apply = [&](uint8_t pattern, uint8_t v, uint8_t p, bool withPattern) {
        return dpApplyVxPx(dp, phy, r.mbps, lanes, pattern, v, p, withPattern, seg.pattern(), seg.fromSource);
    };
    res.stage = 1;
    if (!dpSetPatternState(dp, 0x1u, &res.readyFail)) { res.rc = -110; return; }
    uint8_t v = 0, p = 0, sameV = 0, lastV = 0xFF;
    if (!apply(0x21u, v, p, true)) { res.rc = -5; return; }
    bool crOk = false;
    for (res.crLoops = 1; res.crLoops <= 10u; ++res.crLoops) {
        dp.delayUs(dp.ctx, seg.crDelay);
        res.auxRc = dpReadLaneStatus(dp, seg, res.status, &res.auxIntr);
        if (res.auxRc != 0) { res.rc = -5; break; }
        if (dpLaneCrOk(res.status, lanes)) { crOk = true; break; }
        uint8_t nv, np;
        dpMaxAdjust(res.status, lanes, nv, np);
        if (v == 3u && nv == 3u) break;              /* max swing and still failing */
        sameV = (nv == lastV) ? static_cast<uint8_t>(sameV + 1u) : 0u;
        lastV = nv;
        if (sameV >= 5u) break;
        v = nv; p = np;
        if (!apply(0x21u, v, p, false)) { res.rc = -5; break; }
    }
    res.v = v; res.p = p;
    if (!crOk) { if (res.rc == -1) res.rc = -71; return; }

    res.stage = 2;
    res.tps = tps;
    const uint32_t stBit = 1u << (tps - 1u);
    /* TPS4 is the only pattern sent scrambled, and its DPCD code is 7 */
    const uint8_t pat = tps == 4u ? 0x07u : static_cast<uint8_t>(tps | 0x20u);
    if (!dpSetPatternState(dp, stBit, &res.readyFail)) { res.rc = -110; return; }
    if (!apply(pat, v, p, true)) { res.rc = -5; return; }
    bool eqOk = false;
    for (res.eqLoops = 1; res.eqLoops <= 6u; ++res.eqLoops) {
        dp.delayUs(dp.ctx, seg.eqDelay);
        res.auxRc = dpReadLaneStatus(dp, seg, res.status, &res.auxIntr);
        if (res.auxRc != 0) { res.rc = -5; break; }
        if (!dpLaneCrOk(res.status, lanes)) { res.rc = -72; break; }
        if (dpLaneEqOk(res.status, lanes)) { eqOk = true; break; }
        dpMaxAdjust(res.status, lanes, v, p);
        if (!apply(pat, v, p, false)) { res.rc = -5; break; }
    }
    res.v = v; res.p = p;
    if (!eqOk) { if (res.rc == -1) res.rc = -73; return; }
    res.stage = 3;
    res.rc = 0;
}

static inline uint32_t dpTrainInterval(uint8_t raw, uint32_t none)
{
    const uint8_t n = raw & 0x7Fu;
    return n ? (n > 4u ? 16000u : n * 4000u) : none;
}

/* Link training. Assumes PHY and link clocks are up. With repeaters, the one next to us goes first and the sink last. */
static inline LinkTrainResult dpTrainPatterns(const MmioOps &dp, const MmioOps &phy, const DpRate &r,
                                          uint8_t lanes, const uint8_t caps[16], uint8_t repeaters)
{
    LinkTrainResult res{};
    res.repeaters = repeaters;
    const bool enh  = (caps[0] >= 0x11u) && (caps[2] & 0x80u);
    const uint8_t tps = (r.mbps == 8100u && (caps[3] & 0x80u)) ? 4u : (caps[2] & 0x40u) ? 3u : 2u;
    const bool ssc  = (caps[3] & 0x01u) != 0u;

    /* Controller: mainlink reset/enable, config, identity lane map */
    uint32_t ml = dp.rd32(dp.ctx, kDpMainlinkCtrl) & ~0x03800003u;
    dp.wr32(dp.ctx, kDpMainlinkCtrl, ml);
    dp.wr32(dp.ctx, kDpMainlinkCtrl, ml | 0x2u);
    dp.wr32(dp.ctx, kDpMainlinkCtrl, ml);
    dp.wr32(dp.ctx, kDpMainlinkCtrl, ml | kDpMainlinkFbBoundarySel | 0x1u);
    dp.wr32(dp.ctx, kDpConfigurationCtrl,
            0x4000u | 0x7u | (uint32_t(lanes - 1u) << 4) | (enh ? 0x40u : 0u));
    dp.wr32(dp.ctx, kDpLaneMapping, 0xE4u);
    dp.wr32(dp.ctx, kDpStateCtrl, 0u);

    /* Sink: rate, lane count, downspread + 8b/10b (repeaters listen in) */
    uint8_t bw[2] = { r.bwCode, static_cast<uint8_t>(lanes | (enh ? 0x80u : 0u)) };
    uint8_t enc[2] = { static_cast<uint8_t>(ssc ? 0x10u : 0u), 0x01u };
    if (!dpcdW(dp, 0x100u, bw, 2u) || !dpcdW(dp, 0x107u, enc, 2u)) { res.rc = -5; return res; }

    for (uint8_t n = repeaters; n > 0u; --n) {
        uint8_t interval = 0u;
        (void)dpcdR(dp, lttprBase(n) + 0x10u, &interval, 1u);
        const TrainSegment seg{n, n == repeaters, 100u, dpTrainInterval(interval, 400u)};
        dpTrainOneSegment(dp, phy, r, lanes, tps, seg, res);
        uint8_t off = 0u;
        if (!dpcdW(dp, seg.pattern(), &off, 1u) && !res.rc) res.rc = -5;
        if (res.rc != 0) return res;
        dp.delayUs(dp.ctx, seg.eqDelay);
    }
    /* From DPCD 1.4 on the sink's interval only covers equalisation; clock recovery is read after 100 us. */
    const TrainSegment sink{0u, repeaters == 0u, caps[0] < 0x14u ? dpTrainInterval(caps[14], 100u) : 100u,
                            dpTrainInterval(caps[14], 400u)};
    dpTrainOneSegment(dp, phy, r, lanes, tps, sink, res);
    return res;
}

static inline LinkTrainResult dpLinkTrain(const MmioOps &dp, const MmioOps &phy, const DpRate &rate,
                                          uint8_t lanes, const uint8_t caps[16], uint8_t repeaters = 0u)
{
    if (!validSinkCaps(caps) || (lanes != 1u && lanes != 2u && lanes != 4u) ||
        lanes > (caps[2] & 0x1fu) || rate.bwCode > caps[1]) {
        LinkTrainResult invalid{};
        invalid.rc = -22;
        return invalid;
    }
    LinkTrainResult result = dpTrainPatterns(dp, phy, rate, lanes, caps, repeaters);
    uint8_t disable = 0u;
    if (!dpcdW(dp, 0x102u, &disable, 1u) && !result.rc) result.rc = -5;
    dp.wr32(dp.ctx, kDpStateCtrl, 0u);
    return result;
}


// ============================================================================
// 5.42: DP0 video stream (MSA, MVID/NVID, TU) + DP P0 test pattern generator
// Register layout from msm.ko (msm_dp_panel_timing_cfg, msm_dp_panel_tpg_config,
// msm_dp_ctrl_config_ctrl_streams) and the live eDP dump in
// research/2026-12-06-gpu-g5-0-linux/90hz/dri0/kms.txt (same DP IP, 0x10040001).
// ============================================================================
static constexpr uint32_t kDpSoftwareMvid         = 0x410u;
static constexpr uint32_t kDpSoftwareNvid         = 0x418u;
static constexpr uint32_t kDpTotalHorVer          = 0x41Cu;
static constexpr uint32_t kDpStartHorVer          = 0x420u;
static constexpr uint32_t kDpSyncWidthPolarity    = 0x424u;
static constexpr uint32_t kDpActiveHorVer         = 0x428u;
static constexpr uint32_t kDpMisc1Misc0           = 0x42Cu;
static constexpr uint32_t kDpValidBoundary        = 0x430u;
static constexpr uint32_t kDpValidBoundary2       = 0x434u;
static constexpr uint32_t kDpTu                   = 0x44Cu;
static constexpr uint32_t kDpStateSendVideo       = 0x80u;
/* P0 block (0x1000) */
static constexpr uint32_t kDpP0Off                = 0x1000u;
static constexpr uint32_t kDpP0BistEnable         = 0x00u;
static constexpr uint32_t kDpP0TimingEngineEn     = 0x10u;
static constexpr uint32_t kDpP0IntfConfig         = 0x14u;
static constexpr uint32_t kDpP0HsyncCtl           = 0x18u;
static constexpr uint32_t kDpP0VsyncPeriodF0      = 0x1Cu;
static constexpr uint32_t kDpP0VsyncPeriodF1      = 0x20u;
static constexpr uint32_t kDpP0VsyncPwF0          = 0x24u;
static constexpr uint32_t kDpP0VsyncPwF1          = 0x28u;
static constexpr uint32_t kDpP0DispVStartF0       = 0x2Cu;
static constexpr uint32_t kDpP0DispVStartF1       = 0x30u;
static constexpr uint32_t kDpP0DispVEndF0         = 0x34u;
static constexpr uint32_t kDpP0DispVEndF1         = 0x38u;
static constexpr uint32_t kDpP0ActVStartF0        = 0x3Cu;
static constexpr uint32_t kDpP0ActVStartF1        = 0x40u;
static constexpr uint32_t kDpP0ActVEndF0          = 0x44u;
static constexpr uint32_t kDpP0ActVEndF1          = 0x48u;
static constexpr uint32_t kDpP0DisplayHctl        = 0x4Cu;
static constexpr uint32_t kDpP0ActiveHctl         = 0x50u;
static constexpr uint32_t kDpP0PolarityCtl        = 0x58u;
static constexpr uint32_t kDpP0TpgMainControl     = 0x60u;
static constexpr uint32_t kDpP0TpgVideoConfig     = 0x64u;

struct VideoMode {
    uint32_t pclkKhz = 0;
    uint16_t hdisplay = 0, hsyncStart = 0, hsyncEnd = 0, htotal = 0;
    uint16_t vdisplay = 0, vsyncStart = 0, vsyncEnd = 0, vtotal = 0;
    bool     hNeg = false, vNeg = false;
};

static inline bool videoModeFromEdid(const EdidSummary &e, VideoMode &m)
{
    if (!e.valid || e.hSyncWidth == 0u || e.vSyncWidth == 0u) return false;
    m.pclkKhz    = e.pixelClkKhz;
    m.hdisplay   = e.hActive;
    m.hsyncStart = static_cast<uint16_t>(e.hActive + e.hFrontPorch);
    m.hsyncEnd   = static_cast<uint16_t>(m.hsyncStart + e.hSyncWidth);
    m.htotal     = static_cast<uint16_t>(e.hActive + e.hBlank);
    m.vdisplay   = e.vActive;
    m.vsyncStart = static_cast<uint16_t>(e.vActive + e.vFrontPorch);
    m.vsyncEnd   = static_cast<uint16_t>(m.vsyncStart + e.vSyncWidth);
    m.vtotal     = static_cast<uint16_t>(e.vActive + e.vBlank);
    m.hNeg = e.hSyncNeg;
    m.vNeg = e.vSyncNeg;
    return m.hsyncEnd <= m.htotal && m.vsyncEnd <= m.vtotal && m.hdisplay && m.vdisplay && m.pclkKhz;
}

static inline bool fastMirrorMode(const uint8_t edid[128], const VideoMode &preferred, VideoMode &out)
{
    if (preferred.hdisplay != 2560u || preferred.vdisplay != 1600u) return false;
    for (uint32_t index = 1; index < 4u; ++index) {
        EdidSummary timing{};
        VideoMode next{};
        if (!parseEdidBlock0(edid, timing, index) || timing.refreshMilliHz < 119000u ||
            timing.refreshMilliHz > 120100u || !videoModeFromEdid(timing, next)) continue;
        if (next.hdisplay != preferred.hdisplay || next.vdisplay != preferred.vdisplay ||
            next.htotal != preferred.htotal || next.vtotal != preferred.vtotal ||
            next.hsyncStart != preferred.hsyncStart || next.hsyncEnd != preferred.hsyncEnd ||
            next.vsyncStart != preferred.vsyncStart || next.vsyncEnd != preferred.vsyncEnd ||
            next.hNeg != preferred.hNeg || next.vNeg != preferred.vNeg ||
            (next.pclkKhz & 1u) || next.pclkKhz > 540000u) continue;
        out = next;
        return true;
    }
    return false;
}

static inline bool cta144Mode(const uint8_t *edid, uint32_t length, const VideoMode &preferred, VideoMode &out)
{
    if (!edid || length < 256u || !edid[126] || preferred.hdisplay != 2560u || preferred.vdisplay != 1600u)
        return false;
    const uint8_t *cta = edid + 128;
    if (cta[0] != 2u || cta[1] < 3u || cta[2] < 4u || cta[2] > 109u) return false;
    uint32_t checksum = 0;
    for (uint32_t offset = 0; offset < 128u; ++offset) checksum += cta[offset];
    if (checksum & 255u) return false;
    for (uint32_t offset = cta[2]; offset + 18u <= 127u; offset += 18u) {
        EdidSummary timing{};
        VideoMode next{};
        if (!parseEdidBlock0(edid, timing, 0, cta + offset) || !videoModeFromEdid(timing, next)) continue;
        if (next.hdisplay != preferred.hdisplay || next.vdisplay != preferred.vdisplay ||
            next.htotal != 2720u || next.vtotal != 1645u || next.pclkKhz != 644290u ||
            next.hsyncStart != 2608u || next.hsyncEnd != 2640u || next.vsyncStart != 1604u ||
            next.vsyncEnd != 1609u || (cta[offset + 17u] & 0x9eu) != 0x1eu) continue;
        out = next;
        return true;
    }
    return false;
}

static inline uint32_t modeMilliHz(const VideoMode &mode)
{
    const uint32_t total = uint32_t(mode.htotal) * mode.vtotal;
    return total ? (uint64_t(mode.pclkKhz) * 1000000u + total / 2u) / total : 0u;
}

static inline bool externalSlowTiming(const VideoMode &fast, const uint8_t *edid, uint32_t length, VideoMode &slow);

struct ExternalTimings {
    VideoMode modes[3]{};
    uint32_t count = 0;

    uint32_t hz(uint32_t index) const { return (modeMilliHz(modes[index]) + 500u) / 1000u; }

    void build(const VideoMode &active, const uint8_t *edid, uint32_t length, uint32_t mbps, uint32_t lanes)
    {
        count = 1;
        modes[0] = active;
        if (mbps == 8100u && lanes == 4u && externalSlowTiming(active, edid, length, modes[1])) count = 2;
        if (mbps != 5400u || lanes != 4u || !edid || length < 128u) return;
        EdidSummary summary{};
        VideoMode normal{}, fast{}, highest{};
        if (!parseEdidBlock0(edid, summary) || summary.product != 0xbc5au || strcmp(summary.mfg, "CYS") ||
            !videoModeFromEdid(summary, normal) || normal.pclkKhz != 267800u ||
            normal.hdisplay != 2560u || normal.vdisplay != 1600u || normal.htotal != 2720u ||
            normal.vtotal != 1641u || normal.hsyncStart != 2608u || normal.hsyncEnd != 2640u ||
            normal.vsyncStart != 1603u || normal.vsyncEnd != 1608u || normal.hNeg || !normal.vNeg)
            return;
        const bool hasFast = fastMirrorMode(edid, normal, fast) && fast.pclkKhz == 535620u;
        if (hz(0) == 144u && cta144Mode(edid, length, normal, highest) && active.pclkKhz == highest.pclkKhz) {
            if (hasFast) modes[count++] = fast;
        } else if (hz(0) != 120u || !hasFast || active.pclkKhz != fast.pclkKhz) {
            return;
        }
        modes[count++] = normal;
    }
};

static inline bool validFrameSample(uint32_t frames, uint64_t elapsedNs, uint32_t hz)
{
    if (elapsedNs < 100000000ULL || elapsedNs > 500000000ULL || !frames) return false;
    const uint64_t actual = uint64_t(frames) * 1000000000ULL;
    const uint64_t expected = elapsedNs * hz;
    return actual + 1100000000ULL >= expected && actual <= expected + 1100000000ULL;
}

struct MsaRegs { uint32_t total, start, syncPol, active, misc; };

static inline MsaRegs dpMsaRegs(const VideoMode &m, uint32_t bpp = 24u)
{
    MsaRegs r{};
    r.total   = (uint32_t(m.vtotal) << 16) | m.htotal;
    r.start   = (uint32_t(m.vtotal - m.vsyncStart) << 16) | uint32_t(m.htotal - m.hsyncStart);
    r.syncPol = (uint32_t(m.vsyncEnd - m.vsyncStart) << 16) | uint32_t(m.hsyncEnd - m.hsyncStart) |
                (m.hNeg ? (1u << 15) : 0u) | (m.vNeg ? (1u << 31) : 0u);
    r.active  = (uint32_t(m.vdisplay) << 16) | m.hdisplay;
    r.misc    = bpp == 18u ? 0x01u : 0x21u; /* MISC0: synchronous clock, RGB, 6 or 8 bpc */
    return r;
}

/* MVID/NVID from the pixel RCG M/N (same derivation msm_dp_ctrl_config_msa uses):
 * mvid/nvid = pclk / link symbol clock. */
static inline void dpMvidNvid(uint16_t rateMbps, uint32_t m, uint32_t n, uint32_t &mvid, uint32_t &nvid)
{
    mvid = (m & 0xFFFFu) * 5u;
    nvid = n & 0xFFFFu;
    const uint32_t kNvidFixed = 0x8000u;
    if (nvid && nvid < kNvidFixed) {
        const uint32_t k = kNvidFixed / nvid;
        mvid *= k;
        nvid *= k;
    }
    if (rateMbps == 5400u) nvid *= 2u;
    if (rateMbps == 8100u) nvid *= 3u;
}

struct TuParams {
    uint32_t tuSize = 0, validUpper = 0, validLower = 0, upperCnt = 0, lowerCnt = 0, delayStart = 0;
    bool     moderation = false;
    uint32_t regValid = 0, regValid2 = 0, regTu = 0;
    uint32_t ratioPpm = 0;
};

/* Transfer-unit parameters. Each lane carries TUs of tuSize symbols; on
 * average ratio*tuSize of them carry data. The controller alternates
 * upperCnt TUs with validUpper symbols and lowerCnt TUs with validLower
 * (boundary moderation). Model checked against the live Linux eDP state:
 * TU=39, 36/35 at 5:8 => 0.9073 = 522.54 MHz*30 / (4*5.4G*0.8). delayStart
 * covers the first burst's FIFO deficit plus a margin of 10 link clocks
 * (the eDP state shows deficit ~4 -> 14). */
static inline bool dpComputeTu(uint32_t pclkKhz, uint32_t bpp, uint32_t lanes, uint32_t rateMbps, TuParams &t)
{
    t = TuParams{};
    if (!pclkKhz || !bpp || !lanes || !rateMbps) return false;
    const uint64_t num = uint64_t(pclkKhz) * bpp * 10u;            /* payload, x10 for 8b/10b */
    const uint64_t den = uint64_t(lanes) * rateMbps * 1000u * 8u;  /* lane symbols */
    if (num >= den) return false;
    t.ratioPpm = static_cast<uint32_t>(num * 1000000u / den);
    t.tuSize = 64u;
    const uint64_t scaled = num * t.tuSize * 1000000u / den;        /* valid symbols x1e6 */
    t.validLower = static_cast<uint32_t>(scaled / 1000000u);
    const uint32_t frac = static_cast<uint32_t>(scaled % 1000000u);
    t.validUpper = t.validLower + (frac ? 1u : 0u);
    if (frac == 0u) {
        t.upperCnt = 1u; t.lowerCnt = 0u; t.moderation = false;
    } else {
        /* u/(u+l) >= frac, closest, u,l in 1..15 */
        uint32_t bestU = 1, bestL = 0;
        uint64_t bestErr = ~0ull;
        for (uint32_t u = 1; u <= 15u; ++u) {
            for (uint32_t l = 0; l <= 15u; ++l) {
                const uint64_t f = uint64_t(u) * 1000000u / (u + l);
                if (f + 1u < frac) continue;
                const uint64_t err = f - (f > frac ? frac : f);
                if (err < bestErr) { bestErr = err; bestU = u; bestL = l; }
            }
        }
        t.upperCnt = bestU; t.lowerCnt = bestL; t.moderation = bestL != 0u;
    }
    /* deficit = V*(1-r) bytes/lane, refilled at r bytes per link clock */
    const uint64_t vU = t.validUpper;
    const uint64_t defNum = vU * (den - num);
    t.delayStart = static_cast<uint32_t>((defNum + num - 1u) / num) + 10u;
    t.regTu = t.tuSize - 1u;
    t.regValid = (t.delayStart << 16) | t.validUpper;
    t.regValid2 = (t.moderation ? 1u : 0u) | (t.validLower << 1) | (t.upperCnt << 16) | (t.lowerCnt << 20);
    return true;
}

/* ---- Generic sinks: pick a mode from the EDID instead of a list of known monitors ---- */

/* Limits of this path: two mixers of at most 2560 pixels, wide bus, and the highest pixel clock already
 * measured on it (2560x1600@144 = 644.29 MHz). */
static constexpr uint32_t kExternalMaxWidth     = 5120u;
static constexpr uint32_t kExternalMaxHeight    = 2560u;
static constexpr uint32_t kExternalMaxPclkKhz   = 650000u;
static constexpr uint32_t kExternalMaxSrcWidth  = 5120u;
static constexpr uint32_t kExternalMaxSrcHeight = 3200u;
static constexpr uint32_t kTrainPclkKhz         = 148500u;

/* HBR3 only. Two mixers feed a wide bus that takes two pixels per clock, so within a line the MDP clock has to keep up
 * with half the pixel clock. It tops out at 575 MHz: on this machine 1127 MHz ran clean and 1161 MHz underran. */
static constexpr uint32_t kMdpMaxKhz            = 575000u;
static constexpr uint32_t kExternalFastPclkKhz  = 1140000u;

static inline bool externalIsFast(const VideoMode &m) { return m.pclkKhz > kExternalMaxPclkKhz; }

/* Bits per pixel this link can carry: 8 bpc, or 6 bpc (which every sink must accept) for fast modes on HBR3. 0 = neither. */
static inline uint32_t externalBpp(uint32_t pclkKhz, uint32_t mbps, uint32_t lanes)
{
    TuParams tu{};
    if (mbps != 8100u) return dpComputeTu(pclkKhz, 24u, lanes, mbps, tu) ? 24u : 0u;
    if (dpComputeTu(pclkKhz, 24u, lanes, mbps, tu) && tu.ratioPpm <= 985000u) return 24u;
    return dpComputeTu(pclkKhz, 18u, lanes, mbps, tu) && tu.ratioPpm <= 985000u ? 18u : 0u;
}

/* A fast mode above that limit keeps its picture and rate and gets a smaller blank: 80 pixels, as in CVT reduced
 * blanking v2, and 20 lines. The sink did not advertise that timing. False when it still does not fit. */
static inline bool fitFastMode(VideoMode &m)
{
    if (m.pclkKhz <= kExternalFastPclkKhz) return true;
    if (m.htotal < m.hdisplay + 80u || m.vtotal < m.vdisplay + 20u) return false;
    VideoMode fit = m;
    fit.hsyncStart = static_cast<uint16_t>(m.hdisplay + 8u);
    fit.hsyncEnd   = static_cast<uint16_t>(m.hdisplay + 40u);
    fit.htotal     = static_cast<uint16_t>(m.hdisplay + 80u);
    fit.vtotal     = static_cast<uint16_t>(m.vdisplay + 20u);
    if (m.vsyncEnd >= fit.vtotal) {
        fit.vsyncStart = static_cast<uint16_t>(m.vdisplay + 3u);
        fit.vsyncEnd   = static_cast<uint16_t>(m.vdisplay + 9u);
    }
    fit.pclkKhz = static_cast<uint32_t>((uint64_t(modeMilliHz(m)) * fit.htotal * fit.vtotal + 500000u) / 1000000u);
    if (fit.pclkKhz > kExternalFastPclkKhz) return false;
    m = fit;
    return true;
}

static inline bool isCysPanel(const EdidSummary &e) { return e.product == 0xbc5au && !strcmp(e.mfg, "CYS"); }

static inline bool externalModeFits(const VideoMode &m, uint32_t mbps, uint32_t lanes)
{
    if (!m.pclkKhz || m.pclkKhz > (mbps == 8100u ? 1350000u : kExternalMaxPclkKhz) || m.hdisplay < 640u || m.hdisplay > kExternalMaxWidth ||
        m.vdisplay < 480u || m.vdisplay > kExternalMaxHeight) return false;
    if (m.hsyncStart < m.hdisplay || m.hsyncEnd <= m.hsyncStart || m.htotal < m.hsyncEnd || m.htotal <= m.hdisplay ||
        m.vsyncStart < m.vdisplay || m.vsyncEnd <= m.vsyncStart || m.vtotal < m.vsyncEnd || m.vtotal <= m.vdisplay)
        return false;
    /* The wide bus carries two pixels per clock, and the image is split between two mixers. */
    if ((m.hdisplay & 3u) || ((m.hsyncStart | m.hsyncEnd | m.htotal) & 1u)) return false;
    VideoMode fit = m;
    return fitFastMode(fit) && externalBpp(fit.pclkKhz, mbps, lanes) != 0u;
}

static inline bool edidBlockSumOk(const uint8_t *block)
{
    uint32_t sum = 0;
    for (uint32_t i = 0; i < 128u; ++i) sum += block[i];
    return (sum & 255u) == 0u;
}

/* DisplayID detailed timing, 20 bytes: type I (tag 0x03, 10 kHz units) and type VII (tag 0x22, 1 kHz units). */
static inline bool displayIdTiming(const uint8_t *d, bool typeSeven, VideoMode &m)
{
    auto word = [d](uint32_t at) { return uint32_t(d[at]) | (uint32_t(d[at + 1u]) << 8); };
    const uint32_t raw = (uint32_t(d[0]) | (uint32_t(d[1]) << 8) | (uint32_t(d[2]) << 16)) + 1u;
    if (d[3] & 0x10u) return false;     /* interlaced */
    const uint32_t ha = word(4) + 1u, hb = word(6) + 1u, hf = (word(8) & 0x7fffu) + 1u, hs = word(10) + 1u;
    const uint32_t va = word(12) + 1u, vb = word(14) + 1u, vf = (word(16) & 0x7fffu) + 1u, vs = word(18) + 1u;
    if (ha + hb > 0xffffu || va + vb > 0xffffu || hf + hs > hb || vf + vs > vb) return false;
    m = VideoMode{};
    m.pclkKhz    = typeSeven ? raw : raw * 10u;
    m.hdisplay   = static_cast<uint16_t>(ha);
    m.hsyncStart = static_cast<uint16_t>(ha + hf);
    m.hsyncEnd   = static_cast<uint16_t>(ha + hf + hs);
    m.htotal     = static_cast<uint16_t>(ha + hb);
    m.vdisplay   = static_cast<uint16_t>(va);
    m.vsyncStart = static_cast<uint16_t>(va + vf);
    m.vsyncEnd   = static_cast<uint16_t>(va + vf + vs);
    m.vtotal     = static_cast<uint16_t>(va + vb);
    m.hNeg = (word(8) & 0x8000u) == 0u;
    m.vNeg = (word(16) & 0x8000u) == 0u;
    return true;
}

/* CTA-861 progressive formats that computer monitors commonly list by code only. */
static inline bool ctaVicMode(uint8_t vic, VideoMode &m)
{
    struct Entry { uint8_t vic; uint32_t pclk; uint16_t h[4], v[4]; };
    static constexpr Entry kModes[] = {
        {4,   74250u, {1280, 1390, 1430, 1650}, {720, 725, 730, 750}},
        {16, 148500u, {1920, 2008, 2052, 2200}, {1080, 1084, 1089, 1125}},
        {63, 297000u, {1920, 2008, 2052, 2200}, {1080, 1084, 1089, 1125}},
        {95, 297000u, {3840, 4016, 4104, 4400}, {2160, 2168, 2178, 2250}},
        {97, 594000u, {3840, 4016, 4104, 4400}, {2160, 2168, 2178, 2250}},
    };
    for (const auto &e : kModes) {
        if (e.vic != vic) continue;
        m = VideoMode{};
        m.pclkKhz = e.pclk;
        m.hdisplay = e.h[0]; m.hsyncStart = e.h[1]; m.hsyncEnd = e.h[2]; m.htotal = e.h[3];
        m.vdisplay = e.v[0]; m.vsyncStart = e.v[1]; m.vsyncEnd = e.v[2]; m.vtotal = e.v[3];
        return true;
    }
    return false;
}

template <class Visit>
static inline void forEachEdidMode(const uint8_t *edid, uint32_t length, Visit visit)
{
    EdidSummary timing{};
    VideoMode mode{};
    for (uint32_t index = 0; index < 4u; ++index)
        if (parseEdidBlock0(edid, timing, index) && videoModeFromEdid(timing, mode)) visit(mode);
    if (length < 256u || !edid[126] || !edidBlockSumOk(edid + 128)) return;
    const uint8_t *ext = edid + 128;
    if (ext[0] == 0x02u && ext[1] >= 3u) {
        const uint32_t end = ext[2] >= 4u && ext[2] <= 127u ? ext[2] : 0u;
        for (uint32_t at = 4; at < end;) {
            const uint32_t tag = ext[at] >> 5, count = ext[at] & 31u;
            if (at + 1u + count > end) break;
            for (uint32_t i = 0; tag == 2u && i < count; ++i) {
                const uint8_t svd = ext[at + 1u + i];
                const uint8_t vic = (svd >= 129u && svd <= 192u) ? uint8_t(svd & 127u) : svd;   /* native bit */
                if (ctaVicMode(vic, mode)) visit(mode);
            }
            at += 1u + count;
        }
        for (uint32_t at = end; end && at + 18u <= 127u; at += 18u)
            if (parseEdidBlock0(edid, timing, 0, ext + at) && videoModeFromEdid(timing, mode)) visit(mode);
    } else if (ext[0] == 0x70u) {
        /* DisplayID section: tag, version, length, type, extension count, then data blocks */
        const uint32_t stop = 5u + ext[2] <= 127u ? 5u + ext[2] : 0u;
        for (uint32_t at = 5; at + 3u <= stop;) {
            const uint32_t tag = ext[at], bytes = ext[at + 2u];
            if ((!tag && !bytes) || at + 3u + bytes > stop) break;
            if (tag == 0x03u || (tag == 0x22u && !(ext[at + 1u] & 0x70u)))
                for (uint32_t i = 0; i + 20u <= bytes; i += 20u)
                    if (displayIdTiming(ext + at + 3u + i, tag == 0x22u, mode)) visit(mode);
            at += 3u + bytes;
        }
    }
}

/* Best mode this path can drive: the sink's preferred resolution first, then the largest area, then the
 * highest rate that does not exceed maxHz. */
static inline bool bestExternalMode(const uint8_t *edid, uint32_t length, uint32_t mbps, uint32_t lanes,
                                    uint32_t maxHz, VideoMode &out)
{
    EdidSummary summary{};
    if (!edid || length < 128u || !parseEdidBlock0(edid, summary)) return false;
    uint64_t best = 0;
    forEachEdidMode(edid, length, [&](const VideoMode &m) {
        const uint32_t rate = modeMilliHz(m);
        if (!externalModeFits(m, mbps, lanes) || rate < 23000u || rate > maxHz * 1000u + 500u) return;
        const bool native = m.hdisplay == summary.hActive && m.vdisplay == summary.vActive;
        const uint64_t score = (uint64_t(native) << 60) | (uint64_t(m.hdisplay) * m.vdisplay << 24) | rate;
        if (score > best) { best = score; out = m; }
    });
    return best && fitFastMode(out);
}

/* True when HBR3 opens a mode that HBR2 on the same lanes cannot carry. */
static inline bool externalWantsHbr3(const uint8_t *edid, uint32_t length, uint32_t lanes)
{
    EdidSummary summary{};
    VideoMode now{}, fast{};
    if (!edid || length < 128u || lanes != 4u || !parseEdidBlock0(edid, summary) || isCysPanel(summary)) return false;
    return bestExternalMode(edid, length, 8100u, lanes, 240u, fast) && externalIsFast(fast) &&
           (!bestExternalMode(edid, length, 5400u, lanes, 240u, now) ||
            uint64_t(fast.hdisplay) * fast.vdisplay >= uint64_t(now.hdisplay) * now.vdisplay);
}

/* The second refresh rate to publish next to a fast mode: same picture, at most 60 Hz. */
static inline bool externalSlowTiming(const VideoMode &fast, const uint8_t *edid, uint32_t length, VideoMode &slow)
{
    return externalIsFast(fast) && bestExternalMode(edid, length, 8100u, 4u, 60u, slow) && !externalIsFast(slow) &&
           slow.hdisplay == fast.hdisplay && slow.vdisplay == fast.vdisplay;
}

struct ExternalIdentity {
    char     mfg[4] = {};
    char     name[14] = {};
    uint16_t product = 0, year = 0;
    uint8_t  week = 0;
    uint32_t serial = 0;                /* also keys IOMFBUUID: stable per sink, never 0 */
    uint32_t widthMm = 0, heightMm = 0;
    uint32_t red[2] = {}, green[2] = {}, blue[2] = {}, white[2] = {};   /* 16.16 */
};

static inline bool externalIdentity(const uint8_t *edid, uint32_t length, ExternalIdentity &id)
{
    id = ExternalIdentity{};
    EdidSummary summary{};
    if (!edid || length < 128u || !parseEdidBlock0(edid, summary)) return false;
    memcpy(id.mfg, summary.mfg, sizeof(id.mfg));
    memcpy(id.name, summary.monitorName, sizeof(id.name));
    id.product = summary.product;
    id.week = edid[16] <= 54u ? edid[16] : 0u;
    id.year = static_cast<uint16_t>(1990u + edid[17]);
    id.serial = uint32_t(edid[12]) | (uint32_t(edid[13]) << 8) | (uint32_t(edid[14]) << 16) | (uint32_t(edid[15]) << 24);
    if (!id.serial) id.serial = (uint32_t(edid[8]) << 24) | (uint32_t(edid[9]) << 16) | summary.product;
    if (!id.name[0]) {                  /* no name descriptor: "BOE 0A52" */
        static const char kHex[] = "0123456789ABCDEF";
        memcpy(id.name, summary.mfg, 3u);
        id.name[3] = ' ';
        for (uint32_t i = 0; i < 4u; ++i) id.name[4u + i] = kHex[(summary.product >> (12u - 4u * i)) & 15u];
        id.name[8] = 0;
    }
    /* The preferred timing gives millimetres, the basic block only centimetres. Trust it when they agree. */
    const uint32_t cmW = edid[21], cmH = edid[22];
    const uint32_t mmW = edid[66] | (uint32_t(edid[68] & 0xf0u) << 4), mmH = edid[67] | (uint32_t(edid[68] & 15u) << 8);
    const bool agree = mmW && mmH && mmW + 10u >= cmW * 10u && mmW <= cmW * 10u + 10u &&
                       mmH + 10u >= cmH * 10u && mmH <= cmH * 10u + 10u;
    if (agree) { id.widthMm = mmW; id.heightMm = mmH; }
    else if (cmW && cmH) { id.widthMm = cmW * 10u; id.heightMm = cmH * 10u; }
    auto axis = [edid](uint32_t high, uint32_t low, uint32_t shift) {
        return ((uint32_t(edid[high]) << 2) | ((edid[low] >> shift) & 3u)) << 6;     /* 10-bit fraction -> 16.16 */
    };
    id.red[0] = axis(27, 25, 6);   id.red[1] = axis(28, 25, 4);
    id.green[0] = axis(29, 25, 2); id.green[1] = axis(30, 25, 0);
    id.blue[0] = axis(31, 26, 6);  id.blue[1] = axis(32, 26, 4);
    id.white[0] = axis(33, 26, 2); id.white[1] = axis(34, 26, 0);
    return true;
}

struct TpgRegs { uint32_t hsyncCtl, vPeriod, vPw, dispVStart, dispVEnd, displayHctl; };

/* DP P0 timing engine values (msm_dp_panel_tpg_config arithmetic). */
static inline TpgRegs dpTpgRegs(const VideoMode &m)
{
    TpgRegs r{};
    const uint32_t ht = m.htotal, vt = m.vtotal;
    const uint32_t hsw = m.hsyncEnd - m.hsyncStart, vsw = m.vsyncEnd - m.vsyncStart;
    const uint32_t hfp = m.hsyncStart - m.hdisplay, vfp = m.vsyncStart - m.vdisplay;
    const uint32_t hStartX = ht - m.hsyncStart;
    const uint32_t hEndX = ht - hfp - 1u;
    r.hsyncCtl    = (ht << 16) | hsw;
    r.vPeriod     = ht * vt;
    r.vPw         = ht * vsw;
    r.dispVStart  = (vt - m.vsyncStart) * ht + hStartX;
    r.dispVEnd    = (vt - vfp) * ht - hfp - 1u;
    r.displayHctl = (hEndX << 16) | hStartX;
    return r;
}


// ============================================================================
// 5.43: DPU second display path for DP0: VIG_3 -> LM_2 -> PINGPONG_2 -> INTF_0,
// driven by CTL_2, mirroring a centred crop of what VIG_0/VIG_1 scan out.
// Block bases: x1e80100 catalogue in the local msm.ko (offsets from MDP
// 0x0AE01000): CTL_n 0x15000+n*0x1000, VIG_0/3 0x4000/0xA000 (xin 0/12),
// LM_2 0x46000 (-> PINGPONG_2 0x6B000), INTF_0 0x34000 (DP, controller 0,
// underrun/vsync = MDP_SSPP_TOP0_INTR bits 24/25).
// Register semantics cross-checked against the Linux eDP INTF_5 / CTL_0 / LM_0
// state in research/2026-12-06-gpu-g5-0-linux/90hz/dri0/kms.txt.
// ============================================================================
static constexpr uint32_t kMdpCtl0           = 0x15000u;
static constexpr uint32_t kMdpCtl1           = 0x16000u;
static constexpr uint32_t kMdpCtl2           = 0x17000u;
static constexpr uint32_t kMdpDma1           = 0x26000u;
static constexpr uint32_t kMdpVig0           = 0x4000u;
static constexpr uint32_t kMdpVig2           = 0x8000u;
static constexpr uint32_t kMdpVig3           = 0xA000u;
static constexpr uint32_t kMdpLm0            = 0x44000u;
static constexpr uint32_t kMdpLm2            = 0x46000u;
static constexpr uint32_t kMdpLm3            = 0x47000u;
static constexpr uint32_t kMdpMerge1         = 0x4f000u;
static constexpr uint32_t kMdpIntf0          = kDpPorts[0].intfBase();
static constexpr uint32_t kMdpIntf5          = 0x39000u;
static constexpr uint32_t kMdpIntrStatus     = 0x014u;
static constexpr uint32_t kMdpIntrClear      = 0x018u;
/* CTL */
static constexpr uint32_t kCtlLayerLm0       = 0x000u;
static constexpr uint32_t kCtlLayerLm2       = 0x008u;
static constexpr uint32_t kCtlLayerExtLm2    = 0x048u;
static constexpr uint32_t kCtlLayerExt2Lm2   = 0x078u;
static constexpr uint32_t kCtlLayerExt3Lm2   = 0x0A8u;
static constexpr uint32_t kCtlLayerExt4Lm2   = 0x0C0u;
static constexpr uint32_t kCtlTop            = 0x014u;
static constexpr uint32_t kCtlFlush          = 0x018u;
static constexpr uint32_t kCtlIntfActive     = 0x0F4u;
static constexpr uint32_t kCtlFetchActive    = 0x0FCu;
static constexpr uint32_t kCtlIntfFlush      = 0x110u;
static constexpr uint32_t kCtlTopVideoGroup  = 0xFu << 28;   /* default group id, video mode */
static constexpr uint32_t kCtlBorderOut      = 1u << 24;
static constexpr uint32_t kCtlVig0Shift      = 0u;
static constexpr uint32_t kCtlVig3Shift      = 26u;
static constexpr uint32_t kCtlFlushControl   = 1u << 17;
static constexpr uint32_t kCtlFlushVig3      = 1u << 18;
static constexpr uint32_t kCtlFlushLm2       = 1u << 8;
static constexpr uint32_t kCtlFlushIntf      = 1u << 31;
static constexpr uint32_t kCtlFetchVig3      = 1u << 19;
/* LM */
static constexpr uint32_t kLmOpMode          = 0x000u;
static constexpr uint32_t kLmOutSize         = 0x004u;
static constexpr uint32_t kLmBorder0         = 0x008u;
static constexpr uint32_t kLmBorder1         = 0x010u;
static constexpr uint32_t kLmCopyEnd         = 0x128u;      /* blend stages 0x20..0x124 */
/* SSPP */
static constexpr uint32_t kSsppSrcSize       = 0x000u;
static constexpr uint32_t kSsppImgSize       = 0x004u;
static constexpr uint32_t kSsppSrcXy         = 0x008u;
static constexpr uint32_t kSsppOutSize       = 0x00Cu;
static constexpr uint32_t kSsppOutXy         = 0x010u;
static constexpr uint32_t kSsppClkCtrl       = 0x330u;
/* fetch state that changes with every flip (address, stride, format, UBWC) */
static constexpr uint32_t kSsppFetchRegs[] = {0x14u, 0x18u, 0x1Cu, 0x20u, 0x24u, 0x28u, 0x30u, 0x34u, 0x38u, 0x44u, 0x48u};
/* QoS / CDP (as the R1 cursor copies them for DMA pipes) */
static constexpr uint32_t kSsppQosRegs[] = {0x60u, 0x64u, 0x68u, 0x6Cu, 0x74u, 0x78u, 0x134u};
/* INTF */
static constexpr uint32_t kIntfTimingEn      = 0x000u;
static constexpr uint32_t kIntfConfig        = 0x004u;
static constexpr uint32_t kIntfHsync         = 0x008u;
static constexpr uint32_t kIntfVPeriodF0     = 0x00Cu;
static constexpr uint32_t kIntfVPeriodF1     = 0x010u;
static constexpr uint32_t kIntfVPwF0         = 0x014u;
static constexpr uint32_t kIntfVPwF1         = 0x018u;
static constexpr uint32_t kIntfDispVStartF0  = 0x01Cu;
static constexpr uint32_t kIntfDispVStartF1  = 0x020u;
static constexpr uint32_t kIntfDispVEndF0    = 0x024u;
static constexpr uint32_t kIntfDispVEndF1    = 0x028u;
static constexpr uint32_t kIntfActVStartF0   = 0x02Cu;
static constexpr uint32_t kIntfActVStartF1   = 0x030u;
static constexpr uint32_t kIntfActVEndF0     = 0x034u;
static constexpr uint32_t kIntfActVEndF1     = 0x038u;
static constexpr uint32_t kIntfDispHctl      = 0x03Cu;
static constexpr uint32_t kIntfActHctl       = 0x040u;
static constexpr uint32_t kIntfBorderColor   = 0x044u;
static constexpr uint32_t kIntfUnderflowClr  = 0x048u;
static constexpr uint32_t kIntfHsyncSkew     = 0x04Cu;
static constexpr uint32_t kIntfPolarity      = 0x050u;
static constexpr uint32_t kIntfConfig2       = 0x060u;
static constexpr uint32_t kIntfDispDataHctl  = 0x064u;
static constexpr uint32_t kIntfActDataHctl   = 0x068u;
static constexpr uint32_t kIntfPanelFormat   = 0x090u;
static constexpr uint32_t kIntfFrameLineEn   = 0x0A8u;
static constexpr uint32_t kIntfFrameCount    = 0x0ACu;
static constexpr uint32_t kIntfLineCount     = 0x0B0u;
static constexpr uint32_t kIntfProgFetch     = 0x170u;
static constexpr uint32_t kIntfMux           = 0x25Cu;
static constexpr uint32_t kIntfConfigDp      = 0x00800000u;  /* Linux INTF_5 (DP type) live value */
static constexpr uint32_t kIntfCfg2DataHctl  = 1u << 4;
static constexpr uint32_t kIntfCfg2WideBus   = 1u << 0;
/* VBIF (0x0AEB0000) */
static constexpr uint32_t kVbifRdLimConf3    = 0x0BCu;
static constexpr uint32_t kVbifRdLimConf0    = 0x0B0u;
static constexpr uint32_t kVbifHaltCtrl0     = 0x200u;
static constexpr uint32_t kVig3Xin           = 12u;

/* ctl=13 options (debug.x1e_dp0_mirror_opt) */
static constexpr uint32_t kMirOptNoVbif      = 1u << 0;   /* leave VBIF xin 12 as is */
static constexpr uint32_t kMirOptCropOrigin  = 1u << 2;   /* crop at (0,0) instead of the centre */
static constexpr uint32_t kMirOptNoQos       = 1u << 5;   /* do not copy VIG_0 QoS/CDP */
static constexpr uint32_t kMirOptBorderOnly  = 1u << 6;   /* LM_2 border colour only, no VIG_3 (fetch-free test) */
static constexpr uint32_t kMirOptRetrigger   = 1u << 4;   /* DP STATE_CTRL idle -> SEND_VIDEO after INTF_0 starts */
static constexpr uint32_t kMirOptFmt8bpc     = 1u << 7;   /* PANEL_FORMAT 0x213F instead of Linux's 0x2100 */
static constexpr uint32_t kMirOptWideBus     = 1u << 8;   /* 2 px/clk as Linux runs DP: INTF wide bus, P0 widen, pixel clk / 2 */
static constexpr uint32_t kMirOptPeriphFlush = 1u << 9;   /* CTL_PERIPH_FLUSH INTF_0 + DP MAINLINK flush mode SDE periph */
static constexpr uint32_t kMirOptIntfCfg0    = 1u << 10;  /* INTF_CONFIG 0 (UEFI's INTF_5) instead of 0x00800000 */
static constexpr uint32_t kMirOptNoFbBoundary = 1u << 11; /* do not set DP MAINLINK_CTRL FB_BOUNDARY_SEL (bit 25) */
static constexpr uint32_t kMirOptMisr        = 1u << 12;
static constexpr uint32_t kMirOptSplit       = 1u << 14;
static constexpr uint32_t kMirOptOpaque      = 1u << 15;
static constexpr uint32_t kMirOptScale       = 1u << 16;
static constexpr uint32_t kMirOptEarlySend   = 1u << 17;
static constexpr uint32_t kMirOptCursor      = 1u << 18;
static constexpr uint32_t kMirOptCtl1        = 1u << 19;
static constexpr uint32_t kMirOptDma1        = 1u << 20;
static constexpr uint32_t kMirOptActive      = 1u << 21;
static constexpr uint32_t kMirOptDualFetch   = 1u << 22;
static constexpr uint32_t kRetiming = 1u << 29;
static constexpr uint32_t kIndependentFetch = 1u << 30;
static constexpr uint32_t kDesktopOptions = kMirOptWideBus | kMirOptPeriphFlush | kMirOptMisr |
    kMirOptSplit | kMirOptOpaque | kMirOptScale | kMirOptEarlySend | kMirOptCursor | kMirOptCtl1 | kMirOptActive;

static inline uint32_t mirrorCtl(uint32_t opts)
{
    return (opts & kMirOptCtl1) ? kMdpCtl1 : kMdpCtl2;
}

static inline uint32_t mirrorPipeFlush(uint32_t opts)
{
    if (opts & kMirOptDma1) return 1u << 12;
    return kCtlFlushVig3 | ((opts & kMirOptDualFetch) ? (1u << 2) : 0u);
}
static constexpr uint32_t kCtlPeriphFlush    = 0x128u;
static constexpr uint32_t kCtlFlushPeriph    = 1u << 30;

struct DpuIntfRegs {
    uint32_t hsync, vPeriod, vPw, dispVStart, dispVEnd, actVStart, actVEnd, dispHctl, actHctl;
    uint32_t polarity, config2, dataHctl;
};

/* INTF timing engine for a DP-type interface: the front porches fold into the
 * back porches (bottom-right aligned timing), DISPLAY_V_START carries the
 * horizontal sync+back porch, the active window equals the display window.
 * wideBus = 2 pixels per clock (horizontal values halved). Reproduces the
 * Linux eDP INTF_5 state (see test). */
static inline DpuIntfRegs dpuIntfRegsFor(const VideoMode &m, bool wideBus)
{
    uint32_t width = m.hdisplay;
    uint32_t hsw = m.hsyncEnd - m.hsyncStart;
    uint32_t hbp = (m.htotal - m.hsyncEnd) + (m.hsyncStart - m.hdisplay);
    const uint32_t vsw = m.vsyncEnd - m.vsyncStart;
    const uint32_t vbp = (m.vtotal - m.vsyncEnd) + (m.vsyncStart - m.vdisplay);
    if (wideBus) { width >>= 1; hsw >>= 1; hbp >>= 1; }
    const uint32_t hp = hsw + hbp + width;
    const uint32_t vp = vsw + vbp + m.vdisplay;
    DpuIntfRegs r{};
    r.hsync = (hp << 16) | hsw;
    r.vPeriod = vp * hp;
    r.vPw = vsw * hp;
    const uint32_t hStart = hsw + hbp;
    r.dispVStart = (vsw + vbp) * hp + hStart;
    r.dispVEnd = vp * hp - 1u;
    r.actVStart = r.dispVStart;
    r.actVEnd = r.actVStart + m.vdisplay * hp - 1u;
    r.actHctl = ((hStart + width - 1u) << 16) | hStart;
    r.dispHctl = r.actHctl;
    r.polarity = (m.vNeg ? 2u : 0u) | (m.hNeg ? 1u : 0u);
    r.config2 = kIntfCfg2DataHctl | (wideBus ? kIntfCfg2WideBus : 0u);
    r.dataHctl = r.actHctl;
    return r;
}

/* CTL_LAYER for LM_2 with VIG_3 at the stage VIG_0 has on LM_0 (so LM_0's
 * blend-stage registers apply unchanged), border output as on LM_0. */
static inline uint32_t ctlLayerVig3FromLm0(uint32_t ctl0LayerLm0)
{
    uint32_t stage = (ctl0LayerLm0 >> kCtlVig0Shift) & 7u;
    if (stage == 0u) stage = 2u; /* VIG_0 not staged (should not happen): DPU_STAGE_0 */
    return (ctl0LayerLm0 & kCtlBorderOut) | (stage << kCtlVig3Shift);
}

/* Crop window of outW x outH inside the scanned-out image, aligned to UBWC
 * tiles (16 px x 4 lines for 32-bit RGB). */
static inline bool dpuMirrorCrop(uint32_t imgW, uint32_t imgH, uint32_t outW, uint32_t outH, bool centre,
                                 uint32_t &sx, uint32_t &sy, uint32_t &w, uint32_t &h)
{
    if (!imgW || !imgH || !outW || !outH) return false;
    w = outW < imgW ? outW : imgW;
    h = outH < imgH ? outH : imgH;
    sx = centre ? ((imgW - w) / 2u) & ~15u : 0u;
    sy = centre ? ((imgH - h) / 2u) & ~3u : 0u;
    return true;
}

struct MirrorReport {
    uint32_t ctl0Layer = 0, ctlLayer = 0, imgSize = 0, sx = 0, sy = 0, w = 0, h = 0;
    uint32_t vbifLimBefore = 0, vbifLimAfter = 0, vbifHaltBefore = 0, vbifHaltAfter = 0;
    uint32_t lmOp = 0, intfCfg = 0, panelFmt = 0;
};

static inline bool dpuMirrorFit(uint32_t width, uint32_t height, uint32_t targetWidth, uint32_t targetHeight)
{
    return width && height && targetWidth && targetHeight && width <= 5120u && height <= 4096u &&
           targetWidth <= 2560u && targetHeight <= 4096u && width >= targetWidth && width <= 2u * targetWidth &&
           width * targetHeight == height * targetWidth;
}

static inline void dpuMirrorScaler(volatile uint32_t *mdp, uint32_t pipe, uint32_t source, uint32_t target)
{
    volatile uint32_t *scaler = mdp + (pipe + 0xa00u) / 4u;
    if (source == target) {
        scaler[1] = 1u << 14;
        return;
    }
    const auto phase = [](uint32_t pixels, uint32_t output) {
        return static_cast<uint32_t>((static_cast<uint64_t>(pixels) << 21) / output);
    };
    const uint32_t horizontal = phase(source & 0xffffu, target & 0xffffu);
    const uint32_t vertical = phase(source >> 16, target >> 16);
    for (uint32_t channel = 0; channel != 4; ++channel) {
        scaler[0x90u / 4u + channel] = 0u;
        scaler[0x10u / 4u + channel] = (channel & 1u) ? vertical : horizontal;
    }
    scaler[0x20u / 4u] = 0x02040204u;
    scaler[0x40u / 4u] = source;
    scaler[0x44u / 4u] = source;
    scaler[0x48u / 4u] = target;
    scaler[1] = (1u << 31) | (3u << 16) | (1u << 14) | 1u;
}

/* Copy VIG_0's per-flip fetch state to VIG_3 and flush it on CTL_2.
 * Called after every internal flip while the mirror is on (CTL lock held). */
static inline void dpuMirrorSyncFetch(volatile uint32_t *mdp, uint32_t opts = 0u)
{
    if (opts & (kIndependentFetch | kRetiming)) return;
    const uint32_t source = (opts & kMirOptDma1) ? kMdpDma1 : kMdpVig3;
    for (uint32_t off : kSsppFetchRegs) {
        const uint32_t value = mdp[(kMdpVig0 + off) / 4u];
        mdp[(source + off) / 4u] = value;
        if (opts & kMirOptDualFetch) mdp[(kMdpVig2 + off) / 4u] = value;
    }
    mdp[(mirrorCtl(opts) + kCtlFlush) / 4u] = mirrorPipeFlush(opts);
}

static inline void dpuExternalCursorLayer(volatile uint32_t *mdp, uint32_t opts, bool show)
{
    const uint32_t control = mirrorCtl(opts) / 4u;
    const uint32_t active = mdp[control + kCtlFetchActive / 4u];
    const bool staged = (active & 2u) != 0;
    if (!show && !staged) return;
    uint32_t flush = 1u << 12;
    if (show != staged) {
        const uint32_t mixers = (opts & kMirOptSplit) ? 2u : 1u;
        for (uint32_t side = 0; side < mixers; ++side) {
            volatile uint32_t &layer = mdp[control + kCtlLayerLm2 / 4u + side];
            layer = (layer & ~(7u << 21)) | (show ? 6u << 21 : 0u);
            flush |= kCtlFlushLm2 << side;
        }
        mdp[control + kCtlFetchActive / 4u] = show ? (active | 2u) : (active & ~2u);
        flush |= kCtlFlushControl;
    }
    mdp[control + kCtlFlush / 4u] = flush;
}

/* Source sizes one external flip can scan out to a targetWidth x targetHeight panel (scaler up to 2:1 down). */
static inline bool dpuExternalSourceFits(uint64_t width, uint64_t height, uint32_t targetWidth, uint32_t targetHeight)
{
    return width >= 640u && height >= 400u && !(width & 1u) && !(targetWidth & 3u) && targetWidth && targetHeight &&
           width <= kExternalMaxSrcWidth && height <= kExternalMaxSrcHeight &&
           width <= 2ull * targetWidth && height <= 2ull * targetHeight;
}

/* The dual fetch has no headroom left to scale down while a fast mode is on. */
static inline bool dpuFastSourceFits(uint64_t width, uint64_t height, uint32_t targetWidth, uint32_t targetHeight)
{
    return width <= targetWidth && height <= targetHeight;
}

static inline bool dpuExternalGeometry(volatile uint32_t *mdp, uint32_t opts, uint32_t width, uint32_t height,
                                       uint32_t targetWidth, uint32_t targetHeight)
{
    if (!mdp || !dpuExternalSourceFits(width, height, targetWidth, targetHeight) ||
        !(opts & kMirOptDualFetch) || !(opts & kMirOptCtl1) ||
        (opts & (kMirOptBorderOnly | kMirOptDma1))) return false;
    const uint32_t source = (height << 16) | (width / 2u);
    const uint32_t target = (targetHeight << 16) | (targetWidth / 2u);
    for (uint32_t part = 0; part < 2; ++part) {
        const uint32_t pipe = part ? kMdpVig3 : kMdpVig2;
        mdp[(pipe + kSsppSrcSize) / 4u] = source;
        mdp[(pipe + kSsppImgSize) / 4u] = (height << 16) | width;
        mdp[(pipe + kSsppSrcXy) / 4u] = part * (width / 2u);
        mdp[(pipe + kSsppOutSize) / 4u] = target;
        mdp[(pipe + kSsppOutXy) / 4u] = part * (targetWidth / 2u);
        dpuMirrorScaler(mdp, pipe, source, target);
        for (uint32_t channel = 0; channel < 3u; ++channel)
            mdp[(pipe + 0x108u + channel * 0x10u) / 4u] = source;
    }
    return true;
}

static inline void dpuMirrorCursor(volatile uint32_t *mdp, uint32_t opts)
{
    if (opts & (kIndependentFetch | kRetiming)) return;
    if (!(opts & kMirOptCursor) || (opts & (kMirOptDma1 | kMirOptBorderOnly))) return;
    const uint32_t control = mirrorCtl(opts) / 4u;
    const volatile uint32_t *inner = mdp + 0x24000u / 4u;
    volatile uint32_t *outer = mdp + kMdpDma1 / 4u;
    const uint32_t sourceSize = mdp[(kMdpVig3 + kSsppSrcSize) / 4u];
    const uint32_t outputSize = mdp[(kMdpVig3 + kSsppOutSize) / 4u];
    const uint32_t halves = (opts & kMirOptDualFetch) ? 2u : 1u;
    const uint32_t offset = mdp[((halves == 2u ? kMdpVig2 : kMdpVig3) + kSsppSrcXy) / 4u];
    const uint32_t srcWidth = (sourceSize & 0xffffu) * halves, srcHeight = sourceSize >> 16;
    const uint32_t width = (outputSize & 0xffffu) * halves, height = outputSize >> 16;
    if (!srcWidth || !srcHeight || !width || !height) return;
    const uint32_t pos = inner[kSsppOutXy / 4u];
    const int32_t left = int32_t(pos & 0xffffu) - int32_t(offset & 0xffffu);
    const int32_t top = int32_t(pos >> 16) - int32_t(offset >> 16);
    const uint32_t glyph = inner[kSsppOutSize / 4u];
    const uint32_t glyphWidth = glyph & 0xffffu, glyphHeight = glyph >> 16;
    const uint32_t clipLeft = left < 0 ? uint32_t(-left) : 0u;
    const uint32_t clipTop = top < 0 ? uint32_t(-top) : 0u;
    const uint32_t destLeft = left <= 0 ? 0u : (uint32_t(left) * width) / srcWidth;
    const uint32_t destTop = top <= 0 ? 0u : (uint32_t(top) * height) / srcHeight;
    const bool show = (mdp[(kMdpCtl0 + kCtlFetchActive) / 4u] & 1u) &&
        glyphWidth <= 128u && glyphHeight <= 128u && clipLeft < glyphWidth && clipTop < glyphHeight &&
        destLeft < width && destTop < height;
    const uint32_t active = mdp[control + kCtlFetchActive / 4u];
    const bool staged = (active & 2u) != 0;
    if (!show && !staged) return;
    if (show) {
        const uint32_t span = glyphWidth - clipLeft < width - destLeft ? glyphWidth - clipLeft : width - destLeft;
        const uint32_t rows = glyphHeight - clipTop < height - destTop ? glyphHeight - clipTop : height - destTop;
        const uint32_t size = (rows << 16) | span;
        if (!staged) {
            outer[kSsppClkCtrl / 4u] = inner[kSsppClkCtrl / 4u];
            for (uint32_t off : kSsppQosRegs) outer[off / 4u] = inner[off / 4u];
        }
        for (uint32_t off : kSsppFetchRegs) outer[off / 4u] = inner[off / 4u];
        outer[kSsppSrcSize / 4u] = size;
        outer[kSsppImgSize / 4u] = inner[kSsppImgSize / 4u];
        outer[kSsppSrcXy / 4u] = inner[kSsppSrcXy / 4u] + (clipTop << 16) + clipLeft;
        outer[kSsppOutSize / 4u] = size;
        outer[kSsppOutXy / 4u] = (destTop << 16) | destLeft;
        for (uint32_t channel = 0; channel < 3u; ++channel)
            outer[(0x108u + channel * 0x10u) / 4u] = size;
    }
    dpuExternalCursorLayer(mdp, opts, show);
}

/* 4x4 ordered dither in PINGPONG_2/3, only for 6 bpc output. Register layout and matrix as in the sc7280+ pingpong. */
static constexpr uint32_t kMdpPp2 = 0x6B000u, kMdpPp3 = 0x6C000u, kPpDither = 0xE0u;

static inline void dpuExternalDither(volatile uint32_t *mdp, bool sixBit, bool split = true)
{
    static constexpr uint32_t kMatrix[4] = {0x5D7Fu, 0x91B3u, 0x6E4Cu, 0xA280u};
    for (uint32_t side = 0; side <= static_cast<uint32_t>(split); ++side) {
        volatile uint32_t *dither = mdp + ((side ? kMdpPp3 : kMdpPp2) + kPpDither) / 4u;
        if (sixBit) {
            dither[1] = 0u;                                     /* 6 bits on all components */
            for (uint32_t row = 0; row < 4u; ++row) dither[2u + row] = kMatrix[row];
        }
        dither[0] = sixBit ? 1u : 0u;
    }
}

/* Programs the external mirror and starts the selected timing engine.
 * mdp: MDP 0x0AE01000 words, vbif: 0x0AEB0000 words (may be null). */
static inline void dpuMirrorEnable(volatile uint32_t *mdp, volatile uint32_t *vbif, const VideoMode &m,
                                   uint32_t opts, MirrorReport &rep, const DpHardware &hw = kDpPorts[0])
{
    auto R = [&](uint32_t off) -> uint32_t { return mdp[off / 4u]; };
    auto W = [&](uint32_t off, uint32_t v) { mdp[off / 4u] = v; };
    const bool borderOnly = (opts & kMirOptBorderOnly) != 0u;
    const bool split = (opts & kMirOptSplit) != 0u;
    const bool opaque = (opts & kMirOptOpaque) != 0u;
    const bool dma = (opts & kMirOptDma1) != 0u;
    const bool dual = (opts & kMirOptDualFetch) != 0u;
    rep = MirrorReport{};

    /* VBIF: xin 12 read limit and halt (UEFI only set up the pipes it used) */
    if (vbif && !(opts & kMirOptNoVbif) && !borderOnly && !dma) {
        rep.vbifLimBefore = vbif[kVbifRdLimConf3 / 4u];
        rep.vbifHaltBefore = vbif[kVbifHaltCtrl0 / 4u];
        uint32_t lim = rep.vbifLimBefore;
        if ((lim & 0xFFu) == 0u) lim |= vbif[kVbifRdLimConf0 / 4u] & 0xFFu; /* xin 12 <- xin 0 (VIG_0) */
        vbif[kVbifRdLimConf3 / 4u] = lim;
        vbif[kVbifHaltCtrl0 / 4u] = rep.vbifHaltBefore & ~((1u << kVig3Xin) | (dual ? 1u << 8 : 0u));
        rep.vbifLimAfter = vbif[kVbifRdLimConf3 / 4u];
        rep.vbifHaltAfter = vbif[kVbifHaltCtrl0 / 4u];
    }

    /* VIG_3: clock control first, then a copy of VIG_0's fetch + QoS state, then the crop */
    /* UEFI source split leaves VIG_0 IMG_SIZE at 0 and fetches the left half (SRC_SIZE 1472x1840): the scanned-out
     * image is then twice VIG_0's source width (5.43 live dump). */
    rep.imgSize = R(kMdpVig0 + kSsppImgSize);
    if ((rep.imgSize & 0xFFFFu) == 0u || (rep.imgSize >> 16) == 0u) {
        const uint32_t src = R(kMdpVig0 + kSsppSrcSize);
        rep.imgSize = ((src >> 16) << 16) | ((src & 0xFFFFu) * 2u);
    }
    const uint32_t imgW = rep.imgSize & 0xFFFFu, imgH = rep.imgSize >> 16;
    dpuMirrorCrop(imgW, imgH, m.hdisplay, m.vdisplay, !(opts & kMirOptCropOrigin), rep.sx, rep.sy, rep.w, rep.h);
    const bool scale = !dma && (opts & kMirOptScale) && dpuMirrorFit(imgW, imgH, m.hdisplay, m.vdisplay);
    if (scale) {
        rep.sx = rep.sy = 0u;
        rep.w = imgW;
        rep.h = imgH;
    }
    const uint32_t pipeCount = dual ? 2u : 1u;
    const uint32_t srcWidth = rep.w / pipeCount;
    const uint32_t dstWidth = (scale ? m.hdisplay : rep.w) / pipeCount;
    const uint32_t srcSize = (rep.h << 16) | srcWidth;
    const uint32_t outSize = ((scale ? uint32_t(m.vdisplay) : rep.h) << 16) | dstWidth;
    for (uint32_t part = 0; !borderOnly && part < pipeCount; ++part) {
        const uint32_t pipe = dma ? kMdpDma1 : (dual && !part ? kMdpVig2 : kMdpVig3);
        W(pipe + kSsppClkCtrl, R(kMdpVig0 + kSsppClkCtrl));
        for (uint32_t off : kSsppFetchRegs) W(pipe + off, R(kMdpVig0 + off));
        if (!(opts & kMirOptNoQos))
            for (uint32_t off : kSsppQosRegs) W(pipe + off, R(kMdpVig0 + off));
        W(pipe + kSsppSrcSize, srcSize);
        W(pipe + kSsppImgSize, rep.imgSize);
        W(pipe + kSsppSrcXy, (rep.sy << 16) | (rep.sx + part * srcWidth));
        W(pipe + kSsppOutSize, outSize);
        W(pipe + kSsppOutXy, part * dstWidth);
        if (!dma) dpuMirrorScaler(mdp, pipe, srcSize, outSize);
        for (uint32_t c = 0; c < 3u; ++c) {            /* SW pixel extension: none, fetch the rectangle */
            W(pipe + 0x100u + 0x10u * c, 0u);
            W(pipe + 0x104u + 0x10u * c, 0u);
            W(pipe + 0x108u + 0x10u * c, srcSize);
        }
    }

    /* LM_2: LM_0's blend configuration, full-width output, left mixer */
    rep.lmOp = opaque ? 2u : (R(kMdpLm0 + kLmOpMode) & ~(1u << 31));
    const uint32_t mixerWidth = split ? m.hdisplay / 2u : m.hdisplay;
    for (uint32_t side = 0; side <= static_cast<uint32_t>(split); ++side) {
        const uint32_t base = side ? kMdpLm3 : kMdpLm2;
        for (uint32_t off = 0x20u; off < kLmCopyEnd; off += 4u) W(base + off, R(kMdpLm0 + off));
        if (opaque) {
            W(base + 0x20u, 0x100u);
            W(base + 0x24u, 0x00ff0000u);
        }
        W(base + kLmOpMode, rep.lmOp | (side << 31));
        W(base + kLmOutSize, (uint32_t(m.vdisplay) << 16) | mixerWidth);
        W(base + kLmBorder0, borderOnly ? 0x0fff0000u : 0u);
        W(base + kLmBorder1, borderOnly ? 0x0fff0fffu : 0u);
    }
    if (split) W(kMdpMerge1 + 4u, 3u);

    /* INTF_0 timing (single pixel per clock, matching DP0 P0 INTF_CONFIG and the pixel clock) */
    const DpuIntfRegs t = dpuIntfRegsFor(m, (opts & kMirOptWideBus) != 0u);
    const uint32_t I = hw.intfBase();
    W(I + kIntfTimingEn, 0u);
    W(I + kIntfHsync, t.hsync);
    W(I + kIntfVPeriodF0, t.vPeriod);
    W(I + kIntfVPeriodF1, 0u);
    W(I + kIntfVPwF0, t.vPw);
    W(I + kIntfVPwF1, 0u);
    W(I + kIntfDispVStartF0, t.dispVStart);
    W(I + kIntfDispVStartF1, 0u);
    W(I + kIntfDispVEndF0, t.dispVEnd);
    W(I + kIntfDispVEndF1, 0u);
    W(I + kIntfActVStartF0, t.actVStart);
    W(I + kIntfActVStartF1, 0u);
    W(I + kIntfActVEndF0, t.actVEnd);
    W(I + kIntfActVEndF1, 0u);
    W(I + kIntfDispHctl, t.dispHctl);
    W(I + kIntfActHctl, t.actHctl);
    W(I + kIntfBorderColor, 0u);
    W(I + kIntfUnderflowClr, 0xFFu);
    W(I + kIntfHsyncSkew, 0u);
    W(I + kIntfPolarity, t.polarity);
    W(I + kIntfFrameLineEn, 3u);
    rep.intfCfg = (opts & kMirOptIntfCfg0) ? 0u : kIntfConfigDp;
    if (opts & kMirOptActive) rep.intfCfg |= (3u << 29);
    W(I + kIntfConfig, rep.intfCfg);
    rep.panelFmt = (opts & kMirOptFmt8bpc) ? 0x213Fu : 0x2100u;
    W(I + kIntfPanelFormat, rep.panelFmt);
    W(I + kIntfConfig2, t.config2);
    W(I + kIntfDispDataHctl, t.dataHctl);
    W(I + kIntfActDataHctl, 0u);
    W(I + kIntfProgFetch, 0u);
    W(I + kIntfMux, (0xFu << 16) | 2u);                 /* PINGPONG_2 */
    if (opts & kMirOptMisr) {
        W(kMdpLm2 + 0x310u, 0x400u);
        W(I + 0x180u, 0x400u);
        W(kMdpLm2 + 0x310u, 0x80000101u);
        W(I + 0x180u, 0x81000101u);
    }

    rep.ctl0Layer = R(kMdpCtl0 + kCtlLayerLm0);
    rep.ctlLayer = borderOnly ? kCtlBorderOut : ctlLayerVig3FromLm0(rep.ctl0Layer);
    if (!borderOnly && opaque) rep.ctlLayer = kCtlBorderOut | (2u << kCtlVig3Shift);
    if (!borderOnly && dma) rep.ctlLayer = kCtlBorderOut | (2u << 21);
    if (!borderOnly && dual) rep.ctlLayer |= ((rep.ctlLayer >> kCtlVig3Shift) & 7u) << 6;
    const uint32_t C = mirrorCtl(opts);
    W(C + kCtlTop, kCtlTopVideoGroup);
    W(C + kCtlLayerLm2, rep.ctlLayer);
    W(C + 0x0cu, split ? rep.ctlLayer : 0u);
    W(C + kCtlLayerExtLm2, 0u);
    W(C + kCtlLayerExt2Lm2, 0u);
    W(C + kCtlLayerExt3Lm2, 0u);
    W(C + kCtlLayerExt4Lm2, 0u);
    const uint32_t videoFetch = kCtlFetchVig3 | (dual ? 1u << 18 : 0u);
    W(C + kCtlFetchActive, borderOnly ? 0u : (dma ? 2u : videoFetch));
    W(C + kCtlIntfActive, hw.intfMask());
    W(C + kCtlIntfFlush, hw.intfMask());
    uint32_t fl = (borderOnly ? 0u : mirrorPipeFlush(opts)) | kCtlFlushControl | kCtlFlushLm2 | kCtlFlushIntf;
    if (split) {
        W(C + 0xe4u, 2u);
        W(C + 0x100u, 2u);
        fl |= (1u << 9) | (1u << 23);
    }
    if (opts & kMirOptPeriphFlush) {
        W(C + kCtlPeriphFlush, hw.intfMask());
        fl |= kCtlFlushPeriph;
    }
    W(C + kCtlFlush, fl);
    W(I + kIntfTimingEn, 1u);
}

static inline void dpuRetiming(volatile uint32_t *mdp, const VideoMode &mode, const DpHardware &hw)
{
    const DpuIntfRegs timing = dpuIntfRegsFor(mode, true);
    volatile uint32_t *intf = mdp + hw.intfBase() / 4u;
    intf[kIntfHsync / 4u] = timing.hsync;
    intf[kIntfDispHctl / 4u] = timing.dispHctl;
    intf[kIntfActHctl / 4u] = timing.actHctl;
    intf[kIntfDispDataHctl / 4u] = timing.dataHctl;
    intf[kIntfVPeriodF0 / 4u] = timing.vPeriod;
    intf[kIntfVPwF0 / 4u] = timing.vPw;
    intf[kIntfDispVStartF0 / 4u] = timing.dispVStart;
    intf[kIntfDispVEndF0 / 4u] = timing.dispVEnd;
    intf[kIntfActVStartF0 / 4u] = timing.actVStart;
    intf[kIntfActVEndF0 / 4u] = timing.actVEnd;
    intf[kIntfPolarity / 4u] = timing.polarity;
    mdp[(kMdpLm2 + 0x310u) / 4u] = 0x400u;
    intf[0x180u / 4u] = 0x400u;
    mdp[(kMdpLm2 + 0x310u) / 4u] = 0x80000101u;
    intf[0x180u / 4u] = 0x81000101u;
    mdp[(kMdpCtl1 + kCtlIntfFlush) / 4u] = hw.intfMask();
    mdp[(kMdpCtl1 + kCtlPeriphFlush) / 4u] = hw.intfMask();
    mdp[(kMdpCtl1 + kCtlFlush) / 4u] = kCtlFlushIntf | kCtlFlushPeriph;
    intf[kIntfTimingEn / 4u] = 1u;
}

static inline void dpuMirrorDisable(volatile uint32_t *mdp, const DpHardware &hw = kDpPorts[0])
{
    mdp[(hw.intfBase() + kIntfTimingEn) / 4u] = 0u;
}

/* Second half of disable, after a frame time: detach the pipe and the interface. */
static inline void dpuMirrorDetach(volatile uint32_t *mdp, uint32_t opts = 0u, const DpHardware &hw = kDpPorts[0])
{
    const uint32_t C = mirrorCtl(opts);
    mdp[(hw.intfBase() + kIntfMux) / 4u] |= 0xfu;
    uint32_t extra = 0u;
    if (opts & kMirOptSplit) {
        mdp[(C + 0x0cu) / 4u] = 0u;
        mdp[(C + 0xe4u) / 4u] = 0u;
        mdp[(C + 0x100u) / 4u] = 2u;
        mdp[(kMdpMerge1 + 4u) / 4u] = 0u;
        extra = (1u << 9) | (1u << 23);
    }
    if (opts & kMirOptCursor) extra |= 1u << 12;
    if (opts & kMirOptMisr) {
        mdp[(hw.intfBase() + 0x180u) / 4u] = 0u;
        mdp[(kMdpLm2 + 0x310u) / 4u] = 0u;
    }
    mdp[(C + kCtlLayerLm2) / 4u] = 0u;
    mdp[(C + kCtlFetchActive) / 4u] = 0u;
    mdp[(C + kCtlIntfActive) / 4u] = 0u;
    mdp[(C + kCtlIntfFlush) / 4u] = hw.intfMask();
    mdp[(C + kCtlFlush) / 4u] = kCtlFlushControl | mirrorPipeFlush(opts) | kCtlFlushLm2 | kCtlFlushIntf | extra;
}

/* Read-only snapshot of the display pipeline. withNew: also VIG_3/LM_2/INTF_0
 * (only once they have been set up; an unclocked block may stall the bus). */
static inline size_t dpuPipelineDump(const volatile uint32_t *mdp, const volatile uint32_t *vbif, bool withNew,
                                     char *out, size_t cap, const DpHardware &hw = kDpPorts[0])
{
    size_t n = 0;
    auto put = [&](const char *name, uint32_t base, const uint32_t *offs, size_t cnt) {
        if (n + 16 >= cap) return;
        n += static_cast<size_t>(snprintf(out + n, cap - n, "%s:", name));
        for (size_t i = 0; i < cnt && n + 16 < cap; ++i)
            n += static_cast<size_t>(snprintf(out + n, cap - n, " %x=%x", offs[i], mdp[(base + offs[i]) / 4u]));
        if (n + 2 < cap) { out[n++] = '\n'; out[n] = 0; }
    };
    static const uint32_t kCtl[] = {0x00, 0x04, 0x08, 0x0c, 0x14, 0x18, 0x1c, 0x30, 0x3c, 0x64, 0x68, 0xd8, 0xdc, 0xe0, 0xE4, 0xF4, 0xFC, 0x110, 0x128, 0x250, 0x278};
    static const uint32_t kLm[] = {0x00, 0x04, 0x08, 0x10, 0x20, 0x24, 0x38, 0x3C, 0x50, 0x54, 0x68, 0x6C, 0x80, 0x84};
    static const uint32_t kVig[] = {0x00, 0x04, 0x08, 0x0C, 0x10, 0x14, 0x1C, 0x24, 0x28, 0x30, 0x34, 0x38, 0x44,
                                    0x48, 0x60, 0x64, 0x68, 0x6C, 0x74, 0x78, 0x108, 0x134, 0x330};
    static const uint32_t kIntf[] = {0x00, 0x04, 0x08, 0x0C, 0x14, 0x1C, 0x24, 0x2C, 0x34, 0x3C, 0x40, 0x48, 0x50,
                                     0x60, 0x64, 0x68, 0x8C, 0x90, 0x94, 0xA8, 0xAC, 0xB0, 0xb8, 0x170, 0x25C, 0x26c};
    static const uint32_t kTop[] = {kMdpIntrStatus, 0x460u};
    put("top", 0u, kTop, 2);
    put("ctl0", kMdpCtl0, kCtl, sizeof(kCtl) / 4);
    put("ctl1", kMdpCtl1, kCtl, sizeof(kCtl) / 4);
    put("ctl2", kMdpCtl2, kCtl, sizeof(kCtl) / 4);
    put("lm0", kMdpLm0, kLm, sizeof(kLm) / 4);
    put("vig0", kMdpVig0, kVig, sizeof(kVig) / 4);
    put("intf5", kMdpIntf5, kIntf, sizeof(kIntf) / 4);
    if (withNew) {
        static const uint32_t lmCheck[] = {0x310u, 0x314u};
        static const uint32_t intfCheck[] = {0x100u, 0x104u, 0x108u, 0x180u, 0x184u};
        static const uint32_t scaleCheck[] = {0xa00u, 0xa04u, 0xa10u, 0xa14u, 0xa20u, 0xa40u, 0xa48u};
        put("lmcheck", kMdpLm2, lmCheck, 2);
        put("outcheck", hw.intfBase(), intfCheck, 5);
        put("scale", kMdpVig3, scaleCheck, 7);
        put("lm2", kMdpLm2, kLm, sizeof(kLm) / 4);
        put("vig2", kMdpVig2, kVig, sizeof(kVig) / 4);
        put("vig3", kMdpVig3, kVig, sizeof(kVig) / 4);
        put("dma1", kMdpDma1, kVig, sizeof(kVig) / 4);
        put(hw.intf == 0 ? "intf0" : hw.intf == 4 ? "intf4" : "intf6", hw.intfBase(), kIntf, sizeof(kIntf) / 4);
    }
    if (vbif && n + 64 < cap)
        n += static_cast<size_t>(snprintf(out + n, cap - n, "vbif: b0=%x b4=%x b8=%x bc=%x 200=%x 204=%x\n",
                                          vbif[0xB0 / 4], vbif[0xB4 / 4], vbif[0xB8 / 4], vbif[0xBC / 4],
                                          vbif[0x200 / 4], vbif[0x204 / 4]));
    return n;
}

static constexpr uint32_t kSharedTxFields[] = {
    kQmpTxDrvLvl, kQmpTxEmpPost1Lvl, kQmpTxPolInv, kQmpTxHighzDrvrEn, kQmpTxTransceiverBiasEn
};
static constexpr uint32_t kSharedComFields[] = {
    kQmpComTypecCtrl, kQmpComPhyModeCtrl, kQmpComSwiCtrl, kQmpComSwReset, kQmpComResetOvrdCtrl, kQmpComPowerDownCtrl
};
struct PortRouting {
    bool saved = false;
    uint32_t common[sizeof(kSharedComFields) / sizeof(uint32_t)] = {};
    uint32_t tx[2][sizeof(kQmpV6N4DpTx) / sizeof(RegVal) + sizeof(kSharedTxFields) / sizeof(uint32_t)] = {};
    uint32_t power = 0;
};

/* Leaves a DP controller the way a port that never had a display has it: no pattern, main link off, AUX off. The AUX pair is
 * also the USB4 sideband, so a controller that keeps it stops the next USB4 device from being found. */
static inline void dpControllerOff(const MmioOps &dp)
{
    dp.wr32(dp.ctx, kDpStateCtrl, 0u);
    dp.wr32(dp.ctx, kDpMainlinkCtrl, dp.rd32(dp.ctx, kDpMainlinkCtrl) & ~0x1u);
    const uint32_t reset = dp.rd32(dp.ctx, 0x10u) & ~1u;
    dp.wr32(dp.ctx, 0x10u, reset | 1u);
    dp.delayUs(dp.ctx, 1000u);
    dp.wr32(dp.ctx, 0x10u, reset);
    dpAuxReset(dp);
    dp.wr32(dp.ctx, kDpAuxCtrl, dp.rd32(dp.ctx, kDpAuxCtrl) & ~kDpAuxCtrlEnable);
    (void)dp.rd32(dp.ctx, kDpAuxCtrl);
}

static inline void savePortRouting(const MmioOps &io, PortRouting &route)
{
    if (route.saved) return;
    uint32_t index = 0;
    for (uint32_t offset : kSharedComFields) route.common[index++] = io.rd32(io.ctx, offset);
    for (uint32_t lane = 0; lane < 2; ++lane) {
        index = 0;
        const uint32_t base = kQmpDpTxBlocks[lane];
        for (const auto &field : kQmpV6N4DpTx) route.tx[lane][index++] = io.rd32(io.ctx, base + field.off);
        for (uint32_t offset : kSharedTxFields) route.tx[lane][index++] = io.rd32(io.ctx, base + offset);
    }
    route.power = io.rd32(io.ctx, kQmpDpPhyOff + kQmpDpPhyPdCtl);
    route.saved = true;
}

static inline bool restorePortRouting(const MmioOps &io, PortRouting &route)
{
    if (!route.saved) return true;
    if ((io.rd32(io.ctx, kQmpComPhyModeCtrl) & 3u) != 2u) return false;
    io.wr32(io.ctx, kQmpComResetOvrdCtrl, io.rd32(io.ctx, kQmpComResetOvrdCtrl) | 0x3fu);
    (void)io.rd32(io.ctx, kQmpComResetOvrdCtrl);
    for (uint32_t lane = 0; lane < 2; ++lane) {
        const uint32_t base = kQmpDpTxBlocks[lane];
        uint32_t index = 0;
        for (const auto &field : kQmpV6N4DpTx) io.wr32(io.ctx, base + field.off, route.tx[lane][index++]);
        for (uint32_t offset : kSharedTxFields) io.wr32(io.ctx, base + offset, route.tx[lane][index++]);
    }
    io.wr32(io.ctx, kQmpDpPhyOff + kQmpDpPhyPdCtl, route.power);
    uint32_t index = 0;
    for (uint32_t offset : kSharedComFields) io.wr32(io.ctx, offset, route.common[index++]);
    route.saved = (io.rd32(io.ctx, kQmpComPhyModeCtrl) & 3u) != (route.common[1] & 3u);
    return !route.saved;
}

static inline bool qmpComInitDp(const MmioOps &io, uint8_t orientation, bool comboUsb3)
{
    if (!io.rd32 || !io.wr32) return false;

    const uint32_t pd = io.rd32(io.ctx, kQmpComPowerDownCtrl);
    io.wr32(io.ctx, kQmpComPowerDownCtrl, pd | 0x01u);
    (void)io.rd32(io.ctx, kQmpComPowerDownCtrl);

    const uint32_t rstOvrd = io.rd32(io.ctx, kQmpComResetOvrdCtrl);
    io.wr32(io.ctx, kQmpComResetOvrdCtrl, rstOvrd | 0x3Fu);
    (void)io.rd32(io.ctx, kQmpComResetOvrdCtrl);

    io.wr32(io.ctx, kQmpComTypecCtrl, (orientation == 1u) ? 0x03u : 0x02u);

    if (comboUsb3) {
        io.wr32(io.ctx, kQmpComPhyModeCtrl, 0x03u);
        const uint32_t r = io.rd32(io.ctx, kQmpComResetOvrdCtrl);
        io.wr32(io.ctx, kQmpComResetOvrdCtrl, r & ~0x0Fu);
    } else {
        io.wr32(io.ctx, kQmpComPhyModeCtrl, 0x02u);
        const uint32_t r = io.rd32(io.ctx, kQmpComResetOvrdCtrl);
        io.wr32(io.ctx, kQmpComResetOvrdCtrl, r & ~0x03u);
    }

    const uint32_t swi = io.rd32(io.ctx, kQmpComSwiCtrl);
    io.wr32(io.ctx, kQmpComSwiCtrl, swi & ~0x03u);
    (void)io.rd32(io.ctx, kQmpComSwiCtrl);

    const uint32_t swRst = io.rd32(io.ctx, kQmpComSwReset);
    io.wr32(io.ctx, kQmpComSwReset, swRst & ~0x01u);
    (void)io.rd32(io.ctx, kQmpComSwReset);
    return true;
}

#ifdef KERNEL
// ============================================================================
// Kernel-only X1E80100 Port 0 hardware probe / setup (never touches inner eDP)
// ============================================================================
struct Dp0State {
    IOLock *lock = nullptr;
    uint32_t portIndex = 0;
    uint32_t generation = 0;
    const DpHardware &hardware() const { return kDpPorts[portIndex]; }
    int32_t lastCtrl = 0;
    int32_t lastRc = 0;
    char    status[512] = "unprobed";
    /* 5.41: state carried from ctrl=3 to ctrl=4..6 */
    bool     auxReady = false;
    uint8_t  caps[16] = {};
    uint8_t  edid[256] = {};
    uint32_t edidLen = 0u;
    EdidSummary edidSum{};
    bool     linkTrained = false;
    bool     desktopPrepared = false;
    bool     pipeActive = false;
    uint32_t activeOptions = 0u;
    PortRouting route{};
    bool retimerSaved = false;
    // The three restored registers do not tell USB4 whether the retimer carried DP.
    bool retimerUsedForDp[kPortCount] = {};
    uint8_t retimer[3] = {};
    bool     streamReady = false;   /* 5.42 ctrl=7 programmed MSA/TU and DP0 sends video */
    VideoMode mode{};
    uint16_t linkMbps = 0;
    uint8_t  linkLanes = 0;
    uint32_t pixM = 0, pixN = 0;
    /* HBR3 modes: a sink that failed one stays on HBR2 until it is plugged in again */
    uint32_t bpp = 24u;
    bool     fastFailed = false, mdpRaised = false;
    uint32_t fastFailedGeneration = 0;
    MdpClock mdpSaved{};

    bool fastAllowed() const { return !fastFailed || fastFailedGeneration != generation; }
    void failFast() { fastFailed = true; fastFailedGeneration = generation; }
};

/* 0 = HBR2 only (default), 1 = HBR3 and 6 bpc for modes HBR2 cannot carry, 2 = the same with a shorter vertical blank */
static int gDpFastMode = 0;
void parkUsb3(uint32_t port);   /* before the PHY leaves USB3; Dp0State.lock held */
bool raiseDisplayRails();       /* MMCX/MXC to the top corner over RPMh; never lowered again, as for the video engine */

static Dp0State *gDp0State = nullptr;

static inline Dp0State *dp0State()
{
    Dp0State *p = __atomic_load_n(&gDp0State, __ATOMIC_ACQUIRE);
    if (p) return p;
    Dp0State *n = static_cast<Dp0State *>(IOMallocZero(sizeof(Dp0State)));
    if (!n) return nullptr;
    n->lock = IOLockAlloc();
    if (!n->lock) {
        IOFree(n, sizeof(Dp0State));
        return nullptr;
    }
    snprintf(n->status, sizeof(n->status), "unprobed");
    Dp0State *exp = nullptr;
    if (!__atomic_compare_exchange_n(&gDp0State, &exp, n, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        if (n->lock) IOLockFree(n->lock);
        IOFree(n, sizeof(Dp0State));
        return exp;
    }
    return n;
}

struct KernMmioCtx {
    volatile uint8_t *base;
};

static inline uint32_t kernRd32(void *c, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t *>(static_cast<KernMmioCtx *>(c)->base + off);
}

static inline void kernWr32(void *c, uint32_t off, uint32_t val)
{
    *reinterpret_cast<volatile uint32_t *>(static_cast<KernMmioCtx *>(c)->base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline void kernDelayUs(void *, uint32_t us) { IODelay(us); }

static inline IOMemoryMap *mapPhys(uint64_t phys, uint64_t size, volatile uint8_t **outVa)
{
    IODeviceMemory *mem = IODeviceMemory::withRange(phys, size);
    if (!mem) return nullptr;
    IOMemoryMap *mp = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    mem->release();
    if (!mp) return nullptr;
    *outVa = reinterpret_cast<volatile uint8_t *>(mp->getVirtualAddress());
    return mp;
}

static inline bool waitClkOn(volatile uint8_t *ccBase, uint32_t cbcrOff, uint32_t timeoutUs)
{
    for (uint32_t e = 0; e <= timeoutUs; e += 10u) {
        const uint32_t v = *reinterpret_cast<volatile uint32_t *>(ccBase + cbcrOff);
        if ((v & kClkOffBit) == 0u) return true;
        IODelay(10u);
    }
    return false;
}

static inline bool enableXoBranchClk(volatile uint8_t *ccBase, uint32_t cbcrOff, uint32_t rcgOff)
{
    volatile uint32_t *cbcr = reinterpret_cast<volatile uint32_t *>(ccBase + cbcrOff);
    const uint32_t cur = *cbcr;
    if ((cur & kClkOffBit) == 0u) return true;
    if (rcgOff != 0u) {
        volatile uint32_t *cmd = reinterpret_cast<volatile uint32_t *>(ccBase + rcgOff);
        volatile uint32_t *cfg = reinterpret_cast<volatile uint32_t *>(ccBase + rcgOff + 4u);
        *cfg = 0u; /* src=0 (bi_tcxo), div=0 */
        __asm__ volatile("dsb sy" ::: "memory");
        *cmd = (*cmd | kRcgUpdateBit);
        __asm__ volatile("dsb sy" ::: "memory");
        for (uint32_t i = 0; i < 100u; ++i) {
            if ((*cmd & kRcgUpdateBit) == 0u) break;
            IODelay(10u);
        }
    }
    *cbcr = cur | kClkEnableBit;
    __asm__ volatile("dsb sy" ::: "memory");
    return waitClkOn(ccBase, cbcrOff, 1000u);
}

static inline uint32_t mmioRd32(volatile uint8_t *b, uint32_t off)
{
    return *reinterpret_cast<volatile uint32_t *>(b + off);
}

static inline void mmioWr32(volatile uint8_t *b, uint32_t off, uint32_t v)
{
    *reinterpret_cast<volatile uint32_t *>(b + off) = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline bool enableGccVoteClk(volatile uint8_t *gccBase, uint32_t cbcrOff,
                                    uint32_t voteRegOff, uint32_t enBit, uint32_t *outCbcr)
{
    const uint32_t cur = mmioRd32(gccBase, cbcrOff);
    if ((cur & kClkOffBit) == 0u) {
        if (outCbcr) *outCbcr = cur;
        return true;
    }
    const uint32_t v = mmioRd32(gccBase, voteRegOff);
    mmioWr32(gccBase, voteRegOff, v | enBit);
    const bool ok = waitClkOn(gccBase, cbcrOff, 1000u);
    if (outCbcr) *outCbcr = mmioRd32(gccBase, cbcrOff);
    return ok;
}

static inline bool enableRetimerClocks(volatile uint8_t *gccBase, const DpHardware &hw,
                                      uint32_t *outMAhb, uint32_t *outSAhb, uint32_t *outSerial)
{
    return enableGccVoteClk(gccBase, kGccQupMAhbCbcr, kGccQupVote, kGccQupMAhbEnBit, outMAhb) &&
           enableGccVoteClk(gccBase, kGccQupSAhbCbcr, kGccQupVote, kGccQupSAhbEnBit, outSAhb) &&
           enableGccVoteClk(gccBase, hw.serialCbcr, kGccQupVote, hw.serialVote, outSerial);
}

static inline bool ensureGdscOn(volatile uint8_t *ccBase, uint32_t gdscrOff, uint32_t *outVal)
{
    uint32_t cur = mmioRd32(ccBase, gdscrOff);
    if ((cur & kGdscPwrOnBit) != 0u) {
        if (outVal) *outVal = cur;
        return true;
    }
    mmioWr32(ccBase, gdscrOff, cur & ~kGdscSwCollapseBit);
    for (uint32_t e = 0u; e <= 1000u; e += 10u) {
        cur = mmioRd32(ccBase, gdscrOff);
        if ((cur & kGdscPwrOnBit) != 0u) {
            if (outVal) *outVal = cur;
            return true;
        }
        IODelay(10u);
    }
    if (outVal) *outVal = mmioRd32(ccBase, gdscrOff);
    return false;
}

static inline void restoreMdpClockLocked(Dp0State *st)
{
    if (!st->mdpRaised) return;
    volatile uint8_t *dispcc = nullptr;
    IOMemoryMap *map = mapPhys(kDispCcPhysBase, kDispCcPhysSize, &dispcc);
    if (!map) return;
    KernMmioCtx ctx{dispcc};
    MmioOps cc{&ctx, kernRd32, kernWr32, kernDelayUs};
    const bool ok = switchMdpClock(cc, readMdpClock(cc), st->mdpSaved);
    IOLog("X1EDp%u: mdp clock restored to %u kHz ok=%d\n", st->portIndex, readMdpClock(cc).khz(), ok ? 1 : 0);
    if (ok) st->mdpRaised = false;
    map->release();
}

static inline void qmpPhy0InitDpAux(volatile uint8_t *phyBase)
{
    auto wr = [&](uint32_t off, uint32_t v) { mmioWr32(phyBase, off, v); };
    /* Sequence from X1E80100 QMP Combo PHY v5/v6 DP AUX spec (DP_PHY=0x2200, DP_SERDES=0x2000) */
    wr(kQmpDpPhyOff + 0x18u, 0x67u);
    wr(kQmpDpSerdesOff + 0xDCu, 0x17u);
    wr(kQmpDpPhyOff + 0x20u, 0x00u);
    wr(kQmpDpPhyOff + 0x24u, 0x13u);
    wr(kQmpDpPhyOff + 0x28u, 0xA4u);
    wr(kQmpDpPhyOff + 0x2Cu, 0x00u);
    wr(kQmpDpPhyOff + 0x30u, 0x0Au);
    wr(kQmpDpPhyOff + 0x34u, 0x26u);
    wr(kQmpDpPhyOff + 0x38u, 0x0Au);
    wr(kQmpDpPhyOff + 0x3Cu, 0x03u);
    wr(kQmpDpPhyOff + 0x40u, 0xB7u);
    wr(kQmpDpPhyOff + 0x44u, 0x03u);
    wr(kQmpDpPhyOff + 0x54u, 0x1Fu);
}

struct GccSnapshot {
    uint32_t qMAhb, qSAhb, qS3, qRcg;
    uint32_t uGdsc, uMst, pAux, pCom, pPipe, pRst0, pRst1;
    uint32_t gDispAhb, gQmipDisp;
};

struct DispCcSnapshot {
    bool     gatedOff;
    uint32_t mdssGdsc, dAhb, dNonGdscAhb, dAux, dLnk, dLnkIntf, dPix;
};

static inline GccSnapshot readGccSnapshot(volatile uint8_t *gcc, const DpHardware &hw)
{
    GccSnapshot s{};
    s.qMAhb     = mmioRd32(gcc, kGccQupMAhbCbcr);
    s.qSAhb     = mmioRd32(gcc, kGccQupSAhbCbcr);
    s.qS3       = mmioRd32(gcc, hw.serialCbcr);
    s.qRcg      = mmioRd32(gcc, hw.serialRcg);
    s.uGdsc     = mmioRd32(gcc, hw.usbBase + 0x04u);
    s.uMst      = mmioRd32(gcc, hw.usbBase + 0x18u);
    s.pAux      = mmioRd32(gcc, hw.usbBase + 0x60u);
    s.pCom      = mmioRd32(gcc, hw.usbBase + 0x64u);
    s.pPipe     = mmioRd32(gcc, hw.usbBase + 0x68u);
    s.pRst0     = mmioRd32(gcc, hw.phyReset);
    s.pRst1     = mmioRd32(gcc, hw.phyReset + 0x10u);
    s.gDispAhb  = mmioRd32(gcc, kGccDispAhbCbcr);
    s.gQmipDisp = mmioRd32(gcc, kGccQmipDispAhbCbcr);
    return s;
}

static inline int ctrlGccOnlyLocked(Dp0State *st, const PanPortInfo &p0)
{
    volatile uint8_t *gcc = nullptr;
    IOMemoryMap *mGcc = mapPhys(kGccPhysBase, kGccPhysSize, &gcc);
    if (!mGcc) {
        snprintf(st->status, sizeof(st->status), "ctrl=10 map_err=gcc");
        return ENOMEM;
    }
    const GccSnapshot g = readGccSnapshot(gcc, st->hardware());
    mGcc->release();
    snprintf(st->status, sizeof(st->status),
             "gcc port=%u qM=0x%x qS=0x%x se=0x%x rcg=0x%x uGdsc=0x%x uMst=0x%x pAux=0x%x pCom=0x%x pPipe=0x%x r0=0x%x r1=0x%x dAhb=0x%x qDisp=0x%x pan=(v=%d,o=%u,m=%u,pin=%u)",
             st->portIndex, g.qMAhb, g.qSAhb, g.qS3, g.qRcg, g.uGdsc, g.uMst, g.pAux, g.pCom, g.pPipe,
             g.pRst0, g.pRst1, g.gDispAhb, g.gQmipDisp,
             p0.valid ? 1 : 0, p0.orientation, p0.mux, p0.pinAssign);
    return 0;
}

static inline int ctrlGpio10OnlyLocked(Dp0State *st)
{
    volatile uint8_t *gpio10 = nullptr;
    IOMemoryMap *mGpio = mapPhys(kTlmmGpio10Phys, kTlmmGpioSize, &gpio10);
    if (!mGpio) {
        snprintf(st->status, sizeof(st->status), "ctrl=11 map_err=gpio10");
        return ENOMEM;
    }
    const uint32_t cfg = mmioRd32(gpio10, 0x0u);
    const uint32_t io  = mmioRd32(gpio10, 0x4u);
    mGpio->release();
    snprintf(st->status, sizeof(st->status), "gpio10 cfg=0x%x io=0x%x", cfg, io);
    return 0;
}

static inline int readDispCcIfClocked(volatile uint8_t *gcc, DispCcSnapshot &out, uint32_t *outGccDispAhb,
                                      const DpHardware &hw)
{
    const uint32_t gDispAhb = mmioRd32(gcc, kGccDispAhbCbcr);
    if (outGccDispAhb) *outGccDispAhb = gDispAhb;
    if ((gDispAhb & kClkOffBit) != 0u) {
        out = DispCcSnapshot{};
        out.gatedOff = true;
        return EIO;
    }
    volatile uint8_t *dispcc = nullptr;
    IOMemoryMap *mDisp = mapPhys(kDispCcPhysBase, kDispCcPhysSize, &dispcc);
    if (!mDisp) return ENOMEM;
    out.gatedOff    = false;
    out.mdssGdsc    = mmioRd32(dispcc, kDispCcMdssGdscr);
    out.dAhb        = mmioRd32(dispcc, kDispCcAhbCbcr);
    out.dNonGdscAhb = mmioRd32(dispcc, kDispCcNonGdscAhbCbcr);
    out.dAux        = mmioRd32(dispcc, hw.auxCbcr);
    out.dLnk        = mmioRd32(dispcc, hw.linkCbcr);
    out.dLnkIntf    = mmioRd32(dispcc, hw.intfCbcr);
    out.dPix        = mmioRd32(dispcc, hw.pixelCbcr);
    mDisp->release();
    return 0;
}

static inline int ctrlDispCcOnlyLocked(Dp0State *st)
{
    volatile uint8_t *gcc = nullptr;
    IOMemoryMap *mGcc = mapPhys(kGccPhysBase, kGccPhysSize, &gcc);
    if (!mGcc) {
        snprintf(st->status, sizeof(st->status), "ctrl=12 map_err=gcc");
        return ENOMEM;
    }
    DispCcSnapshot d{};
    uint32_t gDispAhb = 0u;
    const int rc = readDispCcIfClocked(gcc, d, &gDispAhb, st->hardware());
    mGcc->release();
    if (rc != 0) {
        snprintf(st->status, sizeof(st->status),
                 "dispcc err=%s gDispAhb=0x%x", d.gatedOff ? "gcc_disp_ahb_off" : "map_dispcc", gDispAhb);
        return rc;
    }
    snprintf(st->status, sizeof(st->status),
             "dispcc gDisp=0x%x gdsc=0x%x ahb=0x%x ngAhb=0x%x aux=0x%x lnk=0x%x intf=0x%x pix=0x%x",
             gDispAhb, d.mdssGdsc, d.dAhb, d.dNonGdscAhb, d.dAux, d.dLnk, d.dLnkIntf, d.dPix);
    return 0;
}

static inline int ctrlDiagLocked(Dp0State *st, const PanPortInfo &p0)
{
    /* Pure clock-controller + TLMM read-only diag: never touch i2c@b8c000, phy@fd5000, or dp@ae90000 here. */
    volatile uint8_t *gcc = nullptr;
    IOMemoryMap *mGcc = mapPhys(kGccPhysBase, kGccPhysSize, &gcc);
    if (!mGcc) {
        snprintf(st->status, sizeof(st->status), "ctrl=1 map_err=gcc");
        return ENOMEM;
    }
    const GccSnapshot g = readGccSnapshot(gcc, st->hardware());
    DispCcSnapshot d{};
    uint32_t gDispAhb = 0u;
    const int dRc = readDispCcIfClocked(gcc, d, &gDispAhb, st->hardware());
    mGcc->release();

    uint32_t gCfg = 0u, gIo = 0u;
    int gRc = 0;
    volatile uint8_t *gpio10 = nullptr;
    if (st->portIndex != 0) {
        gRc = ENODEV;
    } else if (IOMemoryMap *mGpio = mapPhys(kTlmmGpio10Phys, kTlmmGpioSize, &gpio10)) {
        gCfg = mmioRd32(gpio10, 0x0u);
        gIo  = mmioRd32(gpio10, 0x4u);
        mGpio->release();
    } else {
        gRc = ENOMEM;
    }

    snprintf(st->status, sizeof(st->status),
             "diag port=%u q=(%x,%x,%x) u=(%x,%x,%x,%x,%x) r=(%x,%x) gD=%x dRc=%d gdsc=%x dp=(%x,%x,%x,%x) g10(%d)=(%x,%x) pan=(%d,%u,%u,%u)",
             st->portIndex, g.qMAhb, g.qSAhb, g.qS3, g.uGdsc, g.uMst, g.pAux, g.pCom, g.pPipe,
             g.pRst0, g.pRst1, g.gDispAhb, dRc, d.mdssGdsc, d.dAhb, d.dAux, d.dLnk, d.dLnkIntf,
             gRc, gCfg, gIo, p0.valid ? 1 : 0, p0.orientation, p0.mux, p0.pinAssign);
    return (dRc != 0 && d.gatedOff) ? dRc : 0;
}

static inline int ctrlPs8830Impl(Dp0State *st, const PanPortInfo &p0, bool readOnly, bool restore = false)
{
    if (!readOnly && p0.valid && p0.mux >= 3u) {
        snprintf(st->status, sizeof(st->status), "ps8830 err=usb4_busy");
        return EBUSY;
    }
    if (!readOnly && !restore && !p0.valid) {
        snprintf(st->status, sizeof(st->status), "ctrl=2 err=no_pan (enable debug.x1e_typec_pan=1 first)");
        return EINVAL;
    }
    volatile uint8_t *gcc = nullptr;
    IOMemoryMap *mGcc = mapPhys(kGccPhysBase, kGccPhysSize, &gcc);
    if (!mGcc) {
        snprintf(st->status, sizeof(st->status), "ctrl=%d map_err=gcc", readOnly ? 20 : 2);
        return ENOMEM;
    }
    uint32_t cbM = 0u, cbS = 0u, cb3 = 0u;
    const bool clkOk = enableRetimerClocks(gcc, st->hardware(), &cbM, &cbS, &cb3);
    mGcc->release();
    if (!clkOk) {
        snprintf(st->status, sizeof(st->status),
                 "ctrl=%d err=qup0_clk_off mAhb=0x%x sAhb=0x%x se=0x%x",
                 readOnly ? 20 : 2, cbM, cbS, cb3);
        return EIO;
    }

    volatile uint8_t *i2c4 = nullptr;
    IOMemoryMap *mI2c4 = mapPhys(st->hardware().i2cBase, kGeniPhysSize, &i2c4);
    if (!mI2c4) return ENOMEM;

    const uint32_t i2cFw  = mmioRd32(i2c4, kGeniFwRevisionRo);
    const uint32_t i2cSt  = mmioRd32(i2c4, kGeniStatus);
    const uint32_t i2cIos = mmioRd32(i2c4, kGeniIos);

    KernMmioCtx ic{i2c4};
    MmioOps io{&ic, kernRd32, kernWr32, kernDelayUs};
    uint8_t regIdx = 0u;
    uint8_t before[3] = {}, target[3] = {}, after[3] = {};
    const int r0 = geniI2cXfer(io, kPs8830I2cAddr, &regIdx, 1u, before, 3u);
    if (readOnly) {
        mI2c4->release();
        snprintf(st->status, sizeof(st->status),
                 "ps8830_ro port=%u fw=0x%x st=0x%x ios=0x%x r0=%d regs=%02x.%02x.%02x pan=(v=%d,o=%u,m=%u,pin=%u)",
                 st->portIndex, i2cFw, i2cSt, i2cIos, r0, before[0], before[1], before[2],
                 p0.valid ? 1 : 0, p0.orientation, p0.mux, p0.pinAssign);
        return (r0 != 0) ? EIO : 0;
    }

    if (restore && !(p0.valid && p0.mux == 1u)) {
        memcpy(target, st->retimer, sizeof(target));
    } else {
        if (!ps8830Encode(p0.orientation, p0.mux, p0.pinAssign, p0.svid, p0.hpd, target)) {
            mI2c4->release();
            return EBUSY;
        }
        if (!restore && r0 == 0 && desktopPort(p0) && !st->retimerSaved) {
            memcpy(st->retimer, before, sizeof(before));
            st->retimerSaved = true;
        }
    }
    int wrc = 0, r1 = 0;
    if (r0 == 0) {
        for (uint32_t r = 0; r < 3u && wrc == 0; ++r) {
            uint8_t pkt[2] = { static_cast<uint8_t>(r), target[r] };
            wrc = geniI2cXfer(io, kPs8830I2cAddr, pkt, 2u, nullptr, 0u);
        }
        if (wrc == 0) {
            if (!restore && desktopPort(p0)) st->retimerUsedForDp[st->portIndex] = true;
            IOSleep(30u);
            r1 = geniI2cXfer(io, kPs8830I2cAddr, &regIdx, 1u, after, 3u);
        }
    }
    mI2c4->release();
    snprintf(st->status, sizeof(st->status),
             "ps8830 port=%u fw=0x%x st=0x%x ios=0x%x r0=%d w=%d r1=%d before=%02x.%02x.%02x target=%02x.%02x.%02x after=%02x.%02x.%02x pan=(o=%u,m=%u,pin=%u)",
             st->portIndex, i2cFw, i2cSt, i2cIos, r0, wrc, r1, before[0], before[1], before[2],
             target[0], target[1], target[2], after[0], after[1], after[2],
             p0.orientation, p0.mux, p0.pinAssign);
    return (r0 != 0 || wrc != 0 || r1 != 0 || memcmp(after, target, sizeof(target)) != 0) ? EIO : 0;
}

/* Must run before the PHY leaves DP mode: the link and pixel clocks come from it. */
static inline void quiesceDpLocked(Dp0State *st)
{
    const DpHardware &hw = st->hardware();
    volatile uint8_t *dispcc = nullptr, *dp0 = nullptr;
    IOMemoryMap *mDisp = mapPhys(kDispCcPhysBase, kDispCcPhysSize, &dispcc);
    if (!mDisp) return;
    const bool powered = (mmioRd32(dispcc, kDispCcMdssGdscr) & kGdscPwrOnBit) != 0u;
    if (powered && !((mmioRd32(dispcc, hw.auxCbcr) | mmioRd32(dispcc, hw.intfCbcr)) & kClkOffBit)) {
        IOMemoryMap *mDp0 = mapPhys(hw.dpBase, kDpPhysSize, &dp0);
        if (mDp0) {
            KernMmioCtx dc{dp0};
            MmioOps dio{&dc, kernRd32, kernWr32, kernDelayUs};
            uint8_t mode = kLttprTransparent; /* the retimer sits on the board, it may still listen */
            const int rc = dpAuxTransfer(dio, kAuxNativeWr, kLttprMode, &mode, 1u, false);
            dpControllerOff(dio);
            mDp0->release();
            const uint32_t clocks[] = {hw.pixelCbcr, hw.linkCbcr, hw.intfCbcr, hw.auxCbcr};
            for (uint32_t clock : clocks)
                mmioWr32(dispcc, clock, mmioRd32(dispcc, clock) & ~kClkEnableBit);
            IODelay(50u);
            IOLog("X1EDp%u: controller off repeater=%d clocks=%x,%x,%x,%x\n", st->portIndex, rc,
                  mmioRd32(dispcc, hw.pixelCbcr), mmioRd32(dispcc, hw.linkCbcr),
                  mmioRd32(dispcc, hw.intfCbcr), mmioRd32(dispcc, hw.auxCbcr));
        }
    }
    mDisp->release();
}

static inline int releasePortLocked(Dp0State *st, const PanPortInfo &port)
{
    if (st->pipeActive) return EBUSY;
    st->auxReady = st->linkTrained = st->desktopPrepared = st->streamReady = false;
    st->edidLen = 0;
    st->edidSum = {};
    st->linkMbps = st->linkLanes = 0;
    const bool other = port.valid && port.mux >= 3u; /* USB4 waits for this release, so the PHY is still ours to restore */
    if (st->route.saved) quiesceDpLocked(st);
    if (st->route.saved) {
        volatile uint8_t *gcc = nullptr, *phy = nullptr;
        IOMemoryMap *clocks = mapPhys(kGccPhysBase, kGccPhysSize, &gcc);
        if (!clocks) return ENOMEM;
        const DpHardware &hw = st->hardware();
        const GccSnapshot snapshot = readGccSnapshot(gcc, hw);
        const bool powered = (snapshot.uGdsc & kGdscPwrOnBit) &&
            !((snapshot.pAux | snapshot.pCom) & kClkOffBit) && !((snapshot.pRst0 | snapshot.pRst1) & 1u);
        clocks->release();
        if (!powered) {
            snprintf(st->status, sizeof(st->status), "mirror off, PHY unavailable");
            return EIO;
        }
        IOMemoryMap *mapping = mapPhys(hw.phyBase, kQmpPhysSize, &phy);
        if (!mapping) return ENOMEM;
        KernMmioCtx context{phy};
        MmioOps io{&context, kernRd32, kernWr32, kernDelayUs};
        const bool restored = restorePortRouting(io, st->route);
        mapping->release();
        if (!restored && !other) {
            snprintf(st->status, sizeof(st->status), "mirror off, PHY mode changed");
            return EIO;
        }
    }
    if (other) {
        /* The new owner programs the retimer itself. */
        st->route.saved = st->retimerSaved = false;
        snprintf(st->status, sizeof(st->status), "mirror off, shared or tunneled mode owns port");
        return 0;
    }
    if (st->retimerSaved) {
        const int error = ctrlPs8830Impl(st, port, false, true);
        if (error) return error;
        st->retimerSaved = false;
    }
    snprintf(st->status, sizeof(st->status), "mirror off, port released port=%u", st->portIndex);
    return 0;
}

static inline int ctrlDp0AuxEdidLocked(Dp0State *st, const PanPortInfo &p0)
{
    st->auxReady = st->linkTrained = st->streamReady = st->desktopPrepared = false;
    st->edidLen = 0;
    st->edidSum = {};
    if (!p0.valid || !p0.hpd || p0.mux != 2u || p0.svid != 0xff01u) {
        snprintf(st->status, sizeof(st->status), "ctrl=3 err=no_dp_hpd");
        return ENODEV;
    }
    volatile uint8_t *gcc = nullptr, *dispcc = nullptr;
    IOMemoryMap *mGcc  = mapPhys(kGccPhysBase, kGccPhysSize, &gcc);
    if (!mGcc) {
        snprintf(st->status, sizeof(st->status), "ctrl=3 map_err=gcc");
        return ENOMEM;
    }

    const uint32_t gDispAhb = mmioRd32(gcc, kGccDispAhbCbcr);
    if ((gDispAhb & kClkOffBit) != 0u) {
        mGcc->release();
        snprintf(st->status, sizeof(st->status), "ctrl=3 err=gcc_disp_ahb_off(0x%x)", gDispAhb);
        return EIO;
    }

    IOMemoryMap *mDisp = mapPhys(kDispCcPhysBase, kDispCcPhysSize, &dispcc);
    if (!mDisp) {
        mGcc->release();
        return ENOMEM;
    }

    const uint32_t mdssGdsc = mmioRd32(dispcc, kDispCcMdssGdscr);
    const uint32_t dAhb     = mmioRd32(dispcc, kDispCcAhbCbcr);
    if ((mdssGdsc & kGdscPwrOnBit) == 0u || (dAhb & kClkOffBit) != 0u) {
        mDisp->release();
        mGcc->release();
        snprintf(st->status, sizeof(st->status),
                 "ctrl=3 err=mdss_off gdsc=0x%x ahb=0x%x", mdssGdsc, dAhb);
        return EIO;
    }

    uint32_t uGdsc = 0u;
    const DpHardware &hw = st->hardware();
    const bool uGdscOk = ensureGdscOn(gcc, hw.usbBase + 0x04u, &uGdsc);
    const uint32_t pRst0 = mmioRd32(gcc, hw.phyReset);
    const uint32_t pRst1 = mmioRd32(gcc, hw.phyReset + 0x10u);
    if (!uGdscOk || (pRst0 & 1u) != 0u || (pRst1 & 1u) != 0u) {
        mDisp->release();
        mGcc->release();
        snprintf(st->status, sizeof(st->status),
                 "ctrl=3 err=phy_pwr_or_rst uGdsc=0x%x(ok=%d) r0=0x%x r1=0x%x",
                 uGdsc, uGdscOk ? 1 : 0, pRst0, pRst1);
        return EIO;
    }

    const bool phyAuxOk = enableXoBranchClk(gcc, hw.usbBase + 0x60u, hw.usbBase + 0x74u);
    const bool phyComOk = enableXoBranchClk(gcc, hw.usbBase + 0x64u, 0u);
    const bool dpAuxOk  = enableXoBranchClk(dispcc, hw.auxCbcr, hw.auxRcg);
    const bool dpIntfOk = enableXoBranchClk(dispcc, hw.intfCbcr, hw.linkRcg);
    mDisp->release();
    mGcc->release();
    if (!phyAuxOk || !phyComOk || !dpAuxOk || !dpIntfOk) {
        snprintf(st->status, sizeof(st->status),
                 "ctrl=3 err=clk(phyAux=%d,phyCom=%d,dpAux=%d,dpIntf=%d)",
                 phyAuxOk ? 1 : 0, phyComOk ? 1 : 0, dpAuxOk ? 1 : 0, dpIntfOk ? 1 : 0);
        return EIO;
    }

    volatile uint8_t *phy0 = nullptr, *dp0 = nullptr;
    IOMemoryMap *mPhy0 = mapPhys(hw.phyBase, kQmpPhysSize, &phy0);
    IOMemoryMap *mDp0  = mapPhys(hw.dpBase, kDpPhysSize, &dp0);
    if (!mPhy0 || !mDp0) {
        if (mDp0) mDp0->release();
        if (mPhy0) mPhy0->release();
        return ENOMEM;
    }

    const uint32_t dpVer         = mmioRd32(dp0, kDpAhbHwVer);
    const uint32_t comModeBefore = mmioRd32(phy0, kQmpComPhyModeCtrl);
    const uint32_t phyPdBefore   = mmioRd32(phy0, kQmpDpPhyOff + 0x18u);

    KernMmioCtx pc{phy0};
    MmioOps pio{&pc, kernRd32, kernWr32, kernDelayUs};
    const uint8_t orient   = p0.valid ? p0.orientation : 0u;
    const bool comboUsb3   = (p0.pinAssign == 4u || p0.pinAssign == 6u);
    if (!comboUsb3) parkUsb3(st->portIndex);
    if (desktopPort(p0)) savePortRouting(pio, st->route);
    (void)qmpComInitDp(pio, orient, comboUsb3);
    IODelay(50u);
    qmpPhy0InitDpAux(phy0);
    IODelay(100u);

    const uint32_t comModeAfter = mmioRd32(phy0, kQmpComPhyModeCtrl);
    const uint32_t phyPdAfter   = mmioRd32(phy0, kQmpDpPhyOff + 0x18u);

    KernMmioCtx dc{dp0};
    MmioOps dio{&dc, kernRd32, kernWr32, kernDelayUs};
    const uint32_t reset = mmioRd32(dp0, 0x10u) & ~1u;
    mmioWr32(dp0, 0x10u, reset | 1u);
    IOSleep(1);
    mmioWr32(dp0, 0x10u, reset);
    dpAuxInit(dio);
    uint8_t dpcd[16] = {};
    uint32_t dpcdIntr = 0u;
    int dpcdRc = dpAuxTransfer(dio, kAuxNativeRd, 0x0000u, dpcd, 16u, false, &dpcdIntr);
    if (!dpcdRc && !validSinkCaps(dpcd)) {
        uint8_t power = 1u;
        dpcdW(dio, 0x600u, &power, 1u);
        IOSleep(50);
        dpcdRc = dpAuxTransfer(dio, kAuxNativeRd, 0x0000u, dpcd, 16u, false, &dpcdIntr);
    }
    if (!dpcdRc && !validSinkCaps(dpcd)) dpcdRc = -5;

    uint8_t edid[128] = {};
    uint32_t edidIntr = 0u, edidFailPos = 0u;
    const int edidRc = dpAuxReadEdidBlock(dio, 0u, edid, &edidIntr, &edidFailPos);
    uint8_t edid1[128] = {};
    int edid1Rc = -1;
    if (edidRc == 0 && edid[126] != 0u)
        edid1Rc = dpAuxReadEdidBlock(dio, 1u, edid1, nullptr, nullptr);
    const uint32_t auxSt = mmioRd32(dp0, kDpPhyAuxIntrStatus);
    const ReceiverFeatures features = dpcdRc == 0 && edidRc == 0 ? readReceiverFeatures(dio, dpcd) : ReceiverFeatures{};
    mDp0->release();
    mPhy0->release();

    /* Raw dumps go to the kernel log so the next stage (mode/timing pick) can be
     * worked out offline from dmesg. */
    if (dpcdRc == 0) {
        IOLog("X1EDp0: dpcd[00..0f]=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
              dpcd[0], dpcd[1], dpcd[2], dpcd[3], dpcd[4], dpcd[5], dpcd[6], dpcd[7],
              dpcd[8], dpcd[9], dpcd[10], dpcd[11], dpcd[12], dpcd[13], dpcd[14], dpcd[15]);
    }
    auto dumpBlock = [](uint32_t blk, const uint8_t *e) {
        for (uint32_t r = 0; r < 128u; r += 16u) {
            const uint8_t *q = e + r;
            IOLog("X1EDp0: edid%u[%02x]=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                  blk, r, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7],
                  q[8], q[9], q[10], q[11], q[12], q[13], q[14], q[15]);
        }
    };
    if (edidRc == 0) dumpBlock(0u, edid);
    if (edid1Rc == 0) dumpBlock(1u, edid1);

    EdidSummary es{};
    const bool edidOk = (edidRc == 0) && parseEdidBlock0(edid, es);
    st->auxReady = (dpcdRc == 0 && edidOk);
    if (dpcdRc == 0) memcpy(st->caps, dpcd, sizeof(st->caps));
    if (edidRc == 0) {
        memcpy(st->edid, edid, 128u);
        st->edidLen = 128u;
        if (edid1Rc == 0) { memcpy(st->edid + 128u, edid1, 128u); st->edidLen = 256u; }
    }
    if (edidOk) st->edidSum = es;
    snprintf(st->status, sizeof(st->status),
             "dp%u ver=0x%x com=0x%x->0x%x phyPd=0x%x->0x%x dpcdRc=%d(intr=0x%x) dpcd=%02x.%02x.%02x.%02x edidRc=%d(intr=0x%x,pos=%u,phyAux=0x%x) ext=%u/%d ok=%d mfg=%s prod=0x%04x name='%s' %ux%u@%u.%03uHz pclk=%ukHz",
             st->portIndex, dpVer, comModeBefore, comModeAfter, phyPdBefore, phyPdAfter,
             dpcdRc, dpcdIntr, dpcd[0], dpcd[1], dpcd[2], dpcd[3],
             edidRc, edidIntr, edidFailPos, auxSt, edid[126], edid1Rc,
             edidOk ? 1 : 0, es.mfg, es.product, es.monitorName,
             es.hActive, es.vActive, es.refreshMilliHz / 1000u, es.refreshMilliHz % 1000u,
             es.pixelClkKhz);
    const size_t used = strlen(st->status);
    const auto &d = features.dsc;
    const auto &e = features.extended;
    snprintf(st->status + used, sizeof(st->status) - used,
             " extcaps(%d)=%02x.%02x.%02x.%02x dsc(%d)=%02x%02x%02x%02x%02x%02x%02x%02x"
             "%02x%02x%02x%02x%02x%02x%02x%02x fec(%d)=%02x",
             features.extendedRc, e[0], e[1], e[2], e[3], features.dscRc,
             d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7], d[8], d[9], d[10], d[11],
             d[12], d[13], d[14], d[15], features.fecRc, features.fec);
    return (dpcdRc == 0 && edidOk) ? 0 : EIO;
}

static inline bool rcgUpdate(volatile uint8_t *cc, uint32_t cmdOff)
{
    mmioWr32(cc, cmdOff, mmioRd32(cc, cmdOff) | kRcgUpdateBit);
    for (uint32_t i = 0; i < 200u; ++i) {
        if ((mmioRd32(cc, cmdOff) & kRcgUpdateBit) == 0u) return true;
        IODelay(10u);
    }
    return false;
}

static inline uint32_t branchOn(volatile uint8_t *cc, uint32_t cbcr)
{
    mmioWr32(cc, cbcr, mmioRd32(cc, cbcr) | kClkEnableBit);
    (void)waitClkOn(cc, cbcr, 2000u);
    return mmioRd32(cc, cbcr);
}

/* ctrl=4/5/6: QMP PHY0 DP PLL/TX at HBR2/HBR/RBR, DISP_CC DP0 link + pixel
 * clocks from the PHY, DP0 mainlink config and link training. Needs ctrl=3 to
 * have succeeded in this boot (COM in DP mode, AUX initialised, sink caps). */
static inline int ctrlDp0LinkTrainLocked(Dp0State *st, const PanPortInfo &p0, uint16_t wantMbps)
{
    st->linkTrained = st->streamReady = st->desktopPrepared = false;
    if (!st->auxReady) {
        snprintf(st->status, sizeof(st->status), "ctrl=lt err=need_ctrl3 (run ctrl=2 then ctrl=3 first)");
        return EINVAL;
    }
    if (!p0.valid || !p0.hpd || p0.mux != 2u || p0.svid != 0xFF01u) {
        snprintf(st->status, sizeof(st->status), "ctrl=lt err=not_dp_alt p0=(v=%d,m=%u,svid=0x%x)",
                 p0.valid ? 1 : 0, p0.mux, p0.svid);
        return EINVAL;
    }
    volatile uint8_t *gcc = nullptr, *dispcc = nullptr, *phy0 = nullptr, *dp0 = nullptr;
    IOMemoryMap *mGcc = mapPhys(kGccPhysBase, kGccPhysSize, &gcc);
    if (!mGcc) return ENOMEM;
    const uint32_t gDispAhb = mmioRd32(gcc, kGccDispAhbCbcr);
    mGcc->release();
    if ((gDispAhb & kClkOffBit) != 0u) {
        snprintf(st->status, sizeof(st->status), "ctrl=lt err=gcc_disp_ahb_off(0x%x)", gDispAhb);
        return EIO;
    }
    IOMemoryMap *mDisp = mapPhys(kDispCcPhysBase, kDispCcPhysSize, &dispcc);
    const DpHardware &hw = st->hardware();
    IOMemoryMap *mPhy0 = mapPhys(hw.phyBase, kQmpPhysSize, &phy0);
    IOMemoryMap *mDp0  = mapPhys(hw.dpBase, kDpPhysSize, &dp0);
    auto unmapAll = [&]() {
        if (mDp0) mDp0->release();
        if (mPhy0) mPhy0->release();
        if (mDisp) mDisp->release();
    };
    if (!mDisp || !mPhy0 || !mDp0) { unmapAll(); return ENOMEM; }
    const uint32_t mdssGdsc = mmioRd32(dispcc, kDispCcMdssGdscr);
    const uint32_t dAux = mmioRd32(dispcc, hw.auxCbcr);
    const uint32_t dIntf = mmioRd32(dispcc, hw.intfCbcr);
    if ((mdssGdsc & kGdscPwrOnBit) == 0u || (dAux & kClkOffBit) || (dIntf & kClkOffBit)) {
        unmapAll();
        snprintf(st->status, sizeof(st->status), "ctrl=lt err=clk_gate gdsc=0x%x aux=0x%x intf=0x%x",
                 mdssGdsc, dAux, dIntf);
        return EIO;
    }

    KernMmioCtx dc{dp0}, pc{phy0};
    MmioOps dio{&dc, kernRd32, kernWr32, kernDelayUs};
    MmioOps pio{&pc, kernRd32, kernWr32, kernDelayUs};

    /* Sink to D0, then refresh caps */
    uint8_t d0 = 0x01u;
    const int pwrRc = dpAuxTransfer(dio, kAuxNativeWr, 0x600u, &d0, 1u, false);
    IOSleep(2u);
    const LttprInfo rep = dpLttprInit(dio);
    uint8_t caps[16] = {};
    const int capRc = dpAuxTransfer(dio, kAuxNativeRd, 0x0000u, caps, 16u, false);
    if (capRc != 0 || !validSinkCaps(caps)) {
        unmapAll();
        snprintf(st->status, sizeof(st->status), "lt err=caps rc=%d dpcd=%02x.%02x.%02x", capRc, caps[0], caps[1], caps[2]);
        return EIO;
    }

    const bool askFast = wantMbps == 5400u && __atomic_load_n(&gDpFastMode, __ATOMIC_ACQUIRE) && st->fastAllowed();
    if (askFast && (caps[14] & 0x80u)) {
        uint8_t extended[16] = {};
        if (!dpAuxTransfer(dio, kAuxNativeRd, 0x2200u, extended, 16u, false) && validSinkCaps(extended) &&
            extended[0] >= caps[0]) memcpy(caps, extended, sizeof(caps));
    }
    const uint8_t sinkMaxBw = (rep.count && rep.raw[1] && rep.raw[1] < caps[1]) ? rep.raw[1] : caps[1];
    uint16_t mbps = wantMbps;
    if (sinkMaxBw < 0x14u && mbps > 2700u) mbps = 2700u;
    if (sinkMaxBw < 0x0Au && mbps > 1620u) mbps = 1620u;
    const uint8_t pinLanes = (p0.pinAssign == 4u || p0.pinAssign == 6u) ? 2u : 4u;
    uint8_t lanes = caps[2] & 0x1Fu;
    if (lanes == 0u || lanes > pinLanes) lanes = pinLanes;
    if (rep.count && (rep.raw[4] & 0x1Fu) && lanes > (rep.raw[4] & 0x1Fu)) lanes = rep.raw[4] & 0x1Fu;
    if (lanes == 3u) lanes = 2u;
    if (askFast && sinkMaxBw >= 0x1Eu && lanes == 4u && (caps[3] & 0x80u) &&
        externalWantsHbr3(st->edid, st->edidLen, lanes) && raiseDisplayRails()) mbps = 8100u;
    DpRate r{};
    (void)dpRateFor(mbps, r);
    const bool flipped = (p0.orientation == 1u);

    const PhyBringUp pb = qmpDpPhyPowerOn(pio, r, lanes, flipped);
    if (pb.err != kPhyErrNone) {
        unmapAll();
        if (mbps == 8100u) st->failFast();
        snprintf(st->status, sizeof(st->status),
                 "lt %u.%ux%u phy_err=%u cReady=0x%x cmn=0x%x dpSt=0x%x pwrRc=%d capRc=%d",
                 r.mbps / 1000u, (r.mbps % 1000u) / 100u, lanes, pb.err, pb.cReady, pb.cmn, pb.status,
                 pwrRc, capRc);
        return EIO;
    }

    /* DISP_CC: link RCG <- DP0 PHY link clock (src 1, bypass), pixel RCG <- DP0 PHY vco_div (src 2) with M/N */
    mmioWr32(dispcc, hw.linkRcg + 4u, hw.linkSource << 8);
    const bool linkRcgOk = rcgUpdate(dispcc, hw.linkRcg);
    uint32_t m = 0u, n = 0u;
    bool pixRcgOk = false;
    /* No stream runs during training. The real rate (halved by the wide bus) is set when the stream is prepared,
     * so a fast sink must not pull this RCG above what the path ever uses. */
    const uint32_t wantPclk = st->edidSum.valid ? st->edidSum.pixelClkKhz : 0u;
    const uint32_t pclk = wantPclk > 300000u ? kTrainPclkKhz : wantPclk;
    if (pclk && dpPixelMn(r.vcoDivKhz, pclk, m, n)) {
        const uint32_t mask = 0xFFFFu;
        const uint32_t nMinusM = n - m;
        uint32_t d = n;
        if (d < m) d = m;
        if (d > 2u * nMinusM) d = 2u * nMinusM;
        mmioWr32(dispcc, hw.pixelRcg + 0x8u, m & mask);
        mmioWr32(dispcc, hw.pixelRcg + 0xCu, (~nMinusM) & mask);
        mmioWr32(dispcc, hw.pixelRcg + 0x10u, (~d) & mask);
        mmioWr32(dispcc, hw.pixelRcg + 4u, hw.pixelConfig(m != n));
        pixRcgOk = rcgUpdate(dispcc, hw.pixelRcg);
    }
    const uint32_t linkDiv = mmioRd32(dispcc, hw.linkRcg + 0x18u);
    const uint32_t cLink = branchOn(dispcc, hw.linkCbcr);
    const uint32_t cIntf = mmioRd32(dispcc, hw.intfCbcr);
    const uint32_t cPix = pixRcgOk ? branchOn(dispcc, hw.pixelCbcr) : mmioRd32(dispcc, hw.pixelCbcr);

    LinkTrainResult lt{};
    if (linkRcgOk && (cLink & kClkOffBit) == 0u) {
        lt = dpLinkTrain(dio, pio, r, lanes, caps, rep.count);
        if (lt.rc != 0 && rep.count) {
            /* Repeater refused: let it follow the sink's training on its own, as before. */
            IOLog("X1EDp%u: segment training failed rc=%d stage=%u seg=%u/%u aux=%d/0x%x st=%02x.%02x.%02x.%02x.%02x\n",
                  st->portIndex, lt.rc, lt.stage, lt.segment, rep.count, lt.auxRc, lt.auxIntr,
                  lt.status[0], lt.status[1], lt.status[2], lt.status[4], lt.status[5]);
            uint8_t mode = kLttprTransparent;
            (void)dpcdW(dio, kLttprMode, &mode, 1u);
            lt = dpLinkTrain(dio, pio, r, lanes, caps);
        }
    }
    else lt.rc = -19;
    const uint32_t ml = mmioRd32(dp0, kDpMainlinkCtrl);
    const uint32_t cfg = mmioRd32(dp0, kDpConfigurationCtrl);
    unmapAll();
    st->streamReady = false;
    st->linkTrained = (lt.rc == 0) && pixRcgOk && ((cPix & kClkOffBit) == 0u);
    if (!st->linkTrained && r.mbps == 8100u) st->failFast();
    st->linkMbps = r.mbps;
    st->linkLanes = lanes;
    st->pixM = m;
    st->pixN = n;

    snprintf(st->status, sizeof(st->status),
             "lt %u.%ux%u%s rc=%d stage=%u cr=%u eq=%u tps%u v=%u p=%u st=%02x.%02x.%02x.%02x.%02x.%02x rdy=0x%x "
             "phy(cr=0x%x cmn=0x%x st=0x%x) rcg(l=%d p=%d m=%u n=%u div=0x%x) cbcr(l=0x%x i=0x%x p=0x%x) ml=0x%x cfg=0x%x pwr=%d caps=%02x.%02x.%02x.%02x.%02x aux=%d/0x%x rep=%u seg=%u(%d:%02x.%02x.%02x.%02x.%02x)",
             r.mbps / 1000u, (r.mbps % 1000u) / 100u, lanes, flipped ? "F" : "", lt.rc, lt.stage, lt.crLoops, lt.eqLoops,
             lt.tps, lt.v, lt.p, lt.status[0], lt.status[1], lt.status[2], lt.status[3], lt.status[4], lt.status[5],
             lt.readyFail, pb.cReady, pb.cmn, pb.status, linkRcgOk ? 1 : 0, pixRcgOk ? 1 : 0, m, n, linkDiv,
             cLink, cIntf, cPix, ml, cfg, pwrRc, caps[0], caps[1], caps[2], caps[3], caps[14], lt.auxRc, lt.auxIntr,
             lt.repeaters, lt.segment, rep.rc, rep.raw[0], rep.raw[1], rep.raw[2], rep.raw[3], rep.raw[4]);
    return st->linkTrained ? 0 : EIO;
}

/* ctrl=7: DP0 video stream with the P0 test pattern generator (no DPU).
 * ctrl=8: stop it. Requires a successful ctrl=4/5/6 in this boot (link up,
 * pixel clock running: P0 registers must not be touched without it). */
static inline int ctrlDp0TpgLocked(Dp0State *st, bool enable, bool desktop, unsigned hz)
{
    st->desktopPrepared = st->streamReady = false;
    if (!st->linkTrained) {
        snprintf(st->status, sizeof(st->status), "ctrl=tpg err=need_link (run ctrl=4 or 5 first, needs pixel clk)");
        return EINVAL;
    }
    VideoMode vm{};
    if (enable && !videoModeFromEdid(st->edidSum, vm)) {
        snprintf(st->status, sizeof(st->status), "ctrl=tpg err=no_mode");
        return EINVAL;
    }
    uint32_t pixelNumerator = st->pixM, pixelDenominator = st->pixN;
    DpRate rate{};
    if (enable && desktop && !isCysPanel(st->edidSum)) {
        /* 144 = fastest mode, 120 = capped, 0 = the safe 60 Hz class */
        const uint32_t cap = hz >= 144u ? 240u : hz ? hz : 60u;
        const bool found = bestExternalMode(st->edid, st->edidLen, st->linkMbps, st->linkLanes, cap, vm);
        if (!found || !dpRateFor(st->linkMbps, rate) ||
            !dpPixelMn(rate.vcoDivKhz, vm.pclkKhz, pixelNumerator, pixelDenominator)) {
            snprintf(st->status, sizeof(st->status), "desktop err=no_mode_for_link %ux%u cap=%uHz preferred=%ux%u pclk=%u",
                     st->linkMbps, st->linkLanes, cap, st->edidSum.hActive, st->edidSum.vActive, st->edidSum.pixelClkKhz);
            return EINVAL;
        }
    } else if (hz) {
        VideoMode high{};
        if (!desktop || st->linkMbps != 5400u || st->linkLanes != 4u || st->edidLen < 128u ||
            !(hz == 144u ? cta144Mode(st->edid, st->edidLen, vm, high) : fastMirrorMode(st->edid, vm, high)) ||
            !dpRateFor(st->linkMbps, rate) ||
            !dpPixelMn(rate.vcoDivKhz, high.pclkKhz, pixelNumerator, pixelDenominator)) {
            snprintf(st->status, sizeof(st->status), "desktop err=no_%uhz_link_or_timing", hz);
            return EINVAL;
        }
        vm = high;
    } else if (enable && !desktop && vm.pclkKhz > 300000u) {
        /* The controller's own pattern generator needs the full-rate pixel clock */
        snprintf(st->status, sizeof(st->status), "ctrl=tpg err=pclk_too_high %u", vm.pclkKhz);
        return EINVAL;
    }
    volatile uint8_t *dispcc = nullptr, *dp0 = nullptr;
    IOMemoryMap *mDisp = mapPhys(kDispCcPhysBase, kDispCcPhysSize, &dispcc);
    const DpHardware &hw = st->hardware();
    IOMemoryMap *mDp0 = mapPhys(hw.dpBase, kDpPhysSize, &dp0);
    if (!mDisp || !mDp0) {
        if (mDp0) mDp0->release();
        if (mDisp) mDisp->release();
        return ENOMEM;
    }
    const uint32_t cPix = mmioRd32(dispcc, hw.pixelCbcr);
    const uint32_t cLink = mmioRd32(dispcc, hw.linkCbcr);
    KernMmioCtx clockCtx{dispcc};
    MmioOps clockIo{&clockCtx, kernRd32, kernWr32, kernDelayUs};
    if (enable && desktop && externalIsFast(vm)) {
        MdpClock before{};
        bool changed = false;
        const bool raised = raiseMdpClock(clockIo, before, changed);
        if (changed) { st->mdpSaved = before; st->mdpRaised = true; }
        if (!raised) {
            const MdpClock now = readMdpClock(clockIo);
            mDisp->release();
            mDp0->release();
            st->failFast();
            snprintf(st->status, sizeof(st->status), "desktop err=mdp_clock cfg=0x%x l=0x%x alpha=0x%x mode=0x%x op=0x%x",
                     now.cfg, now.l, now.alpha, now.mode, now.opmode);
            return EIO;
        }
    }
    const uint32_t mdpKhz = enable ? readMdpClock(clockIo).khz() : 0u;
    mDisp->release();
    if ((cPix & kClkOffBit) || (cLink & kClkOffBit)) {
        mDp0->release();
        st->linkTrained = false;
        snprintf(st->status, sizeof(st->status), "ctrl=tpg err=clk_off pix=0x%x link=0x%x", cPix, cLink);
        return EIO;
    }
    const uint32_t P = kDpP0Off;
    if (!enable) {
        mmioWr32(dp0, kDpStateCtrl, 0u);
        mmioWr32(dp0, P + kDpP0TimingEngineEn, 0u);
        mmioWr32(dp0, P + kDpP0BistEnable, 0u);
        mDp0->release();
        st->streamReady = false;
        snprintf(st->status, sizeof(st->status), "tpg off");
        return 0;
    }

    const uint32_t bpp = desktop ? externalBpp(vm.pclkKhz, st->linkMbps, st->linkLanes) : 24u;
    const MsaRegs msa = dpMsaRegs(vm, bpp);
    uint32_t mvid = 0, nvid = 0;
    dpMvidNvid(st->linkMbps, pixelNumerator, pixelDenominator, mvid, nvid);
    TuParams tu{};
    const bool tuOk = dpComputeTu(dpSpreadKhz(vm.pclkKhz), bpp, st->linkLanes, st->linkMbps, tu);
    const TpgRegs tp = dpTpgRegs(vm);
    if (!tuOk) {
        mDp0->release();
        snprintf(st->status, sizeof(st->status), "ctrl=tpg err=tu (bandwidth)");
        return EINVAL;
    }

    /* Stop any previous stream, then program MSA/stream config */
    mmioWr32(dp0, kDpStateCtrl, 0u);
    mmioWr32(dp0, P + kDpP0TimingEngineEn, 0u);
    uint32_t cfg = mmioRd32(dp0, kDpConfigurationCtrl) & ~0x1B80u;
    if (bpp != 18u) cfg |= (1u << 8); /* 8 bpc; 0 = 6 bpc */
    mmioWr32(dp0, kDpConfigurationCtrl, cfg);
    mmioWr32(dp0, kDpTotalHorVer, msa.total);
    mmioWr32(dp0, kDpStartHorVer, msa.start);
    mmioWr32(dp0, kDpSyncWidthPolarity, msa.syncPol);
    mmioWr32(dp0, kDpActiveHorVer, msa.active);
    mmioWr32(dp0, kDpMisc1Misc0, msa.misc);
    mmioWr32(dp0, kDpSoftwareMvid, mvid);
    mmioWr32(dp0, kDpSoftwareNvid, nvid);
    mmioWr32(dp0, kDpValidBoundary, tu.regValid);
    mmioWr32(dp0, kDpTu, tu.regTu);
    mmioWr32(dp0, kDpValidBoundary2, tu.regValid2);

    if (desktop) {
        mmioWr32(dp0, P + kDpP0BistEnable, 0u);
        mmioWr32(dp0, P + kDpP0TpgMainControl, 0u);
        mDp0->release();
        st->desktopPrepared = true;
        st->mode = vm;
        st->bpp = bpp;
        snprintf(st->status, sizeof(st->status), "desktop prepared %ux%u@%u.%03u pclk=%u bpp=%u mdp=%u mvid=%u nvid=%u",
                 vm.hdisplay, vm.vdisplay, modeMilliHz(vm) / 1000u, modeMilliHz(vm) % 1000u, vm.pclkKhz, bpp, mdpKhz, mvid, nvid);
        return 0;
    }

    /* P0 timing engine + TPG (single pixel per clock: wide bus off) */
    mmioWr32(dp0, P + kDpP0IntfConfig, mmioRd32(dp0, P + kDpP0IntfConfig) & ~0x10u);
    mmioWr32(dp0, P + kDpP0HsyncCtl, tp.hsyncCtl);
    mmioWr32(dp0, P + kDpP0VsyncPeriodF0, tp.vPeriod);
    mmioWr32(dp0, P + kDpP0VsyncPwF0, tp.vPw);
    mmioWr32(dp0, P + kDpP0VsyncPeriodF1, 0u);
    mmioWr32(dp0, P + kDpP0VsyncPwF1, 0u);
    mmioWr32(dp0, P + kDpP0DisplayHctl, tp.displayHctl);
    mmioWr32(dp0, P + kDpP0ActiveHctl, 0u);
    mmioWr32(dp0, P + kDpP0DispVStartF0, tp.dispVStart);
    mmioWr32(dp0, P + kDpP0DispVEndF0, tp.dispVEnd);
    static const uint32_t kZero[] = {kDpP0DispVStartF1, kDpP0DispVEndF1, kDpP0ActVStartF0, kDpP0ActVEndF0,
                                     kDpP0ActVStartF1, kDpP0ActVEndF1, kDpP0PolarityCtl};
    for (uint32_t o : kZero) mmioWr32(dp0, P + o, 0u);
    mmioWr32(dp0, P + kDpP0TpgMainControl, 0x100u);
    mmioWr32(dp0, P + kDpP0TpgVideoConfig, 0x5u);
    mmioWr32(dp0, P + kDpP0BistEnable, 0x1u);
    mmioWr32(dp0, P + kDpP0TimingEngineEn, 0x1u);

    /* Send video and wait for the controller to report it ready */
    mmioWr32(dp0, kDpStateCtrl, kDpStateSendVideo);
    uint32_t rdy = 0u;
    bool vidOk = false;
    for (uint32_t i = 0; i < 100u; ++i) {
        rdy = mmioRd32(dp0, kDpMainlinkReady);
        if (rdy & 0x1u) { vidOk = true; break; }
        IOSleep(2u);
    }
    IOSleep(50u);
    KernMmioCtx dc{dp0};
    MmioOps dio{&dc, kernRd32, kernWr32, kernDelayUs};
    uint8_t lst[6] = {};
    const int lsRc = dpAuxTransfer(dio, kAuxNativeRd, 0x202u, lst, 6u, false);
    uint8_t sinkCnt = 0u;
    const int scRc = dpAuxTransfer(dio, kAuxNativeRd, 0x200u, &sinkCnt, 1u, false);
    const uint32_t ml = mmioRd32(dp0, kDpMainlinkCtrl);
    const uint32_t stc = mmioRd32(dp0, kDpStateCtrl);
    const uint32_t intr = mmioRd32(dp0, kDpAhbIntrStatus);
    mDp0->release();

    snprintf(st->status, sizeof(st->status),
             "tpg %ux%u@%u.%03u vid=%d rdy=0x%x st=0x%x ml=0x%x cfg=0x%x intr=0x%x mvid=%u nvid=%u tu=%u v=%u/%u cnt=%u:%u mod=%d dly=%u r=%uppm "
             "msa(t=0x%x s=0x%x w=0x%x a=0x%x) p0(h=0x%x vp=0x%x vs=0x%x ve=0x%x hc=0x%x) ls(%d)=%02x.%02x.%02x sink(%d)=0x%x",
             vm.hdisplay, vm.vdisplay, st->edidSum.refreshMilliHz / 1000u, st->edidSum.refreshMilliHz % 1000u, vidOk ? 1 : 0, rdy, stc, ml, cfg, intr, mvid, nvid, tu.tuSize,
             tu.validUpper, tu.validLower, tu.upperCnt, tu.lowerCnt, tu.moderation ? 1 : 0, tu.delayStart, tu.ratioPpm,
             msa.total, msa.start, msa.syncPol, msa.active, tp.hsyncCtl, tp.vPeriod, tp.dispVStart, tp.dispVEnd,
             tp.displayHctl, lsRc, lst[0], lst[1], lst[2], scRc, sinkCnt);
    st->streamReady = vidOk;
    st->mode = vm;
    return vidOk ? 0 : EIO;
}

/* 5.43 helpers for the DPU source (called from X1EGopDisplay with st->lock held) */
static inline int dp0PrepDpuSourceLocked(Dp0State *st, char *err, size_t cap, uint32_t opts = 0u)
{
    if (!st->linkTrained || !(st->streamReady || st->desktopPrepared)) {
        snprintf(err, cap, "err=need_stream (run ctrl=2,3,4,16 first)");
        return EINVAL;
    }
    if (st->mode.pclkKhz > 300000u && !(opts & kMirOptWideBus)) {
        snprintf(err, cap, "err=need_wide_bus");
        return EINVAL;
    }
    volatile uint8_t *dispcc = nullptr, *dp0 = nullptr;
    IOMemoryMap *mDisp = mapPhys(kDispCcPhysBase, kDispCcPhysSize, &dispcc);
    if (!mDisp) return ENOMEM;
    const DpHardware &hw = st->hardware();
    const uint32_t cPix = mmioRd32(dispcc, hw.pixelCbcr);
    const uint32_t cLink = mmioRd32(dispcc, hw.linkCbcr);
    mDisp->release();
    if ((cPix & kClkOffBit) || (cLink & kClkOffBit)) {
        snprintf(err, cap, "err=clk_off pix=0x%x link=0x%x", cPix, cLink);
        return EIO;
    }
    IOMemoryMap *mDp0 = mapPhys(hw.dpBase, kDpPhysSize, &dp0);
    if (!mDp0) return ENOMEM;
    if (opts & kMirOptRetrigger) mmioWr32(dp0, kDpStateCtrl, 0u);
    mmioWr32(dp0, kDpP0Off + kDpP0TimingEngineEn, 0u);
    mmioWr32(dp0, kDpP0Off + kDpP0BistEnable, 0u);
    mmioWr32(dp0, kDpP0Off + kDpP0TpgMainControl, 0u);
    mmioWr32(dp0, kDpP0Off + 0x7cu, 0u);
    const bool wide = (opts & kMirOptWideBus) != 0u;
    uint32_t icfg = mmioRd32(dp0, kDpP0Off + kDpP0IntfConfig);
    icfg = wide ? (icfg | 0x10u) : (icfg & ~0x10u);
    mmioWr32(dp0, kDpP0Off + kDpP0IntfConfig, icfg);
    uint32_t ml = mmioRd32(dp0, kDpMainlinkCtrl) & ~(0x1800000u | kDpMainlinkFbBoundarySel);
    if (opts & kMirOptPeriphFlush) ml |= 0x1800000u;   /* MSA/stream updates latch on the DPU periph flush */
    if (!(opts & kMirOptNoFbBoundary)) ml |= kDpMainlinkFbBoundarySel;  /* Linux DP-3 live: 0x03800001 */
    mmioWr32(dp0, kDpMainlinkCtrl, ml);
    mDp0->release();
    /* Pixel clock: half rate with the wide bus (MSA keeps the original rate, as msm does) */
    bool clockReady = false;
    DpRate r{};
    if (dpRateFor(st->linkMbps, r)) {
        const uint32_t pclk = wide ? st->mode.pclkKhz / 2u : st->mode.pclkKhz;
        uint32_t m = 0u, n = 0u;
        IOMemoryMap *mD = mapPhys(kDispCcPhysBase, kDispCcPhysSize, &dispcc);
        if (mD && dpPixelMn(r.vcoDivKhz, pclk, m, n)) {
            const uint32_t nMinusM = n - m;
            uint32_t d = n;
            if (d < m) d = m;
            if (d > 2u * nMinusM) d = 2u * nMinusM;
            mmioWr32(dispcc, hw.pixelRcg + 0x8u, m & 0xFFFFu);
            mmioWr32(dispcc, hw.pixelRcg + 0xCu, (~nMinusM) & 0xFFFFu);
            mmioWr32(dispcc, hw.pixelRcg + 0x10u, (~d) & 0xFFFFu);
            mmioWr32(dispcc, hw.pixelRcg + 4u, hw.pixelConfig(m != n));
            clockReady = rcgUpdate(dispcc, hw.pixelRcg) && waitClkOn(dispcc, hw.pixelCbcr, 1000u);
            snprintf(err, cap, "pix(m=%u n=%u ok=%d wide=%d)", m, n, clockReady ? 1 : 0, wide ? 1 : 0);
        }
        if (mD) mD->release();
    }
    return clockReady ? 0 : EIO;
}

/* DP0 registers for the 5.43 dump: AHB interrupts, link block, P0, sink status and symbol error counts */
static inline size_t dp0RegsString(char *out, size_t cap, const DpHardware &hw)
{
    volatile uint8_t *dp0 = nullptr;
    IOMemoryMap *m = mapPhys(hw.dpBase, kDpPhysSize, &dp0);
    if (!m) return static_cast<size_t>(snprintf(out, cap, "dp: nomap\n"));
    size_t n = 0;
    auto add = [&](const char *name, uint32_t from, uint32_t to) {
        if (n + 24 >= cap) return;
        n += static_cast<size_t>(snprintf(out + n, cap - n, "%s:", name));
        for (uint32_t o = from; o <= to && n + 16 < cap; o += 4u)
            n += static_cast<size_t>(snprintf(out + n, cap - n, " %x=%x", o, mmioRd32(dp0, o)));
        if (n + 2 < cap) { out[n++] = '\n'; out[n] = 0; }
    };
    add("dpahb", 0x000u, 0x02Cu);
    add("dplink", 0x400u, 0x450u);
    add("dpp0", 0x1000u, 0x1068u);
    KernMmioCtx dc{dp0};
    MmioOps dio{&dc, kernRd32, kernWr32, kernDelayUs};
    uint8_t a[8] = {}, e[8] = {};
    const int ra = dpAuxTransfer(dio, kAuxNativeRd, 0x200u, a, 8u, false);
    const int re = dpAuxTransfer(dio, kAuxNativeRd, 0x210u, e, 8u, false);
    m->release();
    if (n + 96 < cap)
        n += static_cast<size_t>(snprintf(out + n, cap - n,
                                          "dpcd200(%d): %02x %02x %02x %02x %02x %02x %02x %02x err210(%d): %02x%02x %02x%02x %02x%02x %02x%02x\n",
                                          ra, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], re, e[1], e[0], e[3], e[2],
                                          e[5], e[4], e[7], e[6]));
    return n;
}

static inline void dp0WriteStateCtrl(const DpHardware &hw, uint32_t v)
{
    volatile uint8_t *dp0 = nullptr;
    IOMemoryMap *m = mapPhys(hw.dpBase, kDpPhysSize, &dp0);
    if (!m) return;
    mmioWr32(dp0, kDpStateCtrl, v);
    m->release();
}

/* DP0 link/stream health: MAINLINK_READY, STATE_CTRL, DPCD 0x202..0x204 */
static inline bool dp0HealthString(char *out, size_t cap, uint8_t lanes, const DpHardware &hw)
{
    volatile uint8_t *dp0 = nullptr;
    IOMemoryMap *m = mapPhys(hw.dpBase, kDpPhysSize, &dp0);
    if (!m) return false;
    KernMmioCtx dc{dp0};
    MmioOps dio{&dc, kernRd32, kernWr32, kernDelayUs};
    uint8_t ls[6] = {};
    const int rc = dpAuxTransfer(dio, kAuxNativeRd, 0x202u, ls, 3u, false);
    const uint32_t rdy = mmioRd32(dp0, kDpMainlinkReady), stc = mmioRd32(dp0, kDpStateCtrl);
    const uint32_t p0te = mmioRd32(dp0, kDpP0Off + kDpP0TimingEngineEn);
    m->release();
    snprintf(out, cap, "dp(rdy=0x%x st=0x%x p0te=%u ls(%d)=%02x.%02x.%02x)", rdy, stc, p0te,
             rc, ls[0], ls[1], ls[2]);
    return !rc && (rdy & 1u) && stc == kDpStateSendVideo && !p0te && dpLaneEqOk(ls, lanes);
}

static inline void getEdidHex(char *out, size_t cap)
{
    if (!out || cap == 0u) return;
    out[0] = '\0';
    Dp0State *st = __atomic_load_n(&gDp0State, __ATOMIC_ACQUIRE);
    if (!st) return;
    if (st->lock) IOLockLock(st->lock);
    static const char kHex[] = "0123456789abcdef";
    size_t w = 0u;
    for (uint32_t i = 0; i < st->edidLen && w + 2u < cap; ++i) {
        out[w++] = kHex[st->edid[i] >> 4];
        out[w++] = kHex[st->edid[i] & 0xFu];
    }
    out[w] = '\0';
    if (st->lock) IOLockUnlock(st->lock);
}

static inline int runCtrl(int cmd, const DpConnectors &connectors)
{
    Dp0State *st = dp0State();
    if (!st) return ENOMEM;
    if (st->lock) IOLockLock(st->lock);

    int rc = 0;
    const uint32_t candidate = connectors.candidate();
    const uint32_t generation = connectors.changes();
    if (cmd == 2 && candidate < kPortCount && !st->pipeActive && !st->retimerSaved && !st->route.saved) {
        st->portIndex = candidate;
        st->generation = generation;
    }
    const auto p0 = connectors.info(st->portIndex);
#if X1E_USB4_HANDOFF
    if (connectors.excludes(st->portIndex)) {
        IOLockUnlock(st->lock);
        return EBUSY;
    }
#endif
    const bool requiresDp = (cmd >= 2 && cmd <= 7) || (cmd >= 16 && cmd <= 18);
    if (requiresDp && (candidate != st->portIndex || generation != st->generation || !desktopPort(p0))) {
        snprintf(st->status, sizeof(st->status), "ctrl=%d err=port_changed port=%u", cmd, st->portIndex);
        rc = ENODEV;
    } else if (st->pipeActive && cmd != 20 && cmd != 10 && cmd != 11 && cmd != 12) {
        snprintf(st->status, sizeof(st->status), "ctrl=%d err=mirror_active", cmd);
        rc = EBUSY;
    } else if (cmd == 10) {
        rc = ctrlGccOnlyLocked(st, p0);
    } else if (cmd == 11 && st->portIndex == 0) {
        rc = ctrlGpio10OnlyLocked(st);
    } else if (cmd == 12) {
        rc = ctrlDispCcOnlyLocked(st);
    } else if (cmd == 1) {
        rc = ctrlDiagLocked(st, p0);
    } else if (cmd == 2) {
        rc = ctrlPs8830Impl(st, p0, false);
    } else if (cmd == 19) {
        rc = releasePortLocked(st, p0);
    } else if (cmd == 20) {
        rc = ctrlPs8830Impl(st, p0, true);
    } else if (cmd == 3) {
        rc = ctrlDp0AuxEdidLocked(st, p0);
    } else if (cmd == 7 || cmd == 8 || (cmd >= 16 && cmd <= 18)) {
        rc = ctrlDp0TpgLocked(st, cmd != 8, cmd >= 16, cmd == 18 ? 144u : cmd == 17 ? 120u : 0u);
    } else if (cmd == 4 || cmd == 5 || cmd == 6) {
        rc = ctrlDp0LinkTrainLocked(st, p0, cmd == 4 ? 5400u : (cmd == 5 ? 2700u : 1620u));
    } else {
        snprintf(st->status, sizeof(st->status), "ctrl=%d err=unsupported", cmd);
        rc = EINVAL;
    }

    st->lastCtrl = cmd;
    st->lastRc = rc;
    IOLog("X1EDp%u: %s (rc=%d)\n", st->portIndex, st->status, rc);
    if (st->lock) IOLockUnlock(st->lock);
    return rc;
}

static inline void getStatus(char *out, size_t cap)
{
    if (!out || cap == 0u) return;
    Dp0State *st = __atomic_load_n(&gDp0State, __ATOMIC_ACQUIRE);
    if (!st) {
        snprintf(out, cap, "unprobed");
        return;
    }
    if (st->lock) IOLockLock(st->lock);
    snprintf(out, cap, "%s", st->status);
    if (st->lock) IOLockUnlock(st->lock);
}
#endif // KERNEL

} // namespace x1e_typec_dp
