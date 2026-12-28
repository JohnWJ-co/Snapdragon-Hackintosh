/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * npu_skel.c: Clean-room Hexagon v73 (X1E80100 45 TOPS CDSP) 128B HVX multi-thread
 * & HMX (Hexagon Matrix Extensions) NPU operator skeleton
 * (ECHO, SYS_INFO, GEMM_FP16, GEMM_Q4_0, CONV2D_FP16, DWCONV3_FP16, VECMAT_FP16).
 *
 * HMX 32x32 FP16 tile interleaving and compute_resource VTCM/HMX locking follow
 * MIT-licensed ggml-hexagon (llama.cpp) and htp-ops-lib patterns.
 */
#include <hexagon_types.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#define VLEN_BYTES 128u
#define MAX_THREADS 4u
#define STACK_BYTES 16384u
#define X1E_NPU_SKEL_ABI_VER  0x00010017u /* bump on every skel op/precision change */
#define X1E_NPU_SKEL_TAG_HASH 0x7631306Au /* "v10j" */
#define ENABLE_WORKER_THREADS 1
#define ENABLE_HAP_POWER 1
#define ENABLE_HVX_RESERVE 1
#define ENABLE_HVX_COMPUTE 1
#define ENABLE_VTCM_CACHE 1

typedef struct {
    void    *pv;
    uint32_t nLen;
} dsp_buf_t;

typedef union {
    dsp_buf_t buf;
    uint64_t  h64;
} dsp_remote_arg_t;

#define SC_METHOD(sc)   (((sc) >> 24) & 0x1Fu)
#define SC_INBUFS(sc)   (((sc) >> 16) & 0xFFu)
#define SC_OUTBUFS(sc)  (((sc) >> 8) & 0xFFu)

/* Dynamic symbols provided by fastrpc_shell_unsigned_3 */
typedef uint32_t qurt_sem_t;
extern int pthread_create(uint32_t *thread, const void *attr, void *(*start_routine)(void *), void *arg);
extern int pthread_join(uint32_t thread, void **retval);
extern void qurt_sem_init_val(qurt_sem_t *sem, uint16_t val);
extern int qurt_sem_down(qurt_sem_t *sem);
extern int qurt_sem_add(qurt_sem_t *sem, uint32_t amt);
extern int qurt_hvx_lock(int lock_mode);
extern int qurt_hvx_unlock(void);
extern int qurt_hvx_get_units(void);
extern int qurt_hvx_reserve(unsigned int num_units);
extern int HAP_power_set(void *context, void *request);
extern uint64_t HAP_perf_get_time_us(void);

/* Weak compute_resource_* symbols provided by fastrpc_shell_3 / unsigned_3 */
typedef struct {
    uint64_t raw[16];
} compute_res_attr_raw_t;

__attribute__((weak)) extern int compute_resource_query_VTCM(
    uint32_t app_type, uint32_t *tot_sz, void *tot_layout, uint32_t *avail_sz, void *avail_layout);
__attribute__((weak)) extern int compute_resource_attr_init(compute_res_attr_raw_t *attr);
__attribute__((weak)) extern int compute_resource_attr_set_serialize(compute_res_attr_raw_t *attr, uint8_t b);
__attribute__((weak)) extern int compute_resource_attr_set_cache_mode(compute_res_attr_raw_t *attr, uint8_t m);
__attribute__((weak)) extern int compute_resource_attr_set_vtcm_param_v2(
    compute_res_attr_raw_t *attr, uint32_t tot_sz, uint32_t min_sz, uint32_t page_sz);
__attribute__((weak)) extern int compute_resource_attr_set_vtcm_param(
    compute_res_attr_raw_t *attr, uint32_t sz, uint8_t single_page);
__attribute__((weak)) extern int compute_resource_attr_set_hmx_param(compute_res_attr_raw_t *attr, uint8_t b);
__attribute__((weak)) extern uint32_t compute_resource_acquire(compute_res_attr_raw_t *attr, uint32_t timeout_us);
__attribute__((weak)) extern int compute_resource_attr_get_vtcm_ptr_v2(
    compute_res_attr_raw_t *attr, void **ptr, uint32_t *sz);
__attribute__((weak)) extern void *compute_resource_attr_get_vtcm_ptr(compute_res_attr_raw_t *attr);
__attribute__((weak)) extern int compute_resource_hmx_lock(uint32_t rctx);
__attribute__((weak)) extern int compute_resource_hmx_lock2(uint32_t rctx, uint32_t mode);
__attribute__((weak)) extern int compute_resource_hmx_unlock(uint32_t rctx);
__attribute__((weak)) extern int compute_resource_hmx_unlock2(uint32_t rctx, uint32_t mode);
__attribute__((weak)) extern int compute_resource_release(uint32_t rctx);
__attribute__((weak)) extern int compute_resource_acquire_cached(uint32_t rctx, uint32_t timeout_us);
__attribute__((weak)) extern int compute_resource_release_cached(uint32_t rctx);

uint32_t x1e_npu_skel_handle_invoke_qaic_version = 10047u;
const char x1e_npu_skel_handle_invoke_uri[] = "file:///libx1e_npu_skel.so?x1e_npu_skel_handle_invoke&_modver=1.0";

static inline uint64_t read_pcycles(void) {
    uint64_t c = 0;
    __asm__ volatile("%0 = c15:14\n" : "=r"(c));
    return c;
}

static inline void l2flush_range(void *addr, size_t size) {
    if (!addr || !size) return;
    const uintptr_t line = 64u;
    uintptr_t p = ((uintptr_t)addr) & ~(line - 1u);
    const uintptr_t end = (((uintptr_t)addr) + size + line - 1u) & ~(line - 1u);
    for (; p < end; p += line) {
        Q6_dccleaninva_A((void *)p);
    }
    __asm__ volatile("syncht\n" ::: "memory");
}

static inline void l2fetch_linear(const void *addr, size_t bytes) {
    if (!addr || bytes < 256u) return;
    uint32_t w = (bytes > 16384u) ? 16384u : (uint32_t)bytes;
    uint32_t h = (uint32_t)((bytes + w - 1u) / w);
    uint64_t ctrl = Q6_P_combine_RR(w, Q6_R_combine_RlRl(w, h));
    Q6_l2fetch_AP((void *)addr, ctrl);
}

#if ENABLE_HVX_COMPUTE
static inline HVX_Vector hvx_splat_u16(uint16_t u) {
    uint32_t uu = ((uint32_t)u << 16) | (uint32_t)u;
    return Q6_V_vsplat_R((int32_t)uu);
}

static inline HVX_Vector hvx_splat_f16_ptr(const __fp16 *p) {
    uint16_t u;
    __builtin_memcpy(&u, p, 2u);
    return hvx_splat_u16(u);
}

static inline HVX_Vector hvx_loadu(const void *p) {
    HVX_Vector v;
    __builtin_memcpy(&v, p, 128u);
    return v;
}

static inline void hvx_storeu(void *p, HVX_Vector v) {
    __builtin_memcpy(p, &v, 128u);
}
#endif

static inline uint32_t f32_to_u32(float v) {
    uint32_t u;
    __builtin_memcpy(&u, &v, 4u);
    return u;
}

/* ==================== 4-Thread Persistent Worker Pool ==================== */

typedef void (*task_fn_t)(uint32_t tid, uint32_t nthreads, void *ctx);

typedef struct {
    qurt_sem_t  start_sem[MAX_THREADS];
    qurt_sem_t  done_sem;
    atomic_uint inited;
    atomic_uint workers_started;
    atomic_uint stop;
    task_fn_t   fn;
    void       *ctx;
    uint32_t    nthreads;
    uint32_t    tids[MAX_THREADS];
    uint32_t    spawned;
    uint32_t    hvx_units;
    uint32_t    active_workers;
    int         hap_app_rc;
    int         hap_mips_rc;
    int         hap_hvx_rc;
    int         hap_hmx_rc;
    int         hvx_reserve_rc;
    int         hvx_lock_rc;
    uint8_t     tid_hvx_ok[MAX_THREADS];
    uint32_t    vtcm_rctx;
    uint32_t    hmx_rctx;
    uint8_t    *vtcm_base;
    uint32_t    vtcm_size;
    uint32_t    hmx_flags;
    int         ac_rc;
    int         hmx_lock_rc;
    uint32_t    hmx_locked;
    uint32_t    hmx_mhz;
    uint32_t    hmx_err_u1e5;
    atomic_uint busy_mode;
    atomic_uint epoch;
    atomic_uint done_cnt;
    uint32_t    main_hvx_held;
} pool_t;

static pool_t g_pool;

#if ENABLE_HAP_POWER
#include "npu_hmx.h"
static uint32_t g_hap_pwr_ctx = 0x58314E50u;

static void hap_power_init(void) {
    x1e_hap_power_req_t req;
    __builtin_memset(&req, 0, sizeof(req));
    req.type = X1E_HAP_PWR_SET_APPTYPE;
    req.apptype.apptype = X1E_HAP_CLIENT_COMPUTE;
    g_pool.hap_app_rc = HAP_power_set(&g_hap_pwr_ctx, &req);

    /* Boost CDSP frequency to ~1401 MHz via MIPS_BW (do NOT call DCVS_v2 which throttles to 441 MHz) */
    __builtin_memset(&req, 0, sizeof(req));
    req.type = X1E_HAP_PWR_SET_MIPS_BW;
    req.raw[0] = 1u; /* set_mips */
    *(uint32_t *)&req.raw[4] = 1500u;
    *(uint32_t *)&req.raw[8] = 3000u;
    req.raw[12] = 1u; /* set_bus_lat */
    *(uint64_t *)&req.raw[16] = 25000000000ULL;
    *(uint32_t *)&req.raw[28] = 10u;
    g_pool.hap_mips_rc = HAP_power_set(&g_hap_pwr_ctx, &req);

    __builtin_memset(&req, 0, sizeof(req));
    req.type = X1E_HAP_PWR_SET_HVX;
    req.hvx.power_up = 1u;
    g_pool.hap_hvx_rc = HAP_power_set(&g_hap_pwr_ctx, &req);

    __builtin_memset(&req, 0, sizeof(req));
    req.type = X1E_HAP_PWR_SET_HMX;
    req.hmx.power_up = 1u;
    g_pool.hap_hmx_rc = HAP_power_set(&g_hap_pwr_ctx, &req);
}

static void hap_power_shutdown(void) {
    x1e_hap_power_req_t req;
    __builtin_memset(&req, 0, sizeof(req));
    req.type = X1E_HAP_PWR_SET_HMX;
    req.hmx.power_up = 0u;
    (void)HAP_power_set(&g_hap_pwr_ctx, &req);
    __builtin_memset(&req, 0, sizeof(req));
    req.type = X1E_HAP_PWR_SET_HVX;
    req.hvx.power_up = 0u;
    (void)HAP_power_set(&g_hap_pwr_ctx, &req);
}
#endif

static uint32_t x1e_measure_dsp_mhz(void) {
    uint64_t t0 = HAP_perf_get_time_us(), c0 = read_pcycles();
    volatile uint32_t s = 0u;
    for (uint32_t i = 0u; i < 400000u; ++i) s += i;
    uint64_t c1 = read_pcycles(), t1 = HAP_perf_get_time_us();
    uint64_t dt = (t1 > t0) ? (t1 - t0) : 1u;
    return (uint32_t)((c1 - c0 + (s & 0u)) / dt);
}

