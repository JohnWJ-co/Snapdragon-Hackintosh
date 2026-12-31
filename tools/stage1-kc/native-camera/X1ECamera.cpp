/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECamera.cpp: the X1E80100 front camera (OV02C10 on CCI1 / CSIPHY4) bring-up kext, levels 1-3.
 *
 * Inert by default. Boot-arg x1e-camera=N allows levels up to N; x1e-camera-auto=N runs level N once, 10 s after start.
 * At run time (no reboot needed once allowed):
 *   sysctl debug.x1e_camera=1   survey (loads only)
 *   sysctl debug.x1e_camera=2   power the sensor, read its chip ID over CCI1, power everything back down
 *   sysctl debug.x1e_camera=3   one RAW10 frame through CSIPHY4 -> CSID-lite0 -> IFE-lite0 into memory, then power down
 *   sysctl debug.x1e_camera_opts=N   level 3 options (X1ECameraLadder.h kOpt*), default 0 = colour bars
 *   sysctl debug.x1e_camera_status    the last report
 *   sysctl -b debug.x1e_camera_frame > f.raw   the last level-3 frame (1928x1092, stride 2416, MIPI RAW10 SGRBG10)
 * The ladder itself is X1ECameraLadder.h (host-tested by test_camera_host.cpp); this file maps the windows, sends RPMh
 * votes, and owns the level-3 DMA window: an apps-SMMU Stage-1 context bank set up the way X1EAudioEngine.h does it on this
 * machine (same CBAR/TCR/MAIR words). Release follows Linux (SCTLR = 0) and writes back only the as-found SMRs (and the S2CR
 * of a slot that was someone's valid entry); a free bank's as-found CBAR is a Stage-2 word the hypervisor refuses (measured:
 * SError), so CBAR/CBA2R and unreachable S2CRs are reported and kept (UniXNU-piano's lesson, docs/drivers/camera.md there).
 *   sysctl debug.x1e_camera_opts=8   level 3 with the DMA window only (set up, filled, released), no camera
 *   opts bits 8-11 = N: let N frames pass before the written one (the first frame after stream-on is not exposed)
 * Level 4 (allowed with x1e-camera >= 3): sysctl debug.x1e_camera_stream=1|2|0 and debug.x1e_camera_live, see
 * X1ECameraABI.h. A kernel thread polls the CSID; the stream stops by itself when nobody reads frames.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "X1ECameraABI.h"
#include "X1ECameraLadder.h"
#include "X1EPlatformShared.h"

extern "C" {
#include "QcomRpmh.h"
void thread_set_thread_name(thread_t th, const char *name);
}

using namespace x1e_cam;

namespace {

struct Win {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
    uint32_t size = 0;
    bool open(uint64_t phys, uint32_t sz)
    {
        if (va) return true;
        IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, sz, kIODirectionInOut);
        if (!md) return false;
        map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
        md->release();
        if (!map) return false;
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        size = sz;
        return va != nullptr;
    }
    uint32_t rd(uint32_t off) const
    {
        const uint32_t v = *reinterpret_cast<volatile uint32_t *>(va + off);
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void wr(uint32_t off, uint32_t v) const
    {
        __asm__ volatile("dsb st" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(va + off) = v;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

struct KernelOps {
    Win win[(int)Blk::Count];
    uint8_t *cmdDb = nullptr;
    Win rsc;
    QcomRscLayout layout{};
    bool rscReady = false;

    bool mapAll()
    {
        bool ok = win[(int)Blk::Gcc].open(kGccCamPagePhys, kGccCamPageSize);
        ok = win[(int)Blk::Camcc].open(kCamccPhys, kCamccSize) && ok;
        ok = win[(int)Blk::Cci1].open(kCci1Phys, kCci1Size) && ok;
        ok = win[(int)Blk::Tlmm].open(kTlmmPhys, kTlmmSize) && ok;
        ok = win[(int)Blk::Csiphy].open(kCsiphy4Phys, kCsiphy4Size) && ok;
        ok = win[(int)Blk::Csid].open(kCsidLite0Phys, kCsidLite0Size) && ok;
        ok = win[(int)Blk::Vfe].open(kVfeLite0Phys, kVfeLite0Size) && ok;
        ok = win[(int)Blk::CsidTop].open(kCsidTopPhys, kCsidTopSize) && ok;
        if (!cmdDb) {
            Win db;
            if (db.open(kCmdDbPhys, kCmdDbSize)) {
                cmdDb = static_cast<uint8_t *>(IOMalloc(kCmdDbSize));
                if (cmdDb)
                    for (uint32_t i = 0; i < kCmdDbSize; i += 4u) {
                        const uint32_t w = db.rd(i);
                        memcpy(cmdDb + i, &w, 4u);
                    }
                db.map->release();
            }
        }
        if (!rscReady && rsc.open(kAppsRscPhys, kAppsRscSize)) {
            layout = qcom_rsc_layout(rsc.rd(0u));
            rscReady = true;
        }
        return ok;
    }

    /* Ladder interface */
    bool mapped(Blk b) { return win[(int)b].va != nullptr; }
    uint32_t rd(Blk b, uint32_t off) { return win[(int)b].rd(off); }
    void wr(Blk b, uint32_t off, uint32_t v) { win[(int)b].wr(off, v); }
    void udelay(uint32_t us)
    {
        if (us >= 1000u) IOSleep((us + 999u) / 1000u);
        else IODelay(us);
    }

    bool find(const char *name, QcomRpmhResource *res)
    {
        return cmdDb && qcom_cmd_db_find(cmdDb, kCmdDbSize, name, res) == 0 && res->address != 0u;
    }

    bool rpmhAddr(const char *name, uint32_t *addr)
    {
        QcomRpmhResource res{};
        if (!find(name, &res)) return false;
        *addr = res.address;
        return true;
    }

    /* One active request on TCS kRscTcs, waiting for its completion bit (the video kext's sequence). */
    bool send(uint32_t addr, uint32_t value)
    {
        if (!rscReady) return false;
        X1ERpmhLockGuard lock;
        const uint32_t irqBit = 1u << kRscTcs;
        QcomRpmhWrite writes[24]{};
        const unsigned nw = qcom_rpmh_active_request(&layout, kRscTcs, &addr, &value, 1u, writes, 24u);
        if (!nw) return false;
        const uint32_t irqEn = rsc.rd(kRscTcsOff);
        if (!(irqEn & irqBit)) rsc.wr(kRscTcsOff, irqEn | irqBit);
        rsc.wr(kRscTcsOff + layout.irq_clear, irqBit);
        for (unsigned i = 0; i < nw; ++i) rsc.wr(kRscTcsOff + writes[i].offset, writes[i].value);
        bool done = false;
        for (unsigned i = 0; i < 200u && !done; ++i) {
            done = (rsc.rd(kRscTcsOff + layout.irq_status) & irqBit) != 0u;
            if (!done) IODelay(500);
        }
        const unsigned nf = qcom_rpmh_finish(&layout, kRscTcs, writes, 24u);
        for (unsigned i = 0; i < nf; ++i) rsc.wr(kRscTcsOff + writes[i].offset, writes[i].value);
        return done;
    }

    bool rpmhWrite(const char *name, uint32_t off, uint32_t v)
    {
        QcomRpmhResource res{};
        return find(name, &res) && send(res.address + off, v);
    }

    bool rpmhArcMax(const char *name)
    {
        QcomRpmhResource res{};
        uint32_t idx = 0;
        return find(name, &res) && qcom_rpmh_level_index(&res, 0xFFFFFFFFu, &idx) == 0 && send(res.address, idx);
    }

    /* ---------------- level 3: DMA buffer behind an apps-SMMU Stage-1 window ---------------- */
    IOBufferMemoryDescriptor *buf = nullptr;
    IOBufferMemoryDescriptor *pt[2 + kDmaL3Tables] = {};   /* L1, L2, the L3 tables */
    Win smmu;
    uint32_t bank = 0xFFFFFFFFu, cbOff = 0;
    uint32_t oldCbar = 0, oldCba2r = 0;
    struct Slot { uint32_t idx, smr, s2cr; };
    Slot slots[2] = {};
    uint32_t nSlots = 0;
    bool dmaActive = false;
    uint8_t *frame = nullptr;     /* the last frame, for sysctl debug.x1e_camera_frame */
    uint32_t frameLen = 0;

    static void cacheCleanInv(const void *p, size_t n)
    {
        uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~(uintptr_t)63u;
        const uintptr_t end = reinterpret_cast<uintptr_t>(p) + n;
        for (; a < end; a += 64u) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }

    bool allocPt(int i, uint64_t **va, uint64_t *pa)
    {
        pt[i] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, (IOOptionBits)kIODirectionInOut | kIOMemoryPhysicallyContiguous, 4096u, 0x0000000FFFFFF000ULL);
        if (!pt[i]) return false;
        *va = reinterpret_cast<uint64_t *>(pt[i]->getBytesNoCopy());
        *pa = (uint64_t)pt[i]->getPhysicalAddress();
        if (!*va || !*pa) return false;
        bzero(*va, 4096u);
        return true;
    }

    void freeBuffers()
    {
        if (buf) { buf->complete(kIODirectionInOut); buf->release(); buf = nullptr; }
        for (auto &p : pt) if (p) { p->release(); p = nullptr; }
    }

    uint32_t srd(uint32_t off) { return smmu.rd(off); }
    void swr(uint32_t off, uint32_t v) { smmu.wr(off, v); }
    void tlbSync()
    {
        swr(0x68u, 0xFFFFFFFFu); /* TLBIALLNSNH */
        swr(0x70u, 0xFFFFFFFFu); /* TLBGSYNC */
        for (int i = 0; i < 1000 && (srd(0x74u) & 1u); ++i) IODelay(1);
    }
    void cbTlbSync()
    {
        swr(cbOff + 0x618u, 0xFFFFFFFFu); /* TLBIALL */
        swr(cbOff + 0x7F0u, 0xFFFFFFFFu); /* TLBSYNC */
        for (int i = 0; i < 1000 && (srd(cbOff + 0x7F4u) & 1u); ++i) IODelay(1);
    }

    bool dmaUp(Report &rep)
    {
        if (dmaActive) return true;
        if (!smmu.va && !smmu.open(kAppsSmmuPhys, kAppsSmmuSize)) { rep.add("dma: smmu unmapped\n"); return false; }
        /* the buffer: 4 MiB, any pages below 64 GiB (the window's output size), wired */
        buf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, (IOOptionBits)kIODirectionInOut, kDmaBytes,
                                                               0x0000000FFFFFF000ULL);
        if (!buf || buf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            if (buf) { buf->release(); buf = nullptr; }
            rep.add("dma: buffer allocation failed\n");
            return false;
        }
        uint64_t *l1 = nullptr, *l2 = nullptr, *l3[kDmaL3Tables] = {};
        uint64_t l1Pa = 0, l2Pa = 0, l3Pa[kDmaL3Tables] = {};
        bool ptOk = allocPt(0, &l1, &l1Pa) && allocPt(1, &l2, &l2Pa);
        for (uint32_t t = 0; ptOk && t < kDmaL3Tables; ++t) ptOk = allocPt(2 + (int)t, &l3[t], &l3Pa[t]);
        if (!ptOk) {
            freeBuffers();
            rep.add("dma: page tables failed\n");
            return false;
        }
        /* 4K granule, T0SZ=28 (36-bit), lookup from L1: kDmaIova lies in L1[0]; one L3 table per 2 MiB */
        static_assert(((kDmaIova >> 21) & 511u) + kDmaL3Tables <= 512u, "window within one L2 table");
        l1[kDmaIova >> 30] = (l2Pa & ~0xFFFULL) | 3u;
        for (uint32_t t = 0; t < kDmaL3Tables; ++t) l2[((kDmaIova >> 21) & 511u) + t] = (l3Pa[t] & ~0xFFFULL) | 3u;
        for (uint32_t pg = 0; pg < kDmaBytes / 4096u; ++pg) {
            IOByteCount segLen = 0;
            const addr64_t pa = buf->getPhysicalSegment((IOByteCount)pg * 4096u, &segLen, kIOMemoryMapperNone);
            if (!pa || (pa & 0xFFFu)) { freeBuffers(); rep.add("dma: page %u has no address\n", pg); return false; }
            /* AttrIndx 0 (WB-RWA), AP RW, SH inner, AF, page: 0x743 (X1EAudioEngine.h) */
            l3[pg / 512u][pg % 512u] = (pa & ~0xFFFULL) | 0x743u;
        }
        for (auto *p : pt) cacheCleanInv(p->getBytesNoCopy(), 4096u);
        rep.add("dma: buffer and tables ready l1=%llx\n", (unsigned long long)l1Pa);

        const uint32_t idr0 = srd(0x20u), idr1 = srd(0x24u), idr2 = srd(0x28u);
        const uint32_t groups = idr0 & 0xFFu, banks = idr1 & 0xFFu;
        const uint32_t pages = 1u << (((idr1 >> 28) & 7u) + 1u);
        const uint32_t pgSz = (idr1 & (1u << 31)) ? 65536u : 4096u;
        if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || groups == 0u || groups > 128u || banks < 2u || banks > 128u ||
            (uint64_t)(pages + banks) * pgSz > kAppsSmmuSize) {
            freeBuffers();
            rep.add("dma: smmu idr unexpected %08x %08x %08x\n", idr0, idr1, idr2);
            return false;
        }
        /* what already routes the camera's streams (survey) */
        uint64_t used[2] = {};
        for (uint32_t i = 0; i < groups; ++i) {
            const uint32_t smr = srd(0x800u + 4u * i), s2cr = srd(0xC00u + 4u * i);
            if (!(smr & 0x80000000u)) continue;
            if ((s2cr & 0x30000u) == 0u && (s2cr & 0xFFu) < banks) used[(s2cr & 0xFFu) / 64u] |= 1ULL << ((s2cr & 0xFFu) % 64u);
            const uint16_t id = (uint16_t)(smr & 0x7FFFu), mk = (uint16_t)((smr >> 16) & 0x7FFFu);
            for (const SmmuStream &st : kCamStreams)
                if (((id ^ st.sid) & (uint16_t)~(mk | st.mask)) == 0u)
                    rep.add("dma: as found slot %u smr=%08x s2cr=%08x matches sid %x\n", i, smr, s2cr, st.sid);
        }
        bank = 0xFFFFFFFFu;
        for (int b = (int)banks - 1; b >= 1; --b) {
            if ((used[b / 64] >> (b % 64)) & 1ULL) continue;
            if (srd((pages + (uint32_t)b) * pgSz) & 1u) continue; /* SCTLR.M: someone's live bank */
            bank = (uint32_t)b;
            break;
        }
        if (bank == 0xFFFFFFFFu) { freeBuffers(); rep.add("dma: no free context bank\n"); return false; }
        cbOff = (pages + bank) * pgSz;
        oldCbar = srd(0x1000u + 4u * bank);
        oldCba2r = srd(0x1800u + 4u * bank);
        rep.add("dma: picked cb%u cbar=%08x cba2r=%08x sctlr=%08x\n", bank, oldCbar, oldCba2r, srd(cbOff));
        const uint32_t asid = bank & 0xFFu;
        swr(0x1800u + 4u * bank, 1u);          /* CBA2R: VA64 */
        swr(0x1000u + 4u * bank, 0x0001F300u); /* CBAR: Stage-1, Stage-2 bypass */
        swr(cbOff + 0x00u, 0u);
        swr(cbOff + 0x38u, 0x000000FFu);       /* MAIR0[0] = WB-RWA */
        swr(cbOff + 0x3Cu, 0u);
        swr(cbOff + 0x10u, 0x00038001u);       /* TCR2: PASIZE 36-bit, SEP */
        swr(cbOff + 0x30u, 0x0080351Cu);       /* TCR: T0SZ 28, WB-RWA, IS, 4K, EPD1 */
        swr(cbOff + 0x20u, (uint32_t)(l1Pa & 0xFFFFFFFFu));
        swr(cbOff + 0x24u, (uint32_t)(l1Pa >> 32) | asid << 16);
        swr(cbOff + 0x28u, 0u);
        swr(cbOff + 0x2Cu, asid << 16);
        swr(cbOff + 0x34u, 0u);
        swr(cbOff + 0x58u, 0xFFFFFFFFu);       /* FSR clear */
        cbTlbSync();
        swr(cbOff + 0x00u, 0x00001027u);       /* SCTLR: M, TRE, AFE, CFRE */
        dmaActive = true;                       /* from here dmaDown undoes what was done */
        rep.add("dma: cb%u enabled fsr=%08x\n", bank, srd(cbOff + 0x58u));
        nSlots = 0;
        for (const SmmuStream &st : kCamStreams) {
            uint32_t slot = 0xFFFFFFFFu, freeSlot = 0xFFFFFFFFu;
            for (uint32_t i = 0; i < groups; ++i) {
                const uint32_t smr = srd(0x800u + 4u * i);
                if (!(smr & 0x80000000u)) { if (freeSlot == 0xFFFFFFFFu) freeSlot = i; continue; }
                const uint16_t id = (uint16_t)(smr & 0x7FFFu), mk = (uint16_t)((smr >> 16) & 0x7FFFu);
                if (((id ^ st.sid) & (uint16_t)~(mk | st.mask)) == 0u) { slot = i; break; }
            }
            if (slot == 0xFFFFFFFFu) slot = freeSlot;
            if (slot == 0xFFFFFFFFu) { rep.add("dma: no stream slot for sid %x\n", st.sid); continue; }
            slots[nSlots++] = Slot{ slot, srd(0x800u + 4u * slot), srd(0xC00u + 4u * slot) };
            swr(0xC00u + 4u * slot, bank & 0xFFu);
            swr(0x800u + 4u * slot, 0x80000000u | (uint32_t)st.mask << 16 | st.sid);
        }
        tlbSync();
        rep.add("dma: cb%u iova %08x..%08x, %u stream slot(s):", bank, kDmaIova, kDmaIova + kDmaBytes, nSlots);
        for (uint32_t i = 0; i < nSlots; ++i)
            rep.add(" %u=%08x/%08x", slots[i].idx, srd(0x800u + 4u * slots[i].idx), srd(0xC00u + 4u * slots[i].idx));
        rep.add("\n");
        if (nSlots == 0u) { (void)dmaDown(rep); return false; }
        return true;
    }

    /* Writes as-found words back; a word that does not read back is reported and left as it is. */
    bool restore(Report &rep, uint32_t off, uint32_t v, const char *what)
    {
        swr(off, v);
        const uint32_t now = srd(off);
        if (now == v) return true;
        rep.add("dma: %s %x kept %08x (as found %08x)\n", what, off, now, v);
        return false;
    }

    /* Release, the way Linux leaves an unused bank (SCTLR = 0 only). Measured on this machine (2026-12-14, 5.52d): writing
     * the as-found words back made Gunyah inject an SError; the as-found CBAR of a free bank is 0, i.e. a Stage-2 context,
     * which belongs to the hypervisor. So: each slot's SMR goes back to its as-found word (a free slot becomes invalid and
     * no longer matches); its S2CR only when the slot was someone's valid entry (otherwise it is unreachable and kept);
     * the bank is disabled; CBAR/CBA2R keep our Stage-1 words (the next dmaUp finds the bank free again). */
    bool dmaDown(Report &rep)
    {
        if (!dmaActive) return true;
        rep.add("dma: releasing cb%u, %u slot(s)\n", bank, nSlots);
        bool ok = true;
        for (uint32_t i = nSlots; i-- > 0;) {
            const Slot &sl = slots[i];
            ok = restore(rep, 0x800u + 4u * sl.idx, sl.smr, "smr") && ok;
            if (sl.smr & 0x80000000u) ok = restore(rep, 0xC00u + 4u * sl.idx, sl.s2cr, "s2cr") && ok;
            rep.add("dma: slot %u smr=%08x s2cr=%08x (as found %08x/%08x)\n", sl.idx, srd(0x800u + 4u * sl.idx),
                    srd(0xC00u + 4u * sl.idx), sl.smr, sl.s2cr);
        }
        tlbSync();
        rep.add("dma: streams detached, tlb synced\n");
        swr(cbOff + 0x00u, 0u);
        cbTlbSync();
        rep.add("dma: cb%u disabled sctlr=%08x; cbar/cba2r kept %08x/%08x (as found %08x/%08x)\n", bank, srd(cbOff),
                srd(0x1000u + 4u * bank), srd(0x1800u + 4u * bank), oldCbar, oldCba2r);
        nSlots = 0;
        dmaActive = false;
        freeBuffers();
        rep.add("dma: window released%s\n", ok ? "" : " (some words kept)");
        return ok;
    }

    uint32_t nowMs()
    {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return (uint32_t)(ns / 1000000ull);
    }
    uint8_t *dmaVa() { return buf ? static_cast<uint8_t *>(buf->getBytesNoCopy()) : nullptr; }
    void dmaSync() { if (buf) cacheCleanInv(buf->getBytesNoCopy(), kDmaBytes); }
    void dmaSyncRange(uint32_t off, uint32_t len)
    {
        if (buf && off < kDmaBytes && len <= kDmaBytes - off) cacheCleanInv(static_cast<uint8_t *>(buf->getBytesNoCopy()) + off, len);
    }
    void dmaFaults(Report &rep)
    {
        if (!dmaActive) return;
        rep.add("dma: cb fsr=%08x far=%08x%08x fsynr0=%08x gfsr=%08x gfsynr0=%08x\n", srd(cbOff + 0x58u),
                srd(cbOff + 0x64u), srd(cbOff + 0x60u), srd(cbOff + 0x68u), srd(0x48u), srd(0x50u));
    }
    void keepFrame(const uint8_t *p, uint32_t n)
    {
        if (!frame) frame = static_cast<uint8_t *>(IOMalloc(kFrameBytes));
        if (!frame || n > kFrameBytes) return;
        memcpy(frame, p, n);
        frameLen = n;
    }
};

KernelOps gOps;
Ladder<KernelOps> *gLadder = nullptr;
IOLock *gRunLock = nullptr;
uint32_t gAllowed = 0;     /* boot-arg x1e-camera */
uint32_t gOpts = 0;        /* level 3 options */
int gLastLevel = 0;
int gLastResult = 1;       /* 1 = never run */
IOService *gService = nullptr;
unsigned gLiveLevel = 0;

void liveLine(const char *line, int n) { IOLog("[x1e-cam] L%u %.*s\n", gLiveLevel, n, line); }

/* ---------------- level 4: the stream ---------------- */
static_assert(sizeof(x1e_cam_live_header) == 120u, "live header ABI");

struct StreamCtl {
    int mode = 0;            /* 1 real image, 2 colour bars, 0 stopped */
    int lastError = 0;
    bool stopReq = false;
    bool threadAlive = false;
    int busySlot = -1;
    uint32_t readers = 0;
    uint32_t lastReadMs = 0;
    uint64_t frameNs = 0;
    uint32_t fpsX100 = 0, fpsSeq0 = 0, fpsMs0 = 0, logMs = 0;
    /* shutter park: the camera path is powered down while the shutter is closed; black frames keep coming */
    bool parked = false;
    uint32_t seqBase = 0;      /* frames published before the current sensor run (kept across park / unpark) */
    uint32_t parkSeq = 0;      /* published count while parked */
    uint32_t parkTickMs = 0;
    uint32_t parks = 0;
    int shRaw = -2;            /* debounce: last raw pin reading and since when */
    int shStable = -1;         /* debounced shutter state (1 closed, 0 open, -1 unknown) */
    uint32_t shSinceMs = 0;
};
constexpr uint32_t kShutterDebounceMs = 30u;
StreamCtl gStream;
int shutterClosed();
/* frames published since the stream started, continuous across shutter park / unpark (gRunLock held) */
uint32_t pubSeq() { return gStream.parked ? gStream.parkSeq : gStream.seqBase + gLadder->st.seq; }
constexpr uint32_t kParkFrameMs = 66u;   /* black frames at ~15 fps while parked */
IOLock *gReadLock = nullptr;   /* one reader at a time: busySlot protects exactly one slot */

uint64_t nowNs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
uint32_t nowMs() { return (uint32_t)(nowNs() / 1000000ull); }

void streamLogLine(const char *why)
{
    const auto &st = gLadder->st;
    IOLog("[x1e-cam] L4 %s seq=%u fps=%u.%02u exp=%u ag=%x dg=%x rgb16=%u/%u/%u clip=%u ae=%u late=%u rearm=%u gap=%u aems=%u "
          "sof=%u rdierr=%08x\n", why, st.seq, gStream.fpsX100 / 100u, gStream.fpsX100 % 100u, st.exposure, st.again, st.dgain,
          st.mean16[0], st.mean16[1], st.mean16[2], st.clipPermille, st.aeConverged ? 1u : 0u, st.late, st.rearms, st.maxGapMs,
          st.aeMaxMs, st.sof, st.rdiErr);
}

/* Polls the CSID every 2 ms (10 ms after a frame) under gRunLock; stops on request, on a stall and when nobody read a frame
 * for X1E_CAM_IDLE_STOP_MS; waits for the reader before the window is released. */
void streamThread(void *, wait_result_t)
{
    thread_set_thread_name(current_thread(), "x1e-camera-stream");
    IOLockLock(gRunLock);
    const char *why = "stop requested";
    while (!gStream.stopReq) {
        const uint32_t now = nowMs();
        const int raw = shutterClosed();
        if (raw != gStream.shRaw) { gStream.shRaw = raw; gStream.shSinceMs = now; }
        if (now - gStream.shSinceMs >= kShutterDebounceMs) gStream.shStable = raw;
        const int sh = gStream.shStable;
        if (!gStream.parked && sh == 1) {
            /* shutter closed: power the whole path down once no reader is copying a slot */
            while (gStream.readers) IOLockSleep(gRunLock, &gStream.readers, THREAD_UNINT);
            streamLogLine("shutter closed, parking");
            gStream.seqBase += gLadder->st.seq;
            gStream.parkSeq = gStream.seqBase;
            const int sr = gLadder->streamStop();
            gStream.parked = true;
            gStream.parkTickMs = now;
            ++gStream.parks;
            if (sr != kOk) { gStream.lastError = sr; why = "park: power down incomplete"; break; }
        }
        if (gStream.parked) {
            if (sh == 0) {
                const int ur = gLadder->streamStart(gStream.mode == 2, now);
                if (ur != kOk) { gStream.lastError = ur; why = "unpark: power up failed"; break; }
                gStream.seqBase = gStream.parkSeq;
                gStream.parked = false;
                IOLog("[x1e-cam] L4 shutter opened, sensor powered up again (park %u)\n", gStream.parks);
            } else if (now - gStream.parkTickMs >= kParkFrameMs) {
                ++gStream.parkSeq;
                gStream.parkTickMs = now;
                gStream.frameNs = nowNs();
                if (now - gStream.fpsMs0 >= 1000u) {
                    gStream.fpsX100 = (pubSeq() - gStream.fpsSeq0) * 100000u / (now - gStream.fpsMs0);
                    gStream.fpsSeq0 = pubSeq();
                    gStream.fpsMs0 = now;
                }
                IOLockWakeup(gRunLock, &gStream.frameNs, false);
            }
            if (now - gStream.lastReadMs > X1E_CAM_IDLE_STOP_MS) { why = "idle (no reader)"; break; }
            IOLockUnlock(gRunLock);
            IOSleep(10u);
            IOLockLock(gRunLock);
            continue;
        }
        const int r = gLadder->streamPoll(now, gStream.busySlot);
        if (r > 0) {
            gStream.frameNs = nowNs();
            if (now - gStream.fpsMs0 >= 1000u) {
                gStream.fpsX100 = (pubSeq() - gStream.fpsSeq0) * 100000u / (now - gStream.fpsMs0);
                gStream.fpsSeq0 = pubSeq();
                gStream.fpsMs0 = now;
            }
            IOLockWakeup(gRunLock, &gStream.frameNs, false);
        }
        if (r < 0) { gStream.lastError = r; why = "stalled"; break; }
        if (now - gStream.lastReadMs > X1E_CAM_IDLE_STOP_MS) { why = "idle (no reader)"; break; }
        if (now - gStream.logMs >= 5000u) { gStream.logMs = now; streamLogLine("running"); }
        IOLockUnlock(gRunLock);
        IOSleep(r > 0 ? 10u : 2u);
        IOLockLock(gRunLock);
    }
    gStream.stopReq = true;
    IOLockWakeup(gRunLock, &gStream.frameNs, false);
    while (gStream.readers) IOLockSleep(gRunLock, &gStream.readers, THREAD_UNINT);
    streamLogLine(why);
    const int sr = gLadder->streamStop();
    if (!gStream.lastError) gStream.lastError = sr;
    gStream.mode = 0;
    gLastLevel = 4;
    gLastResult = gStream.lastError;
    if (gService) {
        gService->setProperty("X1ECameraStreaming", false);
        gService->setProperty("X1ECameraLastResult", (unsigned long long)(uint32_t)gLastResult, 32);
    }
    gStream.threadAlive = false;
    IOLockWakeup(gRunLock, &gStream.threadAlive, false);
    IOLockUnlock(gRunLock);
}

int streamControl(int value)
{
    if (value < 0 || value > 2) return EINVAL;
    if (gAllowed < 3u) return EPERM;
    if (!gRunLock || !gLadder) return ENXIO;
    IOLockLock(gRunLock);
    if (value == 0) {
        if (gStream.threadAlive) {
            gStream.stopReq = true;
            while (gStream.threadAlive) IOLockSleep(gRunLock, &gStream.threadAlive, THREAD_UNINT);
        }
        IOLockUnlock(gRunLock);
        return 0;
    }
    if (gStream.threadAlive) {
        const int busy = gStream.mode == value ? 0 : EBUSY;
        if (!busy) gStream.lastReadMs = nowMs();
        IOLockUnlock(gRunLock);
        return busy;
    }
    if (!gOps.mapAll()) IOLog("[x1e-cam] some windows did not map\n");
    gLiveLevel = 4;
    gLadder->rep.sink = liveLine;
    const uint32_t now = nowMs();
    /* shutter closed at start: do not power anything up; the thread unparks when it opens */
    const bool startParked = shutterClosed() == 1;
    int r = startParked ? (int)kOk : gLadder->streamStart(value == 2, now);
    const Report &rp = gLadder->rep;
    if (rp.lineStart < rp.len) liveLine(rp.text + rp.lineStart, (int)(rp.len - rp.lineStart));
    if (r != kOk) {
        gStream.lastError = r;
        gLastLevel = 4;
        gLastResult = r;
        IOLockUnlock(gRunLock);
        return EIO;
    }
    gStream = StreamCtl{};
    gStream.mode = value;
    if (startParked) {
        gStream.shRaw = gStream.shStable = 1;
        gStream.shSinceMs = now;
        gStream.parked = true;
        gStream.parkTickMs = now;
        gStream.parks = 1;
        IOLog("[x1e-cam] L4 start with the shutter closed: parked\n");
    }
    gStream.lastReadMs = gStream.fpsMs0 = gStream.logMs = now;
    gStream.threadAlive = true;
    thread_t th = THREAD_NULL;
    if (kernel_thread_start(streamThread, nullptr, &th) != KERN_SUCCESS || th == THREAD_NULL) {
        (void)gLadder->streamStop();
        gStream.threadAlive = false;
        gStream.mode = 0;
        IOLockUnlock(gRunLock);
        return ENOMEM;
    }
    thread_deallocate(th);
    if (gService) gService->setProperty("X1ECameraStreaming", true);
    IOLockUnlock(gRunLock);
    return 0;
}

int runLevel(unsigned level)
{
    if (level == 0u || level > gAllowed) return EPERM;
    if (!gRunLock || !gLadder) return ENXIO;
    IOLockLock(gRunLock);
    if (gStream.threadAlive) { IOLockUnlock(gRunLock); return EBUSY; }
    if (!gOps.mapAll()) IOLog("[x1e-cam] some windows did not map\n");
    gLadder->opts = gOpts;
    gLiveLevel = level;
    gLadder->rep.sink = liveLine;
    const int r = gLadder->run(level);
    gLastLevel = (int)level;
    gLastResult = r;
    /* every completed line already went to the log as it was added; only an unterminated tail is left */
    const Report &rp = gLadder->rep;
    if (rp.lineStart < rp.len) liveLine(rp.text + rp.lineStart, (int)(rp.len - rp.lineStart));
    if (gService) {
        gService->setProperty("X1ECameraLastLevel", (unsigned long long)level, 32);
        gService->setProperty("X1ECameraLastResult", (unsigned long long)(uint32_t)r, 32);
        gService->setProperty("X1ECameraChipId", (unsigned long long)gLadder->chipId, 32);
    }
    IOLockUnlock(gRunLock);
    return 0;
}

int cameraSysctl SYSCTL_HANDLER_ARGS
{
    int value = gLastLevel;
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value < 1 || value > 3) return EINVAL;
    return runLevel((unsigned)value);
}

int cameraStatusSysctl SYSCTL_HANDLER_ARGS
{
    /* per call, not static: the collection has little room for a native kext's __DATA */
    constexpr size_t kBytes = 6400;
    char *buf = static_cast<char *>(IOMalloc(kBytes));
    int n;
    if (!buf) return ENOMEM;
    if (!gRunLock || !gLadder) {
        n = snprintf(buf, kBytes, "x1e-camera: not started\n");
    } else {
        IOLockLock(gRunLock);
        n = snprintf(buf, kBytes, "allowed=%u level=%d result=%d opts=%x stream=%d/%d seq=%u\n%s", gAllowed, gLastLevel,
                     gLastResult, gOpts, gStream.mode, gStream.lastError, pubSeq(), gLadder->rep.text);
        IOLockUnlock(gRunLock);
    }
    if (n < 0) n = 0;
    if ((size_t)n >= kBytes) n = (int)kBytes - 1;
    const int err = SYSCTL_OUT(req, buf, (size_t)n + 1u);
    IOFree(buf, kBytes);
    return err;
}

int cameraOptsSysctl SYSCTL_HANDLER_ARGS
{
    int value = (int)gOpts;
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value < 0 || value > 0xFFF) return EINVAL;
    gOpts = (uint32_t)value;
    return 0;
}

int cameraFrameSysctl SYSCTL_HANDLER_ARGS
{
    if (req->newptr) return EPERM;
    if (!gRunLock) return ENXIO;
    IOLockLock(gRunLock);
    int err = 0;
    if (!gOps.frame || !gOps.frameLen) err = ENOENT;
    else err = SYSCTL_OUT(req, gOps.frame, gOps.frameLen);
    IOLockUnlock(gRunLock);
    return err;
}

int cameraStreamSysctl SYSCTL_HANDLER_ARGS
{
    int value = gStream.mode ? gStream.mode : gStream.lastError;
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr) return err;
    return streamControl(value);
}

