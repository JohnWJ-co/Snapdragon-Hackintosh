/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * libcdsprpc.c: Clean-room userspace FastRPC & zero-copy Hexagon NPU runtime
 * for Snapdragon X Elite (X1E80100) on bare-metal macOS 27 (X1ECdspNpu).
 */
#include "x1e_npu.h"
#include "npud/x1e_npud_proto.h"
#include "../stage1-kc/native-cdsp/X1ECdspAbi.h"
#include "../stage1-kc/native-display/X1EFastRpcCore.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_RPCMEM_SLOTS   512u
#define MAX_HANDLE_SLOTS   128u
#define MAX_LISTENER_FDS   32u
#define MAX_LISTENER_DIRS  16u
#define LST_IN_WIRE_CAP    16384u
#define LST_OUT_WIRE_CAP   (512u * 1024u)
#define X1E_SHM_TOKEN_MMAP 0x4D4D4150u

struct x1e_npu_session {
    io_connect_t    conn;
    pthread_mutex_t lock;
    int             is_daemon;
    int             daemon_fd;
    int             pd_ready;
    int             unsigned_pd;
    pthread_t       lst_thread;
    pthread_mutex_t lst_lock;
    pthread_cond_t  lst_cond;
    volatile int    lst_running;
    int             lst_started;
    int             lst_ready;
    int             lst_exited;
    int             lst_init_rc;
    uint32_t        lst_handle;
    uint32_t        lst_next2_mid;
    uint64_t        lst_poll_timeouts;
    uint64_t        usr_invoke_timeouts;
};

typedef struct {
    int             used;
    uint32_t        buf_id;
    uint32_t        cpu_token;
    uint64_t        aligned_size;
    uint64_t        dsp_iova;
    void           *cpu_ptr;
    size_t          req_size;
    int             owned;
} rpcmem_slot_t;

typedef struct {
    int                used;
    uint32_t           dsp_handle;
    x1e_npu_session_t *sess;
} mod_handle_slot_t;

typedef struct {
    int    used;
    FILE  *fp;
} lst_fd_t;

typedef struct {
    int    used;
    DIR   *dp;
} lst_dir_t;

typedef struct {
    x1e_npu_session_t *sess;
    lst_fd_t           fds[MAX_LISTENER_FDS];
    lst_dir_t          dirs[MAX_LISTENER_DIRS];
} lst_ctx_t;

static pthread_mutex_t   g_rt_lock = PTHREAD_MUTEX_INITIALIZER;
static x1e_npu_session_t *g_def_sess = NULL;
static int                g_unsigned_pref = 1; // X1E custom/open NPU modules default unsigned PD
static rpcmem_slot_t      g_mem_slots[MAX_RPCMEM_SLOTS];
static mod_handle_slot_t  g_mod_slots[MAX_HANDLE_SLOTS];

static const char *const kShellPaths[] = {
    "/usr/local/lib/dsp/fastrpc_shell_unsigned_3",
    "/private/var/firmware/qcom/x1e80100/LENOVO/83ED/dsp/fastrpc_shell_unsigned_3",
    "/usr/local/lib/dsp/fastrpc_shell_3",
    "/private/var/firmware/qcom/x1e80100/LENOVO/83ED/dsp/fastrpc_shell_3",
};

static const char *const kDspDirs[] = {
    "/usr/local/lib/dsp",
    "/private/var/firmware/qcom/x1e80100/LENOVO/83ED/dsp",
    "/private/var/firmware/qcom/x1e80100/generic",
    "/private/var/firmware/qcom/x1e80100/LENOVO/83ED",
};

static int call_io(io_connect_t conn, uint32_t sel, const void *in, size_t in_sz, void *out, size_t *out_sz)
{
    size_t sz = out_sz ? *out_sz : 0u;
    kern_return_t kr = IOConnectCallStructMethod(conn, sel, in, in_sz, out, out_sz ? &sz : NULL);
    if (out_sz) *out_sz = sz;
    return (kr == KERN_SUCCESS) ? 0 : (int)kr;
}

static uint8_t *read_shell_file(size_t *out_len)
{
    const char *env_path = getenv("X1E_NPU_SHELL");
    for (int idx = -1; idx < (int)(sizeof(kShellPaths) / sizeof(kShellPaths[0])); ++idx) {
        const char *path = (idx < 0) ? env_path : kShellPaths[idx];
        if (!path || !*path) continue;
        struct stat st;
        if (stat(path, &st) != 0 || st.st_size <= 0 || st.st_size > 8 * 1024 * 1024) continue;
        FILE *fp = fopen(path, "rb");
        if (!fp) continue;
        size_t sz = (size_t)st.st_size;
        uint8_t *buf = (uint8_t *)aligned_alloc(4096u, (sz + 4095u) & ~4095u);
        if (!buf) { fclose(fp); continue; }
        size_t got = fread(buf, 1u, sz, fp);
        fclose(fp);
        if (got == sz) {
            *out_len = sz;
            return buf;
        }
        free(buf);
    }
    return NULL;
}

static int resolve_posix_dsp_path(const char *req_path, char *out_path, size_t cap)
{
    if (!req_path || !*req_path) return -1;
    char clean[256];
    snprintf(clean, sizeof(clean), "%s", req_path);
    char *semi = strchr(clean, ';');
    if (semi) *semi = '\0';

    if (strncmp(clean, "/usr/local/lib/dsp/", 19) == 0 ||
        strncmp(clean, "/private/var/firmware/qcom/", 27) == 0) {
        struct stat st;
        if (stat(clean, &st) == 0) {
            snprintf(out_path, cap, "%s", clean);
            return 0;
        }
    }

    const char *base = strrchr(clean, '/');
    base = base ? (base + 1) : clean;
    if (!*base || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) return -1;

    const char *env_dir = getenv("DSP_LIBRARY_PATH");
    if (env_dir && *env_dir) {
        char copy[512];
        snprintf(copy, sizeof(copy), "%s", env_dir);
        char *save = NULL;
        for (char *tok = strtok_r(copy, ":;", &save); tok; tok = strtok_r(NULL, ":;", &save)) {
            if (!*tok) continue;
            snprintf(out_path, cap, "%s/%s", tok, base);
            struct stat st;
            if (stat(out_path, &st) == 0) return 0;
        }
    }

    for (size_t i = 0; i < sizeof(kDspDirs) / sizeof(kDspDirs[0]); ++i) {
        snprintf(out_path, cap, "%s/%s", kDspDirs[i], base);
        struct stat st;
        if (stat(out_path, &st) == 0) return 0;
    }
    return -1;
}

static const char *virtual_soc0(const char *path)
{
    if (!path) return NULL;
    if (strcmp(path, "/sys/devices/soc0/soc_id") == 0) return "555\n";
    if (strcmp(path, "/sys/devices/soc0/family") == 0) return "Snapdragon\n";
    if (strcmp(path, "/sys/devices/soc0/machine") == 0) return "X1E80100\n";
    if (strcmp(path, "/sys/devices/soc0/revision") == 0) return "2.0\n";
    return NULL;
}

static int lst_open_file(void *vctx, const char *path, const char *mode)
{
    lst_ctx_t *c = (lst_ctx_t *)vctx;
    if (!c || !path || !mode || strchr(mode, 'w') || strchr(mode, 'a') || strchr(mode, '+')) return -1;
    char host[512];
    FILE *fp = NULL;
    const char *v = virtual_soc0(path);
    if (v) {
        fp = fmemopen((void *)v, strlen(v), "r");
    } else if (resolve_posix_dsp_path(path, host, sizeof(host)) == 0) {
        fp = fopen(host, "rb");
    }
    if (!fp) return -1;
    for (int i = 1; i < (int)MAX_LISTENER_FDS; ++i) {
        if (!c->fds[i].used) {
            c->fds[i].used = 1;
            c->fds[i].fp = fp;
            return i;
        }
    }
    fclose(fp);
    return -1;
}

static int lst_close_file(void *vctx, int fd)
{
    lst_ctx_t *c = (lst_ctx_t *)vctx;
    if (!c || fd <= 0 || fd >= (int)MAX_LISTENER_FDS || !c->fds[fd].used) return -1;
    fclose(c->fds[fd].fp);
    c->fds[fd].used = 0;
    c->fds[fd].fp = NULL;
    return 0;
}

static int lst_read_file(void *vctx, int fd, uint8_t *dst, uint32_t cap, uint32_t *out_read, int *out_eof)
{
    lst_ctx_t *c = (lst_ctx_t *)vctx;
    if (!c || fd <= 0 || fd >= (int)MAX_LISTENER_FDS || !c->fds[fd].used || !out_read || !out_eof) return -1;
    size_t n = fread(dst, 1u, cap, c->fds[fd].fp);
    *out_read = (uint32_t)n;
    *out_eof = feof(c->fds[fd].fp) ? 1 : 0;
    return ferror(c->fds[fd].fp) ? -1 : 0;
}

