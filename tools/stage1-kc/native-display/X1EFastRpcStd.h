/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EFastRpcStd.h: Clean-room Qualcomm FastRPC SMQ v2 + apps_std reverse file
 * service for X1E80100 (Lenovo Yoga Slim 7x) ADSP sensors PD (msm/adsp/sensor_pd).
 *
 * Adapted from BSD-2-Clause-Patent UniXNU-j716f/package/sensors/J716fSlpiProbe.cpp
 * and X1EUsbXhci.cpp's hardware-verified APPS SMMU (0x15000000) Stage-1 setup:
 *   - Routes ADSP FastRPC compute-cb@3 streams (SID 0x1003 mask 0x80, SID 0x1063)
 *     into a dynamically allocated free APPS SMMU Context Bank with a 2 MiB
 *     WB-IS Stage-1 mapping at 32-bit IOVA 0x10000000 (DMA IOVA = (3<<32)|0x10000000).
 *   - Serves /vendor/etc/sensors/sns_reg_config and config JSONs
 *     read-only from /private/var/firmware/qcom/x1e80100/LENOVO/83ED/sensors/ via X1EAdspFw.c.
 *   - Serves /sys/devices/soc0 entries virtually (CRD, soc_id=555, X1E80100).
 *   - Serves /persist/sensors/registry and /mnt/vendor/persist/sensors/registry from
 *     a read-only pre-parsed Windows FastRPC persist tree at kPersistRoRoot, layered
 *     under a volatile in-RAM writable overlay (supports fopen rb/wb/ab/r+, fwrite,
 *     frename, fremove, opendir/readdir, stat). Writes never touch disk.
 *   - Directory listings for host persist directories come from per-directory
 *     .dirlist manifests under kPersistListRoot, merged with RAM-overlay entries.
 */
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <stdint.h>
#include <string.h>

extern "C" {
#include "QcomGlink.h"
#include "X1EFastRpcCore.h"
extern int x1e_adsp_fw_open(const char *path, void **handle, uint64_t *size);
extern int x1e_adsp_fw_read(void *handle, uint64_t offset, void *to, size_t length);
extern void x1e_adsp_fw_close(void *handle);
}

#include "X1ESensorSnapshot.h"

namespace x1e_frpc {

static constexpr uint64_t kAppsSmmuPhys   = 0x15000000ULL;
static constexpr uint64_t kAppsSmmuBytes  = 0x00100000ULL;
static constexpr uint32_t kFrpcSidPosVal  = 3u;            // compute-cb@3 reg = 3
static constexpr uint64_t kFrpcIovaBase32 = 0x10000000ULL; // 2 MiB aligned in 32-bit IOVA
static constexpr uint32_t kFrpcDmaBytes   = 2u * 1024u * 1024u;
static constexpr uint32_t kFrpcInWireCap  = 16384u;
static constexpr uint32_t kFrpcOutWireCap = 65536u;

static constexpr uint32_t kMaxFds         = 32u;
static constexpr uint32_t kMaxDirs        = 8u;
static constexpr uint32_t kMaxRamFiles    = 1024u;
static constexpr uint32_t kMaxRamFileSize = 32768u;
static constexpr uint32_t kMaxDirEntries  = 512u;
static constexpr uint32_t kListenerBusyMs = 250u;  // the DSP's file calls come in bursts: look every 1 ms this long
static constexpr uint32_t kListenerIdleMs = 1000u; // then sleep until a message arrives, or at most this long

static constexpr const char *kSensorFwRoot   = "/private/var/firmware/qcom/x1e80100/LENOVO/83ED/sensors";
static constexpr const char *kPersistRoRoot = "/private/var/firmware/qcom/x1e80100/LENOVO/83ED/persist";
static constexpr const char *kPersistListRoot = "/private/var/firmware/qcom/x1e80100/LENOVO/83ED/persist-list";

struct RamFile {
    bool     used;
    char     path[160];
    uint8_t *data;
    uint32_t size;
    uint32_t cap;
};

struct OpenFd {
    bool     used;
    uint8_t  kind;     // 1=file_snapshot, 2=const_mem, 3=ram_rw
    uint8_t *snapshot;
    uint64_t size;
    uint64_t pos;
    const uint8_t *constPtr;
    int      ramIdx;
    bool     writable;
};

struct OpenDir {
    bool     used;
    uint32_t count;
    uint32_t idx;
    char     names[kMaxDirEntries][96];
};

struct State {
    IOLock *lock = nullptr;
    QcomGlink *glink = nullptr;
    IOLock *glinkLock = nullptr;
    void (*pumpGlinkLocked)(void *ctx) = nullptr;
    void *pumpCtx = nullptr;

    QcomGlinkChannel *ch = nullptr;
    uint8_t rxStorage[4096] __attribute__((aligned(8)));
    volatile bool chOpen = false;
    volatile bool running = false;
    volatile bool threadStarted = false;
    volatile bool autoStartEnabled = false;
    volatile bool sessionHeld = false; // the DSP still holds an earlier session and takes no new one until it restarts

    // SMMU + DMA
    bool smmuReady = false;
    uint32_t smmuBank = 0xFFFFFFFFu;
    uint32_t smmuSlot0 = 0xFFFFFFFFu;
    uint32_t smmuSlot1 = 0xFFFFFFFFu;
    IOBufferMemoryDescriptor *ptL1 = nullptr;
    IOBufferMemoryDescriptor *ptL2 = nullptr;
    IOBufferMemoryDescriptor *ptL3 = nullptr;
    IOBufferMemoryDescriptor *dmaMem = nullptr;
    uint8_t *dmaVa = nullptr;
    uint64_t dmaPa = 0;
    uint64_t dmaIova = 0;

    // Pending GLINK response handshake
    volatile bool rspReady = false;
    X1EFrpcRsp lastRsp = {};
    uint32_t seq = 1u;
    uint32_t pd = X1E_FRPC_PD_SENSORS;

    // Buffers for reverse RPC (heap-allocated once when started)
    uint8_t *inWire = nullptr;
    uint8_t *outWire = nullptr;

    // Virtual + VFS + RAM overlay tables (heap-allocated on demand to keep kext __DATA tiny)
    OpenFd *fds = nullptr;       // array[kMaxFds]
    OpenDir *dirs = nullptr;     // array[kMaxDirs]
    RamFile *ramFiles = nullptr; // array[kMaxRamFiles]
    uint32_t ramFileCount = 0u;