#if ENABLE_VTCM_CACHE
static void vtcm_init(void) {
    g_pool.vtcm_rctx = 0u;
    g_pool.hmx_rctx = 0u;
    g_pool.vtcm_base = NULL;
    g_pool.vtcm_size = 0u;
    g_pool.hmx_flags = 0u;
    g_pool.ac_rc = -1;
    g_pool.hmx_lock_rc = -1;
    g_pool.hmx_locked = 0u;
    g_pool.hmx_mhz = 0u;
    g_pool.hmx_err_u1e5 = 0u;

    if (!compute_resource_attr_init || !compute_resource_acquire || !compute_resource_release) return;

    uint32_t tot_vtcm = 8u * 1024u * 1024u;
    uint32_t avail_vtcm = 0u;
    uint32_t lay0[16] = {0}, lay1[16] = {0};
    if (compute_resource_query_VTCM) {
        (void)compute_resource_query_VTCM(0u, &tot_vtcm, lay0, &avail_vtcm, lay1);
    }
    if (avail_vtcm >= 64u * 1024u && avail_vtcm < tot_vtcm) tot_vtcm = avail_vtcm;
    if (tot_vtcm < 64u * 1024u) tot_vtcm = 2u * 1024u * 1024u;

    compute_res_attr_raw_t attr;
    __builtin_memset(&attr, 0, sizeof(attr));
    compute_resource_attr_init(&attr);
    if (compute_resource_attr_set_vtcm_param_v2) {
        compute_resource_attr_set_vtcm_param_v2(&attr, tot_vtcm, 2u * 1024u * 1024u, 0u);
    } else if (compute_resource_attr_set_vtcm_param) {
        compute_resource_attr_set_vtcm_param(&attr, tot_vtcm, 1u);
    }
    if (compute_resource_attr_set_hmx_param) {
        compute_resource_attr_set_hmx_param(&attr, 1u);
    }

    uint32_t rctx = compute_resource_acquire(&attr, 1000000u);
    if (!rctx) return;

    int ac_rc = 0;
    if (compute_resource_acquire_cached) {
        ac_rc = compute_resource_acquire_cached(rctx, 1000000u);
        /* Note: ac_rc == 0xa on target indicates VTCM is already cached/held */
    }
    void *vptr = NULL;
    uint32_t vsz = 0u;
    if (compute_resource_attr_get_vtcm_ptr_v2) {
        if (compute_resource_attr_get_vtcm_ptr_v2(&attr, &vptr, &vsz) != 0) vptr = NULL;
    } else if (compute_resource_attr_get_vtcm_ptr) {
        vptr = compute_resource_attr_get_vtcm_ptr(&attr);
        vsz = tot_vtcm;
    }
    if (!vptr || vsz < 65536u) {
        if (ac_rc == 0 && compute_resource_release_cached) (void)compute_resource_release_cached(rctx);
        compute_resource_release(rctx);
        return;
    }

    int lrc = -1;
    if (compute_resource_hmx_lock2) {
        lrc = compute_resource_hmx_lock2(rctx, 1u);
        if (lrc == 0 && compute_resource_hmx_unlock2) (void)compute_resource_hmx_unlock2(rctx, 1u);
    } else if (compute_resource_hmx_lock) {
        lrc = compute_resource_hmx_lock(rctx);
        if (lrc == 0 && compute_resource_hmx_unlock) (void)compute_resource_hmx_unlock(rctx);
    }
    g_pool.vtcm_rctx = rctx;
    g_pool.hmx_rctx = (lrc == 0) ? rctx : 0u;
    g_pool.vtcm_base = (uint8_t *)vptr;
    g_pool.vtcm_size = vsz;
    g_pool.ac_rc = ac_rc;
    g_pool.hmx_lock_rc = lrc;
    g_pool.hmx_locked = (lrc == 0) ? 1u : 0u;
    g_pool.hmx_flags = 1u | (g_pool.hmx_locked ? 2u : 0u);
    g_pool.hmx_mhz = x1e_measure_dsp_mhz();
}

static void vtcm_shutdown(void) {
    if (g_pool.vtcm_rctx) {
        if (g_pool.ac_rc == 0 && compute_resource_release_cached) {
            (void)compute_resource_release_cached(g_pool.vtcm_rctx);
        }
        if (compute_resource_release) {
            (void)compute_resource_release(g_pool.vtcm_rctx);
        }
    }
    g_pool.hmx_rctx = 0u;
    g_pool.vtcm_rctx = 0u;
    g_pool.vtcm_base = NULL;
    g_pool.vtcm_size = 0u;
    g_pool.hmx_flags = 0u;
    g_pool.hmx_locked = 0u;
}
#endif

static void *worker_entry(void *arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;
    atomic_fetch_add_explicit(&g_pool.workers_started, 1u, memory_order_acq_rel);
    for (;;) {
        (void)qurt_sem_down(&g_pool.start_sem[id]);
        if (atomic_load_explicit(&g_pool.stop, memory_order_acquire)) {
            (void)qurt_sem_add(&g_pool.done_sem, 1u);
            return NULL;
        }
        if (atomic_load_explicit(&g_pool.busy_mode, memory_order_acquire)) {
            int lrc = qurt_hvx_lock(1);
            g_pool.tid_hvx_ok[id] = (lrc == 0) ? 1u : 0u;
            uint32_t seen = 0u;
            atomic_fetch_add_explicit(&g_pool.done_cnt, 1u, memory_order_release);
            for (;;) {
                uint32_t ep = atomic_load_explicit(&g_pool.epoch, memory_order_acquire);
                if (ep != seen) {
                    seen = ep;
                    if (!atomic_load_explicit(&g_pool.busy_mode, memory_order_acquire)) break;
                    uint32_t nt = g_pool.nthreads;
                    if (id < nt && g_pool.fn) g_pool.fn(id, nt, g_pool.ctx);
                    atomic_fetch_add_explicit(&g_pool.done_cnt, 1u, memory_order_release);
                } else {
                    __asm__ volatile("pause(#64)\n" ::: "memory");
                }
            }
            if (lrc == 0) qurt_hvx_unlock();
            g_pool.tid_hvx_ok[id] = 0u;
            atomic_fetch_add_explicit(&g_pool.done_cnt, 1u, memory_order_release);
            continue;
        }
        uint32_t nt = g_pool.nthreads;
        if (id < nt && g_pool.fn) {
            int lrc = qurt_hvx_lock(1);
            g_pool.tid_hvx_ok[id] = (lrc == 0) ? 1u : 0u;
            g_pool.fn(id, nt, g_pool.ctx);
            if (lrc == 0) qurt_hvx_unlock();
            g_pool.tid_hvx_ok[id] = 0u;
        }
        (void)qurt_sem_add(&g_pool.done_sem, 1u);
    }
    return NULL;
}

static __attribute__((minsize)) void pool_init_once(void) {
    uint32_t expected = 0u;
    if (!atomic_compare_exchange_strong(&g_pool.inited, &expected, 1u)) {
        while (atomic_load_explicit(&g_pool.inited, memory_order_acquire) != 2u) {}
        return;
    }
    atomic_store_explicit(&g_pool.stop, 0u, memory_order_release);
    atomic_store_explicit(&g_pool.workers_started, 0u, memory_order_release);
    atomic_store_explicit(&g_pool.busy_mode, 0u, memory_order_release);
    atomic_store_explicit(&g_pool.epoch, 0u, memory_order_release);
    atomic_store_explicit(&g_pool.done_cnt, 0u, memory_order_release);
    g_pool.main_hvx_held = 0u;
    for (uint32_t i = 0u; i < MAX_THREADS; ++i) {
        g_pool.tids[i] = 0u;
        qurt_sem_init_val(&g_pool.start_sem[i], 0u);
    }
    qurt_sem_init_val(&g_pool.done_sem, 0u);
#if ENABLE_HAP_POWER
    hap_power_init();
#endif
#if ENABLE_HVX_RESERVE
    int rrc = qurt_hvx_reserve(0xFFFFFFFFu);
    if (rrc < 0) rrc = qurt_hvx_reserve(4u);
    g_pool.hvx_reserve_rc = rrc;
    int u = qurt_hvx_get_units();
    g_pool.hvx_units = (u >= 1 && u <= 8) ? (uint32_t)u : 4u;

    int lrc = qurt_hvx_lock(1);
    g_pool.hvx_lock_rc = lrc;
    if (lrc == 0) qurt_hvx_unlock();
#else
    g_pool.hvx_units = 4u;
#endif

#if ENABLE_WORKER_THREADS
    uint32_t spawned = 0u;
    for (uint32_t i = 1u; i < MAX_THREADS; ++i) {
        if (pthread_create(&g_pool.tids[i], NULL, worker_entry, (void *)(uintptr_t)i) == 0) {
            spawned++;
        }
    }
    g_pool.spawned = spawned;
    for (uint32_t spin = 0u; spin < 200000u; ++spin) {
        if (atomic_load_explicit(&g_pool.workers_started, memory_order_acquire) >= spawned)
            break;
    }
    g_pool.active_workers = 1u + atomic_load_explicit(&g_pool.workers_started, memory_order_acquire);
#else
    g_pool.spawned = 0u;
    g_pool.active_workers = 1u;
#endif
#if ENABLE_VTCM_CACHE
    vtcm_init();
#endif
    atomic_store_explicit(&g_pool.inited, 2u, memory_order_release);
}

static void pool_shutdown(void) {
    if (atomic_load_explicit(&g_pool.inited, memory_order_acquire) != 2u) return;
#if ENABLE_VTCM_CACHE
    vtcm_shutdown();
#endif
#if ENABLE_HAP_POWER
    hap_power_shutdown();
#endif
    uint32_t spawned = g_pool.spawned;
    if (spawned > 0u) {
        atomic_store_explicit(&g_pool.stop, 1u, memory_order_release);
        for (uint32_t i = 1u; i < MAX_THREADS; ++i) {
            if (g_pool.tids[i]) (void)qurt_sem_add(&g_pool.start_sem[i], 1u);
        }
        for (uint32_t i = 0u; i < spawned; ++i) {
            (void)qurt_sem_down(&g_pool.done_sem);
        }
        for (uint32_t i = 1u; i < MAX_THREADS; ++i) {
            if (g_pool.tids[i]) {
                (void)pthread_join(g_pool.tids[i], NULL);
                g_pool.tids[i] = 0u;
            }
        }
    }
    g_pool.spawned = 0u;
    g_pool.active_workers = 0u;
    atomic_store_explicit(&g_pool.workers_started, 0u, memory_order_release);
    atomic_store_explicit(&g_pool.stop, 0u, memory_order_release);
    atomic_store_explicit(&g_pool.inited, 0u, memory_order_release);
}

static void pool_run(uint32_t nthreads, task_fn_t fn, void *ctx) {
    pool_init_once();
    uint32_t max_nt = g_pool.active_workers ? g_pool.active_workers : 1u;
    if (nthreads > max_nt) nthreads = max_nt;
    if (atomic_load_explicit(&g_pool.busy_mode, memory_order_relaxed)) {
        if (nthreads <= 1u) {
            fn(0u, 1u, ctx);
            return;
        }
        g_pool.fn = fn;
        g_pool.ctx = ctx;
        g_pool.nthreads = nthreads;
        atomic_store_explicit(&g_pool.done_cnt, 0u, memory_order_release);
        atomic_fetch_add_explicit(&g_pool.epoch, 1u, memory_order_release);
        fn(0u, nthreads, ctx);
        while (atomic_load_explicit(&g_pool.done_cnt, memory_order_acquire) < g_pool.spawned) {
            __asm__ volatile("pause(#64)\n" ::: "memory");
        }
        return;
    }
    if (nthreads <= 1u) {
#if ENABLE_HVX_RESERVE
        int lrc = qurt_hvx_lock(1);
        g_pool.tid_hvx_ok[0] = (lrc == 0) ? 1u : 0u;
#else
        g_pool.tid_hvx_ok[0] = 0u;
#endif
        fn(0u, 1u, ctx);
#if ENABLE_HVX_RESERVE
        if (lrc == 0) qurt_hvx_unlock();
#endif
        g_pool.tid_hvx_ok[0] = 0u;
        return;
    }
    g_pool.fn = fn;
    g_pool.ctx = ctx;
    g_pool.nthreads = nthreads;
    for (uint32_t i = 1u; i < nthreads; ++i) {
        (void)qurt_sem_add(&g_pool.start_sem[i], 1u);
    }

    int lrc = qurt_hvx_lock(1);
    g_pool.tid_hvx_ok[0] = (lrc == 0) ? 1u : 0u;
    fn(0u, nthreads, ctx);
    if (lrc == 0) qurt_hvx_unlock();
    g_pool.tid_hvx_ok[0] = 0u;

    for (uint32_t i = 1u; i < nthreads; ++i) {
        (void)qurt_sem_down(&g_pool.done_sem);
    }
}

