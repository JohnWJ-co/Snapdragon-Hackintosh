/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_ABI_H
#define NATIVE_ADRENO_ABI_H
#include <stdint.h>

/* Versioned kernel/user-client wire ABI for the native Adreno driver. This is
 * NOT the Metal, IOKit or Turnip ABI and it does not describe an ioctl. The
 * IOKit service will copy exactly these fixed-size records across its external
 * methods. All fields are little endian; both participants are ARM64. Every
 * array is inside one fixed record so a caller cannot pass a length that
 * disagrees with the storage. Unknown versions, methods and flags are refused
 * rather than ignored. */
enum {
    NativeAdrenoAbiVersion = 2,
    NativeAdrenoAbiMaxBuffers = 128,   /* a frame's IBs in one submission (Turnip splits a larger one) */
    NativeAdrenoMethodQuery = 1,
    NativeAdrenoMethodBoAlloc = 2,
    NativeAdrenoMethodBoMap = 3,
    NativeAdrenoMethodBoFree = 4,
    NativeAdrenoMethodSubmit = 5,
    NativeAdrenoMethodWaitFence = 6,
    NativeAdrenoMethodGetTimestamp = 7,
    NativeAdrenoMethodGetStatus = 8,
    NativeAdrenoMethodSetMetadata = 9,
    NativeAdrenoMethodGetMetadata = 10,
    NativeAdrenoMethodCreateQueue = 11,
    NativeAdrenoMethodCloseQueue = 12,
    NativeAdrenoMethodBoCpuMap = 13,
    NativeAdrenoMethodBoCpuUnmap = 14,
    NativeAdrenoMethodGetDeviceInfo = 15,
    NativeAdrenoMethodBoImport = 16,
    NativeAdrenoMethodSetPriority = 17,
    NativeAdrenoMethodNote = 18,
    NativeAdrenoMethodSubmitManifest = 19,
    NativeAdrenoMethodGetSurfaceGen = 20,
    NativeAdrenoMethodSubmitManifestFlex = 21,
    NativeAdrenoMethodBindScanoutUbwc = 22,
    NativeAdrenoAbiMaxManifestAccesses = 40,
    NativeAdrenoAbiMaxManifestFlexBuffers = 32,
    NativeAdrenoAbiMaxManifestFlexAccesses = 160,
    NativeAdrenoAbiMaxManifestFlexEntries = 168,
    NativeAdrenoAbiMaxManifestFlexWireBytes = 4080,
    NativeAdrenoAbiMetadataBytes = 64
};
struct NativeAdrenoAbiParams {
    uint32_t abi_version;
    uint32_t input_bits;          /* GPU VA bits below 2^input_bits */
    uint32_t output_bits;         /* physical address bits */
    uint32_t flags;               /* NativeAdrenoParams* bitmask */
    uint64_t max_bo_bytes;
};
enum {
    NativeAdrenoParamsHostImport = 1,          /* BoImport pins the caller's own pages (an IOSurface's) as a BO */
    NativeAdrenoParamsOwnedCoherent = 2,       /* BOs are cacheable for the CPU and mapped write-back inner-shareable for the GPU (IO coherence) */
    NativeAdrenoParamsMemoryPressure = 4,      /* now: the system could not give the last user BO its memory; give cached BOs back */
    NativeAdrenoParamsSubmitManifest = 8,      /* Method 19 (NativeAdrenoMethodSubmitManifest) supported */
    NativeAdrenoParamsSubmitManifestSeed = 16, /* Method 19 access entries carry cpu_tag / IOSurface seed */
    NativeAdrenoParamsStatusPage = 32,         /* clientMemoryForType('STAT') RO shared status page supported */
    NativeAdrenoParamsSubmitManifestFlex = 64, /* Method 21 (NativeAdrenoMethodSubmitManifestFlex) supported */
    NativeAdrenoParamsImportRwCoherent = 128,   /* Reserved for upstream UniXNU/NativeMetal IMPORT_RW_COHERENT */
    NativeAdrenoParamsImportUncachedProbe = 256, /* Reserved for upstream UniXNU/NativeMetal IMPORT_UNCACHED_PROBE */
    NativeAdrenoParamsScanoutUbwc = 1024        /* X1E extension (1u << 10): Method 22 (NativeAdrenoMethodBindScanoutUbwc) supported */
};
enum {
    NativeAdrenoStatusPageMemoryType = 0x53544154u, /* 'STAT' */
    NativeAdrenoStatusPageMagic      = 0x41445253u, /* 'ADRS' */
    NativeAdrenoStatusPageVersion    = 1u,
    NativeAdrenoStatusFlagIrqRetire  = 1u << 0,
    NativeAdrenoStatusFlagPoisoned   = 1u << 1,
    NativeAdrenoStatusFlagPreemption = 1u << 2,
    NativeAdrenoStatusFlagScanoutUbwc = 1u << 3
};
enum {
    NativeAdrenoAccessWrite = 1u << 31,
    NativeAdrenoAccessRead  = 1u << 30
};
struct NativeAdrenoAbiBoAlloc {
    uint64_t bytes;               /* 4KiB multiple, <= max_bo_bytes */
    uint32_t align_log2;          /* 12..24 */
    uint32_t contiguous;          /* 1 requires one raw physical span */
};
struct NativeAdrenoAbiBoAllocReply {
    uint64_t handle;              /* opaque to userspace, nonzero */
};
/* Pins [address, address + bytes) of the CALLING task and makes it a BO (reply: NativeAdrenoAbiBoAllocReply). The pages stay wired
 * until BoFree; they keep the caller's own CPU mapping and cache mode, so the caller cleans its caches before GPU use and invalidates
 * them after GPU writes (the GPU maps them non-cacheable). An imported BO has no CPU-map token. */