    // Telemetry
    int32_t stage = 0; // 0=idle, 1=smmu, 2=attached, 3=reg, 4=init2, 5=looping
    int32_t lastErr = 0;
    uint32_t calls = 0;
    uint32_t opensOk = 0;
    uint32_t opensMiss = 0;
    uint32_t hostOpens = 0;
    uint32_t hostDirs = 0;
    uint32_t hostFailed = 0;
    uint32_t writesOk = 0;
    uint32_t txCount = 0;
    uint32_t rxCount = 0;
    char lastPath[96] = {};
    char firstMiss[96] = {};
};

static State gFrpc = {};

static inline void cleanCache(const void *start, size_t len)
{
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

static uint32_t nowMs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return static_cast<uint32_t>(ns / 1000000ULL);
}

// Allocate 2 MiB contiguous DMA buffer + program APPS SMMU (0x15000000) Stage-1
// Context Bank for SID 0x1003 (mask 0x80) and SID 0x1063 (mask 0x0).
static int setupSmmuAndDma()
{
    if (gFrpc.smmuReady && gFrpc.dmaVa)
        return 0;

    if (!gFrpc.dmaMem) {
        gFrpc.dmaMem = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) |
            static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
            static_cast<IOOptionBits>(kIOMemoryMapperNone),
            kFrpcDmaBytes, 4096u);
        if (!gFrpc.dmaMem)
            return -12;
        gFrpc.dmaVa = static_cast<uint8_t *>(gFrpc.dmaMem->getBytesNoCopy());
        IOByteCount segLen = 0;
        gFrpc.dmaPa = static_cast<uint64_t>(gFrpc.dmaMem->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone));
        if (!gFrpc.dmaVa || !gFrpc.dmaPa || (gFrpc.dmaPa & 0xFFFULL) != 0ULL || segLen < kFrpcDmaBytes) {
            IOLog("[x1e-fastrpc] DMA alloc invalid pa=0x%llx seg=%llu\n",
                  (unsigned long long)gFrpc.dmaPa, (unsigned long long)segLen);
            return -12;
        }
        bzero(gFrpc.dmaVa, kFrpcDmaBytes);
        cleanCache(gFrpc.dmaVa, kFrpcDmaBytes);
    }

    // Allocate 3 x 4 KiB page tables (L1, L2, L3) below 64 GiB
    auto allocPt = [](IOBufferMemoryDescriptor *&desc, uint64_t *&va, uint64_t &pa) -> bool {
        if (!desc) {
            desc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task,
                static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
                4096u, 0x0000000FFFFFF000ULL);
        }
        if (!desc) return false;
        va = reinterpret_cast<uint64_t *>(desc->getBytesNoCopy());
        pa = static_cast<uint64_t>(desc->getPhysicalAddress());
        if (!va || !pa) return false;
        bzero(va, 4096u);
        return true;
    };

    uint64_t *l1Va = nullptr, *l2Va = nullptr, *l3Va = nullptr;
    uint64_t l1Pa = 0, l2Pa = 0, l3Pa = 0;
    if (!allocPt(gFrpc.ptL1, l1Va, l1Pa) ||
        !allocPt(gFrpc.ptL2, l2Va, l2Pa) ||
        !allocPt(gFrpc.ptL3, l3Va, l3Pa)) {
        return -12;
    }

    // L1[0] (0..1 GiB) -> L2; L2[128] (0x10000000..0x10200000) -> L3; L3[0..511] -> dmaPa + i*4K
    l1Va[0] = (l2Pa & ~0xFFFULL) | 0x3ULL;
    l2Va[kFrpcIovaBase32 >> 21] = (l3Pa & ~0xFFFULL) | 0x3ULL;
    for (uint32_t i = 0; i < (kFrpcDmaBytes / 4096u); ++i) {
        // 4K Page: AttrIndx=0 (MAIR0=0xFF WB-RWA), AP=RW(01), SH=IS(11), AF=1, Page(11) => 0x743
        l3Va[i] = ((gFrpc.dmaPa + static_cast<uint64_t>(i) * 4096ULL) & ~0xFFFULL) | 0x743ULL;
    }
    cleanCache(l3Va, 4096u);
    cleanCache(l2Va, 4096u);
    cleanCache(l1Va, 4096u);

    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(kAppsSmmuPhys, kAppsSmmuBytes, kIODirectionInOut);
    if (!md) return -12;
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    md->release();
    if (!map) return -12;

    volatile uint32_t *smmu = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
    const uint32_t idr0 = mmioRd32(smmu, 0x20u);
    const uint32_t idr1 = mmioRd32(smmu, 0x24u);
    const uint32_t idr2 = mmioRd32(smmu, 0x28u);
    const uint32_t groups = idr0 & 0xFFu;
    const uint32_t banks  = idr1 & 0xFFu;
    const uint32_t pages  = 1u << (((idr1 >> 28) & 7u) + 1u);
    const uint32_t pgSz   = (idr1 & (1u << 31)) ? 65536u : 4096u;
    if (!(idr0 & (1u << 30)) || !(idr2 & (1u << 12)) || groups == 0u || groups > 128u ||
        banks < 2u || banks > 128u || (uint64_t)(pages + banks) * pgSz > kAppsSmmuBytes) {
        IOLog("[x1e-fastrpc] SMMU unsupported geometry g=%u b=%u p=%u sz=%u\n", groups, banks, pages, pgSz);
        map->release();
        return -19;
    }

    // Track used Context Banks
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

    uint32_t bank = 0xFFFFFFFFu;
    for (int b = static_cast<int>(banks) - 1; b >= 1; --b) {
        if ((usedBanks[b / 64] >> (b % 64)) & 1ULL) continue;
        const uint32_t cbOff = (pages + static_cast<uint32_t>(b)) * pgSz;
        if (mmioRd32(smmu, cbOff + 0x00u) & 1u) continue; // already enabled
        bank = static_cast<uint32_t>(b);
        break;
    }
    if (bank == 0xFFFFFFFFu) {
        IOLog("[x1e-fastrpc] SMMU no free Context Bank\n");
        map->release();
        return -28;
    }

    const uint32_t cbOff = (pages + bank) * pgSz;
    const uint32_t asid = bank & 0xFFu;
    mmioWr32(smmu, 0x1800u + 4u * bank, 1u);                // CBA2R: VA64=1
    mmioWr32(smmu, 0x1000u + 4u * bank, 0x0001F300u);       // CBAR: Stage-1 + S2 bypass
    mmioWr32(smmu, cbOff + 0x00u, 0u);                      // SCTLR = 0
    mmioWr32(smmu, cbOff + 0x38u, 0x000000FFu);             // MAIR0[0] = 0xFF (WB-RWA)
    mmioWr32(smmu, cbOff + 0x3Cu, 0u);                      // MAIR1 = 0
    mmioWr32(smmu, cbOff + 0x10u, 0x00038001u);             // TCR2: PASIZE=36b, AS=1, SEP=111
    mmioWr32(smmu, cbOff + 0x30u, 0x0080351Cu);             // TCR: T0SZ=28 (64 GiB), WB-RWA, IS, 4K, EPD1=1
    mmioWr32(smmu, cbOff + 0x20u, static_cast<uint32_t>(l1Pa & 0xFFFFFFFFu));
    mmioWr32(smmu, cbOff + 0x24u, static_cast<uint32_t>(l1Pa >> 32) | (asid << 16));
    mmioWr32(smmu, cbOff + 0x28u, 0u);
    mmioWr32(smmu, cbOff + 0x2Cu, asid << 16);
    mmioWr32(smmu, cbOff + 0x34u, 0u);
    mmioWr32(smmu, cbOff + 0x58u, 0xFFFFFFFFu);             // Clear FSR
    mmioWr32(smmu, cbOff + 0x618u, 0xFFFFFFFFu);            // TLBIALL
    mmioWr32(smmu, cbOff + 0x7F0u, 0xFFFFFFFFu);            // TLBSYNC
    for (int i = 0; i < 1000 && (mmioRd32(smmu, cbOff + 0x7F4u) & 1u); ++i) IODelay(1);
    mmioWr32(smmu, cbOff + 0x00u, 0x00001027u);             // SCTLR: M=1, TRE=1, AFE=1, CFRE=1

    // Route compute-cb@3 streams: {SID=0x1003, MASK=0x80} and {SID=0x1063, MASK=0x0}
    const struct { uint16_t sid; uint16_t mask; } kStreams[2] = {
        {0x1003u, 0x0080u},
        {0x1063u, 0x0000u},
    };
    uint32_t slots[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    for (uint32_t s = 0; s < 2u; ++s) {
        uint32_t slot = 0xFFFFFFFFu, freeSlot = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < groups; ++i) {
            const uint32_t smr = mmioRd32(smmu, 0x800u + 4u * i);
            if (!(smr & 0x80000000u)) {
                if (freeSlot == 0xFFFFFFFFu) freeSlot = i;
                continue;
            }
            const uint16_t id = static_cast<uint16_t>(smr & 0x7FFFu);
            const uint16_t mk = static_cast<uint16_t>((smr >> 16) & 0x7FFFu);
            if (((id ^ kStreams[s].sid) & static_cast<uint16_t>(~(mk | kStreams[s].mask))) == 0u) {
                slot = i;
                break;
            }
        }
        if (slot == 0xFFFFFFFFu) slot = freeSlot;
        if (slot == 0xFFFFFFFFu) {
            IOLog("[x1e-fastrpc] SMMU no SMR slot for SID 0x%x\n", kStreams[s].sid);
            map->release();
            return -28;
        }
        const uint32_t oldSmr = mmioRd32(smmu, 0x800u + 4u * slot);
        const uint32_t oldS2cr = mmioRd32(smmu, 0xC00u + 4u * slot);
        mmioWr32(smmu, 0xC00u + 4u * slot, bank & 0xFFu);
        mmioWr32(smmu, 0x800u + 4u * slot,
                 0x80000000u | (static_cast<uint32_t>(kStreams[s].mask) << 16) | kStreams[s].sid);
        IOLog("[x1e-fastrpc] SMMU SID 0x%x/0x%x -> slot[%u] CB[%u] (old %#x/%#x -> new %#x/%#x)\n",
              kStreams[s].sid, kStreams[s].mask, slot, bank, oldSmr, oldS2cr,
              mmioRd32(smmu, 0x800u + 4u * slot), mmioRd32(smmu, 0xC00u + 4u * slot));
        slots[s] = slot;
    }

    mmioWr32(smmu, 0x68u, 0xFFFFFFFFu); // TLBIALLNSNH
    mmioWr32(smmu, 0x70u, 0xFFFFFFFFu); // TLBGSYNC
    for (int i = 0; i < 1000 && (mmioRd32(smmu, 0x74u) & 1u); ++i) IODelay(1);

    map->release();

    gFrpc.smmuBank = bank;
    gFrpc.smmuSlot0 = slots[0];
    gFrpc.smmuSlot1 = slots[1];
    gFrpc.dmaIova = (static_cast<uint64_t>(kFrpcSidPosVal) << 32) | kFrpcIovaBase32;
    gFrpc.smmuReady = true;
    gFrpc.stage = 1;
    IOLog("[x1e-fastrpc] SMMU CB[%u] ready: dmaPa=0x%llx dmaIova=0x%llx (2 MiB)\n",
          bank, (unsigned long long)gFrpc.dmaPa, (unsigned long long)gFrpc.dmaIova);
    return 0;
}