/* ==================== GEMM FP16 (HVX 128B QF32 Accumulator) ==================== */

typedef struct {
    uint32_t M, N, K, flags;
    const __fp16 *A;
    const __fp16 *B;
    __fp16 *C;
} gemm_f16_ctx_t;

/* Convert interleaved QF32 pair (from Q6_Wqf32_vmpy_VhfVhf) into packed 64x FP16 vector.
 * In v73 HVX, Q6_Wqf32_vmpy_VhfVhf produces:
 *   lo = qf32 for even f16 lanes (0, 2, 4, ..., 62)
 *   hi = qf32 for odd  f16 lanes (1, 3, 5, ..., 63)
 * Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(hi, lo)) naturally packs even/odd back into interleaved 0..63 FP16!
 * Let's verify: Q6_Vhf_equals_Wqf32(vu:vv) puts vu (hi) in odd halfwords and vv (lo) in even halfwords when
 * paired correctly -> actually Q6_Vhf_equals_Wqf32 packs Vu->upper? No, let's use Q6_W_vshuff_VVR(hi, lo, -4)
 * to deinterleave into [0..31 | 32..63], then Q6_Vhf_equals_Wqf32 or Q6_Wh_vdeal/store!
 * Wait: look at hvx-base.h line 172 & 201:
 *   hvx_vec_mul_f16_f16_to_f32_pair does vshuff(hi, lo, -4) -> lo gets 0..31, hi gets 32..63.
 *   And Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(hi, lo)) directly takes hi=odd_qf32, lo=even_qf32? Wait:
 *   hvx_vec_f32_to_f16_shuff takes sequential v0 (0..31) and v1 (32..63) and returns interleaved if shuff isn't undone,
 *   OR Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(q1, q0)) produces: even = q0[i], odd = q1[i]! So (q0=even, q1=odd) IS exact!
 */
#if ENABLE_HVX_COMPUTE
static inline float hvx_qf32_hsum(HVX_Vector acc) {
    HVX_Vector v = Q6_Vqf32_vadd_Vqf32Vqf32(acc, Q6_V_vror_VR(acc, 64));
    v = Q6_Vqf32_vadd_Vqf32Vqf32(v, Q6_V_vror_VR(v, 32));
    v = Q6_Vqf32_vadd_Vqf32Vqf32(v, Q6_V_vror_VR(v, 16));
    v = Q6_Vqf32_vadd_Vqf32Vqf32(v, Q6_V_vror_VR(v, 8));
    v = Q6_Vqf32_vadd_Vqf32Vqf32(v, Q6_V_vror_VR(v, 4));
    union {
        HVX_Vector v;
        float      f[32];
    } u __attribute__((aligned(128)));
    u.v = Q6_Vsf_equals_Vqf32(v);
    return u.f[0];
}

static inline HVX_Vector qf32_even_odd_to_f16(HVX_Vector acc_even_qf32, HVX_Vector acc_odd_qf32) {
    return Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(acc_odd_qf32, acc_even_qf32));
}

/* Pack two sequential 32-float vectors (lo=0..31, hi=32..63) to sequential 64x FP16.
 * Follows MIT-licensed ggml-hexagon (llama.cpp) hvx_vec_f32_to_f16_shuff pattern. */
static inline HVX_Vector hvx_f32_pair_to_f16(HVX_Vector sf_lo, HVX_Vector sf_hi) {
    const HVX_Vector v_zero = Q6_V_vzero();
    const HVX_Vector q0 = Q6_Vqf32_vadd_VsfVsf(sf_lo, v_zero);
    const HVX_Vector q1 = Q6_Vqf32_vadd_VsfVsf(sf_hi, v_zero);
    const HVX_Vector vh = Q6_Vhf_equals_Wqf32(Q6_W_vcombine_VV(q1, q0));
    return Q6_Vh_vdeal_Vh(vh);
}
#endif

__attribute__((minsize, noinline))
static __attribute__((noinline, minsize)) void gemm_f16_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const gemm_f16_ctx_t *p = (const gemm_f16_ctx_t *)vctx;
    const uint32_t M = p->M, N = p->N, K = p->K;
    const __fp16 *A = p->A;
    const __fp16 *B = p->B;
    __fp16 *C = p->C;

    const uint32_t hvx_ok = (ENABLE_HVX_COMPUTE && (tid < MAX_THREADS)) ? g_pool.tid_hvx_ok[tid] : 0u;
    if (p->flags & 1u) {
        /* B is [N, K] row-major (transposed):
         * For small M (e.g. LLM decode M<=8) and N>=16, split across N (4-aligned) so all 4 threads run.
         * Otherwise split across M. */
        const uint32_t split_n = (M <= 8u && N >= 16u && nt > 1u) ? 1u : 0u;
        uint32_t m0 = 0u, m1 = M, n0 = 0u, n1 = N;
        if (split_n) {
            const uint32_t chunks = (N + 3u) >> 2;
            const uint32_t cpt = (chunks + nt - 1u) / nt;
            n0 = (tid * cpt) << 2;
            n1 = ((tid + 1u) * cpt) << 2;
            if (n0 >= N) return;
            if (n1 > N) n1 = N;
        } else {
            const uint32_t rpt = (M + nt - 1u) / nt;
            m0 = tid * rpt;
            m1 = m0 + rpt;
            if (m0 >= M) return;
            if (m1 > M) m1 = M;
        }

        uint32_t m = m0;
        if (!split_n && hvx_ok && K >= 64u) {
            for (; m + 4u <= m1; m += 4u) {
                const __fp16 *ar0 = A + (size_t)(m + 0u) * K;
                const __fp16 *ar1 = A + (size_t)(m + 1u) * K;
                const __fp16 *ar2 = A + (size_t)(m + 2u) * K;
                const __fp16 *ar3 = A + (size_t)(m + 3u) * K;
                __fp16 *cr0 = C + (size_t)(m + 0u) * N;
                __fp16 *cr1 = C + (size_t)(m + 1u) * N;
                __fp16 *cr2 = C + (size_t)(m + 2u) * N;
                __fp16 *cr3 = C + (size_t)(m + 3u) * N;
                l2fetch_linear(ar0, (size_t)K * 2u);
                uint32_t n = n0;
                for (; n + 2u <= n1; n += 2u) {
                    const __fp16 *br0 = B + (size_t)(n + 0u) * K;
                    const __fp16 *br1 = B + (size_t)(n + 1u) * K;
                    HVX_Vector ae00 = Q6_V_vzero(), ao00 = Q6_V_vzero();
                    HVX_Vector ae10 = Q6_V_vzero(), ao10 = Q6_V_vzero();
                    HVX_Vector ae20 = Q6_V_vzero(), ao20 = Q6_V_vzero();
                    HVX_Vector ae30 = Q6_V_vzero(), ao30 = Q6_V_vzero();
                    HVX_Vector ae01 = Q6_V_vzero(), ao01 = Q6_V_vzero();
                    HVX_Vector ae11 = Q6_V_vzero(), ao11 = Q6_V_vzero();
                    HVX_Vector ae21 = Q6_V_vzero(), ao21 = Q6_V_vzero();
                    HVX_Vector ae31 = Q6_V_vzero(), ao31 = Q6_V_vzero();
                    uint32_t k = 0u;
                    for (; k + 64u <= K; k += 64u) {
                        HVX_Vector vb0 = hvx_loadu(br0 + k);
                        HVX_Vector vb1 = hvx_loadu(br1 + k);
                        HVX_Vector va0 = hvx_loadu(ar0 + k);
                        HVX_Vector va1 = hvx_loadu(ar1 + k);
                        HVX_Vector va2 = hvx_loadu(ar2 + k);
                        HVX_Vector va3 = hvx_loadu(ar3 + k);
                        HVX_VectorPair p00 = Q6_Wqf32_vmpy_VhfVhf(va0, vb0);
                        HVX_VectorPair p10 = Q6_Wqf32_vmpy_VhfVhf(va1, vb0);
                        HVX_VectorPair p20 = Q6_Wqf32_vmpy_VhfVhf(va2, vb0);
                        HVX_VectorPair p30 = Q6_Wqf32_vmpy_VhfVhf(va3, vb0);
                        ae00 = Q6_Vqf32_vadd_Vqf32Vqf32(ae00, Q6_V_lo_W(p00));
                        ao00 = Q6_Vqf32_vadd_Vqf32Vqf32(ao00, Q6_V_hi_W(p00));
                        ae10 = Q6_Vqf32_vadd_Vqf32Vqf32(ae10, Q6_V_lo_W(p10));
                        ao10 = Q6_Vqf32_vadd_Vqf32Vqf32(ao10, Q6_V_hi_W(p10));
                        ae20 = Q6_Vqf32_vadd_Vqf32Vqf32(ae20, Q6_V_lo_W(p20));
                        ao20 = Q6_Vqf32_vadd_Vqf32Vqf32(ao20, Q6_V_hi_W(p20));
                        ae30 = Q6_Vqf32_vadd_Vqf32Vqf32(ae30, Q6_V_lo_W(p30));
                        ao30 = Q6_Vqf32_vadd_Vqf32Vqf32(ao30, Q6_V_hi_W(p30));
                        HVX_VectorPair p01 = Q6_Wqf32_vmpy_VhfVhf(va0, vb1);
                        HVX_VectorPair p11 = Q6_Wqf32_vmpy_VhfVhf(va1, vb1);
                        HVX_VectorPair p21 = Q6_Wqf32_vmpy_VhfVhf(va2, vb1);
                        HVX_VectorPair p31 = Q6_Wqf32_vmpy_VhfVhf(va3, vb1);
                        ae01 = Q6_Vqf32_vadd_Vqf32Vqf32(ae01, Q6_V_lo_W(p01));
                        ao01 = Q6_Vqf32_vadd_Vqf32Vqf32(ao01, Q6_V_hi_W(p01));
                        ae11 = Q6_Vqf32_vadd_Vqf32Vqf32(ae11, Q6_V_lo_W(p11));
                        ao11 = Q6_Vqf32_vadd_Vqf32Vqf32(ao11, Q6_V_hi_W(p11));
                        ae21 = Q6_Vqf32_vadd_Vqf32Vqf32(ae21, Q6_V_lo_W(p21));
                        ao21 = Q6_Vqf32_vadd_Vqf32Vqf32(ao21, Q6_V_hi_W(p21));
                        ae31 = Q6_Vqf32_vadd_Vqf32Vqf32(ae31, Q6_V_lo_W(p31));
                        ao31 = Q6_Vqf32_vadd_Vqf32Vqf32(ao31, Q6_V_hi_W(p31));
                    }
                    float s00 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae00, ao00));
                    float s10 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae10, ao10));
                    float s20 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae20, ao20));
                    float s30 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae30, ao30));
                    float s01 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae01, ao01));
                    float s11 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae11, ao11));
                    float s21 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae21, ao21));
                    float s31 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae31, ao31));
                    for (; k < K; ++k) {
                        float b0 = (float)br0[k], b1 = (float)br1[k];
                        float a0 = (float)ar0[k], a1 = (float)ar1[k], a2 = (float)ar2[k], a3 = (float)ar3[k];
                        s00 += a0 * b0; s10 += a1 * b0; s20 += a2 * b0; s30 += a3 * b0;
                        s01 += a0 * b1; s11 += a1 * b1; s21 += a2 * b1; s31 += a3 * b1;
                    }
                    cr0[n + 0u] = (__fp16)s00; cr0[n + 1u] = (__fp16)s01;
                    cr1[n + 0u] = (__fp16)s10; cr1[n + 1u] = (__fp16)s11;
                    cr2[n + 0u] = (__fp16)s20; cr2[n + 1u] = (__fp16)s21;
                    cr3[n + 0u] = (__fp16)s30; cr3[n + 1u] = (__fp16)s31;
                }
                for (; n < n1; ++n) {
                    const __fp16 *br = B + (size_t)n * K;
                    HVX_Vector ae0 = Q6_V_vzero(), ao0 = Q6_V_vzero();
                    HVX_Vector ae1 = Q6_V_vzero(), ao1 = Q6_V_vzero();
                    HVX_Vector ae2 = Q6_V_vzero(), ao2 = Q6_V_vzero();
                    HVX_Vector ae3 = Q6_V_vzero(), ao3 = Q6_V_vzero();
                    uint32_t k = 0u;
                    for (; k + 64u <= K; k += 64u) {
                        HVX_Vector vb = hvx_loadu(br + k);
                        HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(hvx_loadu(ar0 + k), vb);
                        HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(hvx_loadu(ar1 + k), vb);
                        HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(hvx_loadu(ar2 + k), vb);
                        HVX_VectorPair p3 = Q6_Wqf32_vmpy_VhfVhf(hvx_loadu(ar3 + k), vb);
                        ae0 = Q6_Vqf32_vadd_Vqf32Vqf32(ae0, Q6_V_lo_W(p0));
                        ao0 = Q6_Vqf32_vadd_Vqf32Vqf32(ao0, Q6_V_hi_W(p0));
                        ae1 = Q6_Vqf32_vadd_Vqf32Vqf32(ae1, Q6_V_lo_W(p1));
                        ao1 = Q6_Vqf32_vadd_Vqf32Vqf32(ao1, Q6_V_hi_W(p1));
                        ae2 = Q6_Vqf32_vadd_Vqf32Vqf32(ae2, Q6_V_lo_W(p2));
                        ao2 = Q6_Vqf32_vadd_Vqf32Vqf32(ao2, Q6_V_hi_W(p2));
                        ae3 = Q6_Vqf32_vadd_Vqf32Vqf32(ae3, Q6_V_lo_W(p3));
                        ao3 = Q6_Vqf32_vadd_Vqf32Vqf32(ao3, Q6_V_hi_W(p3));
                    }
                    float s0 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae0, ao0));
                    float s1 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae1, ao1));
                    float s2 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae2, ao2));
                    float s3 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae3, ao3));
                    for (; k < K; ++k) {
                        float b = (float)br[k];
                        s0 += (float)ar0[k] * b; s1 += (float)ar1[k] * b;
                        s2 += (float)ar2[k] * b; s3 += (float)ar3[k] * b;
                    }
                    cr0[n] = (__fp16)s0; cr1[n] = (__fp16)s1;
                    cr2[n] = (__fp16)s2; cr3[n] = (__fp16)s3;
                }
            }
        }
        for (; m < m1; ++m) {
            const __fp16 *ar = A + (size_t)m * K;
            __fp16 *cr = C + (size_t)m * N;
            l2fetch_linear(ar, (size_t)K * 2u);
            uint32_t n = n0;
#if ENABLE_HVX_COMPUTE
            if (hvx_ok && K >= 64u) {
                for (; n + 4u <= n1; n += 4u) {
                    const __fp16 *br0 = B + (size_t)(n + 0u) * K;
                    const __fp16 *br1 = B + (size_t)(n + 1u) * K;
                    const __fp16 *br2 = B + (size_t)(n + 2u) * K;
                    const __fp16 *br3 = B + (size_t)(n + 3u) * K;
                    HVX_Vector ae0 = Q6_V_vzero(), ao0 = Q6_V_vzero();
                    HVX_Vector ae1 = Q6_V_vzero(), ao1 = Q6_V_vzero();
                    HVX_Vector ae2 = Q6_V_vzero(), ao2 = Q6_V_vzero();
                    HVX_Vector ae3 = Q6_V_vzero(), ao3 = Q6_V_vzero();
                    uint32_t k = 0u;
                    for (; k + 64u <= K; k += 64u) {
                        HVX_Vector va = hvx_loadu(ar + k);
                        HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(va, hvx_loadu(br0 + k));
                        HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(va, hvx_loadu(br1 + k));
                        HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(va, hvx_loadu(br2 + k));
                        HVX_VectorPair p3 = Q6_Wqf32_vmpy_VhfVhf(va, hvx_loadu(br3 + k));
                        ae0 = Q6_Vqf32_vadd_Vqf32Vqf32(ae0, Q6_V_lo_W(p0));
                        ao0 = Q6_Vqf32_vadd_Vqf32Vqf32(ao0, Q6_V_hi_W(p0));
                        ae1 = Q6_Vqf32_vadd_Vqf32Vqf32(ae1, Q6_V_lo_W(p1));
                        ao1 = Q6_Vqf32_vadd_Vqf32Vqf32(ao1, Q6_V_hi_W(p1));
                        ae2 = Q6_Vqf32_vadd_Vqf32Vqf32(ae2, Q6_V_lo_W(p2));
                        ao2 = Q6_Vqf32_vadd_Vqf32Vqf32(ao2, Q6_V_hi_W(p2));
                        ae3 = Q6_Vqf32_vadd_Vqf32Vqf32(ae3, Q6_V_lo_W(p3));
                        ao3 = Q6_Vqf32_vadd_Vqf32Vqf32(ao3, Q6_V_hi_W(p3));
                    }
                    float a0 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae0, ao0));
                    float a1 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae1, ao1));
                    float a2 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae2, ao2));
                    float a3 = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(ae3, ao3));
                    for (; k < K; ++k) {
                        float x = (float)ar[k];
                        a0 += x * (float)br0[k];
                        a1 += x * (float)br1[k];
                        a2 += x * (float)br2[k];
                        a3 += x * (float)br3[k];
                    }
                    cr[n + 0u] = (__fp16)a0;
                    cr[n + 1u] = (__fp16)a1;
                    cr[n + 2u] = (__fp16)a2;
                    cr[n + 3u] = (__fp16)a3;
                }
            }
