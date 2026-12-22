// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The X1E 1.91 host firmware forces programmable receive thresholds.
// On affected controllers long SuperSpeed bulk IN completes just 3 KiB
// per 125 us. Use the hardware policy prior to host configuration.
// No change to device descriptors, transmit policy or USB4 ownership.
namespace usbRx
{
constexpr uint32_t oldRx = 0x04f30000u;
// DWC_usb31 asynchronous receive threshold selection. Change only
// PKTCNTSEL versus the original handoff. Preserve both numeric fields.
constexpr uint32_t newRx = oldRx & ~(1u << 26);
static_assert((oldRx ^ newRx) == 0x04000000u);
struct Trace {
    uint32_t state, snps, cmd, sts, p1, p2, pre, post, live, version, kind, guctl1, guctl2, cold, guard;
};
static Trace traces[2]{};
inline Trace *lookup(unsigned bus, uint64_t phys)
{
    if (bus == 2u && phys == 0x0a600000ULL)
        return &traces[0];
    if (bus == 3u && phys == 0x0a800000ULL)
        return &traces[1];
    return nullptr;
}
inline bool idle(uint32_t sc)
{
    // powered, RxDetect, neither attached nor enabled, no reset, change or fault
    return (sc & 0x80fe03ffu) == 0x2a0u;
}
// Cold host initialization only. Never stop or reset a controller for this.
// A cable can be present at hardware reset. Check the absence of an xHC
// configuration independently of the PHY link. No DMA address is followed
// or logged. Nonzero slot, ring or DCBAA state disqualifies this path.
template <class Read> unsigned unconfigured(Read read)
{
    if (read(0x58u) != 0u)
        return 1; // CONFIG
    if (read(0x34u) != 0u)
        return 2; // DNCTRL
    if (read(0x38u) != 0u || read(0x3cu) != 0u)
        return 3; // CRCR
    if (read(0x50u) != 0u || read(0x54u) != 0u)
        return 4; // DCBAAP
    return 0;
}
inline bool coldPair(uint32_t hs, uint32_t ss)
{
    // Observed Yoga 7x firmware handoff. Neither root port enabled. The HS
    // side is waiting for initial reset and SS is Inactive (no CCS).
    // Only observe the already latched CSC/PLC. Never clear or ACK them.
    return hs == 0x020206e1u && ss == 0x024002c0u;
}
template <class Read, class Write>
unsigned attempt(Trace &o, unsigned bus, uint64_t phys, unsigned sid, uint32_t cap, uint32_t hcs, Read read,
                 Write write, bool cold = false)
{
    o.cold = cold ? 1u : 0u;
    if (!lookup(bus, phys) || sid != (bus == 2u ? 0x1420u : 0x1460u))
        return 1;
    o.snps = read(0xc120u);
    if (o.snps != 0x33313130u || (cap & 0xffff00ffu) != 0x01100020u || (hcs & 0xff0000ffu) != 0x02000040u ||
        ((read(0xc110u) >> 12) & 3u) != 1u)
        return 2;
    o.version = read(0xc1a0u);
    o.kind = read(0xc1a4u);
    o.guctl1 = read(0xc11cu);
    o.guctl2 = read(0xc19cu);
    if (o.version == UINT32_MAX || o.kind == UINT32_MAX || o.guctl1 == UINT32_MAX || o.guctl2 == UINT32_MAX)
        return 9;
    o.cmd = read(0x20u);
    o.sts = read(0x24u);
    o.p1 = read(0x420u);
    o.p2 = read(0x430u);
    o.pre = read(0xc10cu);
    if (o.cmd != 0u || (o.sts != 1u && o.sts != 0x11u))
        return 3;
    {
        o.guard = unconfigured(read);
        if (o.guard != 0u)
            return 10;
        if (cold && (!coldPair(o.p1, o.p2) || o.sts != 0x11u))
            return 11;
        if (o.version != 0x3139312au || o.kind != 0x736f3033u || o.guctl1 != 0x81601808u || o.guctl2 != 0u)
            return 13;
        if (read(0xc1a0u) != o.version || read(0xc1a4u) != o.kind || read(0xc11cu) != o.guctl1 ||
            read(0xc19cu) != o.guctl2)
            return 14;
    }
    if (!cold && (!idle(o.p1) || !idle(o.p2)))
        return 4;
    if (o.pre != oldRx || read(0xc100u) != 0x2222000eu || read(0xc140u) != 0x4020400au ||
        read(0xc15cu) != 0x0da00d86u)
        return 5;
    if ((o.guard = unconfigured(read)) != 0u || read(0xc120u) != o.snps || read(0x00u) != cap ||
        read(0x04u) != hcs || ((read(0xc110u) >> 12) & 3u) != 1u || read(0xc100u) != 0x2222000eu ||
        read(0xc140u) != 0x4020400au || read(0xc15cu) != 0x0da00d86u)
        return 12;
    if (read(0xc10cu) != o.pre || read(0x420u) != o.p1 || read(0x430u) != o.p2 || read(0x20u) != o.cmd ||
        read(0x24u) != o.sts)
        return 6;
    write(0xc10cu, newRx);
    o.post = read(0xc10cu);
    if (o.post != newRx || read(0xc10cu) != newRx)
        return 7;
    return 8;
}
} // namespace usbRx