static int lst_seek_file(void *vctx, int fd, int32_t off, uint32_t whence)
{
    lst_ctx_t *c = (lst_ctx_t *)vctx;
    if (!c || fd <= 0 || fd >= (int)MAX_LISTENER_FDS || !c->fds[fd].used) return -1;
    int w = (whence == 0u) ? SEEK_SET : ((whence == 1u) ? SEEK_CUR : SEEK_END);
    return fseek(c->fds[fd].fp, (long)off, w);
}

static int lst_tell_file(void *vctx, int fd, int32_t *out_pos)
{
    lst_ctx_t *c = (lst_ctx_t *)vctx;
    if (!c || fd <= 0 || fd >= (int)MAX_LISTENER_FDS || !c->fds[fd].used || !out_pos) return -1;
    long p = ftell(c->fds[fd].fp);
    if (p < 0) return -1;
    *out_pos = (int32_t)p;
    return 0;
}

static int lst_len_file(void *vctx, int fd, uint64_t *out_len)
{
    lst_ctx_t *c = (lst_ctx_t *)vctx;
    if (!c || fd <= 0 || fd >= (int)MAX_LISTENER_FDS || !c->fds[fd].used || !out_len) return -1;
    struct stat st;
    if (fstat(fileno(c->fds[fd].fp), &st) == 0) {
        *out_len = (uint64_t)st.st_size;
        return 0;
    }
    long cur = ftell(c->fds[fd].fp);
    fseek(c->fds[fd].fp, 0, SEEK_END);
    long end = ftell(c->fds[fd].fp);
    fseek(c->fds[fd].fp, cur, SEEK_SET);
    *out_len = (end >= 0) ? (uint64_t)end : 0ULL;
    return 0;
}

static int lst_eof_file(void *vctx, int fd, int *out_eof)
{
    lst_ctx_t *c = (lst_ctx_t *)vctx;
    if (!c || fd <= 0 || fd >= (int)MAX_LISTENER_FDS || !c->fds[fd].used || !out_eof) return -1;
    *out_eof = feof(c->fds[fd].fp) ? 1 : 0;
    return 0;
}

static int lst_stat_path(void *vctx, const char *path, X1EFrpcStat *out_st)
{
    (void)vctx;
    if (!path || !out_st) return -1;
    memset(out_st, 0, sizeof(*out_st));
    const char *v = virtual_soc0(path);
    if (v) {
        out_st->size = strlen(v);
        out_st->mode = 0100444u;
        out_st->ino  = 10u;
        return 0;
    }
    char host[512];
    if (resolve_posix_dsp_path(path, host, sizeof(host)) != 0) return -1;
    struct stat st;
    if (stat(host, &st) != 0) return -1;
    out_st->size = (uint64_t)st.st_size;
    out_st->mode = (uint32_t)st.st_mode;
    out_st->ino  = (uint64_t)st.st_ino;
    return 0;
}

static int npu_debug_enabled(void)
{
    const char *e = getenv("X1E_NPU_DEBUG");
    return (e && *e && strcmp(e, "0") != 0) ? 1 : 0;
}

static void lst_log_call(void *vctx, uint32_t handle, uint32_t method, uint32_t sc,
                         const char *path, uint32_t rc)
{
    (void)vctx;
    if (npu_debug_enabled()) {
        fprintf(stderr, "[x1e-npu-lst] h=%u m=%u sc=0x%x rc=0x%x path=%s\n",
                handle, method, sc, rc, path ? path : "");
    }
}

static int invoke_direct_raw(x1e_npu_session_t *s, uint32_t handle, uint32_t sc,
                             const x1e_npu_arg_t *args, uint32_t timeout_ms);

static void *userpd_listener_main(void *arg)
{
    x1e_npu_session_t *sess = (x1e_npu_session_t *)arg;
    lst_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sess = sess;

    /* Use zero-copy mapped DMA buffers so reverse listener payloads (e.g. skel ELF reads)
     * bypass the kernel's kInlineMaxBytes (120 KB) inline bounce limit. */
    x1e_npu_buf_t in_dma, out_dma;
    memset(&in_dma, 0, sizeof(in_dma));
    memset(&out_dma, 0, sizeof(out_dma));
    uint8_t *in_wire = NULL;
    uint8_t *out_wire = NULL;
    int use_dma = (!sess->is_daemon &&
                   x1e_npu_alloc(sess, LST_IN_WIRE_CAP, 0, &in_dma) == 0 &&
                   x1e_npu_alloc(sess, LST_OUT_WIRE_CAP, 0, &out_dma) == 0);
    if (use_dma) {
        in_wire  = (uint8_t *)in_dma.cpu_ptr;
        out_wire = (uint8_t *)out_dma.cpu_ptr;
    } else {
        if (in_dma.buf_id) x1e_npu_free(sess, &in_dma);
        if (out_dma.buf_id) x1e_npu_free(sess, &out_dma);
        in_wire  = (uint8_t *)malloc(LST_IN_WIRE_CAP);
        out_wire = (uint8_t *)malloc(LST_OUT_WIRE_CAP);
    }
    if (!in_wire || !out_wire) {
        if (use_dma) {
            x1e_npu_free(sess, &in_dma);
            x1e_npu_free(sess, &out_dma);
        } else {
            free(in_wire);
            free(out_wire);
        }
        pthread_mutex_lock(&sess->lst_lock);
        sess->lst_init_rc = -ENOMEM;
        sess->lst_ready   = 1;
        sess->lst_exited  = 1;
        pthread_cond_broadcast(&sess->lst_cond);
        pthread_mutex_unlock(&sess->lst_lock);
        return NULL;
    }

    uint32_t lst_h   = 7u; /* adsp_listener1 */
    uint32_t next2_m = 6u; /* adsp_listener1_next2 */
    int rc = invoke_direct_raw(sess, lst_h, X1E_NPU_SCALARS_MAKE(5u, 0u, 0u), NULL, 5000u);
    if (rc == -ETIMEDOUT) {
        __atomic_fetch_add(&sess->usr_invoke_timeouts, 1ULL, __ATOMIC_RELAXED);
    }
    if (npu_debug_enabled()) {
        fprintf(stderr, "[x1e-npu-lst] adsp_listener1_init2(h=7,m=5) rc=0x%x\n", (unsigned)rc);
    }
    if (rc != 0) {
        lst_h   = X1E_FRPC_HANDLE_LISTENER; /* 3 */
        next2_m = X1E_FRPC_LISTENER_NEXT2;  /* 4 */
        rc = invoke_direct_raw(sess, lst_h,
                               X1E_NPU_SCALARS_MAKE(X1E_FRPC_LISTENER_INIT2, 0u, 0u),
                               NULL, 5000u);
        if (rc == -ETIMEDOUT) {
            __atomic_fetch_add(&sess->usr_invoke_timeouts, 1ULL, __ATOMIC_RELAXED);
        }
        if (npu_debug_enabled()) {
            fprintf(stderr, "[x1e-npu-lst] adsp_listener_init2(h=3,m=3) rc=0x%x\n", (unsigned)rc);
        }
    }

    pthread_mutex_lock(&sess->lst_lock);
    sess->lst_handle    = lst_h;
    sess->lst_next2_mid = next2_m;
    sess->lst_init_rc   = rc;
    sess->lst_ready     = 1;
    pthread_cond_broadcast(&sess->lst_cond);
    pthread_mutex_unlock(&sess->lst_lock);

    if (rc != 0) {
        if (use_dma) {
            x1e_npu_free(sess, &in_dma);
            x1e_npu_free(sess, &out_dma);
        } else {
            free(in_wire);
            free(out_wire);
        }
        pthread_mutex_lock(&sess->lst_lock);
        sess->lst_exited = 1;
        pthread_cond_broadcast(&sess->lst_cond);
        pthread_mutex_unlock(&sess->lst_lock);
        return NULL;
    }

    X1EAppsStdOps ops;
    memset(&ops, 0, sizeof(ops));
    ops.ctx        = &ctx;
    ops.open_file  = lst_open_file;
    ops.close_file = lst_close_file;
    ops.read_file  = lst_read_file;
    ops.seek_file  = lst_seek_file;
    ops.tell_file  = lst_tell_file;
    ops.len_file   = lst_len_file;
    ops.eof_file   = lst_eof_file;
    ops.stat_path  = lst_stat_path;
    ops.log_call   = lst_log_call;

    uint32_t ret_rctx = 0u, ret_res = 0xFFFFFFFFu, ret_out_len = 0u;
    while (sess->lst_running) {
        uint32_t in0[4]  = { ret_rctx, ret_res, ret_out_len, LST_IN_WIRE_CAP };
        uint32_t out0[4] = { 0u, 0u, 0u, 0u };
        x1e_npu_arg_t args[4] = {
            { in0, sizeof(in0), 0u, 0u },
            { out_dma.buf_id ? NULL : out_wire, ret_out_len, (ret_out_len > 0u && out_dma.buf_id) ? out_dma.buf_id : 0u, 0u },
            { out0, sizeof(out0), 0u, 0u },
            { in_dma.buf_id ? NULL : in_wire, LST_IN_WIRE_CAP, in_dma.buf_id, 0u },
        };
        int nrc = invoke_direct_raw(sess, lst_h,
                                    X1E_NPU_SCALARS_MAKE(next2_m, 2u, 2u),
                                    args, 2500u);
        if (nrc == -ETIMEDOUT) {
            /* Kernel increments gMux.invokeTimeout whenever next2 hits its 2500ms idle poll. */
            __atomic_fetch_add(&sess->lst_poll_timeouts, 1ULL, __ATOMIC_RELAXED);
            if (sess->lst_running) continue;
            break;
        }
        if (nrc != 0) {
            if (npu_debug_enabled()) {
                fprintf(stderr, "[x1e-npu-lst] next2 exit rc=0x%x running=%d\n",
                        (unsigned)nrc, sess->lst_running);
            }
            break;
        }
        uint32_t out_len = 0u;
        if (out0[3] <= LST_IN_WIRE_CAP) {
            ret_res = x1e_frpc_dispatch_reverse(&ops, out0[1], out0[2],
                                                in_wire, out0[3],
                                                out_wire, LST_OUT_WIRE_CAP, &out_len);
        } else {
            ret_res = X1E_FRPC_AEE_ENOMEMORY;
        }
        if (npu_debug_enabled()) {
            fprintf(stderr, "[x1e-npu-lst] rev rctx=0x%x h=%u sc=0x%x in=%u -> res=0x%x out=%u\n",
                    out0[0], out0[1], out0[2], out0[3], ret_res, out_len);
        }
        ret_rctx = out0[0];
        ret_out_len = out_len;
    }

    for (int i = 1; i < (int)MAX_LISTENER_FDS; ++i) {
        if (ctx.fds[i].used && ctx.fds[i].fp) fclose(ctx.fds[i].fp);
    }
    if (use_dma) {
        x1e_npu_free(sess, &in_dma);
        x1e_npu_free(sess, &out_dma);
    } else {
        free(in_wire);
        free(out_wire);
    }
    pthread_mutex_lock(&sess->lst_lock);
    sess->lst_exited = 1;
    pthread_cond_broadcast(&sess->lst_cond);
    pthread_mutex_unlock(&sess->lst_lock);
    return NULL;
}

