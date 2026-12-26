/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// Drives a GPIO of the SoC (TLMM) or of a power management chip (over the SPMI arbiter v7) that the firmware has already set up as an
// output. Anything else is refused. Taken from the deep sleep work of iicto in pull request #29, where it switches the OLED panel.
#pragma once
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>

namespace x1e_gpio {

static constexpr uint64_t kSpmiCore = 0x0c400000ull, kSpmiConfig = 0x0c42d000ull, kSpmiObserver = 0x0c440000ull, kSpmiChannels = 0x0c500000ull;

static int tlmmDrive(uint64_t phys, bool high, uint32_t *after = nullptr)
{
    IODeviceMemory *m = IODeviceMemory::withRange(phys, 0x1000ULL);
    if (!m) return ENOMEM;
    IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!mm) return ENOMEM;
    volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
    const uint32_t cfg = reg[0];
    // Only a pin that is a plain GPIO (FUNC_SEL = 0) with its output on.
    if ((cfg & (0xFu << 2)) != 0u || (cfg & (1u << 9)) == 0u) {
        mm->release();
        return EPERM;
    }
    const uint32_t io = reg[1];
    reg[1] = high ? (io | (1u << 1)) : (io & ~(1u << 1));
    __asm__ volatile("dsb sy" ::: "memory");
    if (after) *after = reg[1];
    mm->release();
    return 0;
}

struct PmicGpio {
    int32_t apid;
    uint32_t owner;
    uint8_t type, subtype, mode, output;
};

static bool spmiWaitDone(volatile uint32_t *statusReg, uint32_t maxSpins)
{
    for (uint32_t i = 0u; i < maxSpins; ++i) {
        const uint32_t st = statusReg[0];
        if (st & 1u)
            return (st & 0xEu) == 0u;
    }
    return false;
}

static bool spmiFindApid(uint32_t ppid, int32_t *apidOut, uint32_t *ownerOut)
{
    if (apidOut) *apidOut = -1;
    if (ownerOut) *ownerOut = 0xFFu;
    IODeviceMemory *mCore = IODeviceMemory::withRange(kSpmiCore, 0x3000ULL);
    IODeviceMemory *mCnfg = IODeviceMemory::withRange(kSpmiConfig, 0x4000ULL);
    if (!mCore || !mCnfg) {
        if (mCore) mCore->release();
        if (mCnfg) mCnfg->release();
        return false;
    }
    IOMemoryMap *mmCore = mCore->map(kIOMapAnywhere | kIOMapInhibitCache);
    IOMemoryMap *mmCnfg = mCnfg->map(kIOMapAnywhere | kIOMapInhibitCache);
    mCore->release();
    mCnfg->release();
    if (!mmCore || !mmCnfg) {
        if (mmCore) mmCore->release();
        if (mmCnfg) mmCnfg->release();
        return false;
    }
    volatile uint32_t *core = reinterpret_cast<volatile uint32_t *>(mmCore->getVirtualAddress());
    volatile uint32_t *cnfg = reinterpret_cast<volatile uint32_t *>(mmCnfg->getVirtualAddress());
    const uint32_t ver = core[0];
    const uint32_t cnt = core[1] & 0x7FFu;
    int32_t found = -1;
    uint32_t bestOwner = 8u;
    if ((ver >> 28) == 7u && cnt != 0u && cnt <= 1024u) {
        for (uint32_t i = 0u; i < cnt; ++i) {
            const uint32_t map = core[(0x2000u >> 2) + i];
            if (map == 0u || ((map >> 8) & 0xFFFu) != ppid)
                continue;
            const uint32_t owner = cnfg[i] & 7u;
            if (found < 0 || (owner == 0u && bestOwner != 0u)) {
                found = static_cast<int32_t>(i);
                bestOwner = owner;
            }
        }
    }
    mmCnfg->release();
    mmCore->release();
    if (found < 0)
        return false;
    if (apidOut) *apidOut = found;
    if (ownerOut) *ownerOut = bestOwner;
    return true;
}

