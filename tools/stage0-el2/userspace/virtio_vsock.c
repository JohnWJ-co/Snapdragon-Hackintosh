/* Clean-room freestanding virtio-mmio v2 + virtio-vsock (CID=3) device for vmm.c (D2).
 * Supports 32 concurrent connections, 128 KiB bidirectional ring buffers per connection,
 * strict credit flow control with CREDIT_REQ/UPD, half-close state machine, SYS_poll multiplexing,
 * immediate QueueNotify pumping, and generic host TCP <-> guest AF_VSOCK port forwarding.
 * Written from scratch against the VirtIO 1.2 specification.
 */
#define X1E_NO_MEM_DEFS 1
#include "e4_common.h"
typedef unsigned short uint16_t;
typedef short int16_t;

#define SYS_recvfrom   29
#define SYS_accept     30
#define SYS_ioctl      54
#define SYS_fcntl      92
#define SYS_socket     97
#define SYS_connect    98
#define SYS_bind       104
#define SYS_setsockopt 105
#define SYS_listen     106
#define SYS_sendto     133
#define SYS_shutdown   134
#define SYS_poll       230

#define AF_INET        2
#define SOCK_STREAM    1
#define SOCK_DGRAM     2
#define SOL_SOCKET     0xFFFF
#define SO_REUSEADDR   0x0004
#define F_GETFL        3
#define F_SETFL        4
#define O_NONBLOCK     0x0004
#define MSG_DONTWAIT   0x0080
#define EAGAIN_DARWIN  35
#define EINPROGRESS_D  36

#define POLLIN_D       0x0001
#define POLLOUT_D      0x0004
#define POLLERR_D      0x0008
#define POLLHUP_D      0x0010

#define IFF_UP         0x1
#define IFF_RUNNING    0x40
#define SIOCSIFFLAGS   0x80206910UL
#define SIOCGIFFLAGS   0xC0206911UL
#define SIOCAIFADDR    0x8040691AUL

#define GUEST_CID      3ULL
#define HOST_CID       2ULL

/* virtio-vsock packet types & ops */
#define VIRTIO_VSOCK_TYPE_STREAM    1
#define VIRTIO_VSOCK_OP_INVALID     0
#define VIRTIO_VSOCK_OP_REQUEST     1
#define VIRTIO_VSOCK_OP_RESPONSE    2
#define VIRTIO_VSOCK_OP_RST         3
#define VIRTIO_VSOCK_OP_SHUTDOWN    4
#define VIRTIO_VSOCK_OP_RW          5
#define VIRTIO_VSOCK_OP_CREDIT_UPD  6
#define VIRTIO_VSOCK_OP_CREDIT_REQ  7

#define VSOCK_SHUT_RECV 1U
#define VSOCK_SHUT_SEND 2U

#define VIRTQ_DESC_F_NEXT   1
#define VIRTQ_DESC_F_WRITE  2

struct virtq_desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed));

struct virtq_avail {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];
};

struct virtq_used_elem {
    uint32_t id;
    uint32_t len;
};

struct virtq_used {
    uint16_t flags;
    uint16_t idx;
    struct virtq_used_elem ring[];
};

