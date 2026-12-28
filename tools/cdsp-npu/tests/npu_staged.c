/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Run manually with the daemon already online. Pass a new log file name. */
#include "../x1e_npu.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif
#include <time.h>
#include <unistd.h>

static x1e_npu_session_t *session;
static uint32_t module;
static FILE *logfile;
static volatile sig_atomic_t logfd;
static char stage[80];
static double started;
static size_t pad, tail; /* unused bytes before and after the data of each buffer */
static unsigned repeats;
static float tolerance;

static double milliseconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static void timeout_handler(int sig) {
    (void)sig;
    static const char msg[] = "超时，停止测试\n";
    write(logfd, msg, sizeof(msg) - 1);
    fsync(logfd);
    write(STDERR_FILENO, msg, sizeof(msg) - 1);
    _exit(124);
}

static void record(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void record(const char *format, ...) {
    char message[512];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    double now = milliseconds() - started;
    if (fprintf(logfile, "%9.2f ms %s %s\n", now, stage, message) < 0 ||
        fflush(logfile) || fsync(logfd)) {
        perror("日志写入失败");
        exit(2);
    }
    printf("%9.2f ms %s %s\n", now, stage, message);
    fflush(stdout);
}

/* Read-only counters. They tell a dead user process from a stuck transport. */
static void counters(const char *when) {
    char text[2048];
#ifdef __APPLE__
    static const char *const names[] = { "debug.x1e_cdsp_stats", "debug.x1e_cdsp_pas_status" };
    for (unsigned i = 0; i < 2; ++i) {
        size_t size = sizeof(text) - 1;
        if (sysctlbyname(names[i], text, &size, NULL, 0)) continue;
        text[size] = 0;
        for (char *p = text; *p; p += strnlen(p, 400)) record("%s %s %.400s", when, names[i], p);
    }
#endif
    FILE *f = fopen("/var/run/x1e-npud.stats", "r");
    if (!f) return;
    while (fgets(text, sizeof(text), f)) {
        text[strcspn(text, "\n")] = 0;
        record("%s npud %.400s", when, text);
    }
    fclose(f);
}

static void failed(void) {
    counters("失败时");
    sleep(2);
    counters("2 秒后");
    exit(1);
}

static void checked(const char *step, int rc) {
    record("%s 结束 rc=%d (0x%08x)", step, rc, (unsigned)rc);
    if (rc) failed();
}

/* On any failure close only the daemon socket. It owns the mappings and
 * cleans up on disconnect. Never send another invoke after a failure. */
static void disconnect(void) {
    if (session) x1e_npu_close(session);
}

typedef struct {
    x1e_npu_buf_t buffers[3];
    x1e_npu_arg_t args[4];
    float *reference;
    unsigned count;
} test_case;

static test_case prepare(const char *name, unsigned n, unsigned flags,
                         size_t a_bytes, size_t b_bytes, unsigned count, size_t width) {
    snprintf(stage, sizeof(stage), "%s N=%u f=%u", name, n, flags);
    record("准备开始");
    test_case t = { .count = count };
    const size_t sizes[] = { a_bytes, b_bytes, width * count };
    const size_t extra = pad + tail;
    for (unsigned i = 0; i < 3; ++i) {
        x1e_npu_buf_t *buf = &t.buffers[i];
        record("分配 %u 开始 bytes=%zu offset=%zu", i, sizes[i] + extra, pad);
        int rc = x1e_npu_alloc(session, sizes[i] + extra, 0, buf);
        checked("分配", rc ? rc : (buf->cpu_ptr && buf->buf_id ? 0 : -EFAULT));
        t.args[i + 1] = (x1e_npu_arg_t){ NULL, sizes[i], buf->buf_id, (uint32_t)pad };
    }
    t.reference = calloc(count, sizeof(float));
    if (!t.reference) checked("CPU 分配", -ENOMEM);
    return t;
}

static void execute(test_case *t, uint32_t method, void *params, size_t bytes) {
    t->args[0] = (x1e_npu_arg_t){ params, bytes, 0, 0 };
    uint8_t *base = t->buffers[2].cpu_ptr;
    const size_t used = t->args[3].len, total = pad + used + tail;
    void *out = base + pad;
    record("准备结束");
    for (unsigned pass = 0; pass < 2 + repeats; ++pass) {
        const char *step = pass > 1 ? "连续" : pass ? "正式" : "预热";
        memset(base, 0xff, total); /* NaN even if the previous pass succeeded */
        record("%s 开始", step);
        double t0 = milliseconds();
        int rc = x1e_npu_invoke(session, module, X1E_NPU_SCALARS_MAKE(method, 3, 1), t->args, 5000);
        record("%s 用时 %.3f ms", step, milliseconds() - t0);
        checked(step, rc);
        /* Kernels before the page address fix drop arg.offset and still
         * report success. The zero inputs then give zeros at the start. */
        if (pad) {
            size_t start = 0, untouched = 0;
            for (size_t i = 0; i < used; ++i) {
                start += base[i] == 0;
                untouched += base[pad + i] == 0xff;
            }
            if (start == used && untouched == used) {
                record("%s 驱动忽略了偏移，结果写在缓冲区开头", step);
                break;
            }
        }
        record("%s 比对开始", step);
        for (unsigned i = 0; i < t->count; ++i) {
            float got = method == X1E_NPU_SKEL_METHOD_GEMM_Q4_0 ? ((float *)out)[i] : (float)((__fp16 *)out)[i];
            float diff = got - t->reference[i];
            if (!(diff <= tolerance && diff >= -tolerance)) {
                record("%s 比对失败 index=%u CPU=%g NPU=%g", step, i, t->reference[i], got);
                failed();
            }
        }
        for (size_t i = 0; i < total; ++i) {
            if ((i < pad || i >= pad + used) && base[i] != 0xff) {
                record("%s 越界写入 byte=%zu", step, i);
                failed();
            }
        }
        record("%s 比对通过 count=%u", step, t->count);
    }
    for (unsigned i = 0; i < 3; ++i) x1e_npu_free(session, &t->buffers[i]);
    free(t->reference);
    record("本级结束");
}

/* Small integer inputs give exact half-precision sums, including partial
 * sums. Compute every output on CPU before dispatch. */
static void gemm(const char *name, unsigned M, unsigned N, unsigned K, unsigned flags) {
    test_case t = prepare(name, N, flags, (size_t)M * K * 2, (size_t)N * K * 2, M * N, 2);
    __fp16 *a = (__fp16 *)((uint8_t *)t.buffers[0].cpu_ptr + pad);
    __fp16 *b = (__fp16 *)((uint8_t *)t.buffers[1].cpu_ptr + pad);
    float *rows = malloc((size_t)N * K * sizeof(float)); /* K x N, floats, whatever layout B has */
    if (!rows) checked("CPU 分配", -ENOMEM);
    uint32_t seed = 13;
    for (size_t i = 0; i < (size_t)M * K; ++i) {
        seed = seed * 1664525u + 1013904223u;
        a[i] = (int)((seed >> 16) % 3) - 1;
    }
    for (unsigned k = 0; k < K; ++k) {
        for (unsigned j = 0; j < N; ++j) {
            seed = seed * 1664525u + 1013904223u;
            int v = (int)((seed >> 24) % 3) - 1;
            rows[(size_t)k * N + j] = v;
            b[(flags & X1E_NPU_GEMM_FLAG_TRANSB) ? (size_t)j * K + k : (size_t)k * N + j] = v;
        }
    }
    for (unsigned i = 0; i < M; ++i) {
        float *ref = t.reference + (size_t)i * N;
        for (unsigned k = 0; k < K; ++k) {
            const float x = a[(size_t)i * K + k], *w = rows + (size_t)k * N;
            if (x == 0) continue;
            for (unsigned j = 0; j < N; ++j) ref[j] += x * w[j];
        }
    }
    free(rows);
    uint32_t params[] = { M, N, K, flags };
    record("M=%u N=%u K=%u", M, N, K);
    execute(&t, X1E_NPU_SKEL_METHOD_GEMM_FP16, params, sizeof(params));
}

/* The graph adds a skip. */
static void graph(unsigned n, unsigned trans) {
    unsigned bytes = n * n * 2;
    test_case t = prepare("EXEC_GRAPH", n, trans, bytes, bytes, n * n, 2);
    __fp16 *a = t.buffers[0].cpu_ptr, *b = t.buffers[1].cpu_ptr;
    uint32_t seed = 13;
    for (unsigned i = 0; i < n * n; ++i) {
        seed = seed * 1664525u + 1013904223u;
        a[i] = (int)((seed >> 16) % 3) - 1;
        b[i] = (int)((seed >> 24) % 3) - 1;
    }
    for (unsigned i = 0; i < n; ++i) {
        for (unsigned k = 0; k < n; ++k) {
            float x = a[i * n + k];
            for (unsigned j = 0; j < n; ++j)
                t.reference[i * n + j] += x * (float)b[trans ? j * n + k : k * n + j];
        }
    }
    for (unsigned i = 0; i < n * n; ++i) t.reference[i] += (float)a[i];
    struct {
        x1e_npu_graph_hdr_t hdr;
        x1e_npu_graph_tensor_t tensors[4];
        x1e_npu_graph_op_t ops[2];
    } plan = {
        .hdr = { .magic = X1E_NPU_GRAPH_MAGIC, .version = 1, .n_tensors = 4, .n_ops = 2, .arena_bytes = bytes },
        .ops = {
            { .opcode = X1E_NPU_GOP_GEMM_F16, .flags = trans, .n_inputs = 2, .in = {0, 1}, .out = 3, .p = {n, n, n} },
            { .opcode = X1E_NPU_GOP_BINARY_EW, .n_inputs = 2, .in = {3, 0}, .out = 2, .p = {X1E_NPU_BIN_ADD} }
        }
    };
    for (unsigned i = 0; i < 4; ++i) {
        plan.tensors[i] = (x1e_npu_graph_tensor_t){
            i == 3 ? X1E_NPU_TLOC_VTCM_ARENA : X1E_NPU_TLOC_EXT_BUF,
            X1E_NPU_DTYPE_FP16, i == 3 ? 0 : i + 1, 0, bytes, {1, 1, n, n}
        };
    }
    execute(&t, X1E_NPU_SKEL_METHOD_EXEC_GRAPH, &plan, sizeof(plan));
}

static void q4(void) {
    enum { M = 4, N = 256, K = 512 };
    typedef struct { __fp16 scale; uint8_t pair[16]; } block;
    _Static_assert(sizeof(block) == 18, "Q4_0 block");
    test_case t = prepare("GEMM_Q4_0", N, 0, M * K * 4, N * (K / 32) * sizeof(block), M * N, 4);
    float *a = t.buffers[0].cpu_ptr;
    block *b = t.buffers[1].cpu_ptr;
    for (unsigned i = 0; i < M * K; ++i) a[i] = (int)(i % 13) - 6;
    for (unsigned i = 0; i < N * (K / 32); ++i) {
        b[i].scale = (i & 1) ? 0.25f : 0.5f;
        for (unsigned j = 0; j < 16; ++j) b[i].pair[j] = (uint8_t)(i * 43 + j * 19);
    }
    for (unsigned i = 0; i < M; ++i) {
        for (unsigned j = 0; j < N; ++j) {
            for (unsigned k = 0; k < K; ++k) {
                block *w = &b[(j * K + k) / 32];
                int pair = w->pair[k % 16];
                int q = k % 32 < 16 ? pair & 15 : pair >> 4;
                t.reference[i * N + j] += a[i * K + k] * (float)w->scale * (q - 8);
            }
        }
    }
    uint32_t params[] = { M, N, K, 0 };
    execute(&t, X1E_NPU_SKEL_METHOD_GEMM_Q4_0, params, sizeof(params));
}

static void conv(void) {
    enum { C = 16, H = 16, W = 16, count = C * H * W };
    test_case t = prepare("CONV2D_FP16 3x3", C, 0, count * 2, 9 * C * C * 2, count, 2);
    __fp16 *a = t.buffers[0].cpu_ptr, *b = t.buffers[1].cpu_ptr;
    for (int i = 0; i < count; ++i) a[i] = (i % 7) - 3;
    for (int i = 0; i < 9 * C * C; ++i) b[i] = (i % 5) - 2;
    for (int o = 0; o < C; ++o) {
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                float sum = 0;
                for (int c = 0; c < C; ++c) {
                    for (int k = 0; k < 9; ++k) {
                        int yy = y + k / 3 - 1, xx = x + k % 3 - 1;
                        if (yy < 0 || yy >= H || xx < 0 || xx >= W) continue;
                        sum += (float)a[(c * H + yy) * W + xx] * (float)b[(o * C + c) * 9 + k];
                    }
                }
                t.reference[(o * H + y) * W + x] = sum;
            }
        }
    }
    uint32_t params[] = { 1, C, H, W, C, 3, 3, 1, 1, H, W, 0 };
    execute(&t, X1E_NPU_SKEL_METHOD_CONV2D_FP16, params, sizeof(params));
}

