/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1EVtDecoder.h — Userspace VideoToolbox paravirtualization decoder protocol stack
 * for Snapdragon X Elite (Yoga Slim 7x) running bare-metal macOS 27.3.
 *
 * Implements decs / dcap / +dec / -dec / dsta / dcan / dfrm / Dpba / Dbuf / Demt /
 * dfin / dinv / dsup / dcop / dset / dmul bridged to X1EVpu33Decoder hardware slots.
 *
 * Bitstream validation (EBSP, SPS/PPS/VPS, avcC/hvcC) and vtpv contract semantics
 * are adapted from UniXNU / PianoVideo
 *   (Copyright (c) 2026 Leo Zhang, SPDX-License-Identifier: BSD-2-Clause-Patent)
 * per explicit user authorization.
 */
#pragma once
/* 标准 C++/Foundation/ABI 头文件由 x1e_vt_encoderd.mm 在命名空间外引入 */

namespace x1e_vt_dec {

constexpr uint32_t kMaxCredits      = 8u;
constexpr uint32_t kAsyncReplyCap   = 4u;
constexpr uint32_t kMaxDecAuBytes   = 4u * 1024u * 1024u;
constexpr int32_t  kVtInvCancelled  = -12911;

struct DecStreamConfig {
    uint32_t codecFourcc = 0; /* 'avc1', 'hvc1', 'vp09', 'av01' */
    uint32_t width       = 0;
    uint32_t height      = 0;
    uint32_t codedW      = 0;
    uint32_t codedH      = 0;
    uint32_t bitDepth    = 8;
    uint32_t hfiCodec    = 0; /* 1=AVC, 2=HEVC, 3=VP9, 4=AV1 */
    uint32_t hfiProfile  = 0;
    uint32_t hfiLevel    = 0;
    uint32_t hfiTier     = 0;
    uint32_t colorInfo   = 0x14000003u;
    bool     fullRange   = false;
    uint32_t nalLenSize  = 4;
    std::vector<uint8_t> rawCfgAtom; /* original avcC / hvcC / vpcC / av1C bytes */
    std::vector<uint8_t> vps;
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
    std::vector<uint8_t> configObus; /* optional trailing configOBUs from av1C */

    uint32_t pixelFormatFourcc() const {
        if (bitDepth == 10u) return fullRange ? cc("xf20") : cc("x420");
        return fullRange ? cc("420f") : cc("420v");
    }

    bool sameParams(const DecStreamConfig &o) const {
        return codecFourcc == o.codecFourcc &&
               width == o.width && height == o.height &&
               bitDepth == o.bitDepth &&
               nalLenSize == o.nalLenSize &&
               rawCfgAtom == o.rawCfgAtom;
    }
};

/* ---------- Exponential-Golomb bit reader & EBSP check (from PianoVideo) ---------- */
struct Bits {
    const uint8_t *p = nullptr;
    uint32_t n = 0, byte = 0, bit = 0, zeros = 0;
    bool good = true;

