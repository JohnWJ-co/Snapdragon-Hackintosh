/* Freestanding macOS ARM64 /docker CLI client for Stage C & D2.
 * Talks HTTP/1.1 to 127.0.0.1:2375 (and forwarded ports 8080/8081/9000) over virtio-vsock.
 * Commands:
 *   ping, version, info, images, run <image> [cmd], poweroff
 *   keepalive, inspect <id>, stats <id>, logs [-f] <id>, exec <id> <cmd>, d2test
 */
#include "e4_common.h"
typedef unsigned short uint16_t;
typedef short int16_t;

#define SYS_recvfrom   29
#define SYS_fcntl      92
#define SYS_socket     97
#define SYS_connect    98
#define SYS_setsockopt 105
#define SYS_sendto     133
#define SYS_shutdown   134
#define SYS_poll       230

#define AF_INET        2
#define SOCK_STREAM    1
#define SOL_SOCKET     0xFFFF
#define SO_RCVTIMEO    0x1006
#define F_GETFL        3
#define F_SETFL        4
#define O_NONBLOCK     0x0004
#define MSG_DONTWAIT   0x0080
#define EAGAIN_D       35
#define EINPROGRESS_D  36
#define POLLIN_D       0x0001
#define POLLOUT_D      0x0004
#define POLLERR_D      0x0008
#define POLLHUP_D      0x0010

struct darwin_sockaddr_in {
    uint8_t  sin_len;
    uint8_t  sin_family;
    uint16_t sin_port;
    uint32_t sin_addr;
    uint8_t  sin_zero[8];
};

struct darwin_pollfd {
    int32_t fd;
    int16_t events;
    int16_t revents;
};

static int g_cons = 1;
#define IO_CAP (2U * 1024U * 1024U)
static char *g_resp = 0;
static char *g_body = 0;

static inline uint16_t bswap16(uint16_t x) { return (uint16_t)((x >> 8) | (x << 8)); }
static inline uint32_t bswap32(uint32_t x) {
    return ((x & 0xFFU) << 24) | ((x & 0xFF00U) << 8) | ((x & 0xFF0000U) >> 8) | ((x >> 24) & 0xFFU);
}
static inline uint8_t big_pattern(uint32_t i) {
    return (uint8_t)((i * 31U + (i >> 8) + 0x5AU) & 0xFFU);
}

static size_t append(char *dst, size_t off, size_t cap, const char *s) {
    while (*s && off + 1 < cap) dst[off++] = *s++;
    dst[off] = 0;
    return off;
}
static size_t append_u(char *dst, size_t off, size_t cap, uint64_t v) {
    char b[21]; int i = 20; b[20] = 0;
    do b[--i] = (char)('0' + (v % 10)); while (v /= 10);
    return append(dst, off, cap, &b[i]);
}

static char lc(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c; }

static int str_has(const char *hay, const char *needle) {
    size_t nl = x1e_strlen(needle);
    if (!nl) return 1;
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (j < nl && hay[i + j] == needle[j]) j++;
        if (j == nl) return 1;
    }
    return 0;
}

static const char *str_ihas(const char *hay, size_t hay_len, const char *needle) {
    size_t nl = x1e_strlen(needle);
    if (!nl || nl > hay_len) return 0;
    for (size_t i = 0; i + nl <= hay_len; i++) {
        size_t j = 0;
        while (j < nl && lc(hay[i + j]) == lc(needle[j])) j++;
        if (j == nl) return hay + i;
    }
    return 0;
}

static int parse_http_status(const char *buf, size_t len) {
    int code = 0;
    for (size_t i = 0; i < len && i < 32; i++) {
        if (buf[i] == ' ') {
            for (int k = 1; k <= 3 && i + k < len && buf[i + k] >= '0' && buf[i + k] <= '9'; k++)
                code = code * 10 + (buf[i + k] - '0');
            break;
        }
    }
    return code;
}

static int64_t parse_content_length(const char *hdr, size_t hlen) {
    const char *p = str_ihas(hdr, hlen, "content-length:");
    if (!p) return -1;
    p += 15;
    while (p < hdr + hlen && (*p == ' ' || *p == '\t')) p++;
    int64_t v = 0;
    int any = 0;
    while (p < hdr + hlen && *p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        any = 1;
        p++;
    }
    return any ? v : -1;
}

static int is_chunked(const char *hdr, size_t hlen) {
    const char *p = str_ihas(hdr, hlen, "transfer-encoding:");
    if (!p) return 0;
    const char *end = p;
    while (end < hdr + hlen && *end != '\r' && *end != '\n') end++;
    return str_ihas(p, (size_t)(end - p), "chunked") != 0;
}

/* Returns bytes consumed from raw chunked stream if complete (terminated by 0\r\n\r\n), else -1. */
static int64_t try_decode_chunked(const char *in, size_t in_len, char *out, size_t out_cap, size_t *out_len) {
    size_t i = 0, o = 0;
    while (i < in_len) {
        size_t csz = 0;
        int any = 0;
        int found_nl = 0;
        while (i < in_len) {
            char c = in[i++];
            if (c >= '0' && c <= '9') { csz = (csz << 4) | (size_t)(c - '0'); any = 1; }
            else if (c >= 'a' && c <= 'f') { csz = (csz << 4) | (size_t)(c - 'a' + 10); any = 1; }
            else if (c >= 'A' && c <= 'F') { csz = (csz << 4) | (size_t)(c - 'A' + 10); any = 1; }
            else if (c == '\r' || c == ';') {
                while (i < in_len && in[i] != '\n') i++;
                if (i < in_len) { i++; found_nl = 1; }
                break;
            } else if (c == '\n') { found_nl = 1; break; }
            else return -2;
        }
        if (!found_nl) return -1;
        if (!any) return -2;
        if (csz == 0) {
            if (i + 2 <= in_len && in[i] == '\r' && in[i + 1] == '\n') {
                if (out && out_cap > 0) out[o < out_cap ? o : out_cap - 1] = 0;
                if (out_len) *out_len = o;
                return (int64_t)(i + 2);
            }
            return -1;
        }
        if (i + csz + 2 > in_len) return -1;
        if (out) {
            for (size_t k = 0; k < csz && o + 1 < out_cap; k++) out[o++] = in[i + k];
        } else {
            o += csz;
        }
        i += csz;
        if (in[i] == '\r') i++;
        if (i < in_len && in[i] == '\n') i++;
    }
    return -1;
}

static int set_nonblock(int fd) {
    int e = 0;
    int64_t fl = darwin_syscall6(SYS_fcntl, (uint64_t)fd, F_GETFL, 0, 0, 0, 0, &e);
    if (fl < 0) return -1;
    return darwin_syscall6(SYS_fcntl, (uint64_t)fd, F_SETFL, (uint64_t)(fl | O_NONBLOCK), 0, 0, 0, &e) < 0 ? -1 : 0;
}

static int tcp_connect_port(uint16_t port, int timeout_sec) {
    int e = 0;
    int fd = (int)darwin_syscall6(SYS_socket, AF_INET, SOCK_STREAM, 0, 0, 0, 0, &e);
    if (fd < 0) return -1;
    struct darwin_timeval tv = { .tv_sec = timeout_sec, .tv_usec = 0, .pad_ = 0 };
    (void)darwin_syscall6(SYS_setsockopt, (uint64_t)fd, SOL_SOCKET, SO_RCVTIMEO, (uint64_t)&tv, sizeof(tv), 0, &e);
    struct darwin_sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_len = 16;
    sa.sin_family = AF_INET;
    sa.sin_port = bswap16(port);
    sa.sin_addr = bswap32(0x7F000001U);
    if (darwin_syscall6(SYS_connect, (uint64_t)fd, (uint64_t)&sa, 16, 0, 0, 0, &e) < 0) {
        sys_close(fd);
        return -2;
    }
    return fd;
}

