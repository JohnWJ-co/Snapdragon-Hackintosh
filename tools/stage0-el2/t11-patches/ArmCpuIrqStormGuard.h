// SPDX-License-Identifier: BSD-2-Clause-Patent
// T11 #8: Clean-room IRQ storm guard for platform/ArmCpu.
// Inspired by UniXNU/ArmCpu commit 3c8744fc (per-INTID mask at 16,384; panic at 200,000 total).
// Never masks timer (27, 26, 25) or SGI/IPI (0..15 or SPI IPI range).
#pragma once

#include <stdint.h>

static constexpr uint32_t kArmCpuIrqStormMaskThreshold  = 16384u;
static constexpr uint32_t kArmCpuIrqStormPanicThreshold = 200000u;

enum class IrqStormAction : uint8_t {
    Continue = 0,
    MaskIntid = 1,
    Panic = 2,
};

struct ArmCpuIrqStormState {
    uint32_t total = 0;
    uint32_t lastIntid = 0xFFFFFFFFu;
    uint32_t sameStreak = 0;
    bool     masked = false;
};

static inline bool armCpuIsProtectedIrq(uint32_t intid, bool spiIpiEnabled, uint32_t spiIpiBase, uint32_t smpSlots)
{
    if (intid <= 15u || intid == 25u || intid == 26u || intid == 27u)
        return true;
    if (spiIpiEnabled && intid >= spiIpiBase && intid < spiIpiBase + smpSlots)
        return true;
    return false;
}

static inline IrqStormAction armCpuCheckIrqStorm(
    ArmCpuIrqStormState &st,
    uint32_t intid,
    bool spiIpiEnabled,
    uint32_t spiIpiBase,
    uint32_t smpSlots)
{
    st.total++;
    if (st.total > kArmCpuIrqStormPanicThreshold)
        return IrqStormAction::Panic;
    if (armCpuIsProtectedIrq(intid, spiIpiEnabled, spiIpiBase, smpSlots)) {
        st.lastIntid = intid;
        st.sameStreak = 1u;
        st.masked = false;
        return IrqStormAction::Continue;
    }
    if (intid == st.lastIntid) {
        st.sameStreak++;
    } else {
        st.lastIntid = intid;
        st.sameStreak = 1u;
        st.masked = false;
    }
    if (st.sameStreak >= kArmCpuIrqStormMaskThreshold && !st.masked) {
        st.masked = true;
        return IrqStormAction::MaskIntid;
    }
    return IrqStormAction::Continue;
}