int liveOut(struct sysctl_req *req, bool wait, uint32_t after);

/* The latest frame with its header. newp = a sequence number: wait up to 250 ms for a newer frame (EAGAIN if none came). */
int cameraLiveSysctl SYSCTL_HANDLER_ARGS
{
    if (!gRunLock || !gLadder || !gReadLock) return ENXIO;
    const size_t total = sizeof(x1e_cam_live_header) + kFrameBytes;
    if (req->oldptr == USER_ADDR_NULL) { req->oldidx = total; return 0; }
    if (req->oldlen < total) return ENOMEM;
    uint32_t after = 0;
    bool wait = false;
    if (req->newptr) {
        if (req->newlen != sizeof(after)) return EINVAL;
        const int e = SYSCTL_IN(req, &after, sizeof(after));
        if (e) return e;
        wait = true;
    }
    return liveOut(req, wait, after);
}

/*
 * Read-only stream interface for sandboxed readers (the CMIO extension runs under the system "cmioextension" profile, which
 * denies every sysctl write, measured on 27.3):
 *   debug.x1e_camera_next     read: starts the real-image stream if it is off, then waits up to 250 ms for a frame newer
 *                             than the newest one at the time of the call (EAGAIN if none came). A size query starts nothing.
 *   debug.x1e_camera_release  read: stops the stream (returns 0). Otherwise it stops X1E_CAM_IDLE_STOP_MS after the last read.
 */