#endif
            for (; n < n1; ++n) {
                const __fp16 *br = B + (size_t)n * K;
                uint32_t k = 0u;
                float acc = 0.0f;
#if ENABLE_HVX_COMPUTE
                if (hvx_ok && K >= 64u) {
                    HVX_Vector acc_even = Q6_V_vzero();
                    HVX_Vector acc_odd  = Q6_V_vzero();
                    for (; k + 64u <= K; k += 64u) {
                        HVX_Vector va = hvx_loadu(ar + k);
                        HVX_Vector vb = hvx_loadu(br + k);
                        HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(va, vb);
                        acc_even = Q6_Vqf32_vadd_Vqf32Vqf32(acc_even, Q6_V_lo_W(pr));
                        acc_odd  = Q6_Vqf32_vadd_Vqf32Vqf32(acc_odd,  Q6_V_hi_W(pr));
                    }
                    acc = hvx_qf32_hsum(Q6_Vqf32_vadd_Vqf32Vqf32(acc_even, acc_odd));
                }
#endif
                for (; k < K; ++k) acc += (float)ar[k] * (float)br[k];
                cr[n] = (__fp16)acc;
            }
        }
        return;
    }

    /* Standard A[M, K] * B[K, N] -> C[M, N], 4x64 HVX register blocking across rows with 2x K-unroll */
    const uint32_t rpt = (M + nt - 1u) / nt;
    const uint32_t m0 = tid * rpt;
    uint32_t m1 = m0 + rpt;
    if (m1 > M) m1 = M;

    uint32_t m = m0;
#if ENABLE_HVX_COMPUTE
    if (hvx_ok && N >= 64u) {
        for (; m + 4u <= m1; m += 4u) {
            const __fp16 *ar0 = A + (size_t)(m + 0u) * K;
            const __fp16 *ar1 = A + (size_t)(m + 1u) * K;
            const __fp16 *ar2 = A + (size_t)(m + 2u) * K;
            const __fp16 *ar3 = A + (size_t)(m + 3u) * K;
            __fp16 *cr0 = C + (size_t)(m + 0u) * N;
            __fp16 *cr1 = C + (size_t)(m + 1u) * N;
            __fp16 *cr2 = C + (size_t)(m + 2u) * N;
            __fp16 *cr3 = C + (size_t)(m + 3u) * N;
            uint32_t n = 0u;
            for (; n + 64u <= N; n += 64u) {
                HVX_Vector ae0 = Q6_V_vzero(), ao0 = Q6_V_vzero();
                HVX_Vector ae1 = Q6_V_vzero(), ao1 = Q6_V_vzero();
                HVX_Vector ae2 = Q6_V_vzero(), ao2 = Q6_V_vzero();
                HVX_Vector ae3 = Q6_V_vzero(), ao3 = Q6_V_vzero();
                const __fp16 *bp = B + n;
                uint32_t k = 0u;
                for (; k + 2u <= K; k += 2u, bp += 2u * N) {
                    HVX_Vector vb0 = hvx_loadu(bp);
                    HVX_Vector vb1 = hvx_loadu(bp + N);
                    HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar0[k]), vb0);
                    HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar1[k]), vb0);
                    HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar2[k]), vb0);
                    HVX_VectorPair p3 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar3[k]), vb0);
                    ae0 = Q6_Vqf32_vadd_Vqf32Vqf32(ae0, Q6_V_lo_W(p0));
                    ao0 = Q6_Vqf32_vadd_Vqf32Vqf32(ao0, Q6_V_hi_W(p0));
                    ae1 = Q6_Vqf32_vadd_Vqf32Vqf32(ae1, Q6_V_lo_W(p1));
                    ao1 = Q6_Vqf32_vadd_Vqf32Vqf32(ao1, Q6_V_hi_W(p1));
                    ae2 = Q6_Vqf32_vadd_Vqf32Vqf32(ae2, Q6_V_lo_W(p2));
                    ao2 = Q6_Vqf32_vadd_Vqf32Vqf32(ao2, Q6_V_hi_W(p2));
                    ae3 = Q6_Vqf32_vadd_Vqf32Vqf32(ae3, Q6_V_lo_W(p3));
                    ao3 = Q6_Vqf32_vadd_Vqf32Vqf32(ao3, Q6_V_hi_W(p3));

                    HVX_VectorPair q0 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar0[k + 1u]), vb1);
                    HVX_VectorPair q1 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar1[k + 1u]), vb1);
                    HVX_VectorPair q2 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar2[k + 1u]), vb1);
                    HVX_VectorPair q3 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar3[k + 1u]), vb1);
                    ae0 = Q6_Vqf32_vadd_Vqf32Vqf32(ae0, Q6_V_lo_W(q0));
                    ao0 = Q6_Vqf32_vadd_Vqf32Vqf32(ao0, Q6_V_hi_W(q0));
                    ae1 = Q6_Vqf32_vadd_Vqf32Vqf32(ae1, Q6_V_lo_W(q1));
                    ao1 = Q6_Vqf32_vadd_Vqf32Vqf32(ao1, Q6_V_hi_W(q1));
                    ae2 = Q6_Vqf32_vadd_Vqf32Vqf32(ae2, Q6_V_lo_W(q2));
                    ao2 = Q6_Vqf32_vadd_Vqf32Vqf32(ao2, Q6_V_hi_W(q2));
                    ae3 = Q6_Vqf32_vadd_Vqf32Vqf32(ae3, Q6_V_lo_W(q3));
                    ao3 = Q6_Vqf32_vadd_Vqf32Vqf32(ao3, Q6_V_hi_W(q3));
                }
                for (; k < K; ++k, bp += N) {
                    HVX_Vector vb  = hvx_loadu(bp);
                    HVX_VectorPair p0 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar0[k]), vb);
                    HVX_VectorPair p1 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar1[k]), vb);
                    HVX_VectorPair p2 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar2[k]), vb);
                    HVX_VectorPair p3 = Q6_Wqf32_vmpy_VhfVhf(hvx_splat_f16_ptr(&ar3[k]), vb);
                    ae0 = Q6_Vqf32_vadd_Vqf32Vqf32(ae0, Q6_V_lo_W(p0));
                    ao0 = Q6_Vqf32_vadd_Vqf32Vqf32(ao0, Q6_V_hi_W(p0));
                    ae1 = Q6_Vqf32_vadd_Vqf32Vqf32(ae1, Q6_V_lo_W(p1));
                    ao1 = Q6_Vqf32_vadd_Vqf32Vqf32(ao1, Q6_V_hi_W(p1));
                    ae2 = Q6_Vqf32_vadd_Vqf32Vqf32(ae2, Q6_V_lo_W(p2));
                    ao2 = Q6_Vqf32_vadd_Vqf32Vqf32(ao2, Q6_V_hi_W(p2));
                    ae3 = Q6_Vqf32_vadd_Vqf32Vqf32(ae3, Q6_V_lo_W(p3));
                    ao3 = Q6_Vqf32_vadd_Vqf32Vqf32(ao3, Q6_V_hi_W(p3));
                }
                hvx_storeu(cr0 + n, qf32_even_odd_to_f16(ae0, ao0));
                hvx_storeu(cr1 + n, qf32_even_odd_to_f16(ae1, ao1));
                hvx_storeu(cr2 + n, qf32_even_odd_to_f16(ae2, ao2));
                hvx_storeu(cr3 + n, qf32_even_odd_to_f16(ae3, ao3));
            }
            for (; n < N; ++n) {
                float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
                const __fp16 *bp = B + n;
                for (uint32_t k = 0u; k < K; ++k, bp += N) {
                    float b = (float)(*bp);
                    a0 += (float)ar0[k] * b;
                    a1 += (float)ar1[k] * b;
                    a2 += (float)ar2[k] * b;
                    a3 += (float)ar3[k] * b;
                }
                cr0[n] = (__fp16)a0;
                cr1[n] = (__fp16)a1;
                cr2[n] = (__fp16)a2;
                cr3[n] = (__fp16)a3;
            }
        }
    }