struct NativeAdrenoAbiBoImport {
    uint64_t address;             /* 4KiB aligned */
    uint64_t bytes;               /* 4KiB multiple, <= max_bo_bytes */
};
struct NativeAdrenoAbiBoMap {
    uint64_t handle;
    uint64_t iova;                /* 4KiB aligned, inside the mounted aperture */
    uint32_t permissions;         /* bit0 read, bit1 write; read required */
    uint32_t writeback;           /* 0 normal non-coherent, 1 WB/WA */
    uint32_t shareability;        /* 2 outer, 3 inner */
    uint32_t reserved;            /* zero */
};
struct NativeAdrenoAbiBoMapReply {
    uint64_t iova;
};
struct NativeAdrenoAbiBoFree {
    uint64_t handle;
};
struct NativeAdrenoAbiSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    uint64_t bytes;               /* 4-byte multiple, dword count = bytes/4 */
};
struct NativeAdrenoAbiSubmit {
    uint32_t buffer_count;        /* 1..NativeAdrenoAbiMaxBuffers */
    uint32_t reserved;            /* zero */
    uint64_t queue;               /* open queue; 0 is created by open() */
    uint64_t wait_fence;          /* zero or an earlier fence of this client */
    uint64_t wait_timeout_ns;     /* used only when wait_fence is nonzero */
    NativeAdrenoAbiSubmitBuffer buffers[NativeAdrenoAbiMaxBuffers];
};
struct NativeAdrenoAbiSubmitAccess {
    uint64_t handle;
    uint32_t offset_pages;
    uint32_t pages_and_flags;
    uint64_t cpu_tag;
};
struct NativeAdrenoAbiSubmitManifest {
    NativeAdrenoAbiSubmit base;
    uint32_t manifest_flags;
    uint32_t access_count;
    uint64_t manifest_seq;
    NativeAdrenoAbiSubmitAccess accesses[NativeAdrenoAbiMaxManifestAccesses];
};
struct NativeAdrenoAbiSubmitManifestFlexHdr {
    uint32_t buffer_count;    /* 1..NativeAdrenoAbiMaxManifestFlexBuffers */
    uint32_t access_count;    /* 0..NativeAdrenoAbiMaxManifestFlexAccesses */
    uint32_t manifest_flags;
    uint32_t reserved;
    uint64_t queue;
    uint64_t wait_fence;
    uint64_t wait_timeout_ns;
    uint64_t manifest_seq;
};
static_assert(sizeof(NativeAdrenoAbiSubmitManifestFlexHdr) == 48, "Method 21 header must be 48 B");
struct NativeAdrenoAbiSurfaceGenQuery {
    uint64_t handle;
};
struct NativeAdrenoAbiSurfaceGenReply {
    uint64_t surface_gen;
};
struct NativeAdrenoAbiBindScanoutUbwc {
    uint32_t iosurface_id;   /* nonzero IOSurfaceID */
    uint32_t width;          /* 2944 (ignored when bo_handle == 0 unbind) */
    uint32_t height;         /* 1840 */
    uint32_t pixel_offset;   /* 0x16000 (90112 B, 4K aligned) */
    uint32_t pixel_stride;   /* 0x2E00 (11776 B) */
    uint32_t meta_stride;    /* 0xC0 (192 B) */
    uint32_t format;         /* 0 = BGRA8 (WZYX UBWC 4.0) */
    uint32_t flags;          /* reserved, must be 0 */
    uint64_t bo_handle;      /* 0 = unbind iosurface_id; nonzero = client owned BO handle */
};
/* M4.9 R2-1: 64-byte seqlock cache-line record at offset 0 of the RO 'STAT' shared status page. */
struct NativeAdrenoSharedStatus {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;
    uint32_t flags;
    uint32_t submitted;
    uint32_t global_retired;
    uint32_t ring_retired[2];
    uint32_t fault_epoch;
    uint32_t suspends;
    uint32_t recovery_epoch;
    uint32_t reserved[5];
};
struct NativeAdrenoAbiMetadata {
    uint64_t handle;              /* object identity */
    uint32_t bytes;               /* set: length; get: requested capacity */
    uint32_t reserved;            /* zero */
    char text[NativeAdrenoAbiMetadataBytes]; /* raw bytes, not NUL terminated */
};
struct NativeAdrenoAbiSubmitReply {
    uint64_t fence;               /* nonzero CP timestamp value */
};
struct NativeAdrenoAbiWaitFence {
    uint64_t fence;
    uint64_t timeout_ns;          /* 0 polls once */
};
struct NativeAdrenoAbiTimestamp {
    uint64_t ticks;               /* GPU always-on counter value */
};
struct NativeAdrenoAbiBoCpuMap {
    uint64_t handle;
};
struct NativeAdrenoAbiBoCpuMapReply {
    uint32_t token;               /* clientMemoryForType selector */
    uint32_t reserved;            /* zero */
    uint64_t bytes;               /* bytes the mapping covers */
};
struct NativeAdrenoAbiBoCpuUnmap {
    uint64_t handle;
    uint32_t token;               /* exactly the token returned by map */
    uint32_t reserved;            /* zero */
};
/* The GPU priorities the process's Metal queues asked for, in Metal's numbering (MTLGPUPriority: 0 high, 1 normal, 2 low, 3 disabled,
 * 4 normal-high, 5 real-time; the strongest of its queues): foreground while the process renders visible UI, background otherwise (its
 * GPU role, task_get_gpu_role). A new connection has normal and disabled, a new Metal queue's values. */
