/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * x1e_npu.h: Public userspace C API for Snapdragon X Elite (X1E80100) Hexagon
 * 45 TOPS NPU on bare-metal macOS 27 (X1ECdspNpu + libcdsprpc.dylib).
 */
#ifndef X1E_NPU_H
#define X1E_NPU_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_NPU_SCALARS_MAKEX(attr, method, in_bufs, out_bufs, in_h, out_h) \
    ((((uint32_t)(attr) & 0x7u) << 29) | (((uint32_t)(method) & 0x1Fu) << 24) | \
     (((uint32_t)(in_bufs) & 0xFFu) << 16) | (((uint32_t)(out_bufs) & 0xFFu) << 8) | \
     (((uint32_t)(in_h) & 0xFu) << 4) | ((uint32_t)(out_h) & 0xFu))

#define X1E_NPU_SCALARS_MAKE(method, in_bufs, out_bufs) \
    X1E_NPU_SCALARS_MAKEX(0u, (method), (in_bufs), (out_bufs), 0u, 0u)

typedef struct x1e_npu_session x1e_npu_session_t;

typedef struct {
    uint32_t buf_id;
    uint32_t cpu_token;
    uint64_t size;
    uint64_t aligned_size;
    uint64_t dsp_iova;
    void    *cpu_ptr;
    int      owned;
} x1e_npu_buf_t;

typedef struct {
    uint32_t abi_version;
    uint32_t cdsp_ready;
    uint32_t glink_up;
    uint32_t cb_reg;
    uint32_t smmu_bank;
    uint32_t sid;
    uint32_t pd_mode;
    int32_t  client_id;
    uint64_t invoke_count;
    uint64_t mapped_bytes;
} x1e_npu_info_t;

typedef struct {
    void    *ptr;      /* user VA or NULL when offset != 0 inside buf */
    uint64_t len;
    uint32_t buf_id;   /* 0 = inline copy, != 0 = zero-copy mapped DMA buffer */
    uint32_t offset;   /* byte offset inside buf when buf_id != 0 */
} x1e_npu_arg_t;

/* Native zero-copy X1E NPU session API */
#define X1E_NPU_MEM_CONTIG    (1u << 0)
#define X1E_NPU_MEM_STATIC_RO (1u << 1)
#define X1E_NPU_MEM_DSP_ONLY  (1u << 2)

int  x1e_npu_open(x1e_npu_session_t **out_sess, int unsigned_pd);
void x1e_npu_close(x1e_npu_session_t *sess);
int  x1e_npu_get_info(x1e_npu_session_t *sess, x1e_npu_info_t *out_info);
int  x1e_npu_alloc(x1e_npu_session_t *sess, size_t bytes, int contig, x1e_npu_buf_t *out_buf);
int  x1e_npu_alloc_flags(x1e_npu_session_t *sess, size_t bytes, uint32_t mem_flags, x1e_npu_buf_t *out_buf);
int  x1e_npu_import(x1e_npu_session_t *sess, void *user_ptr, size_t bytes, x1e_npu_buf_t *out_buf);
int  x1e_npu_import_flags(x1e_npu_session_t *sess, void *user_ptr, size_t bytes, uint32_t mem_flags, x1e_npu_buf_t *out_buf);
int  x1e_npu_import_iosurface(x1e_npu_session_t *sess, uint32_t surface_id, size_t bytes, x1e_npu_buf_t *out_buf);
int  x1e_npu_surface_rw(x1e_npu_session_t *sess, uint32_t surface_id, int is_write,
                        uint64_t offset, uint64_t len, void *user_ptr,
                        uint64_t *out_done, uint64_t *out_cap);
void x1e_npu_free(x1e_npu_session_t *sess, x1e_npu_buf_t *buf);
int  x1e_npu_module_open(x1e_npu_session_t *sess, const char *uri, uint32_t *out_handle, char *err_buf, size_t err_cap);
int  x1e_npu_module_close(x1e_npu_session_t *sess, uint32_t handle);
int  x1e_npu_invoke(x1e_npu_session_t *sess, uint32_t handle, uint32_t sc, const x1e_npu_arg_t *args, uint32_t timeout_ms);

typedef struct {
    uint32_t surface_id;
    uint32_t arg_idx;
    size_t   size;
    uint64_t reject_if_ge;
} x1e_npu_batch_surf_t;

int  x1e_npu_batch_exec(x1e_npu_session_t *sess, uint32_t handle, uint32_t sc,
                        const x1e_npu_arg_t *args,
                        const x1e_npu_batch_surf_t *surfs, uint32_t n_surfs,
                        uint32_t timeout_ms, int *out_dsp_ret);
