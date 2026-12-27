/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1EVpu33Decoder.h — VPU33 HFI Gen2 持久化多帧硬件解码引擎（HEVC / AVC，NV12 / P010）与 D0 自检。
 * 由 X1EVpu33Engine.h 在 x1e_vpu33 命名空间内包含，共用电源/SMMU/HFI 邮箱路由/DMA 工具。
 *
 * 命令状态机与属性回放顺序参照 UniXNU-piano package/PianoVideo/VideoSession.h
 *   (Copyright (c) 2026 Leo Zhang, SPDX-License-Identifier: BSD-2-Clause-Patent；经用户同意借用并保留致谢)。
 * 规格依据见 research/2026-12-12-x1e-537/vpu33-decoder-spec.md。
 */
#pragma once

#include "X1EVpu33DecFixture.h"

namespace x1e_vpu33 {

static constexpr uint32_t kDecMaxN       = 18u;  /* 支持 AVC High 1080p 最多 18 帧参考 */
static constexpr uint32_t kDecNumBs      = 2u;   /* 双输入槽流水线 ETB */
static constexpr uint32_t kDecOutRingCap = 32u;  /* 待消费输出帧事件环 */
static constexpr uint32_t kDecAuMaxBytes = 4u * 1024u * 1024u;
static constexpr uint32_t kDecMinPlaces  = 8u;   /* of a direct session, for its caller to arm six at a time */
static constexpr uint32_t kDecPlaces     = 12u;  /* with room: a picture that comes back is still mapped */

enum class DecStage : uint32_t {
    Closed       = 0u,
    InputReady   = 1u,
    WaitFirstPsc = 2u,
    Streaming    = 3u,
    Draining     = 4u,
    Faulted      = 5u,
    Closing      = 6u,
};

struct DecOpenCfg {
    uint32_t codec;       /* X1E_HFI_CODEC_DEC_AVC / _HEVC */
    uint32_t activeW;
    uint32_t activeH;
    uint32_t codedW;
    uint32_t codedH;
    uint32_t bitDepth;    /* 8, or 10 but for AVC */
    uint32_t profile;     /* HFI U32_ENUM */
    uint32_t level;       /* HFI U32_ENUM */
    uint32_t tier;        /* HEVC only */
    uint32_t colorInfo;   /* 32_PACKED */
    bool     decodeOrder; /* true -> DECODE_ORDER_OUTPUT=1 */
    bool     direct;      /* into pictures the caller names, one for each it expects (decArmLocked) */
};

struct DecFrameEvent {
    uint64_t token;
    uint32_t rawIdx;
    uint32_t dataBytes;
    uint32_t width;      /* 活动显示宽 */
    uint32_t height;     /* 活动显示高 */
    uint32_t cropX;
    uint32_t cropY;
    uint32_t stride;     /* 字节步长 */
    uint32_t uvOffset;   /* UV 平面字节偏移 */
    uint32_t scanlineY;
    uint32_t bitDepth;
    uint32_t picType;
    bool     dropped;    /* NOSHOW / 单帧损坏 / 不出图 */
    bool     isLast;
    int32_t  status;     /* 0 正常，否则错误码 */
};

struct DecBufSlot {
    DmaBuf   d{};
    uint32_t type = 0, index = 0, port = 0, size = 0;
    bool     queued = false, pendingRelease = false, inConsumer = false;

    /* Of a direct session: a place for one of the caller's pictures, which stays mapped for when its pool hands it out again. */
    bool     armed = false;          /* waits for a picture to be decoded into it */
    uint32_t place = 0, used = 0;
    OSObject *surface = nullptr;
    IOMemoryDescriptor *memory = nullptr;
    uint64_t offset = 0;

    void dropSurface() {
        if (!surface) return;
        smmuUnmap(place, size);      /* its pages may be anything next */
        memory->complete();
        memory->release();
        surface->release();
        surface = nullptr;
        memory = nullptr;
        d.iova = 0;
    }
};

/* A picture to decode into: where it lies in memory, and its rows. */
struct DecTarget {
    OSObject *surface;
    IOMemoryDescriptor *memory;
    uint64_t offset, bytes;          /* of the first plane, and from there to the end */
    uint64_t stride[2], uvOffset;
};

struct DecPscInfo {
    uint32_t returned = 0;
    uint32_t res = 0, crop0 = 0, crop1 = 0, depth = 0, coded = 0, n = 0, poc = 0,
             profile = 0, level = 0, color = 0, tier = 0, order = 0,
             filmGrain = 0, superBlock = 0;
};

struct DecSession {
    bool       active = false;
    bool       quarantined = false;
    bool       bwVoted = false;
    bool       direct = false;
    uint32_t   armClock = 0;
    DecStage   stage = DecStage::Closed;
    uint32_t   sid = 0;
    uint32_t   slotIdx = 0;
    DecOpenCfg cfg{};
    uint32_t   inputSlotBytes = kDecAuMaxBytes;

    DecRoom    room{};
    X1EHfiDecBufSizes sz0{}, sz1{};
    DecBufSlot bs[kDecNumBs]{};
    DecBufSlot persist{};
    DecBufSlot scr0[4]{};
    DecBufSlot scr1[4]{};
    DecBufSlot dpb[kDecMaxN]{};
    DecBufSlot raw[kDecMaxN]{};
    uint32_t   rawCount = 0;

    DecPscInfo psc{};
    uint32_t   activeW = 0, activeH = 0, cropX = 0, cropY = 0;

    /* 硬件状态与消息追踪 */
    bool     opened = false;
    bool     gotPsc = false;
    bool     outputStarted = false;
    bool     av1ReplayPending = false;
    bool     pscLastPaused = false;
    bool     draining = false;
    bool     pausedAfterDrain = false;
    bool     drainAck = false;
    bool     drainLast = false;
    bool     stopRaw = false;
    bool     stopBs = false;
    bool     closed = false;
    bool     stageFallback = false;
    bool     stageRetryNeeded = false;
    uint32_t stageReqPktId = 0;
    bool     stageReqPending = false;
    bool     stageWaitAck = false;
    bool     curFrameError = false;
    bool     curHasFbd = false;
    uint32_t curPicType = 0;
    uint32_t curInfoType = 0;
    uint32_t releases = 0;
    uint32_t ebdCount = 0;
    uint32_t fbdCount = 0;
    int32_t  errCode = 0;

    /* 在途输入 token（用于单帧损坏未带 FBD 时的安全归因） */
    uint64_t bsTokens[kDecNumBs]{};
    uint64_t inflightTokens[kDecMaxN]{};
    uint32_t inflightCount = 0;

    /* 就绪输出帧环 */
    DecFrameEvent outRing[kDecOutRingCap]{};
    uint32_t outHead = 0, outCount = 0;

    void freeBuffers() {
        for (uint32_t i = 0; i < kDecNumBs; ++i) bs[i].d.release();
        persist.d.release();
        for (uint32_t i = 0; i < 4u; ++i) { scr0[i].d.release(); scr1[i].d.release(); }
        for (uint32_t i = 0; i < kDecMaxN; ++i) { dpb[i].d.release(); raw[i].d.release(); raw[i].dropSurface(); }
    }
};

static DecSession *gDecSess[kMaxDecSessions]{};

static inline uint32_t decScratchCount(uint32_t codec)
{
    return (codec == X1E_HFI_CODEC_DEC_VP9) ? 2u : 4u;
}

static inline uint32_t decScratchType(uint32_t codec, uint32_t i)
{
    if (codec == X1E_HFI_CODEC_DEC_VP9) {
        return (i == 0u) ? X1E_HFI_BUF_BIN : X1E_HFI_BUF_LINE;
    }
    if (codec == X1E_HFI_CODEC_DEC_AV1) {
        static const uint32_t kAv1Scr[4] = {
            X1E_HFI_BUF_BIN, X1E_HFI_BUF_COMV, X1E_HFI_BUF_LINE, X1E_HFI_BUF_PARTIAL
        };
        return (i < 4u) ? kAv1Scr[i] : 0u;
    }
    static const uint32_t kDefaultScr[4] = {
        X1E_HFI_BUF_BIN, X1E_HFI_BUF_COMV, X1E_HFI_BUF_NON_COMV, X1E_HFI_BUF_LINE
    };
    return (i < 4u) ? kDefaultScr[i] : 0u;
}

static inline uint32_t decScratchBytes(uint32_t codec, const X1EHfiDecBufSizes &s, uint32_t i)
{
    const uint32_t t = decScratchType(codec, i);
    switch (t) {
    case X1E_HFI_BUF_BIN:      return s.bin_bytes;
    case X1E_HFI_BUF_COMV:     return s.comv_bytes;
    case X1E_HFI_BUF_NON_COMV: return s.non_comv_bytes;
    case X1E_HFI_BUF_LINE:     return s.line_bytes;
    case X1E_HFI_BUF_PARTIAL:  return s.partial_bytes;
    default: return 0u;
    }
}

static inline bool decUsesComv(uint32_t codec)
{
    return codec != X1E_HFI_CODEC_DEC_VP9;
}

static inline const char *decCodecTag(uint32_t codec)
{
    switch (codec) {
    case X1E_HFI_CODEC_DEC_AVC:  return "AVC";
    case X1E_HFI_CODEC_DEC_HEVC: return "HEVC";
    case X1E_HFI_CODEC_DEC_VP9:  return "VP9";
    case X1E_HFI_CODEC_DEC_AV1:  return "AV1";
    default: return "?";
    }
}

static inline uint32_t decStageFor(uint32_t w, uint32_t h)
{
    const uint32_t mbs = ((w + 15u) / 16u) * ((h + 15u) / 16u);
    return (mbs < 80u * 45u && w < 1280u && h < 1280u) ? 1u : 2u;
}

static inline uint32_t decPages(uint32_t bytes) { return (bytes + 4095u) & ~4095u; }

/* What is mapped once the first header is known, in this order: four scratch buffers at most, reference and output pictures. */
static constexpr uint32_t kDecStreamPieces = 6u;
static uint32_t decStreamPieces(DecPiece *piece, uint32_t codec, const X1EHfiDecBufSizes &z, uint32_t pictures, uint32_t places)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < decScratchCount(codec); ++i) piece[n++] = { decPages(decScratchBytes(codec, z, i)), 1u };
    piece[n++] = { decPages(z.dpb_bytes), pictures };
    piece[n++] = { decPages(z.raw_bytes), places };
    return n;
}

