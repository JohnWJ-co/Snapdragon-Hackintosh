/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1ESensors.h: Clean-room Qualcomm QMI_SNS_CLIENT_SVC (service 0x190) client
 * over X1EQrtrProbe (IPCRTR GLINK).
 *
 * Protocol specification (public Qualcomm SEE / QMI_SNS_CLIENT_SVC v01 + Protobuf):
 *   - QMI header: type(1), txn(2), msg_id(2), len(2)
 *   - QMI_SNS_CLIENT_REQ_V01 = 0x0020 (TLV 0x01: u16 count + Protobuf payload)
 *   - QMI_SNS_CLIENT_RESP_V01 = 0x0020 (TLV 0x02 result, 0x10 client_id, 0x11 err)
 *   - QMI_SNS_CLIENT_REPORT_IND_V01 = 0x0021 / 0x0022 (TLV 0x02: u16 count + Protobuf event)
 *   - SUID Lookup sensor well-known SUID: {0xabababababababab, 0xabababababababab}, msg_id=512
 *   - On-change sensor config: msg_id=514; sensor data event: msg_id=1025
 *
 * Verified live against Yoga Slim 7x (X1E80100) ADSP QMI_SNS_CLIENT_SVC (node 5).
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#include <string.h>
#else
#include <stdio.h>
#include <string.h>
#endif

#include "X1EQrtrProbe.h"