// ---- Path normalization & hybrid VFS / virtual soc0 / RAM persist backend ----

static bool startsWith(const char *s, const char *p)
{
    while (*p) {
        if (*s++ != *p++) return false;
    }
    return true;
}

static bool containsSub(const char *hay, const char *ndl)
{
    if (!hay || !ndl) return false;
    if (!*ndl) return true;
    for (const char *h = hay; *h; ++h) {
        const char *a = h, *b = ndl;
        while (*a && *b && *a == *b) { ++a; ++b; }
        if (!*b) return true;
    }
    return false;
}

static bool isPersistPath(const char *path, char *normOut, size_t normCap)
{
    if (!path || !normOut || normCap == 0u) return false;
    const char *rel = nullptr;
    if (strcmp(path, "/mnt/vendor/persist") == 0 || strcmp(path, "/mnt/vendor/persist/") == 0)
        rel = "";
    else if (startsWith(path, "/mnt/vendor/persist/")) rel = path + 20;
    else if (strcmp(path, "/persist") == 0 || strcmp(path, "/persist/") == 0)
        rel = "";
    else if (startsWith(path, "/persist/")) rel = path + 9;
    else if (strcmp(path, "persist") == 0 || strcmp(path, "persist/") == 0)
        rel = "";
    else if (startsWith(path, "persist/")) rel = path + 8;
    else return false;
    while (*rel == '/') ++rel;
    if (!*rel) snprintf(normOut, normCap, "/persist");
    else snprintf(normOut, normCap, "/persist/%s", rel);
    size_t n = strlen(normOut);
    while (n > 1u && normOut[n - 1u] == '/') normOut[--n] = '\0';
    return true;
}

static bool mapPersistRoPath(const char *normPath, char *hostOut, size_t cap)
{
    if (!normPath || !hostOut || cap == 0u) return false;
    if (strcmp(normPath, "/persist") == 0) {
        snprintf(hostOut, cap, "%s", kPersistRoRoot);
        return true;
    }
    if (!startsWith(normPath, "/persist/")) return false;
    const char *rel = normPath + 9;
    if (!*rel || containsSub(rel, "..")) return false;
    snprintf(hostOut, cap, "%s/%s", kPersistRoRoot, rel);
    return true;
}

static bool mapPersistListPath(const char *normPath, char *listOut, size_t cap)
{
    if (!normPath || !listOut || cap == 0u) return false;
    if (strcmp(normPath, "/persist") == 0) {
        snprintf(listOut, cap, "%s/.dirlist", kPersistListRoot);
        return true;
    }
    if (!startsWith(normPath, "/persist/")) return false;
    const char *rel = normPath + 9;
    if (!*rel || containsSub(rel, "..")) return false;
    snprintf(listOut, cap, "%s/%s/.dirlist", kPersistListRoot, rel);
    return true;
}

static bool isKnownPersistDir(const char *normPath)
{
    return normPath &&
           (strcmp(normPath, "/persist") == 0 ||
            strcmp(normPath, "/persist/sensors") == 0 ||
            strcmp(normPath, "/persist/sensors/registry") == 0 ||
            strcmp(normPath, "/persist/sensors/registry/registry") == 0);
}

static const char *lookupSoc0Virtual(const char *path)
{
    if (!startsWith(path, "/sys/devices/soc0/")) return nullptr;
    const char *f = path + 18;
    if (strcmp(f, "hw_platform") == 0)          return "CRD\n";
    if (strcmp(f, "soc_id") == 0)               return "555\n";
    if (strcmp(f, "machine") == 0)              return "X1E80100\n";
    if (strcmp(f, "family") == 0)               return "Snapdragon\n";
    if (strcmp(f, "platform_subtype") == 0)     return "0\n";
    if (strcmp(f, "platform_subtype_id") == 0)  return "0\n";
    if (strcmp(f, "platform_version") == 0)     return "65536\n";
    if (strcmp(f, "revision") == 0)             return "1.0\n";
    return nullptr;
}

static bool mapSensorRoPath(const char *path, char *hostOut, size_t cap)
{
    const char *rel = nullptr;
    if (startsWith(path, "/vendor/etc/sensors/config/")) rel = path + 27;
    else if (startsWith(path, "/odm/etc/sensors/config/")) rel = path + 24;
    else if (startsWith(path, "/vendor/etc/sensors/")) rel = path + 20;
    else if (startsWith(path, "/etc/sensors/config/")) rel = path + 20;
    else if (startsWith(path, "/etc/sensors/")) rel = path + 13;
    else if (path[0] != '/') rel = path;
    else return false;
    while (*rel == '/') ++rel;
    if (!*rel || containsSub(rel, "..")) return false;
    snprintf(hostOut, cap, "%s/%s", kSensorFwRoot, rel);
    return true;
}

static int findRamFile(const char *normPath)
{
    if (!gFrpc.ramFiles) return -1;
    for (uint32_t i = 0; i < kMaxRamFiles; ++i) {
        if (gFrpc.ramFiles[i].used && strcmp(gFrpc.ramFiles[i].path, normPath) == 0)
            return static_cast<int>(i);
    }
    return -1;
}

static int createOrResetRamFile(const char *normPath, bool truncate)
{
    if (!gFrpc.ramFiles) return -1;
    int idx = findRamFile(normPath);
    if (idx >= 0) {
        if (truncate) gFrpc.ramFiles[idx].size = 0u;
        return idx;
    }
    for (uint32_t i = 0; i < kMaxRamFiles; ++i) {
        if (!gFrpc.ramFiles[i].used) {
            gFrpc.ramFiles[i].used = true;
            strlcpy(gFrpc.ramFiles[i].path, normPath, sizeof(gFrpc.ramFiles[i].path));
            gFrpc.ramFiles[i].size = 0u;
            if (!gFrpc.ramFiles[i].data) {
                gFrpc.ramFiles[i].data = static_cast<uint8_t *>(IOMallocZero(4096u));
                gFrpc.ramFiles[i].cap = gFrpc.ramFiles[i].data ? 4096u : 0u;
            }
            if (!gFrpc.ramFiles[i].data) {
                gFrpc.ramFiles[i].used = false;
                return -1;
            }
            gFrpc.ramFileCount++;
            return static_cast<int>(i);
        }
    }
    return -1;
}

