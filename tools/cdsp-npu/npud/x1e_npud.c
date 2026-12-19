/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * x1e_npud.c: Persistent macOS Hexagon HMX/CDSP NPU daemon.
 *
 * Holds ONE long-lived UserPD session (+ 8 MB VTCM + 1401 MHz HMX lock) on a
 * single dedicated DSP dispatch thread so CDSP UserPD sees exactly ONE host TID
 * forever while arbitrarily many macOS processes share NPU compute & zero-copy
 * shared memory concurrently without exhausting the 16-slot UserPD limit.
 */
#include "../x1e_npu.h"
#include "x1e_npud_proto.h"
#include "../../stage1-kc/native-cdsp/X1ECdspAbi.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <libproc.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_SHM_PER_CLIENT 256u
#define MAX_MOD_PER_CLIENT 32u

typedef struct {
    int            used;
    void          *map_ptr;
    size_t         map_len;
    x1e_npu_buf_t  npu_buf;
} client_shm_t;

typedef struct {
    int       used;
    uint32_t  handle;
    int       is_builtin;
} client_mod_t;

enum {
    DSP_JOB_INIT = 1,
    DSP_JOB_GET_INFO,
    DSP_JOB_IMPORT,
    DSP_JOB_IMPORT_IOSURF,
    DSP_JOB_FREE,
    DSP_JOB_MOD_OPEN,
    DSP_JOB_MOD_CLOSE,
    DSP_JOB_INVOKE,
    DSP_JOB_BATCH_EXEC,
    DSP_JOB_SURFACE_RW,
    DSP_JOB_SHUTDOWN,
};

typedef struct dsp_job {
    int             op;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
    pthread_mutex_t *ext_mu;
    pthread_cond_t  *ext_cv;
    int             done;
    int             rc;
    int             dsp_ret;

    x1e_npu_info_t *info;
    void           *ptr;
    size_t          len;
    uint32_t        mem_flags;
    uint32_t        surface_id;
    int             surface_rw_write;
    uint64_t        surface_rw_off;
    uint64_t       *surface_rw_done;
    uint64_t       *surface_rw_cap;
    x1e_npu_buf_t  *buf;
    const char     *uri;
    uint32_t       *handle_out;
    char           *err_buf;
    size_t          err_cap;
    uint32_t        handle;
    uint32_t        sc;
    const x1e_npu_arg_t *args;
    uint32_t        timeout_ms;
    const x1e_npud_batch_surf_t *batch_surfs;
    uint32_t        batch_n_surfs;

    struct dsp_job *next;
} dsp_job_t;

static x1e_npu_session_t *g_sess = NULL;
static uint32_t g_builtin_mod = 0u;
static uint32_t g_hmx_ready = 0u;
static uint32_t g_hmx_mhz = 0u;
static uint32_t g_vtcm_kb = 0u;
static uint32_t g_arch = 0u;
static uint32_t g_hvx = 0u;
static uint32_t g_hmx_flags = 0u;
static int32_t  g_hmx_lock_rc = 0;

static pthread_t g_dsp_thread;
static pthread_mutex_t g_job_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_job_cv = PTHREAD_COND_INITIALIZER;
static dsp_job_t *g_job_head = NULL;
static dsp_job_t *g_job_tail = NULL;

static atomic_uint g_active_clients = 0u;
static atomic_uint g_total_clients = 0u;
static atomic_uint g_active_bufs = 0u;
static volatile sig_atomic_t g_stop = 0;

static uint32_t g_idle_unvote_sec = 10u;
static int g_perf_voted = 0;
static uint64_t g_last_dsp_active_sec = 0u;
static atomic_uint g_perf_voted_stat = 0u;
static atomic_uint_fast64_t g_perf_unvotes = 0;
static atomic_uint_fast64_t g_perf_revotes = 0;
static atomic_uint_fast64_t g_last_revote_us = 0;
static atomic_uint_fast64_t g_max_revote_us = 0;

#define NPUD_LAT_RING_CAP 1024u
static pthread_mutex_t g_stat_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_stats_file_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_start_mono_sec = 0u;
static uint64_t g_total_invokes = 0u;
static uint64_t g_total_invoke_errs = 0u;
static uint64_t g_total_invoke_timeouts = 0u;
static uint64_t g_total_exec_graphs = 0u;
static uint64_t g_total_prepacks = 0u;
static uint64_t g_lat_ring[NPUD_LAT_RING_CAP];
static uint32_t g_lat_ring_idx = 0u;
static uint32_t g_lat_ring_count = 0u;
static x1e_npud_client_stat_t g_client_stats[X1E_NPUD_MAX_CLIENT_STATS];
static uint32_t g_n_client_stats = 0u;

static uint64_t mono_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec;
}

static uint64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

static void resolve_peer_name(int cfd, char *out, size_t cap) {
    snprintf(out, cap, "unknown");
#ifdef LOCAL_PEERPID
    pid_t pid = -1;
    socklen_t plen = (socklen_t)sizeof(pid);
    if (getsockopt(cfd, SOL_LOCAL, LOCAL_PEERPID, &pid, &plen) == 0 && pid > 0) {
        char path[PROC_PIDPATHINFO_MAXSIZE];
        if (proc_pidpath(pid, path, sizeof(path)) > 0) {
            const char *base = strrchr(path, '/');
            base = base ? (base + 1) : path;
            snprintf(out, cap, "%s", base);
        } else {
            snprintf(out, cap, "pid:%d", (int)pid);
        }
    }
#else
    (void)cfd;
#endif
}

static void write_npud_stats_file(void) {
    uint64_t lst_to = 0u, usr_to = 0u;
    if (g_sess) (void)x1e_npu_get_timeout_stats(g_sess, &lst_to, &usr_to);

    uint64_t total_inv = 0u, total_err = 0u, total_to = 0u, total_eg = 0u;
    pthread_mutex_lock(&g_stat_mu);
    total_inv = g_total_invokes;
    total_err = g_total_invoke_errs;
    total_to = g_total_invoke_timeouts;
    total_eg = g_total_exec_graphs;
    pthread_mutex_unlock(&g_stat_mu);

    uint64_t model_to = (usr_to > total_to) ? usr_to : total_to;
    pthread_mutex_lock(&g_stats_file_mu);
    FILE *fp = fopen("/var/run/x1e-npud.stats.tmp", "w");
    if (fp) {
        fprintf(fp,
                "pid=%d listener_to=%llu model_to=%llu session_to=%llu job_to=%llu model_err=%llu "
                "total_invokes=%llu exec_graphs=%llu active_clients=%u active_bufs=%u "
                "perf_voted=%u perf_unvotes=%llu perf_revotes=%llu last_revote_us=%llu max_revote_us=%llu\n",
                getpid(), (unsigned long long)lst_to, (unsigned long long)model_to,
                (unsigned long long)usr_to, (unsigned long long)total_to,
                (unsigned long long)total_err, (unsigned long long)total_inv,
                (unsigned long long)total_eg, atomic_load(&g_active_clients),
                atomic_load(&g_active_bufs), atomic_load(&g_perf_voted_stat),
                (unsigned long long)atomic_load(&g_perf_unvotes),
                (unsigned long long)atomic_load(&g_perf_revotes),
                (unsigned long long)atomic_load(&g_last_revote_us),
                (unsigned long long)atomic_load(&g_max_revote_us));
        fclose(fp);
        chmod("/var/run/x1e-npud.stats.tmp", 0644);
        rename("/var/run/x1e-npud.stats.tmp", "/var/run/x1e-npud.stats");
    }
    pthread_mutex_unlock(&g_stats_file_mu);
}

