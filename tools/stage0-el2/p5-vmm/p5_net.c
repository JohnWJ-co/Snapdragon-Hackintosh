/* Clean-room user-mode VirtIO 1.2 MMIO v2 network device (virtio-net) + L2/L3/L4 NAT + DNS proxy
 * for P5 x1e-docker-vmm. Zero GPL code; written from scratch against RFC 791/792/768/793/826 & VirtIO 1.2.
 *
 * Guest network:
 *   Guest MAC: 52:54:00:12:34:56, IP: 10.0.2.15/24
 *   Host GW:   52:54:00:12:34:02, IP: 10.0.2.2
 *   Host DNS:  52:54:00:12:34:03, IP: 10.0.2.3 (forwards UDP/53 to host /etc/resolv.conf nameserver)
 */
#include "p5_virtio.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define VIRTIO_NET_F_MAC    5U
#define VIRTIO_NET_F_STATUS 16U

struct virtio_net_hdr {
    uint8_t flags, gso_type;
    uint16_t hdr_len, gso_size, csum_start, csum_offset, num_buffers;
} __attribute__((packed));

static const uint8_t GUEST_MAC[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static const uint8_t HOST_MAC[6]  = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x02 };
#define GW_IP  0x0a000202U /* 10.0.2.2 in host order */
#define DNS_IP 0x0a000203U /* 10.0.2.3 in host order */

#define ETH_MAX  2048
#define TCP_MAX  64
#define UDP_MAX  64
#define TCP_BUF  (128 * 1024)
#define TCP_MSS  1400

enum tcp_st {
    TS_FREE = 0,
    TS_SYN_SENT,
    TS_ESTAB,
    TS_FIN_WAIT,
    TS_CLOSE_WAIT,
};

struct tcp_flow {
    enum tcp_st st;
    int fd;
    uint32_t g_ip, d_ip;
    uint16_t g_port, d_port;
    uint32_t h_seq;      /* next seq host->guest */
    uint32_t g_seq;      /* next expected seq from guest */
    uint32_t g_wnd;      /* guest advertised window */
    uint8_t  g_mac[6];
    uint8_t *tx_buf;     /* unacked/pending host->guest bytes (from h_una..h_end) */
    uint32_t tx_head, tx_len;
    uint32_t h_una;
    uint64_t last_rx_ms;
    uint64_t last_tx_ms;
    uint64_t last_ack_ms;
    int guest_fin;
    int host_eof;
    int host_fin_sent;
};

struct udp_flow {
    int used;
    int fd;
    uint32_t g_ip, d_ip;
    uint16_t g_port, d_port;
    uint8_t  g_mac[6];
    uint64_t last_ms;
};

struct rx_pkt {
    uint16_t len;
    uint8_t data[ETH_MAX];
};

static struct p5_mmio_dev g_net_dev;
static pthread_mutex_t g_net_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_net_thr;
static int g_net_stop = 0;
static int g_net_started = 0;
static struct in_addr g_host_dns;
static struct tcp_flow g_tcp[TCP_MAX];
static struct udp_flow g_udp[UDP_MAX];
static uint32_t g_ip_id = 1;

/* Simple ring of frames waiting for guest RX descriptors */
#define RX_RING_N 256
static struct rx_pkt g_rx_ring[RX_RING_N];
static uint32_t g_rx_head = 0, g_rx_tail = 0;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rd32(const uint8_t *p) { return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3]; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)(v & 0xff); }
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

static uint16_t ip_csum(const uint8_t *buf, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < len; i += 2) sum += (uint32_t)((buf[i] << 8) | buf[i + 1]);
    if (len & 1) sum += (uint32_t)(buf[len - 1] << 8);
    while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
    return (uint16_t)(~sum & 0xffffU);
}

static uint16_t l4_csum(uint32_t src_ip, uint32_t dst_ip, uint8_t proto, const uint8_t *l4, size_t len) {
    uint32_t sum = 0;
    sum += (src_ip >> 16) & 0xffffU; sum += src_ip & 0xffffU;
    sum += (dst_ip >> 16) & 0xffffU; sum += dst_ip & 0xffffU;
    sum += proto;
    sum += (uint32_t)len;
    for (size_t i = 0; i + 1 < len; i += 2) sum += (uint32_t)((l4[i] << 8) | l4[i + 1]);
    if (len & 1) sum += (uint32_t)(l4[len - 1] << 8);
    while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
    return (uint16_t)(~sum & 0xffffU);
}

