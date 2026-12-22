// SPDX-License-Identifier: MIT
// Host tests (ASan/UBSan) for signed battery rate decoding and EMA time estimates.
#include "X1EBatteryPolicy.h"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <initializer_list>

using namespace x1e_batt_policy;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

static uint32_t rawNeg(int32_t v)
{
    return static_cast<uint32_t>(v);
}

static void testDecodeRate()
{
    // Positive charge current in mAh/mA.
    RateSample r = decodeRate(1327u, 1u, 8814u, false);
    CHECK(r.valid && !r.negative && r.milliamps == 1327);

    // Negative discharge sample must stay negative (old code rejected sign bit).
    r = decodeRate(rawNeg(-3013), 1u, 8814u, true);
    CHECK(r.valid && r.negative && r.milliamps == -3013);

    // Discharging flag with positive magnitude -> negative.
    r = decodeRate(1500u, 1u, 8814u, true);
    CHECK(r.valid && r.negative && r.milliamps == -1500);

    // Signed negative wins even if discharging flag was not set.
    r = decodeRate(rawNeg(-900), 1u, 8814u, false);
    CHECK(r.valid && r.negative && r.milliamps == -900);

    // Charging with a negative raw sample stays negative per sign contract.
    r = decodeRate(rawNeg(-200), 1u, 8814u, false);
    CHECK(r.valid && r.milliamps == -200);

    // mWh -> mW converted to mA with pack voltage; negative keeps sign.
    r = decodeRate(26300u, 0u, 8814u, false);
    CHECK(r.valid && r.milliamps == static_cast<int32_t>((26300ULL * 1000ULL) / 8814ULL));
    r = decodeRate(rawNeg(-26300), 0u, 8814u, true);
    CHECK(r.valid && r.negative && r.milliamps == -static_cast<int32_t>((26300ULL * 1000ULL) / 8814ULL));

    // Invalid voltage for mWh conversion is rejected; zero is always zero.
    r = decodeRate(26300u, 0u, 2999u, false);
    CHECK(!r.valid && r.milliamps == 0);
    r = decodeRate(0u, 0u, 2500u, false);
    CHECK(r.valid && r.milliamps == 0 && !r.negative);

    // Invalid sentinels.
    r = decodeRate(0xFFFFFFFFu, 1u, 8814u, true);
    CHECK(!r.valid && r.milliamps == 0);
    r = decodeRate(0x80000000u, 1u, 8814u, true);
    CHECK(!r.valid && r.milliamps == 0);

    CHECK(!decodeRate(1100u, 0u, 0xFFFFFFFFu, false).valid);
    CHECK(!decodeRate(1100u, 0xFFFFFFFFu, 8000u, false).valid);
    CHECK(decodeRate(rawNeg(-11883), 0u, 8195u, true).milliamps == -1450);

    // Largest positive signed sample converts without overflow.
    r = decodeRate(0x7FFFFFFFu, 0u, 3000u, false);
    CHECK(r.valid && r.milliamps == static_cast<int32_t>((0x7FFFFFFFULL * 1000ULL) / 3000ULL));
}

static void testEstimatorEmaAndJumps()
{
    Estimator e;
    estimatorObserve(e, -1000);
    CHECK(e.valid && e.avgMa == -1000 && e.samples == 1u);
    estimatorObserve(e, -2000);
    CHECK(e.valid && e.avgMa == -1125); // -1000 + (-1000/8)
    estimatorObserve(e, -3000);
    CHECK(e.valid && e.avgMa == -1359); // -1125 + (-1875/8 = -234)
    CHECK(e.samples == 3u);

    // Sign flip resets immediately (no lingering through 0 mA).
    estimatorObserve(e, 2500);
    CHECK(e.valid && e.avgMa == 2500 && e.samples == 1u);

    // Zero current invalidates; no stale average / divide-by-zero.
    estimatorObserve(e, 0);
    CHECK(!e.valid && e.avgMa == 0 && e.samples == 0u);
    estimatorReset(e);
    CHECK(!e.valid && e.samples == 0u);
}

