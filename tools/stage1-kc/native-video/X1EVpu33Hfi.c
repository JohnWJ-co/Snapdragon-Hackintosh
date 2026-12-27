/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1EVpu33Hfi.c — Clean-room HFI Gen2 ring queue & encoder message codec for
 * Snapdragon X Elite (X1E80100) VPU33.
 */
#include "X1EVpu33Hfi.h"
#include <string.h>

static inline void hfi_mb(void)
{
#if defined(__aarch64__)
    __asm__ volatile("dmb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}

static inline uint32_t align_up_u32(uint32_t v, uint32_t a)
{
    return (v + (a - 1u)) & ~(a - 1u);
}

static inline volatile X1EHfiQueueTable *q_table_ptr(const X1EHfiQueueCtx *ctx)
{
    return (volatile X1EHfiQueueTable *)ctx->base_va;
}

static inline volatile uint8_t *q_ring_ptr(const X1EHfiQueueCtx *ctx, uint32_t qid)
{
    return ctx->base_va + sizeof(X1EHfiQueueTable) + (size_t)qid * X1E_HFI_QUEUE_BYTES_EACH;
}

static void copy_to_volatile(volatile uint8_t *dst, const uint8_t *src, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
        dst[i] = src[i];
}

static void copy_from_volatile(uint8_t *dst, const volatile uint8_t *src, uint32_t n)
{
    for (uint32_t i = 0; i < n; ++i)
        dst[i] = src[i];
}

void x1e_hfi_queues_init(const X1EHfiQueueCtx *ctx)
{
    volatile X1EHfiQueueTable *tbl = q_table_ptr(ctx);
    const char *label = "x1e-vpu33-hfi";

    for (size_t i = 0; i < sizeof(X1EHfiQueueTable); ++i)
        ctx->base_va[i] = 0;

    tbl->version      = 0u;
    tbl->size         = (uint32_t)sizeof(X1EHfiQueueTable);
    tbl->qhdr0_offset = (uint32_t)(sizeof(X1EHfiQueueTable) -
                                   sizeof(X1EHfiQueueHeader) * X1E_HFI_Q_NUM);
    tbl->qhdr_size    = (uint32_t)sizeof(X1EHfiQueueHeader);
    tbl->num_q        = X1E_HFI_Q_NUM;
    tbl->num_active_q = X1E_HFI_Q_NUM;
    tbl->device_addr  = (uint64_t)ctx->base_iova;

    for (size_t i = 0; label[i] != '\0' && i < sizeof(tbl->name) - 1u; ++i)
        tbl->name[i] = label[i];

    for (uint32_t q = 0; q < X1E_HFI_Q_NUM; ++q) {
        volatile X1EHfiQueueHeader *h = &tbl->q_hdr[q];
        uint32_t q_off = (uint32_t)(sizeof(X1EHfiQueueTable) + (size_t)q * X1E_HFI_QUEUE_BYTES_EACH);
        h->status        = 1u;
        h->start_addr    = ctx->base_iova + q_off;
        h->queue_type    = (uint16_t)q;
        h->header_type   = X1E_HFI_Q_DFLT_HDR_TYPE;
        h->q_size        = X1E_HFI_QUEUE_BYTES_EACH / 4u;
        h->pkt_size      = 0u;
        h->pkt_drop_cnt  = 0u;
        h->rx_wm         = 1u;
        h->tx_wm         = 1u;
        h->rx_req        = (q == X1E_HFI_Q_DBG) ? 0u : 1u;
        h->tx_req        = 0u;
        h->rx_irq_status = 0u;
        h->tx_irq_status = 0u;
        h->read_idx      = 0u;
        h->write_idx     = 0u;
    }

    if (ctx->sfr_va) {
        for (uint32_t i = 0; i < X1E_HFI_SFR_BYTES / 4u; ++i)
            ctx->sfr_va[i] = 0u;
        ctx->sfr_va[0] = X1E_HFI_SFR_BYTES;
    }
    hfi_mb();
}

int x1e_hfi_queue_push_cmd(const X1EHfiQueueCtx *ctx, const void *msg, uint32_t bytes)
{
    if (!ctx || !ctx->base_va || !msg || bytes == 0u || (bytes & 3u) != 0u ||
        bytes > X1E_HFI_MAX_PKT_BYTES) {
        return -22; /* EINVAL */
    }

    volatile X1EHfiQueueHeader *h = &q_table_ptr(ctx)->q_hdr[X1E_HFI_Q_CMD];
    volatile uint8_t *ring = q_ring_ptr(ctx, X1E_HFI_Q_CMD);

    hfi_mb();
    const uint32_t w_words = h->write_idx;
    const uint32_t r_words = h->read_idx;
    const uint32_t max_words = X1E_HFI_QUEUE_BYTES_EACH / 4u;
    if (w_words >= max_words || r_words >= max_words)
        return -5; /* EIO */

    const uint32_t w_off = w_words * 4u;
    const uint32_t r_off = r_words * 4u;
    const uint32_t free_bytes = (w_off < r_off)
        ? (r_off - w_off)
        : (X1E_HFI_QUEUE_BYTES_EACH - (w_off - r_off));

    /* Keep >= 4 bytes slack so full != empty */
    if (free_bytes <= bytes)
        return -28; /* ENOSPC */

    h->tx_req = 0u;
    const uint8_t *src = (const uint8_t *)msg;
    const uint32_t end_off = w_off + bytes;
    uint32_t next_off = end_off;

    if (end_off < X1E_HFI_QUEUE_BYTES_EACH) {
        copy_to_volatile(ring + w_off, src, bytes);
    } else {
        const uint32_t first = X1E_HFI_QUEUE_BYTES_EACH - w_off;
        const uint32_t rest  = bytes - first;
        copy_to_volatile(ring + w_off, src, first);
        if (rest > 0u)
            copy_to_volatile(ring, src + first, rest);
        next_off = rest;
    }

    hfi_mb();
    h->write_idx = next_off / 4u;
    hfi_mb();
    return 0;
}

int x1e_hfi_queue_pop(const X1EHfiQueueCtx *ctx, uint32_t qid, void *out, uint32_t cap)
{
    if (!ctx || !ctx->base_va || !out || qid >= X1E_HFI_Q_NUM || cap < 4u)
        return -22;

    volatile X1EHfiQueueHeader *h = &q_table_ptr(ctx)->q_hdr[qid];
    volatile uint8_t *ring = q_ring_ptr(ctx, qid);
    const uint32_t rx_req = (qid == X1E_HFI_Q_MSG) ? 1u : 0u;

    hfi_mb();
    const uint32_t w_words = h->write_idx;
    const uint32_t r_words = h->read_idx;
    const uint32_t max_words = X1E_HFI_QUEUE_BYTES_EACH / 4u;
    if (w_words >= max_words || r_words >= max_words)
        return -5;

    if (r_words == w_words) {
        h->rx_req = rx_req;
        hfi_mb();
        return 0; /* empty */
    }

    const uint32_t r_off = r_words * 4u;
    uint32_t pkt_bytes = 0u;
    copy_from_volatile((uint8_t *)&pkt_bytes, ring + r_off, 4u);

    if (pkt_bytes == 0u || (pkt_bytes & 3u) != 0u ||
        pkt_bytes > X1E_HFI_MAX_PKT_BYTES || pkt_bytes > cap) {
        /* Resync read_idx to write_idx to avoid getting wedged on corrupt packet */
        h->rx_req = rx_req;
        h->read_idx = w_words;
        hfi_mb();
        return -74; /* EBADMSG */
    }

    uint8_t *dst = (uint8_t *)out;
    const uint32_t end_off = r_off + pkt_bytes;
    uint32_t next_off = end_off;

    if (end_off < X1E_HFI_QUEUE_BYTES_EACH) {
        copy_from_volatile(dst, ring + r_off, pkt_bytes);
    } else {
        const uint32_t first = X1E_HFI_QUEUE_BYTES_EACH - r_off;
        const uint32_t rest  = pkt_bytes - first;
        copy_from_volatile(dst, ring + r_off, first);
        if (rest > 0u)
            copy_from_volatile(dst + first, ring, rest);
        next_off = rest;
    }

    h->rx_req = rx_req;
    hfi_mb();
    h->read_idx = next_off / 4u;
    hfi_mb();
    return (int)pkt_bytes;
}

/* =========================================================================
 * Message builder
 * ========================================================================= */
void x1e_hfi_msg_begin(X1EHfiBuilder *b, uint8_t *buf, uint32_t cap,
                       uint32_t session_id, uint32_t header_id)
{
    b->buf = buf;
    b->cap = cap;
    b->ok  = (buf != NULL && cap >= sizeof(X1EHfiMsgHeader));
    if (!b->ok) return;

    X1EHfiMsgHeader *hdr = (X1EHfiMsgHeader *)buf;
    memset(hdr, 0, sizeof(*hdr));
    hdr->size        = (uint32_t)sizeof(X1EHfiMsgHeader);
    hdr->session_id  = session_id;
    hdr->header_id   = header_id;
    hdr->num_packets = 0u;
}

void x1e_hfi_msg_add(X1EHfiBuilder *b, uint32_t type, uint32_t flags,
                     uint32_t payload_info, uint32_t port, uint32_t packet_id,
                     const void *payload, uint32_t payload_bytes)
{
    if (!b || !b->ok) return;
    const uint32_t padded = align_up_u32(payload_bytes, 4u);
    const uint32_t pkt_bytes = (uint32_t)sizeof(X1EHfiPacket) + padded;
    X1EHfiMsgHeader *hdr = (X1EHfiMsgHeader *)b->buf;

    if (pkt_bytes > b->cap || hdr->size > b->cap - pkt_bytes) {
        b->ok = false;
        return;
    }

    X1EHfiPacket *pkt = (X1EHfiPacket *)(b->buf + hdr->size);
    memset(pkt, 0, pkt_bytes);
    pkt->size         = pkt_bytes;
    pkt->type         = type;
    pkt->flags        = flags;
    pkt->payload_info = payload_info;
    pkt->port         = port;
    pkt->packet_id    = packet_id;
    if (payload && payload_bytes > 0u)
        memcpy(pkt->payload, payload, payload_bytes);

    hdr->size += pkt_bytes;
    hdr->num_packets += 1u;
}

uint32_t x1e_hfi_msg_finish(const X1EHfiBuilder *b)
{
    if (!b || !b->ok) return 0u;
    const X1EHfiMsgHeader *hdr = (const X1EHfiMsgHeader *)b->buf;
    return hdr->size;
}

/* =========================================================================
 * System & Encoder command builders
 * ========================================================================= */
uint32_t x1e_hfi_build_sys_init(uint8_t *buf, uint32_t cap, uint32_t *hdr_id, uint32_t *pkt_id)
{
    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, buf, cap, 0u, (*hdr_id)++);

    uint32_t v = X1E_VPU_ARCH_LX;
    x1e_hfi_msg_add(&b, X1E_HFI_CMD_INIT,
                    X1E_HFI_HOST_FLAG_RESP | X1E_HFI_HOST_FLAG_INTR | X1E_HFI_HOST_FLAG_NON_DISCARD,
                    X1E_HFI_PAYLOAD_U32, X1E_HFI_PORT_NONE, (*pkt_id)++, &v, 4u);

    /* X1E80100 UBWC 4.0 hardware parameters (matches X1EAdrenoService & DT ubwc_config) */
    const struct { uint32_t prop; uint32_t val; } ubwc_props[] = {
        { X1E_HFI_PROP_UBWC_MAX_CHANNELS, 8u  },
        { X1E_HFI_PROP_UBWC_MAL_LENGTH,   32u },
        { X1E_HFI_PROP_UBWC_HBB,          16u },
        { X1E_HFI_PROP_UBWC_SWZL_L1,      0u  },
        { X1E_HFI_PROP_UBWC_SWZL_L2,      0u  },
        { X1E_HFI_PROP_UBWC_SWZL_L3,      0u  },
        { X1E_HFI_PROP_UBWC_BANK_SPREAD,  1u  },
    };
    for (size_t i = 0; i < sizeof(ubwc_props) / sizeof(ubwc_props[0]); ++i) {
        uint32_t pv = ubwc_props[i].val;
        x1e_hfi_msg_add(&b, ubwc_props[i].prop, X1E_HFI_HOST_FLAG_NONE,
                        X1E_HFI_PAYLOAD_U32, X1E_HFI_PORT_NONE, (*pkt_id)++, &pv, 4u);
    }

    return x1e_hfi_msg_finish(&b);
}

uint32_t x1e_hfi_build_image_version(uint8_t *buf, uint32_t cap, uint32_t *hdr_id, uint32_t *pkt_id)
{
    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, buf, cap, 0u, (*hdr_id)++);
    x1e_hfi_msg_add(&b, X1E_HFI_PROP_IMAGE_VERSION,
                    X1E_HFI_HOST_FLAG_GET_PROP | X1E_HFI_HOST_FLAG_INTR,
                    X1E_HFI_PAYLOAD_NONE, X1E_HFI_PORT_NONE, (*pkt_id)++, NULL, 0u);
    return x1e_hfi_msg_finish(&b);
}