static bool decMakeRoom(DecRoom &room, const DecSession *self, const DecPiece *piece, uint32_t pieces, bool grow = true)
{
    DecSpan others[kMaxDecSessions * kDecSpans];
    uint32_t count = 0;
    for (uint32_t i = 0; i < kMaxDecSessions; ++i) {
        const DecSession *s = gDecSess[i];
        if (!s || s == self || !(s->active || s->quarantined)) continue;
        for (uint32_t k = 0; k < s->room.count; ++k) others[count++] = s->room.span[k];
    }
    return decReserve(room, others, count, piece, pieces, grow);
}

static bool decMapSlot(DecSession &s, DecBufSlot &b, uint32_t type, uint32_t index, uint32_t port, uint32_t bytes)
{
    const uint32_t span = decPages(bytes);
    const uint32_t at = s.room.take(span);
    if (!at) {
        IOLog("[x1e-vpu33] DEC IOVA OOM sid=%#x type=%#x need=%#x\n", s.sid, type, span);
        return false;
    }
    if (!allocAndMapDma(b.d, at, span)) return false;
    b.type = type; b.index = index; b.port = port; b.size = bytes;
    b.queued = b.pendingRelease = b.inConsumer = false;
    return true;
}

static int decTx(uint32_t sid, uint32_t type, uint32_t flags, uint32_t port, uint32_t payloadType,
                 const uint32_t *words, uint32_t nwords, uint32_t *outPktId = nullptr)
{
    uint8_t pkt[256];
    X1EHfiBuilder b;
    x1e_hfi_msg_begin(&b, pkt, sizeof(pkt), sid, gVpu.hdrId++);
    const uint32_t pid = gVpu.pktId++;
    x1e_hfi_msg_add(&b, type, flags, payloadType, port, pid, words, nwords * 4u);
    const uint32_t n = x1e_hfi_msg_finish(&b);
    if (!n) return -22;
    if (outPktId) *outPktId = pid;
    return sendHfiMsgLocked(pkt, n);
}

static inline int decProp(uint32_t sid, uint32_t id, uint32_t port, uint32_t ptype, uint32_t v)
{
    return decTx(sid, id, X1E_HFI_HOST_FLAG_NONE, port, ptype, &v, 1u);
}

static inline int decPair(uint32_t sid, uint32_t id, uint32_t port, uint32_t a, uint32_t b)
{
    const uint32_t v[2] = { a, b };
    return decTx(sid, id, X1E_HFI_HOST_FLAG_NONE, port, X1E_HFI_PAYLOAD_64_PACKED, v, 2u);
}

static inline int decCmd(uint32_t sid, uint32_t cmd, uint32_t port, uint32_t flags,
                         const uint32_t *v = nullptr, uint32_t n = 0)
{
    return decTx(sid, cmd, flags, port, n ? X1E_HFI_PAYLOAD_U32 : X1E_HFI_PAYLOAD_NONE, v, n);
}

static int decQueueBufLocked(DecSession &s, DecBufSlot &b, bool release, uint32_t dataSize = 0u, uint64_t token = 0ULL)
{
    X1EHfiBuffer hb{};
    hb.type         = b.type;
    hb.index        = b.index;
    hb.base_address = static_cast<uint64_t>(b.d.iova);
    hb.buffer_size  = b.size;
    hb.data_size    = dataSize;
    hb.timestamp    = dataSize ? token : 0ULL;
    uint8_t pkt[256];
    const uint32_t n = x1e_hfi_build_queue_buf(pkt, sizeof(pkt), s.sid, b.port, &hb, release,
                                               &gVpu.hdrId, &gVpu.pktId);
    const int rc = sendHfiMsgLocked(pkt, n);
    if (rc == 0) {
        if (release) b.pendingRelease = true;
        else b.queued = true;
    }
    return rc;
}

static const uint32_t *decPscList(uint32_t codec, uint32_t &count)
{
    static const uint32_t kAvc[] = {
        X1E_HFI_PROP_DECODE_ORDER_OUTPUT, X1E_HFI_PROP_BITSTREAM_RESOLUTION,
        X1E_HFI_PROP_CROP_OFFSETS, X1E_HFI_PROP_BIT_DEPTH, X1E_HFI_PROP_CODED_FRAMES,
        X1E_HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, X1E_HFI_PROP_PIC_ORDER_CNT_TYPE,
        X1E_HFI_PROP_PROFILE, X1E_HFI_PROP_LEVEL, X1E_HFI_PROP_SIGNAL_COLOR_INFO
    };
    static const uint32_t kHevc[] = {
        X1E_HFI_PROP_DECODE_ORDER_OUTPUT, X1E_HFI_PROP_BITSTREAM_RESOLUTION,
        X1E_HFI_PROP_CROP_OFFSETS, X1E_HFI_PROP_BIT_DEPTH,
        X1E_HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, X1E_HFI_PROP_PROFILE,
        X1E_HFI_PROP_LEVEL, X1E_HFI_PROP_SIGNAL_COLOR_INFO, X1E_HFI_PROP_TIER
    };
    static const uint32_t kVp9[] = {
        X1E_HFI_PROP_DECODE_ORDER_OUTPUT, X1E_HFI_PROP_BITSTREAM_RESOLUTION,
        X1E_HFI_PROP_CROP_OFFSETS, X1E_HFI_PROP_BIT_DEPTH,
        X1E_HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, X1E_HFI_PROP_PROFILE,
        X1E_HFI_PROP_LEVEL
    };
    static const uint32_t kAv1[] = {
        X1E_HFI_PROP_DECODE_ORDER_OUTPUT, X1E_HFI_PROP_BITSTREAM_RESOLUTION,
        X1E_HFI_PROP_CROP_OFFSETS, X1E_HFI_PROP_BIT_DEPTH,
        X1E_HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, X1E_HFI_PROP_PROFILE,
        X1E_HFI_PROP_LEVEL, X1E_HFI_PROP_TIER,
        X1E_HFI_PROP_AV1_FILM_GRAIN_PRESENT, X1E_HFI_PROP_AV1_SUPER_BLOCK_ENABLED,
        X1E_HFI_PROP_SIGNAL_COLOR_INFO
    };
    if (codec == X1E_HFI_CODEC_DEC_HEVC) {
        count = static_cast<uint32_t>(sizeof(kHevc) / 4u);
        return kHevc;
    }
    if (codec == X1E_HFI_CODEC_DEC_VP9) {
        count = static_cast<uint32_t>(sizeof(kVp9) / 4u);
        return kVp9;
    }
    if (codec == X1E_HFI_CODEC_DEC_AV1) {
        count = static_cast<uint32_t>(sizeof(kAv1) / 4u);
        return kAv1;
    }
    count = static_cast<uint32_t>(sizeof(kAvc) / 4u);
    return kAvc;
}

static int decSubscribeLocked(const DecSession &s, uint32_t port, bool properties)
{
    uint32_t v[16]{};
    uint32_t n = 0;
    if (properties) {
        v[n++] = X1E_HFI_MODE_PROPERTY;
        if (port == X1E_HFI_PORT_BITSTREAM) {
            v[n++] = X1E_HFI_PROP_NO_OUTPUT;
        } else {
            v[n++] = X1E_HFI_PROP_PICTURE_TYPE;
            if (s.cfg.codec == X1E_HFI_CODEC_DEC_AVC) {
                v[n++] = X1E_HFI_PROP_CABAC_SESSION;
            } else if (s.cfg.codec == X1E_HFI_CODEC_DEC_AV1) {
                v[n++] = X1E_HFI_PROP_WORST_COMPRESSION_RATIO;
                v[n++] = X1E_HFI_PROP_WORST_COMPLEXITY_FACTOR;
            }
        }
    } else {
        v[n++] = X1E_HFI_MODE_PSC;
        uint32_t c = 0;
        const uint32_t *ids = decPscList(s.cfg.codec, c);
        for (uint32_t i = 0; i < c; ++i) v[n++] = ids[i];
    }
    return decTx(s.sid, X1E_HFI_CMD_SUBSCRIBE_MODE, X1E_HFI_HOST_FLAG_RESP | X1E_HFI_HOST_FLAG_INTR,
                 port, X1E_HFI_PAYLOAD_U32_ARRAY, v, n);
}

static int decSendConfigPropsLocked(const DecSession &s, uint32_t port, bool replay)
{
    const bool isAvc  = (s.cfg.codec == X1E_HFI_CODEC_DEC_AVC);
    const bool isHevc = (s.cfg.codec == X1E_HFI_CODEC_DEC_HEVC);
    const bool isVp9  = (s.cfg.codec == X1E_HFI_CODEC_DEC_VP9);
    const bool isAv1  = (s.cfg.codec == X1E_HFI_CODEC_DEC_AV1);
    const DecPscInfo &p = s.psc;
    const uint32_t defN = isAv1 ? 11u : isVp9 ? 9u : 4u;
    const uint32_t res = replay ? p.res : ((s.cfg.codedW << 16) | s.cfg.codedH);
    const uint32_t c0 = replay ? p.crop0 : 0u;
    const uint32_t c1 = replay ? p.crop1 : (((s.cfg.codedW - s.cfg.activeW) << 16) | (s.cfg.codedH - s.cfg.activeH));
    const uint32_t depth = replay ? p.depth : ((s.cfg.bitDepth << 16) | s.cfg.bitDepth);
    const uint32_t n = replay ? p.n : defN;
    const uint32_t prof = replay ? p.profile : s.cfg.profile;
    const uint32_t lvl = replay ? p.level : s.cfg.level;
    const uint32_t color = replay ? p.color : s.cfg.colorInfo;
    const uint32_t enumT = replay ? X1E_HFI_PAYLOAD_U32 : X1E_HFI_PAYLOAD_U32_ENUM;
    const uint32_t packT = replay ? X1E_HFI_PAYLOAD_U32 : X1E_HFI_PAYLOAD_32_PACKED;

    int rc = decProp(s.sid, X1E_HFI_PROP_BITSTREAM_RESOLUTION, port, X1E_HFI_PAYLOAD_U32, res);
    if (!rc) rc = decPair(s.sid, X1E_HFI_PROP_CROP_OFFSETS, port, c0, c1);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_BIT_DEPTH, port, X1E_HFI_PAYLOAD_U32, depth);
    if (isAvc && !rc) rc = decProp(s.sid, X1E_HFI_PROP_CODED_FRAMES, port, X1E_HFI_PAYLOAD_U32, replay ? p.coded : 1u);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT, port, X1E_HFI_PAYLOAD_U32, n);
    if (isAvc && !rc) rc = decProp(s.sid, X1E_HFI_PROP_PIC_ORDER_CNT_TYPE, port, X1E_HFI_PAYLOAD_U32, replay ? p.poc : 0u);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_PROFILE, port, enumT, prof);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_LEVEL, port, enumT, lvl);
    if (!isVp9 && !rc) rc = decProp(s.sid, X1E_HFI_PROP_SIGNAL_COLOR_INFO, port, packT, color);
    if ((isHevc || isAv1) && !rc) rc = decProp(s.sid, X1E_HFI_PROP_TIER, port, enumT, replay ? p.tier : s.cfg.tier);
    if (isAv1 && !rc)
        rc = decProp(s.sid, X1E_HFI_PROP_AV1_FILM_GRAIN_PRESENT, port, enumT, replay ? p.filmGrain : 0u);
    if (isAv1 && !rc)
        rc = decProp(s.sid, X1E_HFI_PROP_AV1_SUPER_BLOCK_ENABLED, port, enumT, replay ? p.superBlock : 0u);
    return rc;
}