static int send_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    int e = 0;
    while (sent < len) {
        int64_t n = darwin_syscall6(SYS_sendto, (uint64_t)fd, (uint64_t)(p + sent), len - sent, 0, 0, 0, &e);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

/* Per-connection reader buffer for HTTP/1.1 keep-alive pipelining/reuse. */
struct ka_conn {
    int fd;
    size_t len;
};

static int http_ka_req(struct ka_conn *kc, uint16_t port, const char *method, const char *path,
                       const char *json_body, int keep_alive, int *http_status, size_t *body_len) {
    if (http_status) *http_status = 0;
    if (body_len) *body_len = 0;
    g_body[0] = 0;

    char req[2048];
    size_t rlen = 0;
    rlen = append(req, rlen, sizeof(req), method);
    rlen = append(req, rlen, sizeof(req), " ");
    rlen = append(req, rlen, sizeof(req), path);
    rlen = append(req, rlen, sizeof(req), " HTTP/1.1\r\nHost: 127.0.0.1:");
    rlen = append_u(req, rlen, sizeof(req), port);
    rlen = append(req, rlen, sizeof(req), keep_alive ? "\r\nConnection: keep-alive\r\n" : "\r\nConnection: close\r\n");
    if (json_body) {
        rlen = append(req, rlen, sizeof(req), "Content-Type: application/json\r\nContent-Length: ");
        rlen = append_u(req, rlen, sizeof(req), x1e_strlen(json_body));
        rlen = append(req, rlen, sizeof(req), "\r\n\r\n");
        rlen = append(req, rlen, sizeof(req), json_body);
    } else {
        rlen = append(req, rlen, sizeof(req), "\r\n");
    }

    if (send_all(kc->fd, req, rlen) < 0) return -3;

    int e = 0;
    int eof = 0;
    size_t hdr_end = 0;
    int64_t cl = -1;
    int chunked = 0;

    for (;;) {
        if (!hdr_end) {
            for (size_t i = 0; i + 3 < kc->len; i++) {
                if (g_resp[i] == '\r' && g_resp[i + 1] == '\n' && g_resp[i + 2] == '\r' && g_resp[i + 3] == '\n') {
                    hdr_end = i + 4;
                    cl = parse_content_length(g_resp, hdr_end);
                    chunked = is_chunked(g_resp, hdr_end);
                    if (http_status) *http_status = parse_http_status(g_resp, hdr_end);
                    break;
                }
            }
        }
        if (hdr_end) {
            int st = parse_http_status(g_resp, hdr_end);
            size_t raw_avail = kc->len - hdr_end;
            if (st == 204 || st == 304) {
                if (body_len) *body_len = 0;
                g_body[0] = 0;
                size_t rem = kc->len - hdr_end;
                for (size_t k = 0; k < rem; k++) g_resp[k] = g_resp[hdr_end + k];
                kc->len = rem;
                return 0;
            }
            if (chunked) {
                size_t decoded = 0;
                int64_t used = try_decode_chunked(g_resp + hdr_end, raw_avail, g_body, IO_CAP, &decoded);
                if (used >= 0) {
                    if (body_len) *body_len = decoded;
                    size_t total = hdr_end + (size_t)used;
                    size_t rem = kc->len - total;
                    for (size_t k = 0; k < rem; k++) g_resp[k] = g_resp[total + k];
                    kc->len = rem;
                    return 0;
                }
                if (used == -2) return -5;
            } else if (cl >= 0) {
                if (raw_avail >= (size_t)cl) {
                    size_t ncopy = (size_t)cl < IO_CAP - 1 ? (size_t)cl : IO_CAP - 1;
                    memcpy(g_body, g_resp + hdr_end, ncopy);
                    g_body[ncopy] = 0;
                    if (body_len) *body_len = ncopy;
                    size_t total = hdr_end + (size_t)cl;
                    size_t rem = kc->len - total;
                    for (size_t k = 0; k < rem; k++) g_resp[k] = g_resp[total + k];
                    kc->len = rem;
                    return 0;
                }
            } else if (eof) {
                size_t ncopy = raw_avail < IO_CAP - 1 ? raw_avail : IO_CAP - 1;
                memcpy(g_body, g_resp + hdr_end, ncopy);
                g_body[ncopy] = 0;
                if (body_len) *body_len = ncopy;
                kc->len = 0;
                return 0;
            }
        }
        if (eof || kc->len >= IO_CAP - 1) break;
        size_t space = IO_CAP - 1 - kc->len;
        if (space > 65536U) space = 65536U;
        int64_t n = darwin_syscall6(SYS_recvfrom, (uint64_t)kc->fd, (uint64_t)(g_resp + kc->len), space, 0, 0, 0, &e);
        if (n <= 0) { eof = 1; continue; }
        kc->len += (size_t)n;
        g_resp[kc->len] = 0;
    }
    return -4;
}

static int http_req(const char *method, const char *path, const char *json_body, int *http_status, size_t *body_len) {
    int to = (path[1] == '_' && path[2] == 'p') ? 2 : 45;
    int fd = tcp_connect_port(2375, to);
    if (fd < 0) return fd;
    struct ka_conn kc = { .fd = fd, .len = 0 };
    int rc = http_ka_req(&kc, 2375, method, path, json_body, 0, http_status, body_len);
    sys_close(fd);
    return rc;
}

static void print_preview(const char *prefix, const char *s) {
    struct line l = { .n = 0 };
    put(&l, prefix);
    for (size_t i = 0; s[i] && l.n < sizeof(l.s) - 2; i++) {
        char ch = s[i];
        if (ch == '\n' || ch == '\r') ch = ' ';
        if (ch >= 0x20 && ch <= 0x7E) l.s[l.n++] = ch;
    }
    say(g_cons, &l);
}

static int extract_json_field(const char *json, const char *field_prefix, char *out, size_t cap) {
    size_t kl = x1e_strlen(field_prefix);
    for (size_t i = 0; json[i]; i++) {
        size_t j = 0;
        while (j < kl && json[i + j] == field_prefix[j]) j++;
        if (j == kl) {
            size_t k = 0;
            const char *p = json + i + kl;
            while (*p && *p != '"' && k + 1 < cap) out[k++] = *p++;
            out[k] = 0;
            if (k > 0) return 0;
        }
    }
    return -1;
}

static int extract_json_id(const char *json, char *out, size_t cap) {
    return extract_json_field(json, "\"Id\":\"", out, cap);
}

static void strip_docker_logs(const char *in, size_t len, char *out, size_t cap) {
    if (len >= 8 && (in[0] == 1 || in[0] == 2) && in[1] == 0 && in[2] == 0 && in[3] == 0) {
        size_t i = 0, o = 0;
        while (i + 8 <= len) {
            uint32_t sz = ((uint32_t)(uint8_t)in[i + 4] << 24) |
                          ((uint32_t)(uint8_t)in[i + 5] << 16) |
                          ((uint32_t)(uint8_t)in[i + 6] << 8)  |
                          ((uint32_t)(uint8_t)in[i + 7]);
            i += 8;
            for (uint32_t k = 0; k < sz && i < len && o + 1 < cap; k++)
                out[o++] = in[i++];
        }
        out[o] = 0;
    } else {
        size_t n = len < cap - 1 ? len : cap - 1;
        memcpy(out, in, n);
        out[n] = 0;
    }
}

static int run_logs_follow(const char *cid, char *out, size_t out_cap) {
    int fd = tcp_connect_port(2375, 20);
    if (fd < 0) return -1;
    char req[512];
    size_t rl = 0;
    rl = append(req, rl, sizeof(req), "GET /containers/");
    rl = append(req, rl, sizeof(req), cid);
    rl = append(req, rl, sizeof(req), "/logs?follow=1&stdout=1&stderr=1 HTTP/1.1\r\nHost: 127.0.0.1:2375\r\nConnection: close\r\n\r\n");
    if (send_all(fd, req, rl) < 0) { sys_close(fd); return -2; }

    size_t got = 0;
    int e = 0;
    while (got < IO_CAP - 1) {
        int64_t n = darwin_syscall6(SYS_recvfrom, (uint64_t)fd, (uint64_t)(g_resp + got), 16384, 0, 0, 0, &e);
        if (n <= 0) break;
        got += (size_t)n;
        g_resp[got] = 0;
    }
    sys_close(fd);
    int st = parse_http_status(g_resp, got);
    if (st != 200) return -3;
    size_t hdr_end = 0;
    for (size_t i = 0; i + 3 < got; i++) {
        if (g_resp[i] == '\r' && g_resp[i + 1] == '\n' && g_resp[i + 2] == '\r' && g_resp[i + 3] == '\n') {
            hdr_end = i + 4;
            break;
        }
    }
    if (!hdr_end) return -4;
    size_t bl = 0;
    if (is_chunked(g_resp, hdr_end)) {
        if (try_decode_chunked(g_resp + hdr_end, got - hdr_end, g_body, IO_CAP, &bl) < 0) return -5;
    } else {
        bl = got - hdr_end;
        if (bl >= IO_CAP) bl = IO_CAP - 1;
        memcpy(g_body, g_resp + hdr_end, bl);
        g_body[bl] = 0;
    }
    strip_docker_logs(g_body, bl, out, out_cap);
    return 0;
}

static int run_exec_hijack(const char *cid, char *out, size_t out_cap) {
    /* 1. Create exec instance */
    int st = 0;
    size_t bl = 0;
    char path[256];
    size_t pl = 0;
    pl = append(path, pl, sizeof(path), "/containers/");
    pl = append(path, pl, sizeof(path), cid);
    pl = append(path, pl, sizeof(path), "/exec");
    const char *ecfg = "{\"AttachStdin\":true,\"AttachStdout\":true,\"AttachStderr\":true,\"Tty\":false,\"Cmd\":[\"/app\",\"echo-stdin\"]}";
    if (http_req("POST", path, ecfg, &st, &bl) != 0 || st != 201) return -1;
    char eid[128];
    if (extract_json_id(g_body, eid, sizeof(eid)) != 0) return -2;

    /* 2. Upgrade connection to raw hijacked TCP stream */
    int fd = tcp_connect_port(2375, 20);
    if (fd < 0) return -3;
    const char *sbody = "{\"Detach\":false,\"Tty\":false}";
    char req[1024];
    size_t rl = 0;
    rl = append(req, rl, sizeof(req), "POST /exec/");
    rl = append(req, rl, sizeof(req), eid);
    rl = append(req, rl, sizeof(req), "/start HTTP/1.1\r\nHost: 127.0.0.1:2375\r\nContent-Type: application/json\r\nContent-Length: ");
    rl = append_u(req, rl, sizeof(req), x1e_strlen(sbody));
    rl = append(req, rl, sizeof(req), "\r\nConnection: Upgrade\r\nUpgrade: tcp\r\n\r\n");
    rl = append(req, rl, sizeof(req), sbody);
    if (send_all(fd, req, rl) < 0) { sys_close(fd); return -4; }

    /* Read until HTTP/1.1 101 header end (preserving any trailing multiplexed bytes!). */
    size_t got = 0, hdr_end = 0;
    int e = 0;
    while (!hdr_end && got < 8192) {
        int64_t n = darwin_syscall6(SYS_recvfrom, (uint64_t)fd, (uint64_t)(g_resp + got), 4096, 0, 0, 0, &e);
        if (n <= 0) { sys_close(fd); return -5; }
        got += (size_t)n;
        g_resp[got] = 0;
        for (size_t i = 0; i + 3 < got; i++) {
            if (g_resp[i] == '\r' && g_resp[i + 1] == '\n' && g_resp[i + 2] == '\r' && g_resp[i + 3] == '\n') {
                hdr_end = i + 4;
                break;
            }
        }
    }
    if (!hdr_end || parse_http_status(g_resp, hdr_end) != 101) { sys_close(fd); return -6; }

    /* Preserve trailing bytes received together with 101 headers. */
    size_t stream_len = got - hdr_end;
    if (stream_len > 0) memcpy(g_body, g_resp + hdr_end, stream_len);

    /* 3. Send interactive stdin lines and close write side. */
    const char *msg = "hello-from-macos\nsecond-line\nQUIT\n";
    if (send_all(fd, msg, x1e_strlen(msg)) < 0) { sys_close(fd); return -7; }
    (void)darwin_syscall6(SYS_shutdown, (uint64_t)fd, 1 /* SHUT_WR */, 0, 0, 0, 0, &e);

    /* 4. Read remaining multiplexed stdout/stderr frames until EOF. */
    while (stream_len < IO_CAP - 1) {
        int64_t n = darwin_syscall6(SYS_recvfrom, (uint64_t)fd, (uint64_t)(g_body + stream_len), 16384, 0, 0, 0, &e);
        if (n <= 0) break;
        stream_len += (size_t)n;
    }
    sys_close(fd);
    g_body[stream_len] = 0;
    strip_docker_logs(g_body, stream_len, out, out_cap);
    return 0;
}

/* Full-duplex non-blocking XOR 0xA5 verification worker on 127.0.0.1:9000. */
static int xor_worker(uint32_t worker_id, uint32_t total_bytes) {
    int fd = tcp_connect_port(9000, 30);
    if (fd < 0) {
        struct line el = { .n = 0 };
        put(&el, "[docker] xor w="); num(&el, worker_id); put(&el, " connect fail="); num(&el, (uint64_t)(-fd)); say(g_cons, &el);
        return 1;
    }
    (void)set_nonblock(fd);

    uint8_t sbuf[16384];
    uint8_t rbuf[16384];
    uint32_t sent = 0, recvd = 0;
    int shut = 0;

    while (recvd < total_bytes) {
        struct darwin_pollfd pf = { .fd = fd, .events = 0, .revents = 0 };
        if (sent < total_bytes) pf.events |= POLLOUT_D;
        pf.events |= POLLIN_D;
        int e = 0;
        int64_t pr = darwin_syscall6(SYS_poll, (uint64_t)&pf, 1, 20000, 0, 0, 0, &e);
        if (pr <= 0) {
            struct line el = { .n = 0 };
            put(&el, "[docker] xor w="); num(&el, worker_id); put(&el, " poll="); num(&el, (uint64_t)(pr < 0 ? -e : 0));
            put(&el, " sent="); num(&el, sent); put(&el, " recvd="); num(&el, recvd); say(g_cons, &el);
            sys_close(fd); return 2;
        }
        if (pf.revents & POLLERR_D) { sys_close(fd); return 3; }

        if ((pf.revents & POLLOUT_D) && sent < total_bytes) {
            uint32_t chunk = total_bytes - sent;
            if (chunk > sizeof(sbuf)) chunk = (uint32_t)sizeof(sbuf);
            for (uint32_t i = 0; i < chunk; i++) {
                uint32_t idx = sent + i;
                sbuf[i] = (uint8_t)((idx * 17U + worker_id * 29U + (idx >> 9)) & 0xFFU);
            }
            int64_t n = darwin_syscall6(SYS_sendto, (uint64_t)fd, (uint64_t)sbuf, chunk, MSG_DONTWAIT, 0, 0, &e);
            if (n > 0) sent += (uint32_t)n;
            else if (n < 0 && e != EAGAIN_D && e != EINPROGRESS_D) { sys_close(fd); return 4; }
        }
        if (sent == total_bytes && !shut) {
            (void)darwin_syscall6(SYS_shutdown, (uint64_t)fd, 1, 0, 0, 0, 0, &e);
            shut = 1;
        }
        if (pf.revents & (POLLIN_D | POLLHUP_D)) {
            int64_t n = darwin_syscall6(SYS_recvfrom, (uint64_t)fd, (uint64_t)rbuf, sizeof(rbuf), MSG_DONTWAIT, 0, 0, &e);
            if (n > 0) {
                for (int64_t i = 0; i < n; i++) {
                    uint32_t idx = recvd + (uint32_t)i;
                    uint8_t exp = (uint8_t)(((idx * 17U + worker_id * 29U + (idx >> 9)) & 0xFFU) ^ 0xA5U);
                    if (rbuf[i] != exp) {
                        struct line el = { .n = 0 };
                        put(&el, "[docker] xor w="); num(&el, worker_id); put(&el, " mismatch at "); num(&el, idx);
                        put(&el, " got="); hex(&el, rbuf[i]); put(&el, " exp="); hex(&el, exp); say(g_cons, &el);
                        sys_close(fd); return 5;
                    }
                }
                recvd += (uint32_t)n;
            } else if (n == 0) {
                if (recvd < total_bytes) {
                    struct line el = { .n = 0 };
                    put(&el, "[docker] xor w="); num(&el, worker_id); put(&el, " early EOF sent="); num(&el, sent);
                    put(&el, " recvd="); num(&el, recvd); say(g_cons, &el);
                    sys_close(fd); return 6;
                }
                break;
            } else if (e != EAGAIN_D && e != EINPROGRESS_D) {
                sys_close(fd);
                return 7;
            }
        }
    }
    sys_close(fd);
    return 0;
}

static int run_d2test(void) {
    struct line l = { .n = 0 };
    int bad = 0;
    int st = 0;
    size_t bl = 0;
    uint64_t hz = counter_hz();
    if (!hz) hz = 19200000ULL;

    /* 1. HTTP/1.1 keep-alive (5 requests over single TCP connection). */
    int ka_ok = 0;
    {
        int fd = tcp_connect_port(2375, 20);
        if (fd >= 0) {
            struct ka_conn kc = { .fd = fd, .len = 0 };
            const char *paths[5] = { "/_ping", "/version", "/images/json", "/info", "/_ping" };
            int pass = 1;
            for (int i = 0; i < 5; i++) {
                if (http_ka_req(&kc, 2375, "GET", paths[i], 0, i < 4, &st, &bl) != 0 || st != 200) {
                    pass = 0; break;
                }
            }
            sys_close(fd);
            ka_ok = pass;
        }
    }
    if (!ka_ok) bad++;
    put(&l, "[docker] d2 1/10 keepalive (5 reqs/conn): "); put(&l, ka_ok ? "ok" : "FAIL"); say(g_cons, &l);

    /* 2. 8-way concurrent 512 KiB bidirectional flow-control test (4 MiB up + 4 MiB down = 8 MiB). */
    int flow_ok = 1;
    uint64_t t0 = counter();
    int pids[8];
    for (int i = 0; i < 8; i++) {
        int pid = sys_fork();
        if (pid == 0) {
            sys_exit(xor_worker((uint32_t)i, 512U * 1024U));
        }
        pids[i] = pid;
        if (pid < 0) flow_ok = 0;
    }
    for (int i = 0; i < 8; i++) {
        if (pids[i] > 0) {
            int wst = 0;
            (void)sys_wait4(pids[i], &wst, 0);
            int code = (wst >> 8) & 0xFF, sig = wst & 0x7F;
            if (sig != 0 || code != 0) {
                put(&l, "[docker] flow w="); num(&l, (uint64_t)i); put(&l, " exit code="); num(&l, (uint64_t)code); put(&l, " sig="); num(&l, (uint64_t)sig); say(g_cons, &l);
                flow_ok = 0;
            }
        }
    }
    uint64_t dt_ms = (counter() - t0) * 1000ULL / hz;
    uint64_t kib_s = dt_ms > 0 ? (8192ULL * 1000ULL / dt_ms) : 0;
    if (!flow_ok) bad++;
    put(&l, "[docker] d2 2/10 flow8m (8x 512KiB duplex): "); put(&l, flow_ok ? "ok" : "FAIL");
    put(&l, " dt="); num(&l, dt_ms); put(&l, " ms ("); num(&l, kib_s); put(&l, " KiB/s)"); say(g_cons, &l);

    /* 3. 40 sequential open/echo/close cycles (> MAX_CONNS=32) to prove slot reuse. */
    int slot_ok = 1;
    for (int i = 0; i < 40; i++) {
        if (xor_worker((uint32_t)(100 + i), 1024U) != 0) { slot_ok = 0; break; }
    }
    if (!slot_ok) bad++;
    put(&l, "[docker] d2 3/10 slot_reuse (40 cycles > 32): "); put(&l, slot_ok ? "ok" : "FAIL"); say(g_cons, &l);

    /* 4. Start 3 containers concurrently: webA (:8080), webB (:8081), logstream C. */
    char idA[128] = {0}, idB[128] = {0}, idC[128] = {0};
    const char *cA = "{\"Image\":\"v3test:latest\",\"Cmd\":[\"/app\",\"httpd\",\"80\",\"webA\"],\"ExposedPorts\":{\"80/tcp\":{}},\"HostConfig\":{\"PortBindings\":{\"80/tcp\":[{\"HostIp\":\"0.0.0.0\",\"HostPort\":\"8080\"}]}}}";
    const char *cB = "{\"Image\":\"v3test:latest\",\"Cmd\":[\"/app\",\"httpd\",\"80\",\"webB\"],\"ExposedPorts\":{\"80/tcp\":{}},\"HostConfig\":{\"PortBindings\":{\"80/tcp\":[{\"HostIp\":\"0.0.0.0\",\"HostPort\":\"8081\"}]}}}";
    const char *cC = "{\"Image\":\"v3test:latest\",\"Cmd\":[\"/app\",\"logstream\",\"5\",\"100\"]}";

    int mc_ok = 1;
    char path[256];
    if (http_req("POST", "/containers/create", cA, &st, &bl) != 0 || st != 201 || extract_json_id(g_body, idA, sizeof(idA)) != 0) mc_ok = 0;
    if (mc_ok && (http_req("POST", "/containers/create", cB, &st, &bl) != 0 || st != 201 || extract_json_id(g_body, idB, sizeof(idB)) != 0)) mc_ok = 0;
    if (mc_ok && (http_req("POST", "/containers/create", cC, &st, &bl) != 0 || st != 201 || extract_json_id(g_body, idC, sizeof(idC)) != 0)) mc_ok = 0;

    if (mc_ok) {
        size_t pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), idA); pl = append(path, pl, sizeof(path), "/start");
        if (http_req("POST", path, "", &st, &bl) != 0 || (st != 204 && st != 304)) mc_ok = 0;
    }
    if (mc_ok) {
        size_t pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), idB); pl = append(path, pl, sizeof(path), "/start");
        if (http_req("POST", path, "", &st, &bl) != 0 || (st != 204 && st != 304)) mc_ok = 0;
    }
    if (mc_ok) {
        size_t pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), idC); pl = append(path, pl, sizeof(path), "/start");
        if (http_req("POST", path, "", &st, &bl) != 0 || (st != 204 && st != 304)) mc_ok = 0;
    }
    if (!mc_ok) bad++;
    put(&l, "[docker] d2 4/10 multi_ctr (A+B+C started): "); put(&l, mc_ok ? "ok" : "FAIL"); say(g_cons, &l);

    /* 5. inspect container A and extract its docker0 IP. */
    int insp_ok = 0;
    char ipA[64] = {0};
    if (idA[0]) {
        size_t pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), idA); pl = append(path, pl, sizeof(path), "/json");
        if (http_req("GET", path, 0, &st, &bl) == 0 && st == 200 && str_has(g_body, "\"Running\":true")) {
            if (extract_json_field(g_body, "\"IPAddress\":\"", ipA, sizeof(ipA)) == 0) {
                insp_ok = 1;
            }
        }
    }
    if (!insp_ok) bad++;
    put(&l, "[docker] d2 5/10 inspect (Running + IP="); put(&l, ipA[0] ? ipA : "?"); put(&l, "): "); put(&l, insp_ok ? "ok" : "FAIL"); say(g_cons, &l);

    /* 6. stats container A. */
    int stats_ok = 0;
    if (idA[0]) {
        size_t pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), idA); pl = append(path, pl, sizeof(path), "/stats?stream=false");
        if (http_req("GET", path, 0, &st, &bl) == 0 && st == 200 &&
            str_has(g_body, "\"cpu_stats\"") && str_has(g_body, "\"memory_stats\"")) {
            stats_ok = 1;
        }
    }
    if (!stats_ok) bad++;
    put(&l, "[docker] d2 6/10 stats: "); put(&l, stats_ok ? "ok" : "FAIL"); say(g_cons, &l);

    /* 7. Host port forwarding: 127.0.0.1:8080 (2x keep-alive GET / + 1 MiB GET /big), 127.0.0.1:8081 (GET /). */
    int fwd_ok = 0;
    uint64_t big_dt_ms = 0;
    for (int retry = 0; retry < 15 && !fwd_ok; retry++) {
        int fd = tcp_connect_port(8080, 15);
        if (fd < 0) { sleep_us(200000); continue; }
        struct ka_conn kc = { .fd = fd, .len = 0 };
        int okA = (http_ka_req(&kc, 8080, "GET", "/", 0, 1, &st, &bl) == 0 && st == 200 && str_has(g_body, "webA"));
        if (okA) okA = (http_ka_req(&kc, 8080, "GET", "/", 0, 1, &st, &bl) == 0 && st == 200 && str_has(g_body, "req=2"));
        if (okA) {
            uint64_t bt0 = counter();
            if (http_ka_req(&kc, 8080, "GET", "/big", 0, 0, &st, &bl) == 0 && st == 200 && bl == 1048576U) {
                int match = 1;
                for (uint32_t i = 0; i < 1048576U; i++) {
                    if ((uint8_t)g_body[i] != big_pattern(i)) { match = 0; break; }
                }
                okA = match;
                big_dt_ms = (counter() - bt0) * 1000ULL / hz;
            } else {
                okA = 0;
            }
        }
        sys_close(fd);
        if (!okA) { sleep_us(200000); continue; }

        int fdB = tcp_connect_port(8081, 15);
        if (fdB < 0) { sleep_us(200000); continue; }
        struct ka_conn kcB = { .fd = fdB, .len = 0 };
        int okB = (http_ka_req(&kcB, 8081, "GET", "/", 0, 0, &st, &bl) == 0 && st == 200 && str_has(g_body, "webB"));
        sys_close(fdB);
        if (okB) fwd_ok = 1;
        else sleep_us(200000);
    }
    if (!fwd_ok) bad++;
    uint64_t big_kib_s = big_dt_ms > 0 ? (1024ULL * 1000ULL / big_dt_ms) : 0;
    put(&l, "[docker] d2 7/10 portfwd (8080 ka+1MiB + 8081): "); put(&l, fwd_ok ? "ok" : "FAIL");
    put(&l, " big_dt="); num(&l, big_dt_ms); put(&l, " ms ("); num(&l, big_kib_s); put(&l, " KiB/s)"); say(g_cons, &l);

    /* 8. Inter-container networking: B fetches A over docker0. */
    int peer_ok = 0;
    if (insp_ok && ipA[0]) {
        int fdB = tcp_connect_port(8081, 15);
        if (fdB >= 0) {
            struct ka_conn kcB = { .fd = fdB, .len = 0 };
            char ppath[160];
            size_t ppl = 0;
            ppl = append(ppath, ppl, sizeof(ppath), "/peer?ip=");
            ppl = append(ppath, ppl, sizeof(ppath), ipA);
            ppl = append(ppath, ppl, sizeof(ppath), "&port=80");
            if (http_ka_req(&kcB, 8081, "GET", ppath, 0, 0, &st, &bl) == 0 && st == 200 &&
                str_has(g_body, "PEER-OK:") && str_has(g_body, "webA")) {
                peer_ok = 1;
            }
            sys_close(fdB);
        }
    }
    if (!peer_ok) bad++;
    put(&l, "[docker] d2 8/10 inter_ctr (B->A over docker0): "); put(&l, peer_ok ? "ok" : "FAIL"); say(g_cons, &l);

    /* 9. exec Upgrade: tcp hijack interactive channel. */
    int exec_ok = 0;
    if (idA[0]) {
        char eout[4096];
        eout[0] = 0;
        if (run_exec_hijack(idA, eout, sizeof(eout)) == 0 &&
            str_has(eout, "EXEC-ECHO: hello-from-macos") &&
            str_has(eout, "EXEC-ECHO: second-line") &&
            str_has(eout, "EXEC-BYE")) {
            exec_ok = 1;
        }
    }
    if (!exec_ok) bad++;
    put(&l, "[docker] d2 9/10 exec_hijack (HTTP 101 Upgrade): "); put(&l, exec_ok ? "ok" : "FAIL"); say(g_cons, &l);

    /* 10. logs -f chunked streaming. */
    int logs_ok = 0;
    if (idC[0]) {
        char lout[4096];
        lout[0] = 0;
        if (run_logs_follow(idC, lout, sizeof(lout)) == 0 &&
            str_has(lout, "LOGLINE 1/5") && str_has(lout, "LOGLINE 5/5")) {
            logs_ok = 1;
        }
    }
    if (!logs_ok) bad++;
    put(&l, "[docker] d2 10/10 logs -f (chunked stream): "); put(&l, logs_ok ? "ok" : "FAIL"); say(g_cons, &l);

    /* Cleanup containers A, B, C. */
    const char *ids[3] = { idA, idB, idC };
    for (int i = 0; i < 3; i++) {
        if (!ids[i][0]) continue;
        size_t pl = 0;
        pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), ids[i]); pl = append(path, pl, sizeof(path), "/stop?t=1");
        (void)http_req("POST", path, "", &st, &bl);
        pl = 0;
        pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), ids[i]); pl = append(path, pl, sizeof(path), "?force=1");
        (void)http_req("DELETE", path, 0, &st, &bl);
    }

    put(&l, "[docker] D2 TEST RESULT: "); put(&l, bad ? "FAIL" : "PASS");
    put(&l, " (bad="); num(&l, (uint64_t)bad);
    put(&l, " ka="); num(&l, (uint64_t)ka_ok);
    put(&l, " flow="); num(&l, (uint64_t)flow_ok);
    put(&l, " slot="); num(&l, (uint64_t)slot_ok);
    put(&l, " mc="); num(&l, (uint64_t)mc_ok);
    put(&l, " insp="); num(&l, (uint64_t)insp_ok);
    put(&l, " stats="); num(&l, (uint64_t)stats_ok);
    put(&l, " fwd="); num(&l, (uint64_t)fwd_ok);
    put(&l, " peer="); num(&l, (uint64_t)peer_ok);
    put(&l, " exec="); num(&l, (uint64_t)exec_ok);
    put(&l, " logs="); num(&l, (uint64_t)logs_ok);
    put(&l, ")");
    say(g_cons, &l);
    return bad ? 1 : 0;
}