struct vsock_hdr {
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

struct darwin_sockaddr_in {
    uint8_t  sin_len;
    uint8_t  sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t  sin_zero[8];
};

struct darwin_ifreq {
    char ifr_name[16];
    union {
        int16_t  ifru_flags;
        uint8_t  pad[16];
    } u;
};

struct darwin_ifaliasreq {
    char ifra_name[16];
    struct darwin_sockaddr_in ifra_addr;
    struct darwin_sockaddr_in ifra_broadaddr;
    struct darwin_sockaddr_in ifra_mask;
};

struct darwin_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

static inline uint16_t bswap16(uint16_t x) { return (uint16_t)((x >> 8) | (x << 8)); }
static inline uint32_t bswap32(uint32_t x) {
    return ((x & 0xFFU) << 24) | ((x & 0xFF00U) << 8) | ((x & 0xFF0000U) >> 8) | ((x >> 24) & 0xFFU);
}

static uint8_t *g_ram;
static uint64_t g_ram_base, g_ram_size;
static int g_cons = 1;
static int g_net_ready = 0;
static uint32_t g_lock = 0;
static uint64_t g_last_poll_tick = 0;
static uint64_t g_poll_interval = 4000;
static uint64_t g_hz = 19200000ULL;
static volatile int g_need_kick_poll = 0;
static volatile int g_active_count = 0;

/* Stats */
static uint64_t g_stat_total_conns = 0;
static uint64_t g_stat_tx_bytes = 0;
static uint64_t g_stat_rx_bytes = 0;
static uint64_t g_stat_credit_upd = 0;
static uint64_t g_stat_credit_req = 0;
static uint32_t g_stat_min_rx_cap = 0xFFFFFFFFU;
static uint32_t g_stat_max_rx_cap = 0;

/* Generic TCP <-> vsock port forward table */
#define MAX_FWDS 16
struct vsock_fwd {
    uint16_t host_port;
    uint32_t guest_port;
    int listen_fd;
};
static struct vsock_fwd g_fwds[MAX_FWDS];
static uint32_t g_nfwds = 0;

/* virtio-mmio v2 registers */
static uint32_t g_dev_feat_sel = 0;
static uint32_t g_drv_feat_sel = 0;
static uint32_t g_drv_feat[2];
static uint32_t g_qsel = 0;
static uint32_t g_status = 0;
static uint32_t g_isr = 0;

struct vq_state {
    uint32_t num;
    uint32_t ready;
    uint64_t desc_pa;
    uint64_t avail_pa;
    uint64_t used_pa;
    uint16_t last_avail;
};
static struct vq_state g_vq[3]; /* 0: RX, 1: TX, 2: Event */

/* TCP <-> vsock stream table (dynamically mapped to keep BSS small) */
#define MAX_CONNS 32
#define BUF_SZ    131072U   /* 128 KiB per direction */
#define BUF_MASK  (BUF_SZ - 1U)

enum conn_state {
    CS_FREE = 0,
    CS_CONNECTING = 1,
    CS_OPEN = 2,
};

/* Per-connection pending control flags (never dropped when RX ring is full) */
#define P_REQ        (1U << 0)
#define P_CREDIT_UPD (1U << 1)
#define P_CREDIT_REQ (1U << 2)
#define P_SHUT_SEND  (1U << 3)
#define P_RST        (1U << 4)

struct vsock_conn {
    enum conn_state state;
    int fd;
    uint32_t src_port;
    uint32_t dst_port;
    uint32_t pending;
    uint32_t tx_cnt;
    uint32_t rx_fwd_cnt;
    uint32_t rx_last_advertised;
    uint32_t peer_buf_alloc;
    uint32_t peer_fwd_cnt;
    uint32_t credit_req_sent;
    uint32_t host_rd_eof;
    uint32_t sent_shut_send;
    uint32_t guest_wr_eof;
    uint32_t guest_rd_eof;
    uint32_t host_wr_shut;
    uint64_t connect_tick;
    uint32_t h2g_head, h2g_tail;
    uint32_t g2h_head, g2h_tail;
    uint8_t  h2g[BUF_SZ];
    uint8_t  g2h[BUF_SZ];
};
static struct vsock_conn *g_conns = 0;
static uint32_t g_next_port = 40000U;

/* Pending stateless RST queue (for unknown connections) */
#define MAX_CTRL 256
static struct vsock_hdr g_ctrl_q[MAX_CTRL];
static uint32_t g_ctrl_head = 0, g_ctrl_tail = 0;

static inline void vlock(void) { while (__atomic_exchange_n(&g_lock, 1U, __ATOMIC_ACQUIRE)) yield_cpu(); }
static inline void vunlock(void) { __atomic_store_n(&g_lock, 0U, __ATOMIC_RELEASE); }

static uint8_t *gpa_ptr(uint64_t gpa, uint64_t len) {
    if (gpa < g_ram_base || gpa >= g_ram_base + g_ram_size) return 0;
    if (len > (g_ram_base + g_ram_size) - gpa) return 0;
    return g_ram + (gpa - g_ram_base);
}

static void vsock_log_line(struct line *l) {
    say(g_cons, l);
}

static void vsock_log(const char *s, uint64_t v) {
    struct line l = { .n = 0 };
    put(&l, "[x1e-vsock] ");
    put(&l, s);
    if (v != (uint64_t)-1) { put(&l, " "); num(&l, v); }
    vsock_log_line(&l);
}

static int64_t sc(uint64_t n, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, int *err) {
    int e = 0;
    int64_t r = darwin_syscall6(n, a0, a1, a2, a3, a4, a5, &e);
    if (err) *err = e;
    return r;
}

static int set_nonblock(int fd) {
    int e = 0;
    int64_t fl = sc(SYS_fcntl, (uint64_t)fd, F_GETFL, 0, 0, 0, 0, &e);
    if (fl < 0) return -1;
    return sc(SYS_fcntl, (uint64_t)fd, F_SETFL, (uint64_t)(fl | O_NONBLOCK), 0, 0, 0, &e) < 0 ? -1 : 0;
}

static int open_listen_port(uint16_t port) {
    int e = 0;
    int lfd = (int)sc(SYS_socket, AF_INET, SOCK_STREAM, 0, 0, 0, 0, &e);
    if (lfd < 0) {
        vsock_log("ERROR: socket failed errno", (uint64_t)e);
        return -1;
    }
    int one = 1;
    (void)sc(SYS_setsockopt, (uint64_t)lfd, SOL_SOCKET, SO_REUSEADDR, (uint64_t)&one, 4, 0, &e);
    struct darwin_sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_len = 16;
    sa.sin_family = AF_INET;
    sa.sin_port = bswap16(port);
    sa.sin_addr = bswap32(0x7F000001U);
    if (sc(SYS_bind, (uint64_t)lfd, (uint64_t)&sa, 16, 0, 0, 0, &e) < 0) {
        struct line l = { .n = 0 };
        put(&l, "[x1e-vsock] ERROR: bind 127.0.0.1:"); num(&l, port); put(&l, " errno="); num(&l, (uint64_t)e);
        vsock_log_line(&l);
        sys_close(lfd);
        return -1;
    }
    if (sc(SYS_listen, (uint64_t)lfd, 32, 0, 0, 0, 0, &e) < 0) {
        sys_close(lfd);
        return -1;
    }
    (void)set_nonblock(lfd);
    return lfd;
}

void vsock_add_forward(uint16_t host_port, uint32_t guest_port) {
    for (uint32_t i = 0; i < g_nfwds; i++) {
        if (g_fwds[i].host_port == host_port) {
            g_fwds[i].guest_port = guest_port;
            return;
        }
    }
    if (g_nfwds >= MAX_FWDS) return;
    struct vsock_fwd *f = &g_fwds[g_nfwds++];
    f->host_port = host_port;
    f->guest_port = guest_port;
    f->listen_fd = g_net_ready ? open_listen_port(host_port) : -1;
    if (f->listen_fd >= 0) {
        struct line l = { .n = 0 };
        put(&l, "[x1e-vsock] listening on 127.0.0.1:"); num(&l, host_port);
        put(&l, " -> vsock CID=3:"); num(&l, guest_port);
        vsock_log_line(&l);
    }
}

static void host_net_init(void) {
    int e = 0;
    int dfd = (int)sc(SYS_socket, AF_INET, SOCK_DGRAM, 0, 0, 0, 0, &e);
    if (dfd < 0) {
        vsock_log("ERROR: socket(DGRAM) failed errno", (uint64_t)e);
        return;
    }

    struct darwin_ifaliasreq ifa;
    memset(&ifa, 0, sizeof(ifa));
    ifa.ifra_name[0] = 'l'; ifa.ifra_name[1] = 'o'; ifa.ifra_name[2] = '0';
    ifa.ifra_addr.sin_len = 16;
    ifa.ifra_addr.sin_family = AF_INET;
    ifa.ifra_addr.sin_addr = bswap32(0x7F000001U);
    ifa.ifra_mask.sin_len = 16;
    ifa.ifra_mask.sin_family = AF_INET;
    ifa.ifra_mask.sin_addr = bswap32(0xFF000000U);
    ifa.ifra_broadaddr.sin_len = 16;
    ifa.ifra_broadaddr.sin_family = AF_INET;
    ifa.ifra_broadaddr.sin_addr = bswap32(0x7FFFFFFFU);
    (void)sc(SYS_ioctl, (uint64_t)dfd, SIOCAIFADDR, (uint64_t)&ifa, 0, 0, 0, &e);

    struct darwin_ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    ifr.ifr_name[0] = 'l'; ifr.ifr_name[1] = 'o'; ifr.ifr_name[2] = '0';
    if (sc(SYS_ioctl, (uint64_t)dfd, SIOCGIFFLAGS, (uint64_t)&ifr, 0, 0, 0, &e) == 0) {
        ifr.u.ifru_flags |= (int16_t)(IFF_UP | IFF_RUNNING);
        (void)sc(SYS_ioctl, (uint64_t)dfd, SIOCSIFFLAGS, (uint64_t)&ifr, 0, 0, 0, &e);
    }
    sys_close(dfd);

    g_net_ready = 1;
    vsock_add_forward(2375, 2375);
    vsock_add_forward(8080, 8080);
    vsock_add_forward(8081, 8081);
    vsock_add_forward(9000, 9000);
    for (uint32_t i = 0; i < g_nfwds; i++) {
        if (g_fwds[i].listen_fd < 0) {
            g_fwds[i].listen_fd = open_listen_port(g_fwds[i].host_port);
            if (g_fwds[i].listen_fd >= 0) {
                struct line l = { .n = 0 };
                put(&l, "[x1e-vsock] listening on 127.0.0.1:"); num(&l, g_fwds[i].host_port);
                put(&l, " -> vsock CID=3:"); num(&l, g_fwds[i].guest_port);
                vsock_log_line(&l);
            }
        }
    }
}

static void enqueue_rst(uint32_t src_port, uint32_t dst_port) {
    uint32_t next = (g_ctrl_head + 1) % MAX_CTRL;
    if (next == g_ctrl_tail) return;
    struct vsock_hdr *h = &g_ctrl_q[g_ctrl_head];
    memset(h, 0, sizeof(*h));
    h->src_cid = HOST_CID;
    h->dst_cid = GUEST_CID;
    h->src_port = src_port;
    h->dst_port = dst_port;
    h->len = 0;
    h->type = VIRTIO_VSOCK_TYPE_STREAM;
    h->op = VIRTIO_VSOCK_OP_RST;
    h->buf_alloc = BUF_SZ;
    g_ctrl_head = next;
}

static struct vsock_conn *find_conn(uint32_t host_port, uint32_t guest_port) {
    if (!g_conns) return 0;
    for (int i = 0; i < MAX_CONNS; i++) {
        if (g_conns[i].state != CS_FREE &&
            g_conns[i].src_port == host_port &&
            g_conns[i].dst_port == guest_port)
            return &g_conns[i];
    }
    return 0;
}

static void close_conn(struct vsock_conn *c) {
    if (c->fd >= 0) {
        sys_close(c->fd);
        c->fd = -1;
    }
    if (c->state != CS_FREE) {
        c->state = CS_FREE;
        c->pending = 0;
        c->h2g_head = c->h2g_tail = 0;
        c->g2h_head = c->g2h_tail = 0;
    }
}

/* Inspect writable payload capacity of the next available RX descriptor chain. */
static uint32_t rx_peek_max_payload(void) {
    struct vq_state *vq = &g_vq[0];
    if (!vq->ready || !vq->num || !vq->desc_pa || !vq->avail_pa) return 0;
    struct virtq_desc  *desc  = (struct virtq_desc *)gpa_ptr(vq->desc_pa, vq->num * sizeof(struct virtq_desc));
    struct virtq_avail *avail = (struct virtq_avail *)gpa_ptr(vq->avail_pa, 6 + vq->num * 2);
    if (!desc || !avail) return 0;

    uint16_t aidx = __atomic_load_n(&avail->idx, __ATOMIC_ACQUIRE);
    if (vq->last_avail == aidx) return 0;

    uint16_t cur = avail->ring[vq->last_avail % vq->num];
    if (cur >= vq->num) return 0;

    uint32_t total = 0;
    for (unsigned step = 0; step < vq->num; step++) {
        struct virtq_desc *d = &desc[cur];
        if (!(d->flags & VIRTQ_DESC_F_WRITE)) break;
        if (!gpa_ptr(d->addr, d->len)) break;
        total += d->len;
        if (!(d->flags & VIRTQ_DESC_F_NEXT)) break;
        cur = d->next;
        if (cur >= vq->num) break;
    }
    if (total <= sizeof(struct vsock_hdr)) return 0;
    uint32_t cap = total - (uint32_t)sizeof(struct vsock_hdr);
    if (cap < g_stat_min_rx_cap) g_stat_min_rx_cap = cap;
    if (cap > g_stat_max_rx_cap) g_stat_max_rx_cap = cap;
    return cap;
}

static int rx_push_packet(const struct vsock_hdr *hdr, const uint8_t *payload, uint32_t plen) {
    struct vq_state *vq = &g_vq[0];
    if (!vq->ready || !vq->num || !vq->desc_pa || !vq->avail_pa || !vq->used_pa) return 0;
    struct virtq_desc  *desc  = (struct virtq_desc *)gpa_ptr(vq->desc_pa, vq->num * sizeof(struct virtq_desc));
    struct virtq_avail *avail = (struct virtq_avail *)gpa_ptr(vq->avail_pa, 6 + vq->num * 2);
    struct virtq_used  *used  = (struct virtq_used *)gpa_ptr(vq->used_pa, 6 + vq->num * 8);
    if (!desc || !avail || !used) return 0;

    uint16_t aidx = __atomic_load_n(&avail->idx, __ATOMIC_ACQUIRE);
    if (vq->last_avail == aidx) return 0;

    uint16_t head = avail->ring[vq->last_avail % vq->num];
    if (head >= vq->num) return 0;

    const uint8_t *hb = (const uint8_t *)hdr;
    uint32_t hrem = (uint32_t)sizeof(*hdr), hoff = 0;
    uint32_t prem = plen, poff = 0;
    uint32_t total = 0;
    uint16_t cur = head;
    for (unsigned step = 0; step < vq->num; step++) {
        struct virtq_desc *d = &desc[cur];
        if (!(d->flags & VIRTQ_DESC_F_WRITE)) break;
        uint8_t *dst = gpa_ptr(d->addr, d->len);
        if (!dst) break;
        uint32_t off = 0;
        if (hrem > 0) {
            uint32_t n = d->len < hrem ? d->len : hrem;
            memcpy(dst, hb + hoff, n);
            hoff += n; hrem -= n; off += n; total += n;
        }
        if (hrem == 0 && prem > 0 && off < d->len) {
            uint32_t n = (d->len - off) < prem ? (d->len - off) : prem;
            memcpy(dst + off, payload + poff, n);
            poff += n; prem -= n; off += n; total += n;
        }
        if ((hrem == 0 && prem == 0) || !(d->flags & VIRTQ_DESC_F_NEXT)) break;
        cur = d->next;
        if (cur >= vq->num) break;
    }
    if (hrem > 0 || prem > 0) return 0;

    vq->last_avail++;
    uint16_t uidx = used->idx;
    used->ring[uidx % vq->num].id = head;
    used->ring[uidx % vq->num].len = total;
    __atomic_store_n(&used->idx, (uint16_t)(uidx + 1), __ATOMIC_RELEASE);
    __atomic_fetch_or(&g_isr, 1U, __ATOMIC_RELEASE);
    return 1;
}

static int send_ctrl_for(struct vsock_conn *c, uint16_t op, uint32_t flags) {
    struct vsock_hdr h;
    memset(&h, 0, sizeof(h));
    h.src_cid = HOST_CID;
    h.dst_cid = GUEST_CID;
    h.src_port = c->src_port;
    h.dst_port = c->dst_port;
    h.type = VIRTIO_VSOCK_TYPE_STREAM;
    h.op = op;
    h.flags = flags;
    h.buf_alloc = BUF_SZ;
    h.fwd_cnt = c->rx_fwd_cnt;
    if (!rx_push_packet(&h, 0, 0)) return 0;
    if (op == VIRTIO_VSOCK_OP_CREDIT_UPD) {
        c->rx_last_advertised = c->rx_fwd_cnt;
        g_stat_credit_upd++;
    } else if (op == VIRTIO_VSOCK_OP_CREDIT_REQ) {
        g_stat_credit_req++;
    }
    return 1;
}

static void handle_tx_packet(const struct vsock_hdr *h, const uint8_t *payload, uint32_t plen) {
    if (h->type != VIRTIO_VSOCK_TYPE_STREAM) return;
    struct vsock_conn *c = find_conn(h->dst_port, h->src_port);
    if (!c) {
        if (h->op != VIRTIO_VSOCK_OP_RST)
            enqueue_rst(h->dst_port, h->src_port);
        return;
    }
    uint32_t old_fwd = c->peer_fwd_cnt;
    c->peer_buf_alloc = h->buf_alloc;
    c->peer_fwd_cnt = h->fwd_cnt;
    if (c->peer_fwd_cnt != old_fwd) {
        c->credit_req_sent = 0;
    }

    switch (h->op) {
    case VIRTIO_VSOCK_OP_RESPONSE:
        if (c->state == CS_CONNECTING) {
            c->state = CS_OPEN;
            c->pending &= ~P_REQ;
        }
        break;
    case VIRTIO_VSOCK_OP_CREDIT_REQ:
        c->pending |= P_CREDIT_UPD;
        break;
    case VIRTIO_VSOCK_OP_CREDIT_UPD:
        break;
    case VIRTIO_VSOCK_OP_RW: {
        uint32_t used = c->g2h_head - c->g2h_tail;
        uint32_t free_sp = BUF_SZ - used;
        uint32_t n = plen < free_sp ? plen : free_sp;
        uint32_t hidx = c->g2h_head & BUF_MASK;
        uint32_t first = BUF_SZ - hidx;
        if (first > n) first = n;
        if (first > 0) memcpy(c->g2h + hidx, payload, first);
        if (n > first) memcpy(c->g2h, payload + first, n - first);
        c->g2h_head += n;
        g_stat_rx_bytes += n;
        break;
    }
    case VIRTIO_VSOCK_OP_SHUTDOWN:
        if (h->flags & VSOCK_SHUT_RECV) {
            c->guest_rd_eof = 1;
            c->host_rd_eof = 1;
        }
        if (h->flags & VSOCK_SHUT_SEND) {
            c->guest_wr_eof = 1;
        }
        break;
    case VIRTIO_VSOCK_OP_RST:
        close_conn(c);
        break;
    default:
        break;
    }
}

static uint8_t g_tx_tmp[BUF_SZ];
static uint8_t g_rx_tmp[16384];

static void drain_tx_queue(void) {
    struct vq_state *vq = &g_vq[1];
    if (!vq->ready || !vq->num || !vq->desc_pa || !vq->avail_pa || !vq->used_pa) return;
    struct virtq_desc  *desc  = (struct virtq_desc *)gpa_ptr(vq->desc_pa, vq->num * sizeof(struct virtq_desc));
    struct virtq_avail *avail = (struct virtq_avail *)gpa_ptr(vq->avail_pa, 6 + vq->num * 2);
    struct virtq_used  *used  = (struct virtq_used *)gpa_ptr(vq->used_pa, 6 + vq->num * 8);
    if (!desc || !avail || !used) return;

    int processed = 0;
    while (vq->last_avail != __atomic_load_n(&avail->idx, __ATOMIC_ACQUIRE)) {
        uint16_t head = avail->ring[vq->last_avail % vq->num];
        if (head >= vq->num) break;
        struct vsock_hdr h;
        uint8_t *hb = (uint8_t *)&h;
        uint32_t hgot = 0, pgot = 0;
        uint16_t cur = head;
        for (unsigned step = 0; step < vq->num; step++) {
            struct virtq_desc *d = &desc[cur];
            uint8_t *src = gpa_ptr(d->addr, d->len);
            if (!src) break;
            uint32_t off = 0;
            if (hgot < sizeof(h)) {
                uint32_t n = (uint32_t)sizeof(h) - hgot;
                if (n > d->len) n = d->len;
                memcpy(hb + hgot, src, n);
                hgot += n; off += n;
            }
            if (hgot == sizeof(h) && off < d->len && pgot < sizeof(g_tx_tmp)) {
                uint32_t n = d->len - off;
                if (n > sizeof(g_tx_tmp) - pgot) n = sizeof(g_tx_tmp) - pgot;
                memcpy(g_tx_tmp + pgot, src + off, n);
                pgot += n;
            }
            if (!(d->flags & VIRTQ_DESC_F_NEXT)) break;
            cur = d->next;
            if (cur >= vq->num) break;
        }
        vq->last_avail++;
        uint16_t uidx = used->idx;
        used->ring[uidx % vq->num].id = head;
        used->ring[uidx % vq->num].len = 0;
        __atomic_store_n(&used->idx, (uint16_t)(uidx + 1), __ATOMIC_RELEASE);
        processed = 1;
        if (hgot == sizeof(h)) {
            uint32_t plen = h.len < pgot ? h.len : pgot;
            handle_tx_packet(&h, g_tx_tmp, plen);
        }
    }
    if (processed) __atomic_fetch_or(&g_isr, 1U, __ATOMIC_RELEASE);
}

static void accept_on_forward(struct vsock_fwd *f) {
    for (int tries = 0; tries < 8; tries++) {
        int slot = -1;
        for (int i = 0; i < MAX_CONNS; i++) {
            if (g_conns[i].state == CS_FREE) { slot = i; break; }
        }
        if (slot < 0) break;
        int e = 0;
        int cfd = (int)sc(SYS_accept, (uint64_t)f->listen_fd, 0, 0, 0, 0, 0, &e);
        if (cfd < 0) break;
        (void)set_nonblock(cfd);
        struct vsock_conn *c = &g_conns[slot];
        memset(c, 0, sizeof(*c));
        c->state = CS_CONNECTING;
        c->fd = cfd;
        c->src_port = g_next_port++;
        if (g_next_port > 62000U) g_next_port = 40000U;
        c->dst_port = f->guest_port;
        c->peer_buf_alloc = BUF_SZ;
        c->connect_tick = counter();
        c->pending = P_REQ;
        g_stat_total_conns++;
    }
}

static void pump_host_sockets(void) {
    if (!g_conns) return;
    int rx_ready = g_vq[0].ready && (g_status & 4U);

    /* 1. Build a single SYS_poll array for all listen sockets and active connections. */
    struct darwin_pollfd pfds[MAX_FWDS + MAX_CONNS];
    int16_t fwd_idx[MAX_FWDS];
    int16_t conn_idx[MAX_CONNS];
    uint32_t nfds = 0, n_pf_fwds = 0, n_pf_conns = 0;

    if (rx_ready) {
        for (uint32_t i = 0; i < g_nfwds; i++) {
            if (g_fwds[i].listen_fd >= 0) {
                pfds[nfds].fd = g_fwds[i].listen_fd;
                pfds[nfds].events = POLLIN_D;
                pfds[nfds].revents = 0;
                fwd_idx[n_pf_fwds++] = (int16_t)i;
                nfds++;
            }
        }
    }
    uint32_t conn_base = nfds;
    for (int i = 0; i < MAX_CONNS; i++) {
        struct vsock_conn *c = &g_conns[i];
        if (c->state == CS_FREE || c->fd < 0) continue;
        int16_t ev = 0;
        if (c->state == CS_OPEN && !c->host_rd_eof && (c->h2g_head - c->h2g_tail) < BUF_SZ)
            ev |= POLLIN_D;
        if (c->g2h_head > c->g2h_tail)
            ev |= POLLOUT_D;
        if (ev != 0) {
            pfds[nfds].fd = c->fd;
            pfds[nfds].events = ev;
            pfds[nfds].revents = 0;
            conn_idx[n_pf_conns++] = (int16_t)i;
            nfds++;
        }
    }
    if (nfds > 0) {
        int e = 0;
        (void)sc(SYS_poll, (uint64_t)pfds, (uint64_t)nfds, 0, 0, 0, 0, &e);
    }

    /* 2. Accept newly ready connections. */
    for (uint32_t k = 0; k < n_pf_fwds; k++) {
        if (pfds[k].revents & POLLIN_D) {
            accept_on_forward(&g_fwds[fwd_idx[k]]);
        }
    }

    /* 3. Flush stateless RST queue. */
    while (g_ctrl_tail != g_ctrl_head) {
        if (!rx_push_packet(&g_ctrl_q[g_ctrl_tail], 0, 0)) break;
        g_ctrl_tail = (g_ctrl_tail + 1) % MAX_CTRL;
    }

    /* 4. Map poll revents per connection. */
    int16_t rev_map[MAX_CONNS];
    memset(rev_map, 0, sizeof(rev_map));
    for (uint32_t k = 0; k < n_pf_conns; k++) {
        rev_map[conn_idx[k]] = pfds[conn_base + k].revents;
    }

    /* 5. Pump data and control state machine for every active connection. */
    int active = 0;
    uint64_t now = counter();
    uint64_t connect_timeout = g_hz * 5ULL;

    for (int i = 0; i < MAX_CONNS; i++) {
        struct vsock_conn *c = &g_conns[i];
        if (c->state == CS_FREE) continue;
        active++;

        /* Push pending RST first. */
        if (c->pending & P_RST) {
            if (send_ctrl_for(c, VIRTIO_VSOCK_OP_RST, 0)) {
                close_conn(c);
                active--;
            }
            continue;
        }

        /* Push pending REQUEST for newly accepted connections. */
        if (c->state == CS_CONNECTING) {
            if (c->pending & P_REQ) {
                if (send_ctrl_for(c, VIRTIO_VSOCK_OP_REQUEST, 0)) {
                    c->pending &= ~P_REQ;
                }
            }
            if ((now - c->connect_tick) > connect_timeout) {
                c->pending |= P_RST;
                if (send_ctrl_for(c, VIRTIO_VSOCK_OP_RST, 0)) {
                    close_conn(c);
                    active--;
                }
            }
            continue;
        }

        /* CS_OPEN: g2h -> host TCP socket */
        uint32_t gavail = c->g2h_head - c->g2h_tail;
        if (gavail > 0 && c->fd >= 0 && !c->host_wr_shut &&
            ((rev_map[i] & (POLLOUT_D | POLLERR_D | POLLHUP_D)) || gavail > 0)) {
            uint32_t tail_idx = c->g2h_tail & BUF_MASK;
            uint32_t chunk = gavail;
            if (chunk > BUF_SZ - tail_idx) chunk = BUF_SZ - tail_idx;
            int e = 0;
            int64_t n = sc(SYS_sendto, (uint64_t)c->fd, (uint64_t)&c->g2h[tail_idx], chunk, MSG_DONTWAIT, 0, 0, &e);
            if (n > 0) {
                c->g2h_tail += (uint32_t)n;
                c->rx_fwd_cnt += (uint32_t)n;
                uint32_t consumed = c->rx_fwd_cnt - c->rx_last_advertised;
                if (consumed >= (BUF_SZ / 4U) || c->g2h_head == c->g2h_tail) {
                    c->pending |= P_CREDIT_UPD;
                }
            } else if (n < 0 && e != EAGAIN_DARWIN && e != EINPROGRESS_D) {
                c->pending |= P_RST;
                if (send_ctrl_for(c, VIRTIO_VSOCK_OP_RST, 0)) {
                    close_conn(c);
                    active--;
                }
                continue;
            }
        }

        /* Half-close host write side once guest EOF drained. */
        if (c->guest_wr_eof && !c->host_wr_shut && c->g2h_head == c->g2h_tail) {
            if (c->fd >= 0) {
                int e = 0;
                (void)sc(SYS_shutdown, (uint64_t)c->fd, 1 /* SHUT_WR */, 0, 0, 0, 0, &e);
            }
            c->host_wr_shut = 1;
        }

        /* Host TCP socket -> h2g buffer */
        if (!c->host_rd_eof && c->fd >= 0 && (rev_map[i] & (POLLIN_D | POLLERR_D | POLLHUP_D))) {
            uint32_t used = c->h2g_head - c->h2g_tail;
            uint32_t free_sp = BUF_SZ - used;
            if (free_sp > 0) {
                uint32_t want = free_sp < sizeof(g_rx_tmp) ? free_sp : (uint32_t)sizeof(g_rx_tmp);
                int e = 0;
                int64_t n = sc(SYS_recvfrom, (uint64_t)c->fd, (uint64_t)g_rx_tmp, want, MSG_DONTWAIT, 0, 0, &e);
                if (n > 0) {
                    uint32_t hidx = c->h2g_head & BUF_MASK;
                    uint32_t first = BUF_SZ - hidx;
                    if (first > (uint32_t)n) first = (uint32_t)n;
                    memcpy(c->h2g + hidx, g_rx_tmp, first);
                    if ((uint32_t)n > first) memcpy(c->h2g, g_rx_tmp + first, (uint32_t)n - first);
                    c->h2g_head += (uint32_t)n;
                } else if (n == 0) {
                    c->host_rd_eof = 1;
                } else if (e != EAGAIN_DARWIN && e != EINPROGRESS_D) {
                    c->host_rd_eof = 1;
                }
            }
        }

        /* h2g buffer -> guest RX queue (respecting peer credit, up to 32 packets per pass) */
        int pkts = 0;
        while (c->h2g_head > c->h2g_tail && pkts < 32) {
            uint32_t inflight = c->tx_cnt - c->peer_fwd_cnt;
            if (inflight >= c->peer_buf_alloc) {
                if (!c->credit_req_sent) {
                    c->pending |= P_CREDIT_REQ;
                }
                break;
            }
            uint32_t max_pay = rx_peek_max_payload();
            if (max_pay == 0) break;
            if (max_pay > sizeof(g_rx_tmp)) max_pay = (uint32_t)sizeof(g_rx_tmp);
            uint32_t credit = c->peer_buf_alloc - inflight;
            uint32_t avail = c->h2g_head - c->h2g_tail;
            uint32_t n = avail < credit ? avail : credit;
            if (n > max_pay) n = max_pay;
            uint32_t tidx = c->h2g_tail & BUF_MASK;
            uint32_t first = BUF_SZ - tidx;
            if (first > n) first = n;
            memcpy(g_rx_tmp, c->h2g + tidx, first);
            if (n > first) memcpy(g_rx_tmp + first, c->h2g, n - first);

            struct vsock_hdr h;
            memset(&h, 0, sizeof(h));
            h.src_cid = HOST_CID;
            h.dst_cid = GUEST_CID;
            h.src_port = c->src_port;
            h.dst_port = c->dst_port;
            h.len = n;
            h.type = VIRTIO_VSOCK_TYPE_STREAM;
            h.op = VIRTIO_VSOCK_OP_RW;
            h.buf_alloc = BUF_SZ;
            h.fwd_cnt = c->rx_fwd_cnt;
            if (!rx_push_packet(&h, g_rx_tmp, n)) break;
            c->h2g_tail += n;
            c->tx_cnt += n;
            g_stat_tx_bytes += n;
            c->rx_last_advertised = c->rx_fwd_cnt;
            c->pending &= ~P_CREDIT_UPD;
            pkts++;
        }

        /* Send pending CREDIT_UPD (even during half-close so peer never deadlocks). */
        if (c->pending & P_CREDIT_UPD) {
            if (send_ctrl_for(c, VIRTIO_VSOCK_OP_CREDIT_UPD, 0)) {
                c->pending &= ~P_CREDIT_UPD;
            }
        }

        /* Send pending CREDIT_REQ when peer window is full. */
        if (c->pending & P_CREDIT_REQ) {
            if (send_ctrl_for(c, VIRTIO_VSOCK_OP_CREDIT_REQ, 0)) {
                c->pending &= ~P_CREDIT_REQ;
                c->credit_req_sent = 1;
            }
        }

        /* Half-close guest receive side once host read EOF drained. */
        if (c->host_rd_eof && !c->sent_shut_send && c->h2g_head == c->h2g_tail) {
            c->pending |= P_SHUT_SEND;
        }
        if (c->pending & P_SHUT_SEND) {
            if (send_ctrl_for(c, VIRTIO_VSOCK_OP_SHUTDOWN, VSOCK_SHUT_SEND)) {
                c->pending &= ~P_SHUT_SEND;
                c->sent_shut_send = 1;
            }
        }

        /* Reclaim connection once both directions are fully shut down and drained. */
        if ((c->sent_shut_send || c->guest_rd_eof) && c->host_wr_shut &&
            c->g2h_head == c->g2h_tail && c->h2g_head == c->h2g_tail) {
            if (send_ctrl_for(c, VIRTIO_VSOCK_OP_RST, 0)) {
                close_conn(c);
                active--;
            } else {
                c->pending |= P_RST;
            }
        }
    }
    __atomic_store_n(&g_active_count, active, __ATOMIC_RELEASE);
}

static void vsock_reset(void);

void vsock_init(uint8_t *ram, uint64_t ram_base, uint64_t ram_size, int cons_fd) {
    g_ram = ram;
    g_ram_base = ram_base;
    g_ram_size = ram_size;
    g_cons = cons_fd;
    g_hz = counter_hz();
    if (!g_hz) g_hz = 19200000ULL;
    g_poll_interval = g_hz / 10000ULL; /* 100 us */
    if (!g_poll_interval) g_poll_interval = 2000;
    if (!g_conns) {
        g_conns = (struct vsock_conn *)map_pages(MAX_CONNS * sizeof(struct vsock_conn), 0);
        if (!g_conns) {
            vsock_log("ERROR: mmap vsock connection pool failed", (uint64_t)-1);
            return;
        }
        for (int i = 0; i < MAX_CONNS; i++) {
            g_conns[i].state = CS_FREE;
            g_conns[i].fd = -1;
        }
    } else {
        vlock();
        vsock_reset();
        vunlock();
    }
    if (!g_net_ready) host_net_init();
}

void vsock_shutdown(void) {
    vlock();
    int leaked = 0;
    if (g_conns) {
        for (int i = 0; i < MAX_CONNS; i++) {
            if (g_conns[i].state != CS_FREE) leaked++;
            close_conn(&g_conns[i]);
        }
    }
    for (uint32_t i = 0; i < g_nfwds; i++) {
        if (g_fwds[i].listen_fd >= 0) {
            sys_close(g_fwds[i].listen_fd);
            g_fwds[i].listen_fd = -1;
        }
    }
    struct line l = { .n = 0 };
    put(&l, "[x1e-vsock] stats: total_conns="); num(&l, g_stat_total_conns);
    put(&l, " active_leaked="); num(&l, (uint64_t)leaked);
    put(&l, " tx_bytes="); num(&l, g_stat_tx_bytes);
    put(&l, " rx_bytes="); num(&l, g_stat_rx_bytes);
    put(&l, " credit_upd="); num(&l, g_stat_credit_upd);
    put(&l, " credit_req="); num(&l, g_stat_credit_req);
    if (g_stat_max_rx_cap > 0) {
        put(&l, " rx_cap="); num(&l, g_stat_min_rx_cap);
        put(&l, ".."); num(&l, g_stat_max_rx_cap);
    }
    vsock_log_line(&l);
    vunlock();
}

int vsock_irq_level(void) {
    return __atomic_load_n(&g_isr, __ATOMIC_ACQUIRE) != 0;
}

int vsock_has_active_conns(void) {
    return __atomic_load_n(&g_active_count, __ATOMIC_ACQUIRE) > 0;
}

void vsock_poll(void) {
    if (!g_net_ready || !g_conns) return;
    uint64_t now = counter();
    int kicked = __atomic_exchange_n(&g_need_kick_poll, 0, __ATOMIC_ACQ_REL);
    if (!kicked && (now - g_last_poll_tick) < g_poll_interval) return;
    g_last_poll_tick = now;
    vlock();
    drain_tx_queue();
    pump_host_sockets();
    vunlock();
}

static void vsock_reset(void) {
    g_status = 0;
    g_isr = 0;
    g_qsel = 0;
    g_ctrl_head = g_ctrl_tail = 0;
    memset(g_vq, 0, sizeof(g_vq));
    if (g_conns) {
        for (int i = 0; i < MAX_CONNS; i++) close_conn(&g_conns[i]);
    }
    __atomic_store_n(&g_active_count, 0, __ATOMIC_RELEASE);
}

uint64_t vsock_mmio_read(uint64_t off, unsigned size) {
    (void)size;
    vlock();
    uint64_t v = 0;
    switch (off) {
    case 0x000: v = 0x74726976U; break; /* "virt" */
    case 0x004: v = 2U; break;          /* virtio-mmio v2 */
    case 0x008: v = 19U; break;         /* VIRTIO_ID_VSOCK */
    case 0x00C: v = 0x5831454DU; break; /* "X1EM" */
    case 0x010:
        v = (g_dev_feat_sel == 1) ? 1U : 0U; /* VIRTIO_F_VERSION_1 */
        break;
    case 0x034: v = (g_qsel < 3) ? 256U : 0U; break; /* QueueNumMax = 256 */
    case 0x044: v = (g_qsel < 3) ? g_vq[g_qsel].ready : 0U; break;
    case 0x060: v = __atomic_load_n(&g_isr, __ATOMIC_ACQUIRE); break;
    case 0x070: v = g_status; break;
    case 0x0FC: v = 1U; break;
    case 0x100: v = (uint32_t)(GUEST_CID & 0xFFFFFFFFULL); break;
    case 0x104: v = (uint32_t)(GUEST_CID >> 32); break;
    default: v = 0; break;
    }
    vunlock();
    return v;
}

void vsock_mmio_write(uint64_t off, unsigned size, uint64_t val) {
    (void)size;
    vlock();
    switch (off) {
    case 0x014: g_dev_feat_sel = (uint32_t)val; break;
    case 0x020: if (g_drv_feat_sel < 2) g_drv_feat[g_drv_feat_sel] = (uint32_t)val; break;
    case 0x024: g_drv_feat_sel = (uint32_t)val; break;
    case 0x030: g_qsel = (uint32_t)val; break;
    case 0x038: if (g_qsel < 3) g_vq[g_qsel].num = (uint32_t)val; break;
    case 0x044: if (g_qsel < 3) g_vq[g_qsel].ready = (uint32_t)val; break;
    case 0x050: /* QueueNotify: pump immediately for low latency and high throughput */
        if (g_net_ready && g_conns) {
            for (int i = 0; i < 4; i++) {
                drain_tx_queue();
                pump_host_sockets();
            }
        }
        __atomic_store_n(&g_need_kick_poll, 1, __ATOMIC_RELEASE);
        break;
    case 0x064:
        __atomic_fetch_and(&g_isr, ~((uint32_t)val), __ATOMIC_RELEASE);
        break;
    case 0x070:
        if (val == 0) vsock_reset();
        else g_status = (uint32_t)val;
        break;
    case 0x080: if (g_qsel < 3) g_vq[g_qsel].desc_pa  = (g_vq[g_qsel].desc_pa  & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL); break;
    case 0x084: if (g_qsel < 3) g_vq[g_qsel].desc_pa  = (g_vq[g_qsel].desc_pa  & 0xFFFFFFFFULL) | (val << 32); break;
    case 0x090: if (g_qsel < 3) g_vq[g_qsel].avail_pa = (g_vq[g_qsel].avail_pa & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL); break;
    case 0x094: if (g_qsel < 3) g_vq[g_qsel].avail_pa = (g_vq[g_qsel].avail_pa & 0xFFFFFFFFULL) | (val << 32); break;
    case 0x0A0: if (g_qsel < 3) g_vq[g_qsel].used_pa  = (g_vq[g_qsel].used_pa  & 0xFFFFFFFF00000000ULL) | (val & 0xFFFFFFFFULL); break;
    case 0x0A4: if (g_qsel < 3) g_vq[g_qsel].used_pa  = (g_vq[g_qsel].used_pa  & 0xFFFFFFFFULL) | (val << 32); break;
    default: break;
    }
    vunlock();
}