static DecBufSlot *decFindSlot(DecSession &s, uint32_t type, uint32_t index)
{
    if (type == X1E_HFI_BUF_BITSTREAM) return index < kDecNumBs ? &s.bs[index] : nullptr;
    if (type == X1E_HFI_BUF_PERSIST) return index == 0u ? &s.persist : nullptr;
    if (type == X1E_HFI_BUF_DPB) return index < kDecMaxN ? &s.dpb[index] : nullptr;
    if (type == X1E_HFI_BUF_RAW) return index < s.rawCount ? &s.raw[index] : nullptr;
    const uint32_t scCnt = decScratchCount(s.cfg.codec);
    for (uint32_t i = 0; i < scCnt; ++i) {
        if (decScratchType(s.cfg.codec, i) != type) continue;
        if (index == 0u) return &s.scr0[i];
        if (index == 1u) return &s.scr1[i];
    }
    return nullptr;
}

static void decTrackInflightAdd(DecSession &s, uint64_t tok)
{
    if (tok == 0ULL || s.inflightCount >= kDecMaxN) return;
    s.inflightTokens[s.inflightCount++] = tok;
}

static void decTrackInflightRemove(DecSession &s, uint64_t tok)
{
    for (uint32_t i = 0; i < s.inflightCount; ++i) {
        if (s.inflightTokens[i] == tok) {
            for (uint32_t j = i + 1u; j < s.inflightCount; ++j)
                s.inflightTokens[j - 1u] = s.inflightTokens[j];
            s.inflightCount--;
            return;
        }
    }
}

static void decPushOut(DecSession &s, const DecFrameEvent &ev)
{
    if (s.outCount >= kDecOutRingCap) {
        IOLog("[x1e-vpu33] DEC outRing full sid=%#x (dropping oldest)\n", s.sid);
        s.outHead = (s.outHead + 1u) % kDecOutRingCap;
        s.outCount--;
    }
    const uint32_t tail = (s.outHead + s.outCount) % kDecOutRingCap;
    s.outRing[tail] = ev;
    s.outCount++;
}

static void decSetFault(DecSession &s, int32_t code, const char *why)
{
    if (s.stage == DecStage::Faulted) return;
    s.stage = DecStage::Faulted;
    s.errCode = code ? code : -5;
    IOLog("[x1e-vpu33] DEC fault sid=%#x rc=%d why=%s\n", s.sid, s.errCode, why);
    if (gVpu.msgScratch) drainDebugQueueLocked(gVpu.msgScratch);
}

static void decHandleBufferLocked(DecSession &s, uint32_t port, const X1EHfiBuffer &v)
{
    DecBufSlot *b = decFindSlot(s, v.type, v.index);
    if (!b || b->d.iova != static_cast<uint32_t>(v.base_address) || b->port != port) {
        IOLog("[x1e-vpu33] DEC unknown buf sid=%#x type=%u idx=%u port=%u\n", s.sid, v.type, v.index, port);
        return;
    }
    if (b->pendingRelease) {
        if (v.flags & X1E_HFI_BUF_FW_FLAG_RELEASE_DONE) {
            b->pendingRelease = false;
            b->queued = false;
            b->d.release(); /* 及时归还 gen0 scratch 物理内存 */
            ++s.releases;
        }
        return;
    }
    b->queued = false;
    if (v.type == X1E_HFI_BUF_BITSTREAM) {
        ++s.ebdCount;
        return;
    }
    if (v.type != X1E_HFI_BUF_RAW) return;

    ++s.fbdCount;
    const bool isLast = (v.flags & X1E_HFI_BUF_FW_FLAG_LAST) != 0u;
    const bool pscLast = (v.flags & X1E_HFI_BUF_FW_FLAG_PSC_LAST) != 0u;
    if (isLast) s.drainLast = true;

    const bool noShow = (s.curPicType & X1E_HFI_PIC_NOSHOW) != 0u;
    if (pscLast && v.data_size == 0u && !noShow && !s.curFrameError) {
        IOLog("[x1e-vpu33] DEC PSC_LAST sid=%#x tok=%llu flags=%#x rawIdx=%u\n",
              s.sid, (unsigned long long)v.timestamp, v.flags, v.index);
        s.pscLastPaused = true;
        return;
    }
    const bool dropFrame = noShow || s.curFrameError || (v.data_size == 0u);

    if (!dropFrame) {
        b->armed = false;
        s.curHasFbd = true;
        b->inConsumer = true;
        decTrackInflightRemove(s, v.timestamp);
        DecFrameEvent ev{};
        ev.token     = v.timestamp;
        ev.rawIdx    = v.index;
        ev.dataBytes = v.data_size;
        ev.width     = s.activeW;
        ev.height    = s.activeH;
        ev.cropX     = s.cropX;
        ev.cropY     = s.cropY;
        ev.stride    = s.sz1.stride;
        ev.uvOffset  = s.sz1.uv_offset;
        ev.scanlineY = s.sz1.scanline_y;
        ev.bitDepth  = s.cfg.bitDepth;
        ev.picType   = s.curPicType;
        ev.dropped   = false;
        ev.isLast    = isLast;
        ev.status    = 0;
        decPushOut(s, ev);
        __atomic_add_fetch(&gVpu.decFrames, 1ULL, __ATOMIC_RELAXED);
        return;
    }

    /* 无像素输出：若是带 token 的 NOSHOW / 损坏丢帧，通知上层退还 token；立刻把 RAW 槽归还固件 */
    if (v.timestamp != 0ULL && !(isLast && v.data_size == 0u && !noShow && !s.curFrameError)) {
        if (!noShow) IOLog("[x1e-vpu33] DEC drop sid=%#x tok=%llu sz=%u flags=%#x pic=%#x fErr=%u info=%#x\n",
              s.sid, (unsigned long long)v.timestamp, v.data_size, v.flags,
              s.curPicType, s.curFrameError ? 1u : 0u, s.curInfoType);
        s.curHasFbd = true;
        decTrackInflightRemove(s, v.timestamp);
        DecFrameEvent ev{};
        ev.token   = v.timestamp;
        ev.rawIdx  = 0xFFFFFFFFu;
        ev.picType = s.curPicType;
        ev.dropped = true;
        ev.isLast  = isLast;
        ev.status  = 0;
        decPushOut(s, ev);
    }
    if (s.outputStarted && !s.draining && !s.pausedAfterDrain && !s.pscLastPaused && s.stage == DecStage::Streaming) {
        (void)decQueueBufLocked(s, *b, false);
    }
}