static int run_d3phase1(void) {
    struct line l = { .n = 0 };
    int st = 0;
    size_t bl = 0;
    const char *cfg = "{\"Image\":\"v3test:latest\",\"Cmd\":[\"/app\",\"voltest\",\"/hostdata\"],\"HostConfig\":{\"NetworkMode\":\"none\",\"Binds\":[\"/mnt/host:/hostdata\"]}}";
    if (http_req("POST", "/containers/create", cfg, &st, &bl) != 0 || st != 201) {
        print_preview("[docker] d3phase1 create failed: ", g_body);
        return 1;
    }
    char id[128];
    if (extract_json_id(g_body, id, sizeof(id)) != 0) return 2;

    char path[256];
    size_t pl = 0;
    pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/start");
    if (http_req("POST", path, "", &st, &bl) != 0 || (st != 204 && st != 304)) return 3;

    pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/wait");
    if (http_req("POST", path, "", &st, &bl) != 0 || st != 200) return 4;

    pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/logs?stdout=1&stderr=1");
    if (http_req("GET", path, 0, &st, &bl) != 0 || st != 200) return 5;
    char clean[2048];
    strip_docker_logs(g_body, bl, clean, sizeof(clean));
    print_preview("[docker] d3phase1 voltest: ", clean);
    int vol_ok = str_has(clean, "VOLTEST OK");

    pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id);
    (void)http_req("DELETE", path, 0, &st, &bl);

    if (!vol_ok) {
        put(&l, "[docker] D3 PHASE1 RESULT: FAIL"); say(g_cons, &l);
        return 6;
    }
    put(&l, "[docker] D3 PHASE1 RESULT: PASS (voltest ok, requesting guest reboot)"); say(g_cons, &l);
    (void)http_req("POST", "/_x1e_reboot", "{}", &st, &bl);
    return 0;
}