    uint32_t read(unsigned count) {
        if (!good || count > 32) { good = false; return 0; }
        uint32_t v = 0;
        for (unsigned i = 0; i < count; ++i) {
            if (!bit && byte < n && zeros >= 2 && p[byte] == 3) { ++byte; zeros = 0; }
            if (byte >= n) { good = false; return 0; }
            v = (v << 1) | ((p[byte] >> (7 - bit)) & 1u);
            if (++bit == 8) { zeros = p[byte] ? 0 : (zeros + 1); ++byte; bit = 0; }
        }
        return v;
    }
    uint32_t ue(uint32_t maxVal = 0xfffffffeu) {
        unsigned k = 0;
        while (good && !read(1)) {
            if (++k > 24) { good = false; return 0; }
        }
        if (!good) return 0;
        const uint32_t v = ((1u << k) - 1u) + read(k);
        if (v > maxVal) { good = false; return 0; }
        return v;
    }
    int32_t se() {
        const uint32_t v = ue();
        return (v & 1u) ? int32_t((v + 1u) >> 1) : -int32_t(v >> 1);
    }
};

static inline uint16_t be16(const uint8_t *p) {
    return uint16_t((uint16_t(p[0]) << 8) | uint16_t(p[1]));
}

static inline uint32_t le32(const uint8_t *p) {
    uint32_t v = 0;
    memcpy(&v, p, 4);
    return v;
}

static inline uint32_t avcHfiLevel(uint32_t idc, uint32_t constraints) {
    switch (idc) {
    case 10: return 0;
    case 11: return (constraints & 0x10u) ? 1u : 2u;
    case 12: return 3; case 13: return 4;
    case 20: return 5; case 21: return 6; case 22: return 7;
    case 30: return 8; case 31: return 9; case 32: return 10;
    case 40: return 11; case 41: return 12; case 42: return 13;
    case 50: return 14; case 51: return 15; case 52: return 16;
    case 60: return 17; case 61: return 18; case 62: return 19;
    default: return UINT32_MAX;
    }
}

static inline uint32_t hevcHfiLevel(uint32_t lvl) {
    switch (lvl) {
    case 30: return 0; case 60: return 1; case 63: return 2;
    case 90: return 3; case 93: return 4; case 120: return 5;
    case 123: return 6; case 150: return 7; case 153: return 8;
    case 156: return 9; case 180: return 10; case 183: return 11;
    case 186: return 12;
    default: return UINT32_MAX;
    }
}

static inline bool parseAvcScaling(Bits &b, unsigned count) {
    int last = 8, next = 8;
    for (unsigned i = 0; i < count; ++i) {
        if (next) {
            const int delta = b.se();
            if (!b.good || delta < -128 || delta > 127) return false;
            next = (last + delta + 256) % 256;
        }
        if (next) last = next;
    }
    return b.good;
}

static inline bool parseAvcSps(const uint8_t *p, uint32_t n, DecStreamConfig &cfg) {
    if (!p || n < 4 || n > 1024 || (p[0] & 0x80u) || (p[0] & 31u) != 7u) return false;
    Bits b{p + 1, n - 1};
    const uint32_t profile = b.read(8);
    const uint32_t constraints = b.read(8);
    const uint32_t level = b.read(8);
    const uint32_t spsId = b.ue(31);
    (void)spsId;
    if (!b.good) return false;
    if (profile != 66u && profile != 77u && profile != 88u && profile != 100u) return false;
    const uint32_t hfiLvl = avcHfiLevel(level, constraints);
    if (hfiLvl == UINT32_MAX || level > 62u) return false;

    if (profile == 100u) {
        const uint32_t chroma = b.ue();
        const uint32_t bitLuma = b.ue() + 8u;
        const uint32_t bitChroma = b.ue() + 8u;
        const uint32_t qpprime = b.read(1);
        if (!b.good || chroma != 1u || bitLuma != 8u || bitChroma != 8u || qpprime) return false;
        if (b.read(1)) {
            for (unsigned i = 0; i < 8u; ++i) {
                if (b.read(1) && !parseAvcScaling(b, i < 6u ? 16u : 64u)) return false;
            }
        }
    }
    b.ue(12); /* log2_max_frame_num_minus4 */
    const uint32_t pocType = b.ue(2);
    if (!b.good) return false;
    if (pocType == 0u) b.ue(12);
    else if (pocType == 1u) {
        b.read(1); b.se(); b.se();
        const uint32_t cnt = b.ue(255);
        for (uint32_t i = 0; i < cnt && b.good; ++i) b.se();
    }
    const uint32_t refs = b.ue(16);
    (void)refs;
    b.read(1); /* gaps_in_frame_num_value_allowed_flag */
    const uint32_t mbw = b.ue() + 1u;
    const uint32_t mbh = b.ue() + 1u;
    const uint32_t frameMbsOnly = b.read(1);
    if (!b.good || !mbw || !mbh || !frameMbsOnly) return false; /* 逐行扫描仅 */
    const uint32_t cw = mbw * 16u;
    const uint32_t ch = mbh * 16u;
    if (cw > 4096u || ch > 2304u) return false;

    b.read(1); /* direct_8x8_inference_flag */
    uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (b.read(1)) {
        cl = b.ue() * 2u; cr = b.ue() * 2u;
        ct = b.ue() * 2u; cb = b.ue() * 2u;
    }
    if (!b.good || cl + cr >= cw || ct + cb >= ch) return false;
    const uint32_t aw = cw - cl - cr;
    const uint32_t ah = ch - ct - cb;
    if (aw < 16u || ah < 16u || aw > 4096u || ah > 2176u) return false;

    cfg.codedW = cw;
    cfg.codedH = ch;
    if (cfg.width == 0) cfg.width = aw;
    if (cfg.height == 0) cfg.height = ah;
    cfg.bitDepth = 8u;
    cfg.hfiCodec = 1u;
    cfg.hfiProfile = (profile == 100u) ? 4u : (profile == 77u || profile == 88u) ? 2u : 0u;
    cfg.hfiLevel = hfiLvl;
    cfg.hfiTier = 0u;
    cfg.colorInfo = 0x14000003u;
    cfg.fullRange = false;

    if (b.read(1)) { /* vui_parameters_present_flag */
        if (b.read(1)) {
            const uint32_t ar = b.read(8);
            if (ar == 255u) { b.read(16); b.read(16); }
        }
        if (b.read(1)) b.read(1); /* overscan */
        if (b.read(1)) { /* video_signal_type_present_flag */
            const uint32_t fmt = b.read(3);
            cfg.fullRange = (b.read(1) != 0u);
            const uint32_t cd = b.read(1);
            uint32_t pri = 0, tr = 0, mat = 3;
            if (cd) { pri = b.read(8); tr = b.read(8); mat = b.read(8); }
            if (b.good) {
                cfg.colorInfo = mat | (tr << 8) | (pri << 16) | (cd << 24) |
                                (cfg.fullRange ? (1u << 25) : 0u) | (fmt << 26) | (1u << 29);
            }
        }
    }
    return true;
}

static inline bool parseAvcCConfig(const uint8_t *p, uint32_t n, DecStreamConfig &cfg) {
    if (!p || n < 8 || p[0] != 1u) return false;
    cfg.nalLenSize = (p[4] & 3u) + 1u;
    if (cfg.nalLenSize != 1u && cfg.nalLenSize != 2u && cfg.nalLenSize != 4u) return false;
    const uint32_t numSps = p[5] & 0x1fu;
    uint32_t at = 6u;
    if (numSps == 0u) return false;
    for (uint32_t i = 0; i < numSps; ++i) {
        if (at + 2u > n) return false;
        const uint32_t len = be16(p + at);
        at += 2u;
        if (!len || at + len > n) return false;
        if (i == 0u) cfg.sps.assign(p + at, p + at + len);
        at += len;
    }
    if (at + 1u > n) return false;
    const uint32_t numPps = p[at++];
    if (numPps == 0u) return false;
    for (uint32_t i = 0; i < numPps; ++i) {
        if (at + 2u > n) return false;
        const uint32_t len = be16(p + at);
        at += 2u;
        if (!len || at + len > n) return false;
        if (i == 0u) cfg.pps.assign(p + at, p + at + len);
        at += len;
    }
    if (!parseAvcSps(cfg.sps.data(), uint32_t(cfg.sps.size()), cfg)) return false;
    cfg.rawCfgAtom.assign(p, p + n);
    return true;
}

static inline void parseHevcShortRpsCount(Bits &b, uint32_t idx, uint32_t numSpsRps, uint32_t *rpsDeltaCount) {
    uint32_t pred = 0;
    if (idx > 0u && b.read(1)) {
        const uint32_t deltaIdx = (idx == numSpsRps) ? (b.ue(idx) + 1u) : 1u;
        const uint32_t refIdx = (deltaIdx <= idx) ? (idx - deltaIdx) : 0u;
        b.read(1); b.ue();
        const uint32_t refCnt = rpsDeltaCount[refIdx];
        uint32_t kept = 0;
        for (uint32_t j = 0; j <= refCnt && b.good; ++j) {
            const uint32_t used = b.read(1);
            const uint32_t keep = used ? 1u : b.read(1);
            if (keep) ++kept;
        }
        pred = kept;
    } else {
        const uint32_t neg = b.ue(32);
        const uint32_t pos = b.ue(32);
        for (uint32_t j = 0; j < neg && b.good; ++j) { b.ue(); b.read(1); }
        for (uint32_t j = 0; j < pos && b.good; ++j) { b.ue(); b.read(1); }
        pred = neg + pos;
    }
    if (idx < 64u) rpsDeltaCount[idx] = pred;
}

static inline bool parseHevcPtl(Bits &b, uint32_t maxSubLayers, uint32_t &outProf,
                                uint32_t &outTier, uint32_t &outLevel, uint32_t &outCompat) {
    if (maxSubLayers < 1u || maxSubLayers > 7u) return false;
    const uint32_t space = b.read(2);
    outTier = b.read(1);
    outProf = b.read(5);
    outCompat = b.read(32); /* profile_compatibility_flags */
    b.read(16); b.read(32); /* 48-bit constraint flags */
    outLevel = b.read(8);
    if (!b.good || space != 0u) return false;
    bool subProf[7] = {}, subLvl[7] = {};
    for (uint32_t i = 0; i + 1u < maxSubLayers; ++i) {
        subProf[i] = (b.read(1) != 0u);
        subLvl[i] = (b.read(1) != 0u);
    }
    if (maxSubLayers > 1u) {
        for (uint32_t i = maxSubLayers - 1u; i < 8u; ++i) b.read(2);
    }
    for (uint32_t i = 0; i + 1u < maxSubLayers; ++i) {
        if (subProf[i]) { b.read(32); b.read(32); b.read(24); }
        if (subLvl[i]) b.read(8);
    }
    return b.good;
}

static inline bool parseHevcSps(const uint8_t *p, uint32_t n, DecStreamConfig &cfg,
                                const char **why = nullptr) {
    auto fail = [&](const char *w) -> bool { if (why) *why = w; return false; };
    if (!p || n < 6 || n > 1024 || (p[0] & 0x81u)) return fail("sps_hdr");
    if (((p[0] >> 1) & 63u) != 33u) return fail("sps_nal_type");
    Bits b{p + 2, n - 2};
    b.read(4); /* vps_id */
    const uint32_t maxSub = b.read(3) + 1u;
    b.read(1); /* temporal_id_nesting */
    uint32_t prof = 0, tier = 0, lvl = 0, compat = 0;
    if (!parseHevcPtl(b, maxSub, prof, tier, lvl, compat)) return fail("sps_ptl");
    if (prof == 0u) {
        if (compat & (1u << 30)) prof = 1u;
        else if (compat & (1u << 29)) prof = 2u;
        else if (compat & (1u << 28)) prof = 3u;
    }
    if (prof != 1u && prof != 2u && prof != 3u && prof != 4u) {
        fprintf(stderr, "[x1e-vt-dec] HEVC sps prof=%u compat=0x%08x lvl=%u tier=%u maxSub=%u\n",
                prof, compat, lvl, tier, maxSub);
        return fail("sps_prof");
    }
    const uint32_t hfiLvl = hevcHfiLevel(lvl);
    if (hfiLvl == UINT32_MAX || lvl > 186u) return fail("sps_lvl");

    b.ue(15); /* sps_seq_parameter_set_id */
    const uint32_t chroma = b.ue();
    if (!b.good || chroma != 1u) return fail("sps_chroma");
    const uint32_t cw = b.ue(4096);
    const uint32_t ch = b.ue(2304);
    if (!b.good || cw < 16u || ch < 16u || cw > 4096u || ch > 2304u) return fail("sps_coded_dim");
    uint32_t cl = 0, cr = 0, ct = 0, cb = 0;
    if (b.read(1)) {
        cl = b.ue() * 2u; cr = b.ue() * 2u;
        ct = b.ue() * 2u; cb = b.ue() * 2u;
    }
    if (!b.good || cl + cr >= cw || ct + cb >= ch) return fail("sps_crop");
    const uint32_t aw = cw - cl - cr;
    const uint32_t ah = ch - ct - cb;
    if (aw < 16u || ah < 16u || aw > 4096u || ah > 2176u) return fail("sps_act_dim");

    const uint32_t bitLuma = b.ue(2) + 8u;
    const uint32_t bitChroma = b.ue(2) + 8u;
    if (!b.good || (bitLuma != 8u && bitLuma != 10u) || bitChroma != bitLuma) return fail("sps_depth");

    cfg.codedW = cw;
    cfg.codedH = ch;
    if (cfg.width == 0) cfg.width = aw;
    if (cfg.height == 0) cfg.height = ah;
    cfg.bitDepth = bitLuma;
    cfg.hfiCodec = 2u;
    cfg.hfiProfile = (bitLuma == 10u || prof == 2u) ? 2u : 0u; /* 0=Main, 2=Main10 */
    cfg.hfiLevel = hfiLvl;
    cfg.hfiTier = tier;
    cfg.colorInfo = 0x14000003u;
    cfg.fullRange = false;

    /* 尽力解析 VUI 获取 video_full_range_flag 与色彩原色 */
    b.ue(12); /* log2_max_pic_order_cnt_lsb_minus4 */
    const bool subOrd = (b.read(1) != 0u);
    for (uint32_t i = subOrd ? 0u : (maxSub - 1u); i < maxSub && b.good; ++i) {
        b.ue(); b.ue(); b.ue();
    }
    b.ue(); b.ue(); b.ue(); b.ue(); b.ue(); b.ue(); /* cb/tb sizes */
    if (b.read(1) && b.read(1)) { /* scaling_list_enabled && sps_scaling_list_data_present */
        for (unsigned sz = 0; sz < 4u; ++sz) {
            for (unsigned m = 0; m < 6u; m += (sz == 3u ? 3u : 1u)) {
                if (!b.read(1)) b.ue();
                else {
                    if (sz > 1u) b.se();
                    for (unsigned k = 0; k < (sz ? 64u : 16u) && b.good; ++k) b.se();
                }
            }
        }
    }
    b.read(1); b.read(1); /* amp, sao */
    if (b.read(1)) { /* pcm */
        b.read(4); b.read(4); b.ue(); b.ue(); b.read(1);
    }
    const uint32_t numRps = b.ue(64);
    if (!b.good) return true;
    uint32_t rpsCnt[65] = {};
    for (uint32_t i = 0; i < numRps && b.good; ++i) parseHevcShortRpsCount(b, i, numRps, rpsCnt);
    if (b.read(1)) {
        const uint32_t nlt = b.ue(32);
        for (uint32_t i = 0; i < nlt && b.good; ++i) { b.ue(); b.read(1); } /* Wait: numBits is pocBits */
    }
    /* 若前面 longTerm 不含 bitCount 偏移也不影响 basic decode，只在 clean VUI 时读 */
    b.read(1); b.read(1);
    if (b.read(1) && b.good) { /* vui_parameters_present_flag */
        if (b.read(1)) {
            const uint32_t ar = b.read(8);
            if (ar == 255u) { b.read(16); b.read(16); }
        }
        if (b.read(1)) b.read(1);
        if (b.read(1)) {
            const uint32_t fmt = b.read(3);
            cfg.fullRange = (b.read(1) != 0u);
            const uint32_t cd = b.read(1);
            uint32_t pri = 0, tr = 0, mat = 3;
            if (cd) { pri = b.read(8); tr = b.read(8); mat = b.read(8); }
            if (b.good) {
                cfg.colorInfo = mat | (tr << 8) | (pri << 16) | (cd << 24) |
                                (cfg.fullRange ? (1u << 25) : 0u) | (fmt << 26) | (1u << 29);
            }
        }
    }
    return true;
}

static inline bool parseHvcCConfig(const uint8_t *p, uint32_t n, DecStreamConfig &cfg,
                                   const char **why = nullptr) {
    auto fail = [&](const char *w) -> bool { if (why) *why = w; return false; };
    if (!p || n < 23 || p[0] != 1u) return fail("hvcc_hdr");
    cfg.nalLenSize = (p[21] & 3u) + 1u;
    if (cfg.nalLenSize != 1u && cfg.nalLenSize != 2u && cfg.nalLenSize != 4u) return fail("hvcc_nal_len");
    const uint32_t numArrays = p[22];
    uint32_t at = 23u;
    for (uint32_t i = 0; i < numArrays; ++i) {
        if (at + 3u > n) return fail("hvcc_arr_hdr");
        const uint32_t nalType = p[at] & 63u;
        const uint32_t numNalus = be16(p + at + 1u);
        at += 3u;
        for (uint32_t j = 0; j < numNalus; ++j) {
            if (at + 2u > n) return fail("hvcc_nal_hdr");
            const uint32_t nalLen = be16(p + at);
            at += 2u;
            if (!nalLen || at + nalLen > n) return fail("hvcc_nal_bounds");
            if (nalType == 32u && cfg.vps.empty()) cfg.vps.assign(p + at, p + at + nalLen);
            else if (nalType == 33u && cfg.sps.empty()) cfg.sps.assign(p + at, p + at + nalLen);
            else if (nalType == 34u && cfg.pps.empty()) cfg.pps.assign(p + at, p + at + nalLen);
            at += nalLen;
        }
    }
    if (cfg.vps.empty() || cfg.sps.empty() || cfg.pps.empty()) return fail("hvcc_missing_ps");
    if (!parseHevcSps(cfg.sps.data(), uint32_t(cfg.sps.size()), cfg, why)) return false;
    cfg.rawCfgAtom.assign(p, p + n);
    return true;
}

static inline bool parseVpcCConfig(const uint8_t *p, uint32_t n, DecStreamConfig &cfg,
                                   const char **why = nullptr) {
    auto fail = [&](const char *w) -> bool { if (why) *why = w; return false; };
    if (!p || (n != 12u && n != 20u && n != 8u)) return fail("vpcc_size");

    uint32_t prof = 0, lvlByte = 0, depth = 0, fullRange = 0;
    uint32_t pri = 0, tr = 0, mat = 3;
    if (n == 12u && p[0] == 1u) {
        if (p[1] || p[2] || p[3] || p[10] || p[11] || ((p[6] >> 1) & 7u) > 1u)
            return fail("vpcc_fullbox");
        prof      = p[4];
        lvlByte   = p[5];
        depth     = p[6] >> 4;
        fullRange = p[6] & 1u;
        pri       = p[7];
        tr        = p[8];
        mat       = p[9];
    } else {
        if (p[0] != (n == 20u ? 1u : 0u) || (n == 20u && (p[8] || p[9])) || p[4])
            return fail("vpcc_unpacked");
        prof    = p[1];
        lvlByte = p[2];
        depth   = p[3];
        pri     = p[5];
        tr      = p[6];
        mat     = p[7];
    }
    if ((prof != 0u && prof != 2u) || (prof == 0u ? depth != 8u : depth != 10u))
        return fail("vpcc_prof_depth");
    if (lvlByte != 0u && (lvlByte < 10u || lvlByte > 62u ||
        (lvlByte % 10u) > (lvlByte >= 50u ? 2u : 1u)))
        return fail("vpcc_lvl");
    if (cfg.width < 16u || cfg.height < 16u || cfg.width > 4096u || cfg.height > 2176u)
        return fail("vpcc_dims");

    uint32_t hfiLvl = 0u;
    if ((cfg.width > 1920u || cfg.height > 1080u) && (lvlByte == 0u || lvlByte == 10u)) {
        hfiLvl = 9u; /* L5.1 for UHD when MP4/WebM leaves placeholder level */
    } else if (lvlByte != 0u) {
        hfiLvl = (lvlByte / 10u - 1u) * 2u + (lvlByte % 10u) + (lvlByte >= 60u ? 1u : 0u);
    }

    cfg.codedW     = (cfg.width + 31u) & ~31u;
    cfg.codedH     = (cfg.height + 31u) & ~31u;
    cfg.bitDepth   = depth;
    cfg.hfiCodec   = 3u;
    cfg.hfiProfile = prof;
    cfg.hfiLevel   = hfiLvl;
    cfg.hfiTier    = 0u;
    cfg.fullRange  = (fullRange != 0u);
    cfg.colorInfo  = mat | (tr << 8) | (pri << 16) | (1u << 24) |
                     (cfg.fullRange ? (1u << 25) : 0u) | (5u << 26) | (1u << 29);
    cfg.rawCfgAtom.assign(p, p + n);
    return true;
}

static inline bool parseAv1CConfig(const uint8_t *p, uint32_t n, DecStreamConfig &cfg,
                                   const char **why = nullptr) {
    auto fail = [&](const char *w) -> bool { if (why) *why = w; return false; };
    if (!p || n < 4u) return fail("av1c_size");
    if (p[0] != 0x81u) return fail("av1c_ver");
    const uint32_t prof   = p[1] >> 5;
    const uint32_t level  = p[1] & 31u;
    const uint32_t tier   = (p[2] >> 7) & 1u;
    const uint32_t high   = (p[2] >> 6) & 1u;
    const uint32_t twelve = (p[2] >> 5) & 1u;
    const uint32_t mono   = (p[2] >> 4) & 1u;
    const uint32_t subsX  = (p[2] >> 3) & 1u;
    const uint32_t subsY  = (p[2] >> 2) & 1u;
    if (p[3] & 0xE0u) return fail("av1c_rsv");
    if (prof != 0u || twelve != 0u || mono != 0u || !subsX || !subsY || tier != 0u || level > 17u)
        return fail("av1c_prof_lvl");
    if (cfg.width < 16u || cfg.height < 16u || cfg.width > 4096u || cfg.height > 2176u)
        return fail("av1c_dims");

    cfg.codedW     = (cfg.width + 15u) & ~15u;
    cfg.codedH     = (cfg.height + 15u) & ~15u;
    // VPU33 can skip the first port-settings event if every initial hint
    // already matches the stream. RAW startup needs that event. Reserve one
    // extra row of blocks in the input allocation for aligned AV1 pictures.
    // Leave the visible size, bitstream and firmware-reported RAW size alone.
    if (cfg.codedW == cfg.width && cfg.codedH == cfg.height) {
        if (cfg.codedH < 2176u) cfg.codedH += 16u;
        else if (cfg.codedW < 4096u) cfg.codedW += 16u;
    }
    cfg.bitDepth   = high ? 10u : 8u;
    cfg.hfiCodec   = 4u;
    cfg.hfiProfile = 0u;
    cfg.hfiLevel   = level;
    cfg.hfiTier    = 0u;
    cfg.fullRange  = false;
    cfg.colorInfo  = 0x14000003u;
    cfg.rawCfgAtom.assign(p, p + n);
    if (n > 4u) cfg.configObus.assign(p + 4u, p + n);
    return true;
}

static inline bool parseBinaryPlistData(const uint8_t *p, uint32_t n, const uint8_t *&outBytes, uint32_t &outLen) {
    if (!p || n < 40 || memcmp(p, "bplist00", 8) != 0) return false;
    NSData *d = [NSData dataWithBytesNoCopy:const_cast<uint8_t *>(p) length:n freeWhenDone:NO];
    id obj = [NSPropertyListSerialization propertyListWithData:d options:NSPropertyListImmutable format:NULL error:nil];
    if (![obj isKindOfClass:[NSData class]]) return false;
    NSData *nd = (NSData *)obj;
    /* Note: NSData copies bytes out unless backed by single bplist slice; extract direct pointer if safe */
    const uint8_t *t = p + n - 32;
    const unsigned os = t[6];
    if (!os || os > 8 || t[7] != 1 || be64(t + 8) != 1 || be64(t + 16) != 0) return false;
    const uint64_t tbl = be64(t + 24);
    if (tbl < 9 || tbl > n - 32 || os > n - 32 - tbl) return false;
    uint64_t at = 0;
    for (unsigned i = 0; i < os; ++i) at = (at << 8) | p[tbl + i];
    if (at < 8 || at >= tbl || (p[at] & 0xf0u) != 0x40u) return false;
    uint64_t length = p[at++] & 0x0fu;
    if (length == 0x0fu) {
        if (at >= tbl || (p[at] & 0xf0u) != 0x10u || (p[at] & 0x0fu) > 3u) return false;
        const unsigned sz = 1u << (p[at++] & 0x0fu);
        if (sz > tbl - at) return false;
        length = 0;
        for (unsigned i = 0; i < sz; ++i) length = (length << 8) | p[at++];
    }
    if (length != tbl - at || length != nd.length) return false;
    outBytes = p + at;
    outLen = uint32_t(length);
    return true;
}

static inline bool parseFdsParam(const uint8_t *msg, uint32_t len, uint32_t expectCodec, DecStreamConfig &cfg,
                                 const char **failReason = nullptr) {
    auto fail = [&](const char *why) -> bool {
        if (failReason) *failReason = why;
        return false;
    };
    WireParam pFds;
    if (!findParam(msg, len, cc(",fds"), pFds) || pFds.type != cc("=fds") || pFds.size < 86u)
        return fail("missing_or_short_fds");
    const uint32_t declSize = be32(pFds.value);
    if (declSize < 86u || declSize > pFds.size) return fail("declSize");
    const uint32_t fourcc = be32(pFds.value + 4);
    const uint32_t w = be16(pFds.value + 32);
    const uint32_t h = be16(pFds.value + 34);
    if (fourcc != expectCodec || !w || !h || ((w | h) & 1u)) return fail("codec_or_dims");

    const uint8_t *extAt = pFds.value + 86u;
    const uint8_t *extEnd = pFds.value + declSize;
    Atom a;
    const uint8_t *cfgBytes = nullptr;
    uint32_t cfgLen = 0;
    while (extEnd - extAt >= 8) {
        if (extEnd - extAt == 4 && be32(extAt) == 0u) break;
        if (!nextAtom(extAt, extEnd, a)) return fail("ext_atom_layout");
        if (a.type == cc("sinf")) return fail("drm_sinf"); /* 拒绝 DRM 保护流，回退 Apple 路径 */
        if ((fourcc == cc("avc1") && a.type == cc("avcC")) ||
            (fourcc == cc("hvc1") && a.type == cc("hvcC")) ||
            (fourcc == cc("vp09") && a.type == cc("vpcC")) ||
            (fourcc == cc("av01") && a.type == cc("av1C"))) {
            cfgBytes = a.body;
            cfgLen = a.size;
        }
    }
    if (!cfgBytes || !cfgLen) return fail("no_cfg_atom");

    cfg = DecStreamConfig{};
    cfg.codecFourcc = fourcc;
    cfg.width = w;
    cfg.height = h;
    if (fourcc == cc("avc1")) {
        if (!parseAvcCConfig(cfgBytes, cfgLen, cfg)) return fail("parseAvcC");
    } else if (fourcc == cc("hvc1")) {
        const char *hwhy = "parseHvcC";
        if (!parseHvcCConfig(cfgBytes, cfgLen, cfg, &hwhy)) return fail(hwhy);
    } else if (fourcc == cc("vp09")) {
        const char *vwhy = "parseVpcC";
        if (!parseVpcCConfig(cfgBytes, cfgLen, cfg, &vwhy)) return fail(vwhy);
    } else if (fourcc == cc("av01")) {
        const char *awhy = "parseAv1C";
        if (!parseAv1CConfig(cfgBytes, cfgLen, cfg, &awhy)) return fail(awhy);
    } else {
        return fail("unsupported_codec");
    }
    if (cfg.width < 16u || cfg.height < 16u || cfg.width > 4096u || cfg.height > 2304u)
        return fail("dim_bounds");
    return true;
}

static inline bool parseSampleFdsc(const uint8_t *fdscBody, uint32_t fdscSize,
                                   uint32_t expectCodec, DecStreamConfig &cfg) {
    const uint8_t *at = fdscBody, *end = fdscBody + fdscSize;
    Atom a;
    uint32_t w = 0, h = 0, cod = 0, mdia = 0;
    const uint8_t *extnBody = nullptr;
    uint32_t extnSize = 0;
    while (nextAtom(at, end, a)) {
        if (a.type == cc("mdia") && a.size == 4u) mdia = le32(a.body);
        else if (a.type == cc("codc") && a.size == 4u) cod = le32(a.body);
        else if (a.type == cc("vdim") && a.size == 8u) { w = le32(a.body); h = le32(a.body + 4); }
        else if (a.type == cc("extn")) { extnBody = a.body; extnSize = a.size; }
    }
    if (mdia != cc("vide") || cod != expectCodec || !w || !h || !extnBody) return false;

    Atom dictAtom;
    const uint8_t *ea = extnBody, *ee = extnBody + extnSize;
    bool gotDict = false;
    while (nextAtom(ea, ee, dictAtom)) {
        if (dictAtom.type == cc("dict")) { gotDict = true; break; }
    }
    if (!gotDict) return false;

    const uint8_t *da = dictAtom.body, *de = dictAtom.body + dictAtom.size;
    Atom kv, sdeaDict;
    bool gotSdea = false;
    while (nextAtom(da, de, kv)) {
        if (kv.type != cc("keyv")) continue;
        const uint8_t *ka = kv.body, *ke = kv.body + kv.size;
        Atom k, v;
        if (!nextAtom(ka, ke, k) || !nextAtom(ka, ke, v)) continue;
        bool isSdea = (k.type == cc("idxk") && k.size == 2 && (k.body[0] | (k.body[1] << 8)) == 49);
        if (!isSdea && k.type == cc("strk")) {
            id ks = nsObjectFromBplist(k.body, k.size);
            isSdea = [ks isKindOfClass:[NSString class]] &&
                     [(NSString *)ks isEqualToString:@"SampleDescriptionExtensionAtoms"];
        }
        if (isSdea && v.type == cc("dict")) { sdeaDict = v; gotSdea = true; break; }
    }
    if (!gotSdea) return false;

    const uint8_t *sa = sdeaDict.body, *se = sdeaDict.body + sdeaDict.size;
    const uint8_t *cfgBytes = nullptr;
    uint32_t cfgLen = 0;
    const uint16_t wantIdx = (expectCodec == cc("hvc1")) ? 112u : (expectCodec == cc("avc1")) ? 105u : 0xFFFFu;
    const char *wantName = (expectCodec == cc("hvc1")) ? "hvcC"
                         : (expectCodec == cc("avc1")) ? "avcC"
                         : (expectCodec == cc("vp09")) ? "vpcC" : "av1C";
    uint32_t matchCount = 0u;
    while (nextAtom(sa, se, kv)) {
        if (kv.type != cc("keyv")) continue;
        const uint8_t *ka = kv.body, *ke = kv.body + kv.size;
        Atom k, v;
        if (!nextAtom(ka, ke, k) || !nextAtom(ka, ke, v)) continue;
        bool isSinf = (k.type == cc("idxk") && k.size == 2 && (k.body[0] | (k.body[1] << 8)) == 109);
        if (isSinf) return false;
        bool isCfg = (wantIdx != 0xFFFFu && k.type == cc("idxk") && k.size == 2 && (k.body[0] | (k.body[1] << 8)) == wantIdx);
        if (!isCfg && k.type == cc("strk")) {
            id ks = nsObjectFromBplist(k.body, k.size);
            isCfg = [ks isKindOfClass:[NSString class]] &&
                    [(NSString *)ks isEqualToString:@(wantName)];
        }
        if (isCfg && v.type == cc("datv")) {
            if (!parseBinaryPlistData(v.body, v.size, cfgBytes, cfgLen)) return false;
            matchCount++;
        } else if (!isCfg && wantIdx == 0xFFFFu && v.type == cc("datv")) {
            const uint8_t *cb = nullptr;
            uint32_t cl = 0;
            if (parseBinaryPlistData(v.body, v.size, cb, cl)) {
                DecStreamConfig tmp{};
                tmp.codecFourcc = expectCodec;
                tmp.width = w;
                tmp.height = h;
                const bool okCand = (expectCodec == cc("vp09"))
                    ? parseVpcCConfig(cb, cl, tmp)
                    : parseAv1CConfig(cb, cl, tmp);
                if (okCand) {
                    cfgBytes = cb;
                    cfgLen = cl;
                    matchCount++;
                }
            }
        }
    }
    if (!cfgBytes || !cfgLen || (wantIdx == 0xFFFFu && matchCount != 1u)) return false;

    cfg = DecStreamConfig{};
    cfg.codecFourcc = expectCodec;
    cfg.width = w;
    cfg.height = h;
    if (expectCodec == cc("avc1")) return parseAvcCConfig(cfgBytes, cfgLen, cfg);
    if (expectCodec == cc("hvc1")) return parseHvcCConfig(cfgBytes, cfgLen, cfg);
    if (expectCodec == cc("vp09")) return parseVpcCConfig(cfgBytes, cfgLen, cfg);
    if (expectCodec == cc("av01")) return parseAv1CConfig(cfgBytes, cfgLen, cfg);
    return false;
}

static inline bool validateVp9Prefix(const uint8_t *p, uint32_t n, uint32_t expectProf) {
    if (!n || (p[0] >> 6) != 2u) return false;
    const uint32_t prof = ((p[0] >> 4) & 1u) * 2u + ((p[0] >> 5) & 1u);
    if (prof != expectProf) return false;
    const bool showExisting = (p[0] & 0x08u) != 0u;
    return showExisting || n >= 4u;
}

static inline bool validateVp9Au(const uint8_t *p, uint32_t n, const DecStreamConfig &cfg, uint32_t &pictures) {
    pictures = 1u;
    if (!p || !n || n > kMaxDecAuBytes) return false;
    const unsigned marker = p[n - 1u];
    if ((marker & 0xE0u) == 0xC0u) {
        const unsigned frames = (marker & 7u) + 1u;
        const unsigned mag    = ((marker >> 3) & 3u) + 1u;
        const unsigned idxBytes = 2u + frames * mag;
        if (n <= idxBytes || p[n - idxBytes] != marker) return false;
        const uint8_t *idx = p + n - idxBytes + 1u;
        uint32_t used = 0u;
        for (unsigned i = 0u; i < frames; ++i) {
            uint32_t bytes = 0u;
            for (unsigned j = 0u; j < mag; ++j) bytes |= uint32_t(*idx++) << (8u * j);
            if (bytes > n - idxBytes - used || !validateVp9Prefix(p + used, bytes, cfg.hfiProfile))
                return false;
            used += bytes;
        }
        pictures = frames;
        return used == (n - idxBytes);
    }
    return validateVp9Prefix(p, n, cfg.hfiProfile);
}

static inline bool validateAv1Tu(const uint8_t *p, uint32_t n, const DecStreamConfig &cfg,
                                 bool &outHasSeq, uint32_t &pictures) {
    outHasSeq = false;
    pictures = 0;
    if (!p || n < 2u || n > kMaxDecAuBytes) return false;
    uint32_t at = 0u;
    while (at < n) {
        if (n - at < 2u) return false;
        const uint32_t b0 = p[at];
        if ((b0 & 0x80u) || (b0 & 0x01u)) return false;
        const uint32_t type = (b0 >> 3) & 15u;
        if (!type || (type > 8u && type != 15u)) return false;
        uint32_t hdr = 1u;
        if (b0 & 0x04u) {
            if (p[at + 1u] & 0x07u) return false;
            hdr = 2u;
        }
        uint64_t size = 0u;
        if (b0 & 0x02u) {
            uint32_t bytes = 0u;
            for (;;) {
                if (bytes == 8u || at + hdr + bytes >= n) return false;
                const uint32_t b = p[at + hdr + bytes];
                size |= uint64_t(b & 0x7Fu) << (7u * bytes);
                ++bytes;
                if (!(b & 0x80u)) break;
            }
            if (size > n - at - hdr - bytes) return false;
            hdr += bytes;
        } else {
            size = n - at - hdr;
        }
        const uint8_t *body = p + at + hdr;
        if (type == 1u) {
            if (!size || ((body[0] >> 5) & 7u) != cfg.hfiProfile) return false;
            outHasSeq = true;
        }
        // OBU_FRAME_HEADER or OBU_FRAME starts a new picture. Tile
        // groups and redundant headers are part of the same picture.
        if ((type == 3u || type == 6u) && size > 0u) ++pictures;
        at += hdr + uint32_t(size);
    }
    return pictures != 0;
}

static inline bool normalizeAuToAnnexB(const uint8_t *src, uint32_t len, const DecStreamConfig &cfg,
                                       bool forcePrependParams, std::vector<uint8_t> &out,
                                       uint32_t &pictures) {
    pictures = 1u;
    if (cfg.hfiCodec == 3u) {
        if (!validateVp9Au(src, len, cfg, pictures)) return false;
        out.assign(src, src + len);
        return true;
    }
    if (cfg.hfiCodec == 4u) {
        bool hasSeq = false;
        if (!validateAv1Tu(src, len, cfg, hasSeq, pictures)) return false;
        out.clear();
        if (!hasSeq && forcePrependParams && !cfg.configObus.empty()) {
            if (cfg.configObus.size() + len > kMaxDecAuBytes) return false;
            out.insert(out.end(), cfg.configObus.begin(), cfg.configObus.end());
        }
        out.insert(out.end(), src, src + len);
        return out.size() <= kMaxDecAuBytes;
    }
    if (!src || len <= cfg.nalLenSize || len > kMaxDecAuBytes) return false;
    out.clear();
    out.reserve(len + 512u);

    bool hasParamInAu = false;
    bool hasSlice = false;
    bool isKey = false;
    struct SliceSpan { uint32_t off, sz; };
    std::vector<SliceSpan> nals;
    nals.reserve(16);

    uint32_t at = 0;
    while (at < len) {
        if (len - at < cfg.nalLenSize) return false;
        uint32_t nsz = 0;
        for (uint32_t i = 0; i < cfg.nalLenSize; ++i) nsz = (nsz << 8) | src[at + i];
        at += cfg.nalLenSize;
        if (nsz == 0 || nsz > len - at) return false;

        if (cfg.hfiCodec == 1u) {
            const uint8_t nt = src[at] & 31u;
            if (nt == 7u || nt == 8u) hasParamInAu = true;
            if (nt == 5u) { hasSlice = true; isKey = true; }
            else if (nt == 1u) { hasSlice = true; }
        } else {
            const uint8_t nt = (src[at] >> 1) & 63u;
            if (nt >= 32u && nt <= 34u) hasParamInAu = true;
            if (nt >= 16u && nt <= 21u) { hasSlice = true; isKey = true; }
            else if (nt <= 9u) { hasSlice = true; }
        }
        nals.push_back({at, nsz});
        at += nsz;
    }
    if (!hasSlice || nals.empty()) return false;

    static const uint8_t kStart[4] = {0, 0, 0, 1};
    if (!hasParamInAu && (forcePrependParams || isKey)) {
        if (cfg.hfiCodec == 2u && !cfg.vps.empty()) {
            out.insert(out.end(), kStart, kStart + 4);
            out.insert(out.end(), cfg.vps.begin(), cfg.vps.end());
        }
        if (!cfg.sps.empty()) {
            out.insert(out.end(), kStart, kStart + 4);
            out.insert(out.end(), cfg.sps.begin(), cfg.sps.end());
        }
        if (!cfg.pps.empty()) {
            out.insert(out.end(), kStart, kStart + 4);
            out.insert(out.end(), cfg.pps.begin(), cfg.pps.end());
        }
    }
    for (const auto &s : nals) {
        out.insert(out.end(), kStart, kStart + 4);
        out.insert(out.end(), src + s.off, src + s.off + s.sz);
    }
    return out.size() <= kMaxDecAuBytes;
}

/* =========================================================================
 * Decode Bridge Interface (implemented cleanly on HostBridge)
 * ========================================================================= */
struct IDecBridge {
    virtual ~IDecBridge() = default;
    virtual bool sendToGuest(uint32_t clientId, const uint8_t *data, uint32_t len) = 0;
    virtual bool decOpen(const X1EVtVpuDecOpenReq &req, uint32_t &outSlot) = 0;
    virtual int  decSubmit(uint32_t slot, const uint8_t *au, uint32_t len, uint64_t token) = 0;
    virtual int  decPoll(uint32_t slot, X1EVtVpuDecPollResp &resp, uint32_t timeoutMs) = 0;
    /* Decode the next picture into this surface, or (0) into memory of the driver's for decEmit to copy. The raw index, or negative. */
    virtual int  decArm(uint32_t, uint32_t) { return -1; }
    virtual bool decEmit(uint32_t clientId, uint32_t surfaceId, uint32_t slot, uint32_t rawIdx) = 0;
    virtual bool decDrain(uint32_t slot, bool keepAlive) = 0;
    virtual void decClose(uint32_t slot) = 0;
};

/* =========================================================================
 * DecoderSession: 每路解码独立工作线程 + Dbuf/Demt 串行 ACK 状态机
 * ========================================================================= */
class DecoderSession {
public:
    const uint32_t clientId;
    const int32_t  pid;
    const uint32_t codec;
    uint8_t        uuid[16]{};

private:
    IDecBridge &bridge;
    std::mutex mu;
    std::condition_variable cv;
    std::thread workerThread;