static void decProcessMsgLocked(DecSession &s, const uint8_t *raw, uint32_t bytes)
{
    if (bytes < sizeof(X1EHfiMsgHeader)) return;
    X1EHfiMsgHeader hdr;
    memcpy(&hdr, raw, sizeof(hdr));
    if (hdr.size < sizeof(hdr) || hdr.size > bytes) return;

    bool hasPsc = false;
    s.curPicType = 0u;
    s.curInfoType = 0u;
    s.curFrameError = false;
    s.curHasFbd = false;

    for (uint32_t pass = 0; pass < 3u; ++pass) {
        uint32_t off = sizeof(hdr);
        for (uint32_t i = 0; i < hdr.num_packets; ++i) {
            if (off + sizeof(X1EHfiPacket) > hdr.size) return;
            X1EHfiPacket p;
            memcpy(&p, raw + off, sizeof(p));
            if (p.size < sizeof(X1EHfiPacket) || p.size > hdr.size - off) return;
            const uint8_t *pl = raw + off + sizeof(X1EHfiPacket);
            const uint32_t plLen = p.size - static_cast<uint32_t>(sizeof(X1EHfiPacket));
            uint32_t w0 = 0, w1 = 0;
            if (plLen >= 4u) memcpy(&w0, pl, 4u);
            if (plLen >= 8u) memcpy(&w1, pl + 4u, 4u);
            off += p.size;

            if (pass == 0u) {
                if (s.stageReqPending && p.type == X1E_HFI_PROP_STAGE && p.packet_id == s.stageReqPktId) {
                    s.stageReqPending = false;
                    s.stageWaitAck = false;
                    if (p.flags & (X1E_HFI_FW_FLAG_SESSION_ERR | X1E_HFI_FW_FLAG_SYSTEM_ERR)) {
                        if (!s.stageFallback) s.stageRetryNeeded = true;
                        else decSetFault(s, -5, "STAGE_1 rejected");
                    }
                    continue;
                }
                if ((p.flags & X1E_HFI_FW_FLAG_SYSTEM_ERR) ||
                    (p.type >= X1E_HFI_SYSTEM_ERR_BEGIN && p.type <= X1E_HFI_SYSTEM_ERR_END)) {
                    decSetFault(s, -5, "system error");
                    continue;
                }
                if ((p.flags & X1E_HFI_FW_FLAG_SESSION_ERR) ||
                    (p.type >= X1E_HFI_SESSION_ERR_BEGIN && p.type <= X1E_HFI_SESSION_ERR_END)) {
                    IOLog("[x1e-vpu33] DEC session err sid=%#x type=%#x flags=%#x port=%u pktId=%u w0=%#x w1=%#x\n",
                          s.sid, p.type, p.flags, p.port, p.packet_id, w0, w1);
                    decSetFault(s, -5, "session error");
                    continue;
                }
                if (p.type == X1E_HFI_CMD_SETTINGS_CHANGE && p.port == X1E_HFI_PORT_BITSTREAM)
                    hasPsc = true;
                if (p.type >= 0x06000001u && p.type <= 0x06000007u) {
                    if (p.type == X1E_HFI_INFO_DRAIN_LAST) s.drainLast = true;
                    else if (p.type == X1E_HFI_INFO_PSC_LAST) decSetFault(s, -22, "PSC_LAST");
                    else {
                        s.curFrameError = true;
                        s.curInfoType = p.type;
                        IOLog("[x1e-vpu33] DEC info sid=%#x type=%#x flags=%#x port=%u\n",
                              s.sid, p.type, p.flags, p.port);
                    }
                }
            } else if (pass == 1u) {
                if (p.type < 0x03000000u || p.type > 0x03FFFFFFu || (p.flags & X1E_HFI_FW_FLAG_INFO) || plLen < 4u)
                    continue;
                if (p.port == X1E_HFI_PORT_RAW && p.type == X1E_HFI_PROP_PICTURE_TYPE)
                    s.curPicType = w0;
                if (hasPsc && p.port == X1E_HFI_PORT_BITSTREAM) {
                    switch (p.type) {
                    case X1E_HFI_PROP_DECODE_ORDER_OUTPUT:      s.psc.order = w0; s.psc.returned |= 1u << 0; break;
                    case X1E_HFI_PROP_BITSTREAM_RESOLUTION:     s.psc.res   = w0; s.psc.returned |= 1u << 1; break;
                    case X1E_HFI_PROP_CROP_OFFSETS:             s.psc.crop0 = w0; s.psc.crop1 = w1; s.psc.returned |= 1u << 2; break;
                    case X1E_HFI_PROP_BIT_DEPTH:                s.psc.depth = w0; s.psc.returned |= 1u << 3; break;
                    case X1E_HFI_PROP_CODED_FRAMES:             s.psc.coded = w0; s.psc.returned |= 1u << 4; break;
                    case X1E_HFI_PROP_BUFFER_FW_MIN_OUTPUT_COUNT: s.psc.n   = w0; s.psc.returned |= 1u << 5; break;
                    case X1E_HFI_PROP_PIC_ORDER_CNT_TYPE:       s.psc.poc   = w0; s.psc.returned |= 1u << 6; break;
                    case X1E_HFI_PROP_PROFILE:                  s.psc.profile = w0; s.psc.returned |= 1u << 7; break;
                    case X1E_HFI_PROP_LEVEL:                    s.psc.level = w0; s.psc.returned |= 1u << 8; break;
                    case X1E_HFI_PROP_SIGNAL_COLOR_INFO:        s.psc.color = w0; s.psc.returned |= 1u << 9; break;
                    case X1E_HFI_PROP_TIER:                     s.psc.tier  = w0; s.psc.returned |= 1u << 10; break;
                    case X1E_HFI_PROP_AV1_FILM_GRAIN_PRESENT:   s.psc.filmGrain = w0; s.psc.returned |= 1u << 11; break;
                    case X1E_HFI_PROP_AV1_SUPER_BLOCK_ENABLED:  s.psc.superBlock = w0; s.psc.returned |= 1u << 12; break;
                    default: break;
                    }
                }
            } else {
                if (p.type == X1E_HFI_CMD_OPEN && (p.flags & X1E_HFI_FW_FLAG_SUCCESS)) {
                    s.opened = true;
                } else if (p.type == X1E_HFI_CMD_SETTINGS_CHANGE && p.port == X1E_HFI_PORT_BITSTREAM) {
                    if (s.gotPsc) {
                        if (s.cfg.codec == X1E_HFI_CODEC_DEC_AV1 && s.outputStarted) {
                            s.av1ReplayPending = true;
                        } else {
                            decSetFault(s, -22, "mid-stream DRC");
                        }
                    }
                    s.gotPsc = true;
                } else if (p.type == X1E_HFI_CMD_BUFFER && plLen >= sizeof(X1EHfiBuffer)) {
                    X1EHfiBuffer hb;
                    memcpy(&hb, pl, sizeof(hb));
                    decHandleBufferLocked(s, p.port, hb);
                } else if (p.type == X1E_HFI_CMD_DRAIN && p.port == X1E_HFI_PORT_BITSTREAM &&
                           (p.flags & X1E_HFI_FW_FLAG_SUCCESS)) {
                    s.drainAck = true;
                } else if (p.type == X1E_HFI_CMD_STOP && (p.flags & X1E_HFI_FW_FLAG_SUCCESS)) {
                    if (p.port == X1E_HFI_PORT_RAW) s.stopRaw = true;
                    if (p.port == X1E_HFI_PORT_BITSTREAM) s.stopBs = true;
                } else if (p.type == X1E_HFI_CMD_CLOSE && (p.flags & X1E_HFI_FW_FLAG_SUCCESS)) {
                    s.closed = true;
                }
            }
        }
    }

    if (s.curFrameError && !s.curHasFbd && s.inflightCount == 1u) {
        const uint64_t tok = s.inflightTokens[0];
        s.inflightCount = 0u;
        IOLog("[x1e-vpu33] DEC drop-nofbd sid=%#x tok=%llu info=%#x\n",
              s.sid, (unsigned long long)tok, s.curInfoType);
        DecFrameEvent ev{};
        ev.token   = tok;
        ev.rawIdx  = 0xFFFFFFFFu;
        ev.dropped = true;
        ev.status  = 0;
        decPushOut(s, ev);
    }
}

static int decSendStageCheckedLocked(DecSession &s, uint32_t w, uint32_t h)
{
    uint32_t stg = s.stageFallback ? 1u : decStageFor(w, h);
    const bool confirm = (stg == 2u);
    s.stageReqPending = confirm;
    s.stageWaitAck    = confirm;
    s.stageRetryNeeded = false;
    int rc = decTx(s.sid, X1E_HFI_PROP_STAGE,
                   confirm ? (X1E_HFI_HOST_FLAG_RESP | X1E_HFI_HOST_FLAG_INTR) : X1E_HFI_HOST_FLAG_NONE,
                   X1E_HFI_PORT_NONE, X1E_HFI_PAYLOAD_U32, &stg, 1u, &s.stageReqPktId);
    if (rc || !confirm) return rc;

    const uint64_t dl = nowUs() + 500000ULL;
    uint8_t *raw = gVpu.msgScratch;
    while (nowUs() < dl && s.stageWaitAck && s.stage != DecStage::Faulted) {
        const int r = mboxPopRawLocked(s.sid, raw, X1E_HFI_MAX_PKT_BYTES, 50u);
        if (r < 0) { decSetFault(s, r, "stage poll"); return r; }
        if (r > 0) decProcessMsgLocked(s, raw, static_cast<uint32_t>(r));
    }
    if (s.stageRetryNeeded && s.stage != DecStage::Faulted) {
        s.stageRetryNeeded = false;
        s.stageFallback = true;
        stg = 1u;
        return decTx(s.sid, X1E_HFI_PROP_STAGE, X1E_HFI_HOST_FLAG_NONE,
                     X1E_HFI_PORT_NONE, X1E_HFI_PAYLOAD_U32, &stg, 1u);
    }
    return (s.stage == DecStage::Faulted) ? s.errCode : 0;
}

