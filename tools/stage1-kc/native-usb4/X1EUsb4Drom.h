/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// DROM 只读解析，格式与真机校验依据见 research/2026-12-18-usb4-r0/protocol.md。
#pragma once
#include <string.h>
#include "X1EUsb4Ctl.h"

namespace x1e_usb4 {

struct DromIdentity {
    uint64_t uid = 0;
    uint8_t version = 0;
    bool hasUid = false;
    bool hasProductDesc = false;
    uint8_t eepromRev = 0;
    uint8_t romVer = 0;
    uint8_t modelRev = 0;
    uint8_t productDesc[16] = {};
    // 仅保留完整可打印的 ASCII 名称，不解析未知编码，也不据此授权设备。
    char vendor[128] = {}, model[128] = {};
};

inline uint8_t dromUidCrc(const uint8_t *uid)
{
    uint8_t check = 0xff;
    for (unsigned i = 0; i != 8; ++i) {
        check ^= uid[i];
        for (unsigned k = 0; k != 8; ++k)
            check = uint8_t((check << 1) ^ ((check & 128) ? 7 : 0));
    }
    return check;
}

inline bool parseDrom(const uint8_t *data, size_t size, DromIdentity &out)
{
    out = {};
    if (!data || size < 16) return false;
    const size_t end = 13 + data[14] + ((data[15] & 15u) << 8);
    if (end < 16 || end > size || (size != end && size != ((end + 3u) & ~3u))) return false;
    // 仅校验 CRC32C 覆盖的 [13, end)；4B 对齐尾部填充字节（如 ASM2464PD 86->88B）允许非零
    const uint32_t stored = uint32_t(data[12]) << 24 | uint32_t(data[11]) << 16 |
                            uint32_t(data[10]) << 8 | data[9];
    if (stored != crc32c(data + 13, end - 13)) return false;
    DromIdentity result{};
    result.version = data[13];
    if (result.version != 1 && result.version != 3) return false;
    size_t pos = 16;
    if (result.version == 1) {
        if (end < 22) return false;
        if (dromUidCrc(data + 1) != data[0]) return false;
        for (unsigned i = 0; i != 8; ++i) result.uid |= uint64_t(data[1+i]) << (8*i);
        result.hasUid = true;
        pos = 22;
    }
    unsigned seen = 0;
    while (pos < end) {
        const size_t n = data[pos];
        if (n < 2 || n > end - pos) return false;
        const unsigned type = data[pos + 1];
        if (type == 1 || type == 2) {
            if (seen & type) return false;
            seen |= type;
            char *name = type == 1 ? result.vendor : result.model;
            size_t len = n - 2;
            const uint8_t *text = data + pos + 2;
            if (len && !text[len-1]) --len;
            bool printable = len < sizeof(result.model);
            for (size_t i = 0; i < len; ++i)
                if (text[i] < 32 || text[i] > 126) printable = false;
            if (printable) for (size_t i = 0; i < len; ++i) name[i] = char(text[i]);
        } else if (type == 0x09 && n >= 15) {
            // Product Descriptor: [pos+8]=EEPROM rev (0x29), [pos+9]=ROM ver (0x4b), [pos+14]=Model rev (0x5a)
            memset(result.productDesc, 0xAA, sizeof(result.productDesc));
            const size_t pdLen = (n - 2 < sizeof(result.productDesc)) ? (n - 2) : sizeof(result.productDesc);
            memcpy(result.productDesc, data + pos + 2, pdLen);
            result.eepromRev = data[pos + 8];
            result.romVer = data[pos + 9];
            result.modelRev = data[pos + 14];
            result.hasProductDesc = true;
        }
        pos += n;
    }
    out = result;
    return true;
}

} // namespace x1e_usb4