    DecStreamConfig cfg{};
    uint32_t vpuSlot = UINT32_MAX;
    bool     started = false;
    bool     workerRunning = false;
    bool     stopping = false;
    bool     gone = false;      /* the app has left, or its answers can no longer be read: do not wait for any */
    bool     faulted = false;
    bool     firstAuSubmitted = false;

    uint64_t nextHostReq = 1;
    bool     finishWanted = false;
    uint64_t finishReq = 0;
    bool     invalidatePending = false;
    uint64_t invalidateReq = 0;

    struct AuItem {
        uint64_t token = 0;
        uint32_t dfl = 0;
        uint64_t dfrmReq = 0;
        uint32_t pictures = 1;      /* in this AV1 temporal unit or VP9 superframe, the last one is shown */
        uint32_t hiddenSeen = 0;
        std::chrono::steady_clock::time_point hiddenAt{};
        bool     replied = false;
        bool     submitted = false;
        bool     emitted = false;
        bool     acked = false;
        bool     armed = false;
        bool     answered = false;  /* the app already has its Demt, see answerAhead() */
        std::vector<uint8_t> annexB;
    };
    std::deque<AuItem> frames;

    /* Pictures the decoder writes in place (X1E_VPU_DEC_POLL_TARGETS), by raw index. Each frame takes one, in the order given. */
    static constexpr uint32_t kMaxArmed = 6u;
    struct Target {
        bool     direct = false;    // else the driver copies it
        uint32_t surfaceId = 0;     // else still to be asked for
        uint8_t  dstUuid[16]{};
    } targets[32];
    bool     direct = false;
    uint32_t armedCount = 0, spareCount = 0;    // given to the decoder; of those, left by frames without a picture