uint32_t x1e_hfi_build_session_open(uint8_t *buf, uint32_t cap, uint32_t session_id,
                                    uint32_t codec, uint32_t *hdr_id, uint32_t *pkt_id)
{
    X1EHfiBuilder b;
    /* Note: HFI_CMD_OPEN carries session_id=0 in header and session_id in U32 payload */
    x1e_hfi_msg_begin(&b, buf, cap, 0u, (*hdr_id)++);
    x1e_hfi_msg_add(&b, X1E_HFI_CMD_OPEN,
                    X1E_HFI_HOST_FLAG_RESP | X1E_HFI_HOST_FLAG_INTR,
                    X1E_HFI_PAYLOAD_U32, X1E_HFI_PORT_NONE, (*pkt_id)++, &session_id, 4u);
    (void)codec;
    return x1e_hfi_msg_finish(&b);
}

uint32_t x1e_hfi_build_session_prop_u32(uint8_t *buf, uint32_t cap, uint32_t session_id,
                                        uint32_t prop_id, uint32_t port, uint32_t payload_info,
                                        uint32_t val, uint32_t *hdr_id, uint32_t *pkt_id)
{
    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, buf, cap, session_id, (*hdr_id)++);
    x1e_hfi_msg_add(&b, prop_id, X1E_HFI_HOST_FLAG_NONE,
                    payload_info, port, (*pkt_id)++, &val, 4u);
    return x1e_hfi_msg_finish(&b);
}