static int npud_write_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int npud_read_all(int fd, void *buf, size_t len)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0u;
    while (got < len) {
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n == 0) return -1;
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        got += (size_t)n;
    }
    return 0;
}

static int npud_connect(void)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int nosig = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", X1E_NPUD_SOCK_PATH);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int npud_call_fd_flags(x1e_npu_session_t *s, uint16_t cmd, uint16_t hdr_flags,
                              const void *req, uint32_t req_len, int send_fd,
                              void *resp, uint32_t resp_cap, uint32_t *out_resp_len)
{
    pthread_mutex_lock(&s->lock);
    x1e_npud_hdr_t h = { X1E_NPUD_MAGIC, cmd, hdr_flags, 0, req_len };
    int err = 0;
    if (send_fd >= 0) {
        uint8_t cbuf[CMSG_SPACE(sizeof(int))];
        memset(cbuf, 0, sizeof(cbuf));
        struct iovec iov = { &h, sizeof(h) };
        struct msghdr msg;
        memset(&msg, 0, sizeof(msg));
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = cbuf;
        msg.msg_controllen = sizeof(cbuf);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &send_fd, sizeof(int));
        ssize_t n = sendmsg(s->daemon_fd, &msg, 0);
        while (n < 0 && errno == EINTR) n = sendmsg(s->daemon_fd, &msg, 0);
        if (n != (ssize_t)sizeof(h)) err = -EIO;
    } else {
        if (npud_write_all(s->daemon_fd, &h, sizeof(h)) != 0) err = -EIO;
    }
    if (!err && req_len > 0u && req) {
        if (npud_write_all(s->daemon_fd, req, req_len) != 0) err = -EIO;
    }

    x1e_npud_hdr_t rh;
    memset(&rh, 0, sizeof(rh));
    if (!err && npud_read_all(s->daemon_fd, &rh, sizeof(rh)) != 0) err = -EIO;
    if (!err && rh.magic != X1E_NPUD_MAGIC) err = -EPROTO;
    if (!err && rh.payload_len > 0u) {
        uint32_t read_len = (rh.payload_len <= resp_cap && resp) ? rh.payload_len : 0u;
        if (read_len > 0u) {
            if (npud_read_all(s->daemon_fd, resp, read_len) != 0) err = -EIO;
        }
        if (!err && rh.payload_len > read_len) {
            uint8_t drain[256];
            uint32_t rem = rh.payload_len - read_len;
            while (rem > 0u) {
                uint32_t chunk = (rem > sizeof(drain)) ? (uint32_t)sizeof(drain) : rem;
                if (npud_read_all(s->daemon_fd, drain, chunk) != 0) { err = -EIO; break; }
                rem -= chunk;
            }
        }
        if (out_resp_len) *out_resp_len = read_len;
    } else if (out_resp_len) {
        *out_resp_len = 0u;
    }
    pthread_mutex_unlock(&s->lock);
    if (err) return err;
    return rh.status;
}

static int npud_call_fd(x1e_npu_session_t *s, uint16_t cmd,
                        const void *req, uint32_t req_len, int send_fd,
                        void *resp, uint32_t resp_cap, uint32_t *out_resp_len)
{
    return npud_call_fd_flags(s, cmd, 0u, req, req_len, send_fd, resp, resp_cap, out_resp_len);
}

int x1e_npu_open(x1e_npu_session_t **out_sess, int unsigned_pd)
{
    if (!out_sess) return -EINVAL;
    *out_sess = NULL;

    const char *denv = getenv("X1E_NPU_DAEMON");
    int try_daemon = (!denv || strcmp(denv, "0") != 0) ? 1 : 0;
    int force_daemon = (denv && strcmp(denv, "1") == 0) ? 1 : 0;
    if (try_daemon) {
        int dfd = npud_connect();
        if (dfd >= 0) {
            x1e_npu_session_t *s = (x1e_npu_session_t *)calloc(1u, sizeof(*s));
            if (!s) { close(dfd); return -ENOMEM; }
            s->is_daemon = 1;
            s->daemon_fd = dfd;
            s->unsigned_pd = unsigned_pd ? 1 : 0;
            s->pd_ready = 1;
            pthread_mutex_init(&s->lock, NULL);
            pthread_mutex_init(&s->lst_lock, NULL);
            pthread_cond_init(&s->lst_cond, NULL);
            x1e_npud_hello_resp_t hr;
            memset(&hr, 0, sizeof(hr));
            uint32_t hlen = 0u;
            if (npud_call_fd(s, X1E_NPUD_CMD_HELLO, NULL, 0u, -1, &hr, sizeof(hr), &hlen) == 0 &&
                hlen >= sizeof(hr)) {
                *out_sess = s;
                return 0;
            }
            x1e_npu_close(s);
        }
        if (force_daemon) return -ECONNREFUSED;
    }

    CFMutableDictionaryRef match = IOServiceMatching(X1E_CDSP_SERVICE_NAME);
    if (!match) return -ENODEV;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!svc) return -ENODEV;

    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0u, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || !conn) return -EIO;

    x1e_npu_session_t *s = (x1e_npu_session_t *)calloc(1u, sizeof(*s));
    if (!s) { IOServiceClose(conn); return -ENOMEM; }
    s->conn = conn;
    s->unsigned_pd = unsigned_pd ? 1 : 0;
    pthread_mutex_init(&s->lock, NULL);
    pthread_mutex_init(&s->lst_lock, NULL);
    pthread_cond_init(&s->lst_cond, NULL);

    x1e_npu_info_t info;
    if (x1e_npu_get_info(s, &info) != 0 || !info.cdsp_ready || !info.glink_up) {
        x1e_npu_close(s);
        return -EAGAIN;
    }

    size_t shell_len = 0;
    uint8_t *shell = read_shell_file(&shell_len);
    if (!shell) {
        x1e_npu_close(s);
        return -ENOENT;
    }

    struct X1ECdspCreateArgs carg;
    memset(&carg, 0, sizeof(carg));
    carg.shellUserVa  = (uint64_t)(uintptr_t)shell;
    carg.shellLen     = (uint32_t)shell_len;
    carg.attrs        = unsigned_pd ? X1E_CDSP_ATTR_UNSIGNED_MODULE : 0u;
    carg.initMemBytes = 8u * 1024u * 1024u;
    snprintf(carg.comm, sizeof(carg.comm), "x1e-npu-%d", (int)getpid());

    size_t out_sz = sizeof(carg);
    int rc = call_io(s->conn, X1ECdspMethodInitCreate, &carg, sizeof(carg), &carg, &out_sz);
    free(shell);
    if (rc != 0 || carg.dspRet != 0) {
        int ret = carg.dspRet ? carg.dspRet : -EIO;
        x1e_npu_close(s);
        return ret;
    }

    s->pd_ready = 1;
    s->lst_running = 1;
    if (pthread_create(&s->lst_thread, NULL, userpd_listener_main, s) == 0) {
        s->lst_started = 1;
        struct timeval tv;
        gettimeofday(&tv, NULL);
        struct timespec ts;
        ts.tv_sec  = tv.tv_sec + 5;
        ts.tv_nsec = tv.tv_usec * 1000;
        pthread_mutex_lock(&s->lst_lock);
        while (!s->lst_ready) {
            if (pthread_cond_timedwait(&s->lst_cond, &s->lst_lock, &ts) == ETIMEDOUT)
                break;
        }
        pthread_mutex_unlock(&s->lst_lock);
    } else {
        s->lst_running = 0;
    }

    *out_sess = s;
    return 0;
}

