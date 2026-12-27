/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1EVideoParavirt.h — Clean-room macOS 27.3 AppleVideoToolboxParavirtualizationDriver
 * kernel transport bridge for Snapdragon X Elite (Yoga Slim 7x).
 *
 * Protocol specification referenced from BSD-2-Clause-Patent UniXNU / PianoVideo
 * (Apple 27.3 vtpv wire format, IOUserClient selectors 0..4, IOSurfaceRoot 0xc68
 * lookup/lock ABI).
 *
 * Architecture:
 *   - Guest clients (screensharingd, avconferenced, VTEncoderXPCService, Safari, etc.)
 *     open type=0 (AppleVideoToolboxParavirtualizationUserClient).
 *   - Userspace host daemon (x1e-vt-encoderd, root only) opens type=1
 *     (X1EVideoHostUserClient) and bridges vtpv requests to multi-core / future Iris VPU30
 *     encoders.
 *   - Fail-safe: when no host daemon is attached (or debug.x1e_vtpv_enable=0), the kernel
 *     immediately replies with empty codec inventories for decs/encs and -17506 for JPEG so
 *     no system process ever blocks.
 */
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <IOKit/IOSharedDataQueue.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSString.h>
#include <sys/proc.h>
#include <stdint.h>
#include <string.h>

#include "X1EVideoParavirtAbi.h"

class IOSurface;
class AppleVideoToolboxParavirtualizationDriver;
class AppleVideoToolboxParavirtualizationUserClient;
class X1EVideoHostUserClient;

namespace x1e_vtpv {

/* Official com.apple.iokit.IOSurface KPI symbols (same exports used by X1EGopDisplay). */
extern "C" {
uint64_t x1eVtSurfWidth(const IOSurface *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t x1eVtSurfHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t x1eVtSurfBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t x1eVtSurfBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint64_t x1eVtSurfAllocSize(const IOSurface *) __asm("__ZNK9IOSurface12getAllocSizeEv");
uint32_t x1eVtSurfPixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
uint32_t x1eVtSurfID(const IOSurface *) __asm("__ZNK9IOSurface12getSurfaceIDEv");
IOMemoryDescriptor *x1eVtSurfMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
IOReturn x1eVtSurfLock(IOSurface *, uint32_t options, uint32_t *seed) __asm("__ZN9IOSurface11lockSurfaceEjPj");
IOReturn x1eVtSurfUnlock(IOSurface *, uint32_t options, uint32_t *seed) __asm("__ZN9IOSurface13unlockSurfaceEjPj");
uint32_t x1eVtSurfPlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t x1eVtSurfPlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t x1eVtSurfPlaneBpr(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t x1eVtSurfPlaneWidth(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t x1eVtSurfPlaneHeight(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneHeightEj");
}

static constexpr uint32_t kFirstSendBytes    = 0x4000u;
static constexpr uint32_t kMaxSendBytes      = 4u * 1024u * 1024u;
static constexpr uint32_t kGuestQueueBytes   = 512u * 1024u;
static constexpr uint32_t kHeaderBytes       = 48u;
static constexpr uint32_t kMaxClients        = 64u;
static constexpr uint32_t kMaxUuidsPerClient = 64u;
static constexpr uint32_t kSurfResultBytes   = 0xc68u;

static constexpr uint32_t kFlagRequest       = 1u;
static constexpr uint32_t kFlagReply         = 4u;

static constexpr uint32_t kSurfSelRelease    = 1u;
static constexpr uint32_t kSurfSelWriteLock  = 2u;
static constexpr uint32_t kSurfSelWriteUnlock= 3u;
static constexpr uint32_t kSurfSelLookup     = 4u;
static constexpr uint32_t kSurfSelInvalidate = 56u;
static constexpr uint32_t kSurfLockReadOnly  = 1u;

struct SurfWriteReq {
    uint32_t id;
    uint32_t options;
    uint32_t reserved;
};
static_assert(sizeof(SurfWriteReq) == 12, "IOSurface write lock request ABI");

static inline constexpr uint32_t cc(const char (&s)[5]) {
    return (uint32_t(uint8_t(s[0])) << 24) |
           (uint32_t(uint8_t(s[1])) << 16) |
           (uint32_t(uint8_t(s[2])) << 8)  |
           uint32_t(uint8_t(s[3]));
}
static inline uint32_t be32(const uint8_t *p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8)  | uint32_t(p[3]);
}
static inline uint64_t be64(const uint8_t *p) {
    return (uint64_t(be32(p)) << 32) | uint64_t(be32(p + 4));
}
static inline void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);  p[3] = uint8_t(v);
}
static inline void put64(uint8_t *p, uint64_t v) {
    put32(p, uint32_t(v >> 32));
    put32(p + 4, uint32_t(v));
}

/* Minimal bplist00 encoding of an empty array [] (42 bytes). */
static const uint8_t kEmptyArrayBplist[42] = {
    'b','p','l','i','s','t','0','0',
    0xa0, /* empty array at offset 8 */
    0x08, /* offset table: 1 entry, 1-byte offset = 8 */
    /* 32-byte trailer: unused[6], offsetIntSize=1, objRefSize=1, numObjects=1, topObject=0, offsetTableOffset=9 */
    0,0,0,0,0,0, 1, 1,
    0,0,0,0,0,0,0,1,
    0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,9
};

/* Build a vtpv reply with an empty inventory array for decs/encs. */
static inline uint32_t buildEmptyInventoryReply(uint8_t *out, uint32_t cap,
                                                uint32_t type, const uint8_t *uuid, uint64_t req) {
    const uint32_t paraListLen = 16u + uint32_t(sizeof(kEmptyArrayBplist));
    const uint32_t paraVerLen  = 20u;
    const uint32_t total       = kHeaderBytes + paraListLen + paraVerLen;
    if (cap < total) return 0;
    bzero(out, kHeaderBytes);
    put32(out + 0, kHeaderBytes);
    put32(out + 4, cc("vtpv"));
    put32(out + 8, type);
    put32(out + 12, kFlagReply);
    memcpy(out + 16, uuid, 16);
    put64(out + 32, req);

    uint8_t *p = out + kHeaderBytes;
    put32(p + 0, paraListLen);
    put32(p + 4, cc("para"));
    put32(p + 8, type == cc("decs") ? cc(",dec") : cc(",enc"));
    put32(p + 12, cc("=pls"));
    memcpy(p + 16, kEmptyArrayBplist, sizeof(kEmptyArrayBplist));
    p += paraListLen;

    put32(p + 0, paraVerLen);
    put32(p + 4, cc("para"));
    put32(p + 8, cc(",ver"));
    put32(p + 12, cc("=u32"));
    put32(p + 16, 6u);
    return total;
}

/* Build a simple vtpv status reply (,err = errCode). */
static inline uint32_t buildErrorReply(uint8_t *out, uint32_t cap,
                                       uint32_t type, const uint8_t *uuid, uint64_t req, int32_t errCode) {
    const uint32_t total = kHeaderBytes + 20u;
    if (cap < total) return 0;
    bzero(out, kHeaderBytes);
    put32(out + 0, kHeaderBytes);
    put32(out + 4, cc("vtpv"));
    put32(out + 8, type);
    put32(out + 12, kFlagReply);
    memcpy(out + 16, uuid, 16);
    put64(out + 32, req);

    uint8_t *p = out + kHeaderBytes;
    put32(p + 0, 20u);
    put32(p + 4, cc("para"));
    put32(p + 8, cc(",err"));
    put32(p + 12, cc("=s32"));
    put32(p + 16, uint32_t(errCode));
    return total;
}

struct GlobalState {
    IOLock *lock = nullptr;
    AppleVideoToolboxParavirtualizationDriver *driver = nullptr;
    X1EVideoHostUserClient *host = nullptr;
    AppleVideoToolboxParavirtualizationUserClient *clients[kMaxClients] = {};
    uint32_t clientIds[kMaxClients] = {};
    uint32_t nextClientId = 1u;
    volatile uint32_t published = 0u;
    volatile uint32_t enabled = 1u;
    volatile uint32_t armIoCompat = 0u;
    volatile uint32_t hostActive = 0u;
    volatile uint32_t hostDecEnabled = 0u;
    volatile uint64_t guestOpens = 0u;
    volatile uint64_t guestMsgs = 0u;
    volatile uint64_t hostReplies = 0u;
    volatile uint64_t surfReads = 0u;
    volatile uint64_t surfReadErrs = 0u;
    volatile uint64_t drops = 0u;
    volatile uint64_t fallbackReplies = 0u;
};

static GlobalState gState;

static inline bool isJpegOp(uint32_t type) {
    return type == cc("jcap") || type == cc("jdec") || type == cc("jenc");
}

static inline IOService *findIOSurfaceRoot() {
    OSDictionary *m = IOService::nameMatching("IOSurfaceRoot");
    IOService *root = m ? IOService::waitForMatchingService(m, 1000000000ULL) : nullptr;
    OSSafeReleaseNULL(m);
    return root;
}

static inline IOReturn callSurfMethod(IOUserClient *uc, uint32_t sel, uint32_t id,
                                      void *outBuf = nullptr, uint32_t *outBytes = nullptr) {
    uint64_t scalar = id;
    IOExternalMethodArguments a = {};
    a.version = kIOExternalMethodArgumentsCurrentVersion;
    a.selector = sel;
    a.scalarInput = &scalar;
    a.scalarInputCount = 1u;
    a.structureOutput = outBuf;
    a.structureOutputSize = outBytes ? *outBytes : 0u;
    IOUserClient2022 *uc22 = OSDynamicCast(IOUserClient2022, uc);
    const IOReturn rc = uc22
        ? uc22->externalMethod(sel, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&a))
        : uc->callExternalMethod(sel, &a);
    if (outBytes) *outBytes = uint32_t(a.structureOutputSize);
    return rc;
}

// All of the pages at once: a new mapping of a 4K picture otherwise faults on 3000 of them, for longer than the copy itself takes.
static constexpr IOOptionBits kMapWhole = kIOMapAnywhere | kIOMapPrefault;

static inline void copyCleanRows(uint8_t *dst, uint64_t dstStride, const uint8_t *src, uint64_t srcStride, uint32_t rowBytes, uint32_t rows)
{
    for (uint32_t r = 0; r < rows; ++r) memcpy(dst + r * dstStride, src + r * srcStride, rowBytes);
    x1e_vpu33::cacheCleanRange(dst, rows * dstStride);
}

static inline IOReturn callSurfLock(IOUserClient *uc, uint32_t sel, uint32_t id,
                                    uint32_t opts, void *outBuf, uint32_t &outBytes) {
    const SurfWriteReq req = {id, opts, 0u};
    IOExternalMethodArguments a = {};
    a.version = kIOExternalMethodArgumentsCurrentVersion;
    a.selector = sel;
    a.structureInput = &req;
    a.structureInputSize = sizeof(req);
    a.structureOutput = outBuf;
    a.structureOutputSize = outBytes;
    IOUserClient2022 *uc22 = OSDynamicCast(IOUserClient2022, uc);
    const IOReturn rc = uc22
        ? uc22->externalMethod(sel, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&a))
        : uc->callExternalMethod(sel, &a);
    outBytes = uint32_t(a.structureOutputSize);
    return rc;
}