static int run_d3core_impl(int with_d2) {
    struct line l = { .n = 0 };
    int bad = 0;
    int st = 0;
    size_t bl = 0;

    /* 1. Verify docker image survived guest reboot on /dev/vda ext4 without docker load. */
    int img_ok = (http_req("GET", "/images/json", 0, &st, &bl) == 0 && st == 200 && str_has(g_body, "v3test:latest"));
    if (!img_ok) bad++;
    put(&l, "[docker] d3 1/3 persist_image (no reload): "); put(&l, img_ok ? "ok" : "FAIL"); say(g_cons, &l);

    /* 2. Run container with -v /mnt/host:/hostdata executing volread to verify shared dir survived reboot. */
    int vol_ok = 0;
    const char *cfg = "{\"Image\":\"v3test:latest\",\"Cmd\":[\"/app\",\"volread\",\"/hostdata\"],\"HostConfig\":{\"NetworkMode\":\"none\",\"Binds\":[\"/mnt/host:/hostdata\"]}}";
    if (http_req("POST", "/containers/create", cfg, &st, &bl) == 0 && st == 201) {
        char id[128];
        if (extract_json_id(g_body, id, sizeof(id)) == 0) {
            char path[256];
            size_t pl = 0;
            pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/start");
            if (http_req("POST", path, "", &st, &bl) == 0 && (st == 204 || st == 304)) {
                pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/wait");
                if (http_req("POST", path, "", &st, &bl) == 0 && st == 200) {
                    pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/logs?stdout=1&stderr=1");
                    if (http_req("GET", path, 0, &st, &bl) == 0 && st == 200) {
                        char clean[2048];
                        strip_docker_logs(g_body, bl, clean, sizeof(clean));
                        print_preview("[docker] d3 volread: ", clean);
                        if (str_has(clean, "VOLREAD OK")) vol_ok = 1;
                    }
                }
            }
            pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id);
            (void)http_req("DELETE", path, 0, &st, &bl);
        }
    }
    if (!vol_ok) bad++;
    put(&l, "[docker] d3 2/3 virtiofs_persist (-v /mnt/host): "); put(&l, vol_ok ? "ok" : "FAIL"); say(g_cons, &l);

    int d2_ok = 1;
    if (with_d2) {
        /* 3. Re-run full D2 regression suite on top of persistent ext4 + virtio-fs. */
        d2_ok = (run_d2test() == 0);
        if (!d2_ok) bad++;
        put(&l, "[docker] d3 3/3 d2_regression: "); put(&l, d2_ok ? "ok" : "FAIL"); say(g_cons, &l);
        put(&l, "[docker] D3 TEST RESULT: "); put(&l, bad ? "FAIL" : "PASS");
        put(&l, " (bad="); num(&l, (uint64_t)bad);
        put(&l, " img="); num(&l, (uint64_t)img_ok);
        put(&l, " vol="); num(&l, (uint64_t)vol_ok);
        put(&l, " d2="); num(&l, (uint64_t)d2_ok);
        put(&l, ")");
    } else {
        put(&l, "[docker] D3 CORE RESULT: "); put(&l, bad ? "FAIL" : "PASS");
        put(&l, " (bad="); num(&l, (uint64_t)bad);
        put(&l, " img="); num(&l, (uint64_t)img_ok);
        put(&l, " vol="); num(&l, (uint64_t)vol_ok);
        put(&l, ")");
    }
    say(g_cons, &l);
    return bad ? 1 : 0;
}