static int decCompleteFirstPscLocked(DecSession &s)
{
    if (s.outputStarted) return 0;
    const DecPscInfo &p = s.psc;
    const uint32_t need = (1u << 1) | (1u << 3) | (1u << 5);
    const uint32_t pw = p.res >> 16, ph = p.res & 0xFFFFu;
    const uint32_t lumaDepth = p.depth >> 16;
    if ((p.returned & need) != need || !p.n || p.n > kDecMaxN || pw < 16u || ph < 16u ||
        pw > 4096u || ph > 2176u || (lumaDepth != 8u && lumaDepth != 10u)) {
        decSetFault(s, -22, "unsupported PSC");
        return -22;
    }
    s.cfg.bitDepth = lumaDepth;
    const uint32_t cl = (p.returned & (1u << 2)) ? (p.crop0 >> 16) : 0u;
    const uint32_t ct = (p.returned & (1u << 2)) ? (p.crop0 & 0xFFFFu) : 0u;
    const uint32_t cr = (p.returned & (1u << 2)) ? (p.crop1 >> 16) : 0u;
    const uint32_t cb = (p.returned & (1u << 2)) ? (p.crop1 & 0xFFFFu) : 0u;
    s.cropX   = cl;
    s.cropY   = ct;
    s.activeW = (cl + cr < pw) ? (pw - cl - cr) : pw;
    s.activeH = (ct + cb < ph) ? (ph - ct - cb) : ph;

    if (!x1e_hfi_calc_dec_buf_sizes(s.cfg.codec, pw, ph, s.cfg.bitDepth, p.n, &s.sz1)) {
        decSetFault(s, -22, "calc_dec_buf_sizes gen1");
        return -22;
    }
    s.rawCount = p.n + 2u;
    if (s.rawCount < 4u) s.rawCount = 4u;
    if (s.rawCount > kDecMaxN) s.rawCount = kDecMaxN;
    s.direct = s.cfg.direct && !s.cropX && !s.cropY;

    const uint32_t places = s.direct ? kDecMinPlaces : s.rawCount;
    DecPiece least[kDecStreamPieces], more[kDecStreamPieces];
    const uint32_t pieces = decStreamPieces(least, s.cfg.codec, s.sz1, p.n, places);
    decStreamPieces(more, s.cfg.codec, s.sz1, p.n, places > kDecPlaces ? places : kDecPlaces);
    if (!decMakeRoom(s.room, &s, least, pieces, false) && !decMakeRoom(s.room, &s, more, pieces) &&
        !decMakeRoom(s.room, &s, least, pieces)) {
        IOLog("[x1e-vpu33] DEC no room for %ux%u N=%u\n", pw, ph, p.n);
        decSetFault(s, -12, "no room");
        return -12;
    }

    const uint32_t scCnt = decScratchCount(s.cfg.codec);
    for (uint32_t i = 0; i < scCnt; ++i) {
        if (!decMapSlot(s, s.scr1[i], decScratchType(s.cfg.codec, i), 1u, X1E_HFI_PORT_BITSTREAM,
                        decScratchBytes(s.cfg.codec, s.sz1, i))) {
            decSetFault(s, -12, "map scr1");
            return -12;
        }
    }
    for (uint32_t i = 0; i < p.n; ++i) {
        if (!decMapSlot(s, s.dpb[i], X1E_HFI_BUF_DPB, i, X1E_HFI_PORT_RAW, s.sz1.dpb_bytes)) {
            decSetFault(s, -12, "map dpb");
            return -12;
        }
    }
    if (s.direct) {
        for (s.rawCount = 0; s.rawCount < kDecMaxN; ++s.rawCount) {
            DecBufSlot &b = s.raw[s.rawCount];
            b.type = X1E_HFI_BUF_RAW; b.index = s.rawCount; b.port = X1E_HFI_PORT_RAW; b.size = s.sz1.raw_bytes;
            b.place = s.room.take(decPages(b.size));
            if (!b.place) break;
        }
    }
    for (uint32_t i = 0; i < s.rawCount && !s.direct; ++i) {
        if (!decMapSlot(s, s.raw[i], X1E_HFI_BUF_RAW, i, X1E_HFI_PORT_RAW, s.sz1.raw_bytes)) {
            decSetFault(s, -12, "map raw");
            return -12;
        }
    }

    const uint32_t pixStride = (s.cfg.bitDepth == 10u) ? (s.sz1.stride / 2u) : s.sz1.stride;
    const uint32_t colorFmt  = (s.cfg.bitDepth == 10u) ? X1E_HFI_COLOR_FMT_P010 : X1E_HFI_COLOR_FMT_NV12;
    int rc = decProp(s.sid, X1E_HFI_PROP_OPB_ENABLE, X1E_HFI_PORT_RAW, X1E_HFI_PAYLOAD_U32, 1u);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_COLOR_FORMAT, X1E_HFI_PORT_RAW, X1E_HFI_PAYLOAD_U32_ENUM, colorFmt);
    if (!rc) rc = decPair(s.sid, X1E_HFI_PROP_LINEAR_STRIDE_SCANLINE, X1E_HFI_PORT_RAW,
                          (pixStride << 16) | s.sz1.scanline_y, (pixStride << 16) | s.sz1.scanline_uv);
    if (s.cfg.codec == X1E_HFI_CODEC_DEC_AV1 && !rc) {
        // The compressed references: QC08C, tiles of 32x8, or QC10C, 48x4 with three samples in four bytes (Linux iris_hfi_gen2_command.c).
        const bool ten = s.cfg.bitDepth == 10u;
        const uint32_t tileW    = ten ? 48u : 32u, tileH = ten ? 4u : 8u, rows = ten ? 16u : 32u;
        const uint32_t refPitch = ten ? (pw * 4u / 3u + 255u) & ~255u : s.sz1.stride;
        const uint32_t uvW = (pw + 1u) / 2u, uvH = (ph + 1u) / 2u;
        const uint32_t metaYw   = ((pw + tileW - 1u) / tileW + 63u) & ~63u;
        const uint32_t metaYh   = ((ph + tileH - 1u) / tileH + 15u) & ~15u;
        const uint32_t metaUvw  = ((uvW + tileW / 2u - 1u) / (tileW / 2u) + 63u) & ~63u;
        const uint32_t metaUvh  = ((uvH + tileH - 1u) / tileH + 15u) & ~15u;
        const uint32_t ubwc[4] = {
            (refPitch << 16) | ((ph + rows - 1u) & ~(rows - 1u)),
            (refPitch << 16) | ((uvH + rows - 1u) & ~(rows - 1u)),
            (metaYw << 16) | metaYh,
            (metaUvw << 16) | metaUvh,
        };
        rc = decTx(s.sid, X1E_HFI_PROP_UBWC_STRIDE_SCANLINE, X1E_HFI_HOST_FLAG_NONE,
                   X1E_HFI_PORT_RAW, X1E_HFI_PAYLOAD_U32_ARRAY, ubwc, 4u);
    }
    for (uint32_t i = 0; i < scCnt && !rc; ++i) rc = decQueueBufLocked(s, s.scr0[i], true);
    if (decUsesComv(s.cfg.codec) && !rc)
        rc = decProp(s.sid, X1E_HFI_PROP_COMV_BUFFER_COUNT, X1E_HFI_PORT_BITSTREAM, X1E_HFI_PAYLOAD_U32, p.n);
    for (uint32_t i = 0; i < scCnt && !rc; ++i) rc = decQueueBufLocked(s, s.scr1[i], false);
    if (!rc) rc = decSendStageCheckedLocked(s, pw, ph);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_PIPE, X1E_HFI_PORT_NONE, X1E_HFI_PAYLOAD_U32, X1E_VPU33_NUM_VPP_PIPE);
    if (s.cfg.codec == X1E_HFI_CODEC_DEC_AV1 && (p.returned & ((1u << 11) | (1u << 12))) != 0u) {
        if (!rc && (p.returned & (1u << 11)))
            rc = decProp(s.sid, X1E_HFI_PROP_AV1_FILM_GRAIN_PRESENT, X1E_HFI_PORT_BITSTREAM,
                         X1E_HFI_PAYLOAD_U32_ENUM, p.filmGrain);
        if (!rc && (p.returned & (1u << 12)))
            rc = decProp(s.sid, X1E_HFI_PROP_AV1_SUPER_BLOCK_ENABLED, X1E_HFI_PORT_BITSTREAM,
                         X1E_HFI_PAYLOAD_U32_ENUM, p.superBlock);
    }
    if (!rc) {
        const uint32_t cause = X1E_HFI_CMD_SETTINGS_CHANGE;
        rc = decCmd(s.sid, X1E_HFI_CMD_RESUME, X1E_HFI_PORT_BITSTREAM, 3u, &cause, 1u);
    }
    if (!rc) rc = decSubscribeLocked(s, X1E_HFI_PORT_RAW, false);
    if (!rc && (p.returned & (1u << 0)))
        rc = decProp(s.sid, X1E_HFI_PROP_DECODE_ORDER_OUTPUT, X1E_HFI_PORT_RAW, X1E_HFI_PAYLOAD_U32, p.order);
    if (!rc) rc = decSendConfigPropsLocked(s, X1E_HFI_PORT_RAW, true);
    if (!rc) rc = decSubscribeLocked(s, X1E_HFI_PORT_RAW, true);
    if (!rc) rc = decCmd(s.sid, X1E_HFI_CMD_START, X1E_HFI_PORT_RAW, 3u);
    for (uint32_t i = 0; i < p.n && !rc; ++i) rc = decQueueBufLocked(s, s.dpb[i], false);
    for (uint32_t i = 0; i < s.rawCount && !rc && !s.direct; ++i) {
        cacheInvRange(s.raw[i].d.va, s.raw[i].d.bytes);
        rc = decQueueBufLocked(s, s.raw[i], false);
    }
    if (rc) { decSetFault(s, rc, "reconfigure output"); return rc; }

    s.outputStarted = true;
    s.stage = DecStage::Streaming;
    IOLog("[x1e-vpu33] DEC PSC ready sid=%#x coded=%ux%u active=%ux%u depth=%u N=%u raw=%ux%u%s fg=%u sb=%u ret=%#x\n",
          s.sid, pw, ph, s.activeW, s.activeH, s.cfg.bitDepth, p.n, s.rawCount, s.sz1.raw_bytes, s.direct ? " direct" : "",
          p.filmGrain, p.superBlock, p.returned);
    return 0;
}

static int decPumpUntilLocked(DecSession &s, uint64_t deadlineUs)
{
    uint8_t *raw = gVpu.msgScratch;
    if (!raw) return -12;
    (void)drainHfiMsgToMailboxesLocked();
    int got = 0;
    for (;;) {
        const int r = mboxPopRawUntilLocked(s.sid, raw, X1E_HFI_MAX_PKT_BYTES, got ? 0 : deadlineUs);
        if (r < 0) { decSetFault(s, r, "mbox err"); return r; }
        if (r == 0) break;
        ++got;
        decProcessMsgLocked(s, raw, static_cast<uint32_t>(r));
        if (s.gotPsc && !s.outputStarted && s.stage != DecStage::Faulted) {
            const int rc = decCompleteFirstPscLocked(s);
            if (rc != 0) return rc;
        } else if (s.av1ReplayPending && s.outputStarted && s.stage != DecStage::Faulted) {
            s.av1ReplayPending = false;
            const uint32_t pw = s.psc.res >> 16, ph = s.psc.res & 0xFFFFu;
            const uint32_t lumaDepth = s.psc.depth >> 16;
            X1EHfiDecBufSizes chk{};
            if (lumaDepth != s.cfg.bitDepth || s.psc.n > kDecMaxN ||
                !x1e_hfi_calc_dec_buf_sizes(s.cfg.codec, pw, ph, lumaDepth, s.psc.n, &chk) ||
                chk.raw_bytes > s.sz1.raw_bytes || chk.dpb_bytes > s.sz1.dpb_bytes ||
                chk.bin_bytes > s.sz1.bin_bytes || chk.comv_bytes > s.sz1.comv_bytes ||
                chk.line_bytes > s.sz1.line_bytes || chk.partial_bytes > s.sz1.partial_bytes) {
                decSetFault(s, -22, "AV1 mid-stream resize unsupported");
                return s.errCode;
            }
            int rc = 0;
            uint32_t rawResumed = 0u;
            if (s.cfg.decodeOrder)
                rc = decProp(s.sid, X1E_HFI_PROP_DECODE_ORDER_OUTPUT, X1E_HFI_PORT_BITSTREAM, X1E_HFI_PAYLOAD_U32, 1u);
            if (!rc) rc = decSendConfigPropsLocked(s, X1E_HFI_PORT_BITSTREAM, true);
            if (!rc) {
                const uint32_t cause = X1E_HFI_CMD_SETTINGS_CHANGE;
                rc = decCmd(s.sid, X1E_HFI_CMD_RESUME, X1E_HFI_PORT_BITSTREAM, 3u, &cause, 1u);
            }
            if (!rc && s.pscLastPaused) {
                rc = decSendConfigPropsLocked(s, X1E_HFI_PORT_RAW, true);
                if (!rc) {
                    const uint32_t cause = X1E_HFI_CMD_SETTINGS_CHANGE;
                    rc = decCmd(s.sid, X1E_HFI_CMD_RESUME, X1E_HFI_PORT_RAW, 3u, &cause, 1u);
                }
                if (!rc) {
                    s.pscLastPaused = false;
                    rawResumed = 1u;
                    for (uint32_t i = 0; i < s.rawCount && !rc; ++i) {
                        if (!s.raw[i].queued && !s.raw[i].inConsumer && !s.raw[i].pendingRelease && (!s.direct || s.raw[i].armed)) {
                            if (!s.direct) cacheInvRange(s.raw[i].d.va, s.raw[i].d.bytes);
                            rc = decQueueBufLocked(s, s.raw[i], false);
                        }
                    }
                }
            }
            IOLog("[x1e-vpu33] DEC AV1 PSC replay sid=%#x fg=%u sb=%u rawResumed=%u rc=%d\n",
                  s.sid, s.psc.filmGrain, s.psc.superBlock, rawResumed, rc);
            if (rc) {
                decSetFault(s, rc, "AV1 settings replay");
                return rc;
            }
        }
        if (s.stage == DecStage::Faulted) return s.errCode;
    }
    return got;
}