int  x1e_npu_perf_vote(x1e_npu_session_t *sess, int enable, uint32_t nsp_level);
int  x1e_npu_get_timeout_stats(x1e_npu_session_t *sess, uint64_t *listener_to, uint64_t *invoke_to);

/* Builtin NPU skel helpers (libx1e_npu_skel.so) */
#define X1E_NPU_SKEL_METHOD_ECHO            0u
#define X1E_NPU_SKEL_METHOD_GEMM_FP16       1u
#define X1E_NPU_SKEL_METHOD_GEMM_Q4_0       2u
#define X1E_NPU_SKEL_METHOD_CONV2D_FP16     3u
#define X1E_NPU_SKEL_METHOD_DWCONV3_FP16    4u
#define X1E_NPU_SKEL_METHOD_VECMAT_FP16     5u
#define X1E_NPU_SKEL_METHOD_SYS_INFO        6u
#define X1E_NPU_SKEL_METHOD_PACK_Q4_F16     7u
#define X1E_NPU_SKEL_METHOD_GEMM_INT8_W8A8  8u
#define X1E_NPU_SKEL_METHOD_PREPACK_HMX_F16 9u
#define X1E_NPU_SKEL_METHOD_EXEC_GRAPH      10u
#define X1E_NPU_SKEL_METHOD_PROF_CTRL       11u

/* GEMM_FP16 / CONV2D flags */
#define X1E_NPU_GEMM_FLAG_TRANSB            (1u << 0)
#define X1E_NPU_GEMM_FLAG_B_PREPACKED       (1u << 1)
#define X1E_NPU_GEMM_FLAG_HAS_BIAS          (1u << 2)
#define X1E_NPU_CONV_FLAG_EXPLICIT_HW       (1u << 2) /* CONV2D: Ho/Wo come from output tensor dims (folded asym pad) */
#define X1E_NPU_GEMM_FLAG_FORCE_HVX         (1u << 3)
#define X1E_NPU_GEMM_FLAG_FORCE_HMX         (1u << 4)
#define X1E_NPU_CONV_FLAG_TILE_ROW          (1u << 4) /* CONV2D: internal HMX_TILE_NC uses H * W_pad row-aligned tiles */
#define X1E_NPU_FLAG_NHWC                   (1u << 5)
/* CONV2D: weights are [Co, Ci_g, KH, KW+1] with a zero tap appended (KW odd, stride_w 1/2), the layout
 * x1e_convt_rowpack_worker packs directly. A skel without the row-buffered pack must not run such plans. */
#define X1E_NPU_CONV_FLAG_KW_PADDED         (1u << 6)
#define X1E_NPU_CONV_FLAG_A_PREPACKED       (1u << 7)
#define X1E_NPU_FLAG_ACT_SHIFT              8u
#define X1E_NPU_FLAG_ACT_MASK               (0xFu << X1E_NPU_FLAG_ACT_SHIFT)
#define X1E_NPU_FLAG_WITH_ACT(act)          (((uint32_t)(act) & 0xFu) << X1E_NPU_FLAG_ACT_SHIFT)
#define X1E_NPU_CONV_FLAG_QF32              (1u << 12)
#define X1E_NPU_CONV_FLAG_IN_TILE_NC        (1u << 13)
#define X1E_NPU_CONV_FLAG_OUT_TILE_NC       (1u << 14)
/* CONV2D 3x3 / stride 1 / pad 1 with A_PREPACKED: weights are in the implicit-GEMM layout (per C_out block
 * [dy][m_tile][k_tile], K = (group, ic, kw) with kw padded to 4). Needs skel ABI >= 0x00010012; an older skel
 * ignores the bit and would read the weights as the im2col layout. */
#define X1E_NPU_CONV_FLAG_IG3               (1u << 15)
/* Graph op `resv` (route-2 cross-layer cascade). Set on the FIRST op of a group
 * [CONV1x1 (PRE)] -> DWCONV3 -> [CONV1x1 (POST)] whose intermediates have exactly one consumer. A skel that
 * understands it runs the group band by band through VTCM and never touches the intermediate tensors;
 * older skels ignore resv and execute the ops one by one, so intermediates must keep real storage. */
#define X1E_NPU_OP_RESV_CASCADE_MASK        0xF000u
#define X1E_NPU_OP_RESV_CASCADE_MAGIC       0xC000u
#define X1E_NPU_OP_RESV_CASCADE_PRE         0x0001u
#define X1E_NPU_OP_RESV_CASCADE_POST        0x0002u

