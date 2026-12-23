// SPDX-License-Identifier: MIT
// Host ASan/UBSan tests for X1EBacklight OLED floor clamping and Q16.16 conversions.
#define X1E_BACKLIGHT_HOST_TEST 1
#include "X1EBacklight.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <initializer_list>

using namespace x1e_bl;

static int gFailures = 0;
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        ++gFailures; \
    } \
} while (0)

static uint64_t doubleToBits(double v)
{
    uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

static void testActiveFloorClamp()
{
    const uint32_t maxNits = kMaxNitsDefault;
    const uint32_t maxRaw = 2047u;
    const uint32_t floorRaw = kRawFloor;
    uint64_t minQ16 = static_cast<uint64_t>(kMinNitsDefault) << 16;
    uint64_t floorQ16 = levelToNitsQ16(floorRaw, maxNits, maxRaw);
    if (floorQ16 > minQ16) minQ16 = floorQ16;
    const uint64_t maxQ16 = static_cast<uint64_t>(maxNits) << 16;

    // While display is powered on, 0 nits (e.g. from swap_submit, IOMFB, or brightness-nits)
    // must clamp to minQ16 / floorRaw instead of writing raw=0.
    CHECK(clampActiveNitsQ16(0ULL, minQ16, false) == minQ16);
    CHECK(resolveRequestLevel(0ULL, minQ16, maxNits, floorRaw, maxRaw, false) == floorRaw);
    CHECK(resolveRequestLevel(1ULL, minQ16, maxNits, floorRaw, maxRaw, false) == floorRaw);
    CHECK(resolveRequestLevel(minQ16 - 1ULL, minQ16, maxNits, floorRaw, maxRaw, false) == floorRaw);
    CHECK(resolveRequestLevel(minQ16, minQ16, maxNits, floorRaw, maxRaw, false) == floorRaw);

    // Mid and upper brightness values remain accurate.
    CHECK(resolveRequestLevel(140ULL << 16, minQ16, maxNits, floorRaw, maxRaw, false) == 573u);
    CHECK(resolveRequestLevel(maxQ16, minQ16, maxNits, floorRaw, maxRaw, false) == maxRaw);
    CHECK(resolveRequestLevel(maxQ16 + (100ULL << 16), minQ16, maxNits, floorRaw, maxRaw, false) == maxRaw);

    // While display is off, 0 nits stays 0 so requestNits does not clobber saved wake level.
    CHECK(clampActiveNitsQ16(0ULL, minQ16, true) == 0ULL);
    CHECK(resolveRequestLevel(0ULL, minQ16, maxNits, floorRaw, maxRaw, true) == 0u);
    CHECK(resolveRequestLevel(100ULL << 16, minQ16, maxNits, floorRaw, maxRaw, true) == 409u);

    // Pure nitsQ16ToLevel keeps its 0 -> 0 contract for display-off math.
    CHECK(nitsQ16ToLevel(0ULL, maxNits, floorRaw, maxRaw) == 0u);

    // Slider minimum also maps to minQ16 (consistent with active floor).
    CHECK(sliderToNitsQ16(0ULL, minQ16, maxQ16) == minQ16);
    CHECK(sliderToNitsQ16(kSliderMax, minQ16, maxQ16) == maxQ16);
    CHECK(nitsQ16ToSlider(levelToNitsQ16(floorRaw, maxNits, maxRaw), minQ16, maxQ16) == 0u);

    // Sweep common panel resolutions: active requests must always stay in [floor, maxRaw].
    const uint32_t maxRaws[] = { 255u, 1023u, 2047u, 4095u };
    for (uint32_t mr : maxRaws) {
        const uint32_t fl = (kRawFloor < mr) ? kRawFloor : 1u;
        uint64_t mq = static_cast<uint64_t>(kMinNitsDefault) << 16;
        uint64_t fq = levelToNitsQ16(fl, maxNits, mr);
        if (fq > mq) mq = fq;
        for (uint64_t nq : { 0ULL, 1ULL, mq / 2ULL, mq, 50ULL << 16, 250ULL << 16, maxQ16, maxQ16 * 2ULL }) {
            uint32_t lvl = resolveRequestLevel(nq, mq, maxNits, fl, mr, false);
            CHECK(lvl >= fl && lvl <= mr);
        }
    }
}

static void testDoubleBitsToQ16()
{
    const uint64_t maxQ16 = static_cast<uint64_t>(kMaxNitsDefault) << 16;
    uint64_t q16 = 123u;

    CHECK(doubleBitsToQ16(doubleToBits(0.0), maxQ16, &q16) == 0 && q16 == 0ULL);
    CHECK(doubleBitsToQ16(doubleToBits(-0.0), maxQ16, &q16) == 0 && q16 == 0ULL);
    CHECK(doubleBitsToQ16(doubleToBits(5.0), maxQ16, &q16) == 0 && q16 == (5ULL << 16));
    CHECK(doubleBitsToQ16(doubleToBits(500.0), maxQ16, &q16) == 0 && q16 == maxQ16);
    CHECK(doubleBitsToQ16(doubleToBits(1000.0), maxQ16, &q16) == 0 && q16 == maxQ16);
    CHECK(doubleBitsToQ16(doubleToBits(1e-320), maxQ16, &q16) == 0 && q16 == 0ULL);
    CHECK(doubleBitsToQ16(doubleToBits(-1.0), maxQ16, &q16) == -1);
    CHECK(doubleBitsToQ16(0x7FF8000000000000ULL, maxQ16, &q16) == -1); // NaN
    CHECK(doubleBitsToQ16(0x7FF0000000000000ULL, maxQ16, &q16) == -1); // +Inf
    CHECK(doubleBitsToQ16(0xFFF0000000000000ULL, maxQ16, &q16) == -1); // -Inf
}

int main()
{
    testActiveFloorClamp();
    testDoubleBitsToQ16();
    if (gFailures != 0) {
        std::fprintf(stderr, "test_backlight: %d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("test_backlight: PASS\n");
    return 0;
}