namespace x1e_sns {

static constexpr uint32_t kLocalPort       = 19u;
static constexpr uint16_t kQmiClientReq    = 0x0020u;
static constexpr uint16_t kQmiReportInd1   = 0x0021u;
static constexpr uint16_t kQmiReportInd2   = 0x0022u;
static constexpr uint32_t kMsgAttrReq      = 1u;
static constexpr uint32_t kMsgDisableReq   = 10u;
static constexpr uint32_t kMsgAttrEvent    = 128u;
static constexpr uint32_t kMsgSuidReq      = 512u;
static constexpr uint32_t kMsgStreamCfg    = 513u;
static constexpr uint32_t kMsgOnChangeCfg  = 514u;
static constexpr uint32_t kMsgSuidEvent    = 768u;
static constexpr uint32_t kMsgSensorEvent  = 1025u;
static constexpr uint64_t kSuidLookupWord  = 0xABABABABABABABABULL;

struct Suid {
    uint64_t lo;
    uint64_t hi;
};

static constexpr uint32_t kMaxProbes = 24u; // one every 5 s: the sensors register some time after the listener is up

struct State {
    uint8_t  active;
    uint8_t  reporting; // a light sensor stream is configured on the ADSP
    uint32_t probes;
    uint32_t pauses;
    uint16_t nextTxn;
    uint32_t reqSent;
    uint32_t respOk;
    uint32_t respErr;
    uint32_t indRx;
    uint32_t suidEvents;
    uint32_t alsFound;
    uint32_t colorFound;
    uint32_t rgbFound;
    uint32_t proxFound;
    uint32_t regFound;
    uint32_t suidSelfFound;
    Suid     alsSuid;
    Suid     colorSuid;
    Suid     rgbSuid;
    uint32_t alsEvents;
    uint32_t attrEvents;
    uint32_t lastNData;
    uint32_t lastCentis[6];
    int32_t  lastLuxMilli;
    char     colorName[48];
    char     colorVendor[32];
    void (*onAlsSample)(void *ctx, uint32_t luxCentis, uint16_t cctKelvin,
                        uint16_t chromX10k, uint16_t chromY10k);
    void    *alsCtx;
    char     seenTypes[240];
};

// Pure-integer IEEE-754 float32 -> scaled integer converter (safe under -mgeneral-regs-only).
static inline uint32_t f32BitsToScaled(uint32_t bits, uint64_t scale, uint32_t maxVal)
{
    if (bits & 0x80000000u) return 0u; // negative
    const uint32_t expField = (bits >> 23) & 0xFFu;
    const uint32_t frac = bits & 0x7FFFFFu;
    if (expField == 0u || expField == 0xFFu) return 0u;
    const int32_t exp = static_cast<int32_t>(expField) - 127;
    if (exp < -16) return 0u;
    if (exp > 20) return maxVal;
    const uint64_t mant = (1ULL << 23) | frac;
    const uint64_t scaled = mant * scale;
    const int32_t shift = 23 - exp;
    uint64_t val = (shift >= 0) ? (scaled >> shift) : (scaled << (-shift));
    if (val > maxVal) val = maxVal;
    return static_cast<uint32_t>(val);
}

static inline uint32_t f32BitsToCentis(uint32_t bits)
{
    return f32BitsToScaled(bits, 100ULL, 10000000u);
}

static inline uint32_t pbPutVarint(uint8_t *out, uint32_t pos, uint32_t cap, uint64_t v)
{
    while (pos < cap) {
        uint8_t b = static_cast<uint8_t>(v & 0x7Fu);
        v >>= 7;
        if (v) {
            out[pos++] = static_cast<uint8_t>(b | 0x80u);
        } else {
            out[pos++] = b;
            return pos;
        }
    }
    return 0u;
}

static inline uint32_t pbPutBytes(uint8_t *out, uint32_t pos, uint32_t cap, uint32_t field,
                                  const void *data, uint32_t len)
{
    pos = pbPutVarint(out, pos, cap, (static_cast<uint64_t>(field) << 3) | 2u);
    if (!pos) return 0u;
    pos = pbPutVarint(out, pos, cap, len);
    if (!pos || pos + len > cap) return 0u;
    if (len) memcpy(out + pos, data, len);
    return pos + len;
}

static inline uint32_t pbPutFixed64(uint8_t *out, uint32_t pos, uint32_t cap, uint32_t field, uint64_t v)
{
    pos = pbPutVarint(out, pos, cap, (static_cast<uint64_t>(field) << 3) | 1u);
    if (!pos || pos + 8u > cap) return 0u;
    for (unsigned i = 0; i < 8u; ++i) out[pos++] = static_cast<uint8_t>(v >> (8u * i));
    return pos;
}

static inline uint32_t pbPutFixed32(uint8_t *out, uint32_t pos, uint32_t cap, uint32_t field, uint32_t v)
{
    pos = pbPutVarint(out, pos, cap, (static_cast<uint64_t>(field) << 3) | 5u);
    if (!pos || pos + 4u > cap) return 0u;
    for (unsigned i = 0; i < 4u; ++i) out[pos++] = static_cast<uint8_t>(v >> (8u * i));
    return pos;
}

static inline uint32_t buildClientReqPb(uint8_t *out, uint32_t cap, Suid suid, uint32_t msgId,
                                        const uint8_t *inner, uint32_t innerLen)
{
    uint8_t suidBuf[24];
    uint32_t sp = 0;
    sp = pbPutFixed64(suidBuf, sp, sizeof(suidBuf), 1u, suid.lo);
    sp = pbPutFixed64(suidBuf, sp, sizeof(suidBuf), 2u, suid.hi);
    if (!sp) return 0u;

    uint8_t suspBuf[8] = { 0x08u, 0x01u, 0x10u, 0x00u }; // client_proc=APSS(1), delivery=WAKEUP(0)
    uint8_t reqBuf[128];
    uint32_t rp = 0;
    if (inner && innerLen > 0u) {
        rp = pbPutBytes(reqBuf, 0u, sizeof(reqBuf), 2u, inner, innerLen);
        if (!rp) return 0u;
    }

    uint32_t p = 0;
    p = pbPutBytes(out, p, cap, 1u, suidBuf, sp);
    if (!p) return 0u;
    p = pbPutFixed32(out, p, cap, 2u, msgId);
    if (!p) return 0u;
    p = pbPutBytes(out, p, cap, 3u, suspBuf, 4u);
    if (!p) return 0u;
    p = pbPutBytes(out, p, cap, 4u, reqBuf, rp);
    return p;
}

static inline int sendSnsPb(x1e_qrtr::State *qrtr, State *s, const uint8_t *pb, uint32_t pbLen)
{
    if (!qrtr || !s || !pb || pbLen == 0u || pbLen > 400u) return -1;
    const int idx = x1e_qrtr::findRemote(qrtr, x1e_qrtr::kSvcQmiSnsClient);
    if (idx < 0) return -2;
    const x1e_qrtr::RemoteService &svc = qrtr->remote[idx];

    uint8_t qmi[512];
    const uint16_t txn = ++s->nextTxn;
    const uint16_t tlvLen = static_cast<uint16_t>(2u + pbLen);
    const uint16_t msgLen = static_cast<uint16_t>(3u + tlvLen);
    qmi[0] = QCOM_QMI_REQUEST;
    qmi[1] = static_cast<uint8_t>(txn & 0xFFu);
    qmi[2] = static_cast<uint8_t>(txn >> 8);
    qmi[3] = static_cast<uint8_t>(kQmiClientReq & 0xFFu);
    qmi[4] = static_cast<uint8_t>(kQmiClientReq >> 8);
    qmi[5] = static_cast<uint8_t>(msgLen & 0xFFu);
    qmi[6] = static_cast<uint8_t>(msgLen >> 8);
    qmi[7] = 0x01u; // TLV 0x01: payload
    qmi[8] = static_cast<uint8_t>(tlvLen & 0xFFu);
    qmi[9] = static_cast<uint8_t>(tlvLen >> 8);
    qmi[10] = static_cast<uint8_t>(pbLen & 0xFFu);
    qmi[11] = static_cast<uint8_t>(pbLen >> 8);
    memcpy(qmi + 12u, pb, pbLen);

    if (x1e_qrtr::sendData(qrtr, kLocalPort, svc.node, svc.port, qmi, 12u + pbLen) == 0) {
        s->reqSent++;
        return 0;
    }
    return -3;
}

static inline int sendSuidLookup(x1e_qrtr::State *qrtr, State *s, const char *dtype)
{
    if (!dtype || !dtype[0]) return -1;
    const uint32_t slen = static_cast<uint32_t>(strlen(dtype));
    if (slen > 48u) return -1;
    uint8_t inner[64];
    uint32_t ip = pbPutBytes(inner, 0u, sizeof(inner), 1u, dtype, slen);
    if (!ip || ip + 2u > sizeof(inner)) return -1;
    inner[ip++] = 0x10u; // field 2: register_updates = false
    inner[ip++] = 0x00u;

    uint8_t pb[256];
    const uint32_t pbLen = buildClientReqPb(pb, sizeof(pb), { kSuidLookupWord, kSuidLookupWord },
                                            kMsgSuidReq, inner, ip);
    if (!pbLen) return -1;
    return sendSnsPb(qrtr, s, pb, pbLen);
}

static inline bool pbReadVarint(const uint8_t *buf, uint32_t len, uint32_t *pos, uint64_t *out)
{
    uint64_t v = 0;
    unsigned shift = 0;
    while (*pos < len && shift < 64u) {
        uint8_t b = buf[(*pos)++];
        v |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0u) {
            *out = v;
            return true;
        }
        shift += 7u;
    }
    return false;
}

