/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECdspSmmu.h: Clean-room APPS SMMU (0x15000000) Stage-1 Context Bank
 * manager for Qualcomm X1E80100 CDSP FastRPC compute-cb@1..8, 10..13.
 */
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "X1ECdspCore.h"
}

namespace x1e_cdsp_smmu {

static constexpr uint64_t kAppsSmmuPhys  = 0x15000000ULL;
static constexpr uint64_t kAppsSmmuBytes = 0x00100000ULL;
static constexpr uint32_t kIovaBase32    = 0x10000000u; // [256 MiB .. 3.5 GiB) per CB
static constexpr uint32_t kIovaSize32    = 0xC0000000u; // 3.0 GiB

struct ComputeCbSpec {
    uint32_t cbReg; // DT compute-cb@<reg>
    uint16_t sid;   // DT iommus = <0x3e sid 0x20>
    uint16_t mask;  // 0x20
};

static constexpr ComputeCbSpec kComputeCbs[12] = {
    {  1u, 0x0C01u, 0x0020u },
    {  2u, 0x0C02u, 0x0020u },
    {  3u, 0x0C03u, 0x0020u },
    {  4u, 0x0C04u, 0x0020u },
    {  5u, 0x0C05u, 0x0020u },
    {  6u, 0x0C06u, 0x0020u },
    {  7u, 0x0C07u, 0x0020u },
    {  8u, 0x0C08u, 0x0020u },
    { 10u, 0x0C0Cu, 0x0020u },
    { 11u, 0x0C0Du, 0x0020u },
    { 12u, 0x0C0Eu, 0x0020u },
    { 13u, 0x0C0Fu, 0x0020u },
};

static constexpr uint32_t kMaxPtPages = 1024u;

static inline void cleanDcache(const void *start, size_t len)
{
    if (!start || !len) return;
    const uintptr_t line = 64u;
    uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + len;
    for (; a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t mmioRd32(volatile uint32_t *base, uint32_t off)
{
    return base[off / 4u];
}

static inline void mmioWr32(volatile uint32_t *base, uint32_t off, uint32_t val)
{
    base[off / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

class CdspSmmuContext;
struct GlobalSmmuState {
    CdspSmmuContext *contexts[12]{};
    IOLock *lock = nullptr;
    uint32_t cbUsedMask = 0u; // bit i = kComputeCbs[i] in use
};

static GlobalSmmuState gSmmuGlobal{};

static inline void initGlobal()
{
    if (!gSmmuGlobal.lock)
        gSmmuGlobal.lock = IOLockAlloc();
}

class CdspSmmuContext {
public:
    bool active = false;
    uint32_t specIdx = 0xFFFFFFFFu;
    uint32_t cbReg = 0u;
    uint16_t sid = 0u;
    uint16_t sidMask = 0x20u;
    uint32_t bank = 0xFFFFFFFFu;
    uint32_t smrSlot = 0xFFFFFFFFu;
    uint32_t oldSmr = 0u;
    uint32_t oldS2cr = 0u;
    uint32_t cbOff = 0u;

    IOMemoryMap *smmuMap = nullptr;
    volatile uint32_t *smmu = nullptr;

    X1ECdspIovaAlloc iovaAlloc{};
    X1ECdspPt pt{};
    IOBufferMemoryDescriptor *ptPages[kMaxPtPages]{};
    uint32_t ptPageCount = 0u;

    // Class-local placement new: no C++ runtime allocator.
    static void *operator new(size_t, void *p) noexcept { return p; }
    static CdspSmmuContext *create()
    {
        void *storage = IOMallocZero(sizeof(CdspSmmuContext));
        return storage ? new (storage) CdspSmmuContext : nullptr;
    }

    static int ptAllocPageCb(void *ctx, uint64_t **outVa, uint64_t *outPa)
    {
        return static_cast<CdspSmmuContext *>(ctx)->allocPtPage(outVa, outPa);
    }

    static void ptCleanCacheCb(void *, const void *va, size_t len)
    {
        cleanDcache(va, len);
    }

    int allocPtPage(uint64_t **outVa, uint64_t *outPa)
    {
        if (ptPageCount >= kMaxPtPages) return -12;
        IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
            4096u, 0x0000000FFFFFF000ULL);
        if (!d) return -12;
        if (d->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            d->release();
            return -12;
        }
        uint64_t *va = reinterpret_cast<uint64_t *>(d->getBytesNoCopy());
        uint64_t pa = static_cast<uint64_t>(d->getPhysicalAddress());
        if (!va || !pa) {
            d->complete(kIODirectionInOut);
            d->release();
            return -12;
        }
        bzero(va, 4096u);
        cleanDcache(va, 4096u);
        ptPages[ptPageCount++] = d;
        *outVa = va;
        *outPa = pa;
        return 0;
    }

    bool setup(int preferredSpecIdx = -1)
    {
        initGlobal();
        if (active) return true;
        if (!gSmmuGlobal.lock) return false;

        IOLockLock(gSmmuGlobal.lock);
        uint32_t chosen = 0xFFFFFFFFu;
        if (preferredSpecIdx >= 0 && preferredSpecIdx < 12) {
            if (!(gSmmuGlobal.cbUsedMask & (1u << preferredSpecIdx)))
                chosen = static_cast<uint32_t>(preferredSpecIdx);
        }
        if (chosen == 0xFFFFFFFFu) {
            for (uint32_t i = 0; i < 12u; ++i) {
                if (!(gSmmuGlobal.cbUsedMask & (1u << i))) {
                    chosen = i;
                    break;
                }
            }
        }
        if (chosen == 0xFFFFFFFFu) {
            IOLockUnlock(gSmmuGlobal.lock);
            return false;
        }
        gSmmuGlobal.cbUsedMask |= (1u << chosen);

        specIdx = chosen;
        cbReg   = kComputeCbs[chosen].cbReg;
        sid     = kComputeCbs[chosen].sid;
        sidMask = kComputeCbs[chosen].mask;

        x1e_cdsp_iova_init(&iovaAlloc, kIovaBase32, kIovaSize32);
        memset(&pt, 0, sizeof(pt));
        pt.ops.ctx = this;
        pt.ops.alloc_pt_page = ptAllocPageCb;
        pt.ops.clean_cache = ptCleanCacheCb;
        for (int i = 0; i < 4; ++i) {
            pt.l3_va[i] = static_cast<uint64_t **>(IOMallocZero(512u * sizeof(uint64_t *)));
            pt.l3_pa[i] = static_cast<uint64_t *>(IOMallocZero(512u * sizeof(uint64_t)));
            if (!pt.l3_va[i] || !pt.l3_pa[i]) {
                IOLockUnlock(gSmmuGlobal.lock);
                teardown();
                return false;
            }
        }
        if (allocPtPage(&pt.l1_va, &pt.l1_pa) != 0) {
            IOLockUnlock(gSmmuGlobal.lock);
            teardown();
            return false;
        }

        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(kAppsSmmuPhys, kAppsSmmuBytes, kIODirectionInOut);
        if (!md) {
            IOLockUnlock(gSmmuGlobal.lock);
            teardown();
            return false;
        }
        smmuMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        md->release();
        if (!smmuMap) {
            IOLockUnlock(gSmmuGlobal.lock);
            teardown();
            return false;
        }
        smmu = reinterpret_cast<volatile uint32_t *>(smmuMap->getVirtualAddress());

        const uint32_t idr0 = mmioRd32(smmu, 0x20u);
        const uint32_t idr1 = mmioRd32(smmu, 0x24u);
        const uint32_t idr2 = mmioRd32(smmu, 0x28u);
        const uint32_t groups = idr0 & 0xFFu;
        const uint32_t banks  = idr1 & 0xFFu;
        const uint32_t pages  = 1u << (((idr1 >> 28) & 7u) + 1u);
        const uint32_t pgSz   = (idr1 & (1u << 31)) ? 65536u : 4096u;
        const uint32_t oas    = (idr2 >> 4) & 0x7u; // 2=40-bit, 1=36-bit
        const uint32_t pasize = (oas >= 2u) ? 2u : 1u;

        if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || groups == 0u || groups > 128u ||
            banks < 2u || banks > 128u || (uint64_t)(pages + banks) * pgSz > kAppsSmmuBytes) {
            IOLockUnlock(gSmmuGlobal.lock);
            teardown();
            return false;
        }

        uint64_t usedBanks[2] = {0, 0};
        for (uint32_t i = 0; i < groups; ++i) {
            const uint32_t smr = mmioRd32(smmu, 0x800u + 4u * i);
            const uint32_t s2cr = mmioRd32(smmu, 0xC00u + 4u * i);
            if (!(smr & 0x80000000u)) continue;
            if ((s2cr & 0x30000u) == 0u) {
                const uint32_t b = s2cr & 0xFFu;
                if (b < banks) usedBanks[b / 64u] |= (1ULL << (b % 64u));
            }
        }

        uint32_t freeBank = 0xFFFFFFFFu;
        for (int b = static_cast<int>(banks) - 1; b >= 1; --b) {
            if ((usedBanks[b / 64] >> (b % 64)) & 1ULL) continue;
            const uint32_t off = (pages + static_cast<uint32_t>(b)) * pgSz;
            if (mmioRd32(smmu, off + 0x00u) & 1u) continue;
            freeBank = static_cast<uint32_t>(b);
            break;
        }
        if (freeBank == 0xFFFFFFFFu) {
            IOLockUnlock(gSmmuGlobal.lock);
            teardown();
            return false;
        }

        bank = freeBank;
        cbOff = (pages + bank) * pgSz;
        const uint32_t asid = bank & 0xFFu;
        const uint32_t tcr2Val = (pasize & 0x7u) | (1u << 15) | (7u << 15); // PASIZE=oas, SEP=7, AS=1 (bit 4 in some revisions: 0x00038000 | pasize)
        (void)tcr2Val;
        mmioWr32(smmu, 0x1800u + 4u * bank, 1u);                // CBA2R: VA64=1
        mmioWr32(smmu, 0x1000u + 4u * bank, 0x0001F300u);       // CBAR: Stage-1 + S2 bypass
        mmioWr32(smmu, cbOff + 0x00u, 0u);                      // SCTLR = 0
        mmioWr32(smmu, cbOff + 0x38u, 0x000000FFu);             // MAIR0[0] = 0xFF (WB-RWA)
        mmioWr32(smmu, cbOff + 0x3Cu, 0u);
        mmioWr32(smmu, cbOff + 0x10u, 0x00038000u | pasize);    // TCR2: PASIZE (36/40-bit), SEP=7
        mmioWr32(smmu, cbOff + 0x30u, 0x0080351Cu);             // TCR: T0SZ=28 (64 GiB), WB-RWA, IS, 4K, EPD1=1
        mmioWr32(smmu, cbOff + 0x20u, static_cast<uint32_t>(pt.l1_pa & 0xFFFFFFFFu));
        mmioWr32(smmu, cbOff + 0x24u, static_cast<uint32_t>(pt.l1_pa >> 32) | (asid << 16));
        mmioWr32(smmu, cbOff + 0x28u, 0u);
        mmioWr32(smmu, cbOff + 0x2Cu, asid << 16);
        mmioWr32(smmu, cbOff + 0x34u, 0u);
        mmioWr32(smmu, cbOff + 0x58u, 0xFFFFFFFFu);             // FSR = clear
        mmioWr32(smmu, cbOff + 0x618u, 0xFFFFFFFFu);            // TLBIALL
        mmioWr32(smmu, cbOff + 0x7F0u, 0xFFFFFFFFu);            // TLBSYNC
        for (int i = 0; i < 1000 && (mmioRd32(smmu, cbOff + 0x7F4u) & 1u); ++i) IODelay(1);
        mmioWr32(smmu, cbOff + 0x00u, 0x00001027u);             // SCTLR: M=1, TRE=1, AFE=1, CFRE=1

        uint32_t slot = 0xFFFFFFFFu, freeSlot = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < groups; ++i) {
            const uint32_t smr = mmioRd32(smmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (freeSlot == 0xFFFFFFFFu) freeSlot = i;
                continue;
            }
            const uint16_t id = static_cast<uint16_t>(smr & 0x7FFFu);
            const uint16_t mk = static_cast<uint16_t>((smr >> 16) & 0x7FFFu);
            if (((id ^ sid) & static_cast<uint16_t>(~(mk | sidMask))) == 0u) {
                slot = i;
                break;
            }
        }
        if (slot == 0xFFFFFFFFu) slot = freeSlot;
        if (slot == 0xFFFFFFFFu) {
            IOLockUnlock(gSmmuGlobal.lock);
            teardown();
            return false;
        }
        smrSlot = slot;
        oldSmr  = mmioRd32(smmu, 0x800u + 4u * slot);
        oldS2cr = mmioRd32(smmu, 0xC00u + 4u * slot);
        mmioWr32(smmu, 0xC00u + 4u * slot, bank & 0xFFu);
        mmioWr32(smmu, 0x800u + 4u * slot, 0x80000000u | (static_cast<uint32_t>(sidMask) << 16) | sid);
        tlbSyncGlobalLocked();

        gSmmuGlobal.contexts[specIdx] = this;
        active = true;
        IOLockUnlock(gSmmuGlobal.lock);
        IOLog("[x1e-cdsp-smmu] CB[%u] ready for compute-cb@%u SID=0x%x/0x%x slot=%u (oas=%u)\n",
              bank, cbReg, sid, sidMask, slot, oas);
        return true;
    }

    void tlbSyncCb()
    {
        if (!smmu || bank == 0xFFFFFFFFu) return;
        mmioWr32(smmu, cbOff + 0x618u, 0xFFFFFFFFu); // TLBIALL
        mmioWr32(smmu, cbOff + 0x7F0u, 0xFFFFFFFFu); // TLBSYNC
        for (int i = 0; i < 1000 && (mmioRd32(smmu, cbOff + 0x7F4u) & 1u); ++i) IODelay(1);
    }

    void tlbSyncGlobalLocked()
    {
        if (!smmu) return;
        mmioWr32(smmu, 0x68u, 0xFFFFFFFFu); // TLBIALLNSNH
        mmioWr32(smmu, 0x70u, 0xFFFFFFFFu); // TLBGSYNC
        for (int i = 0; i < 1000 && (mmioRd32(smmu, 0x74u) & 1u); ++i) IODelay(1);
    }

    int mapDescriptor(IOMemoryDescriptor *desc, uint64_t totalBytes, uint32_t align, uint64_t *outDspIova, uint64_t *outAlignedBytes)
    {
        if (!active || !desc || !totalBytes || !outDspIova || !outAlignedBytes) return -22;
        const uint64_t alignedBytes = (totalBytes + 4095ULL) & ~4095ULL;
        if (alignedBytes > 0x80000000ULL) return -22;
        const uint32_t effAlign = (align >= 0x200000u || alignedBytes >= 0x200000ULL) ? 0x200000u : 4096u;
        uint32_t iova32 = x1e_cdsp_iova_alloc(&iovaAlloc, static_cast<uint32_t>(alignedBytes), effAlign);
        if (!iova32 && effAlign > 4096u)
            iova32 = x1e_cdsp_iova_alloc(&iovaAlloc, static_cast<uint32_t>(alignedBytes), 4096u);
        if (!iova32) return -12;

        uint64_t off = 0ULL;
        while (off < alignedBytes) {
            IOByteCount segLen = 0;
            const addr64_t segPa = desc->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
            if (!segPa || !segLen) {
                (void)x1e_cdsp_pt_unmap_range(&pt, iova32, off);
                x1e_cdsp_iova_free(&iovaAlloc, iova32);
                return -14;
            }
            const uint64_t segAligned = ((static_cast<uint64_t>(segLen) + 4095ULL) & ~4095ULL);
            const uint64_t run = (off + segAligned <= alignedBytes) ? segAligned : (alignedBytes - off);
            const int rc = x1e_cdsp_pt_map_contig_run(&pt, iova32 + static_cast<uint32_t>(off),
                                                      static_cast<uint64_t>(segPa) & ~4095ULL, run);
            if (rc != 0) {
                (void)x1e_cdsp_pt_unmap_range(&pt, iova32, off);
                x1e_cdsp_iova_free(&iovaAlloc, iova32);
                return rc;
            }
            off += run;
        }
        tlbSyncCb();
        *outDspIova = (static_cast<uint64_t>(cbReg) << 32) | static_cast<uint64_t>(iova32);
        *outAlignedBytes = alignedBytes;
        return 0;
    }

    void unmapIova(uint64_t dspIova, uint64_t alignedBytes)
    {
        if (!active || !dspIova || !alignedBytes) return;
        const uint32_t iova32 = static_cast<uint32_t>(dspIova & 0xFFFFFFFFULL);
        (void)x1e_cdsp_pt_unmap_range(&pt, iova32, alignedBytes);
        tlbSyncCb();
        x1e_cdsp_iova_free(&iovaAlloc, iova32);
    }

    // kOn only, after the live GLINK handshake and before opening admission.
    // No concurrent setup/teardown while both gates are closed.
    static bool mappingsRetained()
    {
        for (const auto *cb : gSmmuGlobal.contexts) {
            if (!cb) continue;
            const auto base = cb->smmu;
            const uint32_t asid = cb->bank & 0xffu;
            const uint32_t smr = 0x80000000u | (static_cast<uint32_t>(cb->sidMask) << 16) | cb->sid;
            if (!(mmioRd32(base, cb->cbOff) & 1u) ||
                mmioRd32(base, cb->cbOff + 0x20u) != static_cast<uint32_t>(cb->pt.l1_pa) ||
                mmioRd32(base, cb->cbOff + 0x24u) != (static_cast<uint32_t>(cb->pt.l1_pa >> 32) | (asid << 16)) ||
                mmioRd32(base, 0x800u + 4u * cb->smrSlot) != smr ||
                (mmioRd32(base, 0xc00u + 4u * cb->smrSlot) & 0x300ffu) != asid) return false;
        }
        return true;
    }

    uint32_t readFsr()
    {
        return (smmu && bank != 0xFFFFFFFFu) ? mmioRd32(smmu, cbOff + 0x58u) : 0u;
    }

    void teardown()
    {
        if (gSmmuGlobal.lock) IOLockLock(gSmmuGlobal.lock);
        if (smmu && smrSlot != 0xFFFFFFFFu) {
            mmioWr32(smmu, 0x800u + 4u * smrSlot, oldSmr);
            mmioWr32(smmu, 0xC00u + 4u * smrSlot, oldS2cr);
            if (bank != 0xFFFFFFFFu) {
                mmioWr32(smmu, cbOff + 0x00u, 0u);
                tlbSyncCb();
            }
            tlbSyncGlobalLocked();
            smrSlot = 0xFFFFFFFFu;
        }
        if (specIdx < 12u) {
            gSmmuGlobal.contexts[specIdx] = nullptr;
            gSmmuGlobal.cbUsedMask &= ~(1u << specIdx);
            specIdx = 0xFFFFFFFFu;
        }
        if (smmuMap) {
            smmuMap->release();
            smmuMap = nullptr;
            smmu = nullptr;
        }
        for (uint32_t i = 0; i < ptPageCount; ++i) {
            if (ptPages[i]) {
                ptPages[i]->complete(kIODirectionInOut);
                ptPages[i]->release();
                ptPages[i] = nullptr;
            }
        }
        ptPageCount = 0u;
        for (int i = 0; i < 4; ++i) {
            if (pt.l3_va[i]) { IOFree(pt.l3_va[i], 512u * sizeof(uint64_t *)); pt.l3_va[i] = nullptr; }
            if (pt.l3_pa[i]) { IOFree(pt.l3_pa[i], 512u * sizeof(uint64_t));   pt.l3_pa[i] = nullptr; }
        }
        active = false;
        bank = 0xFFFFFFFFu;
        if (gSmmuGlobal.lock) IOLockUnlock(gSmmuGlobal.lock);
    }
};

} // namespace x1e_cdsp_smmu
