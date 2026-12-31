/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host test for x1e_isp_bgra_to_420v (BT.709 video-range 420v conversion).
 * Build/run: cc -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
 *   -Itools/stage5-camera tools/stage5-camera/test_isp_420v.c -lm -o /tmp/test_isp_420v && /tmp/test_isp_420v
 */
#include <stdio.h>
#include <string.h>
#include "x1e_isp.h"

static int fails;
#define CHECK(cond) do { if (!(cond)) { fails++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static void fill_case(uint8_t b, uint8_t g, uint8_t r, uint8_t wantY, uint8_t wantCb, uint8_t wantCr)
{
    uint8_t bgra[4 * 4 * 4];
    for (int i = 0; i < 16; ++i) {
        bgra[i * 4] = b; bgra[i * 4 + 1] = g; bgra[i * 4 + 2] = r; bgra[i * 4 + 3] = 255;
    }
    uint8_t y[4 * 4], uv[2 * 4];
    memset(y, 0, sizeof(y)); memset(uv, 0, sizeof(uv));
    x1e_isp_bgra_to_420v(bgra, 16, y, 4, uv, 4, 4, 4);
    for (int i = 0; i < 16; ++i) CHECK(y[i] == wantY);
    for (int row = 0; row < 2; ++row)
        for (int bx = 0; bx < 2; ++bx) {
            CHECK(uv[row * 4 + bx * 2] == wantCb);
            CHECK(uv[row * 4 + bx * 2 + 1] == wantCr);
        }
}

int main(void)
{
    fill_case(0, 0, 0, 16, 128, 128);           /* black */
    fill_case(255, 255, 255, 235, 128, 128);    /* white */
    fill_case(128, 128, 128, 126, 128, 128);    /* neutral */
    fill_case(0, 0, 255, 63, 102, 240);         /* red */
    fill_case(0, 255, 0, 172, 42, 26);          /* green */
    fill_case(255, 0, 0, 32, 240, 118);         /* blue */

    /* 2x2 chroma averaging on a vertical split: left black, right white. */
    uint8_t bgra[4 * 4 * 4];
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) {
            uint8_t *p = bgra + ((size_t)y * 4 + x) * 4;
            uint8_t v = x < 2 ? 0 : 255;
            p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    uint8_t y[4 * 4], uv[2 * 4];
    memset(uv, 0, sizeof(uv));
    x1e_isp_bgra_to_420v(bgra, 16, y, 4, uv, 4, 4, 4);
    for (int yy = 0; yy < 4; ++yy) {
        CHECK(y[yy * 4 + 0] == 16 && y[yy * 4 + 1] == 16);
        CHECK(y[yy * 4 + 2] == 235 && y[yy * 4 + 3] == 235);
    }
    for (int row = 0; row < 2; ++row)
        for (int bx = 0; bx < 2; ++bx) {
            CHECK(uv[row * 4 + bx * 2] == 128 && uv[row * 4 + bx * 2 + 1] == 128);
        }

    /* Odd dimensions and null pointers must not write. */
    uint8_t guardY[4] = { 0xAA, 0xAA, 0xAA, 0xAA };
    uint8_t guardUV[4] = { 0xBB, 0xBB, 0xBB, 0xBB };
    uint8_t zero[16] = { 0 };
    x1e_isp_bgra_to_420v(zero, 12, guardY, 3, guardUV, 3, 3, 3);
    for (int i = 0; i < 4; ++i) { CHECK(guardY[i] == 0xAA); CHECK(guardUV[i] == 0xBB); }
    x1e_isp_bgra_to_420v(NULL, 16, guardY, 4, guardUV, 4, 4, 4);
    for (int i = 0; i < 4; ++i) { CHECK(guardY[i] == 0xAA); CHECK(guardUV[i] == 0xBB); }

    printf("test_isp_420v: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