static void discardRamFile(int ridx)
{
    if (!gFrpc.ramFiles || ridx < 0 || ridx >= static_cast<int>(kMaxRamFiles)) return;
    RamFile &rf = gFrpc.ramFiles[ridx];
    if (rf.data) IOFree(rf.data, rf.cap);
    bzero(&rf, sizeof(rf));
    if (gFrpc.ramFileCount) gFrpc.ramFileCount--;
}

static bool loadHostFileIntoRam(const char *hostPath, int ridx)
{
    if (!hostPath || !gFrpc.ramFiles || ridx < 0 || ridx >= static_cast<int>(kMaxRamFiles))
        return false;
    void *vh = nullptr;
    uint64_t sz = 0;
    if (x1e_adsp_fw_open(hostPath, &vh, &sz) != 0 || !vh)
        return false;
    RamFile &rf = gFrpc.ramFiles[ridx];
    if (sz > kMaxRamFileSize) {
        x1e_adsp_fw_close(vh);
        return false;
    }
    if (sz > rf.cap) {
        uint32_t newCap = rf.cap ? rf.cap : 4096u;
        while (newCap < sz) newCap *= 2u;
        if (newCap > kMaxRamFileSize) newCap = kMaxRamFileSize;
        uint8_t *nb = static_cast<uint8_t *>(IOMallocZero(newCap));
        if (!nb) {
            x1e_adsp_fw_close(vh);
            return false;
        }
        if (rf.data) IOFree(rf.data, rf.cap);
        rf.data = nb;
        rf.cap = newCap;
    }
    if (sz > 0u) {
        if (!rf.data || x1e_adsp_fw_read(vh, 0, rf.data, static_cast<size_t>(sz)) != 0) {
            x1e_adsp_fw_close(vh);
            rf.size = 0u;
            return false;
        }
    }
    rf.size = static_cast<uint32_t>(sz);
    x1e_adsp_fw_close(vh);
    return true;
}

static int allocFdSlot()
{
    for (uint32_t i = 1; i < kMaxFds; ++i) {
        if (!gFrpc.fds[i].used) {
            bzero(&gFrpc.fds[i], sizeof(gFrpc.fds[i]));
            gFrpc.fds[i].used = true;
            return static_cast<int>(i);
        }
    }
    return -1;
}

// The DSP may never send fclose, so the vnode is released before this returns. Consumes the handle.
static int openSnapshot(void *vh, uint64_t size)
{
    uint8_t *bytes = snapshotSensorFile(vh, size);
    const int fd = bytes ? allocFdSlot() : -1;
    if (fd < 0) {
        if (bytes) IOFree(bytes, static_cast<size_t>(size));
        gFrpc.hostFailed++;
        return -1;
    }
    gFrpc.fds[fd].kind = 1u;
    gFrpc.fds[fd].snapshot = bytes;
    gFrpc.fds[fd].size = size;
    gFrpc.hostOpens++;
    gFrpc.opensOk++;
    return fd;
}

static int opsOpenFile(void *, const char *path, const char *mode)
{
    if (!path || !mode) return -1;
    strlcpy(gFrpc.lastPath, path, sizeof(gFrpc.lastPath));
    const bool wantWrite = (strchr(mode, 'w') != nullptr || strchr(mode, 'a') != nullptr || strchr(mode, '+') != nullptr);

    // 1. Virtual /sys/devices/soc0/*
    if (const char *v = lookupSoc0Virtual(path)) {
        int fd = allocFdSlot();
        if (fd < 0) return -1;
        gFrpc.fds[fd].kind = 2u;
        gFrpc.fds[fd].constPtr = reinterpret_cast<const uint8_t *>(v);
        gFrpc.fds[fd].size = strlen(v);
        gFrpc.opensOk++;
        return fd;
    }

    // 2. Host read-only persist tree layered under a volatile RAM overlay:
    //    reads prefer RAM, then kPersistRoRoot; any write mode uses RAM (copy-on-open
    //    for r+/a on an existing host file).
    char norm[160];
    if (isPersistPath(path, norm, sizeof(norm))) {
        int ridx = -1;
        if (wantWrite) {
            const bool trunc = (strchr(mode, 'w') != nullptr);
            ridx = findRamFile(norm);
            if (ridx < 0) {
                ridx = createOrResetRamFile(norm, trunc);
                if (ridx >= 0 && !trunc) {
                    char hostPath[256];
                    if (mapPersistRoPath(norm, hostPath, sizeof(hostPath)) &&
                        !loadHostFileIntoRam(hostPath, ridx)) {
                        discardRamFile(ridx);
                        gFrpc.opensMiss++;
                        if (!gFrpc.firstMiss[0]) strlcpy(gFrpc.firstMiss, path, sizeof(gFrpc.firstMiss));
                        return -1;
                    }
                }
            } else if (trunc) {
                gFrpc.ramFiles[ridx].size = 0u;
            }
            if (ridx < 0) {
                gFrpc.opensMiss++;
                if (!gFrpc.firstMiss[0]) strlcpy(gFrpc.firstMiss, path, sizeof(gFrpc.firstMiss));
                return -1;
            }
            int fd = allocFdSlot();
            if (fd < 0) return -1;
            gFrpc.fds[fd].kind = 3u;
            gFrpc.fds[fd].ramIdx = ridx;
            gFrpc.fds[fd].writable = true;
            gFrpc.fds[fd].pos = (strchr(mode, 'a') != nullptr) ? gFrpc.ramFiles[ridx].size : 0u;
            gFrpc.opensOk++;
            return fd;
        }

        ridx = findRamFile(norm);
        if (ridx >= 0) {
            int fd = allocFdSlot();
            if (fd < 0) return -1;
            gFrpc.fds[fd].kind = 3u;
            gFrpc.fds[fd].ramIdx = ridx;
            gFrpc.fds[fd].writable = false;
            gFrpc.fds[fd].pos = 0u;
            gFrpc.opensOk++;
            return fd;
        }

        char hostPath[256];
        if (mapPersistRoPath(norm, hostPath, sizeof(hostPath))) {
            void *vh = nullptr;
            uint64_t sz = 0;
            if (x1e_adsp_fw_open(hostPath, &vh, &sz) == 0 && vh) {
                return openSnapshot(vh, sz);
            }
        }
        gFrpc.opensMiss++;
        if (!gFrpc.firstMiss[0]) strlcpy(gFrpc.firstMiss, path, sizeof(gFrpc.firstMiss));
        return -1;
    }

    // 3. Read-only VFS mapped to /private/var/firmware/.../sensors/
    char hostPath[256];
    if (!wantWrite && mapSensorRoPath(path, hostPath, sizeof(hostPath))) {
        void *vh = nullptr;
        uint64_t sz = 0;
        if (x1e_adsp_fw_open(hostPath, &vh, &sz) == 0 && vh) {
            return openSnapshot(vh, sz);
        }
    }

    gFrpc.opensMiss++;
    if (!gFrpc.firstMiss[0]) strlcpy(gFrpc.firstMiss, path, sizeof(gFrpc.firstMiss));
    return -1;
}

static int opsCloseFile(void *, int fd)
{
    if (fd <= 0 || fd >= static_cast<int>(kMaxFds) || !gFrpc.fds[fd].used) return -1;
    if (gFrpc.fds[fd].kind == 1u && gFrpc.fds[fd].snapshot)
        IOFree(gFrpc.fds[fd].snapshot, static_cast<size_t>(gFrpc.fds[fd].size));
    bzero(&gFrpc.fds[fd], sizeof(gFrpc.fds[fd]));
    return 0;
}

static int opsReadFile(void *, int fd, uint8_t *dst, uint32_t cap, uint32_t *outRead, int *outEof)
{
    if (fd <= 0 || fd >= static_cast<int>(kMaxFds) || !gFrpc.fds[fd].used || !outRead || !outEof) return -1;
    OpenFd &f = gFrpc.fds[fd];
    uint64_t fsz = (f.kind == 3u) ? gFrpc.ramFiles[f.ramIdx].size : f.size;
    if (f.pos >= fsz) {
        *outRead = 0u;
        *outEof = 1;
        return 0;
    }
    uint64_t avail = fsz - f.pos;
    uint32_t want = (avail < cap) ? static_cast<uint32_t>(avail) : cap;
    if (want > 0u) {
        if (f.kind == 1u) {
            if (!f.snapshot) return -1;
            memcpy(dst, f.snapshot + f.pos, want);
        } else if (f.kind == 2u) {
            memcpy(dst, f.constPtr + f.pos, want);
        } else if (f.kind == 3u) {
            memcpy(dst, gFrpc.ramFiles[f.ramIdx].data + f.pos, want);
        }
        f.pos += want;
    }
    *outRead = want;
    *outEof = (f.pos >= fsz) ? 1 : 0;
    return 0;
}