int cameraNextSysctl SYSCTL_HANDLER_ARGS
{
    if (!gRunLock || !gLadder || !gReadLock) return ENXIO;
    if (req->newptr) return EPERM;
    const size_t total = sizeof(x1e_cam_live_header) + kFrameBytes;
    if (req->oldptr == USER_ADDR_NULL) { req->oldidx = total; return 0; }
    if (req->oldlen < total) return ENOMEM;
    IOLockLock(gRunLock);
    const bool running = gStream.threadAlive && !gStream.stopReq;
    if (running) gStream.lastReadMs = nowMs();
    uint32_t after = running && (gStream.parked || gLadder->st.latest >= 0) ? pubSeq() : 0u;
    IOLockUnlock(gRunLock);
    if (!running) {
        const int e = streamControl(1);
        if (e && e != EBUSY) return e;
    }
    return liveOut(req, true, after);
}

int cameraReleaseSysctl SYSCTL_HANDLER_ARGS
{
    if (req->newptr) return EPERM;
    int value = 0;
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || req->oldptr == USER_ADDR_NULL) return err;
    return streamControl(0);
}

/*
 * Shutter probe (read-only): input level of every TLMM pin Linux does not reserve (34-35, 44-47, 65 are secure-owned;
 * reading them can fault), as a hex bitmap gpio0 = bit 0 of the last digit, plus CFG/IO of gpio99 (DSDT CAMP: pull-up
 * shared input, the shutter candidate) and gpio110 (privacy LED). Toggle the shutter and diff two reads.
 */
