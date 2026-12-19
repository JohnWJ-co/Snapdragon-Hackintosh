/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ECdspAbi.h: Shared kernel/userspace ABI for X1ECdspNpu (Qualcomm X1E80100
 * Hexagon CDSP / 45 TOPS NPU FastRPC driver on bare-metal macOS 27).
 */
#ifndef X1E_CDSP_ABI_H
#define X1E_CDSP_ABI_H

#include <stdint.h>

#define X1E_CDSP_SERVICE_NAME    "X1ECdspNpu"
#define X1E_CDSP_ABI_VERSION     1u
#define X1E_CDSP_MAX_INVOKE_ARGS 16u

enum {
    X1ECdspMethodGetInfo     = 0u,
    X1ECdspMethodInitAttach  = 1u,
    X1ECdspMethodInitCreate  = 2u,
    X1ECdspMethodBufAlloc    = 3u,
    X1ECdspMethodBufImport   = 4u,
    X1ECdspMethodBufFree     = 5u,
    X1ECdspMethodInvoke      = 6u,
    X1ECdspMethodPerfVote    = 7u,
    X1ECdspMethodAneDequeue  = 8u,
    X1ECdspMethodAneComplete = 9u,
    X1ECdspMethodSurfaceRW   = 10u,
};

#define X1E_ANE_MAX_STRUCT 3584u

enum {
    X1ECdspPdRoot    = 0u,
    X1ECdspPdUser    = 1u,
    X1ECdspPdSensors = 2u,
};

#define X1E_CDSP_ATTR_UNSIGNED_MODULE (1u << 3)
#define X1E_CDSP_MEM_FLAG_CONTIG      (1u << 0)
#define X1E_CDSP_MEM_FLAG_STATIC_RO   (1u << 1)
#define X1E_CDSP_MEM_FLAG_DSP_ONLY    (1u << 2)
#define X1E_CDSP_IMPORT_IOSURFACE     (1u << 0)

struct X1ECdspInfo {
    uint32_t abiVersion;
    uint32_t cdspReady;
    uint32_t glinkUp;
    uint32_t cbReg;
    uint32_t smmuBank;
    uint32_t sid;
    uint32_t pdMode;
    int32_t  clientId;
    uint64_t invokeCount;
    uint64_t mappedBytes;
};

struct X1ECdspAttachArgs {
    uint32_t pd;          // X1ECdspPdRoot / Sensors
    uint32_t reserved;
    int32_t  dspRet;
    int32_t  clientId;
};

struct X1ECdspCreateArgs {
    uint64_t shellUserVa; // user buffer holding fastrpc_shell_unsigned_3 / _3
    uint32_t shellLen;
    uint32_t attrs;       // e.g. X1E_CDSP_ATTR_UNSIGNED_MODULE
    uint32_t sigLen;
    uint32_t initMemBytes;// 0 -> auto max(4 MiB, shellLen * 4)
    char     comm[32];    // process name
    int32_t  dspRet;      // [out]
    int32_t  clientId;    // [out]
};

struct X1ECdspBufAllocIn {
    uint64_t size;
    uint32_t flags;       // X1ECdspMemFlagContig etc.
    uint32_t reserved;
};

struct X1ECdspBufAllocOut {
    uint32_t bufId;
    uint32_t cpuToken;    // pass to IOConnectMapMemory(..., cpuToken, ...)
    uint64_t dspIova;     // 64-bit DSP address: ((uint64_t)cbReg << 32) | iova32
    uint64_t alignedSize;
};

struct X1ECdspBufImportIn {
    uint64_t userVaOrSurfaceId; // user virtual address or IOSurfaceID when X1E_CDSP_IMPORT_IOSURFACE
    uint64_t size;
    uint32_t flags;
    uint32_t reserved;
};

struct X1ECdspBufImportOut {
    uint32_t bufId;
    uint32_t reserved;
    uint64_t dspIova;
    uint64_t alignedSize;
};

struct X1ECdspBufFreeIn {
    uint32_t bufId;
    uint32_t reserved;
};

struct X1ECdspInvokeArg {
    uint64_t ptr;         // user VA (inline) or offset within bufId (when bufId != 0)
    uint64_t length;
    uint32_t bufId;       // 0 = inline copy, != 0 = zero-copy mapped DMA buffer
    uint32_t attr;
};

struct X1ECdspInvokeIn {
    uint32_t handle;
    uint32_t sc;
    uint32_t timeoutMs;
    uint32_t flags;
    struct X1ECdspInvokeArg args[X1E_CDSP_MAX_INVOKE_ARGS];
};

struct X1ECdspInvokeOut {
    int32_t  dspRet;
    uint32_t reserved;
};

struct X1ECdspPerfVoteIn {
    uint32_t enable;      // 1 = boost NSP + DDR BW floor, 0 = release
    uint32_t nspLevel;    // 0 = max
};

struct X1ECdspSurfaceRWIn {
    uint32_t surfaceId;
    uint32_t op;          // 0 = read (IOSurface -> userVa), 1 = write (userVa -> IOSurface)
    uint64_t offset;
    uint64_t len;
    uint64_t userVa;
};

struct X1ECdspSurfaceRWOut {
    uint64_t bytesDone;
    uint64_t surfaceCap;
};

struct X1ECdspAneDequeueIn {
    uint32_t timeoutMs;
    uint32_t reserved;
};

struct X1ECdspAneReq {
    uint64_t reqId;
    uint32_t pid;
    uint32_t ucType;
    uint32_t selector;
    uint32_t isAsync;
    uint32_t scalarInCnt;
    uint32_t structInSz;
    uint32_t structOutCap;
    uint32_t reserved;
    uint64_t scalarIn[16];
    uint8_t  structIn[X1E_ANE_MAX_STRUCT];
};

struct X1ECdspAneResp {
    uint64_t reqId;
    int32_t  kr;
    uint32_t sendAsync;
    int32_t  asyncStatus;
    uint32_t asyncRefCnt;
    uint32_t scalarOutCnt;
    uint32_t structOutSz;
    uint64_t scalarOut[16];
    uint64_t asyncRefs[16];
    uint8_t  structOut[X1E_ANE_MAX_STRUCT];
};

#if defined(__cplusplus)
static_assert(sizeof(struct X1ECdspAneReq) <= 4096u, "X1ECdspAneReq exceeds inline IOKit 4KB limit");
static_assert(sizeof(struct X1ECdspAneResp) <= 4096u, "X1ECdspAneResp exceeds inline IOKit 4KB limit");
#else
_Static_assert(sizeof(struct X1ECdspAneReq) <= 4096u, "X1ECdspAneReq exceeds inline IOKit 4KB limit");
_Static_assert(sizeof(struct X1ECdspAneResp) <= 4096u, "X1ECdspAneResp exceeds inline IOKit 4KB limit");
#endif

#endif /* X1E_CDSP_ABI_H */