static int opsWriteFile(void *, int fd, const uint8_t *src, uint32_t len, uint32_t *outWritten)
{
    if (fd <= 0 || fd >= static_cast<int>(kMaxFds) || !gFrpc.fds[fd].used || !outWritten) return -1;
    OpenFd &f = gFrpc.fds[fd];
    if (f.kind != 3u || !f.writable) return -1;
    RamFile &rf = gFrpc.ramFiles[f.ramIdx];
    const uint64_t endPos = f.pos + len;
    if (endPos > kMaxRamFileSize) return -1;
    if (endPos > rf.cap) {
        uint32_t newCap = rf.cap ? rf.cap : 4096u;
        while (newCap < endPos) newCap *= 2u;
        if (newCap > kMaxRamFileSize) newCap = kMaxRamFileSize;
        uint8_t *nb = static_cast<uint8_t *>(IOMallocZero(newCap));
        if (!nb) return -1;
        if (rf.data && rf.size) memcpy(nb, rf.data, rf.size);
        if (rf.data) IOFree(rf.data, rf.cap);
        rf.data = nb;
        rf.cap = newCap;
    }
    if (len > 0u && src) memcpy(rf.data + f.pos, src, len);
    f.pos = endPos;
    if (endPos > rf.size) rf.size = static_cast<uint32_t>(endPos);
    *outWritten = len;
    gFrpc.writesOk++;
    return 0;
}

static int opsSeekFile(void *, int fd, int32_t off, uint32_t whence)
{
    if (fd <= 0 || fd >= static_cast<int>(kMaxFds) || !gFrpc.fds[fd].used) return -1;
    OpenFd &f = gFrpc.fds[fd];
    const int64_t fsz = static_cast<int64_t>((f.kind == 3u) ? gFrpc.ramFiles[f.ramIdx].size : f.size);
    int64_t base = 0;
    if (whence == 0u) base = 0;
    else if (whence == 1u) base = static_cast<int64_t>(f.pos);
    else if (whence == 2u) base = fsz;
    else return -1;
    int64_t np = base + off;
    if (np < 0) np = 0;
    f.pos = static_cast<uint64_t>(np);
    return 0;
}

static int opsTellFile(void *, int fd, int32_t *outPos)
{
    if (fd <= 0 || fd >= static_cast<int>(kMaxFds) || !gFrpc.fds[fd].used || !outPos) return -1;
    *outPos = static_cast<int32_t>(gFrpc.fds[fd].pos);
    return 0;
}

static int opsLenFile(void *, int fd, uint64_t *outLen)
{
    if (fd <= 0 || fd >= static_cast<int>(kMaxFds) || !gFrpc.fds[fd].used || !outLen) return -1;
    OpenFd &f = gFrpc.fds[fd];
    *outLen = (f.kind == 3u) ? gFrpc.ramFiles[f.ramIdx].size : f.size;
    return 0;
}

static int opsEofFile(void *, int fd, int *outEof)
{
    if (fd <= 0 || fd >= static_cast<int>(kMaxFds) || !gFrpc.fds[fd].used || !outEof) return -1;
    OpenFd &f = gFrpc.fds[fd];
    uint64_t fsz = (f.kind == 3u) ? gFrpc.ramFiles[f.ramIdx].size : f.size;
    *outEof = (f.pos >= fsz) ? 1 : 0;
    return 0;
}

static bool dirHasName(const OpenDir &d, const char *name)
{
    for (uint32_t i = 0; i < d.count; ++i) {
        if (strcmp(d.names[i], name) == 0) return true;
    }
    return false;
}