void x1e_npu_close(x1e_npu_session_t *s)
{
    if (!s) return;
    if (s->is_daemon) {
        if (s->daemon_fd >= 0) {
            close(s->daemon_fd);
            s->daemon_fd = -1;
        }
        pthread_cond_destroy(&s->lst_cond);
        pthread_mutex_destroy(&s->lst_lock);
        pthread_mutex_destroy(&s->lock);
        free(s);
        return;
    }
    int started = s->lst_started;
    if (started) {
        s->lst_running = 0;
    }
    if (s->conn) {
        IOServiceClose(s->conn);
        s->conn = MACH_PORT_NULL;
    }
    if (started) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        struct timespec ts;
        ts.tv_sec  = tv.tv_sec + 3;
        ts.tv_nsec = tv.tv_usec * 1000;
        pthread_mutex_lock(&s->lst_lock);
        while (!s->lst_exited) {
            if (pthread_cond_timedwait(&s->lst_cond, &s->lst_lock, &ts) == ETIMEDOUT)
                break;
        }
        int exited = s->lst_exited;
        pthread_mutex_unlock(&s->lst_lock);
        if (exited) {
            pthread_join(s->lst_thread, NULL);
        } else {
            pthread_detach(s->lst_thread);
        }
        s->lst_started = 0;
    }
    pthread_cond_destroy(&s->lst_cond);
    pthread_mutex_destroy(&s->lst_lock);
    pthread_mutex_destroy(&s->lock);
    free(s);
}

int x1e_npu_get_info(x1e_npu_session_t *s, x1e_npu_info_t *out_info)
{
    if (!s || !out_info) return -EINVAL;
    if (s->is_daemon) {
        uint32_t rlen = 0u;
        return npud_call_fd(s, X1E_NPUD_CMD_GET_INFO, NULL, 0u, -1, out_info, sizeof(*out_info), &rlen);
    }
    struct X1ECdspInfo ki;
    memset(&ki, 0, sizeof(ki));
    size_t out_sz = sizeof(ki);
    int rc = call_io(s->conn, X1ECdspMethodGetInfo, NULL, 0u, &ki, &out_sz);
    if (rc != 0) return -EIO;
    out_info->abi_version  = ki.abiVersion;
    out_info->cdsp_ready   = ki.cdspReady;
    out_info->glink_up     = ki.glinkUp;
    out_info->cb_reg       = ki.cbReg;
    out_info->smmu_bank    = ki.smmuBank;
    out_info->sid          = ki.sid;
    out_info->pd_mode      = ki.pdMode;
    out_info->client_id    = ki.clientId;
    out_info->invoke_count = ki.invokeCount;
    out_info->mapped_bytes = ki.mappedBytes;
    return 0;
}

int x1e_npu_alloc_flags(x1e_npu_session_t *s, size_t bytes, uint32_t mem_flags, x1e_npu_buf_t *out_buf)
{
    if (!s || !bytes || !out_buf) return -EINVAL;
    memset(out_buf, 0, sizeof(*out_buf));

    const uint32_t mflags = mem_flags & (X1E_NPU_MEM_STATIC_RO | X1E_NPU_MEM_DSP_ONLY);
    const int skip_memset = ((mflags & X1E_NPU_MEM_DSP_ONLY) != 0u);
    const size_t aligned = (bytes + 4095u) & ~4095u;
    if (s->is_daemon) {
        char tmpl[] = "/tmp/x1e-npu-shm.XXXXXX";
        int fd = mkstemp(tmpl);
        if (fd < 0) return -errno;
        unlink(tmpl);
        if (ftruncate(fd, (off_t)aligned) != 0) {
            close(fd);
            return -ENOMEM;
        }
        void *ptr = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr == MAP_FAILED) {
            close(fd);
            return -ENOMEM;
        }
        if (!skip_memset) memset(ptr, 0, aligned);

        x1e_npud_alloc_req_t req = { (uint64_t)bytes, (uint64_t)aligned };
        x1e_npud_alloc_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        uint32_t rlen = 0u;
        int rc = npud_call_fd_flags(s, X1E_NPUD_CMD_ALLOC_SHM, (uint16_t)mflags,
                                    &req, sizeof(req), fd, &resp, sizeof(resp), &rlen);
        close(fd);
        if (rc != 0 || rlen < sizeof(resp) || !resp.buf_id) {
            munmap(ptr, aligned);
            return rc ? rc : -EIO;
        }
        out_buf->buf_id       = resp.buf_id;
        out_buf->cpu_token    = X1E_SHM_TOKEN_MMAP;
        out_buf->size         = (uint64_t)bytes;
        out_buf->aligned_size = resp.aligned_size;
        out_buf->dsp_iova     = resp.dsp_iova;
        out_buf->cpu_ptr      = ptr;
        out_buf->owned        = 1;
        return 0;
    }

    void *ptr = aligned_alloc(4096u, aligned);
    if (!ptr) return -ENOMEM;
    if (!skip_memset) memset(ptr, 0, aligned);

    struct X1ECdspBufImportIn in = { (uint64_t)(uintptr_t)ptr, (uint64_t)aligned, mflags, 0u };
    struct X1ECdspBufImportOut out;
    memset(&out, 0, sizeof(out));
    size_t out_sz = sizeof(out);
    if (call_io(s->conn, X1ECdspMethodBufImport, &in, sizeof(in), &out, &out_sz) != 0) {
        free(ptr);
        return -ENOMEM;
    }

    out_buf->buf_id       = out.bufId;
    out_buf->cpu_token    = 0u;
    out_buf->size         = (uint64_t)bytes;
    out_buf->aligned_size = out.alignedSize;
    out_buf->dsp_iova     = out.dspIova;
    out_buf->cpu_ptr      = ptr;
    out_buf->owned        = 1;
    return 0;
}

int x1e_npu_alloc(x1e_npu_session_t *s, size_t bytes, int contig, x1e_npu_buf_t *out_buf)
{
    (void)contig;
    return x1e_npu_alloc_flags(s, bytes, 0u, out_buf);
}

int x1e_npu_import_flags(x1e_npu_session_t *s, void *user_ptr, size_t bytes, uint32_t mem_flags, x1e_npu_buf_t *out_buf)
{
    if (!s || !user_ptr || (((uintptr_t)user_ptr) & 4095u) || !bytes || !out_buf) return -EINVAL;
    memset(out_buf, 0, sizeof(*out_buf));

    const uint32_t mflags = mem_flags & (X1E_NPU_MEM_STATIC_RO | X1E_NPU_MEM_DSP_ONLY);
    struct X1ECdspBufImportIn in = { (uint64_t)(uintptr_t)user_ptr, (uint64_t)bytes, mflags, 0u };
    struct X1ECdspBufImportOut out;
    memset(&out, 0, sizeof(out));
    size_t out_sz = sizeof(out);
    if (call_io(s->conn, X1ECdspMethodBufImport, &in, sizeof(in), &out, &out_sz) != 0)
        return -ENOMEM;

    out_buf->buf_id       = out.bufId;
    out_buf->size         = (uint64_t)bytes;
    out_buf->aligned_size = out.alignedSize;
    out_buf->dsp_iova     = out.dspIova;
    out_buf->cpu_ptr      = user_ptr;
    out_buf->owned        = 0;
    return 0;
}

int x1e_npu_import(x1e_npu_session_t *s, void *user_ptr, size_t bytes, x1e_npu_buf_t *out_buf)
{
    return x1e_npu_import_flags(s, user_ptr, bytes, 0u, out_buf);
}

