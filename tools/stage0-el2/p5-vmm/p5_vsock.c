/* Clean-room VirtIO 1.2 MMIO v2 vsock device (CID=3) for P5 x1e-docker-vmm.
 * Exposes p5_vsock_connect(dst_port) which returns a standard blocking/nonblocking POSIX
 * socketpair fd bridged cleanly to a guest AF_VSOCK stream connection.
 */
#include "p5_virtio.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define VSOCK_GUEST_CID 3ULL
#define VSOCK_HOST_CID  2ULL

#define VSOCK_TYPE_STREAM    1U
#define VSOCK_OP_REQUEST     1U
#define VSOCK_OP_RESPONSE    2U
#define VSOCK_OP_RST         3U
#define VSOCK_OP_SHUTDOWN    4U
#define VSOCK_OP_RW          5U
#define VSOCK_OP_CREDIT_UPD  6U
#define VSOCK_OP_CREDIT_REQ  7U

#define VSOCK_SHUT_RECV 1U
#define VSOCK_SHUT_SEND 2U

#define VSOCK_MAX_CONNS 64
#define VSOCK_BUF_SZ    (256U * 1024U)
#define VSOCK_PKT_MAX   (32U * 1024U)

struct p5_vsock_hdr {
    uint64_t src_cid;
    uint64_t dst_cid;
    uint32_t src_port;
    uint32_t dst_port;
    uint32_t len;
    uint16_t type;
    uint16_t op;
    uint32_t flags;
    uint32_t buf_alloc;
    uint32_t fwd_cnt;
} __attribute__((packed));

enum vsock_state {
    VS_FREE = 0,
    VS_CONNECTING,
    VS_OPEN,
    VS_CLOSING,
};

struct vsock_conn {
    enum vsock_state state;
    uint32_t host_port;
    uint32_t guest_port;
    int sp_fd; /* host-side end of socketpair */
    /* Guest -> Host rx ring (we buffer until sp_fd drains it) */
    uint8_t *rx_buf;
    uint32_t rx_head, rx_len;
    uint32_t rx_fwd_cnt;
    uint32_t last_sent_fwd;
    /* Guest credit */
    uint32_t peer_buf_alloc;
    uint32_t peer_fwd_cnt;
    uint32_t tx_cnt;
    /* Pending control flags */
    int need_req;
    int need_rst;
    int need_shut_flags;
    int need_credit_upd;
    int guest_shut_send;
    int host_eof;
    int host_shut_sent;
    pthread_cond_t open_cv;
    int open_result; /* 0 pending, 1 ok, -1 fail */
};

static struct p5_mmio_dev g_vs_dev;
static pthread_mutex_t g_vs_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_vs_cv = PTHREAD_COND_INITIALIZER;
static pthread_t g_vs_thr;
static int g_vs_stop = 0;
static int g_vs_started = 0;
static uint32_t g_next_port = 40000;
static struct vsock_conn g_vc[VSOCK_MAX_CONNS];

static int vsock_send_pkt_locked(uint32_t src_port, uint32_t dst_port, uint16_t op,
                                 uint32_t flags, uint32_t buf_alloc, uint32_t fwd_cnt,
                                 const uint8_t *payload, uint32_t plen) {
    struct p5_vqueue *rxq = &g_vs_dev.q[0];
    uint16_t head = 0;
    if (!p5_vq_pop(rxq, &head)) return 0;
    struct p5_iov_seg in_s[32], out_s[8];
    int nin = 0, nout = 0;
    if (p5_vq_gather(rxq, head, in_s, 32, &nin, out_s, 8, &nout) != 0 || nin < 1) {
        p5_vq_push(&g_vs_dev, rxq, head, 0);
        return -1;
    }
    struct p5_vsock_hdr h;
    memset(&h, 0, sizeof(h));
    h.src_cid = VSOCK_HOST_CID;
    h.dst_cid = VSOCK_GUEST_CID;
    h.src_port = src_port;
    h.dst_port = dst_port;
    h.len = plen;
    h.type = VSOCK_TYPE_STREAM;
    h.op = op;
    h.flags = flags;
    h.buf_alloc = buf_alloc;
    h.fwd_cnt = fwd_cnt;
    p5_iov_write(in_s, nin, 0, &h, sizeof(h));
    if (plen > 0 && payload) p5_iov_write(in_s, nin, sizeof(h), payload, plen);
    p5_vq_push(&g_vs_dev, rxq, head, (uint32_t)(sizeof(h) + plen));
    return 1;
}

