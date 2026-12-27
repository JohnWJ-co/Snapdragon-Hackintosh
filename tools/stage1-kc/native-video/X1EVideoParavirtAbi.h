/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1EVideoParavirtAbi.h — Shared ABI between kernel AppleVideoToolboxParavirtualizationDriver
 * (X1EVideoParavirt.h) and userspace host daemon (x1e-vt-encoderd).
 */
#ifndef X1E_VIDEO_PARAVIRT_ABI_H
#define X1E_VIDEO_PARAVIRT_ABI_H

#include <stdint.h>

#define X1E_VTPV_SERVICE_NAME       "AppleVideoToolboxParavirtualizationDriver"
#define X1E_VTPV_GUEST_CLIENT_TYPE  0u
#define X1E_VTPV_HOST_CLIENT_TYPE   1u

/* Host user-client external method selectors */
#define X1E_VTPV_HOST_SEL_ATTACH        0u  /* out[4]: rxQueueAddr, txBufAddr, surfBufAddr, surfBufCap */
#define X1E_VTPV_HOST_SEL_REPLY         1u  /* in[2]: clientId, msgLen (payload in txBuf[0..msgLen]) */
#define X1E_VTPV_HOST_SEL_READ_SURFACE  2u  /* in[2]: clientId, surfaceId; structOut: X1EVtSurfaceInfo (pixels in surfBuf) */
#define X1E_VTPV_HOST_SEL_SET_ACTIVE    3u  /* in[2]: active (0/1), decEnabled (0/1) */
#define X1E_VTPV_HOST_SEL_VPU_STATUS    4u  /* out[2]: vpuReady (0/1), maxSessions */
#define X1E_VTPV_HOST_SEL_VPU_OPEN      5u  /* structIn: X1EVtVpuOpenReq; out[1]: slotId */
#define X1E_VTPV_HOST_SEL_VPU_ENCODE    6u  /* structIn: X1EVtVpuEncodeReq; structOut: X1EVtVpuEncodeResp */
#define X1E_VTPV_HOST_SEL_VPU_CLOSE     7u  /* in[1]: slotId */
#define X1E_VTPV_HOST_SEL_VPU_DEC_OPEN   8u  /* structIn: X1EVtVpuDecOpenReq; out[1]: slotId */
/* DEC_SUBMIT and DEC_POLL report HFI SYSTEM_ERR via kIOReturnDeviceError. */
#define X1E_VTPV_HOST_SEL_VPU_DEC_SUBMIT 9u  /* structIn: X1EVtVpuDecSubmitReq (AU in surfBuf[au_offset..+au_bytes]) */
#define X1E_VTPV_HOST_SEL_VPU_DEC_POLL   10u /* in[2]: slotId, timeoutMs; structOut: X1EVtVpuDecPollResp */
#define X1E_VTPV_HOST_SEL_VPU_DEC_EMIT   11u /* structIn: X1EVtVpuDecEmitReq */
#define X1E_VTPV_HOST_SEL_VPU_DEC_DRAIN  12u /* in[2]: slotId, keepAlive (0/1) */
#define X1E_VTPV_HOST_SEL_VPU_DEC_CLOSE  13u /* in[1]: slotId */
#define X1E_VTPV_HOST_SEL_VPU_DEC_ARM    14u /* in[2]: surfaceId or 0, slotId; out[1]: raw index */
#define X1E_VTPV_HOST_SEL_DROP_VIEWS     15u /* in[1]: clientId; unmaps its pictures, after a session ended */

#define X1E_VTPV_MAX_SIDEBAND_SURFACES  5u
#define X1E_VTPV_HOST_RX_QUEUE_BYTES    (4u * 1024u * 1024u)
#define X1E_VTPV_HOST_TX_BUF_BYTES      (4u * 1024u * 1024u)
#define X1E_VTPV_HOST_SURF_BUF_BYTES    (32u * 1024u * 1024u)

/* Packet kinds enqueued on Host rxQueue (Guest -> Host) */
#define X1E_VTPV_PKT_MESSAGE        1u
#define X1E_VTPV_PKT_UUID_REMOVED   2u
#define X1E_VTPV_PKT_CLIENT_CLOSED  3u

typedef struct X1EVtHostPacketHeader {
    uint32_t kind;
    uint32_t client_id;
    int32_t  pid;
    uint32_t surface_count;
    uint32_t surface_ids[X1E_VTPV_MAX_SIDEBAND_SURFACES];
    uint32_t msg_len; /* bytes immediately following this header */
} X1EVtHostPacketHeader;