static void enqueueHostPacket(uint32_t kind, uint32_t clientId, int32_t pid,
                              const uint32_t *surfIds, uint32_t surfCount,
                              const uint8_t *payload, uint32_t payloadLen);

} /* namespace x1e_vtpv */

/* =========================================================================
 * Guest UserClient (type == 0) — matches Apple 27.3 sandbox profile name
 * ========================================================================= */
class AppleVideoToolboxParavirtualizationUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationUserClient)
    typedef IOUserClient super;

    task_t fOwner = nullptr;
    int32_t fPid = -1;
    uint32_t fClientId = 0u;
    IOLock *fLock = nullptr;
    IOLock *fSendLock = nullptr;
    IOLock *fSurfLock = nullptr;
    IOBufferMemoryDescriptor *fSend = nullptr;
    IOMemoryMap *fSendMap = nullptr;
    IOSharedDataQueue *fQueue = nullptr;
    IOMemoryMap *fQueueMap = nullptr;
    uint64_t fCapacity = 0u;
    uint8_t fUuids[x1e_vtpv::kMaxUuidsPerClient][16] = {};
    uint32_t fUuidCount = 0u;
    bool fClosed = false;

    IOUserClient *fSurfClient = nullptr;
    uint8_t *fSurfScratch = nullptr;
    bool fSurfDirect = false;   // the last picture could only be written through the kernel's own table
    // The pictures of the pool the decoder writes in turn, mapped: to wire and map one takes as long as to fill it.
    struct { IOMemoryDescriptor *memory; IOMemoryMap *map; uint64_t offset; uint32_t used; } fViews[16] = {};
    uint32_t fViewClock = 0;

    IOReturn ensureBuffersLocked(uint64_t reqSize, uint64_t *out) {
        if (reqSize > x1e_vtpv::kMaxSendBytes) return kIOReturnNoMemory;
        uint64_t size = reqSize < x1e_vtpv::kFirstSendBytes
            ? x1e_vtpv::kFirstSendBytes
            : ((reqSize + page_size - 1ULL) & ~uint64_t(page_size - 1ULL));
        if (size > x1e_vtpv::kMaxSendBytes + page_size) return kIOReturnNoMemory;

        if (!fQueue) {
            IOSharedDataQueue *cand = IOSharedDataQueue::withCapacity(x1e_vtpv::kGuestQueueBytes);
            if (!cand) return kIOReturnNoMemory;
            IOMemoryDescriptor *mem = cand->getMemoryDescriptor();
            IOMemoryMap *qmap = mem ? mem->createMappingInTask(fOwner, 0, kIOMapAnywhere) : nullptr;
            OSSafeReleaseNULL(mem);
            if (!qmap) {
                cand->release();
                return kIOReturnNoMemory;
            }
            IOLockLock(fSendLock);
            fQueue = cand;
            fQueueMap = qmap;
            IOLockUnlock(fSendLock);
        }

        if (!fSend || size > fCapacity) {
            IOBufferMemoryDescriptor *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
                kernel_task,
                IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
                size, page_size);
            IOMemoryMap *map = buf ? buf->createMappingInTask(fOwner, 0, kIOMapAnywhere) : nullptr;
            if (!map) {
                OSSafeReleaseNULL(buf);
                return kIOReturnNoMemory;
            }
            OSSafeReleaseNULL(fSendMap);
            OSSafeReleaseNULL(fSend);
            fSend = buf;
            fSendMap = map;
            fCapacity = size;
        }
        if (out) {
            out[0] = fCapacity;
            out[1] = fSendMap->getAddress();
            out[2] = fQueueMap->getAddress();
        }
        return kIOReturnSuccess;
    }

    void closeSurfClientLocked() {
        if (fSurfClient) {
            fSurfClient->clientClose();
            OSSafeReleaseNULL(fSurfClient);
        }
    }

    template <typename View> static void dropView(View &v) {
        if (!v.memory) return;
        OSSafeReleaseNULL(v.map);
        v.memory->complete();
        OSSafeReleaseNULL(v.memory);
    }

    void dropViewsLocked() {
        for (auto &v : fViews) dropView(v);
    }

    uint8_t *surfaceViewLocked(IOMemoryDescriptor *memory, uint64_t offset, uint64_t size) {
        ++fViewClock;
        auto *into = &fViews[0];
        for (auto &v : fViews) {
            if (v.memory == memory && v.offset == offset && v.map->getLength() >= size) {
                v.used = fViewClock;
                return reinterpret_cast<uint8_t *>(v.map->getVirtualAddress());
            }
            if (v.memory && fViewClock - v.used > 64u) dropView(v);   // of a pool that is gone
            if (into->memory && (!v.memory || v.used < into->used)) into = &v;
        }
        dropView(*into);
        if (offset > memory->getLength() || size > memory->getLength() - offset || memory->prepare() != kIOReturnSuccess) return nullptr;
        IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, x1e_vtpv::kMapWhole, offset, size);
        if (!map || map->getLength() < size) {
            OSSafeReleaseNULL(map);
            memory->complete();
            return nullptr;
        }
        memory->retain();
        *into = {memory, map, offset, fViewClock};
        return reinterpret_cast<uint8_t *>(map->getVirtualAddress());
    }