static struct vsock_conn *vs_find_locked(uint32_t host_port, uint32_t guest_port) {
    for (int i = 0; i < VSOCK_MAX_CONNS; i++) {
        if (g_vc[i].state != VS_FREE && g_vc[i].host_port == host_port && g_vc[i].guest_port == guest_port)
            return &g_vc[i];
    }
    return NULL;
}

static void vs_free_locked(struct vsock_conn *c) {
    if (c->sp_fd >= 0) { close(c->sp_fd); c->sp_fd = -1; }
    c->state = VS_FREE;
    c->rx_head = c->rx_len = 0;
    c->need_req = c->need_rst = c->need_shut_flags = c->need_credit_upd = 0;
    c->guest_shut_send = c->host_eof = c->host_shut_sent = 0;
    c->open_result = -1;
    pthread_cond_broadcast(&c->open_cv);
}

static void vs_process_tx_locked(void) {
    struct p5_vqueue *txq = &g_vs_dev.q[1];
    uint16_t head = 0;
    while (p5_vq_pop(txq, &head)) {
        struct p5_iov_seg in_s[8], out_s[32];
        int nin = 0, nout = 0;
        if (p5_vq_gather(txq, head, in_s, 8, &nin, out_s, 32, &nout) != 0 || nout < 1) {
            p5_vq_push(&g_vs_dev, txq, head, 0);
            continue;
        }
        struct p5_vsock_hdr h;
        if (p5_iov_read(out_s, nout, 0, &h, sizeof(h)) != sizeof(h)) {
            p5_vq_push(&g_vs_dev, txq, head, 0);
            continue;
        }
        struct vsock_conn *c = vs_find_locked(h.dst_port, h.src_port);
        if (c) {
            c->peer_buf_alloc = h.buf_alloc;
            c->peer_fwd_cnt = h.fwd_cnt;
        }
        switch (h.op) {
        case VSOCK_OP_RESPONSE:
            if (c && c->state == VS_CONNECTING) {
                c->state = VS_OPEN;
                c->open_result = 1;
                pthread_cond_broadcast(&c->open_cv);
            }
            break;
        case VSOCK_OP_RST:
            if (c) {
                c->open_result = -1;
                pthread_cond_broadcast(&c->open_cv);
                vs_free_locked(c);
            }
            break;
        case VSOCK_OP_SHUTDOWN:
            if (c) {
                if (h.flags & VSOCK_SHUT_SEND) c->guest_shut_send = 1;
                if (h.flags & VSOCK_SHUT_RECV) {
                    if (c->sp_fd >= 0) shutdown(c->sp_fd, SHUT_RD);
                }
            }
            break;
        case VSOCK_OP_RW:
            if (c && c->state == VS_OPEN && h.len > 0) {
                uint32_t room = VSOCK_BUF_SZ - c->rx_len;
                uint32_t take = (h.len < room) ? h.len : room;
                if (take < h.len) fprintf(stderr, "[vsock] DROP %u B (rx buf full)\n", h.len - take);
                uint8_t tmp[4096];
                size_t off = 0;
                while (off < take) {
                    size_t chunk = (take - off < sizeof(tmp)) ? (take - off) : sizeof(tmp);
                    p5_iov_read(out_s, nout, sizeof(h) + off, tmp, chunk);
                    uint32_t tail = (c->rx_head + c->rx_len) % VSOCK_BUF_SZ;
                    uint32_t first = VSOCK_BUF_SZ - tail;
                    if (first >= chunk) {
                        memcpy(c->rx_buf + tail, tmp, chunk);
                    } else {
                        memcpy(c->rx_buf + tail, tmp, first);
                        memcpy(c->rx_buf, tmp + first, chunk - first);
                    }
                    c->rx_len += (uint32_t)chunk;
                    off += chunk;
                }
                c->need_credit_upd = 1;
            }
            break;
        case VSOCK_OP_CREDIT_REQ:
            if (c) c->need_credit_upd = 1;
            break;
        case VSOCK_OP_CREDIT_UPD:
            break;
        case VSOCK_OP_REQUEST:
            /* Guest-initiated connections not used in P5; reply RST. */
            (void)vsock_send_pkt_locked(h.dst_port, h.src_port, VSOCK_OP_RST, 0, 0, 0, NULL, 0);
            break;
        default:
            break;
        }
        p5_vq_push(&g_vs_dev, txq, head, 0);
    }
}

