/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Software stand-ins for the HMX packets used by the GEMM tests. Keep the
 * skel's real tile loops, range arguments, padding, packing and unpacking. */
#include "../npu_hmx.h"

int qurt_hvx_lock(int mode) { (void)mode; return 0; }
int qurt_hvx_unlock(void) { return 0; }

static HVX_Vector emu_i32_to_float(HVX_Vector v) {
    emu_vec_t x = { .v = v };
    for (unsigned i = 0; i < 32; ++i) x.f[i] = (float)(int32_t)x.u[i];
    return x.v;
}
#undef Q6_Vsf_equals_Vw
#define Q6_Vsf_equals_Vw emu_i32_to_float

static float fp_acc[32][32];
static int32_t int_acc[32][32];
static const int32_t *bias_regs;
static unsigned packet_errors;

/* Row pairs interleaved by halfword. */
static unsigned half_lane(unsigned r, unsigned c) {
    return (r / 2) * 64 + c * 2 + r % 2;
}

/* What the hardware does not forgive. Low address bits are ignored and a
 * read across a 4 MiB bank is a bus error. scratch is 4 MiB aligned. */
static int bad_region(const void *p, unsigned range, unsigned tile) {
    unsigned first = (unsigned)(uintptr_t)p;
    return first % tile || (first >> 22) != ((first + range) >> 22);
}

static void fp_packet(const void *a, const void *b, uint32_t range) {
    const __fp16 *x = a, *y = b;
    if (range > 65535 || (range & 2047) != 2047 ||
        bad_region(a, range, 2048) || bad_region(b, range, 2048)) { ++packet_errors; return; }
    for (unsigned off = 0; off <= range / 2; off += 1024) {
        for (unsigned r = 0; r < 32; ++r) {
            for (unsigned k = 0; k < 32; ++k) {
                float v = x[off + half_lane(r, k)];
                if (v == 0) continue; /* sparse input keeps the 1024 case cheap */
                for (unsigned c = 0; c < 32; ++c)
                    fp_acc[r][c] += v * (float)y[off + half_lane(k, c)];
            }
        }
    }
}

static void fp_store(void *out, unsigned relu) {
    __fp16 *tile = out;
    if (bad_region(out, 2047, 2048)) { ++packet_errors; return; }
    for (unsigned r = 0; r < 32; ++r) {
        for (unsigned c = 0; c < 32; ++c) {
            float v = fp_acc[r][c];
            tile[half_lane(r, c)] = (__fp16)(relu && v < 0 ? 0 : v);
        }
    }
}

static unsigned byte_lane(unsigned r, unsigned c) {
    return (r / 4) * 128 + c * 4 + r % 4;
}

static void int_packet(const uint8_t *a, unsigned ar, const int8_t *b, unsigned br) {
    if (ar > 65535 || (ar & 2047) != 2047 || br != ar / 2 ||
        bad_region(a, ar, 2048) || bad_region(b, br, 1024)) { ++packet_errors; return; }
    for (unsigned off = 0; off <= ar; off += 2048)
        for (unsigned r = 0; r < 32; ++r)
            for (unsigned k = 0; k < 32; ++k)
                for (unsigned c = 0; c < 32; ++c)
                    int_acc[r][c] += a[off + byte_lane(r, k)] * b[off / 2 + byte_lane(k, c)];
}

static void int_store(uint8_t *out) {
    if (bad_region(out, 2047, 2048)) { ++packet_errors; return; }
    unsigned shift = 24 - ((unsigned)bias_regs[0] >> 10);
    if (shift > 22) { ++packet_errors; return; }
    for (unsigned r = 0; r < 32; ++r)
        for (unsigned c = 0; c < 32; ++c)
            out[byte_lane(r, c)] = (uint8_t)((int_acc[r][c] + bias_regs[32 + c]) >> shift);
}

#define hmx_clracc_f16() __builtin_memset(fp_acc, 0, sizeof(fp_acc))
#define hmx_load_mpy_deep_f16 fp_packet
#define hmx_store_after_f16(dst, scale) fp_store(dst, 0)
#define hmx_store_after_pos_f16(dst, scale) fp_store(dst, 1)
#define hmx_set_bias_vtcm(p) (bias_regs = (const int32_t *)(p))
#define hmx_clracc_int() __builtin_memset(int_acc, 0, sizeof(int_acc))
#define hmx_load_mpy_deep_u8_s8_sm(a, ar, b, br) int_packet(a, ar, (const int8_t *)(b), br)
#define hmx_cvt_ub(ctrl) ((void)(ctrl))
#define hmx_store_cvt_sm(dst, range) int_store(dst)