#endif
    for (; m < m1; ++m) {
        const __fp16 *ar = A + (size_t)m * K;
        __fp16 *cr = C + (size_t)m * N;
        uint32_t n = 0u;
#if ENABLE_HVX_COMPUTE
        if (hvx_ok) {
            for (; n + 64u <= N; n += 64u) {
                HVX_Vector acc_e = Q6_V_vzero();
                HVX_Vector acc_o = Q6_V_vzero();
                const __fp16 *bp = B + n;
                for (uint32_t k = 0u; k < K; ++k, bp += N) {
                    HVX_Vector va = hvx_splat_f16_ptr(&ar[k]);
                    HVX_Vector vb = hvx_loadu(bp);
                    HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(va, vb);
                    acc_e = Q6_Vqf32_vadd_Vqf32Vqf32(acc_e, Q6_V_lo_W(pr));
                    acc_o = Q6_Vqf32_vadd_Vqf32Vqf32(acc_o, Q6_V_hi_W(pr));
                }
                hvx_storeu(cr + n, qf32_even_odd_to_f16(acc_e, acc_o));
            }
        }
#endif
        (void)hvx_ok;
        for (; n < N; ++n) {
            float acc = 0.0f;
            const __fp16 *bp = B + n;
            for (uint32_t k = 0u; k < K; ++k, bp += N) {
                acc += (float)ar[k] * (float)(*bp);
            }
            cr[n] = (__fp16)acc;
        }
    }
}

/* ==================== GEMM Q4_0 -> FP32 & PACK_Q4_F16 (Pure 128B HVX) ==================== */

typedef struct __attribute__((packed)) {
    __fp16  d;
    uint8_t qs[16];
} block_q4_0_t;

typedef struct {
    uint32_t M, N, K, flags; /* C[m, n] = dot(A[m, :], B_q4[n, :]) */
    const float *A;
    const block_q4_0_t *B;
    float *C;
} gemm_q4_0_ctx_t;

typedef struct {
    uint32_t N, K, flags;
    const block_q4_0_t *B_q4;
    __fp16 *B_f16;
} pack_q4_f16_ctx_t;

#if ENABLE_HVX_COMPUTE
/* Dequantize one 32-weight Q4_0 block to 32x float in pure 128B HVX.
 * Unpack sequence (v_lo_s8/v_hi_s8 + vlalign + Wh_vunpack_Vb + Ww_vunpack_Vh) follows
 * MIT-licensed ggml-hexagon (llama.cpp) hvx-quant.h. */
static inline HVX_Vector q4_0_block_to_sf(const block_q4_0_t *blk, uint32_t safe_direct) {
    HVX_Vector raw;
    if (safe_direct) {
        raw = hvx_loadu(blk);
    } else {
        uint8_t tail_buf[128] __attribute__((aligned(128)));
        __builtin_memset(tail_buf, 0, sizeof(tail_buf));
        __builtin_memcpy(tail_buf, blk, sizeof(block_q4_0_t));
        raw = *(const HVX_Vector *)tail_buf;
    }
    __fp16 hd;
    __builtin_memcpy(&hd, &blk->d, 2u);
    const HVX_Vector vd = Q6_V_vsplat_R((int32_t)f32_to_u32((float)hd));

    const HVX_VectorPred q16    = Q6_Q_vsetq_R(16);
    const HVX_Vector     v_8    = Q6_Vb_vsplat_R(8);
    const HVX_Vector     v_0f   = Q6_Vb_vsplat_R(0x0F);
    const HVX_Vector     v_zero = Q6_V_vzero();

    const HVX_Vector vq      = Q6_V_vror_VR(raw, 2);
    const HVX_Vector v_lo_s8 = Q6_Vb_vsub_VbVb(Q6_V_vand_VV(vq, v_0f), v_8);
    const HVX_Vector v_hi_s8 = Q6_Vb_vsub_VbVb(Q6_Vub_vlsr_VubR(vq, 4), v_8);
    const HVX_Vector v32     = Q6_V_vmux_QVV(q16, v_lo_s8, Q6_V_vlalign_VVR(v_hi_s8, v_zero, 16));

    const HVX_VectorPair p16 = Q6_Wh_vunpack_Vb(v32);
    const HVX_VectorPair p32 = Q6_Ww_vunpack_Vh(Q6_V_lo_W(p16));
    const HVX_Vector     vw  = Q6_Vsf_equals_Vw(Q6_V_lo_W(p32));
    return Q6_Vsf_equals_Vqf32(Q6_Vqf32_vmpy_VsfVsf(vw, vd));
}
#endif

__attribute__((minsize, noinline))
static void gemm_q4_0_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const gemm_q4_0_ctx_t *p = (const gemm_q4_0_ctx_t *)vctx;
    const uint32_t M = p->M, N = p->N, K = p->K;
    const uint32_t nb = K >> 5;
    const uint32_t rpt = (N + nt - 1u) / nt;
    const uint32_t n0 = tid * rpt;
    uint32_t n1 = n0 + rpt;
    if (n1 > N) n1 = N;
    const uint32_t hvx_ok = (ENABLE_HVX_COMPUTE && (tid < MAX_THREADS)) ? g_pool.tid_hvx_ok[tid] : 0u;

    for (uint32_t n = n0; n < n1; ++n) {
        const block_q4_0_t *row_b = p->B + (size_t)n * nb;
        l2fetch_linear(row_b, (size_t)nb * sizeof(block_q4_0_t));
#if ENABLE_HVX_COMPUTE
        if (hvx_ok) {
            uint32_t m = 0u;
            for (; m + 4u <= M; m += 4u) {
                const float *ar0 = p->A + (size_t)(m + 0u) * K;
                const float *ar1 = p->A + (size_t)(m + 1u) * K;
                const float *ar2 = p->A + (size_t)(m + 2u) * K;
                const float *ar3 = p->A + (size_t)(m + 3u) * K;
                HVX_Vector acc0 = Q6_V_vzero(), acc1 = Q6_V_vzero();
                HVX_Vector acc2 = Q6_V_vzero(), acc3 = Q6_V_vzero();
                for (uint32_t ib = 0u; ib < nb; ++ib) {
                    const HVX_Vector vw = q4_0_block_to_sf(&row_b[ib], (ib + 7u < nb) ? 1u : 0u);
                    const uint32_t off = ib << 5;
                    acc0 = Q6_Vqf32_vadd_Vqf32Vqf32(acc0, Q6_Vqf32_vmpy_VsfVsf(hvx_loadu(ar0 + off), vw));
                    acc1 = Q6_Vqf32_vadd_Vqf32Vqf32(acc1, Q6_Vqf32_vmpy_VsfVsf(hvx_loadu(ar1 + off), vw));
                    acc2 = Q6_Vqf32_vadd_Vqf32Vqf32(acc2, Q6_Vqf32_vmpy_VsfVsf(hvx_loadu(ar2 + off), vw));
                    acc3 = Q6_Vqf32_vadd_Vqf32Vqf32(acc3, Q6_Vqf32_vmpy_VsfVsf(hvx_loadu(ar3 + off), vw));
                }
                p->C[(size_t)(m + 0u) * N + n] = hvx_qf32_hsum(acc0);
                p->C[(size_t)(m + 1u) * N + n] = hvx_qf32_hsum(acc1);
                p->C[(size_t)(m + 2u) * N + n] = hvx_qf32_hsum(acc2);
                p->C[(size_t)(m + 3u) * N + n] = hvx_qf32_hsum(acc3);
            }
            for (; m < M; ++m) {
                const float *ar = p->A + (size_t)m * K;
                HVX_Vector acc = Q6_V_vzero();
                for (uint32_t ib = 0u; ib < nb; ++ib) {
                    const HVX_Vector vw = q4_0_block_to_sf(&row_b[ib], (ib + 7u < nb) ? 1u : 0u);
                    acc = Q6_Vqf32_vadd_Vqf32Vqf32(acc, Q6_Vqf32_vmpy_VsfVsf(hvx_loadu(ar + (ib << 5)), vw));
                }
                p->C[(size_t)m * N + n] = hvx_qf32_hsum(acc);
            }
            continue;
        }
#endif
        (void)hvx_ok;
        for (uint32_t m = 0u; m < M; ++m) {
            const float *ar = p->A + (size_t)m * K;
            float sum = 0.0f;
            for (uint32_t ib = 0u; ib < nb; ++ib) {
                __fp16 hd;
                __builtin_memcpy(&hd, &row_b[ib].d, 2u);
                const float d = (float)hd;
                const uint8_t *qs = row_b[ib].qs;
                const float *ax = ar + (ib << 5);
                float bsum = 0.0f;
                for (int j = 0; j < 16; ++j) {
                    const int v0 = (int)(qs[j] & 0x0Fu) - 8;
                    const int v1 = (int)(qs[j] >> 4) - 8;
                    bsum += ax[j] * (float)v0 + ax[j + 16] * (float)v1;
                }
                sum += bsum * d;
            }
            p->C[(size_t)m * N + n] = sum;
        }
    }
}

static __attribute__((noinline, minsize)) void pack_q4_f16_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const pack_q4_f16_ctx_t *p = (const pack_q4_f16_ctx_t *)vctx;
    const uint32_t N = p->N, K = p->K;
    const uint32_t nb = K >> 5;
    const uint32_t rpt = (N + nt - 1u) / nt;
    const uint32_t n0 = tid * rpt;
    uint32_t n1 = n0 + rpt;
    if (n1 > N) n1 = N;
    const uint32_t hvx_ok = (ENABLE_HVX_COMPUTE && (tid < MAX_THREADS)) ? g_pool.tid_hvx_ok[tid] : 0u;

    for (uint32_t n = n0; n < n1; ++n) {
        const block_q4_0_t *row_b = p->B_q4 + (size_t)n * nb;
        __fp16 *dst = p->B_f16 + (size_t)n * K;
        l2fetch_linear(row_b, (size_t)nb * sizeof(block_q4_0_t));
#if ENABLE_HVX_COMPUTE
        if (hvx_ok) {
            for (uint32_t ib = 0u; ib + 1u < nb; ib += 2u) {
                const HVX_Vector sf0 = q4_0_block_to_sf(&row_b[ib + 0u], (ib + 7u < nb) ? 1u : 0u);
                const HVX_Vector sf1 = q4_0_block_to_sf(&row_b[ib + 1u], (ib + 8u < nb) ? 1u : 0u);
                hvx_storeu(dst + (ib << 5), hvx_f32_pair_to_f16(sf0, sf1));
            }
            continue;
        }
#endif
        (void)hvx_ok;
        for (uint32_t ib = 0u; ib < nb; ++ib) {
            __fp16 hd;
            __builtin_memcpy(&hd, &row_b[ib].d, 2u);
            const float d = (float)hd;
            const uint8_t *qs = row_b[ib].qs;
            __fp16 *dx = dst + (ib << 5);
            for (int j = 0; j < 16; ++j) {
                dx[j]      = (__fp16)((float)((int)(qs[j] & 0x0Fu) - 8) * d);
                dx[j + 16] = (__fp16)((float)((int)(qs[j] >> 4) - 8) * d);
            }
        }
    }
}