/* Shutter state from gpio99 (needs the TLMM window): 1 closed, 0 open, -1 unknown. */
int shutterClosed()
{
    if (!gOps.mapped(Blk::Tlmm)) return -1;
    return (gOps.rd(Blk::Tlmm, tlmmPin(kGpioShutter) + kTlmmIo) & kTlmmIoIn) ? 0 : 1;
}

/* One black RAW10 row: every pixel = black level (64 = MSB 0x10, LSBs 0), packing padded with zeros. */
const uint8_t *blackRow()   /* gReadLock held; null if out of memory */
{
    static uint8_t *row = nullptr;
    if (!row) {
        row = static_cast<uint8_t *>(IOMalloc(kFrameStride));
        if (!row) return nullptr;
        for (uint32_t i = 0; i < kFrameStride; ++i)
            row[i] = i < kFrameWidth * 10u / 8u ? ((i % 5u) == 4u ? 0x00u : (uint8_t)kOvBlackMsb) : 0u;
    }
    return row;
}

int cameraShutterSysctl SYSCTL_HANDLER_ARGS
{
    if (req->newptr) return EPERM;
    if (!gRunLock) return ENXIO;
    IOLockLock(gRunLock);
    gOps.mapAll();
    int value = shutterClosed();
    IOLockUnlock(gRunLock);
    return sysctl_handle_int(oidp, &value, 0, req);
}