static void net_flush_rx_locked(void) {
    struct p5_vqueue *rxq = &g_net_dev.q[0];
    if (!rxq->ready || rxq->num == 0) return;
    while (g_rx_head != g_rx_tail) {
        uint16_t head = 0;
        if (!p5_vq_pop(rxq, &head)) break;
        struct p5_iov_seg in_s[16], out_s[4];
        int nin = 0, nout = 0;
        if (p5_vq_gather(rxq, head, in_s, 16, &nin, out_s, 4, &nout) != 0 || nin < 1) {
            p5_vq_push(&g_net_dev, rxq, head, 0);
            continue;
        }
        struct rx_pkt *rp = &g_rx_ring[g_rx_head];
        struct virtio_net_hdr vh;
        memset(&vh, 0, sizeof(vh));
        vh.num_buffers = 1;
        p5_iov_write(in_s, nin, 0, &vh, sizeof(vh));
        p5_iov_write(in_s, nin, sizeof(vh), rp->data, rp->len);
        p5_vq_push(&g_net_dev, rxq, head, (uint32_t)(sizeof(vh) + rp->len));
        g_rx_head = (g_rx_head + 1) % RX_RING_N;
    }
}

static void net_emit_locked(const uint8_t *frame, size_t len) {
    if (len > ETH_MAX) return;
    uint32_t next = (g_rx_tail + 1) % RX_RING_N;
    if (next == g_rx_head) return; /* drop if ring full */
    memcpy(g_rx_ring[g_rx_tail].data, frame, len);
    g_rx_ring[g_rx_tail].len = (uint16_t)len;
    g_rx_tail = next;
    net_flush_rx_locked();
}

static void emit_ip_l4_locked(const uint8_t *dst_mac, uint32_t src_ip, uint32_t dst_ip,
                              uint8_t proto, uint8_t *l4, size_t l4_len) {
    if (14 + 20 + l4_len > ETH_MAX) return;
    uint8_t f[ETH_MAX];
    memcpy(f, dst_mac, 6);
    memcpy(f + 6, HOST_MAC, 6);
    wr16(f + 12, 0x0800);
    uint8_t *ip = f + 14;
    ip[0] = 0x45; ip[1] = 0;
    wr16(ip + 2, (uint16_t)(20 + l4_len));
    wr16(ip + 4, (uint16_t)(g_ip_id++));
    wr16(ip + 6, 0x4000); /* DF */
    ip[8] = 64; ip[9] = proto;
    wr16(ip + 10, 0);
    wr32(ip + 12, src_ip);
    wr32(ip + 16, dst_ip);
    wr16(ip + 10, ip_csum(ip, 20));
    memcpy(ip + 20, l4, l4_len);
    net_emit_locked(f, 14 + 20 + l4_len);
}

static void emit_tcp_locked(struct tcp_flow *t, uint8_t flags, uint32_t seq,
                            const uint8_t *payload, size_t plen) {
    size_t opt_len = (flags & 0x02) ? 4 : 0; /* MSS option on SYN */
    size_t hdr_len = 20 + opt_len;
    uint8_t seg[ETH_MAX];
    memset(seg, 0, hdr_len);
    wr16(seg + 0, t->d_port);
    wr16(seg + 2, t->g_port);
    wr32(seg + 4, seq);
    wr32(seg + 8, t->g_seq);
    seg[12] = (uint8_t)((hdr_len / 4) << 4);
    seg[13] = flags;
    wr16(seg + 14, 65535);
    if (opt_len == 4) {
        seg[20] = 2; seg[21] = 4;
        wr16(seg + 22, TCP_MSS);
    }
    if (plen > 0 && payload) memcpy(seg + hdr_len, payload, plen);
    wr16(seg + 16, l4_csum(t->d_ip, t->g_ip, 6, seg, hdr_len + plen));
    emit_ip_l4_locked(t->g_mac, t->d_ip, t->g_ip, 6, seg, hdr_len + plen);
}

