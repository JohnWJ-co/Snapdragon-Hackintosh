// SPDX-License-Identifier: MIT
#include "Packing.hpp"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

using Bytes = std::vector<uint8_t>;

static void check(unsigned format, bool pack, size_t width, size_t height, size_t srcPad, size_t dstPad,
                  size_t offset, const Bytes &src, size_t dstOffset = 7) {
    using namespace photos_pixels;
    const auto srcStride = width * (pack ? 8 : bytes(format)) + srcPad;
    const auto dstStride = width * (pack ? bytes(format) : 8) + dstPad;
    const auto srcLength = height * srcStride - srcPad;
    const auto dstLength = height * dstStride - dstPad;
    assert(src.size() >= offset + srcLength);

    Bytes expected(dstOffset + dstLength + 32, 0xad), actual = expected;
    const auto run = [&](auto fn, Bytes &dst, size_t length) {
        return fn(format, pack, width, height, src.data() + offset, srcStride, srcLength, dst.data() + dstOffset,
                  dstStride, length);
    };
    assert(run(convert<false>, expected, dstLength));
    assert(run(convert<true>, actual, dstLength));
    assert(!run(convert<true>, actual, dstLength - 1));
    assert(actual == expected);
    assert(!convert<true>(format, pack, width, height, src.data() + offset, srcStride, srcLength - 1,
                          actual.data(), dstStride, dstLength));
    assert(!convert<true>(format, pack, width, height, actual.data(), srcStride, srcLength, actual.data(),
                          dstStride, dstLength));
}

static void checkLinearUpload() {
    // Each channel cycles through all 1024 codes. Vary the unused high bits
    // independently, and alternate row alignment with odd byte strides.
    const auto fill = [](size_t w, size_t h, size_t pad, size_t offset) {
        const size_t stride = w * 4 + pad;
        Bytes src(offset + h * stride - pad, 0xcc);
        for (size_t y = 0; y < h; ++y) {
            for (size_t x = 0; x < w; ++x) {
                const uint32_t b = (x + y * 17) & 1023u;
                const uint32_t g = (317u * b + 211u) & 1023u, r = 1023u - b;
                const uint32_t word = b | (g << 10) | (r << 20) | (uint32_t(y & 3) << 30);
                std::memcpy(src.data() + offset + y * stride + 4 * x, &word, sizeof word);
            }
        }
        return src;
    };
    for (size_t offset : {0, 1, 2}) {
        for (size_t tail = 0; tail < 8; ++tail) {
            const size_t w = 1024 + tail;
            const auto src = fill(w, 4, 3, offset);
            for (size_t dstOffset : {0, 1, 2})
                check(554, false, w, 4, 3, 5, offset, src, dstOffset);
        }
    }
    // Measured zero-plane Photos drawable, 9728 B source and 19200 B shadow rows.
    check(554, false, 2400, 1398, 128, 0, 0, fill(2400, 1398, 128, 0), 0);
    puts("PASS 554 unpack: all XR10 codes, row alignment, padding, tails and 2400x1398");
}

int main() {
    checkLinearUpload();
    std::vector<uint16_t> all(65536 * 4);
    for (unsigned i = 0; i < 65536; i++) {
        all[4 * i] = i;
        all[4 * i + 1] = 65535u - i;
        all[4 * i + 2] = (i * 317u + 217u) & 65535u;
        all[4 * i + 3] = i ^ 0x7fff;
    }
    Bytes src(all.size() * 2);
    std::memcpy(src.data(), all.data(), src.size());
    check(554, true, 65536, 1, 0, 0, 0, src);
    std::mt19937 rng(554);
    for (auto &value : src)
        value = rng();
    // Measured Photos drawable and padded neighbors with unaligned row tails.
    for (bool pack : {false, true}) {
        check(554, pack, 2400, 5, pack ? 0 : 128, pack ? 128 : 0, 0, src);
        check(554, pack, 2399, 5, 131, 123, 1, src);
    }
    for (unsigned f = 552; f <= 555; f++)
        for (bool pack : {false, true})
            for (unsigned w = 1; w <= 96; w++)
                for (unsigned offset : {0, 1, 2})
                    check(f, pack, w, 5, rng() % 21, rng() % 23, offset, src);
    puts("PASS scalar/vector equivalence for all FP16 bit patterns, strides, tails and overlap rejection");
}