static void record_invoke_stat(const char *cname, uint32_t method, uint64_t dur_us, int failed, int timed_out) {
    uint64_t now_s = mono_sec();
    pthread_mutex_lock(&g_stat_mu);
    g_total_invokes++;
    if (failed) g_total_invoke_errs++;
    if (timed_out) g_total_invoke_timeouts++;
    if (method == X1E_NPU_SKEL_METHOD_EXEC_GRAPH) g_total_exec_graphs++;
    else if (method == X1E_NPU_SKEL_METHOD_PREPACK_HMX_F16) g_total_prepacks++;

    g_lat_ring[g_lat_ring_idx % NPUD_LAT_RING_CAP] = dur_us;
    g_lat_ring_idx++;
    if (g_lat_ring_count < NPUD_LAT_RING_CAP) g_lat_ring_count++;

    int idx = -1;
    for (uint32_t i = 0u; i < g_n_client_stats; ++i) {
        if (strncmp(g_client_stats[i].name, cname, sizeof(g_client_stats[i].name)) == 0) {
            idx = (int)i;
            break;
        }
    }
    if (idx < 0) {
        if (g_n_client_stats < X1E_NPUD_MAX_CLIENT_STATS) {
            idx = (int)(g_n_client_stats++);
        } else {
            uint64_t oldest = g_client_stats[0].last_seen_sec;
            idx = 0;
            for (uint32_t i = 1u; i < X1E_NPUD_MAX_CLIENT_STATS; ++i) {
                if (g_client_stats[i].last_seen_sec < oldest) {
                    oldest = g_client_stats[i].last_seen_sec;
                    idx = (int)i;
                }
            }
        }
        memset(&g_client_stats[idx], 0, sizeof(g_client_stats[idx]));
        snprintf(g_client_stats[idx].name, sizeof(g_client_stats[idx].name), "%s", cname);
    }
    g_client_stats[idx].invokes++;
    if (failed) g_client_stats[idx].errors++;
    g_client_stats[idx].last_seen_sec = now_s;
    pthread_mutex_unlock(&g_stat_mu);
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va > vb) - (va < vb);
}

static void build_stats_resp(x1e_npud_stats_resp_t *out) {
    memset(out, 0, sizeof(*out));
    out->daemon_pid = (uint32_t)getpid();
    out->hmx_ready = g_hmx_ready;
    out->mhz = g_hmx_mhz;
    out->vtcm_kb = g_vtcm_kb;
    out->active_clients = atomic_load(&g_active_clients);
    out->total_clients = atomic_load(&g_total_clients);
    out->active_bufs = atomic_load(&g_active_bufs);

    uint64_t tmp[NPUD_LAT_RING_CAP];
    uint32_t n = 0u;
    uint64_t now_s = mono_sec();

    pthread_mutex_lock(&g_stat_mu);
    out->uptime_sec = (now_s >= g_start_mono_sec) ? (now_s - g_start_mono_sec) : 0u;
    out->total_invokes = g_total_invokes;
    out->total_invoke_errs = g_total_invoke_errs;
    out->total_exec_graphs = g_total_exec_graphs;
    out->total_prepacks = g_total_prepacks;
    out->n_client_stats = g_n_client_stats;
    memcpy(out->clients, g_client_stats, sizeof(g_client_stats));
    n = g_lat_ring_count;
    if (n > 0u) memcpy(tmp, g_lat_ring, (size_t)n * sizeof(uint64_t));
    pthread_mutex_unlock(&g_stat_mu);

    if (n > 0u) {
        qsort(tmp, n, sizeof(uint64_t), cmp_u64);
        uint64_t sum = 0u;
        for (uint32_t i = 0u; i < n; ++i) sum += tmp[i];
        out->avg_us = sum / n;
        out->max_us = tmp[n - 1u];
        out->p50_us = tmp[(n - 1u) * 50u / 100u];
        out->p95_us = tmp[(n - 1u) * 95u / 100u];
        out->p99_us = tmp[(n - 1u) * 99u / 100u];
    }
}

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static int submit_dsp_job_sync(dsp_job_t *j, pthread_mutex_t *ext_mu, pthread_cond_t *ext_cv) {
    pthread_mutex_t *mu = ext_mu ? ext_mu : &j->mu;
    pthread_cond_t  *cv = ext_cv ? ext_cv : &j->cv;
    if (!ext_mu) {
        pthread_mutex_init(&j->mu, NULL);
        pthread_cond_init(&j->cv, NULL);
    }
    j->ext_mu = mu;
    j->ext_cv = cv;
    j->done = 0;
    j->next = NULL;

    pthread_mutex_lock(&g_job_mu);
    if (g_job_tail) g_job_tail->next = j;
    else g_job_head = j;
    g_job_tail = j;
    pthread_cond_signal(&g_job_cv);
    pthread_mutex_unlock(&g_job_mu);

    pthread_mutex_lock(mu);
    while (!j->done) pthread_cond_wait(cv, mu);
    pthread_mutex_unlock(mu);

    if (!ext_mu) {
        pthread_cond_destroy(&j->cv);
        pthread_mutex_destroy(&j->mu);
    }
    return j->rc;
}

static int submit_dsp_job(dsp_job_t *j) {
    return submit_dsp_job_sync(j, NULL, NULL);
}

static void ensure_perf_voted_on_worker(void) {
    if (g_perf_voted || !g_sess) return;
    uint64_t t0 = mono_us();
    if (x1e_npu_perf_vote(g_sess, 1, 0) == 0) {
        uint64_t dt = mono_us() - t0;
        g_perf_voted = 1;
        atomic_store(&g_perf_voted_stat, 1u);
        atomic_fetch_add(&g_perf_revotes, 1);
        atomic_store(&g_last_revote_us, (uint_fast64_t)dt);
        uint64_t prev = atomic_load(&g_max_revote_us);
        while (dt > prev && !atomic_compare_exchange_weak(&g_max_revote_us, &prev, (uint_fast64_t)dt)) {}
    }
}