int x1e_npu_import_iosurface(x1e_npu_session_t *s, uint32_t surface_id, size_t bytes, x1e_npu_buf_t *out_buf)
{
    if (!s || !surface_id || !out_buf) return -EINVAL;
    memset(out_buf, 0, sizeof(*out_buf));

    if (s->is_daemon) {
        x1e_npud_import_iosurf_req_t req = { surface_id, 0u, (uint64_t)bytes };
        x1e_npud_alloc_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        uint32_t rlen = 0u;
        int rc = npud_call_fd(s, X1E_NPUD_CMD_IMPORT_IOSURF, &req, sizeof(req), -1, &resp, sizeof(resp), &rlen);
        if (rc != 0 || rlen < sizeof(resp) || !resp.buf_id)
            return rc ? rc : -EIO;
        out_buf->buf_id       = resp.buf_id;
        out_buf->cpu_token    = 0u;
        out_buf->size         = (uint64_t)bytes;
        out_buf->aligned_size = resp.aligned_size;
        out_buf->dsp_iova     = resp.dsp_iova;
        out_buf->cpu_ptr      = NULL;
        out_buf->owned        = 0;
        return 0;
    }

    struct X1ECdspBufImportIn in = { (uint64_t)surface_id, (uint64_t)bytes, X1E_CDSP_IMPORT_IOSURFACE, 0u };
    struct X1ECdspBufImportOut out;
    memset(&out, 0, sizeof(out));
    size_t out_sz = sizeof(out);
    if (call_io(s->conn, X1ECdspMethodBufImport, &in, sizeof(in), &out, &out_sz) != 0)
        return -ENOMEM;

    out_buf->buf_id       = out.bufId;
    out_buf->cpu_token    = 0u;
    out_buf->size         = (uint64_t)bytes;
    out_buf->aligned_size = out.alignedSize;
    out_buf->dsp_iova     = out.dspIova;
    out_buf->cpu_ptr      = NULL;
    out_buf->owned        = 0;
    return 0;
}

int x1e_npu_surface_rw(x1e_npu_session_t *s, uint32_t surface_id, int is_write,
                        uint64_t offset, uint64_t len, void *user_ptr,
                        uint64_t *out_done, uint64_t *out_cap)
{
    if (out_done) *out_done = 0ULL;
    if (out_cap) *out_cap = 0ULL;
    if (!s || !surface_id || (len > 0ULL && !user_ptr)) return -EINVAL;

    if (s->is_daemon) {
        const uint64_t kMaxChunk = 8ULL * 1024ULL * 1024ULL;
        uint64_t total_done = 0ULL;
        uint64_t cap = 0ULL;
        uint8_t *p = (uint8_t *)user_ptr;
        do {
            uint64_t chunk = (len - total_done > kMaxChunk) ? kMaxChunk : (len - total_done);
            if (is_write) {
                size_t pkt_sz = sizeof(x1e_npud_surface_rw_req_t) + (size_t)chunk;
                uint8_t *pkt = (uint8_t *)malloc(pkt_sz);
                if (!pkt) return -ENOMEM;
                x1e_npud_surface_rw_req_t *req = (x1e_npud_surface_rw_req_t *)pkt;
                req->surface_id = surface_id;
                req->is_write   = 1u;
                req->offset     = offset + total_done;
                req->len        = chunk;
                if (chunk > 0ULL) memcpy(pkt + sizeof(*req), p + total_done, (size_t)chunk);
                x1e_npud_surface_rw_resp_t resp;
                memset(&resp, 0, sizeof(resp));
                uint32_t rlen = 0u;
                int rc = npud_call_fd(s, X1E_NPUD_CMD_SURFACE_RW, pkt, (uint32_t)pkt_sz, -1,
                                      &resp, sizeof(resp), &rlen);
                free(pkt);
                if (rc != 0) return rc;
                if (rlen < sizeof(resp)) return -EIO;
                cap = resp.surface_cap;
                total_done += resp.bytes_done;
                if (resp.bytes_done < chunk) break;
            } else {
                x1e_npud_surface_rw_req_t req = { surface_id, 0u, offset + total_done, chunk };
                size_t rcap = sizeof(x1e_npud_surface_rw_resp_t) + (size_t)chunk;
                uint8_t *rbuf = (uint8_t *)malloc(rcap);
                if (!rbuf) return -ENOMEM;
                uint32_t rlen = 0u;
                int rc = npud_call_fd(s, X1E_NPUD_CMD_SURFACE_RW, &req, sizeof(req), -1,
                                      rbuf, (uint32_t)rcap, &rlen);
                if (rc != 0) { free(rbuf); return rc; }
                if (rlen < sizeof(x1e_npud_surface_rw_resp_t)) { free(rbuf); return -EIO; }
                const x1e_npud_surface_rw_resp_t *resp = (const x1e_npud_surface_rw_resp_t *)rbuf;
                cap = resp->surface_cap;
                uint64_t got = resp->bytes_done;
                if (got > chunk) got = chunk;
                if (got > 0ULL && rlen >= sizeof(*resp) + got) {
                    memcpy(p + total_done, rbuf + sizeof(*resp), (size_t)got);
                }
                free(rbuf);
                total_done += got;
                if (got < chunk) break;
            }
        } while (total_done < len);
        if (out_done) *out_done = total_done;
        if (out_cap) *out_cap = cap;
        return 0;
    }

    uint8_t dummy = 0u;
    struct X1ECdspSurfaceRWIn in = {
        surface_id, is_write ? 1u : 0u, offset, len,
        (uint64_t)(uintptr_t)(len > 0ULL ? user_ptr : &dummy)
    };
    struct X1ECdspSurfaceRWOut out = { 0ULL, 0ULL };
    size_t out_sz = sizeof(out);
    int kr = call_io(s->conn, X1ECdspMethodSurfaceRW, &in, sizeof(in), &out, &out_sz);
    if (kr == (int)kIOReturnUnsupported || kr == (int)kIOReturnNotPrivileged || kr == (int)kIOReturnBadArgument)
        return -ENOTSUP;
    if (kr != 0) return -EIO;
    if (out_done) *out_done = out.bytesDone;
    if (out_cap) *out_cap = out.surfaceCap;
    return 0;
}

void x1e_npu_free(x1e_npu_session_t *s, x1e_npu_buf_t *buf)
{
    if (!s || !buf || !buf->buf_id) return;
    if (s->is_daemon) {
        x1e_npud_free_req_t req = { buf->buf_id, 0u };
        (void)npud_call_fd(s, X1E_NPUD_CMD_FREE_SHM, &req, sizeof(req), -1, NULL, 0u, NULL);
        if (buf->owned && buf->cpu_ptr) {
            if (buf->cpu_token == X1E_SHM_TOKEN_MMAP) munmap(buf->cpu_ptr, (size_t)buf->aligned_size);
            else free(buf->cpu_ptr);
        }
        memset(buf, 0, sizeof(*buf));
        return;
    }
    struct X1ECdspBufFreeIn in = { buf->buf_id, 0u };
    call_io(s->conn, X1ECdspMethodBufFree, &in, sizeof(in), NULL, NULL);
    if (buf->owned && buf->cpu_ptr) {
        free(buf->cpu_ptr);
    }
    memset(buf, 0, sizeof(*buf));
}