uint32_t x1e_hfi_build_session_prop_u32x2(uint8_t *buf, uint32_t cap, uint32_t session_id,
                                          uint32_t prop_id, uint32_t port, uint32_t payload_info,
                                          uint32_t v0, uint32_t v1, uint32_t *hdr_id, uint32_t *pkt_id)
{
    uint32_t pair[2] = { v0, v1 };
    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, buf, cap, session_id, (*hdr_id)++);
    x1e_hfi_msg_add(&b, prop_id, X1E_HFI_HOST_FLAG_NONE,
                    payload_info, port, (*pkt_id)++, pair, 8u);
    return x1e_hfi_msg_finish(&b);
}

uint32_t x1e_hfi_build_session_cmd_none(uint8_t *buf, uint32_t cap, uint32_t session_id,
                                        uint32_t cmd_id, uint32_t port,
                                        uint32_t *hdr_id, uint32_t *pkt_id)
{
    const uint32_t flags = X1E_HFI_HOST_FLAG_RESP | X1E_HFI_HOST_FLAG_INTR |
        ((cmd_id == X1E_HFI_CMD_STOP || cmd_id == X1E_HFI_CMD_CLOSE || cmd_id == X1E_HFI_CMD_DRAIN)
         ? X1E_HFI_HOST_FLAG_NON_DISCARD : 0u);
    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, buf, cap, session_id, (*hdr_id)++);
    x1e_hfi_msg_add(&b, cmd_id, flags,
                    X1E_HFI_PAYLOAD_NONE, port, (*pkt_id)++, NULL, 0u);
    return x1e_hfi_msg_finish(&b);
}

uint32_t x1e_hfi_build_subscribe_props(uint8_t *buf, uint32_t cap, uint32_t session_id,
                                       uint32_t port, const uint32_t *props, uint32_t count,
                                       uint32_t *hdr_id, uint32_t *pkt_id)
{
    if (count > 15u) return 0u;
    uint32_t arr[16];
    arr[0] = X1E_HFI_MODE_PROPERTY;
    for (uint32_t i = 0; i < count; ++i)
        arr[1u + i] = props[i];

    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, buf, cap, session_id, (*hdr_id)++);
    x1e_hfi_msg_add(&b, X1E_HFI_CMD_SUBSCRIBE_MODE,
                    X1E_HFI_HOST_FLAG_RESP | X1E_HFI_HOST_FLAG_INTR,
                    X1E_HFI_PAYLOAD_U32_ARRAY, port, (*pkt_id)++,
                    arr, (count + 1u) * 4u);
    return x1e_hfi_msg_finish(&b);
}