/* ==================== CONV2D / DWCONV3x3 / VECMAT FP16 ==================== */

typedef struct {
    uint32_t N_batch, C_in, H_in, W_in;
    uint32_t C_out, KH, KW, stride, pad, H_out, W_out, act_relu;
    const __fp16 *in;
    const __fp16 *wt; /* wt[C_out, C_in*KH*KW], optional bias at +C_out*... if flags&1 */
    const __fp16 *bias;
    __fp16 *out;
} conv2d_f16_ctx_t;

/* NCHW FP16 Conv2D parallelized across C_out * H_out with 64-wide HVX when stride==1 */
__attribute__((minsize, noinline))
static __attribute__((noinline, minsize)) void conv2d_f16_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const conv2d_f16_ctx_t *p = (const conv2d_f16_ctx_t *)vctx;
    const uint32_t total = p->C_out * p->H_out;
    const uint32_t chunk = (total + nt - 1u) / nt;
    const uint32_t s = tid * chunk;
    uint32_t e = s + chunk;
    if (e > total) e = total;

    const uint32_t hvx_ok = (ENABLE_HVX_COMPUTE && (tid < MAX_THREADS)) ? g_pool.tid_hvx_ok[tid] : 0u;
    const uint32_t kstride = p->C_in * p->KH * p->KW;
    for (uint32_t idx = s; idx < e; ++idx) {
        const uint32_t oc = idx / p->H_out;
        const uint32_t oh = idx % p->H_out;
        const __fp16 *w_oc = p->wt + (size_t)oc * kstride;
        const float bval = p->bias ? (float)p->bias[oc] : 0.0f;
        const __fp16 b_h = p->bias ? p->bias[oc] : (__fp16)0.0f;
        for (uint32_t nb = 0u; nb < p->N_batch; ++nb) {
            const __fp16 *in_b = p->in + (size_t)nb * p->C_in * p->H_in * p->W_in;
            __fp16 *out_row = p->out + (((size_t)nb * p->C_out + oc) * p->H_out + oh) * p->W_out;
            uint32_t ow = 0u;
#if ENABLE_HVX_COMPUTE
            if (hvx_ok && p->stride == 1u && p->W_out >= 64u) {
                const uint32_t ow_safe_start = p->pad;
                const uint32_t ow_safe_end = (p->W_in >= (p->KW - 1u - p->pad))
                                           ? (p->W_in - (p->KW - 1u) + p->pad) : 0u;
                while (ow < ow_safe_start && ow < p->W_out) {
                    float acc = bval;
                    for (uint32_t ic = 0u; ic < p->C_in; ++ic) {
                        const __fp16 *in_c = in_b + (size_t)ic * p->H_in * p->W_in;
                        const __fp16 *w_c  = w_oc + (size_t)ic * p->KH * p->KW;
                        for (uint32_t kh = 0u; kh < p->KH; ++kh) {
                            const int32_t ih = (int32_t)(oh + kh) - (int32_t)p->pad;
                            if (ih < 0 || (uint32_t)ih >= p->H_in) continue;
                            const __fp16 *in_r = in_c + (size_t)ih * p->W_in;
                            for (uint32_t kw = 0u; kw < p->KW; ++kw) {
                                const int32_t iw = (int32_t)(ow + kw) - (int32_t)p->pad;
                                if (iw >= 0 && (uint32_t)iw < p->W_in) acc += (float)in_r[iw] * (float)w_c[kh * p->KW + kw];
                            }
                        }
                    }
                    if (p->act_relu && acc < 0.0f) acc = 0.0f;
                    out_row[ow++] = (__fp16)acc;
                }
                const uint32_t hvx_lim = (ow_safe_end < p->W_out) ? ow_safe_end : p->W_out;
                const HVX_Vector vbias = p->bias ? hvx_splat_f16_ptr(&b_h) : Q6_V_vzero();
                const HVX_Vector v1    = hvx_splat_u16(0x3C00u); /* FP16 1.0 */
                for (; ow + 64u <= hvx_lim; ow += 64u) {
                    HVX_Vector acc_e = Q6_V_vzero();
                    HVX_Vector acc_o = Q6_V_vzero();
                    if (p->bias) {
                        HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vbias, v1);
                        acc_e = Q6_V_lo_W(bp);
                        acc_o = Q6_V_hi_W(bp);
                    }
                    for (uint32_t ic = 0u; ic < p->C_in; ++ic) {
                        const __fp16 *in_c = in_b + (size_t)ic * p->H_in * p->W_in;
                        const __fp16 *w_c  = w_oc + (size_t)ic * p->KH * p->KW;
                        for (uint32_t kh = 0u; kh < p->KH; ++kh) {
                            const int32_t ih = (int32_t)(oh + kh) - (int32_t)p->pad;
                            if (ih < 0 || (uint32_t)ih >= p->H_in) continue;
                            const __fp16 *in_r = in_c + (size_t)ih * p->W_in + (ow - p->pad);
                            for (uint32_t kw = 0u; kw < p->KW; ++kw) {
                                HVX_Vector vw = hvx_splat_f16_ptr(&w_c[kh * p->KW + kw]);
                                HVX_Vector vi = hvx_loadu(in_r + kw);
                                HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(vi, vw);
                                acc_e = Q6_Vqf32_vadd_Vqf32Vqf32(acc_e, Q6_V_lo_W(pr));
                                acc_o = Q6_Vqf32_vadd_Vqf32Vqf32(acc_o, Q6_V_hi_W(pr));
                            }
                        }
                    }
                    HVX_Vector res = qf32_even_odd_to_f16(acc_e, acc_o);
                    if (p->act_relu) res = Q6_Vhf_vmax_VhfVhf(res, Q6_V_vzero());
                    hvx_storeu(out_row + ow, res);
                }
            }
#endif
            (void)hvx_ok; (void)b_h;
            for (; ow < p->W_out; ++ow) {
                float acc = bval;
                for (uint32_t ic = 0u; ic < p->C_in; ++ic) {
                    const __fp16 *in_c = in_b + (size_t)ic * p->H_in * p->W_in;
                    const __fp16 *w_c  = w_oc + (size_t)ic * p->KH * p->KW;
                    for (uint32_t kh = 0u; kh < p->KH; ++kh) {
                        const int32_t ih = (int32_t)(oh * p->stride + kh) - (int32_t)p->pad;
                        if (ih < 0 || (uint32_t)ih >= p->H_in) continue;
                        const __fp16 *in_r = in_c + (size_t)ih * p->W_in;
                        for (uint32_t kw = 0u; kw < p->KW; ++kw) {
                            const int32_t iw = (int32_t)(ow * p->stride + kw) - (int32_t)p->pad;
                            if (iw >= 0 && (uint32_t)iw < p->W_in) {
                                acc += (float)in_r[iw] * (float)w_c[kh * p->KW + kw];
                            }
                        }
                    }
                }
                if (p->act_relu && acc < 0.0f) acc = 0.0f;
                out_row[ow] = (__fp16)acc;
            }
        }
    }
}

typedef struct {
    uint32_t C, H, W, stride, pad, act_relu, H_out, W_out;
    const __fp16 *in;
    const __fp16 *wt;
    const __fp16 *bias;
    __fp16 *out;
} dwconv3_ctx_t;

static void dwconv3_worker(uint32_t tid, uint32_t nt, void *vctx) {
    const dwconv3_ctx_t *p = (const dwconv3_ctx_t *)vctx;
    const uint32_t chunk = (p->C + nt - 1u) / nt;
    const uint32_t c0 = tid * chunk;
    uint32_t c1 = c0 + chunk;
    if (c1 > p->C) c1 = p->C;
    const uint32_t hvx_ok = (ENABLE_HVX_COMPUTE && (tid < MAX_THREADS)) ? g_pool.tid_hvx_ok[tid] : 0u;

    for (uint32_t c = c0; c < c1; ++c) {
        const __fp16 *in_c  = p->in + (size_t)c * p->H * p->W;
        const __fp16 *w_c   = p->wt + (size_t)c * 9u;
        __fp16 *out_c       = p->out + (size_t)c * p->H_out * p->W_out;
        const float bval = p->bias ? (float)p->bias[c] : 0.0f;
        const __fp16 b_h = p->bias ? p->bias[c] : (__fp16)0.0f;
        for (uint32_t oh = 0u; oh < p->H_out; ++oh) {
            __fp16 *out_row = out_c + (size_t)oh * p->W_out;
            uint32_t ow = 0u;
#if ENABLE_HVX_COMPUTE
            if (hvx_ok && p->stride == 1u && p->W_out >= 64u) {
                const uint32_t ow_safe_start = p->pad;
                const uint32_t ow_safe_end = (p->W >= (2u - p->pad)) ? (p->W - 2u + p->pad) : 0u;
                while (ow < ow_safe_start && ow < p->W_out) {
                    float acc = bval;
                    for (uint32_t kh = 0u; kh < 3u; ++kh) {
                        const int32_t ih = (int32_t)(oh + kh) - (int32_t)p->pad;
                        if (ih < 0 || (uint32_t)ih >= p->H) continue;
                        const __fp16 *ir = in_c + (size_t)ih * p->W;
                        for (uint32_t kw = 0u; kw < 3u; ++kw) {
                            const int32_t iw = (int32_t)(ow + kw) - (int32_t)p->pad;
                            if (iw >= 0 && (uint32_t)iw < p->W) acc += (float)ir[iw] * (float)w_c[kh * 3u + kw];
                        }
                    }
                    if (p->act_relu && acc < 0.0f) acc = 0.0f;
                    out_row[ow++] = (__fp16)acc;
                }
                const uint32_t hvx_lim = (ow_safe_end < p->W_out) ? ow_safe_end : p->W_out;
                const HVX_Vector vbias = p->bias ? hvx_splat_f16_ptr(&b_h) : Q6_V_vzero();
                const HVX_Vector v1    = hvx_splat_u16(0x3C00u);
                for (; ow + 64u <= hvx_lim; ow += 64u) {
                    HVX_Vector acc_e = Q6_V_vzero();
                    HVX_Vector acc_o = Q6_V_vzero();
                    if (p->bias) {
                        HVX_VectorPair bp = Q6_Wqf32_vmpy_VhfVhf(vbias, v1);
                        acc_e = Q6_V_lo_W(bp);
                        acc_o = Q6_V_hi_W(bp);
                    }
                    for (uint32_t kh = 0u; kh < 3u; ++kh) {
                        const int32_t ih = (int32_t)(oh + kh) - (int32_t)p->pad;
                        if (ih < 0 || (uint32_t)ih >= p->H) continue;
                        const __fp16 *ir = in_c + (size_t)ih * p->W + (ow - p->pad);
                        for (uint32_t kw = 0u; kw < 3u; ++kw) {
                            HVX_Vector vw = hvx_splat_f16_ptr(&w_c[kh * 3u + kw]);
                            HVX_Vector vi = hvx_loadu(ir + kw);
                            HVX_VectorPair pr = Q6_Wqf32_vmpy_VhfVhf(vi, vw);
                            acc_e = Q6_Vqf32_vadd_Vqf32Vqf32(acc_e, Q6_V_lo_W(pr));
                            acc_o = Q6_Vqf32_vadd_Vqf32Vqf32(acc_o, Q6_V_hi_W(pr));
                        }
                    }
                    HVX_Vector res = qf32_even_odd_to_f16(acc_e, acc_o);
                    if (p->act_relu) res = Q6_Vhf_vmax_VhfVhf(res, Q6_V_vzero());
                    hvx_storeu(out_row + ow, res);
                }
            }
#endif
            (void)hvx_ok; (void)b_h;
            for (; ow < p->W_out; ++ow) {
                float acc = bval;
                for (uint32_t kh = 0u; kh < 3u; ++kh) {
                    const int32_t ih = (int32_t)(oh * p->stride + kh) - (int32_t)p->pad;
                    if (ih < 0 || (uint32_t)ih >= p->H) continue;
                    const __fp16 *ir = in_c + (size_t)ih * p->W;
                    for (uint32_t kw = 0u; kw < 3u; ++kw) {
                        const int32_t iw = (int32_t)(ow * p->stride + kw) - (int32_t)p->pad;
                        if (iw >= 0 && (uint32_t)iw < p->W) {
                            acc += (float)ir[iw] * (float)w_c[kh * 3u + kw];
                        }
                    }
                }
                if (p->act_relu && acc < 0.0f) acc = 0.0f;
                out_row[ow] = (__fp16)acc;
            }
        }
    }
}