static void testTimeEstimates()
{
    TimeState state;
    state.observe(-3000, 1, 31, false);
    Inputs in;
    in.curCap = 6000u;
    in.fullCap = 6500u;
    in.voltageMv = 8500u;
    Estimate out = computeEstimate(in, state);
    CHECK(out.tteSec == 7200u && secondsToMinutes(out.tteSec) == 120u);
    CHECK(secondsToMinutes(out.ttfSec) == kUnknownMinutes);

    // mWh/mW capacity path (voltage included).
    in.curCap = 50000u;
    in.fullCap = 55000u;
    in.powerUnit = 0u;
    out = computeEstimate(in, state);
    const uint32_t expectedSec = static_cast<uint32_t>((50000ULL * 3600000ULL) / (3000ULL * 8500ULL));
    CHECK(out.tteSec == expectedSec);
    CHECK(secondsToMinutes(out.tteSec) == (expectedSec + 59u) / 60u);

    // Charging fallback uses the capacity delta to full.
    state.observe(2000, 5, 35, true);
    in = Inputs{};
    in.external = true;
    in.charging = true;
    in.curCap = 4000u;
    in.fullCap = 6000u;
    out = computeEstimate(in, state);
    CHECK(out.tteSec == kUnknownTime);
    CHECK(out.ttfSec == 3600u && secondsToMinutes(out.ttfSec) == 60u);
    in.curCap = 6000u;
    CHECK(computeEstimate(in, state).ttfSec == 0u);
    in.curCap = 0xFFFFFFFFu;
    CHECK(computeEstimate(in, state).ttfSec == kUnknownTime);
    in.curCap = 4000u;
    in.fullCap = 0xFFFFFFFFu;
    CHECK(computeEstimate(in, state).ttfSec == kUnknownTime);

    // Paused by an AC charge limit, then fully charged.
    state.observe(0, 10, 40, true);
    in.charging = false;
    in.fullCap = 6000u;
    out = computeEstimate(in, state);
    CHECK(out.tteSec == kUnknownTime && out.ttfSec == kUnknownTime);
    in.full = true;
    in.curCap = 6000u;
    CHECK(computeEstimate(in, state).ttfSec == 0u);

    in = Inputs{};
    CHECK(computeEstimate(in, state).tteSec == 0u);
    in.curCap = 3000u;
    CHECK(computeEstimate(in, state).tteSec == kUnknownTime);
    CHECK(secondsForCapacity(6000u, 0, 1u, 8500u) == kUnknownTime);
    CHECK(secondsForCapacity(6000u, -1000, 0u, 2999u) == kUnknownTime);
    CHECK(secondsForCapacity(6000u, -1000, 0u, 0xFFFFFFFFu) == kUnknownTime);
    CHECK(secondsForCapacity(0xFFFFFFFFu, -1000, 1u, 8500u) == kUnknownTime);
    CHECK(secondsForCapacity(4000000000u, -1, 1u, 8500u) == kMaxSeconds);
    CHECK(secondsToMinutes(kMaxSeconds) == kMaxMinutes);
    CHECK(secondsToMinutes(0xFFFFFFFEu) == kMaxMinutes);
}

static void testTimeFreshness()
{
    TimeState state;
    Inputs in;
    in.curCap = 6000u;
    in.fullCap = 7000u;
    state.observe(-3000, 1, 31, false);
    state.empty.update(1234u, 61);
    state.full.update(100u, 66);
    Estimate out = computeEstimate(in, state);
    CHECK(out.tteSec == 1234u && secondsToMinutes(out.tteSec) == 21u);
    CHECK(out.ttfSec == kUnknownTime);
    state.observe(-3000, 26, 56, false);
    state.observe(-3000, 51, 81, false);
    CHECK(!state.expire(60));
    CHECK(state.expire(61));
    CHECK(state.full.seconds == 100u);
    CHECK(computeEstimate(in, state).tteSec == 7200u);
    CHECK(state.expire(66));
    CHECK(state.full.seconds == kUnknownTime);

    // Unknown and zero replies invalidate a previously good firmware value.
    for (uint32_t invalid : {0u, kUnknownTime}) {
        state.empty.update(123u, 130);
        state.empty.update(invalid, 131);
        CHECK(computeEstimate(in, state).tteSec == 7200u);
    }

    // A fresh sample after a long gap must start a new EMA with no old times.
    state.empty.update(123u, 130);
    state.observe(-1000, 81, 111, false);
    CHECK(state.current.avgMa == -1000 && state.current.samples == 1u);
    CHECK(computeEstimate(in, state).tteSec == 21600u);
    CHECK(state.expire(111));
    CHECK(!state.expire(112));
    CHECK(computeEstimate(in, state).tteSec == kUnknownTime);

    // A source transition clears both raw replies, even with unchanged sign.
    state.observe(-1000, 120, 150, false);
    state.empty.update(123u, 180);
    state.full.update(456u, 180);
    state.observe(-3000, 125, 155, true);
    CHECK(state.empty.seconds == kUnknownTime && state.full.seconds == kUnknownTime);
    CHECK(state.current.avgMa == -3000 && state.current.samples == 1u);
    in.external = true;
    in.charging = true;
    CHECK(computeEstimate(in, state).ttfSec == kUnknownTime);
    state.full.update(101u, 185);
    CHECK(computeEstimate(in, state).ttfSec == 101u);
}

int main()
{
    testDecodeRate();
    testEstimatorEmaAndJumps();
    testTimeEstimates();
    testTimeFreshness();
    if (gFailures) {
        std::fprintf(stderr, "%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("battery-policy: ok\n");
    return 0;
}