public:
    uint32_t clientId() const { return fClientId; }

    static AppleVideoToolboxParavirtualizationUserClient *retainClient(uint32_t cid) {
        AppleVideoToolboxParavirtualizationUserClient *client = nullptr;
        IOLockLock(x1e_vtpv::gState.lock);
        for (uint32_t i = 0; i < x1e_vtpv::kMaxClients; ++i) {
            if (x1e_vtpv::gState.clientIds[i] == cid && x1e_vtpv::gState.clients[i]) {
                client = x1e_vtpv::gState.clients[i];
                client->retain();
                break;
            }
        }
        IOLockUnlock(x1e_vtpv::gState.lock);
        return client;
    }

    // A session ended. An app keeps its connection, so its last pictures would stay wired until it quits.
    void dropViews() {
        IOLockLock(fSurfLock);
        dropViewsLocked();
        IOLockUnlock(fSurfLock);
    }

    bool sendToGuest(const uint8_t *bytes, uint32_t len) {
        if (!bytes || !len || !fSendLock) return false;
        IOLockLock(fSendLock);
        const bool ok = (!fClosed && fQueue && fQueue->enqueue(const_cast<uint8_t *>(bytes), len));
        IOLockUnlock(fSendLock);
        if (!ok) __atomic_add_fetch(&x1e_vtpv::gState.drops, 1ULL, __ATOMIC_RELAXED);
        return ok;
    }

    IOReturn readGuestSurfaceViaClient(IOUserClient *uc, bool ownedClient, uint32_t surfaceId,
                                       uint8_t *dstBuf, uint32_t dstCap, X1EVtSurfaceInfo &outInfo) {
        uint32_t bytes = x1e_vtpv::kSurfResultBytes;
        bzero(fSurfScratch, x1e_vtpv::kSurfResultBytes);
        IOReturn rc = x1e_vtpv::callSurfMethod(uc, x1e_vtpv::kSurfSelLookup, surfaceId, fSurfScratch, &bytes);
        if (rc != kIOReturnSuccess || bytes != x1e_vtpv::kSurfResultBytes) {
            return rc ? rc : kIOReturnError;
        }

        bzero(fSurfScratch, x1e_vtpv::kSurfResultBytes);
        bytes = x1e_vtpv::kSurfResultBytes;
        const bool locked = (x1e_vtpv::callSurfLock(
            uc, x1e_vtpv::kSurfSelWriteLock, surfaceId,
            x1e_vtpv::kSurfLockReadOnly, fSurfScratch, bytes) == kIOReturnSuccess &&
            bytes == x1e_vtpv::kSurfResultBytes);

        IOReturn copyRc = kIOReturnError;
        if (locked) {
            auto u64at = [&](uint32_t off) -> uint64_t {
                uint64_t v = 0; memcpy(&v, fSurfScratch + off, 8); return v;
            };
            auto u32at = [&](uint32_t off) -> uint32_t {
                uint32_t v = 0; memcpy(&v, fSurfScratch + off, 4); return v;
            };
            const uint64_t base      = u64at(0x00u);
            const uint32_t gotId     = u32at(0x18u);
            const uint64_t allocSize = u64at(0x20u);
            const uint32_t pixFmt    = u32at(0x48u);
            const uint32_t bprTop    = u32at(0x50u);
            const uint32_t nPlanes   = u32at(0x58u);

            if (gotId == surfaceId && base && allocSize && allocSize <= dstCap && nPlanes <= 4u) {
                IOMemoryDescriptor *mem = IOMemoryDescriptor::withAddressRange(
                    base, allocSize, kIODirectionOut, fOwner);
                if (mem && mem->prepare() == kIOReturnSuccess) {
                    IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, x1e_vtpv::kMapWhole | kIOMapReadOnly);
                    if (map && map->getLength() >= allocSize) {
                        memcpy(dstBuf, reinterpret_cast<const void *>(map->getVirtualAddress()), allocSize);
                        outInfo.surface_id   = surfaceId;
                        outInfo.pixel_format = pixFmt;
                        outInfo.plane_count  = nPlanes;
                        outInfo.bytes_copied = uint32_t(allocSize);
                        outInfo.alloc_size   = allocSize;
                        outInfo.bytes_per_row = bprTop;
                        for (uint32_t p = 0; p < nPlanes && p < 4u; ++p) {
                            const uint32_t at = 0x88u + p * 0x98u;
                            outInfo.planes[p].width     = u64at(at + 0x00u);
                            outInfo.planes[p].height    = u64at(at + 0x08u);
                            outInfo.planes[p].offset    = u64at(at + 0x18u);
                            outInfo.planes[p].stride    = u64at(at + 0x20u);
                            outInfo.planes[p].nonlinear = fSurfScratch[at + 0x6cu];
                        }
                        if (nPlanes > 0u) {
                            outInfo.width  = uint32_t(outInfo.planes[0].width);
                            outInfo.height = uint32_t(outInfo.planes[0].height);
                        } else {
                            outInfo.width  = uint32_t(u64at(0x88u));
                            outInfo.height = uint32_t(u64at(0x90u));
                        }
                        copyRc = kIOReturnSuccess;
                    }
                    OSSafeReleaseNULL(map);
                    mem->complete();
                }
                OSSafeReleaseNULL(mem);
            } else {
                copyRc = kIOReturnBadArgument;
            }

            uint32_t seed = 0u;
            uint32_t seedBytes = sizeof(seed);
            if (x1e_vtpv::callSurfLock(uc, x1e_vtpv::kSurfSelWriteUnlock, surfaceId,
                                       x1e_vtpv::kSurfLockReadOnly, &seed, seedBytes) != kIOReturnSuccess && ownedClient) {
                closeSurfClientLocked();
                uc = nullptr;
            }
        }

        if (uc) {
            const IOReturn r1 = x1e_vtpv::callSurfMethod(uc, x1e_vtpv::kSurfSelInvalidate, surfaceId);
            const IOReturn r2 = x1e_vtpv::callSurfMethod(uc, x1e_vtpv::kSurfSelRelease, surfaceId);
            if ((r1 != kIOReturnSuccess || r2 != kIOReturnSuccess) && ownedClient) {
                closeSurfClientLocked();
            }
        }
        return copyRc;
    }

    // The surface from the root's own table (27.3 ABI), retained.
    static OSObject *copyKernelSurface(uint32_t surfaceId) {
        IOService *root = x1e_vtpv::findIOSurfaceRoot();
        if (!root) return nullptr;
        const uint8_t *r = reinterpret_cast<const uint8_t *>(root);
        OSObject *found = nullptr;
        IOLock *lock = *reinterpret_cast<IOLock *const *>(r + 0x140u);
        if (lock) {
            IOLockLock(lock);
            OSObject *const *table = *reinterpret_cast<OSObject *const *const *>(r + 0xd0u);
            const uint32_t count = *reinterpret_cast<const uint32_t *>(r + 0xd8u);
            if (table && surfaceId < count) {
                OSObject *o = table[surfaceId];
                if (o) {
                    const IOSurface *s = reinterpret_cast<const IOSurface *>(o);
                    if (x1e_vtpv::x1eVtSurfID(s) == surfaceId) {
                        o->retain();
                        found = o;
                    }
                }
            }
            IOLockUnlock(lock);
        }
        OSSafeReleaseNULL(root);
        return found;
    }

    // From the surface's own memory, which stays mapped for the next pictures of the same pool.
    IOReturn readKernelSurfaceLocked(uint32_t surfaceId, uint8_t *dstBuf, uint32_t dstCap, X1EVtSurfaceInfo &outInfo) {
        OSObject *found = copyKernelSurface(surfaceId);
        if (!found) return kIOReturnNotFound;

        IOSurface *surf = reinterpret_cast<IOSurface *>(found);
        IOMemoryDescriptor *md   = x1e_vtpv::x1eVtSurfMemory(surf);
        const uint64_t allocSize = x1e_vtpv::x1eVtSurfAllocSize(surf);
        const uint32_t nPlanes   = x1e_vtpv::x1eVtSurfPlaneCount(surf);

        IOReturn rc = kIOReturnBadArgument;
        const uint8_t *src = md && allocSize > 0u && allocSize <= dstCap && nPlanes <= 4u
            ? surfaceViewLocked(md, x1e_vtpv::x1eVtSurfBaseOffset(surf), allocSize) : nullptr;
        if (src) {
            // The GPU may still be drawing the picture. The lock waits for that.
            const bool locked = x1e_vtpv::x1eVtSurfLock(surf, x1e_vtpv::kSurfLockReadOnly, nullptr) == kIOReturnSuccess;
            memcpy(dstBuf, src, allocSize);
            if (locked) (void)x1e_vtpv::x1eVtSurfUnlock(surf, x1e_vtpv::kSurfLockReadOnly, nullptr);
            outInfo.surface_id    = surfaceId;
            outInfo.width         = uint32_t(x1e_vtpv::x1eVtSurfWidth(surf));
            outInfo.height        = uint32_t(x1e_vtpv::x1eVtSurfHeight(surf));
            outInfo.pixel_format  = x1e_vtpv::x1eVtSurfPixelFormat(surf);
            outInfo.plane_count   = nPlanes;
            outInfo.bytes_copied  = uint32_t(allocSize);
            outInfo.alloc_size    = allocSize;
            outInfo.bytes_per_row = uint32_t(x1e_vtpv::x1eVtSurfBytesPerRow(surf));
            for (uint32_t p = 0; p < nPlanes; ++p) {
                outInfo.planes[p].width     = x1e_vtpv::x1eVtSurfPlaneWidth(surf, p);
                outInfo.planes[p].height    = x1e_vtpv::x1eVtSurfPlaneHeight(surf, p);
                outInfo.planes[p].offset    = x1e_vtpv::x1eVtSurfPlaneOffset(surf, p);
                outInfo.planes[p].stride    = x1e_vtpv::x1eVtSurfPlaneBpr(surf, p);
                outInfo.planes[p].nonlinear = 0u;
            }
            rc = kIOReturnSuccess;
        }
        found->release();
        return rc;
    }

    IOReturn readGuestSurface(uint32_t surfaceId, uint8_t *dstBuf, uint32_t dstCap, X1EVtSurfaceInfo &outInfo) {
        bzero(&outInfo, sizeof(outInfo));
        if (!surfaceId || !dstBuf || !dstCap || !fSurfLock) return kIOReturnBadArgument;

        IOLockLock(fSurfLock);
        if (fClosed || !fOwner) {
            IOLockUnlock(fSurfLock);
            return kIOReturnNotOpen;
        }
        IOReturn rc = readKernelSurfaceLocked(surfaceId, dstBuf, dstCap, outInfo);
        if (rc == kIOReturnSuccess) {
            IOLockUnlock(fSurfLock);
            return rc;
        }

        /* Otherwise through the owner's IOSurface client, which maps and wires every page again for each picture. */
        if (!fSurfScratch) {
            fSurfScratch = static_cast<uint8_t *>(IOMalloc(x1e_vtpv::kSurfResultBytes));
            if (!fSurfScratch) {
                IOLockUnlock(fSurfLock);
                return kIOReturnNoMemory;
            }
        }
        if (!fSurfClient) {
            IOService *root = x1e_vtpv::findIOSurfaceRoot();
            const IOReturn opened = root
                ? root->newUserClient(fOwner, fOwner, 0, nullptr, &fSurfClient)
                : kIOReturnNotFound;
            OSSafeReleaseNULL(root);
            if (opened != kIOReturnSuccess || !fSurfClient) {
                closeSurfClientLocked();
            }
        }

        if (fSurfClient) {
            rc = readGuestSurfaceViaClient(fSurfClient, true, surfaceId, dstBuf, dstCap, outInfo);
        }

        /* Or borrow an existing IOSurfaceRootUserClient of the same PID (27.3 per-client lookup rule). */
        if (rc != kIOReturnSuccess && fPid > 0) {
            IOService *root = x1e_vtpv::findIOSurfaceRoot();
            if (root) {
                char want[24];
                snprintf(want, sizeof(want), "pid %d,", fPid);
                const size_t wantLen = strlen(want);
                IOUserClient *cands[16] = {};
                uint32_t candCount = 0u;
                if (OSIterator *it = root->getClientIterator()) {
                    while (OSObject *o = it->getNextObject()) {
                        IOUserClient *u = OSDynamicCast(IOUserClient, o);
                        if (!u || u == fSurfClient) continue;
                        OSObject *c = u->copyProperty("IOUserClientCreator");
                        OSString *cs = OSDynamicCast(OSString, c);
                        const bool match = cs && (strncmp(cs->getCStringNoCopy(), want, wantLen) == 0);
                        OSSafeReleaseNULL(c);
                        if (match && candCount < 16u) {
                            u->retain();
                            cands[candCount++] = u;
                        }
                    }
                    it->release();
                }
                OSSafeReleaseNULL(root);
                for (uint32_t i = 0; i < candCount; ++i) {
                    if (rc != kIOReturnSuccess) {
                        rc = readGuestSurfaceViaClient(cands[i], false, surfaceId, dstBuf, dstCap, outInfo);
                    }
                    cands[i]->release();
                }
            }
        }

        IOLockUnlock(fSurfLock);
        return rc;
    }

    IOReturn writeGuestSurfaceViaClient(IOUserClient *uc, bool ownedClient, uint32_t surfaceId,
                                        uint32_t slotId, uint32_t rawIdx, bool &outConsumed) {
        uint32_t bytes = x1e_vtpv::kSurfResultBytes;
        bzero(fSurfScratch, x1e_vtpv::kSurfResultBytes);
        IOReturn rc = x1e_vtpv::callSurfMethod(uc, x1e_vtpv::kSurfSelLookup, surfaceId, fSurfScratch, &bytes);
        if (rc != kIOReturnSuccess || bytes != x1e_vtpv::kSurfResultBytes) {
            return rc ? rc : kIOReturnError;
        }

        bzero(fSurfScratch, x1e_vtpv::kSurfResultBytes);
        bytes = x1e_vtpv::kSurfResultBytes;
        const bool locked = (x1e_vtpv::callSurfLock(
            uc, x1e_vtpv::kSurfSelWriteLock, surfaceId, 0u, fSurfScratch, bytes) == kIOReturnSuccess &&
            bytes == x1e_vtpv::kSurfResultBytes);

        IOReturn copyRc = kIOReturnError;
        if (locked) {
            auto u64at = [&](uint32_t off) -> uint64_t {
                uint64_t v = 0; memcpy(&v, fSurfScratch + off, 8); return v;
            };
            auto u32at = [&](uint32_t off) -> uint32_t {
                uint32_t v = 0; memcpy(&v, fSurfScratch + off, 4); return v;
            };
            const uint64_t base      = u64at(0x00u);
            const uint32_t gotId     = u32at(0x18u);
            const uint64_t allocSize = u64at(0x20u);
            const uint32_t nPlanes   = u32at(0x58u);
            const uint64_t h0        = (nPlanes >= 1u) ? u64at(0x88u + 0x08u) : 0u;
            const uint64_t off0      = (nPlanes >= 1u) ? u64at(0x88u + 0x18u) : 0u;
            const uint64_t bpr0      = (nPlanes >= 1u) ? u64at(0x88u + 0x20u) : 0u;
            const uint64_t h1        = (nPlanes >= 2u) ? u64at(0x88u + 0x98u + 0x08u) : 0u;
            const uint64_t off1      = (nPlanes >= 2u) ? u64at(0x88u + 0x98u + 0x18u) : 0u;
            const uint64_t bpr1      = (nPlanes >= 2u) ? u64at(0x88u + 0x98u + 0x20u) : 0u;

            if (gotId == surfaceId && base && allocSize && nPlanes >= 2u && nPlanes <= 4u) {
                IOMemoryDescriptor *mem = IOMemoryDescriptor::withAddressRange(
                    base, allocSize, kIODirectionInOut, fOwner);
                if (mem && mem->prepare() == kIOReturnSuccess) {
                    IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, x1e_vtpv::kMapWhole);
                    if (map && map->getLength() >= allocSize) {
                        uint8_t *dst = reinterpret_cast<uint8_t *>(map->getVirtualAddress());
                        const int vrc = x1e_vpu33::apiDecConsumeRaw(
                            slotId, rawIdx,
                            [&](const uint8_t *src, uint32_t activeW, uint32_t activeH,
                                uint32_t cropX, uint32_t cropY, uint32_t srcStride,
                                uint32_t srcUvOff, uint32_t bitDepth) -> int {
                                outConsumed = true;
                                const uint32_t bppY = (bitDepth == 10u) ? 2u : 1u;
                                const uint32_t rowBytesY = activeW * bppY;
                                const uint32_t uvRows = (activeH + 1u) / 2u;
                                const uint32_t rowBytesUV = ((activeW + 1u) & ~1u) * bppY;
                                if (h0 < activeH || h1 < uvRows || bpr0 < rowBytesY || bpr1 < rowBytesUV ||
                                    srcStride < rowBytesY ||
                                    off0 + static_cast<uint64_t>(activeH) * bpr0 > allocSize ||
                                    off1 + static_cast<uint64_t>(uvRows) * bpr1 > allocSize) {
                                    return -22;
                                }
                                const uint8_t *srcY = src + static_cast<size_t>(cropY) * srcStride +
                                                      static_cast<size_t>(cropX) * bppY;
                                const uint8_t *srcUV = src + srcUvOff +
                                                       static_cast<size_t>(cropY / 2u) * srcStride +
                                                       static_cast<size_t>(cropX & ~1u) * bppY;
                                uint8_t *dstY = dst + off0;
                                uint8_t *dstUV = dst + off1;
                                x1e_vtpv::copyCleanRows(dstY, bpr0, srcY, srcStride, rowBytesY, activeH);
                                x1e_vtpv::copyCleanRows(dstUV, bpr1, srcUV, srcStride, rowBytesUV, uvRows);
                                return 0;
                            });
                        copyRc = (vrc == 0) ? kIOReturnSuccess : kIOReturnBadArgument;
                    }
                    OSSafeReleaseNULL(map);
                    mem->complete();
                }
                OSSafeReleaseNULL(mem);
            } else {
                copyRc = kIOReturnBadArgument;
            }

            uint32_t seed = 0u;
            uint32_t seedBytes = sizeof(seed);
            if (x1e_vtpv::callSurfLock(uc, x1e_vtpv::kSurfSelWriteUnlock, surfaceId,
                                       0u, &seed, seedBytes) != kIOReturnSuccess && ownedClient) {
                closeSurfClientLocked();
                uc = nullptr;
            }
        }

        if (uc) {
            const IOReturn r1 = x1e_vtpv::callSurfMethod(uc, x1e_vtpv::kSurfSelInvalidate, surfaceId);
            const IOReturn r2 = x1e_vtpv::callSurfMethod(uc, x1e_vtpv::kSurfSelRelease, surfaceId);
            if ((r1 != kIOReturnSuccess || r2 != kIOReturnSuccess) && ownedClient) {
                closeSurfClientLocked();
            }
        }
        return copyRc;
    }

    IOReturn writeKernelSurfaceFallback(uint32_t surfaceId, uint32_t slotId, uint32_t rawIdx,
                                               bool &outConsumed) {
        OSObject *found = copyKernelSurface(surfaceId);
        if (!found) return kIOReturnNotFound;

        const IOSurface *surf = reinterpret_cast<const IOSurface *>(found);
        IOMemoryDescriptor *md = x1e_vtpv::x1eVtSurfMemory(surf);
        const uint64_t baseOff   = x1e_vtpv::x1eVtSurfBaseOffset(surf);
        const uint64_t allocSize = x1e_vtpv::x1eVtSurfAllocSize(surf);
        const uint32_t nPlanes   = x1e_vtpv::x1eVtSurfPlaneCount(surf);
        const uint64_t h0        = (nPlanes >= 1u) ? x1e_vtpv::x1eVtSurfPlaneHeight(surf, 0u) : 0u;
        const uint64_t off0      = (nPlanes >= 1u) ? x1e_vtpv::x1eVtSurfPlaneOffset(surf, 0u) : 0u;
        const uint64_t bpr0      = (nPlanes >= 1u) ? x1e_vtpv::x1eVtSurfPlaneBpr(surf, 0u) : 0u;
        const uint64_t h1        = (nPlanes >= 2u) ? x1e_vtpv::x1eVtSurfPlaneHeight(surf, 1u) : 0u;
        const uint64_t off1      = (nPlanes >= 2u) ? x1e_vtpv::x1eVtSurfPlaneOffset(surf, 1u) : 0u;
        const uint64_t bpr1      = (nPlanes >= 2u) ? x1e_vtpv::x1eVtSurfPlaneBpr(surf, 1u) : 0u;

        IOReturn rc = kIOReturnBadArgument;
        if (uint8_t *dst = md && allocSize > 0u && nPlanes >= 2u ? surfaceViewLocked(md, baseOff, allocSize) : nullptr) {
            const int vrc = x1e_vpu33::apiDecConsumeRaw(
                slotId, rawIdx,
                [&](const uint8_t *src, uint32_t activeW, uint32_t activeH,
                    uint32_t cropX, uint32_t cropY, uint32_t srcStride,
                    uint32_t srcUvOff, uint32_t bitDepth) -> int {
                    outConsumed = true;
                    const uint32_t bppY = (bitDepth == 10u) ? 2u : 1u;
                    const uint32_t rowBytesY = activeW * bppY;
                    const uint32_t uvRows = (activeH + 1u) / 2u;
                    const uint32_t rowBytesUV = ((activeW + 1u) & ~1u) * bppY;
                    if (h0 < activeH || h1 < uvRows || bpr0 < rowBytesY || bpr1 < rowBytesUV ||
                        srcStride < rowBytesY ||
                        off0 + static_cast<uint64_t>(activeH) * bpr0 > allocSize ||
                        off1 + static_cast<uint64_t>(uvRows) * bpr1 > allocSize) {
                        return -22;
                    }
                    const uint8_t *srcY = src + static_cast<size_t>(cropY) * srcStride +
                                          static_cast<size_t>(cropX) * bppY;
                    const uint8_t *srcUV = src + srcUvOff +
                                           static_cast<size_t>(cropY / 2u) * srcStride +
                                           static_cast<size_t>(cropX & ~1u) * bppY;
                    uint8_t *dstY = dst + off0;
                    uint8_t *dstUV = dst + off1;
                    x1e_vtpv::copyCleanRows(dstY, bpr0, srcY, srcStride, rowBytesY, activeH);
                    x1e_vtpv::copyCleanRows(dstUV, bpr1, srcUV, srcStride, rowBytesUV, uvRows);
                    return 0;
                });
            rc = (vrc == 0) ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        found->release();
        return rc;
    }

    // Have the decoder write one of its next pictures into the surface, or into memory of its own for writeGuestSurfaceFromRaw (0).
    static IOReturn armGuestSurface(uint32_t surfaceId, uint32_t slotId, uint32_t &rawIdx) {
        OSObject *found = nullptr;
        x1e_vpu33::DecTarget target = {};
        if (surfaceId) {
            found = copyKernelSurface(surfaceId);
            if (!found) return kIOReturnNotFound;
            const IOSurface *surf = reinterpret_cast<const IOSurface *>(found);
            const uint64_t first = x1e_vtpv::x1eVtSurfPlaneOffset(surf, 0u), size = x1e_vtpv::x1eVtSurfAllocSize(surf);
            target.surface = found;
            target.memory = x1e_vtpv::x1eVtSurfMemory(surf);
            if (!target.memory || x1e_vtpv::x1eVtSurfPlaneCount(surf) != 2u || first >= size) {
                found->release();
                return kIOReturnBadArgument;
            }
            target.offset = x1e_vtpv::x1eVtSurfBaseOffset(surf) + first;
            target.bytes = size - first;
            target.stride[0] = x1e_vtpv::x1eVtSurfPlaneBpr(surf, 0u);
            target.stride[1] = x1e_vtpv::x1eVtSurfPlaneBpr(surf, 1u);
            target.uvOffset = x1e_vtpv::x1eVtSurfPlaneOffset(surf, 1u) - first;
        }
        const int rc = x1e_vpu33::apiDecArm(slotId, found ? &target : nullptr);
        OSSafeReleaseNULL(found);
        rawIdx = static_cast<uint32_t>(rc);
        return rc >= 0 ? kIOReturnSuccess : rc == -11 ? kIOReturnBusy : kIOReturnBadArgument;
    }

    IOReturn writeGuestSurfaceFromRaw(uint32_t surfaceId, uint32_t slotId, uint32_t rawIdx) {
        if (surfaceId == 0u) {
            const int vrc = x1e_vpu33::apiDecFinishRaw(slotId, rawIdx);
            return (vrc == 0) ? kIOReturnSuccess : kIOReturnBadArgument;
        }
        if (!fSurfLock) return kIOReturnBadArgument;

        IOLockLock(fSurfLock);
        if (fClosed || !fOwner) {
            IOLockUnlock(fSurfLock);
            return kIOReturnNotOpen;
        }
        if (!fSurfScratch) {
            fSurfScratch = static_cast<uint8_t *>(IOMalloc(x1e_vtpv::kSurfResultBytes));
            if (!fSurfScratch) {
                IOLockUnlock(fSurfLock);
                return kIOReturnNoMemory;
            }
        }
        if (!fSurfClient) {
            IOService *root = x1e_vtpv::findIOSurfaceRoot();
            const IOReturn cr = root
                ? root->newUserClient(fOwner, fOwner, 0, nullptr, &fSurfClient)
                : kIOReturnNotFound;
            OSSafeReleaseNULL(root);
            if (cr != kIOReturnSuccess || !fSurfClient) {
                closeSurfClientLocked();
            }
        }

        bool consumed = false;
        IOReturn rc = kIOReturnNotFound;
        if (fSurfDirect) {
            rc = writeKernelSurfaceFallback(surfaceId, slotId, rawIdx, consumed);
            fSurfDirect = rc == kIOReturnSuccess;
        }
        if (rc != kIOReturnSuccess && !consumed && fSurfClient) {
            rc = writeGuestSurfaceViaClient(fSurfClient, true, surfaceId, slotId, rawIdx, consumed);
        }
        if (rc != kIOReturnSuccess && !consumed && fPid > 0) {
            IOService *root = x1e_vtpv::findIOSurfaceRoot();
            if (root) {
                char want[24];
                snprintf(want, sizeof(want), "pid %d,", fPid);
                const size_t wantLen = strlen(want);
                IOUserClient *cands[16] = {};
                uint32_t candCount = 0u;
                if (OSIterator *it = root->getClientIterator()) {
                    while (OSObject *o = it->getNextObject()) {
                        IOUserClient *u = OSDynamicCast(IOUserClient, o);
                        if (!u || u == fSurfClient) continue;
                        OSObject *c = u->copyProperty("IOUserClientCreator");
                        OSString *cs = OSDynamicCast(OSString, c);
                        const bool match = cs && (strncmp(cs->getCStringNoCopy(), want, wantLen) == 0);
                        OSSafeReleaseNULL(c);
                        if (match && candCount < 16u) {
                            u->retain();
                            cands[candCount++] = u;
                        }
                    }
                    it->release();
                }
                OSSafeReleaseNULL(root);
                for (uint32_t i = 0; i < candCount; ++i) {
                    if (rc != kIOReturnSuccess && !consumed) {
                        rc = writeGuestSurfaceViaClient(cands[i], false, surfaceId, slotId, rawIdx, consumed);
                    }
                    cands[i]->release();
                }
            }
        }
        if (rc != kIOReturnSuccess && !consumed) {
            rc = writeKernelSurfaceFallback(surfaceId, slotId, rawIdx, consumed);
            fSurfDirect = rc == kIOReturnSuccess;
        }

        IOLockUnlock(fSurfLock);
        return rc;
    }

    bool initWithTask(task_t task, void *token, UInt32 type, OSDictionary *props) override {
        if (type != X1E_VTPV_GUEST_CLIENT_TYPE || !super::initWithTask(task, token, type, props))
            return false;
        fOwner = task;
        fPid = -1;
        if (proc_t p = task ? reinterpret_cast<proc_t>(get_bsdtask_info(task)) : nullptr)
            fPid = proc_pid(p);
        fLock = IOLockAlloc();
        fSendLock = IOLockAlloc();
        fSurfLock = IOLockAlloc();
        if (!fLock || !fSendLock || !fSurfLock) return false;

        IOLockLock(x1e_vtpv::gState.lock);
        uint32_t slot = x1e_vtpv::kMaxClients;
        for (uint32_t i = 0; i < x1e_vtpv::kMaxClients; ++i) {
            if (!x1e_vtpv::gState.clients[i]) { slot = i; break; }
        }
        if (slot == x1e_vtpv::kMaxClients) {
            IOLockUnlock(x1e_vtpv::gState.lock);
            return false;
        }
        fClientId = x1e_vtpv::gState.nextClientId++;
        if (fClientId == 0u) fClientId = x1e_vtpv::gState.nextClientId++;
        x1e_vtpv::gState.clients[slot] = this;
        x1e_vtpv::gState.clientIds[slot] = fClientId;
        IOLockUnlock(x1e_vtpv::gState.lock);

        __atomic_add_fetch(&x1e_vtpv::gState.guestOpens, 1ULL, __ATOMIC_RELAXED);
        return true;
    }

    bool start(IOService *provider) override {
        return super::start(provider);
    }

    IOReturn clientClose() override {
        IOLockLock(x1e_vtpv::gState.lock);
        for (uint32_t i = 0; i < x1e_vtpv::kMaxClients; ++i) {
            if (x1e_vtpv::gState.clients[i] == this) {
                x1e_vtpv::gState.clients[i] = nullptr;
                x1e_vtpv::gState.clientIds[i] = 0u;
                break;
            }
        }
        IOLockUnlock(x1e_vtpv::gState.lock);

        if (fClientId) {
            x1e_vtpv::enqueueHostPacket(X1E_VTPV_PKT_CLIENT_CLOSED, fClientId, fPid, nullptr, 0u, nullptr, 0u);
        }

        if (fSendLock) {
            IOLockLock(fSendLock);
            __atomic_store_n(&fClosed, true, __ATOMIC_RELEASE);
            IOLockUnlock(fSendLock);
        }
        if (fSurfLock) {
            IOLockLock(fSurfLock);
            __atomic_store_n(&fClosed, true, __ATOMIC_RELEASE);
            closeSurfClientLocked();
            dropViewsLocked();
            IOLockUnlock(fSurfLock);
        }
        if (fLock) {
            IOLockLock(fLock);
            OSSafeReleaseNULL(fSendMap);
            OSSafeReleaseNULL(fSend);
            IOLockLock(fSendLock);
            OSSafeReleaseNULL(fQueueMap);
            OSSafeReleaseNULL(fQueue);
            IOLockUnlock(fSendLock);
            fCapacity = 0u;
            IOLockUnlock(fLock);
        }
        terminate();
        return kIOReturnSuccess;
    }

    void free() override {
        dropViewsLocked();
        if (fSurfScratch) {
            IOFree(fSurfScratch, x1e_vtpv::kSurfResultBytes);
            fSurfScratch = nullptr;
        }
        if (fSurfLock) { IOLockFree(fSurfLock); fSurfLock = nullptr; }
        if (fSendLock) { IOLockFree(fSendLock); fSendLock = nullptr; }
        if (fLock)     { IOLockFree(fLock);     fLock = nullptr; }
        super::free();
    }

    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t) override {
        if (type != 0u) return kIOReturnBadArgument;
        IOLockLock(fLock);
        IOReturn rc = kIOReturnSuccess;
        if (!fQueue) {
            uint64_t dummy[3] = {};
            rc = ensureBuffersLocked(x1e_vtpv::kFirstSendBytes, dummy);
        }
        if (rc == kIOReturnSuccess && fQueue) {
            fQueue->setNotificationPort(port);
        }
        IOLockUnlock(fLock);
        return rc;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!a) return kIOReturnBadArgument;
        IOReturn rc = kIOReturnUnsupported;
        IOLockLock(fLock);
        if (fClosed) {
            IOLockUnlock(fLock);
            return kIOReturnNotOpen;
        }
        switch (selector) {
        case 0:
            if (a->scalarInputCount != 1u || !a->scalarInput || a->scalarOutputCount < 3u || !a->scalarOutput) {
                rc = kIOReturnBadArgument;
            } else {
                rc = ensureBuffersLocked(a->scalarInput[0], a->scalarOutput);
                if (rc == kIOReturnSuccess) a->scalarOutputCount = 3u;
            }
            break;

        case 1:
        case 2:
            if (a->structureInputSize != 16u || !a->structureInput) {
                rc = kIOReturnBadArgument;
                break;
            }
            {
                uint32_t found = fUuidCount;
                for (uint32_t i = 0; i < fUuidCount; ++i) {
                    if (memcmp(fUuids[i], a->structureInput, 16u) == 0) { found = i; break; }
                }
                if (selector == 1u) {
                    if (found == fUuidCount) {
                        if (fUuidCount >= x1e_vtpv::kMaxUuidsPerClient) {
                            rc = kIOReturnNoResources;
                            break;
                        }
                        memcpy(fUuids[fUuidCount++], a->structureInput, 16u);
                    }
                    rc = kIOReturnSuccess;
                } else {
                    if (found == fUuidCount) {
                        rc = kIOReturnBadArgument;
                        break;
                    }
                    uint8_t removed[16];
                    memcpy(removed, fUuids[found], 16u);
                    memcpy(fUuids[found], fUuids[--fUuidCount], 16u);
                    IOLockUnlock(fLock);
                    x1e_vtpv::enqueueHostPacket(X1E_VTPV_PKT_UUID_REMOVED, fClientId, fPid, nullptr, 0u, removed, 16u);
                    return kIOReturnSuccess;
                }
            }
            break;

        case 3:
            if (!a->scalarInput || a->scalarInputCount < 1u ||
                a->scalarInputCount > 1u + X1E_VTPV_MAX_SIDEBAND_SURFACES ||
                !a->scalarOutput || a->scalarOutputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            }
            {
                const uint64_t len = a->scalarInput[0];
                if (!fSend || len < x1e_vtpv::kHeaderBytes || len > fCapacity || len > x1e_vtpv::kMaxSendBytes) {
                    rc = kIOReturnBadArgument;
                    break;
                }
                uint32_t surfIds[X1E_VTPV_MAX_SIDEBAND_SURFACES] = {};
                uint32_t surfCount = 0u;
                for (uint32_t i = 1u; i < a->scalarInputCount; ++i) {
                    const uint64_t s = a->scalarInput[i];
                    if (s == 0u) break;
                    if (s > UINT32_MAX) { rc = kIOReturnBadArgument; break; }
                    surfIds[surfCount++] = uint32_t(s);
                }
                if (rc == kIOReturnBadArgument) break;

                uint8_t *snap = static_cast<uint8_t *>(IOMalloc(len));
                if (!snap) { rc = kIOReturnNoMemory; break; }
                memcpy(snap, fSend->getBytesNoCopy(), len);

                if (x1e_vtpv::be32(snap) != x1e_vtpv::kHeaderBytes ||
                    x1e_vtpv::be32(snap + 4) != x1e_vtpv::cc("vtpv")) {
                    IOFree(snap, len);
                    rc = kIOReturnBadArgument;
                    break;
                }
                const uint32_t mtype  = x1e_vtpv::be32(snap + 8);
                const uint32_t mflags = x1e_vtpv::be32(snap + 12);
                uint8_t muuid[16];
                memcpy(muuid, snap + 16, 16);
                const uint64_t mreq   = x1e_vtpv::be64(snap + 32);

                __atomic_add_fetch(&x1e_vtpv::gState.guestMsgs, 1ULL, __ATOMIC_RELAXED);

                const bool active = (__atomic_load_n(&x1e_vtpv::gState.enabled, __ATOMIC_ACQUIRE) != 0u) &&
                                    (__atomic_load_n(&x1e_vtpv::gState.hostActive, __ATOMIC_ACQUIRE) != 0u);
                const bool decOn  = (__atomic_load_n(&x1e_vtpv::gState.hostDecEnabled, __ATOMIC_ACQUIRE) != 0u);

                IOLockUnlock(fLock);

                if (x1e_vtpv::isJpegOp(mtype)) {
                    if (mflags & x1e_vtpv::kFlagRequest) {
                        uint8_t rep[96];
                        const uint32_t rlen = x1e_vtpv::buildErrorReply(rep, sizeof(rep), mtype, muuid, mreq, -17506);
                        if (rlen) sendToGuest(rep, rlen);
                    }
                    __atomic_add_fetch(&x1e_vtpv::gState.fallbackReplies, 1ULL, __ATOMIC_RELAXED);
                    IOFree(snap, len);
                    a->scalarOutput[0] = 0u;
                    a->scalarOutputCount = 1u;
                    return kIOReturnSuccess;
                }

                if (!active || (mtype == x1e_vtpv::cc("decs") && !decOn)) {
                    uint8_t rep[128];
                    uint32_t rlen = 0u;
                    if (mtype == x1e_vtpv::cc("decs") || mtype == x1e_vtpv::cc("encs")) {
                        rlen = x1e_vtpv::buildEmptyInventoryReply(rep, sizeof(rep), mtype, muuid, mreq);
                    } else if (mflags & x1e_vtpv::kFlagRequest) {
                        rlen = x1e_vtpv::buildErrorReply(rep, sizeof(rep), mtype, muuid, mreq, -12912);
                    }
                    if (rlen) sendToGuest(rep, rlen);
                    __atomic_add_fetch(&x1e_vtpv::gState.fallbackReplies, 1ULL, __ATOMIC_RELAXED);
                    IOFree(snap, len);
                    a->scalarOutput[0] = 0u;
                    a->scalarOutputCount = 1u;
                    return kIOReturnSuccess;
                }

                x1e_vtpv::enqueueHostPacket(X1E_VTPV_PKT_MESSAGE, fClientId, fPid,
                                            surfIds, surfCount, snap, uint32_t(len));
                IOFree(snap, len);
                a->scalarOutput[0] = 0u;
                a->scalarOutputCount = 1u;
                return kIOReturnSuccess;
            }

        case 4:
            rc = kIOReturnSuccess;
            break;
        }
        IOLockUnlock(fLock);
        return rc;
    }
};
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationUserClient, IOUserClient)

