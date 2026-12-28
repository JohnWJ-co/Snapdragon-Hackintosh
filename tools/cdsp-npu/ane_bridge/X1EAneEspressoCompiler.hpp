/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAneEspressoCompiler.hpp: Direct Espresso (.espresso.net + .espresso.weights)
 * to Hexagon NPU EXEC_GRAPH compiler with VTCM liveness allocation and multi-configuration
 * SubProc compilation sharing one quantized/dequantized weight buffer on CDSP.
 */
#pragma once

#include "X1EAneCore.hpp"
#include "X1EAneEspressoCpu.hpp"

#include <climits>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace x1e_ane {

namespace esp_detail {

struct EspBlobSlice {
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct EspWeightsArchive {
    NSData *data = nil;
    const uint8_t *base = nullptr;
    size_t len = 0;
    std::unordered_map<uint32_t, EspBlobSlice> blobs;

    bool load(NSString *path, std::string &err) {
        blobs.clear();
        data = nil;
        base = nullptr;
        len = 0;
        if (!path || path.length == 0) {
            err = "empty weights path";
            return false;
        }
        NSError *nsErr = nil;
        data = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:&nsErr];
        if (!data || data.length < 8) {
            err = "failed to read weights file";
            return false;
        }
        base = static_cast<const uint8_t *>(data.bytes);
        len = static_cast<size_t>(data.length);

        uint64_t num_blobs = 0;
        memcpy(&num_blobs, base, sizeof(num_blobs));
        if (num_blobs > 1000000ULL || 8ULL + num_blobs * 16ULL > len) {
            err = "corrupt espresso weights header";
            return false;
        }

        uint64_t cursor = 8ULL + num_blobs * 16ULL;
        for (uint64_t i = 0; i < num_blobs; ++i) {
            const uint8_t *ent = base + 8ULL + i * 16ULL;
            uint32_t bid = 0;
            uint64_t bsz = 0;
            memcpy(&bid, ent, 4);
            memcpy(&bsz, ent + 8, 8);
            if (cursor + bsz > len) {
                err = "espresso weights blob exceeds EOF";
                return false;
            }
            blobs[bid] = {cursor, bsz};
            cursor += bsz;
        }
        return true;
    }

    const uint8_t *get_blob(uint32_t bid, uint64_t &out_sz) const {
        auto it = blobs.find(bid);
        if (it == blobs.end()) return nullptr;
        out_sz = it->second.size;
        return base + it->second.offset;
    }
};

static inline uint32_t json_u32(NSDictionary *d, NSString *k, uint32_t def = 0u) {
    id v = d[k];
    if (!v || [v isKindOfClass:[NSNull class]]) return def;
    if ([v isKindOfClass:[NSNumber class]]) return [v unsignedIntValue];
    return def;
}

static inline int32_t json_i32(NSDictionary *d, NSString *k, int32_t def = 0) {
    id v = d[k];
    if (!v || [v isKindOfClass:[NSNull class]]) return def;
    if ([v isKindOfClass:[NSNumber class]]) return [v intValue];
    return def;
}

static inline std::vector<std::string> split_comma_names(id val) {
    std::vector<std::string> out;
    if ([val isKindOfClass:[NSString class]]) {
        std::string s = [val UTF8String];
        size_t pos = 0;
        while (pos < s.size()) {
            size_t nxt = s.find(',', pos);
            std::string tok = (nxt == std::string::npos) ? s.substr(pos) : s.substr(pos, nxt - pos);
            tok = trim(tok);
            if (!tok.empty()) out.push_back(tok);
            if (nxt == std::string::npos) break;
            pos = nxt + 1;
        }
    } else if ([val isKindOfClass:[NSArray class]]) {
        for (id item in (NSArray *)val) {
            if ([item isKindOfClass:[NSString class]]) {
                std::string tok = trim([item UTF8String]);
                if (!tok.empty()) out.push_back(tok);
            }
        }
    }
    return out;
}

static inline std::array<uint32_t, 4> shape_dict_to_nchw(NSDictionary *sd) {
    uint32_t n = std::max<uint32_t>(1u, json_u32(sd, @"n", 1u));
    uint32_t k = std::max<uint32_t>(1u, json_u32(sd, @"k", 1u));
    uint32_t h = std::max<uint32_t>(1u, json_u32(sd, @"h", 1u));
    uint32_t w = std::max<uint32_t>(1u, json_u32(sd, @"w", 1u));
    return {n, k, h, w};
}

} // namespace esp_detail

enum class EspOpType {
    Conv,
    Pool,
    Transpose,
    Elementwise,
    Activation,
    Upsample,
    Concat,
    LoadConst,
    Slice,
    Reshape,
    Reduce,
    BatchNorm,
    InnerProduct,
    Softmax,
    Pad,
    MatMul,
    ZeroInsert, /* spreads the rows and columns sy and sx apart, for a deconvolution */
};

struct EspLayerDesc {
    EspOpType op = EspOpType::Conv;
    std::string name;
    std::vector<std::string> bottoms;
    std::vector<std::string> tops;

    /* Conv fields */
    uint32_t Ci = 0u, Co = 0u, Nx = 1u, Ny = 1u;
    uint32_t sx = 1u, sy = 1u, groups = 1u;
    uint32_t pl = 0u, pr = 0u, pt = 0u, pb = 0u;
    uint32_t pad_mode = 0u;
    uint8_t fused_act = X1E_NPU_ACT_NONE;
    bool wt_kw_padded = false;
    bool a_prepacked = false;
    bool ig3 = false;
    bool qf32 = false;
    bool has_bias = false;
    uint32_t wt_off = 0u, wt_bytes = 0u;
    uint32_t bias_off = 0u, bias_bytes = 0u;
    uint32_t wd4[4] = {1u, 1u, 1u, 1u};
    std::vector<float> raw_wvals; /* kept temporarily for optional A_PREPACKED on static shapes */
    std::vector<float> raw_bvals; /* kept temporarily for batchnorm fusion */

    /* Pad fields; pl/pr/pt/pb above */
    uint32_t pad_kind = X1E_NPU_PAD_CONST;
    float pad_value = 0.0f;

    /* Pool fields */
    uint32_t avg_or_max = 1u;
    uint32_t top_shape_style = 0u;
    uint32_t global_pooling = 0u;

    /* Transpose fields (perm in NCHW: out[d] = in[perm[d]]) */
    uint32_t perm[4] = {0u, 1u, 2u, 3u};

    /* Elementwise / Activation / Upsample fields */
    /* Ours: 0=ADD, 1=MUL, 2=SUB, 3=DIV, 22=MIN, 23=MAX of two tensors; with one input 0, 1 and 25=MAX take ew_alpha,
     * 12=RSQRT, 106=GE 0, 119=CLIP. Espresso's own numbers are mapped to these while parsing. */
    uint32_t ew_op = 0u;
    float ew_alpha = 1.0f;
    float ew_beta = 0.0f;
    float ew_eps = 1e-6f;
    uint32_t act_mode = 0u;   /* Espresso mode: 0=RELU, 3=SIGMOID, 6=LINEAR; internal 99=SILU, 100+X1E_NPU_ACT_* */
    float act_alpha = 1.0f;
    float act_beta = 0.0f;
    uint32_t ups_mode = 1u;   /* Espresso mode: 1=bilinear, 0=nearest */
    uint32_t ups_sx = 2u, ups_sy = 2u;
    uint32_t ups_align_corners = 0u;
    bool ups_use_frac = false;
    float ups_frac_sx = 1.0f, ups_frac_sy = 1.0f;

    /* LoadConst / Slice / Reshape / Concat / Reduce / BatchNorm fields */
    uint32_t lc_shape[4] = {1u, 1u, 1u, 1u};
    uint32_t slice_dim = 1u;
    uint32_t slice_start = 0u, slice_end = 0u;
    uint32_t slice_part = 0u, slice_parts = 0u; /* the slice_part-th of slice_parts equal pieces, instead of start and end */
    uint32_t slice_trim = 0u; /* or everything between slice_start and this many before the end */
    int32_t reshape_dst[4] = {0, 0, 0, 0};
    enum class Nd { None, Expand, Squeeze, Flatten } nd = Nd::None; /* a reshape given by axes, for any input shape */
    uint32_t nd_rank = 4u;
    std::vector<int32_t> nd_axes; /* empty: squeeze every unit dimension */
    uint32_t concat_dim = 1u;
    uint32_t red_mode = X1E_NPU_RED_SUM;
    uint32_t red_dim = 1u, red_dims = 1u; /* first reduced dimension and how many follow it */
    uint32_t sm_dim = 1u;
    bool trans_x = false, trans_y = false;
    uint32_t bn_C = 0u;
    uint32_t bn_scale_off = 0u, bn_scale_bytes = 0u;
    uint32_t bn_shift_off = 0u, bn_shift_bytes = 0u;
    std::vector<float> bn_scale_f32;
    std::vector<float> bn_shift_f32;
    bool eliminated = false;
};

static constexpr uint32_t kX1eEspCompilerVer = 10u;
static constexpr uint32_t kX1eEspDequantVer  = 1u;
static constexpr uint32_t kX1eEspLayoutVer   = 11u;

struct EspressoDynamicPlan {
    std::mutex mu;
    bool has_configurations = false;
    std::string net_path;
    uint64_t content_hash = 0u;
    std::vector<EspLayerDesc> layers;
    std::vector<std::string> in_names;
    std::vector<std::string> out_names;
    std::vector<SurfaceLayout> in_layouts, out_layouts;
    std::vector<std::array<uint32_t, 4>> default_in_shapes;
    using Shapes = std::vector<std::array<uint32_t, 4>>;
    std::vector<Shapes> configuration_shapes;
    std::unordered_map<uint32_t, uint32_t> compiled_procs;
    static constexpr size_t kMaxProcs = 64u;
};