static int run_d3test(void) { return run_d3core_impl(1); }
static int run_d3core(void) { return run_d3core_impl(0); }

static int run_one_ctr(void) {
    int st = 0;
    size_t bl = 0;
    const char *cfg = "{\"Image\":\"v3test:latest\",\"Cmd\":[\"/app\"],\"HostConfig\":{\"NetworkMode\":\"none\"}}";
    if (http_req("POST", "/containers/create", cfg, &st, &bl) != 0 || st != 201) return -1;
    char id[128];
    if (extract_json_id(g_body, id, sizeof(id)) != 0) return -2;
    char path[256];
    size_t pl = 0;
    pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/start");
    int ok = (http_req("POST", path, "", &st, &bl) == 0 && (st == 204 || st == 304));
    if (ok) {
        pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/wait");
        ok = (http_req("POST", path, "", &st, &bl) == 0 && st == 200);
    }
    if (ok) {
        pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/logs?stdout=1&stderr=1");
        if (http_req("GET", path, 0, &st, &bl) == 0 && st == 200) {
            char clean[1024];
            strip_docker_logs(g_body, bl, clean, sizeof(clean));
            ok = str_has(clean, "V3C CONTAINER OK");
        } else ok = 0;
    }
    pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "?force=1");
    (void)http_req("DELETE", path, 0, &st, &bl);
    return ok ? 0 : -3;
}