/* =========================================================================
 * Host Daemon UserClient (type == 1, root-only singleton)
 * ========================================================================= */
class X1EVideoHostUserClient : public IOUserClient {
    OSDeclareDefaultStructors(X1EVideoHostUserClient)
    typedef IOUserClient super;

    task_t fOwner = nullptr;
    IOLock *fLock = nullptr;
    IOLock *fRxLock = nullptr;
    IOLock *fTxLock = nullptr;
    IOLock *fSurfLock = nullptr;
    IOSharedDataQueue *fRxQueue = nullptr;
    IOMemoryMap *fRxMap = nullptr;
    IOBufferMemoryDescriptor *fTxBuf = nullptr;
    IOMemoryMap *fTxMap = nullptr;
    IOBufferMemoryDescriptor *fSurfBuf = nullptr;
    IOMemoryMap *fSurfMap = nullptr;
    bool fClosed = false;

public:
    bool enqueueFromGuest(const void *data, uint32_t len) {
        if (!fRxLock || !data || !len) return false;
        IOLockLock(fRxLock);
        const bool ok = (!fClosed && fRxQueue && fRxQueue->enqueue(const_cast<void *>(data), len));
        IOLockUnlock(fRxLock);
        if (!ok) __atomic_add_fetch(&x1e_vtpv::gState.drops, 1ULL, __ATOMIC_RELAXED);
        return ok;
    }

