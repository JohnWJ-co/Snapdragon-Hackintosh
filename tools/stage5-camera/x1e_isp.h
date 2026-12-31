/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * x1e_isp.h: a small software ISP for the X1E front camera (OV02C10, 1928x1092 MIPI RAW10, SGRBG), plain C, header only.
 *
 *   statistics  black-level-corrected R/G/B means over a sparse grid; white balance from the near-neutral blocks
 *   process     unpack 10-bit -> black level -> bilinear demosaic -> lens shading, white balance, colour matrix -> sRGB
 *               gamma (LUT) into BGRA (or RGB) at the crop's size, optionally mirrored; an optional 2x box down-scale on the way
 *
 * Written for this project from the MIPI CSI-2 RAW10 layout and textbook bilinear demosaicing; no camera vendor code.
 */
#ifndef X1E_ISP_H
#define X1E_ISP_H
#include <math.h>
#include <stdint.h>
#include <string.h>

#define X1E_ISP_MAX_WIDTH 2048

/*
 * Measured on a Yoga Slim 7x with a white sheet filling the picture: raw R/G and B/G at the centre, and how both change
 * towards a corner (R/G falls by 10 %, B/G rises by 8 %, with the square of the distance; fit error 1 %).
 */
#define X1E_ISP_WHITE_RG 0.460f
#define X1E_ISP_WHITE_BG 0.661f
#define X1E_ISP_SHADE_R 0.106f
#define X1E_ISP_SHADE_B (-0.077f)

struct x1e_isp {
    uint32_t black;            /* 10-bit black level (64) */
    float wb[3];               /* R, G, B gains (G = 1) */
    float ccm[9];              /* row-major, applied to linear white-balanced RGB */
    float shade[2];            /* lens colour shading: R and B gain change from the centre to a corner, 0 = off */
    float exposure;            /* extra digital gain */
    uint8_t lut[4096];         /* linear 12-bit -> sRGB 8-bit */
    uint16_t rows[3][X1E_ISP_MAX_WIDTH + 4];
};