static int decPumpOnceLocked(DecSession &s, uint32_t timeoutMs)
{
    return decPumpUntilLocked(s, timeoutMs ? nowUs() + uint64_t(timeoutMs) * 1000ULL : 0);
}

static void decCloseLocked(uint32_t slot)
{
    if (slot >= kMaxDecSessions || !gDecSess[slot]) return;
    DecSession &s = *gDecSess[slot];
    if (!s.active && !s.quarantined) return;
    s.stage = DecStage::Closing;
    s.draining = true;

    auto sendWaitStop = [&](uint32_t port, bool &flag) {
        if (flag) return;
        if (decCmd(s.sid, X1E_HFI_CMD_STOP, port, 7u) != 0) return;
        const uint64_t dl = nowUs() + 350000ULL;
        while (nowUs() < dl && !flag) {
            uint8_t *raw = gVpu.msgScratch;
            const int r = mboxPopRawLocked(s.sid, raw, X1E_HFI_MAX_PKT_BYTES, 20u);
            if (r < 0) break;
            if (r > 0) decProcessMsgLocked(s, raw, static_cast<uint32_t>(r));
        }
    };
    if (s.outputStarted) sendWaitStop(X1E_HFI_PORT_RAW, s.stopRaw);
    sendWaitStop(X1E_HFI_PORT_BITSTREAM, s.stopBs);
    if (!s.closed && decCmd(s.sid, X1E_HFI_CMD_CLOSE, X1E_HFI_PORT_NONE, 7u) == 0) {
        const uint64_t dl = nowUs() + 350000ULL;
        while (nowUs() < dl && !s.closed) {
            uint8_t *raw = gVpu.msgScratch;
            const int r = mboxPopRawLocked(s.sid, raw, X1E_HFI_MAX_PKT_BYTES, 20u);
            if (r < 0) break;
            if (r > 0) decProcessMsgLocked(s, raw, static_cast<uint32_t>(r));
        }
    }
    mboxUnregisterLocked(s.sid);
    vpuSyncBwFloor(s.bwVoted, false);
    s.active = false;
    if (s.closed) {
        s.quarantined = false;
        s.freeBuffers();
        s.stage = DecStage::Closed;
        IOLog("[x1e-vpu33] DEC closed slot=%u sid=%#x ebd=%u fbd=%u\n", slot, s.sid, s.ebdCount, s.fbdCount);
    } else {
        s.quarantined = true;
        s.stage = DecStage::Faulted;
        IOLog("[x1e-vpu33] DEC no CLOSE ack slot=%u sid=%#x, pinning DMA\n", slot, s.sid);
    }
}

static int decOpenLocked(const DecOpenCfg &cfg, uint32_t &outSlot)
{
    const bool validDepth = cfg.bitDepth == 8u || (cfg.codec != X1E_HFI_CODEC_DEC_AVC && cfg.bitDepth == 10u);
    if (cfg.activeW < 16u || cfg.activeH < 16u || cfg.codedW > 4096u || cfg.codedH > 2304u ||
        cfg.activeW > cfg.codedW || cfg.activeH > cfg.codedH || !validDepth) {
        return -22;
    }
    int rc = ensureReadyLocked();
    if (rc != 0) return rc;
    if (clearErrorLocked() != 0) return -5;
    if (!gVpu.msgScratch) return -12;

    uint32_t slot = kMaxDecSessions;
    for (uint32_t i = 0; i < kMaxDecSessions; ++i) {
        if (!gDecSess[i]) {
            gDecSess[i] = static_cast<DecSession *>(IOMalloc(sizeof(DecSession)));
            if (!gDecSess[i]) return -12;
            new (gDecSess[i]) DecSession();
        }
        if (slot == kMaxDecSessions && !gDecSess[i]->active && !gDecSess[i]->quarantined) slot = i;
    }

    const uint32_t initN = (cfg.codec == X1E_HFI_CODEC_DEC_AV1) ? 11u
                         : (cfg.codec == X1E_HFI_CODEC_DEC_VP9) ? 9u : 4u;
    const uint32_t guessN = initN < 8u ? 8u : initN;    /* the header tells */
    X1EHfiDecBufSizes sz0{}, guess{};
    if (!x1e_hfi_calc_dec_buf_sizes(cfg.codec, cfg.codedW, cfg.codedH, cfg.bitDepth, initN, &sz0) ||
        !x1e_hfi_calc_dec_buf_sizes(cfg.codec, cfg.codedW, cfg.codedH, cfg.bitDepth, guessN, &guess))
        return -22;
    const uint32_t inputBytes = (cfg.codec == X1E_HFI_CODEC_DEC_VP9) ? sz0.bitstream_bytes
                              : (cfg.codedW <= 1920u && cfg.codedH <= 1088u) ? kDecAuMaxBytes
                              : sz0.bitstream_bytes;
    DecPiece piece[2u + 2u * kDecStreamPieces] = { { decPages(inputBytes), kDecNumBs }, { decPages(sz0.persist_bytes), 1u } };
    uint32_t pieces = 2u + decStreamPieces(piece + 2u, cfg.codec, sz0, 0u, 0u);
    pieces += decStreamPieces(piece + pieces, cfg.codec, guess, guessN, kDecPlaces);
    DecRoom room;
    bool fits = slot != kMaxDecSessions && decMakeRoom(room, nullptr, piece, pieces);
    if (slot != kMaxDecSessions && !fits) {
        piece[pieces - 1u].count = kDecMinPlaces;
        fits = decMakeRoom(room, nullptr, piece, pieces);
    }
    if (!fits) {
        IOLog("[x1e-vpu33] DEC refused %ux%u %ubit, %s\n", cfg.codedW, cfg.codedH, cfg.bitDepth,
              slot == kMaxDecSessions ? "too many sessions" : "no room");
        return -28;
    }

    DecSession &s = *gDecSess[slot];
    s.~DecSession();
    new (&s) DecSession();
    s.slotIdx  = slot;
    s.cfg      = cfg;
    s.activeW  = cfg.activeW;
    s.activeH  = cfg.activeH;
    s.room     = room;
    s.sz0      = sz0;
    s.inputSlotBytes = inputBytes;
    s.sid      = gVpu.nextSid++;
    if (gVpu.nextSid == 0u) gVpu.nextSid = 0x100u;

    for (uint32_t i = 0; i < kDecNumBs; ++i) {
        if (!decMapSlot(s, s.bs[i], X1E_HFI_BUF_BITSTREAM, i, X1E_HFI_PORT_BITSTREAM, s.inputSlotBytes)) {
            s.freeBuffers();
            return -12;
        }
    }
    if (!decMapSlot(s, s.persist, X1E_HFI_BUF_PERSIST, 0u, X1E_HFI_PORT_NONE, s.sz0.persist_bytes)) {
        s.freeBuffers();
        return -12;
    }
    const uint32_t scCnt = decScratchCount(cfg.codec);
    for (uint32_t i = 0; i < scCnt; ++i) {
        if (!decMapSlot(s, s.scr0[i], decScratchType(cfg.codec, i), 0u, X1E_HFI_PORT_BITSTREAM,
                        decScratchBytes(cfg.codec, s.sz0, i))) {
            s.freeBuffers();
            return -12;
        }
    }

    mboxRegisterLocked(s.sid);
    s.active = true;
    {
        uint8_t pkt[256];
        const uint32_t n = x1e_hfi_build_session_open(pkt, sizeof(pkt), s.sid, cfg.codec, &gVpu.hdrId, &gVpu.pktId);
        if (sendHfiMsgLocked(pkt, n) != 0) { decCloseLocked(slot); return -5; }
    }
    const uint64_t openDl = nowUs() + 300000ULL;
    while (nowUs() < openDl && !s.opened && s.stage != DecStage::Faulted) {
        decPumpOnceLocked(s, 25u);
    }
    if (s.stage == DecStage::Faulted) { decCloseLocked(slot); return -5; }

    rc = decProp(s.sid, X1E_HFI_PROP_CODEC, X1E_HFI_PORT_NONE, X1E_HFI_PAYLOAD_U32_ENUM, cfg.codec);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_DEC_DEFAULT_HEADER, X1E_HFI_PORT_BITSTREAM, X1E_HFI_PAYLOAD_U32, 0u);
    if (!rc && cfg.decodeOrder)
        rc = decProp(s.sid, X1E_HFI_PROP_DECODE_ORDER_OUTPUT, X1E_HFI_PORT_BITSTREAM, X1E_HFI_PAYLOAD_U32, 1u);
    if (!rc) rc = decSendConfigPropsLocked(s, X1E_HFI_PORT_BITSTREAM, false);
    if (cfg.codec == X1E_HFI_CODEC_DEC_AV1) {
        if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_AV1_DRAP_CONFIG, X1E_HFI_PORT_BITSTREAM, X1E_HFI_PAYLOAD_U32, 0u);
        if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_AV1_OP_POINT, X1E_HFI_PORT_BITSTREAM, X1E_HFI_PAYLOAD_U32, 0u);
    }
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_PROFILE, X1E_HFI_PORT_RAW, X1E_HFI_PAYLOAD_U32_ENUM, cfg.profile);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_LEVEL, X1E_HFI_PORT_RAW, X1E_HFI_PAYLOAD_U32_ENUM, cfg.level);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_DEC_START_FROM_RAP, X1E_HFI_PORT_BITSTREAM, X1E_HFI_PAYLOAD_U32, 1u);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_BUFFER_HOST_MAX_COUNT, X1E_HFI_PORT_BITSTREAM, X1E_HFI_PAYLOAD_U32, 64u);
    if (!rc) rc = decSendStageCheckedLocked(s, cfg.codedW, cfg.codedH);
    if (!rc) rc = decProp(s.sid, X1E_HFI_PROP_PIPE, X1E_HFI_PORT_NONE, X1E_HFI_PAYLOAD_U32, X1E_VPU33_NUM_VPP_PIPE);
    if (!rc) rc = decQueueBufLocked(s, s.persist, false);
    if (decUsesComv(cfg.codec) && !rc)
        rc = decProp(s.sid, X1E_HFI_PROP_COMV_BUFFER_COUNT, X1E_HFI_PORT_BITSTREAM, X1E_HFI_PAYLOAD_U32, initN);
    for (uint32_t i = 0; i < scCnt && !rc; ++i) rc = decQueueBufLocked(s, s.scr0[i], false);
    if (!rc) rc = decSubscribeLocked(s, X1E_HFI_PORT_BITSTREAM, false);
    if (!rc) rc = decSubscribeLocked(s, X1E_HFI_PORT_BITSTREAM, true);
    if (!rc) rc = decCmd(s.sid, X1E_HFI_CMD_START, X1E_HFI_PORT_BITSTREAM, 3u);
    if (rc) { decCloseLocked(slot); return rc; }

    s.stage = DecStage::InputReady;
    decPumpOnceLocked(s, 30u);
    if (s.stage == DecStage::Faulted) { const int e = s.errCode; decCloseLocked(slot); return e; }
    vpuSyncBwFloor(s.bwVoted, true);
    outSlot = slot;
    IOLog("[x1e-vpu33] DEC opened slot=%u sid=%#x %s %ux%u (coded %ux%u) %ubit\n",
          slot, s.sid, decCodecTag(cfg.codec),
          cfg.activeW, cfg.activeH, cfg.codedW, cfg.codedH, cfg.bitDepth);
    return 0;
}

