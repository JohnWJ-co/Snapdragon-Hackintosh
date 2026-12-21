/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 独立实现。字段依据 research/2026-12-18-usb4-r0/protocol.md。
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace x1e_usb4 {

inline uint32_t crc32c(const uint8_t *bytes, size_t length)
{
    uint32_t sum = 0xffffffffu;
    for (size_t i = 0; i != length; ++i) {
        sum ^= bytes[i];
        for (unsigned bit = 0; bit != 8; ++bit)
            sum = (sum >> 1) ^ ((sum & 1u) ? 0x82f63b78u : 0u);
    }
    return ~sum;
}

inline uint32_t readBE(const uint8_t *p)
{
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

inline void writeBE(uint8_t *p, uint32_t word)
{
    for (unsigned i = 0; i != 4; ++i) p[i] = uint8_t(word >> (24 - i * 8));
}

inline bool validRoute(uint64_t route)
{
    if (route >> 56) return false;
    while (route) {
        const unsigned hop = route & 255;
        if (!hop || hop > 63) return false;
        route >>= 8;
    }
    return true;
}

enum class Space : uint8_t { Path, Adapter, Router, Counters };
struct ConfigRead {
    uint64_t route;
    uint16_t offset;
    uint8_t words, adapter, sequence;
    Space space;

    bool valid() const
    {
        return validRoute(route) && words && words <= 60 && offset + words <= 8192 &&
               adapter < 64 && sequence < 4 && uint8_t(space) < 4;
    }
    uint32_t attributes() const
    {
        return offset | uint32_t(words) << 13 | uint32_t(adapter) << 19 |
               uint32_t(space) << 25 | uint32_t(sequence) << 27;
    }
    bool encode(uint8_t (&frame)[16]) const
    {
        if (!valid()) return false;
        writeBE(frame, uint32_t(route >> 32));
        writeBE(frame + 4, uint32_t(route));
        writeBE(frame + 8, attributes());
        writeBE(frame + 12, crc32c(frame, 12));
        return true;
    }

    // 仅接受带 CRC 的完整 READ 响应，错误时保留调用方原缓冲。
    bool decode(uint8_t pdf, const uint8_t *frame, size_t length, uint32_t *out,
                size_t capacity, uint8_t &ingress) const
    {
        if (!valid() || pdf != 1 || !frame || !out || capacity < words ||
            length != 16u + 4u * words || crc32c(frame, length - 4) != readBE(frame + length - 4))
            return false;
        if (readBE(frame) != (0x80000000u | uint32_t(route >> 32)) ||
            readBE(frame + 4) != uint32_t(route)) return false;
        const uint32_t attr = readBE(frame + 8);
        const uint32_t variable = (space == Space::Router && adapter == 0) ? 63u << 19 : 0;
        if ((attr & ~variable) != attributes()) return false;
        ingress = (attr >> 19) & 63u;
        for (unsigned i = 0; i != words; ++i) out[i] = readBE(frame + 12 + 4 * i);
        return true;
    }
};

struct LaneStatus {
    uint8_t state, speed, width;
    explicit LaneStatus(uint32_t cs1) : state((cs1 >> 26) & 15), speed((cs1 >> 16) & 15),
                                        width((cs1 >> 20) & 63) {}
    unsigned symmetricGbps() const
    {
        if (state < 2 || state > 6 || (width != 1 && width != 2)) return 0;
        return width * (speed == 8 ? 10 : speed == 4 ? 20 : speed == 2 ? 40 : 0);
    }
};

} // namespace x1e_usb4
