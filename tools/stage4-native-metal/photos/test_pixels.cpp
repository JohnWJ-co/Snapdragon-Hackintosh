// SPDX-License-Identifier: MIT
#include "Packing.hpp"
#include <cassert>
#include <cstdio>
#include <random>
#include <vector>

using Bytes = std::vector<uint8_t>;

static void check(unsigned format, bool pack, size_t width, size_t height, size_t srcPad, size_t dstPad,
                  size_t offset, const Bytes &src) {
    using namespace photos_pixels;
    const auto srcStride = width * (pack ? 8 : bytes(format)) + srcPad;
    const auto dstStride = width * (pack ? bytes(format) : 8) + dstPad;
    const auto srcLength = height * srcStride - srcPad;
    const auto dstLength = height * dstStride - dstPad;
    assert(src.size() >= offset + srcLength);

    Bytes expected(dstLength + 32, 0xad), actual = expected;
    const auto run = [&](auto fn, Bytes &dst, size_t length) {
        return fn(format, pack, width, height, src.data() + offset, srcStride, srcLength, dst.data() + 7,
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

int main() {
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
    for (unsigned f = 552; f <= 555; f++)
        for (bool pack : {false, true})
            for (unsigned w = 1; w <= 96; w++)
                for (unsigned offset : {0, 1, 2})
                    check(f, pack, w, 5, rng() % 21, rng() % 23, offset, src);
    puts("PASS scalar/vector equivalence for all FP16 bit patterns, strides, tails and overlap rejection");
}
