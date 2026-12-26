// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>

namespace x1e_audio {

// WSA884x settings that depend on how many battery cells in series feed the
// amplifier. The chip reports it in VPHX_SYS_EN_STATUS. The power-on defaults
// are for a phone's single cell: on a laptop battery the undervoltage, current
// and boost thresholds are off, and the amplifier drops out while playing.
// Gain and overcurrent limits are left alone: they depend on the speakers.
struct WsaField {
    uint16_t reg;
    uint8_t mask, val;
};

enum : uint8_t { kWsaSupplyUnknown = 0, kWsaSupply1S, kWsaSupply2S, kWsaSupply3S };

static constexpr uint16_t kWsaVphxStatus = 0x3501u;

// Read again after a bus reset it can hold values that name no supply.
constexpr uint8_t wsaSupply(uint8_t status, uint8_t known)
{
    return known ? known : status <= kWsaSupply3S ? status : (uint8_t)kWsaSupplyUnknown;
}

// Every supply.
static constexpr WsaField kWsaCommon[] = {
    { 0x3006u, 0xFFu, 0x40u }, // UVLO_PROG1
    { 0x3433u, 0xFFu, 0xC0u }, // PA_FSM_TIMER0
    { 0x3460u, 0xFFu, 0x1Du }, // UVLO_DEGLITCH_CTL
};

// UVLO_PROG: the high nibble is the supply below which the PA does not start,
// the low nibble the one that shuts it off while playing. The chip scales both
// with the supply it reports. Measured on the 83ED: it reports 3S, where a step
// is about 0.35 V, yet runs from two cells that dip to about 6.2 V when the CPU
// is busy. The usual 0x77 then means about 6.9 V and every dip silences the
// speakers. 0x33, the vendor's other value, is about 5.4 V.
constexpr uint8_t wsaUvloProg(uint8_t supply)
{
    return supply == kWsaSupply3S ? 0x33u : 0x77u;
}

// More than one cell.
static constexpr WsaField kWsaMultiCell[] = {
    { 0x3040u, 0x01u, 0x00u }, // TOP_CTRL1: no lower overcurrent threshold at "low" battery
};

static constexpr WsaField kWsa2S[] = {
    { 0x3045u, 0xFFu, 0x06u }, // DAC_VCM_CTRL_REG2
    { 0x3046u, 0xFFu, 0x14u }, // DAC_VCM_CTRL_REG3
    { 0x3047u, 0xFFu, 0x19u }, // DAC_VCM_CTRL_REG4
    { 0x3048u, 0xFFu, 0x1Bu }, // DAC_VCM_CTRL_REG5
    { 0x3049u, 0xFFu, 0x1Cu }, // DAC_VCM_CTRL_REG6
    { 0x306Au, 0x02u, 0x02u }, // DAC_VCM_CTRL_REG7: final override
    { 0x34D1u, 0xF0u, 0x20u }, // CLSH_CTL_1: SLR_MAX
    { 0x34D2u, 0x1Fu, 0x13u }, // CLSH_V_HD_PA
};

// CURRENT_LIMIT field while playing.
constexpr uint8_t wsaCurrentLimit(uint8_t supply)
{
    return supply == kWsaSupply3S ? 0x0Du : supply == kWsaSupply2S ? 0x11u : 0x15u;
}

// Class-H boost thresholds, volts x 100, for 21 dB system gain and 8 ohms.
static constexpr uint16_t kWsaClshVth[3][15] = {
    { 863, 918, 980, 1043, 1098, 1137, 1184, 1239, 1278, 1380, 1482, 1584, 1663, 1780, 2000 },
    { 1098, 1161, 1224, 1278, 1341, 1380, 1420, 1482, 1522, 1600, 1686, 1765, 1843, 1922, 2000 },
    { 1404, 1443, 1482, 1522, 1561, 1584, 1600, 1639, 1663, 1686, 1725, 1780, 1867, 1945, 2000 },
};

constexpr uint8_t wsaClshVth(uint8_t supply, unsigned i)
{
    return (uint8_t)((kWsaClshVth[supply ? supply - 1u : 0u][i] - 150u) * 255u / 2000u + 1u);
}

// ANA_WO_CTL_0 is write-only, so all of it goes in one write.
constexpr uint8_t wsaAnaWo0(uint8_t supply, uint8_t gainBits)
{
    return (uint8_t)(gainBits | (supply ? 0xC0u : 0u)); // VPHX_SYS_EN
}

// write(reg, mask, val) returns false on a bus error.
template <typename Write>
bool wsaApplySupply(uint8_t supply, Write write)
{
    if (!supply)
        return true;
    if (!write((uint16_t)0x3005u, (uint8_t)0xFFu, wsaUvloProg(supply))) return false;
    for (const WsaField &f : kWsaCommon)
        if (!write(f.reg, f.mask, f.val)) return false;
    if (supply == kWsaSupply1S)
        return true;
    for (const WsaField &f : kWsaMultiCell)
        if (!write(f.reg, f.mask, f.val)) return false;
    if (supply == kWsaSupply2S)
        for (const WsaField &f : kWsa2S)
            if (!write(f.reg, f.mask, f.val)) return false;
    for (unsigned i = 0; i < 15u; ++i)
        if (!write((uint16_t)(0x34E1u + i), (uint8_t)0xFFu, wsaClshVth(supply, i))) return false;
    return true;
}

}