    /* 正在等待 guest ACK 的单条 Dbuf 或 Demt 请求 */
    struct WaitGuestReply {
        bool     waiting = false;
        uint32_t type = 0;
        uint64_t reqId = 0;
        bool     done = false;
        int32_t  err = 0;
        uint32_t surfaceId = 0;
        uint8_t  dstUuid[16]{};
    } waitReply;

    uint32_t totalSubmitted = 0;
    uint32_t totalEmitted   = 0;
    uint32_t rejectLogCount = 0;
    int32_t  lateErr        = 0;    /* of a frame answered ahead, for the next answer. Worker thread only. */

    static void logSessionErr(const char *fmt, ...) __attribute__((format(printf, 1, 2))) {
        va_list ap;
        va_start(ap, fmt);
        fprintf(stderr, "[x1e-vt-dec] ");
        vfprintf(stderr, fmt, ap);
        fprintf(stderr, "\n");
        fflush(stderr);
        va_end(ap);
    }

    uint32_t countLiveAsyncRepliesLocked() const {
        uint32_t c = 0;
        for (const auto &f : frames) {
            if ((f.dfl & 1u) && f.replied && !f.acked) ++c;
        }
        return c;
    }

    void sendStatusReply(uint32_t type, uint64_t req, int32_t err, bool addInf = false, uint32_t inf = 0) {
        WireBuilder w(type, kFlagReply, uuid, req);
        w.s32(cc(",err"), err);
        if (addInf) w.u32(cc(",inf"), inf);
        bridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()));
    }

    void releaseHeldAsyncRepliesLocked() {
        uint32_t live = countLiveAsyncRepliesLocked();
        for (auto &f : frames) {
            if ((f.dfl & 1u) && !f.replied && live < kAsyncReplyCap && !stopping && !faulted) {
                f.replied = true;
                ++live;
                sendStatusReply(cc("dfrm"), f.dfrmReq, 0, true, 1u);
            }
        }
    }

    bool waitForGuestReply(uint32_t expectType, uint64_t reqId, uint32_t timeoutMs,
                           int32_t &outErr, uint32_t &outSurfId, uint8_t outUuid[16]) {
        std::unique_lock<std::mutex> lk(mu);
        const auto dl = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
        while (!waitReply.done && !gone && (!stopping || expectType == cc("Demt"))) {
            if (cv.wait_until(lk, dl) == std::cv_status::timeout) break;
        }
        const bool ok = waitReply.waiting && waitReply.type == expectType &&
                        waitReply.reqId == reqId && waitReply.done;
        outErr = ok ? waitReply.err : -12912;
        outSurfId = ok ? waitReply.surfaceId : 0u;
        if (ok && outUuid) memcpy(outUuid, waitReply.dstUuid, 16);
        waitReply = WaitGuestReply{};
        return ok;
    }

    void sendDemtAndWaitAck(uint64_t token, uint32_t dfl, int32_t err, bool hasImage, const uint8_t *dstUuid) {
        uint64_t reqId = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            reqId = nextHostReq++;
            waitReply = WaitGuestReply{};
            waitReply.waiting = true;
            waitReply.type = cc("Demt");
            waitReply.reqId = reqId;
        }
        const uint32_t inf = (dfl & 1u) | ((hasImage && err == 0) ? 0u : 2u);
        WireBuilder w(cc("Demt"), kFlagHostReq, uuid, reqId);
        w.s64(cc(",frm"), int64_t(token));
        w.s32(cc(",err"), err);
        w.u32(cc(",inf"), inf);
        if (hasImage && err == 0 && dstUuid) w.uuid(cc(",uui"), dstUuid);
        if (!bridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()))) {
            std::lock_guard<std::mutex> lk(mu);
            waitReply = WaitGuestReply{};
            faulted = true;
            return;
        }
        int32_t ackErr = 0;
        uint32_t dummySid = 0;
        (void)waitForGuestReply(cc("Demt"), reqId, 1500u, ackErr, dummySid, nullptr);
    }

    /* A frame that is decoded only for the ones after it has nothing to hand over: answer it once the decoder has it.
     * Safari sends the next frame after that answer, and after a seek it goes through all frames since the last key frame
     * this way. One at a time, the decoder ran at 60 percent of its speed. The frame stays in the queue until it is decoded
     * and counts towards kAsyncReplyCap, so the app cannot get further ahead than with frames it shows. */
    void answerAhead() {
        for (;;) {
            uint64_t token = 0;
            uint32_t dfl = 0;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (stopping || faulted) return;
                auto f = frames.begin();
                while (f != frames.end() && f->answered) ++f;
                if (f == frames.end() || !f->submitted || !f->replied || (f->dfl & 3u) != 3u) return;
                f->answered = true;
                token = f->token;
                dfl = f->dfl;
            }
            sendDemtAndWaitAck(token, dfl, std::exchange(lateErr, 0), false, nullptr);
        }
    }

    /* A picture of the guest's pool to decode a frame into. */
    bool askSurface(uint64_t token, uint32_t &sid, uint8_t dstUuid[16], int32_t &err) {
        uint64_t reqId = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            reqId = nextHostReq++;
            waitReply = WaitGuestReply{};
            waitReply.waiting = true;
            waitReply.type = cc("Dbuf");
            waitReply.reqId = reqId;
        }
        err = -12912;
        WireBuilder w(cc("Dbuf"), kFlagHostReq, uuid, reqId);
        w.s64(cc(",frm"), int64_t(token));
        if (!bridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()))) return false;
        const bool got = waitForGuestReply(cc("Dbuf"), reqId, 1500u, err, sid, dstUuid);
        if (got && err == 0 && sid != 0u) return true;
        logSessionErr("Dbuf failed got=%d dbErr=%d sid=%u", got ? 1 : 0, err, sid);
        if (!err) err = -12912;
        return false;
    }

    /* Give the decoder a place for the oldest frame that has none yet. */
    bool armNext() {
        uint64_t token = 0;
        bool image = true;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (!direct || stopping || faulted) return false;
            auto f = frames.begin();
            while (f != frames.end() && f->armed) ++f;
            if (f == frames.end()) return false;
            if (spareCount) {
                --spareCount;
                f->armed = true;
                return true;
            }
            if (armedCount >= kMaxArmed) return false;
            f->armed = true;
            token = f->token;
            image = !(f->dfl & 2u);
        }
        Target t;
        int32_t err = 0;
        int raw = -1;
        if (image && askSurface(token, t.surfaceId, t.dstUuid, err)) {
            raw = bridge.decArm(t.surfaceId, vpuSlot);
            t.direct = raw >= 0;
        } else {
            t.surfaceId = 0;
        }
        if (raw < 0) raw = bridge.decArm(0u, vpuSlot);
        std::lock_guard<std::mutex> lk(mu);
        if (raw < 0 || raw >= int(sizeof(targets) / sizeof(targets[0]))) {
            logSessionErr("no place for a picture cid=%u", clientId);
            faulted = true;
            return false;
        }
        targets[raw] = t;
        ++armedCount;
        return true;
    }

    void workerLoop(X1EVtVpuDecOpenReq openReq) {
        bool vpuDrainedForFin = false;
        auto firstSubmission = std::chrono::steady_clock::time_point{};
        auto lastProgress = firstSubmission;
        bool retried = false;
        auto retryStartup = [&](int rc) {
            if (rc != kDecSystemError || retried) return false;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (stopping || faulted || totalEmitted != 0) return false;
            }
            /* 只有工作线程持有槽位。让内核在普通 open 时判断能否复位。 */
            retried = true;
            bridge.decClose(vpuSlot);
            vpuSlot = UINT32_MAX;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (stopping) return false;
            }
            if (!bridge.decOpen(openReq, vpuSlot)) {
                logSessionErr("startup reopen failed cid=%u", clientId);
                return false;
            }
            std::lock_guard<std::mutex> lk(mu);
            if (stopping) return false;
            /* 队首仍含参数集，保留原 token、异步回包和待办 dfin。 */
            for (auto &f : frames) {
                f.submitted = false;
                f.armed = false;
                f.hiddenSeen = 0;
            }
            direct = false;
            armedCount = spareCount = 0;
            totalSubmitted = 0;
            vpuDrainedForFin = false;
            logSessionErr("startup reopened cid=%u replay=%zu", clientId, frames.size());
            return true;
        };
        while (true) {
            uint32_t submitSlot = UINT32_MAX;
            std::vector<uint8_t> submitAu;
            uint64_t submitToken = 0;
            bool needDrainForFin = false;
            bool haveSubmitted = false;

            {
                std::lock_guard<std::mutex> lk(mu);
                if (stopping || faulted) break;
                releaseHeldAsyncRepliesLocked();

                /* 查找尚未提交给 VPU 的最老帧 */
                for (auto &f : frames) {
                    if (!f.submitted && !f.emitted) {
                        submitSlot = vpuSlot;
                        submitAu = f.annexB;
                        submitToken = f.token;
                        break;
                    }
                }
                for (const auto &f : frames) {
                    if (f.submitted && !f.emitted) { haveSubmitted = true; break; }
                }
                if (finishWanted && submitSlot == UINT32_MAX && !haveSubmitted && frames.empty()) {
                    const uint64_t req = finishReq;
                    finishWanted = false;
                    finishReq = 0;
                    vpuDrainedForFin = false;
                    sendStatusReply(cc("dfin"), req, 0);
                } else if (finishWanted && submitSlot == UINT32_MAX && haveSubmitted && !vpuDrainedForFin) {
                    // Pictures come out in decode order, so the submitted ones
                    // complete on their own. Draining loses the references:
                    // after the resume VPU33 reports every picture up to the
                    // next key frame as corrupt, then stops. Only drain when
                    // nothing moves, and never before the first AV1 picture.
                    needDrainForFin = (cfg.hfiCodec != 4u || totalEmitted) &&
                        std::chrono::steady_clock::now() - lastProgress >= std::chrono::milliseconds(500);
                }
            }

            if (submitSlot != UINT32_MAX && !submitAu.empty()) {
                const int subRc = bridge.decSubmit(submitSlot, submitAu.data(), uint32_t(submitAu.size()), submitToken);
                if (subRc > 0) {
                    std::lock_guard<std::mutex> lk(mu);
                    for (auto &f : frames) {
                        if (f.token == submitToken) { f.submitted = true; break; }
                    }
                    lastProgress = std::chrono::steady_clock::now();
                    if (totalSubmitted == 0) firstSubmission = lastProgress;
                    ++totalSubmitted;
                    vpuDrainedForFin = false;
                } else if (subRc < 0) {
                    if (retryStartup(subRc)) continue;
                    std::lock_guard<std::mutex> lk(mu);
                    faulted = true;
                    break;
                }
            } else if (needDrainForFin) {
                if (vpuSlot != UINT32_MAX) {
                    bridge.decDrain(vpuSlot, true);
                    vpuDrainedForFin = true;
                }
            }

            answerAhead();
            while (armNext()) {}

            /* 轮询 VPU 输出事件（仅 1ms，避免阻塞编码会话） */
            X1EVtVpuDecPollResp ev{};
            int pr = (vpuSlot != UINT32_MAX) ? bridge.decPoll(vpuSlot, ev, haveSubmitted ? 1u : 0u) : -1;
            if (pr == 0) {
                /* A damaged unit may never deliver its visible frame. Return it as dropped. */
                std::lock_guard<std::mutex> lk(mu);
                for (const auto &f : frames) {
                    if (!f.hiddenSeen || std::chrono::steady_clock::now() - f.hiddenAt < std::chrono::milliseconds(500)) continue;
                    ev = {};
                    ev.token = f.token;
                    ev.raw_idx = UINT32_MAX;
                    ev.flags = X1E_VPU_DEC_POLL_DROPPED;
                    pr = 1;
                    break;
                }
            }
            if (pr > 0) {
                lastProgress = std::chrono::steady_clock::now();
                uint32_t dfl = 1u;
                bool matched = false;
                bool answered = false;
                bool intermediate = false;
                uint64_t syncReq = 0;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    for (auto &f : frames) {
                        if (f.token == ev.token) {
                            // VPU33 reports a NOSHOW event for each hidden
                            // reference of an AV1 temporal unit or a VP9
                            // superframe, then a visible frame with the SAME
                            // token. Only the last event completes the sample.
                            if (f.hiddenSeen + 1u < f.pictures && ev.status == 0 &&
                                ev.raw_idx == UINT32_MAX && (ev.pic_type & X1E_VPU_DEC_PIC_NOSHOW) &&
                                ev.flags == X1E_VPU_DEC_POLL_DROPPED) {
                                ++f.hiddenSeen;
                                f.hiddenAt = std::chrono::steady_clock::now();
                                intermediate = true;
                                break;
                            }
                            dfl = f.dfl;
                            matched = true;
                            answered = f.answered;
                            if (!(f.dfl & 1u) && !f.replied) syncReq = f.dfrmReq;
                            break;
                        }
                    }
                }
                if (intermediate) continue;
                Target target;
                if (direct) {
                    std::lock_guard<std::mutex> lk(mu);
                    if (ev.raw_idx < sizeof(targets) / sizeof(targets[0])) {
                        target = targets[ev.raw_idx];
                        targets[ev.raw_idx] = Target{};
                        --armedCount;
                    } else if (matched) {
                        for (const auto &f : frames)
                            if (f.token == ev.token && f.armed) ++spareCount;
                    }
                }
                const bool dropped = (ev.flags & X1E_VPU_DEC_POLL_DROPPED) != 0u || ev.raw_idx == 0xFFFFFFFFu;
                const bool doNotOutput = (dfl & 2u) != 0u;
                const int32_t err = ev.status || !matched || answered ? ev.status : std::exchange(lateErr, 0);
                if (!matched || err != 0 || dropped || doNotOutput) {
                    if (ev.raw_idx != 0xFFFFFFFFu) {
                        bridge.decEmit(clientId, 0u, vpuSlot, ev.raw_idx);
                    }
                    if (answered) {
                        if (err) lateErr = err;
                    } else if (matched) {
                        sendDemtAndWaitAck(ev.token, dfl, err, false, nullptr);
                    }
                } else {
                    int32_t emitErr = 0;
                    const bool have = target.surfaceId != 0u || askSurface(ev.token, target.surfaceId, target.dstUuid, emitErr);
                    const uint32_t copyTo = have && !target.direct ? target.surfaceId : 0u;
                    const bool emitted = bridge.decEmit(clientId, copyTo, vpuSlot, ev.raw_idx) && have;
                    if (have && !emitted) {
                        logSessionErr("decEmit failed cid=%u sid=%u slot=%u raw=%u (%ux%u str=%u uvOff=%u)",
                                      clientId, target.surfaceId, vpuSlot, ev.raw_idx, ev.width, ev.height, ev.stride, ev.uv_offset);
                        emitErr = -12912;
                    }
                    sendDemtAndWaitAck(ev.token, dfl, emitErr, emitted, target.dstUuid);
                }

                {
                    std::lock_guard<std::mutex> lk(mu);
                    for (auto it = frames.begin(); it != frames.end(); ++it) {
                        if (it->token == ev.token) {
                            if (syncReq) {
                                sendStatusReply(cc("dfrm"), syncReq, 0, true, 0u);
                            }
                            it->emitted = true;
                            it->acked = true;
                            frames.erase(it);
                            ++totalEmitted;
                            break;
                        }
                    }
                    releaseHeldAsyncRepliesLocked();
                }
                continue;
            } else if (!pr && !direct && (ev.flags & X1E_VPU_DEC_POLL_TARGETS)) {
                direct = true;
                continue;
            } else if (pr < 0) {
                if (retryStartup(pr)) continue;
                std::lock_guard<std::mutex> lk(mu);
                faulted = true;
                break;
            }

            std::unique_lock<std::mutex> lk(mu);
            // Some 4K AV1 streams return every input buffer without ever
            // starting the output port. At the async credit limit the guest
            // cannot send more samples. Fail this session, not the whole VPU.
            // Only check after an empty poll, never while delivering a frame.
            if (!stopping && cfg.hfiCodec == 4u && !totalEmitted && totalSubmitted &&
                (finishWanted || totalSubmitted >= kAsyncReplyCap ||
                 (!frames.empty() && !(frames.front().dfl & 1u))) &&
                std::chrono::steady_clock::now() - firstSubmission >= std::chrono::seconds(2)) {
                logSessionErr("AV1 no first output cid=%u %ux%u queued=%zu",
                              clientId, cfg.width, cfg.height, frames.size());
                faulted = true;
                break;
            }
            if (!stopping && !faulted) {
                // After an empty poll there is no outstanding picture to
                // collect. decSubmit pumps pending firmware messages on resume.
                if (frames.empty()) {
                    cv.wait(lk, [&] { return stopping || faulted || finishWanted || !frames.empty(); });
                } else if (!haveSubmitted) {   // the poll has waited otherwise
                    cv.wait_for(lk, std::chrono::milliseconds(1));
                }
            }
        }

        /* 退出前：先释放 VPU 会话，再对未完成帧发送终态 Demt(-12911, inf=3)，最后才回包 dinv */
        uint32_t closeSlot = UINT32_MAX;
        {
            std::lock_guard<std::mutex> lk(mu);
            closeSlot = vpuSlot;
            vpuSlot = UINT32_MAX;
        }
        if (closeSlot != UINT32_MAX) {
            bridge.decClose(closeSlot);
        }

        while (true) {
            AuItem item;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (frames.empty()) break;
                item = frames.front();
                frames.pop_front();
            }
            if (!(item.dfl & 1u) && !item.replied) {
                sendStatusReply(cc("dfrm"), item.dfrmReq, kVtInvCancelled, true, 0u);
            } else if ((item.dfl & 1u) && !item.replied) {
                sendStatusReply(cc("dfrm"), item.dfrmReq, kVtInvCancelled, true, 1u);
            } else if (!item.answered) {
                sendDemtAndWaitAck(item.token, item.dfl | 1u, kVtInvCancelled, false, nullptr);
            }
        }

        uint64_t finReqCopy = 0;
        uint64_t invReqCopy = 0;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (finishWanted) { finReqCopy = finishReq; finishWanted = false; finishReq = 0; }
            if (invalidatePending) { invReqCopy = invalidateReq; invalidatePending = false; invalidateReq = 0; }
            workerRunning = false;
        }
        if (finReqCopy) sendStatusReply(cc("dfin"), finReqCopy, kVtInvCancelled);
        if (invReqCopy) sendStatusReply(cc("dinv"), invReqCopy, 0);
        cv.notify_all();
    }