static int run_d4stress(void) {
    struct line l = { .n = 0 };
    uint64_t hz = counter_hz();
    if (!hz) hz = 19200000ULL;
    const int rounds = 5;
    int fails = 0;
    int st = 0;
    size_t bl = 0;

    /* Start persistent webD4 container on :8080 with /mnt/host bind-mounted for fast repeated portfwd + voltest exec. */
    char web_id[128] = {0};
    const char *wcfg = "{\"Image\":\"v3test:latest\",\"Cmd\":[\"/app\",\"httpd\",\"80\",\"webD4\"],\"ExposedPorts\":{\"80/tcp\":{}},\"HostConfig\":{\"Binds\":[\"/mnt/host:/hostdata\"],\"PortBindings\":{\"80/tcp\":[{\"HostIp\":\"0.0.0.0\",\"HostPort\":\"8080\"}]}}}";
    if (http_req("POST", "/containers/create", wcfg, &st, &bl) != 0 || st != 201 || extract_json_id(g_body, web_id, sizeof(web_id)) != 0) {
        fails++;
    } else {
        char path[256];
        size_t pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), web_id); pl = append(path, pl, sizeof(path), "/start");
        if (http_req("POST", path, "", &st, &bl) != 0 || (st != 204 && st != 304)) fails++;
    }

    uint64_t ctr_ticks = 0, flow_ticks = 0, fwd_ticks = 0, vol_ticks = 0;
    uint64_t flow_bytes = 0, fwd_bytes = 0, vol_bytes = 0;

    for (int r = 0; r < rounds; r++) {
        int rfail = 0;
        /* 1. Container create/start/wait/logs/delete */
        uint64_t t0 = counter();
        if (run_one_ctr() != 0) { rfail++; fails++; }
        ctr_ticks += counter() - t0;

        /* 2. 8-way 512 KiB duplex flow8m */
        t0 = counter();
        int f_ok = 1;
        int pids[8];
        for (int i = 0; i < 8; i++) {
            int pid = sys_fork();
            if (pid == 0) sys_exit(xor_worker((uint32_t)(r * 16 + i), 512U * 1024U));
            pids[i] = pid;
            if (pid < 0) f_ok = 0;
        }
        for (int i = 0; i < 8; i++) {
            if (pids[i] > 0) {
                int wst = 0;
                (void)sys_wait4(pids[i], &wst, 0);
                if ((wst & 0x7F) != 0 || ((wst >> 8) & 0xFF) != 0) f_ok = 0;
            }
        }
        flow_ticks += counter() - t0;
        if (f_ok) flow_bytes += 8ULL * 1024ULL * 1024ULL;
        else { rfail++; fails++; }

        /* 3. Portfwd 4 x 1 MiB download over 127.0.0.1:8080 */
        t0 = counter();
        int p_ok = 0;
        if (web_id[0]) {
            p_ok = 1;
            for (int k = 0; k < 4; k++) {
                int got = 0;
                for (int retry = 0; retry < (r == 0 && k == 0 ? 15 : 3) && !got; retry++) {
                    int fd = tcp_connect_port(8080, 15);
                    if (fd < 0) { sleep_us(150000); continue; }
                    struct ka_conn kc = { .fd = fd, .len = 0 };
                    if (http_ka_req(&kc, 8080, "GET", "/big", 0, 0, &st, &bl) == 0 && st == 200 && bl == 1048576U) {
                        int m = 1;
                        for (uint32_t i = 0; i < 1048576U; i += 64U) {
                            if ((uint8_t)g_body[i] != big_pattern(i)) { m = 0; break; }
                        }
                        if (m) got = 1;
                    }
                    sys_close(fd);
                    if (!got) sleep_us(150000);
                }
                if (!got) { p_ok = 0; break; }
            }
        }
        fwd_ticks += counter() - t0;
        if (p_ok) fwd_bytes += 4ULL * 1024ULL * 1024ULL;
        else { rfail++; fails++; }

        /* 4. Exec voltest inside bound container (-v /mnt/host:/hostdata, 256 KiB write+fsync+readback) */
        t0 = counter();
        int v_ok = 0;
        if (web_id[0]) {
            char epath[256];
            size_t epl = 0;
            epl = append(epath, epl, sizeof(epath), "/containers/"); epl = append(epath, epl, sizeof(epath), web_id); epl = append(epath, epl, sizeof(epath), "/exec");
            const char *ecfg = "{\"AttachStdout\":true,\"AttachStderr\":true,\"Tty\":false,\"Cmd\":[\"/app\",\"voltest\",\"/hostdata\"]}";
            if (http_req("POST", epath, ecfg, &st, &bl) == 0 && st == 201) {
                char eid[128];
                if (extract_json_id(g_body, eid, sizeof(eid)) == 0) {
                    epl = 0; epl = append(epath, epl, sizeof(epath), "/exec/"); epl = append(epath, epl, sizeof(epath), eid); epl = append(epath, epl, sizeof(epath), "/start");
                    if (http_req("POST", epath, "{\"Detach\":false,\"Tty\":false}", &st, &bl) == 0 && st == 200) {
                        char clean[1024];
                        strip_docker_logs(g_body, bl, clean, sizeof(clean));
                        if (str_has(clean, "VOLTEST OK")) v_ok = 1;
                    }
                }
            }
        }
        vol_ticks += counter() - t0;
        if (v_ok) vol_bytes += 512ULL * 1024ULL; /* 256 KiB write + 256 KiB readback */
        else { rfail++; fails++; }

        put(&l, "[docker] d4 round "); num(&l, (uint64_t)(r + 1)); put(&l, "/5: "); put(&l, rfail ? "FAIL" : "ok"); say(g_cons, &l);
    }

    if (web_id[0]) {
        char path[256];
        size_t pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), web_id); pl = append(path, pl, sizeof(path), "/stats?stream=false");
        if (http_req("GET", path, 0, &st, &bl) != 0 || st != 200 || !str_has(g_body, "\"memory_stats\"")) fails++;
        pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), web_id); pl = append(path, pl, sizeof(path), "/stop?t=1");
        (void)http_req("POST", path, "", &st, &bl);
        pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), web_id); pl = append(path, pl, sizeof(path), "?force=1");
        (void)http_req("DELETE", path, 0, &st, &bl);
    }

    uint64_t ctr_avg_ms = (ctr_ticks * 1000ULL / hz) / (uint64_t)rounds;
    uint64_t flow_ms = flow_ticks * 1000ULL / hz;
    uint64_t fwd_ms  = fwd_ticks * 1000ULL / hz;
    uint64_t vol_ms  = vol_ticks * 1000ULL / hz;
    uint64_t flow_kibs = flow_ms > 0 ? (flow_bytes / 1024ULL) * 1000ULL / flow_ms : 0;
    uint64_t fwd_kibs  = fwd_ms  > 0 ? (fwd_bytes  / 1024ULL) * 1000ULL / fwd_ms  : 0;
    uint64_t vol_kibs  = vol_ms  > 0 ? (vol_bytes  / 1024ULL) * 1000ULL / vol_ms  : 0;

    put(&l, "[docker] D4 STRESS RESULT: "); put(&l, fails ? "FAIL" : "PASS");
    put(&l, " (rounds="); num(&l, (uint64_t)rounds);
    put(&l, " ctr_avg_ms="); num(&l, ctr_avg_ms);
    put(&l, " flow_kibs="); num(&l, flow_kibs);
    put(&l, " fwd_kibs="); num(&l, fwd_kibs);
    put(&l, " vol_kibs="); num(&l, vol_kibs);
    put(&l, " fails="); num(&l, (uint64_t)fails);
    put(&l, ")");
    say(g_cons, &l);
    return fails ? 1 : 0;
}

static uint32_t read_free_pages(void) {
    uint32_t val = 0;
    size_t len = sizeof(val);
    static const char name[] = "vm.page_free_count";
    if (darwin_syscall6(SYS_sysctlbyname, (uint64_t)name, sizeof(name) - 1, (uint64_t)&val, (uint64_t)&len, 0, 0, 0) != 0)
        return 0;
    return val;
}