struct NativeAdrenoAbiPriority {
    uint32_t foreground;          /* 0..5, 3 refused */
    uint32_t background;          /* 0..5 */
};
/* A note a process leaves in the kernel's log (the board's export writes it as a row of kernel.rings.txt), for what only the process knows
 * and has no file of its own to put it in (a sandboxed extension): its slow render passes and the pipelines it made or was refused.
 * kind 1 pass, 2 pipeline; the words are the kind's record (NativeAdrenoNotePass, NativeAdrenoNotePipeline in the frontend). */
enum { NativeAdrenoNoteWords = 30, NativeAdrenoNotePass = 1, NativeAdrenoNotePipeline = 2 };
struct NativeAdrenoAbiNote {
    uint32_t kind;
    uint32_t count;               /* words used, <= NativeAdrenoNoteWords */
    uint32_t words[NativeAdrenoNoteWords];
};
struct NativeAdrenoAbiQueue {
    uint64_t queue;               /* zero for create, an open id for close */
};
struct NativeAdrenoAbiQueueReply {
    uint64_t queue;               /* nonzero id of the created queue */
};
struct NativeAdrenoAbiStatus {
    uint64_t faults;              /* monotonic; change means context lost */
    uint64_t suspends;            /* monotonic suspend/reset count */
};
/* Fixed facts of the mounted GPU that the Vulkan driver needs and cannot derive: all come from the board code, which takes
 * them from the pinned sources (a6xx catalog, UBWC config, the programmed UCHE ranges), never from a guess. */
