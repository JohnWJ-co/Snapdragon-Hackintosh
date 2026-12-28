/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 本机 Port 0 身份预检。只读 SMEM，DROM 仅在内存中组装。规格来源见
// research/2026-12-19-usb4-u1-live/mcu-notes.md。不要记录序号、UID 或 DROM。
#pragma once
#include "X1EUsb4Drom.h"
#include "../native-display/X1EAdspSurvey.h"

namespace x1e_usb4 {

// 只认全局分区的 uncached item 137。使用有界快照，不获取分配锁，不写共享区。
// 调用者必须在读屏障前后取得两次相同的结果。
template<class Read>
inline const char *readSocSerial(Read rd, uint32_t &serial)
{
    using namespace x1e_adsp_survey;
    serial = 0;
    constexpr uint32_t table = kSmemSize - 4096, global = 0xfffefffeu;
    const uint32_t entries = rd(table + 8);
    if (rd(table) != kTocMagic || rd(table + 4) != 1 || entries > (4096-kTocHeader)/kTocEntry)
        return "bad-table";
    uint32_t base = 0, size = 0;
    for (uint32_t i = 0; i < entries; ++i) {
        const uint32_t e = table + kTocHeader + i*kTocEntry;
        if (rd(e + 12) != global) continue;
        if (base) return "duplicate-global";
        base = rd(e);
        size = rd(e + 4);
        if (!base || (base & 7) || base >= table || size < kPartHeader || size > table-base)
            return "bad-range";
    }
    if (!base) return "no-global";
    if (rd(base) != kPartMagic || rd(base+4) != global || rd(base+8) != size)
        return "bad-global";
    const uint32_t end = rd(base+12), cached = rd(base+16);
    if (end < kPartHeader || end > cached || cached > size || (end & 3)) return "bad-limits";
    uint32_t value = 0;
    for (uint32_t pos = kPartHeader; pos < end; ) {
        if (end-pos < kItemHeader) return "short-entry";
        const uint32_t tag = rd(base+pos), n = rd(base+pos+4), pad = rd(base+pos+8);
        const uint32_t start = pos + kItemHeader + (pad >> 16), tail = pad & 0xffff;
        if ((tag & 0xffff) != kCanary || start > end || n > end-start || tail > n || ((start|n) & 3))
            return "bad-entry";
        pos = start + n;
        if ((tag >> 16) != 137) continue;
        if (value) return "duplicate-socinfo";
        if (n-tail < 100) return "short-socinfo";
        const uint32_t fmt = rd(base+start);
        if (fmt < 10 || fmt > 0xffff) return "bad-format";
        // The 83ED variants share a DT compatible string. Require the matching SMEM ID.
#if defined(X1E_USB4_83ED_X1P64_16G) && X1E_USB4_83ED_X1P64_16G == 1
        constexpr uint32_t expectedSoc = 615u;
#else
        constexpr uint32_t expectedSoc = 555u;
#endif
        if (rd(base+start+4) != expectedSoc) return "wrong-soc";
        value = rd(base+start+96);
        if (!value || value == 0xffffffffu) return "bad-serial";
    }
    if (!value) return "no-socinfo";
    if (rd(base+12) != end || rd(base+16) != cached) return "unstable-global";
    serial = value;
    return nullptr;
}

struct LocalDrom {
    uint8_t data[116];
};

// X1 参考拓扑。按记录语义编码，支持全三口 routerIdx (0/1/2)。
inline bool composePort(uint32_t serial, uint8_t routerIdx, LocalDrom &out)
{
    out = {};
    if (!serial || serial == 0xffffffffu || routerIdx > 2u) return false;
    constexpr uint16_t vid = 0x05c6;
    const uint64_t uid = (uint64_t(vid) << 48) | (uint64_t(serial) << 4) | uint64_t(routerIdx & 0xFu);
    LocalDrom candidate{};
    uint8_t *b = candidate.data;
    auto put = [b](size_t at, uint64_t val, unsigned bytes) {
        for (unsigned i = 0; i < bytes; ++i) b[at+i] = uint8_t(val >> (8*i));
    };
    put(1, uid, 8);
    b[0] = dromUidCrc(b + 1);
    b[13] = 1;
    put(14, sizeof(candidate.data)-13, 2);
    put(16, 0x328, 2); // legacy vendor
    size_t pos = 22;
    auto record = [&](unsigned type, unsigned bytes, uint64_t fields = 0) {
        if (bytes < 2 || bytes > sizeof(candidate.data)-pos) return false;
        b[pos] = uint8_t(bytes);
        b[pos+1] = uint8_t(type);
        put(pos+2, fields, bytes > 10 ? 8 : bytes-2);
        pos += bytes;
        return true;
    };
    auto name = [&](unsigned type, const char *text, unsigned bytes) {
        if (!record(type, bytes+2)) return false;
        for (unsigned i = 0; i < bytes; ++i) b[pos-bytes+i] = uint8_t(text[i]);
        return true;
    };
    constexpr char vendor[] = "Qualcomm Technologies, Inc.", model[] = "Snapdragon 01A";
    if (!record(0x80 | 6, 5) || !record(0x80 | 7, 5) ||
        !name(1, vendor, sizeof(vendor)) || !name(2, model, sizeof(model)) ||
        !record(9, 15)) return false;
    const size_t product = pos-13;
    put(product, 0x0410, 2);
    put(product+2, vid, 2);
    put(product+4, 0x0938, 2);
    put(product+8, 0x2833, 2);
    // 双通道互指，适配器 4 和 TMU 首选适配器 6。
    if (!record(0x80 | 2, 8, (3u<<8) | 0x80) || !record(0x80 | 3, 8, (2u<<8) | 0x90) ||
        !record(0x80 | 4, 3) || !record(8, 3, 6) || pos != sizeof(candidate.data)) return false;
    put(9, crc32c(b+13, pos-13), 4);
    DromIdentity check{};
    if (!parseDrom(b, pos, check) || !check.hasUid || check.uid != uid) return false;
    out = candidate;
    return true;
}

inline bool composePort0(uint32_t serial, LocalDrom &out)
{
    return composePort(serial, 0u, out);
}

template<class Read, class Fence>
inline const char *inspectIdentity(Read rd, Fence fence)
{
    uint32_t first, second;
    if (const char *error = readSocSerial(rd, first)) return error;
    fence();
    if (const char *error = readSocSerial(rd, second)) return error;
    if (first != second) return "unstable-serial";
    LocalDrom drom{};
    return composePort0(first, drom) ? "local-roundtrip" : "invalid-drom";
}

} // namespace x1e_usb4