public:
    DecoderSession(uint32_t cid, int32_t p, const uint8_t *u, uint32_t c, IDecBridge &b)
        : clientId(cid), pid(p), codec(c), bridge(b) {
        memcpy(uuid, u, 16);
    }

    ~DecoderSession() {
        stopSession();
    }

    void onGuestReply(const WireHeader &h, const uint8_t *msg, uint32_t len,
                      const uint32_t *surfIds, uint32_t surfCount) {
        int32_t err = -12912;
        WireParam pErr, pUui;
        if (findParam(msg, len, cc(",err"), pErr) && pErr.size >= 4) {
            err = int32_t(be32(pErr.value));
        }
        uint8_t uui[16]{};
        bool hasUui = findParam(msg, len, cc(",uui"), pUui) && pUui.type == cc("=uui") && pUui.size == 16;
        if (hasUui) memcpy(uui, pUui.value, 16);

        std::lock_guard<std::mutex> lk(mu);
        if (waitReply.waiting && waitReply.type == h.type && waitReply.reqId == h.request) {
            waitReply.done = true;
            waitReply.err = err;
            if (h.type == cc("Dbuf") && err == 0 && surfCount >= 1 && surfIds[0] != 0 && hasUui) {
                waitReply.surfaceId = surfIds[0];
                memcpy(waitReply.dstUuid, uui, 16);
            } else if (h.type == cc("Dbuf") && err == 0) {
                waitReply.err = -12912;
            }
            cv.notify_all();
        }
    }

    void handleMessage(const WireHeader &h, const uint8_t *msg, uint32_t len) {
        if (h.type == cc("dsta")) {
            DecStreamConfig parsed{};
            const char *why = "unknown";
            if (!parseFdsParam(msg, len, codec, parsed, &why)) {
                logSessionErr("dsta cid=%u pid=%d codec=%08x parseFdsParam failed: %s",
                              clientId, pid, codec, why);
                sendStatusReply(h.type, h.request, -12900);
                return;
            }
            X1EVtVpuDecOpenReq req{};
            req.codec        = parsed.hfiCodec;
            req.width        = parsed.width;
            req.height       = parsed.height;
            req.coded_w      = parsed.codedW;
            req.coded_h      = parsed.codedH;
            req.bit_depth    = parsed.bitDepth;
            req.profile      = parsed.hfiProfile;
            req.level        = parsed.hfiLevel;
            req.tier         = parsed.hfiTier;
            req.color_info   = parsed.colorInfo;
            req.decode_order = X1E_VPU_DEC_ORDER_DECODE | X1E_VPU_DEC_ORDER_DIRECT;

            uint32_t slot = UINT32_MAX;
            if (!bridge.decOpen(req, slot)) {
                logSessionErr("dsta cid=%u pid=%d decOpen failed codec=%u %ux%u",
                              clientId, pid, req.codec, req.width, req.height);
                sendStatusReply(h.type, h.request, -12900);
                return;
            }

            {
                std::lock_guard<std::mutex> lk(mu);
                cfg = std::move(parsed);
                vpuSlot = slot;
                started = true;
                workerRunning = true;
                workerThread = std::thread(&DecoderSession::workerLoop, this, req);
            }

            // Laid out as the decoder writes them (Linux iris_buffer.c, the NV12 and P010 layouts), it needs no copy.
            // The extended pixels make room for its whole blocks. After UniXNU-xiaomipad8pro VideoZeroCopy.h
            // (Copyright (c) 2026 Leo Zhang, BSD-2-Clause-Patent).
            const uint32_t sample = cfg.bitDepth == 10u ? 2u : 1u, align = 128u * sample;
            const uint32_t wantW = std::max(cfg.codedW, cfg.width), rows = (std::max(cfg.codedH, cfg.height) + 31u) & ~31u;
            const auto stride = [&](uint32_t w) { return (w * sample + align - 1u) & ~(align - 1u); };
            NSDictionary *pba = @{
                @"Width" : @(cfg.width),
                @"Height" : @(cfg.height),
                @"PixelFormatType" : @[@(cfg.pixelFormatFourcc())],
                @"BytesPerRowAlignment" : @(align),
                @"PlaneAlignment" : @(4096),
                @"ExtendedPixelsBottom" : @(rows - cfg.height),
                @"ExtendedPixelsRight" : @(stride(wantW) > stride(cfg.width) ? wantW - cfg.width : 0u),
                @"IOSurfaceProperties" : @{},
            };
            WireBuilder wp(cc("Dpba"), 0, uuid, 0);
            wp.plist(cc(",pba"), pba);
            bridge.sendToGuest(clientId, wp.buf.data(), uint32_t(wp.buf.size()));

            sendStatusReply(h.type, h.request, 0);
            return;
        }

        if (h.type == cc("dcan")) {
            DecStreamConfig cand{};
            const bool valid = parseFdsParam(msg, len, codec, cand);
            std::lock_guard<std::mutex> lk(mu);
            const bool can = started && !stopping && !faulted && valid && cfg.sameParams(cand);
            WireBuilder w(h.type, kFlagReply, uuid, h.request);
            w.s32(cc(",err"), 0);
            w.s32(cc(",can"), can ? 1 : 0);
            bridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()));
            return;
        }

        if (h.type == cc("dfrm")) {
            WireParam pFrm, pDfl, pSbf, pFop;
            int64_t token = 0;
            uint32_t dfl = 0;
            if (!findParam(msg, len, cc(",frm"), pFrm) || pFrm.size != 8 ||
                !findParam(msg, len, cc(",dfl"), pDfl) || pDfl.size != 4 ||
                !findParam(msg, len, cc(",sbf"), pSbf) || pSbf.type != cc("=sbf") ||
                findParam(msg, len, cc(",fop"), pFop)) {
                sendStatusReply(h.type, h.request, -12902, true, 0u);
                return;
            }
            token = int64_t(be64(pFrm.value));
            dfl = be32(pDfl.value);
            if (dfl & ~15u) {
                sendStatusReply(h.type, h.request, -12902, true, 0u);
                return;
            }

            Atom sbuf, sdat, fdsc;
            const uint8_t *at = pSbf.value, *end = pSbf.value + pSbf.size;
            bool gotSbuf = false;
            while (nextAtom(at, end, sbuf)) {
                if (sbuf.type == cc("sbuf")) { gotSbuf = true; break; }
            }
            if (!gotSbuf) { sendStatusReply(h.type, h.request, -12902, true, 0u); return; }

            bool gotSdat = false, protectedSample = false, gotFdsc = false;
            const uint8_t *sa = sbuf.body, *se = sbuf.body + sbuf.size;
            Atom a;
            while (nextAtom(sa, se, a)) {
                if (a.type == cc("sdat")) { sdat = a; gotSdat = true; }
                else if (a.type == cc("crpt") || a.type == cc("kdcr")) protectedSample = true;
                else if (a.type == cc("fdsc")) { fdsc = a; gotFdsc = true; }
            }
            if (!gotSdat || protectedSample) {
                sendStatusReply(h.type, h.request, -12900, true, 0u);
                return;
            }

            std::lock_guard<std::mutex> lk(mu);
            if (!started || stopping || faulted || frames.size() >= kMaxCredits) {
                ++rejectLogCount;
                if (rejectLogCount <= 3u || (rejectLogCount % 200u) == 0u) {
                    logSessionErr("dfrm reject state started=%d stop=%d fault=%d q=%zu cnt=%u",
                                  started ? 1 : 0, stopping ? 1 : 0, faulted ? 1 : 0,
                                  frames.size(), rejectLogCount);
                }
                sendStatusReply(h.type, h.request, -12903, true, 0u);
                return;
            }
            if (gotFdsc) {
                DecStreamConfig inc{};
                if (!parseSampleFdsc(fdsc.body, fdsc.size, codec, inc) || !cfg.sameParams(inc)) {
                    logSessionErr("dfrm reject fdsc");
                    sendStatusReply(h.type, h.request, -12903, true, 0u);
                    return;
                }
            }
            for (const auto &f : frames) {
                if (f.token == uint64_t(token)) {
                    logSessionErr("dfrm reject dup token %lld", (long long)token);
                    sendStatusReply(h.type, h.request, -12903, true, 0u);
                    return;
                }
            }

            AuItem item{};
            item.token = uint64_t(token);
            item.dfl = dfl;
            item.dfrmReq = h.request;
            const bool needPrefix = !firstAuSubmitted;
            if (!normalizeAuToAnnexB(sdat.body, sdat.size, cfg, needPrefix, item.annexB, item.pictures)) {
                logSessionErr("dfrm reject normalize len=%u nalLen=%u", sdat.size, cfg.nalLenSize);
                sendStatusReply(h.type, h.request, -12902, true, 0u);
                return;
            }
            firstAuSubmitted = true;

            const bool isAsync = (dfl & 1u) != 0u;
            const bool canReplyNow = isAsync && (countLiveAsyncRepliesLocked() < kAsyncReplyCap);
            if (canReplyNow) {
                item.replied = true;
            }
            frames.push_back(std::move(item));
            if (canReplyNow) {
                sendStatusReply(h.type, h.request, 0, true, 1u);
            }
            cv.notify_all();
            return;
        }

        if (h.type == cc("dfin")) {
            std::lock_guard<std::mutex> lk(mu);
            if (!started || stopping || faulted) {
                sendStatusReply(h.type, h.request, -12903);
                return;
            }
            if (frames.empty()) {
                sendStatusReply(h.type, h.request, 0);
                return;
            }
            finishWanted = true;
            finishReq = h.request;
            cv.notify_all();
            return;
        }

        if (h.type == cc("dinv")) {
            bool joinDirectly = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                if (!workerRunning) {
                    joinDirectly = true;
                } else {
                    stopping = true;
                    invalidatePending = true;
                    invalidateReq = h.request;
                    cv.notify_all();
                }
            }
            if (joinDirectly) {
                if (vpuSlot != UINT32_MAX) {
                    bridge.decClose(vpuSlot);
                    vpuSlot = UINT32_MAX;
                }
                sendStatusReply(h.type, h.request, 0);
            }
            return;
        }

        if (h.type == cc("dsup")) {
            NSDictionary *sup = @{
                @"UsingHardwareAcceleratedVideoDecoder" : @{
                    @"PropertyType" : @"Boolean",
                    @"ReadWriteStatus" : @"ReadOnly",
                }
            };
            WireBuilder w(h.type, kFlagReply, uuid, h.request);
            w.s32(cc(",err"), 0);
            w.plist(cc(",sup"), sup);
            bridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()));
            return;
        }

        if (h.type == cc("dcop")) {
            WireParam pKey;
            id k = (findParam(msg, len, cc(",key"), pKey) && pKey.type == cc("=pls"))
                ? nsObjectFromBplist(pKey.value, pKey.size) : nil;
            if ([k isKindOfClass:[NSString class]] &&
                [(NSString *)k isEqualToString:@"UsingHardwareAcceleratedVideoDecoder"]) {
                std::lock_guard<std::mutex> lk(mu);
                WireBuilder w(h.type, kFlagReply, uuid, h.request);
                w.s32(cc(",err"), 0);
                w.plist(cc(",val"), @(started && !stopping && !faulted));
                bridge.sendToGuest(clientId, w.buf.data(), uint32_t(w.buf.size()));
            } else {
                sendStatusReply(h.type, h.request, -12900);
            }
            return;
        }

        if (h.type == cc("dset") || h.type == cc("dmul") || h.type == cc("dsts") || h.type == cc("dtil")) {
            sendStatusReply(h.type, h.request, -12900);
            return;
        }
    }

    void stopSession() {
        {
            std::lock_guard<std::mutex> lk(mu);
            stopping = gone = true;
            cv.notify_all();
        }
        if (workerThread.joinable()) {
            workerThread.join();
        }
        if (vpuSlot != UINT32_MAX) {
            bridge.decClose(vpuSlot);
            vpuSlot = UINT32_MAX;
        }
    }
};