    bool initWithTask(task_t task, void *token, UInt32 type, OSDictionary *props) override {
        if (type != X1E_VTPV_HOST_CLIENT_TYPE || !super::initWithTask(task, token, type, props))
            return false;
        if (clientHasPrivilege(token, kIOClientPrivilegeAdministrator) != kIOReturnSuccess)
            return false;
        fOwner = task;
        fLock = IOLockAlloc();
        fRxLock = IOLockAlloc();
        fTxLock = IOLockAlloc();
        fSurfLock = IOLockAlloc();
        if (!fLock || !fRxLock || !fTxLock || !fSurfLock) return false;

        IOLockLock(x1e_vtpv::gState.lock);
        if (x1e_vtpv::gState.host != nullptr) {
            IOLockUnlock(x1e_vtpv::gState.lock);
            return false;
        }
        x1e_vtpv::gState.host = this;
        IOLockUnlock(x1e_vtpv::gState.lock);
        return true;
    }

    IOReturn clientClose() override {
        __atomic_store_n(&x1e_vtpv::gState.hostActive, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&x1e_vtpv::gState.hostDecEnabled, 0u, __ATOMIC_RELEASE);
        (void)x1e_vpu33::handleSysctlCtrl(0); /* clean up any VPU33 HW sessions owned by daemon */

        IOLockLock(x1e_vtpv::gState.lock);
        if (x1e_vtpv::gState.host == this) x1e_vtpv::gState.host = nullptr;
        IOLockUnlock(x1e_vtpv::gState.lock);

        if (fRxLock) {
            IOLockLock(fRxLock);
            __atomic_store_n(&fClosed, true, __ATOMIC_RELEASE);
            IOLockUnlock(fRxLock);
        }
        if (fLock) {
            IOLockLock(fLock);
            if (fSurfLock) IOLockLock(fSurfLock);
            OSSafeReleaseNULL(fSurfMap);
            OSSafeReleaseNULL(fSurfBuf);
            if (fSurfLock) IOLockUnlock(fSurfLock);
            if (fTxLock) IOLockLock(fTxLock);
            OSSafeReleaseNULL(fTxMap);
            OSSafeReleaseNULL(fTxBuf);
            if (fTxLock) IOLockUnlock(fTxLock);
            IOLockLock(fRxLock);
            OSSafeReleaseNULL(fRxMap);
            OSSafeReleaseNULL(fRxQueue);
            IOLockUnlock(fRxLock);
            IOLockUnlock(fLock);
        }
        terminate();
        return kIOReturnSuccess;
    }