static void *dsp_worker_main(void *arg) {
    (void)arg;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
        pthread_mutex_lock(&g_job_mu);
        while (!g_job_head) {
            if (g_idle_unvote_sec > 0u && g_perf_voted && g_sess) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_sec += 1;
                int trc = pthread_cond_timedwait(&g_job_cv, &g_job_mu, &ts);
                if (trc == ETIMEDOUT && !g_job_head && g_perf_voted && g_sess) {
                    uint64_t now_s = mono_sec();
                    if (now_s >= g_last_dsp_active_sec &&
                        (now_s - g_last_dsp_active_sec) >= (uint64_t)g_idle_unvote_sec) {
                        pthread_mutex_unlock(&g_job_mu);
                        if (x1e_npu_perf_vote(g_sess, 0, 0) == 0) {
                            g_perf_voted = 0;
                            atomic_store(&g_perf_voted_stat, 0u);
                            atomic_fetch_add(&g_perf_unvotes, 1);
                        }
                        pthread_mutex_lock(&g_job_mu);
                    }
                }
            } else {
                pthread_cond_wait(&g_job_cv, &g_job_mu);
            }
        }
        dsp_job_t *j = g_job_head;
        g_job_head = j->next;
        if (!g_job_head) g_job_tail = NULL;
        pthread_mutex_unlock(&g_job_mu);

        int rc = 0;
        switch (j->op) {
        case DSP_JOB_INIT: {
            if (x1e_npu_open(&g_sess, 1) != 0 || !g_sess) {
                rc = -1;
                break;
            }
            if (x1e_npu_perf_vote(g_sess, 1, 0) == 0) {
                g_perf_voted = 1;
                atomic_store(&g_perf_voted_stat, 1u);
                g_last_dsp_active_sec = mono_sec();
            }
            char dlerr[256] = {0};
            if (x1e_npu_module_open(g_sess,
                    "file:///libx1e_npu_skel.so?x1e_npu_skel_handle_invoke&_modver=1.0",
                    &g_builtin_mod, dlerr, sizeof(dlerr)) != 0 || !g_builtin_mod) {
                fprintf(stderr, "[x1e-npud] FATAL: builtin skel open failed: %s\n", dlerr);
                x1e_npu_close(g_sess);
                g_sess = NULL;
                rc = -2;
                break;
            }
            uint32_t sinfo[8] = {0};
            x1e_npu_arg_t a[1] = { { sinfo, sizeof(sinfo), 0u, 0u } };
            int rc_si = x1e_npu_invoke(g_sess, g_builtin_mod,
                                       X1E_NPU_SCALARS_MAKE(X1E_NPU_SKEL_METHOD_SYS_INFO, 0u, 1u),
                                       a, 10000u);
            g_arch = sinfo[0];
            g_hvx = sinfo[1];
            g_vtcm_kb = sinfo[4];
            g_hmx_flags = sinfo[5];
            g_hmx_lock_rc = (int32_t)sinfo[6];
            g_hmx_ready = (rc_si == 0 && (sinfo[5] & 2u)) ? 1u : 0u;
            g_hmx_mhz = sinfo[7];
            rc = 0;
            break;
        }
        case DSP_JOB_GET_INFO:
            rc = x1e_npu_get_info(g_sess, j->info);
            break;
        case DSP_JOB_IMPORT:
            rc = x1e_npu_import_flags(g_sess, j->ptr, j->len, j->mem_flags, j->buf);
            break;
        case DSP_JOB_IMPORT_IOSURF:
            rc = x1e_npu_import_iosurface(g_sess, j->surface_id, j->len, j->buf);
            break;
        case DSP_JOB_SURFACE_RW:
            rc = x1e_npu_surface_rw(g_sess, j->surface_id, j->surface_rw_write,
                                    j->surface_rw_off, (uint64_t)j->len, j->ptr,
                                    j->surface_rw_done, j->surface_rw_cap);
            break;
        case DSP_JOB_FREE:
            x1e_npu_free(g_sess, j->buf);
            rc = 0;
            break;
        case DSP_JOB_MOD_OPEN:
            rc = x1e_npu_module_open(g_sess, j->uri, j->handle_out, j->err_buf, j->err_cap);
            break;
        case DSP_JOB_MOD_CLOSE:
            rc = x1e_npu_module_close(g_sess, j->handle);
            break;
        case DSP_JOB_INVOKE:
            ensure_perf_voted_on_worker();
            rc = x1e_npu_invoke(g_sess, j->handle, j->sc, j->args, j->timeout_ms);
            g_last_dsp_active_sec = mono_sec();
            break;
        case DSP_JOB_BATCH_EXEC: {
            ensure_perf_voted_on_worker();
            uint32_t total = ((j->sc >> 16) & 0xFFu) + ((j->sc >> 8) & 0xFFu) +
                             ((j->sc >> 4) & 0xFu) + (j->sc & 0xFu);
            if (total > X1E_CDSP_MAX_INVOKE_ARGS || j->batch_n_surfs > X1E_CDSP_MAX_INVOKE_ARGS) {
                rc = -EINVAL;
                break;
            }
            x1e_npu_buf_t imp[X1E_CDSP_MAX_INVOKE_ARGS];
            memset(imp, 0, sizeof(imp));
            x1e_npu_arg_t kargs[X1E_CDSP_MAX_INVOKE_ARGS];
            memset(kargs, 0, sizeof(kargs));
            if (total > 0u && j->args) memcpy(kargs, j->args, (size_t)total * sizeof(x1e_npu_arg_t));

            int import_ok = 1;
            for (uint32_t k = 0u; k < j->batch_n_surfs; ++k) {
                const x1e_npud_batch_surf_t *bs = &j->batch_surfs[k];
                if (bs->arg_idx >= total || bs->surface_id == 0u ||
                    x1e_npu_import_iosurface(g_sess, bs->surface_id, (size_t)bs->size, &imp[k]) != 0 ||
                    imp[k].buf_id == 0u ||
                    (bs->reject_if_ge != 0ULL && imp[k].aligned_size >= bs->reject_if_ge)) {
                    for (uint32_t m = k + 1u; m > 0u; --m) {
                        if (imp[m - 1u].buf_id != 0u) x1e_npu_free(g_sess, &imp[m - 1u]);
                    }
                    import_ok = 0;
                    break;
                }
                kargs[bs->arg_idx].ptr = NULL;
                kargs[bs->arg_idx].len = (size_t)imp[k].aligned_size;
                kargs[bs->arg_idx].buf_id = imp[k].buf_id;
                kargs[bs->arg_idx].offset = 0u;
            }
            if (!import_ok) {
                rc = -EAGAIN;
                break;
            }
            j->dsp_ret = x1e_npu_invoke(g_sess, j->handle, j->sc, total ? kargs : NULL, j->timeout_ms);
            for (uint32_t m = j->batch_n_surfs; m > 0u; --m) {
                if (imp[m - 1u].buf_id != 0u) x1e_npu_free(g_sess, &imp[m - 1u]);
            }
            g_last_dsp_active_sec = mono_sec();
            rc = 0;
            break;
        }
        case DSP_JOB_SHUTDOWN:
            if (g_sess) {
                if (g_builtin_mod) (void)x1e_npu_module_close(g_sess, g_builtin_mod);
                if (g_perf_voted) {
                    (void)x1e_npu_perf_vote(g_sess, 0, 0);
                    g_perf_voted = 0;
                    atomic_store(&g_perf_voted_stat, 0u);
                }
                x1e_npu_close(g_sess);
                g_sess = NULL;
                g_builtin_mod = 0u;
            }
            rc = 0;
            break;
        }

        int is_sd = (j->op == DSP_JOB_SHUTDOWN);
        j->rc = rc;
        pthread_mutex_t *mu = j->ext_mu ? j->ext_mu : &j->mu;
        pthread_cond_t  *cv = j->ext_cv ? j->ext_cv : &j->cv;
        pthread_mutex_lock(mu);
        j->done = 1;
        pthread_cond_signal(cv);
        pthread_mutex_unlock(mu);
        if (is_sd) break;
    }
    return NULL;
}