static inline bool pbSkip(const uint8_t *buf, uint32_t len, uint32_t *pos, uint32_t wt)
{
    uint64_t v = 0;
    if (wt == 0u) return pbReadVarint(buf, len, pos, &v);
    if (wt == 1u) { if (*pos + 8u > len) return false; *pos += 8u; return true; }
    if (wt == 5u) { if (*pos + 4u > len) return false; *pos += 4u; return true; }
    if (wt == 2u) {
        if (!pbReadVarint(buf, len, pos, &v) || v > len - *pos) return false;
        *pos += static_cast<uint32_t>(v);
        return true;
    }
    return false;
}

static inline uint64_t rdLe64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8u; ++i) v |= static_cast<uint64_t>(p[i]) << (8u * i);
    return v;
}

static inline uint32_t rdLe32(const uint8_t *p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

static inline void noteSeenType(State *s, const char *name, uint32_t count)
{
    size_t cur = strlen(s->seenTypes);
    if (cur + 24u >= sizeof(s->seenTypes)) return;
    snprintf(s->seenTypes + cur, sizeof(s->seenTypes) - cur, "%s%s:%u", cur ? "," : "", name, count);
}

static inline int sendConfig(x1e_qrtr::State *qrtr, State *s, Suid suid, uint32_t msgId,
                             const uint8_t *inner, uint32_t innerLen)
{
    uint8_t pb[128];
    const uint32_t len = buildClientReqPb(pb, sizeof(pb), suid, msgId, inner, innerLen);
    return len ? sendSnsPb(qrtr, s, pb, len) : -1;
}

static inline int configureAls(x1e_qrtr::State *qrtr, State *s)
{
    return sendConfig(qrtr, s, s->alsSuid, kMsgOnChangeCfg, nullptr, 0u);
}

static inline int configureColor(x1e_qrtr::State *qrtr, State *s)
{
    // ON_CHANGE_CFG(514), and STREAM_CFG(513) at 2.0 Hz (0x40000000) in case the sensor is streaming-type
    const int rc = sendConfig(qrtr, s, s->colorSuid, kMsgOnChangeCfg, nullptr, 0u);
    uint8_t rate[8];
    const uint32_t rp = pbPutFixed32(rate, 0u, sizeof(rate), 1u, 0x40000000u); // 2.0f
    return rc ? rc : sendConfig(qrtr, s, s->colorSuid, kMsgStreamCfg, rate, rp);
}

// Stops the light sensor while nobody looks at the display, and starts it again. Call it periodically with the state that is
// wanted: a request that could not be sent is repeated by the next call. The ADSP reports the current value on a new subscription.
static inline void setReporting(x1e_qrtr::State *qrtr, State *s, bool want)
{
    if (!s || !s->active || (!s->alsFound && !s->colorFound) || want == (s->reporting != 0u)) return;
    int rc = 0;
    if (s->alsFound) rc |= want ? configureAls(qrtr, s) : sendConfig(qrtr, s, s->alsSuid, kMsgDisableReq, nullptr, 0u);
    if (s->colorFound) rc |= want ? configureColor(qrtr, s) : sendConfig(qrtr, s, s->colorSuid, kMsgDisableReq, nullptr, 0u);
    if (rc) return;
    s->reporting = want ? 1u : 0u;
    if (!want) s->pauses++;
}

static inline bool lightSensorFound(const State *s) { return s->alsFound || s->colorFound; }

// The GLINK link was rebuilt: the ADSP has forgotten this client. Keeps the sample callback.
static inline void forgetSession(State *s)
{
    s->active = 0u;
    s->reporting = 0u;
    s->probes = 0u;
    s->alsFound = 0u;
    s->colorFound = 0u;
}

static inline void decodeSuidEvent(x1e_qrtr::State *qrtr, State *s, const uint8_t *pb, uint32_t len)
{
    char dtype[40] = {};
    uint32_t suidCnt = 0;
    Suid firstSuid = { 0, 0 };
    uint32_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pbReadVarint(pb, len, &pos, &tag)) break;
        const uint32_t field = static_cast<uint32_t>(tag >> 3);
        const uint32_t wt = static_cast<uint32_t>(tag & 7u);
        if (field == 1u && wt == 2u) {
            uint64_t sl = 0;
            if (!pbReadVarint(pb, len, &pos, &sl) || sl > len - pos) break;
            size_t c = (sl < sizeof(dtype) - 1u) ? static_cast<size_t>(sl) : sizeof(dtype) - 1u;
            memcpy(dtype, pb + pos, c);
            dtype[c] = '\0';
            pos += static_cast<uint32_t>(sl);
        } else if (field == 2u && wt == 2u) {
            uint64_t bl = 0;
            if (!pbReadVarint(pb, len, &pos, &bl) || bl > len - pos) break;
            if (suidCnt == 0u && bl >= 18u) {
                uint32_t sp = 0;
                const uint8_t *sb = pb + pos;
                while (sp < bl) {
                    uint64_t st = 0;
                    if (!pbReadVarint(sb, static_cast<uint32_t>(bl), &sp, &st)) break;
                    uint32_t sf = static_cast<uint32_t>(st >> 3), sw = static_cast<uint32_t>(st & 7u);
                    if (sf == 1u && sw == 1u && sp + 8u <= bl) { firstSuid.lo = rdLe64(sb + sp); sp += 8u; }
                    else if (sf == 2u && sw == 1u && sp + 8u <= bl) { firstSuid.hi = rdLe64(sb + sp); sp += 8u; }
                    else if (!pbSkip(sb, static_cast<uint32_t>(bl), &sp, sw)) break;
                }
            }
            suidCnt++;
            pos += static_cast<uint32_t>(bl);
        } else {
            if (!pbSkip(pb, len, &pos, wt)) break;
        }
    }
    if (!dtype[0]) return;
    s->suidEvents++;
    noteSeenType(s, dtype, suidCnt);
    if (!strcmp(dtype, "suid") && suidCnt) s->suidSelfFound = suidCnt;
    if (!strcmp(dtype, "ambient_light") && suidCnt) {
        s->alsFound = suidCnt;
        s->alsSuid = firstSuid;
        if (configureAls(qrtr, s) == 0) s->reporting = 1u;
    }
    if (!strcmp(dtype, "color") && suidCnt) {
        s->colorFound = suidCnt;
        s->colorSuid = firstSuid;
        uint8_t pb[128];
        // 1. Query attributes (NAME / VENDOR)
        uint32_t alen = buildClientReqPb(pb, sizeof(pb), firstSuid, kMsgAttrReq, nullptr, 0u);
        if (alen) (void)sendSnsPb(qrtr, s, pb, alen);
        // 2. Subscribe
        if (configureColor(qrtr, s) == 0) s->reporting = 1u;
    }
    if (!strcmp(dtype, "rgb") && suidCnt) { s->rgbFound = suidCnt; s->rgbSuid = firstSuid; }
    if (!strcmp(dtype, "proximity") && suidCnt) s->proxFound = suidCnt;
    if (!strcmp(dtype, "registry") && suidCnt) s->regFound = suidCnt;
}

