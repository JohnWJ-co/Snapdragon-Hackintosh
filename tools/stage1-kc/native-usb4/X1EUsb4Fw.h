/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// 本机固件只读核验。规格见 2026-12-15-usb4-u0/uc-firmware-and-win11.md。
#pragma once
#include <stdint.h>
#include <stddef.h>
#if !defined(KERNEL)
#include <string.h>
#endif

namespace x1e_usb4 {

enum class FirmwareStatus { Missing, BadAddon, BadImage, BadDigest, Verified };

inline const char *firmwareStatusName(FirmwareStatus s)
{
    switch (s) {
        case FirmwareStatus::Missing: return "missing";
        case FirmwareStatus::BadAddon: return "invalid-addon";
        case FirmwareStatus::BadImage: return "invalid-records";
        case FirmwareStatus::BadDigest: return "invalid-sha256";
        case FirmwareStatus::Verified: return "verified";
    }
    return "unknown";
}

inline uint32_t fwWord(const uint8_t *p)
{
    return p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

inline uint64_t fwLong(const uint8_t *p)
{
    return fwWord(p) | uint64_t(fwWord(p + 4)) << 32;
}

// 只验证，返回值不含指针。不能用此状态代替之后写入前对实际源缓冲的复核。
template<class Hash>
FirmwareStatus verifyFirmware(const uint8_t *image, size_t size, Hash sha256)
{
    if (!image || size != 40816 || fwWord(image) != 0 || fwWord(image+4) != 7840 ||
        fwWord(image+31368) != 0x8000 || fwWord(image+31372) != 2360)
        return FirmwareStatus::BadImage;
    static constexpr uint8_t expected[32] = {
        0xcd,0x4f,0x59,0x29,0xb5,0x1f,0x2d,0xbb,0x0b,0x58,0x36,0x93,0xff,0x8d,0x02,0x45,
        0x21,0xc8,0x7f,0x0d,0x2e,0x45,0xc7,0xad,0xc1,0x42,0xfe,0xd9,0x76,0x65,0x0b,0x99
    };
    uint8_t digest[32] = {};
    sha256(image, size, digest);
    return memcmp(expected, digest, sizeof(expected)) == 0 ? FirmwareStatus::Verified : FirmwareStatus::BadDigest;
}

template<class Hash>
FirmwareStatus checkFirmwareAddon(const uint8_t *p, size_t n, Hash sha256)
{
    if (!p || n < 24 || n > (64u << 20) || memcmp(p, "NGPUADD2X1EW", 12) || fwLong(p+16) != n)
        return FirmwareStatus::BadAddon;
    const uint32_t count = fwWord(p+12);
    if (count > 16 || 24 + 64*count > n) return FirmwareStatus::BadAddon;
    static constexpr char name[48] = "x1e-usb4-uc.bin";
    size_t end = 24 + 64*count;
    const uint8_t *found = nullptr;
    size_t length = 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *entry = p + 24 + i*64;
        const uint64_t start = fwLong(entry+48), size = fwLong(entry+56);
        if (start < end || (start & 4095) || start > n || !size || size > n-start || entry[47])
            return FirmwareStatus::BadAddon;
        end = start + size;
        if (!memcmp(entry, name, sizeof(name))) {
            if (found) return FirmwareStatus::BadAddon;
            found = p + start;
            length = size;
        }
    }
    return found ? verifyFirmware(found, length, sha256) : FirmwareStatus::Missing;
}

} // namespace x1e_usb4