static int rxq_peek_data_cap_locked(uint32_t *out_cap) {
    struct p5_vqueue *rxq = &g_vs_dev.q[0];
    if (!rxq->ready || rxq->num == 0 || !rxq->avail_addr) return 0;
    struct p5_virtq_avail *av = (struct p5_virtq_avail *)p5_gpa_to_ptr(rxq->avail_addr, 4 + rxq->num * 2);
    if (!av) return 0;
    uint16_t idx = __atomic_load_n(&av->idx, __ATOMIC_ACQUIRE);
    if (rxq->last_avail == idx) return 0;
    uint16_t head = av->ring[rxq->last_avail % rxq->num];
    struct p5_iov_seg in_s[32], out_s[8];
    int nin = 0, nout = 0;
    if (p5_vq_gather(rxq, head, in_s, 32, &nin, out_s, 8, &nout) != 0 || nin < 1) {
        if (out_cap) *out_cap = 0;
        return 1;
    }
    size_t tot = p5_iov_total(in_s, nin);
    if (out_cap) *out_cap = (tot > sizeof(struct p5_vsock_hdr)) ? (uint32_t)(tot - sizeof(struct p5_vsock_hdr)) : 0;
    return 1;
}

static int rxq_has_desc_locked(void) {
    return rxq_peek_data_cap_locked(NULL);
}

