/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "X1EUsb4Identity.h"

namespace {

using namespace x1e_adsp_survey;

uint32_t words[kSmemSize / 4u];
uint32_t itemOffset;

uint32_t &word(uint32_t offset)
{
    assert((offset & 3u) == 0u && offset + 4u <= kSmemSize);
    return words[offset / 4u];
}

void resetSmem(uint32_t socId, uint32_t serial)
{
    memset(words, 0, sizeof(words));
    constexpr uint32_t table = kSmemSize - 4096u;
    constexpr uint32_t base = 4096u;
    const uint32_t entry = table + kTocHeader;
    const uint32_t part = base + kPartHeader;
    itemOffset = part + kItemHeader;

    word(table) = kTocMagic;
    word(table + 4u) = 1u;
    word(table + 8u) = 1u;
    word(entry) = base;
    word(entry + 4u) = 4096u;
    word(entry + 12u) = 0xfffefffeu;

    word(base) = kPartMagic;
    word(base + 4u) = 0xfffefffeu;
    word(base + 8u) = 4096u;
    word(base + 12u) = itemOffset + 104u - base;
    word(base + 16u) = 4096u;

    word(part) = uint32_t(kCanary) | (137u << 16);
    word(part + 4u) = 104u;
    word(itemOffset) = 12u;
    word(itemOffset + 4u) = socId;
    word(itemOffset + 96u) = serial;
}

uint32_t readWord(uint32_t offset)
{
    return word(offset);
}

void expectError(const char *expected)
{
    uint32_t serial = 0xdeadbeefu;
    const char *error = x1e_usb4::readSocSerial(readWord, serial);
    assert(error && strcmp(error, expected) == 0);
    assert(serial == 0u);
}

void testProfile(uint32_t soc, uint32_t other)
{
    resetSmem(soc, 42u);
    uint32_t serial = 0;
    assert(x1e_usb4::readSocSerial(readWord, serial) == nullptr && serial == 42u);
    unsigned fences = 0;
    auto result = x1e_usb4::inspectIdentity(readWord, [&] { ++fences; });
    assert(strcmp(result, "local-roundtrip") == 0 && fences == 1);
    for (uint8_t port = 0; port < 3; ++port) {
        x1e_usb4::LocalDrom drom{};
        assert(x1e_usb4::composePort(serial, port, drom));
    }

    result = x1e_usb4::inspectIdentity(readWord, [&] { word(itemOffset+4) = other; });
    assert(strcmp(result, "wrong-soc") == 0);
    resetSmem(soc, 42u);
    result = x1e_usb4::inspectIdentity(readWord, [&] { word(itemOffset+96)++; });
    assert(strcmp(result, "unstable-serial") == 0);

    const uint32_t invalid[] = {other, 0u, 616u, 0xffffffffu};
    for (uint32_t id : invalid) {
        resetSmem(id, 42u);
        expectError("wrong-soc");
    }
    resetSmem(soc, 0u);
    expectError("bad-serial");
    word(itemOffset+96) = 0xffffffffu;
    expectError("bad-serial");
    resetSmem(soc, 42u);
    word(itemOffset) = 9u;
    expectError("bad-format");
    word(itemOffset) = 0x10000u;
    expectError("bad-format");
    word(itemOffset - kItemHeader + 8) = 5u;
    expectError("short-socinfo");
    word(itemOffset - kItemHeader) = 0u;
    expectError("bad-entry");
    resetSmem(soc, 42u);
    word(4096u + 12u) = 4100u;
    expectError("bad-limits");
    word(kSmemSize - 4096u) = 0u;
    expectError("bad-table");
}

} // namespace

int main()
{
#if defined(X1E_USB4_83ED_X1P64_16G) && X1E_USB4_83ED_X1P64_16G == 1
    testProfile(615u, 555u);
#else
    testProfile(555u, 615u);
#endif
    return 0;
}