/* ==================== HMX + Graph Engine Integration ==================== */

#include "npu_graph.h"

static inline void x1e_sync_hmx_rctx(void) {
    g_x1e_hmx_rctx = g_pool.hmx_locked ? g_pool.vtcm_rctx : 0u;
}

static void pool_enter_busy(void) {
    if (!g_pool.spawned || g_pool.active_workers != 1u + g_pool.spawned ||
        g_pool.hvx_units < g_pool.active_workers) return;
    atomic_store_explicit(&g_pool.epoch, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_pool.done_cnt, 0u, memory_order_relaxed);
    atomic_store_explicit(&g_pool.busy_mode, 1u, memory_order_release);
    for (uint32_t i = 1u; i < MAX_THREADS; ++i) {
        if (g_pool.tids[i]) (void)qurt_sem_add(&g_pool.start_sem[i], 1u);
    }
    int lrc = qurt_hvx_lock(1);
    g_pool.main_hvx_held = (lrc == 0) ? 1u : 0u;
    g_pool.tid_hvx_ok[0] = g_pool.main_hvx_held;
    g_x1e_hvx_held = g_pool.main_hvx_held;
    while (atomic_load_explicit(&g_pool.done_cnt, memory_order_acquire) < g_pool.spawned) {
        __asm__ volatile("pause(#64)\n" ::: "memory");
    }
}

static void pool_leave_busy(void) {
    if (atomic_load_explicit(&g_pool.busy_mode, memory_order_relaxed)) {
        atomic_store_explicit(&g_pool.done_cnt, 0u, memory_order_release);
        atomic_store_explicit(&g_pool.busy_mode, 0u, memory_order_release);
        atomic_fetch_add_explicit(&g_pool.epoch, 1u, memory_order_release);
        while (atomic_load_explicit(&g_pool.done_cnt, memory_order_acquire) < g_pool.spawned) {
            __asm__ volatile("pause(#64)\n" ::: "memory");
        }
    }
    g_x1e_hvx_held = 0u;
    g_pool.tid_hvx_ok[0] = 0u;
    if (g_pool.main_hvx_held) {
        (void)qurt_hvx_unlock();
        g_pool.main_hvx_held = 0u;
    }
}

/* ==================== FastRPC Dispatcher Entrypoint ==================== */