static void *vsock_io_thread(void *arg) {
    (void)arg;
    struct pollfd pfds[VSOCK_MAX_CONNS];
    int pmap[VSOCK_MAX_CONNS];
    while (1) {
        int nfds = 0;
        pthread_mutex_lock(&g_vs_mu);
        if (g_vs_stop) { pthread_mutex_unlock(&g_vs_mu); break; }
        vs_process_tx_locked();
        /* Safe RX pumping: only recv() from sp_fd if rxq actually has a free descriptor */
        struct p5_vqueue *rxq = &g_vs_dev.q[0];
        if (rxq->ready && rxq->num > 0) {
            for (int i = 0; i < VSOCK_MAX_CONNS; i++) {
                struct vsock_conn *c = &g_vc[i];
                if (c->state == VS_FREE) continue;
                if (c->need_rst) {
                    if (rxq_has_desc_locked() &&
                        vsock_send_pkt_locked(c->host_port, c->guest_port, VSOCK_OP_RST, 0, 0, 0, NULL, 0) > 0)
                        vs_free_locked(c);
                    continue;
                }
                if (c->need_req && rxq_has_desc_locked()) {
                    if (vsock_send_pkt_locked(c->host_port, c->guest_port, VSOCK_OP_REQUEST, 0,
                                              VSOCK_BUF_SZ, c->rx_fwd_cnt, NULL, 0) > 0)
                        c->need_req = 0;
                }
                if (c->need_shut_flags && rxq_has_desc_locked()) {
                    if (vsock_send_pkt_locked(c->host_port, c->guest_port, VSOCK_OP_SHUTDOWN,
                                              (uint32_t)c->need_shut_flags, VSOCK_BUF_SZ, c->rx_fwd_cnt, NULL, 0) > 0)
                        c->need_shut_flags = 0;
                }
                while (c->sp_fd >= 0 && c->rx_len > 0) {
                    uint32_t first = VSOCK_BUF_SZ - c->rx_head;
                    if (first > c->rx_len) first = c->rx_len;
                    ssize_t n = send(c->sp_fd, c->rx_buf + c->rx_head, first, MSG_DONTWAIT);
                    if (n > 0) {
                        c->rx_head = (c->rx_head + (uint32_t)n) % VSOCK_BUF_SZ;
                        c->rx_len -= (uint32_t)n;
                        c->rx_fwd_cnt += (uint32_t)n;
                        if (c->rx_fwd_cnt - c->last_sent_fwd >= (VSOCK_BUF_SZ / 4))
                            c->need_credit_upd = 1;
                    } else {
                        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                        c->need_rst = 1;
                        break;
                    }
                }
                if (c->state == VS_OPEN && c->guest_shut_send && c->rx_len == 0 && !c->host_shut_sent) {
                    if (c->sp_fd >= 0) shutdown(c->sp_fd, SHUT_WR);
                    c->host_shut_sent = 1;
                    if (c->host_eof) c->need_rst = 1;
                }
                while (c->state == VS_OPEN && c->sp_fd >= 0 && !c->host_eof) {
                    uint32_t cap = 0;
                    if (!rxq_peek_data_cap_locked(&cap) || cap == 0) break;
                    int32_t diff = (int32_t)(c->peer_buf_alloc - (c->tx_cnt - c->peer_fwd_cnt));
                    if (diff <= 0) break;
                    uint32_t want = (uint32_t)diff;
                    if (want > cap) want = cap;
                    if (want > VSOCK_PKT_MAX) want = VSOCK_PKT_MAX;
                    uint8_t buf[VSOCK_PKT_MAX];
                    ssize_t n = recv(c->sp_fd, buf, want, MSG_DONTWAIT);
                    if (n > 0) {
                        if (vsock_send_pkt_locked(c->host_port, c->guest_port, VSOCK_OP_RW, 0,
                                                  VSOCK_BUF_SZ, c->rx_fwd_cnt, buf, (uint32_t)n) > 0) {
                            c->tx_cnt += (uint32_t)n;
                            c->last_sent_fwd = c->rx_fwd_cnt;
                            c->need_credit_upd = 0;
                        }
                    } else if (n == 0) {
                        c->host_eof = 1;
                        c->need_shut_flags |= VSOCK_SHUT_SEND;
                        if (c->guest_shut_send && c->rx_len == 0) c->need_rst = 1;
                        break;
                    } else {
                        if (errno != EAGAIN && errno != EWOULDBLOCK) c->need_rst = 1;
                        break;
                    }
                }
                if (c->need_credit_upd && c->state == VS_OPEN && rxq_has_desc_locked()) {
                    if (vsock_send_pkt_locked(c->host_port, c->guest_port, VSOCK_OP_CREDIT_UPD, 0,
                                              VSOCK_BUF_SZ, c->rx_fwd_cnt, NULL, 0) > 0) {
                        c->last_sent_fwd = c->rx_fwd_cnt;
                        c->need_credit_upd = 0;
                    }
                }
                if (c->state != VS_FREE && c->sp_fd >= 0) {
                    short ev = 0;
                    if (!c->host_eof) ev |= POLLIN;
                    if (c->rx_len > 0) ev |= POLLOUT;
                    if (ev) {
                        pfds[nfds].fd = c->sp_fd;
                        pfds[nfds].events = ev;
                        pfds[nfds].revents = 0;
                        pmap[nfds] = i;
                        nfds++;
                    }
                }
            }
        }
        pthread_mutex_unlock(&g_vs_mu);
        (void)pmap;
        if (nfds > 0) (void)poll(pfds, (nfds_t)nfds, 2);
        else usleep(2000);
    }
    return NULL;
}

int p5_vsock_init(void) {
    memset(&g_vs_dev, 0, sizeof(g_vs_dev));
    g_vs_dev.device_id = 19; /* virtio-vsock */
    g_vs_dev.spi_intid = P5_VSOCK_IRQ;
    g_vs_dev.dev_features = (1ULL << 32); /* VIRTIO_F_VERSION_1 */
    g_vs_dev.nqueues = 3; /* 0=rx, 1=tx, 2=event */
    g_vs_dev.q[0].max_num = 256;
    g_vs_dev.q[1].max_num = 256;
    g_vs_dev.q[2].max_num = 16;
    for (int i = 0; i < VSOCK_MAX_CONNS; i++) {
        memset(&g_vc[i], 0, sizeof(g_vc[i]));
        g_vc[i].sp_fd = -1;
        g_vc[i].rx_buf = (uint8_t *)malloc(VSOCK_BUF_SZ);
        pthread_cond_init(&g_vc[i].open_cv, NULL);
    }
    g_vs_stop = 0;
    if (pthread_create(&g_vs_thr, NULL, vsock_io_thread, NULL) != 0) return -errno;
    g_vs_started = 1;
    return 0;
}