static inline NSArray *buildDecoderInventory() {
    NSDictionary *hevcSupport = @{
        @"VTIsHardwareAccelerated" : @YES,
        @"VTMaxDecodeLevel" : @(183),
        @"VTMaxPlaybackLevel" : @(183),
    };
    NSDictionary *avcSupport = @{
        @"VTIsHardwareAccelerated" : @YES,
        @"VTMaxDecodeLevel" : @(60),
        @"VTMaxPlaybackLevel" : @(60),
    };
    NSDictionary *vp9Support = @{
        @"VTIsHardwareAccelerated" : @YES,
    };
    NSDictionary *av1Support = @{
        @"VTIsHardwareAccelerated" : @YES,
    };
    return @[
        @{
            @"VTCodecType" : @[@"hvc1"],
            @"CMClassImplementationName" : @"X1E Paravirt HEVC Decoder",
            @"IsPreferredInternalPlugin" : @NO,
            @"VTRating" : @(400),
            @"CMClassImplementationID" : @"com.x1e.videotoolbox.videodecoder.hevc",
            @"VTDecoderCapabilities" : @{
                @"VTSupportedProfiles" : @[@(1), @(2)],
                @"VTPerProfileSupport" : @{
                    @"1" : hevcSupport,
                    @"2" : hevcSupport,
                },
            },
        },
        @{
            @"VTCodecType" : @[@"avc1"],
            @"CMClassImplementationName" : @"X1E Paravirt AVC Decoder",
            @"IsPreferredInternalPlugin" : @NO,
            @"VTRating" : @(400),
            @"CMClassImplementationID" : @"com.x1e.videotoolbox.videodecoder.avc",
            @"VTDecoderCapabilities" : @{
                @"VTSupportedProfiles" : @[@(66), @(77), @(100)],
                @"VTPerProfileSupport" : @{
                    @"66" : avcSupport,
                    @"77" : avcSupport,
                    @"100" : avcSupport,
                },
            },
        },
        @{
            @"VTCodecType" : @[@"vp09"],
            @"CMClassImplementationName" : @"X1E Paravirt VP9 Decoder",
            @"IsPreferredInternalPlugin" : @NO,
            @"VTRating" : @(400),
            @"CMClassImplementationID" : @"com.x1e.videotoolbox.videodecoder.vp9",
            @"VTDecoderCapabilities" : @{
                @"VTSupportedProfiles" : @[@(0), @(2)],
                @"VTPerProfileSupport" : @{
                    @"0" : vp9Support,
                    @"2" : vp9Support,
                },
            },
        },
        @{
            @"VTCodecType" : @[@"av01"],
            @"CMClassImplementationName" : @"X1E Paravirt AV1 Decoder",
            @"IsPreferredInternalPlugin" : @NO,
            @"VTRating" : @(400),
            @"CMClassImplementationID" : @"com.x1e.videotoolbox.videodecoder.av1",
            @"VTDecoderCapabilities" : @{
                @"VTSupportedProfiles" : @[@(0)],
                @"VTPerProfileSupport" : @{
                    @"0" : av1Support,
                },
            },
        },
    ];
}

