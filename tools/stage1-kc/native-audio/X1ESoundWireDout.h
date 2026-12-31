#pragma once
#include <stdint.h>

namespace x1e_audio {

struct SoundWireMismatch {
    uint32_t master = 0;
    uint32_t offset = 0;
    uint32_t expected = 0;
    uint32_t actual = 0;
};

struct SoundWireDout {
    static constexpr uint32_t kBanks = 4;
    static constexpr uint32_t kFields = 4;
    uint32_t saved[kBanks][kFields] = {};

    static constexpr uint32_t address(uint32_t bank, uint32_t field)
    {
        return (bank < 2 ? 0x1124u : 0x1424u) + (bank % 2) * 0x40u +
               (field == 0 ? 0u : field == 1 ? 4u : field == 2 ? 16u : 20u);
    }

    static constexpr uint32_t control(uint32_t bank)
    {
        const uint32_t offset = bank < 2 ? 1u : 2u;
        return (1u << 24) | (0xffu << 16) | (offset << 8) | 7u;
    }

    template <typename Read>
    void snapshot(Read read)
    {
        for (uint32_t bank = 0; bank < kBanks; ++bank)
            for (uint32_t field = 0; field < kFields; ++field)
                saved[bank][field] = read(address(bank, field));
    }

    template <typename Read, typename Write>
    bool program(bool restore, Read read, Write write, SoundWireMismatch &failure, uint32_t master) const
    {
        bool ok = true;
        for (uint32_t bank = 0; bank < kBanks; ++bank) {
            const uint32_t oldControl = (bank < 2 ? 0xff010007u : 0xff020007u);
            const uint32_t lane = saved[bank][0] == oldControl && saved[bank][1] == 1u ? 0u : saved[bank][1];
            const uint32_t desired[kFields] = { control(bank), lane, saved[bank][2], 0u };
            const uint32_t *values = restore ? saved[bank] : desired;
            const uint32_t port = address(bank, 0);
            write(port, read(port) & 0x00ffffffu);
            write(address(bank, 1), values[1]);
            write(address(bank, 3), values[3]);
            write(port, values[0]);
            for (uint32_t field = 0; field < kFields; ++field) {
                const uint32_t offset = address(bank, field);
                const uint32_t actual = read(offset);
                if (actual != values[field]) {
                    if (!failure.offset)
                        failure = {master, offset, values[field], actual};
                    ok = false;
                }
            }
            if (!ok && !restore)
                return false;
        }
        return ok;
    }
};

struct SoundWireTrial {
    SoundWireDout ports[2];
    SoundWireMismatch failure;

    template <typename Read, typename Write>
    bool program(bool restore, Read read, Write write)
    {
        if (!restore) {
            failure = {};
            for (uint32_t master = 0; master < 2; ++master)
                ports[master].snapshot([&](uint32_t offset) { return read(master, offset); });
        }
        bool ok = true;
        for (uint32_t master = 0; master < 2; ++master) {
            if (!ports[master].program(restore,
                [&](uint32_t offset) { return read(master, offset); },
                [&](uint32_t offset, uint32_t value) { write(master, offset, value); }, failure, master)) {
                ok = false;
                if (!restore)
                    break;
            }
        }
        return ok;
    }
};


// Yoga Slim 7x SoundWire slave binding: match unique_id low nibble (0=Woofer, 1=Tweeter
// per x1e80100-lenovo-yoga-slim7x.dts) rather than assuming enumeration order dev1=Woofer.
static constexpr bool soundWireSlaveIsWoofer(uint64_t devId1, uint64_t devId2, uint8_t dev)
{
    const bool hasDistinctUid = ((devId1 & 0xFu) != (devId2 & 0xFu));
    const uint64_t devId = (dev == 1u) ? devId1 : devId2;
    return hasDistinctUid ? ((devId & 0xFu) == 0u) : (dev == 1u);
}

static constexpr uint8_t soundWireSlaveDpOffset(bool isWoofer, uint8_t dp)
{
    switch (dp) {
    case 1u: return isWoofer ? 0x01u : 0x02u; // DP1 DAC
    case 2u: return isWoofer ? 0x03u : 0x04u; // DP2 COMP
    case 3u: return isWoofer ? 0x05u : 0x15u; // DP3 BOOST
    default: return 0x00u;                    // DP4 PBR
    }
}

}