static inline void decodeAttrEvent(State *s, const uint8_t *pb, uint32_t len)
{
    s->attrEvents++;
    // sns_std_attr_event: repeated field 1 (sns_std_attr: field 1=attr_id varint, field 2=value msg -> field 1 values -> field 1 str)
    uint32_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pbReadVarint(pb, len, &pos, &tag)) break;
        const uint32_t f = static_cast<uint32_t>(tag >> 3), wt = static_cast<uint32_t>(tag & 7u);
        if (f == 1u && wt == 2u) {
            uint64_t alen = 0;
            if (!pbReadVarint(pb, len, &pos, &alen) || alen > len - pos) break;
            const uint8_t *ab = pb + pos;
            uint32_t ap = 0;
            uint64_t attrId = 999u;
            const uint8_t *valMsg = nullptr;
            uint32_t valLen = 0;
            while (ap < alen) {
                uint64_t at = 0;
                if (!pbReadVarint(ab, static_cast<uint32_t>(alen), &ap, &at)) break;
                uint32_t af = static_cast<uint32_t>(at >> 3), aw = static_cast<uint32_t>(at & 7u);
                if (af == 1u && aw == 0u) { (void)pbReadVarint(ab, static_cast<uint32_t>(alen), &ap, &attrId); }
                else if (af == 2u && aw == 2u) {
                    uint64_t vl = 0;
                    if (!pbReadVarint(ab, static_cast<uint32_t>(alen), &ap, &vl) || vl > alen - ap) break;
                    valMsg = ab + ap; valLen = static_cast<uint32_t>(vl); ap += valLen;
                } else if (!pbSkip(ab, static_cast<uint32_t>(alen), &ap, aw)) break;
            }
            if ((attrId == 0u || attrId == 1u) && valMsg && valLen > 0u) {
                // valMsg = sns_std_attr_value: field 1 = repeated data (sns_std_attr_value_data: field 2 = str)
                uint32_t vp = 0;
                while (vp < valLen) {
                    uint64_t vt = 0;
                    if (!pbReadVarint(valMsg, valLen, &vp, &vt)) break;
                    uint32_t vf = static_cast<uint32_t>(vt >> 3), vw = static_cast<uint32_t>(vt & 7u);
                    if (vf == 1u && vw == 2u) {
                        uint64_t dl = 0;
                        if (!pbReadVarint(valMsg, valLen, &vp, &dl) || dl > valLen - vp) break;
                        const uint8_t *db = valMsg + vp;
                        uint32_t dp = 0;
                        while (dp < dl) {
                            uint64_t dt = 0;
                            if (!pbReadVarint(db, static_cast<uint32_t>(dl), &dp, &dt)) break;
                            uint32_t df = static_cast<uint32_t>(dt >> 3), dw = static_cast<uint32_t>(dt & 7u);
                            if (df == 2u && dw == 2u) {
                                uint64_t sl = 0;
                                if (!pbReadVarint(db, static_cast<uint32_t>(dl), &dp, &sl) || sl > dl - dp) break;
                                char *dst = (attrId == 0u) ? s->colorName : s->colorVendor;
                                size_t cap = (attrId == 0u) ? sizeof(s->colorName) : sizeof(s->colorVendor);
                                size_t c = (sl < cap - 1u) ? static_cast<size_t>(sl) : cap - 1u;
                                memcpy(dst, db + dp, c);
                                dst[c] = '\0';
                                dp += static_cast<uint32_t>(sl);
                            } else if (!pbSkip(db, static_cast<uint32_t>(dl), &dp, dw)) break;
                        }
                        vp += static_cast<uint32_t>(dl);
                    } else if (!pbSkip(valMsg, valLen, &vp, vw)) break;
                }
            }
            pos += static_cast<uint32_t>(alen);
        } else if (!pbSkip(pb, len, &pos, wt)) break;
    }
}

