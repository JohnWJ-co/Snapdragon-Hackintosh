// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EWifiSleepMask.h: Pure testable state machine for masking PCIe DWC internal-MSI
// group 0 (0x82C) during system s2idle sleep so level-triggered INTID 173 (SPI 141)
// does not wake the SoC every ~80 ms, while preserving latched 0x830 status bits.
#pragma once

#include <stdint.h>

namespace x1e_wifi_sleep {

static constexpr uint32_t kDwcMsiEnableOff = 0x828u;
static constexpr uint32_t kDwcMsiMaskOff   = 0x82Cu;
static constexpr uint32_t kDwcMsiStatusOff = 0x830u;

struct RegOps {
    void *ctx;
    uint32_t (*r32)(void *ctx, uint32_t off);
    void (*w32)(void *ctx, uint32_t off, uint32_t val);
    void (*barrier)(void);
};

struct State {
    volatile uint32_t sleeping = 0u;
    volatile uint32_t maskedBySleep = 0u;
    volatile uint32_t sleepCycles = 0u;
    volatile uint32_t wakeCycles = 0u;
    volatile uint32_t drainedBits = 0u;
    uint32_t savedMask = 0u;
};

// Enter sleep: mask DWC iMSI group 0 (0x82C) while leaving enable (0x828) intact,
// then drain any already-latched 0x830 status bits into *pendingOut and W1C them
// so the level-triggered SPI 141 / INTID 173 line drops low before WFI.
static inline uint32_t enterSleep(State *st, const RegOps *ops, bool msiAttached,
                                  bool stormFallback, volatile uint32_t *pendingOut)
{
    if (!st || !ops || !ops->r32 || !ops->w32)
        return 0u;
    __atomic_store_n(&st->sleeping, 1u, __ATOMIC_RELEASE);
    if (!msiAttached || stormFallback)
        return 0u;
    if (!__atomic_load_n(&st->maskedBySleep, __ATOMIC_ACQUIRE)) {
        st->savedMask = ops->r32(ops->ctx, kDwcMsiMaskOff);
        __atomic_store_n(&st->maskedBySleep, 1u, __ATOMIC_RELEASE);
    }
    ops->w32(ops->ctx, kDwcMsiMaskOff, 0xffffffffu);
    if (ops->barrier)
        ops->barrier();
    const uint32_t stale = ops->r32(ops->ctx, kDwcMsiStatusOff);
    if (stale) {
        if (pendingOut)
            __atomic_fetch_or(pendingOut, stale, __ATOMIC_RELEASE);
        ops->w32(ops->ctx, kDwcMsiStatusOff, stale);
        if (ops->barrier)
            ops->barrier();
        __atomic_fetch_or(&st->drainedBits, stale, __ATOMIC_RELAXED);
    }
    __atomic_add_fetch(&st->sleepCycles, 1u, __ATOMIC_RELAXED);
    return stale;
}

// Exit sleep: drain any status bits latched while masked (without losing them),
// clear them via W1C before unmasking 0x82C, restore savedMask if MSI is still
// active, and clear sleeping.
static inline uint32_t exitSleep(State *st, const RegOps *ops, bool msiAttached,
                                 bool stormFallback, volatile uint32_t *pendingOut)
{
    if (!st || !ops || !ops->r32 || !ops->w32)
        return 0u;
    const bool wasMasked = __atomic_exchange_n(&st->maskedBySleep, 0u, __ATOMIC_ACQ_REL) != 0u;
    uint32_t latched = 0u;
    if (wasMasked) {
        latched = ops->r32(ops->ctx, kDwcMsiStatusOff);
        if (latched) {
            if (pendingOut)
                __atomic_fetch_or(pendingOut, latched, __ATOMIC_RELEASE);
            ops->w32(ops->ctx, kDwcMsiStatusOff, latched);
            if (ops->barrier)
                ops->barrier();
            __atomic_fetch_or(&st->drainedBits, latched, __ATOMIC_RELAXED);
        }
        if (msiAttached && !stormFallback) {
            ops->w32(ops->ctx, kDwcMsiMaskOff, st->savedMask);
            if (ops->barrier)
                ops->barrier();
        }
        __atomic_add_fetch(&st->wakeCycles, 1u, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&st->sleeping, 0u, __ATOMIC_RELEASE);
    return latched;
}

} // namespace x1e_wifi_sleep