uint32_t x1e_hfi_build_queue_buf(uint8_t *buf, uint32_t cap, uint32_t session_id,
                                 uint32_t port, const X1EHfiBuffer *hbuf, bool release,
                                 uint32_t *hdr_id, uint32_t *pkt_id)
{
    X1EHfiBuffer tmp = *hbuf;
    tmp.flags |= X1E_HFI_BUF_FLAG_CB_NON_SECURE;
    if (release) tmp.flags |= X1E_HFI_BUF_FLAG_RELEASE;

    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, buf, cap, session_id, (*hdr_id)++);
    x1e_hfi_msg_add(&b, X1E_HFI_CMD_BUFFER,
                    release ? (X1E_HFI_HOST_FLAG_RESP | X1E_HFI_HOST_FLAG_INTR)
                            : X1E_HFI_HOST_FLAG_INTR,
                    X1E_HFI_PAYLOAD_STRUCTURE, port, (*pkt_id)++,
                    &tmp, (uint32_t)sizeof(tmp));
    return x1e_hfi_msg_finish(&b);
}

/* =========================================================================
 * Message parser
 * ========================================================================= */
bool x1e_hfi_parse_msg(const void *msg, uint32_t bytes, X1EHfiParsedMsg *out)
{
    if (!msg || !out || bytes < sizeof(X1EHfiMsgHeader) || bytes > X1E_HFI_MAX_PKT_BYTES)
        return false;

    memset(out, 0, sizeof(*out));
    const uint8_t *raw = (const uint8_t *)msg;
    X1EHfiMsgHeader hdr;
    memcpy(&hdr, raw, sizeof(hdr));
    if (hdr.size < sizeof(X1EHfiMsgHeader) || hdr.size > bytes)
        return false;

    out->session_id = hdr.session_id;
    out->header_id  = hdr.header_id;

    uint32_t off = (uint32_t)sizeof(X1EHfiMsgHeader);
    for (uint32_t i = 0; i < hdr.num_packets; ++i) {
        if (off + sizeof(X1EHfiPacket) > hdr.size)
            return false;
        X1EHfiPacket pkt;
        memcpy(&pkt, raw + off, sizeof(pkt));
        if (pkt.size < sizeof(X1EHfiPacket) || pkt.size > hdr.size - off)
            return false;
        const uint8_t *pl = raw + off + sizeof(X1EHfiPacket);
        const uint32_t pl_len = pkt.size - (uint32_t)sizeof(X1EHfiPacket);

        if ((pkt.flags & X1E_HFI_FW_FLAG_SYSTEM_ERR) ||
            (pkt.type >= X1E_HFI_SYSTEM_ERR_BEGIN && pkt.type <= X1E_HFI_SYSTEM_ERR_END)) {
            out->has_sys_err  = true;
            out->sys_err_type = pkt.type;
        } else if ((pkt.flags & X1E_HFI_FW_FLAG_SESSION_ERR) ||
                   (pkt.type >= X1E_HFI_SESSION_ERR_BEGIN && pkt.type <= X1E_HFI_SESSION_ERR_END)) {
            out->has_session_err  = true;
            out->session_err_type = pkt.type;
        } else if (pkt.type == X1E_HFI_CMD_INIT) {
            out->has_sys_init = true;
            out->sys_init_ok  = (pkt.flags & X1E_HFI_FW_FLAG_SUCCESS) != 0u;
        } else if (pkt.type == X1E_HFI_PROP_IMAGE_VERSION && pl_len > 0u) {
            uint32_t n = pl_len < sizeof(out->fw_version) - 1u ? pl_len : (uint32_t)(sizeof(out->fw_version) - 1u);
            for (uint32_t k = 0; k < n; ++k) {
                char c = (char)pl[k];
                out->fw_version[k] = (c >= 32 && c < 127) ? c : ' ';
            }
            out->fw_version[n] = '\0';
        } else if (pkt.type == X1E_HFI_CMD_OPEN) {
            out->has_open_done = true;
            out->open_ok = (pkt.flags & X1E_HFI_FW_FLAG_SUCCESS) != 0u;
        } else if (pkt.type == X1E_HFI_CMD_START) {
            if ((pkt.flags & X1E_HFI_FW_FLAG_SUCCESS) &&
                (pkt.port == X1E_HFI_PORT_RAW || pkt.port == X1E_HFI_PORT_BITSTREAM))
                out->started_ports |= pkt.port;
            else {
                out->has_session_err = true;
                out->session_err_type = pkt.type;
            }
        } else if (pkt.type == X1E_HFI_CMD_STOP) {
            out->has_stop_done = true;
            out->stop_port = pkt.port;
        } else if (pkt.type == X1E_HFI_CMD_CLOSE) {
            out->has_close_done = (pkt.flags & X1E_HFI_FW_FLAG_SUCCESS) != 0u;
        } else if (pkt.type == X1E_HFI_CMD_BUFFER && pl_len >= sizeof(X1EHfiBuffer)) {
            X1EHfiBuffer completed;
            memcpy(&completed, pl, sizeof(completed));
            if (completed.type == X1E_HFI_BUF_RAW && pkt.port == X1E_HFI_PORT_RAW) {
                out->has_raw_done = true;
                out->raw = completed;
            } else if (completed.type == X1E_HFI_BUF_BITSTREAM && pkt.port == X1E_HFI_PORT_BITSTREAM) {
                out->has_buf_done = true;
                out->buf_port = pkt.port;
                out->buf = completed;
            }
        } else if (pkt.type == X1E_HFI_PROP_PICTURE_TYPE && pl_len >= 4u) {
            uint32_t pt = 0;
            memcpy(&pt, pl, 4u);
            out->picture_type = pt;
        }

        off += pkt.size;
    }

    return true;
}