bool tlmmReserved(uint32_t g) { return (g >= 34u && g <= 35u) || (g >= 44u && g <= 47u) || g == 65u; }

int cameraPinsSysctl SYSCTL_HANDLER_ARGS
{
    static char buf[512];
    if (!gRunLock) return ENXIO;
    IOLockLock(gRunLock);
    gOps.mapAll();
    if (!gOps.mapped(Blk::Tlmm)) { IOLockUnlock(gRunLock); return ENXIO; }
    uint32_t words[8] = {};
    for (uint32_t g = 0; g < 239u; ++g) {
        if (tlmmReserved(g)) continue;
        if (gOps.rd(Blk::Tlmm, tlmmPin(g) + kTlmmIo) & kTlmmIoIn) words[g / 32u] |= 1u << (g % 32u);
    }
    const uint32_t c99 = gOps.rd(Blk::Tlmm, tlmmPin(99u) + kTlmmCfg), i99 = gOps.rd(Blk::Tlmm, tlmmPin(99u) + kTlmmIo);
    const uint32_t c110 = gOps.rd(Blk::Tlmm, tlmmPin(kGpioLed) + kTlmmCfg), i110 = gOps.rd(Blk::Tlmm, tlmmPin(kGpioLed) + kTlmmIo);
    IOLockUnlock(gRunLock);
    int n = snprintf(buf, sizeof(buf), "in=%08x%08x%08x%08x%08x%08x%08x%08x gpio99 cfg=%x io=%x gpio110 cfg=%x io=%x\n",
                     words[7], words[6], words[5], words[4], words[3], words[2], words[1], words[0], c99, i99, c110, i110);
    if (n < 0) n = 0;
    return SYSCTL_OUT(req, buf, (size_t)n + 1u);
}