static void tcp_free_locked(struct tcp_flow *t) {
    if (t->fd >= 0) { close(t->fd); t->fd = -1; }
    t->st = TS_FREE;
    t->tx_head = t->tx_len = 0;
    t->guest_fin = t->host_eof = t->host_fin_sent = 0;
}

static void handle_arp_locked(const uint8_t *f, size_t len) {
    if (len < 42) return;
    uint16_t oper = rd16(f + 20);
    if (oper != 1) return;
    uint32_t tpa = rd32(f + 38);
    if (tpa != GW_IP && tpa != DNS_IP) return;
    uint8_t r[42];
    memcpy(r, f + 22, 6);
    memcpy(r + 6, HOST_MAC, 6);
    wr16(r + 12, 0x0806);
    wr16(r + 14, 1); wr16(r + 16, 0x0800);
    r[18] = 6; r[19] = 4;
    wr16(r + 20, 2);
    memcpy(r + 22, HOST_MAC, 6);
    wr32(r + 28, tpa);
    memcpy(r + 32, f + 22, 6);
    memcpy(r + 38, f + 28, 4);
    net_emit_locked(r, sizeof(r));
}

static void handle_udp_locked(const uint8_t *g_mac, uint32_t sip, uint32_t dip,
                              const uint8_t *udp, size_t ulen) {
    if (ulen < 8) return;
    uint16_t sport = rd16(udp), dport = rd16(udp + 2);
    const uint8_t *pl = udp + 8;
    size_t plen = ulen - 8;

    struct udp_flow *u = NULL;
    for (int i = 0; i < UDP_MAX; i++) {
        if (g_udp[i].used && g_udp[i].g_ip == sip && g_udp[i].g_port == sport &&
            g_udp[i].d_ip == dip && g_udp[i].d_port == dport) { u = &g_udp[i]; break; }
    }
    if (!u) {
        for (int i = 0; i < UDP_MAX; i++) {
            if (!g_udp[i].used) { u = &g_udp[i]; break; }
        }
        if (!u) return;
        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) return;
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        u->used = 1; u->fd = fd;
        u->g_ip = sip; u->g_port = sport;
        u->d_ip = dip; u->d_port = dport;
        memcpy(u->g_mac, g_mac, 6);
    }
    u->last_ms = now_ms();
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(dport);
    if (dip == DNS_IP && dport == 53) {
        dst.sin_addr = g_host_dns;
    } else {
        dst.sin_addr.s_addr = htonl(dip);
    }
    (void)sendto(u->fd, pl, plen, 0, (struct sockaddr *)&dst, sizeof(dst));
}