/* =========================================================================
 * Exact VPU33 encoder internal & external buffer sizing (RcCbrCfr, Stage1, 8-bit NV12)
 * ========================================================================= */
void x1e_hfi_calc_enc_buf_sizes(uint32_t width, uint32_t height, bool is_hevc,
                                uint32_t num_pipes, X1EHfiEncBufSizes *out)
{
    if (!out) return;
    if (num_pipes == 0u) num_pipes = 4u;
    const uint32_t lcu     = is_hevc ? 32u : 16u;
    const uint32_t coded_w = align_up_u32(width, lcu);
    const uint32_t coded_h = align_up_u32(height, lcu);
    const uint32_t stride_y   = align_up_u32(width, 128u);
    const uint32_t scanline_y = align_up_u32(height, 32u);
    const uint32_t uv_scan    = align_up_u32((height + 1u) / 2u, 16u);
    const uint32_t raw_bytes  = align_up_u32(stride_y * (scanline_y + uv_scan), 4096u);

    const uint32_t aw = align_up_u32(coded_w, 32u);
    const uint32_t ah = align_up_u32(coded_h, 32u);
    uint32_t bits = aw * ah * 3u;
    if (aw * ah > 4096u * 2176u) bits >>= 3;
    else if (aw * ah > 1280u * 720u) bits >>= 2;
    uint32_t bs = align_up_u32(bits, 4096u);
    if (bs < raw_bytes) bs = raw_bytes;
    if (bs < 1024u * 1024u) bs = 1024u * 1024u;
    if (bs > 4u * 1024u * 1024u) bs = 4u * 1024u * 1024u;

    /* binSize (Stage 1, RcCbrCfr: 1 full-width group aw*ah*3, zero lookahead) */
    const uint32_t b   = align_up_u32(coded_w * coded_h * 3u, 256u);
    uint32_t single    = (num_pipes > 2u) ? (b / 2u) : b;
    const uint32_t sao = 64u * (((coded_w + 32u) * (coded_h + 32u)) >> 10) + 384u;
    single             = align_up_u32(sao + align_up_u32(single, 256u), 256u);
    const uint32_t bin_bytes = align_up_u32(align_up_u32(single * num_pipes, 256u) + 512u, 4096u);

    /* comvSize (refs=1 -> 2, col_frames=6) */
    const uint32_t wl = coded_w / lcu;
    const uint32_t hl = coded_h / lcu;
    const uint32_t n  = wl * hl;
    const uint32_t mv = is_hevc ? (16u * ((n << 2) + 32u)) : (48u * (n + 32u));
    const uint32_t rc = ((((coded_w + 15u) >> 4) + 7u) >> 3) * 32u * ((coded_h + 15u) >> 4);
    const uint32_t comv_bytes = align_up_u32(align_up_u32(mv, 256u) * 2u + align_up_u32(rc, 256u) * 6u, 4096u);

    /* nonComvSize (+ frameRcSize) */
    uint32_t s = is_hevc
        ? (256u + 16u * (14u + (((coded_h >> 5) + 7u) >> 3)))
        : (256u + 16u * (14u + (((coded_h >> 4) + 7u) >> 3)));
    s *= 11u;
    if (num_pipes > 1u) s = align_up_u32(s, 256u) * num_pipes;
    const uint32_t frame_rc = align_up_u32(s, 512u) * 6u;
    const uint32_t lcumb    = hl * ((coded_w + lcu * 8u) / lcu);
    const uint32_t non_comv_bytes = align_up_u32(
        align_up_u32(256u + (n << 4), 256u) + 20480u + 6144u + frame_rc +
        align_up_u32(256u + 4u * n, 256u) +
        align_up_u32(256u + (n >> 3), 256u) + 98304u + 2816u +
        2u * align_up_u32(16u * ((lcumb + 7u) >> 3), 256u) +
        align_up_u32((((n << 1) + 7u) & ~7u) * 3u, 256u) +
        (is_hevc ? 256u : 0u),
        4096u);

    /* VPU33 lineSize (8-bit NV12 + VPSS line storage) */
    const uint32_t data      = align_up_u32(8u * coded_w + 1024u, 256u) + 2u * align_up_u32((8u * coded_w + 1024u) >> 1, 256u);
    uint32_t left_ctrl       = is_hevc ? (((coded_h + 32u) / 32u) * 64u) : (((coded_h + 15u) / 16u) * 80u);
    if (num_pipes > 1u) left_ctrl = align_up_u32(left_ctrl + 512u, 512u) * num_pipes;
    const uint32_t palign     = 256u << (num_pipes - 1u);
    const uint32_t left_recon = align_up_u32(2u * coded_h + 256u, palign);
    const uint32_t top_fe     = is_hevc ? align_up_u32(64u * (coded_w >> 5), 256u) : align_up_u32(256u + 16u * (coded_w >> 4), 256u);
    const uint32_t left_fe    = align_up_u32(256u + 64u * (coded_h >> 4), palign);
    const uint32_t meta_y     = align_up_u32(256u + 64u * (coded_h / 64u), 256u) * num_pipes;
    const uint32_t meta_uv    = align_up_u32(256u + 64u * (coded_h / 32u), 256u) * num_pipes;
    const uint32_t recon_pix  = align_up_u32(2u * coded_w, 256u);
    const uint32_t sde        = align_up_u32(256u + 16u * (coded_w >> 4), 256u);
    const uint32_t sao_top    = align_up_u32(16u * (coded_w >> 5), 256u);
    const uint32_t m          = (coded_w > coded_h) ? coded_w : coded_h;
    const uint32_t t4         = (((m * 2u + 3u) >> 2) << 4) + 256u;
    const uint32_t l4         = (((8192u + 3u) >> 2) << 5) + 64u;
    const uint32_t t2         = (((m + 3u) >> 2) << 4) + 256u;
    const uint32_t l2         = (((m * 2u + 3u) >> 2) << 5) + 64u;
    const uint32_t vpss_line  = align_up_u32((l4 + l2) * 2u * num_pipes + (t4 + t2) * 2u + ((coded_w + 1u) << 3) + (coded_h << 3) * num_pipes, 256u);
    const uint32_t line_bytes = align_up_u32(
        2u * align_up_u32(coded_w, 256u) + data + left_ctrl + left_recon + top_fe +
        left_fe * num_pipes + meta_y + meta_uv + recon_pix + sde + sao_top + vpss_line,
        4096u);

    /* Aggregate DPB recon (refs+3=4) and conditional VPSS buffer */
    const uint32_t recon_meta = align_up_u32(align_up_u32((coded_w + 31u) / 32u, 64u) * align_up_u32((coded_h + 7u) / 8u, 16u), 4096u);
    const uint32_t dpb_body   = (align_up_u32(coded_h, 32u) + align_up_u32(coded_h >> 1, 32u)) * align_up_u32(coded_w, 128u) + 2u * recon_meta;
    const uint32_t dpb_bytes  = align_up_u32(dpb_body * 4u + 4096u, 4096u);
    const uint32_t vpss_bytes = (stride_y != coded_w || scanline_y != coded_h)
        ? align_up_u32((align_up_u32(coded_h, 32u) + align_up_u32(coded_h >> 1, 32u)) * align_up_u32(coded_w, 32u) + 2u * recon_meta, 4096u)
        : 0u;

    out->stride_y        = stride_y;
    out->scanline_y      = scanline_y;
    out->raw_bytes       = raw_bytes;
    out->bitstream_bytes = bs;
    out->arp_bytes       = align_up_u32(204800u, 4096u);
    out->vpss_bytes      = vpss_bytes;
    out->bin_bytes       = bin_bytes;
    out->comv_bytes      = comv_bytes;
    out->non_comv_bytes  = non_comv_bytes;
    out->line_bytes      = line_bytes;
    out->dpb_bytes       = dpb_bytes;
    out->dpb_count       = 1u; /* single aggregate recon buffer */
}