int x1e_npu_invoke(x1e_npu_session_t *s, uint32_t handle, uint32_t sc, const x1e_npu_arg_t *args, uint32_t timeout_ms)
{
    if (!s || !s->pd_ready) return -ENOTCONN;
    if (s->is_daemon) {
        uint32_t n_in  = (sc >> 16) & 0xFFu;
        uint32_t n_out = (sc >> 8) & 0xFFu;
        uint32_t total = n_in + n_out + ((sc >> 4) & 0xFu) + (sc & 0xFu);
        if (total > X1E_CDSP_MAX_INVOKE_ARGS) return -EINVAL;

        size_t in_bytes = 0u, out_bytes = 0u;
        for (uint32_t i = 0u; i < total; ++i) {
            if (args[i].buf_id == 0u && args[i].len > 0u) {
                if (i < n_in) in_bytes += args[i].len;
                else if (i < n_in + n_out) out_bytes += args[i].len;
            }
        }
        size_t pkt_sz = sizeof(x1e_npud_invoke_req_t) + (size_t)total * sizeof(x1e_npud_arg_desc_t) + in_bytes;
        uint8_t stack_pkt[4096];
        uint8_t *pkt = (pkt_sz <= sizeof(stack_pkt)) ? stack_pkt : (uint8_t *)malloc(pkt_sz);
        if (!pkt) return -ENOMEM;

        x1e_npud_invoke_req_t *req = (x1e_npud_invoke_req_t *)pkt;
        req->handle = handle;
        req->sc = sc;
        req->timeout_ms = timeout_ms;
        req->n_args = total;
        x1e_npud_arg_desc_t *descs = (x1e_npud_arg_desc_t *)(pkt + sizeof(*req));
        size_t cursor = sizeof(*req) + (size_t)total * sizeof(x1e_npud_arg_desc_t);

        for (uint32_t i = 0u; i < total; ++i) {
            memset(&descs[i], 0, sizeof(descs[i]));
            descs[i].buf_id = args[i].buf_id;
            descs[i].offset = args[i].offset;
            descs[i].len    = args[i].len;
            if (args[i].buf_id == 0u && args[i].len > 0u) {
                if (i < n_in && args[i].ptr) {
                    descs[i].is_inline_in = 1u;
                    memcpy(pkt + cursor, args[i].ptr, args[i].len);
                    cursor += args[i].len;
                } else if (i >= n_in && i < n_in + n_out && args[i].ptr) {
                    descs[i].is_inline_out = 1u;
                }
            }
        }

        size_t resp_cap = sizeof(x1e_npud_invoke_resp_t) + out_bytes;
        uint8_t stack_resp[4096];
        uint8_t *resp_buf = (resp_cap <= sizeof(stack_resp)) ? stack_resp : (uint8_t *)malloc(resp_cap);
        if (!resp_buf) { if (pkt != stack_pkt) free(pkt); return -ENOMEM; }
        uint32_t rlen = 0u;
        int rc = npud_call_fd(s, X1E_NPUD_CMD_INVOKE, pkt, (uint32_t)pkt_sz, -1, resp_buf, (uint32_t)resp_cap, &rlen);
        if (pkt != stack_pkt) free(pkt);
        if (rc != 0 || rlen < sizeof(x1e_npud_invoke_resp_t)) {
            if (resp_buf != stack_resp) free(resp_buf);
            return rc ? rc : -EIO;
        }
        const x1e_npud_invoke_resp_t *ir = (const x1e_npud_invoke_resp_t *)resp_buf;
        size_t ooff = sizeof(*ir);
        for (uint32_t i = n_in; i < n_in + n_out && i < total; ++i) {
            if (args[i].buf_id == 0u && args[i].len > 0u && args[i].ptr && ooff + args[i].len <= rlen) {
                memcpy(args[i].ptr, resp_buf + ooff, args[i].len);
                ooff += args[i].len;
            }
        }
        int dsp_ret = ir->dsp_ret;
        if (resp_buf != stack_resp) free(resp_buf);
        return dsp_ret;
    }

    int rc = invoke_direct_raw(s, handle, sc, args, timeout_ms);
    if (rc == -ETIMEDOUT) {
        __atomic_fetch_add(&s->usr_invoke_timeouts, 1ULL, __ATOMIC_RELAXED);
    }
    return rc;
}

int x1e_npu_batch_exec(x1e_npu_session_t *s, uint32_t handle, uint32_t sc,
                       const x1e_npu_arg_t *args,
                       const x1e_npu_batch_surf_t *surfs, uint32_t n_surfs,
                       uint32_t timeout_ms, int *out_dsp_ret)
{
    if (out_dsp_ret) *out_dsp_ret = -1;
    if (!s || !s->pd_ready) return -ENOTCONN;

    uint32_t n_in  = (sc >> 16) & 0xFFu;
    uint32_t n_out = (sc >> 8) & 0xFFu;
    uint32_t total = n_in + n_out + ((sc >> 4) & 0xFu) + (sc & 0xFu);
    if (total > X1E_CDSP_MAX_INVOKE_ARGS || n_surfs > X1E_CDSP_MAX_INVOKE_ARGS) return -EINVAL;
    if (total > 0u && !args) return -EINVAL;
    if (n_surfs > 0u && !surfs) return -EINVAL;

    uint8_t is_surf_arg[X1E_CDSP_MAX_INVOKE_ARGS];
    memset(is_surf_arg, 0, sizeof(is_surf_arg));
    for (uint32_t k = 0u; k < n_surfs; ++k) {
        uint32_t idx = surfs[k].arg_idx;
        if (surfs[k].surface_id == 0u || idx >= total || is_surf_arg[idx]) return -EINVAL;
        is_surf_arg[idx] = 1u;
    }

    if (s->is_daemon) {
        size_t in_bytes = 0u, out_bytes = 0u;
        for (uint32_t i = 0u; i < total; ++i) {
            if (!is_surf_arg[i] && args[i].buf_id == 0u && args[i].len > 0u) {
                if (i < n_in) in_bytes += args[i].len;
                else if (i < n_in + n_out) out_bytes += args[i].len;
            }
        }
        size_t hdr_sz = sizeof(x1e_npud_batch_exec_req_t) +
                        (size_t)n_surfs * sizeof(x1e_npud_batch_surf_t) +
                        (size_t)total * sizeof(x1e_npud_arg_desc_t);
        size_t pkt_sz = hdr_sz + in_bytes;
        uint8_t stack_pkt[4096];
        uint8_t *pkt = (pkt_sz <= sizeof(stack_pkt)) ? stack_pkt : (uint8_t *)malloc(pkt_sz);
        if (!pkt) return -ENOMEM;

        x1e_npud_batch_exec_req_t *req = (x1e_npud_batch_exec_req_t *)pkt;
        req->handle = handle;
        req->sc = sc;
        req->timeout_ms = timeout_ms;
        req->n_args = total;
        req->n_surfs = n_surfs;
        req->reserved = 0u;

        x1e_npud_batch_surf_t *sdescs = (x1e_npud_batch_surf_t *)(pkt + sizeof(*req));
        for (uint32_t k = 0u; k < n_surfs; ++k) {
            sdescs[k].surface_id = surfs[k].surface_id;
            sdescs[k].arg_idx = surfs[k].arg_idx;
            sdescs[k].size = (uint64_t)surfs[k].size;
            sdescs[k].reject_if_ge = surfs[k].reject_if_ge;
        }

        x1e_npud_arg_desc_t *descs = (x1e_npud_arg_desc_t *)(pkt + sizeof(*req) +
                                     (size_t)n_surfs * sizeof(x1e_npud_batch_surf_t));
        size_t cursor = hdr_sz;
        for (uint32_t i = 0u; i < total; ++i) {
            memset(&descs[i], 0, sizeof(descs[i]));
            if (is_surf_arg[i]) continue;
            descs[i].buf_id = args[i].buf_id;
            descs[i].offset = args[i].offset;
            descs[i].len    = args[i].len;
            if (args[i].buf_id == 0u && args[i].len > 0u) {
                if (i < n_in && args[i].ptr) {
                    descs[i].is_inline_in = 1u;
                    memcpy(pkt + cursor, args[i].ptr, args[i].len);
                    cursor += args[i].len;
                } else if (i >= n_in && i < n_in + n_out && args[i].ptr) {
                    descs[i].is_inline_out = 1u;
                }
            }
        }

        size_t resp_cap = sizeof(x1e_npud_invoke_resp_t) + out_bytes;
        uint8_t stack_resp[4096];
        uint8_t *resp_buf = (resp_cap <= sizeof(stack_resp)) ? stack_resp : (uint8_t *)malloc(resp_cap);
        if (!resp_buf) { if (pkt != stack_pkt) free(pkt); return -ENOMEM; }
        uint32_t rlen = 0u;
        int rc = npud_call_fd(s, X1E_NPUD_CMD_BATCH_EXEC, pkt, (uint32_t)pkt_sz, -1,
                              resp_buf, (uint32_t)resp_cap, &rlen);
        if (pkt != stack_pkt) free(pkt);
        if (rc != 0) {
            if (resp_buf != stack_resp) free(resp_buf);
            return rc;
        }
        if (rlen < sizeof(x1e_npud_invoke_resp_t)) {
            if (resp_buf != stack_resp) free(resp_buf);
            return -EIO;
        }
        const x1e_npud_invoke_resp_t *ir = (const x1e_npud_invoke_resp_t *)resp_buf;
        size_t ooff = sizeof(*ir);
        for (uint32_t i = n_in; i < n_in + n_out && i < total; ++i) {
            if (!is_surf_arg[i] && args[i].buf_id == 0u && args[i].len > 0u &&
                args[i].ptr && ooff + args[i].len <= rlen) {
                memcpy(args[i].ptr, resp_buf + ooff, args[i].len);
                ooff += args[i].len;
            }
        }
        if (out_dsp_ret) *out_dsp_ret = ir->dsp_ret;
        if (resp_buf != stack_resp) free(resp_buf);
        return 0;
    }

    x1e_npu_buf_t imp[X1E_CDSP_MAX_INVOKE_ARGS];
    memset(imp, 0, sizeof(imp));
    x1e_npu_arg_t kargs[X1E_CDSP_MAX_INVOKE_ARGS];
    if (total > 0u) memcpy(kargs, args, (size_t)total * sizeof(x1e_npu_arg_t));

    for (uint32_t k = 0u; k < n_surfs; ++k) {
        if (x1e_npu_import_iosurface(s, surfs[k].surface_id, surfs[k].size, &imp[k]) != 0 ||
            imp[k].buf_id == 0u ||
            (surfs[k].reject_if_ge != 0ULL && imp[k].aligned_size >= surfs[k].reject_if_ge)) {
            for (uint32_t m = k + 1u; m > 0u; --m) {
                if (imp[m - 1u].buf_id != 0u) x1e_npu_free(s, &imp[m - 1u]);
            }
            return -EAGAIN;
        }
        uint32_t idx = surfs[k].arg_idx;
        kargs[idx].ptr = NULL;
        kargs[idx].len = (size_t)imp[k].aligned_size;
        kargs[idx].buf_id = imp[k].buf_id;
        kargs[idx].offset = 0u;
    }

    int dsp_ret = x1e_npu_invoke(s, handle, sc, kargs, timeout_ms);
    for (uint32_t m = n_surfs; m > 0u; --m) {
        if (imp[m - 1u].buf_id != 0u) x1e_npu_free(s, &imp[m - 1u]);
    }
    if (out_dsp_ret) *out_dsp_ret = dsp_ret;
    return 0;
}