static void handle_tcp_locked(const uint8_t *g_mac, uint32_t sip, uint32_t dip,
                              const uint8_t *tcp, size_t tlen) {
    if (tlen < 20) return;
    uint16_t sport = rd16(tcp), dport = rd16(tcp + 2);
    uint32_t seq = rd32(tcp + 4), ack = rd32(tcp + 8);
    size_t hdr_len = (size_t)((tcp[12] >> 4) & 0x0f) * 4;
    if (hdr_len < 20 || hdr_len > tlen) return;
    uint8_t flags = tcp[13];
    uint16_t wnd = rd16(tcp + 14);
    const uint8_t *pl = tcp + hdr_len;
    size_t plen = tlen - hdr_len;

    struct tcp_flow *t = NULL;
    for (int i = 0; i < TCP_MAX; i++) {
        if (g_tcp[i].st != TS_FREE && g_tcp[i].g_ip == sip && g_tcp[i].g_port == sport &&
            g_tcp[i].d_ip == dip && g_tcp[i].d_port == dport) { t = &g_tcp[i]; break; }
    }

    if (flags & 0x04) { /* RST */
        if (t) tcp_free_locked(t);
        return;
    }

    if ((flags & 0x02) && !t) { /* SYN */
        for (int i = 0; i < TCP_MAX; i++) {
            if (g_tcp[i].st == TS_FREE) { t = &g_tcp[i]; break; }
        }
        if (!t) return;
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return;
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(dport);
        dst.sin_addr.s_addr = (dip == DNS_IP && dport == 53) ? g_host_dns.s_addr : htonl(dip);
        int rc = connect(fd, (struct sockaddr *)&dst, sizeof(dst));
        if (rc != 0 && errno != EINPROGRESS) {
            close(fd);
            return;
        }
        t->st = TS_SYN_SENT;
        t->fd = fd;
        t->g_ip = sip; t->g_port = sport;
        t->d_ip = dip; t->d_port = dport;
        memcpy(t->g_mac, g_mac, 6);
        t->g_seq = seq + 1;
        t->h_seq = (uint32_t)(now_ms() * 1000ULL + (uint64_t)(uintptr_t)t);
        t->h_una = t->h_seq;
        t->g_wnd = wnd ? wnd : 65535;
        t->tx_head = t->tx_len = 0;
        t->guest_fin = t->host_eof = t->host_fin_sent = 0;
        t->last_rx_ms = t->last_tx_ms = t->last_ack_ms = now_ms();
        return;
    }

    if (!t) {
        /* Unknown flow: reply RST */
        struct tcp_flow tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.g_ip = sip; tmp.g_port = sport; tmp.d_ip = dip; tmp.d_port = dport;
        memcpy(tmp.g_mac, g_mac, 6);
        tmp.g_seq = seq + (uint32_t)plen + ((flags & 0x03) ? 1U : 0U);
        emit_tcp_locked(&tmp, 0x14, ack, NULL, 0);
        return;
    }

    t->last_rx_ms = now_ms();
    t->g_wnd = wnd;

    /* Handle guest ACK advancing our unacked tx buffer */
    if (flags & 0x10) {
        int32_t adv = (int32_t)(ack - t->h_una);
        if (adv > 0 && (uint32_t)adv <= t->tx_len) {
            t->tx_head = (t->tx_head + (uint32_t)adv) % TCP_BUF;
            t->tx_len -= (uint32_t)adv;
            t->h_una = ack;
            t->last_ack_ms = now_ms();
        } else if (t->host_fin_sent && ack == t->h_seq) {
            t->h_una = ack;
            if (t->guest_fin) { tcp_free_locked(t); return; }
        }
    }

    /* Forward in-order payload from guest to host TCP socket */
    if (plen > 0 && seq == t->g_seq && t->st == TS_ESTAB) {
        ssize_t n = send(t->fd, pl, plen, MSG_DONTWAIT);
        if (n > 0) {
            t->g_seq += (uint32_t)n;
            emit_tcp_locked(t, 0x10, t->h_seq, NULL, 0);
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            emit_tcp_locked(t, 0x14, t->h_seq, NULL, 0);
            tcp_free_locked(t);
            return;
        }
    } else if (plen > 0 && (int32_t)(seq - t->g_seq) < 0) {
        /* Duplicate segment: re-ACK current g_seq */
        emit_tcp_locked(t, 0x10, t->h_seq, NULL, 0);
    }

    if ((flags & 0x01) && (seq + plen == t->g_seq)) { /* FIN */
        t->g_seq++;
        t->guest_fin = 1;
        shutdown(t->fd, SHUT_WR);
        emit_tcp_locked(t, 0x10, t->h_seq, NULL, 0);
        if (t->host_fin_sent) { tcp_free_locked(t); return; }
        t->st = TS_CLOSE_WAIT;
    }
}