static inline void onQrtrData(x1e_qrtr::State *qrtr, State *s, uint32_t dstPort,
                              const uint8_t *payload, uint32_t payloadLen)
{
    if (!s || dstPort != kLocalPort) return;
    QcomQmiMessage qm{};
    if (qcom_qmi_parse(payload, payloadLen, &qm) != 0) return;

    if (qm.type == QCOM_QMI_RESPONSE && qm.message == kQmiClientReq) {
        uint32_t rsz = 0;
        const uint8_t *rtlv = qcom_qmi_tlv(&qm, 0x02u, &rsz);
        if (rtlv && rsz >= 4u && rtlv[0] == 0u && rtlv[1] == 0u) s->respOk++;
        else s->respErr++;
        return;
    }
    if (qm.type == QCOM_QMI_INDICATION && (qm.message == kQmiReportInd1 || qm.message == kQmiReportInd2)) {
        s->indRx++;
        uint32_t psz = 0;
        const uint8_t *ptlv = qcom_qmi_tlv(&qm, 0x02u, &psz);
        if (!ptlv || psz < 2u) return;
        const uint16_t pbLen = static_cast<uint16_t>(ptlv[0] | (static_cast<uint16_t>(ptlv[1]) << 8));
        if (static_cast<uint32_t>(pbLen) + 2u > psz) return;
        const uint8_t *pb = ptlv + 2u;
        // Parse sns_client_event_msg: field 1=suid, field 2=events (repeated)
        uint32_t pos = 0;
        while (pos < pbLen) {
            uint64_t tag = 0;
            if (!pbReadVarint(pb, pbLen, &pos, &tag)) break;
            const uint32_t field = static_cast<uint32_t>(tag >> 3);
            const uint32_t wt = static_cast<uint32_t>(tag & 7u);
            if (field == 2u && wt == 2u) {
                uint64_t elen = 0;
                if (!pbReadVarint(pb, pbLen, &pos, &elen) || elen > pbLen - pos) break;
                const uint8_t *ev = pb + pos;
                uint32_t ep = 0, msgId = 0;
                const uint8_t *epl = nullptr;
                uint32_t eplLen = 0;
                while (ep < elen) {
                    uint64_t et = 0;
                    if (!pbReadVarint(ev, static_cast<uint32_t>(elen), &ep, &et)) break;
                    uint32_t ef = static_cast<uint32_t>(et >> 3), ew = static_cast<uint32_t>(et & 7u);
                    if (ef == 1u && ew == 5u && ep + 4u <= elen) { msgId = rdLe32(ev + ep); ep += 4u; }
                    else if (ef == 3u && ew == 2u) {
                        uint64_t pl = 0;
                        if (!pbReadVarint(ev, static_cast<uint32_t>(elen), &ep, &pl) || pl > elen - ep) break;
                        epl = ev + ep;
                        eplLen = static_cast<uint32_t>(pl);
                        ep += eplLen;
                    } else if (!pbSkip(ev, static_cast<uint32_t>(elen), &ep, ew)) break;
                }
                if (msgId == kMsgSuidEvent && epl) {
                    decodeSuidEvent(qrtr, s, epl, eplLen);
                } else if (msgId == kMsgAttrEvent && epl) {
                    decodeAttrEvent(s, epl, eplLen);
                } else if (msgId == kMsgSensorEvent && epl) {
                    s->alsEvents++;
                    // sns_std_sensor_event: field 1 = packed or unpacked repeated float32 data
                    uint32_t sp = 0;
                    uint32_t dataBits[6] = {};
                    uint32_t nData = 0;
                    while (sp < eplLen && nData < 6u) {
                        uint64_t st = 0;
                        if (!pbReadVarint(epl, eplLen, &sp, &st)) break;
                        uint32_t sf = static_cast<uint32_t>(st >> 3), sw = static_cast<uint32_t>(st & 7u);
                        if (sf == 1u && sw == 5u && sp + 4u <= eplLen) {
                            dataBits[nData++] = rdLe32(epl + sp);
                            sp += 4u;
                        } else if (sf == 1u && sw == 2u) {
                            uint64_t plen = 0;
                            if (!pbReadVarint(epl, eplLen, &sp, &plen) || plen > eplLen - sp) break;
                            uint32_t endP = sp + static_cast<uint32_t>(plen);
                            while (sp + 4u <= endP && nData < 6u) {
                                dataBits[nData++] = rdLe32(epl + sp);
                                sp += 4u;
                            }
                            sp = endP;
                        } else if (!pbSkip(epl, eplLen, &sp, sw)) break;
                    }
                    s->lastNData = nData;
                    for (uint32_t i = 0; i < nData && i < 6u; ++i)
                        s->lastCentis[i] = f32BitsToCentis(dataBits[i]);
                    if (nData >= 1u) {
                        const uint32_t luxC = s->lastCentis[0];
                        uint16_t cctK = 6500u;
                        if (nData >= 2u) {
                            uint32_t c1 = s->lastCentis[1] / 100u;
                            if (c1 >= 1500u && c1 <= 25000u) cctK = static_cast<uint16_t>(c1);
                        }
                        uint16_t cx = 3127u, cy = 3290u;
                        if (nData >= 4u) {
                            uint32_t x10k = f32BitsToScaled(dataBits[2], 10000ULL, 10000u);
                            uint32_t y10k = f32BitsToScaled(dataBits[3], 10000ULL, 10000u);
                            if (x10k >= 1000u && x10k <= 8000u && y10k >= 1000u && y10k <= 8000u) {
                                cx = static_cast<uint16_t>(x10k);
                                cy = static_cast<uint16_t>(y10k);
                            }
                        }
                        s->lastLuxMilli = static_cast<int32_t>(luxC * 10u);
                        if (s->onAlsSample)
                            s->onAlsSample(s->alsCtx, luxC, cctK, cx, cy);
                    }
                }
                pos += static_cast<uint32_t>(elen);
            } else {
                if (!pbSkip(pb, pbLen, &pos, wt)) break;
            }
        }
    }
}