    void free() override {
        if (fSurfLock) { IOLockFree(fSurfLock); fSurfLock = nullptr; }
        if (fTxLock)   { IOLockFree(fTxLock);   fTxLock = nullptr; }
        if (fRxLock)   { IOLockFree(fRxLock);   fRxLock = nullptr; }
        if (fLock)     { IOLockFree(fLock);     fLock = nullptr; }
        super::free();
    }

    IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t) override {
        if (type != 0u) return kIOReturnBadArgument;
        IOLockLock(fLock);
        IOReturn rc = kIOReturnNotReady;
        if (fRxQueue) {
            fRxQueue->setNotificationPort(port);
            rc = kIOReturnSuccess;
        }
        IOLockUnlock(fLock);
        return rc;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (!a) return kIOReturnBadArgument;
        if (__atomic_load_n(&fClosed, __ATOMIC_ACQUIRE)) return kIOReturnNotOpen;

        /* Fast-path data selectors use independent locks so concurrent worker threads
         * sending replies and reading surfaces do not serialize on each other. */
        if (selector == X1E_VTPV_HOST_SEL_REPLY) {
            if (!a->scalarInput || a->scalarInputCount < 2u) return kIOReturnBadArgument;
            const uint32_t cid = uint32_t(a->scalarInput[0]);
            const uint64_t len = a->scalarInput[1];
            if (!cid || len < x1e_vtpv::kHeaderBytes || len > X1E_VTPV_HOST_TX_BUF_BYTES) {
                return kIOReturnBadArgument;
            }
            AppleVideoToolboxParavirtualizationUserClient *guest = AppleVideoToolboxParavirtualizationUserClient::retainClient(cid);
            if (!guest) return kIOReturnNotFound;

            IOLockLock(fTxLock);
            IOReturn rc = kIOReturnNotOpen;
            if (!__atomic_load_n(&fClosed, __ATOMIC_ACQUIRE) && fTxBuf) {
                const bool ok = guest->sendToGuest(
                    static_cast<const uint8_t *>(fTxBuf->getBytesNoCopy()), uint32_t(len));
                if (ok) __atomic_add_fetch(&x1e_vtpv::gState.hostReplies, 1ULL, __ATOMIC_RELAXED);
                rc = ok ? kIOReturnSuccess : kIOReturnOverrun;
            }
            IOLockUnlock(fTxLock);
            guest->release();
            return rc;
        }

        if (selector == X1E_VTPV_HOST_SEL_READ_SURFACE) {
            if (!a->scalarInput || a->scalarInputCount < 2u ||
                !a->structureOutput || a->structureOutputSize < sizeof(X1EVtSurfaceInfo)) {
                return kIOReturnBadArgument;
            }
            const uint32_t cid = uint32_t(a->scalarInput[0]);
            const uint32_t sid = uint32_t(a->scalarInput[1]);
            AppleVideoToolboxParavirtualizationUserClient *guest = AppleVideoToolboxParavirtualizationUserClient::retainClient(cid);
            if (!guest) return kIOReturnNotFound;

            X1EVtSurfaceInfo info = {};
            IOLockLock(fSurfLock);
            IOReturn rc = kIOReturnNotOpen;
            if (!__atomic_load_n(&fClosed, __ATOMIC_ACQUIRE) && fSurfBuf) {
                rc = guest->readGuestSurface(
                    sid, static_cast<uint8_t *>(fSurfBuf->getBytesNoCopy()),
                    X1E_VTPV_HOST_SURF_BUF_BYTES, info);
            }
            IOLockUnlock(fSurfLock);
            guest->release();
            if (rc == kIOReturnSuccess) {
                __atomic_add_fetch(&x1e_vtpv::gState.surfReads, 1ULL, __ATOMIC_RELAXED);
                memcpy(a->structureOutput, &info, sizeof(info));
                a->structureOutputSize = sizeof(info);
            } else {
                __atomic_add_fetch(&x1e_vtpv::gState.surfReadErrs, 1ULL, __ATOMIC_RELAXED);
            }
            return rc;
        }

        if (selector == X1E_VTPV_HOST_SEL_DROP_VIEWS) {
            if (!a->scalarInput || a->scalarInputCount < 1u) return kIOReturnBadArgument;
            AppleVideoToolboxParavirtualizationUserClient *guest =
                AppleVideoToolboxParavirtualizationUserClient::retainClient(uint32_t(a->scalarInput[0]));
            if (!guest) return kIOReturnNotFound;
            guest->dropViews();
            guest->release();
            return kIOReturnSuccess;
        }

        IOLockLock(fLock);
        if (fClosed) {
            IOLockUnlock(fLock);
            return kIOReturnNotOpen;
        }
        IOReturn rc = kIOReturnUnsupported;
        switch (selector) {
        case X1E_VTPV_HOST_SEL_ATTACH:
            if (!a->scalarOutput || a->scalarOutputCount < 4u) {
                rc = kIOReturnBadArgument;
                break;
            }
            if (!fRxQueue) {
                IOSharedDataQueue *q = IOSharedDataQueue::withCapacity(X1E_VTPV_HOST_RX_QUEUE_BYTES);
                if (!q) { rc = kIOReturnNoMemory; break; }
                IOMemoryDescriptor *md = q->getMemoryDescriptor();
                IOMemoryMap *qm = md ? md->createMappingInTask(fOwner, 0, kIOMapAnywhere) : nullptr;
                OSSafeReleaseNULL(md);
                if (!qm) { q->release(); rc = kIOReturnNoMemory; break; }
                IOLockLock(fRxLock);
                fRxQueue = q;
                fRxMap = qm;
                IOLockUnlock(fRxLock);
            }
            if (!fTxBuf) {
                IOBufferMemoryDescriptor *tb = IOBufferMemoryDescriptor::inTaskWithOptions(
                    kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
                    X1E_VTPV_HOST_TX_BUF_BYTES, page_size);
                IOMemoryMap *tm = tb ? tb->createMappingInTask(fOwner, 0, kIOMapAnywhere) : nullptr;
                if (!tm) { OSSafeReleaseNULL(tb); rc = kIOReturnNoMemory; break; }
                IOLockLock(fTxLock);
                fTxBuf = tb;
                fTxMap = tm;
                IOLockUnlock(fTxLock);
            }
            if (!fSurfBuf) {
                IOBufferMemoryDescriptor *sb = IOBufferMemoryDescriptor::inTaskWithOptions(
                    kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
                    X1E_VTPV_HOST_SURF_BUF_BYTES, page_size);
                IOMemoryMap *sm = sb ? sb->createMappingInTask(fOwner, 0, kIOMapAnywhere) : nullptr;
                if (!sm) { OSSafeReleaseNULL(sb); rc = kIOReturnNoMemory; break; }
                IOLockLock(fSurfLock);
                fSurfBuf = sb;
                fSurfMap = sm;
                IOLockUnlock(fSurfLock);
            }
            a->scalarOutput[0] = fRxMap->getAddress();
            a->scalarOutput[1] = fTxMap->getAddress();
            a->scalarOutput[2] = fSurfMap->getAddress();
            a->scalarOutput[3] = X1E_VTPV_HOST_SURF_BUF_BYTES;
            a->scalarOutputCount = 4u;
            rc = kIOReturnSuccess;
            break;

        case X1E_VTPV_HOST_SEL_SET_ACTIVE:
            if (!a->scalarInput || a->scalarInputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            }
            __atomic_store_n(&x1e_vtpv::gState.hostActive, a->scalarInput[0] ? 1u : 0u, __ATOMIC_RELEASE);
            if (a->scalarInputCount >= 2u) {
                __atomic_store_n(&x1e_vtpv::gState.hostDecEnabled, a->scalarInput[1] ? 1u : 0u, __ATOMIC_RELEASE);
            }
            IOLog("X1EVideoParavirt: host active=%u dec=%u\n",
                  __atomic_load_n(&x1e_vtpv::gState.hostActive, __ATOMIC_RELAXED),
                  __atomic_load_n(&x1e_vtpv::gState.hostDecEnabled, __ATOMIC_RELAXED));
            rc = kIOReturnSuccess;
            break;

        case X1E_VTPV_HOST_SEL_VPU_STATUS:
            if (!a->scalarOutput || a->scalarOutputCount < 2u) {
                rc = kIOReturnBadArgument;
                break;
            }
            a->scalarOutput[0] = x1e_vpu33::isReady() ? 1ULL : 0ULL;
            a->scalarOutput[1] = x1e_vpu33::kMaxSessions;
            a->scalarOutputCount = 2u;
            rc = kIOReturnSuccess;
            break;

        case X1E_VTPV_HOST_SEL_VPU_OPEN:
            if (!a->structureInput || a->structureInputSize < sizeof(X1EVtVpuOpenReq) ||
                !a->scalarOutput || a->scalarOutputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                X1EVtVpuOpenReq req{};
                memcpy(&req, a->structureInput, sizeof(req));
                if (req.width < 128u || req.width > 4096u || req.height < 128u || req.height > 2176u) {
                    rc = kIOReturnBadArgument;
                    break;
                }
                IOLockUnlock(fLock);
                uint32_t slot = 0;
                const int vrc = x1e_vpu33::apiOpenSession(
                    req.width, req.height, req.fps, req.bitrate,
                    req.qp_init, req.qp_min, req.qp_max, req.gop_frames,
                    req.is_hevc != 0u, slot);
                if (vrc == 0) {
                    a->scalarOutput[0] = slot;
                    a->scalarOutputCount = 1u;
                    return kIOReturnSuccess;
                }
                return kIOReturnError;
            }

        case X1E_VTPV_HOST_SEL_VPU_CLOSE:
            if (!a->scalarInput || a->scalarInputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                const uint32_t slot = uint32_t(a->scalarInput[0]);
                IOLockUnlock(fLock);
                x1e_vpu33::apiCloseSession(slot);
                return kIOReturnSuccess;
            }

        case X1E_VTPV_HOST_SEL_VPU_ENCODE:
            if (!a->structureInput || a->structureInputSize < sizeof(X1EVtVpuEncodeReq) ||
                !a->structureOutput || a->structureOutputSize < sizeof(X1EVtVpuEncodeResp)) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                X1EVtVpuEncodeReq req{};
                memcpy(&req, a->structureInput, sizeof(req));
                IOLockUnlock(fLock);
                IOLockLock(fSurfLock);
                IOReturn erc = kIOReturnNotOpen;
                X1EVtVpuEncodeResp resp{};
                if (!__atomic_load_n(&fClosed, __ATOMIC_ACQUIRE) && fSurfBuf) {
                    uint8_t *base = static_cast<uint8_t *>(fSurfBuf->getBytesNoCopy());
                    uint32_t outB = 0, picT = 0, encUs = 0;
                    const int vrc = x1e_vpu33::apiEncodeNv12FromBuf(
                        req.slot_id, base, X1E_VTPV_HOST_SURF_BUF_BYTES,
                        req.y_offset, req.y_stride,
                        req.uv_offset, req.uv_stride,
                        req.out_offset, req.out_cap,
                        req.pts_ns, (req.flags & X1E_VPU_ENC_FLAG_FORCE_IDR) != 0u,
                        outB, picT, encUs);
                    resp.out_bytes = outB;
                    resp.pic_type  = picT;
                    resp.enc_us    = encUs;
                    resp.status    = vrc;
                    erc = (vrc == 0) ? kIOReturnSuccess : kIOReturnError;
                }
                IOLockUnlock(fSurfLock);
                memcpy(a->structureOutput, &resp, sizeof(resp));
                a->structureOutputSize = sizeof(resp);
                return erc;
            }

        case X1E_VTPV_HOST_SEL_VPU_DEC_OPEN:
            if (!a->structureInput || a->structureInputSize < sizeof(X1EVtVpuDecOpenReq) ||
                !a->scalarOutput || a->scalarOutputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                X1EVtVpuDecOpenReq req{};
                memcpy(&req, a->structureInput, sizeof(req));
                if ((req.codec < 1u || req.codec > 4u) ||
                    req.width < 16u || req.width > 4096u || req.height < 16u || req.height > 2304u) {
                    rc = kIOReturnBadArgument;
                    break;
                }
                IOLockUnlock(fLock);
                x1e_vpu33::DecOpenCfg cfg{};
                cfg.codec       = (req.codec == 4u) ? X1E_HFI_CODEC_DEC_AV1
                                : (req.codec == 3u) ? X1E_HFI_CODEC_DEC_VP9
                                : (req.codec == 2u) ? X1E_HFI_CODEC_DEC_HEVC
                                : X1E_HFI_CODEC_DEC_AVC;
                cfg.activeW     = req.width;
                cfg.activeH     = req.height;
                cfg.codedW      = req.coded_w ? req.coded_w : req.width;
                cfg.codedH      = req.coded_h ? req.coded_h : req.height;
                cfg.bitDepth    = (req.bit_depth == 10u) ? 10u : 8u;
                cfg.profile     = req.profile;
                cfg.level       = req.level;
                cfg.tier        = req.tier;
                cfg.colorInfo   = req.color_info;
                cfg.decodeOrder = (req.decode_order != 0u);
                cfg.direct      = (req.decode_order & X1E_VPU_DEC_ORDER_DIRECT) != 0u;
                static_assert(x1e_vpu33::kMaxDecSessions == X1E_VPU_DEC_SESSIONS);
                uint32_t slot = 0;
                const int vrc = x1e_vpu33::apiDecOpen(cfg, slot);
                if (vrc == 0) {
                    a->scalarOutput[0] = slot;
                    a->scalarOutputCount = 1u;
                    return kIOReturnSuccess;
                }
                return kIOReturnError;
            }

        case X1E_VTPV_HOST_SEL_VPU_DEC_SUBMIT:
            if (!a->structureInput || a->structureInputSize < sizeof(X1EVtVpuDecSubmitReq)) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                X1EVtVpuDecSubmitReq req{};
                memcpy(&req, a->structureInput, sizeof(req));
                if (req.au_bytes == 0u || req.au_offset > X1E_VTPV_HOST_SURF_BUF_BYTES ||
                    req.au_bytes > X1E_VTPV_HOST_SURF_BUF_BYTES - req.au_offset) {
                    rc = kIOReturnBadArgument;
                    break;
                }
                IOLockUnlock(fLock);
                IOLockLock(fSurfLock);
                IOReturn erc = kIOReturnNotOpen;
                if (!__atomic_load_n(&fClosed, __ATOMIC_ACQUIRE) && fSurfBuf) {
                    const uint8_t *base = static_cast<const uint8_t *>(fSurfBuf->getBytesNoCopy());
                    bool systemError = false;
                    const int vrc = x1e_vpu33::apiDecSubmitAu(req.slot_id, base + req.au_offset,
                                                              req.au_bytes, req.token, systemError);
                    if (systemError) erc = kIOReturnDeviceError;
                    else erc = (vrc == 0) ? kIOReturnSuccess : (vrc == -11 ? kIOReturnBusy : kIOReturnError);
                }
                IOLockUnlock(fSurfLock);
                return erc;
            }

        case X1E_VTPV_HOST_SEL_VPU_DEC_POLL:
            if (!a->scalarInput || a->scalarInputCount < 2u ||
                !a->structureOutput || a->structureOutputSize < sizeof(X1EVtVpuDecPollResp)) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                const uint32_t slot = uint32_t(a->scalarInput[0]);
                const uint32_t timeoutMs = uint32_t(a->scalarInput[1]);
                IOLockUnlock(fLock);
                x1e_vpu33::DecFrameEvent ev{};
                bool systemError = false;
                const int pr = x1e_vpu33::apiDecPoll(slot, ev, timeoutMs, systemError);
                if (systemError) return kIOReturnDeviceError;
                X1EVtVpuDecPollResp resp{};
                if (pr > 0) {
                    resp.token      = ev.token;
                    resp.raw_idx    = ev.rawIdx;
                    resp.data_bytes = ev.dataBytes;
                    resp.width      = ev.width;
                    resp.height     = ev.height;
                    resp.crop_x     = ev.cropX;
                    resp.crop_y     = ev.cropY;
                    resp.stride     = ev.stride;
                    resp.uv_offset  = ev.uvOffset;
                    resp.scanline_y = ev.scanlineY;
                    resp.bit_depth  = ev.bitDepth;
                    resp.pic_type   = ev.picType;
                    resp.flags      = (ev.dropped ? X1E_VPU_DEC_POLL_DROPPED : 0u) |
                                      (ev.isLast ? X1E_VPU_DEC_POLL_LAST : 0u);
                    resp.status     = ev.status;
                } else if (pr == 0) {
                    resp.status = -35; /* EAGAIN */
                    if (x1e_vpu33::apiDecWantsTargets(slot)) resp.flags = X1E_VPU_DEC_POLL_TARGETS;
                } else {
                    resp.status = pr;
                }
                memcpy(a->structureOutput, &resp, sizeof(resp));
                a->structureOutputSize = sizeof(resp);
                return kIOReturnSuccess;
            }

        case X1E_VTPV_HOST_SEL_VPU_DEC_EMIT:
            if (!a->structureInput || a->structureInputSize < sizeof(X1EVtVpuDecEmitReq)) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                X1EVtVpuDecEmitReq req{};
                memcpy(&req, a->structureInput, sizeof(req));
                IOLockUnlock(fLock);

                AppleVideoToolboxParavirtualizationUserClient *guest = AppleVideoToolboxParavirtualizationUserClient::retainClient(req.client_id);
                if (!guest) return kIOReturnNotFound;

                IOLockLock(fSurfLock);
                const IOReturn erc = (!__atomic_load_n(&fClosed, __ATOMIC_ACQUIRE))
                    ? guest->writeGuestSurfaceFromRaw(req.surface_id, req.slot_id, req.raw_idx)
                    : kIOReturnNotOpen;
                IOLockUnlock(fSurfLock);
                guest->release();
                return erc;
            }

        case X1E_VTPV_HOST_SEL_VPU_DEC_ARM:
            if (!a->scalarInput || a->scalarInputCount < 2u || !a->scalarOutput || a->scalarOutputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                const uint32_t surfaceId = uint32_t(a->scalarInput[0]), slot = uint32_t(a->scalarInput[1]);
                IOLockUnlock(fLock);
                uint32_t rawIdx = 0;
                const IOReturn erc = AppleVideoToolboxParavirtualizationUserClient::armGuestSurface(surfaceId, slot, rawIdx);
                a->scalarOutput[0] = rawIdx;
                a->scalarOutputCount = 1u;
                return erc;
            }

        case X1E_VTPV_HOST_SEL_VPU_DEC_DRAIN:
            if (!a->scalarInput || a->scalarInputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                const uint32_t slot = uint32_t(a->scalarInput[0]);
                const bool keepAlive = (a->scalarInputCount >= 2u && a->scalarInput[1] != 0u);
                IOLockUnlock(fLock);
                const int vrc = x1e_vpu33::apiDecDrain(slot, keepAlive);
                return (vrc == 0) ? kIOReturnSuccess : kIOReturnError;
            }

        case X1E_VTPV_HOST_SEL_VPU_DEC_CLOSE:
            if (!a->scalarInput || a->scalarInputCount < 1u) {
                rc = kIOReturnBadArgument;
                break;
            } else {
                const uint32_t slot = uint32_t(a->scalarInput[0]);
                IOLockUnlock(fLock);
                x1e_vpu33::apiDecClose(slot);
                return kIOReturnSuccess;
            }
        }
        IOLockUnlock(fLock);
        return rc;
    }
};
OSDefineMetaClassAndStructors(X1EVideoHostUserClient, IOUserClient)