static void net_process_tx_locked(void) {
    struct p5_vqueue *txq = &g_net_dev.q[1];
    uint16_t head = 0;
    while (p5_vq_pop(txq, &head)) {
        struct p5_iov_seg in_s[4], out_s[16];
        int nin = 0, nout = 0;
        if (p5_vq_gather(txq, head, in_s, 4, &nin, out_s, 16, &nout) != 0 || nout < 1) {
            p5_vq_push(&g_net_dev, txq, head, 0);
            continue;
        }
        size_t tot = p5_iov_total(out_s, nout);
        if (tot > sizeof(struct virtio_net_hdr) + 14) {
            uint8_t buf[ETH_MAX];
            size_t flen = tot - sizeof(struct virtio_net_hdr);
            if (flen > sizeof(buf)) flen = sizeof(buf);
            p5_iov_read(out_s, nout, sizeof(struct virtio_net_hdr), buf, flen);
            uint16_t eth = rd16(buf + 12);
            if (eth == 0x0806) {
                handle_arp_locked(buf, flen);
            } else if (eth == 0x0800 && flen >= 34) {
                const uint8_t *ip = buf + 14;
                size_t ihl = (size_t)(ip[0] & 0x0f) * 4;
                uint16_t iplen = rd16(ip + 2);
                if (ihl >= 20 && 14 + iplen <= flen && iplen > ihl) {
                    uint32_t sip = rd32(ip + 12), dip = rd32(ip + 16);
                    uint8_t proto = ip[9];
                    const uint8_t *l4 = ip + ihl;
                    size_t l4len = iplen - ihl;
                    if (proto == 1 && l4len >= 8 && l4[0] == 8 && (dip == GW_IP || dip == DNS_IP)) {
                        /* ICMP Echo Reply */
                        uint8_t rep[ETH_MAX];
                        if (l4len <= sizeof(rep)) {
                            memcpy(rep, l4, l4len);
                            rep[0] = 0; wr16(rep + 2, 0);
                            wr16(rep + 2, ip_csum(rep, l4len));
                            emit_ip_l4_locked(buf + 6, dip, sip, 1, rep, l4len);
                        }
                    } else if (proto == 17) {
                        handle_udp_locked(buf + 6, sip, dip, l4, l4len);
                    } else if (proto == 6) {
                        handle_tcp_locked(buf + 6, sip, dip, l4, l4len);
                    }
                }
            }
        }
        p5_vq_push(&g_net_dev, txq, head, 0);
    }
}