uint32_t x1e_hfi_pack_color_info(uint32_t matrix, uint32_t transfer, uint32_t primaries,
                                 bool full_range)
{
    const uint32_t colour_desc_present = 1u;
    const uint32_t video_format = 5u; /* unspecified */
    const uint32_t video_signal_present = 1u;
    return (matrix & 0xFFu) |
           ((transfer & 0xFFu) << 8) |
           ((primaries & 0xFFu) << 16) |
           (colour_desc_present << 24) |
           ((full_range ? 1u : 0u) << 25) |
           ((video_format & 0x7u) << 26) |
           (video_signal_present << 29);
}

/* =========================================================================
 * 解码器缓冲尺寸（D0 准备，见头文件注释与 research/2026-12-12-x1e-537/vpu33-decoder-spec.md §2.5）
 * A(x,n)=向上对齐，C(x,n)=向上取整除；中间量用 64 位避免溢出。
 * ========================================================================= */
static inline uint64_t dA(uint64_t x, uint64_t n) { return (x + n - 1u) / n * n; }
static inline uint64_t dC(uint64_t x, uint64_t n) { return (x + n - 1u) / n; }
static inline uint64_t dMin(uint64_t a, uint64_t b) { return a < b ? a : b; }
static inline uint64_t dMax(uint64_t a, uint64_t b) { return a > b ? a : b; }