static int spmiRead(int32_t apid, uint8_t reg, uint8_t *valOut)
{
    if (apid < 0 || apid >= 1024 || !valOut) return EINVAL;
    const uint64_t chPhys = kSpmiObserver + 0x20ULL * static_cast<uint64_t>(apid);
    const uint64_t pagePhys = chPhys & ~0xFFFULL;
    const uint32_t pageOff = static_cast<uint32_t>(chPhys & 0xFFFULL);
    IODeviceMemory *m = IODeviceMemory::withRange(pagePhys, 0x1000ULL);
    if (!m) return ENOMEM;
    IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!mm) return ENOMEM;
    volatile uint32_t *ch = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress() + pageOff);
    (void)spmiWaitDone(&ch[2], 2000u);
    // Extended long read, one byte.
    ch[0] = (1u << 27) | (static_cast<uint32_t>(reg) << 4);
    __asm__ volatile("dsb sy" ::: "memory");
    const bool ok = spmiWaitDone(&ch[2], 50000u);
    if (ok)
        *valOut = static_cast<uint8_t>(ch[6] & 0xFFu);
    mm->release();
    return ok ? 0 : EIO;
}

static int spmiWrite(int32_t apid, uint8_t reg, uint8_t val)
{
    if (apid < 0 || apid >= 1024) return EINVAL;
    const uint64_t chPhys = kSpmiChannels + 0x1000ULL * static_cast<uint64_t>(apid);
    IODeviceMemory *m = IODeviceMemory::withRange(chPhys, 0x1000ULL);
    if (!m) return ENOMEM;
    IOMemoryMap *mm = m->map(kIOMapAnywhere | kIOMapInhibitCache);
    m->release();
    if (!mm) return ENOMEM;
    volatile uint32_t *ch = reinterpret_cast<volatile uint32_t *>(mm->getVirtualAddress());
    (void)spmiWaitDone(&ch[2], 2000u);
    ch[4] = static_cast<uint32_t>(val);
    __asm__ volatile("dsb sy" ::: "memory");
    // Extended long write, one byte.
    ch[0] = (static_cast<uint32_t>(reg) << 4);
    __asm__ volatile("dsb sy" ::: "memory");
    const bool ok = spmiWaitDone(&ch[2], 50000u);
    mm->release();
    return ok ? 0 : EIO;
}

static bool pmicProbe(uint32_t ppid, PmicGpio &info)
{
    memset(&info, 0, sizeof(info));
    info.apid = -1;
    info.owner = 0xFFu;
    if (!spmiFindApid(ppid, &info.apid, &info.owner))
        return false;
    if (spmiRead(info.apid, 0x04u, &info.type) != 0 ||
        spmiRead(info.apid, 0x05u, &info.subtype) != 0 ||
        spmiRead(info.apid, 0x40u, &info.mode) != 0 ||
        spmiRead(info.apid, 0x44u, &info.output) != 0) {
        return false;
    }
    return true;
}

static int pmicDrive(uint32_t ppid, bool high)
{
    PmicGpio info{};
    if (!pmicProbe(ppid, info))
        return ENODEV;
    // Only a GPIO that belongs to the application processor and is a digital output.
    if (info.owner != 0u ||
        info.type != 0x10u ||
        info.subtype < 0x10u || info.subtype > 0x15u ||
        (info.mode & 0x3u) != 1u) {
        return EPERM;
    }
    const uint8_t next = high ? static_cast<uint8_t>(info.output | 0x80u)
                              : static_cast<uint8_t>(info.output & ~0x80u);
    const int rc = spmiWrite(info.apid, 0x44u, next);
    if (rc != 0)
        return rc;
    uint8_t rb = 0u;
    if (spmiRead(info.apid, 0x44u, &rb) != 0 || ((rb & 0x80u) != (next & 0x80u)))
        return EIO;
    return 0;
}

} // namespace x1e_gpio
