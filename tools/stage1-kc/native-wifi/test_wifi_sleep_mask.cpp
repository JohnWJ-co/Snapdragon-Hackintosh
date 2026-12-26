// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for X1EWifiSleepMask (PCIe DWC iMSI sleep masking).
#include "X1EWifiSleepMask.h"

#include <cstdint>
#include <cstdio>

using namespace x1e_wifi_sleep;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

struct FakeDbi {
    uint32_t enable = 0xffffffffu;
    uint32_t mask = 0u;
    uint32_t status = 0u;
    uint32_t writes = 0u;
    uint32_t barriers = 0u;
    bool unmaskedWhileStatusPending = false;

    bool irqAsserted() const { return (status & enable & ~mask) != 0u; }
};

static uint32_t fakeR32(void *ctx, uint32_t off)
{
    auto *d = static_cast<FakeDbi *>(ctx);
    switch (off) {
    case kDwcMsiEnableOff: return d->enable;
    case kDwcMsiMaskOff:   return d->mask;
    case kDwcMsiStatusOff: return d->status;
    default: return 0u;
    }
}

static void fakeW32(void *ctx, uint32_t off, uint32_t val)
{
    auto *d = static_cast<FakeDbi *>(ctx);
    d->writes++;
    switch (off) {
    case kDwcMsiEnableOff:
        d->enable = val;
        break;
    case kDwcMsiMaskOff:
        d->mask = val;
        if ((d->status & d->enable & ~d->mask) != 0u)
            d->unmaskedWhileStatusPending = true;
        break;
    case kDwcMsiStatusOff:
        d->status &= ~val; // W1C
        break;
    default:
        break;
    }
}

static void fakeBarrier() {}

static void testMaskDrainAndRestore()
{
    FakeDbi dbi;
    dbi.mask = 0x00000010u; // non-zero prior mask must be preserved
    dbi.status = 0x00000005u; // already-asserted level IRQ at sleep entry
    CHECK(dbi.irqAsserted());

    RegOps ops = { &dbi, fakeR32, fakeW32, fakeBarrier };
    State st;
    volatile uint32_t pending = 0u;

    // Enter sleep: masks 0x82C, leaves 0x828 enabled, drains 0x830 into pending, drops IRQ line.
    uint32_t stale = enterSleep(&st, &ops, true, false, &pending);
    CHECK(stale == 0x00000005u);
    CHECK(st.sleeping == 1u && st.maskedBySleep == 1u);
    CHECK(dbi.enable == 0xffffffffu);
    CHECK(dbi.mask == 0xffffffffu);
    CHECK(dbi.status == 0u);
    CHECK(!dbi.irqAsserted());
    CHECK(pending == 0x00000005u);
    CHECK(st.sleepCycles == 1u);

    // Calling enterSleep twice must not clobber savedMask.
    dbi.status = 0x00000002u;
    CHECK(!dbi.irqAsserted());
    uint32_t stale2 = enterSleep(&st, &ops, true, false, &pending);
    CHECK(stale2 == 0x00000002u);
    CHECK(st.savedMask == 0x00000010u);
    CHECK(dbi.status == 0u && pending == 0x00000007u);

    // New MSI arrives during sleep: latched in 0x830, line stays low because 0x82C is masked.
    dbi.status = 0x00000008u;
    CHECK(!dbi.irqAsserted());

    // Exit sleep: drains 0x830 BEFORE unmasking 0x82C, restores savedMask 0x10.
    uint32_t latched = exitSleep(&st, &ops, true, false, &pending);
    CHECK(latched == 0x00000008u);
    CHECK(!dbi.unmaskedWhileStatusPending);
    CHECK(dbi.status == 0u);
    CHECK(dbi.mask == 0x00000010u);
    CHECK(dbi.enable == 0xffffffffu);
    CHECK(pending == 0x0000000fu);
    CHECK(st.sleeping == 0u && st.maskedBySleep == 0u);
    CHECK(st.wakeCycles == 1u && st.drainedBits == 0x0000000fu);

    // Idempotent second exitSleep is a no-op.
    CHECK(exitSleep(&st, &ops, true, false, &pending) == 0u);
    CHECK(st.wakeCycles == 1u);
}

static void testFallbackAndUnattached()
{
    FakeDbi dbi;
    dbi.status = 0x1u;
    RegOps ops = { &dbi, fakeR32, fakeW32, fakeBarrier };
    State st;
    volatile uint32_t pending = 0u;

    // Unattached polling mode must not touch DBI registers.
    CHECK(enterSleep(&st, &ops, false, false, &pending) == 0u);
    CHECK(dbi.writes == 0u && dbi.mask == 0u && dbi.status == 0x1u);
    CHECK(st.sleeping == 1u && st.maskedBySleep == 0u);
    CHECK(exitSleep(&st, &ops, false, false, &pending) == 0u);
    CHECK(dbi.writes == 0u && st.sleeping == 0u);

    // Storm fallback happening during sleep must NOT unmask 0x82C on wake,
    // while still draining 0x830 safely.
    dbi.status = 0x4u;
    CHECK(enterSleep(&st, &ops, true, false, &pending) == 0x4u);
    dbi.status = 0x8u;
    CHECK(exitSleep(&st, &ops, true, true, &pending) == 0x8u);
    CHECK(dbi.mask == 0xffffffffu);
    CHECK(pending == 0xcu);
    CHECK(st.sleeping == 0u && st.maskedBySleep == 0u);

    // Null arguments are ignored cleanly.
    CHECK(enterSleep(nullptr, &ops, true, false, &pending) == 0u);
    CHECK(exitSleep(&st, nullptr, true, false, &pending) == 0u);
}

int main()
{
    testMaskDrainAndRestore();
    testFallbackAndUnattached();
    if (gFailures != 0) {
        std::fprintf(stderr, "test_wifi_sleep_mask: %d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("test_wifi_sleep_mask: PASS\n");
    return 0;
}