/* Activation op codes */
enum {
    X1E_NPU_ACT_NONE      = 0u,
    X1E_NPU_ACT_RELU      = 1u,
    X1E_NPU_ACT_RELU6     = 2u,
    X1E_NPU_ACT_SILU      = 3u,
    X1E_NPU_ACT_GELU      = 4u,
    X1E_NPU_ACT_SIGMOID   = 5u,
    X1E_NPU_ACT_HARDSWISH = 6u,
    X1E_NPU_ACT_TANH      = 7u,
    X1E_NPU_ACT_NEG       = 8u,
    X1E_NPU_ACT_ABS       = 9u,
    X1E_NPU_ACT_SQRT      = 10u,
    X1E_NPU_ACT_RSQRT     = 11u,
    X1E_NPU_ACT_EXP       = 12u,
    X1E_NPU_ACT_GELU_SIGMOID = 13u,   /* x * sigmoid(1.702 x), MIL SIGMOID_APPROXIMATION (adapted from Surface-X2) */
};

/* Graph execution ABI (Method 10: EXEC_GRAPH) */
#define X1E_NPU_GRAPH_MAGIC 0x58314752u /* "X1GR" */

enum {
    X1E_NPU_TLOC_EXT_BUF    = 0u, /* pra[ext_idx] + byte_offset */
    X1E_NPU_TLOC_VTCM_ARENA = 1u, /* VTCM tensor arena + byte_offset */
};

enum {
    X1E_NPU_DTYPE_FP16            = 0u,
    X1E_NPU_DTYPE_FP32            = 1u,
    X1E_NPU_DTYPE_INT8            = 2u,
    X1E_NPU_DTYPE_UINT8           = 3u,
    X1E_NPU_DTYPE_HMX_F16_PREPACK = 4u,
    X1E_NPU_DTYPE_INT32           = 5u,
    X1E_NPU_DTYPE_HMX_TILE_NC     = 6u,
};

enum {
    X1E_NPU_GOP_GEMM_F16      = 1u,
    X1E_NPU_GOP_GEMM_W8A8     = 2u,
    X1E_NPU_GOP_CONV2D_F16    = 3u,
    X1E_NPU_GOP_DWCONV3_F16   = 4u,
    X1E_NPU_GOP_BINARY_EW     = 5u,
    X1E_NPU_GOP_UNARY_ACT     = 6u,
    X1E_NPU_GOP_NORM          = 7u,
    X1E_NPU_GOP_SOFTMAX       = 8u,
    X1E_NPU_GOP_POOL          = 9u,
    X1E_NPU_GOP_RESIZE        = 10u,
    X1E_NPU_GOP_CONCAT        = 11u,
    X1E_NPU_GOP_RESHAPE_CPY   = 12u,
    X1E_NPU_GOP_TRANSPOSE     = 13u,
    X1E_NPU_GOP_MATMUL_BATCH  = 14u,
    X1E_NPU_GOP_SLICE         = 15u,
    X1E_NPU_GOP_TILE          = 16u,
    X1E_NPU_GOP_REDUCE        = 17u,
    X1E_NPU_GOP_GATHER        = 18u,
    X1E_NPU_GOP_CMP_SELECT    = 19u,
    X1E_NPU_GOP_PAD           = 20u,
    X1E_NPU_GOP_BGRA8_TO_NCHW_F16 = 21u,
};

enum { X1E_NPU_BIN_ADD = 0u, X1E_NPU_BIN_SUB = 1u, X1E_NPU_BIN_MUL = 2u, X1E_NPU_BIN_DIV = 3u, X1E_NPU_BIN_MIN = 4u, X1E_NPU_BIN_MAX = 5u };
enum { X1E_NPU_NORM_BATCH = 0u, X1E_NPU_NORM_LAYER = 1u, X1E_NPU_NORM_RMS = 2u };
enum { X1E_NPU_POOL_AVG = 0u, X1E_NPU_POOL_MAX = 1u, X1E_NPU_POOL_GLOBAL_AVG = 2u };
enum { X1E_NPU_RED_MAX = 0u, X1E_NPU_RED_SUM = 1u, X1E_NPU_RED_ARGMAX = 2u, X1E_NPU_RED_LOGSUMEXP = 3u, X1E_NPU_RED_MEAN = 4u };
enum { X1E_NPU_CMP_GE = 0u, X1E_NPU_CMP_GT = 1u, X1E_NPU_CMP_LT = 2u, X1E_NPU_CMP_EQ = 3u, X1E_NPU_CMP_SELECT = 4u };
enum { X1E_NPU_PAD_CONST = 0u, X1E_NPU_PAD_REFLECT = 1u, X1E_NPU_PAD_REPLICATE = 2u };

#define X1E_NPU_CPY_FLAG_BPR64_UNPACK 1u /* EXT_BUF (bpr64/compact) -> compact internal */
#define X1E_NPU_CPY_FLAG_BPR64_PACK   2u /* compact internal -> EXT_BUF (bpr64/compact + tail zero) */