static int decSubmitAuLocked(uint32_t slot, const uint8_t *au, uint32_t len, uint64_t token)
{
    if (slot >= kMaxDecSessions || !gDecSess[slot] || !gDecSess[slot]->active) return -22;
    DecSession &s = *gDecSess[slot];
    if (s.stage == DecStage::Faulted) return s.errCode;
    if (!au || len == 0u || len > s.inputSlotBytes) return -22;

    decPumpOnceLocked(s, 0u);
    if (s.stage == DecStage::Faulted) return s.errCode;

    if (s.pausedAfterDrain) {
        const uint32_t cause = X1E_HFI_CMD_DRAIN;
        int rrc = decCmd(s.sid, X1E_HFI_CMD_RESUME, X1E_HFI_PORT_BITSTREAM, 3u, &cause, 1u);
        if (!rrc) rrc = decCmd(s.sid, X1E_HFI_CMD_RESUME, X1E_HFI_PORT_RAW, 3u, &cause, 1u);
        if (rrc != 0) {
            decSetFault(s, rrc, "resume after drain");
            return rrc;
        }
        s.pausedAfterDrain = false;
        s.stage = DecStage::Streaming;
        for (uint32_t i = 0; i < s.rawCount; ++i) {
            if (!s.raw[i].queued && !s.raw[i].inConsumer && !s.raw[i].pendingRelease && (!s.direct || s.raw[i].armed)) {
                rrc = decQueueBufLocked(s, s.raw[i], false);
                if (rrc != 0) {
                    decSetFault(s, rrc, "requeue raw after drain");
                    return rrc;
                }
            }
        }
    }

    uint32_t idx = kDecNumBs;
    for (uint32_t i = 0; i < kDecNumBs; ++i) {
        if (!s.bs[i].queued && !s.bs[i].pendingRelease) { idx = i; break; }
    }
    if (idx >= kDecNumBs) return -11; /* EAGAIN: 输入槽满 */

    DecBufSlot &b = s.bs[idx];
    memcpy(b.d.va, au, len);
    cacheCleanRange(b.d.va, len);
    s.bsTokens[idx] = token;
    decTrackInflightAdd(s, token);
    if (!s.gotPsc && s.stage == DecStage::InputReady) s.stage = DecStage::WaitFirstPsc;
    const int rc = decQueueBufLocked(s, b, false, len, token);
    if (rc != 0) decTrackInflightRemove(s, token);
    return rc;
}

static int decPollEventLocked(uint32_t slot, DecFrameEvent &out, uint32_t timeoutMs)
{
    if (slot >= kMaxDecSessions || !gDecSess[slot] || !gDecSess[slot]->active) return -22;
    DecSession &s = *gDecSess[slot];
    if (s.outCount == 0u) {
        // Share the caller's deadline across input returns and other messages.
        // Waiting for an empty mailbox spins with the VPU lock held.
        const uint64_t dl = timeoutMs ? nowUs() + uint64_t(timeoutMs) * 1000ULL : 0;
        do {
            const int r = decPumpUntilLocked(s, dl);
            if (r < 0) return r;
            if (s.outCount > 0u || s.stage == DecStage::Faulted) break;
        } while (timeoutMs > 0u && nowUs() < dl);
    }
    if (s.outCount > 0u) {
        out = s.outRing[s.outHead];
        s.outHead = (s.outHead + 1u) % kDecOutRingCap;
        s.outCount--;
        return 1;
    }
    if (s.stage == DecStage::Faulted) return s.errCode;
    return 0;
}

static int decFinishRawLocked(uint32_t slot, uint32_t rawIdx)
{
    if (slot >= kMaxDecSessions || !gDecSess[slot] || !gDecSess[slot]->active) return -22;
    DecSession &s = *gDecSess[slot];
    if (rawIdx >= s.rawCount) return -22;
    DecBufSlot &b = s.raw[rawIdx];
    b.inConsumer = false;
    if (s.direct) return 0;     /* the caller arms the next */
    if (s.outputStarted && !s.draining && !s.pausedAfterDrain && !s.pscLastPaused && s.stage == DecStage::Streaming &&
        !b.queued && !b.pendingRelease) {
        return decQueueBufLocked(s, b, false);
    }
    return 0;
}

static bool decMapSurface(DecBufSlot &b, const DecTarget &t, uint32_t bytes)
{
    if (t.offset > t.memory->getLength() || bytes > t.memory->getLength() - t.offset || t.memory->prepare() != kIOReturnSuccess)
        return false;
    bool mapped = true;
    for (uint32_t off = 0; off < bytes && mapped;) {
        IOByteCount length = 0;
        const uint64_t pa = static_cast<uint64_t>(t.memory->getPhysicalSegment(t.offset + off, &length, kIOMemoryMapperNone));
        mapped = pa && length >= 4096u;
        for (IOByteCount at = 0; mapped && at + 4096u <= length && off < bytes; at += 4096u, off += 4096u)
            mapped = smmuMapPage(b.place + off, pa + at);
    }
    smmuPublish(b.place, bytes);
    if (!mapped) {
        smmuUnmap(b.place, bytes);
        t.memory->complete();
        return false;
    }
    t.surface->retain();
    t.memory->retain();
    b.surface = t.surface;
    b.memory = t.memory;
    b.offset = t.offset;
    b.d.iova = b.place;
    return true;
}

/* Have the next picture decoded into the target, or into memory of ours that the caller copies (none given). Each picture takes one, in
 * the order given. Returns its index, -EINVAL for a target the engine cannot write, -EAGAIN before the first header and with none free. */
static int decArmLocked(uint32_t slot, const DecTarget *target)
{
    if (slot >= kMaxDecSessions || !gDecSess[slot] || !gDecSess[slot]->active) return -22;
    DecSession &s = *gDecSess[slot];
    if (s.stage == DecStage::Faulted) return s.errCode;
    if (!s.direct || !s.outputStarted) return -11;
    const uint32_t bytes = (s.sz1.raw_bytes + 4095u) & ~4095u;
    if (target && ((target->offset & 4095u) || target->bytes < bytes || target->stride[0] != s.sz1.stride ||
                   target->stride[1] != s.sz1.stride || target->uvOffset != s.sz1.uv_offset)) return -22;

    DecBufSlot *into = nullptr;
    for (uint32_t i = 0; i < s.rawCount; ++i) {
        DecBufSlot &b = s.raw[i];
        const bool same = target ? b.surface == target->surface && b.memory == target->memory && b.offset == target->offset
                                 : b.d.desc != nullptr;
        const bool busy = b.armed || b.queued || b.inConsumer || b.pendingRelease;
        if (same && busy && target) return -22;
        if (busy) continue;
        if (same) { into = &b; break; }
        const bool empty = !b.surface && !b.d.desc, taken = into && (into->surface || into->d.desc);
        if (!into || (taken && (empty || b.used < into->used))) into = &b;
    }
    if (!into) return -11;
    const bool have = target ? into->surface == target->surface && into->memory == target->memory && into->offset == target->offset
                             : into->d.desc != nullptr;
    if (!have) {
        into->dropSurface();
        into->d.release();
        if (target ? !decMapSurface(*into, *target, bytes) : !allocAndMapDma(into->d, into->place, bytes)) return -22;
    }
    into->used = ++s.armClock;
    into->armed = true;
    if (!s.draining && !s.pausedAfterDrain && !s.pscLastPaused && s.stage == DecStage::Streaming) {
        const int rc = decQueueBufLocked(s, *into, false);
        if (rc) {
            into->armed = false;
            return rc;
        }
    }
    return static_cast<int>(into->index);
}

