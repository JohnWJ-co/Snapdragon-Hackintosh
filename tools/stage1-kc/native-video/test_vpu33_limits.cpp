// SPDX-License-Identifier: MIT
#include "daemon/X1EVpu33Limits.h"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <limits>

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

int main() {
    using namespace x1e_video;

    // Codec classification
    CHECK(isVpu33Codec(kCodecHevc));
    CHECK(isVpu33Codec(kCodecAvc));
    CHECK(!isVpu33Codec(0x6170636eu)); // 'apcn' (ProRes)
    CHECK(!isVpu33Codec(0x76703039u)); // 'vp09'
    CHECK(!isVpu33Codec(0u));

    // Exact VPU33 bounds: 128..4096 x 128..2176, even dimensions
    CHECK(isVpu33HwSizeOk(128, 128));
    CHECK(isVpu33HwSizeOk(1920, 1080));
    CHECK(isVpu33HwSizeOk(3840, 2160));
    CHECK(isVpu33HwSizeOk(4096, 2176));

    // Undersize or odd: !hwSizeOk, but NOT oversize (allowed to SW fallback)
    CHECK(!isVpu33HwSizeOk(0, 0));
    CHECK(!isVpu33HwSizeOk(126, 128));
    CHECK(!isVpu33HwSizeOk(128, 126));
    CHECK(!isVpu33HwSizeOk(129, 128));
    CHECK(!isVpu33HwSizeOk(128, 129));
    CHECK(!exceedsVpu33MaxSize(0, 0));
    CHECK(!exceedsVpu33MaxSize(126, 128));
    CHECK(!exceedsVpu33MaxSize(129, 129));
    CHECK(!exceedsVpu33MaxSize(4096, 2176));

    // Oversize bounds (including common macOS VT capability probes)
    CHECK(exceedsVpu33MaxSize(4097, 2176));
    CHECK(exceedsVpu33MaxSize(4096, 2177));
    CHECK(exceedsVpu33MaxSize(2560, 2560));
    CHECK(exceedsVpu33MaxSize(3840, 3840));
    CHECK(exceedsVpu33MaxSize(7680, 4320));
    CHECK(exceedsVpu33MaxSize(std::numeric_limits<uint32_t>::max(), 1080));
    CHECK(!isVpu33HwSizeOk(4097, 2176));
    CHECK(!isVpu33HwSizeOk(4096, 2177));
    CHECK(!isVpu33HwSizeOk(3840, 3840));

    // shouldFastFailOversize policy:
    // - tileMode == 0 (SW-only mode): NEVER fast-fail
    CHECK(!shouldFastFailOversize(0, kCodecHevc, 3840, 3840));
    CHECK(!shouldFastFailOversize(0, kCodecAvc, 4098, 2176));

    // - tileMode != 0 + HEVC/AVC + oversize: fast-fail
    for (int mode : {1, 2, 5, 6, 7}) {
        CHECK(shouldFastFailOversize(mode, kCodecHevc, 4097, 2176));
        CHECK(shouldFastFailOversize(mode, kCodecHevc, 4096, 2177));
        CHECK(shouldFastFailOversize(mode, kCodecHevc, 2560, 2560));
        CHECK(shouldFastFailOversize(mode, kCodecHevc, 3840, 3840));
        CHECK(shouldFastFailOversize(mode, kCodecAvc, 4098, 2176));
        CHECK(shouldFastFailOversize(mode, kCodecAvc, 3840, 2178));

        // Within limits or undersize: do NOT fast-fail
        CHECK(!shouldFastFailOversize(mode, kCodecHevc, 4096, 2176));
        CHECK(!shouldFastFailOversize(mode, kCodecHevc, 3840, 2160));
        CHECK(!shouldFastFailOversize(mode, kCodecHevc, 64, 64));
        CHECK(!shouldFastFailOversize(mode, kCodecAvc, 1920, 1080));
        CHECK(!shouldFastFailOversize(mode, kCodecAvc, 129, 129));

        // Non-VPU33 codecs: do NOT fast-fail
        CHECK(!shouldFastFailOversize(mode, 0x6170636eu, 4098, 2178));
    }

    std::puts("PASS VPU33 oversize limits and fast-fail policy");
    return 0;
}
