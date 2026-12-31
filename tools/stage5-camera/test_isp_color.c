/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host test for the white balance and lens shading of x1e_isp.h on made-up RAW10 frames.
 * Build/run: cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 *   -Itools/stage5-camera tools/stage5-camera/test_isp_color.c -lm -o /tmp/test_isp_color && /tmp/test_isp_color
 */
#include <stdio.h>
#include <stdlib.h>
#include "x1e_isp.h"

enum { W = 1928, H = 1092, STRIDE = 2416, OW = 1920, OH = 1080 };
static uint8_t raw[STRIDE * H], rgb[OW * OH * 3];
static struct x1e_isp isp;
static int fails;

/* A gray wall lit by a lamp with the given white, a patch of another colour in the middle, noise, and the measured lens. */
static void scene(float whiteRG, float whiteBG, float share, float patchR, float patchB)
{
    const float half = sqrtf(share) * 0.5f;
    srand(1);
    memset(raw, 0, sizeof(raw));
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            const float r2 = x1e_isp_radius2((uint32_t)x, (uint32_t)y, W, H);
            const int patch = fabsf((float)x / W - 0.5f) < half && fabsf((float)y / H - 0.5f) < half;
            const float g = patch ? 220.0f : 160.0f;
            const int red = !(y & 1) && (x & 1), blue = (y & 1) && !(x & 1);
            float v = g;
            if (red) v = g * whiteRG * (patch ? patchR : 1.0f) / (1.0f + X1E_ISP_SHADE_R * r2);
            if (blue) v = g * whiteBG * (patch ? patchB : 1.0f) / (1.0f + X1E_ISP_SHADE_B * r2);
            const int q = (int)(v + 64.5f) + rand() % 9 - 4;
            uint8_t *p = raw + y * STRIDE + (x >> 2) * 5;
            p[x & 3] = (uint8_t)(q >> 2);
            p[4] = (uint8_t)(p[4] | (q & 3) << (2 * (x & 3)));
        }
}

/* Largest difference between the channels of the wall, in 8-bit steps, over the corners and the edges. */
static float cast(void)
{
    static const int at[8][2] = { { 20, 20 }, { 1840, 20 }, { 20, 1000 }, { 1840, 1000 },
                                  { 20, 500 }, { 1840, 500 }, { 930, 10 }, { 930, 1010 } };
    float worst = 0;
    for (int i = 0; i < 8; ++i) {
        float s[3] = { 0, 0, 0 };
        for (int y = 0; y < 60; ++y)
            for (int x = 0; x < 60; ++x)
                for (int c = 0; c < 3; ++c) s[c] += rgb[((at[i][1] + y) * OW + at[i][0] + x) * 3 + c] / 3600.0f;
        for (int c = 0; c < 3; c += 2)
            if (fabsf(s[c] - s[1]) > worst) worst = fabsf(s[c] - s[1]);
    }
    return worst;
}

static void check(const char *what, float limit)
{
    x1e_isp_init(&isp, 64);
    x1e_isp_white_balance(&isp, raw, STRIDE, W, H, 1.0f);
    x1e_isp_process(&isp, raw, STRIDE, W, H, 4, 6, OW, OH, rgb, OW * 3, X1E_ISP_RGB, 0);
    const float c = cast();
    printf("%-34s wb r %.2f b %.2f  cast of the gray wall %.1f\n", what, isp.wb[0], isp.wb[2], c);
    if (!(c <= limit)) { ++fails; printf("FAIL: more than %.1f\n", limit); }
}

int main(void)
{
    const float rg = X1E_ISP_WHITE_RG, bg = X1E_ISP_WHITE_BG;
    scene(rg, bg, 0.0f, 1, 1);                   check("gray wall", 3);
    scene(rg, bg, 0.4f, 1.9f, 0.85f);            check("face over 40 % of the picture", 3);
    scene(rg * 1.4f, bg / 1.4f, 0.3f, 1.9f, 0.85f); check("the same under a warm lamp", 3);
    scene(rg / 1.2f, bg * 1.2f, 0.3f, 1.9f, 0.85f); check("the same in daylight", 3);
    scene(rg, bg, 0.5f, 0.6f, 0.6f);             check("plants over half of the picture", 3);
    /* nothing neutral in sight: the gains must stay on the line of real lamps */
    scene(rg * 1.9f, bg * 0.85f, 0.0f, 1, 1);
    x1e_isp_init(&isp, 64);
    x1e_isp_white_balance(&isp, raw, STRIDE, W, H, 1.0f);
    const float p = isp.wb[0] * isp.wb[2] * rg * bg;
    printf("only skin: wb r %.2f b %.2f, off the line of lamps by %.2f\n", isp.wb[0], isp.wb[2], p);
    if (p < 0.89f || p > 1.11f) { ++fails; printf("FAIL\n"); }
    x1e_isp_plain(&isp);
    if (isp.shade[0] != 0 || isp.shade[1] != 0 || isp.wb[0] != 1) { ++fails; printf("FAIL: bars are not left alone\n"); }
    puts(fails ? "FAILED" : "PASS");
    return fails != 0;
}