#define X1E_NPU_GRAPH_FLAG_PROFILE 0x1u /* hdr->reserved[0] = plan offset of u64 pcycle stamps[n_ops+1] */

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;       /* X1E_NPU_GRAPH_MAGIC */
    uint32_t version;     /* 1 */
    uint32_t n_tensors;
    uint32_t n_ops;
    uint32_t arena_bytes; /* VTCM arena requested bytes */
    uint32_t flags;
    uint32_t reserved[2];
} x1e_npu_graph_hdr_t; /* 32 bytes */

typedef struct __attribute__((packed, aligned(4))) {
    uint16_t loc;         /* X1E_NPU_TLOC_* */
    uint16_t dtype;       /* X1E_NPU_DTYPE_* */
    uint32_t ext_idx;     /* pra index (1..n_in+n_out-1) if EXT_BUF */
    uint32_t byte_offset; /* offset in EXT_BUF or VTCM_ARENA */
    uint32_t byte_size;   /* total byte size */
    uint32_t dims[4];     /* e.g. [N,C,H,W] or [N,H,W,C] or [B,H,M,N] */
} x1e_npu_graph_tensor_t; /* 32 bytes */

typedef struct __attribute__((packed, aligned(4))) {
    uint16_t opcode;      /* X1E_NPU_GOP_* */
    uint16_t flags;       /* op-specific flags (e.g. transB, NHWC, broadcast) */
    uint16_t act;         /* fused X1E_NPU_ACT_* */
    uint16_t n_inputs;    /* 1..4 */
    uint16_t in[4];       /* tensor IDs (0xFFFF = unused) */
    uint16_t out;         /* output tensor ID */
    uint16_t resv;
    uint32_t p[12];       /* op-specific params (strides, pads, eps bits, etc.) */
} x1e_npu_graph_op_t; /* 68 bytes */

/* Standard Qualcomm FastRPC C compatibility API */
typedef uint32_t remote_handle;
typedef uint64_t remote_handle64;

typedef struct {
    void  *pv;
    size_t nLen;
} remote_buf;

typedef struct {
    uint64_t pv;
    int64_t  nLen;
} remote_buf64;

typedef struct {
    int32_t  fd;
    uint32_t offset;
} remote_dma_handle;

typedef union {
    remote_buf        buf;
    remote_handle     h;
    remote_handle64   h64;
    remote_dma_handle dma;
} remote_arg;

struct remote_rpc_control_unsigned_module {
    int domain;
    int enable;
};

typedef struct remote_dsp_capability {
    uint32_t domain;
    uint32_t attribute_ID;
    uint32_t capability;
} fastrpc_capability;

enum {
    X1E_DSP_DOMAIN_SUPPORT        = 0,
    X1E_DSP_UNSIGNED_PD_SUPPORT   = 1,
    X1E_DSP_HVX_SUPPORT_64B       = 2,
    X1E_DSP_HVX_SUPPORT_128B      = 3,
    X1E_DSP_VTCM_PAGE             = 4,
    X1E_DSP_VTCM_COUNT            = 5,
    X1E_DSP_ARCH_VER              = 6,
    X1E_DSP_HMX_SUPPORT_DEPTH     = 7,
    X1E_DSP_HMX_SUPPORT_SPATIAL   = 8,
    X1E_DSP_ASYNC_SUPPORT         = 9,
};

#define FASTRPC_THREAD_PARAMS          1u
#define DSPRPC_CONTROL_UNSIGNED_MODULE 2u
#define FASTRPC_SESSION_CLOSE          7u
#define DSPRPC_GET_DSP_INFO            2u
#define DSPRPC_GET_DOMAIN              4u

int  remote_handle_open(const char *name, remote_handle *ph);
int  remote_handle_invoke(remote_handle h, uint32_t sc, remote_arg *pra);
int  remote_handle_close(remote_handle h);

int  remote_handle64_open(const char *name, remote_handle64 *ph);
int  remote_handle64_invoke(remote_handle64 h, uint32_t sc, remote_arg *pra);
int  remote_handle64_close(remote_handle64 h);

int  remote_session_control(uint32_t req, void *data, uint32_t datalen);
int  remote_handle_control(uint32_t req, void *data, uint32_t datalen);
int  remote_handle64_control(remote_handle64 h, uint32_t req, void *data, uint32_t datalen);

void  rpcmem_init(void);
void  rpcmem_deinit(void);
void *rpcmem_alloc(int heapid, uint32_t flags, int size);
void *rpcmem_alloc2(int heapid, uint32_t flags, size_t size);
void  rpcmem_free(void *po);
int   rpcmem_to_fd(void *po);

#ifdef __cplusplus
}
#endif

#endif /* X1E_NPU_H */