static int opsOpenDir(void *, const char *path)
{
    if (!path) return -1;
    strlcpy(gFrpc.lastPath, path, sizeof(gFrpc.lastPath));
    int dd = -1;
    for (uint32_t i = 1; i < kMaxDirs; ++i) {
        if (!gFrpc.dirs[i].used) { dd = static_cast<int>(i); break; }
    }
    if (dd < 0) return -1;
    OpenDir &d = gFrpc.dirs[dd];
    bzero(&d, sizeof(d));
    d.used = true;

    // Case 1: /vendor/etc/sensors/config or /odm/etc/sensors/config -> read entries from json.lst
    if (containsSub(path, "/sensors/config")) {
        char lstPath[256];
        snprintf(lstPath, sizeof(lstPath), "%s/json.lst", kSensorFwRoot);
        void *vh = nullptr;
        uint64_t sz = 0;
        if (x1e_adsp_fw_open(lstPath, &vh, &sz) == 0 && vh && sz > 0 && sz < 32768u) {
            char *buf = static_cast<char *>(IOMallocZero(static_cast<size_t>(sz) + 1u));
            if (buf) {
                if (x1e_adsp_fw_read(vh, 0, buf, static_cast<size_t>(sz)) == 0) {
                    char *p = buf;
                    while (*p && d.count < kMaxDirEntries) {
                        while (*p == '\r' || *p == '\n' || *p == ' ') ++p;
                        if (!*p) break;
                        char *e = p;
                        while (*e && *e != '\r' && *e != '\n') ++e;
                        size_t len = static_cast<size_t>(e - p);
                        if (len > 0 && len < sizeof(d.names[0])) {
                            memcpy(d.names[d.count], p, len);
                            d.names[d.count][len] = '\0';
                            d.count++;
                        }
                        p = e;
                    }
                }
                IOFree(buf, static_cast<size_t>(sz) + 1u);
            }
            x1e_adsp_fw_close(vh);
        }
        gFrpc.opensOk++;
        return dd;
    }

    // Case 2: /persist/sensors/registry... -> host .dirlist manifest + RAM overlay entries
    char norm[160];
    if (isPersistPath(path, norm, sizeof(norm))) {
        bool hostDir = false;
        char listPath[256];
        if (mapPersistListPath(norm, listPath, sizeof(listPath))) {
            void *vh = nullptr;
            uint64_t sz = 0;
            if (x1e_adsp_fw_open(listPath, &vh, &sz) == 0 && vh) {
                hostDir = true;
                gFrpc.hostDirs++;
                if (sz > 0u && sz < 65536u) {
                    char *buf = static_cast<char *>(IOMallocZero(static_cast<size_t>(sz) + 1u));
                    if (buf) {
                        if (x1e_adsp_fw_read(vh, 0, buf, static_cast<size_t>(sz)) == 0) {
                            char *p = buf;
                            while (*p && d.count < kMaxDirEntries) {
                                while (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t') ++p;
                                if (!*p) break;
                                if (*p == '#') {
                                    while (*p && *p != '\n') ++p;
                                    continue;
                                }
                                char *e = p;
                                while (*e && *e != '\r' && *e != '\n') ++e;
                                size_t len = static_cast<size_t>(e - p);
                                if (len > 0 && len < sizeof(d.names[0])) {
                                    char name[sizeof(d.names[0])];
                                    memcpy(name, p, len);
                                    name[len] = '\0';
                                    if (!dirHasName(d, name)) {
                                        strlcpy(d.names[d.count], name, sizeof(d.names[0]));
                                        d.count++;
                                    }
                                }
                                p = e;
                            }
                        }
                        IOFree(buf, static_cast<size_t>(sz) + 1u);
                    }
                }
                x1e_adsp_fw_close(vh);
            }
        }
        if (!hostDir && !isKnownPersistDir(norm)) {
            d.used = false;
            gFrpc.opensMiss++;
            return -1;
        }
        size_t plen = strlen(norm);
        for (uint32_t i = 0; i < kMaxRamFiles && d.count < kMaxDirEntries; ++i) {
            if (!gFrpc.ramFiles[i].used) continue;
            if (startsWith(gFrpc.ramFiles[i].path, norm) && gFrpc.ramFiles[i].path[plen] == '/') {
                const char *sub = gFrpc.ramFiles[i].path + plen + 1;
                if (*sub && strchr(sub, '/') == nullptr && !dirHasName(d, sub)) {
                    strlcpy(d.names[d.count], sub, sizeof(d.names[0]));
                    d.count++;
                }
            }
        }
        gFrpc.opensOk++;
        return dd;
    }

    d.used = false;
    gFrpc.opensMiss++;
    return -1;
}

static int opsCloseDir(void *, int dd)
{
    if (dd <= 0 || dd >= static_cast<int>(kMaxDirs) || !gFrpc.dirs[dd].used) return -1;
    gFrpc.dirs[dd].used = false;
    return 0;
}

static int opsReadDir(void *, int dd, char *outName, uint32_t cap, uint32_t *outIno, int *outEof)
{
    if (dd <= 0 || dd >= static_cast<int>(kMaxDirs) || !gFrpc.dirs[dd].used || !outName || !outIno || !outEof)
        return -1;
    OpenDir &d = gFrpc.dirs[dd];
    if (d.idx >= d.count) {
        outName[0] = '\0';
        *outIno = 0u;
        *outEof = 1;
        return 0;
    }
    strlcpy(outName, d.names[d.idx], cap);
    *outIno = 100u + d.idx;
    d.idx++;
    *outEof = 0;
    return 0;
}

static int opsStatPath(void *, const char *path, X1EFrpcStat *outSt)
{
    if (!path || !outSt) return -1;
    strlcpy(gFrpc.lastPath, path, sizeof(gFrpc.lastPath));
    bzero(outSt, sizeof(*outSt));

    if (const char *v = lookupSoc0Virtual(path)) {
        outSt->size = strlen(v);
        outSt->mode = 0100444u;
        outSt->ino = 10u;
        return 0;
    }
    if (containsSub(path, "/sensors/config") && !containsSub(path, ".json") && !containsSub(path, "json.lst")) {
        outSt->size = 4096u;
        outSt->mode = 0040755u; // S_IFDIR
        outSt->ino = 20u;
        return 0;
    }
    char norm[160];
    if (isPersistPath(path, norm, sizeof(norm))) {
        int ridx = findRamFile(norm);
        if (ridx >= 0) {
            outSt->size = gFrpc.ramFiles[ridx].size;
            outSt->mode = 0100644u;
            outSt->ino = 1000u + static_cast<uint64_t>(ridx);
            return 0;
        }
        char hostPath[256];
        if (mapPersistRoPath(norm, hostPath, sizeof(hostPath))) {
            void *vh = nullptr;
            uint64_t sz = 0;
            if (x1e_adsp_fw_open(hostPath, &vh, &sz) == 0 && vh) {
                x1e_adsp_fw_close(vh);
                outSt->size = sz;
                outSt->mode = 0100444u;
                outSt->ino = 2000u;
                return 0;
            }
            char listPath[256];
            if (mapPersistListPath(norm, listPath, sizeof(listPath)) &&
                x1e_adsp_fw_open(listPath, &vh, &sz) == 0 && vh) {
                x1e_adsp_fw_close(vh);
                outSt->size = 4096u;
                outSt->mode = 0040755u;
                outSt->ino = 30u;
                return 0;
            }
        }
        if (isKnownPersistDir(norm)) {
            outSt->size = 4096u;
            outSt->mode = 0040755u;
            outSt->ino = 30u;
            return 0;
        }
        return -1;
    }
    char hostPath[256];
    if (mapSensorRoPath(path, hostPath, sizeof(hostPath))) {
        void *vh = nullptr;
        uint64_t sz = 0;
        if (x1e_adsp_fw_open(hostPath, &vh, &sz) == 0 && vh) {
            x1e_adsp_fw_close(vh);
            outSt->size = sz;
            outSt->mode = 0100444u;
            outSt->ino = 50u;
            return 0;
        }
    }
    return -1;
}

static int opsRemovePath(void *, const char *path)
{
    char norm[160];
    if (path && isPersistPath(path, norm, sizeof(norm))) {
        int ridx = findRamFile(norm);
        if (ridx >= 0) {
            gFrpc.ramFiles[ridx].used = false;
            gFrpc.ramFiles[ridx].size = 0u;
        }
    }
    return 0;
}

static int opsRenamePath(void *, const char *oldPath, const char *newPath)
{
    char oldN[160], newN[160];
    if (!oldPath || !newPath) return -1;
    if (!isPersistPath(oldPath, oldN, sizeof(oldN)) || !isPersistPath(newPath, newN, sizeof(newN)))
        return 0;
    int oidx = findRamFile(oldN);
    if (oidx < 0) return -1;
    int existing = findRamFile(newN);
    if (existing >= 0 && existing != oidx) {
        gFrpc.ramFiles[existing].used = false;
        gFrpc.ramFiles[existing].size = 0u;
    }
    strlcpy(gFrpc.ramFiles[oidx].path, newN, sizeof(gFrpc.ramFiles[oidx].path));
    return 0;
}

static void opsLogCall(void *, uint32_t handle, uint32_t method, uint32_t sc, const char *info, uint32_t rc)
{
    if (gFrpc.calls <= 32u || rc != 0u) {
        IOLog("[x1e-fastrpc] rev h=%u m=%u sc=0x%x rc=0x%x info=%s\n",
              handle, method, sc, rc, info ? info : "");
    }
}

// ---- GLINK callbacks ----

static void wakeListener()
{
    thread_wakeup(reinterpret_cast<event_t>(const_cast<bool *>(&gFrpc.rspReady)));
}

// The battery poll keeps draining GLINK every 200 ms and wakes this thread from glinkRecvCb.
static void waitForMessage(uint32_t ms)
{
    assert_wait_timeout(reinterpret_cast<event_t>(const_cast<bool *>(&gFrpc.rspReady)), THREAD_UNINT, ms, NSEC_PER_MSEC);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&gFrpc.rspReady, __ATOMIC_ACQUIRE) || !gFrpc.running || !gFrpc.chOpen)
        clear_wait(current_thread(), THREAD_AWAKENED);
    else
        thread_block(THREAD_CONTINUE_NULL);
}

static void glinkStateCb(void *, QcomGlinkChannel *, int up)
{
    gFrpc.chOpen = (up != 0);
    wakeListener();
    IOLog("[x1e-fastrpc] GLINK fastrpcglink-apps-dsp %s\n", up ? "UP" : "DOWN");
}

static void glinkRecvCb(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t len)
{
    gFrpc.rxCount++;
    X1EFrpcRsp rsp = {};
    if (x1e_frpc_parse_rsp(data, len, &rsp) == 0) {
        gFrpc.lastRsp = rsp;
        __atomic_store_n(&gFrpc.rspReady, true, __ATOMIC_SEQ_CST);
        wakeListener();
    }
}

// ---- Synchronous SMQ v2 invoke ----