static int soak_start_web(char *web_id, size_t web_cap) {
    int st = 0;
    size_t bl = 0;
    web_id[0] = 0;
    const char *wcfg = "{\"Image\":\"v3test:latest\",\"Cmd\":[\"/app\",\"httpd\",\"80\",\"webD4\"],\"ExposedPorts\":{\"80/tcp\":{}},\"HostConfig\":{\"Binds\":[\"/mnt/host:/hostdata\"],\"PortBindings\":{\"80/tcp\":[{\"HostIp\":\"0.0.0.0\",\"HostPort\":\"8080\"}]}}}";
    if (http_req("POST", "/containers/create", wcfg, &st, &bl) != 0 || st != 201 || extract_json_id(g_body, web_id, web_cap) != 0) {
        web_id[0] = 0;
        return -1;
    }
    char path[256];
    size_t pl = 0;
    pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), web_id); pl = append(path, pl, sizeof(path), "/start");
    if (http_req("POST", path, "", &st, &bl) != 0 || (st != 204 && st != 304)) {
        pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), web_id); pl = append(path, pl, sizeof(path), "?force=1");
        (void)http_req("DELETE", path, 0, &st, &bl);
        web_id[0] = 0;
        return -2;
    }
    return 0;
}

static void soak_stop_web(char *web_id, int check_stats, int *fails) {
    if (!web_id[0]) return;
    int st = 0;
    size_t bl = 0;
    char path[256];
    size_t pl = 0;
    if (check_stats) {
        pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), web_id); pl = append(path, pl, sizeof(path), "/stats?stream=false");
        if (http_req("GET", path, 0, &st, &bl) != 0 || st != 200 || !str_has(g_body, "\"memory_stats\"")) (*fails)++;
    }
    pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), web_id); pl = append(path, pl, sizeof(path), "/stop?t=1");
    (void)http_req("POST", path, "", &st, &bl);
    pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), web_id); pl = append(path, pl, sizeof(path), "?force=1");
    (void)http_req("DELETE", path, 0, &st, &bl);
    web_id[0] = 0;
}

static int run_soak(uint64_t target_secs) {
    struct line l = { .n = 0 };
    uint64_t hz = counter_hz();
    if (!hz) hz = 19200000ULL;
    if (target_secs == 0) target_secs = 60;
    const uint64_t report_iv = (target_secs >= 120) ? 60ULL : 10ULL;

    int fails = 0;
    int st = 0;
    size_t bl = 0;
    char web_id[128] = {0};
    if (soak_start_web(web_id, sizeof(web_id)) != 0) fails++;

    uint32_t free_start = read_free_pages();
    uint32_t free_min = free_start;
    uint32_t free_end = free_start;

    uint64_t t_start = counter();
    uint64_t next_report = report_iv;
    uint64_t rounds = 0;
    uint64_t ctr_ticks = 0, flow_ticks = 0, fwd_ticks = 0, vol_ticks = 0;
    uint64_t flow_bytes = 0, fwd_bytes = 0, vol_bytes = 0;

    for (;;) {
        uint64_t elapsed_s = (counter() - t_start) / hz;
        if (rounds > 0 && elapsed_s >= target_secs) break;

        if (rounds > 0 && (rounds % 20ULL) == 0ULL) {
            soak_stop_web(web_id, 0, &fails);
            if (soak_start_web(web_id, sizeof(web_id)) != 0) fails++;
        }

        uint64_t r = rounds;
        /* 1. Container create/start/wait/logs/delete */
        uint64_t t0 = counter();
        if (run_one_ctr() != 0) fails++;
        ctr_ticks += counter() - t0;

        /* 2. 8-way 512 KiB duplex flow8m */
        t0 = counter();
        int f_ok = 1;
        int pids[8];
        for (int i = 0; i < 8; i++) {
            int pid = sys_fork();
            if (pid == 0) sys_exit(xor_worker((uint32_t)((r & 0xFFFFULL) * 16U + (uint32_t)i), 512U * 1024U));
            pids[i] = pid;
            if (pid < 0) f_ok = 0;
        }
        for (int i = 0; i < 8; i++) {
            if (pids[i] > 0) {
                int wst = 0;
                (void)sys_wait4(pids[i], &wst, 0);
                if ((wst & 0x7F) != 0 || ((wst >> 8) & 0xFF) != 0) f_ok = 0;
            }
        }
        flow_ticks += counter() - t0;
        if (f_ok) flow_bytes += 8ULL * 1024ULL * 1024ULL;
        else fails++;

        /* 3. Portfwd 4 x 1 MiB download over 127.0.0.1:8080 */
        t0 = counter();
        int p_ok = 0;
        if (web_id[0]) {
            p_ok = 1;
            for (int k = 0; k < 4; k++) {
                int got = 0;
                for (int retry = 0; retry < (r == 0 && k == 0 ? 15 : 3) && !got; retry++) {
                    int fd = tcp_connect_port(8080, 15);
                    if (fd < 0) { sleep_us(150000); continue; }
                    struct ka_conn kc = { .fd = fd, .len = 0 };
                    if (http_ka_req(&kc, 8080, "GET", "/big", 0, 0, &st, &bl) == 0 && st == 200 && bl == 1048576U) {
                        int m = 1;
                        for (uint32_t i = 0; i < 1048576U; i += 64U) {
                            if ((uint8_t)g_body[i] != big_pattern(i)) { m = 0; break; }
                        }
                        if (m) got = 1;
                    }
                    sys_close(fd);
                    if (!got) sleep_us(150000);
                }
                if (!got) { p_ok = 0; break; }
            }
        }
        fwd_ticks += counter() - t0;
        if (p_ok) fwd_bytes += 4ULL * 1024ULL * 1024ULL;
        else fails++;

        /* 4. Exec voltest inside bound container (-v /mnt/host:/hostdata, 256 KiB write+fsync+readback) */
        t0 = counter();
        int v_ok = 0;
        if (web_id[0]) {
            char epath[256];
            size_t epl = 0;
            epl = append(epath, epl, sizeof(epath), "/containers/"); epl = append(epath, epl, sizeof(epath), web_id); epl = append(epath, epl, sizeof(epath), "/exec");
            const char *ecfg = "{\"AttachStdout\":true,\"AttachStderr\":true,\"Tty\":false,\"Cmd\":[\"/app\",\"voltest\",\"/hostdata\"]}";
            if (http_req("POST", epath, ecfg, &st, &bl) == 0 && st == 201) {
                char eid[128];
                if (extract_json_id(g_body, eid, sizeof(eid)) == 0) {
                    epl = 0; epl = append(epath, epl, sizeof(epath), "/exec/"); epl = append(epath, epl, sizeof(epath), eid); epl = append(epath, epl, sizeof(epath), "/start");
                    if (http_req("POST", epath, "{\"Detach\":false,\"Tty\":false}", &st, &bl) == 0 && st == 200) {
                        char clean[1024];
                        strip_docker_logs(g_body, bl, clean, sizeof(clean));
                        if (str_has(clean, "VOLTEST OK")) v_ok = 1;
                    }
                }
            }
        }
        vol_ticks += counter() - t0;
        if (v_ok) vol_bytes += 512ULL * 1024ULL;
        else fails++;

        rounds++;
        elapsed_s = (counter() - t_start) / hz;
        if (elapsed_s >= next_report) {
            uint32_t fp = read_free_pages();
            if (fp > 0 && (free_min == 0 || fp < free_min)) free_min = fp;
            free_end = fp;
            uint64_t c_ms = (ctr_ticks * 1000ULL / hz) / rounds;
            uint64_t fl_ms = flow_ticks * 1000ULL / hz;
            uint64_t fw_ms = fwd_ticks * 1000ULL / hz;
            uint64_t vl_ms = vol_ticks * 1000ULL / hz;
            put(&l, "[docker] soak t="); num(&l, elapsed_s); put(&l, "/"); num(&l, target_secs);
            put(&l, "s rounds="); num(&l, rounds);
            put(&l, " fails="); num(&l, (uint64_t)fails);
            put(&l, " ctr_ms="); num(&l, c_ms);
            put(&l, " flow_kibs="); num(&l, fl_ms > 0 ? (flow_bytes / 1024ULL) * 1000ULL / fl_ms : 0);
            put(&l, " fwd_kibs="); num(&l, fw_ms > 0 ? (fwd_bytes / 1024ULL) * 1000ULL / fw_ms : 0);
            put(&l, " vol_kibs="); num(&l, vl_ms > 0 ? (vol_bytes / 1024ULL) * 1000ULL / vl_ms : 0);
            put(&l, " free_pages="); num(&l, fp);
            say(g_cons, &l);
            while (next_report <= elapsed_s) next_report += report_iv;
        }
    }

    soak_stop_web(web_id, 1, &fails);
    uint64_t total_s = (counter() - t_start) / hz;
    free_end = read_free_pages();
    if (free_end > 0 && (free_min == 0 || free_end < free_min)) free_min = free_end;

    uint64_t ctr_avg_ms = rounds > 0 ? (ctr_ticks * 1000ULL / hz) / rounds : 0;
    uint64_t flow_ms = flow_ticks * 1000ULL / hz;
    uint64_t fwd_ms  = fwd_ticks * 1000ULL / hz;
    uint64_t vol_ms  = vol_ticks * 1000ULL / hz;
    uint64_t flow_kibs = flow_ms > 0 ? (flow_bytes / 1024ULL) * 1000ULL / flow_ms : 0;
    uint64_t fwd_kibs  = fwd_ms  > 0 ? (fwd_bytes  / 1024ULL) * 1000ULL / fwd_ms  : 0;
    uint64_t vol_kibs  = vol_ms  > 0 ? (vol_bytes  / 1024ULL) * 1000ULL / vol_ms  : 0;

    int ok = (rounds > 0 && fails == 0);
    put(&l, "[docker] P1 SOAK RESULT: "); put(&l, ok ? "PASS" : "FAIL");
    put(&l, " (secs="); num(&l, total_s);
    put(&l, " rounds="); num(&l, rounds);
    put(&l, " fails="); num(&l, (uint64_t)fails);
    put(&l, " free_start="); num(&l, free_start);
    put(&l, " free_min="); num(&l, free_min);
    put(&l, " free_end="); num(&l, free_end);
    put(&l, " ctr_avg_ms="); num(&l, ctr_avg_ms);
    put(&l, " flow_kibs="); num(&l, flow_kibs);
    put(&l, " fwd_kibs="); num(&l, fwd_kibs);
    put(&l, " vol_kibs="); num(&l, vol_kibs);
    put(&l, ")");
    say(g_cons, &l);
    return ok ? 0 : 1;
}