/* =========================================================================
 * IOService: AppleVideoToolboxParavirtualizationDriver
 * ========================================================================= */
class AppleVideoToolboxParavirtualizationDriver : public IOService {
    OSDeclareDefaultStructors(AppleVideoToolboxParavirtualizationDriver)
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        setProperty("IOUserClientClass", "AppleVideoToolboxParavirtualizationUserClient");
        /* WebKit's GPU profile opens this service only when the kernel reports a virtual device. Grant that one
         * process by signing identifier; web content stays sandboxed and the host client still needs admin. */
        setProperty("NativeSandboxGrantIdentity", "com.apple.WebKit.GPU");
        /* Chrome's GPU process, not its renderers. Zen's media decoder, not its web content, which has the same signature. */
        setProperty("NativeSandboxGrantDeveloper",
                    "EQHXZ8M8AV.com.google.Chrome.helper,9V5K9TP787.app.zen-browser.plugincontainer:rdd");
        registerService(kIOServiceSynchronous);
        IOLog("X1EVideoParavirt: AppleVideoToolboxParavirtualizationDriver published\n");
        return true;
    }

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override {
        if (!handler) return kIOReturnBadArgument;
        IOUserClient *uc = nullptr;
        if (type == X1E_VTPV_GUEST_CLIENT_TYPE) {
            uc = OSTypeAlloc(AppleVideoToolboxParavirtualizationUserClient);
        } else if (type == X1E_VTPV_HOST_CLIENT_TYPE) {
            uc = OSTypeAlloc(X1EVideoHostUserClient);
        } else {
            return kIOReturnBadArgument;
        }
        if (!uc) return kIOReturnNoMemory;
        if (!uc->initWithTask(owningTask, securityID, type, properties) ||
            !uc->attach(this) ||
            !uc->start(this)) {
            uc->detach(this);
            uc->release();
            return kIOReturnNotPrivileged;
        }
        *handler = uc;
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(AppleVideoToolboxParavirtualizationDriver, IOService)

namespace x1e_vtpv {

static void enqueueHostPacket(uint32_t kind, uint32_t clientId, int32_t pid,
                              const uint32_t *surfIds, uint32_t surfCount,
                              const uint8_t *payload, uint32_t payloadLen) {
    if (!gState.lock) return;
    X1EVideoHostUserClient *host = nullptr;
    IOLockLock(gState.lock);
    if (gState.host) {
        host = gState.host;
        host->retain();
    }
    IOLockUnlock(gState.lock);
    if (!host) return;

    const uint32_t total = uint32_t(sizeof(X1EVtHostPacketHeader)) + payloadLen;
    uint8_t stackBuf[512];
    uint8_t *pkt = (total <= sizeof(stackBuf)) ? stackBuf : static_cast<uint8_t *>(IOMalloc(total));
    if (pkt) {
        X1EVtHostPacketHeader hdr = {};
        hdr.kind = kind;
        hdr.client_id = clientId;
        hdr.pid = pid;
        hdr.surface_count = surfCount > X1E_VTPV_MAX_SIDEBAND_SURFACES ? X1E_VTPV_MAX_SIDEBAND_SURFACES : surfCount;
        for (uint32_t i = 0; i < hdr.surface_count; ++i) hdr.surface_ids[i] = surfIds[i];
        hdr.msg_len = payloadLen;
        memcpy(pkt, &hdr, sizeof(hdr));
        if (payloadLen && payload) memcpy(pkt + sizeof(hdr), payload, payloadLen);
        host->enqueueFromGuest(pkt, total);
        if (pkt != stackBuf) IOFree(pkt, total);
    }
    host->release();
}

static inline bool setArmIoParavirtCompat(bool enable) {
    IORegistryEntry *armIo = IORegistryEntry::fromPath("/arm-io", gIODTPlane);
    if (!armIo) return false;
    if (enable) {
        static const char kCompat[] = "arm-io,vmapple";
        OSData *d = OSData::withBytes(kCompat, sizeof(kCompat));
        if (d) {
            armIo->setProperty("compatible", d);
            d->release();
            __atomic_store_n(&gState.armIoCompat, 1u, __ATOMIC_RELEASE);
            IOLog("X1EVideoParavirt: /arm-io compatible set to arm-io,vmapple\n");
        }
    } else {
        armIo->removeProperty("compatible");
        __atomic_store_n(&gState.armIoCompat, 0u, __ATOMIC_RELEASE);
        IOLog("X1EVideoParavirt: /arm-io compatible removed\n");
    }
    armIo->release();
    return true;
}

static inline void publish() {
    if (__atomic_exchange_n(&gState.published, 1u, __ATOMIC_ACQ_REL) != 0u) return;
    gState.lock = IOLockAlloc();
    if (!gState.lock) return;

    uint32_t dis = 0u;
    if (PE_parse_boot_argn("x1e-vtpv", &dis, sizeof(dis)) && dis == 0u) {
        __atomic_store_n(&gState.enabled, 0u, __ATOMIC_RELEASE);
    }

    IOService *resources = IOService::getResourceService();
    auto *drv = OSTypeAlloc(AppleVideoToolboxParavirtualizationDriver);
    if (!drv || !resources || !drv->init() || !drv->attach(resources)) {
        OSSafeReleaseNULL(drv);
        return;
    }
    if (!drv->start(resources)) {
        drv->detach(resources);
        drv->release();
        return;
    }
    gState.driver = drv; /* retain for driver lifetime */
    if (__atomic_load_n(&gState.enabled, __ATOMIC_ACQUIRE) != 0u) {
        setArmIoParavirtCompat(true);
    }
}

static inline void formatStatus(char *out, size_t cap) {
    uint32_t openClients = 0u;
    if (gState.lock) {
        IOLockLock(gState.lock);
        for (uint32_t i = 0; i < kMaxClients; ++i)
            if (gState.clients[i]) ++openClients;
        IOLockUnlock(gState.lock);
    }
    snprintf(out, cap,
             "pub=%u en=%u armio=%u host=%u dec=%u clients=%u opens=%llu msgs=%llu rep=%llu surf=%llu err=%llu drop=%llu fb=%llu",
             __atomic_load_n(&gState.published, __ATOMIC_RELAXED),
             __atomic_load_n(&gState.enabled, __ATOMIC_RELAXED),
             __atomic_load_n(&gState.armIoCompat, __ATOMIC_RELAXED),
             __atomic_load_n(&gState.hostActive, __ATOMIC_RELAXED),
             __atomic_load_n(&gState.hostDecEnabled, __ATOMIC_RELAXED),
             openClients,
             (unsigned long long)__atomic_load_n(&gState.guestOpens, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&gState.guestMsgs, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&gState.hostReplies, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&gState.surfReads, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&gState.surfReadErrs, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&gState.drops, __ATOMIC_RELAXED),
             (unsigned long long)__atomic_load_n(&gState.fallbackReplies, __ATOMIC_RELAXED));
}

} /* namespace x1e_vtpv */