static int invokeSync(int32_t clientId, uint32_t handle, uint32_t sc,
                      const X1EFrpcArg *args, uint32_t timeoutMs, int32_t *outDspRet)
{
    if (!gFrpc.ch || !gFrpc.chOpen || !gFrpc.dmaVa) return -19;

    const uint64_t ctx = (static_cast<uint64_t>(gFrpc.seq++) << 4) | (gFrpc.pd & 0xFu);
    X1EFrpcLayout layout = {};
    X1EFrpcMsg msg = {};
    int rc = x1e_frpc_pack_invoke(gFrpc.dmaVa, gFrpc.dmaIova, kFrpcDmaBytes,
                                  clientId, 1001, ctx, handle, sc, args, &layout, &msg);
    if (rc != 0) return rc;

    cleanCache(gFrpc.dmaVa, layout.aligned_size);
    __atomic_store_n(&gFrpc.rspReady, false, __ATOMIC_RELEASE);

    // Send 40-byte X1EFrpcMsg over GLINK
    if (gFrpc.glinkLock) IOLockLock(gFrpc.glinkLock);
    int grc = qcom_glink_send(gFrpc.glink, gFrpc.ch, reinterpret_cast<const uint8_t *>(&msg), sizeof(msg));
    if (gFrpc.pumpGlinkLocked) gFrpc.pumpGlinkLocked(gFrpc.pumpCtx);
    if (gFrpc.glinkLock) IOLockUnlock(gFrpc.glinkLock);
    if (grc != QcomGlinkOk) return -5;
    gFrpc.txCount++;

    const uint32_t t0 = nowMs();
    uint32_t fastSpins = 0u;
    while (gFrpc.running && gFrpc.chOpen) {
        if (__atomic_load_n(&gFrpc.rspReady, __ATOMIC_ACQUIRE)) {
            if (gFrpc.lastRsp.ctx == ctx) {
                cleanCache(gFrpc.dmaVa, layout.aligned_size);
                x1e_frpc_unpack_outputs(gFrpc.dmaVa, &layout, args);
                if (outDspRet) *outDspRet = gFrpc.lastRsp.retval;
                return 0;
            }
            __atomic_store_n(&gFrpc.rspReady, false, __ATOMIC_RELEASE);
        }
        if (timeoutMs > 0u && (nowMs() - t0) >= timeoutMs) {
            return -60;
        }
        if (gFrpc.glinkLock) {
            IOLockLock(gFrpc.glinkLock);
            if (gFrpc.pumpGlinkLocked) gFrpc.pumpGlinkLocked(gFrpc.pumpCtx);
            IOLockUnlock(gFrpc.glinkLock);
        }
        if (fastSpins < 20u) {
            fastSpins++;
            IODelay(100);
        } else if (timeoutMs == 0u && (nowMs() - t0) >= kListenerBusyMs) {
            waitForMessage(kListenerIdleMs);
        } else {
            IOSleep(1);
        }
    }
    return -4;
}

// The listener is the sole owner of the virtual descriptors. Invoke only
// on that thread after leaving the reverse RPC loop, never from stopListener.
static void closeSessionFiles()
{
    if (gFrpc.fds) {
        for (uint32_t i = 1; i < kMaxFds; ++i) {
            if (gFrpc.fds[i].used) (void)opsCloseFile(nullptr, static_cast<int>(i));
        }
    }
    if (gFrpc.dirs) {
        for (uint32_t i = 1; i < kMaxDirs; ++i)
            gFrpc.dirs[i].used = false;
    }
}

// Measured: what INIT_ATTACH returns after a listener stopped and another one starts while the DSP kept running.
constexpr uint32_t kDspSessionHeld = 0x8000041Au;

static void listenerThreadEntry(void *, wait_result_t)
{
    IOLog("[x1e-fastrpc] listener thread started\n");
    int rc = setupSmmuAndDma();
    if (rc != 0) {
        gFrpc.lastErr = rc;
        gFrpc.running = false;
        gFrpc.threadStarted = false;
        return;
    }

    // Wait up to 30 s for fastrpcglink-apps-dsp UP (covers ADSP boot + GLINK reinit)
    const uint32_t t0 = nowMs();
    while (gFrpc.running && !gFrpc.chOpen && (nowMs() - t0) < 30000u) {
        if (gFrpc.glinkLock) {
            IOLockLock(gFrpc.glinkLock);
            if (gFrpc.pumpGlinkLocked) gFrpc.pumpGlinkLocked(gFrpc.pumpCtx);
            IOLockUnlock(gFrpc.glinkLock);
        }
        IOSleep(10);
    }
    if (!gFrpc.chOpen) {
        gFrpc.lastErr = -110;
        IOLog("[x1e-fastrpc] fastrpcglink-apps-dsp not open after 30s\n");
        closeSessionFiles();
        gFrpc.running = false;
        gFrpc.threadStarted = false;
        return;
    }

    constexpr int32_t kClientId = 1;
    int32_t dspRet = -1;
    gFrpc.pd = X1E_FRPC_PD_SENSORS;

    // Step 1: INIT_ATTACH(SENSORS_PD=2)
    int32_t cidArg = kClientId;
    X1EFrpcArg attachArgs[1] = { {&cidArg, sizeof(cidArg)} };
    unsigned held = 0;
    for (unsigned attempt = 0; attempt < 12u && gFrpc.running; ++attempt) {
        dspRet = -1;
        rc = invokeSync(0, X1E_FRPC_HANDLE_INIT,
                        x1e_frpc_scalars(X1E_FRPC_RMID_INIT_ATTACH, 1u, 0u),
                        attachArgs, 3000u, &dspRet);
        if (rc == 0 && dspRet == 0) {
            IOLog("[x1e-fastrpc] INIT_ATTACH(SENSORS_PD) OK (attempt %u)\n", attempt + 1u);
            break;
        }
        IOLog("[x1e-fastrpc] INIT_ATTACH(SENSORS_PD) attempt=%u rc=%d dsp=%d (0x%x)\n",
              attempt + 1u, rc, dspRet, static_cast<uint32_t>(dspRet));
        if (static_cast<uint32_t>(dspRet) == kDspSessionHeld && ++held >= 3u) {
            IOLog("[x1e-fastrpc] the DSP still holds the previous session; not asking again until it restarts\n");
            gFrpc.sessionHeld = true;
            break;
        }
        IOSleep(150);
    }
    if (rc != 0 || dspRet != 0) {
        gFrpc.lastErr = rc ? rc : dspRet;
        gFrpc.running = false;
        gFrpc.threadStarted = false;
        return;
    }
    gFrpc.stage = 2;

    // Step 2: remotectl_open("adsp_default_listener") -> register() -> close()
    const char kDefMod[] = "adsp_default_listener";
    uint32_t openIn0[2] = {static_cast<uint32_t>(sizeof(kDefMod)), 128u};
    uint32_t openOut0[2] = {0u, 0u};
    char dlErr[128] = {};
    X1EFrpcArg openArgs[4] = {
        {openIn0, sizeof(openIn0)},
        {const_cast<char *>(kDefMod), static_cast<uint32_t>(sizeof(kDefMod))},
        {openOut0, sizeof(openOut0)},
        {dlErr, sizeof(dlErr)},
    };
    rc = invokeSync(kClientId, X1E_FRPC_HANDLE_REMOTECTL,
                    x1e_frpc_scalars(0u, 2u, 2u), openArgs, 3000u, &dspRet);
    IOLog("[x1e-fastrpc] remotectl_open(default_listener) rc=%d dsp=%d h=%u dl=%d\n",
          rc, dspRet, openOut0[0], static_cast<int32_t>(openOut0[1]));
    if (rc == 0 && dspRet == 0 && openOut0[1] == 0u) {
        const uint32_t regHandle = openOut0[0];
        rc = invokeSync(kClientId, regHandle,
                        x1e_frpc_scalars(0u, 0u, 0u), nullptr, 3000u, &dspRet);
        IOLog("[x1e-fastrpc] adsp_default_listener_register rc=%d dsp=%d\n", rc, dspRet);
        uint32_t clsIn0[2] = {regHandle, 128u};
        uint32_t clsOut0[1] = {0u};
        X1EFrpcArg clsArgs[3] = {
            {clsIn0, sizeof(clsIn0)},
            {clsOut0, sizeof(clsOut0)},
            {dlErr, sizeof(dlErr)},
        };
        (void)invokeSync(kClientId, X1E_FRPC_HANDLE_REMOTECTL,
                         x1e_frpc_scalars(1u, 1u, 2u), clsArgs, 2000u, &dspRet);
    }
    gFrpc.stage = 3;

    // Step 3: adsp_listener_init2 (handle=3, method=3)
    rc = invokeSync(kClientId, X1E_FRPC_HANDLE_LISTENER,
                    x1e_frpc_scalars(X1E_FRPC_LISTENER_INIT2, 0u, 0u),
                    nullptr, 3000u, &dspRet);
    IOLog("[x1e-fastrpc] adsp_listener_init2 rc=%d dsp=%d\n", rc, dspRet);
    if (rc != 0 || dspRet != 0) {
        gFrpc.lastErr = rc ? rc : dspRet;
        gFrpc.running = false;
        gFrpc.threadStarted = false;
        return;
    }
    gFrpc.stage = 4;

    // Step 4: Reverse RPC main loop (adsp_listener_next2)
    X1EAppsStdOps ops = {};
    ops.open_file   = opsOpenFile;
    ops.close_file  = opsCloseFile;
    ops.read_file   = opsReadFile;
    ops.write_file  = opsWriteFile;
    ops.seek_file   = opsSeekFile;
    ops.tell_file   = opsTellFile;
    ops.len_file    = opsLenFile;
    ops.eof_file    = opsEofFile;
    ops.open_dir    = opsOpenDir;
    ops.close_dir   = opsCloseDir;
    ops.read_dir    = opsReadDir;
    ops.stat_path   = opsStatPath;
    ops.remove_path = opsRemovePath;
    ops.rename_path = opsRenamePath;
    ops.log_call    = opsLogCall;

    uint32_t retRctx = 0u;
    uint32_t retRes = 0xFFFFFFFFu;
    uint32_t retOutLen = 0u;
    gFrpc.stage = 5;
    IOLog("[x1e-fastrpc] *** REVERSE LISTENER LOOP ACTIVE (apps_std ready) ***\n");

    while (gFrpc.running && gFrpc.chOpen) {
        uint32_t nextIn0[4] = {retRctx, retRes, retOutLen, kFrpcInWireCap};
        uint32_t nextOut0[4] = {0u, 0u, 0u, 0u};
        X1EFrpcArg nextArgs[4] = {
            {nextIn0, sizeof(nextIn0)},
            {gFrpc.outWire, retOutLen},
            {nextOut0, sizeof(nextOut0)},
            {gFrpc.inWire, kFrpcInWireCap},
        };
        rc = invokeSync(kClientId, X1E_FRPC_HANDLE_LISTENER,
                        x1e_frpc_scalars(X1E_FRPC_LISTENER_NEXT2, 2u, 2u),
                        nextArgs, 0u, &dspRet);
        if (rc != 0 || dspRet != 0) {
            gFrpc.lastErr = rc ? rc : dspRet;
            IOLog("[x1e-fastrpc] adsp_listener_next2 exited rc=%d dsp=%d\n", rc, dspRet);
            break;
        }
        const uint32_t rctx    = nextOut0[0];
        const uint32_t rhandle = nextOut0[1];
        const uint32_t rsc     = nextOut0[2];
        const uint32_t rinLen  = nextOut0[3];
        gFrpc.calls++;

        uint32_t outLen = 0u;
        if (rinLen <= kFrpcInWireCap) {
            retRes = x1e_frpc_dispatch_reverse(&ops, rhandle, rsc,
                                               gFrpc.inWire, rinLen,
                                               gFrpc.outWire, kFrpcOutWireCap, &outLen);
        } else {
            IOLog("[x1e-fastrpc] reverse call oversized rinLen=%u (h=%u sc=0x%x)\n", rinLen, rhandle, rsc);
            retRes = X1E_FRPC_AEE_ENOMEMORY;
        }
        retRctx = rctx;
        retOutLen = outLen;
    }

    closeSessionFiles();
    gFrpc.running = false;
    gFrpc.threadStarted = false;
    IOLog("[x1e-fastrpc] listener thread exited (calls=%u ok=%u miss=%u wr=%u)\n",
          gFrpc.calls, gFrpc.opensOk, gFrpc.opensMiss, gFrpc.writesOk);
}