__attribute__((used)) static void docker_main(uint64_t *sp) {
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    g_cons = sys_open("/dev/console", O_RDWR, 0);
    if (g_cons < 0) g_cons = 1;

    g_resp = (char *)map_pages(IO_CAP, 0);
    g_body = (char *)map_pages(IO_CAP, 0);
    if (!g_resp || !g_body) {
        fd_puts(g_cons, "[docker] mmap failed\n");
        sys_exit(1);
    }

    if (argc < 2) {
        fd_puts(g_cons, "[docker] usage: /docker <ping|version|info|images|run|inspect|stats|logs [-f]|exec|d2test|poweroff>\n");
        sys_exit(2);
    }

    int st = 0;
    size_t bl = 0;

    if (same(argv[1], "ping")) {
        int rc = http_req("GET", "/_ping", 0, &st, &bl);
        if (rc == 0 && st == 200 && str_has(g_body, "OK")) sys_exit(0);
        sys_exit(1);
    }
    if (same(argv[1], "version")) {
        int rc = http_req("GET", "/version", 0, &st, &bl);
        if (rc != 0 || st != 200) { fd_puts(g_cons, "[docker] version failed\n"); sys_exit(1); }
        print_preview("[docker] version: ", g_body);
        sys_exit(0);
    }
    if (same(argv[1], "info")) {
        int rc = http_req("GET", "/info", 0, &st, &bl);
        if (rc != 0 || st != 200) sys_exit(1);
        print_preview("[docker] info: ", g_body);
        sys_exit(0);
    }
    if (same(argv[1], "images")) {
        int rc = http_req("GET", "/images/json", 0, &st, &bl);
        if (rc != 0 || st != 200) { fd_puts(g_cons, "[docker] images failed\n"); sys_exit(1); }
        print_preview("[docker] images: ", g_body);
        sys_exit(0);
    }
    if (same(argv[1], "inspect") && argc >= 3) {
        char path[256]; size_t pl = 0;
        pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), argv[2]); pl = append(path, pl, sizeof(path), "/json");
        int rc = http_req("GET", path, 0, &st, &bl);
        if (rc != 0 || st != 200) sys_exit(1);
        print_preview("[docker] inspect: ", g_body);
        sys_exit(0);
    }
    if (same(argv[1], "stats") && argc >= 3) {
        char path[256]; size_t pl = 0;
        pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), argv[2]); pl = append(path, pl, sizeof(path), "/stats?stream=false");
        int rc = http_req("GET", path, 0, &st, &bl);
        if (rc != 0 || st != 200) sys_exit(1);
        print_preview("[docker] stats: ", g_body);
        sys_exit(0);
    }
    if (same(argv[1], "logs") && argc >= 3) {
        int follow = (argc >= 4 && same(argv[2], "-f"));
        const char *cid = follow ? argv[3] : argv[2];
        char out[8192];
        if (follow) {
            if (run_logs_follow(cid, out, sizeof(out)) != 0) sys_exit(1);
        } else {
            char path[256]; size_t pl = 0;
            pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), cid); pl = append(path, pl, sizeof(path), "/logs?stdout=1&stderr=1");
            if (http_req("GET", path, 0, &st, &bl) != 0 || st != 200) sys_exit(1);
            strip_docker_logs(g_body, bl, out, sizeof(out));
        }
        print_preview("[docker] logs: ", out);
        sys_exit(0);
    }
    if (same(argv[1], "d2test")) {
        sys_exit(run_d2test());
    }
    if (same(argv[1], "d3phase1")) {
        sys_exit(run_d3phase1());
    }
    if (same(argv[1], "d3test")) {
        sys_exit(run_d3test());
    }
    if (same(argv[1], "d3core")) {
        sys_exit(run_d3core());
    }
    if (same(argv[1], "d4stress")) {
        sys_exit(run_d4stress());
    }
    if (same(argv[1], "soak")) {
        uint64_t secs = (argc >= 3) ? parse(argv[2]) : 1800ULL;
        sys_exit(run_soak(secs));
    }
    if (same(argv[1], "reboot")) {
        (void)http_req("POST", "/_x1e_reboot", "{}", &st, &bl);
        fd_puts(g_cons, "[docker] sent reboot to guest\n");
        sys_exit(0);
    }
    if (same(argv[1], "poweroff")) {
        (void)http_req("POST", "/_x1e_poweroff", "{}", &st, &bl);
        fd_puts(g_cons, "[docker] sent poweroff to guest\n");
        sys_exit(0);
    }
    if (same(argv[1], "run")) {
        const char *img = argc > 2 ? argv[2] : "v3test:latest";
        const char *cmd = argc > 3 ? argv[3] : "/app";
        char create_body[512];
        size_t cl = 0;
        cl = append(create_body, cl, sizeof(create_body), "{\"Image\":\"");
        cl = append(create_body, cl, sizeof(create_body), img);
        cl = append(create_body, cl, sizeof(create_body), "\",\"Cmd\":[\"");
        cl = append(create_body, cl, sizeof(create_body), cmd);
        cl = append(create_body, cl, sizeof(create_body), "\"],\"HostConfig\":{\"NetworkMode\":\"none\"}}");

        int rc = http_req("POST", "/containers/create", create_body, &st, &bl);
        if (rc != 0 || st != 201) { print_preview("[docker] create failed: ", g_body); sys_exit(1); }
        char id[128];
        if (extract_json_id(g_body, id, sizeof(id)) != 0) { fd_puts(g_cons, "[docker] could not parse container ID\n"); sys_exit(1); }
        char path[256];
        size_t pl = 0;
        pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/start");
        rc = http_req("POST", path, "", &st, &bl);
        if (rc != 0 || (st != 204 && st != 304)) {
            struct line el = { .n = 0 };
            put(&el, "[docker] start failed rc="); num(&el, (uint64_t)(-rc));
            put(&el, " st="); num(&el, (uint64_t)st);
            put(&el, " body="); put(&el, g_body);
            say(g_cons, &el);
            sys_exit(1);
        }

        pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/wait");
        rc = http_req("POST", path, "", &st, &bl);
        if (rc != 0 || st != 200) { print_preview("[docker] wait failed: ", g_body); sys_exit(1); }

        pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id); pl = append(path, pl, sizeof(path), "/logs?stdout=1&stderr=1");
        rc = http_req("GET", path, 0, &st, &bl);
        if (rc != 0 || st != 200) { fd_puts(g_cons, "[docker] logs failed\n"); sys_exit(1); }
        char clean[4096];
        strip_docker_logs(g_body, bl, clean, sizeof(clean));
        print_preview("[docker] run output: ", clean);

        pl = 0; pl = append(path, pl, sizeof(path), "/containers/"); pl = append(path, pl, sizeof(path), id);
        (void)http_req("DELETE", path, 0, &st, &bl);
        sys_exit(str_has(clean, "V3C CONTAINER OK") ? 0 : 1);
    }

    fd_puts(g_cons, "[docker] unknown command\n");
    sys_exit(2);
}
ENTRY("_docker_main")