static int read_exact(int fd, void *buf, size_t len) {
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

static int write_exact(int fd, const void *buf, size_t len) {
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

static int recv_with_fd(int sock, x1e_npud_hdr_t *hdr, void *payload, size_t cap, int *out_fd) {
    if (out_fd) *out_fd = -1;
    uint8_t cbuf[CMSG_SPACE(sizeof(int))];
    memset(cbuf, 0, sizeof(cbuf));
    struct iovec iov = { hdr, sizeof(*hdr) };
    struct msghdr msg;
    memset(&msg, 0, sizeof(msg));
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(sock, &msg, 0);
    while (n < 0 && errno == EINTR) n = recvmsg(sock, &msg, 0);
    if (n <= 0) return -1;
    if ((size_t)n < sizeof(*hdr)) {
        if (read_exact(sock, ((uint8_t *)hdr) + n, sizeof(*hdr) - (size_t)n) != 0) return -1;
    }
    if (hdr->magic != X1E_NPUD_MAGIC || hdr->payload_len > cap) return -EINVAL;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS &&
            cm->cmsg_len >= CMSG_LEN(sizeof(int))) {
            int rfd = -1;
            memcpy(&rfd, CMSG_DATA(cm), sizeof(int));
            if (out_fd) *out_fd = rfd;
            else if (rfd >= 0) close(rfd);
        }
    }
    if (hdr->payload_len > 0u) {
        if (read_exact(sock, payload, hdr->payload_len) != 0) return -1;
    }
    return 0;
}

static int send_resp(int sock, uint16_t cmd, int32_t status, const void *payload, uint32_t len) {
    x1e_npud_hdr_t h = { X1E_NPUD_MAGIC, cmd, 0u, status, len };
    if (write_exact(sock, &h, sizeof(h)) != 0) return -1;
    if (len > 0u && payload) {
        if (write_exact(sock, payload, len) != 0) return -1;
    }
    return 0;
}

static int is_builtin_skel_uri(const char *uri) {
    return (uri && strstr(uri, "libx1e_npu_skel.so") != NULL) ? 1 : 0;
}