static inline void resetChannelOnGlinkRebuild()
{
    gFrpc.sessionHeld = false;
    gFrpc.ch = nullptr;
    gFrpc.chOpen = false;
    wakeListener();
}

static inline int attachGlinkLocked(QcomGlink *glink, IOLock *glinkLock,
                                    void (*pumpFn)(void *), void *pumpCtx)
{
    gFrpc.glink = glink;
    gFrpc.glinkLock = glinkLock;
    gFrpc.pumpGlinkLocked = pumpFn;
    gFrpc.pumpCtx = pumpCtx;
    if (gFrpc.ch) return 0;
    static const QcomGlinkClient kFrpcClient = { glinkStateCb, glinkRecvCb };
    gFrpc.ch = qcom_glink_channel(glink, "fastrpcglink-apps-dsp", 512u, 8u,
                                  gFrpc.rxStorage, &kFrpcClient, nullptr, 0);
    if (!gFrpc.ch) {
        IOLog("[x1e-fastrpc] failed to register GLINK fastrpcglink-apps-dsp\n");
        return -12;
    }
    if (gFrpc.ch->up) gFrpc.chOpen = true;
    IOLog("[x1e-fastrpc] registered GLINK fastrpcglink-apps-dsp (up=%d)\n", gFrpc.ch->up ? 1 : 0);
    return 0;
}

static inline int startListener(QcomGlink *glink, IOLock *glinkLock,
                                void (*pumpFn)(void *), void *pumpCtx)
{
    if (!gFrpc.lock) gFrpc.lock = IOLockAlloc();
    if (!gFrpc.inWire)  gFrpc.inWire  = static_cast<uint8_t *>(IOMallocZero(kFrpcInWireCap));
    if (!gFrpc.outWire) gFrpc.outWire = static_cast<uint8_t *>(IOMallocZero(kFrpcOutWireCap));
    if (!gFrpc.fds)     gFrpc.fds     = static_cast<OpenFd *>(IOMallocZero(sizeof(OpenFd) * kMaxFds));
    if (!gFrpc.dirs)    gFrpc.dirs    = static_cast<OpenDir *>(IOMallocZero(sizeof(OpenDir) * kMaxDirs));
    if (!gFrpc.ramFiles) gFrpc.ramFiles = static_cast<RamFile *>(IOMallocZero(sizeof(RamFile) * kMaxRamFiles));
    if (!gFrpc.inWire || !gFrpc.outWire || !gFrpc.fds || !gFrpc.dirs || !gFrpc.ramFiles) return -12;

    if (glinkLock) IOLockLock(glinkLock);
    int rc = attachGlinkLocked(glink, glinkLock, pumpFn, pumpCtx);
    if (rc == 0 && pumpFn) pumpFn(pumpCtx);
    if (glinkLock) IOLockUnlock(glinkLock);
    if (rc != 0) return rc;

    if (gFrpc.threadStarted) return 0;
    gFrpc.running = true;
    gFrpc.threadStarted = true;
    gFrpc.lastErr = 0;
    thread_t th = nullptr;
    kern_return_t kr = kernel_thread_start(listenerThreadEntry, nullptr, &th);
    if (kr != KERN_SUCCESS) {
        gFrpc.running = false;
        gFrpc.threadStarted = false;
        return -12;
    }
    thread_deallocate(th);
    return 0;
}

static inline void stopListener()
{
    gFrpc.running = false;
    wakeListener();
}

static inline size_t formatStatus(char *buf, size_t cap)
{
    if (!buf || cap == 0u) return 0u;
    int n = snprintf(buf, cap,
                     "st=%d run=%d open=%d smmu=%d cb=%u tx=%u rx=%u calls=%u ok=%u miss=%u host=%u hdir=%u herr=%u wr=%u ram=%u err=%d last=\"%s\" miss0=\"%s\"",
                     (int)gFrpc.stage, gFrpc.running ? 1 : 0, gFrpc.chOpen ? 1 : 0,
                     gFrpc.smmuReady ? 1 : 0, gFrpc.smmuBank,
                     gFrpc.txCount, gFrpc.rxCount, gFrpc.calls,
                     gFrpc.opensOk, gFrpc.opensMiss, gFrpc.hostOpens, gFrpc.hostDirs, gFrpc.hostFailed,
                     gFrpc.writesOk, gFrpc.ramFileCount,
                     (int)gFrpc.lastErr, gFrpc.lastPath, gFrpc.firstMiss);
    if (n < 0) { buf[0] = '\0'; return 0u; }
    return static_cast<size_t>(n) >= cap ? cap - 1u : static_cast<size_t>(n);
}

} // namespace x1e_frpc