__attribute__((minsize)) int x1e_npu_skel_handle_invoke(uint64_t handle, uint32_t sc, dsp_remote_arg_t *pra) {
    (void)handle;
    if ((sc & 0xFFFFFFFFu) == 0x00020001u) {
        if (!pra) return -1;
        pra[2].h64 = 0x58314502ULL;
        return 0;
    }
    if ((sc & 0xFFFFFFFFu) == 0x01000010u) {
        pool_shutdown();
        return 0;
    }

    const uint32_t method = SC_METHOD(sc);
    const uint32_t n_in   = SC_INBUFS(sc);
    const uint32_t n_out  = SC_OUTBUFS(sc);

    switch (method) {
    case 0u: { /* ECHO: in0(4B u32) -> out0(4B+8B cycles) */
        if (n_in < 1u || n_out < 1u || pra[0].buf.nLen < 4u || pra[1].buf.nLen < 4u) return -1;
        uint32_t val = *(const uint32_t *)pra[0].buf.pv;
        uint32_t *out = (uint32_t *)pra[1].buf.pv;
        out[0] = val ^ 0x5A5A1234u;
        if (pra[1].buf.nLen >= 16u) {
            uint64_t cyc = read_pcycles();
            out[1] = (uint32_t)qurt_hvx_get_units();
            out[2] = (uint32_t)(cyc & 0xFFFFFFFFu);
            out[3] = (uint32_t)(cyc >> 32);
        }
        l2flush_range(out, pra[1].buf.nLen);
        return 0;
    }

    case 6u: { /* SYS_INFO: -> out0(16B..32B) */
        if (n_out < 1u || pra[0].buf.nLen < 16u) return -1;
        pool_init_once();
        x1e_sync_hmx_rctx();
        uint32_t *out = (uint32_t *)pra[0].buf.pv;
        uint64_t c0 = read_pcycles();
        volatile uint32_t sink = 0u;
        for (uint32_t i = 0u; i < 10000u; ++i) sink += i;
        uint64_t c1 = read_pcycles();
        out[0] = 0x73u;
        out[1] = (uint32_t)qurt_hvx_get_units();
        out[2] = (uint32_t)((c1 - c0) & 0xFFFFFFFFu);
        out[3] = ((uint32_t)(g_pool.hvx_reserve_rc & 0xFF))
               | (((uint32_t)(g_pool.hvx_lock_rc & 0xFF)) << 8)
               | (((uint32_t)(g_pool.active_workers & 0xFF)) << 16)
               | (((uint32_t)(g_pool.hap_hmx_rc & 0xFF)) << 24)
               | (sink & 0u);
        if (pra[0].buf.nLen >= 40u) {
            out[4] = g_pool.vtcm_size / 1024u;
            out[5] = g_pool.hmx_flags;
            out[6] = (uint32_t)g_pool.hmx_lock_rc;
            out[7] = x1e_measure_dsp_mhz();
            out[8] = X1E_NPU_SKEL_ABI_VER;
            out[9] = X1E_NPU_SKEL_TAG_HASH;
            g_pool.hmx_mhz = out[7];
            l2flush_range(out, 40u);
        } else if (pra[0].buf.nLen >= 32u) {
            out[4] = g_pool.vtcm_size / 1024u;
            out[5] = g_pool.hmx_flags;
            out[6] = (uint32_t)g_pool.hmx_lock_rc;
            out[7] = x1e_measure_dsp_mhz();
            g_pool.hmx_mhz = out[7];
            l2flush_range(out, 32u);
        } else {
            l2flush_range(out, 16u);
        }
        return 0;
    }

    case 1u: /* GEMM_FP16: in0={M,N,K,flags}, in1=A, in2=B, [in3=bias], out0=C */
    case 5u: { /* VECMAT_FP16 */
        if (n_in < 3u || n_out < 1u || pra[0].buf.nLen < 16u) return -1;
        pool_init_once();
        x1e_sync_hmx_rctx();
        const uint32_t *prm = (const uint32_t *)pra[0].buf.pv;
        const uint32_t M = prm[0], N = prm[1], K = prm[2], flags = prm[3];
        const __fp16 *A = (const __fp16 *)pra[1].buf.pv;
        const __fp16 *B = (const __fp16 *)pra[2].buf.pv;
        const __fp16 *bias = ((flags & X1E_NPU_GEMM_FLAG_HAS_BIAS) && n_in >= 4u)
                           ? (const __fp16 *)pra[3].buf.pv : NULL;
        __fp16 *C = (__fp16 *)pra[n_in].buf.pv;
        if (!M || !N || !K) return -2;
        if (pra[1].buf.nLen < (uint32_t)M * K * 2u ||
            pra[n_in].buf.nLen < (uint32_t)M * N * 2u) return -3;
        if (!(flags & X1E_NPU_GEMM_FLAG_B_PREPACKED) && pra[2].buf.nLen < (uint32_t)K * N * 2u) return -3;

        const uint32_t force_hvx = (flags & X1E_NPU_GEMM_FLAG_FORCE_HVX) ? 1u : 0u;
        const uint32_t force_hmx = (flags & (X1E_NPU_GEMM_FLAG_FORCE_HMX | X1E_NPU_GEMM_FLAG_B_PREPACKED)) ? 1u : 0u;
        if (!force_hvx && g_pool.hmx_locked && g_pool.vtcm_base &&
            ((M >= 16u && N >= 32u && K >= 32u) || force_hmx)) {
            /* Bound standalone, unpacked GEMMs to the graph scratch window.
             * Reuse A across N blocks and keep K intact for the 1024 case. */
            uint32_t limit = g_pool.vtcm_size;
            if (!(flags & ~X1E_NPU_GEMM_FLAG_TRANSB) && limit > X1E_VTCM_ARENA_BASE_OFF)
                limit = X1E_VTCM_ARENA_BASE_OFF;
            const uint32_t scratch_cap = limit - X1E_VTCM_SCRATCH_BASE_OFF;
            int rc = x1e_hmx_gemm_f16(g_pool.vtcm_base, scratch_cap, pool_run,
                                      M, N, K, flags, A, B, bias, 0u, C);
            if (rc == 0) {
                l2flush_range(C, (size_t)M * N * 2u);
                return 0;
            }
        }

        /* HVX fallback (small M / decode / forced HVX) */
        gemm_f16_ctx_t ctx = { M, N, K, flags & 1u, A, B, C };
        if (g_pool.vtcm_base && g_pool.vtcm_size >= 65536u && !(flags & X1E_NPU_GEMM_FLAG_B_PREPACKED)) {
            const size_t vtcm_cap = (size_t)X1E_VTCM_SCRATCH_BASE_OFF + 1024u * 1024u;
            const size_t lim = (vtcm_cap < g_pool.vtcm_size - 4096u) ? vtcm_cap : (g_pool.vtcm_size - 4096u);
            if ((ctx.flags & 1u) != 0u) {
                const size_t a_bytes = (size_t)ctx.M * ctx.K * 2u;
                const size_t b_bytes = (size_t)ctx.K * ctx.N * 2u;
                size_t used = 0u;
                if (ctx.M >= 4u && b_bytes <= lim) {
                    __builtin_memcpy(g_pool.vtcm_base, ctx.B, b_bytes);
                    ctx.B = (const __fp16 *)g_pool.vtcm_base;
                    used = (b_bytes + 127u) & ~(size_t)127u;
                }
                if (used + a_bytes <= lim) {
                    __builtin_memcpy(g_pool.vtcm_base + used, ctx.A, a_bytes);
                    ctx.A = (const __fp16 *)(g_pool.vtcm_base + used);
                }
            } else if (ctx.M >= 4u) {
                const size_t b_bytes = (size_t)ctx.K * ctx.N * 2u;
                if (b_bytes <= lim) {
                    __builtin_memcpy(g_pool.vtcm_base, ctx.B, b_bytes);
                    ctx.B = (const __fp16 *)g_pool.vtcm_base;
                }
            }
        }
        uint32_t nt = (ctx.M >= 4u || ((ctx.flags & 1u) && ctx.N >= 16u)) ? 4u : ctx.M;
        if ((ctx.M * ctx.N) < 256u) nt = 1u;
        pool_run(nt, gemm_f16_worker, &ctx);
        const uint32_t act = (flags & X1E_NPU_FLAG_ACT_MASK) >> X1E_NPU_FLAG_ACT_SHIFT;
        if (bias || act != X1E_NPU_ACT_NONE) {
            for (uint32_t m = 0u; m < M; ++m) {
                __fp16 *cr = C + (size_t)m * N;
                for (uint32_t n = 0u; n < N; ++n) {
                    float v = (float)cr[n] + (bias ? (float)bias[n] : 0.0f);
                    if (act != X1E_NPU_ACT_NONE) v = x1e_apply_act(v, act);
                    cr[n] = (__fp16)v;
                }
            }
        }
        l2flush_range(C, (size_t)M * N * 2u);
        return 0;
    }

    case 2u: { /* GEMM_Q4_0: in0={M,N,K,flags}, in1=A(fp32), in2=B(q4_0), out0=C(fp32) */
        if (n_in < 3u || n_out < 1u || pra[0].buf.nLen < 16u) return -1;
        pool_init_once();
        const uint32_t *prm = (const uint32_t *)pra[0].buf.pv;
        gemm_q4_0_ctx_t ctx = {
            prm[0], prm[1], prm[2], prm[3],
            (const float *)pra[1].buf.pv,
            (const block_q4_0_t *)pra[2].buf.pv,
            (float *)pra[3].buf.pv
        };
        if (!ctx.M || !ctx.N || (ctx.K & 31u) != 0u) return -2;
        if (g_pool.vtcm_base && g_pool.vtcm_size >= 65536u && ctx.M >= 2u) {
            const size_t a_bytes = (size_t)ctx.M * ctx.K * sizeof(float);
            if (a_bytes <= (size_t)g_pool.vtcm_size - 4096u) {
                __builtin_memcpy(g_pool.vtcm_base, ctx.A, a_bytes);
                ctx.A = (const float *)g_pool.vtcm_base;
            }
        }
        uint32_t nt = (ctx.N >= 4u) ? 4u : 1u;
        pool_run(nt, gemm_q4_0_worker, &ctx);
        l2flush_range(ctx.C, (size_t)ctx.M * ctx.N * 4u);
        return 0;
    }

    case 3u: { /* CONV2D_FP16: in0=12..13xu32, in1=in, in2=wt(+optional bias), out0=out */
        if (n_in < 3u || n_out < 1u || pra[0].buf.nLen < 48u) return -1;
        pool_init_once();
        x1e_sync_hmx_rctx();
        const uint32_t *prm = (const uint32_t *)pra[0].buf.pv;
        const uint32_t N_b = prm[0], C_in = prm[1], H_in = prm[2], W_in = prm[3];
        const uint32_t C_out = prm[4], KH = prm[5], KW = prm[6];
        const uint32_t stride = prm[7] ? prm[7] : 1u, pad = prm[8], H_out = prm[9], W_out = prm[10];
        const uint32_t act_relu = prm[11];
        const uint32_t flags = (pra[0].buf.nLen >= 52u) ? prm[12] : (act_relu ? X1E_NPU_FLAG_WITH_ACT(X1E_NPU_ACT_RELU) : 0u);
        const size_t wt_bytes = (size_t)C_out * C_in * KH * KW * 2u;
        const __fp16 *wt = (const __fp16 *)pra[2].buf.pv;
        const __fp16 *bias = ((flags & X1E_NPU_GEMM_FLAG_B_PREPACKED) && n_in >= 4u)
                           ? (const __fp16 *)pra[3].buf.pv
                           : ((pra[2].buf.nLen >= wt_bytes + (size_t)C_out * 2u)
                              ? (const __fp16 *)((const uint8_t *)wt + wt_bytes) : NULL);
        __fp16 *out = (__fp16 *)pra[n_in].buf.pv;

        if (!(flags & X1E_NPU_GEMM_FLAG_FORCE_HVX) && g_pool.hmx_locked && g_pool.vtcm_base &&
            C_in * KH * KW >= 16u && C_in * KH * KW <= 2048u && C_out >= 16u && (N_b * H_out * W_out) >= 16u) {
            const uint32_t scratch_cap = g_pool.vtcm_size - X1E_VTCM_SCRATCH_BASE_OFF;
            int rc = x1e_hmx_conv2d_f16(g_pool.vtcm_base, scratch_cap, pool_run,
                                        N_b, C_in, H_in, W_in, C_out, KH, KW,
                                        stride, stride, pad, pad, 1u, 1u, H_out, W_out,
                                        flags, (const __fp16 *)pra[1].buf.pv, wt, bias, out);
            if (rc == 0) {
                l2flush_range(out, (size_t)N_b * C_out * H_out * W_out * 2u);
                return 0;
            }
        }

        conv2d_f16_ctx_t ctx = {
            N_b, C_in, H_in, W_in, C_out, KH, KW, stride, pad, H_out, W_out, act_relu,
            (const __fp16 *)pra[1].buf.pv, wt, bias, out
        };
        pool_run((ctx.C_out * ctx.H_out >= 4u) ? 4u : 1u, conv2d_f16_worker, &ctx);
        l2flush_range(out, (size_t)N_b * C_out * H_out * W_out * 2u);
        return 0;
    }

    case 4u: { /* DWCONV3_FP16: in0={C,H,W,stride,pad,act_relu,H_out,W_out,[flags],[N_batch]}, in1=in, in2=wt, out0=out */
        if (n_in < 3u || n_out < 1u || pra[0].buf.nLen < 32u) return -1;
        pool_init_once();
        const uint32_t *prm = (const uint32_t *)pra[0].buf.pv;
        const uint32_t C = prm[0];
        const size_t wt_bytes = (size_t)C * 9u * 2u;
        const __fp16 *wt = (const __fp16 *)pra[2].buf.pv;
        const __fp16 *bias = (pra[2].buf.nLen >= wt_bytes + (size_t)C * 2u)
                           ? (const __fp16 *)((const uint8_t *)wt + wt_bytes) : NULL;
        const uint32_t flags = (pra[0].buf.nLen >= 36u) ? prm[8] : 0u;
        const uint32_t N_b = (pra[0].buf.nLen >= 40u && prm[9]) ? prm[9] : 1u;
        const uint32_t act = (flags & X1E_NPU_FLAG_ACT_MASK) ? ((flags & X1E_NPU_FLAG_ACT_MASK) >> X1E_NPU_FLAG_ACT_SHIFT)
                                                             : (prm[5] ? X1E_NPU_ACT_RELU : X1E_NPU_ACT_NONE);
        dwconv3_v2_ctx_t ctx = {
            C, prm[1], prm[2], prm[3] ? prm[3] : 1u, prm[4], act, prm[6], prm[7],
            (flags & X1E_NPU_FLAG_NHWC) ? 1u : 0u, N_b,
            (const __fp16 *)pra[1].buf.pv, wt, bias, (__fp16 *)pra[n_in].buf.pv
        };
        pool_run(4u, dwconv3_v2_worker, &ctx);
        l2flush_range(ctx.out, (size_t)N_b * C * ctx.H_out * ctx.W_out * 2u);
        return 0;
    }

    case 7u: { /* PACK_Q4_F16: in0={N,K,flags,resv}, in1=B_q4[N, K/32], out0=B_f16[N, K] */
        if (n_in < 2u || n_out < 1u || pra[0].buf.nLen < 16u) return -1;
        pool_init_once();
        const uint32_t *prm = (const uint32_t *)pra[0].buf.pv;
        pack_q4_f16_ctx_t ctx = {
            prm[0], prm[1], prm[2],
            (const block_q4_0_t *)pra[1].buf.pv,
            (__fp16 *)pra[n_in].buf.pv
        };
        if (!ctx.N || ctx.K < 64u || (ctx.K & 63u) != 0u) return -2;
        const size_t q4_bytes = (size_t)ctx.N * (ctx.K >> 5) * sizeof(block_q4_0_t);
        const size_t f16_bytes = (size_t)ctx.N * ctx.K * 2u;
        if (pra[1].buf.nLen < q4_bytes || pra[n_in].buf.nLen < f16_bytes) return -3;
        pool_run((ctx.N >= 4u) ? 4u : 1u, pack_q4_f16_worker, &ctx);
        l2flush_range(ctx.B_f16, f16_bytes);
        return 0;
    }

    case 8u: { /* GEMM_INT8_W8A8: in0={M,N,K,flags}, in1=A(f16/u8), in2=B(s8), [in3=w_scales(f32)], [in4=bias(f16)], out0=C(f16) */
        if (n_in < 3u || n_out < 1u || pra[0].buf.nLen < 16u) return -1;
        pool_init_once();
        x1e_sync_hmx_rctx();
        if (!g_pool.hmx_locked || !g_pool.vtcm_base) return -4;
        const uint32_t *prm = (const uint32_t *)pra[0].buf.pv;
        const uint32_t M = prm[0], N = prm[1], K = prm[2], flags = prm[3];
        const float *w_scales = (n_in >= 4u) ? (const float *)pra[3].buf.pv : NULL;
        const __fp16 *bias = (n_in >= 5u) ? (const __fp16 *)pra[4].buf.pv : NULL;
        __fp16 *C = (__fp16 *)pra[n_in].buf.pv;
        const uint32_t scratch_cap = g_pool.vtcm_size - X1E_VTCM_SCRATCH_BASE_OFF;
        int rc = x1e_hmx_gemm_w8a8(g_pool.vtcm_base, scratch_cap, M, N, K, flags,
                                   pra[1].buf.pv, (const int8_t *)pra[2].buf.pv, w_scales, bias, C);
        if (rc == 0) l2flush_range(C, (size_t)M * N * 2u);
        return rc;
    }

    case 9u: { /* PREPACK_HMX_F16: in0={N,K,transB,resv}, in1=B_f16, out0=B_tiles */
        if (n_in < 2u || n_out < 1u || pra[0].buf.nLen < 16u) return -1;
        pool_init_once();
        const uint32_t *prm = (const uint32_t *)pra[0].buf.pv;
        const uint32_t N = prm[0], K = prm[1], transB = prm[2];
        const uint32_t n_nt = (N + 31u) >> 5, n_kt = (K + 31u) >> 5;
        const size_t out_bytes = (size_t)n_nt * n_kt * X1E_HMX_TILE_BYTES;
        if (pra[n_in].buf.nLen < out_bytes) return -3;
        __fp16 *B_out = (__fp16 *)pra[n_in].buf.pv;
        int rc = x1e_hmx_prepack_b_f16(g_pool.vtcm_base, pool_run, N, K, transB,
                                        (const __fp16 *)pra[1].buf.pv, B_out);
        if (rc == 0) l2flush_range(B_out, out_bytes);
        return rc;
    }

    case 10u: { /* EXEC_GRAPH: in0=plan_bytes, in1..=ext bufs, out0..=ext out bufs */
        if (n_in < 1u || pra[0].buf.nLen < sizeof(x1e_npu_graph_hdr_t)) return -1;
        pool_init_once();
        x1e_sync_hmx_rctx();
        if (!g_pool.vtcm_base) return -4;
        g_x1e_vtcm_root = g_pool.vtcm_base;
        g_x1e_vtcm_root_sz = g_pool.vtcm_size;
        pool_enter_busy();
        int rc = x1e_exec_graph(g_pool.vtcm_base, g_pool.vtcm_size, pool_run,
                                (const uint8_t *)pra[0].buf.pv, pra[0].buf.nLen,
                                pra, n_in + n_out);
        pool_leave_busy();
        return rc;
    }

    case 11u: { /* PROF_CTRL: in0=u32 cmd (0=off, 1=on+reset, 2=read out0=[nops, total_us, op_us...]) */
        if (n_in < 1u || pra[0].buf.nLen < 4u) return -1;
        uint32_t cmd = *(const uint32_t *)pra[0].buf.pv;
        if (cmd == 0u) {
            g_x1e_prof_en = 0u;
            return 0;
        }
        if (cmd == 1u) {
            g_x1e_prof_nops = 0u;
            g_x1e_prof_total_us = 0u;
            g_x1e_prof_en = 1u;
            return 0;
        }
        if (cmd == 2u) {
            if (n_out < 1u || pra[n_in].buf.nLen < 8u) return -2;
            uint32_t *out = (uint32_t *)pra[n_in].buf.pv;
            uint32_t cap = (pra[n_in].buf.nLen / 4u) - 2u;
            uint32_t cnt = (g_x1e_prof_nops < cap) ? g_x1e_prof_nops : cap;
            out[0] = g_x1e_prof_nops;
            out[1] = g_x1e_prof_total_us;
            for (uint32_t i = 0u; i < cnt; ++i) out[2u + i] = g_x1e_prof_op_us[i];
            l2flush_range(out, (size_t)(2u + cnt) * 4u);
            return 0;
        }
        return -3;
    }

    default:
        return -99;
    }
}