enum {
    NativeAdrenoDeviceClientIova = 1,     /* flags: the client chooses BO addresses (BoMap iova) */
    NativeAdrenoDeviceCachedCoherent = 2  /* flags: unused until IO-coherent BO memory exists */
};
struct NativeAdrenoAbiDeviceInfo {
    uint32_t chip_id;             /* ADRENO_CHIPID, e.g. 0x43050a01 */
    uint32_t gmem_bytes;
    uint64_t gmem_base;           /* UCHE GMEM window start (GPU address) */
    uint64_t uche_trap_base;
    uint64_t va_start;            /* first GPU address the client may map */
    uint64_t va_size;
    uint32_t highest_bank_bit;
    uint32_t ubwc_swizzle;        /* bit0 level 1, bit1 level 2, bit2 level 3 */
    uint32_t macrotile_mode;      /* 0 four channel, 1 eight channel */
    uint32_t ubwc_version;        /* encoder version, 4 for UBWC 4.0 */
    uint32_t flags;
    uint32_t reserved;            /* zero */
};
#if defined(__cplusplus)
static_assert(sizeof(NativeAdrenoAbiDeviceInfo) == 64, "ABI device info layout");
static_assert(sizeof(NativeAdrenoAbiParams) == 24, "ABI params layout");
static_assert(sizeof(NativeAdrenoAbiBoAlloc) == 16, "ABI alloc layout");
static_assert(sizeof(NativeAdrenoAbiBoMap) == 32, "ABI map layout");
static_assert(sizeof(NativeAdrenoAbiBoImport) == 16, "ABI import layout");
static_assert(sizeof(NativeAdrenoAbiSubmitBuffer) == 24, "ABI buffer layout");
static_assert(sizeof(NativeAdrenoAbiSubmit) == 32 + 24 * NativeAdrenoAbiMaxBuffers, "ABI submit layout");
static_assert(sizeof(NativeAdrenoAbiSubmitAccess) == 24, "ABI submit access layout");
static_assert(sizeof(NativeAdrenoAbiSubmitManifest) == 4080, "ABI submit manifest layout");
static_assert(sizeof(NativeAdrenoAbiSurfaceGenQuery) == 8, "ABI surface gen query layout");
static_assert(sizeof(NativeAdrenoAbiSurfaceGenReply) == 8, "ABI surface gen reply layout");
static_assert(sizeof(NativeAdrenoAbiBindScanoutUbwc) == 40, "ABI bind scanout ubwc layout");
static_assert(sizeof(NativeAdrenoSharedStatus) == 64, "ABI shared status layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuMap) == 8, "ABI cpu map layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuMapReply) == 16, "ABI cpu map reply layout");
static_assert(sizeof(NativeAdrenoAbiBoCpuUnmap) == 16, "ABI cpu unmap layout");
static_assert(sizeof(NativeAdrenoAbiQueue) == 8, "ABI queue layout");
static_assert(sizeof(NativeAdrenoAbiQueueReply) == 8, "ABI queue reply layout");
static_assert(sizeof(NativeAdrenoAbiMetadata) == 80, "ABI metadata layout");
static_assert(sizeof(NativeAdrenoAbiWaitFence) == 16, "ABI wait layout");
static_assert(sizeof(NativeAdrenoAbiTimestamp) == 8, "ABI timestamp layout");
static_assert(sizeof(NativeAdrenoAbiStatus) == 16, "ABI status layout");
static_assert(NativeAdrenoParamsScanoutUbwc == 1024u, "ScanoutUbwc bit must stay at 1u << 10");
static_assert(NativeAdrenoParamsScanoutUbwc != NativeAdrenoParamsImportRwCoherent &&
              NativeAdrenoParamsScanoutUbwc != NativeAdrenoParamsImportUncachedProbe,
              "ScanoutUbwc bit must not collide with upstream params flags");
static_assert((NativeAdrenoParamsHostImport | NativeAdrenoParamsOwnedCoherent |
               NativeAdrenoParamsMemoryPressure | NativeAdrenoParamsSubmitManifest |
               NativeAdrenoParamsSubmitManifestSeed | NativeAdrenoParamsStatusPage |
               NativeAdrenoParamsSubmitManifestFlex | NativeAdrenoParamsImportRwCoherent |
               NativeAdrenoParamsImportUncachedProbe | NativeAdrenoParamsScanoutUbwc) == 0x5FFu,
              "NativeAdrenoParams bits must be mutually disjoint");
#endif
#endif