int liveOut(struct sysctl_req *req, bool wait, uint32_t after)
{
    IOLockLock(gReadLock);
    IOLockLock(gRunLock);
    if (wait) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(250, kMillisecondScale, &deadline);
        while (gStream.mode && !gStream.stopReq && pubSeq() <= after)
            if (IOLockSleepDeadline(gRunLock, &gStream.frameNs, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    }
    int err = 0;
    if (!gStream.mode || gStream.stopReq) err = ENOENT;
    else if ((!gStream.parked && gLadder->st.latest < 0) || (wait && pubSeq() <= after)) err = EAGAIN;
    x1e_cam_live_header h{};
    const uint8_t *src = nullptr;
    if (!err) {
        const auto &st = gLadder->st;
        h.magic = X1E_CAM_LIVE_MAGIC;
        h.version = X1E_CAM_LIVE_VERSION;
        h.header_bytes = sizeof(h);
        h.seq = pubSeq();
        h.width = kFrameWidth;
        h.height = kFrameHeight;
        h.stride = kFrameStride;
        h.frame_bytes = kFrameBytes;
        h.bayer = X1E_CAM_BAYER_GRBG;
        h.black_level = kOvBlackMsb * 4u;
        h.exposure_lines = st.exposure;
        h.vts = st.vts;
        h.again_x16 = st.again;
        h.dgain_x1024 = st.dgain;
        h.mean16_r = st.mean16[0];
        h.mean16_g = st.mean16[1];
        h.mean16_b = st.mean16[2];
        h.clip_permille = st.clipPermille;
        h.ae_converged = st.aeConverged ? 1u : 0u;
        h.late_frames = st.late;
        h.timestamp_ns = gStream.frameNs;
        h.fps_x100 = gStream.fpsX100;
        h.mode = (uint32_t)gStream.mode;
        /* parked: the path (and the DMA window) is down, so the frame is black whatever the pin reads this instant */
        const int sh = gStream.parked ? 1 : shutterClosed();
        if (sh >= 0) h.shutter = X1E_CAM_SHUTTER_VALID | (sh ? X1E_CAM_SHUTTER_CLOSED : 0u);
        if (sh == 1) {  /* closed: no scene statistics either (they would still tell light from dark) */
            h.mean16_r = h.mean16_g = h.mean16_b = 0u;
            h.clip_permille = 0u;
        }
        ++gStream.readers;
        gStream.lastReadMs = nowMs();
        if (!gStream.parked) {
            gStream.busySlot = st.latest;
            src = gOps.dmaVa() + (uint32_t)st.latest * kFrameSlot;
        }
    }
    IOLockUnlock(gRunLock);
    if (!err) {
        err = SYSCTL_OUT(req, &h, sizeof(h));
        if (!src || (h.shutter & X1E_CAM_SHUTTER_CLOSED)) {
            /* the shutter is closed: the sensor's data never leaves the kernel */
            const uint8_t *row = blackRow();
            if (!row && !err) err = ENOMEM;
            for (uint32_t y = 0; !err && y < kFrameHeight; ++y) err = SYSCTL_OUT(req, row, kFrameStride);
        } else if (!err) {
            err = SYSCTL_OUT(req, src, kFrameBytes);
        }
        IOLockLock(gRunLock);
        gStream.busySlot = -1;
        if (--gStream.readers == 0u) IOLockWakeup(gRunLock, &gStream.readers, false);
        IOLockUnlock(gRunLock);
    }
    IOLockUnlock(gReadLock);
    return err;
}

void autoThread(void *arg, wait_result_t)
{
    thread_set_thread_name(current_thread(), "x1e-camera");
    IOSleep(10000);
    const unsigned level = (unsigned)(uintptr_t)arg;
    IOLog("[x1e-cam] auto level %u: %d\n", level, runLevel(level));
}

bool gSysctlsRegistered = false;

} // namespace

SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraSysctl, "I",
                  "X1E camera ladder trigger (1=survey, 2=chip id, 3=one frame), up to boot-arg x1e-camera");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera_status,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraStatusSysctl, "A",
                  "X1E camera ladder last report");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera_opts,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraOptsSysctl, "I",
                  "X1E camera level 3 options (1 real image, 2 wrapper path, 4 no write master, bits 4-5 pattern)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera_stream,
                  CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraStreamSysctl, "I",
                  "X1E camera level 4 stream (1 real image, 2 colour bars, 0 stop; read: mode or last error)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera_live,
                  CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraLiveSysctl, "S",
                  "X1E camera latest streamed frame: x1e_cam_live_header + MIPI RAW10 (newp: wait for seq > value)");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera_next,
                  CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraNextSysctl, "S",
                  "X1E camera next frame (read-only; starts the real-image stream if off): x1e_cam_live_header + RAW10");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera_release,
                  CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraReleaseSysctl, "I",
                  "X1E camera: reading stops the stream");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera_shutter,
                  CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraShutterSysctl, "I",
                  "X1E camera shutter switch (gpio99): 1 closed, 0 open, -1 unknown");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera_pins,
                  CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraPinsSysctl, "A",
                  "X1E camera shutter probe: TLMM input bitmap + gpio99/gpio110 registers");