static inline NSDictionary *buildDecoderCapabilities(uint32_t codec) {
    if (codec == cc("hvc1")) {
        NSDictionary *s = @{
            @"VTIsHardwareAccelerated" : @YES,
            @"VTMaxDecodeLevel" : @(183),
            @"VTMaxPlaybackLevel" : @(183),
        };
        return @{
            @"VTSupportedProfiles" : @[@(1), @(2)],
            @"VTPerProfileSupport" : @{@"1" : s, @"2" : s},
        };
    }
    if (codec == cc("avc1")) {
        NSDictionary *s = @{
            @"VTIsHardwareAccelerated" : @YES,
            @"VTMaxDecodeLevel" : @(60),
            @"VTMaxPlaybackLevel" : @(60),
        };
        return @{
            @"VTSupportedProfiles" : @[@(66), @(77), @(100)],
            @"VTPerProfileSupport" : @{@"66" : s, @"77" : s, @"100" : s},
        };
    }
    if (codec == cc("vp09")) {
        NSDictionary *s = @{@"VTIsHardwareAccelerated" : @YES};
        return @{
            @"VTSupportedProfiles" : @[@(0), @(2)],
            @"VTPerProfileSupport" : @{@"0" : s, @"2" : s},
        };
    }
    if (codec == cc("av01")) {
        NSDictionary *s = @{@"VTIsHardwareAccelerated" : @YES};
        return @{
            @"VTSupportedProfiles" : @[@(0)],
            @"VTPerProfileSupport" : @{@"0" : s},
        };
    }
    return nil;
}

} /* namespace x1e_vt_dec */