static int decDrainLocked(uint32_t slot, bool keepAlive)
{
    if (slot >= kMaxDecSessions || !gDecSess[slot] || !gDecSess[slot]->active) return -22;
    DecSession &s = *gDecSess[slot];
    if (!s.outputStarted && s.stage == DecStage::WaitFirstPsc) {
        const uint64_t pscDl = nowUs() + 1000000ULL;
        while (nowUs() < pscDl && !s.outputStarted && s.stage != DecStage::Faulted) {
            decPumpOnceLocked(s, 25u);
        }
        if (s.stage == DecStage::Faulted) return s.errCode;
    }
    if (!s.outputStarted) return 0;
    if (s.pausedAfterDrain) {
        if (!keepAlive) s.pausedAfterDrain = false;
        return 0;
    }
    s.draining = true;
    s.drainAck = false;
    s.drainLast = false;
    s.stage = DecStage::Draining;
    int rc = decCmd(s.sid, X1E_HFI_CMD_DRAIN, X1E_HFI_PORT_BITSTREAM, 7u);
    if (rc != 0) return rc;

    const uint64_t dl = nowUs() + 3000000ULL;
    while (nowUs() < dl && s.stage != DecStage::Faulted && !(s.drainAck && s.drainLast)) {
        decPumpOnceLocked(s, 25u);
    }
    if (s.stage == DecStage::Faulted) return s.errCode;
    if (!(s.drainAck && s.drainLast)) {
        decSetFault(s, -110, "drain timeout");
        dumpHfiDiagLocked("dec-drain");
        return -110;
    }
    if (keepAlive) {
        s.pausedAfterDrain = true;
        s.draining = false;
    }
    return rc;
}

/* =========================================================================
 * D0 内核单帧自检（复用正式 DecSession 状态机，ctrl=20/21/22）
 * ========================================================================= */
static uint64_t decHashActiveNv12(const uint8_t *base, uint32_t w, uint32_t h, uint32_t stride, uint32_t uvOff)
{
    uint64_t hsh = 0xCBF29CE484222325ULL;
    for (uint32_t plane = 0; plane < 2u; ++plane) {
        const uint32_t rows = plane ? (h / 2u) : h;
        for (uint32_t y = 0; y < rows; ++y) {
            const uint8_t *row = base + (plane ? uvOff : 0u) + static_cast<size_t>(stride) * y;
            for (uint32_t x = 0; x < w; ++x) {
                hsh ^= row[x];
                hsh *= 0x100000001B3ULL;
            }
        }
    }
    return hsh;
}

static int runDecSelfTestLocked(bool hevc)
{
    const uint64_t t0 = nowUs();
    DecOpenCfg cfg{};
    cfg.codec       = hevc ? X1E_HFI_CODEC_DEC_HEVC : X1E_HFI_CODEC_DEC_AVC;
    cfg.activeW     = X1E_DEC_FIX_WIDTH;
    cfg.activeH     = X1E_DEC_FIX_HEIGHT;
    cfg.codedW      = X1E_DEC_FIX_WIDTH;
    cfg.codedH      = X1E_DEC_FIX_HEIGHT;
    cfg.bitDepth    = 8u;
    cfg.profile     = hevc ? 0u : 4u;
    cfg.level       = hevc ? 5u : 18u;
    cfg.tier        = 0u;
    cfg.colorInfo   = 0x14000003u;
    cfg.decodeOrder = false;

    uint32_t slot = 0;
    int rc = decOpenLocked(cfg, slot);
    if (rc != 0) {
        snprintf(gVpu.detail, sizeof(gVpu.detail), "dec%s OPEN FAIL rc=%d", hevc ? "HEVC" : "AVC", rc);
        IOLog("[x1e-vpu33] %s\n", gVpu.detail);
        return rc;
    }

    const uint8_t *au = hevc ? kX1EDecHevcAu : kX1EDecAvcAu;
    const uint32_t auLen = hevc ? static_cast<uint32_t>(sizeof(kX1EDecHevcAu))
                                : static_cast<uint32_t>(sizeof(kX1EDecAvcAu));
    const uint64_t golden = hevc ? X1E_DEC_FIX_HEVC_FNV : X1E_DEC_FIX_AVC_FNV;
    const uint64_t tok = 0x123456789ABCDEF0ULL;

    rc = decSubmitAuLocked(slot, au, auLen, tok);
    if (rc == 0) rc = decDrainLocked(slot, false);

    DecFrameEvent ev{};
    int pr = (rc == 0) ? decPollEventLocked(slot, ev, 500u) : 0;
    uint64_t fnv = 0;
    bool match = false;
    DecSession &s = *gDecSess[slot];
    if (pr == 1 && !ev.dropped && ev.token == tok && ev.rawIdx < s.rawCount) {
        DecBufSlot &rb = s.raw[ev.rawIdx];
        cacheInvRange(rb.d.va, rb.d.bytes);
        fnv = decHashActiveNv12(rb.d.va, ev.width, ev.height, ev.stride, ev.uvOffset);
        match = (fnv == golden);
        decFinishRawLocked(slot, ev.rawIdx);
    }

    const uint32_t pscRet = s.psc.returned, pscRes = s.psc.res, pscN = s.psc.n;
    const uint32_t ebd = s.ebdCount, fbd = s.fbdCount, rel = s.releases;
    const bool ack = s.drainAck, last = s.drainLast;
    decCloseLocked(slot);
    const bool closed = !s.quarantined;
    const uint32_t us = static_cast<uint32_t>(nowUs() - t0);

    if (match && closed && ack && last) gVpu.decSelfTestOk = 1u;
    snprintf(gVpu.detail, sizeof(gVpu.detail),
             "dec%s %s res=%#x N=%u ebd=%u fbd=%u fnv=%s(%#llx) ack=%u last=%u rel=%u cls=%u %uus",
             hevc ? "HEVC" : "AVC", (rc == 0 && match && closed) ? "PASS" : "FAIL",
             pscRes, pscN, ebd, fbd, match ? "match" : "MISMATCH",
             (unsigned long long)fnv, ack ? 1u : 0u, last ? 1u : 0u, rel, closed ? 1u : 0u, us);
    IOLog("[x1e-vpu33] %s ret=%#x want=%#llx pr=%d rc=%d\n",
          gVpu.detail, pscRet, (unsigned long long)golden, pr, rc);
    return (rc == 0 && match && closed) ? 0 : (rc ? rc : -5);
}

/* =========================================================================
 * 对 X1EVideoParavirt 暴露的解码 IPC 包装接口
 * ========================================================================= */
static inline int apiDecOpen(const DecOpenCfg &cfg, uint32_t &outSlot)
{
    initLock();
    lockEngine();
    int rc = decOpenLocked(cfg, outSlot);
    noteIdleLocked();
    IOLockUnlock(gVpu.lock);
    return rc;
}

/* 与本次提交/轮询一起取样，避免解锁后另一会话重开清掉故障。 */
static inline bool decSystemErrorLocked(int rc)
{
    const uint32_t code = gVpu.sysErrCode;
    return rc == -5 && code >= X1E_HFI_SYSTEM_ERR_BEGIN && code <= X1E_HFI_SYSTEM_ERR_END;
}

static inline int apiDecSubmitAu(uint32_t slot, const uint8_t *au, uint32_t len, uint64_t token,
                                 bool &systemError)
{
    initLock();
    lockEngine();
    int rc = decSubmitAuLocked(slot, au, len, token);
    systemError = decSystemErrorLocked(rc);
    IOLockUnlock(gVpu.lock);
    return rc;
}

static inline int apiDecPoll(uint32_t slot, DecFrameEvent &out, uint32_t timeoutMs, bool &systemError)
{
    initLock();
    lockEngine();
    // The lock is open while it waits, and the processor may rest: a 4K picture takes about 4 ms.
    const uint64_t deadline = nowUs() + uint64_t(timeoutMs) * 1000ULL;
    int rc;
    while (!(rc = decPollEventLocked(slot, out, 0u))) {
        const uint64_t now = nowUs();
        if (now >= deadline) break;
        uint64_t until = 0;
        clock_interval_to_deadline(messageIrqLocked() ? uint32_t(deadline - now) : 200u, kMicrosecondScale, &until);
        waitMessageLocked(until);
    }
    systemError = decSystemErrorLocked(rc);
    IOLockUnlock(gVpu.lock);
    return rc;
}

template <typename CopyFn>
static inline int apiDecConsumeRaw(uint32_t slot, uint32_t rawIdx, CopyFn copyFn)
{
    initLock();
    lockEngine();
    int rc = -22;
    if (slot < kMaxDecSessions && gDecSess[slot] && gDecSess[slot]->active &&
        rawIdx < gDecSess[slot]->rawCount && gDecSess[slot]->raw[rawIdx].inConsumer) {
        DecSession &s = *gDecSess[slot];
        DecBufSlot &rb = s.raw[rawIdx];
        // The engine's writes snoop the caches (dma-coherent, and mapped so): nothing to invalidate before the read.
        rc = !rb.d.va ? -22 : copyFn(rb.d.va, s.activeW, s.activeH, s.cropX, s.cropY, s.sz1.stride, s.sz1.uv_offset, s.cfg.bitDepth);
        (void)decFinishRawLocked(slot, rawIdx);
    }
    IOLockUnlock(gVpu.lock);
    return rc;
}

/* Whether to arm: 0 not a direct session, or not yet one. */
static inline bool apiDecWantsTargets(uint32_t slot)
{
    lockEngine();
    const DecSession *s = slot < kMaxDecSessions ? gDecSess[slot] : nullptr;
    const bool wants = s && s->active && s->direct && s->outputStarted;
    IOLockUnlock(gVpu.lock);
    return wants;
}

static inline int apiDecArm(uint32_t slot, const DecTarget *target)
{
    initLock();
    lockEngine();
    const int rc = decArmLocked(slot, target);
    IOLockUnlock(gVpu.lock);
    return rc;
}

/* The caller is done with a picture. */
static inline int apiDecFinishRaw(uint32_t slot, uint32_t rawIdx)
{
    initLock();
    lockEngine();
    int rc = -22;
    if (slot < kMaxDecSessions && gDecSess[slot] && gDecSess[slot]->active &&
        rawIdx < gDecSess[slot]->rawCount && gDecSess[slot]->raw[rawIdx].inConsumer) {
        rc = 0;
        (void)decFinishRawLocked(slot, rawIdx);
    }
    IOLockUnlock(gVpu.lock);
    return rc;
}

static inline int apiDecDrain(uint32_t slot, bool keepAlive)
{
    initLock();
    lockEngine();
    int rc = decDrainLocked(slot, keepAlive);
    IOLockUnlock(gVpu.lock);
    return rc;
}

static inline void apiDecClose(uint32_t slot)
{
    initLock();
    lockEngine();
    decCloseLocked(slot);
    noteIdleLocked();
    IOLockUnlock(gVpu.lock);
}

} /* namespace x1e_vpu33 */