void p5_vsock_shutdown(void) {
    pthread_mutex_lock(&g_vs_mu);
    int active_total = 0, active_2375 = 0, active_2376 = 0;
    for (int i = 0; i < VSOCK_MAX_CONNS; i++) {
        if (g_vc[i].state != VS_FREE) {
            active_total++;
            if (g_vc[i].guest_port == 2375) active_2375++;
            else if (g_vc[i].guest_port == 2376) active_2376++;
        }
    }
    fprintf(stderr, "[vsock] shutdown active_total=%d (port2375=%d port2376=%d)\n",
            active_total, active_2375, active_2376);
    g_vs_stop = 1;
    for (int i = 0; i < VSOCK_MAX_CONNS; i++) {
        if (g_vc[i].state != VS_FREE) vs_free_locked(&g_vc[i]);
    }
    pthread_cond_broadcast(&g_vs_cv);
    pthread_mutex_unlock(&g_vs_mu);
    if (g_vs_started) { pthread_join(g_vs_thr, NULL); g_vs_started = 0; }
    for (int i = 0; i < VSOCK_MAX_CONNS; i++) {
        free(g_vc[i].rx_buf);
        g_vc[i].rx_buf = NULL;
    }
}

int p5_vsock_connect(uint32_t dst_port) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -1;
    int fl = fcntl(fds[1], F_GETFL, 0);
    if (fl >= 0) fcntl(fds[1], F_SETFL, fl | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
    int one = 1;
    setsockopt(fds[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    setsockopt(fds[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

    pthread_mutex_lock(&g_vs_mu);
    int slot = -1;
    for (int i = 0; i < VSOCK_MAX_CONNS; i++) {
        if (g_vc[i].state == VS_FREE) { slot = i; break; }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_vs_mu);
        close(fds[0]); close(fds[1]);
        return -1;
    }
    struct vsock_conn *c = &g_vc[slot];
    c->state = VS_CONNECTING;
    c->host_port = g_next_port++;
    c->guest_port = dst_port;
    c->sp_fd = fds[1];
    c->rx_head = c->rx_len = c->rx_fwd_cnt = c->last_sent_fwd = 0;
    c->peer_buf_alloc = c->peer_fwd_cnt = c->tx_cnt = 0;
    c->need_req = 1;
    c->need_rst = c->need_shut_flags = c->need_credit_upd = 0;
    c->guest_shut_send = c->host_eof = c->host_shut_sent = 0;
    c->open_result = 0;

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 10;
    while (c->open_result == 0 && !g_vs_stop) {
        if (pthread_cond_timedwait(&c->open_cv, &g_vs_mu, &ts) == ETIMEDOUT) break;
    }
    int ok = (c->open_result == 1);
    if (!ok) {
        if (c->state != VS_FREE) vs_free_locked(c);
        pthread_mutex_unlock(&g_vs_mu);
        close(fds[0]);
        return -1;
    }
    pthread_mutex_unlock(&g_vs_mu);
    return fds[0];
}

uint64_t p5_vsock_mmio_read(uint64_t off) {
    pthread_mutex_lock(&g_vs_mu);
    int handled = 0;
    uint64_t v = p5_vdev_common_read(&g_vs_dev, off, &handled);
    if (!handled && off >= 0x100 && off < 0x108) {
        v = (off == 0x100) ? (uint32_t)VSOCK_GUEST_CID : (uint32_t)(VSOCK_GUEST_CID >> 32);
    }
    pthread_mutex_unlock(&g_vs_mu);
    return v;
}

void p5_vsock_mmio_write(uint64_t off, uint64_t val) {
    pthread_mutex_lock(&g_vs_mu);
    uint32_t nq = UINT32_MAX;
    p5_vdev_common_write(&g_vs_dev, off, val, &nq);
    if (nq == 1) vs_process_tx_locked();
    pthread_cond_broadcast(&g_vs_cv);
    pthread_mutex_unlock(&g_vs_mu);
}