static void *net_io_thread(void *arg) {
    (void)arg;
    struct pollfd pfds[TCP_MAX + UDP_MAX];
    int kinds[TCP_MAX + UDP_MAX], idxs[TCP_MAX + UDP_MAX];
    while (1) {
        int nfds = 0;
        uint64_t tnow = now_ms();
        pthread_mutex_lock(&g_net_mu);
        if (g_net_stop) { pthread_mutex_unlock(&g_net_mu); break; }
        net_process_tx_locked();
        net_flush_rx_locked();
        for (int i = 0; i < TCP_MAX; i++) {
            struct tcp_flow *t = &g_tcp[i];
            if (t->st == TS_FREE) continue;
            if (t->st == TS_SYN_SENT) {
                pfds[nfds].fd = t->fd; pfds[nfds].events = POLLOUT; pfds[nfds].revents = 0;
                kinds[nfds] = 1; idxs[nfds] = i; nfds++;
            } else {
                short ev = 0;
                if (!t->host_eof && t->tx_len < TCP_BUF - TCP_MSS) ev |= POLLIN;
                if (ev) {
                    pfds[nfds].fd = t->fd; pfds[nfds].events = ev; pfds[nfds].revents = 0;
                    kinds[nfds] = 1; idxs[nfds] = i; nfds++;
                }
                /* Push newly queued tx bytes up to guest window (burst up to 64 KiB in flight) */
                if (t->tx_len > 0) {
                    int sent_burst = 0;
                    while (sent_burst < 16) {
                        uint32_t in_flight = (uint32_t)(t->h_seq - t->h_una);
                        if (in_flight >= t->tx_len || in_flight >= 65536) break;
                        uint32_t send_off = (t->tx_head + in_flight) % TCP_BUF;
                        uint32_t avail = t->tx_len - in_flight;
                        uint32_t chunk = avail < TCP_MSS ? avail : TCP_MSS;
                        uint8_t seg[TCP_MSS];
                        uint32_t first = TCP_BUF - send_off;
                        if (first >= chunk) memcpy(seg, t->tx_buf + send_off, chunk);
                        else { memcpy(seg, t->tx_buf + send_off, first); memcpy(seg + first, t->tx_buf, chunk - first); }
                        emit_tcp_locked(t, 0x18, t->h_seq, seg, chunk);
                        t->h_seq += chunk;
                        t->last_tx_ms = tnow;
                        sent_burst++;
                    }
                    uint32_t in_flight = (uint32_t)(t->h_seq - t->h_una);
                    if (sent_burst == 0 && in_flight > 0 && tnow - t->last_tx_ms > 250) {
                        /* Simple timeout retransmit of oldest unacked segment */
                        uint32_t chunk = t->tx_len < TCP_MSS ? t->tx_len : TCP_MSS;
                        uint8_t seg[TCP_MSS];
                        uint32_t first = TCP_BUF - t->tx_head;
                        if (first >= chunk) memcpy(seg, t->tx_buf + t->tx_head, chunk);
                        else { memcpy(seg, t->tx_buf + t->tx_head, first); memcpy(seg + first, t->tx_buf, chunk - first); }
                        emit_tcp_locked(t, 0x18, t->h_una, seg, chunk);
                        t->last_tx_ms = tnow;
                    }
                } else if (t->host_eof && !t->host_fin_sent) {
                    emit_tcp_locked(t, 0x11, t->h_seq, NULL, 0); /* FIN|ACK */
                    t->h_seq++;
                    t->host_fin_sent = 1;
                    t->last_tx_ms = tnow;
                }
                if (tnow - t->last_rx_ms > 120000) tcp_free_locked(t);
            }
        }
        for (int i = 0; i < UDP_MAX; i++) {
            if (!g_udp[i].used) continue;
            if (tnow - g_udp[i].last_ms > 30000) {
                close(g_udp[i].fd); g_udp[i].used = 0; continue;
            }
            pfds[nfds].fd = g_udp[i].fd; pfds[nfds].events = POLLIN; pfds[nfds].revents = 0;
            kinds[nfds] = 2; idxs[nfds] = i; nfds++;
        }
        pthread_mutex_unlock(&g_net_mu);

        int r = nfds > 0 ? poll(pfds, (nfds_t)nfds, 2) : (usleep(2000), 0);
        if (r > 0) {
            pthread_mutex_lock(&g_net_mu);
            for (int k = 0; k < nfds; k++) {
                if (!pfds[k].revents) continue;
                if (kinds[k] == 1) {
                    struct tcp_flow *t = &g_tcp[idxs[k]];
                    if (t->st == TS_FREE) continue;
                    if (t->st == TS_SYN_SENT) {
                        int err = 0; socklen_t el = sizeof(err);
                        if (getsockopt(t->fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0 && err == 0) {
                            t->st = TS_ESTAB;
                            emit_tcp_locked(t, 0x12, t->h_seq, NULL, 0); /* SYN|ACK */
                            t->h_seq++;
                            t->h_una = t->h_seq;
                        } else {
                            emit_tcp_locked(t, 0x14, t->h_seq, NULL, 0);
                            tcp_free_locked(t);
                        }
                    } else if ((pfds[k].revents & (POLLIN | POLLHUP | POLLERR)) && !t->host_eof) {
                        uint32_t room = TCP_BUF - t->tx_len;
                        if (room > 0) {
                            uint8_t buf[TCP_MSS * 4];
                            uint32_t want = room < sizeof(buf) ? room : (uint32_t)sizeof(buf);
                            ssize_t n = recv(t->fd, buf, want, MSG_DONTWAIT);
                            if (n > 0) {
                                uint32_t tail = (t->tx_head + t->tx_len) % TCP_BUF;
                                uint32_t first = TCP_BUF - tail;
                                if (first >= (uint32_t)n) memcpy(t->tx_buf + tail, buf, (size_t)n);
                                else { memcpy(t->tx_buf + tail, buf, first); memcpy(t->tx_buf, buf + first, (size_t)n - first); }
                                t->tx_len += (uint32_t)n;
                            } else if (n == 0) {
                                t->host_eof = 1;
                            } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
                                emit_tcp_locked(t, 0x14, t->h_seq, NULL, 0);
                                tcp_free_locked(t);
                            }
                        }
                    }
                } else if (kinds[k] == 2) {
                    struct udp_flow *u = &g_udp[idxs[k]];
                    if (!u->used) continue;
                    uint8_t buf[1472];
                    ssize_t n = recv(u->fd, buf, sizeof(buf), MSG_DONTWAIT);
                    if (n > 0) {
                        uint8_t pkt[ETH_MAX];
                        wr16(pkt + 0, u->d_port);
                        wr16(pkt + 2, u->g_port);
                        wr16(pkt + 4, (uint16_t)(8 + n));
                        wr16(pkt + 6, 0);
                        memcpy(pkt + 8, buf, (size_t)n);
                        wr16(pkt + 6, l4_csum(u->d_ip, u->g_ip, 17, pkt, 8 + (size_t)n));
                        emit_ip_l4_locked(u->g_mac, u->d_ip, u->g_ip, 17, pkt, 8 + (size_t)n);
                        u->last_ms = now_ms();
                    }
                }
            }
            pthread_mutex_unlock(&g_net_mu);
        }
    }
    return NULL;
}