static int invoke_direct_raw(x1e_npu_session_t *s, uint32_t handle, uint32_t sc,
                             const x1e_npu_arg_t *args, uint32_t timeout_ms)
{
    struct X1ECdspInvokeIn in;
    memset(&in, 0, sizeof(in));
    in.handle    = handle;
    in.sc        = sc;
    in.timeoutMs = timeout_ms;

    uint32_t total = ((sc >> 16) & 0xFFu) + ((sc >> 8) & 0xFFu) + ((sc >> 4) & 0xFu) + (sc & 0xFu);
    if (total > X1E_CDSP_MAX_INVOKE_ARGS) return -EINVAL;
    for (uint32_t i = 0; i < total; ++i) {
        in.args[i].bufId  = args[i].buf_id;
        in.args[i].length = args[i].len;
        in.args[i].ptr    = args[i].buf_id ? (uint64_t)args[i].offset : (uint64_t)(uintptr_t)args[i].ptr;
    }

    struct X1ECdspInvokeOut out = { -1, 0u };
    size_t out_sz = sizeof(out);
    int rc = call_io(s->conn, X1ECdspMethodInvoke, &in, sizeof(in), &out, &out_sz);
    if (rc == (int)kIOReturnTimeout) return -ETIMEDOUT;
    if (rc != 0) return -EIO;
    return out.dspRet;
}

int x1e_npu_get_timeout_stats(x1e_npu_session_t *s, uint64_t *listener_to, uint64_t *invoke_to)
{
    if (!s) return -EINVAL;
    if (s->is_daemon) return -ENOTSUP;
    if (listener_to) *listener_to = __atomic_load_n(&s->lst_poll_timeouts, __ATOMIC_ACQUIRE);
    if (invoke_to) *invoke_to = __atomic_load_n(&s->usr_invoke_timeouts, __ATOMIC_ACQUIRE);
    return 0;
}

int x1e_npu_perf_vote(x1e_npu_session_t *s, int enable, uint32_t nsp_level)
{
    if (!s) return -EINVAL;
    if (s->is_daemon) {
        x1e_npud_perf_req_t req = { enable ? 1 : 0, nsp_level };
        return npud_call_fd(s, X1E_NPUD_CMD_PERF_VOTE, &req, sizeof(req), -1, NULL, 0u, NULL);
    }
    struct X1ECdspPerfVoteIn in = { enable ? 1u : 0u, nsp_level };
    return call_io(s->conn, X1ECdspMethodPerfVote, &in, sizeof(in), NULL, NULL);
}

int x1e_npu_module_open(x1e_npu_session_t *s, const char *uri, uint32_t *out_handle, char *err_buf, size_t err_cap)
{
    if (!s || !uri || !out_handle) return -EINVAL;
    *out_handle = 0u;
    if (s->is_daemon) {
        uint32_t ulen = (uint32_t)strlen(uri) + 1u;
        uint32_t ecap = (err_buf && err_cap) ? (uint32_t)err_cap : 128u;
        if (ecap > 256u) ecap = 256u;
        uint8_t *req = (uint8_t *)malloc(sizeof(x1e_npud_mod_open_req_t) + ulen);
        if (!req) return -ENOMEM;
        x1e_npud_mod_open_req_t *hdr = (x1e_npud_mod_open_req_t *)req;
        hdr->uri_len = ulen;
        hdr->err_cap = ecap;
        memcpy(req + sizeof(*hdr), uri, ulen);
        uint8_t resp[sizeof(x1e_npud_mod_open_resp_t) + 256u];
        uint32_t rlen = 0u;
        int rc = npud_call_fd(s, X1E_NPUD_CMD_MODULE_OPEN, req, (uint32_t)(sizeof(*hdr) + ulen), -1,
                              resp, sizeof(resp), &rlen);
        free(req);
        if (rlen >= sizeof(x1e_npud_mod_open_resp_t)) {
            const x1e_npud_mod_open_resp_t *or = (const x1e_npud_mod_open_resp_t *)resp;
            *out_handle = or->handle;
            if (err_buf && err_cap > 0u && or->err_len > 0u && rlen >= sizeof(*or) + or->err_len) {
                size_t c = (or->err_len < err_cap) ? or->err_len : (err_cap - 1u);
                memcpy(err_buf, resp + sizeof(*or), c);
                err_buf[c] = '\0';
            }
        }
        return rc;
    }
    char norm_uri[512];
    const char *eff_uri = uri;
    if (strchr(uri, '?') && !strstr(uri, "_modver=")) {
        snprintf(norm_uri, sizeof(norm_uri), "%s&_modver=1.0", uri);
        eff_uri = norm_uri;
    }
    uint32_t nlen = (uint32_t)strlen(eff_uri) + 1u;
    uint32_t ecap = (err_buf && err_cap) ? (uint32_t)err_cap : 128u;
    char tmp_err[128] = {0};
    uint32_t in0[2]  = { nlen, ecap };
    uint32_t out0[2] = { 0u, 0u };
    x1e_npu_arg_t args[4] = {
        { in0, sizeof(in0), 0u, 0u },
        { (void *)eff_uri, nlen, 0u, 0u },
        { out0, sizeof(out0), 0u, 0u },
        { err_buf ? err_buf : tmp_err, ecap, 0u, 0u },
    };
    int rc = x1e_npu_invoke(s, 0u /* REMOTECTL */, X1E_NPU_SCALARS_MAKE(0u, 2u, 2u), args, 8000u);
    if (rc != 0) return rc;
    if (out0[1] != 0u) return (int)out0[1];
    *out_handle = out0[0];
    return 0;
}

int x1e_npu_module_close(x1e_npu_session_t *s, uint32_t handle)
{
    if (!s || !handle) return 0;
    if (s->is_daemon) {
        x1e_npud_mod_close_req_t req = { handle };
        return npud_call_fd(s, X1E_NPUD_CMD_MODULE_CLOSE, &req, sizeof(req), -1, NULL, 0u, NULL);
    }
    uint32_t in0[2]  = { handle, 128u };
    uint32_t out0[1] = { 0u };
    char dlerr[128]  = {0};
    x1e_npu_arg_t args[3] = {
        { in0, sizeof(in0), 0u, 0u },
        { out0, sizeof(out0), 0u, 0u },
        { dlerr, sizeof(dlerr), 0u, 0u },
    };
    return x1e_npu_invoke(s, 0u, X1E_NPU_SCALARS_MAKE(1u, 1u, 2u), args, 3000u);
}

/* ==================== Standard Qualcomm FastRPC ABI ==================== */

static x1e_npu_session_t *ensure_default_session(void)
{
    pthread_mutex_lock(&g_rt_lock);
    if (!g_def_sess) {
        (void)x1e_npu_open(&g_def_sess, g_unsigned_pref);
    }
    x1e_npu_session_t *s = g_def_sess;
    pthread_mutex_unlock(&g_rt_lock);
    return s;
}

void rpcmem_init(void) {}
void rpcmem_deinit(void) {}

void *rpcmem_alloc2(int heapid, uint32_t flags, size_t size)
{
    (void)heapid;
    if (!size) return NULL;
    x1e_npu_session_t *s = ensure_default_session();
    if (!s) return NULL;

    x1e_npu_buf_t b;
    if (x1e_npu_alloc(s, size, (flags == 0u) ? 0 : 1, &b) != 0)
        return NULL;

    pthread_mutex_lock(&g_rt_lock);
    for (uint32_t i = 0; i < MAX_RPCMEM_SLOTS; ++i) {
        if (!g_mem_slots[i].used) {
            g_mem_slots[i].used         = 1;
            g_mem_slots[i].buf_id       = b.buf_id;
            g_mem_slots[i].cpu_token    = b.cpu_token;
            g_mem_slots[i].aligned_size = b.aligned_size;
            g_mem_slots[i].dsp_iova     = b.dsp_iova;
            g_mem_slots[i].cpu_ptr      = b.cpu_ptr;
            g_mem_slots[i].req_size     = size;
            g_mem_slots[i].owned        = 1;
            pthread_mutex_unlock(&g_rt_lock);
            return b.cpu_ptr;
        }
    }
    pthread_mutex_unlock(&g_rt_lock);
    x1e_npu_free(s, &b);
    return NULL;
}