namespace esp_detail {

static inline bool read_inline_or_blob_f32(NSDictionary *layer,
                                            NSString *blobKey,
                                            const EspWeightsArchive &wtArch,
                                            uint32_t expect_elms,
                                            std::vector<float> &out,
                                            std::string &err) {
    if (layer[blobKey]) {
        uint32_t bid = json_u32(layer, blobKey, 0u);
        uint64_t bsz = 0u;
        const uint8_t *ptr = wtArch.get_blob(bid, bsz);
        if (!ptr) {
            err = std::string("missing blob ") + [blobKey UTF8String] + "=" + std::to_string(bid);
            return false;
        }
        /* Some layers leave room for three times as many values behind the real ones. */
        if (bsz == (uint64_t)expect_elms * 4ULL || bsz == (uint64_t)expect_elms * 16ULL) {
            out.resize(expect_elms);
            memcpy(out.data(), ptr, (size_t)expect_elms * 4u);
            return true;
        }
        if (bsz == (uint64_t)expect_elms * 2ULL) {
            out.resize(expect_elms);
            const uint16_t *u16 = reinterpret_cast<const uint16_t *>(ptr);
            for (uint32_t i = 0u; i < expect_elms; ++i) out[i] = f16_bits_to_f32(u16[i]);
            return true;
        }
        err = std::string("blob ") + [blobKey UTF8String] + " size mismatch: got " +
              std::to_string(bsz) + " expect_elms=" + std::to_string(expect_elms);
        return false;
    }
    return false;
}

// `deconv`: Espresso stores a deconvolution as [in][out/groups][y][x]; turn it into the convolution that gives the same result.
static inline bool extract_conv_weights_and_bias(NSDictionary *own, NSDictionary *layer, bool deconv, uint32_t dy, uint32_t dx,
                                                 const EspWeightsArchive &wtArch,
                                                 WtDedupState &wt_dedup,
                                                 EspLayerDesc &desc,
                                                 std::string &err) {
    const uint32_t Ci = desc.Ci, Co = desc.Co, groups = desc.groups ? desc.groups : 1u;
    if (Ci == 0u || Co == 0u || (Ci % groups) != 0u || (Co % groups) != 0u) {
        err = "invalid conv channels/groups";
        return false;
    }
    const uint32_t Ci_g = Ci / groups;
    const uint64_t expect_w = (uint64_t)Co * Ci_g * desc.Ny * desc.Nx;
    std::vector<float> wvals;

    NSDictionary *wdict = [layer[@"weights"] isKindOfClass:[NSDictionary class]] ? layer[@"weights"] : nil;
    if (layer[@"quantization_lut_weights_blob"] && layer[@"quantization_ranges_blob"]) {
        uint32_t lut_bid = json_u32(layer, @"quantization_lut_weights_blob", 0u);
        uint32_t rng_bid = json_u32(layer, @"quantization_ranges_blob", 0u);
        uint64_t lut_sz = 0u, rng_sz = 0u;
        const uint8_t *qlut = wtArch.get_blob(lut_bid, lut_sz);
        const uint8_t *qrng = wtArch.get_blob(rng_bid, rng_sz);
        if (!qlut || !qrng || lut_sz != expect_w || rng_sz != (uint64_t)Co * 8ULL) {
            err = "LUT8 weight blob size mismatch";
            return false;
        }
        const float *mins = reinterpret_cast<const float *>(qrng);
        const float *maxs = mins + Co;
        wvals.resize((size_t)expect_w);
        const uint64_t per_oc = expect_w / Co;
        for (uint32_t oc = 0u; oc < Co; ++oc) {
            const float lo = mins[oc];
            const float scale = (maxs[oc] - lo) * (1.0f / 255.0f);
            const uint8_t *src = qlut + (size_t)oc * per_oc;
            float *dst = wvals.data() + (size_t)oc * per_oc;
            for (uint64_t k = 0u; k < per_oc; ++k) {
                dst[k] = lo + (float)src[k] * scale;
            }
        }
    } else if ([wdict[@"W_U8"] isKindOfClass:NSArray.class]) {
        NSArray *wu8 = wdict[@"W_U8"];
        NSArray *qs = wdict[@"per_ch_qscale"];
        NSArray *qb = wdict[@"per_ch_qbias"];
        if (![wu8 isKindOfClass:[NSArray class]] || wu8.count != expect_w ||
            ![qs isKindOfClass:[NSArray class]] || qs.count != Co ||
            ![qb isKindOfClass:[NSArray class]] || qb.count != Co) {
            err = "W_U8 inline weight size mismatch";
            return false;
        }
        wvals.resize((size_t)expect_w);
        const uint64_t per_oc = expect_w / Co;
        for (uint32_t oc = 0u; oc < Co; ++oc) {
            const float sc = [qs[oc] floatValue];
            const float zr = [qb[oc] floatValue];
            float *dst = wvals.data() + (size_t)oc * per_oc;
            for (uint64_t k = 0u; k < per_oc; ++k) {
                dst[k] = sc * [wu8[(NSUInteger)((uint64_t)oc * per_oc + k)] floatValue] + zr;
            }
        }
    } else if (layer[@"blob_weights_f16"]) {
        if (!read_inline_or_blob_f32(layer, @"blob_weights_f16", wtArch, (uint32_t)expect_w, wvals, err)) return false;
    } else if (layer[@"blob_weights"]) {
        if (!read_inline_or_blob_f32(layer, @"blob_weights", wtArch, (uint32_t)expect_w, wvals, err)) return false;
    } else if (wdict[@"W_f32_compressed_f16"]) {
        if (!read_inline_or_blob_f32(wdict, @"W_f32_compressed_f16", wtArch, (uint32_t)expect_w, wvals, err)) return false;
    } else if (NSString *key = wdict[@"W_S8"] ? @"W_S8" : wdict[@"W_U6"] ? @"W_U6" : @"W_U8"; [wdict[key] isKindOfClass:NSNumber.class]) {
        uint64_t size = 0u, lut_size = 0u;
        const uint8_t *codes = wtArch.get_blob([wdict[key] unsignedIntValue], size);
        const uint8_t *lut = [wdict[@"lut_to_float32"] isKindOfClass:NSNumber.class]
            ? wtArch.get_blob([wdict[@"lut_to_float32"] unsignedIntValue], lut_size) : nullptr;
        std::vector<float> qscale, qbias;
        const bool six = wdict[@"W_U6"] && !wdict[@"W_S8"];
        if (!codes || (six ? size * 8u < expect_w * 6u : size != expect_w) || (deconv && groups != 1u)) {
            err = "weight size mismatch in " + desc.name;
            return false;
        }
        std::vector<uint8_t> unpacked;
        if (six) { // four codes in three bytes, the first in the highest bits
            unpacked.resize((size_t)expect_w);
            for (uint64_t k = 0u; k < expect_w; ++k) {
                const uint64_t bit = k * 6u, at = bit / 8u;
                const uint32_t two = uint32_t(codes[at]) << 8 | (at + 1u < size ? codes[at + 1u] : 0u);
                unpacked[k] = two >> (10u - bit % 8u) & 63u;
            }
            codes = unpacked.data();
        }
        wvals.resize((size_t)expect_w);
        const uint64_t kernel = uint64_t(desc.Ny) * desc.Nx, per_oc = expect_w / Co;
        auto channel = [&](uint64_t k) { return deconv ? k / kernel % Co : k / per_oc; };
        if (lut && lut_size == (six ? 256u : 1024u)) {
            for (uint64_t k = 0u; k < expect_w; ++k) memcpy(&wvals[k], lut + codes[k] * 4u, 4u);
        } else if (!six && read_inline_or_blob_f32(wdict, @"per_ch_qscale", wtArch, Co, qscale, err) &&
                   read_inline_or_blob_f32(wdict, @"per_ch_qbias", wtArch, Co, qbias, err)) {
            for (uint64_t k = 0u; k < expect_w; ++k) {
                const float code = wdict[@"W_S8"] ? float(int8_t(codes[k])) : float(codes[k]);
                wvals[k] = qscale[channel(k)] * code + qbias[channel(k)];
            }
        } else {
            err = "unsupported conv weight encoding in " + desc.name;
            return false;
        }
    } else {
        err = "unsupported conv weight encoding in " + desc.name;
        return false;
    }
    if (deconv) {
        const uint32_t Co_g = Co / groups, ky = desc.Ny, kx = desc.Nx;
        std::vector<float> turned(wvals.size());
        for (uint32_t oc = 0u; oc < Co; ++oc)
            for (uint32_t i = 0u; i < Ci_g; ++i)
                for (uint32_t k = 0u; k < ky * kx; ++k)
                    turned[(size_t(oc) * Ci_g + i) * ky * kx + k] =
                        wvals[(size_t(oc / Co_g * Ci_g + i) * Co_g + oc % Co_g) * ky * kx + (ky * kx - 1u - k)];
        wvals.swap(turned);
    }
    if (dy > 1u || dx > 1u) {
        const uint32_t ky = (desc.Ny - 1u) * dy + 1u, kx = (desc.Nx - 1u) * dx + 1u;
        const size_t planes = size_t(Co) * Ci_g;
        std::vector<float> spread(planes * ky * kx, 0.0f);
        for (size_t p = 0u; p < planes; ++p)
            for (uint32_t y = 0u; y < desc.Ny; ++y)
                for (uint32_t x = 0u; x < desc.Nx; ++x)
                    spread[(p * ky + y * dy) * kx + x * dx] = wvals[(p * desc.Ny + y) * desc.Nx + x];
        wvals.swap(spread);
        desc.Ny = ky;
        desc.Nx = kx;
    }

    const uint32_t co_g = Co / groups;
    const bool is_dw3 = (groups == Ci && Ci == Co && desc.Ny == 3u && desc.Nx == 3u &&
                         desc.sy == desc.sx && desc.pt == desc.pb && desc.pl == desc.pr && desc.pt == desc.pl);
    const bool shape_ok = (groups == 1u) || (co_g <= 128u && Ci_g >= 4u);
    uint32_t eff_kw = desc.Nx;
    desc.wt_kw_padded = false;
    if (!is_dw3 && desc.Nx >= 3u && (desc.Nx & 1u) && (desc.sx == 1u || desc.sx == 2u) &&
        shape_ok && getenv("X1E_ANE_NO_KWPAD") == nullptr) {
        const uint32_t rows = Co * Ci_g * desc.Ny;
        std::vector<float> padded((size_t)rows * (desc.Nx + 1u), 0.0f);
        for (uint32_t r = 0u; r < rows; ++r) {
            for (uint32_t k = 0u; k < desc.Nx; ++k) {
                padded[(size_t)r * (desc.Nx + 1u) + k] = wvals[(size_t)r * desc.Nx + k];
            }
        }
        wvals.swap(padded);
        eff_kw = desc.Nx + 1u;
        desc.wt_kw_padded = true;
    }

    std::vector<uint16_t> w16(wvals.size());
    for (size_t i = 0; i < wvals.size(); ++i) w16[i] = f32_to_f16_bits(wvals[i]);
    desc.wt_bytes = (uint32_t)(w16.size() * 2u);
    desc.wt_off = wt_dedup.intern_raw(w16.data(), desc.wt_bytes);
    desc.raw_wvals = std::move(wvals);
    desc.wd4[0] = Co;
    desc.wd4[1] = Ci_g;
    desc.wd4[2] = desc.Ny;
    desc.wd4[3] = eff_kw;

    desc.has_bias = false;
    wdict = [own[@"weights"] isKindOfClass:[NSDictionary class]] ? own[@"weights"] : nil;
    NSString *bias_key = own[@"blob_biases"] ? @"blob_biases" : @"blob_biases_f16";
    if (json_u32(own, @"has_biases", 0u) != 0u || own[bias_key]) {
        std::vector<float> bvals;
        if (own[bias_key]) {
            if (!read_inline_or_blob_f32(own, bias_key, wtArch, Co, bvals, err)) return false;
        } else if (wdict && [wdict[@"bias"] isKindOfClass:[NSArray class]] && [wdict[@"bias"] count] == Co) {
            bvals.resize(Co);
            NSArray *ba = wdict[@"bias"];
            for (uint32_t oc = 0u; oc < Co; ++oc) bvals[oc] = [ba[oc] floatValue];
        }
        if (bvals.size() == Co) {
            std::vector<uint16_t> b16(Co);
            for (uint32_t oc = 0u; oc < Co; ++oc) b16[oc] = f32_to_f16_bits(bvals[oc]);
            desc.bias_bytes = Co * 2u;
            desc.bias_off = wt_dedup.intern_raw(b16.data(), desc.bias_bytes);
            desc.raw_bvals = std::move(bvals);
            desc.has_bias = true;
        } else {
            err = "missing biases in " + desc.name;
            return false;
        }
    }
    return true;
}

struct ResolvedLayer {
    uint32_t pt = 0u, pb = 0u, pl = 0u, pr = 0u;
    std::array<uint32_t, 4> in_d4 = {};
    std::array<uint32_t, 4> out_d4 = {};
};
using ShapeMap = std::unordered_map<std::string, std::array<uint32_t, 4>>;

// The last `rank` of the four NCHW dimensions hold a tensor of that rank.
static inline bool reshape_by_axes(const EspLayerDesc &L, const std::array<uint32_t, 4> &in, std::array<uint32_t, 4> &out) {
    if (L.nd == EspLayerDesc::Nd::Flatten) {
        out = {in[0], in[1] * in[2] * in[3], 1u, 1u};
        return true;
    }
    std::vector<uint32_t> dims(in.end() - L.nd_rank, in.end());
    const bool expand = L.nd == EspLayerDesc::Nd::Expand;
    const int rank = int(L.nd_rank) + (expand ? int(L.nd_axes.size()) : 0);
    std::vector<int> axes;
    for (int32_t a : L.nd_axes) {
        if (a < 0) a += rank;
        if (a < 0 || a >= rank) return false;
        axes.push_back(a);
    }
    std::sort(axes.begin(), axes.end());
    if (expand) {
        for (int a : axes) dims.insert(dims.begin() + std::min<size_t>(size_t(a), dims.size()), 1u);
    } else if (axes.empty()) {
        dims.erase(std::remove(dims.begin(), dims.end(), 1u), dims.end());
    } else {
        for (size_t i = axes.size(); i-- > 0u;) {
            if (dims[size_t(axes[i])] != 1u) return false;
            dims.erase(dims.begin() + axes[i]);
        }
    }
    if (dims.size() > 4u) return false;
    out = {1u, 1u, 1u, 1u};
    std::copy(dims.begin(), dims.end(), out.end() - dims.size());
    return true;
}

// The one place that knows the output shape of a layer. `shapes` starts with the network inputs.
static inline bool infer_shapes(const EspressoDynamicPlan &dp, ShapeMap &shapes, std::vector<ResolvedLayer> &resolved,
                                std::string &fail_reason) {
    resolved.assign(dp.layers.size(), {});
    for (size_t li = 0u; li < dp.layers.size(); ++li) {
        const auto &L = dp.layers[li];
        auto &rp = resolved[li];
        if (L.tops.empty()) { fail_reason = "missing top for layer " + L.name; return false; }
        if (L.op == EspOpType::LoadConst) {
            rp.out_d4 = {L.lc_shape[0], L.lc_shape[1], L.lc_shape[2], L.lc_shape[3]};
            shapes[L.tops[0]] = rp.out_d4;
            continue;
        }
        if (L.bottoms.empty()) { fail_reason = "missing bottom for layer " + L.name; return false; }
        for (const auto &bn : L.bottoms) {
            if (!shapes.count(bn)) { fail_reason = "missing bottom shape for layer " + L.name; return false; }
        }
        const auto xd4 = shapes[L.bottoms[0]];
        rp.in_d4 = xd4;
        rp.out_d4 = xd4;
        const uint32_t Hi = xd4[2], Wi = xd4[3];

        if (L.op == EspOpType::Conv) {
            uint32_t Ho = 0u, Wo = 0u;
            uint32_t pt = L.pt, pb = L.pb, pl = L.pl, pr = L.pr;
            if (L.pad_mode == 1u) {
                Ho = (Hi + L.sy - 1u) / L.sy;
                Wo = (Wi + L.sx - 1u) / L.sx;
                uint32_t pht = ((Ho - 1u) * L.sy + L.Ny > Hi) ? ((Ho - 1u) * L.sy + L.Ny - Hi) : 0u;
                uint32_t pwt = ((Wo - 1u) * L.sx + L.Nx > Wi) ? ((Wo - 1u) * L.sx + L.Nx - Wi) : 0u;
                pt = pht >> 1; pb = pht - pt;
                pl = pwt >> 1; pr = pwt - pl;
            } else {
                Ho = (Hi + pt + pb >= L.Ny) ? ((Hi + pt + pb - L.Ny) / L.sy + 1u) : 1u;
                Wo = (Wi + pl + pr >= L.Nx) ? ((Wi + pl + pr - L.Nx) / L.sx + 1u) : 1u;
            }
            rp.pt = pt; rp.pb = pb; rp.pl = pl; rp.pr = pr;
            rp.out_d4 = {xd4[0], L.Co, Ho, Wo};
        } else if (L.op == EspOpType::Pool) {
            uint32_t kh = L.global_pooling ? Hi : L.Ny;
            uint32_t kw = L.global_pooling ? Wi : L.Nx;
            uint32_t sh = L.global_pooling ? 1u : (L.sy ? L.sy : 1u);
            uint32_t sw = L.global_pooling ? 1u : (L.sx ? L.sx : 1u);
            uint32_t pt = L.pt, pb = L.pb, pl = L.pl, pr = L.pr;
            uint32_t Ho = 1u, Wo = 1u;
            if (L.global_pooling) {
                pt = pb = pl = pr = 0u;
            } else if (L.pad_mode == 1u) {
                Ho = (Hi + sh - 1u) / sh;
                Wo = (Wi + sw - 1u) / sw;
                uint32_t pht = ((Ho - 1u) * sh + kh > Hi) ? ((Ho - 1u) * sh + kh - Hi) : 0u;
                uint32_t pwt = ((Wo - 1u) * sw + kw > Wi) ? ((Wo - 1u) * sw + kw - Wi) : 0u;
                pt = pht >> 1; pb = pht - pt;
                pl = pwt >> 1; pr = pwt - pl;
            } else if (L.pad_mode == 0u && L.top_shape_style == 2u) {
                Ho = (Hi + pt + pb - kh + sh - 1u) / sh + 1u;
                Wo = (Wi + pl + pr - kw + sw - 1u) / sw + 1u;
                uint32_t nh = (Ho > 0u) ? ((Ho - 1u) * sh + kh) : kh;
                uint32_t nw = (Wo > 0u) ? ((Wo - 1u) * sw + kw) : kw;
                if (nh > Hi + pt + pb) pb += nh - (Hi + pt + pb);
                if (nw > Wi + pl + pr) pr += nw - (Wi + pl + pr);
            } else {
                Ho = (Hi + pt + pb >= kh) ? ((Hi + pt + pb - kh) / sh + 1u) : 1u;
                Wo = (Wi + pl + pr >= kw) ? ((Wi + pl + pr - kw) / sw + 1u) : 1u;
            }
            rp.pt = pt; rp.pb = pb; rp.pl = pl; rp.pr = pr;
            rp.out_d4 = {xd4[0], xd4[1], Ho, Wo};
        } else if (L.op == EspOpType::Transpose) {
            rp.out_d4 = {xd4[L.perm[0]], xd4[L.perm[1]], xd4[L.perm[2]], xd4[L.perm[3]]};
        } else if (L.op == EspOpType::Upsample) {
            uint32_t Ho = L.ups_use_frac
                ? std::max<uint32_t>(1u, static_cast<uint32_t>(llroundf(static_cast<float>(xd4[2]) * L.ups_frac_sy)))
                : (xd4[2] * L.ups_sy);
            uint32_t Wo = L.ups_use_frac
                ? std::max<uint32_t>(1u, static_cast<uint32_t>(llroundf(static_cast<float>(xd4[3]) * L.ups_frac_sx)))
                : (xd4[3] * L.ups_sx);
            rp.out_d4 = {xd4[0], xd4[1], Ho, Wo};
        } else if (L.op == EspOpType::Elementwise) {
            if (L.bottoms.size() == 1u) {
                rp.out_d4 = xd4;
            } else {
                const auto bd4 = shapes[L.bottoms[1]];
                rp.out_d4 = {
                    std::max(xd4[0], bd4[0]), std::max(xd4[1], bd4[1]),
                    std::max(xd4[2], bd4[2]), std::max(xd4[3], bd4[3])
                };
            }
        } else if (L.op == EspOpType::Concat) {
            uint32_t sum_d = 0u;
            for (const auto &bn : L.bottoms) {
                for (uint32_t k = 0u; k < 4u; ++k) {
                    if (k != L.concat_dim && shapes[bn][k] != xd4[k]) { fail_reason = "concat shape mismatch in " + L.name; return false; }
                }
                sum_d += shapes[bn][L.concat_dim];
            }
            rp.out_d4 = xd4;
            rp.out_d4[L.concat_dim] = sum_d;
        } else if (L.op == EspOpType::Slice) {
            if (L.slice_parts && xd4[L.slice_dim] % L.slice_parts == 0u) {
                rp.out_d4[L.slice_dim] = xd4[L.slice_dim] / L.slice_parts;
            } else if (L.slice_trim + L.slice_start && !L.slice_end && xd4[L.slice_dim] > L.slice_trim + L.slice_start) {
                rp.out_d4[L.slice_dim] = xd4[L.slice_dim] - L.slice_trim - L.slice_start;
            } else if (!L.slice_parts && L.slice_dim < 4u && L.slice_end > L.slice_start && L.slice_end <= xd4[L.slice_dim]) {
                rp.out_d4[L.slice_dim] = L.slice_end - L.slice_start;
            } else {
                fail_reason = "invalid slice range in " + L.name;
                return false;
            }
        } else if (L.op == EspOpType::Reshape) {
            uint64_t total = (uint64_t)xd4[0] * xd4[1] * xd4[2] * xd4[3];
            if (L.nd != EspLayerDesc::Nd::None) {
                if (!reshape_by_axes(L, xd4, rp.out_d4)) {
                    fail_reason = "invalid axes in " + L.name;
                    return false;
                }
            } else if (L.reshape_dst[0] == 0 && L.reshape_dst[1] == 0 &&
                L.reshape_dst[2] == 0 && L.reshape_dst[3] == 0) {
                rp.out_d4 = xd4;
            } else {
                std::array<uint32_t, 4> od = {1u, 1u, 1u, 1u};
                int neg_idx = -1;
                uint64_t known_prod = 1u;
                for (int k = 0; k < 4; ++k) {
                    if (L.reshape_dst[k] < 0) {
                        neg_idx = k;
                    } else {
                        uint32_t v = (L.reshape_dst[k] == 0) ? 1u : (uint32_t)L.reshape_dst[k];
                        od[k] = v;
                        known_prod *= v;
                    }
                }
                if (neg_idx >= 0 && known_prod > 0u && (total % known_prod) == 0u) {
                    od[neg_idx] = (uint32_t)(total / known_prod);
                }
                if (uint64_t(od[0]) * od[1] * od[2] * od[3] != total) {
                    fail_reason = "reshape element count mismatch";
                    return false;
                }
                rp.out_d4 = od;
            }
        } else if (L.op == EspOpType::Reduce) {
            rp.out_d4 = xd4;
            for (uint32_t k = 0u; k < L.red_dims; ++k) rp.out_d4[L.red_dim + k] = 1u;
        } else if (L.op == EspOpType::InnerProduct) {
            /* Rank 4 flattens everything but the batch; a lower rank multiplies the last dimension. */
            const bool flat = L.nd_rank == 4u;
            if ((flat ? xd4[1] * Hi * Wi : Wi) != L.Ci) { fail_reason = "inner product size mismatch in " + L.name; return false; }
            if (flat) rp.out_d4 = {xd4[0], L.Co, 1u, 1u};
            else rp.out_d4[3] = L.Co;
        } else if (L.op == EspOpType::Pad) {
            rp.out_d4 = {xd4[0], xd4[1], Hi + L.pt + L.pb, Wi + L.pl + L.pr};
        } else if (L.op == EspOpType::ZeroInsert) {
            rp.out_d4 = {xd4[0], xd4[1], Hi * L.sy, Wi * L.sx};
        } else if (L.op == EspOpType::MatMul) {
            const auto yd4 = shapes[L.bottoms[1]];
            const uint32_t bx = xd4[0] * xd4[1], by = yd4[0] * yd4[1];
            if (xd4[L.trans_x ? 2 : 3] != yd4[L.trans_y ? 3 : 2] || (by != 1u && (xd4[0] != yd4[0] || xd4[1] != yd4[1])) || !bx) {
                fail_reason = "unsupported matmul shapes in " + L.name;
                return false;
            }
            rp.out_d4 = {xd4[0], xd4[1], xd4[L.trans_x ? 3 : 2], yd4[L.trans_y ? 2 : 3]};
        }
        shapes[L.tops[0]] = rp.out_d4;
    }
    return true;
}


static inline bool compile_subproc_for_shapes(const EspressoDynamicPlan &dp,
                                              const std::vector<std::array<uint32_t, 4>> &in_shapes,
                                              SubProc &out_proc,
                                              std::string &fail_reason) {
    if (in_shapes.size() != dp.in_names.size() || dp.in_names.empty() || dp.out_names.empty()) {
        fail_reason = "espresso input shape count mismatch";
        return false;
    }
    out_proc = SubProc{};
    out_proc.total_ext_scratch_bytes = 4096u;

    /* Pass 1: shape inference + last-use liveness */
    ShapeMap shapes;
    std::unordered_map<std::string, int> last_use;
    for (size_t i = 0u; i < dp.in_names.size(); ++i) shapes[dp.in_names[i]] = in_shapes[i];
    std::vector<ResolvedLayer> resolved;
    if (!infer_shapes(dp, shapes, resolved, fail_reason)) return false;
    for (size_t li = 0u; li < dp.layers.size(); ++li) {
        for (const auto &bn : dp.layers[li].bottoms) last_use[bn] = (int)li;
    }
    for (const auto &on : dp.out_names) last_use[on] = INT_MAX;

    /* Pass 2: Graph emission + VTCM/ext_scratch liveness allocator */
    std::vector<x1e_npu_graph_tensor_t> g_tensors;
    std::vector<x1e_npu_graph_op_t> g_ops;
    std::unordered_map<std::string, uint16_t> tid_map;

    uint32_t vtcm_arena_limit = 5632u * 1024u;
    if (const char *akb = getenv("X1E_VTCM_ARENA_KB")) {
        uint32_t v = (uint32_t)atoi(akb);
        if (v >= 512u && v <= 6912u) vtcm_arena_limit = v * 1024u;
    }
    uint32_t vtcm_cursor = 0u, ext_scratch_cursor = 0u;
    struct FreeBlock { uint32_t off; uint32_t size; };
    struct ActiveInterm { bool in_vtcm; uint32_t off; uint32_t size; int last_use; };
    std::vector<FreeBlock> vtcm_free, scratch_free;
    std::unordered_map<uint16_t, ActiveInterm> active_interms;

    auto free_pool_push = [](std::vector<FreeBlock> &pool, uint32_t off, uint32_t sz) {
        if (sz == 0u) return;
        pool.push_back({off, sz});
        std::sort(pool.begin(), pool.end(), [](const FreeBlock &a, const FreeBlock &b) { return a.off < b.off; });
        size_t wr = 0u;
        for (size_t i = 0u; i < pool.size(); ++i) {
            if (wr > 0u && pool[wr - 1].off + pool[wr - 1].size == pool[i].off) {
                pool[wr - 1].size += pool[i].size;
            } else {
                pool[wr++] = pool[i];
            }
        }
        pool.resize(wr);
    };
    auto free_pool_pop = [](std::vector<FreeBlock> &pool, uint32_t need, uint32_t &out_off) -> bool {
        int best = -1;
        for (size_t i = 0u; i < pool.size(); ++i) {
            if (pool[i].size >= need && (best < 0 || pool[i].size < pool[(size_t)best].size)) best = (int)i;
        }
        if (best < 0) return false;
        out_off = pool[(size_t)best].off;
        if (pool[(size_t)best].size > need) {
            pool[(size_t)best].off += need;
            pool[(size_t)best].size -= need;
        } else {
            pool.erase(pool.begin() + best);
        }
        return true;
    };

    auto alloc_interm = [&](const std::string &name, const std::array<uint32_t, 4> &d4, int force_lu = -1) -> uint16_t {
        uint32_t elms = d4[0] * d4[1] * d4[2] * d4[3];
        uint32_t bytes = elms * 2u;
        uint32_t aligned = (bytes + 127u) & ~127u;
        x1e_npu_graph_tensor_t t = {};
        t.dtype = X1E_NPU_DTYPE_FP16;
        t.byte_size = bytes;
        for (int k = 0; k < 4; ++k) t.dims[k] = d4[k];

        bool in_vtcm = false;
        uint32_t boff = 0u;
        const bool allow_reuse = (getenv("X1E_ANE_NO_REUSE") == nullptr);
        if (allow_reuse && free_pool_pop(vtcm_free, aligned, boff)) {
            in_vtcm = true;
        } else if (vtcm_cursor + aligned <= vtcm_arena_limit) {
            in_vtcm = true;
            boff = vtcm_cursor;
            vtcm_cursor += aligned;
        } else if (allow_reuse && free_pool_pop(scratch_free, aligned, boff)) {
            in_vtcm = false;
        } else {
            in_vtcm = false;
            boff = ext_scratch_cursor;
            ext_scratch_cursor += aligned;
            if (ext_scratch_cursor > out_proc.total_ext_scratch_bytes) {
                out_proc.total_ext_scratch_bytes = ext_scratch_cursor;
            }
        }
        t.loc = in_vtcm ? X1E_NPU_TLOC_VTCM_ARENA : X1E_NPU_TLOC_EXT_BUF;
        t.ext_idx = in_vtcm ? 0u : 2u;
        t.byte_offset = boff;
        uint16_t tid = (uint16_t)g_tensors.size();
        g_tensors.push_back(t);
        if (force_lu < 0 && !name.empty()) tid_map[name] = tid;
        int lu = (force_lu >= 0) ? force_lu : (last_use.count(name) ? last_use[name] : 0);
        active_interms[tid] = {in_vtcm, boff, aligned, lu};
        return tid;
    };

    auto reclaim_interms_at = [&](int step) {
        for (auto it = active_interms.begin(); it != active_interms.end();) {
            if (it->second.last_use <= step) {
                free_pool_push(it->second.in_vtcm ? vtcm_free : scratch_free, it->second.off, it->second.size);
                it = active_interms.erase(it);
            } else {
                ++it;
            }
        }
    };

    auto append_ext_wt = [&](uint32_t off, uint32_t bytes, const uint32_t d4[4]) -> uint16_t {
        x1e_npu_graph_tensor_t wt = {};
        wt.loc = X1E_NPU_TLOC_EXT_BUF;
        wt.dtype = X1E_NPU_DTYPE_FP16;
        wt.ext_idx = 1u;
        wt.byte_offset = off;
        wt.byte_size = bytes;
        for (int k = 0; k < 4; ++k) wt.dims[k] = d4[k];
        uint16_t id = (uint16_t)g_tensors.size();
        g_tensors.push_back(wt);
        return id;
    };

    /* Register network inputs on ext_idx = 3 + i */
    for (size_t i = 0u; i < dp.in_names.size(); ++i) {
        const auto &d4 = in_shapes[i];
        RuntimeTensorDesc rd;
        rd.name = dp.in_names[i];
        rd.dtype = "fp16";
        rd.shape = {d4[0], d4[1], d4[2], d4[3]};
        rd.elms = d4[0] * d4[1] * d4[2] * d4[3];
        rd.byte_off = 0u;
        rd.byte_size = rd.elms * 2u;
        const uint32_t in_lw = d4[3];
        const uint32_t in_rows = (in_lw > 0u) ? (rd.elms / in_lw) : 0u;
        rd.layout = dp.in_layouts[i];
        if (!rd.layout.plain() && rd.shape[1] > rd.layout.channels) {
            fail_reason = "more channels than the surface of " + rd.name;
            return false;
        }
        if (rd.layout.plain() && in_rows > 1u && in_lw > 0u && ((in_lw * 2u) % 64u) != 0u) {
            rd.dsp_handles_bpr64 = true;
        }
        out_proc.total_in_bytes += (rd.byte_size + 127u) & ~127u;
        out_proc.inputs.push_back(rd);

        x1e_npu_graph_tensor_t t = {};
        t.loc = X1E_NPU_TLOC_EXT_BUF;
        t.dtype = X1E_NPU_DTYPE_FP16;
        t.ext_idx = (uint32_t)(3u + i);
        t.byte_offset = 0u;
        t.byte_size = rd.byte_size;
        for (int k = 0; k < 4; ++k) t.dims[k] = d4[k];
        uint16_t ext_tid = (uint16_t)g_tensors.size();
        g_tensors.push_back(t);
        if (rd.dsp_handles_bpr64) {
            uint16_t compact_tid = alloc_interm(rd.name, d4);
            x1e_npu_graph_op_t ucopy = {};
            ucopy.opcode = X1E_NPU_GOP_RESHAPE_CPY;
            ucopy.flags = X1E_NPU_CPY_FLAG_BPR64_UNPACK;
            ucopy.n_inputs = 1u;
            ucopy.in[0] = ext_tid;
            ucopy.out = compact_tid;
            ucopy.p[0] = in_rows;
            ucopy.p[1] = in_lw * 2u;
            ucopy.p[2] = ((in_lw * 2u) + 63u) & ~63u;
            g_ops.push_back(ucopy);
        } else {
            tid_map[rd.name] = ext_tid;
        }
    }

    for (size_t li = 0u; li < dp.layers.size(); ++li) {
        const auto &L = dp.layers[li];
        const auto &rp = resolved[li];
        if (L.op == EspOpType::LoadConst) {
            tid_map[L.tops[0]] = append_ext_wt(L.wt_off, L.wt_bytes, L.lc_shape);
            continue;
        }
        if (!tid_map.count(L.bottoms[0])) {
            fail_reason = "missing input tensor for " + L.name;
            return false;
        }
        uint16_t x_tid = tid_map[L.bottoms[0]];
        std::array<uint32_t, 4> cur_in_d4 = rp.in_d4;

        if (L.op == EspOpType::Conv) {
            uint32_t ph = rp.pt, pw = rp.pl;
            const bool asym = (rp.pt != rp.pb || rp.pl != rp.pr);
            const bool fold = asym && (L.groups == L.Ci && L.Ci == L.Co &&
                L.Nx == 5u && L.Ny == 5u && L.sy == 2u && L.sx == 2u &&
                ph == pw && ph <= 2u && !L.wt_kw_padded);
            if (asym && !fold) {
                std::array<uint32_t, 4> pad_d4 = {
                    cur_in_d4[0], cur_in_d4[1], cur_in_d4[2] + rp.pt + rp.pb, cur_in_d4[3] + rp.pl + rp.pr
                };
                uint16_t pad_oid = alloc_interm("", pad_d4, (int)li);
                x1e_npu_graph_op_t pop = {};
                pop.opcode = X1E_NPU_GOP_PAD;
                pop.n_inputs = 1u;
                pop.in[0] = x_tid;
                pop.out = pad_oid;
                pop.p[0] = X1E_NPU_PAD_CONST;
                pop.p[1] = 0u;
                for (int k = 0; k < 4; ++k) pop.p[2 + k] = cur_in_d4[k];
                pop.p[6] = 0u; pop.p[7] = 0u; pop.p[8] = rp.pt; pop.p[9] = rp.pl;
                g_ops.push_back(pop);
                x_tid = pad_oid;
                cur_in_d4 = pad_d4;
                ph = 0u; pw = 0u;
            }
            uint16_t wid = append_ext_wt(L.wt_off, L.wt_bytes, L.wd4);
            uint16_t bid = 0u;
            if (L.has_bias) {
                uint32_t bd4[4] = {1u, 1u, 1u, L.Co};
                bid = append_ext_wt(L.bias_off, L.bias_bytes, bd4);
            }
            uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
            x1e_npu_graph_op_t op = {};
            const bool is_dw3 = (L.groups == L.Ci && L.Ci == L.Co && L.Ny == 3u && L.Nx == 3u &&
                                 L.sy == L.sx && ph == pw && !L.wt_kw_padded);
            if (is_dw3) {
                op.opcode = X1E_NPU_GOP_DWCONV3_F16;
                op.act = L.fused_act;
                op.n_inputs = L.has_bias ? 3u : 2u;
                op.in[0] = x_tid; op.in[1] = wid; if (L.has_bias) op.in[2] = bid;
                op.out = oid;
                op.p[0] = L.Co; op.p[1] = cur_in_d4[2]; op.p[2] = cur_in_d4[3];
                op.p[3] = L.sx; op.p[4] = pw;
                op.p[5] = rp.out_d4[2]; op.p[6] = rp.out_d4[3]; op.p[7] = cur_in_d4[0];
            } else {
                op.opcode = X1E_NPU_GOP_CONV2D_F16;
                op.act = L.fused_act;
                if (fold) op.flags |= (uint16_t)X1E_NPU_CONV_FLAG_EXPLICIT_HW;
                if (L.wt_kw_padded) op.flags |= (uint16_t)X1E_NPU_CONV_FLAG_KW_PADDED;
                if (L.a_prepacked) op.flags |= (uint16_t)X1E_NPU_CONV_FLAG_A_PREPACKED;
                if (L.ig3) op.flags |= (uint16_t)X1E_NPU_CONV_FLAG_IG3;
                if (L.qf32) op.flags |= (uint16_t)X1E_NPU_CONV_FLAG_QF32;
                op.n_inputs = L.has_bias ? 3u : 2u;
                op.in[0] = x_tid; op.in[1] = wid; if (L.has_bias) op.in[2] = bid;
                op.out = oid;
                op.p[0] = cur_in_d4[0]; op.p[1] = L.Ci; op.p[2] = cur_in_d4[2]; op.p[3] = cur_in_d4[3];
                op.p[4] = L.Co; op.p[5] = L.Ny; op.p[6] = L.Nx;
                op.p[7] = L.sy; op.p[8] = L.sx; op.p[9] = ph; op.p[10] = pw; op.p[11] = L.groups;
            }
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Pool) {
            uint32_t ph = rp.pt, pw = rp.pl;
            uint32_t ptype = L.avg_or_max ? X1E_NPU_POOL_MAX : L.global_pooling ? X1E_NPU_POOL_GLOBAL_AVG : X1E_NPU_POOL_AVG;
            uint32_t kh = L.global_pooling ? cur_in_d4[2] : L.Ny;
            uint32_t kw = L.global_pooling ? cur_in_d4[3] : L.Nx;
            uint32_t sh = L.global_pooling ? 1u : (L.sy ? L.sy : 1u);
            uint32_t sw = L.global_pooling ? 1u : (L.sx ? L.sx : 1u);
            if (!L.global_pooling && (rp.pt != rp.pb || rp.pl != rp.pr)) {
                std::array<uint32_t, 4> pad_d4 = {
                    cur_in_d4[0], cur_in_d4[1], cur_in_d4[2] + rp.pt + rp.pb, cur_in_d4[3] + rp.pl + rp.pr
                };
                uint16_t pad_oid = alloc_interm("", pad_d4, (int)li);
                float pad_val = (ptype == X1E_NPU_POOL_MAX) ? -65504.0f : 0.0f;
                uint32_t pad_bits = 0u;
                memcpy(&pad_bits, &pad_val, 4u);
                x1e_npu_graph_op_t pop = {};
                pop.opcode = X1E_NPU_GOP_PAD;
                pop.n_inputs = 1u;
                pop.in[0] = x_tid;
                pop.out = pad_oid;
                pop.p[0] = X1E_NPU_PAD_CONST;
                pop.p[1] = pad_bits;
                for (int k = 0; k < 4; ++k) pop.p[2 + k] = cur_in_d4[k];
                pop.p[6] = 0u; pop.p[7] = 0u; pop.p[8] = rp.pt; pop.p[9] = rp.pl;
                g_ops.push_back(pop);
                x_tid = pad_oid;
                cur_in_d4 = pad_d4;
                ph = 0u; pw = 0u;
            }
            uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_POOL;
            op.n_inputs = 1u;
            op.in[0] = x_tid;
            op.out = oid;
            op.p[0] = ptype; op.p[1] = cur_in_d4[0]; op.p[2] = cur_in_d4[1];
            op.p[3] = cur_in_d4[2]; op.p[4] = cur_in_d4[3];
            op.p[5] = kh; op.p[6] = kw; op.p[7] = sh; op.p[8] = sw;
            op.p[9] = ph; op.p[10] = pw;
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Transpose) {
            uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_TRANSPOSE;
            op.n_inputs = 1u;
            op.in[0] = x_tid;
            op.out = oid;
            for (int k = 0; k < 4; ++k) op.p[k] = cur_in_d4[k];
            for (int k = 0; k < 4; ++k) op.p[4 + k] = L.perm[k];
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Activation) {
            if (L.act_mode == 6u) {
                /* Linear: alpha * x + beta */
                uint32_t sc_d4[4] = {1u, 1u, 1u, 1u};
                uint16_t cur_tid = x_tid;
                if (L.act_alpha != 1.0f) {
                    uint16_t a_id = append_ext_wt(L.wt_off, 2u, sc_d4);
                    uint16_t mul_oid = (L.act_beta != 0.0f) ? alloc_interm("", rp.out_d4, (int)li)
                                                            : alloc_interm(L.tops[0], rp.out_d4);
                    x1e_npu_graph_op_t mop = {};
                    mop.opcode = X1E_NPU_GOP_BINARY_EW;
                    mop.n_inputs = 2u;
                    mop.in[0] = cur_tid; mop.in[1] = a_id;
                    mop.out = mul_oid;
                    mop.p[0] = X1E_NPU_BIN_MUL; mop.p[1] = 1u; mop.p[2] = 1u; mop.p[3] = 1u;
                    g_ops.push_back(mop);
                    cur_tid = mul_oid;
                }
                if (L.act_beta != 0.0f || L.act_alpha == 1.0f) {
                    uint16_t b_id = append_ext_wt(L.bias_off, 2u, sc_d4);
                    uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
                    x1e_npu_graph_op_t aop = {};
                    aop.opcode = X1E_NPU_GOP_BINARY_EW;
                    aop.n_inputs = 2u;
                    aop.in[0] = cur_tid; aop.in[1] = b_id;
                    aop.out = oid;
                    aop.p[0] = X1E_NPU_BIN_ADD; aop.p[1] = 1u; aop.p[2] = 1u; aop.p[3] = 1u;
                    g_ops.push_back(aop);
                }
            } else {
                uint8_t uact = X1E_NPU_ACT_NONE;
                if (L.act_mode == 0u) uact = X1E_NPU_ACT_RELU;
                else if (L.act_mode == 3u) uact = X1E_NPU_ACT_SIGMOID;
                else if (L.act_mode == 99u) uact = X1E_NPU_ACT_SILU;
                else if (L.act_mode > 100u) uact = uint8_t(L.act_mode - 100u);
                uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_UNARY_ACT;
                op.act = uact;
                op.n_inputs = 1u;
                op.in[0] = x_tid;
                op.out = oid;
                op.p[0] = uact;
                g_ops.push_back(op);
            }
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Elementwise) {
            if (L.ew_op == 119u && L.ew_alpha == 0.0f && L.ew_beta == 6.0f && L.fused_act == X1E_NPU_ACT_NONE) {
                uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_UNARY_ACT;
                op.act = X1E_NPU_ACT_RELU6;
                op.n_inputs = 1u;
                op.in[0] = x_tid;
                op.out = oid;
                op.p[0] = X1E_NPU_ACT_RELU6;
                g_ops.push_back(op);
            } else if (L.ew_op == 119u) {
                uint32_t sc_d4[4] = {1u, 1u, 1u, 1u};
                uint16_t lo_id = append_ext_wt(L.wt_off, 2u, sc_d4);
                uint16_t hi_id = append_ext_wt(L.bias_off, 2u, sc_d4);
                uint16_t t_mid = alloc_interm("", rp.out_d4, (int)li);
                x1e_npu_graph_op_t op1 = {};
                op1.opcode = X1E_NPU_GOP_BINARY_EW;
                op1.n_inputs = 2u; op1.in[0] = x_tid; op1.in[1] = lo_id; op1.out = t_mid;
                op1.p[0] = X1E_NPU_BIN_MAX; op1.p[1] = 1u; op1.p[2] = 1u; op1.p[3] = 1u;
                g_ops.push_back(op1);
                uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
                x1e_npu_graph_op_t op2 = {};
                op2.opcode = X1E_NPU_GOP_BINARY_EW;
                op2.act = L.fused_act;
                op2.n_inputs = 2u; op2.in[0] = t_mid; op2.in[1] = hi_id; op2.out = oid;
                op2.p[0] = X1E_NPU_BIN_MIN; op2.p[1] = 1u; op2.p[2] = 1u; op2.p[3] = 1u;
                g_ops.push_back(op2);
            } else if (L.ew_op == 12u) {
                /* rsqrt(x + eps) */
                uint16_t cur_tid = x_tid;
                if (L.ew_eps > 0.0f && L.wt_bytes == 2u) {
                    uint32_t sc_d4[4] = {1u, 1u, 1u, 1u};
                    uint16_t e_id = append_ext_wt(L.wt_off, 2u, sc_d4);
                    uint16_t t_add = alloc_interm("", rp.out_d4, (int)li);
                    x1e_npu_graph_op_t aop = {};
                    aop.opcode = X1E_NPU_GOP_BINARY_EW;
                    aop.n_inputs = 2u; aop.in[0] = x_tid; aop.in[1] = e_id; aop.out = t_add;
                    aop.p[0] = X1E_NPU_BIN_ADD; aop.p[1] = 1u; aop.p[2] = 1u; aop.p[3] = 1u;
                    g_ops.push_back(aop);
                    cur_tid = t_add;
                }
                uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_UNARY_ACT;
                op.act = X1E_NPU_ACT_RSQRT;
                op.n_inputs = 1u; op.in[0] = cur_tid; op.out = oid; op.p[0] = X1E_NPU_ACT_RSQRT;
                g_ops.push_back(op);
            } else if (L.ew_op == 106u) {
                uint32_t sc_d4[4] = {1u, 1u, 1u, 1u};
                uint16_t zero = append_ext_wt(L.wt_off, 2u, sc_d4);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_CMP_SELECT;
                op.n_inputs = 2u; op.in[0] = x_tid; op.in[1] = zero;
                op.out = alloc_interm(L.tops[0], rp.out_d4);
                op.p[0] = X1E_NPU_CMP_GE;
                g_ops.push_back(op);
            } else if (L.bottoms.size() == 1u) {
                uint32_t sc_d4[4] = {1u, 1u, 1u, 1u};
                uint16_t s_id = append_ext_wt(L.wt_off, 2u, sc_d4);
                uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_BINARY_EW;
                op.act = L.fused_act;
                op.n_inputs = 2u; op.in[0] = x_tid; op.in[1] = s_id; op.out = oid;
                op.p[0] = (L.ew_op == 1u) ? X1E_NPU_BIN_MUL : (L.ew_op == 25u ? X1E_NPU_BIN_MAX : X1E_NPU_BIN_ADD);
                op.p[1] = 1u; op.p[2] = 1u; op.p[3] = 1u;
                g_ops.push_back(op);
            } else {
                uint16_t b_tid = tid_map[L.bottoms[1]];
                auto ad4 = cur_in_d4;
                auto bd4 = shapes[L.bottoms[1]];
                const uint32_t elms_a = ad4[0] * ad4[1] * ad4[2] * ad4[3];
                const uint32_t elms_b = bd4[0] * bd4[1] * bd4[2] * bd4[3];
                const bool commutative = (L.ew_op == 0u || L.ew_op == 1u || L.ew_op == 22u || L.ew_op == 23u);
                if (commutative && elms_a < elms_b) {
                    std::swap(x_tid, b_tid);
                    std::swap(ad4, bd4);
                }
                const uint32_t elms_o = rp.out_d4[0] * rp.out_d4[1] * rp.out_d4[2] * rp.out_d4[3];
                const uint32_t elms_b2 = bd4[0] * bd4[1] * bd4[2] * bd4[3];
                uint32_t bmode = 4u, ewC = 1u, ewHW = 1u;
                if (ad4 == bd4) {
                    bmode = 0u;
                } else if (elms_b2 == 1u && elms_a == elms_o) {
                    bmode = 1u;
                } else if (ad4[0] == 1u && bd4[0] == 1u && bd4[1] == ad4[1] && bd4[2] == 1u && bd4[3] == 1u &&
                           (elms_o == ad4[1] * ad4[2] * ad4[3])) {
                    bmode = 2u;
                    ewC = ad4[1];
                    ewHW = ad4[2] * ad4[3];
                }
                uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_BINARY_EW;
                op.act = L.fused_act;
                op.n_inputs = 2u;
                op.in[0] = x_tid;
                op.in[1] = b_tid;
                op.out = oid;
                op.p[0] = (L.ew_op == 1u) ? X1E_NPU_BIN_MUL
                        : (L.ew_op == 2u) ? X1E_NPU_BIN_SUB
                        : (L.ew_op == 3u) ? X1E_NPU_BIN_DIV
                        : (L.ew_op == 22u) ? X1E_NPU_BIN_MIN
                        : (L.ew_op == 23u) ? X1E_NPU_BIN_MAX : X1E_NPU_BIN_ADD;
                op.p[1] = bmode;
                op.p[2] = ewC;
                op.p[3] = ewHW;
                g_ops.push_back(op);
            }
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Upsample) {
            uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_RESIZE;
            op.n_inputs = 1u;
            op.in[0] = x_tid;
            op.out = oid;
            /* npu_graph.h RESIZE: p[0]=mode (0=bilinear, 1=nearest) */
            op.p[0] = (L.ups_mode == 0u) ? 1u : 0u;
            op.p[1] = cur_in_d4[0];
            op.p[2] = cur_in_d4[1];
            op.p[3] = cur_in_d4[2];
            op.p[4] = cur_in_d4[3];
            op.p[5] = rp.out_d4[2];
            op.p[6] = rp.out_d4[3];
            op.p[7] = L.ups_align_corners;
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Concat) {
            if (L.bottoms.size() > 4u) {
                fail_reason = "concat > 4 inputs unsupported";
                return false;
            }
            uint32_t outer = 1u, inner = 1u;
            for (uint32_t k = 0u; k < L.concat_dim; ++k) outer *= rp.out_d4[k];
            for (uint32_t k = L.concat_dim + 1u; k < 4u; ++k) inner *= rp.out_d4[k];
            uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_CONCAT;
            op.n_inputs = (uint16_t)L.bottoms.size();
            for (size_t k = 0u; k < L.bottoms.size(); ++k) op.in[k] = tid_map[L.bottoms[k]];
            op.out = oid;
            op.p[0] = L.concat_dim;
            op.p[1] = outer;
            op.p[2] = inner;
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Slice) {
            uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_SLICE;
            op.n_inputs = 1u; op.in[0] = x_tid; op.out = oid;
            for (int k = 0; k < 4; ++k) {
                op.p[k] = cur_in_d4[k];
                op.p[4 + k] = ((uint32_t)k == L.slice_dim) ? L.slice_start + L.slice_part * rp.out_d4[k] : 0u;
                op.p[8 + k] = 1u;
            }
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Reshape) {
            uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_RESHAPE_CPY;
            op.n_inputs = 1u; op.in[0] = x_tid; op.out = oid;
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Reduce) {
            uint32_t outer = 1u, count = 1u, inner = 1u;
            for (uint32_t k = 0u; k < 4u; ++k) {
                (k < L.red_dim ? outer : k < L.red_dim + L.red_dims ? count : inner) *= cur_in_d4[k];
            }
            uint16_t src = x_tid;
            if (inner > 1u && count >= 64u && L.red_mode != X1E_NPU_RED_MAX) {
                /* The DSP adds up along a row with vectors, but across rows one value at a time. */
                x1e_npu_graph_op_t turn = {};
                turn.opcode = X1E_NPU_GOP_TRANSPOSE;
                turn.n_inputs = 1u; turn.in[0] = x_tid;
                turn.out = src = alloc_interm("", {outer, 1u, inner, count}, (int)li);
                turn.p[0] = outer; turn.p[1] = 1u; turn.p[2] = count; turn.p[3] = inner;
                turn.p[4] = 0u; turn.p[5] = 1u; turn.p[6] = 3u; turn.p[7] = 2u;
                g_ops.push_back(turn);
                outer *= inner;
                inner = 1u;
            }
            uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_REDUCE;
            op.n_inputs = 1u; op.in[0] = src; op.out = oid;
            op.p[0] = L.red_mode;
            op.p[1] = outer;
            op.p[2] = count;
            op.p[3] = inner;
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::InnerProduct) {
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_GEMM_F16;
            op.flags = X1E_NPU_GEMM_FLAG_TRANSB | (L.has_bias ? X1E_NPU_GEMM_FLAG_HAS_BIAS : 0u);
            op.act = L.fused_act;
            op.n_inputs = L.has_bias ? 3u : 2u;
            op.in[0] = x_tid;
            uint32_t wd4[4] = {1u, 1u, L.Co, L.Ci}, bd4[4] = {1u, 1u, 1u, L.Co};
            op.in[1] = append_ext_wt(L.wt_off, L.wt_bytes, wd4);
            if (L.has_bias) op.in[2] = append_ext_wt(L.bias_off, L.bias_bytes, bd4);
            op.out = alloc_interm(L.tops[0], rp.out_d4);
            op.p[0] = cur_in_d4[0] * cur_in_d4[1] * cur_in_d4[2] * cur_in_d4[3] / L.Ci;
            op.p[1] = L.Co;
            op.p[2] = L.Ci;
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Softmax) {
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_SOFTMAX;
            op.n_inputs = 1u; op.in[0] = x_tid;
            op.out = alloc_interm(L.tops[0], rp.out_d4);
            op.p[0] = cur_in_d4[L.sm_dim];
            op.p[1] = op.p[2] = 1u;
            for (uint32_t k = 0u; k < 4u; ++k) if (k != L.sm_dim) op.p[k < L.sm_dim ? 1u : 2u] *= cur_in_d4[k];
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::Pad) {
            x1e_npu_graph_op_t op = {};
            op.opcode = X1E_NPU_GOP_PAD;
            op.n_inputs = 1u; op.in[0] = x_tid;
            op.out = alloc_interm(L.tops[0], rp.out_d4);
            op.p[0] = L.pad_kind;
            memcpy(&op.p[1], &L.pad_value, 4u);
            for (int k = 0; k < 4; ++k) op.p[2 + k] = cur_in_d4[k];
            op.p[8] = L.pt; op.p[9] = L.pl;
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::ZeroInsert) {
            /* Pad a unit dimension behind each pixel, then one behind each row. */
            const uint32_t planes = cur_in_d4[0] * cur_in_d4[1], H = cur_in_d4[2], W = cur_in_d4[3];
            auto spread = [&](const std::array<uint32_t, 4> &from, const std::array<uint32_t, 4> &to, const std::string &name) {
                x1e_npu_graph_op_t op = {};
                op.opcode = X1E_NPU_GOP_PAD;
                op.n_inputs = 1u; op.in[0] = x_tid;
                op.out = name.empty() ? alloc_interm("", to, (int)li) : alloc_interm(name, to);
                op.p[0] = X1E_NPU_PAD_CONST;
                for (int k = 0; k < 4; ++k) op.p[2 + k] = from[k];
                g_ops.push_back(op);
                x_tid = op.out;
            };
            if (L.sx > 1u) spread({planes, H, W, 1u}, {planes, H, W, L.sx}, L.sy > 1u ? "" : L.tops[0]);
            if (L.sy > 1u) spread({planes, H, 1u, W * L.sx}, {planes, H, L.sy, W * L.sx}, L.tops[0]);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::MatMul) {
            uint16_t y_tid = tid_map[L.bottoms[1]];
            const auto yd4 = shapes[L.bottoms[1]];
            const uint32_t M = rp.out_d4[2], N = rp.out_d4[3], K = cur_in_d4[L.trans_x ? 2 : 3];
            const uint32_t bx = cur_in_d4[0] * cur_in_d4[1], by = yd4[0] * yd4[1];
            if (L.trans_x) {
                x1e_npu_graph_op_t turn = {};
                turn.opcode = X1E_NPU_GOP_TRANSPOSE;
                turn.n_inputs = 1u; turn.in[0] = x_tid;
                turn.out = x_tid = alloc_interm("", {1u, bx, M, K}, (int)li);
                turn.p[0] = 1u; turn.p[1] = bx; turn.p[2] = K; turn.p[3] = M;
                turn.p[4] = 0u; turn.p[5] = 1u; turn.p[6] = 3u; turn.p[7] = 2u;
                g_ops.push_back(turn);
            }
            x1e_npu_graph_op_t op = {};
            op.flags = L.trans_y ? X1E_NPU_GEMM_FLAG_TRANSB : 0u;
            op.n_inputs = 2u; op.in[0] = x_tid; op.in[1] = y_tid;
            op.out = alloc_interm(L.tops[0], rp.out_d4);
            if (by == 1u) {
                op.opcode = X1E_NPU_GOP_GEMM_F16;
                op.p[0] = bx * M; op.p[1] = N; op.p[2] = K;
            } else {
                op.opcode = X1E_NPU_GOP_MATMUL_BATCH;
                op.p[0] = bx; op.p[1] = M; op.p[2] = N; op.p[3] = K;
            }
            g_ops.push_back(op);
            reclaim_interms_at((int)li);
        } else if (L.op == EspOpType::BatchNorm) {
            uint32_t bd4[4] = {1u, L.bn_C, 1u, 1u};
            uint16_t sc_id = append_ext_wt(L.bn_scale_off, L.bn_scale_bytes, bd4);
            uint16_t sh_id = append_ext_wt(L.bn_shift_off, L.bn_shift_bytes, bd4);
            uint16_t t_mul = alloc_interm("", rp.out_d4, (int)li);
            x1e_npu_graph_op_t mop = {};
            mop.opcode = X1E_NPU_GOP_BINARY_EW;
            mop.n_inputs = 2u; mop.in[0] = x_tid; mop.in[1] = sc_id; mop.out = t_mul;
            mop.p[0] = X1E_NPU_BIN_MUL; mop.p[1] = 2u; mop.p[2] = L.bn_C; mop.p[3] = cur_in_d4[2] * cur_in_d4[3];
            g_ops.push_back(mop);
            uint16_t oid = alloc_interm(L.tops[0], rp.out_d4);
            x1e_npu_graph_op_t aop = {};
            aop.opcode = X1E_NPU_GOP_BINARY_EW;
            aop.n_inputs = 2u; aop.in[0] = t_mul; aop.in[1] = sh_id; aop.out = oid;
            aop.p[0] = X1E_NPU_BIN_ADD; aop.p[1] = 2u; aop.p[2] = L.bn_C; aop.p[3] = cur_in_d4[2] * cur_in_d4[3];
            g_ops.push_back(aop);
            reclaim_interms_at((int)li);
        }
    }

    /* Bind outputs to ext_idx = 3 + n_in + j (rewrite last producer zero-copy when safe) */
    const uint32_t n_in = (uint32_t)dp.in_names.size();
    for (size_t j = 0u; j < dp.out_names.size(); ++j) {
        const std::string &oname = dp.out_names[j];
        if (!tid_map.count(oname)) {
            fail_reason = "missing output blob " + oname;
            return false;
        }
        uint16_t src_tid = tid_map[oname];
        const auto &gt = g_tensors[src_tid];
        RuntimeTensorDesc rd;
        rd.name = oname;
        rd.dtype = "fp16";
        rd.shape = {gt.dims[0], gt.dims[1], gt.dims[2], gt.dims[3]};
        rd.elms = gt.dims[0] * gt.dims[1] * gt.dims[2] * gt.dims[3];
        rd.byte_off = 0u;
        rd.byte_size = rd.elms * 2u;
        const uint32_t out_lw = gt.dims[3];
        const uint32_t out_rows = (out_lw > 0u) ? (rd.elms / out_lw) : 0u;
        rd.layout = dp.out_layouts[j];
        if (!rd.layout.plain() && rd.shape[1] > rd.layout.channels) {
            fail_reason = "more channels than the surface of " + rd.name;
            return false;
        }
        if (rd.layout.plain() && out_rows > 1u && out_lw > 0u && ((out_lw * 2u) % 64u) != 0u) {
            rd.dsp_handles_bpr64 = true;
        }
        const bool packed = graph_packs_outputs(n_in, dp.out_names.size());
        if (packed) {
            rd.dsp_handles_bpr64 = false;
            rd.byte_off = out_proc.total_out_bytes;
        }
        out_proc.total_out_bytes += (rd.byte_size + 127u) & ~127u;
        out_proc.outputs.push_back(rd);

        uint32_t out_ext = (uint32_t)(3u + n_in + (packed ? 0u : j));
        bool rewrote = false;
        bool can_rw = !rd.dsp_handles_bpr64 &&
                      ((gt.loc == X1E_NPU_TLOC_VTCM_ARENA) ||
                       (gt.loc == X1E_NPU_TLOC_EXT_BUF && gt.ext_idx == 2u));
        if (can_rw) {
            for (int oi = (int)g_ops.size() - 1; oi >= 0; --oi) {
                if (g_ops[oi].out == src_tid) {
                    bool used_later = false;
                    for (size_t oj = (size_t)oi + 1u; oj < g_ops.size(); ++oj) {
                        for (int k = 0; k < g_ops[oj].n_inputs; ++k) {
                            if (g_ops[oj].in[k] == src_tid) used_later = true;
                        }
                    }
                    if (!used_later) {
                        g_tensors[src_tid].loc = X1E_NPU_TLOC_EXT_BUF;
                        g_tensors[src_tid].ext_idx = out_ext;
                        g_tensors[src_tid].byte_offset = rd.byte_off;
                        rewrote = true;
                    }
                    break;
                }
            }
        }
        if (!rewrote) {
            x1e_npu_graph_tensor_t ot = gt;
            ot.loc = X1E_NPU_TLOC_EXT_BUF;
            ot.ext_idx = out_ext;
            ot.byte_offset = rd.byte_off;
            ot.byte_size = rd.byte_size;
            uint16_t new_out = (uint16_t)g_tensors.size();
            g_tensors.push_back(ot);
            x1e_npu_graph_op_t cpy = {};
            cpy.opcode = X1E_NPU_GOP_RESHAPE_CPY;
            if (rd.dsp_handles_bpr64) {
                cpy.flags = X1E_NPU_CPY_FLAG_BPR64_PACK;
                cpy.p[0] = out_rows;
                cpy.p[1] = out_lw * 2u;
                cpy.p[2] = ((out_lw * 2u) + 63u) & ~63u;
            }
            cpy.n_inputs = 1u;
            cpy.in[0] = src_tid;
            cpy.out = new_out;
            g_ops.push_back(cpy);
        }
    }

    if (g_tensors.size() > 2048u || g_ops.size() > 2048u) {
        fail_reason = "espresso graph exceeds 2048 tensor/op limit";
        return false;
    }

    x1e_npu_graph_hdr_t hdr = {};
    hdr.magic = X1E_NPU_GRAPH_MAGIC;
    hdr.version = 1u;
    hdr.n_tensors = (uint16_t)g_tensors.size();
    hdr.n_ops = (uint16_t)g_ops.size();
    hdr.arena_bytes = (vtcm_cursor > 0u) ? ((vtcm_cursor + 4095u) & ~4095u) : 4096u;
    size_t plen = sizeof(hdr) + g_tensors.size() * sizeof(x1e_npu_graph_tensor_t) +
                  g_ops.size() * sizeof(x1e_npu_graph_op_t);
    out_proc.exec_plan.resize(plen);
    memcpy(out_proc.exec_plan.data(), &hdr, sizeof(hdr));
    memcpy(out_proc.exec_plan.data() + sizeof(hdr), g_tensors.data(),
           g_tensors.size() * sizeof(x1e_npu_graph_tensor_t));
    memcpy(out_proc.exec_plan.data() + sizeof(hdr) + g_tensors.size() * sizeof(x1e_npu_graph_tensor_t),
           g_ops.data(), g_ops.size() * sizeof(x1e_npu_graph_op_t));
    return true;
}

} // namespace esp_detail