static void w8a8(void) {
    enum { M = 64, N = 32, K = 32 };
    /* U8 input, signed transposed weights. Multiples of 32 are exact after
     * the five-bit accumulator shift for K=32. */
    unsigned flags = (1u << 6) | X1E_NPU_GEMM_FLAG_TRANSB;
    test_case t = prepare("GEMM_W8A8", N, flags, M * K, N * K, M * N, 2);
    uint8_t *a = t.buffers[0].cpu_ptr;
    int8_t *b = t.buffers[1].cpu_ptr;
    for (int i = 0; i < M * K; ++i) a[i] = ((i + i / K) % 8) * 32;
    for (int i = 0; i < N * K; ++i) b[i] = i % 13 - 6;
    for (int i = 0; i < M; ++i)
        for (int j = 0; j < N; ++j)
            for (int k = 0; k < K; ++k)
                t.reference[i * N + j] += a[i * K + k] * b[j * K + k];
    uint32_t params[] = { M, N, K, flags };
    execute(&t, X1E_NPU_SKEL_METHOD_GEMM_INT8_W8A8, params, sizeof(params));
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "用法 %s 新日志路径\n", argv[0]);
        return 2;
    }
    logfd = open(argv[1], O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (logfd < 0 || !(logfile = fdopen(logfd, "w"))) { perror(argv[1]); return 2; }
    started = milliseconds();
    signal(SIGPIPE, SIG_IGN);
    signal(SIGALRM, timeout_handler);
    alarm(60);
    if (setenv("X1E_NPU_DAEMON", "1", 1) || atexit(disconnect)) {
        record("初始化失败");
        return 2;
    }
    record("打开会话开始");
    checked("打开会话", x1e_npu_open(&session, 1));
    record("请求性能档开始");
    checked("请求性能档", x1e_npu_perf_vote(session, 1, 0));
    record("加载模块开始");
    char error[256] = {0};
    const char uri[] = "file:///libx1e_npu_skel.so?x1e_npu_skel_handle_invoke&_modver=1.0";
    int rc = x1e_npu_module_open(session, uri, &module, error, sizeof(error));
    checked("加载模块", rc ? rc : (module ? 0 : -ENOENT));
    uint32_t info[8] = {0};
    x1e_npu_arg_t arg = {info, sizeof(info), 0, 0};
    record("SYS_INFO 开始");
    checked("SYS_INFO", x1e_npu_invoke(session, module,
            X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_SYS_INFO, 0, 1), &arg, 5000));
    record("VTCM=%u KiB HMX=0x%x workers=%u", info[4], info[5], (info[3] >> 16) & 255);
    if ((info[5] & 3) != 3) checked("HMX 就绪检查", -ENODEV);
    const unsigned sizes[] = { 256, 384, 512, 768 };
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        gemm("GEMM_FP16", sizes[i], sizes[i], sizes[i], 0);
        gemm("GEMM_FP16", sizes[i], sizes[i], sizes[i], 1);
    }
    /* 768 to 1024 changes the 2 MiB mapping path, K and the amount of work
     * at once. Change them one at a time first. */
    const size_t mib = 1u << 20;
    tail = 2 * mib;
    gemm("大缓冲 数据在头", 256, 256, 256, 0);
    tail = 0;
    pad = 2 * mib;
    gemm("大缓冲 偏移 2 MiB", 256, 256, 256, 0);
    pad = 4 * mib;
    gemm("大缓冲 偏移 4 MiB", 256, 256, 256, 0);
    pad = 0;
    gemm("长 K", 64, 64, 1024, 0);
    gemm("长 K", 64, 64, 2048, 0);
    gemm("大输出", 1024, 1024, 64, 0);
    tolerance = 0.01f;
    gemm("仅 HVX", 1024, 1024, 1024, X1E_NPU_GEMM_FLAG_FORCE_HVX);
    gemm("仅 HVX", 1024, 1024, 1024, X1E_NPU_GEMM_FLAG_FORCE_HVX | 1);
    tolerance = 0;
    gemm("GEMM_FP16", 1024, 1024, 1024, 0);
    gemm("GEMM_FP16", 1024, 1024, 1024, 1);
    repeats = 50;
    gemm("GEMM_FP16 连续", 1024, 1024, 1024, 0);
    repeats = 0;
    tolerance = 0.001f; /* qf32 accumulation rounds the last bits */
    q4();
    tolerance = 0;
    conv();
    w8a8();
    graph(32, 0);
    stage[0] = 0;
    record("关闭模块开始");
    checked("关闭模块", x1e_npu_module_close(session, module));
    record("释放性能档开始");
    checked("释放性能档", x1e_npu_perf_vote(session, 0, 0));
    record("全部通过");
    alarm(0);
    return fclose(logfile) ? 2 : 0;
}