static void *client_thread(void *arg) {
    int cfd = (int)(intptr_t)arg;
    atomic_fetch_add(&g_active_clients, 1u);
    atomic_fetch_add(&g_total_clients, 1u);

    char peer_name[32];
    resolve_peer_name(cfd, peer_name, sizeof(peer_name));

    client_shm_t shms[MAX_SHM_PER_CLIENT];
    client_mod_t mods[MAX_MOD_PER_CLIENT];
    memset(shms, 0, sizeof(shms));
    memset(mods, 0, sizeof(mods));

    const size_t io_cap = 16u * 1024u * 1024u;
    uint8_t *io_buf = (uint8_t *)malloc(io_cap);
    if (!io_buf) {
        close(cfd);
        atomic_fetch_sub(&g_active_clients, 1u);
        return NULL;
    }

    pthread_mutex_t cli_mu;
    pthread_cond_t  cli_cv;
    pthread_mutex_init(&cli_mu, NULL);
    pthread_cond_init(&cli_cv, NULL);

    for (;;) {
        x1e_npud_hdr_t hdr;
        int rx_fd = -1;
        if (recv_with_fd(cfd, &hdr, io_buf, io_cap, &rx_fd) != 0) {
            if (rx_fd >= 0) close(rx_fd);
            break;
        }

        switch (hdr.cmd) {
        case X1E_NPUD_CMD_HELLO: {
            if (rx_fd >= 0) close(rx_fd);
            x1e_npud_hello_resp_t r = {
                (uint32_t)getpid(), g_hmx_ready, g_hmx_mhz, g_vtcm_kb,
                atomic_load(&g_active_clients), atomic_load(&g_active_bufs)
            };
            send_resp(cfd, hdr.cmd, 0, &r, sizeof(r));
            break;
        }

        case X1E_NPUD_CMD_GET_INFO: {
            if (rx_fd >= 0) close(rx_fd);
            x1e_npu_info_t info;
            dsp_job_t j;
            memset(&j, 0, sizeof(j));
            j.op = DSP_JOB_GET_INFO;
            j.info = &info;
            int rc = submit_dsp_job(&j);
            send_resp(cfd, hdr.cmd, rc, &info, (rc == 0) ? (uint32_t)sizeof(info) : 0u);
            break;
        }

        case X1E_NPUD_CMD_ALLOC_SHM: {
            if (hdr.payload_len < sizeof(x1e_npud_alloc_req_t) || rx_fd < 0) {
                if (rx_fd >= 0) close(rx_fd);
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_alloc_req_t *req = (const x1e_npud_alloc_req_t *)io_buf;
            size_t map_len = (size_t)req->aligned_size;
            if (!map_len || (map_len & 4095u)) {
                close(rx_fd);
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            int slot = -1;
            for (int i = 0; i < (int)MAX_SHM_PER_CLIENT; ++i) {
                if (!shms[i].used) { slot = i; break; }
            }
            if (slot < 0) {
                close(rx_fd);
                send_resp(cfd, hdr.cmd, -ENOMEM, NULL, 0u);
                break;
            }
            void *ptr = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, rx_fd, 0);
            close(rx_fd);
            if (ptr == MAP_FAILED) {
                send_resp(cfd, hdr.cmd, -ENOMEM, NULL, 0u);
                break;
            }
            const uint32_t mem_flags = (uint32_t)hdr.flags & (X1E_NPU_MEM_STATIC_RO | X1E_NPU_MEM_DSP_ONLY);
            volatile uint8_t *vp = (volatile uint8_t *)ptr;
            if (mem_flags & X1E_NPU_MEM_DSP_ONLY) {
                for (size_t off = 0u; off < map_len; off += 4096u) {
                    uint8_t sink = vp[off];
                    (void)sink;
                }
            } else {
                for (size_t off = 0u; off < map_len; off += 4096u) vp[off] = vp[off];
            }

            x1e_npu_buf_t dbuf;
            dsp_job_t j;
            memset(&j, 0, sizeof(j));
            j.op = DSP_JOB_IMPORT;
            j.ptr = ptr;
            j.len = map_len;
            j.mem_flags = mem_flags;
            j.buf = &dbuf;
            int rc = submit_dsp_job(&j);
            if (rc != 0) {
                munmap(ptr, map_len);
                send_resp(cfd, hdr.cmd, rc, NULL, 0u);
                break;
            }
            shms[slot].used = 1;
            shms[slot].map_ptr = ptr;
            shms[slot].map_len = map_len;
            shms[slot].npu_buf = dbuf;
            atomic_fetch_add(&g_active_bufs, 1u);

            x1e_npud_alloc_resp_t resp = { dbuf.buf_id, 0u, dbuf.aligned_size, dbuf.dsp_iova };
            send_resp(cfd, hdr.cmd, 0, &resp, sizeof(resp));
            break;
        }

        case X1E_NPUD_CMD_SURFACE_RW: {
            if (rx_fd >= 0) close(rx_fd);
            if (hdr.payload_len < sizeof(x1e_npud_surface_rw_req_t)) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_surface_rw_req_t *req = (const x1e_npud_surface_rw_req_t *)io_buf;
            const uint64_t rlen = req->len;
            if (!req->surface_id || rlen > io_cap - sizeof(x1e_npud_surface_rw_resp_t) ||
                (req->is_write && hdr.payload_len < sizeof(*req) + rlen)) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            uint8_t *resp_buf = NULL;
            void *rw_ptr = NULL;
            if (req->is_write) {
                rw_ptr = (rlen > 0ULL) ? (io_buf + sizeof(*req)) : NULL;
            } else {
                resp_buf = (uint8_t *)malloc(sizeof(x1e_npud_surface_rw_resp_t) + (size_t)rlen);
                if (!resp_buf) {
                    send_resp(cfd, hdr.cmd, -ENOMEM, NULL, 0u);
                    break;
                }
                rw_ptr = (rlen > 0ULL) ? (resp_buf + sizeof(x1e_npud_surface_rw_resp_t)) : NULL;
            }
            uint64_t bytes_done = 0ULL, surf_cap = 0ULL;
            dsp_job_t j;
            memset(&j, 0, sizeof(j));
            j.op = DSP_JOB_SURFACE_RW;
            j.surface_id = req->surface_id;
            j.surface_rw_write = req->is_write ? 1 : 0;
            j.surface_rw_off = req->offset;
            j.len = (size_t)rlen;
            j.ptr = rw_ptr;
            j.surface_rw_done = &bytes_done;
            j.surface_rw_cap = &surf_cap;
            int rc = submit_dsp_job(&j);
            if (rc != 0) {
                if (resp_buf) free(resp_buf);
                send_resp(cfd, hdr.cmd, rc, NULL, 0u);
                break;
            }
            if (req->is_write) {
                x1e_npud_surface_rw_resp_t resp = { bytes_done, surf_cap };
                send_resp(cfd, hdr.cmd, 0, &resp, sizeof(resp));
            } else {
                x1e_npud_surface_rw_resp_t *resp = (x1e_npud_surface_rw_resp_t *)resp_buf;
                resp->bytes_done = bytes_done;
                resp->surface_cap = surf_cap;
                uint64_t out_bytes = (bytes_done <= rlen) ? bytes_done : rlen;
                send_resp(cfd, hdr.cmd, 0, resp_buf,
                          (uint32_t)(sizeof(x1e_npud_surface_rw_resp_t) + out_bytes));
                free(resp_buf);
            }
            break;
        }

        case X1E_NPUD_CMD_IMPORT_IOSURF: {
            if (rx_fd >= 0) close(rx_fd);
            if (hdr.payload_len < sizeof(x1e_npud_import_iosurf_req_t)) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_import_iosurf_req_t *req = (const x1e_npud_import_iosurf_req_t *)io_buf;
            if (!req->surface_id) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            int slot = -1;
            for (int i = 0; i < (int)MAX_SHM_PER_CLIENT; ++i) {
                if (!shms[i].used) { slot = i; break; }
            }
            if (slot < 0) {
                send_resp(cfd, hdr.cmd, -ENOMEM, NULL, 0u);
                break;
            }
            x1e_npu_buf_t dbuf;
            dsp_job_t j;
            memset(&j, 0, sizeof(j));
            j.op = DSP_JOB_IMPORT_IOSURF;
            j.surface_id = req->surface_id;
            j.len = (size_t)req->size;
            j.buf = &dbuf;
            int rc = submit_dsp_job(&j);
            if (rc != 0) {
                send_resp(cfd, hdr.cmd, rc, NULL, 0u);
                break;
            }
            shms[slot].used = 1;
            shms[slot].map_ptr = NULL;
            shms[slot].map_len = 0u;
            shms[slot].npu_buf = dbuf;
            atomic_fetch_add(&g_active_bufs, 1u);

            x1e_npud_alloc_resp_t resp = { dbuf.buf_id, 0u, dbuf.aligned_size, dbuf.dsp_iova };
            send_resp(cfd, hdr.cmd, 0, &resp, sizeof(resp));
            break;
        }

        case X1E_NPUD_CMD_FREE_SHM: {
            if (rx_fd >= 0) close(rx_fd);
            if (hdr.payload_len < sizeof(x1e_npud_free_req_t)) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_free_req_t *req = (const x1e_npud_free_req_t *)io_buf;
            int found = 0;
            for (int i = 0; i < (int)MAX_SHM_PER_CLIENT; ++i) {
                if (shms[i].used && shms[i].npu_buf.buf_id == req->buf_id) {
                    dsp_job_t j;
                    memset(&j, 0, sizeof(j));
                    j.op = DSP_JOB_FREE;
                    j.buf = &shms[i].npu_buf;
                    (void)submit_dsp_job(&j);
                    if (shms[i].map_ptr && shms[i].map_len)
                        munmap(shms[i].map_ptr, shms[i].map_len);
                    shms[i].used = 0;
                    atomic_fetch_sub(&g_active_bufs, 1u);
                    found = 1;
                    break;
                }
            }
            send_resp(cfd, hdr.cmd, found ? 0 : -ENOENT, NULL, 0u);
            break;
        }

        case X1E_NPUD_CMD_MODULE_OPEN: {
            if (rx_fd >= 0) close(rx_fd);
            if (hdr.payload_len < sizeof(x1e_npud_mod_open_req_t)) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_mod_open_req_t *req = (const x1e_npud_mod_open_req_t *)io_buf;
            if (hdr.payload_len < sizeof(*req) + req->uri_len || req->uri_len == 0u) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            char uri[512];
            size_t ulen = (req->uri_len < sizeof(uri) - 1u) ? req->uri_len : (sizeof(uri) - 1u);
            memcpy(uri, io_buf + sizeof(*req), ulen);
            uri[ulen] = '\0';

            uint32_t out_h = 0u;
            char err[256] = {0};
            int is_builtin = is_builtin_skel_uri(uri);
            int rc = 0;
            if (is_builtin && g_builtin_mod) {
                out_h = g_builtin_mod;
            } else {
                dsp_job_t j;
                memset(&j, 0, sizeof(j));
                j.op = DSP_JOB_MOD_OPEN;
                j.uri = uri;
                j.handle_out = &out_h;
                j.err_buf = err;
                j.err_cap = sizeof(err);
                rc = submit_dsp_job(&j);
            }
            if (rc == 0 && out_h) {
                for (int i = 0; i < (int)MAX_MOD_PER_CLIENT; ++i) {
                    if (!mods[i].used) {
                        mods[i].used = 1;
                        mods[i].handle = out_h;
                        mods[i].is_builtin = is_builtin;
                        break;
                    }
                }
            }
            uint32_t elen = (uint32_t)strlen(err) + 1u;
            if (elen > req->err_cap && req->err_cap > 0u) elen = req->err_cap;
            uint8_t rbuf[sizeof(x1e_npud_mod_open_resp_t) + 256u];
            x1e_npud_mod_open_resp_t resp = { out_h, elen };
            memcpy(rbuf, &resp, sizeof(resp));
            memcpy(rbuf + sizeof(resp), err, elen);
            send_resp(cfd, hdr.cmd, rc, rbuf, (uint32_t)(sizeof(resp) + elen));
            break;
        }

        case X1E_NPUD_CMD_MODULE_CLOSE: {
            if (rx_fd >= 0) close(rx_fd);
            if (hdr.payload_len < sizeof(x1e_npud_mod_close_req_t)) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_mod_close_req_t *req = (const x1e_npud_mod_close_req_t *)io_buf;
            int is_b = (req->handle == g_builtin_mod && g_builtin_mod != 0u);
            for (int i = 0; i < (int)MAX_MOD_PER_CLIENT; ++i) {
                if (mods[i].used && mods[i].handle == req->handle) {
                    if (mods[i].is_builtin) is_b = 1;
                    mods[i].used = 0;
                    break;
                }
            }
            int rc = 0;
            if (!is_b && req->handle) {
                dsp_job_t j;
                memset(&j, 0, sizeof(j));
                j.op = DSP_JOB_MOD_CLOSE;
                j.handle = req->handle;
                rc = submit_dsp_job(&j);
            }
            send_resp(cfd, hdr.cmd, rc, NULL, 0u);
            break;
        }

        case X1E_NPUD_CMD_PERF_VOTE: {
            if (rx_fd >= 0) close(rx_fd);
            send_resp(cfd, hdr.cmd, 0, NULL, 0u);
            break;
        }

        case X1E_NPUD_CMD_INVOKE: {
            if (rx_fd >= 0) close(rx_fd);
            if (hdr.payload_len < sizeof(x1e_npud_invoke_req_t)) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_invoke_req_t *req = (const x1e_npud_invoke_req_t *)io_buf;
            if (req->n_args > X1E_CDSP_MAX_INVOKE_ARGS ||
                hdr.payload_len < sizeof(*req) + (size_t)req->n_args * sizeof(x1e_npud_arg_desc_t)) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_arg_desc_t *descs = (const x1e_npud_arg_desc_t *)(io_buf + sizeof(*req));
            size_t in_cursor = sizeof(*req) + (size_t)req->n_args * sizeof(x1e_npud_arg_desc_t);

            x1e_npu_arg_t kargs[X1E_CDSP_MAX_INVOKE_ARGS];
            void *tmp_allocs[X1E_CDSP_MAX_INVOKE_ARGS];
            memset(kargs, 0, sizeof(kargs));
            memset(tmp_allocs, 0, sizeof(tmp_allocs));
            size_t total_out_bytes = 0u;
            int bad = 0;

            for (uint32_t i = 0u; i < req->n_args; ++i) {
                kargs[i].len = descs[i].len;
                if (descs[i].buf_id != 0u) {
                    int owns = 0;
                    for (int s = 0; s < (int)MAX_SHM_PER_CLIENT; ++s) {
                        uint64_t cap = shms[s].map_len ? (uint64_t)shms[s].map_len : shms[s].npu_buf.aligned_size;
                        if (shms[s].used && shms[s].npu_buf.buf_id == descs[i].buf_id &&
                            (uint64_t)descs[i].offset + descs[i].len <= cap) {
                            owns = 1;
                            break;
                        }
                    }
                    if (!owns) { bad = -EACCES; break; }
                    kargs[i].buf_id = descs[i].buf_id;
                    kargs[i].offset = descs[i].offset;
                    kargs[i].ptr = NULL;
                } else if (descs[i].len > 0u) {
                    if (descs[i].is_inline_in) {
                        if (in_cursor + descs[i].len > hdr.payload_len) { bad = -EINVAL; break; }
                        kargs[i].ptr = (void *)(io_buf + in_cursor);
                        in_cursor += descs[i].len;
                    } else if (descs[i].is_inline_out) {
                        tmp_allocs[i] = calloc(1u, descs[i].len);
                        if (!tmp_allocs[i]) { bad = -ENOMEM; break; }
                        kargs[i].ptr = tmp_allocs[i];
                        total_out_bytes += descs[i].len;
                    }
                }
            }

            if (bad != 0 || sizeof(x1e_npud_invoke_resp_t) + total_out_bytes > io_cap) {
                for (uint32_t i = 0u; i < req->n_args; ++i) free(tmp_allocs[i]);
                send_resp(cfd, hdr.cmd, bad ? bad : -E2BIG, NULL, 0u);
                break;
            }

            dsp_job_t j;
            memset(&j, 0, sizeof(j));
            j.op = DSP_JOB_INVOKE;
            j.handle = req->handle;
            j.sc = req->sc;
            j.args = req->n_args ? kargs : NULL;
            j.timeout_ms = req->timeout_ms ? req->timeout_ms : 15000u;
            uint64_t t0 = mono_us();
            int dsp_ret = submit_dsp_job_sync(&j, &cli_mu, &cli_cv);
            uint64_t dur = mono_us() - t0;
            uint32_t method = (req->sc >> 24) & 0x1Fu;
            record_invoke_stat(peer_name, method, dur, dsp_ret != 0, dsp_ret == -ETIMEDOUT);
            if (dsp_ret != 0) write_npud_stats_file();

            const size_t out_sz = sizeof(x1e_npud_invoke_resp_t) + total_out_bytes;
            uint8_t stack_out[4096];
            uint8_t *out_pkt = (out_sz <= sizeof(stack_out)) ? stack_out : (uint8_t *)malloc(out_sz);
            if (!out_pkt) {
                for (uint32_t i = 0u; i < req->n_args; ++i) free(tmp_allocs[i]);
                send_resp(cfd, hdr.cmd, -ENOMEM, NULL, 0u);
                break;
            }
            x1e_npud_invoke_resp_t r = { dsp_ret, (uint32_t)total_out_bytes };
            memcpy(out_pkt, &r, sizeof(r));
            size_t ooff = sizeof(r);
            for (uint32_t i = 0u; i < req->n_args; ++i) {
                if (tmp_allocs[i]) {
                    memcpy(out_pkt + ooff, tmp_allocs[i], descs[i].len);
                    ooff += descs[i].len;
                    free(tmp_allocs[i]);
                }
            }
            send_resp(cfd, hdr.cmd, 0, out_pkt, (uint32_t)ooff);
            if (out_pkt != stack_out) free(out_pkt);
            break;
        }

        case X1E_NPUD_CMD_BATCH_EXEC: {
            if (rx_fd >= 0) close(rx_fd);
            if (hdr.payload_len < sizeof(x1e_npud_batch_exec_req_t)) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_batch_exec_req_t *req = (const x1e_npud_batch_exec_req_t *)io_buf;
            size_t min_sz = sizeof(*req) +
                            (size_t)req->n_surfs * sizeof(x1e_npud_batch_surf_t) +
                            (size_t)req->n_args * sizeof(x1e_npud_arg_desc_t);
            if (req->n_args > X1E_CDSP_MAX_INVOKE_ARGS ||
                req->n_surfs > X1E_CDSP_MAX_INVOKE_ARGS ||
                hdr.payload_len < min_sz) {
                send_resp(cfd, hdr.cmd, -EINVAL, NULL, 0u);
                break;
            }
            const x1e_npud_batch_surf_t *sdescs = (const x1e_npud_batch_surf_t *)(io_buf + sizeof(*req));
            uint8_t is_surf_arg[X1E_CDSP_MAX_INVOKE_ARGS];
            memset(is_surf_arg, 0, sizeof(is_surf_arg));
            int sbad = 0;
            for (uint32_t k = 0u; k < req->n_surfs; ++k) {
                uint32_t idx = sdescs[k].arg_idx;
                if (sdescs[k].surface_id == 0u || idx >= req->n_args || is_surf_arg[idx]) {
                    sbad = -EINVAL;
                    break;
                }
                is_surf_arg[idx] = 1u;
            }
            if (sbad != 0) {
                send_resp(cfd, hdr.cmd, sbad, NULL, 0u);
                break;
            }

            const x1e_npud_arg_desc_t *descs = (const x1e_npud_arg_desc_t *)(io_buf + sizeof(*req) +
                                                (size_t)req->n_surfs * sizeof(x1e_npud_batch_surf_t));
            size_t in_cursor = min_sz;

            x1e_npu_arg_t kargs[X1E_CDSP_MAX_INVOKE_ARGS];
            void *tmp_allocs[X1E_CDSP_MAX_INVOKE_ARGS];
            memset(kargs, 0, sizeof(kargs));
            memset(tmp_allocs, 0, sizeof(tmp_allocs));
            size_t total_out_bytes = 0u;
            int bad = 0;

            for (uint32_t i = 0u; i < req->n_args; ++i) {
                if (is_surf_arg[i]) continue;
                kargs[i].len = descs[i].len;
                if (descs[i].buf_id != 0u) {
                    int owns = 0;
                    for (int s = 0; s < (int)MAX_SHM_PER_CLIENT; ++s) {
                        uint64_t cap = shms[s].map_len ? (uint64_t)shms[s].map_len : shms[s].npu_buf.aligned_size;
                        if (shms[s].used && shms[s].npu_buf.buf_id == descs[i].buf_id &&
                            (uint64_t)descs[i].offset + descs[i].len <= cap) {
                            owns = 1;
                            break;
                        }
                    }
                    if (!owns) { bad = -EACCES; break; }
                    kargs[i].buf_id = descs[i].buf_id;
                    kargs[i].offset = descs[i].offset;
                    kargs[i].ptr = NULL;
                } else if (descs[i].len > 0u) {
                    if (descs[i].is_inline_in) {
                        if (in_cursor + descs[i].len > hdr.payload_len) { bad = -EINVAL; break; }
                        kargs[i].ptr = (void *)(io_buf + in_cursor);
                        in_cursor += descs[i].len;
                    } else if (descs[i].is_inline_out) {
                        tmp_allocs[i] = calloc(1u, descs[i].len);
                        if (!tmp_allocs[i]) { bad = -ENOMEM; break; }
                        kargs[i].ptr = tmp_allocs[i];
                        total_out_bytes += descs[i].len;
                    }
                }
            }

            if (bad != 0 || sizeof(x1e_npud_invoke_resp_t) + total_out_bytes > io_cap) {
                for (uint32_t i = 0u; i < req->n_args; ++i) free(tmp_allocs[i]);
                send_resp(cfd, hdr.cmd, bad ? bad : -E2BIG, NULL, 0u);
                break;
            }

            dsp_job_t j;
            memset(&j, 0, sizeof(j));
            j.op = DSP_JOB_BATCH_EXEC;
            j.handle = req->handle;
            j.sc = req->sc;
            j.args = req->n_args ? kargs : NULL;
            j.timeout_ms = req->timeout_ms ? req->timeout_ms : 15000u;
            j.batch_surfs = req->n_surfs ? sdescs : NULL;
            j.batch_n_surfs = req->n_surfs;
            j.dsp_ret = -1;

            uint64_t t0 = mono_us();
            int jrc = submit_dsp_job_sync(&j, &cli_mu, &cli_cv);
            uint64_t dur = mono_us() - t0;
            if (jrc != 0) {
                for (uint32_t i = 0u; i < req->n_args; ++i) free(tmp_allocs[i]);
                send_resp(cfd, hdr.cmd, jrc, NULL, 0u);
                break;
            }

            int dsp_ret = j.dsp_ret;
            uint32_t method = (req->sc >> 24) & 0x1Fu;
            record_invoke_stat(peer_name, method, dur, dsp_ret != 0, dsp_ret == -ETIMEDOUT);
            if (dsp_ret != 0) write_npud_stats_file();

            const size_t out_sz = sizeof(x1e_npud_invoke_resp_t) + total_out_bytes;
            uint8_t stack_out[4096];
            uint8_t *out_pkt = (out_sz <= sizeof(stack_out)) ? stack_out : (uint8_t *)malloc(out_sz);
            if (!out_pkt) {
                for (uint32_t i = 0u; i < req->n_args; ++i) free(tmp_allocs[i]);
                send_resp(cfd, hdr.cmd, -ENOMEM, NULL, 0u);
                break;
            }
            x1e_npud_invoke_resp_t r = { dsp_ret, (uint32_t)total_out_bytes };
            memcpy(out_pkt, &r, sizeof(r));
            size_t ooff = sizeof(r);
            for (uint32_t i = 0u; i < req->n_args; ++i) {
                if (tmp_allocs[i]) {
                    memcpy(out_pkt + ooff, tmp_allocs[i], descs[i].len);
                    ooff += descs[i].len;
                    free(tmp_allocs[i]);
                }
            }
            send_resp(cfd, hdr.cmd, 0, out_pkt, (uint32_t)ooff);
            if (out_pkt != stack_out) free(out_pkt);
            break;
        }

        case X1E_NPUD_CMD_STATS: {
            if (rx_fd >= 0) close(rx_fd);
            write_npud_stats_file();
            x1e_npud_stats_resp_t st;
            build_stats_resp(&st);
            send_resp(cfd, hdr.cmd, 0, &st, sizeof(st));
            break;
        }

        default:
            if (rx_fd >= 0) close(rx_fd);
            send_resp(cfd, hdr.cmd, -ENOTSUP, NULL, 0u);
            break;
        }
    }

    for (int i = 0; i < (int)MAX_MOD_PER_CLIENT; ++i) {
        if (mods[i].used && !mods[i].is_builtin && mods[i].handle) {
            dsp_job_t j;
            memset(&j, 0, sizeof(j));
            j.op = DSP_JOB_MOD_CLOSE;
            j.handle = mods[i].handle;
            (void)submit_dsp_job(&j);
        }
    }
    for (int i = 0; i < (int)MAX_SHM_PER_CLIENT; ++i) {
        if (shms[i].used) {
            dsp_job_t j;
            memset(&j, 0, sizeof(j));
            j.op = DSP_JOB_FREE;
            j.buf = &shms[i].npu_buf;
            (void)submit_dsp_job(&j);
            if (shms[i].map_ptr && shms[i].map_len)
                munmap(shms[i].map_ptr, shms[i].map_len);
            shms[i].used = 0;
            atomic_fetch_sub(&g_active_bufs, 1u);
        }
    }
    pthread_cond_destroy(&cli_cv);
    pthread_mutex_destroy(&cli_mu);
    free(io_buf);
    close(cfd);
    atomic_fetch_sub(&g_active_clients, 1u);
    return NULL;
}

int main(void) {
    // Privileged IOSurface requests must not be exposed to all local accounts.
    struct group *admin = getgrnam("admin");
    if (geteuid() != 0 || !admin) {
        fputs("Run x1e-npud as root on a dedicated macOS test machine.\n", stderr);
        return 1;
    }
    gid_t admin_gid = admin->gr_gid;
    umask(0077);
    setenv("X1E_NPU_DAEMON", "0", 1);
    const char *unvote_env = getenv("X1E_NPUD_IDLE_UNVOTE_SEC");
    if (unvote_env && unvote_env[0]) {
        g_idle_unvote_sec = (uint32_t)strtoul(unvote_env, NULL, 10);
    }
    g_start_mono_sec = mono_sec();
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    if (pthread_create(&g_dsp_thread, NULL, dsp_worker_main, NULL) != 0) {
        fprintf(stderr, "[x1e-npud] FATAL: pthread_create dsp_worker failed\n");
        return 1;
    }

    dsp_job_t init_job;
    memset(&init_job, 0, sizeof(init_job));
    init_job.op = DSP_JOB_INIT;
    if (submit_dsp_job(&init_job) != 0) {
        fprintf(stderr, "[x1e-npud] FATAL: DSP init failed (%d)\n", init_job.rc);
        dsp_job_t sd = { .op = DSP_JOB_SHUTDOWN };
        (void)submit_dsp_job(&sd);
        pthread_join(g_dsp_thread, NULL);
        return 2;
    }

    unlink(X1E_NPUD_SOCK_PATH);
    int lsock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lsock < 0) {
        perror("socket");
        return 3;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", X1E_NPUD_SOCK_PATH);
    if (bind(lsock, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lsock, 64) != 0) {
        perror("bind/listen");
        close(lsock);
        return 4;
    }
    if (chown(X1E_NPUD_SOCK_PATH, 0, admin_gid) || chmod(X1E_NPUD_SOCK_PATH, 0660)) {
        perror("x1e-npud socket permissions");
        close(lsock);
        unlink(X1E_NPUD_SOCK_PATH);
        return 4;
    }
    write_npud_stats_file();

    fprintf(stderr, "[x1e-npud] READY pid=%d arch=0x%x hvx=%u vtcm=%uKB hmx_flags=0x%x hmx_lock=%d mhz=%u mod=0x%x\n",
            getpid(), g_arch, g_hvx, g_vtcm_kb, g_hmx_flags, g_hmx_lock_rc, g_hmx_mhz, g_builtin_mod);
    fflush(stderr);

    uint64_t last_stats_sec = mono_sec();
    uint64_t last_stats_inv = 0u;
    while (!g_stop) {
        struct pollfd pfd = { lsock, POLLIN, 0 };
        int prc = poll(&pfd, 1, 500);
        if (prc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        uint64_t now_s = mono_sec();
        pthread_mutex_lock(&g_stat_mu);
        uint64_t cur_inv = g_total_invokes;
        pthread_mutex_unlock(&g_stat_mu);
        if (cur_inv != last_stats_inv || (now_s >= last_stats_sec && now_s - last_stats_sec >= 2u)) {
            write_npud_stats_file();
            last_stats_inv = cur_inv;
            last_stats_sec = now_s;
        }
        if (prc == 0) continue;
        int cfd = accept(lsock, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            break;
        }
        int nosig = 1;
        setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &nosig, sizeof(nosig));
        pthread_t th;
        pthread_attr_t pat;
        pthread_attr_init(&pat);
        pthread_attr_setdetachstate(&pat, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &pat, client_thread, (void *)(intptr_t)cfd) != 0) {
            close(cfd);
        }
        pthread_attr_destroy(&pat);
    }

    unlink(X1E_NPUD_SOCK_PATH);
    close(lsock);
    dsp_job_t sd_job;
    memset(&sd_job, 0, sizeof(sd_job));
    sd_job.op = DSP_JOB_SHUTDOWN;
    (void)submit_dsp_job(&sd_job);
    pthread_join(g_dsp_thread, NULL);
    return 0;
}