/* A mild saturation matrix (rows sum to 1); the sensor's own matrix is unknown, tuned by eye on this machine. */
static inline void x1e_isp_init(struct x1e_isp *isp, uint32_t black)
{
    static const float ccm[9] = { 1.55f, -0.40f, -0.15f, -0.30f, 1.55f, -0.25f, -0.05f, -0.50f, 1.55f };
    memset(isp, 0, sizeof(*isp));
    isp->black = black;
    isp->wb[0] = isp->wb[1] = isp->wb[2] = 1.0f;
    memcpy(isp->ccm, ccm, sizeof(ccm));
    isp->exposure = 1.0f;
    for (int i = 0; i < 4096; ++i) {
        const float l = (float)i / 4095.0f;
        const float s = l <= 0.0031308f ? 12.92f * l : 1.055f * powf(l, 1.0f / 2.4f) - 0.055f;
        int v = (int)(s * 255.0f + 0.5f);
        isp->lut[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
}

static inline uint16_t x1e_raw10_px(const uint8_t *line, uint32_t x)
{
    const uint8_t *g = line + (x >> 2) * 5u;
    const uint32_t k = x & 3u;
    return (uint16_t)((uint16_t)g[k] << 2 | ((g[4] >> (2u * k)) & 3u));
}

static inline void x1e_unpack_row(const uint8_t *line, uint32_t width, uint16_t *out)
{
    /* out[0..1] and out[width+2..3] mirror the edge with the same Bayer phase */
    for (uint32_t x = 0; x + 3u < width; x += 4u) {
        const uint8_t *g = line + (x >> 2) * 5u;
        const uint8_t lo = g[4];
        out[x + 2] = (uint16_t)(g[0] << 2 | (lo & 3u));
        out[x + 3] = (uint16_t)(g[1] << 2 | ((lo >> 2) & 3u));
        out[x + 4] = (uint16_t)(g[2] << 2 | ((lo >> 4) & 3u));
        out[x + 5] = (uint16_t)(g[3] << 2 | ((lo >> 6) & 3u));
    }
    out[0] = out[4];
    out[1] = out[3];
    out[width + 2] = out[width];
    out[width + 3] = out[width - 1u];
}

/* Black-corrected channel means (10-bit units) over every 8th row pair and every 8th pixel pair; SGRBG. */
static inline void x1e_isp_means(const uint8_t *raw, uint32_t stride, uint32_t width, uint32_t height, uint32_t black,
                                 float mean[3])
{
    double sum[3] = { 0, 0, 0 };
    uint32_t n[3] = { 0, 0, 0 };
    for (uint32_t y = 4; y + 1u < height; y += 8u) {
        const uint8_t *l0 = raw + (size_t)y * stride, *l1 = l0 + stride;
        for (uint32_t x = 4; x + 1u < width; x += 8u) {
            const int g0 = x1e_raw10_px(l0, x), r = x1e_raw10_px(l0, x + 1u);
            const int b = x1e_raw10_px(l1, x), g1 = x1e_raw10_px(l1, x + 1u);
            if (g0 >= 1000 || r >= 1000 || b >= 1000 || g1 >= 1000) continue; /* clipped: says nothing about colour */
            sum[0] += r - (int)black;
            sum[1] += (g0 + g1) * 0.5 - (int)black;
            sum[2] += b - (int)black;
            ++n[0]; ++n[1]; ++n[2];
        }
    }
    for (int c = 0; c < 3; ++c) mean[c] = n[c] ? (float)(sum[c] / n[c]) : 0.0f;
}

/* 0 at the centre of the frame, 1 in a corner. */
static inline float x1e_isp_radius2(uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    const float cx = (float)width * 0.5f, cy = (float)height * 0.5f, dx = (float)x - cx, dy = (float)y - cy;
    return (dx * dx + dy * dy) / (cx * cx + cy * cy);
}

/* For the sensor's own colour bars, which no lens or lamp has touched. */
static inline void x1e_isp_plain(struct x1e_isp *isp)
{
    isp->wb[0] = isp->wb[1] = isp->wb[2] = isp->exposure = 1.0f;
    isp->shade[0] = isp->shade[1] = 0.0f;
}

/*
 * Turns the lens correction on and sets the white balance, blended with the previous gains (alpha 0..1). A plain average of the picture follows whatever fills it: a
 * face or a wooden table pulls every gray towards cyan. Daylight and lamps move R/G and B/G in opposite directions and
 * leave their product about the same (assumed, anchored at the measured white), while skin and wood are far above it and
 * foliage far below. So only blocks near that product count, by brightness, and the result stays within 10 % of it.
 */
static inline void x1e_isp_white_balance(struct x1e_isp *isp, const uint8_t *raw, uint32_t stride, uint32_t width,
                                         uint32_t height, float alpha)
{
    enum { BLOCK = 16 };
    const float neutral = X1E_ISP_WHITE_RG * X1E_ISP_WHITE_BG;
    isp->shade[0] = X1E_ISP_SHADE_R;
    isp->shade[1] = X1E_ISP_SHADE_B;
    double near[3] = { 0, 0, 0 }, all[3] = { 0, 0, 0 };
    uint32_t blocks = 0, used = 0;
    for (uint32_t y = 0; y + BLOCK <= height; y += BLOCK) {
        for (uint32_t x = 0; x + BLOCK <= width; x += BLOCK) {
            int sr = 0, sg = 0, sb = 0, clipped = 0;
            for (uint32_t j = 0; j < BLOCK; j += 4u) {
                const uint8_t *l0 = raw + (size_t)(y + j) * stride, *l1 = l0 + stride;
                for (uint32_t i = 0; i < BLOCK; i += 4u) {
                    const int g0 = x1e_raw10_px(l0, x + i), r = x1e_raw10_px(l0, x + i + 1u);
                    const int b = x1e_raw10_px(l1, x + i), g1 = x1e_raw10_px(l1, x + i + 1u);
                    clipped |= g0 >= 1000 || r >= 1000 || b >= 1000 || g1 >= 1000;
                    sr += r; sg += g0 + g1; sb += b;
                }
            }
            const float bl = (float)isp->black, r2 = x1e_isp_radius2(x + BLOCK / 2, y + BLOCK / 2, width, height);
            const float g = (float)sg / 32.0f - bl;
            const float r = ((float)sr / 16.0f - bl) * (1.0f + isp->shade[0] * r2);
            const float b = ((float)sb / 16.0f - bl) * (1.0f + isp->shade[1] * r2);
            if (clipped || g < 6.0f || r < 2.0f || b < 2.0f) continue;
            ++blocks;
            all[0] += r; all[1] += g; all[2] += b;
            const float rg = r / g, bg = b / g, off = logf(rg * bg / neutral);
            if (rg < 0.28f || rg > 0.85f || off < -0.2f || off > 0.2f) continue;
            const float w = expf(-off * off * 100.0f);
            ++used;
            near[0] += w * r; near[1] += w * g; near[2] += w * b;
        }
    }
    if (!blocks) return;
    const double *m = used * 20u >= blocks ? near : all;
    float r = (float)(m[1] / m[0]), b = (float)(m[1] / m[2]);
    const float product = r * b * neutral;   /* 1 on the line, above it the gains would turn gray to magenta */
    const float keep = sqrtf(product < 0.9f ? 0.9f / product : product > 1.1f ? 1.1f / product : 1.0f);
    r *= keep;
    b *= keep;
    r = r < 0.8f ? 0.8f : r > 3.5f ? 3.5f : r;
    b = b < 0.8f ? 0.8f : b > 3.5f ? 3.5f : b;
    isp->wb[0] += (r - isp->wb[0]) * alpha;
    isp->wb[2] += (b - isp->wb[2]) * alpha;
    isp->wb[1] = 1.0f;
}

enum { X1E_ISP_BGRA = 0, X1E_ISP_RGB = 1 };

/*
 * Demosaics the window (x0, y0, outW, outH) of the frame (x0, y0 even so that the Bayer phase stays GRBG) into out
 * (pitch bytes per row). mirror flips left/right. format X1E_ISP_BGRA (4 bytes, A = 255) or X1E_ISP_RGB (3 bytes).
 */
static inline void x1e_isp_process(struct x1e_isp *isp, const uint8_t *raw, uint32_t stride, uint32_t width,
                                   uint32_t height, uint32_t x0, uint32_t y0, uint32_t outW, uint32_t outH, uint8_t *out,
                                   uint32_t pitch, int format, int mirror)
{
    if (width > X1E_ISP_MAX_WIDTH || x0 + outW > width || y0 + outH > height || (x0 | y0) & 1u) return;
    /* scale 10-bit (minus black) to the LUT's 12 bits, with white balance and the matrix folded into one 3x3 */
    const float range = 1023.0f - (float)isp->black;
    const float k = 4095.0f / range * isp->exposure;
    float m[9];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c) m[r * 3 + c] = isp->ccm[r * 3 + c] * isp->wb[c] * k;
    const int bl = (int)isp->black;
    const uint32_t bpp = format == X1E_ISP_RGB ? 3u : 4u;
    uint16_t *rows[3] = { isp->rows[0], isp->rows[1], isp->rows[2] };
    for (uint32_t oy = 0; oy < outH; ++oy) {
        const uint32_t y = y0 + oy;
        const uint32_t ys[3] = { y == 0 ? 1u : y - 1u, y, y + 1u >= height ? y - 1u : y + 1u };
        for (int i = 0; i < 3; ++i) x1e_unpack_row(raw + (size_t)ys[i] * stride, width, rows[i]);
        const uint16_t *up = rows[0] + 2, *mid = rows[1] + 2, *dn = rows[2] + 2;
        uint8_t *o = out + (size_t)oy * pitch;
        const int oddRow = (int)(y & 1u);
        const float cx = (float)width * 0.5f, dy = (float)y - (float)height * 0.5f;
        const float inv = 1.0f / (cx * cx + (float)height * (float)height * 0.25f);
        for (uint32_t ox = 0; ox < outW; ++ox) {
            const int x = (int)(x0 + ox);
            const int oddCol = x & 1;
            int R, G, B;
            const int c = mid[x];
            if (!oddRow && !oddCol) {            /* G on an R row */
                G = c; R = (mid[x - 1] + mid[x + 1]) >> 1; B = (up[x] + dn[x]) >> 1;
            } else if (!oddRow) {                /* R */
                R = c; G = (mid[x - 1] + mid[x + 1] + up[x] + dn[x]) >> 2;
                B = (up[x - 1] + up[x + 1] + dn[x - 1] + dn[x + 1]) >> 2;
            } else if (!oddCol) {                /* B */
                B = c; G = (mid[x - 1] + mid[x + 1] + up[x] + dn[x]) >> 2;
                R = (up[x - 1] + up[x + 1] + dn[x - 1] + dn[x + 1]) >> 2;
            } else {                             /* G on a B row */
                G = c; B = (mid[x - 1] + mid[x + 1]) >> 1; R = (up[x] + dn[x]) >> 1;
            }
            const float dx = (float)x - cx, r2 = (dx * dx + dy * dy) * inv;
            const float fr = (float)(R - bl) * (1.0f + isp->shade[0] * r2), fg = (float)(G - bl);
            const float fb = (float)(B - bl) * (1.0f + isp->shade[1] * r2);
            int vr = (int)(m[0] * fr + m[1] * fg + m[2] * fb);
            int vg = (int)(m[3] * fr + m[4] * fg + m[5] * fb);
            int vb = (int)(m[6] * fr + m[7] * fg + m[8] * fb);
            vr = vr < 0 ? 0 : vr > 4095 ? 4095 : vr;
            vg = vg < 0 ? 0 : vg > 4095 ? 4095 : vg;
            vb = vb < 0 ? 0 : vb > 4095 ? 4095 : vb;
            uint8_t *p = o + (size_t)(mirror ? outW - 1u - ox : ox) * bpp;
            if (format == X1E_ISP_RGB) {
                p[0] = isp->lut[vr]; p[1] = isp->lut[vg]; p[2] = isp->lut[vb];
            } else {
                p[0] = isp->lut[vb]; p[1] = isp->lut[vg]; p[2] = isp->lut[vr]; p[3] = 255;
            }
        }
    }
}

/* Temporal noise filter for dark scenes: acc += (cur - acc) * keep256 / 256 per byte (keep256 = 256: off). */
static inline void x1e_isp_temporal(uint8_t *acc, const uint8_t *cur, size_t n, uint32_t weight256)
{
    if (weight256 >= 256u) { memcpy(acc, cur, n); return; }
    for (size_t i = 0; i < n; ++i) {
        const int a = acc[i], d = (int)cur[i] - a;
        acc[i] = (uint8_t)(a + ((d * (int)weight256 + (d < 0 ? -128 : 128)) >> 8));
    }
}

/* Clamp to [lo, hi]. */
static inline uint8_t x1e_isp_clamp_u8(int v, int lo, int hi)
{
    return (uint8_t)(v < lo ? lo : v > hi ? hi : v);
}

/*
 * Convert BGRA8888 (sRGB, A=255) to NV12 / kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange (420v) using the
 * BT.709 matrix and video-range levels: Y in [16,235], Cb/Cr in [16,240] with 2x2 chroma averaging.
 * Width and height must be even. This is the common system-camera output format for video-call clients;
 * it avoids client-side BGRA->420v conversion and gives CMIO consistent BT.709 color tags.
 */
static inline void x1e_isp_bgra_to_420v(const uint8_t *bgra, size_t src_pitch,
                                        uint8_t *y_plane, size_t y_pitch,
                                        uint8_t *uv_plane, size_t uv_pitch,
                                        uint32_t width, uint32_t height)
{
    if (!bgra || !y_plane || !uv_plane || width < 2u || height < 2u || (width & 1u) || (height & 1u)) return;
    for (uint32_t y = 0; y < height; y += 2u) {
        const uint8_t *r0 = bgra + (size_t)y * src_pitch;
        const uint8_t *r1 = r0 + src_pitch;
        uint8_t *yo0 = y_plane + (size_t)y * y_pitch;
        uint8_t *yo1 = yo0 + y_pitch;
        uint8_t *uv = uv_plane + (size_t)(y / 2u) * uv_pitch;
        for (uint32_t x = 0; x < width; x += 2u) {
            const uint8_t *p[4] = { r0 + (size_t)x * 4u, r0 + (size_t)(x + 1u) * 4u,
                                    r1 + (size_t)x * 4u, r1 + (size_t)(x + 1u) * 4u };
            int rsum = 0, gsum = 0, bsum = 0;
            for (int i = 0; i < 4; ++i) {
                const int b = p[i][0], g = p[i][1], r = p[i][2];
                rsum += r; gsum += g; bsum += b;
                /* BT.709 video-range Y: 0.182586 R + 0.614231 G + 0.062007 B + 16 */
                const int yv = ((47 * r + 157 * g + 16 * b + 128) >> 8) + 16;
                uint8_t *dst = (i < 2 ? yo0 : yo1) + x + (i & 1);
                *dst = x1e_isp_clamp_u8(yv, 16, 235);
            }
            const int ra = (rsum + 2) >> 2, ga = (gsum + 2) >> 2, ba = (bsum + 2) >> 2;
            /* BT.709 video-range Cb/Cr, zero-sum coefficients so neutral gray maps to 128 */
            const int cb = ((-26 * ra - 86 * ga + 112 * ba + 128) >> 8) + 128;
            const int cr = ((112 * ra - 102 * ga - 10 * ba + 128) >> 8) + 128;
            uv[x] = x1e_isp_clamp_u8(cb, 16, 240);
            uv[x + 1u] = x1e_isp_clamp_u8(cr, 16, 240);
        }
    }
}

#endif
