/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Softmax over an inner axis and x * sigmoid(1.702 x), against an fp32 reference. */
static float ref_exp(float x) {
    const int k = (int)(x * 1.44269504f + (x < 0 ? -0.5f : 0.5f));
    const float r = (x - (float)k * 0.693359375f) + (float)k * 2.12194440e-4f;
    float p = 1.0f;
    for (int i = 9; i > 0; --i) p = 1.0f + p * r / (float)i;
    union { uint32_t u; float f; } scale = { (uint32_t)(k + 127) << 23 };
    return k < -126 ? 0.0f : p * scale.f;
}

static float magnitude(float x) { return x < 0 ? -x : x; }

static int activation_result(const char *name, uint32_t a, uint32_t b, uint32_t c, float err, float limit, uint32_t bad) {
    bad += !(err <= limit);
    out_str(bad ? "FAIL " : "ok   "); out_str(name);
    out_str(" "); out_u(a); out_str("/"); out_u(b); out_str("/"); out_u(c);
    out_str(" err(1e-6)="); out_u((uint32_t)(err * 1e6f)); out_str(" bad="); out_u(bad); out_str("\n");
    return bad ? 1 : 0;
}

static int run_softmax_axis(uint32_t R, uint32_t D, uint32_t inner, int kept, int in_place) {
    const uint32_t n = R * D * inner, room = 4u * 2u * D * sizeof(HVX_Vector);
    __fp16 *out = in_place ? g_in : g_out;
    for (uint32_t i = 0; i < n; ++i) weights[i] = g_in[i] = (__fp16)(rnd() * 12.0f);
    out[n] = 777.0f;
    memset(scratch, 0xa5, room + 128u);
    x1e_gtensor_resolved_t ti, to;
    ti.ptr = g_in; ti.dtype = X1E_NPU_DTYPE_FP16; to.ptr = out; to.dtype = X1E_NPU_DTYPE_FP16;
    x1e_softmax_ctx_t sc = { &ti, &to, D, R, inner, kept ? (HVX_Vector *)scratch : NULL };
    for (uint32_t t = 0; t < 4u; ++t) x1e_softmax_axis_worker(t, 4u, &sc);
    float err = 0;
    for (uint32_t r = 0; r < R; ++r)
        for (uint32_t i = 0; i < inner; ++i) {
            const uint32_t at = r * D * inner + i;
            float top = weights[at], sum = 0;
            for (uint32_t d = 1; d < D; ++d) if (weights[at + d * inner] > top) top = weights[at + d * inner];
            for (uint32_t d = 0; d < D; ++d) sum += ref_exp(weights[at + d * inner] - top);
            for (uint32_t d = 0; d < D; ++d) {
                const float e = magnitude(out[at + d * inner] - ref_exp(weights[at + d * inner] - top) / sum);
                if (!(e <= err)) err = e;
            }
        }
    uint32_t bad = (float)out[n] != 777.0f;
    for (uint32_t i = 0; i < 128u; ++i) bad += scratch[room + i] != 0xa5;
    return activation_result(kept ? (in_place ? "softmax kept in place" : "softmax kept") : "softmax", R, D, inner, err, 6e-4f, bad);
}

static int run_gelu_sigmoid(uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) { g_in[i] = (__fp16)(rnd() * (i & 1u ? 40.0f : 4.0f)); g_out[i] = (__fp16)1234.0f; }
    g_out[n] = 777.0f;
    x1e_unary_ctx_t uc = { g_in, g_out, n, X1E_NPU_ACT_GELU_SIGMOID };
    for (uint32_t t = 0; t < 4u; ++t) x1e_gelu_sigmoid_worker(t, 4u, &uc);
    float err = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const float x = g_in[i], want = x / (1.0f + ref_exp(-1.702f * x));
        const float e = magnitude(g_out[i] - want) / (magnitude(want) + 0.25f);
        if (!(e <= err)) err = e;
    }
    return activation_result("gelu sigmoid", n, 0, 0, err, 1e-3f, (float)g_out[n] != 777.0f);
}

static int run_activations(void) {
    static const uint32_t depth[] = { 2, 3, 4, 5, 8, 77 }, width[] = { 2, 63, 64, 65, 200 };
    int fails = 0;
    out_str("== softmax over an axis / gelu sigmoid\n");
    for (unsigned d = 0; d < sizeof(depth) / 4; ++d)
        for (unsigned w = 0; w < sizeof(width) / 4; ++w)
            for (int kept = 0; kept < 2; ++kept) fails += run_softmax_axis(3, depth[d], width[w], kept, 0);
    fails += run_softmax_axis(2, 77, 128, 1, 1);
    static const uint32_t sizes[] = { 1, 63, 64, 127, 128, 129, 1000, 6144, 6145 };
    for (unsigned i = 0; i < sizeof(sizes) / 4; ++i) fails += run_gelu_sigmoid(sizes[i]);
    return fails;
}