static void pick_host_dns(void) {
    inet_pton(AF_INET, "1.1.1.1", &g_host_dns);
    FILE *fp = fopen("/etc/resolv.conf", "r");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char ip[64];
        if (sscanf(line, "nameserver %63s", ip) == 1) {
            struct in_addr a;
            if (inet_pton(AF_INET, ip, &a) == 1 && (ntohl(a.s_addr) >> 24) != 127) {
                g_host_dns = a;
                break;
            }
        }
    }
    fclose(fp);
}

int p5_net_init(void) {
    pick_host_dns();
    memset(&g_net_dev, 0, sizeof(g_net_dev));
    g_net_dev.device_id = 1; /* virtio-net */
    g_net_dev.spi_intid = P5_VNET_IRQ;
    g_net_dev.dev_features = (1ULL << 32) | (1ULL << VIRTIO_NET_F_MAC) | (1ULL << VIRTIO_NET_F_STATUS);
    g_net_dev.nqueues = 2; /* 0=rx, 1=tx */
    g_net_dev.q[0].max_num = 256;
    g_net_dev.q[1].max_num = 256;
    for (int i = 0; i < TCP_MAX; i++) {
        g_tcp[i].fd = -1;
        g_tcp[i].tx_buf = (uint8_t *)malloc(TCP_BUF);
    }
    g_net_stop = 0;
    if (pthread_create(&g_net_thr, NULL, net_io_thread, NULL) != 0) return -errno;
    g_net_started = 1;
    return 0;
}

void p5_net_shutdown(void) {
    pthread_mutex_lock(&g_net_mu);
    g_net_stop = 1;
    for (int i = 0; i < TCP_MAX; i++) if (g_tcp[i].st != TS_FREE) tcp_free_locked(&g_tcp[i]);
    for (int i = 0; i < UDP_MAX; i++) if (g_udp[i].used) { close(g_udp[i].fd); g_udp[i].used = 0; }
    pthread_mutex_unlock(&g_net_mu);
    if (g_net_started) { pthread_join(g_net_thr, NULL); g_net_started = 0; }
    for (int i = 0; i < TCP_MAX; i++) { free(g_tcp[i].tx_buf); g_tcp[i].tx_buf = NULL; }
}

uint64_t p5_net_mmio_read(uint64_t off) {
    pthread_mutex_lock(&g_net_mu);
    int handled = 0;
    uint64_t v = p5_vdev_common_read(&g_net_dev, off, &handled);
    if (!handled && off >= 0x100 && off < 0x108) {
        uint8_t cfg[8] = { GUEST_MAC[0], GUEST_MAC[1], GUEST_MAC[2], GUEST_MAC[3],
                           GUEST_MAC[4], GUEST_MAC[5], 1, 0 /* link up */ };
        size_t o = (size_t)(off - 0x100);
        uint32_t val = 0;
        for (size_t k = 0; k < 4 && o + k < sizeof(cfg); k++) val |= (uint32_t)cfg[o + k] << (k * 8);
        v = val;
    }
    pthread_mutex_unlock(&g_net_mu);
    return v;
}

void p5_net_mmio_write(uint64_t off, uint64_t val) {
    pthread_mutex_lock(&g_net_mu);
    uint32_t nq = UINT32_MAX;
    p5_vdev_common_write(&g_net_dev, off, val, &nq);
    if (nq == 1) net_process_tx_locked();
    else if (nq == 0) net_flush_rx_locked();
    pthread_mutex_unlock(&g_net_mu);
}