static inline int runProbe(x1e_qrtr::State *qrtr, State *s)
{
    if (!qrtr || !s) return -1;
    if (x1e_qrtr::findRemote(qrtr, x1e_qrtr::kSvcQmiSnsClient) < 0)
        return -2; // QMI_SNS (0x190) not online yet
    s->active = 1u;
    s->probes++;
    s->seenTypes[0] = '\0';
    static const char *const kQueries[] = { "registry", "ambient_light", "color", "rgb", "proximity", "accel", "hall", "suid" };
    int sent = 0;
    for (unsigned i = 0; i < sizeof(kQueries) / sizeof(kQueries[0]); ++i) {
        if (sendSuidLookup(qrtr, s, kQueries[i]) == 0)
            sent++;
    }
    return sent > 0 ? 0 : -3;
}

static inline size_t formatStatus(const State *s, char *buf, size_t cap)
{
    if (!buf || cap == 0u) return 0u;
    int n = snprintf(
        buf, cap,
        "act=%u rep=%u probes=%u pauses=%u req=%u respOk=%u respErr=%u ind=%u suidEv=%u attrEv=%u self=%u als=%u color=%u rgb=%u prox=%u reg=%u "
        "alsEv=%u n=%u v=[%u.%02u,%u.%02u,%u.%02u,%u.%02u] cname=\"%s\" cvend=\"%s\" seen=[%s]",
        s ? (unsigned)s->active : 0u,
        s ? (unsigned)s->reporting : 0u,
        s ? s->probes : 0u,
        s ? s->pauses : 0u,
        s ? s->reqSent : 0u,
        s ? s->respOk : 0u,
        s ? s->respErr : 0u,
        s ? s->indRx : 0u,
        s ? s->suidEvents : 0u,
        s ? s->attrEvents : 0u,
        s ? s->suidSelfFound : 0u,
        s ? s->alsFound : 0u,
        s ? s->colorFound : 0u,
        s ? s->rgbFound : 0u,
        s ? s->proxFound : 0u,
        s ? s->regFound : 0u,
        s ? s->alsEvents : 0u,
        s ? s->lastNData : 0u,
        s ? s->lastCentis[0] / 100u : 0u, s ? s->lastCentis[0] % 100u : 0u,
        s ? s->lastCentis[1] / 100u : 0u, s ? s->lastCentis[1] % 100u : 0u,
        s ? s->lastCentis[2] / 100u : 0u, s ? s->lastCentis[2] % 100u : 0u,
        s ? s->lastCentis[3] / 100u : 0u, s ? s->lastCentis[3] % 100u : 0u,
        (s && s->colorName[0]) ? s->colorName : "",
        (s && s->colorVendor[0]) ? s->colorVendor : "",
        (s && s->seenTypes[0]) ? s->seenTypes : "");
    if (n < 0) { buf[0] = '\0'; return 0u; }
    return static_cast<size_t>(n) >= cap ? cap - 1u : static_cast<size_t>(n);
}

} // namespace x1e_sns