typedef struct X1EVtSurfacePlane {
    uint64_t width;
    uint64_t height;
    uint64_t offset;
    uint64_t stride;
    uint32_t nonlinear;
    uint32_t reserved;
} X1EVtSurfacePlane;

typedef struct X1EVtSurfaceInfo {
    uint32_t surface_id;
    uint32_t pixel_format;
    uint32_t plane_count;
    uint32_t bytes_copied;
    uint64_t alloc_size;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_row;
    uint32_t flags;
    X1EVtSurfacePlane planes[4];
} X1EVtSurfaceInfo;

/* VPU33 hardware encoder host IPC structs (pixels & Annex-B bitstream live in surfBuf) */
#define X1E_VPU_ENC_FLAG_FORCE_IDR      0x00000001u

typedef struct X1EVtVpuOpenReq {
    uint32_t width;
    uint32_t height;
    uint32_t fps;
    uint32_t bitrate;
    uint32_t qp_init;
    uint32_t qp_min;
    uint32_t qp_max;
    uint32_t gop_frames;
    uint32_t is_hevc;
    uint32_t reserved;
} X1EVtVpuOpenReq;

typedef struct X1EVtVpuEncodeReq {
    uint32_t slot_id;
    uint32_t flags;
    uint32_t y_offset;
    uint32_t y_stride;
    uint32_t uv_offset;
    uint32_t uv_stride;
    uint32_t out_offset;
    uint32_t out_cap;
    uint64_t pts_ns;
} X1EVtVpuEncodeReq;

typedef struct X1EVtVpuEncodeResp {
    uint32_t out_bytes;
    uint32_t pic_type;
    uint32_t enc_us;
    int32_t  status;
} X1EVtVpuEncodeResp;

typedef struct X1EVtVpuDecOpenReq {
    uint32_t codec;       /* 1=H264, 2=HEVC, 3=VP9, 4=AV1 */
    uint32_t width;
    uint32_t height;
    uint32_t coded_w;
    uint32_t coded_h;
    uint32_t bit_depth;   /* 8 or 10 */
    uint32_t profile;
    uint32_t level;
    uint32_t tier;
    uint32_t color_info;
    uint32_t decode_order; /* X1E_VPU_DEC_ORDER_* */
    uint32_t reserved;
} X1EVtVpuDecOpenReq;

typedef struct X1EVtVpuDecSubmitReq {
    uint32_t slot_id;
    uint32_t au_offset;   /* offset in surfBuf */
    uint32_t au_bytes;
    uint32_t reserved;
    uint64_t token;
} X1EVtVpuDecSubmitReq;

#define X1E_VPU_DEC_SESSIONS     8u /* open at once, if their pictures fit (X1EDecSlots.h) */
#define X1E_VPU_DEC_POLL_DROPPED (1u << 0)
#define X1E_VPU_DEC_POLL_LAST    (1u << 1)
#define X1E_VPU_DEC_POLL_TARGETS (1u << 2) /* with EAGAIN: the session decodes into the pictures given by DEC_ARM */
#define X1E_VPU_DEC_ORDER_DECODE (1u << 0)
#define X1E_VPU_DEC_ORDER_DIRECT (1u << 1) /* ask for that */
#define X1E_VPU_DEC_PIC_NOSHOW   0x40u /* pic_type, matches X1E_HFI_PIC_NOSHOW */

typedef struct X1EVtVpuDecPollResp {
    uint64_t token;
    uint32_t raw_idx;
    uint32_t data_bytes;
    uint32_t width;
    uint32_t height;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t stride;
    uint32_t uv_offset;
    uint32_t scanline_y;
    uint32_t bit_depth;
    uint32_t pic_type;
    uint32_t flags;       /* X1E_VPU_DEC_POLL_* */
    int32_t  status;      /* 0=event ready, -35=EAGAIN, <0=fatal */
    uint32_t reserved;
} X1EVtVpuDecPollResp;

typedef struct X1EVtVpuDecEmitReq {
    uint32_t client_id;
    uint32_t surface_id;
    uint32_t slot_id;
    uint32_t raw_idx;
    uint32_t reserved;
} X1EVtVpuDecEmitReq;

#endif /* X1E_VIDEO_PARAVIRT_ABI_H */