// Procedure numbers follow the attribute name map. Equal widths (and even
// equal pixel counts) need not identify the same shape or the same program.
static inline int ensure_espresso_proc(const std::shared_ptr<EspressoDynamicPlan> &dp,
                                       CompiledModelPlan &plan, uint32_t index, std::string &error) {
    std::lock_guard<std::mutex> lk(dp->mu);
    auto it = dp->compiled_procs.find(index);
    if (it != dp->compiled_procs.end()) return static_cast<int>(it->second);
    if (index >= dp->configuration_shapes.size() || dp->configuration_shapes[index].empty()) {
        error = "missing Espresso configuration shapes";
        return -1;
    }
    if (plan.procs.size() >= EspressoDynamicPlan::kMaxProcs) {
        error = "Espresso configuration cache limit reached";
        return -1;
    }
    SubProc sp;
    if (!esp_detail::compile_subproc_for_shapes(*dp, dp->configuration_shapes[index], sp, error)) return -1;
    sp.name = "cfg" + std::to_string(index);
    const uint32_t slot = static_cast<uint32_t>(plan.procs.size());
    plan.procs.push_back(std::move(sp));
    dp->compiled_procs[index] = slot;
    return static_cast<int>(slot);
}

static inline bool compile_espresso_npu_from_plan(const std::shared_ptr<EspressoCpuPlan> &ep,
                                                  std::shared_ptr<CompiledModelPlan> &out_plan,
                                                  std::shared_ptr<EspressoDynamicPlan> &out_dyn,
                                                  std::string &fail_reason) {
    out_plan.reset();
    out_dyn.reset();
    if (!ep || ep->net_path.empty()) {
        fail_reason = "invalid espresso plan";
        return false;
    }
    if (!graph_io_fits(ep->inputs.size(), ep->outputs.size()) && !graph_packs_outputs(ep->inputs.size(), ep->outputs.size())) {
        fail_reason = "EXEC_GRAPH exceeds 16 arguments";
        return false;
    }
    NSString *netPath = [NSString stringWithUTF8String:ep->net_path.c_str()];
    NSData *netData = decode_espresso_file_data(netPath);
    if (!netData) {
        fail_reason = "cannot read espresso net json";
        return false;
    }
    NSDictionary *netDict = [NSJSONSerialization JSONObjectWithData:netData options:NSJSONReadingJSON5Allowed error:nil];
    if (![netDict isKindOfClass:NSDictionary.class]) {
        fail_reason = "non-JSON Espresso network";
        return false;
    }
    NSArray *layersArr = netDict[@"layers"];
    if (![layersArr isKindOfClass:[NSArray class]] || layersArr.count == 0) {
        fail_reason = "empty espresso layers";
        return false;
    }

    NSString *storageName = netDict[@"storage"];
    if (![storageName isKindOfClass:[NSString class]] || storageName.length == 0) {
        storageName = @"model.espresso.weights";
    }
    NSString *wtPath = [[netPath stringByDeletingLastPathComponent] stringByAppendingPathComponent:storageName];
    esp_detail::EspWeightsArchive wtArch;
    if (!wtArch.load(wtPath, fail_reason)) {
        return false;
    }

    auto plan = std::make_shared<CompiledModelPlan>();
    plan->checked = true;
    plan->base_path = [[netPath stringByDeletingLastPathComponent] UTF8String];
    auto dp = std::make_shared<EspressoDynamicPlan>();
    dp->net_path = ep->net_path;
    {
        uint64_t ch = 14695981039346656037ULL;
        auto mix_bytes = [&](const void *ptr, size_t n) {
            const uint8_t *b = static_cast<const uint8_t *>(ptr);
            for (size_t i = 0u; i < n; ++i) { ch ^= b[i]; ch *= 1099511628211ULL; }
        };
        mix_bytes(netData.bytes, std::min<size_t>((size_t)netData.length, 262144u));
        uint64_t wlen = wtArch.len;
        mix_bytes(&wlen, sizeof(wlen));
        if (wtArch.base && wtArch.len > 0u) {
            mix_bytes(wtArch.base, std::min<size_t>(wtArch.len, 65536u));
            if (wtArch.len > 65536u) {
                mix_bytes(wtArch.base + wtArch.len - 65536u, 65536u);
            }
        }
        dp->content_hash = ch;
    }

    /* Load default input shapes from .espresso.shape + ep->inputs */
    esp_detail::ShapeMap shapeMap;
    std::unordered_map<std::string, uint32_t> ranks;
    if (ep->net_path.size() > 13 &&
        ep->net_path.compare(ep->net_path.size() - 13, 13, ".espresso.net") == 0) {
        std::string shpStr = ep->net_path.substr(0, ep->net_path.size() - 13) + ".espresso.shape";
        NSData *shpData = decode_espresso_file_data([NSString stringWithUTF8String:shpStr.c_str()]);
        if (shpData) {
            NSDictionary *shpDict = [NSJSONSerialization JSONObjectWithData:shpData options:NSJSONReadingJSON5Allowed error:nil];
            NSDictionary *ls = [shpDict isKindOfClass:[NSDictionary class]] ? shpDict[@"layer_shapes"] : nil;
            if ([ls isKindOfClass:[NSDictionary class]]) {
                for (NSString *k in ls) {
                    if ([ls[k] isKindOfClass:[NSDictionary class]]) {
                        shapeMap[[k UTF8String]] = esp_detail::shape_dict_to_nchw(ls[k]);
                        ranks[[k UTF8String]] = esp_detail::json_u32(ls[k], @"_rank", 4u);
                    }
                }
            }
        }
    }

    for (const auto &bs : ep->inputs) {
        dp->in_names.push_back(bs.name);
        auto it = shapeMap.find(bs.name);
        if (it != shapeMap.end()) {
            dp->default_in_shapes.push_back(it->second);
        } else {
            dp->default_in_shapes.push_back({
                static_cast<uint32_t>(std::max<size_t>(1u, bs.n)),
                static_cast<uint32_t>(std::max<size_t>(1u, bs.c)),
                static_cast<uint32_t>(std::max<size_t>(1u, bs.h)),
                static_cast<uint32_t>(std::max<size_t>(1u, bs.w))
            });
        }
    }
    for (const auto &bs : ep->outputs) {
        dp->out_names.push_back(bs.name);
    }
    dp->in_layouts = ep->input_surfaces;
    dp->out_layouts = ep->output_surfaces;

    NSDictionary *confs = [netDict[@"configurations"] isKindOfClass:[NSDictionary class]] ? netDict[@"configurations"] : nil;
    dp->has_configurations = ep->config_names.size() > 1;
    if (dp->has_configurations) {
        dp->configuration_shapes.resize(ep->config_names.size());
        dp->configuration_shapes[0] = dp->default_in_shapes;
        for (size_t i = 1; i < ep->config_names.size(); ++i) {
            NSDictionary *cd = confs[@(ep->config_names[i].c_str())];
            NSDictionary *inputs = [cd isKindOfClass:NSDictionary.class] ? cd[@"input_shapes"] : nil;
            if (![inputs isKindOfClass:NSDictionary.class]) continue;
            auto &shapes = dp->configuration_shapes[i];
            for (const auto &name : dp->in_names) {
                NSDictionary *sd = inputs[@(name.c_str())];
                if (![sd isKindOfClass:NSDictionary.class] || !sd[@"n"] || !sd[@"k"] || !sd[@"h"] || !sd[@"w"]) {
                    shapes.clear(); // This variant needs the native Espresso shape inference.
                    break;
                }
                shapes.push_back(esp_detail::shape_dict_to_nchw(sd));
            }
        }
    }

    /* Backward reachability pruning from dp->out_names (skips post-NMS / unused branches) */
    std::vector<uint8_t> keep_layer(layersArr.count, 1u);
    std::unordered_set<std::string> vis; // blobs that a kept layer or the client reads
    if (!dp->out_names.empty()) {
        std::unordered_map<std::string, NSUInteger> prod_layer;
        for (NSUInteger li = 0u; li < layersArr.count; ++li) {
            NSDictionary *ld = layersArr[li];
            if (![ld isKindOfClass:[NSDictionary class]]) continue;
            for (const auto &tn : esp_detail::split_comma_names(ld[@"top"])) {
                prod_layer[tn] = li;
            }
        }
        std::fill(keep_layer.begin(), keep_layer.end(), 0u);
        std::deque<std::string> q;
        for (const auto &on : dp->out_names) { q.push_back(on); vis.insert(on); }
        while (!q.empty()) {
            std::string cur = std::move(q.front()); q.pop_front();
            auto it = prod_layer.find(cur);
            if (it == prod_layer.end()) continue;
            NSUInteger li = it->second;
            if (keep_layer[li]) continue;
            keep_layer[li] = 1u;
            NSDictionary *ld = layersArr[li];
            for (const auto &bn : esp_detail::split_comma_names(ld[@"bottom"])) {
                if (vis.insert(bn).second) q.push_back(bn);
            }
        }
    }

    WtDedupState wt_dedup{plan->host_wt_init, plan->prepacks};
    auto intern_scalar_f16 = [&](float v) -> uint32_t {
        uint16_t h = f32_to_f16_bits(v);
        return wt_dedup.intern_raw(&h, 2u);
    };
    NSMutableDictionary *byName = [NSMutableDictionary dictionary]; // for share_weights_from_layer_named
    for (NSDictionary *ld in layersArr) {
        if ([ld isKindOfClass:NSDictionary.class] && [ld[@"name"] isKindOfClass:NSString.class]) byName[ld[@"name"]] = ld;
    }
    auto rank_of = [&](const std::string &blob) {
        auto it = ranks.find(blob);
        return it == ranks.end() ? 4u : it->second;
    };
    /* An nd_axis counts from the first dimension of the tensor, whose dimensions are the last ones of NCHW. */
    auto nd_dim = [](int32_t axis, uint32_t rank, uint32_t &dim) {
        if (axis < 0) axis += int32_t(rank);
        if (rank > 4u || axis < 0 || axis >= int32_t(rank)) return false;
        dim = 4u - rank + uint32_t(axis);
        return true;
    };
    auto number = [](NSDictionary *d, NSString *k, float def) {
        return [d[k] isKindOfClass:NSNumber.class] ? [d[k] floatValue] : def;
    };
    for (NSUInteger li = 0u; li < layersArr.count; ++li) {
        if (!keep_layer[li]) continue;
        NSDictionary *ld = layersArr[li];
        if (![ld isKindOfClass:[NSDictionary class]]) continue;
        NSString *tStr = ld[@"type"];
        if (![tStr isKindOfClass:[NSString class]]) {
            fail_reason = "missing espresso layer type";
            return false;
        }
        EspLayerDesc desc;
        std::string tp = [tStr UTF8String];
        desc.name = [ld[@"name"] isKindOfClass:[NSString class]] ? [ld[@"name"] UTF8String] : tp;
        desc.bottoms = esp_detail::split_comma_names(ld[@"bottom"]);
        desc.tops = esp_detail::split_comma_names(ld[@"top"]);
        if (desc.tops.empty() || (tp != "load_constant" && desc.bottoms.empty())) {
            fail_reason = "missing bottom/top in layer " + desc.name;
            return false;
        }
        /* One Espresso layer may need several of ours. `before` runs a step on the first input of `desc`,
         * and the steps in `after` follow it; the last of them owns the name of the output. */
        std::vector<EspLayerDesc> after;
        unsigned steps = 0u;
        const std::string final_top = desc.tops[0];
        auto step_name = [&] { return final_top + "~" + std::to_string(++steps); };
        auto before = [&](EspLayerDesc d) {
            d.name = desc.name;
            d.bottoms = {desc.bottoms[0]};
            d.tops = {step_name()};
            desc.bottoms[0] = d.tops[0];
            dp->layers.push_back(std::move(d));
        };
        auto then = [&](EspLayerDesc d) {
            d.name = desc.name;
            auto &last = after.empty() ? desc : after.back();
            last.tops[0] = step_name();
            d.bottoms = {last.tops[0]};
            d.tops = {final_top};
            after.push_back(std::move(d));
        };
        auto unary = [](uint32_t act) {
            EspLayerDesc d;
            d.op = EspOpType::Activation;
            d.act_mode = act == X1E_NPU_ACT_RELU ? 0u : 100u + act;
            return d;
        };
        auto linear = [&](float a, float b) {
            EspLayerDesc d;
            d.op = EspOpType::Activation;
            d.act_mode = 6u; d.act_alpha = a; d.act_beta = b;
            d.wt_bytes = d.bias_bytes = 2u;
            d.wt_off = intern_scalar_f16(a);
            d.bias_off = intern_scalar_f16(b);
            return d;
        };
        auto clip = [&](EspLayerDesc &d, float lo, float hi) {
            d.op = EspOpType::Elementwise;
            d.ew_op = 119u; d.ew_alpha = lo; d.ew_beta = hi;
            d.wt_bytes = d.bias_bytes = 2u;
            d.wt_off = intern_scalar_f16(lo);
            d.bias_off = intern_scalar_f16(hi);
        };
        auto become = [&](EspLayerDesc d) { // `desc` with the operation of `d`
            d.name = desc.name; d.bottoms = desc.bottoms; d.tops = desc.tops;
            desc = std::move(d);
        };

        if (tp == "load_constant") {
            desc.op = EspOpType::LoadConst;
            desc.lc_shape[0] = std::max<uint32_t>(1u, esp_detail::json_u32(ld, @"n", 1u));
            desc.lc_shape[1] = std::max<uint32_t>(1u, esp_detail::json_u32(ld, @"k", 1u));
            desc.lc_shape[2] = std::max<uint32_t>(1u, esp_detail::json_u32(ld, @"h", 1u));
            desc.lc_shape[3] = std::max<uint32_t>(1u, esp_detail::json_u32(ld, @"w", 1u));
            uint32_t elms = desc.lc_shape[0] * desc.lc_shape[1] * desc.lc_shape[2] * desc.lc_shape[3];
            std::vector<float> cvals;
            if (!esp_detail::read_inline_or_blob_f32(ld, @"constant_blob", wtArch, elms, cvals, fail_reason)) {
                return false;
            }
            std::vector<uint16_t> c16(elms);
            for (uint32_t k = 0u; k < elms; ++k) c16[k] = f32_to_f16_bits(cvals[k]);
            desc.wt_bytes = elms * 2u;
            desc.wt_off = wt_dedup.intern_raw(c16.data(), desc.wt_bytes);
        } else if (tp == "convolution" || tp == "deconvolution") {
            desc.op = EspOpType::Conv;
            desc.Ci = esp_detail::json_u32(ld, @"K", 0u);
            desc.Co = esp_detail::json_u32(ld, @"C", 0u);
            desc.Nx = esp_detail::json_u32(ld, @"Nx", 1u);
            desc.Ny = esp_detail::json_u32(ld, @"Ny", 1u);
            desc.sx = esp_detail::json_u32(ld, @"stride_x", 1u);
            desc.sy = esp_detail::json_u32(ld, @"stride_y", 1u);
            desc.pl = esp_detail::json_u32(ld, @"pad_l", 0u);
            desc.pr = esp_detail::json_u32(ld, @"pad_r", 0u);
            desc.pt = esp_detail::json_u32(ld, @"pad_t", 0u);
            desc.pb = esp_detail::json_u32(ld, @"pad_b", 0u);
            desc.pad_mode = esp_detail::json_u32(ld, @"pad_mode", 0u);
            desc.groups = std::max<uint32_t>(1u, esp_detail::json_u32(ld, @"n_groups", 1u));
            desc.fused_act = esp_detail::json_u32(ld, @"fused_relu", 0u) ? X1E_NPU_ACT_RELU : X1E_NPU_ACT_NONE;
            const bool deconv = tp == "deconvolution";
            const uint32_t dx = std::max(1u, esp_detail::json_u32(ld, @"dilation_x", 1u));
            const uint32_t dy = std::max(1u, esp_detail::json_u32(ld, @"dilation_y", 1u));
            NSDictionary *weights = ld;
            if (NSString *shared = ld[@"share_weights_from_layer_named"]) weights = byName[shared];
            if (![weights isKindOfClass:NSDictionary.class] || esp_detail::json_u32(ld, @"has_batch_norm", 0u) ||
                esp_detail::json_u32(ld, @"fused_elu", 0u) || esp_detail::json_u32(ld, @"fused_leaky_relu", 0u) ||
                (deconv && (dx > 1u || dy > 1u || !desc.Nx || !desc.Ny || !desc.sx || !desc.sy ||
                            weights[@"quantization_lut_weights_blob"]))) {
                fail_reason = "unsupported " + tp + " options in " + desc.name;
                return false;
            }
            if (deconv) {
                /* Put sy-1 rows and sx-1 columns of zeros behind each input pixel, then convolve with the turned kernel. */
                auto along = [&](uint32_t k, uint32_t stride, uint32_t &lo, uint32_t &hi) {
                    if (desc.pad_mode == 1u) { // the output has `stride` times the size
                        if (k < stride) return false;
                        lo = (k - stride) / 2u;
                        hi = k - stride - lo;
                    }
                    if (lo > k - 1u || hi + stride > k) return false;
                    lo = k - 1u - lo;
                    hi = k - stride - hi;
                    return true;
                };
                if (!along(desc.Nx, desc.sx, desc.pl, desc.pr) || !along(desc.Ny, desc.sy, desc.pt, desc.pb)) {
                    fail_reason = "unsupported deconvolution padding in " + desc.name;
                    return false;
                }
                if (desc.sx > 1u || desc.sy > 1u) {
                    EspLayerDesc zeros;
                    zeros.op = EspOpType::ZeroInsert;
                    zeros.sx = desc.sx; zeros.sy = desc.sy;
                    before(std::move(zeros));
                }
                desc.pad_mode = 0u;
                desc.sx = desc.sy = 1u;
            } else if (const uint32_t fill = esp_detail::json_u32(ld, @"pad_fill_mode", 0u); fill && (desc.pl | desc.pr | desc.pt | desc.pb)) {
                EspLayerDesc border;
                border.op = EspOpType::Pad;
                border.pad_kind = fill == 1u ? X1E_NPU_PAD_REPLICATE : X1E_NPU_PAD_REFLECT;
                border.pl = desc.pl; border.pr = desc.pr; border.pt = desc.pt; border.pb = desc.pb;
                if (fill > 2u || desc.pad_mode == 1u) {
                    fail_reason = "unsupported convolution padding in " + desc.name;
                    return false;
                }
                before(std::move(border));
                desc.pl = desc.pr = desc.pt = desc.pb = 0u;
            }
            if (!esp_detail::extract_conv_weights_and_bias(ld, weights, deconv, dy, dx, wtArch, wt_dedup, desc, fail_reason)) {
                return false;
            }
            if (esp_detail::json_u32(ld, @"fused_tanh", 0u)) then(unary(X1E_NPU_ACT_TANH));
        } else if (tp == "inner_product") {
            desc.op = EspOpType::InnerProduct;
            desc.Ci = esp_detail::json_u32(ld, @"nB", 0u);
            desc.Co = esp_detail::json_u32(ld, @"nC", 0u);
            desc.nd_rank = std::min(4u, rank_of(desc.bottoms[0]));
            desc.fused_act = esp_detail::json_u32(ld, @"has_relu", 0u) ? X1E_NPU_ACT_RELU : X1E_NPU_ACT_NONE;
            if (esp_detail::json_u32(ld, @"has_prelu", 0u)) {
                fail_reason = "inner product with prelu in " + desc.name;
                return false;
            }
            if (!esp_detail::extract_conv_weights_and_bias(ld, ld, false, 1u, 1u, wtArch, wt_dedup, desc, fail_reason)) return false;
            if (esp_detail::json_u32(ld, @"has_tanh", 0u)) then(unary(X1E_NPU_ACT_TANH));
        } else if (tp == "softmax" || tp == "softmax_nd") {
            desc.op = EspOpType::Softmax;
            const uint32_t rank = rank_of(desc.bottoms[0]);
            desc.sm_dim = rank >= 4u ? 1u : 3u;
            if (tp == "softmax_nd" && !nd_dim(esp_detail::json_i32(ld, @"nd_axis", -1), rank, desc.sm_dim)) {
                fail_reason = "invalid softmax axis in " + desc.name;
                return false;
            }
        } else if (tp == "batch_matmul") {
            desc.op = EspOpType::MatMul;
            desc.trans_x = esp_detail::json_u32(ld, @"transpose_x", 0u) != 0u;
            desc.trans_y = esp_detail::json_u32(ld, @"transpose_y", 0u) != 0u;
            bool ok = desc.bottoms.size() == 2u && !esp_detail::json_u32(ld, @"channel_mode", 0u);
            for (const auto &b : desc.bottoms) ok = ok && rank_of(b) >= 2u && rank_of(b) <= 4u;
            if (!ok) {
                fail_reason = "unsupported matmul in " + desc.name;
                return false;
            }
        } else if (tp == "general_padding") {
            desc.op = EspOpType::Pad;
            const uint32_t fill = esp_detail::json_u32(ld, @"pad_fill_mode", 0u);
            desc.pad_kind = fill == 0u ? X1E_NPU_PAD_CONST : fill == 1u ? X1E_NPU_PAD_REPLICATE : X1E_NPU_PAD_REFLECT;
            desc.pad_value = number(ld, @"pad_value", 0.0f);
            desc.pl = esp_detail::json_u32(ld, @"pad_l", 0u);
            desc.pr = esp_detail::json_u32(ld, @"pad_r", 0u);
            desc.pt = esp_detail::json_u32(ld, @"pad_t", 0u);
            desc.pb = esp_detail::json_u32(ld, @"pad_b", 0u);
            if (fill > 2u || esp_detail::json_u32(ld, @"pad_pad_mode", 0u) || rank_of(desc.bottoms[0]) > 4u) {
                fail_reason = "unsupported padding in " + desc.name;
                return false;
            }
        } else if (tp == "copy" || tp == "cast") {
            desc.op = EspOpType::Reshape; // everything is fp16 here
        } else if (tp == "expand_dims" || tp == "squeeze" || tp == "flatten") {
            desc.op = EspOpType::Reshape;
            desc.nd_rank = rank_of(desc.bottoms[0]);
            desc.nd = tp == "flatten" ? EspLayerDesc::Nd::Flatten : tp == "squeeze" ? EspLayerDesc::Nd::Squeeze : EspLayerDesc::Nd::Expand;
            if (desc.nd != EspLayerDesc::Nd::Flatten && !esp_detail::json_u32(ld, @"squeeze_all", 0u)) {
                const uint32_t n = esp_detail::json_u32(ld, @"size_of_axes", 0u);
                for (uint32_t i = 0u; i < n && i < 5u; ++i) {
                    desc.nd_axes.push_back(esp_detail::json_i32(ld, [NSString stringWithFormat:@"axes_%u", i], INT_MAX));
                }
            }
            if (desc.nd != EspLayerDesc::Nd::Flatten && desc.nd_rank > 4u) {
                fail_reason = tp + " of a five-dimensional tensor in " + desc.name;
                return false;
            }
            if (tp == "flatten" && esp_detail::json_u32(ld, @"mode", 0u)) {
                EspLayerDesc last; // channels vary fastest
                last.op = EspOpType::Transpose;
                last.perm[0] = 0u; last.perm[1] = 2u; last.perm[2] = 3u; last.perm[3] = 1u;
                before(std::move(last));
            }
        } else if (tp == "crop") {
            const uint32_t l = esp_detail::json_u32(ld, @"l", 0u), r = esp_detail::json_u32(ld, @"r", 0u);
            const uint32_t t = esp_detail::json_u32(ld, @"t", 0u), b = esp_detail::json_u32(ld, @"b", 0u);
            auto trim = [&](uint32_t dim, uint32_t from, uint32_t end) {
                EspLayerDesc d;
                d.op = EspOpType::Slice;
                d.slice_dim = dim; d.slice_start = from; d.slice_trim = end;
                return d;
            };
            desc.op = EspOpType::Reshape;
            if (t || b) before(trim(2u, t, b));
            if (l || r) become(trim(3u, l, r));
        } else if (tp == "split_nd" || tp == "split") {
            const uint32_t parts = uint32_t(desc.tops.size());
            uint32_t dim = 1u;
            if (tp == "split_nd" && !nd_dim(esp_detail::json_i32(ld, @"nd_axis", 0), rank_of(desc.bottoms[0]), dim)) {
                fail_reason = "invalid split axis in " + desc.name;
                return false;
            }
            bool sizes = false; // begin_<i> holds the size of piece i when they differ
            for (uint32_t i = 0u; i < parts; ++i) sizes |= esp_detail::json_u32(ld, [NSString stringWithFormat:@"begin_%u", i], 0u) != 0u;
            sizes = sizes && !ld[@"num_splits"] && tp == "split_nd";
            uint32_t start = 0u;
            for (uint32_t i = 0u; i < parts; ++i) {
                EspLayerDesc piece;
                piece.op = EspOpType::Slice;
                piece.name = desc.name; piece.bottoms = desc.bottoms; piece.tops = {desc.tops[i]};
                piece.slice_dim = dim;
                if (sizes) {
                    piece.slice_start = start;
                    piece.slice_end = start += esp_detail::json_u32(ld, [NSString stringWithFormat:@"begin_%u", i], 0u);
                } else {
                    piece.slice_part = i; piece.slice_parts = parts;
                }
                if (vis.count(piece.tops[0])) dp->layers.push_back(std::move(piece));
            }
            continue;
        } else if (tp == "pool") {
            desc.op = EspOpType::Pool;
            desc.avg_or_max = esp_detail::json_u32(ld, @"avg_or_max", 1u);
            desc.Nx = esp_detail::json_u32(ld, @"size_x", 1u);
            desc.Ny = esp_detail::json_u32(ld, @"size_y", 1u);
            desc.sx = esp_detail::json_u32(ld, @"stride_x", 1u);
            desc.sy = esp_detail::json_u32(ld, @"stride_y", 1u);
            desc.pl = esp_detail::json_u32(ld, @"pad_l", 0u);
            desc.pr = esp_detail::json_u32(ld, @"pad_r", 0u);
            desc.pt = esp_detail::json_u32(ld, @"pad_t", 0u);
            desc.pb = esp_detail::json_u32(ld, @"pad_b", 0u);
            desc.pad_mode = esp_detail::json_u32(ld, @"pad_mode", 0u);
            desc.top_shape_style = esp_detail::json_u32(ld, @"top_shape_style", 0u);
            desc.global_pooling = (esp_detail::json_u32(ld, @"global_pooling", 0u) != 0u ||
                                   esp_detail::json_u32(ld, @"is_global", 0u) != 0u) ? 1u : 0u;
        } else if (tp == "transpose") {
            desc.op = EspOpType::Transpose;
            int32_t an = esp_detail::json_i32(ld, @"axis_n", 3);
            int32_t ak = esp_detail::json_i32(ld, @"axis_k", 2);
            int32_t ah = esp_detail::json_i32(ld, @"axis_h", 1);
            int32_t aw = esp_detail::json_i32(ld, @"axis_w", 0);
            if (an < 0 || an > 3 || ak < 0 || ak > 3 || ah < 0 || ah > 3 || aw < 0 || aw > 3) {
                fail_reason = "invalid transpose axis in " + desc.name;
                return false;
            }
            desc.perm[0] = static_cast<uint32_t>(3 - an);
            desc.perm[1] = static_cast<uint32_t>(3 - ak);
            desc.perm[2] = static_cast<uint32_t>(3 - ah);
            desc.perm[3] = static_cast<uint32_t>(3 - aw);
        } else if (tp == "elementwise") {
            desc.op = EspOpType::Elementwise;
            desc.ew_op = esp_detail::json_u32(ld, @"operation", 0u);
            const float alpha = number(ld, @"alpha", 1.0f), beta = number(ld, @"beta", 0.0f), eps = number(ld, @"eps", 1e-6f);
            desc.ew_alpha = alpha;
            const uint32_t espresso_op = desc.ew_op;
            const size_t n = desc.bottoms.size();
            bool relu = esp_detail::json_u32(ld, @"fused_relu", 0u) != 0u, known = n == 1u || n == 2u;
            /* Measured on Espresso's processor engine, one layer at a time:
             *   two inputs: 0 a(x+y)+b, 1 axy+b, 22 a min(x,y)+b, 23 a max(x,y)+b, 33 x-y, 102 x/y; 2 and 3 ignore y
             *   one input:  0,2 x+a; 1,3 ax; 10 1/x; 11 sqrt; 12 1/sqrt(x+eps); 13 x^a; 22,23 ax+b; 24 |x|; 25 max(x,a);
             *               27 e^x; 119 min(max(x,a),b) */
            if (n == 2u && (espresso_op == 2u || espresso_op == 3u)) desc.bottoms.resize(1u);
            if (desc.bottoms.size() == 2u) {
                if (espresso_op == 33u || espresso_op == 102u) {
                    desc.ew_op = espresso_op == 33u ? 2u : 3u;
                } else if (espresso_op == 0u || espresso_op == 1u || espresso_op == 22u || espresso_op == 23u) {
                    if (alpha != 1.0f || beta != 0.0f) then(linear(alpha, beta));
                } else {
                    known = false;
                }
                if (relu && after.empty()) { desc.fused_act = X1E_NPU_ACT_RELU; relu = false; }
            } else if (known) {
                switch (espresso_op) {
                case 0u: case 2u: case 1u: case 3u: case 25u:
                    desc.ew_op = espresso_op == 25u ? 25u : espresso_op & 1u;
                    desc.wt_bytes = 2u;
                    desc.wt_off = intern_scalar_f16(alpha);
                    if (relu) { desc.fused_act = X1E_NPU_ACT_RELU; relu = false; }
                    break;
                case 12u:
                    desc.ew_eps = eps;
                    desc.wt_bytes = 2u;
                    desc.wt_off = intern_scalar_f16(eps);
                    break;
                case 13u:
                    if (alpha == 2.0f) { desc.ew_op = 1u; desc.bottoms.push_back(desc.bottoms[0]); }
                    else if (alpha == 0.5f) become(unary(X1E_NPU_ACT_SQRT));
                    else known = false;
                    break;
                case 10u: {
                    EspLayerDesc one;
                    one.op = EspOpType::LoadConst;
                    one.name = desc.name; one.tops = {step_name()};
                    one.wt_bytes = 2u; one.wt_off = intern_scalar_f16(1.0f);
                    desc.ew_op = 3u;
                    desc.bottoms.insert(desc.bottoms.begin(), one.tops[0]);
                    dp->layers.push_back(std::move(one));
                    break;
                }
                case 11u: become(unary(X1E_NPU_ACT_SQRT)); break;
                case 22u: case 23u: become(linear(alpha, beta)); break;
                case 24u: become(unary(X1E_NPU_ACT_ABS)); break;
                case 27u: become(unary(X1E_NPU_ACT_EXP)); break;
                case 119u: clip(desc, alpha, beta); break;
                default: known = false;
                }
            }
            if (!known) {
                fail_reason = "unsupported elementwise operation=" + std::to_string(espresso_op) +
                              " n_in=" + std::to_string(n) + " in " + desc.name;
                return false;
            }
            if (relu) then(unary(X1E_NPU_ACT_RELU));
        } else if (tp == "activation") {
            desc.op = EspOpType::Activation;
            desc.act_mode = esp_detail::json_u32(ld, @"mode", 0u);
            desc.act_alpha = [ld[@"alpha"] isKindOfClass:[NSNumber class]] ? [ld[@"alpha"] floatValue] : 1.0f;
            desc.act_beta = [ld[@"beta"] isKindOfClass:[NSNumber class]] ? [ld[@"beta"] floatValue] : 0.0f;
            const float a = desc.act_alpha, b = desc.act_beta;
            switch (desc.act_mode) {
            case 0u: case 3u: break;
            case 1u: become(unary(X1E_NPU_ACT_TANH)); break;
            case 2u: { // x below 0 becomes a*x, which is the larger of the two for any a up to 1
                if (a > 1.0f) { fail_reason = "leaky relu that grows in " + desc.name; return false; }
                EspLayerDesc part = linear(a, 0.0f);
                part.name = desc.name; part.bottoms = desc.bottoms; part.tops = {step_name()};
                desc.op = EspOpType::Elementwise;
                desc.ew_op = 23u;
                desc.bottoms.push_back(part.tops[0]);
                dp->layers.push_back(std::move(part));
                break;
            }
            case 5u: // a*tanh(b*x)
                if (b != 1.0f) before(linear(b, 0.0f));
                become(unary(X1E_NPU_ACT_TANH));
                if (a != 1.0f) then(linear(a, 0.0f));
                break;
            case 6u: become(linear(a, b)); break;
            case 7u: before(linear(a, b)); clip(desc, 0.0f, 1.0f); break;
            case 14u: clip(desc, a, b); break;
            case 23u: // 1 from 0 upwards
                desc.op = EspOpType::Elementwise;
                desc.ew_op = 106u;
                desc.wt_bytes = 2u;
                desc.wt_off = intern_scalar_f16(0.0f);
                break;
            case 26u: become(unary(X1E_NPU_ACT_HARDSWISH)); break;
            default:
                fail_reason = "unsupported activation mode=" + std::to_string(desc.act_mode) + " in " + desc.name;
                return false;
            }
        } else if (tp == "upsample") {
            desc.op = EspOpType::Upsample;
            desc.ups_mode = esp_detail::json_u32(ld, @"mode", 1u);
            desc.ups_sx = esp_detail::json_u32(ld, @"scaling_factor_x", 1u);
            desc.ups_sy = esp_detail::json_u32(ld, @"scaling_factor_y", 1u);
            desc.ups_align_corners = esp_detail::json_u32(ld, @"align_corners", 0u);
            desc.ups_use_frac = (esp_detail::json_u32(ld, @"use_fractional_scale_factors", 0u) != 0u);
            desc.ups_frac_sx = [ld[@"fractional_scaling_factor_x"] isKindOfClass:[NSNumber class]]
                ? [ld[@"fractional_scaling_factor_x"] floatValue] : static_cast<float>(desc.ups_sx);
            desc.ups_frac_sy = [ld[@"fractional_scaling_factor_y"] isKindOfClass:[NSNumber class]]
                ? [ld[@"fractional_scaling_factor_y"] floatValue] : static_cast<float>(desc.ups_sy);
            if ((!desc.ups_use_frac && (!desc.ups_sx || !desc.ups_sy)) ||
                (desc.ups_use_frac && (desc.ups_frac_sx <= 0.0f || desc.ups_frac_sy <= 0.0f)) ||
                (desc.ups_mode != 0u && desc.ups_mode != 1u)) {
                fail_reason = "unsupported upsample params in " + desc.name;
                return false;
            }
        } else if (tp == "concat" || tp == "general_concat") {
            desc.op = EspOpType::Concat;
            if (tp == "general_concat" && esp_detail::json_u32(ld, @"nd_mode", 0u)) {
                /* A scalar may join a vector, so the output tells the rank. */
                if (!nd_dim(esp_detail::json_i32(ld, @"axis", 0), rank_of(desc.tops[0]), desc.concat_dim)) {
                    fail_reason = "unsupported concat axis in " + desc.name;
                    return false;
                }
            } else if (ld[@"axis"]) {
                int32_t ax = esp_detail::json_i32(ld, @"axis", 2);
                desc.concat_dim = (ax >= 0 && ax <= 3) ? static_cast<uint32_t>(3 - ax) : 1u;
            } else if ([ld[@"nd_mode"] isKindOfClass:[NSNumber class]] && [ld[@"nd_mode"] boolValue]) {
                desc.concat_dim = 3u;
            } else {
                desc.concat_dim = 1u;
            }
            if (desc.bottoms.size() == 1u) become([] { EspLayerDesc same; same.op = EspOpType::Reshape; return same; }());
            while (desc.bottoms.size() > 4u) { // an operation of the graph takes four inputs
                EspLayerDesc part;
                part.op = EspOpType::Concat;
                part.name = desc.name; part.tops = {step_name()};
                part.concat_dim = desc.concat_dim;
                part.bottoms.assign(desc.bottoms.begin(), desc.bottoms.begin() + 4);
                desc.bottoms.erase(desc.bottoms.begin(), desc.bottoms.begin() + 3);
                desc.bottoms[0] = part.tops[0];
                dp->layers.push_back(std::move(part));
            }
        } else if (tp == "slice") {
            desc.op = EspOpType::Slice;
            int32_t ax = esp_detail::json_i32(ld, @"axis", 2);
            if (ax < 0 || ax > 3) {
                fail_reason = "invalid slice axis in " + desc.name;
                return false;
            }
            desc.slice_dim = static_cast<uint32_t>(3 - ax);
            desc.slice_start = esp_detail::json_u32(ld, @"start", 0u);
            desc.slice_end = esp_detail::json_u32(ld, @"end", 0u);
        } else if (tp == "reshape") {
            desc.op = EspOpType::Reshape;
            desc.reshape_dst[0] = esp_detail::json_i32(ld, @"dst_n", 0);
            desc.reshape_dst[1] = esp_detail::json_i32(ld, @"dst_k", 0);
            desc.reshape_dst[2] = esp_detail::json_i32(ld, @"dst_h", 0);
            desc.reshape_dst[3] = esp_detail::json_i32(ld, @"dst_w", 0);
        } else if (tp == "reduce") {
            desc.op = EspOpType::Reduce;
            const uint32_t mode = esp_detail::json_u32(ld, @"mode", 0u);
            desc.red_mode = mode == 0u ? X1E_NPU_RED_SUM : mode == 1u ? X1E_NPU_RED_MEAN : X1E_NPU_RED_MAX;
            bool ok = mode <= 1u || mode == 9u;
            if (ld[@"nd_axis"]) {
                ok = ok && nd_dim(esp_detail::json_i32(ld, @"nd_axis", 1), rank_of(desc.bottoms[0]), desc.red_dim);
            } else if (ld[@"axis_mode"]) { // a bit for each of w, h, k, n and the sequence
                switch (esp_detail::json_u32(ld, @"axis_mode", 0u)) {
                case 1u: desc.red_dim = 3u; break;
                case 2u: desc.red_dim = 2u; break;
                case 3u: desc.red_dim = 2u; desc.red_dims = 2u; break;
                case 4u: desc.red_dim = 1u; break;
                case 7u: desc.red_dim = 1u; desc.red_dims = 3u; break;
                case 8u: desc.red_dim = 0u; break;
                case 31u: desc.red_dim = 0u; desc.red_dims = 4u; break;
                default: ok = false;
                }
            } else {
                const int32_t ax = esp_detail::json_i32(ld, @"axis", 2);
                ok = ok && ax >= 0 && ax <= 3;
                desc.red_dim = uint32_t(3 - ax);
            }
            if (!ok) {
                fail_reason = "unsupported reduce mode/axis in " + desc.name;
                return false;
            }
        } else if (tp == "batchnorm") {
            desc.op = EspOpType::BatchNorm;
            desc.bn_C = esp_detail::json_u32(ld, @"C", 0u);
            std::vector<float> bn_raw;
            if (esp_detail::json_u32(ld, @"training_instancenorm", 0u)) {
                fail_reason = "instance norm in " + desc.name;
                return false;
            }
            NSString *key = ld[@"blob_batchnorm_params"] ? @"blob_batchnorm_params" : @"blob_batchnorm_params_f16";
            if (desc.bn_C == 0u || !esp_detail::read_inline_or_blob_f32(ld, key, wtArch, desc.bn_C * 4u, bn_raw, fail_reason)) {
                if (fail_reason.empty()) fail_reason = "missing batchnorm parameters in " + desc.name;
                return false;
            }
            /* Espresso interleaved per-channel layout verified against EspressoCpu on SceneNet base.3 (C=64):
             * [gamma, beta, mean, std] where slot[3] is already std = sqrt(var + eps), NOT raw variance.
             * Therefore scale = gamma / std, shift = beta - mean * scale. */
            desc.bn_scale_f32.resize(desc.bn_C);
            desc.bn_shift_f32.resize(desc.bn_C);
            std::vector<uint16_t> sc16(desc.bn_C), sh16(desc.bn_C);
            for (uint32_t c = 0u; c < desc.bn_C; ++c) {
                float gamma = bn_raw[c * 4u + 0u];
                float beta  = bn_raw[c * 4u + 1u];
                float mean  = bn_raw[c * 4u + 2u];
                float stdv  = bn_raw[c * 4u + 3u];
                float sc = gamma / std::max(stdv, 1e-6f);
                float sh = beta - mean * sc;
                desc.bn_scale_f32[c] = sc;
                desc.bn_shift_f32[c] = sh;
                sc16[c] = f32_to_f16_bits(sc);
                sh16[c] = f32_to_f16_bits(sh);
            }
            desc.bn_scale_bytes = desc.bn_C * 2u;
            desc.bn_scale_off = wt_dedup.intern_raw(sc16.data(), desc.bn_scale_bytes);
            desc.bn_shift_bytes = desc.bn_C * 2u;
            desc.bn_shift_off = wt_dedup.intern_raw(sh16.data(), desc.bn_shift_bytes);
        } else {
            fail_reason = "unsupported espresso layer type: " + tp;
            return false;
        }
        dp->layers.push_back(std::move(desc));
        for (auto &d : after) dp->layers.push_back(std::move(d));
    }

    /* The network lists the shape of every blob for its default inputs. Ours must agree. */
    {
        esp_detail::ShapeMap shapes;
        std::vector<esp_detail::ResolvedLayer> resolved;
        for (size_t i = 0u; i < dp->in_names.size(); ++i) shapes[dp->in_names[i]] = dp->default_in_shapes[i];
        if (!esp_detail::infer_shapes(*dp, shapes, resolved, fail_reason)) return false;
        for (const auto &L : dp->layers) {
            auto want = shapeMap.find(L.tops[0]);
            if (want == shapeMap.end() || want->second == shapes[L.tops[0]]) continue;
            fail_reason = "unexpected output shape in " + L.name;
            return false;
        }
    }

    /* Fusion pass: Conv+BN weight folding, ReLU6 (relu->neg->max(-6)->neg), SiLU (Conv/X -> Sigmoid -> Mul) & Conv+ReLU6 */
    {
        std::unordered_map<std::string, int> use_cnt;
        std::unordered_map<std::string, size_t> prod_idx;
        for (size_t i = 0u; i < dp->layers.size(); ++i) {
            if (!dp->layers[i].tops.empty()) prod_idx[dp->layers[i].tops[0]] = i;
            for (const auto &bn : dp->layers[i].bottoms) use_cnt[bn]++;
        }
        for (const auto &on : dp->out_names) use_cnt[on]++;

        /* Pass 0: Fold Conv -> BatchNorm into Conv weights and bias */
        for (size_t i = 0u; i < dp->layers.size(); ++i) {
            auto &BN = dp->layers[i];
            if (BN.eliminated || BN.op != EspOpType::BatchNorm || BN.bottoms.empty() || BN.tops.empty()) continue;
            const std::string &x = BN.bottoms[0];
            auto pit = prod_idx.find(x);
            if (pit == prod_idx.end() || use_cnt[x] != 1) continue;
            auto &P = dp->layers[pit->second];
            if (P.eliminated || P.op != EspOpType::Conv || P.fused_act != X1E_NPU_ACT_NONE) continue;
            if (P.Co != BN.bn_C || P.raw_wvals.empty() || (P.raw_wvals.size() % P.Co) != 0u) continue;
            if (BN.bn_scale_f32.size() != P.Co || BN.bn_shift_f32.size() != P.Co) continue;

            const size_t per_oc = P.raw_wvals.size() / P.Co;
            for (uint32_t oc = 0u; oc < P.Co; ++oc) {
                const float sc = BN.bn_scale_f32[oc];
                float *wrow = P.raw_wvals.data() + (size_t)oc * per_oc;
                for (size_t k = 0u; k < per_oc; ++k) wrow[k] *= sc;
            }
            std::vector<uint16_t> w16(P.raw_wvals.size());
            for (size_t k = 0u; k < P.raw_wvals.size(); ++k) w16[k] = f32_to_f16_bits(P.raw_wvals[k]);
            P.wt_bytes = (uint32_t)(w16.size() * 2u);
            P.wt_off = wt_dedup.intern_raw(w16.data(), P.wt_bytes);

            std::vector<float> bnew(P.Co);
            std::vector<uint16_t> b16(P.Co);
            for (uint32_t oc = 0u; oc < P.Co; ++oc) {
                float b0 = (P.has_bias && oc < P.raw_bvals.size()) ? P.raw_bvals[oc] : 0.0f;
                bnew[oc] = b0 * BN.bn_scale_f32[oc] + BN.bn_shift_f32[oc];
                b16[oc] = f32_to_f16_bits(bnew[oc]);
            }
            P.raw_bvals = std::move(bnew);
            P.has_bias = true;
            P.bias_bytes = P.Co * 2u;
            P.bias_off = wt_dedup.intern_raw(b16.data(), P.bias_bytes);

            P.tops[0] = BN.tops[0];
            prod_idx[P.tops[0]] = pit->second;
            BN.eliminated = true;
        }

        /* Pass A: Fuse 4-layer decomposed ReLU6: relu -> linear(-1) -> max(-6) -> linear(-1) */
        for (size_t i = 0u; i < dp->layers.size(); ++i) {
            auto &L4 = dp->layers[i];
            if (L4.eliminated || L4.op != EspOpType::Activation || L4.act_mode != 6u || L4.act_alpha != -1.0f || L4.act_beta != 0.0f) continue;
            auto p3 = prod_idx.find(L4.bottoms[0]);
            if (p3 == prod_idx.end() || use_cnt[L4.bottoms[0]] != 1) continue;
            auto &L3 = dp->layers[p3->second];
            if (L3.eliminated || L3.op != EspOpType::Elementwise || L3.ew_op != 25u || L3.bottoms.size() != 1u || L3.ew_alpha != -6.0f) continue;
            auto p2 = prod_idx.find(L3.bottoms[0]);
            if (p2 == prod_idx.end() || use_cnt[L3.bottoms[0]] != 1) continue;
            auto &L2 = dp->layers[p2->second];
            if (L2.eliminated || L2.op != EspOpType::Activation || L2.act_mode != 6u || L2.act_alpha != -1.0f || L2.act_beta != 0.0f) continue;
            auto p1 = prod_idx.find(L2.bottoms[0]);
            if (p1 == prod_idx.end() || use_cnt[L2.bottoms[0]] != 1) continue;
            auto &L1 = dp->layers[p1->second];
            if (L1.eliminated || L1.op != EspOpType::Activation || L1.act_mode != 0u) continue;

            L1.op = EspOpType::Elementwise;
            L1.ew_op = 119u;
            L1.ew_alpha = 0.0f;
            L1.ew_beta = 6.0f;
            L1.fused_act = X1E_NPU_ACT_NONE;
            L1.tops[0] = L4.tops[0];
            prod_idx[L1.tops[0]] = p1->second;
            L2.eliminated = true;
            L3.eliminated = true;
            L4.eliminated = true;
        }

        /* Pass B: Conv + ReLU6 & SiLU */
        for (size_t i = 0u; i < dp->layers.size(); ++i) {
            auto &L = dp->layers[i];
            if (L.eliminated) continue;
            if (L.op == EspOpType::Elementwise && L.ew_op == 119u && L.bottoms.size() == 1u &&
                L.ew_alpha == 0.0f && L.ew_beta == 6.0f) {
                const std::string &x = L.bottoms[0];
                auto pit = prod_idx.find(x);
                if (pit != prod_idx.end() && use_cnt[x] == 1) {
                    auto &P = dp->layers[pit->second];
                    if (!P.eliminated && P.op == EspOpType::Conv && P.fused_act == X1E_NPU_ACT_NONE) {
                        P.fused_act = X1E_NPU_ACT_RELU6;
                        P.tops[0] = L.tops[0];
                        prod_idx[P.tops[0]] = pit->second;
                        L.eliminated = true;
                    }
                }
            } else if (L.op == EspOpType::Elementwise && L.ew_op == 1u && L.bottoms.size() == 2u) {
                const std::string &b0 = L.bottoms[0], &b1 = L.bottoms[1];
                int sig_side = -1;
                size_t sig_idx = 0u;
                for (int side = 0; side < 2; ++side) {
                    const std::string &cand = (side == 0) ? b0 : b1;
                    const std::string &other = (side == 0) ? b1 : b0;
                    auto pit = prod_idx.find(cand);
                    if (pit != prod_idx.end() && use_cnt[cand] == 1) {
                        const auto &S = dp->layers[pit->second];
                        if (!S.eliminated && S.op == EspOpType::Activation && S.act_mode == 3u && S.bottoms[0] == other) {
                            sig_side = side;
                            sig_idx = pit->second;
                            break;
                        }
                    }
                }
                if (sig_side >= 0) {
                    auto &S = dp->layers[sig_idx];
                    const std::string &x = S.bottoms[0];
                    auto pit_x = prod_idx.find(x);
                    if (pit_x != prod_idx.end() && use_cnt[x] == 2) {
                        auto &P = dp->layers[pit_x->second];
                        if (!P.eliminated && P.op == EspOpType::Conv && P.fused_act == X1E_NPU_ACT_NONE) {
                            P.fused_act = X1E_NPU_ACT_SILU;
                            P.tops[0] = L.tops[0];
                            prod_idx[P.tops[0]] = pit_x->second;
                            S.eliminated = true;
                            L.eliminated = true;
                            continue;
                        }
                    }
                    S.act_mode = 99u; /* SILU */
                    S.tops[0] = L.tops[0];
                    prod_idx[S.tops[0]] = sig_idx;
                    L.eliminated = true;
                }
            }
        }
        dp->layers.erase(
            std::remove_if(dp->layers.begin(), dp->layers.end(), [](const EspLayerDesc &d) { return d.eliminated; }),
            dp->layers.end());
    }

    /* Optional A_PREPACKED on static-shape Espresso nets */
    if (!dp->has_configurations && getenv("X1E_ANE_NO_APREPACK") == nullptr) {
        const char *esp_ig3 = getenv("X1E_ANE_ESP_IG3");
        const bool use_ig3 = !getenv("X1E_ANE_NO_IG3") && (!esp_ig3 || atoi(esp_ig3) != 0);
        esp_detail::ShapeMap shapes;
        std::vector<esp_detail::ResolvedLayer> resolved;
        for (size_t i = 0u; i < dp->in_names.size(); ++i) shapes[dp->in_names[i]] = dp->default_in_shapes[i];
        if (!esp_detail::infer_shapes(*dp, shapes, resolved, fail_reason)) return false;
        for (size_t li = 0u; li < dp->layers.size(); ++li) {
            auto &L = dp->layers[li];
            const auto &rp = resolved[li];
            if (L.op != EspOpType::Conv || L.raw_wvals.empty() || L.qf32) continue;
            const uint32_t N = rp.in_d4[0], Hi = rp.in_d4[2], Wi = rp.in_d4[3], Ho = rp.out_d4[2], Wo = rp.out_d4[3];
            const bool asym_pad = (rp.pt != rp.pb || rp.pl != rp.pr);
            const uint32_t eff_ph = asym_pad ? 0u : rp.pt, eff_pw = asym_pad ? 0u : rp.pl;
            const uint32_t eff_hi = asym_pad ? (Hi + rp.pt + rp.pb) : Hi, eff_wi = asym_pad ? (Wi + rp.pl + rp.pr) : Wi;
            const bool is_dw3 = (L.groups == L.Ci && L.Ci == L.Co && L.Ny == 3u && L.Nx == 3u &&
                                 L.sy == L.sx && eff_ph == eff_pw && !L.wt_kw_padded);
            if (is_dw3) continue;
            std::vector<uint16_t> pk;
            L.ig3 = use_ig3 &&
                    try_a_prepack_ig3_conv(N, L.Ci, eff_hi, eff_wi, L.Co, L.Ny, L.Nx,
                                           L.sy, L.sx, eff_ph, eff_pw, Ho, Wo, L.groups,
                                           L.wt_kw_padded, L.raw_wvals, pk, true);
            if (L.ig3 || try_a_prepack_nchw_conv(N, L.Ci, eff_hi, eff_wi, L.Co, L.Ny, L.Nx,
                                                 L.sy, L.sx, eff_ph, eff_pw, Ho, Wo, L.groups,
                                                 L.wt_kw_padded, L.raw_wvals, pk)) {
                if (L.ig3) L.wt_kw_padded = false;
                if (L.ig3 && getenv("X1E_ANE_LOG_IG3"))
                    fprintf(stderr, "[x1e-ane] Espresso IG3 %s %u->%u %ux%u\n",
                            L.name.c_str(), L.Ci, L.Co, eff_hi, eff_wi);
                L.a_prepacked = true;
                L.wt_bytes = (uint32_t)(pk.size() * 2u);
                L.wt_off = wt_dedup.intern_raw(pk.data(), L.wt_bytes);
            }
        }
    }
    for (auto &L : dp->layers) {
        std::vector<float>().swap(L.raw_wvals);
        std::vector<float>().swap(L.raw_bvals);
        std::vector<float>().swap(L.bn_scale_f32);
        std::vector<float>().swap(L.bn_shift_f32);
    }

    plan->total_wt_bytes = std::max<uint32_t>(4096u, static_cast<uint32_t>(plan->host_wt_init.size()));

    SubProc initial_sp;
    if (!esp_detail::compile_subproc_for_shapes(*dp, dp->default_in_shapes, initial_sp, fail_reason)) {
        return false;
    }

    if (dp->has_configurations) {
        initial_sp.name = "cfg0";
        plan->procs.push_back(std::move(initial_sp));
        dp->compiled_procs[0] = 0;
    } else {
        plan->inputs = std::move(initial_sp.inputs);
        plan->outputs = std::move(initial_sp.outputs);
        plan->total_in_bytes = initial_sp.total_in_bytes;
        plan->total_out_bytes = initial_sp.total_out_bytes;
        plan->total_ext_scratch_bytes = initial_sp.total_ext_scratch_bytes;
        plan->exec_plan = std::move(initial_sp.exec_plan);
    }

    plan->supported = true;
    out_plan = std::move(plan);
    out_dyn = std::move(dp);
    return true;
}

} // namespace x1e_ane