void *rpcmem_alloc(int heapid, uint32_t flags, int size)
{
    return (size > 0) ? rpcmem_alloc2(heapid, flags, (size_t)size) : NULL;
}

void rpcmem_free(void *po)
{
    if (!po) return;
    pthread_mutex_lock(&g_rt_lock);
    for (uint32_t i = 0; i < MAX_RPCMEM_SLOTS; ++i) {
        if (g_mem_slots[i].used && g_mem_slots[i].cpu_ptr == po) {
            x1e_npu_buf_t b = {
                g_mem_slots[i].buf_id, g_mem_slots[i].cpu_token, g_mem_slots[i].req_size,
                g_mem_slots[i].aligned_size, g_mem_slots[i].dsp_iova,
                g_mem_slots[i].cpu_ptr, g_mem_slots[i].owned
            };
            g_mem_slots[i].used = 0;
            x1e_npu_session_t *s = g_def_sess;
            pthread_mutex_unlock(&g_rt_lock);
            if (s) x1e_npu_free(s, &b);
            return;
        }
    }
    pthread_mutex_unlock(&g_rt_lock);
}

int rpcmem_to_fd(void *po)
{
    if (!po) return -1;
    pthread_mutex_lock(&g_rt_lock);
    for (uint32_t i = 0; i < MAX_RPCMEM_SLOTS; ++i) {
        if (g_mem_slots[i].used && g_mem_slots[i].cpu_ptr == po) {
            int fd = (int)g_mem_slots[i].buf_id;
            pthread_mutex_unlock(&g_rt_lock);
            return fd;
        }
    }
    pthread_mutex_unlock(&g_rt_lock);
    return -1;
}

static int find_rpcmem_range(const void *ptr, uint32_t *out_buf_id, uint32_t *out_off)
{
    if (!ptr) return 0;
    uintptr_t p = (uintptr_t)ptr;
    pthread_mutex_lock(&g_rt_lock);
    for (uint32_t i = 0; i < MAX_RPCMEM_SLOTS; ++i) {
        if (!g_mem_slots[i].used) continue;
        uintptr_t base = (uintptr_t)g_mem_slots[i].cpu_ptr;
        if (p >= base && p < base + g_mem_slots[i].aligned_size) {
            *out_buf_id = g_mem_slots[i].buf_id;
            *out_off    = (uint32_t)(p - base);
            pthread_mutex_unlock(&g_rt_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_rt_lock);
    return 0;
}

int remote_handle64_open(const char *name, remote_handle64 *ph)
{
    if (!name || !ph) return -EINVAL;
    *ph = 0ULL;
    x1e_npu_session_t *s = ensure_default_session();
    if (!s) return -ENODEV;

    char err[128] = {0};
    uint32_t dh = 0u;
    int rc = x1e_npu_module_open(s, name, &dh, err, sizeof(err));
    if (rc != 0) return rc;

    pthread_mutex_lock(&g_rt_lock);
    for (uint32_t i = 0; i < MAX_HANDLE_SLOTS; ++i) {
        if (!g_mod_slots[i].used) {
            g_mod_slots[i].used       = 1;
            g_mod_slots[i].dsp_handle = dh;
            g_mod_slots[i].sess       = s;
            *ph = (remote_handle64)(i + 1u);
            pthread_mutex_unlock(&g_rt_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_rt_lock);
    (void)x1e_npu_module_close(s, dh);
    return -ENOMEM;
}

int remote_handle64_close(remote_handle64 h)
{
    uint32_t idx = (uint32_t)h;
    if (!idx || idx > MAX_HANDLE_SLOTS) return -EINVAL;
    pthread_mutex_lock(&g_rt_lock);
    if (!g_mod_slots[idx - 1u].used) {
        pthread_mutex_unlock(&g_rt_lock);
        return -EINVAL;
    }
    uint32_t dh = g_mod_slots[idx - 1u].dsp_handle;
    x1e_npu_session_t *s = g_mod_slots[idx - 1u].sess;
    g_mod_slots[idx - 1u].used = 0;
    pthread_mutex_unlock(&g_rt_lock);
    return x1e_npu_module_close(s, dh);
}

int remote_handle64_invoke(remote_handle64 h, uint32_t sc, remote_arg *pra)
{
    uint32_t idx = (uint32_t)h;
    if (!idx || idx > MAX_HANDLE_SLOTS) return -EINVAL;
    pthread_mutex_lock(&g_rt_lock);
    if (!g_mod_slots[idx - 1u].used) {
        pthread_mutex_unlock(&g_rt_lock);
        return -EINVAL;
    }
    uint32_t dh = g_mod_slots[idx - 1u].dsp_handle;
    x1e_npu_session_t *s = g_mod_slots[idx - 1u].sess;
    pthread_mutex_unlock(&g_rt_lock);

    uint32_t nbufs  = ((sc >> 16) & 0xFFu) + ((sc >> 8) & 0xFFu);
    uint32_t nhands = ((sc >> 4) & 0xFu) + (sc & 0xFu);
    uint32_t total  = nbufs + nhands;
    if (total > X1E_CDSP_MAX_INVOKE_ARGS) return -EINVAL;

    x1e_npu_arg_t kargs[X1E_CDSP_MAX_INVOKE_ARGS];
    memset(kargs, 0, sizeof(kargs));
    for (uint32_t i = 0; i < nbufs; ++i) {
        kargs[i].len = pra[i].buf.nLen;
        uint32_t bid = 0u, off = 0u;
        if (find_rpcmem_range(pra[i].buf.pv, &bid, &off)) {
            kargs[i].buf_id = bid;
            kargs[i].offset = off;
        } else {
            kargs[i].ptr = pra[i].buf.pv;
        }
    }
    for (uint32_t i = nbufs; i < total; ++i) {
        kargs[i].buf_id = (uint32_t)pra[i].dma.fd;
        kargs[i].offset = pra[i].dma.offset;
        kargs[i].len    = 0u;
    }
    return x1e_npu_invoke(s, dh, sc, kargs, 15000u);
}

int remote_handle_open(const char *name, remote_handle *ph)
{
    if (!ph) return -EINVAL;
    remote_handle64 h64 = 0ULL;
    int rc = remote_handle64_open(name, &h64);
    *ph = (remote_handle)h64;
    return rc;
}

int remote_handle_invoke(remote_handle h, uint32_t sc, remote_arg *pra)
{
    return remote_handle64_invoke((remote_handle64)h, sc, pra);
}

int remote_handle_close(remote_handle h)
{
    return remote_handle64_close((remote_handle64)h);
}

int remote_session_control(uint32_t req, void *data, uint32_t datalen)
{
    if (req == DSPRPC_CONTROL_UNSIGNED_MODULE && data && datalen >= sizeof(struct remote_rpc_control_unsigned_module)) {
        const struct remote_rpc_control_unsigned_module *m = (const struct remote_rpc_control_unsigned_module *)data;
        g_unsigned_pref = m->enable ? 1 : 0;
        return 0;
    }
    if (req == FASTRPC_SESSION_CLOSE) {
        pthread_mutex_lock(&g_rt_lock);
        if (g_def_sess) {
            x1e_npu_close(g_def_sess);
            g_def_sess = NULL;
        }
        pthread_mutex_unlock(&g_rt_lock);
        return 0;
    }
    return 0;
}

int remote_handle_control(uint32_t req, void *data, uint32_t datalen)
{
    if (req == DSPRPC_GET_DSP_INFO && data && datalen >= sizeof(fastrpc_capability)) {
        fastrpc_capability *c = (fastrpc_capability *)data;
        switch (c->attribute_ID) {
        case X1E_DSP_DOMAIN_SUPPORT:      c->capability = 1u; break;
        case X1E_DSP_UNSIGNED_PD_SUPPORT: c->capability = 1u; break;
        case X1E_DSP_HVX_SUPPORT_64B:     c->capability = 0u; break;
        case X1E_DSP_HVX_SUPPORT_128B:    c->capability = 4u; break;
        case X1E_DSP_VTCM_PAGE:           c->capability = 0x800000u; break;
        case X1E_DSP_VTCM_COUNT:          c->capability = 1u; break;
        case X1E_DSP_ARCH_VER:            c->capability = 0x73u; break;
        case X1E_DSP_HMX_SUPPORT_DEPTH:   c->capability = 1u; break;
        case X1E_DSP_HMX_SUPPORT_SPATIAL: c->capability = 1u; break;
        default:                          c->capability = 0u; break;
        }
        return 0;
    }
    return 0;
}

int remote_handle64_control(remote_handle64 h, uint32_t req, void *data, uint32_t datalen)
{
    if (req == DSPRPC_GET_DOMAIN && data && datalen >= sizeof(int)) {
        (void)h;
        *(int *)data = 3; // CDSP_DOMAIN_ID
        return 0;
    }
    return remote_handle_control(req, data, datalen);
}