bool x1e_hfi_calc_dec_buf_sizes(uint32_t codec, uint32_t width, uint32_t height,
                                uint32_t bit_depth, uint32_t min_out, X1EHfiDecBufSizes *out)
{
    if (!out) return false;
    memset(out, 0, sizeof(*out));
    const bool avc  = (codec == X1E_HFI_CODEC_DEC_AVC);
    const bool hevc = (codec == X1E_HFI_CODEC_DEC_HEVC);
    const bool vp9  = (codec == X1E_HFI_CODEC_DEC_VP9);
    const bool av1  = (codec == X1E_HFI_CODEC_DEC_AV1);
    if (!avc && !hevc && !vp9 && !av1) return false;
    if (width < 16u || height < 16u || width > 8192u || height > 8192u) return false;
    if (avc && bit_depth != 8u) return false;
    if (!avc && bit_depth != 8u && bit_depth != 10u) return false;

    const uint64_t defN = av1 ? 11u : vp9 ? 9u : 4u;
    const uint64_t N = min_out ? min_out : defN;
    const uint64_t w = width, h = height;

    /* RAW（线性 OPB） */
    const uint64_t S   = (bit_depth == 10u) ? dA(2u * w, 256u) : dA(w, 128u);
    const uint64_t Hy  = dA(h, 32u);
    const uint64_t Huv = dA(dC(h, 2u), 16u);
    const uint64_t raw = dA(S * Hy + S * Huv, 4096u);

    /* DPB（UBWC：QC08C / QC10C） */
    uint64_t dpb;
    if (bit_depth == 10u) {
        const uint64_t Ps = dA(dC(4u * w, 3u), 256u);
        dpb = dA(dA(dC(w, 48u), 64u) * dA(dC(h, 4u), 16u), 4096u) +
              dA(Ps * dA(h, 16u), 4096u) +
              dA(dA(dC(dC(w, 2u), 24u), 64u) * dA(dC(dC(h, 2u), 4u), 16u), 4096u) +
              dA(Ps * dA(dC(h, 2u), 16u), 4096u);
    } else {
        const uint64_t ww = avc ? dA(w, 128u) : w;
        const uint64_t hh = avc ? dA(h, 32u) : h;
        dpb = dA(dA(dC(ww, 32u), 64u) * dA(dC(hh, 8u), 16u), 4096u) +
              dA(dA(ww, 128u) * dA(hh, 32u), 4096u) +
              dA(dA(dC(dC(ww, 2u), 16u), 64u) * dA(dC(dC(hh, 2u), 8u), 16u), 4096u) +
              dA(dA(ww, 128u) * dA(dC(hh, 2u), 32u), 4096u);
    }

    /* BIN */
    const uint64_t P = dMax(dA(w, 16u) * dA(h, 16u), 1280u * 736u);
    uint64_t bin = 0u;
    if (hevc) {
        bin = 8u * dA(3u * P / 4u, 256u);
    } else if (avc) {
        const uint64_t Y = 3u * P / 2u;
        bin = 4u * (dA(Y / 4u, 256u) + dA(3u * Y / 4u, 256u));
    } else if (vp9) {
        const uint64_t yuv = 3u * P / 2u;
        bin = 4u * (dA(yuv / 4u, 256u) + dA((yuv * 3u) / 4u, 256u));
    } else { /* av1 */
        const uint64_t yuv = 3u * P / 2u;
        bin = 2u * 4u * dA((yuv * 2u) / 4u, 256u);
    }

    /* COMV */
    const uint64_t mbw = dC(w, 16u), mbh = dC(h, 16u);
    uint64_t comv = 0u;
    if (hevc) {
        const uint64_t comvOne = dA(mbw * mbh * 256u, 512u);
        comv = N * comvOne + 512u;
    } else if (avc) {
        const uint64_t hr = dC(mbh, 2u);
        const uint64_t comvOne = dA(2u * dA(dA(128u * mbw, 16u) * hr, 64u), 512u) +
                                 dA(2u * dA(dA(4u * mbw, 16u) * hr, 64u), 512u) + 512u;
        comv = N * comvOne + 512u;
    } else if (av1) {
        const uint64_t lcu64  = dC(w, 64u) * dC(h, 64u);
        const uint64_t lcu128 = dC(w, 128u) * dC(h, 128u);
        const uint64_t comvUnit = 2u * dA(dMax(lcu64 * 512u, lcu128 * 2816u), 256u);
        comv = N * comvUnit;
    }

    /* NON_COMV */
    uint64_t nonComv = 0u;
    if (hevc) {
        const uint64_t cells = (dA(w, 64u) / 16u) * (dA(h, 64u) / 16u);
        const uint64_t cmd = dMin(dA(32u * cells, 256u), 3601u);
        const uint64_t vpp = 512u * dA(cmd, 4u);
        nonComv = dA(128u * cmd, 256u) + dA(dMin(vpp, 1024u * 1024u), 256u) + 56320u +
                  dA(4u * cells, 256u) + 65536u + 4096u;
    } else if (avc) {
        const uint64_t cmd = dMin(48u * dC(dA(h, 32u), 16u), 1800u);
        nonComv = dA(128u * cmd, 256u) + dA(dMin(512u * cmd, 1024u * 1024u), 256u) + 65536u;
    }

    /* LINE & PARTIAL */
    const uint64_t T   = dMax(dA(256u * dA(w, 32u) / 32u, 256u) + 31u * 256u, 32u * dA(h, 8u));
    const uint64_t llb = dA(64u * dA(h, 8u) / 2u, 32u);
    const uint64_t opb = 2u * T + 2u * llb;
    const uint64_t c64w = dC(w, 64u), c64h = dC(h, 64u);
    uint64_t line = 0u;
    uint64_t partial = 0u;
    if (hevc) {
        const uint64_t L = 16u * ((h + 63u) / 8u);
        line = dA(1280u * (dA(w, 64u) + 8u), 256u) + dA(4u * dA(w, 64u), 256u) +
               4u * dA(4u * dA(h, 64u), 256u) + 4u * dA(L, 256u) +
               dA(128u * dC(w, 16u), 256u) + dA(24u * dA(w, 16u), 256u) +
               dA(128u * c64w, 256u) + 4u * dA(128u * c64h, 256u) +
               4u * dA(32u * dA(h, 16u), 256u) + dA(128u * c64w * c64h, 256u) + opb;
    } else if (avc) {
        line = dA(1920u * dA(w, 16u), 256u) + dA(64u * mbw, 256u) + 4u * dA(64u * mbh, 256u) +
               dA(16u * mbw, 256u) + 4u * dA(16u * mbh, 256u) + dA(384u * mbw, 256u) +
               dA(128u * mbw, 256u) + 2u * dA(32u * dA(h, 16u), 256u) +
               dA(128u * c64w * c64h, 256u) + opb;
    } else if (vp9) {
        const uint64_t feLeft = dMax(dC(h, 16u) * 64u, dMax(dC(h, 32u) * 64u, dC(h, 64u) * 64u));
        const uint64_t seLeft = dMax(dC(h, 16u) * 16u, dMax(dC(h, 32u) * 16u, dC(h, 64u) * 16u));
        const uint64_t aw9 = dA(dA(w, 8u), 64u);
        const uint64_t vspTop = (aw9 >> 6) * 64u * 8u + 256u;
        const uint64_t feTopCtrl = (dA(w, 64u) + 8u) * 20u;
        const uint64_t recon = dA((dA(h, 8u) / 2u) * 64u, 32u);
        const uint64_t seTop = dC(w, 16u) * 64u;
        const uint64_t peTop = (aw9 >> 6) * 176u;
        const uint64_t feTopData = (aw9 + 8u) * 20u;
        const uint64_t qp = c64w * c64h * 128u;
        line = 4u * dA(feLeft, 256u) + 4u * dA(seLeft, 256u) + dA(vspTop, 256u) +
               dA(feTopCtrl, 256u) + 2u * dA(recon, 256u) + dA(seTop, 256u) +
               dA(peTop, 256u) + dA(feTopData, 256u) + dA(qp, 256u) + opb + 4096u;
    } else { /* av1 */
        const uint64_t aw1 = dA(w, 128u), ah1 = dA(h, 128u);
        const uint64_t feTopData = aw1 * 20u + (aw1 / 2u) * 12u * 2u;
        const uint64_t feLeftData =
            32u * (ah1 + (ah1 / 64u) * 16u) + 16u * (ah1 / 2u + (ah1 / 64u) * 8u) * 2u +
            24u * (ah1 + (ah1 / 64u) * 16u) + 24u * (ah1 / 2u + (ah1 / 64u) * 12u) * 2u +
            24u * (ah1 + (ah1 / 64u) * 16u) + 16u * (ah1 + (ah1 / 64u) * 16u) +
            16u * (ah1 / 2u + (ah1 / 64u) * 12u) * 2u;
        const uint64_t feTopCtrl = 10u * c64w * 16u;
        const uint64_t feLeftCtrl = 16u * (ah1 / 16u + ah1 / 64u) + 3u * 16u * (ah1 / 64u);
        const uint64_t seTopCtrl = dC(w, 8u) * 16u;
        const uint64_t seLeftCtrl = dMax(dC(h, 16u) * 16u, dMax(dC(h, 32u) * 16u, dC(h, 64u) * 16u));
        const uint64_t peTopData = dMax(dC(w, 16u) * 96u, dMax(dC(w, 32u) * 192u, c64w * 384u));
        const uint64_t vspTop = dMax(c64w * 1280u, dC(w, 128u) * 2304u);
        const uint64_t recon = (dA(h, 8u) / 2u) * 64u;
        const uint64_t qp = c64w * c64h * 128u;
        const uint64_t opb8 = (dC(aw1, 32u) + 63u) * 256u;
        const uint64_t opb10 = (dC(dA(w, 256u), 48u) + 63u) * 256u;
        const uint64_t opbRow = dMax(opb8, opb10);
        const uint64_t lb = dA(feTopData, 256u) + dA(feTopCtrl, 256u) +
                            4u * dA(feLeftData, 256u) + 4u * dA(feLeftCtrl, 256u) +
                            4u * dA(seLeftCtrl, 256u) + dA(seTopCtrl, 256u) +
                            dA(peTopData, 256u) + dA(vspTop, 256u) +
                            2u * dA(recon, 256u) + dA(qp, 256u);
        line = dA(dA(lb + opbRow, 256u) + opb, 256u) * 2u;

        /* AV1 PARTIAL (IBC): max(NV12-UBWC, TP10-UBWC) */
        const uint64_t yW = dA(w, 128u), yH = dA(h, 32u), uvH = dA(dC(h, 2u), 32u);
        const uint64_t nv12 =
            dA(yW * yH, 4096u) + dA(yW * uvH, 4096u) +
            dA(dA(dC(w, 32u), 64u) * dA(dC(h, 8u), 16u), 4096u) +
            dA(dA(dC(w / 2u, 16u), 64u) * dA(dC(h / 2u, 8u), 16u), 4096u);
        const uint64_t th = dA(h, 16u), tuvH = dA(dC(h, 2u), 16u);
        const uint64_t tp10Meta =
            dA(dA(dC(w, 48u), 64u) * dA(dC(h, 4u), 16u), 4096u) +
            dA(dA(dC(w / 2u, 24u), 64u) * dA(dC(h / 2u, 4u), 16u), 4096u);
        const uint64_t biased = w + 191u;
        const uint64_t w192 = (biased / 192u) * 192u;
        const uint64_t w256 = (biased & ~255ull) + ((biased & 255ull) >= 64u ? 64u : 0u);
        const uint64_t wTp10 = dMax(w192, w256);
        const uint64_t pStride = dA(dC(4u * wTp10, 3u), 256u);
        const uint64_t tp10 = dA(pStride * th, 4096u) + dA(pStride * tuvH, 4096u) + tp10Meta;
        partial = dA(dMax(nv12, tp10), 256u);
    }

    const uint64_t persist   = av1 ? 1865728u : vp9 ? 9268992u : hevc ? 422144u : 498176u;
    const uint64_t bitstream = vp9 ? 14155776u : 7077888u;

    const uint64_t reqVals[] = { S, Hy, Huv, raw, dpb, bin, line };
    for (unsigned i = 0; i < sizeof(reqVals) / sizeof(reqVals[0]); ++i) {
        if (reqVals[i] == 0u || reqVals[i] > 0xFFFFFFFFull) return false;
    }
    if ((avc || hevc || av1) && (comv == 0u || comv > 0xFFFFFFFFull)) return false;
    if ((avc || hevc) && (nonComv == 0u || nonComv > 0xFFFFFFFFull)) return false;
    if (av1 && (partial == 0u || partial > 0xFFFFFFFFull)) return false;

    out->stride          = (uint32_t)S;
    out->scanline_y      = (uint32_t)Hy;
    out->scanline_uv     = (uint32_t)Huv;
    out->uv_offset       = (uint32_t)(S * Hy);
    out->raw_bytes       = (uint32_t)raw;
    out->dpb_bytes       = (uint32_t)dpb;
    out->bin_bytes       = (uint32_t)bin;
    out->comv_bytes      = (uint32_t)comv;
    out->non_comv_bytes  = (uint32_t)nonComv;
    out->line_bytes      = (uint32_t)line;
    out->partial_bytes   = (uint32_t)partial;
    out->persist_bytes   = (uint32_t)persist;
    out->bitstream_bytes = (uint32_t)bitstream;
    out->total_bytes = 2u * dA(bitstream, 4096u) + dA(persist, 4096u) +
                       dA(bin, 4096u) + dA(comv, 4096u) + dA(nonComv, 4096u) +
                       dA(line, 4096u) + dA(partial, 4096u) +
                       N * (dA(dpb, 4096u) + raw);
    return true;
}