SYSCTL_OID_MANUAL(_debug, OID_AUTO, x1e_camera_frame,
                  CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
                  nullptr, 0, cameraFrameSysctl, "S",
                  "X1E camera last level 3 frame (MIPI RAW10)");

class X1ECamera : public IOService {
    OSDeclareDefaultStructors(X1ECamera)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

OSDefineMetaClassAndStructors(X1ECamera, IOService)

bool X1ECamera::start(IOService *provider)
{
    if (!IOService::start(provider)) return false;
    PE_parse_boot_argn("x1e-camera", &gAllowed, sizeof(gAllowed));
    uint32_t autoLevel = 0;
    PE_parse_boot_argn("x1e-camera-auto", &autoLevel, sizeof(autoLevel));
    if (gAllowed > 3u) gAllowed = 3u;
    PE_parse_boot_argn("x1e-camera-opts", &gOpts, sizeof(gOpts));
    if (!gRunLock) gRunLock = IOLockAlloc();
    if (!gReadLock) gReadLock = IOLockAlloc();
    if (!gLadder) gLadder = new Ladder<KernelOps>(gOps);
    if (!gSysctlsRegistered) {
        sysctl_register_oid(&sysctl__debug_x1e_camera);
        sysctl_register_oid(&sysctl__debug_x1e_camera_status);
        sysctl_register_oid(&sysctl__debug_x1e_camera_opts);
        sysctl_register_oid(&sysctl__debug_x1e_camera_frame);
        sysctl_register_oid(&sysctl__debug_x1e_camera_stream);
        sysctl_register_oid(&sysctl__debug_x1e_camera_live);
        sysctl_register_oid(&sysctl__debug_x1e_camera_next);
        sysctl_register_oid(&sysctl__debug_x1e_camera_release);
        sysctl_register_oid(&sysctl__debug_x1e_camera_pins);
        sysctl_register_oid(&sysctl__debug_x1e_camera_shutter);
        gSysctlsRegistered = true;
    }
    setName("X1ECamera");
    setProperty("X1ECameraAllowed", (unsigned long long)gAllowed, 32);
    gService = this;
    registerService();
    IOLog("[x1e-cam] X1ECamera registered (x1e-camera=%u, auto=%u)\n", gAllowed, autoLevel);
    if (autoLevel >= 1u && autoLevel <= gAllowed) {
        thread_t th = THREAD_NULL;
        if (kernel_thread_start(autoThread, (void *)(uintptr_t)autoLevel, &th) == KERN_SUCCESS && th != THREAD_NULL)
            thread_deallocate(th);
    }
    return true;
}

void X1ECamera::stop(IOService *provider)
{
    if (gService == this) gService = nullptr;
    IOService::stop(provider);
}

extern "C" kern_return_t x1e_camera_start(kmod_info_t *, void *) { return KERN_SUCCESS; }
extern "C" kern_return_t x1e_camera_stop(kmod_info_t *, void *) { return KERN_SUCCESS; }
